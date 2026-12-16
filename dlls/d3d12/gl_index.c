/* Descriptor arrays whose index the CPU evaluates.
 * Licensed under the GNU LGPL version 2.1 or (at your option) any later version.
 *
 * vkd3d-shader reports the index of an access to a descriptor array as an expression of literals, constant buffer words, vertex
 * shader inputs, SV_InstanceID, SV_VertexID and flat pixel shader inputs (struct vkd3d_shader_descriptor_index_info), and gives all
 * accesses with one expression one register. A pipeline's index plan joins the expressions of its stages: a pixel shader's input
 * is the vertex shader's output. The plan has three programs of nodes. The vertex program gives the parts of the expressions that
 * depend on vertex data alone, the instance program those that depend on instance data alone (their results are the "selectors"),
 * and the draw program the rest from the selectors and the constant buffer words.
 *
 * A draw whose indices don't vary binds their elements and is one draw. Otherwise the vertex selectors split its primitives, and the
 * instance selectors its instances, into runs of equal values. All slots with one expression in a stage are a group, which has a
 * window of registers (struct d3d12_gl_general_binding): so many values of the index can be in one native draw. The runs are
 * drawn in the API's order, in pieces that are as long as the windows allow. Between pieces a window keeps the elements that are
 * in use again and replaces those used longest ago. A draw of several instances whose values don't all fit draws the pieces of
 * each instance in turn, unless the order of its primitives has no effect (order_free()): those draw the runs with equal
 * selectors together, and each piece for all instances.
 *
 * The runs of primitives depend on the index buffer and on the vertex buffers the selectors read. They are cached by where those
 * bytes are in GPU buffers, and valid until the bytes are written again. With them are the pieces they were last drawn in, which
 * depend on the constant buffer words and instance data of the indices too. Primitive strips are drawn as lists, so that a part that
 * starts at an odd triangle keeps its orientation. A part's SV_VertexID is its index, for which draws without an index buffer get
 * one (0, 1, 2...), and the shaders add the part's first instance and primitive to SV_InstanceID and SV_PrimitiveID
 * (struct vkd3d_shader_system_value_offset_info).
 */
#include <stdlib.h>
#include <string.h>
#include "gl_private.h"
#include "vkd3d_shader.h"
#include "wine/wined3d.h"
#include "wine/debug.h"
WINE_DEFAULT_DEBUG_CHANNEL(d3d12);

/* What a node's value depends on. */
#define INDEX_VERTEX 0x1
#define INDEX_INSTANCE 0x2
#define INDEX_DRAW 0x4

#define INDEX_STREAMS 8 /* vertex buffers in a cache key */
#define INDEX_CACHE_BUCKETS 1024
#define INDEX_CACHE_LIMIT 8192
#define INDEX_CACHE_BYTES (64u << 20)

enum vertex_type { VERTEX_UINT, VERTEX_SINT, VERTEX_FLOAT, VERTEX_UNORM, VERTEX_SNORM };
struct vertex_format
{
    DXGI_FORMAT format;
    BYTE components, bits, type;
};

static const struct vertex_format vertex_formats[] =
{
    {DXGI_FORMAT_R8_UINT, 1, 8, VERTEX_UINT}, {DXGI_FORMAT_R8G8_UINT, 2, 8, VERTEX_UINT},
    {DXGI_FORMAT_R8G8B8A8_UINT, 4, 8, VERTEX_UINT},
    {DXGI_FORMAT_R8_SINT, 1, 8, VERTEX_SINT}, {DXGI_FORMAT_R8G8_SINT, 2, 8, VERTEX_SINT},
    {DXGI_FORMAT_R8G8B8A8_SINT, 4, 8, VERTEX_SINT},
    {DXGI_FORMAT_R8_UNORM, 1, 8, VERTEX_UNORM}, {DXGI_FORMAT_R8G8_UNORM, 2, 8, VERTEX_UNORM},
    {DXGI_FORMAT_R8G8B8A8_UNORM, 4, 8, VERTEX_UNORM},
    {DXGI_FORMAT_R8_SNORM, 1, 8, VERTEX_SNORM}, {DXGI_FORMAT_R8G8_SNORM, 2, 8, VERTEX_SNORM},
    {DXGI_FORMAT_R8G8B8A8_SNORM, 4, 8, VERTEX_SNORM},
    {DXGI_FORMAT_R16_UINT, 1, 16, VERTEX_UINT}, {DXGI_FORMAT_R16G16_UINT, 2, 16, VERTEX_UINT},
    {DXGI_FORMAT_R16G16B16A16_UINT, 4, 16, VERTEX_UINT},
    {DXGI_FORMAT_R16_SINT, 1, 16, VERTEX_SINT}, {DXGI_FORMAT_R16G16_SINT, 2, 16, VERTEX_SINT},
    {DXGI_FORMAT_R16G16B16A16_SINT, 4, 16, VERTEX_SINT},
    {DXGI_FORMAT_R16_UNORM, 1, 16, VERTEX_UNORM}, {DXGI_FORMAT_R16G16_UNORM, 2, 16, VERTEX_UNORM},
    {DXGI_FORMAT_R16G16B16A16_UNORM, 4, 16, VERTEX_UNORM},
    {DXGI_FORMAT_R16_SNORM, 1, 16, VERTEX_SNORM}, {DXGI_FORMAT_R16G16_SNORM, 2, 16, VERTEX_SNORM},
    {DXGI_FORMAT_R16G16B16A16_SNORM, 4, 16, VERTEX_SNORM},
    {DXGI_FORMAT_R16_FLOAT, 1, 16, VERTEX_FLOAT}, {DXGI_FORMAT_R16G16_FLOAT, 2, 16, VERTEX_FLOAT},
    {DXGI_FORMAT_R16G16B16A16_FLOAT, 4, 16, VERTEX_FLOAT},
    {DXGI_FORMAT_R32_UINT, 1, 32, VERTEX_UINT}, {DXGI_FORMAT_R32G32_UINT, 2, 32, VERTEX_UINT},
    {DXGI_FORMAT_R32G32B32_UINT, 3, 32, VERTEX_UINT}, {DXGI_FORMAT_R32G32B32A32_UINT, 4, 32, VERTEX_UINT},
    {DXGI_FORMAT_R32_SINT, 1, 32, VERTEX_SINT}, {DXGI_FORMAT_R32G32_SINT, 2, 32, VERTEX_SINT},
    {DXGI_FORMAT_R32G32B32_SINT, 3, 32, VERTEX_SINT}, {DXGI_FORMAT_R32G32B32A32_SINT, 4, 32, VERTEX_SINT},
    {DXGI_FORMAT_R32_FLOAT, 1, 32, VERTEX_FLOAT}, {DXGI_FORMAT_R32G32_FLOAT, 2, 32, VERTEX_FLOAT},
    {DXGI_FORMAT_R32G32B32_FLOAT, 3, 32, VERTEX_FLOAT}, {DXGI_FORMAT_R32G32B32A32_FLOAT, 4, 32, VERTEX_FLOAT},
};

static const struct vertex_format *vertex_format_get(DXGI_FORMAT format)
{
    UINT i;
    for (i = 0; i < ARRAY_SIZE(vertex_formats); ++i)
        if (vertex_formats[i].format == format) return &vertex_formats[i];
    return NULL;
}

static UINT float_bits(float f)
{
    union { float f; UINT u; } v = {f};
    return v.u;
}

static UINT half_to_float_bits(UINT16 half)
{
    UINT sign = (half & 0x8000u) << 16, exponent = (half >> 10) & 0x1f, mantissa = half & 0x3ff;
    if (exponent == 31) return sign | 0x7f800000 | (mantissa << 13);
    if (exponent) return sign | ((exponent + 112) << 23) | (mantissa << 13);
    return sign | float_bits(mantissa / 16777216.0f);
}

/* The 32 bits a vertex shader gets for a component of an element at "data", NULL outside the buffer. */
static UINT vertex_component(const struct vertex_format *format, const BYTE *data, UINT component)
{
    UINT16 u16 = 0;
    UINT u32 = 0;

    if (!data) return 0;
    if (component >= format->components)
    {
        if (component < 3) return 0;
        return format->type == VERTEX_UINT || format->type == VERTEX_SINT ? 1 : float_bits(1.0f);
    }
    if (format->bits == 8) u32 = data[component];
    else if (format->bits == 16)
    {
        memcpy(&u16, data + component * 2, 2);
        u32 = u16;
    }
    else memcpy(&u32, data + component * 4, 4);
    switch (format->type)
    {
        case VERTEX_SINT:
            return format->bits == 8 ? (UINT)(INT)(INT8)u32 : format->bits == 16 ? (UINT)(INT)(INT16)u32 : u32;
        case VERTEX_FLOAT:
            return format->bits == 16 ? half_to_float_bits(u16) : u32;
        case VERTEX_UNORM:
            return float_bits(u32 / (format->bits == 8 ? 255.0f : 65535.0f));
        case VERTEX_SNORM:
            return float_bits(max(format->bits == 8 ? (INT8)u32 / 127.0f : (INT16)u32 / 32767.0f, -1.0f));
        default:
            return u32;
    }
}

/* A node whose value comes from outside its program: a vertex element's component, or the vertex or instance ID. */
struct index_leaf
{
    UINT node;
    BOOL id;
    UINT slot, offset, step, component;
    BOOL per_instance;
    const struct vertex_format *format;
};

struct index_program
{
    UINT node_count;
    struct vkd3d_shader_index_node *nodes;
    UINT *values;
    UINT leaf_count;
    struct index_leaf *leaves;
    /* The nodes that are selectors, where the draw program takes them, and whether a vertex shader's access depends on each. */
    UINT selector_count;
    UINT *selectors, *targets;
    BOOL *vertex_stage;
};

struct index_constant
{
    UINT node, source, byte;
};

struct d3d12_gl_index_plan
{
    UINT64 id;
    UINT node_count;
    struct vkd3d_shader_index_node *nodes;
    UINT *values;
    struct index_program vertex, instance;
    UINT constant_count;
    struct index_constant *constants;
    UINT source_count;
    struct d3d12_gl_general_binding *sources;
    /* The bindings whose elements are the same for a whole draw, and those that vary in it, a group's together. */
    UINT fixed_count, varying_count;
    struct index_binding { enum d3d12_gl_stage stage; UINT binding; } *fixed, *varying;
    /* The expressions of the varying bindings by stage: each has a window of "window" registers, "first_register" on in the
     * arrays below. "whole": the vertex shader's; every vertex of a primitive has a value then, not the leading one alone. */
    UINT group_count, register_count;
    struct index_group
    {
        enum d3d12_gl_stage stage;
        UINT node, window, key, first_register, first_binding, binding_count;
        BOOL whole;
    } *groups;
    /* The values of the registers, and when a piece last used each, in the draw that is being made. */
    UINT *registers, *used;
    /* Two sets of values for the groups, and their counts. */
    UINT *set_values;
    BYTE *set_counts;
    /* The group indices depend on instance data. */
    BOOL instanced;
    /* A binding is an unordered access view: each piece binds all resources. */
    BOOL bind_all;
    /* The plan of a pipeline's "wide" form: it draws with the runs of the pipeline's own plan and keeps a partition of its
     * own with them. */
    BOOL wide;
};

UINT d3d12_gl_index_operand_count(UINT op)
{
    switch (op)
    {
        case VKD3D_SHADER_INDEX_OP_LITERAL:
        case VKD3D_SHADER_INDEX_OP_CBV:
        case VKD3D_SHADER_INDEX_OP_INPUT:
        case VKD3D_SHADER_INDEX_OP_INSTANCE_ID:
        case VKD3D_SHADER_INDEX_OP_VERTEX_ID:
            return 0;
        case VKD3D_SHADER_INDEX_OP_NEG:
        case VKD3D_SHADER_INDEX_OP_NOT:
        case VKD3D_SHADER_INDEX_OP_FTOI:
        case VKD3D_SHADER_INDEX_OP_FTOU:
        case VKD3D_SHADER_INDEX_OP_ITOF:
        case VKD3D_SHADER_INDEX_OP_UTOF:
            return 1;
        case VKD3D_SHADER_INDEX_OP_UBFE:
        case VKD3D_SHADER_INDEX_OP_IBFE:
        case VKD3D_SHADER_INDEX_OP_SELECT:
            return 3;
        case VKD3D_SHADER_INDEX_OP_BFI:
            return 4;
        default:
            return 2;
    }
}

/* Input layouts. */

/* The element that gives a vertex shader input its value, and its byte offset. */
static const D3D12_INPUT_ELEMENT_DESC *layout_element(const D3D12_INPUT_LAYOUT_DESC *layout,
        const struct vkd3d_shader_signature_element *input, UINT *offset)
{
    UINT next[D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT] = {0}, i, size, alignment;
    BOOL unknown[D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT] = {FALSE};

    for (i = 0; i < layout->NumElements; ++i)
    {
        const D3D12_INPUT_ELEMENT_DESC *e = &layout->pInputElementDescs[i];
        BOOL known;

        if (e->InputSlot >= ARRAY_SIZE(next)) continue;
        known = d3d12_gl_vertex_format_size(e->Format, &size, &alignment);
        *offset = e->AlignedByteOffset;
        if (*offset == D3D12_APPEND_ALIGNED_ELEMENT)
        {
            /* As wined3d_vertex_declaration_create() places it. */
            if (!known || unknown[e->InputSlot]) { unknown[e->InputSlot] = TRUE; continue; }
            alignment = min(size, 4);
            *offset = (next[e->InputSlot] + alignment - 1) & ~(alignment - 1);
        }
        if (!known) unknown[e->InputSlot] = TRUE;
        else
        {
            unknown[e->InputSlot] = FALSE;
            next[e->InputSlot] = *offset + size;
        }
        if (e->SemanticName && e->SemanticIndex == input->semantic_index && !stricmp(e->SemanticName, input->semantic_name))
            return known ? e : NULL;
    }
    return NULL;
}

void d3d12_gl_index_input_masks(const struct vkd3d_shader_signature *signature, const D3D12_INPUT_LAYOUT_DESC *layout,
        UINT8 masks[32])
{
    const D3D12_INPUT_ELEMENT_DESC *e;
    UINT i, offset;

    memset(masks, 0, 32);
    for (i = 0; i < signature->element_count; ++i)
    {
        const struct vkd3d_shader_signature_element *input = &signature->elements[i];

        if (input->register_index >= 32) continue;
        if (input->sysval_semantic != VKD3D_SHADER_SV_INSTANCE_ID && input->sysval_semantic != VKD3D_SHADER_SV_VERTEX_ID
                && (!(e = layout_element(layout, input, &offset)) || !vertex_format_get(e->Format))) continue;
        masks[input->register_index] |= input->mask;
    }
}

/* Plans. */

struct merged_node
{
    struct vkd3d_shader_index_node node;
    UINT depends, stage;
    struct index_leaf leaf;
};

static void program_cleanup(struct index_program *program)
{
    free(program->nodes);
    free(program->values);
    free(program->leaves);
    free(program->selectors);
    free(program->targets);
    free(program->vertex_stage);
}

void d3d12_gl_index_plan_destroy(struct d3d12_gl_index_plan *plan)
{
    if (!plan) return;
    program_cleanup(&plan->vertex);
    program_cleanup(&plan->instance);
    free(plan->nodes);
    free(plan->values);
    free(plan->constants);
    free(plan->sources);
    free(plan->fixed);
    free(plan->varying);
    free(plan->groups);
    free(plan->registers);
    free(plan->used);
    free(plan->set_values);
    free(plan->set_counts);
    free(plan);
}

/* The program of the nodes with the given dependency that others need ("selector"), with the nodes they are made of. */
static HRESULT program_create(const struct merged_node *nodes, UINT count, UINT depends, const BYTE *selector,
        const BYTE *vertex_stage, const UINT *draw_map, struct index_program *program)
{
    UINT i, j, n, *map;
    BYTE *used;

    for (i = 0, n = 0; i < count; ++i) n += selector[i] && nodes[i].depends == depends;
    if (!n) return S_OK;
    used = calloc(count, 1);
    map = calloc(count, sizeof(*map));
    program->nodes = calloc(count, sizeof(*program->nodes));
    program->values = calloc(count, sizeof(*program->values));
    program->leaves = calloc(count, sizeof(*program->leaves));
    program->selectors = calloc(n, sizeof(*program->selectors));
    program->targets = calloc(n, sizeof(*program->targets));
    program->vertex_stage = calloc(n, sizeof(*program->vertex_stage));
    if (!used || !map || !program->nodes || !program->values || !program->leaves || !program->selectors || !program->targets
            || !program->vertex_stage)
    {
        free(used);
        free(map);
        return E_OUTOFMEMORY;
    }
    for (i = count; i--;)
    {
        if (selector[i] && nodes[i].depends == depends) used[i] = 1;
        if (!used[i]) continue;
        for (j = 0; j < d3d12_gl_index_operand_count(nodes[i].node.op); ++j) used[nodes[i].node.u.operands[j]] = 1;
    }
    for (i = 0; i < count; ++i)
    {
        struct vkd3d_shader_index_node *node = &program->nodes[program->node_count];

        if (!used[i]) continue;
        *node = nodes[i].node;
        for (j = 0; j < d3d12_gl_index_operand_count(node->op); ++j) node->u.operands[j] = map[node->u.operands[j]];
        if (nodes[i].depends && !d3d12_gl_index_operand_count(node->op))
        {
            program->leaves[program->leaf_count] = nodes[i].leaf;
            program->leaves[program->leaf_count++].node = program->node_count;
        }
        if (selector[i] && nodes[i].depends == depends)
        {
            program->selectors[program->selector_count] = program->node_count;
            program->targets[program->selector_count] = draw_map[i];
            program->vertex_stage[program->selector_count++] = vertex_stage[i];
        }
        map[i] = program->node_count++;
    }
    free(used);
    free(map);
    return S_OK;
}

static HRESULT constant_source_add(struct d3d12_gl_index_plan *plan, const struct d3d12_gl_general_root *root,
        const struct merged_node *node, UINT *source)
{
    struct d3d12_gl_general_binding binding = {0};
    HRESULT hr;
    UINT i;

    if (FAILED(hr = d3d12_gl_general_find_source(root, node->stage, D3D12_DESCRIPTOR_RANGE_TYPE_CBV,
            node->node.u.cbv.register_space, node->node.u.cbv.register_index, &binding))) return hr;
    for (i = 0; i < plan->source_count; ++i)
        if (plan->sources[i].source == binding.source && plan->sources[i].parameter == binding.parameter
                && plan->sources[i].offset == binding.offset) break;
    if (i == plan->source_count) plan->sources[plan->source_count++] = binding;
    *source = i;
    return S_OK;
}

HRESULT d3d12_gl_index_plan_create(const struct d3d12_gl_general_root *root, const D3D12_INPUT_LAYOUT_DESC *layout,
        const struct d3d12_gl_index_stage stages[D3D12_GL_STAGE_COUNT], struct d3d12_gl_general_pipeline *pipeline)
{
    static LONG64 next_id;
    UINT count = 0, total = 0, binding_count = 0, i, j, stage, n, *maps[D3D12_GL_STAGE_COUNT] = {NULL}, *draw_map = NULL;
    BYTE *used = NULL, *vertex_stage = NULL, *selector = NULL;
    const struct vkd3d_shader_descriptor_index_info *vs = stages[D3D12_GL_STAGE_VS].info;
    struct d3d12_gl_index_plan *plan = NULL;
    struct merged_node *nodes = NULL;
    HRESULT hr = E_OUTOFMEMORY;

    for (stage = 0; stage < D3D12_GL_STAGE_COUNT; ++stage)
    {
        if (stages[stage].info) total += stages[stage].info->node_count;
        for (i = 0; i < pipeline->stages[stage].binding_count; ++i)
            binding_count += !!pipeline->stages[stage].bindings[i].segments;
    }
    if (!binding_count) return S_OK;
    if (!(plan = calloc(1, sizeof(*plan))) || !(nodes = calloc(total, sizeof(*nodes)))
            || !(draw_map = calloc(total, sizeof(*draw_map))) || !(used = calloc(total, 1))
            || !(vertex_stage = calloc(total, 1)) || !(selector = calloc(total, 1))) goto done;

    /* All stages' nodes; a pixel shader's inputs are the vertex shader's outputs. */
    for (stage = 0; stage < D3D12_GL_STAGE_COUNT; ++stage)
    {
        const struct vkd3d_shader_descriptor_index_info *info = stages[stage].info;

        if (!info || !info->node_count) continue;
        if (!(maps[stage] = calloc(info->node_count, sizeof(**maps)))) goto done;
        for (i = 0; i < info->node_count; ++i)
        {
            struct merged_node *node = &nodes[count];

            node->node = info->nodes[i];
            node->stage = stage;
            switch (node->node.op)
            {
                case VKD3D_SHADER_INDEX_OP_LITERAL:
                    break;
                case VKD3D_SHADER_INDEX_OP_CBV:
                    node->depends = INDEX_DRAW;
                    break;
                case VKD3D_SHADER_INDEX_OP_VERTEX_ID:
                    node->depends = INDEX_VERTEX;
                    node->leaf.id = TRUE;
                    break;
                case VKD3D_SHADER_INDEX_OP_INSTANCE_ID:
                    node->depends = INDEX_INSTANCE;
                    node->leaf.id = TRUE;
                    break;
                case VKD3D_SHADER_INDEX_OP_INPUT:
                {
                    const struct vkd3d_shader_index_io *io = &node->node.u.io;
                    const struct vkd3d_shader_signature_element *input;
                    const D3D12_INPUT_ELEMENT_DESC *e;

                    if (stage == D3D12_GL_STAGE_PS)
                    {
                        for (j = 0; vs && j < vs->output_count; ++j)
                            if (vs->outputs[j].io.register_index == io->register_index
                                    && vs->outputs[j].io.component == io->component) break;
                        if (!vs || j == vs->output_count) { hr = E_NOTIMPL; goto done; }
                        maps[stage][i] = maps[D3D12_GL_STAGE_VS][vs->outputs[j].node];
                        continue;
                    }
                    if (stage != D3D12_GL_STAGE_VS) { hr = E_NOTIMPL; goto done; }
                    input = &stages[stage].signatures->input.elements[io->element];
                    if (!(e = layout_element(layout, input, &node->leaf.offset))
                            || !(node->leaf.format = vertex_format_get(e->Format))) { hr = E_NOTIMPL; goto done; }
                    node->leaf.slot = e->InputSlot;
                    node->leaf.per_instance = e->InputSlotClass == D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA;
                    node->leaf.step = e->InstanceDataStepRate;
                    /* The input assembler fills an input's components from its first one. */
                    for (j = 0; j < io->component; ++j) node->leaf.component += (input->mask >> j) & 1;
                    node->depends = node->leaf.per_instance ? INDEX_INSTANCE : INDEX_VERTEX;
                    break;
                }
                default:
                    for (j = 0; j < d3d12_gl_index_operand_count(node->node.op); ++j)
                    {
                        node->node.u.operands[j] = maps[stage][node->node.u.operands[j]];
                        node->depends |= nodes[node->node.u.operands[j]].depends;
                    }
                    break;
            }
            maps[stage][i] = count++;
        }
    }

    /* What the bindings need, and what vertex shader bindings need. */
    for (stage = 0; stage < D3D12_GL_STAGE_COUNT; ++stage)
    {
        struct d3d12_gl_general_stage *s = &pipeline->stages[stage];

        for (i = 0; i < s->binding_count; ++i)
        {
            struct d3d12_gl_general_binding *binding = &s->bindings[i];

            if (!binding->segments) continue;
            binding->node = maps[stage][binding->node];
            used[binding->node] = 1;
            if (stage == D3D12_GL_STAGE_VS) vertex_stage[binding->node] = 1;
            n = nodes[binding->node].depends;
            if (n == INDEX_VERTEX || n == INDEX_INSTANCE) selector[binding->node] = 1;
        }
    }
    for (i = count; i--;)
    {
        if (!used[i]) continue;
        for (j = 0; j < d3d12_gl_index_operand_count(nodes[i].node.op); ++j)
        {
            n = nodes[i].node.u.operands[j];
            used[n] = 1;
            vertex_stage[n] |= vertex_stage[i];
            if (nodes[n].depends != nodes[i].depends
                    && (nodes[n].depends == INDEX_VERTEX || nodes[n].depends == INDEX_INSTANCE)) selector[n] = 1;
        }
    }

    /* The draw program. A selector is a leaf in it. */
    plan->nodes = calloc(count + 1, sizeof(*plan->nodes));
    plan->values = calloc(count + 1, sizeof(*plan->values));
    plan->constants = calloc(count + 1, sizeof(*plan->constants));
    plan->sources = calloc(count + 1, sizeof(*plan->sources));
    plan->fixed = calloc(binding_count, sizeof(*plan->fixed));
    plan->varying = calloc(binding_count, sizeof(*plan->varying));
    plan->groups = calloc(binding_count, sizeof(*plan->groups));
    plan->registers = calloc(binding_count, D3D12_GL_INDEX_WINDOW_WIDE * sizeof(*plan->registers));
    plan->used = calloc(binding_count, D3D12_GL_INDEX_WINDOW_WIDE * sizeof(*plan->used));
    plan->set_values = calloc(binding_count, 2 * D3D12_GL_INDEX_WINDOW_WIDE * sizeof(*plan->set_values));
    plan->set_counts = calloc(binding_count, 2);
    if (!plan->nodes || !plan->values || !plan->constants || !plan->sources || !plan->fixed || !plan->varying || !plan->groups
            || !plan->registers || !plan->used || !plan->set_values || !plan->set_counts) goto done;
    for (i = 0; i < count; ++i)
    {
        struct vkd3d_shader_index_node *node = &plan->nodes[plan->node_count];

        if (!used[i] || (!selector[i] && (nodes[i].depends == INDEX_VERTEX || nodes[i].depends == INDEX_INSTANCE))) continue;
        *node = nodes[i].node;
        node->flags = nodes[i].depends & (INDEX_VERTEX | INDEX_INSTANCE) ? VKD3D_SHADER_INDEX_NODE_FLAG_INPUTS : 0;
        if (selector[i]) node->op = VKD3D_SHADER_INDEX_OP_INPUT;
        else if (node->op == VKD3D_SHADER_INDEX_OP_CBV)
        {
            struct index_constant *constant = &plan->constants[plan->constant_count++];

            constant->node = plan->node_count;
            constant->byte = node->u.cbv.offset * 16 + node->u.cbv.component * 4;
            if (FAILED(hr = constant_source_add(plan, root, &nodes[i], &constant->source))) goto done;
            hr = E_OUTOFMEMORY;
        }
        else
        {
            for (j = 0; j < d3d12_gl_index_operand_count(node->op); ++j) node->u.operands[j] = draw_map[node->u.operands[j]];
        }
        draw_map[i] = plan->node_count++;
    }
    if (FAILED(hr = program_create(nodes, count, INDEX_VERTEX, selector, vertex_stage, draw_map, &plan->vertex))
            || FAILED(hr = program_create(nodes, count, INDEX_INSTANCE, selector, vertex_stage, draw_map, &plan->instance)))
        goto done;

    for (stage = 0; stage < D3D12_GL_STAGE_COUNT; ++stage)
    {
        struct d3d12_gl_general_stage *s = &pipeline->stages[stage];

        for (i = 0; i < s->binding_count; ++i)
        {
            struct d3d12_gl_general_binding *binding = &s->bindings[i];

            if (!binding->segments) continue;
            binding->node = draw_map[binding->node];
            if (!(plan->nodes[binding->node].flags & VKD3D_SHADER_INDEX_NODE_FLAG_INPUTS) && binding->window == 1)
            {
                plan->fixed[plan->fixed_count].stage = stage;
                plan->fixed[plan->fixed_count++].binding = i;
                continue;
            }
            if (binding->type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV) plan->bind_all = TRUE;
            for (j = 0; j < plan->group_count; ++j)
                if (plan->groups[j].stage == stage && plan->groups[j].node == binding->node) break;
            if (j < plan->group_count) continue;
            plan->groups[j].stage = stage;
            plan->groups[j].node = binding->node;
            plan->groups[j].window = binding->window;
            plan->groups[j].key = binding->key;
            plan->groups[j].whole = stage == D3D12_GL_STAGE_VS;
            plan->groups[j].first_register = plan->register_count;
            plan->register_count += binding->window;
            ++plan->group_count;
        }
    }
    for (j = 0; j < plan->group_count; ++j)
    {
        struct index_group *group = &plan->groups[j];
        const struct d3d12_gl_general_stage *s = &pipeline->stages[group->stage];

        group->first_binding = plan->varying_count;
        for (i = 0; i < s->binding_count; ++i)
        {
            if (!s->bindings[i].segments || s->bindings[i].node != group->node) continue;
            plan->varying[plan->varying_count].stage = group->stage;
            plan->varying[plan->varying_count++].binding = i;
        }
        group->binding_count = plan->varying_count - group->first_binding;
    }
    plan->instanced = plan->instance.selector_count;
    /* Literals keep their values. */
    vkd3d_shader_evaluate_index_nodes(plan->nodes, plan->node_count, plan->values, 0);
    plan->id = InterlockedIncrement64(&next_id);
    pipeline->index = plan;
    TRACE("Index plan %s: %u nodes, %u constant buffer words, %u bindings, %u of them vary, in %u groups with %u registers; %u vertex and "
            "%u instance selectors.\n", wine_dbgstr_longlong(plan->id), plan->node_count, plan->constant_count, binding_count,
            plan->varying_count, plan->group_count, plan->register_count, plan->vertex.selector_count,
            plan->instance.selector_count);
    plan = NULL;
    hr = S_OK;
done:
    for (stage = 0; stage < D3D12_GL_STAGE_COUNT; ++stage) free(maps[stage]);
    d3d12_gl_index_plan_destroy(plan);
    free(nodes);
    free(draw_map);
    free(used);
    free(vertex_stage);
    free(selector);
    return hr;
}

BOOL d3d12_gl_index_varies(const struct d3d12_gl_index_plan *plan)
{
    return plan && plan->varying_count;
}

BOOL d3d12_gl_index_has_windows(const struct d3d12_gl_index_plan *plan)
{
    return plan && plan->register_count > plan->group_count;
}

BOOL d3d12_gl_index_reads_constants(const struct d3d12_gl_index_plan *plan)
{
    return plan && plan->constant_count;
}

BOOL d3d12_gl_index_window_full(const struct d3d12_gl_index_plan *plan)
{
    UINT i;

    for (i = 0; plan && i < plan->group_count; ++i) if (plan->groups[i].window == D3D12_GL_INDEX_WINDOW) return TRUE;
    return FALSE;
}

BOOL d3d12_gl_index_plan_widen(struct d3d12_gl_index_plan *wide, const struct d3d12_gl_index_plan *plan)
{
    BOOL larger = FALSE;
    UINT i;

    if (!wide || wide->node_count != plan->node_count || wide->constant_count != plan->constant_count
            || wide->group_count != plan->group_count || wide->vertex.selector_count != plan->vertex.selector_count
            || wide->instance.selector_count != plan->instance.selector_count
            || memcmp(wide->vertex.targets, plan->vertex.targets, plan->vertex.selector_count * sizeof(*plan->vertex.targets))
            || memcmp(wide->instance.targets, plan->instance.targets,
            plan->instance.selector_count * sizeof(*plan->instance.targets))) return FALSE;
    for (i = 0; i < plan->constant_count; ++i) if (wide->constants[i].node != plan->constants[i].node) return FALSE;
    for (i = 0; i < plan->group_count; ++i)
    {
        if (wide->groups[i].stage != plan->groups[i].stage || wide->groups[i].node != plan->groups[i].node
                || wide->groups[i].whole != plan->groups[i].whole || wide->groups[i].window < plan->groups[i].window)
            return FALSE;
        larger |= wide->groups[i].window > plan->groups[i].window;
    }
    if (larger) wide->wide = TRUE;
    return larger;
}

/* Reading. */

static HRESULT buffer_fetch(struct d3d12_gl_device *device, const struct d3d12_gl_buffer_reference *reference, UINT64 offset,
        UINT64 size, void *out, BOOL wait)
{
    HRESULT hr = d3d12_gl_buffer_read_known(device, reference, offset, size, out);

    if (hr != S_FALSE || !wait) return hr;
    ++d3d12_gl_perf.index_waits;
    return d3d12_gl_buffer_read(device, reference, offset, size, out);
}

/* The constant buffer words of the draw program. What is outside a constant buffer is 0. */
static HRESULT read_constants(struct d3d12_gl_device *device, struct d3d12_gl_index_plan *plan,
        const struct d3d12_gl_general_root *root, const struct d3d12_gl_general_arguments *arguments, BOOL wait)
{
    UINT i, source;
    HRESULT hr = S_OK;

    for (source = 0; source < plan->source_count; ++source)
    {
        const struct d3d12_gl_general_binding *binding = &plan->sources[source];
        const struct d3d12_gl_general_argument *argument = &arguments->parameters[binding->parameter];
        struct d3d12_gl_buffer_reference reference = {0};
        D3D12_GPU_VIRTUAL_ADDRESS address = 0;
        UINT64 size = ~(UINT64)0;

        if (binding->source == D3D12_GL_SOURCE_ROOT_CBV) address = argument->address;
        else if (binding->source == D3D12_GL_SOURCE_TABLE && argument->table.ptr)
        {
            D3D12_GPU_DESCRIPTOR_HANDLE handle = argument->table;
            struct d3d12_gl_descriptor_value value;

            handle.ptr += (UINT64)binding->offset * d3d12_gl_descriptor_size(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            if (SUCCEEDED(d3d12_gl_descriptor_read(device, handle, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, &value)))
            {
                if (!value.null && value.type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV)
                {
                    address = value.cbv_address;
                    size = value.cbv_size;
                }
                d3d12_gl_descriptor_value_cleanup(&value);
            }
        }
        if (address && FAILED(d3d12_gl_buffer_reference_acquire(device, address, &reference))) reference.owner = NULL;
        for (i = 0; i < plan->constant_count && hr == S_OK; ++i)
        {
            const struct index_constant *constant = &plan->constants[i];
            UINT value = 0;

            if (constant->source != source) continue;
            if (binding->source == D3D12_GL_SOURCE_ROOT_CONSTANTS)
            {
                if (constant->byte / 4 < root->parameters[binding->parameter].constant_count)
                    value = argument->constants[constant->byte / 4];
            }
            else if (reference.owner && constant->byte + 4 <= min(size, reference.size))
                hr = buffer_fetch(device, &reference, constant->byte, 4, &value, wait);
            plan->values[constant->node] = value;
        }
        d3d12_gl_buffer_reference_release(&reference);
        if (hr != S_OK) return hr;
    }
    return S_OK;
}

/* Primitives. */

/* A run of primitives, or of instances, with the same tuple of selector values ("member_count" is 1). The vertices of a primitive can
 * have other values where a vertex shader's index needs them; the tuples of all its vertices are members then, the leading one's
 * first. */
struct index_run
{
    UINT first, count, member, member_count;
};

/* Runs that a native draw covers: "counts" has the number of values that each group needs, "values" them, each group's at
 * its first_register. An index outside the array has the value INDEX_NULL in a group with one register, where it needs
 * the null descriptor, and needs nothing in a window. */
#define INDEX_NULL (~0u)
struct index_partition
{
    /* The constant buffer words and instance selectors the pieces come from. */
    UINT *key;
    UINT piece_count, piece_capacity;
    struct { UINT first, count; } *pieces;
    UINT *values;
    BYTE *counts;
    /* A primitive's vertices have more values for a vertex shader's index than its window. */
    BOOL mixed;
    /* Every group has one value, that or INDEX_NULL. */
    BOOL narrow;
    UINT *narrow_values;
};

struct index_dependency
{
    UINT64 serial, offset, size;
};

struct index_key
{
    UINT64 plan, index_id, index_offset;
    UINT index_format, index_size, start, count, topology, strip_cut;
    INT base_vertex;
    UINT indexed, regroup;
    struct { UINT64 id, offset; UINT slot, stride, size, reserved; } streams[INDEX_STREAMS];
};

struct gl_index_runs
{
    struct gl_index_runs *next;
    struct index_key key;
    /* The index buffer's bytes, then the streams'. */
    struct index_dependency dependencies[1 + INDEX_STREAMS];
    UINT run_count, run_capacity, selector_count;
    struct index_run *runs;
    /* Indices into the tuples. */
    UINT member_count, member_capacity;
    UINT *members;
    /* The different tuples, selector_count values for each, and a hash table of them while the runs are made. */
    UINT tuple_count, tuple_capacity, hash_size;
    UINT *tuples, *hash;
    /* "primitive_vertices" is for the draw's own order, 0 for strips, "list_vertices" for "indices". */
    UINT primitive_count, primitive_vertices, list_vertices;
    /* "indices" has the primitives in another order. */
    BOOL reordered;
    /* The pieces for the plan the runs were made for, and for the plan of its pipeline's "wide" form. */
    struct index_partition partition, wide_partition;
    /* Strips as lists, or lists in the order of their runs; NULL for the draw's own order. */
    struct wined3d_buffer *indices;
    /* What the cache counts: these arrays, the partition's and "indices". */
    SIZE_T bytes;
};

struct gl_index_cache
{
    struct gl_index_runs *buckets[INDEX_CACHE_BUCKETS];
    UINT count;
    SIZE_T bytes;
    /* 0, 1, 2..., for draws without an index buffer whose vertex shader reads SV_VertexID. */
    struct wined3d_buffer *identity;
    UINT identity_count;
};

static void partition_cleanup(struct index_partition *partition)
{
    free(partition->key);
    free(partition->pieces);
    free(partition->values);
    free(partition->counts);
    free(partition->narrow_values);
    memset(partition, 0, sizeof(*partition));
}

static struct index_partition *runs_partition(struct gl_index_runs *runs, const struct d3d12_gl_index_plan *plan)
{
    return plan->wide ? &runs->wide_partition : &runs->partition;
}

static void runs_destroy(struct gl_index_runs *runs)
{
    if (!runs) return;
    d3d12_gl_buffer_release(runs->indices);
    free(runs->runs);
    free(runs->members);
    free(runs->tuples);
    free(runs->hash);
    partition_cleanup(&runs->partition);
    partition_cleanup(&runs->wide_partition);
    free(runs);
}

static void cache_clear(struct gl_index_cache *cache)
{
    struct gl_index_runs *runs;
    UINT i;

    for (i = 0; i < INDEX_CACHE_BUCKETS; ++i)
        while ((runs = cache->buckets[i]))
        {
            cache->buckets[i] = runs->next;
            runs_destroy(runs);
        }
    cache->count = 0;
    cache->bytes = 0;
}

void d3d12_gl_index_cache_destroy(struct d3d12_gl_device *device)
{
    if (!device->index_cache) return;
    cache_clear(device->index_cache);
    d3d12_gl_buffer_release(device->index_cache->identity);
    free(device->index_cache);
    device->index_cache = NULL;
}

static struct gl_index_cache *cache_get(struct d3d12_gl_device *device)
{
    if (!device->index_cache) device->index_cache = calloc(1, sizeof(*device->index_cache));
    return device->index_cache;
}

static UINT key_bucket(const struct index_key *key)
{
    const UINT *words = (const UINT *)key;
    UINT hash = 2166136261u, i;

    for (i = 0; i < sizeof(*key) / sizeof(*words); ++i) hash = (hash ^ words[i]) * 16777619u;
    return (hash ^ (hash >> 15)) % INDEX_CACHE_BUCKETS;
}

static BOOL array_reserve(void **elements, UINT *capacity, UINT count, UINT size)
{
    UINT new_capacity = max(*capacity, 8);
    void *new_elements;

    if (count <= *capacity) return TRUE;
    while (new_capacity < count) new_capacity *= 2;
    if ((SIZE_T)new_capacity > ~(SIZE_T)0 / size || !(new_elements = realloc(*elements, (SIZE_T)new_capacity * size)))
        return FALSE;
    *elements = new_elements;
    *capacity = new_capacity;
    return TRUE;
}

static UINT tuple_hash(const UINT *tuple, UINT count)
{
    UINT hash = 2166136261u, i;

    for (i = 0; i < count; ++i) hash = (hash ^ tuple[i]) * 16777619u;
    return hash ^ (hash >> 15);
}

/* The number of a tuple among the different ones, ~0u without memory. */
static UINT runs_tuple(struct gl_index_runs *runs, const UINT *tuple)
{
    UINT size = runs->selector_count, i, j, *hash, new_size;

    if (runs->tuple_count * 2 >= runs->hash_size)
    {
        new_size = max(64, runs->hash_size * 2);
        if (!(hash = malloc((SIZE_T)new_size * sizeof(*hash)))) return ~0u;
        memset(hash, 0xff, (SIZE_T)new_size * sizeof(*hash));
        for (i = 0; i < runs->tuple_count; ++i)
        {
            for (j = tuple_hash(&runs->tuples[(SIZE_T)i * size], size) & (new_size - 1); hash[j] != ~0u;) j = (j + 1) & (new_size - 1);
            hash[j] = i;
        }
        free(runs->hash);
        runs->hash = hash;
        runs->hash_size = new_size;
    }
    for (j = tuple_hash(tuple, size) & (runs->hash_size - 1); runs->hash[j] != ~0u; j = (j + 1) & (runs->hash_size - 1))
        if (!memcmp(&runs->tuples[(SIZE_T)runs->hash[j] * size], tuple, size * sizeof(*tuple))) return runs->hash[j];
    if (!array_reserve((void **)&runs->tuples, &runs->tuple_capacity, runs->tuple_count + 1, size * sizeof(*tuple))) return ~0u;
    memcpy(&runs->tuples[(SIZE_T)runs->tuple_count * size], tuple, size * sizeof(*tuple));
    runs->hash[j] = runs->tuple_count;
    return runs->tuple_count++;
}

/* Adds an element to the runs: the next primitive or instance, with its tuples. */
static BOOL runs_append(struct gl_index_runs *runs, const UINT *members, UINT member_count)
{
    struct index_run *run = runs->run_count ? &runs->runs[runs->run_count - 1] : NULL;

    if (run && run->member_count == member_count
            && !memcmp(&runs->members[run->member], members, member_count * sizeof(*members)))
    {
        ++run->count;
        return TRUE;
    }
    if (!array_reserve((void **)&runs->runs, &runs->run_capacity, runs->run_count + 1, sizeof(*runs->runs))
            || !array_reserve((void **)&runs->members, &runs->member_capacity, runs->member_count + member_count,
            sizeof(*runs->members))) return FALSE;
    run = &runs->runs[runs->run_count++];
    run->first = runs->run_count > 1 ? run[-1].first + run[-1].count : 0;
    run->count = 1;
    run->member = runs->member_count;
    run->member_count = member_count;
    memcpy(&runs->members[run->member], members, member_count * sizeof(*members));
    runs->member_count += member_count;
    return TRUE;
}

/* The bytes of a vertex buffer that a draw's selectors read. */
struct stream_data
{
    UINT slot, stride;
    UINT64 base, size; /* of "data" from the view's start */
    BYTE *data;
};

/* Evaluates a program for a vertex ("first" is its element and "id" its ID, "instance" is 0) or for instance "instance" of a draw
 * whose first one has element "first" and that has the ID "id". */
static void program_evaluate(const struct index_program *program, const struct stream_data *streams, UINT stream_count,
        UINT64 first, UINT instance, UINT id, UINT *tuple)
{
    UINT i, j;

    for (i = 0; i < program->leaf_count; ++i)
    {
        const struct index_leaf *leaf = &program->leaves[i];
        const BYTE *data = NULL;
        UINT64 element = first, offset;

        if (leaf->id)
        {
            program->values[leaf->node] = id;
            continue;
        }
        /* Instance data advances every "step" instances, or never with 0. */
        if (leaf->per_instance && leaf->step) element += instance / leaf->step;
        for (j = 0; j < stream_count; ++j)
        {
            if (streams[j].slot != leaf->slot) continue;
            offset = element * streams[j].stride + leaf->offset;
            if (offset >= streams[j].base && offset - streams[j].base + leaf->format->components * leaf->format->bits / 8
                    <= streams[j].size) data = streams[j].data + (SIZE_T)(offset - streams[j].base);
            break;
        }
        program->values[leaf->node] = vertex_component(leaf->format, data, leaf->component);
    }
    vkd3d_shader_evaluate_index_nodes(program->nodes, program->node_count, program->values, 0);
    for (i = 0; i < program->selector_count; ++i) tuple[i] = program->values[program->selectors[i]];
}

/* The vertices of the primitives of a draw, as positions in its indices (or vertices). */
struct assembler
{
    D3D12_PRIMITIVE_TOPOLOGY topology;
    const BYTE *indices;
    UINT index_size, count;
    BOOL cut;
    UINT cut_value;
    /* The next position, and the positions in the current strip. */
    UINT position, strip;
};

static UINT topology_list_size(D3D12_PRIMITIVE_TOPOLOGY topology)
{
    switch (topology)
    {
        case D3D_PRIMITIVE_TOPOLOGY_POINTLIST: return 1;
        case D3D_PRIMITIVE_TOPOLOGY_LINELIST: return 2;
        case D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST: return 3;
        case D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ: return 4;
        case D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ: return 6;
        default: return 0;
    }
}

static UINT index_at(const BYTE *indices, UINT index_size, UINT position)
{
    UINT16 index16;
    UINT index;

    if (!indices) return position;
    if (index_size == 2)
    {
        memcpy(&index16, indices + (SIZE_T)position * 2, 2);
        return index16;
    }
    memcpy(&index, indices + (SIZE_T)position * 4, 4);
    return index;
}

/* The vertices of the next primitive, the leading one first; returns their number, 0 at the end. */
static UINT assembler_next(struct assembler *a, UINT vertices[3])
{
    UINT size = topology_list_size(a->topology), p = a->position, need;

    if (size)
    {
        if (a->count - p < size) return 0;
        a->position += size;
        switch (size)
        {
            case 1: vertices[0] = p; return 1;
            case 2: vertices[0] = p; vertices[1] = p + 1; return 2;
            case 3: vertices[0] = p; vertices[1] = p + 1; vertices[2] = p + 2; return 3;
            case 4: vertices[0] = p + 1; vertices[1] = p + 2; return 2;
            default: vertices[0] = p; vertices[1] = p + 2; vertices[2] = p + 4; return 3;
        }
    }
    switch (a->topology)
    {
        case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP: need = 2; break;
        case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP: need = 3; break;
        case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ: need = 4; break;
        default: return 0;
    }
    while (a->position < a->count)
    {
        p = a->position++;
        if (a->cut && index_at(a->indices, a->index_size, p) == a->cut_value)
        {
            a->strip = 0;
            continue;
        }
        if (++a->strip < need) continue;
        if (need == 4) { vertices[0] = p - 2; vertices[1] = p - 1; return 2; }
        vertices[0] = p - need + 1;
        if (need == 2) { vertices[1] = p; return 2; }
        /* Every second triangle of a strip has its last two vertices the other way round. */
        vertices[1] = a->strip & 1 ? p - 1 : p;
        vertices[2] = a->strip & 1 ? p : p - 1;
        return 3;
    }
    return 0;
}

static void assembler_init(struct assembler *a, const struct d3d12_gl_index_draw *draw,
        const struct d3d12_gl_general_pipeline *pipeline, const BYTE *indices, UINT index_size, UINT count)
{
    memset(a, 0, sizeof(*a));
    a->topology = draw->topology;
    a->indices = indices;
    a->index_size = index_size;
    a->count = count;
    a->cut = draw->indexed && pipeline->strip_cut != D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;
    /* All ones, as wined3d has it whatever the pipeline's value. */
    a->cut_value = index_size == 2 ? 0xffff : 0xffffffff;
}

static const struct gl_index_runs *sort_runs;

/* Runs by their tuples, those with the same ones in their order. The device lock guards the context. */
static int __cdecl run_compare(const void *a, const void *b)
{
    const struct index_run *x = &sort_runs->runs[*(const UINT *)a], *y = &sort_runs->runs[*(const UINT *)b];
    UINT i;

    for (i = 0; i < x->member_count && i < y->member_count; ++i)
        if (sort_runs->members[x->member + i] != sort_runs->members[y->member + i])
            return sort_runs->members[x->member + i] < sort_runs->members[y->member + i] ? -1 : 1;
    if (x->member_count != y->member_count) return x->member_count < y->member_count ? -1 : 1;
    return x < y ? -1 : x > y;
}

/* Joins the runs with the same tuples and orders the primitives ("primitives", "size" vertices each) accordingly. */
static HRESULT runs_regroup(struct gl_index_runs *runs, UINT **primitives, UINT size)
{
    UINT *order, *sorted, i, n = 0, first = 0;
    struct index_run *new_runs;
    HRESULT hr = S_OK;

    order = malloc(runs->run_count * sizeof(*order));
    sorted = malloc((SIZE_T)runs->primitive_count * size * sizeof(*sorted));
    new_runs = malloc(runs->run_count * sizeof(*new_runs));
    if (!order || !sorted || !new_runs) { hr = E_OUTOFMEMORY; goto done; }
    for (i = 0; i < runs->run_count; ++i) order[i] = i;
    sort_runs = runs;
    qsort(order, runs->run_count, sizeof(*order), run_compare);
    for (i = 0; i < runs->run_count; ++i)
    {
        const struct index_run *run = &runs->runs[order[i]];

        memcpy(&sorted[(SIZE_T)first * size], &(*primitives)[(SIZE_T)run->first * size],
                (SIZE_T)run->count * size * sizeof(*sorted));
        if (n && new_runs[n - 1].member_count == run->member_count && !memcmp(&runs->members[new_runs[n - 1].member],
                &runs->members[run->member], run->member_count * sizeof(*runs->members)))
            new_runs[n - 1].count += run->count;
        else
        {
            new_runs[n] = *run;
            new_runs[n++].first = first;
        }
        first += run->count;
    }
    free(*primitives);
    *primitives = sorted;
    sorted = NULL;
    free(runs->runs);
    runs->runs = new_runs;
    runs->run_count = runs->run_capacity = n;
    runs->reordered = TRUE;
    new_runs = NULL;
done:
    free(order);
    free(sorted);
    free(new_runs);
    return hr;
}

/* Reads the bytes of the streams a program needs: elements "first" to "last". */
static HRESULT streams_read(struct d3d12_gl_device *device, const struct index_program *program,
        const struct d3d12_gl_index_draw *draw, UINT64 first, UINT64 last, BOOL wait, struct stream_data *streams,
        UINT *stream_count, struct index_dependency *dependencies)
{
    UINT i, j, extent;
    HRESULT hr;

    *stream_count = 0;
    for (i = 0; i < program->leaf_count; ++i)
    {
        const struct index_leaf *leaf = &program->leaves[i];
        const struct gl_vertex_binding *binding;
        struct stream_data *stream;
        UINT64 end;

        if (leaf->id) continue;
        for (j = 0; j < *stream_count; ++j) if (streams[j].slot == leaf->slot) break;
        if (j < *stream_count) continue;
        stream = &streams[(*stream_count)++];
        memset(stream, 0, sizeof(*stream));
        stream->slot = leaf->slot;
        binding = &draw->vertex_buffers[leaf->slot];
        stream->stride = binding->view.StrideInBytes;
        if (!binding->reference.owner) continue;
        for (j = i, extent = 0; j < program->leaf_count; ++j)
            if (!program->leaves[j].id && program->leaves[j].slot == leaf->slot)
                extent = max(extent, program->leaves[j].offset
                        + program->leaves[j].format->components * program->leaves[j].format->bits / 8);
        stream->base = first * stream->stride;
        end = min(last * stream->stride + extent, min(binding->view.SizeInBytes, binding->reference.size));
        if (stream->base >= end) continue;
        stream->size = end - stream->base;
        if ((UINT64)(SIZE_T)stream->size != stream->size || !(stream->data = malloc((SIZE_T)stream->size)))
        {
            stream->size = 0;
            return E_OUTOFMEMORY;
        }
        if (dependencies)
        {
            dependencies[*stream_count - 1].offset = stream->base;
            dependencies[*stream_count - 1].size = stream->size;
        }
        if ((hr = buffer_fetch(device, &binding->reference, stream->base, stream->size, stream->data, wait)) != S_OK) return hr;
    }
    return S_OK;
}

static HRESULT vertex_runs_build(struct d3d12_gl_device *device, const struct d3d12_gl_general_pipeline *pipeline,
        const struct d3d12_gl_index_draw *draw, BOOL regroup, BOOL wait, struct gl_index_runs *runs)
{
    const struct index_program *program = &pipeline->index->vertex;
    struct stream_data streams[D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT];
    struct index_dependency dependencies[D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT] = {{0}};
    UINT stream_count = 0, index_size = 0, count = draw->count, i, k, n, position, vertices[3];
    UINT *tuple = NULL, *other, *primitives = NULL, primitive_capacity = 0, size = 0, members[3], member_count, member;
    BOOL whole = FALSE, keep = regroup || !topology_list_size(draw->topology);
    INT64 vertex, first = 0, last = -1;
    struct assembler assembler;
    BYTE *indices = NULL;
    UINT64 begin, end;
    HRESULT hr = S_OK;

    runs->selector_count = program->selector_count;
    for (i = 0; i < program->selector_count; ++i) whole |= program->vertex_stage[i];
    if (draw->indexed)
    {
        const struct gl_index_binding *binding = draw->index_buffer;

        index_size = binding->view.Format == DXGI_FORMAT_R16_UINT ? 2 : 4;
        begin = (UINT64)draw->start * index_size;
        end = min(begin + (UINT64)count * index_size, min(binding->view.SizeInBytes, binding->reference.size));
        if (!binding->reference.owner) end = 0;
        /* Indices outside the buffer are 0. */
        if (!(indices = calloc(max(count, 1), index_size))) return E_OUTOFMEMORY;
        if (begin < end)
        {
            runs->dependencies[0].offset = begin;
            runs->dependencies[0].size = end - begin;
            if ((hr = buffer_fetch(device, &binding->reference, begin, end - begin, indices, wait)) != S_OK) goto done;
        }
    }
    assembler_init(&assembler, draw, pipeline, indices, index_size, count);

    /* The vertices used. */
    if (!draw->indexed)
    {
        first = draw->start;
        last = (INT64)draw->start + count - 1;
    }
    else
    {
        first = MAXLONGLONG;
        for (position = 0; position < count; ++position)
        {
            UINT index = index_at(indices, index_size, position);
            if (assembler.cut && !topology_list_size(draw->topology) && index == assembler.cut_value) continue;
            vertex = (INT64)index + draw->base_vertex;
            first = min(first, vertex);
            last = max(last, vertex);
        }
        first = max(first, 0);
    }
    if (last >= first && (hr = streams_read(device, program, draw, first, last, wait, streams, &stream_count,
            dependencies)) != S_OK) goto done;
    for (i = 0; i < stream_count && i < INDEX_STREAMS; ++i)
    {
        runs->dependencies[1 + i].offset = dependencies[i].offset;
        runs->dependencies[1 + i].size = dependencies[i].size;
    }

    if (!(tuple = malloc((SIZE_T)program->selector_count * 2 * sizeof(*tuple)))) { hr = E_OUTOFMEMORY; goto done; }
    other = tuple + program->selector_count;
    while ((n = assembler_next(&assembler, vertices)))
    {
        for (k = 0, member_count = 0; k < (whole ? n : 1); ++k)
        {
            UINT index = index_at(indices, index_size, vertices[k]);

            vertex = draw->indexed ? (INT64)index + draw->base_vertex : (INT64)draw->start + index;
            /* A vertex outside the buffers has zeros. */
            program_evaluate(program, streams, vertex < 0 ? 0 : stream_count, vertex, 0, index, k ? other : tuple);
            /* The pixel shader has the leading vertex's selectors. */
            for (i = 0; k && i < program->selector_count; ++i) if (!program->vertex_stage[i]) other[i] = tuple[i];
            if (k && !memcmp(tuple, other, program->selector_count * sizeof(*tuple))) continue;
            if ((member = runs_tuple(runs, k ? other : tuple)) == ~0u) { hr = E_OUTOFMEMORY; goto done; }
            for (i = 1; i < member_count; ++i) if (members[i] == member) break;
            if (!member_count || i == member_count) members[member_count++] = member;
        }
        if (!runs_append(runs, members, member_count)) { hr = E_OUTOFMEMORY; goto done; }
        if (keep)
        {
            size = n;
            if (runs->primitive_count == primitive_capacity)
            {
                UINT *new_primitives;
                primitive_capacity = max(64, primitive_capacity * 2);
                if (!(new_primitives = realloc(primitives, (SIZE_T)primitive_capacity * n * sizeof(*primitives))))
                { hr = E_OUTOFMEMORY; goto done; }
                primitives = new_primitives;
            }
            for (k = 0; k < n; ++k)
                primitives[(SIZE_T)runs->primitive_count * n + k] = index_at(indices, index_size, vertices[k]);
        }
        ++runs->primitive_count;
    }
    runs->primitive_vertices = topology_list_size(draw->topology);
    if (keep && runs->run_count > 1)
    {
        if (regroup && FAILED(hr = runs_regroup(runs, &primitives, size))) goto done;
        runs->list_vertices = size;
        hr = d3d12_gl_buffer_create(device, runs->primitive_count * size * sizeof(*primitives), WINED3D_BIND_INDEX_BUFFER,
                primitives, &runs->indices);
        if (SUCCEEDED(hr)) runs->bytes = runs->primitive_count * size * sizeof(*primitives);
    }
    runs->bytes += sizeof(*runs) + (SIZE_T)runs->run_capacity * sizeof(*runs->runs)
            + (SIZE_T)runs->member_capacity * sizeof(*runs->members)
            + (SIZE_T)runs->tuple_capacity * runs->selector_count * sizeof(*runs->tuples);
    free(runs->hash);
    runs->hash = NULL;
    runs->hash_size = 0;
done:
    for (i = 0; i < stream_count; ++i) free(streams[i].data);
    free(primitives);
    free(indices);
    free(tuple);
    return hr;
}

/* Fills the key, and the serials of the buffers it names. FALSE if one is CPU-visible memory, which changes unseen. */
static BOOL key_init(struct d3d12_gl_device *device, const struct d3d12_gl_general_pipeline *pipeline,
        const struct d3d12_gl_index_draw *draw, BOOL regroup, struct index_key *key, struct index_dependency *dependencies)
{
    const struct index_program *program = &pipeline->index->vertex;
    UINT i, j, n = 0;

    memset(key, 0, sizeof(*key));
    key->plan = pipeline->index->id;
    key->start = draw->start;
    key->count = draw->count;
    key->base_vertex = draw->base_vertex;
    key->topology = draw->topology;
    key->strip_cut = pipeline->strip_cut;
    key->indexed = !!draw->indexed;
    key->regroup = regroup;
    if (draw->indexed)
    {
        if (!d3d12_gl_buffer_reference_identity(device, &draw->index_buffer->reference, &key->index_id,
                &dependencies[0].serial)) return FALSE;
        key->index_offset = draw->index_buffer->reference.offset;
        key->index_format = draw->index_buffer->view.Format;
        key->index_size = draw->index_buffer->view.SizeInBytes;
    }
    for (i = 0; i < program->leaf_count; ++i)
    {
        const struct gl_vertex_binding *binding;

        if (program->leaves[i].id) continue;
        for (j = 0; j < n; ++j) if (key->streams[j].slot == program->leaves[i].slot) break;
        if (j < n) continue;
        if (n == INDEX_STREAMS) return FALSE;
        binding = &draw->vertex_buffers[program->leaves[i].slot];
        key->streams[n].slot = program->leaves[i].slot;
        if (binding->reference.owner)
        {
            if (!d3d12_gl_buffer_reference_identity(device, &binding->reference, &key->streams[n].id,
                    &dependencies[1 + n].serial)) return FALSE;
            key->streams[n].offset = binding->reference.offset;
            key->streams[n].stride = binding->view.StrideInBytes;
            key->streams[n].size = binding->view.SizeInBytes;
        }
        ++n;
    }
    return TRUE;
}

/* Whether the bytes that cached runs come from are as they were. */
static BOOL runs_current(struct d3d12_gl_device *device, struct gl_index_runs *runs, const struct d3d12_gl_index_draw *draw)
{
    struct index_dependency *dependency = &runs->dependencies[0];
    UINT i;

    if (dependency->size && !d3d12_gl_buffer_reference_unchanged(device, &draw->index_buffer->reference,
            dependency->serial, dependency->offset, dependency->size, &dependency->serial)) return FALSE;
    for (i = 0; i < INDEX_STREAMS; ++i)
    {
        dependency = &runs->dependencies[1 + i];
        if (dependency->size && !d3d12_gl_buffer_reference_unchanged(device,
                &draw->vertex_buffers[runs->key.streams[i].slot].reference, dependency->serial, dependency->offset,
                dependency->size, &dependency->serial)) return FALSE;
    }
    return TRUE;
}

static HRESULT vertex_runs_get(struct d3d12_gl_device *device, const struct d3d12_gl_general_pipeline *pipeline,
        struct d3d12_gl_index_draw *draw, BOOL regroup, BOOL wait)
{
    struct index_dependency dependencies[1 + INDEX_STREAMS] = {{0}};
    struct gl_index_runs *runs, **cursor;
    struct gl_index_cache *cache = NULL;
    struct index_key key;
    BOOL cacheable;
    LONGLONG start;
    HRESULT hr;
    UINT i;

    cacheable = key_init(device, pipeline, draw, regroup, &key, dependencies) && (cache = cache_get(device));
    if (cacheable)
    {
        for (cursor = &cache->buckets[key_bucket(&key)]; (runs = *cursor); cursor = &runs->next)
            if (!memcmp(&runs->key, &key, sizeof(key))) break;
        if (runs && runs_current(device, runs, draw))
        {
            ++d3d12_gl_perf.index_hits;
            draw->vertex_runs = runs;
            draw->vertex_runs_cached = TRUE;
            return S_OK;
        }
        if (runs)
        {
            ++d3d12_gl_perf.index_stale;
            *cursor = runs->next;
            --cache->count;
            cache->bytes -= runs->bytes;
            runs_destroy(runs);
        }
    }
    start = d3d12_gl_perf_ticks();
    if (!(runs = calloc(1, sizeof(*runs)))) return E_OUTOFMEMORY;
    if ((hr = vertex_runs_build(device, pipeline, draw, regroup, wait, runs)) != S_OK)
    {
        runs_destroy(runs);
        return hr;
    }
    d3d12_gl_perf.index_build_ticks += d3d12_gl_perf_ticks() - start;
    draw->vertex_runs = runs;
    if (!cacheable)
    {
        ++d3d12_gl_perf.index_uncacheable;
        return S_OK;
    }
    ++d3d12_gl_perf.index_misses;
    runs->key = key;
    /* Reading a buffer can raise its serial: the read stores the bytes in the CPU's copy. */
    if (!key_init(device, pipeline, draw, regroup, &key, dependencies)) return S_OK;
    for (i = 0; i < ARRAY_SIZE(dependencies); ++i) runs->dependencies[i].serial = dependencies[i].serial;
    /* What doesn't fit is the draw's alone. */
    if (runs->bytes > INDEX_CACHE_BYTES) return S_OK;
    /* Dropping everything at the limits discards the runs of meshes that are gone. */
    if (cache->count >= INDEX_CACHE_LIMIT || cache->bytes + runs->bytes > INDEX_CACHE_BYTES) cache_clear(cache);
    i = key_bucket(&runs->key);
    runs->next = cache->buckets[i];
    cache->buckets[i] = runs;
    ++cache->count;
    cache->bytes += runs->bytes;
    draw->vertex_runs_cached = TRUE;
    return S_OK;
}

static HRESULT instance_runs_get(struct d3d12_gl_device *device, const struct d3d12_gl_general_pipeline *pipeline,
        struct d3d12_gl_index_draw *draw, BOOL wait)
{
    const struct index_program *program = &pipeline->index->instance;
    struct stream_data streams[D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT];
    UINT stream_count = 0, i, member, *tuple = NULL;
    struct gl_index_runs *runs;
    HRESULT hr;

    if (!(runs = calloc(1, sizeof(*runs)))) return E_OUTOFMEMORY;
    runs->selector_count = program->selector_count;
    if ((hr = streams_read(device, program, draw, draw->start_instance, (UINT64)draw->start_instance + draw->instances - 1,
            wait, streams, &stream_count, NULL)) != S_OK) goto done;
    if (!(tuple = malloc(program->selector_count * sizeof(*tuple)))) { hr = E_OUTOFMEMORY; goto done; }
    for (i = 0; i < draw->instances; ++i)
    {
        program_evaluate(program, streams, stream_count, draw->start_instance, i, i, tuple);
        if ((member = runs_tuple(runs, tuple)) == ~0u || !runs_append(runs, &member, 1)) { hr = E_OUTOFMEMORY; goto done; }
    }
    draw->instance_runs = runs;
    runs = NULL;
done:
    for (i = 0; i < stream_count; ++i) free(streams[i].data);
    free(tuple);
    runs_destroy(runs);
    return hr;
}

/* WINESKIN_D3D12_REGROUP=1 takes every draw without blending as one whose primitives' order has no effect: for telling what
 * the order costs. */
static BOOL regroup_unblended(void)
{
    static LONG state; /* 1 no, 2 yes */
    char value[8];

    if (!state) state = GetEnvironmentVariableA("WINESKIN_D3D12_REGROUP", value, sizeof(value)) == 1 && *value == '1' ? 2 : 1;
    return state == 2;
}

static BOOL order_free(const struct d3d12_gl_general_pipeline *pipeline, const struct d3d12_gl_index_draw *draw)
{
    /* Primitives in another order have other IDs. */
    if (draw->counted || pipeline->stages[D3D12_GL_STAGE_PS].offsets_system_value) return FALSE;
    return pipeline->order_free || (pipeline->unblended && regroup_unblended());
}

static HRESULT partition_get(struct d3d12_gl_device *device, const struct d3d12_gl_general_pipeline *pipeline,
        const struct d3d12_gl_index_draw *draw, struct gl_index_runs *runs, const UINT *instance_tuple);

HRESULT d3d12_gl_index_prepare(struct d3d12_gl_device *device, struct d3d12_gl_general_pipeline *pipeline,
        const struct d3d12_gl_general_root *root, const struct d3d12_gl_general_arguments *arguments,
        struct d3d12_gl_index_draw *draw, BOOL wait)
{
    struct d3d12_gl_index_plan *plan = pipeline->index;
    struct d3d12_gl_general_binding *binding;
    HRESULT hr;
    UINT i;

    if ((hr = read_constants(device, plan, root, arguments, wait)) != S_OK) return hr;
    vkd3d_shader_evaluate_index_nodes(plan->nodes, plan->node_count, plan->values, 0);
    for (i = 0; i < plan->fixed_count; ++i)
    {
        binding = &pipeline->stages[plan->fixed[i].stage].bindings[plan->fixed[i].binding];
        binding->elements[0] = d3d12_gl_general_element(binding, plan->values[binding->node]);
    }
    if (!draw || !plan->varying_count || !draw->count || !draw->instances) return S_OK;
    if (plan->vertex.selector_count
            && (hr = vertex_runs_get(device, pipeline, draw, order_free(pipeline, draw), wait)) != S_OK) return hr;
    if (plan->instance.selector_count && (hr = instance_runs_get(device, pipeline, draw, wait)) != S_OK) return hr;
    if ((pipeline->narrow || pipeline->widens) && plan->vertex.selector_count && draw->vertex_runs->run_count
            && (!draw->instance_runs || draw->instance_runs->run_count == 1))
    {
        if (FAILED(hr = partition_get(device, pipeline, draw, draw->vertex_runs, draw->instance_runs ? draw->instance_runs->tuples : NULL)))
            return hr;
        draw->narrow = pipeline->narrow && draw->vertex_runs->partition.narrow;
        draw->split = draw->vertex_runs->partition.piece_count > 1;
    }
    return S_OK;
}

void d3d12_gl_index_draw_cleanup(struct d3d12_gl_index_draw *draw)
{
    if (!draw->vertex_runs_cached) runs_destroy(draw->vertex_runs);
    runs_destroy(draw->instance_runs);
    draw->vertex_runs = draw->instance_runs = NULL;
    draw->vertex_runs_cached = draw->narrow = draw->split = FALSE;
}

/* Drawing. */

static HRESULT identity_indices(struct d3d12_gl_device *device, UINT count, struct wined3d_buffer **out)
{
    struct gl_index_cache *cache = cache_get(device);
    UINT *indices, size, i;
    HRESULT hr;

    *out = NULL;
    if (!cache) return E_OUTOFMEMORY;
    if (!cache->identity || cache->identity_count < count)
    {
        for (size = 4096; size < count && size < 0x20000000; size *= 2) {}
        size = max(size, count);
        if (!(indices = malloc((SIZE_T)size * sizeof(*indices)))) return E_OUTOFMEMORY;
        for (i = 0; i < size; ++i) indices[i] = i;
        hr = d3d12_gl_buffer_create(device, size * sizeof(*indices), WINED3D_BIND_INDEX_BUFFER, indices, out);
        free(indices);
        if (FAILED(hr)) return hr;
        d3d12_gl_buffer_release(cache->identity);
        cache->identity = *out;
        cache->identity_count = size;
    }
    *out = cache->identity;
    return S_OK;
}

/* The runs of a draw without vertex selectors: all primitives as one. */
static const struct gl_index_runs *single_run(void)
{
    static struct index_run run = {0, 1, 0, 1};
    static UINT member;
    static struct gl_index_runs runs;

    runs.run_count = runs.member_count = runs.tuple_count = runs.primitive_count = 1;
    runs.runs = &run;
    runs.members = &member;
    return &runs;
}

/* What a group's index needs for the value it has in the draw program: INDEX_NULL for no descriptor. */
static UINT group_value(const struct d3d12_gl_general_pipeline *pipeline, const struct index_group *group)
{
    const struct d3d12_gl_index_plan *plan = pipeline->index;
    UINT value = plan->values[group->node], i;

    for (i = group->first_binding; i < group->first_binding + group->binding_count; ++i)
        if (d3d12_gl_general_element(&pipeline->stages[plan->varying[i].stage].bindings[plan->varying[i].binding], value) != ~0u)
            return value;
    return INDEX_NULL;
}

/* Adds a value to the set of a group's values. FALSE if the window is full. */
static BOOL values_add(const struct index_group *group, UINT value, UINT *values, BYTE *count)
{
    UINT i;

    if (value == INDEX_NULL && group->window > 1) return TRUE;
    for (i = 0; i < *count; ++i) if (values[i] == value) return TRUE;
    if (*count == group->window) return FALSE;
    values[(*count)++] = value;
    return TRUE;
}

/* Adds what a run needs to the sets. FALSE if it doesn't fit; the sets are undefined then. With "leading" the vertices
 * other than a primitive's first one need nothing. */
static BOOL run_add(const struct d3d12_gl_index_plan *plan, const struct gl_index_runs *runs, const struct index_run *run,
        const UINT *tuple_values, BOOL leading, UINT *values, BYTE *counts)
{
    UINT g, m;

    for (m = 0; m < (leading ? 1 : run->member_count); ++m)
        for (g = 0; g < plan->group_count; ++g)
        {
            const struct index_group *group = &plan->groups[g];

            if (m && !group->whole) continue;
            if (!values_add(group, tuple_values[(SIZE_T)runs->members[run->member + m] * plan->group_count + g],
                    &values[group->first_register], &counts[g])) return FALSE;
        }
    return TRUE;
}

static void set_selectors(struct d3d12_gl_index_plan *plan, const struct index_program *program, const UINT *tuple)
{
    UINT i;

    for (i = 0; i < program->selector_count; ++i) plan->values[program->targets[i]] = tuple[i];
}

/* The pieces of the runs for the constant buffer words, and the instance selectors, that the plan's values hold: each is as many
 * runs as the windows have room for. */
static HRESULT partition_build(const struct d3d12_gl_general_pipeline *pipeline, const struct gl_index_runs *runs,
        struct index_partition *partition)
{
    struct d3d12_gl_index_plan *plan = pipeline->index;
    UINT registers = plan->register_count, groups = plan->group_count, *tuple_values, *values, *new_values, i, g, capacity;
    BYTE *counts, *new_counts;
    HRESULT hr = E_OUTOFMEMORY;
    BOOL leading;

    tuple_values = malloc((SIZE_T)runs->tuple_count * groups * sizeof(*tuple_values));
    values = malloc(registers * sizeof(*values));
    counts = malloc(groups);
    if (!tuple_values || !values || !counts || !(partition->narrow_values = realloc(partition->narrow_values,
            max(groups, 1) * sizeof(*partition->narrow_values)))) goto done;
    for (i = 0; i < runs->tuple_count; ++i)
    {
        if (runs->selector_count) set_selectors(plan, &plan->vertex, &runs->tuples[(SIZE_T)i * runs->selector_count]);
        vkd3d_shader_evaluate_index_nodes(plan->nodes, plan->node_count, plan->values, VKD3D_SHADER_INDEX_NODE_FLAG_INPUTS);
        for (g = 0; g < groups; ++g) tuple_values[(SIZE_T)i * groups + g] = group_value(pipeline, &plan->groups[g]);
    }

    partition->piece_count = 0;
    partition->mixed = FALSE;
    partition->narrow = TRUE;
    for (i = 0; i < runs->run_count && partition->narrow; ++i)
    {
        const struct index_run *run = &runs->runs[i];
        UINT m;

        for (m = 0; m < run->member_count; ++m)
            for (g = 0; g < groups; ++g)
            {
                UINT value = tuple_values[(SIZE_T)runs->members[run->member + m] * groups + g];

                if (m && !plan->groups[g].whole) continue;
                if (!i && !m) partition->narrow_values[g] = value;
                else if (partition->narrow_values[g] != value) partition->narrow = FALSE;
            }
    }
    for (i = 0; i < runs->run_count; ++i)
    {
        const struct index_run *run = &runs->runs[i];
        UINT last = partition->piece_count - 1;

        if (partition->piece_count)
        {
            memcpy(values, &partition->values[(SIZE_T)last * registers], registers * sizeof(*values));
            memcpy(counts, &partition->counts[(SIZE_T)last * groups], groups);
            if (run_add(plan, runs, run, tuple_values, FALSE, values, counts))
            {
                memcpy(&partition->values[(SIZE_T)last * registers], values, registers * sizeof(*values));
                memcpy(&partition->counts[(SIZE_T)last * groups], counts, groups);
                partition->pieces[last].count += run->count;
                continue;
            }
        }
        memset(values, 0, registers * sizeof(*values));
        memset(counts, 0, groups);
        if ((leading = !run_add(plan, runs, run, tuple_values, FALSE, values, counts)))
        {
            partition->mixed = TRUE;
            memset(counts, 0, groups);
            run_add(plan, runs, run, tuple_values, TRUE, values, counts);
        }
        if (partition->piece_count == partition->piece_capacity)
        {
            capacity = max(1, partition->piece_capacity * 2);
            if (!(new_values = realloc(partition->values, (SIZE_T)capacity * registers * sizeof(*values)))) goto done;
            partition->values = new_values;
            if (!(new_counts = realloc(partition->counts, (SIZE_T)capacity * groups))) goto done;
            partition->counts = new_counts;
            if (!array_reserve((void **)&partition->pieces, &partition->piece_capacity, capacity, sizeof(*partition->pieces)))
                goto done;
            partition->piece_capacity = capacity;
        }
        last = partition->piece_count++;
        partition->pieces[last].first = run->first;
        partition->pieces[last].count = run->count;
        memcpy(&partition->values[(SIZE_T)last * registers], values, registers * sizeof(*values));
        memcpy(&partition->counts[(SIZE_T)last * groups], counts, groups);
    }
    ++d3d12_gl_perf.index_partitions;
    hr = S_OK;
done:
    free(tuple_values);
    free(values);
    free(counts);
    return hr;
}

static SIZE_T partition_bytes(const struct d3d12_gl_index_plan *plan, const struct index_partition *partition)
{
    return (SIZE_T)partition->piece_capacity * (sizeof(*partition->pieces) + plan->register_count * sizeof(*partition->values)
            + plan->group_count) + (plan->constant_count + plan->instance.selector_count) * sizeof(*partition->key);
}

/* The partition that the runs have, or a new one if the words it comes from have changed. */
static HRESULT partition_get(struct d3d12_gl_device *device, const struct d3d12_gl_general_pipeline *pipeline,
        const struct d3d12_gl_index_draw *draw, struct gl_index_runs *runs, const UINT *instance_tuple)
{
    struct d3d12_gl_index_plan *plan = pipeline->index;
    struct index_partition *partition = runs_partition(runs, plan);
    UINT count = plan->constant_count + plan->instance.selector_count, i;
    SIZE_T bytes = partition_bytes(plan, partition);
    BOOL valid = !!partition->key;
    HRESULT hr;

    if (!partition->key && !(partition->key = malloc(max(count, 1) * sizeof(*partition->key)))) return E_OUTOFMEMORY;
    for (i = 0; i < count; ++i)
    {
        UINT value = i < plan->constant_count ? plan->values[plan->constants[i].node] : instance_tuple[i - plan->constant_count];

        if (valid && partition->key[i] == value) continue;
        valid = FALSE;
        partition->key[i] = value;
    }
    if (valid) return S_OK;
    if (instance_tuple) set_selectors(plan, &plan->instance, instance_tuple);
    if (FAILED(hr = partition_build(pipeline, runs, partition)))
    {
        partition_cleanup(partition);
        return hr;
    }
    if (draw->vertex_runs_cached && runs == draw->vertex_runs)
    {
        if (runs->bytes == 0) runs->bytes = sizeof(*runs);
        runs->bytes += partition_bytes(plan, partition) - bytes;
        device->index_cache->bytes += partition_bytes(plan, partition) - bytes;
    }
    return S_OK;
}

struct emission
{
    struct d3d12_gl_device *device;
    struct d3d12_gl_general_pipeline *pipeline;
    const struct d3d12_gl_general_root *root;
    const struct d3d12_gl_general_arguments *arguments;
    struct d3d12_gl_index_draw *draw;
    struct gl_view *const *rtvs, *dsv;
    UINT rtv_count;
    const struct gl_index_runs *runs;
    BOOL have_bound;
    /* An index buffer made here is set, with "vertices" for each primitive: the runs' one ("list") or 0, 1, 2... */
    BOOL own_indices, list;
    UINT vertices;
    enum wined3d_format_id saved_format;
    struct wined3d_buffer *saved_indices;
    UINT saved_offset;
    UINT pieces;
};

/* Sets the index buffer that parts of the draw need, if they need one. */
static HRESULT emission_split(struct emission *e)
{
    static const D3D12_PRIMITIVE_TOPOLOGY lists[] = {D3D_PRIMITIVE_TOPOLOGY_POINTLIST, D3D_PRIMITIVE_TOPOLOGY_LINELIST,
            D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST};
    struct wined3d_buffer *indices = e->runs->indices;
    HRESULT hr;

    if (e->own_indices) return S_OK;
    if (!indices && (e->draw->indexed || !e->pipeline->vertex_id)) return S_OK;
    if (!indices && FAILED(hr = identity_indices(e->device, e->draw->count, &indices))) return hr;
    if ((e->saved_indices = wined3d_device_context_get_index_buffer(e->device->wined3d_context, &e->saved_format,
            &e->saved_offset)))
        wined3d_buffer_incref(e->saved_indices);
    d3d12_gl_set_index_buffer(e->device, indices, DXGI_FORMAT_R32_UINT, 0);
    e->own_indices = TRUE;
    if ((e->list = !!e->runs->indices))
    {
        e->vertices = e->runs->list_vertices;
        d3d12_gl_set_topology(e->device, lists[e->runs->list_vertices - 1]);
        d3d12_gl_set_strip_cut(e->device, D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED);
    }
    return S_OK;
}

static void emission_end(struct emission *e)
{
    if (!e->own_indices) return;
    wined3d_device_context_set_index_buffer(e->device->wined3d_context, e->saved_indices, e->saved_format, e->saved_offset);
    if (e->saved_indices) wined3d_buffer_decref(e->saved_indices);
    if (!e->list) return;
    d3d12_gl_set_topology(e->device, e->draw->topology);
    d3d12_gl_set_strip_cut(e->device, e->pipeline->strip_cut);
}

/* Puts the values that a piece needs into the registers: those that are there stay, and the others replace the ones used
 * longest ago. The registers a draw hasn't used are the last of a window, so that a key left there comes after the right one. */
static HRESULT registers_set(struct emission *e, const UINT *values, const BYTE *counts)
{
    struct d3d12_gl_index_plan *plan = e->pipeline->index;
    UINT g, i, j, b, best;
    HRESULT hr;

    for (g = 0; g < plan->group_count; ++g)
    {
        const struct index_group *group = &plan->groups[g];
        UINT *registers = &plan->registers[group->first_register], *used = &plan->used[group->first_register];
        UINT missing = 0;

        for (i = 0; i < counts[g]; ++i)
        {
            for (j = 0; j < group->window; ++j) if (used[j] && registers[j] == values[group->first_register + i]) break;
            if (j < group->window) used[j] = e->pieces;
            else missing |= 1u << i;
        }
        for (i = 0; i < counts[g]; ++i)
        {
            UINT value = values[group->first_register + i];

            if (!(missing & (1u << i))) continue;
            for (j = 1, best = 0; j < group->window; ++j) if (used[j] < used[best]) best = j;
            registers[best] = value;
            used[best] = e->pieces;
            if (group->window > 1) d3d12_gl_general_set_key(e->pipeline, group->stage, group->key + best, value);
            for (b = group->first_binding; b < group->first_binding + group->binding_count; ++b)
            {
                struct d3d12_gl_general_binding *binding
                        = &e->pipeline->stages[plan->varying[b].stage].bindings[plan->varying[b].binding];

                binding->elements[best] = value == INDEX_NULL ? ~0u : d3d12_gl_general_element(binding, value);
                if (!e->have_bound || plan->bind_all) continue;
                ++d3d12_gl_perf.index_rebinds;
                if (FAILED(hr = d3d12_gl_general_bind_element(e->device, e->root, e->arguments, e->pipeline, group->stage,
                        binding, best))) return hr;
            }
        }
    }
    return S_OK;
}

/* Draws primitives "first" to "first + count - 1" of some instances. */
static HRESULT emit_piece(struct emission *e, UINT first, UINT count, UINT first_instance, UINT instances, const UINT *values,
        const BYTE *counts)
{
    const struct d3d12_gl_index_draw *draw = e->draw;
    struct d3d12_gl_index_plan *plan = e->pipeline->index;
    struct d3d12_gl_general_writes writes;
    UINT start, vertex_count, start_instance = draw->start_instance + first_instance;
    HRESULT hr;

    if ((count != e->runs->primitive_count || e->runs->reordered) && FAILED(hr = emission_split(e))) return hr;
    ++e->pieces;
    if (FAILED(hr = registers_set(e, values, counts))) return hr;
    memset(&writes, 0, sizeof(writes));
    if (!e->have_bound || plan->bind_all)
    {
        if (FAILED(hr = d3d12_gl_general_bind_resources(e->device, e->pipeline, e->root, e->arguments, e->rtvs, e->rtv_count,
                e->dsv, &writes))) return hr;
        e->have_bound = TRUE;
    }
    d3d12_gl_general_set_offsets(e->device, e->pipeline, first_instance, first);
    start = first * e->vertices;
    vertex_count = count * e->vertices;
    if (count == e->runs->primitive_count && !e->list)
    {
        /* All of it, with the vertices a partial primitive has at its end, and strips as they are. */
        start = 0;
        vertex_count = draw->count;
    }
    ++d3d12_gl_perf.native_draws;
    d3d12_gl_perf.native_elements += (UINT64)vertex_count * instances;
    if (e->own_indices)
        d3d12_gl_draw_indexed(e->device, vertex_count, instances, start,
                draw->indexed ? draw->base_vertex : (INT)draw->start, start_instance);
    else if (draw->indexed)
        d3d12_gl_draw_indexed(e->device, vertex_count, instances, draw->start + start,
                draw->base_vertex, start_instance);
    else
        d3d12_gl_draw(e->device, vertex_count, instances, draw->start + start, start_instance);
    d3d12_gl_general_writes_finish(e->device, &writes);
    return S_OK;
}

HRESULT d3d12_gl_index_draw_narrow(struct d3d12_gl_device *device, struct d3d12_gl_general_pipeline *pipeline,
        const struct d3d12_gl_general_root *root, const struct d3d12_gl_general_arguments *arguments,
        struct d3d12_gl_index_draw *draw, struct gl_view *const *rtvs, UINT rtv_count, struct gl_view *dsv)
{
    const struct index_partition *partition = &draw->vertex_runs->partition;
    struct d3d12_gl_general_pipeline *narrow = pipeline->narrow;
    const struct d3d12_gl_index_plan *plan = pipeline->index;
    struct d3d12_gl_general_writes writes;
    struct d3d12_gl_general_binding *binding;
    UINT g, b, i;
    HRESULT hr;

    /* The plans of both forms are made from the same scans: their nodes have the same numbers, and the varying bindings of a
     * node are the group's there too. */
    for (i = 0; i < narrow->index->fixed_count; ++i)
    {
        binding = &narrow->stages[narrow->index->fixed[i].stage].bindings[narrow->index->fixed[i].binding];
        binding->elements[0] = d3d12_gl_general_element(binding, plan->values[binding->node]);
    }
    for (b = 0; b < narrow->index->varying_count; ++b)
    {
        binding = &narrow->stages[narrow->index->varying[b].stage].bindings[narrow->index->varying[b].binding];
        for (g = 0; g < plan->group_count; ++g)
            if (plan->groups[g].stage == narrow->index->varying[b].stage && plan->groups[g].node == binding->node) break;
        binding->elements[0] = g == plan->group_count || partition->narrow_values[g] == INDEX_NULL ? ~0u
                : d3d12_gl_general_element(binding, partition->narrow_values[g]);
    }
    if (FAILED(hr = d3d12_gl_general_bind_resources(device, narrow, root, arguments, rtvs, rtv_count, dsv, &writes))) return hr;
    d3d12_gl_general_set_offsets(device, narrow, 0, 0);
    ++d3d12_gl_perf.index_draws;
    ++d3d12_gl_perf.index_pieces;
    ++d3d12_gl_perf.index_narrow_draws;
    ++d3d12_gl_perf.native_draws;
    d3d12_gl_perf.native_elements += (UINT64)draw->count * draw->instances;
    if (draw->indexed) d3d12_gl_draw_indexed(device, draw->count, draw->instances, draw->start,
            draw->base_vertex, draw->start_instance);
    else d3d12_gl_draw(device, draw->count, draw->instances, draw->start, draw->start_instance);
    d3d12_gl_general_writes_finish(device, &writes);
    return S_OK;
}

HRESULT d3d12_gl_index_draw(struct d3d12_gl_device *device, struct d3d12_gl_general_pipeline *pipeline,
        const struct d3d12_gl_general_root *root, const struct d3d12_gl_general_arguments *arguments,
        struct d3d12_gl_index_draw *draw, struct gl_view *const *rtvs, UINT rtv_count, struct gl_view *dsv)
{
    struct gl_index_runs *instance_runs = draw->instance_runs, *runs = draw->vertex_runs, single;
    struct emission e = {device, pipeline, root, arguments, draw, rtvs, dsv, rtv_count};
    struct d3d12_gl_index_plan *plan = pipeline->index;
    UINT i, g, p, first_instance = 0, instance, n, pending_first = 0, pending_count = 0, *pending = plan->set_values;
    BOOL free_order = order_free(pipeline, draw);
    const struct index_partition *partition;
    BYTE *pending_counts = plan->set_counts, *counts = plan->set_counts + plan->group_count;
    static BOOL warned;
    HRESULT hr = S_OK;

    ++d3d12_gl_perf.index_draws;
    if (!draw->count || !draw->instances || (runs && !runs->run_count)) return S_OK;
    if (!runs)
    {
        single = *single_run();
        runs = &single;
    }
    e.runs = runs;
    e.vertices = runs == &single ? draw->count : runs->primitive_vertices;
    memset(plan->used, 0, plan->register_count * sizeof(*plan->used));
    for (g = 0; g < plan->group_count; ++g)
        for (p = plan->groups[g].first_binding; p < plan->groups[g].first_binding + plan->groups[g].binding_count; ++p)
            memset(pipeline->stages[plan->varying[p].stage].bindings[plan->varying[p].binding].elements, 0xff,
                    sizeof(pipeline->stages[0].bindings[0].elements));

    for (i = 0; i < (instance_runs ? instance_runs->run_count : 1) && SUCCEEDED(hr); ++i, first_instance += n)
    {
        const UINT *tuple = instance_runs
                ? &instance_runs->tuples[(SIZE_T)instance_runs->members[instance_runs->runs[i].member] * instance_runs->selector_count]
                : NULL;

        n = instance_runs ? instance_runs->runs[i].count : draw->instances;
        if (FAILED(hr = partition_get(device, pipeline, draw, runs, tuple))) break;
        partition = runs_partition(runs, plan);
        if (partition->mixed && !warned)
        {
            warned = TRUE;
            FIXME("A vertex shader's descriptor index has more values inside a primitive than its window of registers; "
                    "the first vertex gives it.\n");
        }
        /* The instances whose values fit into the windows together are one draw. */
        if (partition->piece_count == 1)
        {
            UINT *values = pending + plan->register_count;
            BOOL fits = TRUE;

            memcpy(values, pending, plan->register_count * sizeof(*values));
            memcpy(counts, pending_counts, plan->group_count);
            for (g = 0; g < plan->group_count && pending_count && fits; ++g)
                for (p = 0; p < partition->counts[g] && fits; ++p)
                    fits = values_add(&plan->groups[g], partition->values[plan->groups[g].first_register + p],
                            &values[plan->groups[g].first_register], &counts[g]);
            if (pending_count && fits)
            {
                memcpy(pending, values, plan->register_count * sizeof(*values));
                memcpy(pending_counts, counts, plan->group_count);
                pending_count += n;
                continue;
            }
            if (pending_count) hr = emit_piece(&e, 0, runs->primitive_count, pending_first, pending_count, pending, pending_counts);
            memcpy(pending, partition->values, plan->register_count * sizeof(*pending));
            memcpy(pending_counts, partition->counts, plan->group_count);
            pending_first = first_instance;
            pending_count = n;
            continue;
        }
        if (pending_count) hr = emit_piece(&e, 0, runs->primitive_count, pending_first, pending_count, pending, pending_counts);
        pending_count = 0;
        if (n > 1 && !free_order) ++d3d12_gl_perf.index_instance_loops;
        for (instance = 0; instance < n && SUCCEEDED(hr); instance += free_order ? n : 1)
            for (p = 0; p < partition->piece_count && SUCCEEDED(hr); ++p)
                hr = emit_piece(&e, partition->pieces[p].first, partition->pieces[p].count, first_instance + instance,
                        free_order ? n : 1, &partition->values[(SIZE_T)p * plan->register_count],
                        &partition->counts[(SIZE_T)p * plan->group_count]);
    }
    if (pending_count && SUCCEEDED(hr))
        hr = emit_piece(&e, 0, runs->primitive_count, pending_first, pending_count, pending, pending_counts);
    emission_end(&e);
    if (runs == &single)
    {
        partition_cleanup(&single.partition);
        partition_cleanup(&single.wide_partition);
    }

    if (runs->reordered) ++d3d12_gl_perf.index_regrouped;
    d3d12_gl_perf.index_pieces += e.pieces;
    if (e.pieces > 1) ++d3d12_gl_perf.index_split_draws;
    if (e.pieces > d3d12_gl_perf.index_worst_pieces)
    {
        d3d12_gl_perf.index_worst_pieces = e.pieces;
        d3d12_gl_perf.index_worst_primitives = runs->primitive_count;
    }
    return hr;
}

HRESULT d3d12_gl_index_draw_wide(struct d3d12_gl_device *device, struct d3d12_gl_general_pipeline *pipeline,
        const struct d3d12_gl_general_root *root, const struct d3d12_gl_general_arguments *arguments,
        struct d3d12_gl_index_draw *draw, struct gl_view *const *rtvs, UINT rtv_count, struct gl_view *dsv)
{
    struct d3d12_gl_general_pipeline *wide = pipeline->wide;
    const struct d3d12_gl_index_plan *plan = pipeline->index;
    struct d3d12_gl_general_binding *binding;
    UINT i;

    /* The plans of both forms are made from the same scans (d3d12_gl_index_plan_widen() checks what is used here): the
     * values the pipeline's plan has for the draw are the wide one's, and so are the runs. */
    memcpy(wide->index->values, plan->values, plan->node_count * sizeof(*plan->values));
    for (i = 0; i < wide->index->fixed_count; ++i)
    {
        binding = &wide->stages[wide->index->fixed[i].stage].bindings[wide->index->fixed[i].binding];
        binding->elements[0] = d3d12_gl_general_element(binding, plan->values[binding->node]);
    }
    return d3d12_gl_index_draw(device, wide, root, arguments, draw, rtvs, rtv_count, dsv);
}
