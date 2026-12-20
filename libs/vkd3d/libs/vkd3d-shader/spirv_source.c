/*
 * A SPIR-V source for vkd3d-shader: a Vulkan SPIR-V module as a vsir program
 * of the kind dxil_parse() makes (VSIR_NORMALISED_SM6, VSIR_CF_BLOCKS).
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

/* How a module becomes a program:
 *
 * - Values. A SPIR-V value is a list of leaves, each a scalar or a vector of up to four 32-bit components:
 *   a matrix has a leaf for each column, an array the leaves of its elements, a structure those of its
 *   members. A leaf is a source operand (an SSA register of the program, a constant, an input register or
 *   a constant buffer vector, with a swizzle), so extracting, shuffling and copying emit nothing.
 * - Functions are inlined into the entry point, each call in place.
 * - Variables of the Function, Private and Output storage classes are SSA values wherever the module
 *   reaches into them with constant indices only (struct spvs_phi, spvs_read_slot()); one that an access
 *   chain indexes with a value is an indexable temporary with a vector for each leaf. Outputs are written
 *   to their registers where the entry point returns and where a geometry shader emits a vertex.
 * - Blocks: uniform blocks and the push constant block are constant buffers, storage blocks raw buffers
 *   addressed in bytes by the Offset, ArrayStride and MatrixStride decorations.
 * - Descriptors keep their set as the register space and their binding as the register. */

#include "vkd3d_shader_private.h"

#include <stdarg.h>
#include <stdio.h>
#include <setjmp.h>

#ifdef HAVE_SPIRV_UNIFIED1_SPIRV_H
# include "spirv/unified1/spirv.h"
#else
# include "vulkan/spirv.h"
#endif
#ifdef HAVE_SPIRV_UNIFIED1_GLSL_STD_450_H
# include "spirv/unified1/GLSL.std.450.h"
#else
# include "vulkan/GLSL.std.450.h"
#endif

#define SPVS_MAX_DYN 8
#define SPVS_NO_SLOT (~0u)

enum spvs_type_kind
{
    ST_VOID,
    ST_BOOL,
    ST_INT,
    ST_FLOAT,
    ST_VECTOR,
    ST_MATRIX,
    ST_ARRAY,
    ST_RUNTIME_ARRAY,
    ST_STRUCT,
    ST_POINTER,
    ST_IMAGE,
    ST_SAMPLER,
    ST_SAMPLED_IMAGE,
    ST_FUNCTION,
};

struct spvs_type
{
    enum spvs_type_kind kind;
    uint32_t id;
    unsigned int width;
    bool is_signed;
    /* The component of a vector, the column of a matrix, the element of an array, the pointee of a pointer,
     * the image of a sampled image, the sampled type of an image. */
    const struct spvs_type *elem;
    /* Components, columns, elements or members. */
    unsigned int count;
    const struct spvs_type **members;
    SpvStorageClass storage_class;
    SpvDim dim;
    unsigned int depth, arrayed, ms, sampled;
    SpvImageFormat format;

    unsigned int leaf_count, scalar_count;
    /* Of a scalar or a vector. */
    enum vsir_data_type data_type;
    unsigned int comps;
    /* What shader model 5 cannot hold, if the type has it. */
    const char *unsupported;
};

#define DECO_LOCATION       0x00000001u
#define DECO_COMPONENT      0x00000002u
#define DECO_BINDING        0x00000004u
#define DECO_SET            0x00000008u
#define DECO_BUILTIN        0x00000010u
#define DECO_OFFSET         0x00000020u
#define DECO_BLOCK          0x00000040u
#define DECO_BUFFER_BLOCK   0x00000080u
#define DECO_ROW_MAJOR      0x00000100u
#define DECO_FLAT           0x00000200u
#define DECO_NOPERSPECTIVE  0x00000400u
#define DECO_CENTROID       0x00000800u
#define DECO_SAMPLE         0x00001000u
#define DECO_PATCH          0x00002000u
#define DECO_NONWRITABLE    0x00004000u
#define DECO_NO_CONTRACTION 0x00008000u
#define DECO_SPEC_ID        0x00010000u
#define DECO_INDEX          0x00020000u
#define DECO_STREAM         0x00040000u
#define DECO_NONUNIFORM     0x00080000u
#define DECO_ARRAY_STRIDE   0x00100000u
#define DECO_MATRIX_STRIDE  0x00200000u
#define DECO_INPUT_ATTACHMENT 0x00400000u

struct spvs_deco
{
    uint32_t flags;
    uint32_t location, component, binding, set, builtin, offset, array_stride, matrix_stride, spec_id, index,
            stream, input_attachment;
};

enum spvs_id_kind
{
    ID_NONE,
    ID_TYPE,
    ID_CONSTANT,
    ID_VARIABLE,
    ID_FUNCTION,
    ID_LABEL,
    ID_EXT_SET,
};

struct spvs_constant
{
    const struct spvs_type *type;
    /* A word for each scalar of the type. */
    uint32_t *words;
    bool undef;
    struct vsir_src_operand *leaves;
};

enum spvs_var_kind
{
    VAR_NONE,
    VAR_SSA,
    VAR_MEMORY,
    VAR_INPUT,
    VAR_CBUFFER,
    VAR_BUFFER,
    VAR_RESOURCE,
    VAR_TGSM,
};

enum spvs_io_kind
{
    IO_ELEMENT,
    IO_REGISTER,
    IO_IGNORED,
};

/* Where a leaf of an input or output variable lives. */
struct spvs_io_leaf
{
    enum spvs_io_kind kind;
    bool patch;
    /* Signature element, register (for an element with several) and first component in the element. */
    unsigned int element, row, comp;
    enum vsir_register_type reg_type;
    int builtin;
    /* The type the register holds; the leaf's own if they agree. */
    enum vsir_data_type reg_data_type;
    unsigned int comps;
    /* A member of a block that the module does not touch. */
    bool unused;
    /* The element is a patch constant; a tessellation factor is one of its registers. */
    bool patch_file, has_row;
};

struct spvs_variable
{
    uint32_t id;
    const struct spvs_type *type;
    SpvStorageClass storage_class;
    uint32_t initializer;
    enum spvs_var_kind kind;
    bool is_output, per_vertex, patch;
    /* An access chain indexes an array or a matrix of it with a value. */
    bool dynamic;
    bool used, written;
    /* The members of its structure that the module reads or writes, and those it writes. */
    uint64_t members_used, members_written;

    unsigned int slot_base;
    /* An output of a tessellation control shader with a value for each control point: the values that
     * the invocations of the fork phase's first pass left, leaf_count for each control point. */
    struct vsir_src_operand *hs_values;
    unsigned int idxtemp;
    bool idxtemp_declared;
    enum vsir_data_type idxtemp_type;

    struct spvs_io_leaf *io;
    unsigned int io_array;

    /* Descriptors. */
    unsigned int set, binding, array_count;
    bool is_uav, has_sampler, has_texture, comparison, counter;
    unsigned int res_id, sampler_id;
    size_t sampler_dcl;
    const struct spvs_type *image_type;
    unsigned int block_size;
};

struct spvs_function
{
    uint32_t id;
    const uint32_t *def, *end;
    const struct spvs_type *return_type;
    unsigned int param_count, param_capacity;
    uint32_t *params;
    bool *param_dynamic, *param_written;
    unsigned int return_count;
    bool reachable, active, counted;
};

struct spvs_id
{
    enum spvs_id_kind kind;
    const uint32_t *def;
    struct spvs_deco deco;
    struct spvs_deco *member_deco;
    unsigned int member_deco_count;
    const char *name;
    union
    {
        struct spvs_type *type;
        struct spvs_constant *constant;
        struct spvs_variable *var;
        struct spvs_function *func;
        unsigned int ext_set;
    } u;
    /* Label of a function being emitted. */
    unsigned int block, end_block, expected_preds;
};

struct spvs_dyn
{
    struct vsir_src_operand index;
    uint32_t leaf_stride, scalar_stride, byte_stride;
    /* The number of elements the index chooses from. */
    uint32_t count;
};

struct spvs_pointer
{
    struct spvs_variable *var;
    const struct spvs_type *type;
    uint32_t leaf, scalar, byte;
    unsigned int dyn_count;
    struct spvs_dyn dyn[SPVS_MAX_DYN];
    /* A component of the vector at the leaf. */
    int comp;
    bool has_dyn_comp;
    struct vsir_src_operand dyn_comp;
    /* Bytes between the components of the vector at the pointer: 4, or the stride of the row-major matrix
     * of a block that the vector is a column of. */
    uint32_t comp_stride;
    /* The layout of the matrices of the block member the pointer is in. */
    bool row_major;
    uint32_t matrix_stride;
    /* The element of a descriptor array. */
    uint32_t res_index;
    bool res_dyn, nonuniform;
    struct vsir_src_operand res_dyn_index;
    /* The vertex of an arrayed input or output. */
    bool has_vertex, vertex_dyn;
    uint32_t vertex;
    struct vsir_src_operand vertex_index;
    /* How far the chain has gone into an arrayed input or a descriptor array. */
    unsigned int outer_done;
};

enum spvs_value_kind
{
    VAL_NONE,
    VAL_LEAVES,
    VAL_POINTER,
    VAL_IMAGE,
    VAL_SAMPLED_IMAGE,
    VAL_SAMPLER,
    VAL_TEXEL_POINTER,
};

struct spvs_value
{
    enum spvs_value_kind kind;
    const struct spvs_type *type;
    struct vsir_src_operand *leaves;
    struct spvs_pointer *ptr, *sampler;
    /* Of a texel pointer: the coordinates. */
    struct vsir_src_operand coord;
};

struct spvs_phi
{
    struct spvs_phi *next, *next_all, *next_pending;
    unsigned int ssa_id, slot, block;
    enum vsir_data_type data_type;
    unsigned int comps;
    struct vsir_src_operand *args;
    unsigned int arg_count;
    bool complete, removed, used, scanned;
    struct vsir_src_operand alias;
    /* Of an OpPhi: its instruction and the leaf of its value. */
    const uint32_t *def;
    unsigned int leaf;
};

struct spvs_block
{
    struct vkd3d_shader_instruction *ins;
    size_t count, capacity;
    unsigned int *preds;
    size_t pred_count, pred_capacity;
    unsigned int expected_preds;
    bool sealed, terminated, started, reachable;
    struct spvs_phi *phis, *incomplete;
};

struct spvs_slot_info
{
    enum vsir_data_type data_type;
    unsigned int comps;
};

struct spvs_def
{
    uint64_t key;
    struct vsir_src_operand *value;
};

struct spvs_chunk
{
    struct spvs_chunk *next;
    size_t used, size;
};

struct spvs_entry_point
{
    SpvExecutionModel model;
    uint32_t function;
    const char *name;
    const uint32_t *interface;
    unsigned int interface_count;
};

struct spvs_resource_dcl
{
    struct spvs_variable *var;
};

struct spvs_parser
{
    struct vkd3d_shader_parser p;
    struct vsir_program *program;
    const struct vkd3d_shader_compile_info *compile_info;
    const struct vkd3d_shader_spirv_source_info *info;
    jmp_buf jmp;
    enum vkd3d_result result;
    bool program_initialised;
    struct spvs_chunk *chunks;

    uint32_t *words;
    size_t word_count;
    uint32_t bound, version;
    struct spvs_id *ids;
    struct spvs_value *values;

    struct spvs_entry_point *entry_points;
    size_t entry_point_count, entry_point_capacity;
    const struct spvs_entry_point *entry;
    const uint32_t **exec_modes;
    size_t exec_mode_count, exec_mode_capacity;
    const uint32_t *first_function;
    uint32_t glsl_set;

    struct spvs_variable **vars;
    size_t var_count, var_capacity;

    enum vkd3d_shader_type type;
    bool flip_y;

    struct spvs_block *blocks;
    size_t block_count, block_capacity;
    unsigned int *order;
    size_t order_count, order_capacity;
    unsigned int cur;
    struct spvs_phi *all_phis;

    struct spvs_slot_info *slots;
    size_t slot_count, slot_capacity;
    struct spvs_def *defs;
    size_t def_count, def_capacity;

    /* The instance of a function being inlined. */
    struct spvs_function *func;
    unsigned int return_block, cont_block, return_slot;
    bool returned;
    struct vsir_src_operand *return_leaves;
    uint32_t cur_label;
    struct spvs_phi *pending_phis;
    /* The result of the instruction is decorated NoContraction. */
    bool precise;
    /* An output of the module is decorated Invariant: its value must be the one every other module computes from
     * the same expression, so no floating-point operation of the module may be contracted or reordered. */
    bool invariant;

    struct vkd3d_shader_instruction *dcls;
    size_t dcl_count, dcl_capacity;
    unsigned int idxtemp_count, tgsm_count;
    unsigned int srv_count, uav_count, cbv_count, sampler_count;
    uint32_t io_regs_declared[VKD3D_BITMAP_SIZE(VSIR_REGISTER_TYPE_COUNT)];

    struct spvs_variable *push_constants;
    /* A tessellation control shader is a hull shader's control point phase, and a fork phase that runs
     * the module once for each control point, for the patch constants. Where the module reads an output
     * of a control point other than the invocation's, the fork phase runs it twice for each: a first
     * pass leaves each control point's outputs (hs_values), the second reads them (hs_second_pass). */
    bool hs_fork, hs_reads_control_points, hs_second_pass;
    unsigned int invocation;
    struct spvs_segment
    {
        enum vkd3d_shader_opcode phase;
        size_t order_start, order_end;
    } segments[2];
    unsigned int segment_count;
    bool draw_parameters_declared;
    unsigned int draw_parameters_id;
    bool draw_arguments_declared;
    unsigned int draw_arguments_id;
    /* Outputs, to write at each return. */
    struct spvs_variable **outputs;
    size_t output_count, output_capacity;
    unsigned int input_vertex_count;
    /* The position input of a pixel shader, for FragCoord and subpass inputs. */
    int frag_coord_element;
    unsigned int depth_mode;
};

static void VKD3D_NORETURN VKD3D_PRINTF_FUNC(3, 4) spvs_fail(struct spvs_parser *p,
        enum vkd3d_shader_error error, const char *format, ...)
{
    char buffer[512];
    va_list args;

    p->result = error == VKD3D_SHADER_ERROR_SPVS_OUT_OF_MEMORY ? VKD3D_ERROR_OUT_OF_MEMORY
            : error == VKD3D_SHADER_ERROR_SPVS_NOT_IMPLEMENTED || error == VKD3D_SHADER_ERROR_SPVS_UNSUPPORTED
            ? VKD3D_ERROR_NOT_IMPLEMENTED : VKD3D_ERROR_INVALID_SHADER;

    va_start(args, format);
    vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);
    vkd3d_shader_parser_error(&p->p, error, "%s", buffer);
    longjmp(p->jmp, 1);
}

#define spvs_invalid(p, ...) spvs_fail(p, VKD3D_SHADER_ERROR_SPVS_INVALID_MODULE, __VA_ARGS__)
#define spvs_todo(p, ...) spvs_fail(p, VKD3D_SHADER_ERROR_SPVS_NOT_IMPLEMENTED, __VA_ARGS__)

static void VKD3D_NORETURN spvs_unsupported(struct spvs_parser *p, const char *feature)
{
    spvs_fail(p, VKD3D_SHADER_ERROR_SPVS_UNSUPPORTED,
            "Translating SPIR-V to shader model 5.0: %s cannot be expressed in shader model 5.0.", feature);
}

static void VKD3D_NORETURN spvs_oom(struct spvs_parser *p)
{
    spvs_fail(p, VKD3D_SHADER_ERROR_SPVS_OUT_OF_MEMORY, "Out of memory.");
}

/* Memory of the parser, released as a whole. */
static void *spvs_alloc(struct spvs_parser *p, size_t size)
{
    struct spvs_chunk *chunk = p->chunks;
    void *ret;

    size = (size + 15) & ~(size_t)15;
    if (!chunk || chunk->size - chunk->used < size)
    {
        size_t chunk_size = max(size + sizeof(*chunk) + 16, (size_t)1 << 18);

        if (!(chunk = vkd3d_malloc(chunk_size)))
            spvs_oom(p);
        chunk->next = p->chunks;
        chunk->used = (sizeof(*chunk) + 15) & ~(size_t)15;
        chunk->size = chunk_size;
        p->chunks = chunk;
    }
    ret = (char *)chunk + chunk->used;
    chunk->used += size;
    memset(ret, 0, size);
    return ret;
}

static void spvs_reserve(struct spvs_parser *p, void **elements, size_t *capacity, size_t count, size_t size)
{
    if (!vkd3d_array_reserve(elements, capacity, count, size))
        spvs_oom(p);
}

static struct spvs_id *spvs_id(struct spvs_parser *p, uint32_t id)
{
    if (!id || id >= p->bound)
        spvs_invalid(p, "Id %u is out of bounds.", id);
    return &p->ids[id];
}

static const struct spvs_type *spvs_type(struct spvs_parser *p, uint32_t id)
{
    struct spvs_id *e = spvs_id(p, id);

    if (e->kind != ID_TYPE)
        spvs_invalid(p, "Id %u is not a type.", id);
    return e->u.type;
}

static struct spvs_constant *spvs_constant(struct spvs_parser *p, uint32_t id)
{
    struct spvs_id *e = spvs_id(p, id);

    if (e->kind != ID_CONSTANT)
        spvs_invalid(p, "Id %u is not a constant.", id);
    return e->u.constant;
}

static bool spvs_is_constant(struct spvs_parser *p, uint32_t id)
{
    return spvs_id(p, id)->kind == ID_CONSTANT;
}

static uint32_t spvs_constant_u32(struct spvs_parser *p, uint32_t id)
{
    struct spvs_constant *c = spvs_constant(p, id);

    if (c->type->kind != ST_INT && c->type->kind != ST_BOOL)
        spvs_invalid(p, "Constant %u is not an integer.", id);
    return c->words[0];
}

static const char *spvs_string(struct spvs_parser *p, const uint32_t *words, unsigned int count,
        unsigned int *word_count)
{
    unsigned int i;

    for (i = 0; i < count; ++i)
    {
        if (!(words[i] & 0xff) || !(words[i] & 0xff00) || !(words[i] & 0xff0000) || !(words[i] & 0xff000000))
        {
            if (word_count)
                *word_count = i + 1;
            return (const char *)words;
        }
    }
    spvs_invalid(p, "A string has no end.");
}

static bool spvs_type_is_scalar(const struct spvs_type *type)
{
    return type->kind == ST_BOOL || type->kind == ST_INT || type->kind == ST_FLOAT;
}

static bool spvs_type_is_numeric(const struct spvs_type *type)
{
    return spvs_type_is_scalar(type) || type->kind == ST_VECTOR;
}

static bool spvs_type_is_opaque(const struct spvs_type *type)
{
    while (type->kind == ST_ARRAY || type->kind == ST_RUNTIME_ARRAY)
        type = type->elem;
    return type->kind == ST_IMAGE || type->kind == ST_SAMPLER || type->kind == ST_SAMPLED_IMAGE;
}

static void spvs_check_type(struct spvs_parser *p, const struct spvs_type *type)
{
    if (type->unsupported)
        spvs_unsupported(p, type->unsupported);
}

static void spvs_parse_type(struct spvs_parser *p, const uint32_t *ins, unsigned int wc)
{
    SpvOp op = ins[0] & 0xffff;
    struct spvs_type *type;
    struct spvs_id *e;
    unsigned int i;

    e = spvs_id(p, ins[1]);
    if (e->kind != ID_NONE)
        spvs_invalid(p, "Id %u is defined twice.", ins[1]);
    type = spvs_alloc(p, sizeof(*type));
    type->id = ins[1];
    type->data_type = VSIR_DATA_UNUSED;

    switch (op)
    {
        case SpvOpTypeVoid:
            type->kind = ST_VOID;
            break;

        case SpvOpTypeBool:
            type->kind = ST_BOOL;
            type->data_type = VSIR_DATA_BOOL;
            type->leaf_count = type->scalar_count = type->comps = 1;
            break;

        case SpvOpTypeInt:
            if (wc < 4)
                spvs_invalid(p, "Invalid integer type.");
            type->kind = ST_INT;
            type->width = ins[2];
            type->is_signed = ins[3];
            type->data_type = type->is_signed ? VSIR_DATA_I32 : VSIR_DATA_U32;
            type->leaf_count = type->scalar_count = type->comps = 1;
            if (type->width == 64)
                type->unsupported = "a 64-bit integer";
            else if (type->width != 32)
                type->unsupported = type->width == 16 ? "a native 16-bit value" : "an 8-bit integer";
            break;

        case SpvOpTypeFloat:
            if (wc < 3)
                spvs_invalid(p, "Invalid floating point type.");
            type->kind = ST_FLOAT;
            type->width = ins[2];
            type->data_type = VSIR_DATA_F32;
            type->leaf_count = type->scalar_count = type->comps = 1;
            if (type->width == 64)
                type->unsupported = "double precision arithmetic";
            else if (type->width != 32)
                type->unsupported = "a native 16-bit value";
            break;

        case SpvOpTypeVector:
            if (wc < 4 || ins[3] < 2 || ins[3] > 4)
                spvs_invalid(p, "Invalid vector type.");
            type->kind = ST_VECTOR;
            type->elem = spvs_type(p, ins[2]);
            if (!spvs_type_is_scalar(type->elem))
                spvs_invalid(p, "A vector type has components that are not scalars.");
            type->count = type->comps = type->scalar_count = ins[3];
            type->leaf_count = 1;
            type->data_type = type->elem->data_type;
            type->unsupported = type->elem->unsupported;
            break;

        case SpvOpTypeMatrix:
            if (wc < 4 || ins[3] < 2 || ins[3] > 4)
                spvs_invalid(p, "Invalid matrix type.");
            type->kind = ST_MATRIX;
            type->elem = spvs_type(p, ins[2]);
            if (type->elem->kind != ST_VECTOR)
                spvs_invalid(p, "A matrix type has columns that are not vectors.");
            type->count = type->leaf_count = ins[3];
            type->scalar_count = type->count * type->elem->count;
            type->data_type = type->elem->data_type;
            type->unsupported = type->elem->unsupported;
            break;

        case SpvOpTypeArray:
            if (wc < 4)
                spvs_invalid(p, "Invalid array type.");
            type->kind = ST_ARRAY;
            type->elem = spvs_type(p, ins[2]);
            type->count = spvs_constant_u32(p, ins[3]);
            if (type->count > 0x1000000 || (uint64_t)type->count * type->elem->scalar_count > 0x4000000)
                spvs_invalid(p, "An array type is too large.");
            type->leaf_count = type->count * type->elem->leaf_count;
            type->scalar_count = type->count * type->elem->scalar_count;
            type->unsupported = type->elem->unsupported;
            break;

        case SpvOpTypeRuntimeArray:
            type->kind = ST_RUNTIME_ARRAY;
            type->elem = spvs_type(p, ins[2]);
            type->unsupported = type->elem->unsupported;
            break;

        case SpvOpTypeStruct:
            type->kind = ST_STRUCT;
            type->count = wc - 2;
            type->members = spvs_alloc(p, max(type->count, 1) * sizeof(*type->members));
            for (i = 0; i < type->count; ++i)
            {
                type->members[i] = spvs_type(p, ins[2 + i]);
                type->leaf_count += type->members[i]->leaf_count;
                type->scalar_count += type->members[i]->scalar_count;
                if (type->members[i]->unsupported)
                    type->unsupported = type->members[i]->unsupported;
            }
            break;

        case SpvOpTypePointer:
            if (wc < 4)
                spvs_invalid(p, "Invalid pointer type.");
            type->kind = ST_POINTER;
            type->storage_class = ins[2];
            type->elem = spvs_type(p, ins[3]);
            break;

        case SpvOpTypeImage:
            if (wc < 9)
                spvs_invalid(p, "Invalid image type.");
            type->kind = ST_IMAGE;
            type->elem = spvs_type(p, ins[2]);
            type->dim = ins[3];
            type->depth = ins[4];
            type->arrayed = ins[5];
            type->ms = ins[6];
            type->sampled = ins[7];
            type->format = ins[8];
            break;

        case SpvOpTypeSampler:
            type->kind = ST_SAMPLER;
            break;

        case SpvOpTypeSampledImage:
            type->kind = ST_SAMPLED_IMAGE;
            type->elem = spvs_type(p, ins[2]);
            if (type->elem->kind != ST_IMAGE)
                spvs_invalid(p, "A sampled image type is not of an image.");
            break;

        case SpvOpTypeFunction:
            type->kind = ST_FUNCTION;
            type->elem = spvs_type(p, ins[2]);
            break;

        default:
            spvs_todo(p, "Type instruction %u is not implemented.", op);
    }

    e->kind = ID_TYPE;
    e->def = ins;
    e->u.type = type;
}

static void spvs_parse_decoration(struct spvs_parser *p, struct spvs_deco *deco, const uint32_t *ins,
        unsigned int count)
{
    uint32_t value = count > 1 ? ins[1] : 0;

    switch (ins[0])
    {
        case SpvDecorationLocation:
            deco->flags |= DECO_LOCATION;
            deco->location = value;
            break;
        case SpvDecorationComponent:
            deco->flags |= DECO_COMPONENT;
            deco->component = value;
            break;
        case SpvDecorationBinding:
            deco->flags |= DECO_BINDING;
            deco->binding = value;
            break;
        case SpvDecorationDescriptorSet:
            deco->flags |= DECO_SET;
            deco->set = value;
            break;
        case SpvDecorationBuiltIn:
            deco->flags |= DECO_BUILTIN;
            deco->builtin = value;
            break;
        case SpvDecorationOffset:
            deco->flags |= DECO_OFFSET;
            deco->offset = value;
            break;
        case SpvDecorationArrayStride:
            deco->flags |= DECO_ARRAY_STRIDE;
            deco->array_stride = value;
            break;
        case SpvDecorationMatrixStride:
            deco->flags |= DECO_MATRIX_STRIDE;
            deco->matrix_stride = value;
            break;
        case SpvDecorationSpecId:
            deco->flags |= DECO_SPEC_ID;
            deco->spec_id = value;
            break;
        case SpvDecorationIndex:
            deco->flags |= DECO_INDEX;
            deco->index = value;
            break;
        case SpvDecorationStream:
            deco->flags |= DECO_STREAM;
            deco->stream = value;
            break;
        case SpvDecorationInputAttachmentIndex:
            deco->flags |= DECO_INPUT_ATTACHMENT;
            deco->input_attachment = value;
            break;
        case SpvDecorationBlock:
            deco->flags |= DECO_BLOCK;
            break;
        case SpvDecorationBufferBlock:
            deco->flags |= DECO_BUFFER_BLOCK;
            break;
        case SpvDecorationRowMajor:
            deco->flags |= DECO_ROW_MAJOR;
            break;
        case SpvDecorationFlat:
            deco->flags |= DECO_FLAT;
            break;
        case SpvDecorationNoPerspective:
            deco->flags |= DECO_NOPERSPECTIVE;
            break;
        case SpvDecorationCentroid:
            deco->flags |= DECO_CENTROID;
            break;
        case SpvDecorationSample:
            deco->flags |= DECO_SAMPLE;
            break;
        case SpvDecorationPatch:
            deco->flags |= DECO_PATCH;
            break;
        case SpvDecorationNonWritable:
            deco->flags |= DECO_NONWRITABLE;
            break;
        case SpvDecorationNoContraction:
            deco->flags |= DECO_NO_CONTRACTION;
            break;
        case SpvDecorationInvariant:
            p->invariant = true;
            break;
        case SpvDecorationNonUniform:
            deco->flags |= DECO_NONUNIFORM;
            break;
        default:
            break;
    }
}

static void spvs_merge_deco(struct spvs_deco *dst, const struct spvs_deco *src)
{
    uint32_t flags = dst->flags | src->flags;

#define MERGE(flag, field) if (src->flags & flag) dst->field = src->field
    MERGE(DECO_LOCATION, location);
    MERGE(DECO_COMPONENT, component);
    MERGE(DECO_BINDING, binding);
    MERGE(DECO_SET, set);
    MERGE(DECO_BUILTIN, builtin);
    MERGE(DECO_OFFSET, offset);
    MERGE(DECO_ARRAY_STRIDE, array_stride);
    MERGE(DECO_MATRIX_STRIDE, matrix_stride);
    MERGE(DECO_SPEC_ID, spec_id);
    MERGE(DECO_INDEX, index);
    MERGE(DECO_STREAM, stream);
    MERGE(DECO_INPUT_ATTACHMENT, input_attachment);
#undef MERGE
    dst->flags = flags;
}

static struct spvs_deco *spvs_member_deco(struct spvs_parser *p, uint32_t id, unsigned int member)
{
    struct spvs_id *e = spvs_id(p, id);

    if (member >= 0x10000)
        spvs_invalid(p, "Member %u is out of bounds.", member);
    if (member >= e->member_deco_count)
    {
        unsigned int count = max(member + 1, e->member_deco_count * 2);
        struct spvs_deco *decos = spvs_alloc(p, count * sizeof(*decos));

        if (e->member_deco_count)
            memcpy(decos, e->member_deco, e->member_deco_count * sizeof(*decos));
        e->member_deco = decos;
        e->member_deco_count = count;
    }
    return &e->member_deco[member];
}

static const struct spvs_deco *spvs_get_member_deco(struct spvs_parser *p, const struct spvs_type *type,
        unsigned int member)
{
    static const struct spvs_deco none;
    struct spvs_id *e = spvs_id(p, type->id);

    return member < e->member_deco_count ? &e->member_deco[member] : &none;
}

static bool spvs_specialization(struct spvs_parser *p, const struct spvs_deco *deco, uint32_t *value)
{
    unsigned int i;

    if (!(deco->flags & DECO_SPEC_ID) || !p->info)
        return false;
    for (i = 0; i < p->info->specialization_constant_count; ++i)
    {
        if (p->info->specialization_constants[i].id == deco->spec_id)
        {
            *value = p->info->specialization_constants[i].value;
            return true;
        }
    }
    return false;
}

static uint32_t spvs_float_bits(float f)
{
    union {float f; uint32_t u;} u = {f};
    return u.u;
}

static float spvs_bits_float(uint32_t v)
{
    union {uint32_t u; float f;} u = {v};
    return u.f;
}

static uint32_t spvs_fold_scalar(struct spvs_parser *p, SpvOp op, const struct spvs_type *type,
        const struct spvs_type *src_type, uint32_t a, uint32_t b, uint32_t c)
{
    switch (op)
    {
        case SpvOpSConvert:
        case SpvOpUConvert:
        case SpvOpFConvert:
        case SpvOpBitcast:
        case SpvOpCopyObject:
            return a;
        case SpvOpSNegate: return -a;
        case SpvOpNot: return ~a;
        case SpvOpIAdd: return a + b;
        case SpvOpISub: return a - b;
        case SpvOpIMul: return a * b;
        case SpvOpUDiv: return b ? a / b : 0;
        case SpvOpUMod: return b ? a % b : 0;
        case SpvOpSDiv:
            return b && !((int32_t)a == INT_MIN && (int32_t)b == -1) ? (int32_t)a / (int32_t)b : 0;
        case SpvOpSRem:
            return b && (int32_t)b != -1 ? (int32_t)a % (int32_t)b : 0;
        case SpvOpSMod:
        {
            int32_t r;

            if (!b || (int32_t)b == -1)
                return 0;
            r = (int32_t)a % (int32_t)b;
            if (r && ((r ^ (int32_t)b) < 0))
                r += (int32_t)b;
            return r;
        }
        case SpvOpShiftRightLogical: return a >> (b & 31);
        case SpvOpShiftRightArithmetic: return (int32_t)a >> (b & 31);
        case SpvOpShiftLeftLogical: return a << (b & 31);
        case SpvOpBitwiseOr: return a | b;
        case SpvOpBitwiseXor: return a ^ b;
        case SpvOpBitwiseAnd: return a & b;
        case SpvOpLogicalOr: return a || b;
        case SpvOpLogicalAnd: return a && b;
        case SpvOpLogicalNot: return !a;
        case SpvOpLogicalEqual: return !a == !b;
        case SpvOpLogicalNotEqual: return !a != !b;
        case SpvOpSelect: return a ? b : c;
        case SpvOpIEqual: return a == b;
        case SpvOpINotEqual: return a != b;
        case SpvOpULessThan: return a < b;
        case SpvOpSLessThan: return (int32_t)a < (int32_t)b;
        case SpvOpUGreaterThan: return a > b;
        case SpvOpSGreaterThan: return (int32_t)a > (int32_t)b;
        case SpvOpULessThanEqual: return a <= b;
        case SpvOpSLessThanEqual: return (int32_t)a <= (int32_t)b;
        case SpvOpUGreaterThanEqual: return a >= b;
        case SpvOpSGreaterThanEqual: return (int32_t)a >= (int32_t)b;
        case SpvOpConvertFToS: return (int32_t)spvs_bits_float(a);
        case SpvOpConvertFToU: return (uint32_t)spvs_bits_float(a);
        case SpvOpConvertSToF: return spvs_float_bits((float)(int32_t)a);
        case SpvOpConvertUToF: return spvs_float_bits((float)a);
        case SpvOpFNegate: return a ^ 0x80000000u;
        case SpvOpFAdd: return spvs_float_bits(spvs_bits_float(a) + spvs_bits_float(b));
        case SpvOpFSub: return spvs_float_bits(spvs_bits_float(a) - spvs_bits_float(b));
        case SpvOpFMul: return spvs_float_bits(spvs_bits_float(a) * spvs_bits_float(b));
        case SpvOpFDiv: return spvs_float_bits(spvs_bits_float(a) / spvs_bits_float(b));
        case SpvOpQuantizeToF16: return a;
        default:
            spvs_todo(p, "OpSpecConstantOp with opcode %u is not implemented.", op);
    }
}

/* The scalars a composite member starts at. */
static unsigned int spvs_member_scalar_offset(struct spvs_parser *p, const struct spvs_type **type,
        uint32_t index)
{
    const struct spvs_type *t = *type;
    unsigned int offset = 0, i;

    switch (t->kind)
    {
        case ST_VECTOR:
        case ST_MATRIX:
        case ST_ARRAY:
            if (index >= t->count)
                spvs_invalid(p, "Index %u is out of the bounds of a composite.", index);
            *type = t->elem;
            return index * t->elem->scalar_count;

        case ST_STRUCT:
            if (index >= t->count)
                spvs_invalid(p, "Member %u is out of the bounds of a structure.", index);
            for (i = 0; i < index; ++i)
                offset += t->members[i]->scalar_count;
            *type = t->members[index];
            return offset;

        default:
            spvs_invalid(p, "An index goes into a type that is not a composite.");
    }
}

static void spvs_parse_constant(struct spvs_parser *p, const uint32_t *ins, unsigned int wc)
{
    SpvOp op = ins[0] & 0xffff;
    const struct spvs_type *type, *t;
    struct spvs_constant *c, *src;
    unsigned int i, j, offset;
    struct spvs_id *e;
    uint32_t value;

    if (wc < 3)
        spvs_invalid(p, "Invalid constant.");
    type = spvs_type(p, ins[1]);
    e = spvs_id(p, ins[2]);
    if (e->kind != ID_NONE)
        spvs_invalid(p, "Id %u is defined twice.", ins[2]);
    if (spvs_type_is_opaque(type) || type->kind == ST_POINTER || type->kind == ST_RUNTIME_ARRAY)
        spvs_todo(p, "A constant of an opaque or pointer type is not implemented.");
    c = spvs_alloc(p, sizeof(*c));
    c->type = type;
    c->words = spvs_alloc(p, max(type->scalar_count, 1) * sizeof(*c->words));

    switch (op)
    {
        case SpvOpConstantTrue:
        case SpvOpSpecConstantTrue:
        case SpvOpConstantFalse:
        case SpvOpSpecConstantFalse:
            c->words[0] = op == SpvOpConstantTrue || op == SpvOpSpecConstantTrue;
            if ((op == SpvOpSpecConstantTrue || op == SpvOpSpecConstantFalse)
                    && spvs_specialization(p, &e->deco, &value))
                c->words[0] = !!value;
            break;

        case SpvOpConstant:
        case SpvOpSpecConstant:
            if (wc < 4 || !spvs_type_is_scalar(type))
                spvs_invalid(p, "Invalid scalar constant.");
            c->words[0] = ins[3];
            if (op == SpvOpSpecConstant && spvs_specialization(p, &e->deco, &value))
                c->words[0] = value;
            break;

        case SpvOpConstantNull:
            break;

        case SpvOpUndef:
            c->undef = true;
            break;

        case SpvOpConstantComposite:
        case SpvOpSpecConstantComposite:
            for (i = 3, offset = 0; i < wc; ++i)
            {
                src = spvs_constant(p, ins[i]);
                if (offset + src->type->scalar_count > type->scalar_count)
                    spvs_invalid(p, "A composite constant has too many constituents.");
                memcpy(&c->words[offset], src->words, src->type->scalar_count * sizeof(*c->words));
                offset += src->type->scalar_count;
            }
            if (offset != type->scalar_count)
                spvs_invalid(p, "A composite constant has too few constituents.");
            break;

        case SpvOpSpecConstantOp:
        {
            struct spvs_constant *a, *b = NULL, *d = NULL;
            SpvOp sub;

            if (wc < 5)
                spvs_invalid(p, "Invalid OpSpecConstantOp.");
            sub = ins[3];
            a = spvs_constant(p, ins[4]);
            switch (sub)
            {
                case SpvOpVectorShuffle:
                    if (wc < 6)
                        spvs_invalid(p, "Invalid OpSpecConstantOp.");
                    b = spvs_constant(p, ins[5]);
                    for (i = 6; i < wc && i - 6 < type->scalar_count; ++i)
                    {
                        if (ins[i] == ~0u)
                            continue;
                        if (ins[i] < a->type->scalar_count)
                            c->words[i - 6] = a->words[ins[i]];
                        else if (ins[i] - a->type->scalar_count < b->type->scalar_count)
                            c->words[i - 6] = b->words[ins[i] - a->type->scalar_count];
                        else
                            spvs_invalid(p, "A vector shuffle selects a component that does not exist.");
                    }
                    break;

                case SpvOpCompositeExtract:
                    for (i = 5, offset = 0, t = a->type; i < wc; ++i)
                        offset += spvs_member_scalar_offset(p, &t, ins[i]);
                    if (t->scalar_count != type->scalar_count)
                        spvs_invalid(p, "A composite extraction has the wrong type.");
                    memcpy(c->words, &a->words[offset], type->scalar_count * sizeof(*c->words));
                    break;

                case SpvOpCompositeInsert:
                    if (wc < 6)
                        spvs_invalid(p, "Invalid OpSpecConstantOp.");
                    b = spvs_constant(p, ins[5]);
                    if (b->type->scalar_count != type->scalar_count)
                        spvs_invalid(p, "A composite insertion has the wrong type.");
                    memcpy(c->words, b->words, type->scalar_count * sizeof(*c->words));
                    for (i = 6, offset = 0, t = b->type; i < wc; ++i)
                        offset += spvs_member_scalar_offset(p, &t, ins[i]);
                    if (t->scalar_count != a->type->scalar_count)
                        spvs_invalid(p, "A composite insertion has the wrong type.");
                    memcpy(&c->words[offset], a->words, t->scalar_count * sizeof(*c->words));
                    break;

                default:
                    if (wc > 5)
                        b = spvs_constant(p, ins[5]);
                    if (wc > 6)
                        d = spvs_constant(p, ins[6]);
                    if (!spvs_type_is_numeric(type))
                        spvs_invalid(p, "OpSpecConstantOp has a result that is not a scalar or a vector.");
                    for (i = 0; i < type->scalar_count; ++i)
                    {
                        j = a->type->scalar_count > 1 ? i : 0;
                        c->words[i] = spvs_fold_scalar(p, sub, type, a->type,
                                a->words[min(j, a->type->scalar_count - 1)],
                                b ? b->words[min(i, b->type->scalar_count - 1)] : 0,
                                d ? d->words[min(i, d->type->scalar_count - 1)] : 0);
                    }
                    break;
            }
            break;
        }

        default:
            spvs_todo(p, "Constant instruction %u is not implemented.", op);
    }

    e->kind = ID_CONSTANT;
    e->def = ins;
    e->u.constant = c;
}

static void spvs_parse_variable(struct spvs_parser *p, const uint32_t *ins, unsigned int wc)
{
    const struct spvs_type *type;
    struct spvs_variable *var;
    struct spvs_id *e;

    if (wc < 4)
        spvs_invalid(p, "Invalid variable.");
    type = spvs_type(p, ins[1]);
    if (type->kind != ST_POINTER)
        spvs_invalid(p, "The type of variable %u is not a pointer.", ins[2]);
    e = spvs_id(p, ins[2]);
    if (e->kind != ID_NONE)
        spvs_invalid(p, "Id %u is defined twice.", ins[2]);
    var = spvs_alloc(p, sizeof(*var));
    var->id = ins[2];
    var->type = type->elem;
    var->storage_class = ins[3];
    var->initializer = wc > 4 ? ins[4] : 0;
    var->slot_base = SPVS_NO_SLOT;
    e->kind = ID_VARIABLE;
    e->def = ins;
    e->u.var = var;
    spvs_reserve(p, (void **)&p->vars, &p->var_capacity, p->var_count + 1, sizeof(*p->vars));
    p->vars[p->var_count++] = var;
}

/* The module's instructions outside functions, and where each function is. */
static void spvs_parse_module(struct spvs_parser *p)
{
    const uint32_t *ins = p->words + 5, *end = p->words + p->word_count;
    struct spvs_function *func = NULL;
    struct spvs_entry_point *entry;
    unsigned int wc, i, len;
    struct spvs_id *e;
    SpvOp op;

    for (; ins < end; ins += wc)
    {
        wc = ins[0] >> 16;
        op = ins[0] & 0xffff;
        if (!wc || wc > (size_t)(end - ins))
            spvs_invalid(p, "An instruction has an invalid length.");

        if (func)
        {
            switch (op)
            {
                case SpvOpFunctionParameter:
                    if (wc < 3)
                        spvs_invalid(p, "Invalid function parameter.");
                    spvs_id(p, ins[2]);
                    if (func->param_count >= func->param_capacity)
                        spvs_invalid(p, "A function has more parameters than its type.");
                    func->params[func->param_count++] = ins[2];
                    break;
                case SpvOpLabel:
                    if (wc < 2)
                        spvs_invalid(p, "Invalid label.");
                    e = spvs_id(p, ins[1]);
                    if (e->kind != ID_NONE)
                        spvs_invalid(p, "Id %u is defined twice.", ins[1]);
                    e->kind = ID_LABEL;
                    e->def = ins;
                    break;
                case SpvOpReturn:
                case SpvOpReturnValue:
                    ++func->return_count;
                    break;
                case SpvOpFunctionEnd:
                    func->end = ins;
                    func = NULL;
                    break;
                case SpvOpFunction:
                    spvs_invalid(p, "A function starts inside a function.");
                default:
                    break;
            }
            continue;
        }

        switch (op)
        {
            case SpvOpCapability:
            case SpvOpExtension:
            case SpvOpMemoryModel:
            case SpvOpSource:
            case SpvOpSourceContinued:
            case SpvOpSourceExtension:
            case SpvOpString:
            case SpvOpMemberName:
            case SpvOpModuleProcessed:
            case SpvOpLine:
            case SpvOpNoLine:
            case SpvOpNop:
            case SpvOpDecorationGroup:
            case SpvOpDecorateString:
            case SpvOpMemberDecorateString:
            case SpvOpDecorateId:
            case SpvOpTypeForwardPointer:
                break;

            case SpvOpName:
                if (wc >= 3 && ins[1] && ins[1] < p->bound)
                    p->ids[ins[1]].name = spvs_string(p, &ins[2], wc - 2, NULL);
                break;

            case SpvOpExtInstImport:
                if (wc < 3)
                    spvs_invalid(p, "Invalid OpExtInstImport.");
                e = spvs_id(p, ins[1]);
                e->kind = ID_EXT_SET;
                e->u.ext_set = !strcmp(spvs_string(p, &ins[2], wc - 2, NULL), "GLSL.std.450");
                break;

            case SpvOpEntryPoint:
                if (wc < 4)
                    spvs_invalid(p, "Invalid entry point.");
                spvs_reserve(p, (void **)&p->entry_points, &p->entry_point_capacity,
                        p->entry_point_count + 1, sizeof(*p->entry_points));
                entry = &p->entry_points[p->entry_point_count++];
                entry->model = ins[1];
                entry->function = ins[2];
                entry->name = spvs_string(p, &ins[3], wc - 3, &len);
                entry->interface = &ins[3 + len];
                entry->interface_count = wc - 3 - len;
                break;

            case SpvOpExecutionMode:
            case SpvOpExecutionModeId:
                if (wc < 3)
                    spvs_invalid(p, "Invalid execution mode.");
                spvs_reserve(p, (void **)&p->exec_modes, &p->exec_mode_capacity,
                        p->exec_mode_count + 1, sizeof(*p->exec_modes));
                p->exec_modes[p->exec_mode_count++] = ins;
                break;

            case SpvOpDecorate:
                if (wc < 3)
                    spvs_invalid(p, "Invalid decoration.");
                spvs_parse_decoration(p, &spvs_id(p, ins[1])->deco, &ins[2], wc - 2);
                break;

            case SpvOpMemberDecorate:
                if (wc < 4)
                    spvs_invalid(p, "Invalid member decoration.");
                spvs_parse_decoration(p, spvs_member_deco(p, ins[1], ins[2]), &ins[3], wc - 3);
                break;

            case SpvOpGroupDecorate:
                for (i = 2; i < wc; ++i)
                    spvs_merge_deco(&spvs_id(p, ins[i])->deco, &spvs_id(p, ins[1])->deco);
                break;

            case SpvOpGroupMemberDecorate:
                for (i = 2; i + 1 < wc; i += 2)
                    spvs_merge_deco(spvs_member_deco(p, ins[i], ins[i + 1]), &spvs_id(p, ins[1])->deco);
                break;

            case SpvOpTypeVoid:
            case SpvOpTypeBool:
            case SpvOpTypeInt:
            case SpvOpTypeFloat:
            case SpvOpTypeVector:
            case SpvOpTypeMatrix:
            case SpvOpTypeImage:
            case SpvOpTypeSampler:
            case SpvOpTypeSampledImage:
            case SpvOpTypeArray:
            case SpvOpTypeRuntimeArray:
            case SpvOpTypeStruct:
            case SpvOpTypePointer:
            case SpvOpTypeFunction:
                if (wc < 2)
                    spvs_invalid(p, "Invalid type.");
                spvs_parse_type(p, ins, wc);
                break;

            case SpvOpConstantTrue:
            case SpvOpConstantFalse:
            case SpvOpConstant:
            case SpvOpConstantComposite:
            case SpvOpConstantNull:
            case SpvOpSpecConstantTrue:
            case SpvOpSpecConstantFalse:
            case SpvOpSpecConstant:
            case SpvOpSpecConstantComposite:
            case SpvOpSpecConstantOp:
            case SpvOpUndef:
                spvs_parse_constant(p, ins, wc);
                break;

            case SpvOpVariable:
                spvs_parse_variable(p, ins, wc);
                break;

            case SpvOpFunction:
                if (wc < 5)
                    spvs_invalid(p, "Invalid function.");
                e = spvs_id(p, ins[2]);
                if (e->kind != ID_NONE)
                    spvs_invalid(p, "Id %u is defined twice.", ins[2]);
                func = spvs_alloc(p, sizeof(*func));
                func->id = ins[2];
                func->def = ins;
                func->return_type = spvs_type(p, ins[1]);
                i = (spvs_id(p, ins[4])->def[0] >> 16);
                i = i > 3 ? i - 3 : 0;
                func->param_capacity = i;
                func->params = spvs_alloc(p, max(i, 1) * sizeof(*func->params));
                func->param_dynamic = spvs_alloc(p, max(i, 1) * sizeof(*func->param_dynamic));
                func->param_written = spvs_alloc(p, max(i, 1) * sizeof(*func->param_written));
                if (spvs_type(p, ins[4])->kind != ST_FUNCTION)
                    spvs_invalid(p, "The type of function %u is not a function type.", ins[2]);
                e->kind = ID_FUNCTION;
                e->def = ins;
                e->u.func = func;
                if (!p->first_function)
                    p->first_function = ins;
                break;

            case SpvOpExtInst:
                /* Of a non-semantic set. */
                break;

            default:
                spvs_todo(p, "Instruction %u outside a function is not implemented.", op);
        }
    }
    if (func)
        spvs_invalid(p, "A function has no end.");
}

/* Blocks and instructions. */

static unsigned int spvs_new_block(struct spvs_parser *p, unsigned int expected_preds)
{
    struct spvs_block *block;

    spvs_reserve(p, (void **)&p->blocks, &p->block_capacity, p->block_count + 1, sizeof(*p->blocks));
    block = &p->blocks[p->block_count];
    memset(block, 0, sizeof(*block));
    block->expected_preds = expected_preds;
    return p->block_count++;
}

static void spvs_seal_block(struct spvs_parser *p, unsigned int block);

/* Instructions go to the block from here on. */
static void spvs_start_block(struct spvs_parser *p, unsigned int block)
{
    struct spvs_block *b = &p->blocks[block];

    if (b->started)
        spvs_invalid(p, "A block is defined twice.");
    b->started = true;
    spvs_reserve(p, (void **)&p->order, &p->order_capacity, p->order_count + 1, sizeof(*p->order));
    p->order[p->order_count++] = block;
    p->cur = block;
    if (!b->sealed && b->pred_count >= b->expected_preds)
        spvs_seal_block(p, block);
}

static struct vkd3d_shader_instruction *spvs_ins(struct spvs_parser *p, enum vkd3d_shader_opcode opcode,
        unsigned int dst_count, unsigned int src_count)
{
    struct spvs_block *b = &p->blocks[p->cur];
    struct vkd3d_shader_instruction *ins;

    if (b->terminated)
        spvs_invalid(p, "An instruction follows the end of its block.");
    spvs_reserve(p, (void **)&b->ins, &b->capacity, b->count + 1, sizeof(*b->ins));
    ins = &b->ins[b->count++];
    if (!vsir_instruction_init_with_params(p->program, ins, &p->p.location, opcode, dst_count, src_count))
        spvs_oom(p);
    return ins;
}

static struct vkd3d_shader_instruction *spvs_dcl(struct spvs_parser *p, enum vkd3d_shader_opcode opcode)
{
    struct vkd3d_shader_instruction *ins;

    spvs_reserve(p, (void **)&p->dcls, &p->dcl_capacity, p->dcl_count + 1, sizeof(*p->dcls));
    ins = &p->dcls[p->dcl_count++];
    vsir_instruction_init(ins, &p->p.location, opcode);
    return ins;
}

static void spvs_add_pred(struct spvs_parser *p, unsigned int block, unsigned int pred)
{
    struct spvs_block *b = &p->blocks[block];
    size_t i;

    for (i = 0; i < b->pred_count; ++i)
        if (b->preds[i] == pred)
            return;
    spvs_reserve(p, (void **)&b->preds, &b->pred_capacity, b->pred_count + 1, sizeof(*b->preds));
    b->preds[b->pred_count++] = pred;
}

/* Leaves. */

static uint32_t spvs_swizzle(unsigned int comps)
{
    switch (comps)
    {
        case 1: return VKD3D_SHADER_SWIZZLE(X, X, X, X);
        case 2: return VKD3D_SHADER_SWIZZLE(X, Y, Y, Y);
        case 3: return VKD3D_SHADER_SWIZZLE(X, Y, Z, Z);
        default: return VKD3D_SHADER_NO_SWIZZLE;
    }
}

static struct vsir_src_operand spvs_const_vec(enum vsir_data_type data_type, unsigned int comps,
        const uint32_t *values)
{
    struct vsir_src_operand src;
    unsigned int i;

    vsir_src_operand_init(&src, VSIR_REGISTER_IMMCONST, data_type, 0);
    if (comps > 1)
    {
        src.reg.dimension = VSIR_DIMENSION_VEC4;
        src.swizzle = VKD3D_SHADER_NO_SWIZZLE;
    }
    else
    {
        src.reg.dimension = VSIR_DIMENSION_SCALAR;
        src.swizzle = 0;
    }
    for (i = 0; i < VKD3D_VEC4_SIZE; ++i)
        src.reg.u.immconst_u32[i] = comps > 1 ? values[min(i, comps - 1)] : (i ? 0 : values[0]);
    return src;
}

static struct vsir_src_operand spvs_const(enum vsir_data_type data_type, uint32_t value)
{
    return spvs_const_vec(data_type, 1, &value);
}

static struct vsir_src_operand spvs_u32(uint32_t value)
{
    return spvs_const(VSIR_DATA_U32, value);
}

static struct vsir_src_operand spvs_i32(int32_t value)
{
    return spvs_const(VSIR_DATA_I32, value);
}

static struct vsir_src_operand spvs_f32(float value)
{
    return spvs_const(VSIR_DATA_F32, spvs_float_bits(value));
}

static struct vsir_src_operand spvs_undef(enum vsir_data_type data_type, unsigned int comps)
{
    struct vsir_src_operand src;

    vsir_src_operand_init(&src, VSIR_REGISTER_UNDEF, data_type, 0);
    src.reg.dimension = comps > 1 ? VSIR_DIMENSION_VEC4 : VSIR_DIMENSION_SCALAR;
    src.swizzle = comps > 1 ? VKD3D_SHADER_NO_SWIZZLE : 0;
    return src;
}

static struct vsir_src_operand spvs_ssa(unsigned int id, enum vsir_data_type data_type, unsigned int comps)
{
    struct vsir_src_operand src;

    vsir_src_operand_init(&src, VSIR_REGISTER_SSA, data_type, 1);
    src.reg.idx[0].offset = id;
    src.reg.dimension = comps > 1 ? VSIR_DIMENSION_VEC4 : VSIR_DIMENSION_SCALAR;
    src.swizzle = comps > 1 ? spvs_swizzle(comps) : 0;
    return src;
}

static void spvs_ssa_dst(struct vsir_dst_operand *dst, unsigned int id, enum vsir_data_type data_type,
        unsigned int comps)
{
    vsir_dst_operand_init(dst, VSIR_REGISTER_SSA, data_type, 1);
    dst->reg.idx[0].offset = id;
    dst->reg.dimension = comps > 1 ? VSIR_DIMENSION_VEC4 : VSIR_DIMENSION_SCALAR;
    dst->write_mask = comps > 1 ? (1u << comps) - 1 : VKD3DSP_WRITEMASK_0;
}

static bool spvs_leaf_is_const(const struct vsir_src_operand *leaf)
{
    return leaf->reg.type == VSIR_REGISTER_IMMCONST;
}

/* The components sel[0..count - 1] of a leaf. */
static struct vsir_src_operand spvs_select(const struct vsir_src_operand *leaf, unsigned int count,
        const unsigned int *sel)
{
    struct vsir_src_operand src = *leaf;
    unsigned int i, c;

    if (leaf->reg.type == VSIR_REGISTER_IMMCONST)
    {
        uint32_t values[VKD3D_VEC4_SIZE];

        for (i = 0; i < count; ++i)
            values[i] = leaf->reg.dimension == VSIR_DIMENSION_VEC4 ? leaf->reg.u.immconst_u32[sel[i]]
                    : leaf->reg.u.immconst_u32[0];
        return spvs_const_vec(leaf->reg.data_type, count, values);
    }
    if (leaf->reg.type == VSIR_REGISTER_UNDEF)
        return spvs_undef(leaf->reg.data_type, count);
    if (leaf->reg.dimension != VSIR_DIMENSION_VEC4)
        return src;
    src.swizzle = 0;
    for (i = 0; i < VKD3D_VEC4_SIZE; ++i)
    {
        c = sel[min(i, count - 1)];
        vsir_swizzle_set_component(&src.swizzle, i, vsir_swizzle_get_component(leaf->swizzle, c));
    }
    return src;
}

static struct vsir_src_operand spvs_comp(const struct vsir_src_operand *leaf, unsigned int comp)
{
    return spvs_select(leaf, 1, &comp);
}

/* A scalar as a vector of its copies. */
static struct vsir_src_operand spvs_splat(const struct vsir_src_operand *leaf, unsigned int comps)
{
    static const unsigned int sel[VKD3D_VEC4_SIZE];

    return spvs_select(leaf, comps, sel);
}

static struct vsir_src_operand spvs_splat_value(struct vsir_src_operand leaf, unsigned int comps)
{
    return spvs_splat(&leaf, comps);
}

static struct vsir_src_operand spvs_typed(struct vsir_src_operand src, enum vsir_data_type data_type)
{
    src.reg.data_type = data_type;
    return src;
}

static struct vsir_src_operand spvs_neg(struct vsir_src_operand src)
{
    if (src.reg.type == VSIR_REGISTER_IMMCONST)
    {
        unsigned int i;

        for (i = 0; i < VKD3D_VEC4_SIZE; ++i)
            src.reg.u.immconst_u32[i] ^= 0x80000000u;
        return src;
    }
    switch (src.modifiers)
    {
        case VKD3DSPSM_NONE: src.modifiers = VKD3DSPSM_NEG; break;
        case VKD3DSPSM_NEG: src.modifiers = VKD3DSPSM_NONE; break;
        case VKD3DSPSM_ABS: src.modifiers = VKD3DSPSM_ABSNEG; break;
        case VKD3DSPSM_ABSNEG: src.modifiers = VKD3DSPSM_ABS; break;
        default: break;
    }
    return src;
}

static struct vsir_src_operand spvs_abs(struct vsir_src_operand src)
{
    if (src.reg.type == VSIR_REGISTER_IMMCONST)
    {
        unsigned int i;

        for (i = 0; i < VKD3D_VEC4_SIZE; ++i)
            src.reg.u.immconst_u32[i] &= 0x7fffffffu;
        return src;
    }
    src.modifiers = VKD3DSPSM_ABS;
    return src;
}

static bool spvs_leaf_equal(const struct vsir_src_operand *a, const struct vsir_src_operand *b)
{
    unsigned int i;

    if (a->reg.type != b->reg.type || a->reg.data_type != b->reg.data_type || a->modifiers != b->modifiers
            || a->reg.dimension != b->reg.dimension || a->reg.idx_count != b->reg.idx_count)
        return false;
    switch (a->reg.type)
    {
        case VSIR_REGISTER_IMMCONST:
            return !memcmp(&a->reg.u, &b->reg.u, sizeof(a->reg.u.immconst_u32));
        case VSIR_REGISTER_UNDEF:
            return true;
        default:
            /* The same register, read the same way; an operand with a relative address is read once. */
            for (i = 0; i < a->reg.idx_count; ++i)
            {
                if (a->reg.idx[i].rel_addr || b->reg.idx[i].rel_addr
                        || a->reg.idx[i].offset != b->reg.idx[i].offset)
                    return false;
            }
            return a->reg.dimension != VSIR_DIMENSION_VEC4 || a->swizzle == b->swizzle;
    }
}

/* A source operand of an instruction. An operand that owns relative addresses is read once. */
static void spvs_set_src(struct spvs_parser *p, struct vkd3d_shader_instruction *ins, unsigned int i,
        const struct vsir_src_operand *src)
{
    ins->src[i] = *src;
}

/* "result = opcode(srcs)" with a new SSA value. */
static struct vsir_src_operand spvs_op(struct spvs_parser *p, enum vkd3d_shader_opcode opcode,
        enum vsir_data_type data_type, unsigned int comps, unsigned int src_count,
        const struct vsir_src_operand *srcs)
{
    struct vkd3d_shader_instruction *ins = spvs_ins(p, opcode, 1, src_count);
    unsigned int i, id = p->program->ssa_count++;

    for (i = 0; i < src_count; ++i)
        spvs_set_src(p, ins, i, &srcs[i]);
    spvs_ssa_dst(&ins->dst[0], id, data_type, comps);
    if ((p->precise || p->invariant) && data_type == VSIR_DATA_F32 && opcode != VSIR_OP_MOV && opcode != VSIR_OP_MOVC)
        ins->flags |= VKD3DSI_PRECISE_XYZW;
    return spvs_ssa(id, data_type, comps);
}

static struct vsir_src_operand spvs_op1(struct spvs_parser *p, enum vkd3d_shader_opcode opcode,
        enum vsir_data_type data_type, unsigned int comps, struct vsir_src_operand a)
{
    /* The negation or the complement of a constant is a constant: "x - 15" is a sum with -15, as a compiler
     * that writes bytecode has it, and no instruction computes a value from constants alone. */
    if ((opcode == VSIR_OP_INEG || opcode == VSIR_OP_NOT) && spvs_leaf_is_const(&a) && a.modifiers == VKD3DSPSM_NONE)
    {
        unsigned int i;

        for (i = 0; i < VKD3D_VEC4_SIZE; ++i)
            a.reg.u.immconst_u32[i] = opcode == VSIR_OP_INEG ? -a.reg.u.immconst_u32[i] : ~a.reg.u.immconst_u32[i];
        a.reg.data_type = data_type;
        return a;
    }
    return spvs_op(p, opcode, data_type, comps, 1, &a);
}

static struct vsir_src_operand spvs_op2(struct spvs_parser *p, enum vkd3d_shader_opcode opcode,
        enum vsir_data_type data_type, unsigned int comps, struct vsir_src_operand a, struct vsir_src_operand b)
{
    struct vsir_src_operand srcs[2] = {a, b};

    return spvs_op(p, opcode, data_type, comps, 2, srcs);
}

static struct vsir_src_operand spvs_op3(struct spvs_parser *p, enum vkd3d_shader_opcode opcode,
        enum vsir_data_type data_type, unsigned int comps, struct vsir_src_operand a, struct vsir_src_operand b,
        struct vsir_src_operand c)
{
    struct vsir_src_operand srcs[3] = {a, b, c};

    return spvs_op(p, opcode, data_type, comps, 3, srcs);
}

/* A leaf as an SSA value or a constant, without modifiers. */
static struct vsir_src_operand spvs_plain(struct spvs_parser *p, struct vsir_src_operand leaf, unsigned int comps)
{
    if (leaf.modifiers == VKD3DSPSM_NONE && (leaf.reg.type == VSIR_REGISTER_SSA
            || leaf.reg.type == VSIR_REGISTER_TEMP
            || leaf.reg.type == VSIR_REGISTER_IMMCONST || leaf.reg.type == VSIR_REGISTER_UNDEF))
        return leaf;
    return spvs_op1(p, VSIR_OP_MOV, leaf.reg.data_type, comps, leaf);
}

/* Whether one move can read both operands. */
static bool spvs_same_register(const struct vsir_src_operand *a, const struct vsir_src_operand *b)
{
    unsigned int i;

    if (a->reg.type != b->reg.type || a->modifiers != b->modifiers || a->reg.data_type != b->reg.data_type
            || a->reg.dimension != b->reg.dimension || a->reg.idx_count != b->reg.idx_count)
        return false;
    if (a->reg.type == VSIR_REGISTER_IMMCONST)
        return true;
    if (a->reg.type == VSIR_REGISTER_UNDEF)
        return false;
    for (i = 0; i < a->reg.idx_count; ++i)
    {
        if (a->reg.idx[i].rel_addr || b->reg.idx[i].rel_addr || a->reg.idx[i].offset != b->reg.idx[i].offset)
            return false;
    }
    return true;
}

/* A vector of components that each come from a leaf: one move for each register into a temporary of the
 * vector's own, from the first component on, as the DXIL parser builds its vectors. The temporary is
 * written here and nowhere else, so it is a value like an SSA register. */
static struct vsir_src_operand spvs_construct(struct spvs_parser *p, enum vsir_data_type data_type,
        unsigned int comps, const struct vsir_src_operand *scalars)
{
    unsigned int i, j, temp, done = 0, sel[VKD3D_VEC4_SIZE];
    struct vkd3d_shader_instruction *ins;
    struct vsir_src_operand src;
    bool same = true, all_const = true;

    if (comps == 1)
        return scalars[0];

    for (i = 0; i < comps; ++i)
    {
        all_const &= spvs_leaf_is_const(&scalars[i]) || scalars[i].reg.type == VSIR_REGISTER_UNDEF;
        same &= scalars[0].reg.type != VSIR_REGISTER_IMMCONST && scalars[0].reg.dimension == VSIR_DIMENSION_VEC4
                && spvs_same_register(&scalars[i], &scalars[0]);
    }
    if (all_const)
    {
        uint32_t values[VKD3D_VEC4_SIZE];

        for (i = 0; i < comps; ++i)
            values[i] = spvs_leaf_is_const(&scalars[i]) ? scalars[i].reg.u.immconst_u32[0] : 0;
        return spvs_const_vec(data_type, comps, values);
    }
    /* One scalar in every component. */
    for (i = 1; i < comps && spvs_leaf_equal(&scalars[i], &scalars[0]); ++i)
        ;
    if (i == comps && scalars[0].reg.type == VSIR_REGISTER_SSA && scalars[0].modifiers == VKD3DSPSM_NONE)
        return spvs_typed(spvs_splat(&scalars[0], comps), data_type);
    if (same)
    {
        src = scalars[0];
        src.reg.data_type = data_type;
        for (i = 0; i < VKD3D_VEC4_SIZE; ++i)
            vsir_swizzle_set_component(&src.swizzle, i,
                    vsir_swizzle_get_component(scalars[min(i, comps - 1)].swizzle, 0));
        return src;
    }

    temp = p->program->temp_count++;
    while (done != (1u << comps) - 1)
    {
        unsigned int first, mask = 0;

        for (first = 0; done & (1u << first); ++first)
            ;
        for (i = first; i < comps; ++i)
        {
            const struct vsir_src_operand *a = &scalars[first], *b = &scalars[i];

            if (done & (1u << i))
                continue;
            if (i != first && !spvs_same_register(a, b))
                continue;
            mask |= 1u << i;
        }

        ins = spvs_ins(p, VSIR_OP_MOV, 1, 1);
        vsir_dst_operand_init(&ins->dst[0], VSIR_REGISTER_TEMP, data_type, 1);
        ins->dst[0].reg.idx[0].offset = temp;
        ins->dst[0].reg.dimension = VSIR_DIMENSION_VEC4;
        ins->dst[0].write_mask = mask;

        src = scalars[first];
        if (src.reg.type == VSIR_REGISTER_IMMCONST)
        {
            uint32_t values[VKD3D_VEC4_SIZE] = {0};

            for (i = 0; i < comps; ++i)
                if (mask & (1u << i))
                    values[i] = scalars[i].reg.u.immconst_u32[0];
            for (i = 0; i < VKD3D_VEC4_SIZE; ++i)
                if (!(mask & (1u << i)))
                    values[i] = values[first];
            src = spvs_const_vec(src.reg.data_type, VKD3D_VEC4_SIZE, values);
        }
        else if (src.reg.dimension == VSIR_DIMENSION_VEC4)
        {
            /* The swizzle of a move is positional. */
            for (i = 0, j = first; i < VKD3D_VEC4_SIZE; ++i)
            {
                if (mask & (1u << i))
                    j = i;
                sel[i] = vsir_swizzle_get_component(scalars[j].swizzle, 0);
            }
            src.swizzle = vkd3d_shader_create_swizzle(sel[0], sel[1], sel[2], sel[3]);
        }
        ins->src[0] = src;
        done |= mask;
    }

    vsir_src_operand_init(&src, VSIR_REGISTER_TEMP, data_type, 1);
    src.reg.idx[0].offset = temp;
    src.reg.dimension = VSIR_DIMENSION_VEC4;
    src.swizzle = spvs_swizzle(comps);
    return src;
}

/* A leaf with one component replaced. */
static struct vsir_src_operand spvs_insert(struct spvs_parser *p, enum vsir_data_type data_type,
        unsigned int comps, const struct vsir_src_operand *vector, unsigned int comp,
        const struct vsir_src_operand *scalar)
{
    struct vsir_src_operand scalars[VKD3D_VEC4_SIZE];
    unsigned int i;

    for (i = 0; i < comps; ++i)
        scalars[i] = i == comp ? spvs_comp(scalar, 0) : spvs_comp(vector, i);
    return spvs_construct(p, data_type, comps, scalars);
}

/* Variables as SSA values, after Braun et al., "Simple and Efficient Construction of Static Single
 * Assignment Form": a slot has a definition in each block that writes it, a read without one looks in the
 * predecessors and joins what it finds with a phi. A phi whose arguments all are one value is that value
 * (alias), which the operands of the program get when it is written out. */

static unsigned int spvs_new_slots(struct spvs_parser *p, unsigned int count)
{
    unsigned int base = p->slot_count;

    spvs_reserve(p, (void **)&p->slots, &p->slot_capacity, p->slot_count + count, sizeof(*p->slots));
    memset(&p->slots[base], 0, count * sizeof(*p->slots));
    p->slot_count += count;
    return base;
}

static struct spvs_def *spvs_find_def(struct spvs_parser *p, unsigned int slot, unsigned int block, bool add)
{
    uint64_t key = ((uint64_t)slot << 32 | block) + 1;
    size_t i, mask;

    if (add && p->def_count * 2 >= p->def_capacity)
    {
        size_t capacity = p->def_capacity ? p->def_capacity * 2 : 1024;
        struct spvs_def *defs, *old = p->defs;

        if (!(defs = vkd3d_calloc(capacity, sizeof(*defs))))
            spvs_oom(p);
        for (i = 0; i < p->def_capacity; ++i)
        {
            size_t j;

            if (!old[i].key)
                continue;
            for (j = (old[i].key * 0x9e3779b97f4a7c15ull >> 32) & (capacity - 1); defs[j].key;
                    j = (j + 1) & (capacity - 1))
                ;
            defs[j] = old[i];
        }
        vkd3d_free(old);
        p->defs = defs;
        p->def_capacity = capacity;
    }
    if (!p->def_capacity)
        return NULL;
    mask = p->def_capacity - 1;
    for (i = (key * 0x9e3779b97f4a7c15ull >> 32) & mask; p->defs[i].key; i = (i + 1) & mask)
    {
        if (p->defs[i].key == key)
            return &p->defs[i];
    }
    if (!add)
        return NULL;
    p->defs[i].key = key;
    ++p->def_count;
    return &p->defs[i];
}

static void spvs_write_slot(struct spvs_parser *p, unsigned int slot, unsigned int block,
        const struct vsir_src_operand *value)
{
    struct spvs_def *def = spvs_find_def(p, slot, block, true);

    if (!def->value)
        def->value = spvs_alloc(p, sizeof(*def->value));
    *def->value = *value;
}

static struct spvs_phi *spvs_new_phi(struct spvs_parser *p, unsigned int block, enum vsir_data_type data_type,
        unsigned int comps)
{
    struct spvs_phi *phi = spvs_alloc(p, sizeof(*phi));

    phi->ssa_id = p->program->ssa_count++;
    phi->block = block;
    phi->slot = SPVS_NO_SLOT;
    phi->data_type = data_type;
    phi->comps = comps;
    phi->next = p->blocks[block].phis;
    p->blocks[block].phis = phi;
    phi->next_all = p->all_phis;
    p->all_phis = phi;
    return phi;
}

static struct vsir_src_operand spvs_read_slot(struct spvs_parser *p, unsigned int slot, unsigned int block);

static void spvs_complete_phi(struct spvs_parser *p, struct spvs_phi *phi)
{
    unsigned int i, count = p->blocks[phi->block].pred_count;

    phi->args = spvs_alloc(p, max(count, 1) * sizeof(*phi->args));
    phi->arg_count = count;
    for (i = 0; i < count; ++i)
        phi->args[i] = spvs_read_slot(p, phi->slot, p->blocks[phi->block].preds[i]);
    phi->complete = true;
}

static struct vsir_src_operand spvs_read_slot(struct spvs_parser *p, unsigned int slot, unsigned int block)
{
    const struct spvs_slot_info *info = &p->slots[slot];
    struct vsir_src_operand value;
    unsigned int b = block;
    struct spvs_def *def;
    struct spvs_phi *phi;

    for (;;)
    {
        if ((def = spvs_find_def(p, slot, b, false)))
        {
            value = *def->value;
            break;
        }
        if (!p->blocks[b].sealed)
        {
            phi = spvs_new_phi(p, b, info->data_type, info->comps);
            phi->slot = slot;
            p->blocks[b].phis = phi->next;
            phi->next = p->blocks[b].incomplete;
            p->blocks[b].incomplete = phi;
            value = spvs_ssa(phi->ssa_id, info->data_type, info->comps);
            spvs_write_slot(p, slot, b, &value);
            break;
        }
        if (!p->blocks[b].pred_count)
        {
            value = spvs_undef(info->data_type, info->comps);
            break;
        }
        if (p->blocks[b].pred_count == 1)
        {
            b = p->blocks[b].preds[0];
            continue;
        }
        phi = spvs_new_phi(p, b, info->data_type, info->comps);
        phi->slot = slot;
        value = spvs_ssa(phi->ssa_id, info->data_type, info->comps);
        spvs_write_slot(p, slot, b, &value);
        spvs_complete_phi(p, phi);
        break;
    }
    if (b != block)
        spvs_write_slot(p, slot, block, &value);
    return value;
}

static void spvs_seal_block(struct spvs_parser *p, unsigned int block)
{
    struct spvs_phi *phi, *next;

    p->blocks[block].sealed = true;
    for (phi = p->blocks[block].incomplete; phi; phi = next)
    {
        next = phi->next;
        phi->next = p->blocks[block].phis;
        p->blocks[block].phis = phi;
        spvs_complete_phi(p, phi);
    }
    p->blocks[block].incomplete = NULL;
}

/* The end of the current block; its successors get it as a predecessor. */
static void spvs_terminate(struct spvs_parser *p, unsigned int count, const unsigned int *successors)
{
    unsigned int i, block = p->cur;

    p->blocks[block].terminated = true;
    for (i = 0; i < count; ++i)
    {
        struct spvs_block *b;

        spvs_add_pred(p, successors[i], block);
        b = &p->blocks[successors[i]];
        if (b->started && !b->sealed && b->pred_count >= b->expected_preds)
            spvs_seal_block(p, successors[i]);
    }
}

static void spvs_branch(struct spvs_parser *p, unsigned int target)
{
    struct vkd3d_shader_instruction *ins = spvs_ins(p, VSIR_OP_BRANCH, 0, 1);

    vsir_src_operand_init_label(&ins->src[0], target + 1);
    spvs_terminate(p, 1, &target);
}

static void spvs_branch_conditional(struct spvs_parser *p, struct vsir_src_operand condition,
        unsigned int true_block, unsigned int false_block)
{
    unsigned int successors[2] = {true_block, false_block};
    struct vkd3d_shader_instruction *ins;

    if (true_block == false_block)
    {
        spvs_branch(p, true_block);
        return;
    }
    if (condition.reg.type == VSIR_REGISTER_IMMCONST)
    {
        /* The block not taken has one predecessor less than the module says. */
        unsigned int taken = condition.reg.u.immconst_u32[0] ? true_block : false_block;
        unsigned int other = condition.reg.u.immconst_u32[0] ? false_block : true_block;
        struct spvs_block *b = &p->blocks[other];

        if (b->expected_preds)
            --b->expected_preds;
        if (b->started && !b->sealed && b->pred_count >= b->expected_preds)
            spvs_seal_block(p, other);
        spvs_branch(p, taken);
        return;
    }
    ins = spvs_ins(p, VSIR_OP_BRANCH, 0, 3);
    ins->src[0] = condition;
    vsir_src_operand_init_label(&ins->src[1], true_block + 1);
    vsir_src_operand_init_label(&ins->src[2], false_block + 1);
    spvs_terminate(p, 2, successors);
}

/* The value a phi stands for: itself, or what all its arguments are. */
static const struct vsir_src_operand *spvs_resolve_alias(struct spvs_parser *p, struct spvs_phi **phis,
        const struct vsir_src_operand *src, struct vsir_src_operand *tmp)
{
    unsigned int sel[VKD3D_VEC4_SIZE], i, depth = 0;
    struct vsir_src_operand cur = *src;
    struct spvs_phi *phi;
    bool changed = false;

    while (cur.reg.type == VSIR_REGISTER_SSA && (phi = phis[cur.reg.idx[0].offset]) && phi->removed
            && depth++ < 1000)
    {
        enum vkd3d_shader_src_modifier modifiers = cur.modifiers;
        enum vsir_data_type data_type = cur.reg.data_type;

        for (i = 0; i < VKD3D_VEC4_SIZE; ++i)
            sel[i] = cur.reg.dimension == VSIR_DIMENSION_VEC4 ? vsir_swizzle_get_component(cur.swizzle, i) : 0;
        if (phi->alias.reg.type == VSIR_REGISTER_IMMCONST && phi->comps == 1)
            cur = phi->alias;
        else
            cur = spvs_select(&phi->alias, phi->comps > 1 ? VKD3D_VEC4_SIZE : 1, sel);
        if (cur.reg.type != VSIR_REGISTER_UNDEF)
            cur.reg.data_type = data_type;
        if (modifiers != VKD3DSPSM_NONE)
        {
            if (cur.reg.type == VSIR_REGISTER_IMMCONST && modifiers == VKD3DSPSM_NEG)
                cur = spvs_neg(cur);
            else if (cur.reg.type == VSIR_REGISTER_IMMCONST && modifiers == VKD3DSPSM_ABS)
                cur = spvs_abs(cur);
            else if (cur.reg.type == VSIR_REGISTER_IMMCONST && modifiers == VKD3DSPSM_ABSNEG)
                cur = spvs_neg(spvs_abs(cur));
            else
                cur.modifiers = modifiers;
        }
        changed = true;
    }
    if (!changed)
        return src;
    *tmp = cur;
    return tmp;
}

static void spvs_resolve_operand(struct spvs_parser *p, struct spvs_phi **phis, struct vsir_src_operand *src)
{
    struct vsir_src_operand tmp;
    unsigned int i;

    for (i = 0; i < src->reg.idx_count; ++i)
    {
        if (src->reg.idx[i].rel_addr)
            spvs_resolve_operand(p, phis, (struct vsir_src_operand *)src->reg.idx[i].rel_addr);
    }
    if (src->reg.type == VSIR_REGISTER_SSA)
        *src = *spvs_resolve_alias(p, phis, src, &tmp);
}

static void spvs_mark_phi_use(struct spvs_phi **phis, const struct vsir_src_operand *src)
{
    unsigned int i;

    for (i = 0; i < src->reg.idx_count; ++i)
    {
        if (src->reg.idx[i].rel_addr)
            spvs_mark_phi_use(phis, src->reg.idx[i].rel_addr);
    }
    if (src->reg.type == VSIR_REGISTER_SSA && phis[src->reg.idx[0].offset])
        phis[src->reg.idx[0].offset]->used = true;
}

/* Takes out the phis that stand for one value, and gives every operand of the program the value. */
static void spvs_remove_trivial_phis(struct spvs_parser *p)
{
    struct spvs_phi **phis, *phi;
    struct vsir_src_operand tmp;
    unsigned int i, j, k;
    bool progress;

    if (!p->all_phis)
        return;
    phis = spvs_alloc(p, p->program->ssa_count * sizeof(*phis));
    for (phi = p->all_phis; phi; phi = phi->next_all)
        phis[phi->ssa_id] = phi;

    do
    {
        progress = false;
        for (phi = p->all_phis; phi; phi = phi->next_all)
        {
            const struct vsir_src_operand *same = NULL, *arg;
            bool trivial = true;

            if (phi->removed || !phi->complete)
                continue;
            for (i = 0; i < phi->arg_count && trivial; ++i)
            {
                arg = spvs_resolve_alias(p, phis, &phi->args[i], &tmp);
                if (arg != &phi->args[i])
                    phi->args[i] = *arg;
                arg = &phi->args[i];
                if (arg->reg.type == VSIR_REGISTER_SSA && arg->reg.idx[0].offset == phi->ssa_id
                        && arg->modifiers == VKD3DSPSM_NONE
                        && arg->swizzle == (phi->comps > 1 ? spvs_swizzle(phi->comps) : arg->swizzle))
                    continue;
                if (same && !spvs_leaf_equal(same, arg))
                    trivial = false;
                same = arg;
            }
            if (!trivial)
                continue;
            phi->removed = true;
            phi->alias = same ? *same : spvs_undef(phi->data_type, phi->comps);
            progress = true;
        }
    } while (progress);

    for (i = 0; i < p->block_count; ++i)
    {
        struct spvs_block *b = &p->blocks[i];

        for (j = 0; j < b->count; ++j)
        {
            for (k = 0; k < b->ins[j].src_count; ++k)
                spvs_resolve_operand(p, phis, &b->ins[j].src[k]);
            for (k = 0; k < b->ins[j].dst_count; ++k)
            {
                unsigned int l;

                for (l = 0; l < b->ins[j].dst[k].reg.idx_count; ++l)
                    if (b->ins[j].dst[k].reg.idx[l].rel_addr)
                        spvs_resolve_operand(p, phis,
                                (struct vsir_src_operand *)b->ins[j].dst[k].reg.idx[l].rel_addr);
            }
        }
    }
    for (phi = p->all_phis; phi; phi = phi->next_all)
    {
        for (i = 0; i < phi->arg_count; ++i)
            spvs_resolve_operand(p, phis, &phi->args[i]);
    }

    /* Phis that nothing reads. */
    for (i = 0; i < p->block_count; ++i)
    {
        struct spvs_block *b = &p->blocks[i];

        for (j = 0; j < b->count; ++j)
        {
            for (k = 0; k < b->ins[j].src_count; ++k)
                spvs_mark_phi_use(phis, &b->ins[j].src[k]);
            for (k = 0; k < b->ins[j].dst_count; ++k)
            {
                unsigned int l;

                for (l = 0; l < b->ins[j].dst[k].reg.idx_count; ++l)
                    if (b->ins[j].dst[k].reg.idx[l].rel_addr)
                        spvs_mark_phi_use(phis, b->ins[j].dst[k].reg.idx[l].rel_addr);
            }
        }
    }
    do
    {
        progress = false;
        for (phi = p->all_phis; phi; phi = phi->next_all)
        {
            if (!phi->used || phi->scanned || phi->removed)
                continue;
            phi->scanned = true;
            for (i = 0; i < phi->arg_count; ++i)
                spvs_mark_phi_use(phis, &phi->args[i]);
            progress = true;
        }
    } while (progress);
    for (phi = p->all_phis; phi; phi = phi->next_all)
    {
        if (!phi->used)
            phi->removed = true;
    }
}

/* Values. */

static unsigned int spvs_leaf_infos(const struct spvs_type *type, struct spvs_slot_info *out)
{
    unsigned int i, count = 0;

    switch (type->kind)
    {
        case ST_BOOL:
        case ST_INT:
        case ST_FLOAT:
        case ST_VECTOR:
            out[0].data_type = type->data_type;
            out[0].comps = type->comps;
            return 1;

        case ST_MATRIX:
        case ST_ARRAY:
            for (i = 0; i < type->count; ++i)
                count += spvs_leaf_infos(type->elem, &out[count]);
            return count;

        case ST_STRUCT:
            for (i = 0; i < type->count; ++i)
                count += spvs_leaf_infos(type->members[i], &out[count]);
            return count;

        default:
            return 0;
    }
}

static struct spvs_slot_info *spvs_type_leaf_infos(struct spvs_parser *p, const struct spvs_type *type)
{
    struct spvs_slot_info *infos = spvs_alloc(p, max(type->leaf_count, 1) * sizeof(*infos));

    spvs_leaf_infos(type, infos);
    return infos;
}

static void spvs_constant_leaves(struct spvs_parser *p, struct spvs_constant *c)
{
    struct spvs_slot_info *infos = spvs_type_leaf_infos(p, c->type);
    unsigned int i, offset = 0;

    c->leaves = spvs_alloc(p, max(c->type->leaf_count, 1) * sizeof(*c->leaves));
    for (i = 0; i < c->type->leaf_count; ++i)
    {
        if (c->undef)
            c->leaves[i] = spvs_undef(infos[i].data_type, infos[i].comps);
        else
            c->leaves[i] = spvs_const_vec(infos[i].data_type, infos[i].comps, &c->words[offset]);
        offset += infos[i].comps;
    }
}

static const struct spvs_type *spvs_value_type(struct spvs_parser *p, uint32_t id)
{
    struct spvs_id *e = spvs_id(p, id);

    if (e->kind == ID_CONSTANT)
        return e->u.constant->type;
    if (p->values[id].kind == VAL_NONE)
        spvs_invalid(p, "Id %u is used before it has a value.", id);
    return p->values[id].type;
}

static struct vsir_src_operand *spvs_leaves(struct spvs_parser *p, uint32_t id)
{
    struct spvs_id *e = spvs_id(p, id);

    if (e->kind == ID_CONSTANT)
    {
        spvs_check_type(p, e->u.constant->type);
        if (!e->u.constant->leaves)
            spvs_constant_leaves(p, e->u.constant);
        return e->u.constant->leaves;
    }
    if (p->values[id].kind != VAL_LEAVES)
        spvs_invalid(p, "Id %u is not a value.", id);
    return p->values[id].leaves;
}

static struct vsir_src_operand spvs_leaf(struct spvs_parser *p, uint32_t id)
{
    if (!spvs_type_is_numeric(spvs_value_type(p, id)))
        spvs_invalid(p, "Id %u is not a scalar or a vector.", id);
    return spvs_leaves(p, id)[0];
}

static struct vsir_src_operand *spvs_set_value(struct spvs_parser *p, uint32_t id, const struct spvs_type *type)
{
    struct spvs_value *value;

    spvs_id(p, id);
    spvs_check_type(p, type);
    value = &p->values[id];
    memset(value, 0, sizeof(*value));
    value->kind = VAL_LEAVES;
    value->type = type;
    value->leaves = spvs_alloc(p, max(type->leaf_count, 1) * sizeof(*value->leaves));
    return value->leaves;
}

static void spvs_set_leaf(struct spvs_parser *p, uint32_t id, const struct spvs_type *type,
        struct vsir_src_operand leaf)
{
    if (!spvs_type_is_numeric(type))
        spvs_invalid(p, "The result %u is not a scalar or a vector.", id);
    if (leaf.reg.type != VSIR_REGISTER_UNDEF)
        leaf.reg.data_type = type->data_type;
    spvs_set_value(p, id, type)[0] = leaf;
}

/* Pointers. */

static struct spvs_variable *spvs_setup_variable(struct spvs_parser *p, struct spvs_variable *var);

static struct spvs_pointer *spvs_pointer(struct spvs_parser *p, uint32_t id)
{
    struct spvs_id *e = spvs_id(p, id);
    struct spvs_pointer *ptr;

    if (e->kind == ID_VARIABLE)
    {
        ptr = spvs_alloc(p, sizeof(*ptr));
        ptr->var = spvs_setup_variable(p, e->u.var);
        ptr->type = e->u.var->type;
        ptr->comp = -1;
        ptr->comp_stride = 4;
        return ptr;
    }
    if (p->values[id].kind != VAL_POINTER)
        spvs_invalid(p, "Id %u is not a pointer.", id);
    return p->values[id].ptr;
}

static bool spvs_var_is_block(const struct spvs_variable *var)
{
    return var->kind == VAR_CBUFFER || var->kind == VAR_BUFFER;
}

/* One step of an access chain. */
static void spvs_access(struct spvs_parser *p, struct spvs_pointer *ptr, const struct vsir_src_operand *index)
{
    bool is_const = index->reg.type == VSIR_REGISTER_IMMCONST;
    uint32_t i = is_const ? index->reg.u.immconst_u32[0] : 0;
    const struct spvs_variable *var = ptr->var;
    const struct spvs_type *type = ptr->type;
    bool block = spvs_var_is_block(var);
    const struct spvs_deco *deco;
    struct spvs_dyn *dyn = NULL;
    unsigned int m;

    if (ptr->comp >= 0 || ptr->has_dyn_comp)
        spvs_invalid(p, "An access chain goes into a scalar.");

    /* The outermost array of an arrayed input or output, or of an array of descriptors. */
    if (!ptr->outer_done && (var->per_vertex || var->array_count))
    {
        if (type->kind != ST_ARRAY && type->kind != ST_RUNTIME_ARRAY)
            spvs_invalid(p, "Variable %u is not an array.", var->id);
        ptr->outer_done = 1;
        ptr->type = type->elem;
        if (var->per_vertex)
        {
            ptr->has_vertex = true;
            ptr->vertex = i;
            ptr->vertex_dyn = !is_const;
            ptr->vertex_index = *index;
        }
        else
        {
            ptr->res_index = i;
            ptr->res_dyn = !is_const;
            ptr->res_dyn_index = *index;
        }
        return;
    }

    if (!is_const && type->kind != ST_STRUCT && type->kind != ST_VECTOR)
    {
        if (ptr->dyn_count == SPVS_MAX_DYN)
            spvs_todo(p, "An access chain with more than %u indices that are not constants is not implemented.",
                    SPVS_MAX_DYN);
        dyn = &ptr->dyn[ptr->dyn_count++];
        memset(dyn, 0, sizeof(*dyn));
        dyn->index = *index;
    }

    switch (type->kind)
    {
        case ST_STRUCT:
            if (!is_const || i >= type->count)
                spvs_invalid(p, "An access chain has an invalid structure member.");
            for (m = 0; m < i; ++m)
            {
                ptr->leaf += type->members[m]->leaf_count;
                ptr->scalar += type->members[m]->scalar_count;
            }
            deco = spvs_get_member_deco(p, type, i);
            if (block)
            {
                if (!(deco->flags & DECO_OFFSET))
                    spvs_invalid(p, "Member %u of block type %u has no offset.", i, type->id);
                ptr->byte += deco->offset;
                if (deco->flags & DECO_MATRIX_STRIDE)
                {
                    ptr->row_major = !!(deco->flags & DECO_ROW_MAJOR);
                    ptr->matrix_stride = deco->matrix_stride;
                }
            }
            ptr->type = type->members[i];
            break;

        case ST_ARRAY:
        case ST_RUNTIME_ARRAY:
        {
            uint32_t stride = 0;

            if (block)
            {
                deco = &spvs_id(p, type->id)->deco;
                if (!(deco->flags & DECO_ARRAY_STRIDE))
                    spvs_invalid(p, "Array type %u of a block has no stride.", type->id);
                stride = deco->array_stride;
            }
            if (dyn)
            {
                dyn->leaf_stride = type->elem->leaf_count;
                dyn->scalar_stride = type->elem->scalar_count;
                dyn->byte_stride = stride;
                dyn->count = type->kind == ST_ARRAY ? type->count : 0;
            }
            else
            {
                if (type->kind == ST_ARRAY && i >= type->count)
                    i = type->count ? type->count - 1 : 0;
                ptr->leaf += i * type->elem->leaf_count;
                ptr->scalar += i * type->elem->scalar_count;
                ptr->byte += i * stride;
            }
            ptr->type = type->elem;
            break;
        }

        case ST_MATRIX:
        {
            uint32_t stride = 0;

            if (block)
            {
                if (!ptr->matrix_stride)
                    spvs_invalid(p, "A matrix of a block has no stride.");
                stride = ptr->row_major ? 4 : ptr->matrix_stride;
                if (ptr->row_major)
                    ptr->comp_stride = ptr->matrix_stride;
            }
            if (dyn)
            {
                dyn->leaf_stride = 1;
                dyn->scalar_stride = type->elem->scalar_count;
                dyn->byte_stride = stride;
                dyn->count = type->count;
            }
            else
            {
                if (i >= type->count)
                    i = type->count - 1;
                ptr->leaf += i;
                ptr->scalar += i * type->elem->scalar_count;
                ptr->byte += i * stride;
            }
            ptr->type = type->elem;
            break;
        }

        case ST_VECTOR:
            if (is_const)
            {
                ptr->comp = min(i, type->count - 1);
            }
            else
            {
                ptr->has_dyn_comp = true;
                ptr->dyn_comp = *index;
            }
            ptr->type = type->elem;
            break;

        default:
            spvs_invalid(p, "An access chain goes into a type that is not a composite.");
    }
}

static void spvs_access_const(struct spvs_parser *p, struct spvs_pointer *ptr, uint32_t index)
{
    struct vsir_src_operand src = spvs_u32(index);

    spvs_access(p, ptr, &src);
}

/* The sum of the indices that are not constants, each times its stride: an SSA value, or false if there
 * are none. */
enum spvs_stride
{
    STRIDE_LEAF,
    STRIDE_SCALAR,
    STRIDE_BYTE,
};

static bool spvs_dyn_sum(struct spvs_parser *p, const struct spvs_pointer *ptr, enum spvs_stride which,
        unsigned int divisor, struct vsir_src_operand *sum)
{
    struct vsir_src_operand term;
    unsigned int i, stride;
    bool has = false;

    for (i = 0; i < ptr->dyn_count; ++i)
    {
        const struct spvs_dyn *dyn = &ptr->dyn[i];

        stride = which == STRIDE_LEAF ? dyn->leaf_stride : which == STRIDE_SCALAR ? dyn->scalar_stride
                : dyn->byte_stride;
        stride /= divisor;
        if (!stride)
            continue;
        term = spvs_typed(dyn->index, VSIR_DATA_U32);
        if (stride != 1)
            term = spvs_op2(p, VSIR_OP_IMUL_LOW, VSIR_DATA_U32, 1, term, spvs_u32(stride));
        *sum = has ? spvs_op2(p, VSIR_OP_IADD, VSIR_DATA_U32, 1, *sum, term) : term;
        has = true;
    }
    if (has)
        *sum = spvs_plain(p, *sum, 1);
    return has;
}

static void spvs_set_index(struct spvs_parser *p, struct vsir_register_index *idx, uint32_t offset,
        const struct vsir_src_operand *rel)
{
    idx->offset = offset;
    idx->rel_addr = NULL;
    if (rel)
    {
        struct vsir_src_operand *rel_addr;

        if (!(rel_addr = vsir_program_get_src_operands(p->program, 1)))
            spvs_oom(p);
        *rel_addr = spvs_plain(p, *rel, 1);
        idx->rel_addr = rel_addr;
    }
}

/* The component of a vector that an index selects. */
static struct vsir_src_operand spvs_extract_dynamic(struct spvs_parser *p, const struct vsir_src_operand *vector,
        unsigned int comps, enum vsir_data_type data_type, const struct vsir_src_operand *index)
{
    struct vsir_src_operand result, cond;
    unsigned int i;

    if (index->reg.type == VSIR_REGISTER_IMMCONST)
        return spvs_comp(vector, min(index->reg.u.immconst_u32[0], comps - 1));
    result = spvs_comp(vector, 0);
    for (i = 1; i < comps; ++i)
    {
        cond = spvs_op2(p, VSIR_OP_IEQ, VSIR_DATA_BOOL, 1, spvs_typed(*index, VSIR_DATA_U32), spvs_u32(i));
        result = spvs_op3(p, VSIR_OP_MOVC, data_type, 1, cond, spvs_comp(vector, i), result);
    }
    return result;
}

static struct vsir_src_operand spvs_insert_dynamic(struct spvs_parser *p, const struct vsir_src_operand *vector,
        unsigned int comps, enum vsir_data_type data_type, const struct vsir_src_operand *index,
        const struct vsir_src_operand *scalar)
{
    static const uint32_t numbers[VKD3D_VEC4_SIZE] = {0, 1, 2, 3};
    struct vsir_src_operand cond;

    cond = spvs_op2(p, VSIR_OP_IEQ, VSIR_DATA_BOOL, comps, spvs_splat(index, comps),
            spvs_const_vec(VSIR_DATA_U32, comps, numbers));
    return spvs_op3(p, VSIR_OP_MOVC, data_type, comps, cond, spvs_splat(scalar, comps), *vector);
}

/* The operand of a descriptor: its range and the register in it. */
static void spvs_descriptor_operand(struct spvs_parser *p, struct vsir_operand *reg, enum vsir_register_type type,
        enum vsir_data_type data_type, unsigned int id, const struct spvs_pointer *ptr)
{
    const struct spvs_variable *var = ptr->var;

    vsir_operand_init(reg, type, data_type, 2);
    reg->dimension = VSIR_DIMENSION_VEC4;
    reg->idx[0].offset = id;
    spvs_set_index(p, &reg->idx[1], var->binding + (ptr->res_dyn ? 0 : ptr->res_index),
            ptr->res_dyn ? &ptr->res_dyn_index : NULL);
    reg->non_uniform = ptr->nonuniform;
}

static struct vsir_src_operand spvs_byte_offset(struct spvs_parser *p, const struct spvs_pointer *ptr,
        uint32_t extra)
{
    uint32_t byte = ptr->byte + extra;
    struct vsir_src_operand sum;
    bool dyn;

    /* Workgroup memory has four bytes for each scalar. */
    if (ptr->var->kind == VAR_TGSM)
    {
        byte = ptr->scalar * 4 + extra;
        if ((dyn = spvs_dyn_sum(p, ptr, STRIDE_SCALAR, 1, &sum)))
            sum = spvs_op2(p, VSIR_OP_ISHL, VSIR_DATA_U32, 1, sum, spvs_u32(2));
    }
    else
    {
        dyn = spvs_dyn_sum(p, ptr, STRIDE_BYTE, 1, &sum);
    }
    if (!dyn)
        return spvs_u32(byte);
    if (byte)
        sum = spvs_op2(p, VSIR_OP_IADD, VSIR_DATA_U32, 1, sum, spvs_u32(byte));
    return sum;
}

/* Components of a vector of a constant buffer. */
static struct vsir_src_operand spvs_load_cb(struct spvs_parser *p, const struct spvs_pointer *ptr,
        enum vsir_data_type data_type, unsigned int comps, uint32_t extra)
{
    uint32_t byte = ptr->byte + extra, first = (byte & 15) / 4;
    struct vsir_src_operand src, sum, scalars[VKD3D_VEC4_SIZE];
    const struct spvs_variable *var = ptr->var;
    bool dyn = false, aligned = true;
    unsigned int i;

    if (byte & 3)
        spvs_todo(p, "A member of a uniform block at a byte offset that is not a multiple of 4 is not "
                "implemented.");
    for (i = 0; i < ptr->dyn_count; ++i)
    {
        dyn = true;
        aligned &= !(ptr->dyn[i].byte_stride & 15);
    }

    if (dyn && !aligned)
    {
        /* Any component of any vector. */
        struct vsir_src_operand offset, vector, index, c;

        for (i = 0; i < comps; ++i)
        {
            offset = spvs_byte_offset(p, ptr, extra + 4 * i);
            index = spvs_op2(p, VSIR_OP_USHR, VSIR_DATA_U32, 1, offset, spvs_u32(4));
            c = spvs_op2(p, VSIR_OP_USHR, VSIR_DATA_U32, 1, offset, spvs_u32(2));
            c = spvs_op2(p, VSIR_OP_AND, VSIR_DATA_U32, 1, c, spvs_u32(3));
            vsir_src_operand_init(&src, VSIR_REGISTER_NULL, data_type, 0);
            spvs_descriptor_operand(p, &src.reg, VSIR_REGISTER_CONSTBUFFER, data_type, var->res_id, ptr);
            src.reg.idx_count = 3;
            spvs_set_index(p, &src.reg.idx[2], 0, &index);
            src.swizzle = VKD3D_SHADER_NO_SWIZZLE;
            vector = spvs_op1(p, VSIR_OP_MOV, data_type, VKD3D_VEC4_SIZE, src);
            scalars[i] = spvs_extract_dynamic(p, &vector, VKD3D_VEC4_SIZE, data_type, &c);
        }
        return spvs_construct(p, data_type, comps, scalars);
    }

    if (first + comps > VKD3D_VEC4_SIZE)
    {
        for (i = 0; i < comps; ++i)
            scalars[i] = spvs_load_cb(p, ptr, data_type, 1, extra + 4 * i);
        return spvs_construct(p, data_type, comps, scalars);
    }

    vsir_src_operand_init(&src, VSIR_REGISTER_NULL, data_type, 0);
    spvs_descriptor_operand(p, &src.reg, VSIR_REGISTER_CONSTBUFFER, data_type, var->res_id, ptr);
    src.reg.idx_count = 3;
    dyn = spvs_dyn_sum(p, ptr, STRIDE_BYTE, 16, &sum);
    spvs_set_index(p, &src.reg.idx[2], byte / 16, dyn ? &sum : NULL);
    src.swizzle = 0;
    for (i = 0; i < VKD3D_VEC4_SIZE; ++i)
        vsir_swizzle_set_component(&src.swizzle, i, first + min(i, comps - 1));
    if (dyn || ptr->res_dyn)
        return spvs_op1(p, VSIR_OP_MOV, data_type, comps, src);
    return src;
}

static void spvs_buffer_operand(struct spvs_parser *p, struct vsir_operand *reg, const struct spvs_pointer *ptr)
{
    const struct spvs_variable *var = ptr->var;

    if (var->kind == VAR_TGSM)
    {
        vsir_operand_init(reg, VSIR_REGISTER_GROUPSHAREDMEM, VSIR_DATA_UNUSED, 1);
        reg->idx[0].offset = var->res_id;
        reg->dimension = VSIR_DIMENSION_VEC4;
        return;
    }
    spvs_descriptor_operand(p, reg, var->is_uav ? VSIR_REGISTER_UAV : VSIR_REGISTER_RESOURCE,
            VSIR_DATA_UNUSED, var->res_id, ptr);
}

static struct vsir_src_operand spvs_load_raw(struct spvs_parser *p, const struct spvs_pointer *ptr,
        enum vsir_data_type data_type, unsigned int comps, uint32_t extra)
{
    struct vkd3d_shader_instruction *ins;
    struct vsir_src_operand offset;
    unsigned int id;

    offset = spvs_byte_offset(p, ptr, extra);
    ins = spvs_ins(p, VSIR_OP_LD_RAW, 1, 2);
    id = p->program->ssa_count++;
    /* A boolean of a block is a 32-bit integer. */
    spvs_ssa_dst(&ins->dst[0], id, data_type, comps);
    ins->src[0] = offset;
    vsir_src_operand_init(&ins->src[1], VSIR_REGISTER_NULL, VSIR_DATA_UNUSED, 0);
    spvs_buffer_operand(p, &ins->src[1].reg, ptr);
    ins->src[1].swizzle = spvs_swizzle(comps);
    return spvs_ssa(id, data_type, comps);
}

static void spvs_store_raw(struct spvs_parser *p, const struct spvs_pointer *ptr, unsigned int comps,
        uint32_t extra, const struct vsir_src_operand *value)
{
    struct vkd3d_shader_instruction *ins;
    struct vsir_src_operand offset;

    offset = spvs_byte_offset(p, ptr, extra);
    ins = spvs_ins(p, VSIR_OP_STORE_RAW, 1, 2);
    vsir_dst_operand_init(&ins->dst[0], VSIR_REGISTER_NULL, VSIR_DATA_UNUSED, 0);
    spvs_buffer_operand(p, &ins->dst[0].reg, ptr);
    ins->dst[0].write_mask = (1u << comps) - 1;
    ins->src[0] = offset;
    ins->src[1] = *value;
}

static struct vsir_src_operand spvs_input_leaf(struct spvs_parser *p, const struct spvs_pointer *ptr,
        enum vsir_data_type data_type, unsigned int comps);
static struct vsir_src_operand spvs_io_operand(struct spvs_parser *p, const struct spvs_pointer *ptr,
        const struct spvs_io_leaf *io, enum vsir_data_type data_type, unsigned int comps);
static const struct spvs_type *spvs_var_value_type(const struct spvs_variable *var);

static void spvs_idxtemp_operand(struct spvs_parser *p, struct vsir_operand *reg, const struct spvs_pointer *ptr,
        enum vsir_data_type data_type)
{
    struct vsir_src_operand sum;
    bool dyn;

    vsir_operand_init(reg, VSIR_REGISTER_IDXTEMP, data_type, 2);
    reg->dimension = VSIR_DIMENSION_VEC4;
    reg->idx[0].offset = ptr->var->idxtemp;
    dyn = spvs_dyn_sum(p, ptr, STRIDE_LEAF, 1, &sum);
    spvs_set_index(p, &reg->idx[1], ptr->leaf, dyn ? &sum : NULL);
}

/* A hull shader has no indexable temporaries: where an access chain indexes an array or a matrix of one of
 * its variables or inputs with a value, a load reads every element the index can choose and selects one, and
 * a store writes every element with either the value or what it had. */
static bool spvs_selects_elements(const struct spvs_parser *p, const struct spvs_pointer *ptr)
{
    return ptr->dyn_count && p->type == VKD3D_SHADER_TYPE_HULL
            && (ptr->var->kind == VAR_SSA || ptr->var->kind == VAR_INPUT);
}

/* The pointers to the elements that the indices of ptr choose from, one after the other: *state is 0 before
 * the first; returns false after the last. *leaf_offset is what spvs_dyn_sum() gives for the element. */
static bool spvs_next_element(struct spvs_parser *p, const struct spvs_pointer *ptr, unsigned int *state,
        struct spvs_pointer *element, unsigned int *leaf_offset)
{
    unsigned int i, n = *state, total = 1, index;

    for (i = 0; i < ptr->dyn_count; ++i)
    {
        if (!ptr->dyn[i].count || !ptr->dyn[i].leaf_stride)
            spvs_todo(p, "An index that is not a constant into an array without a size, in a hull shader, "
                    "is not implemented.");
        total *= ptr->dyn[i].count;
        if (total > 1024)
            spvs_todo(p, "An index that chooses from more than 1024 elements in a hull shader is not implemented.");
    }
    if (n >= total)
        return false;
    *state = n + 1;
    *element = *ptr;
    element->dyn_count = 0;
    *leaf_offset = 0;
    for (i = 0; i < ptr->dyn_count; ++i)
    {
        index = n % ptr->dyn[i].count;
        n /= ptr->dyn[i].count;
        *leaf_offset += index * ptr->dyn[i].leaf_stride;
        element->scalar += index * ptr->dyn[i].scalar_stride;
    }
    element->leaf += *leaf_offset;
    return true;
}

static struct vsir_src_operand spvs_load_leaf(struct spvs_parser *p, const struct spvs_pointer *ptr);
static void spvs_store_leaf(struct spvs_parser *p, const struct spvs_pointer *ptr,
        const struct vsir_src_operand *value);

static struct vsir_src_operand spvs_load_selected(struct spvs_parser *p, const struct spvs_pointer *ptr)
{
    unsigned int comps = ptr->comp < 0 && !ptr->has_dyn_comp ? ptr->type->comps : 1, state = 0, offset;
    struct vsir_src_operand sum, value, v, is_element;
    struct spvs_pointer element;
    bool first = true;

    spvs_dyn_sum(p, ptr, STRIDE_LEAF, 1, &sum);
    value = spvs_undef(ptr->type->data_type, comps);
    while (spvs_next_element(p, ptr, &state, &element, &offset))
    {
        v = spvs_load_leaf(p, &element);
        if (v.reg.type == VSIR_REGISTER_UNDEF)
            continue;
        if (first)
        {
            value = v;
            first = false;
            continue;
        }
        is_element = spvs_op2(p, VSIR_OP_IEQ, VSIR_DATA_U32, 1, sum, spvs_u32(offset));
        value = spvs_op3(p, VSIR_OP_MOVC, v.reg.data_type, comps, spvs_splat(&is_element, comps), v, value);
    }
    return value;
}

static void spvs_store_selected(struct spvs_parser *p, const struct spvs_pointer *ptr,
        const struct vsir_src_operand *value)
{
    unsigned int comps = ptr->comp < 0 && !ptr->has_dyn_comp ? ptr->type->comps : 1, state = 0, offset;
    struct vsir_src_operand sum, old, new, is_element;
    struct spvs_pointer element;

    spvs_dyn_sum(p, ptr, STRIDE_LEAF, 1, &sum);
    while (spvs_next_element(p, ptr, &state, &element, &offset))
    {
        old = spvs_load_leaf(p, &element);
        new = *value;
        if (old.reg.type != VSIR_REGISTER_UNDEF)
        {
            is_element = spvs_op2(p, VSIR_OP_IEQ, VSIR_DATA_U32, 1, sum, spvs_u32(offset));
            new = spvs_op3(p, VSIR_OP_MOVC, old.reg.data_type, comps, spvs_splat(&is_element, comps), *value, old);
        }
        spvs_store_leaf(p, &element, &new);
    }
}

/* The scalar or vector a pointer is at, or its component. */
static struct vsir_src_operand spvs_load_leaf(struct spvs_parser *p, const struct spvs_pointer *ptr)
{
    const struct spvs_type *type = ptr->type;
    struct spvs_variable *var = ptr->var;
    enum vsir_data_type data_type = type->data_type;
    struct vsir_src_operand value, src, scalars[VKD3D_VEC4_SIZE];
    unsigned int comps = type->comps, i;
    bool whole = ptr->comp < 0 && !ptr->has_dyn_comp;

    spvs_check_type(p, type);
    if (spvs_selects_elements(p, ptr))
        return spvs_load_selected(p, ptr);
    switch (var->kind)
    {
        case VAR_SSA:
            comps = p->slots[var->slot_base + ptr->leaf].comps;
            if (var->is_output && var->per_vertex && p->type == VKD3D_SHADER_TYPE_HULL && ptr->has_vertex)
            {
                /* The invocation's own control point is the variable's value. Another one's is what its
                 * invocation left in the fork phase's first pass. */
                unsigned int count = p->program->output_control_point_count, k;
                unsigned int leaves = var->type->elem->leaf_count;
                struct vsir_src_operand own;

                if (!p->hs_fork)
                {
                    if (!ptr->vertex_dyn || ptr->vertex_index.reg.type != VSIR_REGISTER_OUTPOINTID)
                        p->hs_reads_control_points = true;
                }
                else if (p->hs_second_pass && (ptr->vertex_dyn || ptr->vertex != p->invocation))
                {
                    enum vsir_data_type slot_type = p->slots[var->slot_base + ptr->leaf].data_type;
                    const struct vsir_src_operand *values = var->hs_values;

                    if (!ptr->vertex_dyn)
                    {
                        if (ptr->vertex >= count)
                            spvs_invalid(p, "Control point %u of output variable %u does not exist.",
                                    ptr->vertex, var->id);
                        value = values[ptr->vertex * leaves + ptr->leaf];
                        break;
                    }
                    own = spvs_read_slot(p, var->slot_base + ptr->leaf, p->cur);
                    value = spvs_undef(slot_type, comps);
                    for (k = 0; k < count; ++k)
                    {
                        const struct vsir_src_operand *v = k == p->invocation ? &own : &values[k * leaves + ptr->leaf];
                        struct vsir_src_operand is_k;

                        if (v->reg.type == VSIR_REGISTER_UNDEF)
                            continue;
                        if (value.reg.type == VSIR_REGISTER_UNDEF)
                        {
                            value = *v;
                            continue;
                        }
                        is_k = spvs_op2(p, VSIR_OP_IEQ, VSIR_DATA_U32, 1,
                                spvs_typed(ptr->vertex_index, VSIR_DATA_U32), spvs_const(VSIR_DATA_U32, k));
                        value = spvs_op3(p, VSIR_OP_MOVC, slot_type, comps, is_k, *v, value);
                    }
                    break;
                }
            }
            value = spvs_read_slot(p, var->slot_base + ptr->leaf, p->cur);
            break;

        case VAR_MEMORY:
            if (!whole)
                comps = VKD3D_VEC4_SIZE;
            vsir_src_operand_init(&src, VSIR_REGISTER_NULL, data_type, 0);
            spvs_idxtemp_operand(p, &src.reg, ptr, data_type);
            src.swizzle = spvs_swizzle(comps);
            value = spvs_op1(p, VSIR_OP_MOV, data_type, comps, src);
            break;

        case VAR_INPUT:
            if (!whole)
            {
                struct spvs_pointer vector = *ptr;

                vector.comp = -1;
                vector.has_dyn_comp = false;
                comps = VKD3D_VEC4_SIZE;
                value = spvs_input_leaf(p, &vector, data_type, 0);
            }
            else
            {
                value = spvs_input_leaf(p, ptr, data_type, comps);
            }
            break;

        case VAR_CBUFFER:
        case VAR_BUFFER:
        case VAR_TGSM:
            if (!whole)
            {
                /* A component is a scalar of its own in memory. */
                if (ptr->has_dyn_comp)
                {
                    struct spvs_pointer scalar = *ptr;

                    if (scalar.dyn_count == SPVS_MAX_DYN)
                        spvs_todo(p, "An access chain with more than %u indices that are not constants is not "
                                "implemented.", SPVS_MAX_DYN);
                    memset(&scalar.dyn[scalar.dyn_count], 0, sizeof(*scalar.dyn));
                    scalar.dyn[scalar.dyn_count].index = ptr->dyn_comp;
                    scalar.dyn[scalar.dyn_count++].byte_stride = ptr->comp_stride;
                    if (var->kind == VAR_CBUFFER)
                        return spvs_load_cb(p, &scalar, data_type, 1, 0);
                    return spvs_load_raw(p, &scalar, data_type, 1, 0);
                }
                if (var->kind == VAR_CBUFFER)
                    return spvs_load_cb(p, ptr, data_type, 1, ptr->comp * ptr->comp_stride);
                return spvs_load_raw(p, ptr, data_type, 1, ptr->comp * ptr->comp_stride);
            }
            if (ptr->comp_stride != 4 && comps > 1)
            {
                for (i = 0; i < comps; ++i)
                    scalars[i] = var->kind == VAR_CBUFFER
                            ? spvs_load_cb(p, ptr, data_type, 1, i * ptr->comp_stride)
                            : spvs_load_raw(p, ptr, data_type, 1, i * ptr->comp_stride);
                return spvs_construct(p, data_type, comps, scalars);
            }
            if (var->kind == VAR_CBUFFER)
                return spvs_load_cb(p, ptr, data_type, comps, 0);
            return spvs_load_raw(p, ptr, data_type, comps, 0);

        default:
            spvs_invalid(p, "A load from variable %u, which holds no values.", var->id);
    }

    if (ptr->comp >= 0)
        return spvs_comp(&value, ptr->comp);
    if (ptr->has_dyn_comp)
        return spvs_extract_dynamic(p, &value, comps, data_type, &ptr->dyn_comp);
    return value;
}

static void spvs_store_leaf(struct spvs_parser *p, const struct spvs_pointer *ptr,
        const struct vsir_src_operand *value)
{
    const struct spvs_type *type = ptr->type;
    struct spvs_variable *var = ptr->var;
    enum vsir_data_type data_type = type->data_type;
    bool whole = ptr->comp < 0 && !ptr->has_dyn_comp;
    struct vkd3d_shader_instruction *ins;
    struct vsir_src_operand old, new;
    unsigned int comps = type->comps, slot, i;

    spvs_check_type(p, type);
    if (spvs_selects_elements(p, ptr))
    {
        spvs_store_selected(p, ptr, value);
        return;
    }
    switch (var->kind)
    {
        case VAR_SSA:
            slot = var->slot_base + ptr->leaf;
            if (whole)
            {
                new = *value;
            }
            else
            {
                comps = p->slots[slot].comps;
                old = spvs_read_slot(p, slot, p->cur);
                if (ptr->comp >= 0)
                    new = spvs_insert(p, data_type, comps, &old, ptr->comp, value);
                else
                    new = spvs_insert_dynamic(p, &old, comps, data_type, &ptr->dyn_comp, value);
            }
            spvs_write_slot(p, slot, p->cur, &new);
            break;

        case VAR_MEMORY:
            if (ptr->has_dyn_comp)
            {
                struct spvs_pointer vector = *ptr;

                vector.has_dyn_comp = false;
                old = spvs_load_leaf(p, &vector);
                new = spvs_insert_dynamic(p, &old, VKD3D_VEC4_SIZE, data_type, &ptr->dyn_comp, value);
                value = &new;
                comps = VKD3D_VEC4_SIZE;
            }
        {
            struct vsir_operand reg;

            spvs_idxtemp_operand(p, &reg, ptr, data_type);
            ins = spvs_ins(p, VSIR_OP_MOV, 1, 1);
            vsir_dst_operand_init(&ins->dst[0], VSIR_REGISTER_NULL, data_type, 0);
            ins->dst[0].reg = reg;
            ins->dst[0].write_mask = ptr->comp >= 0 ? 1u << ptr->comp : (1u << comps) - 1;
            ins->src[0] = *value;
            if (ptr->comp >= 0)
                ins->src[0] = spvs_splat(value, VKD3D_VEC4_SIZE);
            break;
        }

        case VAR_BUFFER:
        case VAR_TGSM:
            if (ptr->has_dyn_comp)
            {
                struct spvs_pointer scalar = *ptr;

                if (scalar.dyn_count == SPVS_MAX_DYN)
                    spvs_todo(p, "An access chain with more than %u indices that are not constants is not "
                            "implemented.", SPVS_MAX_DYN);
                memset(&scalar.dyn[scalar.dyn_count], 0, sizeof(*scalar.dyn));
                scalar.dyn[scalar.dyn_count].index = ptr->dyn_comp;
                scalar.dyn[scalar.dyn_count++].byte_stride = ptr->comp_stride;
                spvs_store_raw(p, &scalar, 1, 0, value);
            }
            else if (ptr->comp >= 0)
            {
                spvs_store_raw(p, ptr, 1, ptr->comp * ptr->comp_stride, value);
            }
            else if (ptr->comp_stride != 4 && comps > 1)
            {
                for (i = 0; i < comps; ++i)
                {
                    new = spvs_comp(value, i);
                    spvs_store_raw(p, ptr, 1, i * ptr->comp_stride, &new);
                }
            }
            else
            {
                spvs_store_raw(p, ptr, comps, 0, value);
            }
            break;

        default:
            spvs_invalid(p, "A store to variable %u, which cannot be written.", var->id);
    }
}

/* Every leaf below a pointer, in the order of the leaves of its type. */
static void spvs_load(struct spvs_parser *p, const struct spvs_pointer *ptr, struct vsir_src_operand *leaves)
{
    const struct spvs_type *type = ptr->type;
    struct spvs_pointer child;
    unsigned int i, offset = 0;

    if (ptr->comp >= 0 || ptr->has_dyn_comp || spvs_type_is_numeric(type))
    {
        leaves[0] = spvs_load_leaf(p, ptr);
        return;
    }
    if (type->kind != ST_MATRIX && type->kind != ST_ARRAY && type->kind != ST_STRUCT)
        spvs_invalid(p, "A load of a type that has no values.");
    for (i = 0; i < type->count; ++i)
    {
        child = *ptr;
        spvs_access_const(p, &child, i);
        spvs_load(p, &child, &leaves[offset]);
        offset += child.type->leaf_count;
    }
}

static void spvs_store(struct spvs_parser *p, const struct spvs_pointer *ptr, const struct vsir_src_operand *leaves)
{
    const struct spvs_type *type = ptr->type;
    struct spvs_pointer child;
    unsigned int i, offset = 0;

    if (ptr->comp >= 0 || ptr->has_dyn_comp || spvs_type_is_numeric(type))
    {
        spvs_store_leaf(p, ptr, &leaves[0]);
        return;
    }
    if (type->kind != ST_MATRIX && type->kind != ST_ARRAY && type->kind != ST_STRUCT)
        spvs_invalid(p, "A store of a type that has no values.");
    for (i = 0; i < type->count; ++i)
    {
        child = *ptr;
        spvs_access_const(p, &child, i);
        spvs_store(p, &child, &leaves[offset]);
        offset += child.type->leaf_count;
    }
}

/* Inputs and outputs. */

struct spvs_io_walk
{
    struct spvs_variable *var;
    struct vsir_signature *signature;
    bool is_output;
    uint32_t location, component, flags, stream, index;
    int builtin;
    unsigned int leaf;
    bool skip;
};

#define SPVS_REGISTER_UNASSIGNED (~1u)

static unsigned int spvs_add_element(struct spvs_parser *p, struct vsir_signature *s, const char *name,
        unsigned int semantic_index, enum vkd3d_shader_sysval_semantic sysval, enum vsir_data_type data_type,
        unsigned int register_index, unsigned int mask, uint32_t flags, unsigned int stream)
{
    struct vsir_signature_element *e;
    unsigned int i;

    for (i = 0; i < s->element_count; ++i)
    {
        e = &s->elements[i];
        if (sysval != VKD3D_SHADER_SV_NONE && sysval != VKD3D_SHADER_SV_TARGET && e->sysval_semantic == sysval
                && e->semantic_index == semantic_index && e->stream_index == stream)
        {
            e->mask |= mask;
            e->used_mask |= mask;
            return i;
        }
    }

    spvs_reserve(p, (void **)&s->elements, &s->elements_capacity, s->element_count + 1, sizeof(*s->elements));
    e = &s->elements[s->element_count];
    memset(e, 0, sizeof(*e));
    if (!(e->semantic_name = vkd3d_strdup(name)))
        spvs_oom(p);
    e->sort_index = s->element_count;
    e->semantic_index = semantic_index;
    e->stream_index = stream;
    e->sysval_semantic = sysval;
    e->component_type = data_type == VSIR_DATA_F32 ? VKD3D_SHADER_COMPONENT_FLOAT
            : data_type == VSIR_DATA_I32 ? VKD3D_SHADER_COMPONENT_INT : VKD3D_SHADER_COMPONENT_UINT;
    e->register_index = register_index;
    e->register_count = 1;
    e->mask = mask;
    e->used_mask = mask;
    e->min_precision = VKD3D_SHADER_MINIMUM_PRECISION_NONE;
    e->target_location = register_index;
    e->interpolation_mode = VKD3DSIM_NONE;
    if (p->type == VKD3D_SHADER_TYPE_PIXEL && s == &p->program->input_signature)
    {
        if (data_type != VSIR_DATA_F32 || (flags & DECO_FLAT))
            e->interpolation_mode = VKD3DSIM_CONSTANT;
        else if (flags & DECO_NOPERSPECTIVE)
            e->interpolation_mode = flags & DECO_SAMPLE ? VKD3DSIM_LINEAR_NOPERSPECTIVE_SAMPLE
                    : flags & DECO_CENTROID ? VKD3DSIM_LINEAR_NOPERSPECTIVE_CENTROID
                    : VKD3DSIM_LINEAR_NOPERSPECTIVE;
        else
            e->interpolation_mode = flags & DECO_SAMPLE ? VKD3DSIM_LINEAR_SAMPLE
                    : flags & DECO_CENTROID ? VKD3DSIM_LINEAR_CENTROID : VKD3DSIM_LINEAR;
        if (sysval == VKD3D_SHADER_SV_POSITION)
            e->interpolation_mode = VKD3DSIM_LINEAR_NOPERSPECTIVE;
    }
    return s->element_count++;
}

/* The registers that a program in the DXIL parser's form reads and writes as scalars. */
static bool spvs_register_is_scalar(enum vsir_register_type type)
{
    switch (type)
    {
        case VSIR_REGISTER_PRIMID:
        case VSIR_REGISTER_SAMPLEMASK:
        case VSIR_REGISTER_DEPTHOUT:
        case VSIR_REGISTER_DEPTHOUTGE:
        case VSIR_REGISTER_DEPTHOUTLE:
        case VSIR_REGISTER_OUTSTENCILREF:
        case VSIR_REGISTER_OUTPOINTID:
            return true;
        default:
            return false;
    }
}

static void spvs_declare_register(struct spvs_parser *p, enum vsir_register_type reg_type,
        enum vsir_data_type data_type, unsigned int comps, bool output)
{
    struct vkd3d_shader_instruction *ins;

    if (bitmap_is_set(p->io_regs_declared, reg_type))
        return;
    bitmap_set(p->io_regs_declared, reg_type);
    ins = spvs_dcl(p, output ? VSIR_OP_DCL_OUTPUT : VSIR_OP_DCL_INPUT);
    vsir_dst_operand_init(&ins->declaration.dst, reg_type, data_type, 0);
    ins->declaration.dst.reg.dimension = spvs_register_is_scalar(reg_type) ? VSIR_DIMENSION_SCALAR
            : VSIR_DIMENSION_VEC4;
    ins->declaration.dst.write_mask = (1u << comps) - 1;
}

static void spvs_io_element(struct spvs_parser *p, struct spvs_io_walk *w, struct spvs_io_leaf *io,
        const char *name, unsigned int semantic_index, enum vkd3d_shader_sysval_semantic sysval,
        enum vsir_data_type data_type, unsigned int register_index, unsigned int comp, unsigned int comps)
{
    io->kind = IO_ELEMENT;
    io->comp = comp;
    io->reg_data_type = data_type;
    io->patch_file = w->signature == &p->program->patch_constant_signature;
    io->element = spvs_add_element(p, w->signature, name, semantic_index, sysval, data_type, register_index,
            ((1u << comps) - 1) << comp, w->flags, w->stream);
}

static void spvs_io_register(struct spvs_parser *p, struct spvs_io_walk *w, struct spvs_io_leaf *io,
        enum vsir_register_type reg_type, enum vsir_data_type data_type, unsigned int comps)
{
    io->kind = IO_REGISTER;
    io->reg_type = reg_type;
    io->reg_data_type = data_type;
    spvs_declare_register(p, reg_type, data_type, comps, w->is_output);
}

/* The leaves of a variable or block member that is a built-in. */
static void spvs_io_builtin(struct spvs_parser *p, struct spvs_io_walk *w, const struct spvs_type *type)
{
    struct spvs_io_leaf *io = &w->var->io[w->leaf];
    unsigned int i, count = type->leaf_count;
    bool pixel = p->type == VKD3D_SHADER_TYPE_PIXEL;
    struct spvs_slot_info *infos;

    infos = spvs_type_leaf_infos(p, type);
    for (i = 0; i < count; ++i)
    {
        io[i].kind = IO_IGNORED;
        io[i].builtin = w->builtin;
        io[i].comps = infos[i].comps;
        io[i].reg_data_type = infos[i].data_type;
    }
    w->leaf += count;
    if (w->skip)
    {
        for (i = 0; i < count; ++i)
            io[i].unused = true;
        return;
    }
    if (!count)
        return;

    switch (w->builtin)
    {
        case SpvBuiltInPosition:
            spvs_io_element(p, w, io, "SV_Position", 0, VKD3D_SHADER_SV_POSITION, VSIR_DATA_F32,
                    SPVS_REGISTER_UNASSIGNED, 0, 4);
            break;

        case SpvBuiltInFragCoord:
            spvs_io_element(p, w, io, "SV_Position", 0, VKD3D_SHADER_SV_POSITION, VSIR_DATA_F32,
                    SPVS_REGISTER_UNASSIGNED, 0, 4);
            break;

        case SpvBuiltInClipDistance:
        case SpvBuiltInCullDistance:
            for (i = 0; i < count && i < 8; ++i)
                spvs_io_element(p, w, &io[i], w->builtin == SpvBuiltInClipDistance ? "SV_ClipDistance"
                        : "SV_CullDistance", i / 4, w->builtin == SpvBuiltInClipDistance
                        ? VKD3D_SHADER_SV_CLIP_DISTANCE : VKD3D_SHADER_SV_CULL_DISTANCE, VSIR_DATA_F32,
                        SPVS_REGISTER_UNASSIGNED, i % 4, 1);
            break;

        case SpvBuiltInVertexId:
        case SpvBuiltInVertexIndex:
            spvs_io_element(p, w, io, "SV_VertexID", 0, VKD3D_SHADER_SV_VERTEX_ID, VSIR_DATA_U32,
                    SPVS_REGISTER_UNASSIGNED, 0, 1);
            break;

        case SpvBuiltInInstanceId:
        case SpvBuiltInInstanceIndex:
            spvs_io_element(p, w, io, "SV_InstanceID", 0, VKD3D_SHADER_SV_INSTANCE_ID, VSIR_DATA_U32,
                    SPVS_REGISTER_UNASSIGNED, 0, 1);
            break;

        case SpvBuiltInPrimitiveId:
            if (pixel || w->is_output)
                spvs_io_element(p, w, io, "SV_PrimitiveID", 0, VKD3D_SHADER_SV_PRIMITIVE_ID, VSIR_DATA_U32,
                        SPVS_REGISTER_UNASSIGNED, 0, 1);
            else
                spvs_io_register(p, w, io, VSIR_REGISTER_PRIMID, VSIR_DATA_U32, 1);
            break;

        case SpvBuiltInInvocationId:
            if (p->type == VKD3D_SHADER_TYPE_GEOMETRY)
                spvs_io_register(p, w, io, VSIR_REGISTER_GSINSTID, VSIR_DATA_U32, 1);
            else if (p->type == VKD3D_SHADER_TYPE_HULL)
                spvs_io_register(p, w, io, VSIR_REGISTER_OUTPOINTID, VSIR_DATA_U32, 1);
            break;

        case SpvBuiltInTessCoord:
            spvs_io_register(p, w, io, VSIR_REGISTER_TESSCOORD, VSIR_DATA_F32,
                    p->program->tess_domain == VKD3D_TESSELLATOR_DOMAIN_TRIANGLE ? 3 : 2);
            break;

        case SpvBuiltInTessLevelOuter:
        case SpvBuiltInTessLevelInner:
        {
            /* The factors of the domain; the module's arrays have four and two. */
            bool outer = w->builtin == SpvBuiltInTessLevelOuter;
            enum vkd3d_shader_sysval_semantic sysval;
            unsigned int rows;

            switch (p->program->tess_domain)
            {
                case VKD3D_TESSELLATOR_DOMAIN_QUAD:
                    sysval = outer ? VKD3D_SHADER_SV_TESS_FACTOR_QUADEDGE : VKD3D_SHADER_SV_TESS_FACTOR_QUADINT;
                    rows = outer ? 4 : 2;
                    break;
                case VKD3D_TESSELLATOR_DOMAIN_TRIANGLE:
                    sysval = outer ? VKD3D_SHADER_SV_TESS_FACTOR_TRIEDGE : VKD3D_SHADER_SV_TESS_FACTOR_TRIINT;
                    rows = outer ? 3 : 1;
                    break;
                default:
                    sysval = VKD3D_SHADER_SV_TESS_FACTOR_LINEDEN;
                    rows = outer ? 2 : 0;
                    break;
            }
            for (i = 0; i < count && i < rows; ++i)
            {
                if (p->program->tess_domain == VKD3D_TESSELLATOR_DOMAIN_LINE)
                {
                    spvs_io_element(p, w, &io[i], "SV_TessFactor", i, i ? VKD3D_SHADER_SV_TESS_FACTOR_LINEDET
                            : VKD3D_SHADER_SV_TESS_FACTOR_LINEDEN, VSIR_DATA_F32, SPVS_REGISTER_UNASSIGNED, 0, 1);
                }
                else
                {
                    spvs_io_element(p, w, &io[i], outer ? "SV_TessFactor" : "SV_InsideTessFactor", 0, sysval,
                            VSIR_DATA_F32, SPVS_REGISTER_UNASSIGNED, 0, 1);
                    w->signature->elements[io[i].element].register_count = rows;
                    io[i].row = i;
                }
                io[i].has_row = true;
            }
            break;
        }

        case SpvBuiltInLayer:
            spvs_io_element(p, w, io, "SV_RenderTargetArrayIndex", 0, VKD3D_SHADER_SV_RENDER_TARGET_ARRAY_INDEX,
                    VSIR_DATA_U32, SPVS_REGISTER_UNASSIGNED, 0, 1);
            break;

        case SpvBuiltInViewportIndex:
            spvs_io_element(p, w, io, "SV_ViewportArrayIndex", 0, VKD3D_SHADER_SV_VIEWPORT_ARRAY_INDEX,
                    VSIR_DATA_U32, SPVS_REGISTER_UNASSIGNED, 0, 1);
            break;

        case SpvBuiltInFrontFacing:
            spvs_io_element(p, w, io, "SV_IsFrontFace", 0, VKD3D_SHADER_SV_IS_FRONT_FACE, VSIR_DATA_U32,
                    SPVS_REGISTER_UNASSIGNED, 0, 1);
            break;

        case SpvBuiltInSampleId:
            spvs_io_element(p, w, io, "SV_SampleIndex", 0, VKD3D_SHADER_SV_SAMPLE_INDEX, VSIR_DATA_U32,
                    UINT_MAX, 0, 1);
            break;

        case SpvBuiltInSampleMask:
            if (w->is_output)
            {
                spvs_add_element(p, w->signature, "SV_Coverage", 0, VKD3D_SHADER_SV_COVERAGE, VSIR_DATA_U32,
                        UINT_MAX, 1, 0, 0);
                spvs_io_register(p, w, io, VSIR_REGISTER_SAMPLEMASK, VSIR_DATA_U32, 1);
            }
            else
            {
                spvs_io_register(p, w, io, VSIR_REGISTER_COVERAGE, VSIR_DATA_U32, 1);
            }
            break;

        case SpvBuiltInFragDepth:
            if (p->depth_mode == SpvExecutionModeDepthGreater)
            {
                spvs_add_element(p, w->signature, "SV_DepthGreaterEqual", 0, VKD3D_SHADER_SV_DEPTH_GREATER_EQUAL,
                        VSIR_DATA_F32, UINT_MAX, 1, 0, 0);
                spvs_io_register(p, w, io, VSIR_REGISTER_DEPTHOUTGE, VSIR_DATA_F32, 1);
            }
            else if (p->depth_mode == SpvExecutionModeDepthLess)
            {
                spvs_add_element(p, w->signature, "SV_DepthLessEqual", 0, VKD3D_SHADER_SV_DEPTH_LESS_EQUAL,
                        VSIR_DATA_F32, UINT_MAX, 1, 0, 0);
                spvs_io_register(p, w, io, VSIR_REGISTER_DEPTHOUTLE, VSIR_DATA_F32, 1);
            }
            else
            {
                spvs_add_element(p, w->signature, "SV_Depth", 0, VKD3D_SHADER_SV_DEPTH, VSIR_DATA_F32,
                        UINT_MAX, 1, 0, 0);
                spvs_io_register(p, w, io, VSIR_REGISTER_DEPTHOUT, VSIR_DATA_F32, 1);
            }
            break;

        case SpvBuiltInFragStencilRefEXT:
            spvs_add_element(p, w->signature, "SV_StencilRef", 0, VKD3D_SHADER_SV_STENCIL_REF, VSIR_DATA_U32,
                    UINT_MAX, 1, 0, 0);
            spvs_io_register(p, w, io, VSIR_REGISTER_OUTSTENCILREF, VSIR_DATA_U32, 1);
            break;

        case SpvBuiltInGlobalInvocationId:
            spvs_io_register(p, w, io, VSIR_REGISTER_THREADID, VSIR_DATA_U32, 3);
            break;
        case SpvBuiltInLocalInvocationId:
            spvs_io_register(p, w, io, VSIR_REGISTER_LOCALTHREADID, VSIR_DATA_U32, 3);
            break;
        case SpvBuiltInWorkgroupId:
            spvs_io_register(p, w, io, VSIR_REGISTER_THREADGROUPID, VSIR_DATA_U32, 3);
            break;
        case SpvBuiltInLocalInvocationIndex:
            spvs_io_register(p, w, io, VSIR_REGISTER_LOCALTHREADINDEX, VSIR_DATA_U32, 1);
            break;

        default:
            /* SamplePosition is computed where it is read; the others have no place in shader model 5 and
             * are refused where the module reads them. */
            break;
    }
}

static void spvs_io_walk(struct spvs_parser *p, struct spvs_io_walk *w, const struct spvs_type *type,
        const struct spvs_deco *deco, bool top)
{
    struct spvs_variable *var = w->var;
    struct spvs_io_leaf *io;
    unsigned int i;

    if (deco)
    {
        if (deco->flags & DECO_BUILTIN)
            w->builtin = deco->builtin;
        if (deco->flags & DECO_LOCATION)
            w->location = deco->location;
        if (deco->flags & DECO_COMPONENT)
            w->component = deco->component;
        if (deco->flags & DECO_STREAM)
            w->stream = deco->stream;
        if (deco->flags & DECO_INDEX)
            w->index = deco->index;
        w->flags |= deco->flags & (DECO_FLAT | DECO_NOPERSPECTIVE | DECO_CENTROID | DECO_SAMPLE | DECO_PATCH);
    }

    if (w->builtin >= 0)
    {
        spvs_io_builtin(p, w, type);
        return;
    }

    switch (type->kind)
    {
        case ST_STRUCT:
            for (i = 0; i < type->count; ++i)
            {
                struct spvs_io_walk member = *w;

                member.component = 0;
                /* A built-in of a block that the module leaves alone has no element. */
                member.skip = top && i < 64 && !((w->is_output ? var->members_written : var->members_used)
                        & ((uint64_t)1 << i));
                spvs_io_walk(p, &member, type->members[i], spvs_get_member_deco(p, type, i), false);
                w->leaf = member.leaf;
                if (member.builtin < 0)
                    w->location = member.location;
            }
            break;

        case ST_ARRAY:
        case ST_MATRIX:
            for (i = 0; i < type->count; ++i)
                spvs_io_walk(p, w, type->elem, NULL, false);
            break;

        case ST_BOOL:
        case ST_INT:
        case ST_FLOAT:
        case ST_VECTOR:
            spvs_check_type(p, type);
            io = &var->io[w->leaf++];
            io->builtin = -1;
            io->comps = type->comps;
            if (w->component + type->comps > VKD3D_VEC4_SIZE)
                spvs_invalid(p, "Variable %u has components beyond the fourth of its location.", var->id);
            if (w->is_output && p->type == VKD3D_SHADER_TYPE_PIXEL)
                spvs_io_element(p, w, io, "SV_Target", w->location + w->index, VKD3D_SHADER_SV_TARGET,
                        type->data_type, w->location + w->index, w->component, type->comps);
            else
                spvs_io_element(p, w, io, "LOCATION", w->location, VKD3D_SHADER_SV_NONE,
                        type->data_type, w->location, w->component, type->comps);
            ++w->location;
            break;

        default:
            spvs_invalid(p, "Variable %u has a type that an input or output cannot have.", var->id);
    }
}

static bool spvs_var_is_arrayed(struct spvs_parser *p, const struct spvs_variable *var)
{
    const struct spvs_deco *deco = &spvs_id(p, var->id)->deco;

    if (deco->flags & DECO_PATCH)
        return false;
    /* The built-ins of a primitive or an invocation have one value. */
    if ((deco->flags & DECO_BUILTIN) && deco->builtin != SpvBuiltInPosition && deco->builtin != SpvBuiltInPointSize
            && deco->builtin != SpvBuiltInClipDistance && deco->builtin != SpvBuiltInCullDistance)
        return false;
    if (var->storage_class == SpvStorageClassInput)
        return p->type == VKD3D_SHADER_TYPE_GEOMETRY || p->type == VKD3D_SHADER_TYPE_HULL
                || p->type == VKD3D_SHADER_TYPE_DOMAIN;
    return var->storage_class == SpvStorageClassOutput && p->type == VKD3D_SHADER_TYPE_HULL;
}

static void spvs_setup_io(struct spvs_parser *p, struct spvs_variable *var)
{
    struct vsir_program *program = p->program;
    const struct spvs_type *type = var->type;
    struct spvs_io_walk w = {0};

    w.var = var;
    w.is_output = var->storage_class == SpvStorageClassOutput;
    w.signature = w.is_output ? &program->output_signature : &program->input_signature;
    w.builtin = -1;
    var->patch = (p->type == VKD3D_SHADER_TYPE_HULL && w.is_output && !var->per_vertex)
            || (p->type == VKD3D_SHADER_TYPE_DOMAIN && !w.is_output && !var->per_vertex
            && (spvs_id(p, var->id)->deco.flags & (DECO_PATCH | DECO_BUILTIN)) != DECO_BUILTIN);
    if (p->type == VKD3D_SHADER_TYPE_DOMAIN && !w.is_output && !var->per_vertex
            && (spvs_id(p, var->id)->deco.flags & DECO_BUILTIN)
            && (spvs_id(p, var->id)->deco.builtin == SpvBuiltInTessLevelOuter
            || spvs_id(p, var->id)->deco.builtin == SpvBuiltInTessLevelInner))
        var->patch = true;
    if (var->patch)
        w.signature = &program->patch_constant_signature;
    w.skip = w.is_output && !var->written;
    if (var->per_vertex)
    {
        if (type->kind != ST_ARRAY)
            spvs_invalid(p, "Variable %u is not an array with an element for each vertex.", var->id);
        var->io_array = type->count;
        type = type->elem;
    }
    var->io = spvs_alloc(p, max(type->leaf_count, 1) * sizeof(*var->io));
    spvs_io_walk(p, &w, type, &spvs_id(p, var->id)->deco, true);
}

/* The tessellation factors of the domain in a domain shader's patch constant signature, whether the module
 * reads them or not: they are what every hull shader hands over, and a signature without them is one no
 * Direct3D compiler writes (wined3d sizes the patch constant registers by it). */
static void spvs_add_domain_factors(struct spvs_parser *p)
{
    struct vsir_signature *s = &p->program->patch_constant_signature;
    enum vkd3d_shader_sysval_semantic outer, inner;
    unsigned int outer_rows, inner_rows, i, old;

    switch (p->program->tess_domain)
    {
        case VKD3D_TESSELLATOR_DOMAIN_QUAD:
            outer = VKD3D_SHADER_SV_TESS_FACTOR_QUADEDGE;
            inner = VKD3D_SHADER_SV_TESS_FACTOR_QUADINT;
            outer_rows = 4;
            inner_rows = 2;
            break;
        case VKD3D_TESSELLATOR_DOMAIN_TRIANGLE:
            outer = VKD3D_SHADER_SV_TESS_FACTOR_TRIEDGE;
            inner = VKD3D_SHADER_SV_TESS_FACTOR_TRIINT;
            outer_rows = 3;
            inner_rows = 1;
            break;
        case VKD3D_TESSELLATOR_DOMAIN_LINE:
            for (i = 0; i < 2; ++i)
            {
                old = s->element_count;
                spvs_add_element(p, s, "SV_TessFactor", i, i ? VKD3D_SHADER_SV_TESS_FACTOR_LINEDET
                        : VKD3D_SHADER_SV_TESS_FACTOR_LINEDEN, VSIR_DATA_F32, SPVS_REGISTER_UNASSIGNED, 1, 0, 0);
                if (s->element_count != old)
                    s->elements[old].used_mask = 0;
            }
            return;
        default:
            return;
    }
    old = s->element_count;
    i = spvs_add_element(p, s, "SV_TessFactor", 0, outer, VSIR_DATA_F32, SPVS_REGISTER_UNASSIGNED, 1, 0, 0);
    if (s->element_count != old)
        s->elements[i].used_mask = 0;
    s->elements[i].register_count = outer_rows;
    old = s->element_count;
    i = spvs_add_element(p, s, "SV_InsideTessFactor", 0, inner, VSIR_DATA_F32, SPVS_REGISTER_UNASSIGNED, 1, 0, 0);
    if (s->element_count != old)
        s->elements[i].used_mask = 0;
    s->elements[i].register_count = inner_rows;
}

/* Registers for the elements of built-ins, after those of the locations. */
static void spvs_assign_registers(struct spvs_parser *p, struct vsir_signature *s)
{
    unsigned int i, j, next = 0;

    for (i = 0; i < s->element_count; ++i)
    {
        if (s->elements[i].register_index < SPVS_REGISTER_UNASSIGNED)
            next = max(next, s->elements[i].register_index + 1);
    }
    /* A built-in that one stage hands to the next has the same register in both, whatever locations each
     * of them uses: wined3d links stages by register. */
    for (i = 0; i < s->element_count && next <= 16 && s != &p->program->patch_constant_signature; ++i)
    {
        struct vsir_signature_element *e = &s->elements[i];
        unsigned int fixed;

        if (e->register_index != SPVS_REGISTER_UNASSIGNED)
            continue;
        switch (e->sysval_semantic)
        {
            case VKD3D_SHADER_SV_POSITION: fixed = 16; break;
            case VKD3D_SHADER_SV_CLIP_DISTANCE: fixed = 17 + min(e->semantic_index, 1); break;
            case VKD3D_SHADER_SV_CULL_DISTANCE: fixed = 19 + min(e->semantic_index, 1); break;
            case VKD3D_SHADER_SV_RENDER_TARGET_ARRAY_INDEX: fixed = 21; break;
            case VKD3D_SHADER_SV_VIEWPORT_ARRAY_INDEX: fixed = 22; break;
            case VKD3D_SHADER_SV_PRIMITIVE_ID: fixed = 23; break;
            default: continue;
        }
        e->register_index = fixed;
    }
    for (i = 0; i < s->element_count; ++i)
    {
        if (s->elements[i].register_index < SPVS_REGISTER_UNASSIGNED && next > 16)
            next = max(next, s->elements[i].register_index + 1);
    }
    for (i = 0; i < s->element_count; ++i)
    {
        struct vsir_signature_element *e = &s->elements[i];

        if (e->register_index != SPVS_REGISTER_UNASSIGNED)
            continue;
        e->register_index = next;
        next += max(e->register_count, 1);
        /* The distances of one kind after the fourth have the next register. */
        for (j = i + 1; j < s->element_count; ++j)
        {
            if (s->elements[j].register_index == SPVS_REGISTER_UNASSIGNED
                    && s->elements[j].sysval_semantic == e->sysval_semantic
                    && vsir_sysval_semantic_is_clip_cull(e->sysval_semantic))
                s->elements[j].register_index = next++;
        }
    }
    for (i = 0; i < s->element_count; ++i)
        s->elements[i].target_location = s->elements[i].register_index;
}

static struct vsir_src_operand spvs_io_operand(struct spvs_parser *p, const struct spvs_pointer *ptr,
        const struct spvs_io_leaf *io, enum vsir_data_type data_type, unsigned int comps)
{
    const struct vsir_signature *signature;
    struct vsir_src_operand src;
    unsigned int i, count = 0;

    if (io->kind == IO_REGISTER)
    {
        vsir_src_operand_init(&src, io->reg_type, io->reg_data_type, 0);
        if (spvs_register_is_scalar(io->reg_type))
        {
            src.reg.dimension = VSIR_DIMENSION_SCALAR;
            src.swizzle = 0;
            return src;
        }
        src.reg.dimension = VSIR_DIMENSION_VEC4;
        src.swizzle = spvs_swizzle(comps);
        return src;
    }
    /* An output: one of another control point, in a hull shader's fork phase. */
    signature = ptr->var->is_output ? &p->program->output_signature
            : io->patch_file ? &p->program->patch_constant_signature : &p->program->input_signature;
    vsir_src_operand_init(&src, ptr->var->is_output ? VSIR_REGISTER_OUTPUT
            : io->patch_file ? VSIR_REGISTER_PATCHCONST : VSIR_REGISTER_INPUT, io->reg_data_type, 0);
    src.reg.dimension = VSIR_DIMENSION_VEC4;
    if (io->has_row)
        src.reg.idx[count++].offset = io->row;
    if (ptr->var->per_vertex)
        spvs_set_index(p, &src.reg.idx[count++], ptr->vertex_dyn ? 0 : ptr->vertex,
                ptr->vertex_dyn ? &ptr->vertex_index : NULL);
    src.reg.idx[count++].offset = io->element;
    src.reg.idx_count = count;
    /* Relative to the first component of the element. */
    src.swizzle = 0;
    i = io->comp - vsir_write_mask_get_component_idx(signature->elements[io->element].mask);
    for (count = 0; count < VKD3D_VEC4_SIZE; ++count)
        vsir_swizzle_set_component(&src.swizzle, count, min(i + min(count, comps - 1), 3));
    (void)data_type;
    return src;
}

/* See VKD3D_SHADER_SPIRV_SOURCE_DRAW_PARAMETERS. */
static struct vsir_src_operand spvs_draw_parameter(struct spvs_parser *p, unsigned int component)
{
    struct vkd3d_shader_instruction *ins;
    struct vsir_src_operand src;

    if (!p->info || !(p->info->flags & VKD3D_SHADER_SPIRV_SOURCE_DRAW_PARAMETERS))
        spvs_unsupported(p, "a draw parameter built-in without the caller's constant buffer for it");
    if (!p->draw_parameters_declared)
    {
        p->draw_parameters_id = p->cbv_count++;
        ins = spvs_dcl(p, VSIR_OP_DCL_CONSTANT_BUFFER);
        ins->resource_type = VKD3D_SHADER_RESOURCE_BUFFER;
        ins->declaration.cb.size = 32;
        ins->declaration.cb.src.swizzle = VKD3D_SHADER_NO_SWIZZLE;
        ins->declaration.cb.src.modifiers = VKD3DSPSM_NONE;
        ins->declaration.cb.range.space = p->info->draw_parameter_space;
        ins->declaration.cb.range.first = p->info->draw_parameter_register;
        ins->declaration.cb.range.last = p->info->draw_parameter_register;
        vsir_operand_init(&ins->declaration.cb.src.reg, VSIR_REGISTER_CONSTBUFFER, VSIR_DATA_F32, 3);
        ins->declaration.cb.src.reg.idx[0].offset = p->draw_parameters_id;
        ins->declaration.cb.src.reg.idx[1].offset = p->info->draw_parameter_register;
        ins->declaration.cb.src.reg.idx[2].offset = p->info->draw_parameter_register;
        p->draw_parameters_declared = true;
    }
    vsir_src_operand_init(&src, VSIR_REGISTER_CONSTBUFFER, VSIR_DATA_U32, 3);
    src.reg.dimension = VSIR_DIMENSION_VEC4;
    src.reg.idx[0].offset = p->draw_parameters_id;
    src.reg.idx[1].offset = p->info->draw_parameter_register;
    src.reg.idx[2].offset = 0;
    src.swizzle = vkd3d_shader_create_swizzle(component, component, component, component);
    return src;
}

/* The first vertex (0) or first instance (1) of the draw; see VKD3D_SHADER_SPIRV_SOURCE_DRAW_ARGUMENTS. */
static struct vsir_src_operand spvs_draw_base(struct spvs_parser *p, unsigned int component)
{
    struct vsir_src_operand src = spvs_draw_parameter(p, component), offset;
    struct vkd3d_shader_instruction *ins;
    unsigned int id;

    if (!(p->info->flags & VKD3D_SHADER_SPIRV_SOURCE_DRAW_ARGUMENTS))
        return src;
    offset = src;
    offset.swizzle = vkd3d_shader_create_swizzle(3, 3, 3, 3);
    if (!component)
    {
        /* The second vector's fourth component. */
        src.reg.idx[2].offset = 1;
        src.swizzle = vkd3d_shader_create_swizzle(3, 3, 3, 3);
    }
    if (!p->draw_arguments_declared)
    {
        struct vkd3d_shader_resource *resource;

        p->draw_arguments_id = p->srv_count++;
        ins = spvs_dcl(p, VSIR_OP_DCL_RESOURCE_RAW);
        ins->resource_type = VKD3D_SHADER_RESOURCE_BUFFER;
        resource = &ins->declaration.raw_resource.resource;
        resource->range.space = p->info->draw_parameter_space;
        resource->range.first = p->info->draw_argument_register;
        resource->range.last = p->info->draw_argument_register;
        resource->reg.modifiers = 0;
        resource->reg.shift = 0;
        vsir_operand_init(&resource->reg.reg, VSIR_REGISTER_RESOURCE, VSIR_DATA_UNUSED, 3);
        resource->reg.reg.idx[0].offset = p->draw_arguments_id;
        resource->reg.reg.idx[1].offset = p->info->draw_argument_register;
        resource->reg.reg.idx[2].offset = p->info->draw_argument_register;
        resource->reg.write_mask = 0;
        p->program->global_flags |= VKD3DSGF_ENABLE_RAW_AND_STRUCTURED_BUFFERS;
        p->draw_arguments_declared = true;
    }
    ins = spvs_ins(p, VSIR_OP_LD_RAW, 1, 2);
    id = p->program->ssa_count++;
    spvs_ssa_dst(&ins->dst[0], id, VSIR_DATA_U32, 2);
    ins->src[0] = offset;
    vsir_src_operand_init(&ins->src[1], VSIR_REGISTER_RESOURCE, VSIR_DATA_UNUSED, 2);
    ins->src[1].reg.dimension = VSIR_DIMENSION_VEC4;
    ins->src[1].reg.idx[0].offset = p->draw_arguments_id;
    ins->src[1].reg.idx[1].offset = p->info->draw_argument_register;
    ins->src[1].swizzle = spvs_swizzle(2);
    offset = spvs_ssa(id, VSIR_DATA_U32, 2);
    return spvs_op2(p, VSIR_OP_IADD, VSIR_DATA_U32, 1, src, spvs_comp(&offset, component));
}

static struct vsir_src_operand spvs_input_leaf(struct spvs_parser *p, const struct spvs_pointer *ptr,
        enum vsir_data_type data_type, unsigned int comps)
{
    const struct spvs_variable *var = ptr->var;
    const struct spvs_io_leaf *io = &var->io[ptr->leaf];
    struct vsir_src_operand src, w;

    if (ptr->dyn_count)
        spvs_invalid(p, "Input variable %u is indexed with a value.", var->id);
    if (var->per_vertex && !ptr->has_vertex)
        spvs_invalid(p, "An input with an element for each vertex is read without a vertex.");
    if (!comps)
        comps = io->comps;

    if (io->builtin == SpvBuiltInInvocationId && p->hs_fork)
        return spvs_const(data_type, p->invocation);
    if (io->builtin == SpvBuiltInPatchVertices)
        return spvs_const(data_type, p->program->input_control_point_count);

    if (io->kind == IO_IGNORED || io->unused)
    {
        struct vkd3d_shader_instruction *ins;

        switch (io->builtin)
        {
            case SpvBuiltInPointSize:
                return spvs_splat_value(spvs_f32(1.0f), comps);

            case SpvBuiltInSamplePosition:
            {
                /* The position of the sample from the centre of the pixel, in -0.5 to 0.5. */
                struct vsir_signature *s = &p->program->input_signature;
                unsigned int element, id = p->program->ssa_count++;

                element = spvs_add_element(p, s, "SV_SampleIndex", 0, VKD3D_SHADER_SV_SAMPLE_INDEX,
                        VSIR_DATA_U32, UINT_MAX, 1, 0, 0);
                ins = spvs_ins(p, VSIR_OP_SAMPLE_POS, 1, 2);
                spvs_ssa_dst(&ins->dst[0], id, VSIR_DATA_F32, 4);
                vsir_src_operand_init(&ins->src[0], VSIR_REGISTER_RASTERIZER, VSIR_DATA_UNUSED, 0);
                ins->src[0].reg.dimension = VSIR_DIMENSION_VEC4;
                ins->src[0].swizzle = VKD3D_SHADER_NO_SWIZZLE;
                vsir_src_operand_init(&ins->src[1], VSIR_REGISTER_INPUT, VSIR_DATA_U32, 1);
                ins->src[1].reg.idx[0].offset = element;
                ins->src[1].reg.dimension = VSIR_DIMENSION_VEC4;
                ins->src[1].swizzle = 0;
                src = spvs_ssa(id, VSIR_DATA_F32, 2);
                return spvs_op2(p, VSIR_OP_ADD, VSIR_DATA_F32, 2, src,
                        spvs_splat_value(spvs_f32(0.5f), 2));
            }

            /* Subgroups have one invocation. */
            case SpvBuiltInSubgroupSize:
                return spvs_const(data_type, 1);
            case SpvBuiltInSubgroupLocalInvocationId:
                return spvs_const(data_type, 0);

            case SpvBuiltInHelperInvocation:
                spvs_unsupported(p, "the HelperInvocation built-in");
            case SpvBuiltInPointCoord:
                spvs_unsupported(p, "the PointCoord built-in");
            case SpvBuiltInNumWorkgroups:
            {
                /* The second vector of the draw parameters. */
                static const unsigned int xyz[VKD3D_VEC4_SIZE] = {0, 1, 2, 2};

                src = spvs_draw_parameter(p, 0);
                src.reg.idx[2].offset = 1;
                src.swizzle = VKD3D_SHADER_NO_SWIZZLE;
                return spvs_typed(spvs_select(&src, 3, xyz), data_type);
            }
            case SpvBuiltInBaseVertex:
                return spvs_typed(spvs_draw_base(p, 0), data_type);
            case SpvBuiltInBaseInstance:
                return spvs_typed(spvs_draw_base(p, 1), data_type);
            case SpvBuiltInDrawIndex:
                return spvs_typed(spvs_draw_parameter(p, 2), data_type);
            case SpvBuiltInViewIndex:
                spvs_unsupported(p, "the ViewIndex built-in");
            default:
                spvs_todo(p, "Input built-in %d is not implemented.", io->builtin);
        }
    }

    src = spvs_io_operand(p, ptr, io, data_type, comps);
    if (ptr->var->per_vertex && ptr->vertex_dyn)
        src = spvs_op1(p, VSIR_OP_MOV, io->reg_data_type, comps, src);

    switch (io->builtin)
    {
        case SpvBuiltInFragCoord:
            /* The fourth component is 1 / w in Vulkan. */
            w = spvs_op2(p, VSIR_OP_DIV, VSIR_DATA_F32, 1, spvs_f32(1.0f), spvs_comp(&src, 3));
            return spvs_insert(p, VSIR_DATA_F32, 4, &src, 3, &w);

        case SpvBuiltInFrontFacing:
            return spvs_op2(p, VSIR_OP_INE, VSIR_DATA_BOOL, 1, src, spvs_u32(0));

        case SpvBuiltInVertexIndex:
        case SpvBuiltInInstanceIndex:
            if (!p->info || !(p->info->flags & VKD3D_SHADER_SPIRV_SOURCE_DRAW_PARAMETERS))
                return spvs_typed(src, data_type);
            return spvs_op2(p, VSIR_OP_IADD, data_type, 1, spvs_typed(src, data_type),
                    spvs_typed(io->builtin == SpvBuiltInInstanceIndex ? spvs_draw_base(p, 1) : spvs_draw_parameter(p, 0), data_type));

        default:
            return spvs_typed(src, data_type);
    }
}

/* Writes the outputs to their registers. */
static void spvs_flush_outputs(struct spvs_parser *p, unsigned int stream)
{
    struct vsir_signature *s = &p->program->output_signature;
    struct vkd3d_shader_instruction *ins;
    struct vsir_src_operand value;
    unsigned int i, j;

    for (i = 0; i < p->output_count; ++i)
    {
        struct spvs_variable *var = p->outputs[i];
        const struct spvs_type *type = spvs_var_value_type(var);

        /* A hull shader writes its control point in one phase and the patch constants in the other. */
        if (p->type == VKD3D_SHADER_TYPE_HULL && p->hs_fork == var->per_vertex)
            continue;
        for (j = 0; j < type->leaf_count; ++j)
        {
            const struct spvs_io_leaf *io = &var->io[j];

            if (io->kind == IO_IGNORED || io->unused)
                continue;
            if (io->kind == IO_ELEMENT && !io->patch_file && s->elements[io->element].stream_index != stream)
                continue;
            /* One leaf at a time: the others may have no place. */
            if (var->kind == VAR_SSA)
            {
                value = spvs_read_slot(p, var->slot_base + j, p->cur);
            }
            else
            {
                struct vsir_src_operand src;

                vsir_src_operand_init(&src, VSIR_REGISTER_IDXTEMP, io->reg_data_type, 2);
                src.reg.dimension = VSIR_DIMENSION_VEC4;
                src.reg.idx[0].offset = var->idxtemp;
                src.reg.idx[1].offset = j;
                src.swizzle = spvs_swizzle(io->comps);
                value = src;
            }
            if (value.reg.type == VSIR_REGISTER_UNDEF)
                continue;

            if (io->builtin == SpvBuiltInPosition && p->flip_y)
            {
                struct vsir_src_operand y = spvs_op1(p, VSIR_OP_NEG, VSIR_DATA_F32, 1, spvs_comp(&value, 1));

                value = spvs_insert(p, VSIR_DATA_F32, 4, &value, 1, &y);
            }

            ins = spvs_ins(p, VSIR_OP_MOV, 1, 1);
            if (io->kind == IO_REGISTER)
            {
                vsir_dst_operand_init(&ins->dst[0], io->reg_type, io->reg_data_type, 0);
                ins->dst[0].reg.dimension = spvs_register_is_scalar(io->reg_type) ? VSIR_DIMENSION_SCALAR
                        : VSIR_DIMENSION_VEC4;
                ins->dst[0].write_mask = (1u << io->comps) - 1;
                ins->src[0] = spvs_typed(value, io->reg_data_type);
            }
            else
            {
                unsigned int count = 0;

                vsir_dst_operand_init(&ins->dst[0], io->patch_file ? VSIR_REGISTER_PATCHCONST
                        : VSIR_REGISTER_OUTPUT, io->reg_data_type, 0);
                if (io->has_row)
                    ins->dst[0].reg.idx[count++].offset = io->row;
                if (var->per_vertex)
                {
                    /* The control point of the invocation. */
                    if (!(ins->dst[0].reg.idx[count].rel_addr = vsir_program_create_outpointid_param(p->program)))
                        spvs_oom(p);
                    ins->dst[0].reg.idx[count++].offset = 0;
                }
                ins->dst[0].reg.idx[count++].offset = io->element;
                ins->dst[0].reg.idx_count = count;
                ins->dst[0].reg.dimension = VSIR_DIMENSION_VEC4;
                ins->dst[0].write_mask = ((1u << io->comps) - 1) << io->comp;
                /* The swizzle of a move is positional. */
                if (value.reg.dimension == VSIR_DIMENSION_VEC4 && io->comp)
                {
                    unsigned int sel[VKD3D_VEC4_SIZE], k;

                    if (value.reg.type == VSIR_REGISTER_IMMCONST)
                    {
                        for (k = 0; k < VKD3D_VEC4_SIZE; ++k)
                            sel[k] = k < io->comp ? 0 : min(k - io->comp, io->comps - 1);
                        value = spvs_select(&value, VKD3D_VEC4_SIZE, sel);
                    }
                    else
                    {
                        uint32_t swizzle = 0;

                        for (k = 0; k < VKD3D_VEC4_SIZE; ++k)
                            vsir_swizzle_set_component(&swizzle, k, vsir_swizzle_get_component(value.swizzle,
                                    k < io->comp ? 0 : min(k - io->comp, io->comps - 1)));
                        value.swizzle = swizzle;
                    }
                }
                ins->src[0] = value;
            }
        }
    }
}

/* Descriptors. */

static unsigned int spvs_block_type_size(struct spvs_parser *p, const struct spvs_type *type, bool row_major,
        unsigned int matrix_stride)
{
    const struct spvs_deco *deco;
    unsigned int i, size = 0;

    switch (type->kind)
    {
        case ST_BOOL:
        case ST_INT:
        case ST_FLOAT:
        case ST_VECTOR:
            return type->comps * 4;

        case ST_MATRIX:
            if (row_major)
                return (type->elem->count - 1) * matrix_stride + type->count * 4;
            return (type->count - 1) * matrix_stride + type->elem->count * 4;

        case ST_ARRAY:
            deco = &spvs_id(p, type->id)->deco;
            if (!type->count)
                return 0;
            return (type->count - 1) * deco->array_stride
                    + spvs_block_type_size(p, type->elem, row_major, matrix_stride);

        case ST_STRUCT:
            for (i = 0; i < type->count; ++i)
            {
                deco = spvs_get_member_deco(p, type, i);
                size = max(size, deco->offset + spvs_block_type_size(p, type->members[i],
                        deco->flags & DECO_MATRIX_STRIDE ? !!(deco->flags & DECO_ROW_MAJOR) : row_major,
                        deco->flags & DECO_MATRIX_STRIDE ? deco->matrix_stride : matrix_stride));
            }
            return size;

        default:
            return 0;
    }
}

static void spvs_init_range(struct vkd3d_shader_resource *resource, enum vsir_register_type reg_type,
        unsigned int id, const struct spvs_variable *var)
{
    struct vsir_register_range range;

    range.space = var->set;
    range.first = var->binding;
    range.last = var->array_count == ~0u ? ~0u : var->binding + max(var->array_count, 1) - 1;
    resource->reg.modifiers = 0;
    resource->reg.shift = 0;
    vsir_operand_init(&resource->reg.reg, reg_type, VSIR_DATA_UNUSED, 3);
    resource->reg.reg.idx[0].offset = id;
    resource->reg.reg.idx[1].offset = range.first;
    resource->reg.reg.idx[2].offset = range.last;
    resource->range = range;
}

static enum vkd3d_shader_resource_type spvs_resource_type(struct spvs_parser *p, const struct spvs_type *image)
{
    switch (image->dim)
    {
        case SpvDim1D:
            return image->arrayed ? VKD3D_SHADER_RESOURCE_TEXTURE_1DARRAY : VKD3D_SHADER_RESOURCE_TEXTURE_1D;
        case SpvDim2D:
        case SpvDimRect:
        case SpvDimSubpassData:
            if (image->ms)
                return image->arrayed ? VKD3D_SHADER_RESOURCE_TEXTURE_2DMSARRAY
                        : VKD3D_SHADER_RESOURCE_TEXTURE_2DMS;
            return image->arrayed ? VKD3D_SHADER_RESOURCE_TEXTURE_2DARRAY : VKD3D_SHADER_RESOURCE_TEXTURE_2D;
        case SpvDim3D:
            return VKD3D_SHADER_RESOURCE_TEXTURE_3D;
        case SpvDimCube:
            return image->arrayed ? VKD3D_SHADER_RESOURCE_TEXTURE_CUBEARRAY : VKD3D_SHADER_RESOURCE_TEXTURE_CUBE;
        case SpvDimBuffer:
            return VKD3D_SHADER_RESOURCE_BUFFER;
        default:
            spvs_todo(p, "Image dimension %u is not implemented.", image->dim);
    }
}

static enum vsir_data_type spvs_image_data_type(struct spvs_parser *p, const struct spvs_type *image)
{
    spvs_check_type(p, image->elem);
    if (image->elem->kind == ST_FLOAT)
        return VSIR_DATA_F32;
    if (image->elem->kind == ST_INT)
        return image->elem->is_signed ? VSIR_DATA_I32 : VSIR_DATA_U32;
    spvs_invalid(p, "An image has a sampled type that is not a number.");
}

static void spvs_setup_descriptor(struct spvs_parser *p, struct spvs_variable *var)
{
    const struct spvs_deco *deco = &spvs_id(p, var->id)->deco, *type_deco;
    const struct spvs_type *type = var->type;
    struct vkd3d_shader_instruction *ins;
    enum vsir_data_type data_type;
    unsigned int i;

    if (type->kind == ST_ARRAY || type->kind == ST_RUNTIME_ARRAY)
    {
        var->array_count = type->kind == ST_ARRAY ? type->count : ~0u;
        if (!var->array_count)
            spvs_invalid(p, "Variable %u is an array of no descriptors.", var->id);
        type = type->elem;
        if (type->kind == ST_ARRAY || type->kind == ST_RUNTIME_ARRAY)
            spvs_todo(p, "An array of arrays of descriptors is not implemented.");
    }
    var->set = deco->set;
    var->binding = deco->binding;

    if (var->storage_class == SpvStorageClassPushConstant)
    {
        var->set = p->info ? p->info->push_constant_space : 0;
        var->binding = p->info ? p->info->push_constant_register : 0;
    }

    if (type->kind == ST_STRUCT)
    {
        type_deco = &spvs_id(p, type->id)->deco;
        if (var->storage_class == SpvStorageClassStorageBuffer || (type_deco->flags & DECO_BUFFER_BLOCK))
        {
            bool read_only = !!(deco->flags & DECO_NONWRITABLE);

            if (!read_only && type->count)
            {
                read_only = true;
                for (i = 0; i < type->count; ++i)
                    read_only &= !!(spvs_get_member_deco(p, type, i)->flags & DECO_NONWRITABLE);
            }
            var->kind = VAR_BUFFER;
            var->is_uav = !read_only && var->written;
            var->res_id = var->is_uav ? p->uav_count++ : p->srv_count++;
            ins = spvs_dcl(p, var->is_uav ? VSIR_OP_DCL_UAV_RAW : VSIR_OP_DCL_RESOURCE_RAW);
            ins->resource_type = VKD3D_SHADER_RESOURCE_BUFFER;
            spvs_init_range(&ins->declaration.raw_resource.resource,
                    var->is_uav ? VSIR_REGISTER_UAV : VSIR_REGISTER_RESOURCE, var->res_id, var);
            ins->declaration.raw_resource.resource.reg.write_mask = 0;
            p->program->global_flags |= VKD3DSGF_ENABLE_RAW_AND_STRUCTURED_BUFFERS;
            return;
        }

        var->kind = VAR_CBUFFER;
        var->res_id = p->cbv_count++;
        var->block_size = spvs_block_type_size(p, type, false, 0);
        ins = spvs_dcl(p, VSIR_OP_DCL_CONSTANT_BUFFER);
        ins->resource_type = VKD3D_SHADER_RESOURCE_BUFFER;
        ins->declaration.cb.size = var->block_size;
        ins->declaration.cb.src.swizzle = VKD3D_SHADER_NO_SWIZZLE;
        ins->declaration.cb.src.modifiers = VKD3DSPSM_NONE;
        ins->declaration.cb.range.space = var->set;
        ins->declaration.cb.range.first = var->binding;
        ins->declaration.cb.range.last = var->array_count == ~0u ? ~0u
                : var->binding + max(var->array_count, 1) - 1;
        vsir_operand_init(&ins->declaration.cb.src.reg, VSIR_REGISTER_CONSTBUFFER, VSIR_DATA_F32, 3);
        ins->declaration.cb.src.reg.idx[0].offset = var->res_id;
        ins->declaration.cb.src.reg.idx[1].offset = ins->declaration.cb.range.first;
        ins->declaration.cb.src.reg.idx[2].offset = ins->declaration.cb.range.last;
        return;
    }

    var->kind = VAR_RESOURCE;
    if (type->kind == ST_SAMPLER || type->kind == ST_SAMPLED_IMAGE)
    {
        var->has_sampler = true;
        var->sampler_id = p->sampler_count++;
        var->sampler_dcl = p->dcl_count;
        ins = spvs_dcl(p, VSIR_OP_DCL_SAMPLER);
        ins->resource_type = VKD3D_SHADER_RESOURCE_NONE;
        ins->declaration.sampler.src.swizzle = VKD3D_SHADER_NO_SWIZZLE;
        ins->declaration.sampler.src.modifiers = VKD3DSPSM_NONE;
        ins->declaration.sampler.range.space = var->set;
        ins->declaration.sampler.range.first = var->binding;
        ins->declaration.sampler.range.last = var->array_count == ~0u ? ~0u
                : var->binding + max(var->array_count, 1) - 1;
        vsir_operand_init(&ins->declaration.sampler.src.reg, VSIR_REGISTER_SAMPLER, VSIR_DATA_UNUSED, 3);
        ins->declaration.sampler.src.reg.idx[0].offset = var->sampler_id;
        ins->declaration.sampler.src.reg.idx[1].offset = ins->declaration.sampler.range.first;
        ins->declaration.sampler.src.reg.idx[2].offset = ins->declaration.sampler.range.last;
    }
    if (type->kind == ST_SAMPLED_IMAGE)
        type = type->elem;
    if (type->kind != ST_IMAGE)
    {
        if (type->kind != ST_SAMPLER)
            spvs_invalid(p, "Variable %u has a type that a descriptor cannot have.", var->id);
        return;
    }

    var->has_texture = true;
    var->image_type = type;
    var->is_uav = type->sampled == 2 && type->dim != SpvDimSubpassData;
    var->res_id = var->is_uav ? p->uav_count++ : p->srv_count++;
    data_type = spvs_image_data_type(p, type);
    ins = spvs_dcl(p, var->is_uav ? VSIR_OP_DCL_UAV_TYPED : VSIR_OP_DCL);
    ins->resource_type = spvs_resource_type(p, type);
    for (i = 0; i < VKD3D_VEC4_SIZE; ++i)
        ins->declaration.semantic.resource_data_type[i] = data_type;
    ins->declaration.semantic.resource_type = ins->resource_type;
    spvs_init_range(&ins->declaration.semantic.resource, var->is_uav ? VSIR_REGISTER_UAV : VSIR_REGISTER_RESOURCE,
            var->res_id, var);
    ins->declaration.semantic.resource.reg.write_mask = VKD3DSP_WRITEMASK_ALL;
}

static void spvs_declare_idxtemp(struct spvs_parser *p, struct spvs_variable *var)
{
    struct spvs_slot_info *infos = spvs_type_leaf_infos(p, var->type);
    struct vkd3d_shader_instruction *ins;
    enum vsir_data_type data_type;
    unsigned int i;

    if (!var->type->leaf_count)
        spvs_invalid(p, "Variable %u has a type without values.", var->id);
    spvs_check_type(p, var->type);
    data_type = infos[0].data_type;
    for (i = 1; i < var->type->leaf_count; ++i)
    {
        if (infos[i].data_type != data_type)
            data_type = VSIR_DATA_U32;
    }
    if (data_type == VSIR_DATA_BOOL)
        data_type = VSIR_DATA_U32;
    var->idxtemp = p->idxtemp_count++;
    var->idxtemp_type = data_type;
    ins = spvs_dcl(p, VSIR_OP_DCL_INDEXABLE_TEMP);
    ins->declaration.indexable_temp.register_idx = var->idxtemp;
    ins->declaration.indexable_temp.register_size = var->type->leaf_count;
    ins->declaration.indexable_temp.alignment = 0;
    ins->declaration.indexable_temp.data_type = data_type;
    ins->declaration.indexable_temp.component_count = VKD3D_VEC4_SIZE;
    ins->declaration.indexable_temp.has_function_scope = false;
    ins->declaration.indexable_temp.initialiser = NULL;
}

/* The type of the values a variable holds: of an output with an element for each control point, the
 * element of the invocation. */
static const struct spvs_type *spvs_var_value_type(const struct spvs_variable *var)
{
    return var->is_output && var->per_vertex ? var->type->elem : var->type;
}

static void spvs_new_var_slots(struct spvs_parser *p, struct spvs_variable *var)
{
    const struct spvs_type *type = spvs_var_value_type(var);

    if (!type->leaf_count)
        spvs_invalid(p, "Variable %u has a type without values.", var->id);
    spvs_check_type(p, type);
    var->slot_base = spvs_new_slots(p, type->leaf_count);
    spvs_leaf_infos(type, &p->slots[var->slot_base]);
}

static struct spvs_variable *spvs_setup_variable(struct spvs_parser *p, struct spvs_variable *var)
{
    struct vkd3d_shader_instruction *ins;
    struct vsir_tgsm *tgsm;

    if (var->kind != VAR_NONE)
        return var;

    switch (var->storage_class)
    {
        case SpvStorageClassOutput:
            var->is_output = true;
            var->per_vertex = spvs_var_is_arrayed(p, var);
            spvs_setup_io(p, var);
            spvs_reserve(p, (void **)&p->outputs, &p->output_capacity, p->output_count + 1, sizeof(*p->outputs));
            p->outputs[p->output_count++] = var;
            /* fall through */
        case SpvStorageClassFunction:
        case SpvStorageClassPrivate:
            if (var->dynamic && p->type != VKD3D_SHADER_TYPE_HULL)
            {
                var->kind = VAR_MEMORY;
                spvs_declare_idxtemp(p, var);
            }
            else
            {
                var->kind = VAR_SSA;
                spvs_new_var_slots(p, var);
            }
            break;

        case SpvStorageClassInput:
            var->kind = VAR_INPUT;
            var->per_vertex = spvs_var_is_arrayed(p, var);
            spvs_setup_io(p, var);
            break;

        case SpvStorageClassUniform:
        case SpvStorageClassUniformConstant:
        case SpvStorageClassStorageBuffer:
        case SpvStorageClassPushConstant:
            spvs_setup_descriptor(p, var);
            break;

        case SpvStorageClassWorkgroup:
            spvs_check_type(p, var->type);
            var->kind = VAR_TGSM;
            var->res_id = p->tgsm_count++;
            ins = spvs_dcl(p, VSIR_OP_DCL_TGSM_RAW);
            vsir_dst_operand_init(&ins->declaration.tgsm_raw.reg, VSIR_REGISTER_GROUPSHAREDMEM, VSIR_DATA_F32, 1);
            ins->declaration.tgsm_raw.reg.reg.idx[0].offset = var->res_id;
            ins->declaration.tgsm_raw.reg.reg.dimension = VSIR_DIMENSION_VEC4;
            ins->declaration.tgsm_raw.alignment = 4;
            ins->declaration.tgsm_raw.byte_count = max(var->type->scalar_count, 1) * 4;
            ins->declaration.tgsm_raw.zero_init = false;
            if (!(tgsm = vsir_program_add_tgsm(p->program, var->res_id, ins->declaration.tgsm_raw.byte_count, 0)))
                spvs_oom(p);
            tgsm->alignment = 4;
            p->program->global_flags |= VKD3DSGF_ENABLE_RAW_AND_STRUCTURED_BUFFERS;
            break;

        default:
            spvs_todo(p, "Storage class %u of variable %u is not implemented.", var->storage_class, var->id);
    }
    return var;
}

/* What the functions the entry point reaches do with the variables: which are used and written, and which
 * an access chain indexes with a value where shader model 5 has no register to index. */

struct spvs_root
{
    struct spvs_variable *var;
    /* Parameter of the function plus one. */
    unsigned int param;
    /* Member of the variable's structure plus one. */
    unsigned int member;
};

static void spvs_mark_root(struct spvs_parser *p, struct spvs_function *func, const struct spvs_root *root,
        bool written, bool dynamic, bool *changed)
{
    struct spvs_variable *var = root->var;
    uint64_t members = root->member && root->member <= 64 ? (uint64_t)1 << (root->member - 1) : ~(uint64_t)0;

    if (var)
    {
        if (!var->used || (written && !var->written) || (dynamic && !var->dynamic)
                || (var->members_used & members) != members
                || (written && (var->members_written & members) != members))
            *changed = true;
        var->used = true;
        var->written |= written;
        var->dynamic |= dynamic;
        var->members_used |= members;
        if (written)
            var->members_written |= members;
    }
    else if (root->param)
    {
        if ((written && !func->param_written[root->param - 1]) || (dynamic && !func->param_dynamic[root->param - 1]))
            *changed = true;
        func->param_written[root->param - 1] |= written;
        func->param_dynamic[root->param - 1] |= dynamic;
    }
}

/* Whether the first index of an access chain into the variable chooses a vertex or a descriptor. */
static bool spvs_var_has_outer_index(struct spvs_parser *p, const struct spvs_variable *var)
{
    const struct spvs_type *type = var->type;

    if (type->kind != ST_ARRAY && type->kind != ST_RUNTIME_ARRAY)
        return false;
    switch (var->storage_class)
    {
        case SpvStorageClassInput:
        case SpvStorageClassOutput:
            return spvs_var_is_arrayed(p, var);
        case SpvStorageClassUniform:
        case SpvStorageClassUniformConstant:
        case SpvStorageClassStorageBuffer:
            return true;
        default:
            return false;
    }
}

static void spvs_scan_function(struct spvs_parser *p, struct spvs_function *func, struct spvs_root *roots,
        bool *changed)
{
    const uint32_t *ins;
    unsigned int wc, i;
    struct spvs_id *e;
    SpvOp op;

    for (i = 0; i < func->param_count; ++i)
    {
        roots[func->params[i]].var = NULL;
        roots[func->params[i]].param = i + 1;
        roots[func->params[i]].member = 0;
    }

    for (ins = func->def; ins < func->end; ins += wc)
    {
        wc = ins[0] >> 16;
        op = ins[0] & 0xffff;

        switch (op)
        {
            case SpvOpVariable:
                if (wc >= 4 && spvs_id(p, ins[2])->kind == ID_NONE)
                {
                    spvs_parse_variable(p, ins, wc);
                    --p->var_count;
                }
                break;

            case SpvOpAccessChain:
            case SpvOpInBoundsAccessChain:
            {
                const struct spvs_type *type;
                struct spvs_root base = {0};
                bool dynamic = false;
                unsigned int first = 4;

                if (wc < 4)
                    spvs_invalid(p, "Invalid access chain.");
                spvs_id(p, ins[2]);
                e = spvs_id(p, ins[3]);
                if (e->kind == ID_VARIABLE)
                    base.var = e->u.var;
                else
                    base = roots[ins[3]];
                roots[ins[2]] = base;
                if (e->kind == ID_VARIABLE)
                {
                    type = base.var->type;
                    if (spvs_var_has_outer_index(p, base.var) && wc > 4)
                    {
                        type = type->elem;
                        ++first;
                    }
                    if (type->kind == ST_STRUCT && first < wc && spvs_is_constant(p, ins[first]))
                        roots[ins[2]].member = spvs_constant_u32(p, ins[first]) + 1;
                }
                /* An index that is the last one and gives a scalar may be a component of a vector, which
                 * needs no register; any other index that is not a constant goes into an array or a matrix. */
                type = spvs_type(p, ins[1])->elem;
                for (i = first; i < wc; ++i)
                {
                    if (spvs_is_constant(p, ins[i]))
                        continue;
                    if (i == wc - 1 && type && spvs_type_is_scalar(type) && base.var
                            && e->kind == ID_VARIABLE && base.var->type->kind == ST_VECTOR && wc == 5)
                        continue;
                    dynamic = true;
                }
                spvs_mark_root(p, func, &roots[ins[2]], false, dynamic, changed);
                break;
            }

            case SpvOpCopyObject:
                if (wc >= 4)
                {
                    spvs_id(p, ins[2]);
                    e = spvs_id(p, ins[3]);
                    if (e->kind == ID_VARIABLE)
                    {
                        roots[ins[2]].var = e->u.var;
                        roots[ins[2]].param = roots[ins[2]].member = 0;
                    }
                    else
                    {
                        roots[ins[2]] = roots[ins[3]];
                    }
                }
                break;

            case SpvOpFunctionCall:
            {
                struct spvs_function *callee;

                if (wc < 4 || spvs_id(p, ins[3])->kind != ID_FUNCTION)
                    spvs_invalid(p, "Invalid function call.");
                callee = spvs_id(p, ins[3])->u.func;
                if (!callee->reachable)
                {
                    callee->reachable = true;
                    *changed = true;
                }
                for (i = 4; i < wc && i - 4 < callee->param_count; ++i)
                {
                    struct spvs_root arg = {0};

                    e = spvs_id(p, ins[i]);
                    if (e->kind == ID_VARIABLE)
                        arg.var = e->u.var;
                    else
                        arg = roots[ins[i]];
                    if (arg.var || arg.param)
                        spvs_mark_root(p, func, &arg, callee->param_written[i - 4],
                                callee->param_dynamic[i - 4], changed);
                }
                break;
            }

            default:
            {
                /* A store, an atomic, a copy or a texel pointer may write what its pointer is at; a
                 * load or an image operation reads it. */
                unsigned int start, end;
                bool has_result = true;

                switch (op)
                {
                    case SpvOpStore:
                    case SpvOpAtomicStore:
                    case SpvOpImageWrite:
                        start = 1;
                        end = 2;
                        has_result = false;
                        break;
                    case SpvOpCopyMemory:
                        start = 1;
                        end = 3;
                        has_result = false;
                        break;
                    case SpvOpSampledImage:
                        start = 3;
                        end = 5;
                        break;
                    case SpvOpExtInst:
                        start = 5;
                        end = wc;
                        break;
                    case SpvOpLoad:
                    case SpvOpImageTexelPointer:
                    case SpvOpArrayLength:
                    case SpvOpImage:
                        start = 3;
                        end = 4;
                        break;
                    default:
                        start = 3;
                        end = (op >= SpvOpAtomicLoad && op <= SpvOpAtomicXor)
                                || (op >= SpvOpImageSampleImplicitLod && op <= SpvOpImageQuerySamples) ? 4 : 0;
                        break;
                }
                end = min(end, wc);
                for (i = start; i < end; ++i)
                {
                    struct spvs_root use = {0};
                    bool written;

                    if (!ins[i] || ins[i] >= p->bound)
                        continue;
                    if (p->ids[ins[i]].kind == ID_VARIABLE)
                        use.var = p->ids[ins[i]].u.var;
                    else
                        use = roots[ins[i]];
                    if (!use.var && !use.param)
                        continue;
                    written = i == start && (op == SpvOpStore || op == SpvOpCopyMemory
                            || op == SpvOpImageTexelPointer || op == SpvOpImageWrite
                            || (op >= SpvOpAtomicStore && op <= SpvOpAtomicXor));
                    spvs_mark_root(p, func, &use, written, false, changed);
                    /* What an image or a texel pointer was loaded from. */
                    if (i == start && has_result && wc > 2 && ins[2] && ins[2] < p->bound
                            && (op == SpvOpLoad || op == SpvOpImageTexelPointer || op == SpvOpSampledImage
                            || op == SpvOpImage))
                        roots[ins[2]] = use;
                }
                break;
            }
        }
    }
}

static void spvs_scan(struct spvs_parser *p)
{
    struct spvs_root *roots;
    bool changed;
    uint32_t id;

    roots = spvs_alloc(p, p->bound * sizeof(*roots));
    spvs_id(p, p->entry->function)->u.func->reachable = true;
    do
    {
        changed = false;
        for (id = 1; id < p->bound; ++id)
        {
            if (p->ids[id].kind == ID_FUNCTION && p->ids[id].u.func->reachable)
            {
                memset(roots, 0, p->bound * sizeof(*roots));
                spvs_scan_function(p, p->ids[id].u.func, roots, &changed);
            }
        }
    } while (changed);
}

/* Instructions. */

struct spvs_simple_op
{
    SpvOp op;
    enum vkd3d_shader_opcode opcode;
    unsigned int src_count;
    bool swap;
};

static const struct spvs_simple_op spvs_simple_ops[] =
{
    {SpvOpIAdd, VSIR_OP_IADD, 2},
    {SpvOpFAdd, VSIR_OP_ADD, 2},
    {SpvOpIMul, VSIR_OP_IMUL_LOW, 2},
    {SpvOpFMul, VSIR_OP_MUL, 2},
    {SpvOpFDiv, VSIR_OP_DIV, 2},
    {SpvOpUDiv, VSIR_OP_UDIV_SIMPLE, 2},
    {SpvOpUMod, VSIR_OP_UREM, 2},
    {SpvOpShiftRightLogical, VSIR_OP_USHR, 2},
    {SpvOpShiftRightArithmetic, VSIR_OP_ISHR, 2},
    {SpvOpShiftLeftLogical, VSIR_OP_ISHL, 2},
    {SpvOpBitwiseOr, VSIR_OP_OR, 2},
    {SpvOpBitwiseXor, VSIR_OP_XOR, 2},
    {SpvOpBitwiseAnd, VSIR_OP_AND, 2},
    {SpvOpNot, VSIR_OP_NOT, 1},
    {SpvOpLogicalOr, VSIR_OP_OR, 2},
    {SpvOpLogicalAnd, VSIR_OP_AND, 2},
    {SpvOpLogicalNot, VSIR_OP_NOT, 1},
    {SpvOpLogicalNotEqual, VSIR_OP_XOR, 2},
    {SpvOpIEqual, VSIR_OP_IEQ, 2},
    {SpvOpINotEqual, VSIR_OP_INE, 2},
    {SpvOpULessThan, VSIR_OP_ULT, 2},
    {SpvOpSLessThan, VSIR_OP_ILT, 2},
    {SpvOpUGreaterThan, VSIR_OP_ULT, 2, true},
    {SpvOpSGreaterThan, VSIR_OP_ILT, 2, true},
    {SpvOpUGreaterThanEqual, VSIR_OP_UGE, 2},
    {SpvOpSGreaterThanEqual, VSIR_OP_IGE, 2},
    {SpvOpULessThanEqual, VSIR_OP_UGE, 2, true},
    {SpvOpSLessThanEqual, VSIR_OP_IGE, 2, true},
    {SpvOpFOrdEqual, VSIR_OP_EQO, 2},
    {SpvOpFUnordNotEqual, VSIR_OP_NEU, 2},
    {SpvOpFOrdLessThan, VSIR_OP_LTO, 2},
    {SpvOpFOrdGreaterThan, VSIR_OP_LTO, 2, true},
    {SpvOpFOrdGreaterThanEqual, VSIR_OP_GEO, 2},
    {SpvOpFOrdLessThanEqual, VSIR_OP_GEO, 2, true},
    {SpvOpConvertFToU, VSIR_OP_FTOU, 1},
    {SpvOpConvertFToS, VSIR_OP_FTOI, 1},
    {SpvOpConvertSToF, VSIR_OP_ITOF, 1},
    {SpvOpConvertUToF, VSIR_OP_UTOF, 1},
    {SpvOpDPdx, VSIR_OP_DSX, 1},
    {SpvOpDPdy, VSIR_OP_DSY, 1},
    {SpvOpDPdxFine, VSIR_OP_DSX_FINE, 1},
    {SpvOpDPdyFine, VSIR_OP_DSY_FINE, 1},
    {SpvOpDPdxCoarse, VSIR_OP_DSX_COARSE, 1},
    {SpvOpDPdyCoarse, VSIR_OP_DSY_COARSE, 1},
    {SpvOpBitReverse, VSIR_OP_BFREV, 1},
    {SpvOpBitCount, VSIR_OP_COUNTBITS, 1},
    {SpvOpSNegate, VSIR_OP_INEG, 1},
    {SpvOpFNegate, VSIR_OP_NEG, 1},
};

static bool spvs_op_folds(SpvOp op)
{
    switch (op)
    {
        case SpvOpIAdd:
        case SpvOpIMul:
        case SpvOpShiftRightLogical:
        case SpvOpShiftRightArithmetic:
        case SpvOpShiftLeftLogical:
        case SpvOpBitwiseOr:
        case SpvOpBitwiseXor:
        case SpvOpBitwiseAnd:
        case SpvOpNot:
        case SpvOpLogicalOr:
        case SpvOpLogicalAnd:
        case SpvOpLogicalNot:
        case SpvOpLogicalNotEqual:
        case SpvOpIEqual:
        case SpvOpINotEqual:
        case SpvOpULessThan:
        case SpvOpSLessThan:
        case SpvOpUGreaterThan:
        case SpvOpSGreaterThan:
        case SpvOpUGreaterThanEqual:
        case SpvOpSGreaterThanEqual:
        case SpvOpULessThanEqual:
        case SpvOpSLessThanEqual:
        case SpvOpConvertSToF:
        case SpvOpConvertUToF:
        case SpvOpSNegate:
            return true;
        default:
            return false;
    }
}

/* A scalar operand of an operation on vectors, as a vector. */
static struct vsir_src_operand spvs_operand(struct spvs_parser *p, uint32_t id, unsigned int comps)
{
    struct vsir_src_operand leaf = spvs_leaf(p, id);

    if (comps > 1 && spvs_value_type(p, id)->comps == 1)
        return spvs_splat(&leaf, comps);
    return leaf;
}

static struct vsir_src_operand spvs_bool_not(struct spvs_parser *p, struct vsir_src_operand a, unsigned int comps)
{
    return spvs_op1(p, VSIR_OP_NOT, VSIR_DATA_BOOL, comps, a);
}

static struct vsir_src_operand spvs_unordered(struct spvs_parser *p, struct vsir_src_operand a,
        struct vsir_src_operand b, unsigned int comps)
{
    return spvs_op2(p, VSIR_OP_OR, VSIR_DATA_BOOL, comps, spvs_op2(p, VSIR_OP_NEU, VSIR_DATA_BOOL, comps, a, a),
            spvs_op2(p, VSIR_OP_NEU, VSIR_DATA_BOOL, comps, b, b));
}

/* Signed division and remainders from the unsigned division of the magnitudes. */
static struct vsir_src_operand spvs_signed_division(struct spvs_parser *p, SpvOp op, enum vsir_data_type data_type,
        unsigned int comps, struct vsir_src_operand a, struct vsir_src_operand b)
{
    struct vsir_src_operand ua, ub, q, n, sign, r, fix;

    a = spvs_typed(a, VSIR_DATA_I32);
    b = spvs_typed(b, VSIR_DATA_I32);
    ua = spvs_op2(p, VSIR_OP_IMAX, VSIR_DATA_I32, comps, a, spvs_op1(p, VSIR_OP_INEG, VSIR_DATA_I32, comps, a));
    if (b.reg.type == VSIR_REGISTER_IMMCONST)
    {
        unsigned int i;

        ub = b;
        for (i = 0; i < VKD3D_VEC4_SIZE; ++i)
            if ((int32_t)ub.reg.u.immconst_u32[i] < 0)
                ub.reg.u.immconst_u32[i] = -ub.reg.u.immconst_u32[i];
    }
    else
    {
        ub = spvs_op2(p, VSIR_OP_IMAX, VSIR_DATA_I32, comps, b, spvs_op1(p, VSIR_OP_INEG, VSIR_DATA_I32, comps, b));
    }
    ua = spvs_typed(ua, VSIR_DATA_U32);
    ub = spvs_typed(ub, VSIR_DATA_U32);
    q = spvs_op2(p, op == SpvOpSDiv ? VSIR_OP_UDIV_SIMPLE : VSIR_OP_UREM, VSIR_DATA_U32, comps, ua, ub);
    q = spvs_typed(q, VSIR_DATA_I32);
    n = spvs_op1(p, VSIR_OP_INEG, VSIR_DATA_I32, comps, q);
    if (op == SpvOpSDiv)
        sign = spvs_op2(p, VSIR_OP_XOR, VSIR_DATA_I32, comps, a, b);
    else
        sign = a;
    sign = spvs_op2(p, VSIR_OP_ILT, VSIR_DATA_BOOL, comps, sign,
            spvs_splat_value(spvs_i32(0), comps));
    r = spvs_op3(p, VSIR_OP_MOVC, VSIR_DATA_I32, comps, sign, n, q);
    if (op == SpvOpSMod)
    {
        /* The sign of the divisor: add it where the remainder is not zero and has the other sign. */
        fix = spvs_op2(p, VSIR_OP_XOR, VSIR_DATA_I32, comps, r, b);
        fix = spvs_op2(p, VSIR_OP_ILT, VSIR_DATA_BOOL, comps, fix,
                spvs_splat_value(spvs_i32(0), comps));
        fix = spvs_op2(p, VSIR_OP_AND, VSIR_DATA_BOOL, comps, fix, spvs_op2(p, VSIR_OP_INE, VSIR_DATA_BOOL, comps,
                r, spvs_splat_value(spvs_i32(0), comps)));
        r = spvs_op3(p, VSIR_OP_MOVC, VSIR_DATA_I32, comps, fix,
                spvs_op2(p, VSIR_OP_IADD, VSIR_DATA_I32, comps, r, b), r);
    }
    return spvs_typed(r, data_type);
}

static struct vsir_src_operand spvs_mul_matrix_vector(struct spvs_parser *p, const struct vsir_src_operand *columns,
        unsigned int column_count, unsigned int rows, const struct vsir_src_operand *vector)
{
    struct vsir_src_operand r;
    unsigned int i;

    r = spvs_op2(p, VSIR_OP_MUL, VSIR_DATA_F32, rows, columns[0],
            spvs_splat_value(spvs_comp(vector, 0), rows));
    for (i = 1; i < column_count; ++i)
        r = spvs_op3(p, VSIR_OP_MAD, VSIR_DATA_F32, rows, columns[i],
                spvs_splat_value(spvs_comp(vector, i), rows), r);
    return r;
}

static enum vkd3d_shader_opcode spvs_dot_opcode(unsigned int comps)
{
    return comps == 2 ? VSIR_OP_DP2 : comps == 3 ? VSIR_OP_DP3 : VSIR_OP_DP4;
}

static struct vsir_src_operand spvs_dot(struct spvs_parser *p, struct vsir_src_operand a, struct vsir_src_operand b,
        unsigned int comps)
{
    if (comps == 1)
        return spvs_op2(p, VSIR_OP_MUL, VSIR_DATA_F32, 1, a, b);
    return spvs_op2(p, spvs_dot_opcode(comps), VSIR_DATA_F32, 1, a, b);
}

/* Where indices lead in a value: the leaf, and the component if the last one goes into a vector. */
static const struct spvs_type *spvs_walk_indices(struct spvs_parser *p, const struct spvs_type *type,
        const uint32_t *indices, unsigned int count, unsigned int *leaf, int *comp)
{
    unsigned int i, j;

    *leaf = 0;
    *comp = -1;
    for (i = 0; i < count; ++i)
    {
        uint32_t index = indices[i];

        if (*comp >= 0)
            spvs_invalid(p, "An index goes into a scalar.");
        switch (type->kind)
        {
            case ST_VECTOR:
                if (index >= type->count)
                    spvs_invalid(p, "Component %u is out of the bounds of a vector.", index);
                *comp = index;
                type = type->elem;
                break;
            case ST_MATRIX:
            case ST_ARRAY:
                if (index >= type->count)
                    spvs_invalid(p, "Index %u is out of the bounds of a composite.", index);
                *leaf += index * type->elem->leaf_count;
                type = type->elem;
                break;
            case ST_STRUCT:
                if (index >= type->count)
                    spvs_invalid(p, "Member %u is out of the bounds of a structure.", index);
                for (j = 0; j < index; ++j)
                    *leaf += type->members[j]->leaf_count;
                type = type->members[index];
                break;
            default:
                spvs_invalid(p, "An index goes into a type that is not a composite.");
        }
    }
    return type;
}

static void spvs_set_pointer(struct spvs_parser *p, uint32_t id, struct spvs_pointer *ptr)
{
    struct spvs_value *value;

    spvs_id(p, id);
    value = &p->values[id];
    memset(value, 0, sizeof(*value));
    value->kind = VAL_POINTER;
    value->type = ptr->type;
    value->ptr = ptr;
}

static unsigned int spvs_label_block(struct spvs_parser *p, uint32_t label)
{
    struct spvs_id *e = spvs_id(p, label);

    if (e->kind != ID_LABEL)
        spvs_invalid(p, "Id %u is not a label.", label);
    if (e->block == ~0u)
        e->block = spvs_new_block(p, e->expected_preds);
    return e->block;
}

static void spvs_end_spirv_block(struct spvs_parser *p)
{
    if (p->cur_label)
        spvs_id(p, p->cur_label)->end_block = p->cur;
    p->cur_label = 0;
}

static void spvs_ret(struct spvs_parser *p)
{
    spvs_ins(p, VSIR_OP_RET, 0, 0);
    spvs_terminate(p, 0, NULL);
}

static void spvs_emit_function(struct spvs_parser *p, struct spvs_function *func, const uint32_t *call);
static void spvs_emit_image_op(struct spvs_parser *p, const uint32_t *ins, unsigned int wc);
static void spvs_emit_glsl(struct spvs_parser *p, const uint32_t *ins, unsigned int wc);
static void spvs_emit_atomic(struct spvs_parser *p, const uint32_t *ins, unsigned int wc);
static void spvs_emit_group(struct spvs_parser *p, const uint32_t *ins, unsigned int wc);

static void spvs_copy_value(struct spvs_parser *p, uint32_t dst, uint32_t src)
{
    struct spvs_id *e = spvs_id(p, src);

    spvs_id(p, dst);
    if (e->kind == ID_VARIABLE)
    {
        spvs_set_pointer(p, dst, spvs_pointer(p, src));
    }
    else if (e->kind == ID_CONSTANT)
    {
        const struct spvs_type *type = e->u.constant->type;
        struct vsir_src_operand *leaves = spvs_leaves(p, src);

        memcpy(spvs_set_value(p, dst, type), leaves, type->leaf_count * sizeof(*leaves));
    }
    else
    {
        if (p->values[src].kind == VAL_NONE)
            spvs_invalid(p, "Id %u is used before it has a value.", src);
        p->values[dst] = p->values[src];
    }
}

static void spvs_emit_instruction(struct spvs_parser *p, const uint32_t *ins, unsigned int wc)
{
    struct vsir_src_operand a, b, c, r, *leaves, *src_leaves, scalars[VKD3D_VEC4_SIZE];
    SpvOp op = ins[0] & 0xffff;
    const struct spvs_type *type = NULL, *src_type;
    struct vkd3d_shader_instruction *vins;
    struct spvs_slot_info *infos;
    unsigned int i, j, comps = 1, leaf;
    enum vsir_data_type dt = VSIR_DATA_UNUSED;
    struct spvs_pointer *ptr;
    uint32_t id = 0;
    int comp;

#define NEED(n) do { if (wc < (n)) spvs_invalid(p, "Instruction %u is too short.", op); } while (0)

    for (i = 0; i < ARRAY_SIZE(spvs_simple_ops); ++i)
    {
        const struct spvs_simple_op *simple = &spvs_simple_ops[i];

        if (simple->op != op)
            continue;
        NEED(3 + simple->src_count);
        type = spvs_type(p, ins[1]);
        if (!spvs_type_is_numeric(type))
            spvs_invalid(p, "Instruction %u has a result that is not a scalar or a vector.", op);
        spvs_check_type(p, type);
        comps = type->comps;
        p->precise = !!(spvs_id(p, ins[2])->deco.flags & DECO_NO_CONTRACTION);
        a = spvs_operand(p, ins[3], comps);
        /* Constants, as an inlined function or an invocation of a hull shader's fork phase has them. */
        if (spvs_op_folds(op) && a.reg.type == VSIR_REGISTER_IMMCONST)
        {
            uint32_t values[VKD3D_VEC4_SIZE];
            bool fold = true;

            if (simple->src_count == 2)
            {
                b = spvs_operand(p, ins[4], comps);
                fold = b.reg.type == VSIR_REGISTER_IMMCONST;
            }
            if (fold)
            {
                for (j = 0; j < comps; ++j)
                    values[j] = spvs_fold_scalar(p, op, type, type, a.reg.u.immconst_u32[j],
                            simple->src_count == 2 ? b.reg.u.immconst_u32[j] : 0, 0);
                spvs_set_leaf(p, ins[2], type, spvs_const_vec(type->data_type, comps, values));
                p->precise = false;
                return;
            }
        }
        /* The integer operands of an instruction have one type, whatever their signedness in the module. */
        if (type->kind != ST_BOOL && type->data_type != VSIR_DATA_F32 && type->data_type != VSIR_DATA_BOOL
                && data_type_is_integer(a.reg.data_type) && a.reg.type != VSIR_REGISTER_UNDEF)
            a = spvs_typed(a, type->data_type);
        if (simple->src_count == 1)
        {
            r = spvs_op1(p, simple->opcode, type->data_type, comps, a);
        }
        else
        {
            b = spvs_operand(p, ins[4], comps);
            if (data_type_is_integer(a.reg.data_type) && data_type_is_integer(b.reg.data_type)
                    && b.reg.type != VSIR_REGISTER_UNDEF)
                b = spvs_typed(b, a.reg.data_type);
            r = simple->swap ? spvs_op2(p, simple->opcode, type->data_type, comps, b, a)
                    : spvs_op2(p, simple->opcode, type->data_type, comps, a, b);
        }
        p->precise = false;
        spvs_set_leaf(p, ins[2], type, r);
        return;
    }

    switch (op)
    {
        case SpvOpNop:
        case SpvOpLine:
        case SpvOpNoLine:
        case SpvOpSelectionMerge:
        case SpvOpLoopMerge:
        case SpvOpFunctionParameter:
        case SpvOpFunction:
            return;

        case SpvOpLabel:
        case SpvOpBranch:
        case SpvOpBranchConditional:
        case SpvOpSwitch:
        case SpvOpReturn:
        case SpvOpReturnValue:
        case SpvOpKill:
        case SpvOpTerminateInvocation:
        case SpvOpUnreachable:
        case SpvOpVariable:
        case SpvOpPhi:
        case SpvOpFunctionCall:
            vkd3d_unreachable();

        case SpvOpStore:
            NEED(3);
            ptr = spvs_pointer(p, ins[1]);
            spvs_store(p, ptr, spvs_leaves(p, ins[2]));
            return;

        case SpvOpCopyMemory:
            NEED(3);
            ptr = spvs_pointer(p, ins[2]);
            leaves = spvs_alloc(p, max(ptr->type->leaf_count, 1) * sizeof(*leaves));
            spvs_load(p, ptr, leaves);
            spvs_store(p, spvs_pointer(p, ins[1]), leaves);
            return;

        case SpvOpEmitVertex:
        case SpvOpEmitStreamVertex:
        case SpvOpEndPrimitive:
        case SpvOpEndStreamPrimitive:
            i = op == SpvOpEmitStreamVertex || op == SpvOpEndStreamPrimitive ? spvs_constant_u32(p, ins[1]) : 0;
            if (op == SpvOpEmitVertex || op == SpvOpEmitStreamVertex)
                spvs_flush_outputs(p, i);
            vins = spvs_ins(p, op == SpvOpEmitVertex || op == SpvOpEmitStreamVertex ? VSIR_OP_EMIT_STREAM
                    : VSIR_OP_CUT_STREAM, 0, 1);
            vsir_src_operand_init(&vins->src[0], VSIR_REGISTER_STREAM, VSIR_DATA_UNUSED, 1);
            vins->src[0].reg.idx[0].offset = i;
            /* The outputs have no values after a vertex. */
            if (op == SpvOpEmitVertex || op == SpvOpEmitStreamVertex)
            {
                for (i = 0; i < p->output_count; ++i)
                {
                    struct spvs_variable *var = p->outputs[i];

                    if (var->kind != VAR_SSA)
                        continue;
                    for (j = 0; j < var->type->leaf_count; ++j)
                    {
                        a = spvs_undef(p->slots[var->slot_base + j].data_type, p->slots[var->slot_base + j].comps);
                        spvs_write_slot(p, var->slot_base + j, p->cur, &a);
                    }
                }
            }
            return;

        case SpvOpDemoteToHelperInvocation:
            vins = spvs_ins(p, VSIR_OP_DISCARD, 0, 1);
            vins->flags = VKD3D_SHADER_CONDITIONAL_OP_NZ;
            vins->src[0] = spvs_u32(~0u);
            return;

        case SpvOpControlBarrier:
        case SpvOpMemoryBarrier:
            /* Shader model 5 has one barrier: within the thread group, for its memory and its views. */
            if (p->type != VKD3D_SHADER_TYPE_COMPUTE)
                return;
            vins = spvs_ins(p, VSIR_OP_SYNC, 0, 0);
            vins->flags = VKD3DSSF_GROUP_SHARED_MEMORY | VKD3DSSF_THREAD_GROUP_UAV
                    | (op == SpvOpControlBarrier ? VKD3DSSF_THREAD_GROUP : 0);
            return;

        case SpvOpImageWrite:
        case SpvOpAtomicStore:
            if (op == SpvOpImageWrite)
                spvs_emit_image_op(p, ins, wc);
            else
                spvs_emit_atomic(p, ins, wc);
            return;

        default:
            break;
    }

    /* The others have a result type and a result. */
    NEED(3);
    type = spvs_type(p, ins[1]);
    id = ins[2];
    p->precise = !!(spvs_id(p, id)->deco.flags & DECO_NO_CONTRACTION);
    if (spvs_type_is_numeric(type))
    {
        comps = type->comps;
        dt = type->data_type;
    }

    switch (op)
    {
        case SpvOpUndef:
            spvs_check_type(p, type);
            infos = spvs_type_leaf_infos(p, type);
            leaves = spvs_set_value(p, id, type);
            for (i = 0; i < type->leaf_count; ++i)
                leaves[i] = spvs_undef(infos[i].data_type, infos[i].comps);
            break;

        case SpvOpLoad:
            NEED(4);
            ptr = spvs_pointer(p, ins[3]);
            if (spvs_type_is_opaque(type))
            {
                struct spvs_value *value = &p->values[id];

                if (ptr->var->kind != VAR_RESOURCE)
                    spvs_invalid(p, "An image or sampler is loaded from variable %u, which has none.",
                            ptr->var->id);
                memset(value, 0, sizeof(*value));
                value->type = type;
                value->kind = type->kind == ST_SAMPLER ? VAL_SAMPLER
                        : type->kind == ST_SAMPLED_IMAGE ? VAL_SAMPLED_IMAGE : VAL_IMAGE;
                value->ptr = value->sampler = ptr;
                break;
            }
            spvs_check_type(p, type);
            leaves = spvs_set_value(p, id, type);
            spvs_load(p, ptr, leaves);
            if (spvs_type_is_numeric(type) && leaves[0].reg.type != VSIR_REGISTER_UNDEF)
                leaves[0].reg.data_type = type->data_type;
            break;

        case SpvOpAccessChain:
        case SpvOpInBoundsAccessChain:
        {
            struct spvs_pointer *base;

            NEED(4);
            base = spvs_pointer(p, ins[3]);
            ptr = spvs_alloc(p, sizeof(*ptr));
            *ptr = *base;
            for (i = 4; i < wc; ++i)
            {
                a = spvs_leaf(p, ins[i]);
                /* An index may become a relative address of an operand. */
                if (a.reg.type != VSIR_REGISTER_IMMCONST)
                    a = spvs_plain(p, a, 1);
                if (a.reg.type == VSIR_REGISTER_UNDEF)
                    a = spvs_u32(0);
                if (spvs_id(p, ins[i])->deco.flags & DECO_NONUNIFORM)
                    ptr->nonuniform = true;
                spvs_access(p, ptr, &a);
            }
            if (spvs_id(p, id)->deco.flags & DECO_NONUNIFORM)
                ptr->nonuniform = true;
            spvs_set_pointer(p, id, ptr);
            break;
        }

        case SpvOpArrayLength:
        {
            const struct spvs_deco *deco;
            struct spvs_pointer array;
            unsigned int size_id;

            NEED(5);
            array = *spvs_pointer(p, ins[3]);
            if (array.var->kind != VAR_BUFFER)
                spvs_invalid(p, "OpArrayLength of a variable that is not a storage block.");
            spvs_access_const(p, &array, ins[4]);
            if (array.type->kind != ST_RUNTIME_ARRAY)
                spvs_invalid(p, "OpArrayLength of a member that is not a runtime array.");
            deco = &spvs_id(p, array.type->id)->deco;
            if (!deco->array_stride)
                spvs_invalid(p, "A runtime array has no stride.");
            vins = spvs_ins(p, VSIR_OP_BUFINFO, 1, 1);
            size_id = p->program->ssa_count++;
            spvs_ssa_dst(&vins->dst[0], size_id, VSIR_DATA_U32, 1);
            vsir_src_operand_init(&vins->src[0], VSIR_REGISTER_NULL, VSIR_DATA_UNUSED, 0);
            spvs_buffer_operand(p, &vins->src[0].reg, &array);
            vins->src[0].swizzle = VKD3D_SHADER_NO_SWIZZLE;
            r = spvs_ssa(size_id, VSIR_DATA_U32, 1);
            if (array.byte)
                r = spvs_op2(p, VSIR_OP_IADD, VSIR_DATA_U32, 1, r, spvs_u32(-array.byte));
            r = spvs_op2(p, VSIR_OP_UDIV_SIMPLE, VSIR_DATA_U32, 1, r, spvs_u32(deco->array_stride));
            spvs_set_leaf(p, id, type, r);
            break;
        }

        case SpvOpCopyObject:
        case SpvOpCopyLogical:
            NEED(4);
            spvs_copy_value(p, id, ins[3]);
            if (p->values[id].kind == VAL_LEAVES)
                p->values[id].type = type;
            break;

        case SpvOpISub:
            NEED(5);
            a = spvs_operand(p, ins[3], comps);
            b = spvs_operand(p, ins[4], comps);
            b = spvs_op1(p, VSIR_OP_INEG, dt, comps, b);
            spvs_set_leaf(p, id, type, spvs_op2(p, VSIR_OP_IADD, dt, comps, a, b));
            break;

        case SpvOpFSub:
            NEED(5);
            a = spvs_operand(p, ins[3], comps);
            b = spvs_plain(p, spvs_operand(p, ins[4], comps), comps);
            r = spvs_op2(p, VSIR_OP_ADD, dt, comps, a, spvs_neg(b));
            spvs_set_leaf(p, id, type, r);
            break;

        case SpvOpSDiv:
        case SpvOpSRem:
        case SpvOpSMod:
            NEED(5);
            spvs_set_leaf(p, id, type, spvs_signed_division(p, op, dt, comps, spvs_operand(p, ins[3], comps),
                    spvs_operand(p, ins[4], comps)));
            break;

        case SpvOpFRem:
        case SpvOpFMod:
            NEED(5);
            a = spvs_operand(p, ins[3], comps);
            b = spvs_operand(p, ins[4], comps);
            r = spvs_op2(p, VSIR_OP_DIV, dt, comps, a, b);
            r = spvs_op1(p, op == SpvOpFRem ? VSIR_OP_ROUND_Z : VSIR_OP_ROUND_NI, dt, comps, r);
            spvs_set_leaf(p, id, type, spvs_op3(p, VSIR_OP_MAD, dt, comps, spvs_neg(r), b, a));
            break;

        case SpvOpIAddCarry:
        case SpvOpISubBorrow:
        case SpvOpUMulExtended:
        case SpvOpSMulExtended:
        {
            const struct spvs_type *member;

            NEED(5);
            if (type->kind != ST_STRUCT || type->count != 2 || !spvs_type_is_numeric(type->members[0]))
                spvs_invalid(p, "Instruction %u has a result that is not a structure of two numbers.", op);
            member = type->members[0];
            comps = member->comps;
            dt = member->data_type;
            a = spvs_operand(p, ins[3], comps);
            b = spvs_operand(p, ins[4], comps);
            leaves = spvs_set_value(p, id, type);
            if (op == SpvOpIAddCarry)
            {
                leaves[0] = spvs_op2(p, VSIR_OP_IADD, dt, comps, a, b);
                r = spvs_op2(p, VSIR_OP_ULT, VSIR_DATA_BOOL, comps, leaves[0], a);
                leaves[1] = spvs_op2(p, VSIR_OP_AND, dt, comps, spvs_typed(r, dt),
                        spvs_splat_value(spvs_const(dt, 1), comps));
            }
            else if (op == SpvOpISubBorrow)
            {
                leaves[0] = spvs_op2(p, VSIR_OP_IADD, dt, comps, a, spvs_op1(p, VSIR_OP_INEG, dt, comps, b));
                r = spvs_op2(p, VSIR_OP_ULT, VSIR_DATA_BOOL, comps, a, b);
                leaves[1] = spvs_op2(p, VSIR_OP_AND, dt, comps, spvs_typed(r, dt),
                        spvs_splat_value(spvs_const(dt, 1), comps));
            }
            else
            {
                unsigned int hi = p->program->ssa_count++, lo = p->program->ssa_count++;

                vins = spvs_ins(p, op == SpvOpUMulExtended ? VSIR_OP_UMUL : VSIR_OP_IMUL, 2, 2);
                spvs_ssa_dst(&vins->dst[0], hi, dt, comps);
                spvs_ssa_dst(&vins->dst[1], lo, dt, comps);
                vins->src[0] = a;
                vins->src[1] = b;
                leaves[0] = spvs_ssa(lo, dt, comps);
                leaves[1] = spvs_ssa(hi, dt, comps);
            }
            break;
        }

        case SpvOpLogicalEqual:
            NEED(5);
            r = spvs_op2(p, VSIR_OP_XOR, dt, comps, spvs_operand(p, ins[3], comps), spvs_operand(p, ins[4], comps));
            spvs_set_leaf(p, id, type, spvs_bool_not(p, r, comps));
            break;

        case SpvOpFOrdNotEqual:
        case SpvOpFUnordEqual:
        case SpvOpFUnordLessThan:
        case SpvOpFUnordGreaterThan:
        case SpvOpFUnordLessThanEqual:
        case SpvOpFUnordGreaterThanEqual:
        case SpvOpOrdered:
        case SpvOpUnordered:
            NEED(5);
            a = spvs_operand(p, ins[3], comps);
            b = spvs_operand(p, ins[4], comps);
            switch (op)
            {
                case SpvOpFOrdNotEqual:
                    r = spvs_op2(p, VSIR_OP_AND, dt, comps, spvs_op2(p, VSIR_OP_NEU, dt, comps, a, b),
                            spvs_bool_not(p, spvs_unordered(p, a, b, comps), comps));
                    break;
                case SpvOpFUnordEqual:
                    r = spvs_op2(p, VSIR_OP_OR, dt, comps, spvs_op2(p, VSIR_OP_EQO, dt, comps, a, b),
                            spvs_unordered(p, a, b, comps));
                    break;
                case SpvOpFUnordLessThan:
                    r = spvs_bool_not(p, spvs_op2(p, VSIR_OP_GEO, dt, comps, a, b), comps);
                    break;
                case SpvOpFUnordGreaterThan:
                    r = spvs_bool_not(p, spvs_op2(p, VSIR_OP_GEO, dt, comps, b, a), comps);
                    break;
                case SpvOpFUnordLessThanEqual:
                    r = spvs_bool_not(p, spvs_op2(p, VSIR_OP_LTO, dt, comps, b, a), comps);
                    break;
                case SpvOpFUnordGreaterThanEqual:
                    r = spvs_bool_not(p, spvs_op2(p, VSIR_OP_LTO, dt, comps, a, b), comps);
                    break;
                case SpvOpOrdered:
                    r = spvs_bool_not(p, spvs_unordered(p, a, b, comps), comps);
                    break;
                default:
                    r = spvs_unordered(p, a, b, comps);
                    break;
            }
            spvs_set_leaf(p, id, type, r);
            break;

        case SpvOpIsNan:
            NEED(4);
            a = spvs_operand(p, ins[3], comps);
            spvs_set_leaf(p, id, type, spvs_op2(p, VSIR_OP_NEU, dt, comps, a, a));
            break;

        case SpvOpIsInf:
            NEED(4);
            a = spvs_plain(p, spvs_operand(p, ins[3], comps), comps);
            spvs_set_leaf(p, id, type, spvs_op2(p, VSIR_OP_EQO, dt, comps, spvs_abs(a),
                    spvs_splat_value(spvs_const(VSIR_DATA_F32, 0x7f800000), comps)));
            break;

        case SpvOpAny:
        case SpvOpAll:
            NEED(4);
            a = spvs_leaf(p, ins[3]);
            src_type = spvs_value_type(p, ins[3]);
            r = spvs_comp(&a, 0);
            for (i = 1; i < src_type->comps; ++i)
                r = spvs_op2(p, op == SpvOpAny ? VSIR_OP_OR : VSIR_OP_AND, VSIR_DATA_BOOL, 1, r, spvs_comp(&a, i));
            spvs_set_leaf(p, id, type, r);
            break;

        case SpvOpSelect:
            NEED(6);
            spvs_check_type(p, type);
            c = spvs_leaf(p, ins[3]);
            src_type = spvs_value_type(p, ins[3]);
            leaves = spvs_leaves(p, ins[4]);
            src_leaves = spvs_leaves(p, ins[5]);
            infos = spvs_type_leaf_infos(p, type);
            {
                struct vsir_src_operand *out = spvs_alloc(p, max(type->leaf_count, 1) * sizeof(*out));

                for (i = 0; i < type->leaf_count; ++i)
                    out[i] = spvs_op3(p, VSIR_OP_MOVC, infos[i].data_type, infos[i].comps,
                            src_type->comps == 1 ? spvs_splat(&c, infos[i].comps) : c, leaves[i], src_leaves[i]);
                memcpy(spvs_set_value(p, id, type), out, type->leaf_count * sizeof(*out));
            }
            break;

        case SpvOpUConvert:
        case SpvOpSConvert:
        case SpvOpFConvert:
        case SpvOpBitcast:
            NEED(4);
            spvs_check_type(p, type);
            src_type = spvs_value_type(p, ins[3]);
            spvs_check_type(p, src_type);
            if (!spvs_type_is_numeric(type) || !spvs_type_is_numeric(src_type) || src_type->comps != comps)
                spvs_invalid(p, "A conversion between types of different shapes.");
            a = spvs_leaf(p, ins[3]);
            if (a.reg.type == VSIR_REGISTER_IMMCONST || a.reg.type == VSIR_REGISTER_UNDEF
                    || src_type->data_type == dt)
                spvs_set_leaf(p, id, type, a);
            else
                spvs_set_leaf(p, id, type, spvs_op1(p, VSIR_OP_MOV, dt, comps, a));
            break;

        case SpvOpQuantizeToF16:
            NEED(4);
            a = spvs_op1(p, VSIR_OP_F32TOF16, VSIR_DATA_U32, comps, spvs_operand(p, ins[3], comps));
            spvs_set_leaf(p, id, type, spvs_op1(p, VSIR_OP_F16TOF32, dt, comps, a));
            break;

        case SpvOpBitFieldInsert:
        case SpvOpBitFieldSExtract:
        case SpvOpBitFieldUExtract:
        {
            bool insert = op == SpvOpBitFieldInsert;
            struct vsir_src_operand offset, count, full;

            NEED(insert ? 7 : 6);
            a = spvs_operand(p, ins[3], comps);
            offset = spvs_leaf(p, ins[insert ? 5 : 4]);
            count = spvs_leaf(p, ins[insert ? 6 : 5]);
            offset = spvs_splat(&offset, comps);
            count = spvs_splat(&count, comps);
            if (insert)
            {
                struct vsir_src_operand srcs[4] = {count, offset, spvs_operand(p, ins[4], comps), a};

                r = spvs_op(p, VSIR_OP_BFI, dt, comps, 4, srcs);
                b = srcs[2];
            }
            else
            {
                r = spvs_op3(p, op == SpvOpBitFieldSExtract ? VSIR_OP_IBFE : VSIR_OP_UBFE, dt, comps,
                        count, offset, a);
                b = a;
            }
            /* The instructions of shader model 5 take the count modulo 32. */
            if (count.reg.type != VSIR_REGISTER_IMMCONST)
            {
                full = spvs_op2(p, VSIR_OP_UGE, VSIR_DATA_BOOL, comps, spvs_typed(count, VSIR_DATA_U32),
                        spvs_splat_value(spvs_u32(32), comps));
                r = spvs_op3(p, VSIR_OP_MOVC, dt, comps, full, b, r);
            }
            else if (count.reg.u.immconst_u32[0] >= 32)
            {
                r = b;
            }
            spvs_set_leaf(p, id, type, r);
            break;
        }

        case SpvOpDot:
            NEED(5);
            src_type = spvs_value_type(p, ins[3]);
            if (src_type->data_type != VSIR_DATA_F32)
                spvs_invalid(p, "OpDot of vectors that are not floating point.");
            spvs_set_leaf(p, id, type, spvs_dot(p, spvs_leaf(p, ins[3]), spvs_leaf(p, ins[4]), src_type->comps));
            break;

        case SpvOpVectorTimesScalar:
            NEED(5);
            a = spvs_leaf(p, ins[3]);
            b = spvs_leaf(p, ins[4]);
            spvs_set_leaf(p, id, type, spvs_op2(p, VSIR_OP_MUL, dt, comps, a, spvs_splat(&b, comps)));
            break;

        case SpvOpMatrixTimesScalar:
            NEED(5);
            if (type->kind != ST_MATRIX)
                spvs_invalid(p, "OpMatrixTimesScalar has a result that is not a matrix.");
            src_leaves = spvs_leaves(p, ins[3]);
            b = spvs_leaf(p, ins[4]);
            {
                struct vsir_src_operand out[VKD3D_VEC4_SIZE];

                for (i = 0; i < type->count; ++i)
                    out[i] = spvs_op2(p, VSIR_OP_MUL, VSIR_DATA_F32, type->elem->count, src_leaves[i],
                            spvs_splat(&b, type->elem->count));
                memcpy(spvs_set_value(p, id, type), out, type->count * sizeof(*out));
            }
            break;

        case SpvOpMatrixTimesVector:
            NEED(5);
            src_type = spvs_value_type(p, ins[3]);
            if (src_type->kind != ST_MATRIX)
                spvs_invalid(p, "OpMatrixTimesVector of a value that is not a matrix.");
            b = spvs_leaf(p, ins[4]);
            spvs_set_leaf(p, id, type, spvs_mul_matrix_vector(p, spvs_leaves(p, ins[3]), src_type->count,
                    src_type->elem->count, &b));
            break;

        case SpvOpVectorTimesMatrix:
            NEED(5);
            src_type = spvs_value_type(p, ins[4]);
            if (src_type->kind != ST_MATRIX)
                spvs_invalid(p, "OpVectorTimesMatrix of a value that is not a matrix.");
            a = spvs_leaf(p, ins[3]);
            src_leaves = spvs_leaves(p, ins[4]);
            for (i = 0; i < src_type->count; ++i)
                scalars[i] = spvs_dot(p, a, src_leaves[i], src_type->elem->count);
            spvs_set_leaf(p, id, type, spvs_construct(p, VSIR_DATA_F32, src_type->count, scalars));
            break;

        case SpvOpMatrixTimesMatrix:
        {
            struct vsir_src_operand out[VKD3D_VEC4_SIZE];

            NEED(5);
            src_type = spvs_value_type(p, ins[3]);
            if (type->kind != ST_MATRIX || src_type->kind != ST_MATRIX)
                spvs_invalid(p, "OpMatrixTimesMatrix of values that are not matrices.");
            leaves = spvs_leaves(p, ins[3]);
            src_leaves = spvs_leaves(p, ins[4]);
            for (i = 0; i < type->count; ++i)
                out[i] = spvs_mul_matrix_vector(p, leaves, src_type->count, src_type->elem->count, &src_leaves[i]);
            memcpy(spvs_set_value(p, id, type), out, type->count * sizeof(*out));
            break;
        }

        case SpvOpOuterProduct:
        {
            struct vsir_src_operand out[VKD3D_VEC4_SIZE];

            NEED(5);
            if (type->kind != ST_MATRIX)
                spvs_invalid(p, "OpOuterProduct has a result that is not a matrix.");
            a = spvs_leaf(p, ins[3]);
            b = spvs_leaf(p, ins[4]);
            for (i = 0; i < type->count; ++i)
                out[i] = spvs_op2(p, VSIR_OP_MUL, VSIR_DATA_F32, type->elem->count, a,
                        spvs_splat_value(spvs_comp(&b, i), type->elem->count));
            memcpy(spvs_set_value(p, id, type), out, type->count * sizeof(*out));
            break;
        }

        case SpvOpTranspose:
        {
            struct vsir_src_operand out[VKD3D_VEC4_SIZE];

            NEED(4);
            src_type = spvs_value_type(p, ins[3]);
            if (type->kind != ST_MATRIX || src_type->kind != ST_MATRIX)
                spvs_invalid(p, "OpTranspose of a value that is not a matrix.");
            src_leaves = spvs_leaves(p, ins[3]);
            for (i = 0; i < type->count; ++i)
            {
                for (j = 0; j < src_type->count; ++j)
                    scalars[j] = spvs_comp(&src_leaves[j], i);
                out[i] = spvs_construct(p, VSIR_DATA_F32, src_type->count, scalars);
            }
            memcpy(spvs_set_value(p, id, type), out, type->count * sizeof(*out));
            break;
        }

        case SpvOpFwidth:
        case SpvOpFwidthFine:
        case SpvOpFwidthCoarse:
            NEED(4);
            a = spvs_operand(p, ins[3], comps);
            b = spvs_op1(p, op == SpvOpFwidthFine ? VSIR_OP_DSX_FINE : op == SpvOpFwidthCoarse ? VSIR_OP_DSX_COARSE
                    : VSIR_OP_DSX, dt, comps, a);
            c = spvs_op1(p, op == SpvOpFwidthFine ? VSIR_OP_DSY_FINE : op == SpvOpFwidthCoarse ? VSIR_OP_DSY_COARSE
                    : VSIR_OP_DSY, dt, comps, a);
            spvs_set_leaf(p, id, type, spvs_op2(p, VSIR_OP_ADD, dt, comps, spvs_abs(b), spvs_abs(c)));
            break;

        case SpvOpCompositeConstruct:
            spvs_check_type(p, type);
            if (type->kind == ST_VECTOR)
            {
                for (i = 3, j = 0; i < wc; ++i)
                {
                    unsigned int k, count = spvs_value_type(p, ins[i])->comps;

                    a = spvs_leaf(p, ins[i]);
                    for (k = 0; k < count && j < comps; ++k)
                        scalars[j++] = spvs_comp(&a, k);
                }
                if (j != comps)
                    spvs_invalid(p, "A vector is made of the wrong number of components.");
                spvs_set_leaf(p, id, type, spvs_construct(p, dt, comps, scalars));
            }
            else
            {
                struct vsir_src_operand *out = spvs_alloc(p, max(type->leaf_count, 1) * sizeof(*out));

                for (i = 3, j = 0; i < wc; ++i)
                {
                    src_type = spvs_value_type(p, ins[i]);
                    if (j + src_type->leaf_count > type->leaf_count)
                        spvs_invalid(p, "A composite is made of too many constituents.");
                    memcpy(&out[j], spvs_leaves(p, ins[i]), src_type->leaf_count * sizeof(*out));
                    j += src_type->leaf_count;
                }
                if (j != type->leaf_count)
                    spvs_invalid(p, "A composite is made of too few constituents.");
                memcpy(spvs_set_value(p, id, type), out, type->leaf_count * sizeof(*out));
            }
            break;

        case SpvOpCompositeExtract:
            NEED(4);
            spvs_check_type(p, type);
            src_type = spvs_walk_indices(p, spvs_value_type(p, ins[3]), &ins[4], wc - 4, &leaf, &comp);
            src_leaves = spvs_leaves(p, ins[3]);
            if (comp >= 0)
            {
                spvs_set_leaf(p, id, type, spvs_comp(&src_leaves[leaf], comp));
            }
            else
            {
                if (src_type->leaf_count != type->leaf_count)
                    spvs_invalid(p, "A composite extraction has the wrong type.");
                leaves = spvs_set_value(p, id, type);
                memcpy(leaves, &src_leaves[leaf], type->leaf_count * sizeof(*leaves));
            }
            break;

        case SpvOpCompositeInsert:
        {
            struct vsir_src_operand *out;

            NEED(5);
            spvs_check_type(p, type);
            src_type = spvs_walk_indices(p, type, &ins[5], wc - 5, &leaf, &comp);
            out = spvs_alloc(p, max(type->leaf_count, 1) * sizeof(*out));
            memcpy(out, spvs_leaves(p, ins[4]), type->leaf_count * sizeof(*out));
            src_leaves = spvs_leaves(p, ins[3]);
            if (comp >= 0)
            {
                infos = spvs_type_leaf_infos(p, type);
                out[leaf] = spvs_insert(p, infos[leaf].data_type, infos[leaf].comps, &out[leaf], comp,
                        &src_leaves[0]);
            }
            else
            {
                if (src_type->leaf_count != spvs_value_type(p, ins[3])->leaf_count)
                    spvs_invalid(p, "A composite insertion has the wrong type.");
                memcpy(&out[leaf], src_leaves, src_type->leaf_count * sizeof(*out));
            }
            memcpy(spvs_set_value(p, id, type), out, type->leaf_count * sizeof(*out));
            break;
        }

        case SpvOpVectorShuffle:
            NEED(5);
            a = spvs_leaf(p, ins[3]);
            b = spvs_leaf(p, ins[4]);
            j = spvs_value_type(p, ins[3])->comps;
            if (wc - 5 != comps)
                spvs_invalid(p, "A vector shuffle has the wrong number of components.");
            for (i = 0; i < comps; ++i)
            {
                uint32_t sel = ins[5 + i];

                if (sel == ~0u)
                    scalars[i] = spvs_undef(dt, 1);
                else if (sel < j)
                    scalars[i] = spvs_comp(&a, sel);
                else if (sel - j < spvs_value_type(p, ins[4])->comps)
                    scalars[i] = spvs_comp(&b, sel - j);
                else
                    spvs_invalid(p, "A vector shuffle selects a component that does not exist.");
            }
            /* Components that are not defined are those of their neighbours. */
            for (i = 0; i < comps; ++i)
            {
                if (scalars[i].reg.type != VSIR_REGISTER_UNDEF)
                    continue;
                for (j = 0; j < comps; ++j)
                {
                    if (scalars[j].reg.type != VSIR_REGISTER_UNDEF)
                    {
                        scalars[i] = scalars[j];
                        break;
                    }
                }
            }
            spvs_set_leaf(p, id, type, spvs_construct(p, dt, comps, scalars));
            break;

        case SpvOpVectorExtractDynamic:
            NEED(5);
            a = spvs_leaf(p, ins[3]);
            b = spvs_leaf(p, ins[4]);
            spvs_set_leaf(p, id, type, spvs_extract_dynamic(p, &a, spvs_value_type(p, ins[3])->comps, dt, &b));
            break;

        case SpvOpVectorInsertDynamic:
            NEED(6);
            a = spvs_leaf(p, ins[3]);
            b = spvs_leaf(p, ins[4]);
            c = spvs_leaf(p, ins[5]);
            spvs_set_leaf(p, id, type, spvs_insert_dynamic(p, &a, comps, dt, &c, &b));
            break;

        case SpvOpExtInst:
            NEED(5);
            if (spvs_id(p, ins[3])->kind != ID_EXT_SET)
                spvs_invalid(p, "Id %u is not an extended instruction set.", ins[3]);
            if (spvs_id(p, ins[3])->u.ext_set)
                spvs_emit_glsl(p, ins, wc);
            break;

        case SpvOpIsHelperInvocationEXT:
            spvs_unsupported(p, "OpIsHelperInvocationEXT");

        default:
            if ((op >= SpvOpSampledImage && op <= SpvOpImageQuerySamples) || op == SpvOpImageTexelPointer)
                spvs_emit_image_op(p, ins, wc);
            else if (op >= SpvOpAtomicLoad && op <= SpvOpAtomicXor)
                spvs_emit_atomic(p, ins, wc);
            else if ((op >= SpvOpGroupNonUniformElect && op <= SpvOpGroupNonUniformQuadSwap)
                    || (op >= SpvOpSubgroupBallotKHR && op <= SpvOpSubgroupReadInvocationKHR))
                spvs_emit_group(p, ins, wc);
            else if (op >= SpvOpImageSparseSampleImplicitLod && op <= SpvOpImageSparseRead)
                spvs_unsupported(p, "a sparse image operation");
            else
                spvs_todo(p, "Instruction %u is not implemented.", op);
            break;
    }
    p->precise = false;
#undef NEED
}

static void spvs_emit_atomic(struct spvs_parser *p, const uint32_t *ins, unsigned int wc)
{
    SpvOp op = ins[0] & 0xffff;
    bool store = op == SpvOpAtomicStore, texel;
    uint32_t pointer_id = ins[store ? 1 : 3];
    struct vsir_src_operand address, value = {0}, compare = {0};
    const struct spvs_type *type = NULL;
    enum vkd3d_shader_opcode opcode;
    struct vkd3d_shader_instruction *vins;
    struct spvs_pointer *ptr;
    enum vsir_data_type dt;
    unsigned int id, src = 0;

    if (wc < (store ? 5 : 6))
        spvs_invalid(p, "An atomic instruction is too short.");
    spvs_id(p, pointer_id);
    texel = p->values[pointer_id].kind == VAL_TEXEL_POINTER;
    ptr = texel ? p->values[pointer_id].ptr : spvs_pointer(p, pointer_id);
    if (texel)
    {
        address = p->values[pointer_id].coord;
        dt = spvs_image_data_type(p, ptr->var->image_type);
    }
    else
    {
        if ((ptr->var->kind != VAR_BUFFER && ptr->var->kind != VAR_TGSM) || !spvs_type_is_scalar(ptr->type))
            spvs_invalid(p, "An atomic instruction on a pointer that is not into a storage block, workgroup "
                    "memory or an image.");
        address = spvs_byte_offset(p, ptr, ptr->comp >= 0 ? ptr->comp * ptr->comp_stride : 0);
        dt = ptr->type->data_type;
    }
    if (!store)
        type = spvs_type(p, ins[1]);

    switch (op)
    {
        case SpvOpAtomicLoad:
            if (texel)
            {
                vins = spvs_ins(p, VSIR_OP_LD_UAV_TYPED, 1, 2);
                id = p->program->ssa_count++;
                spvs_ssa_dst(&vins->dst[0], id, dt, 4);
                vins->src[0] = address;
                vsir_src_operand_init(&vins->src[1], VSIR_REGISTER_NULL, VSIR_DATA_UNUSED, 0);
                spvs_descriptor_operand(p, &vins->src[1].reg, VSIR_REGISTER_UAV, VSIR_DATA_UNUSED,
                        ptr->var->res_id, ptr);
                vins->src[1].swizzle = VKD3D_SHADER_NO_SWIZZLE;
                vins->resource_type = spvs_resource_type(p, ptr->var->image_type);
                value = spvs_ssa(id, dt, 4);
                spvs_set_leaf(p, ins[2], type, spvs_comp(&value, 0));
            }
            else
            {
                spvs_set_leaf(p, ins[2], type, spvs_load_leaf(p, ptr));
            }
            return;

        case SpvOpAtomicStore:
            opcode = VSIR_OP_IMM_ATOMIC_EXCH;
            value = spvs_leaf(p, ins[4]);
            break;
        case SpvOpAtomicExchange:
            opcode = VSIR_OP_IMM_ATOMIC_EXCH;
            value = spvs_leaf(p, ins[6]);
            break;
        case SpvOpAtomicCompareExchange:
        case SpvOpAtomicCompareExchangeWeak:
            if (wc < 9)
                spvs_invalid(p, "An atomic instruction is too short.");
            opcode = VSIR_OP_IMM_ATOMIC_CMP_EXCH;
            value = spvs_leaf(p, ins[7]);
            compare = spvs_leaf(p, ins[8]);
            break;
        case SpvOpAtomicIIncrement:
            opcode = VSIR_OP_IMM_ATOMIC_IADD;
            value = spvs_const(dt, 1);
            break;
        case SpvOpAtomicIDecrement:
            opcode = VSIR_OP_IMM_ATOMIC_IADD;
            value = spvs_const(dt, ~0u);
            break;
        case SpvOpAtomicIAdd:
            opcode = VSIR_OP_IMM_ATOMIC_IADD;
            value = spvs_leaf(p, ins[6]);
            break;
        case SpvOpAtomicISub:
            opcode = VSIR_OP_IMM_ATOMIC_IADD;
            value = spvs_op1(p, VSIR_OP_INEG, dt, 1, spvs_leaf(p, ins[6]));
            break;
        case SpvOpAtomicSMin:
            opcode = VSIR_OP_IMM_ATOMIC_IMIN;
            value = spvs_leaf(p, ins[6]);
            break;
        case SpvOpAtomicUMin:
            opcode = VSIR_OP_IMM_ATOMIC_UMIN;
            value = spvs_leaf(p, ins[6]);
            break;
        case SpvOpAtomicSMax:
            opcode = VSIR_OP_IMM_ATOMIC_IMAX;
            value = spvs_leaf(p, ins[6]);
            break;
        case SpvOpAtomicUMax:
            opcode = VSIR_OP_IMM_ATOMIC_UMAX;
            value = spvs_leaf(p, ins[6]);
            break;
        case SpvOpAtomicAnd:
            opcode = VSIR_OP_IMM_ATOMIC_AND;
            value = spvs_leaf(p, ins[6]);
            break;
        case SpvOpAtomicOr:
            opcode = VSIR_OP_IMM_ATOMIC_OR;
            value = spvs_leaf(p, ins[6]);
            break;
        case SpvOpAtomicXor:
            opcode = VSIR_OP_IMM_ATOMIC_XOR;
            value = spvs_leaf(p, ins[6]);
            break;
        default:
            spvs_todo(p, "Atomic instruction %u is not implemented.", op);
    }

    vins = spvs_ins(p, opcode, 2, opcode == VSIR_OP_IMM_ATOMIC_CMP_EXCH ? 3 : 2);
    id = p->program->ssa_count++;
    spvs_ssa_dst(&vins->dst[0], id, dt, 1);
    vsir_dst_operand_init(&vins->dst[1], VSIR_REGISTER_NULL, VSIR_DATA_UNUSED, 0);
    if (texel)
        spvs_descriptor_operand(p, &vins->dst[1].reg, VSIR_REGISTER_UAV, VSIR_DATA_UNUSED, ptr->var->res_id, ptr);
    else
        spvs_buffer_operand(p, &vins->dst[1].reg, ptr);
    vins->dst[1].write_mask = VKD3DSP_WRITEMASK_ALL;
    vins->src[src++] = address;
    if (opcode == VSIR_OP_IMM_ATOMIC_CMP_EXCH)
        vins->src[src++] = compare;
    vins->src[src++] = value;
    if (!store)
        spvs_set_leaf(p, ins[2], type, spvs_ssa(id, dt, 1));
}

/* Subgroups have one invocation. */
static void spvs_emit_group(struct spvs_parser *p, const uint32_t *ins, unsigned int wc)
{
    const struct spvs_type *type = spvs_type(p, ins[1]);
    SpvOp op = ins[0] & 0xffff;
    unsigned int comps = type->comps;
    struct vsir_src_operand a, r;
    uint32_t values[4] = {0};

    if (wc < 4)
        spvs_invalid(p, "A subgroup instruction is too short.");
    switch (op)
    {
        case SpvOpSubgroupFirstInvocationKHR:
        case SpvOpSubgroupAllKHR:
        case SpvOpSubgroupAnyKHR:
        case SpvOpSubgroupReadInvocationKHR:
            spvs_copy_value(p, ins[2], ins[3]);
            return;

        case SpvOpSubgroupAllEqualKHR:
            spvs_set_leaf(p, ins[2], type, spvs_const(VSIR_DATA_BOOL, 1));
            return;

        case SpvOpSubgroupBallotKHR:
            a = spvs_leaf(p, ins[3]);
            values[0] = 1;
            r = spvs_op2(p, VSIR_OP_AND, VSIR_DATA_U32, 4, spvs_splat_value(spvs_typed(a, VSIR_DATA_U32), 4),
                    spvs_const_vec(VSIR_DATA_U32, 4, values));
            spvs_set_leaf(p, ins[2], type, r);
            return;

        case SpvOpGroupNonUniformElect:
            spvs_set_leaf(p, ins[2], type, spvs_const(VSIR_DATA_BOOL, 1));
            return;

        case SpvOpGroupNonUniformAllEqual:
            spvs_set_leaf(p, ins[2], type, spvs_const(VSIR_DATA_BOOL, 1));
            return;

        case SpvOpGroupNonUniformAll:
        case SpvOpGroupNonUniformAny:
        case SpvOpGroupNonUniformBroadcast:
        case SpvOpGroupNonUniformBroadcastFirst:
            if (wc < 5)
                spvs_invalid(p, "A subgroup instruction is too short.");
            spvs_copy_value(p, ins[2], ins[4]);
            return;

        case SpvOpGroupNonUniformBallot:
            if (wc < 5)
                spvs_invalid(p, "A subgroup instruction is too short.");
            a = spvs_leaf(p, ins[4]);
            values[0] = 1;
            r = spvs_op2(p, VSIR_OP_AND, VSIR_DATA_U32, 4, spvs_splat_value(
                    spvs_typed(a, VSIR_DATA_U32), 4), spvs_const_vec(VSIR_DATA_U32, 4, values));
            spvs_set_leaf(p, ins[2], type, r);
            return;

        case SpvOpGroupNonUniformInverseBallot:
            if (wc < 5)
                spvs_invalid(p, "A subgroup instruction is too short.");
            a = spvs_leaf(p, ins[4]);
            r = spvs_op2(p, VSIR_OP_AND, VSIR_DATA_U32, 1, spvs_comp(&a, 0), spvs_u32(1));
            spvs_set_leaf(p, ins[2], type, spvs_op2(p, VSIR_OP_INE, VSIR_DATA_BOOL, 1, r, spvs_u32(0)));
            return;

        case SpvOpGroupNonUniformBallotBitCount:
            if (wc < 6)
                spvs_invalid(p, "A subgroup instruction is too short.");
            a = spvs_leaf(p, ins[5]);
            spvs_set_leaf(p, ins[2], type, spvs_op2(p, VSIR_OP_AND, VSIR_DATA_U32, 1, spvs_comp(&a, 0),
                    spvs_u32(1)));
            return;

        case SpvOpGroupNonUniformIAdd:
        case SpvOpGroupNonUniformFAdd:
        case SpvOpGroupNonUniformIMul:
        case SpvOpGroupNonUniformFMul:
        case SpvOpGroupNonUniformSMin:
        case SpvOpGroupNonUniformUMin:
        case SpvOpGroupNonUniformFMin:
        case SpvOpGroupNonUniformSMax:
        case SpvOpGroupNonUniformUMax:
        case SpvOpGroupNonUniformFMax:
        case SpvOpGroupNonUniformBitwiseAnd:
        case SpvOpGroupNonUniformBitwiseOr:
        case SpvOpGroupNonUniformBitwiseXor:
        case SpvOpGroupNonUniformLogicalAnd:
        case SpvOpGroupNonUniformLogicalOr:
        case SpvOpGroupNonUniformLogicalXor:
            if (wc < 6)
                spvs_invalid(p, "A subgroup instruction is too short.");
            /* A reduction or an inclusive scan of one value is the value; an exclusive scan is the
             * identity of the operation. */
            if (ins[4] != SpvGroupOperationExclusiveScan)
            {
                spvs_copy_value(p, ins[2], ins[5]);
                return;
            }
            switch (op)
            {
                case SpvOpGroupNonUniformIMul: values[0] = 1; break;
                case SpvOpGroupNonUniformFMul: values[0] = 0x3f800000; break;
                case SpvOpGroupNonUniformSMin: values[0] = 0x7fffffff; break;
                case SpvOpGroupNonUniformUMin: values[0] = ~0u; break;
                case SpvOpGroupNonUniformFMin: values[0] = 0x7f800000; break;
                case SpvOpGroupNonUniformSMax: values[0] = 0x80000000; break;
                case SpvOpGroupNonUniformFMax: values[0] = 0xff800000; break;
                case SpvOpGroupNonUniformBitwiseAnd: values[0] = ~0u; break;
                case SpvOpGroupNonUniformLogicalAnd: values[0] = 1; break;
                default: break;
            }
            spvs_set_leaf(p, ins[2], type, spvs_splat_value(
                    spvs_const(type->data_type, values[0]), comps));
            return;

        case SpvOpGroupNonUniformShuffle:
        case SpvOpGroupNonUniformShuffleXor:
        case SpvOpGroupNonUniformShuffleUp:
        case SpvOpGroupNonUniformShuffleDown:
            /* The value of another invocation, of which there is none: the invocation's own for the
             * index or mask that names it, which is all a program may ask for. */
            if (wc < 6)
                spvs_invalid(p, "A subgroup instruction is too short.");
            spvs_copy_value(p, ins[2], ins[4]);
            return;

        default:
            spvs_unsupported(p, "a subgroup operation on more than one invocation");
    }
}

/* The blocks that branch to each block of a function. */
static void spvs_count_predecessors(struct spvs_parser *p, struct spvs_function *func)
{
    const uint32_t *ins;
    unsigned int wc, i, j;
    SpvOp op;

    for (ins = func->def; ins < func->end; ins += wc)
    {
        wc = ins[0] >> 16;
        if ((ins[0] & 0xffff) == SpvOpLabel)
            spvs_id(p, ins[1])->expected_preds = 0;
    }
    for (ins = func->def; ins < func->end; ins += wc)
    {
        wc = ins[0] >> 16;
        op = ins[0] & 0xffff;
        switch (op)
        {
            case SpvOpBranch:
                if (wc < 2 || spvs_id(p, ins[1])->kind != ID_LABEL)
                    spvs_invalid(p, "Invalid branch.");
                ++p->ids[ins[1]].expected_preds;
                break;
            case SpvOpBranchConditional:
                if (wc < 4 || spvs_id(p, ins[2])->kind != ID_LABEL || spvs_id(p, ins[3])->kind != ID_LABEL)
                    spvs_invalid(p, "Invalid branch.");
                ++p->ids[ins[2]].expected_preds;
                if (ins[3] != ins[2])
                    ++p->ids[ins[3]].expected_preds;
                break;
            case SpvOpSwitch:
                if (wc < 3)
                    spvs_invalid(p, "Invalid switch.");
                /* The default label and the label of each case, once each. */
                for (i = 2; i < wc; i = i == 2 ? 4 : i + 2)
                {
                    uint32_t label = ins[i];

                    if (spvs_id(p, label)->kind != ID_LABEL)
                        spvs_invalid(p, "Invalid switch.");
                    for (j = 2; j < i; j = j == 2 ? 4 : j + 2)
                        if (ins[j] == label)
                            break;
                    if (j >= i)
                        ++p->ids[label].expected_preds;
                }
                break;
            default:
                break;
        }
    }
    func->counted = true;
}

/* Whether a block does nothing but discard the fragment. */
static bool spvs_label_is_kill(struct spvs_parser *p, uint32_t label)
{
    const uint32_t *ins = spvs_id(p, label)->def;
    SpvOp op;

    if (p->ids[label].kind != ID_LABEL)
        return false;
    for (ins += ins[0] >> 16; ; ins += ins[0] >> 16)
    {
        op = ins[0] & 0xffff;
        if (op != SpvOpLine && op != SpvOpNoLine && op != SpvOpNop)
            break;
    }
    return op == SpvOpKill || op == SpvOpTerminateInvocation;
}

static void spvs_emit_switch(struct spvs_parser *p, const uint32_t *ins, unsigned int wc)
{
    unsigned int i, count = 0, case_count = (wc - 3) / 2, *successors;
    struct vkd3d_shader_instruction *vins;
    struct vsir_src_operand selector;
    unsigned int block;

    selector = spvs_leaf(p, ins[1]);
    spvs_check_type(p, spvs_value_type(p, ins[1]));
    if (!case_count)
    {
        spvs_branch(p, spvs_label_block(p, ins[2]));
        return;
    }
    successors = spvs_alloc(p, (case_count + 1) * sizeof(*successors));
    vins = spvs_ins(p, VSIR_OP_SWITCH_MONOLITHIC, 0, 3 + 2 * case_count);
    vins->src[0] = spvs_typed(selector, VSIR_DATA_U32);
    block = spvs_label_block(p, ins[2]);
    vins = &p->blocks[p->cur].ins[p->blocks[p->cur].count - 1];
    successors[count++] = block;
    vsir_src_operand_init_label(&vins->src[1], block + 1);
    vsir_src_operand_init_label(&vins->src[2], 0);
    for (i = 0; i < case_count; ++i)
    {
        block = spvs_label_block(p, ins[4 + 2 * i]);
        vins = &p->blocks[p->cur].ins[p->blocks[p->cur].count - 1];
        vins->src[3 + 2 * i] = spvs_u32(ins[3 + 2 * i]);
        vsir_src_operand_init_label(&vins->src[4 + 2 * i], block + 1);
        successors[count++] = block;
    }
    spvs_terminate(p, count, successors);
}

static void spvs_resolve_phis(struct spvs_parser *p)
{
    struct spvs_phi *phi;
    unsigned int i, j, wc;

    for (phi = p->pending_phis; phi; phi = phi->next_pending)
    {
        const struct spvs_block *block = &p->blocks[phi->block];

        wc = phi->def[0] >> 16;
        phi->arg_count = block->pred_count;
        phi->args = spvs_alloc(p, max(phi->arg_count, 1) * sizeof(*phi->args));
        for (i = 0; i < phi->arg_count; ++i)
        {
            phi->args[i] = spvs_undef(phi->data_type, phi->comps);
            for (j = 3; j + 1 < wc; j += 2)
            {
                if (spvs_id(p, phi->def[j + 1])->kind == ID_LABEL
                        && p->ids[phi->def[j + 1]].end_block == block->preds[i])
                {
                    phi->args[i] = spvs_leaves(p, phi->def[j])[phi->leaf];
                    break;
                }
            }
        }
        phi->complete = true;
    }
    p->pending_phis = NULL;
}

static void spvs_emit_function(struct spvs_parser *p, struct spvs_function *func, const uint32_t *call)
{
    struct spvs_function *saved_func = p->func;
    unsigned int saved_return_block = p->return_block, saved_cont = p->cont_block;
    unsigned int saved_return_slot = p->return_slot, wc, i;
    struct vsir_src_operand *saved_return_leaves = p->return_leaves;
    struct spvs_phi *saved_phis = p->pending_phis;
    uint32_t saved_label = p->cur_label;
    bool saved_returned = p->returned, first = true;
    const struct spvs_type *return_type = func->return_type;
    struct vsir_src_operand *leaves;
    struct spvs_slot_info *infos;
    const uint32_t *ins;
    SpvOp op;

    if (func->active)
        spvs_invalid(p, "Function %u calls itself.", func->id);
    func->active = true;
    if (!func->counted)
        spvs_count_predecessors(p, func);

    if (call)
    {
        unsigned int call_wc = call[0] >> 16;

        if (call_wc - 4 != func->param_count)
            spvs_invalid(p, "A call of function %u has the wrong number of arguments.", func->id);
        for (i = 0; i < func->param_count; ++i)
            spvs_copy_value(p, func->params[i], call[4 + i]);
    }

    for (ins = func->def; ins < func->end; ins += wc)
    {
        wc = ins[0] >> 16;
        if ((ins[0] & 0xffff) == SpvOpLabel)
            spvs_id(p, ins[1])->block = spvs_id(p, ins[1])->end_block = ~0u;
    }

    p->func = func;
    p->pending_phis = NULL;
    p->returned = false;
    p->return_leaves = NULL;
    p->return_block = ~0u;
    p->cont_block = ~0u;
    p->cur_label = 0;
    if (call && func->return_count > 1)
    {
        p->cont_block = spvs_new_block(p, func->return_count);
        if (return_type->kind != ST_VOID)
        {
            spvs_check_type(p, return_type);
            p->return_slot = spvs_new_slots(p, return_type->leaf_count);
            spvs_leaf_infos(return_type, &p->slots[p->return_slot]);
        }
    }

    for (ins = func->def; ins < func->end; ins += wc)
    {
        wc = ins[0] >> 16;
        op = ins[0] & 0xffff;

        if (op == SpvOpLine || op == SpvOpNoLine || op == SpvOpNop)
            continue;
        if (op != SpvOpLabel && op != SpvOpFunction && op != SpvOpFunctionParameter && !p->cur_label)
            spvs_invalid(p, "An instruction is outside a block.");

        switch (op)
        {
            case SpvOpLabel:
                if (p->cur_label)
                    spvs_invalid(p, "A block has no end.");
                /* The first block of a function goes on in the block of the call, or in the first block
                 * of the program. */
                if (first)
                {
                    spvs_id(p, ins[1])->block = p->cur;
                }
                else
                {
                    spvs_start_block(p, spvs_label_block(p, ins[1]));
                }
                first = false;
                p->cur_label = ins[1];
                break;

            case SpvOpVariable:
            {
                struct spvs_variable *var;

                if (wc < 4 || spvs_id(p, ins[2])->kind != ID_VARIABLE)
                    spvs_invalid(p, "Invalid variable.");
                var = p->ids[ins[2]].u.var;
                if (var->storage_class != SpvStorageClassFunction)
                    spvs_invalid(p, "Variable %u of a function is not of the Function storage class.", var->id);
                /* Each call has its own values. */
                if (var->dynamic && p->type != VKD3D_SHADER_TYPE_HULL)
                {
                    var->kind = VAR_MEMORY;
                    if (!var->idxtemp_declared)
                        spvs_declare_idxtemp(p, var);
                    var->idxtemp_declared = true;
                }
                else
                {
                    var->kind = VAR_SSA;
                    spvs_new_var_slots(p, var);
                    infos = &p->slots[var->slot_base];
                    for (i = 0; i < var->type->leaf_count; ++i)
                    {
                        struct vsir_src_operand undef = spvs_undef(infos[i].data_type, infos[i].comps);

                        spvs_write_slot(p, var->slot_base + i, p->cur, &undef);
                    }
                }
                if (var->initializer)
                    spvs_store(p, spvs_pointer(p, var->id), spvs_leaves(p, var->initializer));
                break;
            }

            case SpvOpPhi:
            {
                const struct spvs_type *type;

                if (wc < 3)
                    spvs_invalid(p, "Invalid phi.");
                type = spvs_type(p, ins[1]);
                spvs_check_type(p, type);
                if (!type->leaf_count)
                    spvs_todo(p, "A phi of a type without values is not implemented.");
                infos = spvs_type_leaf_infos(p, type);
                leaves = spvs_set_value(p, ins[2], type);
                for (i = 0; i < type->leaf_count; ++i)
                {
                    struct spvs_phi *phi = spvs_new_phi(p, p->cur, infos[i].data_type, infos[i].comps);

                    phi->def = ins;
                    phi->leaf = i;
                    phi->next_pending = p->pending_phis;
                    p->pending_phis = phi;
                    leaves[i] = spvs_ssa(phi->ssa_id, infos[i].data_type, infos[i].comps);
                }
                break;
            }

            case SpvOpFunctionCall:
            {
                struct spvs_function *callee;

                if (wc < 4 || spvs_id(p, ins[3])->kind != ID_FUNCTION)
                    spvs_invalid(p, "Invalid function call.");
                callee = p->ids[ins[3]].u.func;
                spvs_emit_function(p, callee, ins);
                break;
            }

            case SpvOpBranch:
                spvs_branch(p, spvs_label_block(p, ins[1]));
                spvs_end_spirv_block(p);
                break;

            case SpvOpBranchConditional:
            {
                unsigned int true_block, false_block;
                struct vsir_src_operand condition;

                condition = spvs_leaf(p, ins[1]);
                /* "if (condition) discard;": Direct3D's discard does not end the invocation, so the
                 * program discards where it stands and goes on, and the derivatives that follow are
                 * taken in the control flow the module took them in. */
                if (ins[2] != ins[3] && (spvs_label_is_kill(p, ins[2]) || spvs_label_is_kill(p, ins[3]))
                        && condition.reg.type != VSIR_REGISTER_IMMCONST)
                {
                    bool kill_true = spvs_label_is_kill(p, ins[2]);
                    struct vkd3d_shader_instruction *vins = spvs_ins(p, VSIR_OP_DISCARD, 0, 1);
                    unsigned int kill_block = spvs_label_block(p, ins[kill_true ? 2 : 3]);
                    struct spvs_block *b = &p->blocks[kill_block];

                    vins->flags = kill_true ? VKD3D_SHADER_CONDITIONAL_OP_NZ : VKD3D_SHADER_CONDITIONAL_OP_Z;
                    vins->src[0] = condition;
                    if (b->expected_preds)
                        --b->expected_preds;
                    if (b->started && !b->sealed && b->pred_count >= b->expected_preds)
                        spvs_seal_block(p, kill_block);
                    spvs_branch(p, spvs_label_block(p, ins[kill_true ? 3 : 2]));
                    spvs_end_spirv_block(p);
                    break;
                }
                true_block = spvs_label_block(p, ins[2]);
                false_block = spvs_label_block(p, ins[3]);
                spvs_branch_conditional(p, condition, true_block, false_block);
                spvs_end_spirv_block(p);
                break;
            }

            case SpvOpSwitch:
                spvs_emit_switch(p, ins, wc);
                spvs_end_spirv_block(p);
                break;

            case SpvOpReturn:
            case SpvOpReturnValue:
                if (op == SpvOpReturnValue)
                {
                    if (wc < 2 || return_type->kind == ST_VOID)
                        spvs_invalid(p, "Invalid return.");
                    leaves = spvs_leaves(p, ins[1]);
                }
                else
                {
                    leaves = NULL;
                }
                if (!call)
                {
                    /* A geometry shader's outputs go out with its vertices. */
                    if (p->type != VKD3D_SHADER_TYPE_GEOMETRY)
                        spvs_flush_outputs(p, 0);
                    spvs_ret(p);
                }
                else if (func->return_count > 1)
                {
                    for (i = 0; leaves && i < return_type->leaf_count; ++i)
                        spvs_write_slot(p, p->return_slot + i, p->cur, &leaves[i]);
                    spvs_branch(p, p->cont_block);
                }
                else
                {
                    p->return_block = p->cur;
                    if (leaves)
                    {
                        p->return_leaves = spvs_alloc(p, max(return_type->leaf_count, 1) * sizeof(*leaves));
                        memcpy(p->return_leaves, leaves, return_type->leaf_count * sizeof(*leaves));
                    }
                }
                spvs_end_spirv_block(p);
                break;

            case SpvOpKill:
            case SpvOpTerminateInvocation:
            {
                struct vkd3d_shader_instruction *vins = spvs_ins(p, VSIR_OP_DISCARD, 0, 1);

                vins->flags = VKD3D_SHADER_CONDITIONAL_OP_NZ;
                vins->src[0] = spvs_u32(~0u);
                spvs_ret(p);
                spvs_end_spirv_block(p);
                break;
            }

            case SpvOpUnreachable:
                spvs_ret(p);
                spvs_end_spirv_block(p);
                break;

            case SpvOpFunctionEnd:
                break;

            default:
                spvs_emit_instruction(p, ins, wc);
                break;
        }
    }
    if (p->cur_label)
        spvs_invalid(p, "A block has no end.");
    spvs_resolve_phis(p);

    if (call)
    {
        const uint32_t result = call[2];

        if (func->return_count > 1)
        {
            spvs_start_block(p, p->cont_block);
            if (return_type->kind != ST_VOID)
            {
                leaves = spvs_set_value(p, result, return_type);
                for (i = 0; i < return_type->leaf_count; ++i)
                    leaves[i] = spvs_read_slot(p, p->return_slot + i, p->cur);
            }
        }
        else
        {
            if (func->return_count == 1 && p->return_block != ~0u)
            {
                p->cur = p->return_block;
            }
            else
            {
                /* The function never returns: what follows the call is not reached. */
                spvs_start_block(p, spvs_new_block(p, 0));
            }
            if (return_type->kind != ST_VOID)
            {
                leaves = spvs_set_value(p, result, return_type);
                if (p->return_leaves)
                {
                    memcpy(leaves, p->return_leaves, return_type->leaf_count * sizeof(*leaves));
                }
                else
                {
                    infos = spvs_type_leaf_infos(p, return_type);
                    for (i = 0; i < return_type->leaf_count; ++i)
                        leaves[i] = spvs_undef(infos[i].data_type, infos[i].comps);
                }
            }
        }
    }

    func->active = false;
    p->func = saved_func;
    p->return_block = saved_return_block;
    p->cont_block = saved_cont;
    p->return_slot = saved_return_slot;
    p->return_leaves = saved_return_leaves;
    p->returned = saved_returned;
    p->pending_phis = saved_phis;
    p->cur_label = saved_label;
}

/* Images. */

struct spvs_image_operands
{
    bool has_bias, has_lod, has_grad, has_const_offset, has_offset, has_const_offsets, has_sample, has_min_lod;
    struct vsir_src_operand bias, lod, dx, dy, offset, sample;
    uint32_t const_offset, const_offsets;
};

static void spvs_parse_image_operands(struct spvs_parser *p, const uint32_t *ins, unsigned int wc,
        unsigned int index, struct spvs_image_operands *o)
{
    uint32_t mask;

    memset(o, 0, sizeof(*o));
    if (index >= wc)
        return;
    mask = ins[index++];
#define NEXT() (index < wc ? ins[index++] : (spvs_invalid(p, "An image operand is missing."), 0))
    if (mask & SpvImageOperandsBiasMask)
    {
        o->has_bias = true;
        o->bias = spvs_leaf(p, NEXT());
    }
    if (mask & SpvImageOperandsLodMask)
    {
        o->has_lod = true;
        o->lod = spvs_leaf(p, NEXT());
    }
    if (mask & SpvImageOperandsGradMask)
    {
        o->has_grad = true;
        o->dx = spvs_leaf(p, NEXT());
        o->dy = spvs_leaf(p, NEXT());
    }
    if (mask & SpvImageOperandsConstOffsetMask)
    {
        o->has_const_offset = true;
        o->const_offset = NEXT();
    }
    if (mask & SpvImageOperandsOffsetMask)
    {
        uint32_t id = NEXT();

        if (spvs_is_constant(p, id))
        {
            o->has_const_offset = true;
            o->const_offset = id;
        }
        else
        {
            o->has_offset = true;
            o->offset = spvs_leaf(p, id);
        }
    }
    if (mask & SpvImageOperandsConstOffsetsMask)
    {
        o->has_const_offsets = true;
        o->const_offsets = NEXT();
    }
    if (mask & SpvImageOperandsSampleMask)
    {
        o->has_sample = true;
        o->sample = spvs_leaf(p, NEXT());
    }
    if (mask & SpvImageOperandsMinLodMask)
        o->has_min_lod = true;
#undef NEXT
    if (o->has_min_lod)
        spvs_unsupported(p, "the MinLod image operand");
}

static void spvs_texture_src(struct spvs_parser *p, struct vsir_src_operand *src, const struct spvs_pointer *ptr,
        unsigned int comps)
{
    const struct spvs_variable *var = ptr->var;

    if (!var->has_texture)
        spvs_invalid(p, "Variable %u is not an image.", var->id);
    vsir_src_operand_init(src, VSIR_REGISTER_NULL, VSIR_DATA_UNUSED, 0);
    spvs_descriptor_operand(p, &src->reg, var->is_uav ? VSIR_REGISTER_UAV : VSIR_REGISTER_RESOURCE,
            VSIR_DATA_UNUSED, var->res_id, ptr);
    src->swizzle = comps == 1 ? VKD3D_SHADER_SWIZZLE(X, X, X, X) : VKD3D_SHADER_NO_SWIZZLE;
}

static void spvs_sampler_src(struct spvs_parser *p, struct vsir_src_operand *src, const struct spvs_pointer *ptr,
        unsigned int component)
{
    const struct spvs_variable *var = ptr->var;

    if (!var->has_sampler)
        spvs_invalid(p, "Variable %u is not a sampler.", var->id);
    vsir_src_operand_init(src, VSIR_REGISTER_NULL, VSIR_DATA_UNUSED, 0);
    spvs_descriptor_operand(p, &src->reg, VSIR_REGISTER_SAMPLER, VSIR_DATA_UNUSED, var->sampler_id, ptr);
    src->swizzle = vkd3d_shader_create_swizzle(component, component, component, component);
}

static void spvs_set_texel_offset(struct spvs_parser *p, struct vkd3d_shader_instruction *vins, uint32_t id)
{
    struct spvs_constant *c = spvs_constant(p, id);
    int32_t v[3] = {0};
    unsigned int i;

    for (i = 0; i < c->type->scalar_count && i < 3; ++i)
        v[i] = c->words[i];
    for (i = 0; i < 3; ++i)
        if (v[i] < -8 || v[i] > 7)
            spvs_unsupported(p, "a texel offset outside -8 to 7");
    vins->texel_offset.u = v[0];
    vins->texel_offset.v = v[1];
    vins->texel_offset.w = v[2];
}

static bool spvs_const_offset_fits(struct spvs_parser *p, uint32_t id)
{
    struct spvs_constant *c = spvs_constant(p, id);
    unsigned int i;

    for (i = 0; i < c->type->scalar_count; ++i)
        if ((int32_t)c->words[i] < -8 || (int32_t)c->words[i] > 7)
            return false;
    return true;
}

static unsigned int spvs_image_coord_count(struct spvs_parser *p, const struct spvs_type *image)
{
    switch (image->dim)
    {
        case SpvDim1D:
        case SpvDimBuffer:
            return 1;
        case SpvDim2D:
        case SpvDimRect:
        case SpvDimSubpassData:
            return 2;
        case SpvDim3D:
        case SpvDimCube:
            return 3;
        default:
            spvs_todo(p, "Image dimension %u is not implemented.", image->dim);
    }
}

static void spvs_image_ins_init(struct spvs_parser *p, struct vkd3d_shader_instruction *vins,
        const struct spvs_type *image)
{
    enum vsir_data_type data_type = spvs_image_data_type(p, image);
    unsigned int i;

    vins->resource_type = spvs_resource_type(p, image);
    for (i = 0; i < VKD3D_VEC4_SIZE; ++i)
        vins->resource_data_type[i] = data_type;
}

static struct vsir_src_operand spvs_frag_coord(struct spvs_parser *p)
{
    struct vsir_signature *s = &p->program->input_signature;
    struct vsir_src_operand src;
    unsigned int element;

    element = spvs_add_element(p, s, "SV_Position", 0, VKD3D_SHADER_SV_POSITION, VSIR_DATA_F32,
            SPVS_REGISTER_UNASSIGNED, 0xf, 0, 0);
    vsir_src_operand_init(&src, VSIR_REGISTER_INPUT, VSIR_DATA_F32, 1);
    src.reg.idx[0].offset = element;
    src.reg.dimension = VSIR_DIMENSION_VEC4;
    src.swizzle = VKD3D_SHADER_NO_SWIZZLE;
    return src;
}

static void spvs_emit_image_op(struct spvs_parser *p, const uint32_t *ins, unsigned int wc)
{
    SpvOp op = ins[0] & 0xffff;
    struct vsir_src_operand coord, ref = {0}, r, scalars[VKD3D_VEC4_SIZE], srcs[6];
    const struct spvs_type *type = NULL, *image, *coord_type;
    struct spvs_pointer *tex, *sampler = NULL;
    struct vkd3d_shader_instruction *vins;
    unsigned int id = 0, i, n, dims, ssa, comps, operand_index, src_count = 0;
    bool proj = false, dref = false, pixel = p->type == VKD3D_SHADER_TYPE_PIXEL;
    enum vkd3d_shader_opcode opcode;
    struct spvs_image_operands o;
    struct spvs_value *value;
    enum vsir_data_type dt;

    if (op == SpvOpImageWrite)
    {
        if (wc < 4)
            spvs_invalid(p, "An image instruction is too short.");
        value = &p->values[spvs_id(p, ins[1]) - p->ids];
        if (value->kind != VAL_IMAGE)
            spvs_invalid(p, "Id %u is not an image.", ins[1]);
        tex = value->ptr;
        image = tex->var->image_type;
        if (!tex->var->is_uav)
            spvs_invalid(p, "A write to an image that is not a storage image.");
        coord = spvs_typed(spvs_leaf(p, ins[2]), VSIR_DATA_U32);
        r = spvs_leaf(p, ins[3]);
        r = spvs_splat(&r, VKD3D_VEC4_SIZE);
        if (spvs_value_type(p, ins[3])->comps > 1)
            r = spvs_leaf(p, ins[3]);
        vins = spvs_ins(p, VSIR_OP_STORE_UAV_TYPED, 1, 2);
        vsir_dst_operand_init(&vins->dst[0], VSIR_REGISTER_NULL, VSIR_DATA_UNUSED, 0);
        spvs_descriptor_operand(p, &vins->dst[0].reg, VSIR_REGISTER_UAV, VSIR_DATA_UNUSED, tex->var->res_id, tex);
        vins->dst[0].write_mask = VKD3DSP_WRITEMASK_ALL;
        vins->src[0] = coord;
        vins->src[1] = r;
        spvs_image_ins_init(p, vins, image);
        return;
    }

    if (wc < 4)
        spvs_invalid(p, "An image instruction is too short.");
    type = spvs_type(p, ins[1]);
    id = ins[2];
    spvs_id(p, id);
    spvs_id(p, ins[3]);

    switch (op)
    {
        case SpvOpSampledImage:
            if (wc < 5 || p->values[ins[3]].kind != VAL_IMAGE || p->values[spvs_id(p, ins[4]) - p->ids].kind
                    != VAL_SAMPLER)
                spvs_invalid(p, "OpSampledImage of values that are not an image and a sampler.");
            value = &p->values[id];
            memset(value, 0, sizeof(*value));
            value->kind = VAL_SAMPLED_IMAGE;
            value->type = type;
            value->ptr = p->values[ins[3]].ptr;
            value->sampler = p->values[ins[4]].ptr;
            return;

        case SpvOpImage:
            if (p->values[ins[3]].kind != VAL_SAMPLED_IMAGE)
                spvs_invalid(p, "OpImage of a value that is not a sampled image.");
            value = &p->values[id];
            memset(value, 0, sizeof(*value));
            value->kind = VAL_IMAGE;
            value->type = type;
            value->ptr = p->values[ins[3]].ptr;
            return;

        case SpvOpImageTexelPointer:
            if (wc < 6)
                spvs_invalid(p, "An image instruction is too short.");
            tex = spvs_pointer(p, ins[3]);
            if (tex->var->kind != VAR_RESOURCE || !tex->var->is_uav)
                spvs_invalid(p, "A texel pointer into a variable that is not a storage image.");
            value = &p->values[id];
            memset(value, 0, sizeof(*value));
            value->kind = VAL_TEXEL_POINTER;
            value->type = type;
            value->ptr = tex;
            value->coord = spvs_plain(p, spvs_typed(spvs_leaf(p, ins[4]), VSIR_DATA_U32),
                    spvs_value_type(p, ins[4])->comps);
            return;

        default:
            break;
    }

    value = &p->values[ins[3]];
    if (value->kind != VAL_IMAGE && value->kind != VAL_SAMPLED_IMAGE)
        spvs_invalid(p, "Id %u is not an image.", ins[3]);
    tex = value->ptr;
    if (value->kind == VAL_SAMPLED_IMAGE)
        sampler = value->sampler;
    if (!tex->var->has_texture)
        spvs_invalid(p, "Variable %u is not an image.", tex->var->id);
    image = tex->var->image_type;
    dims = spvs_image_coord_count(p, image);
    dt = spvs_image_data_type(p, image);
    spvs_check_type(p, type);

    switch (op)
    {
        case SpvOpImageQuerySize:
        case SpvOpImageQuerySizeLod:
        case SpvOpImageQueryLevels:
            if (image->dim == SpvDimBuffer)
            {
                vins = spvs_ins(p, VSIR_OP_BUFINFO, 1, 1);
                ssa = p->program->ssa_count++;
                spvs_ssa_dst(&vins->dst[0], ssa, VSIR_DATA_U32, 1);
                spvs_texture_src(p, &vins->src[0], tex, 4);
                spvs_set_leaf(p, id, type, spvs_ssa(ssa, VSIR_DATA_U32, 1));
                return;
            }
            vins = spvs_ins(p, VSIR_OP_RESINFO, 1, 2);
            vins->flags = VKD3DSI_RESINFO_UINT;
            ssa = p->program->ssa_count++;
            spvs_ssa_dst(&vins->dst[0], ssa, VSIR_DATA_U32, 4);
            vins->src[0] = op == SpvOpImageQuerySizeLod && wc > 4
                    ? spvs_typed(spvs_leaf(p, ins[4]), VSIR_DATA_U32) : spvs_u32(0);
            spvs_texture_src(p, &vins->src[1], tex, 4);
            spvs_image_ins_init(p, vins, image);
            r = spvs_ssa(ssa, VSIR_DATA_U32, 4);
            if (op == SpvOpImageQueryLevels)
            {
                spvs_set_leaf(p, id, type, spvs_comp(&r, 3));
            }
            else
            {
                static const unsigned int sel[VKD3D_VEC4_SIZE] = {0, 1, 2, 3};

                spvs_set_leaf(p, id, type, spvs_select(&r, type->comps, sel));
            }
            return;

        case SpvOpImageQuerySamples:
            vins = spvs_ins(p, VSIR_OP_SAMPLE_INFO, 1, 1);
            vins->flags = VKD3DSI_SAMPLE_INFO_UINT;
            ssa = p->program->ssa_count++;
            spvs_ssa_dst(&vins->dst[0], ssa, VSIR_DATA_U32, 4);
            spvs_texture_src(p, &vins->src[0], tex, 4);
            spvs_image_ins_init(p, vins, image);
            r = spvs_ssa(ssa, VSIR_DATA_U32, 4);
            spvs_set_leaf(p, id, type, spvs_comp(&r, 0));
            return;

        case SpvOpImageQueryLod:
        {
            static const unsigned int sel[VKD3D_VEC4_SIZE] = {0, 1, 1, 1};

            if (wc < 5 || !sampler)
                spvs_invalid(p, "Invalid OpImageQueryLod.");
            vins = spvs_ins(p, VSIR_OP_LOD, 1, 3);
            ssa = p->program->ssa_count++;
            spvs_ssa_dst(&vins->dst[0], ssa, VSIR_DATA_F32, 4);
            vins->src[0] = spvs_leaf(p, ins[4]);
            spvs_texture_src(p, &vins->src[1], tex, 4);
            spvs_sampler_src(p, &vins->src[2], sampler, 0);
            vins->src[2].swizzle = VKD3D_SHADER_NO_SWIZZLE;
            spvs_image_ins_init(p, vins, image);
            r = spvs_ssa(ssa, VSIR_DATA_F32, 4);
            spvs_set_leaf(p, id, type, spvs_select(&r, 2, sel));
            return;
        }

        case SpvOpImageFetch:
        case SpvOpImageRead:
        {
            bool uav = tex->var->is_uav;

            if (wc < 5)
                spvs_invalid(p, "An image instruction is too short.");
            spvs_parse_image_operands(p, ins, wc, 5, &o);
            coord = spvs_typed(spvs_leaf(p, ins[4]), VSIR_DATA_U32);
            coord_type = spvs_value_type(p, ins[4]);
            n = min(coord_type->comps, dims + image->arrayed);
            if (image->dim == SpvDimSubpassData)
            {
                /* The texel under the fragment. */
                struct vsir_src_operand position = spvs_frag_coord(p);

                position = spvs_op1(p, VSIR_OP_FTOI, VSIR_DATA_I32, 2, position);
                coord = spvs_op2(p, VSIR_OP_IADD, VSIR_DATA_U32, 2, spvs_typed(position, VSIR_DATA_U32), coord);
                n = 2;
            }
            /* An offset that the instruction cannot hold is added to the coordinates. */
            if (o.has_offset || (o.has_const_offset && !spvs_const_offset_fits(p, o.const_offset)))
            {
                struct vsir_src_operand offset = o.has_offset ? o.offset : spvs_leaf(p, o.const_offset);
                unsigned int count = min(dims, n);

                for (i = 0; i < n; ++i)
                    scalars[i] = i < count ? spvs_op2(p, VSIR_OP_IADD, VSIR_DATA_U32, 1, spvs_comp(&coord, i),
                            spvs_typed(spvs_comp(&offset, min(i, dims - 1)), VSIR_DATA_U32)) : spvs_comp(&coord, i);
                coord = spvs_construct(p, VSIR_DATA_U32, n, scalars);
                o.has_offset = o.has_const_offset = false;
            }
            for (i = 0; i < 3; ++i)
                scalars[i] = i < n ? spvs_comp(&coord, i) : spvs_u32(0);
            scalars[3] = o.has_lod ? spvs_typed(spvs_comp(&o.lod, 0), VSIR_DATA_U32) : spvs_u32(0);
            coord = spvs_construct(p, VSIR_DATA_U32, 4, scalars);

            opcode = uav ? VSIR_OP_LD_UAV_TYPED : image->ms ? VSIR_OP_LD2DMS : VSIR_OP_LD;
            vins = spvs_ins(p, opcode, 1, 2 + (opcode == VSIR_OP_LD2DMS));
            ssa = p->program->ssa_count++;
            spvs_ssa_dst(&vins->dst[0], ssa, dt, 4);
            vins->src[0] = coord;
            spvs_texture_src(p, &vins->src[1], tex, 4);
            if (opcode == VSIR_OP_LD2DMS)
                vins->src[2] = o.has_sample ? spvs_typed(o.sample, VSIR_DATA_U32) : spvs_u32(0);
            if (o.has_const_offset)
                spvs_set_texel_offset(p, vins, o.const_offset);
            if (o.has_offset)
                spvs_unsupported(p, "a texel offset that is not a constant");
            spvs_image_ins_init(p, vins, image);
            r = spvs_ssa(ssa, dt, 4);
            {
                static const unsigned int sel[VKD3D_VEC4_SIZE] = {0, 1, 2, 3};

                spvs_set_leaf(p, id, type, spvs_select(&r, type->comps, sel));
            }
            return;
        }

        default:
            break;
    }

    /* Sampling and gathering. */
    if (!sampler || wc < 5)
        spvs_invalid(p, "An image is sampled without a sampler.");
    coord = spvs_leaf(p, ins[4]);
    coord_type = spvs_value_type(p, ins[4]);
    operand_index = 5;
    switch (op)
    {
        case SpvOpImageSampleProjImplicitLod:
        case SpvOpImageSampleProjExplicitLod:
            proj = true;
            break;
        case SpvOpImageSampleProjDrefImplicitLod:
        case SpvOpImageSampleProjDrefExplicitLod:
            proj = true;
            /* fall through */
        case SpvOpImageSampleDrefImplicitLod:
        case SpvOpImageSampleDrefExplicitLod:
        case SpvOpImageDrefGather:
            dref = true;
            if (wc < 6)
                spvs_invalid(p, "An image instruction is too short.");
            ref = spvs_leaf(p, ins[5]);
            operand_index = 6;
            break;
        case SpvOpImageGather:
            if (wc < 6)
                spvs_invalid(p, "An image instruction is too short.");
            operand_index = 6;
            break;
        case SpvOpImageSampleImplicitLod:
        case SpvOpImageSampleExplicitLod:
            break;
        default:
            spvs_todo(p, "Image instruction %u is not implemented.", op);
    }
    spvs_parse_image_operands(p, ins, wc, operand_index, &o);
    if (dref)
        sampler->var->comparison = true;

    if (proj)
    {
        struct vsir_src_operand q;

        if (coord_type->comps <= dims)
            spvs_invalid(p, "A projective coordinate has no divisor.");
        q = spvs_comp(&coord, dims);
        for (i = 0; i < dims; ++i)
            scalars[i] = spvs_comp(&coord, i);
        coord = spvs_construct(p, VSIR_DATA_F32, dims, scalars);
        coord = spvs_op2(p, VSIR_OP_DIV, VSIR_DATA_F32, dims, coord, spvs_splat(&q, dims));
        if (dref)
            ref = spvs_op2(p, VSIR_OP_DIV, VSIR_DATA_F32, 1, ref, q);
    }
    if (o.has_offset && op != SpvOpImageGather && op != SpvOpImageDrefGather)
        spvs_unsupported(p, "a texel offset that is not a constant");

    if (op == SpvOpImageGather || op == SpvOpImageDrefGather)
    {
        unsigned int component = dref ? 0 : spvs_constant_u32(p, ins[5]), count = 1, k;
        struct spvs_constant *offsets = o.has_const_offsets ? spvs_constant(p, o.const_offsets) : NULL;
        bool po = o.has_offset || o.has_const_offsets
                || (o.has_const_offset && !spvs_const_offset_fits(p, o.const_offset));

        if (component > 3)
            spvs_invalid(p, "A gather of a component that does not exist.");
        if (offsets)
            count = 4;
        for (k = 0; k < count; ++k)
        {
            src_count = 0;
            srcs[src_count++] = coord;
            if (po)
            {
                if (offsets)
                    srcs[src_count++] = spvs_const_vec(VSIR_DATA_I32, 2, &offsets->words[min(2 * k,
                            offsets->type->scalar_count - 2)]);
                else if (o.has_offset)
                    srcs[src_count++] = spvs_typed(o.offset, VSIR_DATA_I32);
                else
                    srcs[src_count++] = spvs_typed(spvs_leaf(p, o.const_offset), VSIR_DATA_I32);
            }
            opcode = dref ? (po ? VSIR_OP_GATHER4_PO_C : VSIR_OP_GATHER4_C)
                    : (po ? VSIR_OP_GATHER4_PO : VSIR_OP_GATHER4);
            vins = spvs_ins(p, opcode, 1, src_count + 2 + dref);
            for (i = 0; i < src_count; ++i)
                vins->src[i] = srcs[i];
            spvs_texture_src(p, &vins->src[src_count++], tex, 4);
            spvs_sampler_src(p, &vins->src[src_count++], sampler, component);
            if (dref)
                vins->src[src_count++] = ref;
            ssa = p->program->ssa_count++;
            spvs_ssa_dst(&vins->dst[0], ssa, dt, 4);
            if (o.has_const_offset && !po)
                spvs_set_texel_offset(p, vins, o.const_offset);
            spvs_image_ins_init(p, vins, image);
            r = spvs_ssa(ssa, dt, 4);
            /* With an offset for each texel, each is the one a gather has in its fourth component. */
            scalars[k] = spvs_comp(&r, 3);
        }
        if (offsets)
            r = spvs_construct(p, dt, 4, scalars);
        spvs_set_leaf(p, id, type, r);
        return;
    }

    comps = dref ? 1 : 4;
    srcs[src_count++] = coord;
    src_count += 2;
    if (dref)
    {
        bool zero = o.has_lod && o.lod.reg.type == VSIR_REGISTER_IMMCONST && !(o.lod.reg.u.immconst_u32[0] << 1);

        if (o.has_bias || o.has_grad || (o.has_lod && !zero))
            spvs_unsupported(p, "a depth comparison sample with a bias, gradients or a level of detail other "
                    "than zero");
        opcode = zero || !pixel ? VSIR_OP_SAMPLE_C_LZ : VSIR_OP_SAMPLE_C;
        srcs[src_count++] = ref;
    }
    else if (o.has_grad)
    {
        opcode = VSIR_OP_SAMPLE_GRAD;
        srcs[src_count++] = o.dx;
        srcs[src_count++] = o.dy;
    }
    else if (o.has_lod)
    {
        opcode = VSIR_OP_SAMPLE_LOD;
        srcs[src_count++] = o.lod;
    }
    else if (!pixel)
    {
        /* Outside pixel shaders there are no derivatives: the base level. */
        opcode = VSIR_OP_SAMPLE_LOD;
        srcs[src_count++] = spvs_f32(0.0f);
    }
    else if (o.has_bias)
    {
        opcode = VSIR_OP_SAMPLE_B;
        srcs[src_count++] = o.bias;
    }
    else
    {
        opcode = VSIR_OP_SAMPLE;
    }

    vins = spvs_ins(p, opcode, 1, src_count);
    for (i = 0; i < src_count; ++i)
        if (i != 1 && i != 2)
            vins->src[i] = srcs[i];
    spvs_texture_src(p, &vins->src[1], tex, comps);
    spvs_sampler_src(p, &vins->src[2], sampler, 0);
    vins->src[2].swizzle = VKD3D_SHADER_NO_SWIZZLE;
    ssa = p->program->ssa_count++;
    spvs_ssa_dst(&vins->dst[0], ssa, dt, comps);
    if (o.has_const_offset)
        spvs_set_texel_offset(p, vins, o.const_offset);
    spvs_image_ins_init(p, vins, image);
    spvs_set_leaf(p, id, type, spvs_ssa(ssa, dt, comps));
}

/* GLSL.std.450. */

static struct vsir_src_operand spvs_fconst(float value, unsigned int comps)
{
    struct vsir_src_operand c = spvs_f32(value);

    return spvs_splat(&c, comps);
}

static struct vsir_src_operand spvs_iconst(enum vsir_data_type data_type, uint32_t value, unsigned int comps)
{
    struct vsir_src_operand c = spvs_const(data_type, value);

    return spvs_splat(&c, comps);
}

/* An operation that the lowering to shader model 5 has for scalars only, on each component. */
static struct vsir_src_operand spvs_scalarize(struct spvs_parser *p, enum vkd3d_shader_opcode opcode,
        unsigned int comps, const struct vsir_src_operand *a)
{
    struct vsir_src_operand scalars[VKD3D_VEC4_SIZE];
    unsigned int i;

    for (i = 0; i < comps; ++i)
        scalars[i] = spvs_op1(p, opcode, VSIR_DATA_F32, 1, spvs_comp(a, i));
    return spvs_construct(p, VSIR_DATA_F32, comps, scalars);
}

static struct vsir_src_operand spvs_fop2(struct spvs_parser *p, enum vkd3d_shader_opcode opcode,
        unsigned int comps, struct vsir_src_operand a, struct vsir_src_operand b)
{
    return spvs_op2(p, opcode, VSIR_DATA_F32, comps, a, b);
}

static struct vsir_src_operand spvs_fop1(struct spvs_parser *p, enum vkd3d_shader_opcode opcode,
        unsigned int comps, struct vsir_src_operand a)
{
    return spvs_op1(p, opcode, VSIR_DATA_F32, comps, a);
}

static struct vsir_src_operand spvs_sub(struct spvs_parser *p, unsigned int comps, struct vsir_src_operand a,
        struct vsir_src_operand b)
{
    return spvs_fop2(p, VSIR_OP_ADD, comps, a, spvs_neg(spvs_plain(p, b, comps)));
}

/* The determinant of the square matrix of the scalars m[column][row]. */
static struct vsir_src_operand spvs_determinant(struct spvs_parser *p,
        struct vsir_src_operand m[4][4], unsigned int n)
{
    struct vsir_src_operand sub[4][4], term, sum = {0};
    unsigned int i, j, k, c;

    if (n == 1)
        return m[0][0];
    if (n == 2)
        return spvs_sub(p, 1, spvs_fop2(p, VSIR_OP_MUL, 1, m[0][0], m[1][1]),
                spvs_fop2(p, VSIR_OP_MUL, 1, m[1][0], m[0][1]));
    /* Along the first row. */
    for (i = 0; i < n; ++i)
    {
        for (j = 0, c = 0; j < n; ++j)
        {
            if (j == i)
                continue;
            for (k = 1; k < n; ++k)
                sub[c][k - 1] = m[j][k];
            ++c;
        }
        term = spvs_fop2(p, VSIR_OP_MUL, 1, m[i][0], spvs_determinant(p, sub, n - 1));
        if (!i)
            sum = term;
        else if (i & 1)
            sum = spvs_sub(p, 1, sum, term);
        else
            sum = spvs_fop2(p, VSIR_OP_ADD, 1, sum, term);
    }
    return sum;
}

static void spvs_matrix_scalars(const struct vsir_src_operand *columns, unsigned int n,
        struct vsir_src_operand m[4][4])
{
    unsigned int i, j;

    for (i = 0; i < n; ++i)
        for (j = 0; j < n; ++j)
            m[i][j] = spvs_comp(&columns[i], j);
}

static void spvs_matrix_inverse(struct spvs_parser *p, const struct vsir_src_operand *columns, unsigned int n,
        struct vsir_src_operand *out)
{
    struct vsir_src_operand m[4][4], sub[4][4], cof[4][4], det, inv, scalars[VKD3D_VEC4_SIZE];
    unsigned int i, j, a, b, ca, cb;

    spvs_matrix_scalars(columns, n, m);
    /* The cofactor of the element in column i, row j. */
    for (i = 0; i < n; ++i)
    {
        for (j = 0; j < n; ++j)
        {
            for (a = 0, ca = 0; a < n; ++a)
            {
                if (a == i)
                    continue;
                for (b = 0, cb = 0; b < n; ++b)
                {
                    if (b == j)
                        continue;
                    sub[ca][cb++] = m[a][b];
                }
                ++ca;
            }
            cof[i][j] = spvs_plain(p, spvs_determinant(p, sub, n - 1), 1);
            if ((i + j) & 1)
                cof[i][j] = spvs_neg(cof[i][j]);
        }
    }
    det = spvs_fop2(p, VSIR_OP_MUL, 1, m[0][0], cof[0][0]);
    for (i = 1; i < n; ++i)
        det = spvs_op3(p, VSIR_OP_MAD, VSIR_DATA_F32, 1, m[i][0], cof[i][0], det);
    inv = spvs_fop2(p, VSIR_OP_DIV, 1, spvs_f32(1.0f), det);
    /* The inverse is the transposed cofactors over the determinant. */
    for (i = 0; i < n; ++i)
    {
        for (j = 0; j < n; ++j)
            scalars[j] = spvs_fop1(p, VSIR_OP_MOV, 1, cof[j][i]);
        out[i] = spvs_fop2(p, VSIR_OP_MUL, n, spvs_construct(p, VSIR_DATA_F32, n, scalars), spvs_splat(&inv, n));
    }
}

static struct vsir_src_operand spvs_atan2(struct spvs_parser *p, unsigned int comps, struct vsir_src_operand y,
        struct vsir_src_operand x)
{
    struct vsir_src_operand scalars[VKD3D_VEC4_SIZE], t, neg, offset, ys, xs, zero;
    unsigned int i;

    for (i = 0; i < comps; ++i)
    {
        ys = spvs_comp(&y, i);
        xs = spvs_comp(&x, i);
        t = spvs_fop1(p, VSIR_OP_ATAN, 1, spvs_fop2(p, VSIR_OP_DIV, 1, ys, xs));
        /* In the left half plane the angle is half a turn further, towards the sign of y. */
        neg = spvs_op2(p, VSIR_OP_LTO, VSIR_DATA_BOOL, 1, xs, spvs_f32(0.0f));
        offset = spvs_op3(p, VSIR_OP_MOVC, VSIR_DATA_F32, 1,
                spvs_op2(p, VSIR_OP_LTO, VSIR_DATA_BOOL, 1, ys, spvs_f32(0.0f)),
                spvs_f32(-3.14159265f), spvs_f32(3.14159265f));
        offset = spvs_op3(p, VSIR_OP_MOVC, VSIR_DATA_F32, 1, neg, offset, spvs_f32(0.0f));
        t = spvs_fop2(p, VSIR_OP_ADD, 1, t, offset);
        /* On the y axis the quotient has no value. */
        zero = spvs_op2(p, VSIR_OP_EQO, VSIR_DATA_BOOL, 1, xs, spvs_f32(0.0f));
        offset = spvs_op3(p, VSIR_OP_MOVC, VSIR_DATA_F32, 1,
                spvs_op2(p, VSIR_OP_LTO, VSIR_DATA_BOOL, 1, ys, spvs_f32(0.0f)),
                spvs_f32(-1.57079633f), spvs_f32(1.57079633f));
        offset = spvs_op3(p, VSIR_OP_MOVC, VSIR_DATA_F32, 1,
                spvs_op2(p, VSIR_OP_EQO, VSIR_DATA_BOOL, 1, ys, spvs_f32(0.0f)), spvs_f32(0.0f), offset);
        scalars[i] = spvs_op3(p, VSIR_OP_MOVC, VSIR_DATA_F32, 1, zero, offset, t);
    }
    return spvs_construct(p, VSIR_DATA_F32, comps, scalars);
}

static struct vsir_src_operand spvs_pack_norm(struct spvs_parser *p, struct vsir_src_operand v, unsigned int count,
        unsigned int bits, bool is_signed)
{
    float scale = (float)((1u << (bits - is_signed)) - 1);
    struct vsir_src_operand r, part;
    unsigned int i;

    v = spvs_fop2(p, VSIR_OP_MAX, count, v, spvs_fconst(is_signed ? -1.0f : 0.0f, count));
    v = spvs_fop2(p, VSIR_OP_MIN, count, v, spvs_fconst(1.0f, count));
    v = spvs_fop2(p, VSIR_OP_MUL, count, v, spvs_fconst(scale, count));
    v = spvs_fop1(p, VSIR_OP_ROUND_NE, count, v);
    v = spvs_op1(p, is_signed ? VSIR_OP_FTOI : VSIR_OP_FTOU, VSIR_DATA_U32, count, v);
    v = spvs_op2(p, VSIR_OP_AND, VSIR_DATA_U32, count, v, spvs_iconst(VSIR_DATA_U32, (1u << bits) - 1, count));
    r = spvs_comp(&v, 0);
    for (i = 1; i < count; ++i)
    {
        part = spvs_op2(p, VSIR_OP_ISHL, VSIR_DATA_U32, 1, spvs_comp(&v, i), spvs_u32(bits * i));
        r = spvs_op2(p, VSIR_OP_OR, VSIR_DATA_U32, 1, r, part);
    }
    return r;
}

static struct vsir_src_operand spvs_unpack_norm(struct spvs_parser *p, struct vsir_src_operand v,
        unsigned int count, unsigned int bits, bool is_signed)
{
    float scale = 1.0f / (float)((1u << (bits - is_signed)) - 1);
    uint32_t offsets[VKD3D_VEC4_SIZE], i;
    struct vsir_src_operand r;

    for (i = 0; i < VKD3D_VEC4_SIZE; ++i)
        offsets[i] = bits * i;
    r = spvs_op3(p, is_signed ? VSIR_OP_IBFE : VSIR_OP_UBFE, is_signed ? VSIR_DATA_I32 : VSIR_DATA_U32, count,
            spvs_iconst(VSIR_DATA_U32, bits, count), spvs_const_vec(VSIR_DATA_U32, count, offsets),
            spvs_splat(&v, count));
    r = spvs_fop1(p, is_signed ? VSIR_OP_ITOF : VSIR_OP_UTOF, count, r);
    r = spvs_fop2(p, VSIR_OP_MUL, count, r, spvs_fconst(scale, count));
    if (is_signed)
        r = spvs_fop2(p, VSIR_OP_MAX, count, r, spvs_fconst(-1.0f, count));
    return r;
}

/* The exponent and the significand in [0.5, 1) of a number. */
static void spvs_frexp(struct spvs_parser *p, unsigned int comps, struct vsir_src_operand x,
        struct vsir_src_operand *significand, struct vsir_src_operand *exponent)
{
    struct vsir_src_operand bits = spvs_typed(spvs_plain(p, x, comps), VSIR_DATA_U32), e, m, zero;

    e = spvs_op3(p, VSIR_OP_UBFE, VSIR_DATA_U32, comps, spvs_iconst(VSIR_DATA_U32, 8, comps),
            spvs_iconst(VSIR_DATA_U32, 23, comps), bits);
    e = spvs_op2(p, VSIR_OP_IADD, VSIR_DATA_I32, comps, spvs_typed(e, VSIR_DATA_I32),
            spvs_iconst(VSIR_DATA_I32, -126, comps));
    m = spvs_op2(p, VSIR_OP_AND, VSIR_DATA_U32, comps, bits, spvs_iconst(VSIR_DATA_U32, 0x807fffff, comps));
    m = spvs_op2(p, VSIR_OP_OR, VSIR_DATA_U32, comps, m, spvs_iconst(VSIR_DATA_U32, 0x3f000000, comps));
    zero = spvs_op2(p, VSIR_OP_EQO, VSIR_DATA_BOOL, comps, x, spvs_fconst(0.0f, comps));
    *significand = spvs_op3(p, VSIR_OP_MOVC, VSIR_DATA_F32, comps, zero, x, spvs_typed(m, VSIR_DATA_F32));
    *exponent = spvs_op3(p, VSIR_OP_MOVC, VSIR_DATA_I32, comps, zero, spvs_iconst(VSIR_DATA_I32, 0, comps), e);
}

static struct vsir_src_operand spvs_eval(struct spvs_parser *p, enum vkd3d_shader_opcode opcode, uint32_t pointer_id,
        const struct vsir_src_operand *extra, unsigned int comps)
{
    struct spvs_pointer *ptr = spvs_pointer(p, pointer_id);
    const struct spvs_io_leaf *io;
    struct vkd3d_shader_instruction *vins;
    struct vsir_src_operand src, r;
    unsigned int ssa;

    if (ptr->var->kind != VAR_INPUT || !spvs_type_is_numeric(ptr->type) || ptr->dyn_count)
        spvs_invalid(p, "An interpolation of a pointer that is not at an input.");
    io = &ptr->var->io[ptr->leaf];
    if (io->kind != IO_ELEMENT)
        spvs_invalid(p, "An interpolation of a built-in.");
    src = spvs_io_operand(p, ptr, io, io->reg_data_type, io->comps);
    vins = spvs_ins(p, opcode, 1, extra ? 2 : 1);
    ssa = p->program->ssa_count++;
    spvs_ssa_dst(&vins->dst[0], ssa, VSIR_DATA_F32, io->comps);
    vins->src[0] = src;
    if (extra)
        vins->src[1] = *extra;
    r = spvs_ssa(ssa, VSIR_DATA_F32, io->comps);
    if (ptr->comp >= 0)
        return spvs_comp(&r, ptr->comp);
    (void)comps;
    return r;
}

static void spvs_emit_glsl(struct spvs_parser *p, const uint32_t *ins, unsigned int wc)
{
    const struct spvs_type *type = spvs_type(p, ins[1]), *src_type;
    struct vsir_src_operand a = {0}, b = {0}, c = {0}, r, t, u, *leaves, out[VKD3D_VEC4_SIZE];
    unsigned int comps = type->comps, n, argc = wc - 5;
    enum vsir_data_type dt = type->data_type;
    struct vsir_src_operand m[4][4];
    uint32_t id = ins[2], ext = ins[4];
    bool pointer_first = ext == GLSLstd450InterpolateAtCentroid || ext == GLSLstd450InterpolateAtSample
            || ext == GLSLstd450InterpolateAtOffset;
    bool matrix = ext == GLSLstd450Determinant || ext == GLSLstd450MatrixInverse;

    spvs_check_type(p, type);
    if (!matrix && !pointer_first)
    {
        if (argc > 0)
            a = spvs_operand(p, ins[5], spvs_type_is_numeric(type) ? comps : 1);
        if (argc > 1 && ext != GLSLstd450Modf && ext != GLSLstd450Frexp)
            b = spvs_operand(p, ins[6], spvs_type_is_numeric(type) ? comps : 1);
        if (argc > 2)
            c = spvs_operand(p, ins[7], spvs_type_is_numeric(type) ? comps : 1);
    }
    if (!argc)
        spvs_invalid(p, "An extended instruction has no operands.");

    switch (ext)
    {
        case GLSLstd450Round:
        case GLSLstd450RoundEven:
            r = spvs_fop1(p, VSIR_OP_ROUND_NE, comps, a);
            break;
        case GLSLstd450Trunc:
            r = spvs_fop1(p, VSIR_OP_ROUND_Z, comps, a);
            break;
        case GLSLstd450FAbs:
            r = spvs_fop1(p, VSIR_OP_ABS, comps, a);
            break;
        case GLSLstd450SAbs:
            r = spvs_op2(p, VSIR_OP_IMAX, dt, comps, a, spvs_op1(p, VSIR_OP_INEG, dt, comps, a));
            break;
        case GLSLstd450FSign:
            t = spvs_op2(p, VSIR_OP_LTO, VSIR_DATA_BOOL, comps, spvs_fconst(0.0f, comps), a);
            u = spvs_op2(p, VSIR_OP_LTO, VSIR_DATA_BOOL, comps, a, spvs_fconst(0.0f, comps));
            t = spvs_op3(p, VSIR_OP_MOVC, dt, comps, t, spvs_fconst(1.0f, comps), spvs_fconst(0.0f, comps));
            r = spvs_op3(p, VSIR_OP_MOVC, dt, comps, u, spvs_fconst(-1.0f, comps), t);
            break;
        case GLSLstd450SSign:
            t = spvs_op2(p, VSIR_OP_ILT, VSIR_DATA_BOOL, comps, spvs_iconst(dt, 0, comps), a);
            u = spvs_op2(p, VSIR_OP_ILT, VSIR_DATA_BOOL, comps, a, spvs_iconst(dt, 0, comps));
            t = spvs_op3(p, VSIR_OP_MOVC, dt, comps, t, spvs_iconst(dt, 1, comps), spvs_iconst(dt, 0, comps));
            r = spvs_op3(p, VSIR_OP_MOVC, dt, comps, u, spvs_iconst(dt, ~0u, comps), t);
            break;
        case GLSLstd450Floor:
            r = spvs_fop1(p, VSIR_OP_ROUND_NI, comps, a);
            break;
        case GLSLstd450Ceil:
            r = spvs_fop1(p, VSIR_OP_ROUND_PI, comps, a);
            break;
        case GLSLstd450Fract:
            r = spvs_fop1(p, VSIR_OP_FRC, comps, a);
            break;
        case GLSLstd450Radians:
            r = spvs_fop2(p, VSIR_OP_MUL, comps, a, spvs_fconst(0.0174532925f, comps));
            break;
        case GLSLstd450Degrees:
            r = spvs_fop2(p, VSIR_OP_MUL, comps, a, spvs_fconst(57.2957795f, comps));
            break;
        case GLSLstd450Sin:
            r = spvs_fop1(p, VSIR_OP_SIN, comps, a);
            break;
        case GLSLstd450Cos:
            r = spvs_fop1(p, VSIR_OP_COS, comps, a);
            break;
        case GLSLstd450Tan:
            r = spvs_fop2(p, VSIR_OP_DIV, comps, spvs_fop1(p, VSIR_OP_SIN, comps, a),
                    spvs_fop1(p, VSIR_OP_COS, comps, a));
            break;
        case GLSLstd450Asin:
            r = spvs_scalarize(p, VSIR_OP_ASIN, comps, &a);
            break;
        case GLSLstd450Acos:
            r = spvs_scalarize(p, VSIR_OP_ACOS, comps, &a);
            break;
        case GLSLstd450Atan:
            r = spvs_scalarize(p, VSIR_OP_ATAN, comps, &a);
            break;
        case GLSLstd450Sinh:
            r = spvs_scalarize(p, VSIR_OP_HSIN, comps, &a);
            break;
        case GLSLstd450Cosh:
            r = spvs_scalarize(p, VSIR_OP_HCOS, comps, &a);
            break;
        case GLSLstd450Tanh:
            r = spvs_scalarize(p, VSIR_OP_HTAN, comps, &a);
            break;
        case GLSLstd450Asinh:
            /* log(x + sqrt(x * x + 1)) */
            t = spvs_op3(p, VSIR_OP_MAD, dt, comps, a, a, spvs_fconst(1.0f, comps));
            t = spvs_fop2(p, VSIR_OP_ADD, comps, a, spvs_fop1(p, VSIR_OP_SQRT, comps, t));
            r = spvs_fop2(p, VSIR_OP_MUL, comps, spvs_fop1(p, VSIR_OP_LOG, comps, t),
                    spvs_fconst(0.693147181f, comps));
            break;
        case GLSLstd450Acosh:
            t = spvs_op3(p, VSIR_OP_MAD, dt, comps, a, a, spvs_fconst(-1.0f, comps));
            t = spvs_fop2(p, VSIR_OP_ADD, comps, a, spvs_fop1(p, VSIR_OP_SQRT, comps, t));
            r = spvs_fop2(p, VSIR_OP_MUL, comps, spvs_fop1(p, VSIR_OP_LOG, comps, t),
                    spvs_fconst(0.693147181f, comps));
            break;
        case GLSLstd450Atanh:
            /* log((1 + x) / (1 - x)) / 2 */
            t = spvs_fop2(p, VSIR_OP_ADD, comps, spvs_fconst(1.0f, comps), a);
            u = spvs_sub(p, comps, spvs_fconst(1.0f, comps), a);
            t = spvs_fop1(p, VSIR_OP_LOG, comps, spvs_fop2(p, VSIR_OP_DIV, comps, t, u));
            r = spvs_fop2(p, VSIR_OP_MUL, comps, t, spvs_fconst(0.346573590f, comps));
            break;
        case GLSLstd450Atan2:
            r = spvs_atan2(p, comps, a, b);
            break;
        case GLSLstd450Pow:
            t = spvs_fop2(p, VSIR_OP_MUL, comps, spvs_fop1(p, VSIR_OP_LOG, comps, a), b);
            r = spvs_fop1(p, VSIR_OP_EXP, comps, t);
            break;
        case GLSLstd450Exp:
            r = spvs_fop1(p, VSIR_OP_EXP, comps, spvs_fop2(p, VSIR_OP_MUL, comps, a,
                    spvs_fconst(1.44269504f, comps)));
            break;
        case GLSLstd450Log:
            r = spvs_fop2(p, VSIR_OP_MUL, comps, spvs_fop1(p, VSIR_OP_LOG, comps, a),
                    spvs_fconst(0.693147181f, comps));
            break;
        case GLSLstd450Exp2:
            r = spvs_fop1(p, VSIR_OP_EXP, comps, a);
            break;
        case GLSLstd450Log2:
            r = spvs_fop1(p, VSIR_OP_LOG, comps, a);
            break;
        case GLSLstd450Sqrt:
            r = spvs_fop1(p, VSIR_OP_SQRT, comps, a);
            break;
        case GLSLstd450InverseSqrt:
            r = spvs_fop1(p, VSIR_OP_RSQ, comps, a);
            break;

        case GLSLstd450Determinant:
            src_type = spvs_value_type(p, ins[5]);
            if (src_type->kind != ST_MATRIX || src_type->count != src_type->elem->count)
                spvs_invalid(p, "A determinant of a value that is not a square matrix.");
            spvs_matrix_scalars(spvs_leaves(p, ins[5]), src_type->count, m);
            r = spvs_determinant(p, m, src_type->count);
            break;

        case GLSLstd450MatrixInverse:
            src_type = spvs_value_type(p, ins[5]);
            if (src_type->kind != ST_MATRIX || src_type->count != src_type->elem->count)
                spvs_invalid(p, "An inverse of a value that is not a square matrix.");
            spvs_matrix_inverse(p, spvs_leaves(p, ins[5]), src_type->count, out);
            memcpy(spvs_set_value(p, id, type), out, src_type->count * sizeof(*out));
            return;

        case GLSLstd450Modf:
        case GLSLstd450ModfStruct:
            if (ext == GLSLstd450Modf)
            {
                t = spvs_fop1(p, VSIR_OP_ROUND_Z, comps, a);
                if (argc < 2)
                    spvs_invalid(p, "Modf has no pointer.");
                r = spvs_sub(p, comps, a, t);
                spvs_store(p, spvs_pointer(p, ins[6]), &t);
                break;
            }
            if (type->kind != ST_STRUCT || type->count != 2)
                spvs_invalid(p, "ModfStruct has a result that is not a structure of two members.");
            n = type->members[0]->comps;
            a = spvs_leaf(p, ins[5]);
            t = spvs_fop1(p, VSIR_OP_ROUND_Z, n, a);
            r = spvs_sub(p, n, a, t);
            leaves = spvs_set_value(p, id, type);
            leaves[0] = r;
            leaves[1] = t;
            return;

        case GLSLstd450FMin:
        case GLSLstd450NMin:
            r = spvs_fop2(p, VSIR_OP_MIN, comps, a, b);
            break;
        case GLSLstd450UMin:
            r = spvs_op2(p, VSIR_OP_UMIN, dt, comps, a, b);
            break;
        case GLSLstd450SMin:
            r = spvs_op2(p, VSIR_OP_IMIN, dt, comps, a, b);
            break;
        case GLSLstd450FMax:
        case GLSLstd450NMax:
            r = spvs_fop2(p, VSIR_OP_MAX, comps, a, b);
            break;
        case GLSLstd450UMax:
            r = spvs_op2(p, VSIR_OP_UMAX, dt, comps, a, b);
            break;
        case GLSLstd450SMax:
            r = spvs_op2(p, VSIR_OP_IMAX, dt, comps, a, b);
            break;
        case GLSLstd450FClamp:
        case GLSLstd450NClamp:
            r = spvs_fop2(p, VSIR_OP_MIN, comps, spvs_fop2(p, VSIR_OP_MAX, comps, a, b), c);
            break;
        case GLSLstd450UClamp:
            r = spvs_op2(p, VSIR_OP_UMIN, dt, comps, spvs_op2(p, VSIR_OP_UMAX, dt, comps, a, b), c);
            break;
        case GLSLstd450SClamp:
            r = spvs_op2(p, VSIR_OP_IMIN, dt, comps, spvs_op2(p, VSIR_OP_IMAX, dt, comps, a, b), c);
            break;
        case GLSLstd450FMix:
            /* x + a * (y - x) */
            r = spvs_op3(p, VSIR_OP_MAD, dt, comps, c, spvs_sub(p, comps, b, a), a);
            break;
        case GLSLstd450Step:
            t = spvs_op2(p, VSIR_OP_LTO, VSIR_DATA_BOOL, comps, b, a);
            r = spvs_op3(p, VSIR_OP_MOVC, dt, comps, t, spvs_fconst(0.0f, comps), spvs_fconst(1.0f, comps));
            break;
        case GLSLstd450SmoothStep:
            t = spvs_fop2(p, VSIR_OP_DIV, comps, spvs_sub(p, comps, c, a), spvs_sub(p, comps, b, a));
            t = spvs_fop2(p, VSIR_OP_MAX, comps, t, spvs_fconst(0.0f, comps));
            t = spvs_fop2(p, VSIR_OP_MIN, comps, t, spvs_fconst(1.0f, comps));
            u = spvs_op3(p, VSIR_OP_MAD, dt, comps, t, spvs_fconst(-2.0f, comps), spvs_fconst(3.0f, comps));
            r = spvs_fop2(p, VSIR_OP_MUL, comps, spvs_fop2(p, VSIR_OP_MUL, comps, t, t), u);
            break;
        case GLSLstd450Fma:
            r = spvs_op3(p, VSIR_OP_MAD, dt, comps, a, b, c);
            break;

        case GLSLstd450Frexp:
        case GLSLstd450FrexpStruct:
            if (ext == GLSLstd450Frexp)
            {
                if (argc < 2)
                    spvs_invalid(p, "Frexp has no pointer.");
                spvs_frexp(p, comps, a, &r, &t);
                t = spvs_typed(t, spvs_pointer(p, ins[6])->type->data_type);
                spvs_store(p, spvs_pointer(p, ins[6]), &t);
                break;
            }
            if (type->kind != ST_STRUCT || type->count != 2)
                spvs_invalid(p, "FrexpStruct has a result that is not a structure of two members.");
            a = spvs_leaf(p, ins[5]);
            leaves = spvs_set_value(p, id, type);
            spvs_frexp(p, type->members[0]->comps, a, &r, &t);
            leaves[0] = r;
            leaves[1] = spvs_typed(t, type->members[1]->data_type);
            return;

        case GLSLstd450Ldexp:
            /* x * 2^exp */
            b = spvs_operand(p, ins[6], comps);
            t = spvs_fop1(p, VSIR_OP_EXP, comps, spvs_fop1(p, VSIR_OP_ITOF, comps, spvs_typed(b, VSIR_DATA_I32)));
            r = spvs_fop2(p, VSIR_OP_MUL, comps, a, t);
            break;

        case GLSLstd450PackSnorm4x8:
            r = spvs_pack_norm(p, spvs_leaf(p, ins[5]), 4, 8, true);
            break;
        case GLSLstd450PackUnorm4x8:
            r = spvs_pack_norm(p, spvs_leaf(p, ins[5]), 4, 8, false);
            break;
        case GLSLstd450PackSnorm2x16:
            r = spvs_pack_norm(p, spvs_leaf(p, ins[5]), 2, 16, true);
            break;
        case GLSLstd450PackUnorm2x16:
            r = spvs_pack_norm(p, spvs_leaf(p, ins[5]), 2, 16, false);
            break;
        case GLSLstd450PackHalf2x16:
            a = spvs_leaf(p, ins[5]);
            t = spvs_op1(p, VSIR_OP_F32TOF16, VSIR_DATA_U32, 2, a);
            u = spvs_op2(p, VSIR_OP_ISHL, VSIR_DATA_U32, 1, spvs_comp(&t, 1), spvs_u32(16));
            r = spvs_op2(p, VSIR_OP_OR, VSIR_DATA_U32, 1, spvs_comp(&t, 0), u);
            break;
        case GLSLstd450UnpackSnorm4x8:
            r = spvs_unpack_norm(p, spvs_leaf(p, ins[5]), 4, 8, true);
            break;
        case GLSLstd450UnpackUnorm4x8:
            r = spvs_unpack_norm(p, spvs_leaf(p, ins[5]), 4, 8, false);
            break;
        case GLSLstd450UnpackSnorm2x16:
            r = spvs_unpack_norm(p, spvs_leaf(p, ins[5]), 2, 16, true);
            break;
        case GLSLstd450UnpackUnorm2x16:
            r = spvs_unpack_norm(p, spvs_leaf(p, ins[5]), 2, 16, false);
            break;
        case GLSLstd450UnpackHalf2x16:
        {
            static const uint32_t offsets[VKD3D_VEC4_SIZE] = {0, 16, 16, 16};

            a = spvs_leaf(p, ins[5]);
            t = spvs_op3(p, VSIR_OP_UBFE, VSIR_DATA_U32, 2, spvs_iconst(VSIR_DATA_U32, 16, 2),
                    spvs_const_vec(VSIR_DATA_U32, 2, offsets), spvs_splat(&a, 2));
            r = spvs_op1(p, VSIR_OP_F16TOF32, VSIR_DATA_F32, 2, t);
            break;
        }
        case GLSLstd450PackDouble2x32:
        case GLSLstd450UnpackDouble2x32:
            spvs_unsupported(p, "double precision arithmetic");

        case GLSLstd450Length:
            src_type = spvs_value_type(p, ins[5]);
            a = spvs_leaf(p, ins[5]);
            if (src_type->comps == 1)
                r = spvs_fop1(p, VSIR_OP_ABS, 1, a);
            else
                r = spvs_fop1(p, VSIR_OP_SQRT, 1, spvs_dot(p, a, a, src_type->comps));
            break;
        case GLSLstd450Distance:
            src_type = spvs_value_type(p, ins[5]);
            t = spvs_sub(p, src_type->comps, spvs_leaf(p, ins[5]), spvs_leaf(p, ins[6]));
            if (src_type->comps == 1)
                r = spvs_fop1(p, VSIR_OP_ABS, 1, t);
            else
                r = spvs_fop1(p, VSIR_OP_SQRT, 1, spvs_dot(p, t, t, src_type->comps));
            break;
        case GLSLstd450Cross:
        {
            static const unsigned int yzx[VKD3D_VEC4_SIZE] = {1, 2, 0, 0}, zxy[VKD3D_VEC4_SIZE] = {2, 0, 1, 1};

            t = spvs_fop2(p, VSIR_OP_MUL, 3, spvs_select(&a, 3, zxy), spvs_select(&b, 3, yzx));
            r = spvs_op3(p, VSIR_OP_MAD, dt, 3, spvs_select(&a, 3, yzx), spvs_select(&b, 3, zxy), spvs_neg(t));
            break;
        }
        case GLSLstd450Normalize:
            if (comps == 1)
            {
                t = spvs_op2(p, VSIR_OP_LTO, VSIR_DATA_BOOL, 1, a, spvs_f32(0.0f));
                r = spvs_op3(p, VSIR_OP_MOVC, dt, 1, t, spvs_f32(-1.0f), spvs_f32(1.0f));
                break;
            }
            t = spvs_fop1(p, VSIR_OP_RSQ, 1, spvs_dot(p, a, a, comps));
            r = spvs_fop2(p, VSIR_OP_MUL, comps, a, spvs_splat(&t, comps));
            break;
        case GLSLstd450FaceForward:
            /* dot(Nref, I) < 0 ? N : -N */
            t = spvs_op2(p, VSIR_OP_LTO, VSIR_DATA_BOOL, 1, spvs_dot(p, c, b, comps), spvs_f32(0.0f));
            a = spvs_plain(p, a, comps);
            r = spvs_op3(p, VSIR_OP_MOVC, dt, comps, spvs_splat(&t, comps), a,
                    spvs_fop1(p, VSIR_OP_MOV, comps, spvs_neg(a)));
            break;
        case GLSLstd450Reflect:
            /* I - 2 * dot(N, I) * N */
            t = spvs_fop2(p, VSIR_OP_MUL, 1, spvs_dot(p, b, a, comps), spvs_f32(-2.0f));
            r = spvs_op3(p, VSIR_OP_MAD, dt, comps, spvs_splat(&t, comps), b, a);
            break;
        case GLSLstd450Refract:
        {
            struct vsir_src_operand eta = spvs_leaf(p, ins[7]), d, k, s;

            /* k = 1 - eta^2 * (1 - dot(N, I)^2); k < 0 ? 0 : eta * I - (eta * dot(N, I) + sqrt(k)) * N */
            d = spvs_dot(p, b, a, comps);
            k = spvs_op3(p, VSIR_OP_MAD, dt, 1, spvs_neg(spvs_plain(p, d, 1)), d, spvs_f32(1.0f));
            k = spvs_fop2(p, VSIR_OP_MUL, 1, k, spvs_fop2(p, VSIR_OP_MUL, 1, eta, eta));
            k = spvs_sub(p, 1, spvs_f32(1.0f), k);
            s = spvs_op3(p, VSIR_OP_MAD, dt, 1, eta, d, spvs_fop1(p, VSIR_OP_SQRT, 1, k));
            t = spvs_fop2(p, VSIR_OP_MUL, comps, a, spvs_splat(&eta, comps));
            s = spvs_plain(p, s, 1);
            t = spvs_op3(p, VSIR_OP_MAD, dt, comps, spvs_neg(spvs_splat(&s, comps)), b, t);
            u = spvs_op2(p, VSIR_OP_LTO, VSIR_DATA_BOOL, 1, k, spvs_f32(0.0f));
            r = spvs_op3(p, VSIR_OP_MOVC, dt, comps, spvs_splat(&u, comps), spvs_fconst(0.0f, comps), t);
            break;
        }

        case GLSLstd450FindILsb:
            r = spvs_op1(p, VSIR_OP_FIRSTBIT_LO, dt, comps, a);
            break;
        case GLSLstd450FindSMsb:
        case GLSLstd450FindUMsb:
            /* Shader model 5 counts from the highest bit. */
            t = spvs_op1(p, ext == GLSLstd450FindSMsb ? VSIR_OP_FIRSTBIT_SHI : VSIR_OP_FIRSTBIT_HI,
                    VSIR_DATA_U32, comps, a);
            u = spvs_op2(p, VSIR_OP_IADD, VSIR_DATA_U32, comps, spvs_iconst(VSIR_DATA_U32, 31, comps),
                    spvs_op1(p, VSIR_OP_INEG, VSIR_DATA_U32, comps, t));
            r = spvs_op3(p, VSIR_OP_MOVC, dt, comps, spvs_op2(p, VSIR_OP_IEQ, VSIR_DATA_BOOL, comps, t,
                    spvs_iconst(VSIR_DATA_U32, ~0u, comps)), spvs_iconst(dt, ~0u, comps), spvs_typed(u, dt));
            break;

        case GLSLstd450InterpolateAtCentroid:
            r = spvs_eval(p, VSIR_OP_EVAL_CENTROID, ins[5], NULL, comps);
            break;
        case GLSLstd450InterpolateAtSample:
            if (argc < 2)
                spvs_invalid(p, "InterpolateAtSample has no sample.");
            t = spvs_typed(spvs_leaf(p, ins[6]), VSIR_DATA_I32);
            r = spvs_eval(p, VSIR_OP_EVAL_SAMPLE_INDEX, ins[5], &t, comps);
            break;
        case GLSLstd450InterpolateAtOffset:
            if (argc < 2)
                spvs_invalid(p, "InterpolateAtOffset has no offset.");
            /* In sixteenths of a pixel. */
            t = spvs_fop2(p, VSIR_OP_MUL, 2, spvs_leaf(p, ins[6]), spvs_fconst(16.0f, 2));
            t = spvs_op1(p, VSIR_OP_FTOI, VSIR_DATA_I32, 2, t);
            r = spvs_eval(p, VSIR_OP_EVAL_SNAPPED, ins[5], &t, comps);
            break;

        default:
            spvs_todo(p, "GLSL.std.450 instruction %u is not implemented.", ext);
    }

    spvs_set_leaf(p, id, type, r);
}

/* The module as a whole. */

static SpvExecutionModel spvs_stage_model(enum vkd3d_shader_visibility stage)
{
    switch (stage)
    {
        case VKD3D_SHADER_VISIBILITY_VERTEX: return SpvExecutionModelVertex;
        case VKD3D_SHADER_VISIBILITY_HULL: return SpvExecutionModelTessellationControl;
        case VKD3D_SHADER_VISIBILITY_DOMAIN: return SpvExecutionModelTessellationEvaluation;
        case VKD3D_SHADER_VISIBILITY_GEOMETRY: return SpvExecutionModelGeometry;
        case VKD3D_SHADER_VISIBILITY_PIXEL: return SpvExecutionModelFragment;
        case VKD3D_SHADER_VISIBILITY_COMPUTE: return SpvExecutionModelGLCompute;
        default: return SpvExecutionModelMax;
    }
}

static void spvs_select_entry_point(struct spvs_parser *p)
{
    const struct vkd3d_shader_spirv_source_info *info = p->info;
    size_t i;

    for (i = 0; i < p->entry_point_count; ++i)
    {
        const struct spvs_entry_point *entry = &p->entry_points[i];

        if (info && info->entry_point && strcmp(info->entry_point, entry->name))
            continue;
        if (info && info->stage != VKD3D_SHADER_VISIBILITY_ALL && spvs_stage_model(info->stage) != entry->model)
            continue;
        p->entry = entry;
        break;
    }
    if (!p->entry)
        spvs_invalid(p, "The module has no entry point \"%s\" of the stage asked for.",
                info && info->entry_point ? info->entry_point : "");
    if (spvs_id(p, p->entry->function)->kind != ID_FUNCTION)
        spvs_invalid(p, "The entry point is not a function.");

    switch (p->entry->model)
    {
        case SpvExecutionModelVertex:
            p->type = VKD3D_SHADER_TYPE_VERTEX;
            break;
        case SpvExecutionModelGeometry:
            p->type = VKD3D_SHADER_TYPE_GEOMETRY;
            break;
        case SpvExecutionModelFragment:
            p->type = VKD3D_SHADER_TYPE_PIXEL;
            break;
        case SpvExecutionModelGLCompute:
            p->type = VKD3D_SHADER_TYPE_COMPUTE;
            break;
        case SpvExecutionModelTessellationControl:
            p->type = VKD3D_SHADER_TYPE_HULL;
            break;
        case SpvExecutionModelTessellationEvaluation:
            p->type = VKD3D_SHADER_TYPE_DOMAIN;
            break;
        default:
            spvs_unsupported(p, "a shader of this execution model");
    }
}

static void spvs_dcl_count(struct spvs_parser *p, enum vkd3d_shader_opcode opcode, unsigned int count)
{
    spvs_dcl(p, opcode)->declaration.count = count;
}

static void spvs_dcl_primitive(struct spvs_parser *p, enum vkd3d_shader_opcode opcode,
        enum vkd3d_primitive_type type)
{
    struct vkd3d_shader_instruction *ins = spvs_dcl(p, opcode);

    ins->declaration.primitive_type.type = type;
    ins->declaration.primitive_type.patch_vertex_count = 0;
}

static void spvs_execution_modes(struct spvs_parser *p)
{
    struct vsir_program *program = p->program;
    unsigned int size[3] = {1, 1, 1}, j, instances = 0;
    bool has_size = false, clockwise = false, has_order = false, point_mode = false;
    struct vkd3d_shader_instruction *ins;
    uint32_t id;
    size_t i;

    for (i = 0; i < p->exec_mode_count; ++i)
    {
        const uint32_t *mode = p->exec_modes[i];
        unsigned int wc = mode[0] >> 16;

        if (mode[1] != p->entry->function)
            continue;
        switch (mode[2])
        {
            case SpvExecutionModeLocalSize:
                for (j = 0; j < 3 && 3 + j < wc; ++j)
                    size[j] = mode[3 + j];
                has_size = true;
                break;
            case SpvExecutionModeLocalSizeId:
                for (j = 0; j < 3 && 3 + j < wc; ++j)
                    size[j] = spvs_constant_u32(p, mode[3 + j]);
                has_size = true;
                break;
            case SpvExecutionModeEarlyFragmentTests:
                program->global_flags |= VKD3DSGF_FORCE_EARLY_DEPTH_STENCIL;
                break;
            case SpvExecutionModeDepthGreater:
            case SpvExecutionModeDepthLess:
                p->depth_mode = mode[2];
                break;
            case SpvExecutionModeOriginLowerLeft:
                spvs_invalid(p, "A fragment shader for Vulkan has its origin in the upper left.");
            case SpvExecutionModeInvocations:
                instances = wc > 3 ? mode[3] : 1;
                break;
            case SpvExecutionModeInputPoints:
                program->input_primitive = VKD3D_PT_POINTLIST;
                program->input_control_point_count = 1;
                break;
            case SpvExecutionModeInputLines:
                program->input_primitive = VKD3D_PT_LINELIST;
                program->input_control_point_count = 2;
                break;
            case SpvExecutionModeInputLinesAdjacency:
                program->input_primitive = VKD3D_PT_LINELIST_ADJ;
                program->input_control_point_count = 4;
                break;
            case SpvExecutionModeTriangles:
                if (p->type != VKD3D_SHADER_TYPE_GEOMETRY)
                {
                    program->tess_domain = VKD3D_TESSELLATOR_DOMAIN_TRIANGLE;
                    break;
                }
                program->input_primitive = VKD3D_PT_TRIANGLELIST;
                program->input_control_point_count = 3;
                break;
            case SpvExecutionModeQuads:
                program->tess_domain = VKD3D_TESSELLATOR_DOMAIN_QUAD;
                break;
            case SpvExecutionModeIsolines:
                program->tess_domain = VKD3D_TESSELLATOR_DOMAIN_LINE;
                break;
            case SpvExecutionModeSpacingEqual:
                program->tess_partitioning = VKD3D_SHADER_TESSELLATOR_PARTITIONING_INTEGER;
                break;
            case SpvExecutionModeSpacingFractionalEven:
                program->tess_partitioning = VKD3D_SHADER_TESSELLATOR_PARTITIONING_FRACTIONAL_EVEN;
                break;
            case SpvExecutionModeSpacingFractionalOdd:
                program->tess_partitioning = VKD3D_SHADER_TESSELLATOR_PARTITIONING_FRACTIONAL_ODD;
                break;
            case SpvExecutionModeVertexOrderCw:
                clockwise = true;
                has_order = true;
                break;
            case SpvExecutionModeVertexOrderCcw:
                has_order = true;
                break;
            case SpvExecutionModePointMode:
                point_mode = true;
                break;
            case SpvExecutionModeInputTrianglesAdjacency:
                program->input_primitive = VKD3D_PT_TRIANGLELIST_ADJ;
                program->input_control_point_count = 6;
                break;
            case SpvExecutionModeOutputPoints:
                program->output_topology = VKD3D_PT_POINTLIST;
                break;
            case SpvExecutionModeOutputLineStrip:
                program->output_topology = VKD3D_PT_LINESTRIP;
                break;
            case SpvExecutionModeOutputTriangleStrip:
                program->output_topology = VKD3D_PT_TRIANGLESTRIP;
                break;
            case SpvExecutionModeOutputVertices:
                if (p->type == VKD3D_SHADER_TYPE_HULL)
                    program->output_control_point_count = wc > 3 ? mode[3] : 0;
                else
                    program->vertices_out_count = wc > 3 ? mode[3] : 0;
                break;
            case SpvExecutionModePostDepthCoverage:
                spvs_unsupported(p, "post depth coverage");
            case SpvExecutionModeXfb:
                spvs_todo(p, "Transform feedback is not implemented.");
            default:
                break;
        }
    }

    /* A constant decorated as the WorkgroupSize built-in goes before the execution mode. */
    for (id = 1; id < p->bound; ++id)
    {
        if (p->ids[id].kind == ID_CONSTANT && (p->ids[id].deco.flags & DECO_BUILTIN)
                && p->ids[id].deco.builtin == SpvBuiltInWorkgroupSize
                && p->ids[id].u.constant->type->scalar_count == 3)
        {
            for (j = 0; j < 3; ++j)
                size[j] = p->ids[id].u.constant->words[j];
            has_size = true;
        }
    }

    if (p->type == VKD3D_SHADER_TYPE_COMPUTE)
    {
        if (!has_size || !size[0] || !size[1] || !size[2])
            spvs_invalid(p, "A compute shader has no workgroup size.");
        ins = spvs_dcl(p, VSIR_OP_DCL_THREAD_GROUP);
        ins->declaration.thread_group_size.x = size[0];
        ins->declaration.thread_group_size.y = size[1];
        ins->declaration.thread_group_size.z = size[2];
        program->thread_group_size = ins->declaration.thread_group_size;
    }
    if (p->type == VKD3D_SHADER_TYPE_HULL || p->type == VKD3D_SHADER_TYPE_DOMAIN)
    {
        /* What the tessellation evaluation shader declares, a hull shader declares itself. */
        if (p->info && p->info->tessellator_domain)
            program->tess_domain = p->info->tessellator_domain;
        if (point_mode)
            program->tess_output_primitive = VKD3D_SHADER_TESSELLATOR_OUTPUT_POINT;
        else if (program->tess_domain == VKD3D_TESSELLATOR_DOMAIN_LINE)
            program->tess_output_primitive = VKD3D_SHADER_TESSELLATOR_OUTPUT_LINE;
        else if (has_order)
            program->tess_output_primitive = clockwise ? VKD3D_SHADER_TESSELLATOR_OUTPUT_TRIANGLE_CW
                    : VKD3D_SHADER_TESSELLATOR_OUTPUT_TRIANGLE_CCW;
        if (p->info && p->info->tessellator_partitioning)
            program->tess_partitioning = p->info->tessellator_partitioning;
        if (p->info && p->info->tessellator_output_primitive)
            program->tess_output_primitive = p->info->tessellator_output_primitive;
        if (program->tess_domain < VKD3D_TESSELLATOR_DOMAIN_LINE
                || program->tess_domain > VKD3D_TESSELLATOR_DOMAIN_QUAD)
            spvs_invalid(p, "A tessellation shader has no domain: its module declares none and the caller "
                    "gave none.");
        if (p->info)
            program->input_control_point_count = p->info->patch_control_points;
        if (p->type == VKD3D_SHADER_TYPE_HULL)
        {
            if (!program->output_control_point_count || program->output_control_point_count > 32)
                spvs_invalid(p, "A tessellation control shader has an invalid number of output vertices.");
            if (!program->tess_partitioning || !program->tess_output_primitive)
                spvs_invalid(p, "A tessellation control shader has no spacing or vertex order: its module "
                        "declares none and the caller gave none.");
            spvs_dcl_count(p, VSIR_OP_DCL_OUTPUT_CONTROL_POINT_COUNT, program->output_control_point_count);
        }
        spvs_dcl(p, VSIR_OP_DCL_TESSELLATOR_DOMAIN)->declaration.tessellator_domain = program->tess_domain;
        if (p->type == VKD3D_SHADER_TYPE_HULL)
        {
            spvs_dcl(p, VSIR_OP_DCL_TESSELLATOR_PARTITIONING)->declaration.tessellator_partitioning
                    = program->tess_partitioning;
            spvs_dcl(p, VSIR_OP_DCL_TESSELLATOR_OUTPUT_PRIMITIVE)->declaration.tessellator_output_primitive
                    = program->tess_output_primitive;
            spvs_dcl(p, VSIR_OP_DCL_HS_MAX_TESSFACTOR)->declaration.max_tessellation_factor = 64.0f;
        }
    }
    if (p->type == VKD3D_SHADER_TYPE_GEOMETRY)
    {
        if (!program->input_control_point_count || !program->vertices_out_count)
            spvs_invalid(p, "A geometry shader lacks an execution mode.");
        spvs_dcl_primitive(p, VSIR_OP_DCL_INPUT_PRIMITIVE, program->input_primitive);
        spvs_dcl_primitive(p, VSIR_OP_DCL_OUTPUT_TOPOLOGY, program->output_topology);
        spvs_dcl_count(p, VSIR_OP_DCL_VERTICES_OUT, program->vertices_out_count);
        if (instances > 1)
            spvs_dcl_count(p, VSIR_OP_DCL_GS_INSTANCES, instances);
    }
}

/* Blocks that no path from the first one reaches leave the program, and the phis forget them. */
static void spvs_remove_unreachable_blocks(struct spvs_parser *p)
{
    struct spvs_phi *phi;
    bool progress;
    size_t i, j, k;

    if (!p->order_count)
        return;
    for (i = 0; i < p->segment_count; ++i)
        p->blocks[p->order[p->segments[i].order_start]].reachable = true;
    do
    {
        progress = false;
        for (i = 0; i < p->block_count; ++i)
        {
            struct spvs_block *b = &p->blocks[i];

            if (b->reachable)
                continue;
            for (j = 0; j < b->pred_count && !b->reachable; ++j)
                b->reachable = p->blocks[b->preds[j]].reachable;
            progress |= b->reachable;
        }
    } while (progress);

    for (i = 0; i < p->block_count; ++i)
    {
        struct spvs_block *b = &p->blocks[i];

        if (!b->reachable)
            continue;
        for (j = 0, k = 0; j < b->pred_count; ++j)
        {
            if (!p->blocks[b->preds[j]].reachable)
                continue;
            for (phi = b->phis; phi; phi = phi->next)
                if (phi->complete && j < phi->arg_count)
                    phi->args[k] = phi->args[j];
            b->preds[k++] = b->preds[j];
        }
        for (phi = b->phis; phi; phi = phi->next)
            if (phi->complete)
                phi->arg_count = min(phi->arg_count, k);
        b->pred_count = k;
    }
    for (phi = p->all_phis; phi; phi = phi->next_all)
    {
        if (!p->blocks[phi->block].reachable)
            phi->removed = true;
    }
}

/* The arguments of a phi are SSA values of its shape or constants: any other leaf is moved to an SSA
 * value at the end of the block it comes from. */
static void spvs_legalise_phi_arguments(struct spvs_parser *p)
{
    struct vkd3d_shader_instruction *ins, terminator;
    struct vsir_src_operand *arg, value;
    struct spvs_phi *phi;
    struct spvs_block *b;
    unsigned int i, id;

    for (phi = p->all_phis; phi; phi = phi->next_all)
    {
        if (phi->removed || !phi->complete || !p->blocks[phi->block].reachable)
            continue;
        for (i = 0; i < phi->arg_count; ++i)
        {
            arg = &phi->args[i];
            if (arg->reg.type == VSIR_REGISTER_UNDEF)
            {
                uint32_t zero[VKD3D_VEC4_SIZE] = {0};

                *arg = spvs_const_vec(phi->data_type, phi->comps, zero);
                continue;
            }
            if (arg->reg.type == VSIR_REGISTER_IMMCONST)
            {
                arg->reg.data_type = phi->data_type;
                continue;
            }
            if (arg->reg.type == VSIR_REGISTER_SSA && arg->modifiers == VKD3DSPSM_NONE
                    && arg->reg.dimension == (phi->comps > 1 ? VSIR_DIMENSION_VEC4 : VSIR_DIMENSION_SCALAR)
                    && (phi->comps == 1 || arg->swizzle == spvs_swizzle(phi->comps)))
                continue;

            b = &p->blocks[p->blocks[phi->block].preds[i]];
            if (!b->terminated || !b->count)
                spvs_invalid(p, "A block that comes before a phi has no end.");
            value = *arg;
            terminator = b->ins[b->count - 1];
            --b->count;
            b->terminated = false;
            p->cur = p->blocks[phi->block].preds[i];
            ins = spvs_ins(p, VSIR_OP_MOV, 1, 1);
            id = p->program->ssa_count++;
            spvs_ssa_dst(&ins->dst[0], id, phi->data_type, phi->comps);
            ins->src[0] = value;
            b = &p->blocks[p->cur];
            spvs_reserve(p, (void **)&b->ins, &b->capacity, b->count + 1, sizeof(*b->ins));
            b->ins[b->count++] = terminator;
            b->terminated = true;
            phi->args[i] = spvs_ssa(id, phi->data_type, phi->comps);
        }
    }
}

static void spvs_write_program(struct spvs_parser *p)
{
    struct vsir_program *program = p->program;
    struct vkd3d_shader_instruction *ins;
    unsigned int *labels, label_count = 0, max_label_count = 0, segment;
    struct spvs_phi *phi;
    size_t i, j, k;

    for (i = 0; i < p->dcl_count; ++i)
    {
        if (!(ins = vsir_program_append(program)))
            spvs_oom(p);
        *ins = p->dcls[i];
    }

    for (i = 0; i < p->block_count; ++i)
    {
        if (!p->blocks[i].started && p->blocks[i].reachable)
            spvs_invalid(p, "A branch goes to a label that no block has.");
    }

    /* The labels of a phase are the numbers from 1 on of its blocks that stay. */
    labels = spvs_alloc(p, max(p->block_count, 1) * sizeof(*labels));
    for (segment = 0; segment < p->segment_count; ++segment)
    {
        label_count = 0;
        for (i = p->segments[segment].order_start; i < p->segments[segment].order_end; ++i)
        {
            if (p->blocks[p->order[i]].reachable)
                labels[p->order[i]] = ++label_count;
        }
        max_label_count = max(max_label_count, label_count);
    }

    for (i = 0, segment = 0; i < p->order_count; ++i)
    {
        unsigned int index = p->order[i];
        struct spvs_block *b = &p->blocks[index];

        while (segment < p->segment_count && i == p->segments[segment].order_start)
        {
            if (p->segments[segment].phase != VSIR_OP_INVALID)
            {
                if (!(ins = vsir_program_append(program)))
                    spvs_oom(p);
                vsir_instruction_init(ins, &p->p.location, p->segments[segment].phase);
            }
            ++segment;
        }
        if (!b->reachable)
            continue;
        if (!(ins = vsir_program_append(program)))
            spvs_oom(p);
        if (!vsir_instruction_init_with_params(program, ins, &p->p.location, VSIR_OP_LABEL, 0, 1))
            spvs_oom(p);
        vsir_src_operand_init_label(&ins->src[0], labels[index]);

        for (phi = b->phis; phi; phi = phi->next)
        {
            if (phi->removed)
                continue;
            if (!phi->complete)
                spvs_invalid(p, "A phi has no arguments.");
            if (!(ins = vsir_program_append(program)))
                spvs_oom(p);
            if (!vsir_instruction_init_with_params(program, ins, &p->p.location, VSIR_OP_PHI, 1,
                    2 * phi->arg_count))
                spvs_oom(p);
            spvs_ssa_dst(&ins->dst[0], phi->ssa_id, phi->data_type, phi->comps);
            for (j = 0; j < phi->arg_count; ++j)
            {
                ins->src[2 * j] = phi->args[j];
                vsir_src_operand_init_label(&ins->src[2 * j + 1], labels[b->preds[j]]);
            }
        }

        for (j = 0; j < b->count; ++j)
        {
            if (!(ins = vsir_program_append(program)))
                spvs_oom(p);
            *ins = b->ins[j];
            for (k = 0; k < ins->src_count; ++k)
            {
                if (ins->src[k].reg.type == VSIR_REGISTER_LABEL && ins->src[k].reg.idx[0].offset)
                    ins->src[k].reg.idx[0].offset = labels[ins->src[k].reg.idx[0].offset - 1];
            }
        }
        if (!b->terminated)
        {
            if (!(ins = vsir_program_append(program)))
                spvs_oom(p);
            vsir_instruction_init(ins, &p->p.location, VSIR_OP_RET);
        }
    }
    program->block_count = max_label_count;
}

/* An input whose arrays the module indexes with values, where shader model 5 has no register to index:
 * its leaves are copied to an indexable temporary when the program starts, and the module reads that. */
static void spvs_copy_input(struct spvs_parser *p, struct spvs_variable *var)
{
    unsigned int vertex, leaf, vertices = var->per_vertex ? var->io_array : 1;
    unsigned int leaves = var->type->leaf_count / vertices;
    struct vkd3d_shader_instruction *ins;
    struct vsir_src_operand value;
    struct spvs_pointer ptr;

    spvs_declare_idxtemp(p, var);
    /* A tessellation shader's arrays may be longer than the patch (gl_MaxPatchVertices). */
    if (var->per_vertex && (p->type == VKD3D_SHADER_TYPE_HULL || p->type == VKD3D_SHADER_TYPE_DOMAIN))
        vertices = min(vertices, p->program->input_control_point_count);
    for (vertex = 0; vertex < vertices; ++vertex)
    {
        for (leaf = 0; leaf < leaves; ++leaf)
        {
            const struct spvs_io_leaf *io = &var->io[leaf];

            if (io->unused || (io->kind == IO_IGNORED && io->builtin != SpvBuiltInPointSize))
                continue;
            memset(&ptr, 0, sizeof(ptr));
            ptr.var = var;
            ptr.comp = -1;
            ptr.comp_stride = 4;
            ptr.leaf = leaf;
            ptr.has_vertex = var->per_vertex;
            ptr.vertex = vertex;
            value = spvs_input_leaf(p, &ptr, io->reg_data_type, io->comps);
            ins = spvs_ins(p, VSIR_OP_MOV, 1, 1);
            vsir_dst_operand_init(&ins->dst[0], VSIR_REGISTER_IDXTEMP, io->reg_data_type, 2);
            ins->dst[0].reg.idx[0].offset = var->idxtemp;
            ins->dst[0].reg.idx[1].offset = vertex * leaves + leaf;
            ins->dst[0].reg.dimension = VSIR_DIMENSION_VEC4;
            ins->dst[0].write_mask = (1u << io->comps) - 1;
            ins->src[0] = value;
        }
    }
    var->kind = VAR_MEMORY;
    var->per_vertex = false;
}

/* The values the module's own variables have when an invocation starts. */
static void spvs_initialise_variables(struct spvs_parser *p, bool reset)
{
    unsigned int j;
    size_t i;

    for (i = 0; i < p->var_count; ++i)
    {
        struct spvs_variable *var = p->vars[i];

        if (!var->used || (var->kind != VAR_SSA && var->kind != VAR_MEMORY))
            continue;
        /* An invocation of the fork phase knows nothing of the one before it, but the patch constants
         * are those of all of them. */
        if (reset && var->kind == VAR_SSA && !(var->is_output && !var->per_vertex))
        {
            const struct spvs_type *type = spvs_var_value_type(var);

            for (j = 0; j < type->leaf_count; ++j)
            {
                struct vsir_src_operand undef = spvs_undef(p->slots[var->slot_base + j].data_type,
                        p->slots[var->slot_base + j].comps);

                spvs_write_slot(p, var->slot_base + j, p->cur, &undef);
            }
        }
        if (var->initializer && !(reset && var->is_output && !var->per_vertex) && !var->per_vertex)
            spvs_store(p, spvs_pointer(p, var->id), spvs_leaves(p, var->initializer));
    }
}

/* Keeps what the invocation that ran last left in the outputs of its control point. */
static void spvs_keep_control_point(struct spvs_parser *p, unsigned int control_point)
{
    unsigned int count = p->program->output_control_point_count, leaves, i, j;

    for (i = 0; i < p->var_count; ++i)
    {
        struct spvs_variable *var = p->vars[i];

        if (!var->is_output || !var->per_vertex || var->kind != VAR_SSA)
            continue;
        leaves = var->type->elem->leaf_count;
        if (!var->hs_values)
            var->hs_values = spvs_alloc(p, count * max(leaves, 1) * sizeof(*var->hs_values));
        for (j = 0; j < leaves; ++j)
            var->hs_values[control_point * leaves + j] = spvs_read_slot(p, var->slot_base + j, p->cur);
    }
}

static void spvs_run(struct spvs_parser *p)
{
    const struct vkd3d_shader_compile_info *compile_info = p->compile_info;
    const uint32_t *source = compile_info->source.code;
    struct vkd3d_shader_version version;
    struct spvs_function *entry;
    size_t i, count = compile_info->source.size / sizeof(uint32_t);
    bool swap;

    if (compile_info->source.size % sizeof(uint32_t) || count < 5)
        spvs_invalid(p, "The module has an invalid size.");
    p->words = spvs_alloc(p, count * sizeof(*p->words));
    memcpy(p->words, source, count * sizeof(*p->words));
    p->word_count = count;
    swap = p->words[0] == 0x03022307;
    for (i = 0; swap && i < count; ++i)
        p->words[i] = (p->words[i] >> 24) | ((p->words[i] >> 8) & 0xff00) | ((p->words[i] << 8) & 0xff0000)
                | (p->words[i] << 24);
    if (p->words[0] != SpvMagicNumber)
        spvs_invalid(p, "The module does not start with the SPIR-V magic number.");
    p->version = p->words[1];
    p->bound = p->words[3];
    if (!p->bound || p->bound > 0x400000)
        spvs_invalid(p, "The module has an invalid id bound.");
    p->ids = spvs_alloc(p, p->bound * sizeof(*p->ids));
    p->values = spvs_alloc(p, p->bound * sizeof(*p->values));

    spvs_parse_module(p);
    spvs_select_entry_point(p);

    version.type = p->type;
    version.major = 6;
    version.minor = 0;
    if (!vsir_program_init(p->program, compile_info, &version, count / 4 + 16, VSIR_CF_BLOCKS,
            VSIR_NORMALISED_SM6))
        spvs_oom(p);
    p->program_initialised = true;
    p->flip_y = p->info && (p->info->flags & VKD3D_SHADER_SPIRV_SOURCE_FLIP_Y);
    p->frag_coord_element = -1;

    spvs_execution_modes(p);
    spvs_scan(p);

    /* The patch variables of a tessellation shader in the order of their locations: wined3d hands a hull
     * shader's patch constants to the domain shader by their order in the signatures. */
    for (;;)
    {
        struct spvs_variable *next = NULL;

        for (i = 0; i < p->var_count; ++i)
        {
            struct spvs_variable *var = p->vars[i];
            const struct spvs_deco *deco = &spvs_id(p, var->id)->deco;

            if (!var->used || var->kind != VAR_NONE || (deco->flags & (DECO_PATCH | DECO_LOCATION))
                    != (DECO_PATCH | DECO_LOCATION) || var->storage_class != (p->type == VKD3D_SHADER_TYPE_HULL
                    ? SpvStorageClassOutput : SpvStorageClassInput))
                continue;
            if (!next || deco->location < spvs_id(p, next->id)->deco.location)
                next = var;
        }
        if (!next || (p->type != VKD3D_SHADER_TYPE_HULL && p->type != VKD3D_SHADER_TYPE_DOMAIN))
            break;
        spvs_setup_variable(p, next);
    }
    for (i = 0; i < p->var_count; ++i)
    {
        struct spvs_variable *var = p->vars[i];

        if (!var->used)
            continue;
        spvs_setup_variable(p, var);
    }

    if ((p->type == VKD3D_SHADER_TYPE_HULL || p->type == VKD3D_SHADER_TYPE_DOMAIN)
            && !p->program->input_control_point_count)
    {
        /* The size of the arrays with an element for each control point. */
        for (i = 0; i < p->var_count; ++i)
        {
            if (p->vars[i]->used && p->vars[i]->kind == VAR_INPUT && p->vars[i]->per_vertex)
                p->program->input_control_point_count = max(p->program->input_control_point_count,
                        p->vars[i]->io_array);
        }
        if (!p->program->input_control_point_count)
            p->program->input_control_point_count = 1;
    }

    entry = spvs_id(p, p->entry->function)->u.func;
    p->segments[0].phase = p->type == VKD3D_SHADER_TYPE_HULL ? VSIR_OP_HS_CONTROL_POINT_PHASE : VSIR_OP_INVALID;
    p->segment_count = 1;
    spvs_start_block(p, spvs_new_block(p, 0));
    for (i = 0; i < p->var_count; ++i)
    {
        if (p->vars[i]->used && p->vars[i]->kind == VAR_INPUT && p->vars[i]->dynamic
                && p->type != VKD3D_SHADER_TYPE_HULL)
            spvs_copy_input(p, p->vars[i]);
    }
    spvs_initialise_variables(p, false);
    spvs_emit_function(p, entry, NULL);
    p->segments[0].order_end = p->order_count;

    if (p->type == VKD3D_SHADER_TYPE_HULL)
    {
        uint32_t call[4] = {(4u << 16) | SpvOpFunctionCall, 0, 0, entry->id};

        if (entry->return_type->kind != ST_VOID || entry->param_count)
            spvs_invalid(p, "The entry point has parameters or a result.");
        p->segments[1].phase = VSIR_OP_HS_FORK_PHASE;
        p->segments[1].order_start = p->order_count;
        p->segment_count = 2;
        p->hs_fork = true;
        spvs_start_block(p, spvs_new_block(p, 0));
        if (p->hs_reads_control_points)
        {
            for (i = 0; i < p->program->output_control_point_count; ++i)
            {
                p->invocation = i;
                spvs_initialise_variables(p, true);
                spvs_emit_function(p, entry, call);
                spvs_keep_control_point(p, i);
            }
            p->hs_second_pass = true;
        }
        for (i = 0; i < p->program->output_control_point_count; ++i)
        {
            p->invocation = i;
            spvs_initialise_variables(p, true);
            spvs_emit_function(p, entry, call);
        }
        spvs_flush_outputs(p, 0);
        spvs_ret(p);
        p->segments[1].order_end = p->order_count;
    }

    spvs_remove_unreachable_blocks(p);
    spvs_remove_trivial_phis(p);
    spvs_legalise_phi_arguments(p);
    for (i = 0; i < p->var_count; ++i)
    {
        struct spvs_variable *var = p->vars[i];

        if (var->kind == VAR_RESOURCE && var->has_sampler && var->comparison)
            p->dcls[var->sampler_dcl].flags |= VKD3DSI_SAMPLER_COMPARISON_MODE;
    }
    if (p->type == VKD3D_SHADER_TYPE_DOMAIN)
        spvs_add_domain_factors(p);
    spvs_assign_registers(p, &p->program->input_signature);
    spvs_assign_registers(p, &p->program->output_signature);
    spvs_assign_registers(p, &p->program->patch_constant_signature);
    spvs_write_program(p);
}

int spirv_source_parse(const struct vkd3d_shader_compile_info *compile_info, uint64_t config_flags,
        struct vkd3d_shader_message_context *message_context, struct vsir_program *program)
{
    struct spvs_chunk *chunk, *next;
    /* Read from the stack after a jump out of the parser, which restores no registers. */
    struct spvs_parser *volatile parser;
    struct spvs_parser *p;
    enum vkd3d_result ret;
    size_t i;

    if (!(p = vkd3d_calloc(1, sizeof(*p))))
        return VKD3D_ERROR_OUT_OF_MEMORY;
    parser = p;
    vkd3d_shader_parser_init(&p->p, message_context, compile_info->source_name);
    p->program = program;
    p->compile_info = compile_info;
    p->info = vkd3d_find_struct(compile_info->next, SPIRV_SOURCE_INFO);

    if (!setjmp(p->jmp))
        spvs_run(p);
    p = parser;
    ret = p->result;

    if (ret < 0 && p->program_initialised)
        vsir_program_cleanup(p->program);
    for (i = 0; i < p->block_count; ++i)
    {
        vkd3d_free(p->blocks[i].ins);
        vkd3d_free(p->blocks[i].preds);
    }
    vkd3d_free(p->blocks);
    vkd3d_free(p->order);
    vkd3d_free(p->slots);
    vkd3d_free(p->defs);
    vkd3d_free(p->dcls);
    vkd3d_free(p->vars);
    vkd3d_free(p->outputs);
    vkd3d_free(p->entry_points);
    vkd3d_free(p->exec_modes);
    for (chunk = p->chunks; chunk; chunk = next)
    {
        next = chunk->next;
        vkd3d_free(chunk);
    }
    vkd3d_free(p);
    return ret;
}
