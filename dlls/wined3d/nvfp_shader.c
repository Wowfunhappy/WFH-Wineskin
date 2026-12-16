/*
 * WINESKIN: a translator from wined3d's shader instruction stream to NVIDIA
 * NV_gpu_program5 program text (fragment programs, "!!NVfp5.0 ...", and the
 * bodies of the other graphics stages' programs, "!!NVvp5.0 ...",
 * "!!NVtcp5.0 ...", "!!NVtep5.0 ...", "!!NVgp5.0 ..."), for macOS 10.9,
 * where OpenGL 4.1 has no image load/store but the NVIDIA GL driver's internal
 * assembler accepts LOAD/STORE/ATOM on global GPU addresses (nv_fastpath.c).
 *
 * The sentinel splice (glsl_shader.c, nv_fastpath.c) carries a pixel shader's
 * returnless buffer stores and atomics to that assembler by marking fragment
 * outputs in wined3d's normal GLSL. It cannot carry an operation whose result
 * the shader reads back (imm_atomic_*, compare-exchange, unordered-access-view
 * counters), because the splice performs the memory operation only at the end
 * of the generated program. For those a whole fragment program is produced from
 * the shader bytecode here instead, and substituted for the driver's program.
 *
 * The instruction forms used are the ones the driver's own compiler emits.
 * In particular: source swizzles
 * have one or four components and are positional (destination component c
 * reads source swizzle component c), as in the shader bytecode; set-on-compare
 * opcodes give all-ones/zero for integer types and 1.0/0.0 for float; the
 * transcendental opcodes take a scalar operand; LOAD.U32 and ATOM return their
 * scalar in the .x of their result, so each lands in NVT8.x and is moved to
 * the component it is for.
 *
 * A pixel shader's output register is result_color<n>, the name the driver's
 * compiler declares for the same output; another stage's is a temporary its
 * caller's epilogue copies to the stage's outputs (wined3d_nvfp_generate_body()).
 * The other bindings are tokens: an input
 * register is @NVFPIN<register>@, a constant buffer's vec4
 * @NVFPCB<slot>_<vec4 offset>@ and a view's base @NVFPUAV<view>@ (a counter's
 * @NVFPCTR<view>@), a view's buffer texture @NVFPVIEWTEX<view>@, a texture
 * the body samples @NVFPTEX<sampler bind index>@ (nvfp_texture()), another
 * uniform of wined3d's GLSL @NVFPUNI:<name>@, and
 * "@NVFPRESIDENCY@" stands for the fetches that keep the views resident
 * (nvfp_residency()). The program link resolves them (glsl_shader.c) to what the
 * driver's program names them, and the assembler hook (nv_fastpath.c,
 * nvfp_resolve_body()) checks each against that program's declarations. The
 * caller gets the list of what the body reads (struct wined3d_nvfp_uses).
 *
 * A hull shader's program runs once for each output control point, as
 * wined3d's GLSL does: the control-point phase in every invocation, then the
 * fork and join phases (each instance of a phase in turn, the phase's
 * instructions repeated with its instance id), in the first invocation only,
 * so that their memory accesses happen once for each patch as Direct3D runs
 * them (nvfp_generate_hull()). The phases read the input and output control
 * points and the patch constants from temporary arrays, which a computed index
 * reaches.
 *
 * A shader that uses an instruction, register or modifier the translator does
 * not cover leaves generation unfinished: the caller then keeps the sentinel
 * splice or the storeless GLSL path, so the translator is used only where it fully
 * applies.
 *
 * This library is free software; you can redistribute it and/or modify it under
 * the terms of the GNU Lesser General Public License as published by the Free
 * Software Foundation; either version 2.1 of the License, or (at your option)
 * any later version.
 *
 * This library is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
 * FOR A PARTICULAR PURPOSE.  See the GNU Lesser General Public License for more
 * details.
 *
 * You should have received a copy of the GNU Lesser General Public License
 * along with this library; if not, write to the Free Software Foundation, Inc.,
 * 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#include "wined3d_private.h"
#include "wined3d_gl.h"

WINE_DEFAULT_DEBUG_CHANNEL(d3d_nvfp);

#define NVFP_SCRATCH_MAX 9
#define NVFP_REL_MAX 4
#define NVFP_IDXTEMP_MAX 1024
#define NVFP_ICB_MAX 1024

/* The part of a hull shader being translated. */
enum nvfp_hs_phase
{
    NVFP_HS_NONE,
    NVFP_HS_CONTROL_POINT,
    NVFP_HS_PATCH,
};

struct nvfp_ctx
{
    struct wined3d_string_buffer *buffer;    /* the instruction body being built */
    const struct wined3d_shader *shader;
    const struct wined3d_shader_reg_maps *reg_maps;
    enum wined3d_shader_type type;           /* the stage the body is for */
    uint32_t output_mask;                    /* NVO registers written (stages other than the pixel stage) */
    struct wined3d_nvfp_uses *uses;          /* what the body reads */
    unsigned int temp_count;                 /* R registers in use */
    unsigned int scratch_count;              /* NVT registers in use */
    bool uses_cc;                            /* RC/HC are written */
    bool uses_address;                       /* the 64-bit address temporary NVA is used */
    bool ended;                              /* the final ret was seen */
    bool failed;                             /* an unhandled construct was hit */
    bool float_imm;                          /* immediates are operands of a float opcode */
    unsigned int rel_count;                  /* NVX address registers the current instruction uses */
    unsigned int rel_max;                    /* NVX address registers in use */
    enum nvfp_hs_phase hs_phase;             /* a hull shader's phase being translated */
    unsigned int hs_input_count;             /* a hull shader's input control points */
    unsigned int hs_output_count;            /* its output control points */
    unsigned int hs_patch_count;             /* its patch constant registers, NVQ[] */
    uint32_t idxtemp_mask;                   /* indexable temporaries x<n>, NVIX<n>[], in use */
    unsigned int if_depth;                   /* if blocks the current instruction is in */
    unsigned int loop_depth;                 /* loops the current instruction is in */
    bool uses_icb_float, uses_icb_uint;      /* the immediate constant buffer is read as NVICBF[], NVICBU[] */
    const struct wined3d_nvfp_samplers *samplers; /* how the variant reads its samplers, or NULL */
};

static void nvfp_fail(struct nvfp_ctx *ctx, const char *what)
{
    if (!ctx->failed)
        TRACE("nvfp: not translated, %s.\n", what);
    ctx->failed = true;
}

/* Appends a formatted line, growing the buffer as shader_addline() does. */
static void WINAPIV nvfp_line(struct nvfp_ctx *ctx, const char *fmt, ...)
{
    va_list args;
    int rc;

    for (;;)
    {
        va_start(args, fmt);
        rc = shader_vaddline(ctx->buffer, fmt, args);
        va_end(args);
        if (!rc)
            return;
        if (!string_buffer_resize(ctx->buffer, rc))
        {
            nvfp_fail(ctx, "out of memory");
            return;
        }
    }
}

/* A scratch register, NVT<n>, for expansions that must not write their
 * destination before all sources are read. */
static unsigned int nvfp_scratch(struct nvfp_ctx *ctx, unsigned int n)
{
    if (n >= NVFP_SCRATCH_MAX)
    {
        nvfp_fail(ctx, "too many scratch registers");
        return 0;
    }
    if (n + 1 > ctx->scratch_count)
        ctx->scratch_count = n + 1;
    return n;
}

/* ------------------------------------------------------------------ */
/* Operands.                                                          */
/* ------------------------------------------------------------------ */

static const char nvfp_comp[4] = {'x', 'y', 'z', 'w'};

static unsigned int nvfp_swizzle_component(uint32_t swizzle, unsigned int idx)
{
    return (swizzle >> (2 * idx)) & 0x3;
}

static void nvfp_use_cb(struct nvfp_ctx *ctx, unsigned int slot, unsigned int offset)
{
    struct wined3d_nvfp_uses *uses = ctx->uses;
    unsigned int i;

    for (i = 0; i < uses->cb_count; ++i)
        if (uses->cb[i].slot == slot && uses->cb[i].offset == offset)
            return;
    if (uses->cb_count == ARRAY_SIZE(uses->cb) || slot > 0xffff || offset > 0xffff)
    {
        nvfp_fail(ctx, "too many constant-buffer vectors");
        return;
    }
    uses->cb[uses->cb_count].slot = slot;
    uses->cb[uses->cb_count].offset = offset;
    ++uses->cb_count;
}

static void nvfp_src_scalar(struct nvfp_ctx *ctx, char *out, size_t size,
        const struct wined3d_shader_src_param *src, unsigned int c);

/* An index into one of the arrays of "count" registers (a hull shader's
 * control points and patch constants, indexable temporaries): the offset, or
 * for a computed index the address register NVX<n>, set to the address plus
 * the offset and clamped to the array, so that an index outside it reads or
 * writes its last element. */
static void nvfp_array_index(struct nvfp_ctx *ctx, char *out, size_t size,
        const struct wined3d_shader_register_index *idx, unsigned int count)
{
    char addr[96];
    unsigned int n;

    if (!idx->rel_addr)
    {
        if (idx->offset >= count)
            nvfp_fail(ctx, "register index outside its array");
        snprintf(out, size, "%u", idx->offset < count ? idx->offset : 0);
        return;
    }
    if (ctx->rel_count >= NVFP_REL_MAX)
    {
        nvfp_fail(ctx, "too many computed register indices");
        snprintf(out, size, "0");
        return;
    }
    n = ctx->rel_count++;
    if (ctx->rel_count > ctx->rel_max)
        ctx->rel_max = ctx->rel_count;
    nvfp_src_scalar(ctx, addr, sizeof(addr), idx->rel_addr, 0);
    nvfp_line(ctx, "ADD.S NVX%u.x, %s, {%u, 0, 0, 0}.x;\n", n, addr, idx->offset);
    nvfp_line(ctx, "MIN.U NVX%u.x, NVX%u.x, {%u, 0, 0, 0}.x;\n", n, n, count - 1);
    snprintf(out, size, "NVX%u.x", n);
}

/* Register idx[1] of control point idx[0] of a hull shader, an element of
 * "array"<register> (NVCP for the input control points, NVOCP for the output
 * control points) of "count" control points; "mask" gets the register. */
static void nvfp_hs_control_point(struct nvfp_ctx *ctx, char *out, size_t size,
        const struct wined3d_shader_register *reg, const char *array, unsigned int count, uint32_t *mask)
{
    char index[16];

    if (reg->idx[1].rel_addr || reg->idx[1].offset >= 32 || !count)
    {
        nvfp_fail(ctx, "hull shader control point register");
        snprintf(out, size, "R0");
        return;
    }
    nvfp_array_index(ctx, index, sizeof(index), &reg->idx[0], count);
    *mask |= 1u << reg->idx[1].offset;
    snprintf(out, size, "%s%u[%s]", array, reg->idx[1].offset, index);
}

/* The size of indexable temporary x<idx>, or 0 for one the shader doesn't
 * declare. A hull shader's phases share one declaration of each. */
static unsigned int nvfp_idxtemp_size(const struct nvfp_ctx *ctx, unsigned int idx)
{
    const struct wined3d_shader_indexable_temp *t;

    LIST_FOR_EACH_ENTRY(t, &ctx->reg_maps->indexable_temps, struct wined3d_shader_indexable_temp, entry)
    {
        if (t->register_idx == idx)
            return t->register_size;
    }
    return 0;
}

/* The register a source or destination names, with no swizzle or mask. */
static void nvfp_register(struct nvfp_ctx *ctx, char *out, size_t size,
        const struct wined3d_shader_register *reg)
{
    switch (reg->type)
    {
        case WINED3DSPR_TEMP:
            snprintf(out, size, "R%u", reg->idx[0].offset);
            if (reg->idx[0].offset + 1 > ctx->temp_count)
                ctx->temp_count = reg->idx[0].offset + 1;
            break;

        /* Indexable temporary x<n>[i], an element of the temporary array
         * NVIX<n>[] (declared by wined3d_nvfp_generate_body()). macOS 10.9's
         * NVIDIA driver builds the fragment and tessellation control programs
         * of GLSL that indexes such an array in a loop without the assembler
         * the hook replaces (nv_fastpath.c), so a translation of a pixel or
         * hull shader with one never runs, and a hull shader's carrier, which
         * fetches from the views' buffer textures, makes its draws never
         * complete. Those shaders keep the storeless path. */
        case WINED3DSPR_IDXTEMP:
        {
            unsigned int count = 0;
            char index[16];

            if (ctx->type == WINED3D_SHADER_TYPE_PIXEL || ctx->type == WINED3D_SHADER_TYPE_HULL)
            {
                nvfp_fail(ctx, "indexable temporary in a pixel or hull shader");
                snprintf(out, size, "R0");
                break;
            }
            if (reg->idx[0].rel_addr || reg->idx[0].offset >= 32
                    || !(count = nvfp_idxtemp_size(ctx, reg->idx[0].offset)) || count > NVFP_IDXTEMP_MAX)
            {
                nvfp_fail(ctx, "indexable temporary");
                snprintf(out, size, "R0");
                break;
            }
            nvfp_array_index(ctx, index, sizeof(index), &reg->idx[1], count);
            ctx->idxtemp_mask |= 1u << reg->idx[0].offset;
            snprintf(out, size, "NVIX%u[%s]", reg->idx[0].offset, index);
            break;
        }

        case WINED3DSPR_CONSTBUFFER:
            if (reg->idx[0].rel_addr || reg->idx[1].rel_addr)
            {
                nvfp_fail(ctx, "relative constant-buffer address");
                snprintf(out, size, "R0");
                break;
            }
            nvfp_use_cb(ctx, reg->idx[0].offset, reg->idx[1].offset);
            snprintf(out, size, "@NVFPCB%u_%u@", reg->idx[0].offset, reg->idx[1].offset);
            break;

        case WINED3DSPR_INPUT:
        case WINED3DSPR_INCONTROLPOINT:
            /* A hull shader's input control point, NVCP<register>[control
             * point], filled at the program's start (nvfp_generate_hull()). */
            if (ctx->type == WINED3D_SHADER_TYPE_HULL)
            {
                nvfp_hs_control_point(ctx, out, size, reg, "NVCP", ctx->hs_input_count, &ctx->uses->input_mask);
                break;
            }
            /* A geometry shader's input is register idx[1] of vertex idx[0],
             * @NVFPGSIN<vertex>_<register>@, which the hook resolves; a domain
             * shader's control point input the same. */
            if (ctx->type == WINED3D_SHADER_TYPE_GEOMETRY || ctx->type == WINED3D_SHADER_TYPE_DOMAIN)
            {
                if (reg->idx[0].rel_addr || reg->idx[1].rel_addr || reg->idx[0].offset >= 32
                        || reg->idx[1].offset >= 32)
                {
                    nvfp_fail(ctx, "relative input address");
                    snprintf(out, size, "R0");
                    break;
                }
                ctx->uses->input_mask |= 1u << reg->idx[1].offset;
                snprintf(out, size, "@NVFPGSIN%u_%u@", reg->idx[0].offset, reg->idx[1].offset);
                break;
            }
            if (reg->idx[0].rel_addr || reg->idx[0].offset >= 32 || reg->type != WINED3DSPR_INPUT)
            {
                nvfp_fail(ctx, "relative input address");
                snprintf(out, size, "R0");
                break;
            }
            ctx->uses->input_mask |= 1u << reg->idx[0].offset;
            snprintf(out, size, "@NVFPIN%u@", reg->idx[0].offset);
            break;

        /* A hull shader's output control point, NVOCP<register>[control
         * point], which its patch phases read (nvfp_generate_hull()). */
        case WINED3DSPR_OUTCONTROLPOINT:
            if (ctx->type != WINED3D_SHADER_TYPE_HULL || ctx->hs_phase != NVFP_HS_PATCH)
            {
                nvfp_fail(ctx, "output control point outside a hull shader's patch phases");
                snprintf(out, size, "R0");
                break;
            }
            nvfp_hs_control_point(ctx, out, size, reg, "NVOCP", ctx->hs_output_count, &ctx->uses->output_cp_mask);
            break;

        /* A domain shader's patch constant register r is the temporary NVPC<r>
         * its caller's prologue fills, and its domain location the program's
         * tessellation coordinate. A hull shader's join phase reads the patch
         * constants its fork phases wrote, NVQ[r]. */
        case WINED3DSPR_PATCHCONST:
            if (ctx->type == WINED3D_SHADER_TYPE_HULL && ctx->hs_phase == NVFP_HS_PATCH)
            {
                char index[16];

                nvfp_array_index(ctx, index, sizeof(index), &reg->idx[0], ctx->hs_patch_count);
                snprintf(out, size, "NVQ[%s]", index);
                break;
            }
            if (ctx->type != WINED3D_SHADER_TYPE_DOMAIN || reg->idx[0].rel_addr || reg->idx[0].offset >= 32)
            {
                nvfp_fail(ctx, "patch constant outside the domain stage");
                snprintf(out, size, "R0");
                break;
            }
            ctx->uses->patch_constant_mask |= 1u << reg->idx[0].offset;
            snprintf(out, size, "NVPC%u", reg->idx[0].offset);
            break;
        case WINED3DSPR_TESSCOORD:
            if (ctx->type != WINED3D_SHADER_TYPE_DOMAIN)
            {
                nvfp_fail(ctx, "domain location outside the domain stage");
                snprintf(out, size, "R0");
                break;
            }
            ctx->uses->domain_location = true;
            snprintf(out, size, "vertex.tesscoord");
            break;

        /* A hull shader's output control point id is the program's
         * invocation, and a phase's instance id the temporary NVF, which each
         * instance of the phase sets (nvfp_generate_hull()); scalars. */
        case WINED3DSPR_OUTPOINTID:
            if (ctx->type != WINED3D_SHADER_TYPE_HULL || ctx->hs_phase != NVFP_HS_CONTROL_POINT)
            {
                nvfp_fail(ctx, "output control point id outside a hull shader's control point phase");
                snprintf(out, size, "R0");
                break;
            }
            ctx->uses->invocation_id = true;
            snprintf(out, size, "primitive.invocation");
            break;
        case WINED3DSPR_FORKINSTID:
        case WINED3DSPR_JOININSTID:
            if (ctx->type != WINED3D_SHADER_TYPE_HULL || ctx->hs_phase != NVFP_HS_PATCH)
            {
                nvfp_fail(ctx, "phase instance id outside a hull shader's patch phases");
                snprintf(out, size, "R0");
                break;
            }
            snprintf(out, size, "NVF");
            break;

        /* A geometry shader's primitive and instance ids are scalars, as is a
         * hull or domain shader's primitive id. */
        case WINED3DSPR_PRIMID:
        case WINED3DSPR_GSINSTID:
            if (ctx->type != WINED3D_SHADER_TYPE_GEOMETRY
                    && !((ctx->type == WINED3D_SHADER_TYPE_DOMAIN || ctx->type == WINED3D_SHADER_TYPE_HULL)
                    && reg->type == WINED3DSPR_PRIMID))
            {
                nvfp_fail(ctx, "primitive or instance id outside the geometry, hull and domain stages");
                snprintf(out, size, "R0");
                break;
            }
            if (reg->type == WINED3DSPR_PRIMID)
                ctx->uses->primitive_id = true;
            else
                ctx->uses->invocation_id = true;
            snprintf(out, size, reg->type == WINED3DSPR_PRIMID ? "primitive.id" : "primitive.invocation");
            break;

        /* The immediate constant buffer: constant arrays of the program
         * (wined3d_nvfp_generate_body()), NVICBF[] of its values as floats
         * for a float opcode's operands and NVICBU[] of their bits for the
         * others, as the assembler types each array; a computed index is
         * clamped to it (nvfp_array_index()). */
        case WINED3DSPR_IMMCONSTBUFFER:
        {
            const struct wined3d_shader_immediate_constant_buffer *icb = ctx->reg_maps->icb;
            char index[16];

            if (!icb || !icb->vec4_count || icb->vec4_count > NVFP_ICB_MAX || reg->idx[1].rel_addr)
            {
                nvfp_fail(ctx, "immediate constant buffer");
                snprintf(out, size, "R0");
                break;
            }
            nvfp_array_index(ctx, index, sizeof(index), &reg->idx[0], icb->vec4_count);
            if (ctx->float_imm)
                ctx->uses_icb_float = true;
            else
                ctx->uses_icb_uint = true;
            snprintf(out, size, "%s[%s]", ctx->float_imm ? "NVICBF" : "NVICBU", index);
            break;
        }

        /* The input coverage, @NVFPCOVERAGE@: the caller gives the
         * program's sample mask, or at a forced sample count the coverage
         * of its pattern (glsl_shader.c, shader_glsl_nvfp_translate()). */
        case WINED3DSPR_COVERAGE:
            if (ctx->type != WINED3D_SHADER_TYPE_PIXEL)
                nvfp_fail(ctx, "coverage outside the pixel stage");
            snprintf(out, size, "@NVFPCOVERAGE@");
            break;

        case WINED3DSPR_OUTPUT:
        case WINED3DSPR_COLOROUT:
        {
            /* A render-target output is result.color[n], aliased result_color<n>
             * in the declarations the driver generated and the hook keeps, n
             * being the target the output signature gives the register (the
             * location of wined3d's color_out<n>). Another stage's output
             * register r is the temporary NVO<r>, which the epilogue the
             * caller substitutes for @NVFPEPILOGUE@ (at the shader's ret)
             * writes to the stage's outputs. A hull shader's patch phases
             * write the patch constants, NVQ[r]. */
            const struct wined3d_shader_signature *signature = &ctx->shader->output_signature;
            unsigned int i, target = ~0u;

            if (ctx->type == WINED3D_SHADER_TYPE_HULL && ctx->hs_phase == NVFP_HS_PATCH)
            {
                char index[16];

                nvfp_array_index(ctx, index, sizeof(index), &reg->idx[0], ctx->hs_patch_count);
                snprintf(out, size, "NVQ[%s]", index);
                break;
            }

            if (reg->idx[0].rel_addr)
            {
                nvfp_fail(ctx, "relative output address");
                snprintf(out, size, "R0");
                break;
            }
            if (ctx->type != WINED3D_SHADER_TYPE_PIXEL)
            {
                if (reg->idx[0].offset >= 32)
                {
                    nvfp_fail(ctx, "output register beyond 31");
                    snprintf(out, size, "R0");
                    break;
                }
                ctx->output_mask |= 1u << reg->idx[0].offset;
                snprintf(out, size, "NVO%u", reg->idx[0].offset);
                break;
            }
            if (!signature->element_count)
                target = reg->idx[0].offset;
            for (i = 0; i < signature->element_count; ++i)
                if (signature->elements[i].register_idx == reg->idx[0].offset && !signature->elements[i].sysval_semantic)
                    target = signature->elements[i].semantic_idx;
            if (target >= 8)
            {
                nvfp_fail(ctx, "output without a render target");
                snprintf(out, size, "R0");
                break;
            }
            snprintf(out, size, "result_color%u", target);
            break;
        }

        case WINED3DSPR_IMMCONST:
        {
            unsigned int v[4], i, count = reg->immconst_type == WINED3D_IMMCONST_SCALAR ? 1 : 4;

            for (i = 0; i < 4; ++i)
                v[i] = reg->u.immconst_data[i < count ? i : 0];
            /* The assembler reads an immediate as a number of the opcode's
             * type: an operand of a float opcode is written as the float its
             * bits are (nine significant digits give the same float back), and
             * one of an integer opcode as its bits. A float with no decimal
             * form (NaN, infinity) is not translated. */
            if (ctx->float_imm)
            {
                float f[4];

                memcpy(f, v, sizeof(f));
                for (i = 0; i < 4; ++i)
                    if (!isfinite(f[i]))
                        nvfp_fail(ctx, "non-finite float immediate");
                snprintf(out, size, "{%.9g, %.9g, %.9g, %.9g}", f[0], f[1], f[2], f[3]);
            }
            else
            {
                snprintf(out, size, "{%#x, %#x, %#x, %#x}", v[0], v[1], v[2], v[3]);
            }
            break;
        }

        default:
        {
            char what[48];

            snprintf(what, sizeof(what), "register type %#x", reg->type);
            nvfp_fail(ctx, what);
            snprintf(out, size, "R0");
            break;
        }
    }
}

static bool nvfp_same_register(const struct wined3d_shader_register *a, const struct wined3d_shader_register *b)
{
    return a->type == b->type && a->idx[0].offset == b->idx[0].offset && a->idx[1].offset == b->idx[1].offset;
}

/* Whether a register is a scalar binding (or the scalar temporary NVF). */
static bool nvfp_scalar_register(enum wined3d_shader_register_type type)
{
    return type == WINED3DSPR_PRIMID || type == WINED3DSPR_GSINSTID || type == WINED3DSPR_OUTPOINTID
            || type == WINED3DSPR_FORKINSTID || type == WINED3DSPR_JOININSTID;
}

/* Wraps a register with a source modifier. The modifier applies in the type of
 * the instruction that reads it: float negate/abs for .F, two's complement for
 * .S/.U. */
static void nvfp_modified(struct nvfp_ctx *ctx, char *out, size_t size, const char *reg,
        const char *swizzle, enum wined3d_shader_src_modifier modifier)
{
    switch (modifier)
    {
        case WINED3DSPSM_NONE:   snprintf(out, size, "%s%s", reg, swizzle); break;
        case WINED3DSPSM_NEG:    snprintf(out, size, "-%s%s", reg, swizzle); break;
        case WINED3DSPSM_ABS:    snprintf(out, size, "|%s%s|", reg, swizzle); break;
        case WINED3DSPSM_ABSNEG: snprintf(out, size, "-|%s%s|", reg, swizzle); break;
        default:
            nvfp_fail(ctx, "source modifier");
            snprintf(out, size, "%s%s", reg, swizzle);
            break;
    }
}

/* A source operand as a positional four-component swizzle (omitted when it is
 * the identity). */
static void nvfp_src(struct nvfp_ctx *ctx, char *out, size_t size, const struct wined3d_shader_src_param *src)
{
    char reg[96], swizzle[8] = "";
    unsigned int i;

    nvfp_register(ctx, reg, sizeof(reg), &src->reg);
    /* A scalar binding is read through its .x in every component. */
    if (nvfp_scalar_register(src->reg.type))
        strcpy(swizzle, ".x");
    else if (src->reg.type != WINED3DSPR_IMMCONST && src->swizzle != WINED3DSP_NOSWIZZLE)
    {
        swizzle[0] = '.';
        for (i = 0; i < 4; ++i)
            swizzle[i + 1] = nvfp_comp[nvfp_swizzle_component(src->swizzle, i)];
        swizzle[5] = 0;
    }
    nvfp_modified(ctx, out, size, reg, swizzle, src->modifiers);
}

/* A source operand reduced to the one component destination component c
 * reads, for scalar opcodes and conditions. */
static void nvfp_src_scalar(struct nvfp_ctx *ctx, char *out, size_t size,
        const struct wined3d_shader_src_param *src, unsigned int c)
{
    char reg[96], swizzle[3];

    nvfp_register(ctx, reg, sizeof(reg), &src->reg);
    swizzle[0] = '.';
    swizzle[1] = nvfp_comp[src->reg.type == WINED3DSPR_IMMCONST ? c
            : nvfp_scalar_register(src->reg.type) ? 0
            : nvfp_swizzle_component(src->swizzle, c)];
    swizzle[2] = 0;
    nvfp_modified(ctx, out, size, reg, swizzle, src->modifiers);
}

static void nvfp_write_mask(char *out, uint32_t mask)
{
    unsigned int i, n = 0;

    if ((mask & WINED3DSP_WRITEMASK_ALL) == WINED3DSP_WRITEMASK_ALL || !mask)
    {
        out[0] = 0;
        return;
    }
    out[n++] = '.';
    for (i = 0; i < 4; ++i)
        if (mask & (WINED3DSP_WRITEMASK_0 << i))
            out[n++] = nvfp_comp[i];
    out[n] = 0;
}

/* A destination operand with its write mask. */
static void nvfp_dst(struct nvfp_ctx *ctx, char *out, size_t size, const struct wined3d_shader_dst_param *dst)
{
    char reg[96], mask[8];

    if (dst->reg.type == WINED3DSPR_IMMCONST || dst->reg.type == WINED3DSPR_CONSTBUFFER
            || dst->reg.type == WINED3DSPR_INPUT)
        nvfp_fail(ctx, "destination register type");
    if (dst->shift)
        nvfp_fail(ctx, "destination shift");
    nvfp_register(ctx, reg, sizeof(reg), &dst->reg);
    nvfp_write_mask(mask, dst->write_mask);
    snprintf(out, size, "%s%s", reg, mask);
}

/* The opcode with its data type and, for a float result, the saturate
 * modifier; ".SAT" on an integer result is not covered. */
static void nvfp_opcode(struct nvfp_ctx *ctx, char *out, size_t size, const char *op, const char *type,
        const struct wined3d_shader_dst_param *dst)
{
    bool sat = dst && (dst->modifiers & WINED3DSPDM_SATURATE);

    if (dst && (dst->modifiers & ~(WINED3DSPDM_SATURATE | WINED3DSPDM_PARTIALPRECISION)))
        nvfp_fail(ctx, "destination modifier");
    if (sat && strcmp(type, "F"))
        nvfp_fail(ctx, "saturate on an integer result");
    snprintf(out, size, "%s.%s%s", op, type, sat ? ".SAT" : "");
}

/* ------------------------------------------------------------------ */
/* Instruction forms.                                                 */
/* ------------------------------------------------------------------ */

/* "OP.T dst, src0[, src1[, src2]]" with positional swizzles. */
static void nvfp_vector(struct nvfp_ctx *ctx, const struct wined3d_shader_instruction *ins,
        const char *op, const char *type, unsigned int dst_idx, unsigned int src_count)
{
    char opcode[32], dst[128], s[3][128];
    unsigned int i;

    if (ins->dst_count <= dst_idx || ins->src_count < src_count || src_count > 3)
    {
        nvfp_fail(ctx, "operand count");
        return;
    }
    if (ins->dst[dst_idx].reg.type == WINED3DSPR_NULL)
        return;
    nvfp_opcode(ctx, opcode, sizeof(opcode), op, type, &ins->dst[dst_idx]);
    nvfp_dst(ctx, dst, sizeof(dst), &ins->dst[dst_idx]);
    ctx->float_imm = !strcmp(type, "F");
    for (i = 0; i < src_count; ++i)
        nvfp_src(ctx, s[i], sizeof(s[i]), &ins->src[i]);
    ctx->float_imm = false;
    switch (src_count)
    {
        case 1: nvfp_line(ctx, "%s %s, %s;\n", opcode, dst, s[0]); break;
        case 2: nvfp_line(ctx, "%s %s, %s, %s;\n", opcode, dst, s[0], s[1]); break;
        case 3: nvfp_line(ctx, "%s %s, %s, %s, %s;\n", opcode, dst, s[0], s[1], s[2]); break;
    }
}

/* ineg: the source in two's complement negation, the negate modifier of an
 * integer instruction, combined with the source's own modifier. */
static void nvfp_negate(struct nvfp_ctx *ctx, const struct wined3d_shader_instruction *ins)
{
    static const enum wined3d_shader_src_modifier negated[] =
    {
        [WINED3DSPSM_NONE] = WINED3DSPSM_NEG,
        [WINED3DSPSM_NEG] = WINED3DSPSM_NONE,
        [WINED3DSPSM_ABS] = WINED3DSPSM_ABSNEG,
        [WINED3DSPSM_ABSNEG] = WINED3DSPSM_ABS,
    };
    struct wined3d_shader_instruction neg = *ins;
    struct wined3d_shader_src_param src;

    if (ins->src_count < 1 || (ins->src[0].modifiers != WINED3DSPSM_NONE && ins->src[0].modifiers != WINED3DSPSM_NEG
            && ins->src[0].modifiers != WINED3DSPSM_ABS && ins->src[0].modifiers != WINED3DSPSM_ABSNEG))
    {
        nvfp_fail(ctx, "ineg operand");
        return;
    }
    src = ins->src[0];
    src.modifiers = negated[src.modifiers];
    neg.src = &src;
    nvfp_vector(ctx, &neg, "MOV", "S", 0, 1);
}

/* A scalar opcode (RCP, RSQ, EX2, LG2, SIN, COS) applied per destination
 * component. When the destination is also the source, the results are
 * gathered in a scratch register first. */
static void nvfp_scalar(struct nvfp_ctx *ctx, const struct wined3d_shader_instruction *ins,
        const char *op, unsigned int dst_idx)
{
    const struct wined3d_shader_dst_param *d = &ins->dst[dst_idx];
    char opcode[32], dreg[96], dst[128], s[128], mask[8];
    bool alias;
    unsigned int c;

    if (ins->dst_count <= dst_idx || ins->src_count < 1)
    {
        nvfp_fail(ctx, "operand count");
        return;
    }
    if (d->reg.type == WINED3DSPR_NULL)
        return;
    nvfp_opcode(ctx, opcode, sizeof(opcode), op, "F", d);
    alias = nvfp_same_register(&d->reg, &ins->src[0].reg);
    if (alias)
        snprintf(dreg, sizeof(dreg), "NVT%u", nvfp_scratch(ctx, 0));
    else
        nvfp_register(ctx, dreg, sizeof(dreg), &d->reg);
    for (c = 0; c < 4; ++c)
    {
        if (!(d->write_mask & (WINED3DSP_WRITEMASK_0 << c)))
            continue;
        ctx->float_imm = true;
        nvfp_src_scalar(ctx, s, sizeof(s), &ins->src[0], c);
        ctx->float_imm = false;
        nvfp_line(ctx, "%s %s.%c, %s;\n", opcode, dreg, nvfp_comp[c], s);
    }
    if (alias)
    {
        nvfp_dst(ctx, dst, sizeof(dst), d);
        nvfp_write_mask(mask, d->write_mask);
        nvfp_line(ctx, "MOV.U %s, %s;\n", dst, dreg);
    }
}

/* sqrt, per destination component: the reciprocal of the reciprocal square root, as the driver's compiler
 * forms GLSL's sqrt() (0 and infinity come back as themselves), and NaN for a negative operand, which RSQ
 * takes the absolute value of (0 when saturated). The results are gathered in a scratch register, as
 * nvfp_scalar() does. */
static void nvfp_sqrt(struct nvfp_ctx *ctx, const struct wined3d_shader_instruction *ins)
{
    const struct wined3d_shader_dst_param *d = &ins->dst[0];
    char opcode[32], dst[128], s[128];
    unsigned int c, t = nvfp_scratch(ctx, 0);

    if (ins->dst_count < 1 || ins->src_count < 1)
    {
        nvfp_fail(ctx, "operand count");
        return;
    }
    if (d->reg.type == WINED3DSPR_NULL)
        return;
    nvfp_opcode(ctx, opcode, sizeof(opcode), "RCP", "F", d);
    ctx->uses_cc = true;
    for (c = 0; c < 4; ++c)
    {
        if (!(d->write_mask & (WINED3DSP_WRITEMASK_0 << c)))
            continue;
        ctx->float_imm = true;
        nvfp_src_scalar(ctx, s, sizeof(s), &ins->src[0], c);
        ctx->float_imm = false;
        nvfp_line(ctx, "RSQ.F NVT%u.%c, %s;\n", t, nvfp_comp[c], s);
        nvfp_line(ctx, "%s NVT%u.%c, NVT%u.%c;\n", opcode, t, nvfp_comp[c], t, nvfp_comp[c]);
        nvfp_line(ctx, "MOV.F.CC RC.x, %s;\nMOV.U NVT%u.%c(LT.x), {%s, 0, 0, 0}.x;\n", s, t, nvfp_comp[c],
                d->modifiers & WINED3DSPDM_SATURATE ? "0" : "0x7fc00000");
    }
    nvfp_dst(ctx, dst, sizeof(dst), d);
    nvfp_line(ctx, "MOV.U %s, NVT%u;\n", dst, t);
}

/* bfi, ubfe and ibfe, per destination component, with shifts and masks, as the driver's compiler forms GLSL's
 * bitfieldInsert() and bitfieldExtract(): each component has its own width and offset, of which the low five
 * bits count, and a field that would pass bit 31 ends there, as in Direct3D. A component's result goes to
 * NVT0, its working values are NVT1; NVT0 goes to the destination after every operand is read. */
static void nvfp_bitfield(struct nvfp_ctx *ctx, const struct wined3d_shader_instruction *ins)
{
    const struct wined3d_shader_dst_param *d = &ins->dst[0];
    unsigned int c, t = nvfp_scratch(ctx, 0), u = nvfp_scratch(ctx, 1);
    bool insert = ins->handler_idx == WINED3DSIH_BFI;
    char dst[128], w[128], o[128], v[128], b[128];

    if (ins->dst_count < 1 || ins->src_count < (insert ? 4u : 3u))
    {
        nvfp_fail(ctx, "operand count");
        return;
    }
    if (d->reg.type == WINED3DSPR_NULL)
        return;
    if (d->modifiers)
    {
        nvfp_fail(ctx, "bitfield destination modifier");
        return;
    }
    for (c = 0; c < 4; ++c)
    {
        char comp = nvfp_comp[c];

        if (!(d->write_mask & (WINED3DSP_WRITEMASK_0 << c)))
            continue;
        nvfp_src_scalar(ctx, w, sizeof(w), &ins->src[0], c);
        nvfp_src_scalar(ctx, o, sizeof(o), &ins->src[1], c);
        nvfp_src_scalar(ctx, v, sizeof(v), &ins->src[2], c);
        /* NVT1.x: the width that fits, NVT1.y: the offset, NVT1.z: 32 - the offset. */
        nvfp_line(ctx, "AND.U NVT%u.x, %s, {31, 0, 0, 0}.x;\nAND.U NVT%u.y, %s, {31, 0, 0, 0}.x;\n"
                "ADD.S NVT%u.z, {32, 0, 0, 0}.x, -NVT%u.y;\nMIN.U NVT%u.x, NVT%u.x, NVT%u.z;\n",
                u, w, u, o, u, u, u, u, u);
        switch (ins->handler_idx)
        {
            case WINED3DSIH_BFI:
                nvfp_src_scalar(ctx, b, sizeof(b), &ins->src[3], c);
                nvfp_line(ctx, "SHL.U NVT%u.z, {1, 0, 0, 0}.x, NVT%u.x;\nADD.U NVT%u.z, NVT%u.z, {4294967295, 0, 0, 0}.x;\n"
                        "SHL.U NVT%u.z, NVT%u.z, NVT%u.y;\nSHL.U NVT%u.w, %s, NVT%u.y;\nAND.U NVT%u.w, NVT%u.w, NVT%u.z;\n"
                        "NOT.U NVT%u.z, NVT%u.z;\nAND.U NVT%u.z, %s, NVT%u.z;\nOR.U NVT%u.%c, NVT%u.w, NVT%u.z;\n",
                        u, u, u, u, u, u, u, u, v, u, u, u, u, u, u, u, b, u, t, comp, u, u);
                break;

            case WINED3DSIH_UBFE:
                nvfp_line(ctx, "SHL.U NVT%u.z, {1, 0, 0, 0}.x, NVT%u.x;\nADD.U NVT%u.z, NVT%u.z, {4294967295, 0, 0, 0}.x;\n"
                        "SHR.U NVT%u.w, %s, NVT%u.y;\nAND.U NVT%u.%c, NVT%u.w, NVT%u.z;\n",
                        u, u, u, u, u, v, u, t, comp, u, u);
                break;

            default: /* IBFE: the field shifted to the top, then down with its sign; nothing for a width of 0. */
                nvfp_line(ctx, "ADD.S NVT%u.z, NVT%u.z, -NVT%u.x;\nSHL.U NVT%u.w, %s, NVT%u.z;\n"
                        "ADD.S NVT%u.z, {32, 0, 0, 0}.x, -NVT%u.x;\nMIN.U NVT%u.z, NVT%u.z, {31, 0, 0, 0}.x;\n"
                        "SHR.S NVT%u.w, NVT%u.w, NVT%u.z;\nSNE.U NVT%u.z, NVT%u.x, {0, 0, 0, 0}.x;\n"
                        "AND.U NVT%u.%c, NVT%u.w, NVT%u.z;\n",
                        u, u, u, u, v, u, u, u, u, u, u, u, u, u, u, t, comp, u, u);
                break;
        }
    }
    nvfp_dst(ctx, dst, sizeof(dst), d);
    nvfp_line(ctx, "MOV.U %s, NVT%u;\n", dst, t);
}

/* firstbit_hi and firstbit_shi: the bit index from the top, as wined3d's GLSL forms it from findMSB(), the
 * driver's BTFM: 31 - the index from the bottom, or ~0u where there is none (BTFM's -1 gives 32, which the
 * second term turns into ~0u). */
static void nvfp_firstbit_hi(struct nvfp_ctx *ctx, const struct wined3d_shader_instruction *ins, const char *type)
{
    const struct wined3d_shader_dst_param *d = &ins->dst[0];
    unsigned int t = nvfp_scratch(ctx, 0), u = nvfp_scratch(ctx, 1);
    char dst[128], s[128];

    if (ins->dst_count < 1 || ins->src_count < 1)
    {
        nvfp_fail(ctx, "operand count");
        return;
    }
    if (d->reg.type == WINED3DSPR_NULL)
        return;
    if (d->modifiers)
    {
        nvfp_fail(ctx, "firstbit destination modifier");
        return;
    }
    nvfp_src(ctx, s, sizeof(s), &ins->src[0]);
    nvfp_line(ctx, "BTFM.%s NVT%u, %s;\nADD.S NVT%u, {31, 31, 31, 31}, -NVT%u;\n", type, t, s, t, t);
    nvfp_line(ctx, "SHR.U NVT%u.x, NVT%u.x, {5, 0, 0, 0}.x;\nSHR.U NVT%u.y, NVT%u.y, {5, 0, 0, 0}.x;\n"
            "SHR.U NVT%u.z, NVT%u.z, {5, 0, 0, 0}.x;\nSHR.U NVT%u.w, NVT%u.w, {5, 0, 0, 0}.x;\n",
            u, t, u, t, u, t, u, t);
    nvfp_line(ctx, "MOV.S NVT%u, -NVT%u;\nOR.U NVT%u, NVT%u, NVT%u;\n", u, u, t, t, u);
    nvfp_dst(ctx, dst, sizeof(dst), d);
    nvfp_line(ctx, "MOV.U %s, NVT%u;\n", dst, t);
}

/* DIV and MOD divide a vector by a scalar operand, so the shader bytecode's
 * componentwise division is done one destination component at a time:
 * ops[i] for destination i (udiv: the quotient in dst[0], the remainder in
 * dst[1]). The results are gathered in scratch registers NVT<i> and moved to
 * the destinations after every operand is read, since a destination may be
 * an operand. */
static void nvfp_divide(struct nvfp_ctx *ctx, const struct wined3d_shader_instruction *ins,
        const char *const *ops, const char *type, unsigned int dst_count)
{
    char opcode[32], dst[128], a[128], b[128];
    unsigned int i, c;

    if (ins->dst_count < dst_count || ins->src_count < 2)
    {
        nvfp_fail(ctx, "operand count");
        return;
    }
    for (i = 0; i < dst_count; ++i)
    {
        const struct wined3d_shader_dst_param *d = &ins->dst[i];

        if (d->reg.type == WINED3DSPR_NULL)
            continue;
        nvfp_scratch(ctx, i);
        nvfp_opcode(ctx, opcode, sizeof(opcode), ops[i], type, d);
        for (c = 0; c < 4; ++c)
        {
            if (!(d->write_mask & (WINED3DSP_WRITEMASK_0 << c)))
                continue;
            ctx->float_imm = !strcmp(type, "F");
            nvfp_src_scalar(ctx, a, sizeof(a), &ins->src[0], c);
            nvfp_src_scalar(ctx, b, sizeof(b), &ins->src[1], c);
            ctx->float_imm = false;
            nvfp_line(ctx, "%s NVT%u.%c, %s, %s;\n", opcode, i, nvfp_comp[c], a, b);
        }
    }
    for (i = 0; i < dst_count; ++i)
    {
        if (ins->dst[i].reg.type == WINED3DSPR_NULL)
            continue;
        nvfp_dst(ctx, dst, sizeof(dst), &ins->dst[i]);
        nvfp_line(ctx, "MOV.U %s, NVT%u;\n", dst, i);
    }
}

/* A comparison: the set-on-compare opcodes give all-ones/zero for integer
 * types, which is the shader bytecode's result; for float they give 1.0/0.0,
 * which "TRUNC.S d, -d" turns into -1/0. */
static void nvfp_compare(struct nvfp_ctx *ctx, const struct wined3d_shader_instruction *ins,
        const char *op, const char *type)
{
    char dst[128], reg[96], mask[8];

    nvfp_vector(ctx, ins, op, type, 0, 2);
    if (strcmp(type, "F") || ins->dst[0].reg.type == WINED3DSPR_NULL)
        return;
    nvfp_register(ctx, reg, sizeof(reg), &ins->dst[0].reg);
    nvfp_write_mask(mask, ins->dst[0].write_mask);
    snprintf(dst, sizeof(dst), "%s%s", reg, mask);
    nvfp_line(ctx, "TRUNC.S %s, -%s;\n", dst, reg);
}

/* A shift: the shader bytecode uses the low five bits of each component's
 * count; the NV shifts take a scalar count and do not mask it, so each
 * destination component is shifted on its own, by its count masked first (at
 * translation time for an immediate), into a scratch register that goes to
 * the destination after every operand is read. */
static void nvfp_shift(struct nvfp_ctx *ctx, const struct wined3d_shader_instruction *ins,
        const char *op, const char *type)
{
    char opcode[32], dst[128], value[128], count[128], raw[128];
    const struct wined3d_shader_src_param *n = &ins->src[1];
    unsigned int c, v[4], t = nvfp_scratch(ctx, 0), u = nvfp_scratch(ctx, 1);

    if (ins->dst[0].reg.type == WINED3DSPR_NULL)
        return;
    nvfp_opcode(ctx, opcode, sizeof(opcode), op, type, &ins->dst[0]);
    if (n->reg.type == WINED3DSPR_IMMCONST)
    {
        unsigned int i, k = n->reg.immconst_type == WINED3D_IMMCONST_SCALAR ? 1 : 4;

        if (n->modifiers != WINED3DSPSM_NONE)
        {
            nvfp_fail(ctx, "modified shift count");
            return;
        }
        for (i = 0; i < 4; ++i)
            v[i] = n->reg.u.immconst_data[i < k ? i : 0] & 0x1f;
    }
    else
    {
        nvfp_src(ctx, raw, sizeof(raw), n);
        nvfp_line(ctx, "AND.U NVT%u, %s, {31, 31, 31, 31};\n", u, raw);
    }
    for (c = 0; c < 4; ++c)
    {
        if (!(ins->dst[0].write_mask & (WINED3DSP_WRITEMASK_0 << c)))
            continue;
        if (n->reg.type == WINED3DSPR_IMMCONST)
            snprintf(count, sizeof(count), "{%u, 0, 0, 0}.x", v[c]);
        else
            snprintf(count, sizeof(count), "NVT%u.%c", u, nvfp_comp[c]);
        nvfp_src_scalar(ctx, value, sizeof(value), &ins->src[0], c);
        nvfp_line(ctx, "%s NVT%u.%c, %s, %s;\n", opcode, t, nvfp_comp[c], value, count);
    }
    nvfp_dst(ctx, dst, sizeof(dst), &ins->dst[0]);
    nvfp_line(ctx, "MOV.U %s, NVT%u;\n", dst, t);
}

/* movc: per component, src1 where src0 is non-zero, else src2. The condition
 * goes to the condition-code register, the selection to a scratch register
 * (so any operand may alias the destination), then to the destination. */
static void nvfp_movc(struct nvfp_ctx *ctx, const struct wined3d_shader_instruction *ins)
{
    char dst[128], c[128], a[128], b[128];
    unsigned int t = nvfp_scratch(ctx, 0);

    if (ins->dst[0].reg.type == WINED3DSPR_NULL)
        return;
    if (ins->dst[0].modifiers)
    {
        nvfp_fail(ctx, "movc destination modifier");
        return;
    }
    nvfp_src(ctx, c, sizeof(c), &ins->src[0]);
    nvfp_src(ctx, a, sizeof(a), &ins->src[1]);
    nvfp_src(ctx, b, sizeof(b), &ins->src[2]);
    nvfp_dst(ctx, dst, sizeof(dst), &ins->dst[0]);
    ctx->uses_cc = true;
    nvfp_line(ctx, "MOV.U.CC RC, %s;\n", c);
    nvfp_line(ctx, "MOV.U NVT%u, %s;\n", t, a);
    nvfp_line(ctx, "MOV.U NVT%u(EQ), %s;\n", t, b);
    nvfp_line(ctx, "MOV.U %s, NVT%u;\n", dst, t);
}

/* f32tof16 and f16tof32, per destination component: a half in the low 16 bits of a word, packed and unpacked
 * by PK2H and UP2H, as the packed formats are (nvfp_packed_formats[]). */
static void nvfp_half(struct nvfp_ctx *ctx, const struct wined3d_shader_instruction *ins, bool pack)
{
    const struct wined3d_shader_dst_param *d = &ins->dst[0];
    unsigned int c, t = nvfp_scratch(ctx, 0), u = nvfp_scratch(ctx, 1);
    char dst[128], s[128];

    if (ins->dst_count < 1 || ins->src_count < 1 || d->modifiers)
    {
        nvfp_fail(ctx, "half conversion operands");
        return;
    }
    if (d->reg.type == WINED3DSPR_NULL)
        return;
    for (c = 0; c < 4; ++c)
    {
        if (!(d->write_mask & (WINED3DSP_WRITEMASK_0 << c)))
            continue;
        ctx->float_imm = pack;
        nvfp_src_scalar(ctx, s, sizeof(s), &ins->src[0], c);
        ctx->float_imm = false;
        if (pack)
            nvfp_line(ctx, "PK2H NVT%u.x, %s;\nAND.U NVT%u.%c, NVT%u.x, {65535, 0, 0, 0}.x;\n", u, s, t, nvfp_comp[c], u);
        else
            nvfp_line(ctx, "UP2H.F NVT%u, %s;\nMOV.F NVT%u.%c, NVT%u.x;\n", u, s, t, nvfp_comp[c], u);
    }
    nvfp_dst(ctx, dst, sizeof(dst), d);
    nvfp_line(ctx, "MOV.U %s, NVT%u;\n", dst, t);
}

/* swapc: per component, dst0 gets src2 where src0 is non-zero, else src1, and dst1 the other one; both are
 * formed in scratch registers before either destination is written, as for movc. */
static void nvfp_swapc(struct nvfp_ctx *ctx, const struct wined3d_shader_instruction *ins)
{
    unsigned int t = nvfp_scratch(ctx, 0), u = nvfp_scratch(ctx, 1);
    char dst[128], c[128], a[128], b[128];

    if (ins->dst_count < 2 || ins->src_count < 3 || ins->dst[0].modifiers || ins->dst[1].modifiers)
    {
        nvfp_fail(ctx, "swapc operands");
        return;
    }
    nvfp_src(ctx, c, sizeof(c), &ins->src[0]);
    nvfp_src(ctx, a, sizeof(a), &ins->src[1]);
    nvfp_src(ctx, b, sizeof(b), &ins->src[2]);
    ctx->uses_cc = true;
    nvfp_line(ctx, "MOV.U.CC RC, %s;\n", c);
    nvfp_line(ctx, "MOV.U NVT%u, %s;\nMOV.U NVT%u(NE), %s;\n", t, a, t, b);
    nvfp_line(ctx, "MOV.U NVT%u, %s;\nMOV.U NVT%u(NE), %s;\n", u, b, u, a);
    if (ins->dst[0].reg.type != WINED3DSPR_NULL)
    {
        nvfp_dst(ctx, dst, sizeof(dst), &ins->dst[0]);
        nvfp_line(ctx, "MOV.U %s, NVT%u;\n", dst, t);
    }
    if (ins->dst[1].reg.type != WINED3DSPR_NULL)
    {
        nvfp_dst(ctx, dst, sizeof(dst), &ins->dst[1]);
        nvfp_line(ctx, "MOV.U %s, NVT%u;\n", dst, u);
    }
}

/* Moves src0's first component to the condition-code register and returns the
 * test for the instruction's not-zero / zero flag. */
static const char *nvfp_condition(struct nvfp_ctx *ctx, const struct wined3d_shader_instruction *ins)
{
    char src[128];

    nvfp_src_scalar(ctx, src, sizeof(src), &ins->src[0], 0);
    ctx->uses_cc = true;
    nvfp_line(ctx, "MOV.U.CC RC.x, %s;\n", src);
    return ins->flags == WINED3D_SHADER_CONDITIONAL_OP_NZ ? "NE.x" : "EQ.x";
}

/* ------------------------------------------------------------------ */
/* Unordered-access-view memory operations.                           */
/* ------------------------------------------------------------------ */

/* A view's base is the vec4 {address low, address high, size in bytes, w},
 * where w describes the view's layout (wined3d_glsl_set_nvfp_base()), named
 * @NVFPUAV<view>@ (and a counter's @NVFPCTR<view>@), which the PE side
 * resolves to the c[] register of nvfp_base[] (nvfp_ctr[]) once the program
 * is linked. */
static bool nvfp_buffer_uav(struct nvfp_ctx *ctx, const struct wined3d_shader_register *reg, unsigned int *idx)
{
    if (reg->type != WINED3DSPR_UAV || reg->idx[0].rel_addr || reg->idx[0].offset >= MAX_UNORDERED_ACCESS_VIEWS
            || ctx->reg_maps->uav_resource_info[reg->idx[0].offset].type != WINED3D_SHADER_RESOURCE_BUFFER)
    {
        nvfp_fail(ctx, "unordered access view that is not a buffer");
        return false;
    }
    *idx = reg->idx[0].offset;
    ctx->uses->uav_mask |= (uint64_t)1 << *idx;
    return true;
}

/* The view of an atomic: a buffer view, or a 2D texture view, which the
 * body reaches through its linear shadow (nvfp_texel()). */
static bool nvfp_atomic_uav(struct nvfp_ctx *ctx, const struct wined3d_shader_register *reg, unsigned int *idx)
{
    enum wined3d_shader_resource_type type;

    if (reg->type != WINED3DSPR_UAV || reg->idx[0].rel_addr || reg->idx[0].offset >= MAX_UNORDERED_ACCESS_VIEWS)
    {
        nvfp_fail(ctx, "invalid unordered access view");
        return false;
    }
    *idx = reg->idx[0].offset;
    type = ctx->reg_maps->uav_resource_info[*idx].type;
    if (type != WINED3D_SHADER_RESOURCE_BUFFER && type != WINED3D_SHADER_RESOURCE_TEXTURE_2D)
    {
        nvfp_fail(ctx, "atomic unordered access view type");
        return false;
    }
    ctx->uses->uav_mask |= (uint64_t)1 << *idx;
    if (type == WINED3D_SHADER_RESOURCE_TEXTURE_2D)
    {
        ctx->uses->texture_mask |= (uint64_t)1 << *idx;
        ctx->uses->texture_write_mask |= (uint64_t)1 << *idx;
    }
    return true;
}

/* The view of a typed load or store: a buffer view, or a 2D texture view
 * through its linear shadow; "write" for a store. */
static bool nvfp_typed_uav(struct nvfp_ctx *ctx, const struct wined3d_shader_register *reg, unsigned int *idx,
        bool write)
{
    if (reg->type == WINED3DSPR_UAV && !reg->idx[0].rel_addr
            && reg->idx[0].offset < MAX_UNORDERED_ACCESS_VIEWS
            && ctx->reg_maps->uav_resource_info[reg->idx[0].offset].type == WINED3D_SHADER_RESOURCE_TEXTURE_2D)
    {
        *idx = reg->idx[0].offset;
        ctx->uses->uav_mask |= (uint64_t)1 << *idx;
        ctx->uses->texture_mask |= (uint64_t)1 << *idx;
        if (write)
            ctx->uses->texture_write_mask |= (uint64_t)1 << *idx;
        return true;
    }
    return nvfp_buffer_uav(ctx, reg, idx);
}

/* A 2D texture view's linear shadow (view.c, nvfp_prepare_texture_shadow())
 * holds the view's texels in rows of its width, each of 1, 2 or 4 32-bit
 * channels. The base's w holds width - 1 in bits 0-13, height - 1 in bits
 * 14-27 and the base-2 logarithm of the channel count in bits 28-29
 * (wined3d_glsl_set_nvfp_base()). From the coordinate "coord" (x in .x, y in
 * .y), sets NVT3.x to the texel's first word, NVT6.x to the channel count and
 * NVT6.z to an all-ones mask if the texel lies inside the view. Each axis is
 * checked on its own: D3D drops a store and reads zero outside the view, and
 * an x past the width must not reach the next row. */
static void nvfp_texel(struct nvfp_ctx *ctx, const char *base, const struct wined3d_shader_src_param *coord)
{
    char x[128], y[128];

    nvfp_scratch(ctx, 6);
    nvfp_scratch(ctx, 3);
    nvfp_src_scalar(ctx, x, sizeof(x), coord, 0);
    nvfp_src_scalar(ctx, y, sizeof(y), coord, 1);
    nvfp_line(ctx, "AND.U NVT3.z, %s.w, {16383, 0, 0, 0}.x;\nADD.U NVT3.z, NVT3.z, {1, 0, 0, 0}.x;\n", base);
    nvfp_line(ctx, "SHR.U NVT3.w, %s.w, {14, 0, 0, 0}.x;\nAND.U NVT3.w, NVT3.w, {16383, 0, 0, 0}.x;\n"
            "ADD.U NVT3.w, NVT3.w, {1, 0, 0, 0}.x;\n", base);
    nvfp_line(ctx, "SLT.U NVT6.z, %s, NVT3.z;\nSLT.U NVT6.w, %s, NVT3.w;\nAND.U NVT6.z, NVT6.z, NVT6.w;\n", x, y);
    nvfp_line(ctx, "SHR.U NVT6.x, %s.w, {28, 0, 0, 0}.x;\nAND.U NVT6.x, NVT6.x, {3, 0, 0, 0}.x;\n"
            "SHL.U NVT6.x, {1, 0, 0, 0}.x, NVT6.x;\n", base);
    nvfp_line(ctx, "MUL.U NVT3.x, %s, NVT3.z;\nADD.U NVT3.x, NVT3.x, %s;\nMUL.U NVT3.x, NVT3.x, NVT6.x;\n", y, x);
}

/* Puts a view's word index in NVT3.x: for a raw view the byte offset (src.x)
 * divided by four, for a structured one index (src.x) * stride + offset (src.y)
 * in words (reg_maps keeps the stride in words), for a typed one (an atomic's
 * 32-bit element) src.x. "index" and "offset" may be separate sources
 * (structured stores and loads). */
static void nvfp_word_index_info(struct nvfp_ctx *ctx, const struct wined3d_shader_resource_info *info,
        const struct wined3d_shader_src_param *index, const struct wined3d_shader_src_param *offset,
        unsigned int offset_component)
{
    char a[128], b[128];

    nvfp_scratch(ctx, 3);
    if (info->stride && !offset)
    {
        nvfp_fail(ctx, "structured view without an offset");
        return;
    }
    if (info->stride)
    {
        nvfp_src_scalar(ctx, a, sizeof(a), index, 0);
        nvfp_src_scalar(ctx, b, sizeof(b), offset, offset_component);
        nvfp_line(ctx, "MUL.U NVT3.x, %s, {%u, 0, 0, 0}.x;\n", a, info->stride);
        nvfp_line(ctx, "SHR.U NVT3.y, %s, {2, 0, 0, 0}.x;\n", b);
        nvfp_line(ctx, "ADD.U NVT3.x, NVT3.x, NVT3.y;\n");
    }
    else if (info->flags & WINED3D_VIEW_BUFFER_RAW)
    {
        nvfp_src_scalar(ctx, a, sizeof(a), index, 0);
        nvfp_line(ctx, "SHR.U NVT3.x, %s, {2, 0, 0, 0}.x;\n", a);
    }
    else
    {
        nvfp_src_scalar(ctx, a, sizeof(a), index, 0);
        nvfp_line(ctx, "MOV.U NVT3.x, %s;\n", a);
    }
}

static void nvfp_word_index(struct nvfp_ctx *ctx, unsigned int uav,
        const struct wined3d_shader_src_param *index, const struct wined3d_shader_src_param *offset,
        unsigned int offset_component)
{
    nvfp_word_index_info(ctx, &ctx->reg_maps->uav_resource_info[uav], index, offset, offset_component);
}

static void nvfp_dst_component(struct nvfp_ctx *ctx, char *out, size_t size,
        const struct wined3d_shader_dst_param *dst, unsigned int c);

/* ld, ld_raw and ld_structured from a buffer shader resource view: through the view's buffer texture, which the
 * carrier reads at the coordinate NVFP_SRV_TAG(resource) (glsl_shader.c), named @NVFPSRVTEX<resource>@ (nv_fastpath.c,
 * nvfp_resolve_view_texture()). A typed load fetches its element, converted by the texture as the GLSL path's
 * texelFetch() is. Raw and structured loads fetch words; a structure of a multiple of 16 bytes is read from a texture
 * of four words a texel (wined3d_shader_resource_words4(), struct wined3d_gl_view), so the word's texel is fetched and
 * the word picked from it. Outside the view every fetch gives zero. */
static unsigned int nvfp_find_sampler_entry(const struct nvfp_ctx *ctx, unsigned int resource_idx,
        unsigned int sampler_idx);

static void nvfp_srv_load(struct nvfp_ctx *ctx, const struct wined3d_shader_instruction *ins)
{
    bool structured = ins->handler_idx == WINED3DSIH_LD_STRUCTURED, typed = ins->handler_idx == WINED3DSIH_LD;
    const struct wined3d_shader_src_param *res = &ins->src[structured ? 2 : 1];
    unsigned int idx = res->reg.idx[0].offset, c, t;
    const struct wined3d_shader_resource_info *info;
    char dst[128], a[128];
    const char *type;
    bool words4;

    if (res->reg.idx[0].rel_addr || idx >= ARRAY_SIZE(ctx->reg_maps->resource_info) || idx >= 128
            || (info = &ctx->reg_maps->resource_info[idx])->type != WINED3D_SHADER_RESOURCE_BUFFER)
    {
        nvfp_fail(ctx, "shader resource load that is not from a buffer");
        return;
    }
    /* The carrier names the view's texture by its sampler (glsl_shader.c, shader_glsl_nvfp_keep_resources()), which a
     * view read from the merged buffer texture doesn't have; one that shares another's texture unit reads it. */
    if (ctx->samplers && ctx->samplers->alias && (!wined3d_nvfp_tex_enabled()
            || (c = nvfp_find_sampler_entry(ctx, idx, WINED3D_SAMPLER_DEFAULT)) >= WINED3D_MAX_SAMPLER_ALIASES
            || (ctx->samplers->alias[c] && ctx->samplers->alias[c] - 1u >= ctx->reg_maps->sampler_map.count)))
    {
        nvfp_fail(ctx, "buffer view with aliased samplers");
        return;
    }
    ctx->uses->srv_mask[idx / 32] |= 1u << (idx % 32);
    t = nvfp_scratch(ctx, 4);
    nvfp_scratch(ctx, 8);
    if (typed)
    {
        switch (info->data_type)
        {
            case WINED3D_DATA_FLOAT:
            case WINED3D_DATA_UNORM:
            case WINED3D_DATA_SNORM: type = "F"; break;
            case WINED3D_DATA_INT:   type = "S"; break;
            default:                 type = "U"; break;
        }
        nvfp_src_scalar(ctx, a, sizeof(a), &ins->src[0], 0);
        nvfp_line(ctx, "MOV.U NVT6, {0, 0, 0, 0};\nMOV.U NVT6.x, %s;\n", a);
        nvfp_line(ctx, "TXF.%s NVT%u, NVT6, @NVFPSRVTEX%u@, BUFFER;\n", type, t, idx);
    }
    else
    {
        words4 = wined3d_shader_resource_words4(ctx->reg_maps, idx);
        nvfp_word_index_info(ctx, info, &ins->src[0], structured ? &ins->src[1] : NULL, 0);
        nvfp_line(ctx, "MOV.U NVT%u, {0, 0, 0, 0};\nMOV.U NVT6, {0, 0, 0, 0};\n", t);
        for (c = 0; c < 4; ++c)
        {
            if (!words4)
            {
                nvfp_line(ctx, "ADD.U NVT6.x, NVT3.x, {%u, 0, 0, 0}.x;\nTXF.U NVT8, NVT6, @NVFPSRVTEX%u@, BUFFER;\n"
                        "MOV.U NVT%u.%c, NVT8.x;\n", c, idx, t, nvfp_comp[c]);
                continue;
            }
            nvfp_line(ctx, "ADD.U NVT5.x, NVT3.x, {%u, 0, 0, 0}.x;\nSHR.U NVT6.x, NVT5.x, {2, 0, 0, 0}.x;\n"
                    "AND.U NVT5.x, NVT5.x, {3, 0, 0, 0}.x;\nTXF.U NVT8, NVT6, @NVFPSRVTEX%u@, BUFFER;\n"
                    "SEQ.U NVT5, NVT5.xxxx, {0, 1, 2, 3};\nAND.U NVT5, NVT5, NVT8;\n"
                    "OR.U NVT5.x, NVT5.x, NVT5.y;\nOR.U NVT5.z, NVT5.z, NVT5.w;\nOR.U NVT%u.%c, NVT5.x, NVT5.z;\n",
                    c, idx, t, nvfp_comp[c]);
        }
    }
    for (c = 0; c < 4; ++c)
    {
        if (!(ins->dst[0].write_mask & (WINED3DSP_WRITEMASK_0 << c)))
            continue;
        nvfp_dst_component(ctx, dst, sizeof(dst), &ins->dst[0], c);
        nvfp_line(ctx, "MOV.U %s, NVT%u.%c;\n", dst, t, nvfp_comp[nvfp_swizzle_component(res->swizzle, c)]);
    }
}

/* Each view's memory is resident for a draw because the view is bound as a
 * buffer texture the program reads (wined3d_context_gl_bind_unordered_access_view_textures()).
 * The body's prologue reads bit 31 of a view base's .w, which is zero at run
 * time, into NVK.w, and the assembler hook expands "@NVFPRESIDENCY@" into a
 * fetch from each buffer texture the driver's program reads, masked by NVK.w,
 * into NVK.x (nv_fastpath.c, nvfp_residency_fetches()). NVK.x enters every
 * address, so the fetches stay in the program. */
static void nvfp_residency(struct nvfp_ctx *ctx, struct wined3d_string_buffer *out)
{
    uint64_t mask = ctx->uses->uav_mask;

    shader_addline(out, "TEMP NVK;\nMOV.U NVK.x, {0, 0, 0, 0}.x;\n");
    if (!mask)
        return;
    shader_addline(out, "SHR.U NVK.w, @NVFPUAV%u@.w, {31, 0, 0, 0}.x;\n@NVFPRESIDENCY@\n", wined3d_bit_scan64(&mask));
}

/* From the word index in NVT3.x (plus "extra" words), forms the 64-bit address
 * of that word of view "base" in NVA.x and sets the condition code to whether
 * it lies inside the view (and, with "cond", an all-ones/zero mask, whether
 * cond holds); the caller performs the access only under "IF NE.x". A view
 * whose address did not resolve has size zero, so no index lies inside it.
 * The address may lie below 4 GB: the driver places some buffers there. In a
 * pixel shader the line @NVFPLIVE@ follows the bounds test, where the caller
 * puts what further limits the access to pixels a forced sample count covers
 * (glsl_shader.c, shader_glsl_nvfp_translate()). */
static void nvfp_address_cond(struct nvfp_ctx *ctx, const char *base, unsigned int extra, const char *cond)
{
    nvfp_scratch(ctx, 2);
    ctx->uses_cc = true;
    ctx->uses_address = true;
    nvfp_line(ctx, "ADD.U NVT2.z, NVT3.x, {%u, 0, 0, 0}.x;\n", extra);
    /* NVK.x is zero at run time; it carries the views' residency fetches. */
    nvfp_line(ctx, "ADD.U NVT2.z, NVT2.z, NVK.x;\n");
    nvfp_line(ctx, "SHR.U NVT2.y, %s.z, {2, 0, 0, 0}.x;\n", base);
    nvfp_line(ctx, "SLT.U NVT2.y, NVT2.z, NVT2.y;\n");
    if (ctx->type == WINED3D_SHADER_TYPE_PIXEL)
        nvfp_line(ctx, "@NVFPLIVE@\n");
    nvfp_line(ctx, "SHL.U NVT2.w, NVT2.z, {2, 0, 0, 0}.x;\n");
    nvfp_line(ctx, "ADD.U NVT2.w, NVT2.w, %s.x;\n", base);
    nvfp_line(ctx, "SLT.U NVT2.x, NVT2.w, %s.x;\n", base);
    nvfp_line(ctx, "ADD.U NVT2.x, %s.y, -NVT2.x;\n", base);
    if (cond)
        nvfp_line(ctx, "AND.U NVT2.y, NVT2.y, %s;\n", cond);
    nvfp_line(ctx, "PK64.U NVA.x, NVT2.wxzy;\n");
    nvfp_line(ctx, "MOV.U.CC RC.x, NVT2.y;\n");
}

static void nvfp_address(struct nvfp_ctx *ctx, const char *base, unsigned int extra)
{
    nvfp_address_cond(ctx, base, extra, NULL);
}

/* The destination component c of dst, e.g. "R1.y". */
static void nvfp_dst_component(struct nvfp_ctx *ctx, char *out, size_t size,
        const struct wined3d_shader_dst_param *dst, unsigned int c)
{
    char reg[96];

    nvfp_register(ctx, reg, sizeof(reg), &dst->reg);
    snprintf(out, size, "%s.%c", reg, nvfp_comp[c]);
}

static unsigned int nvfp_first_component(uint32_t mask)
{
    unsigned int c;

    for (c = 0; c < 4; ++c)
        if (mask & (WINED3DSP_WRITEMASK_0 << c))
            return c;
    return 0;
}

/* store_raw / store_structured: the written components go to consecutive
 * words. */
static void nvfp_store(struct nvfp_ctx *ctx, const struct wined3d_shader_instruction *ins)
{
    bool structured = ins->handler_idx == WINED3DSIH_STORE_STRUCTURED;
    const struct wined3d_shader_src_param *data = &ins->src[structured ? 2 : 1];
    char base[32], value[128];
    unsigned int uav, c, k = 0;

    if (!nvfp_buffer_uav(ctx, &ins->dst[0].reg, &uav))
        return;
    snprintf(base, sizeof(base), "@NVFPUAV%u@", uav);
    nvfp_word_index(ctx, uav, &ins->src[0], structured ? &ins->src[1] : NULL, 0);
    for (c = 0; c < 4; ++c)
    {
        if (!(ins->dst[0].write_mask & (WINED3DSP_WRITEMASK_0 << c)))
            continue;
        nvfp_address(ctx, base, k++);
        nvfp_src_scalar(ctx, value, sizeof(value), data, c);
        nvfp_line(ctx, "IF NE.x;\nSTORE.U32 %s, NVA.x;\nENDIF;\n", value);
    }
}

/* ld_raw / ld_structured from a view: consecutive words, zero outside it. The
 * load reads the view's memory, so it sees the shader's own earlier writes. */
static void nvfp_load(struct nvfp_ctx *ctx, const struct wined3d_shader_instruction *ins)
{
    bool structured = ins->handler_idx == WINED3DSIH_LD_STRUCTURED;
    const struct wined3d_shader_src_param *res = &ins->src[structured ? 2 : 1];
    char base[32], dst[128];
    unsigned int uav, c, k = 0, t = nvfp_scratch(ctx, 4);

    if (!nvfp_buffer_uav(ctx, &res->reg, &uav))
        return;
    snprintf(base, sizeof(base), "@NVFPUAV%u@", uav);
    nvfp_word_index(ctx, uav, &ins->src[0], structured ? &ins->src[1] : NULL, 0);
    /* The words a component reads follow the source swizzle of the view. */
    nvfp_line(ctx, "MOV.U NVT%u, {0, 0, 0, 0};\n", t);
    for (c = 0; c < 4; ++c)
    {
        nvfp_address(ctx, base, k);
        nvfp_scratch(ctx, 8);
        nvfp_line(ctx, "IF NE.x;\nLOAD.U32 NVT8.x, NVA.x;\nMOV.U NVT%u.%c, NVT8.x;\nENDIF;\n", t, nvfp_comp[c]);
        ++k;
    }
    for (c = 0; c < 4; ++c)
    {
        if (!(ins->dst[0].write_mask & (WINED3DSP_WRITEMASK_0 << c)))
            continue;
        nvfp_dst_component(ctx, dst, sizeof(dst), &ins->dst[0], c);
        nvfp_line(ctx, "MOV.U %s, NVT%u.%c;\n", dst, t, nvfp_comp[nvfp_swizzle_component(res->swizzle, c)]);
    }
}

/* A typed buffer view's element is base.w & 7 consecutive words: the
 * view's format has that many 32-bit channels (wined3d_glsl_set_nvfp_base()).
 * A view of any other format has 0 there, and none of its elements is
 * accessed through these words (a packed format has its class in bits 3-7;
 * nvfp_store_packed()).
 * Sets NVT6.x to the channel count, NVT6.z to an all-ones mask if element
 * "index" lies inside the view, and NVT3.x to the element's first word. */
static void nvfp_typed_element(struct nvfp_ctx *ctx, const char *base, const struct wined3d_shader_src_param *index)
{
    char a[128];

    nvfp_scratch(ctx, 6);
    nvfp_scratch(ctx, 3);
    nvfp_src_scalar(ctx, a, sizeof(a), index, 0);
    nvfp_line(ctx, "AND.U NVT6.x, %s.w, {7, 0, 0, 0}.x;\n", base);
    nvfp_line(ctx, "MAX.U NVT6.y, NVT6.x, {1, 0, 0, 0}.x;\n");
    nvfp_line(ctx, "SHR.U NVT6.z, %s.z, {2, 0, 0, 0}.x;\n", base);
    nvfp_line(ctx, "DIV.U NVT6.z, NVT6.z, NVT6.y;\n");
    nvfp_line(ctx, "SLT.U NVT6.z, %s, NVT6.z;\n", a);
    nvfp_line(ctx, "SNE.U NVT6.w, NVT6.x, {0, 0, 0, 0}.x;\n");
    nvfp_line(ctx, "AND.U NVT6.z, NVT6.z, NVT6.w;\n");
    nvfp_line(ctx, "MUL.U NVT3.x, %s, NVT6.x;\n", a);
}

/* The packed formats a typed buffer view can have, by the class bits 3-7 of
 * its base's .w hold (wined3d_glsl_set_nvfp_base(), view.c): how a store
 * packs the data vector in NVT4 into NVT5.x, and the element's size in bytes.
 * The packing instructions clamp and round as Direct3D's conversions do. */
static const struct
{
    unsigned int class, bytes;
    const char *pack;
}
nvfp_packed_formats[] =
{
    {1, 4, "PK4UB NVT5.x, NVT4;\n"},                                        /* R8G8B8A8_UNORM */
    /* PK4B packs -1 to 1 as 1 to 255 (the two's complement number plus 128). */
    {2, 4, "PK4B NVT5.x, NVT4;\nXOR.U NVT5.x, NVT5.x, {2155905152, 0, 0, 0}.x;\n"}, /* R8G8B8A8_SNORM */
    {3, 4, "AND.U NVT8, NVT4, {255, 255, 255, 255};\nSHL.U NVT8.y, NVT8.y, {8, 0, 0, 0}.x;\n"
           "SHL.U NVT8.z, NVT8.z, {16, 0, 0, 0}.x;\nSHL.U NVT8.w, NVT8.w, {24, 0, 0, 0}.x;\n"
           "OR.U NVT5.x, NVT8.x, NVT8.y;\nOR.U NVT5.x, NVT5.x, NVT8.z;\nOR.U NVT5.x, NVT5.x, NVT8.w;\n"}, /* R8G8B8A8_[US]INT */
    {4, 4, "PK2H NVT5.x, NVT4;\n"},                                         /* R16G16_FLOAT */
    {5, 4, "PK2US NVT5.x, NVT4;\n"},                                        /* R16G16_UNORM */
    {6, 4, "MAX.F NVT8, NVT4, {-1, -1, -1, -1};\nMIN.F NVT8, NVT8, {1, 1, 1, 1};\n"
           "MUL.F NVT8, NVT8, {32767, 32767, 32767, 32767};\nROUND.F NVT8, NVT8;\nTRUNC.S NVT8, NVT8;\n"
           "AND.U NVT8, NVT8, {65535, 65535, 65535, 65535};\nSHL.U NVT8.y, NVT8.y, {16, 0, 0, 0}.x;\n"
           "OR.U NVT5.x, NVT8.x, NVT8.y;\n"},                               /* R16G16_SNORM */
    {7, 4, "AND.U NVT8, NVT4, {65535, 65535, 65535, 65535};\nSHL.U NVT8.y, NVT8.y, {16, 0, 0, 0}.x;\n"
           "OR.U NVT5.x, NVT8.x, NVT8.y;\n"},                               /* R16G16_[US]INT */
    {8, 4, "MOV.F.SAT NVT8, NVT4;\nMUL.F NVT8, NVT8, {1023, 1023, 1023, 3};\nROUND.F NVT8, NVT8;\nTRUNC.U NVT8, NVT8;\n"
           "SHL.U NVT8.y, NVT8.y, {10, 0, 0, 0}.x;\nSHL.U NVT8.z, NVT8.z, {20, 0, 0, 0}.x;\n"
           "SHL.U NVT8.w, NVT8.w, {30, 0, 0, 0}.x;\nOR.U NVT5.x, NVT8.x, NVT8.y;\n"
           "OR.U NVT5.x, NVT5.x, NVT8.z;\nOR.U NVT5.x, NVT5.x, NVT8.w;\n"},  /* R10G10B10A2_UNORM */
    {9, 4, "AND.U NVT8, NVT4, {1023, 1023, 1023, 3};\nSHL.U NVT8.y, NVT8.y, {10, 0, 0, 0}.x;\n"
           "SHL.U NVT8.z, NVT8.z, {20, 0, 0, 0}.x;\nSHL.U NVT8.w, NVT8.w, {30, 0, 0, 0}.x;\n"
           "OR.U NVT5.x, NVT8.x, NVT8.y;\nOR.U NVT5.x, NVT5.x, NVT8.z;\nOR.U NVT5.x, NVT5.x, NVT8.w;\n"}, /* R10G10B10A2_UINT */
    {10, 2, "PK2H NVT5.x, NVT4;\n"},                                        /* R16_FLOAT */
    {11, 2, "PK2US NVT5.x, NVT4;\n"},                                       /* R16_UNORM */
    {12, 2, "MAX.F NVT8.x, NVT4.x, {-1, 0, 0, 0}.x;\nMIN.F NVT8.x, NVT8.x, {1, 0, 0, 0}.x;\n"
            "MUL.F NVT8.x, NVT8.x, {32767, 0, 0, 0}.x;\nROUND.F NVT8.x, NVT8.x;\nTRUNC.S NVT5.x, NVT8.x;\n"}, /* R16_SNORM */
    {13, 2, "MOV.U NVT5.x, NVT4.x;\n"},                                     /* R16_[US]INT */
    {14, 1, "PK4UB NVT5.x, NVT4;\n"},                                       /* R8_UNORM */
    {15, 1, "PK4B NVT5.x, NVT4;\nXOR.U NVT5.x, NVT5.x, {128, 0, 0, 0}.x;\n"}, /* R8_SNORM */
    {16, 1, "MOV.U NVT5.x, NVT4.x;\n"},                                     /* R8_[US]INT */
    /* Eight-byte elements, in NVT5.x and NVT5.y. */
    {17, 8, "PK2H NVT5.x, NVT4;\nPK2H NVT5.y, NVT4.zwzw;\n"},                 /* R16G16B16A16_FLOAT */
    {18, 8, "PK2US NVT5.x, NVT4;\nPK2US NVT5.y, NVT4.zwzw;\n"},              /* R16G16B16A16_UNORM */
    {19, 8, "MAX.F NVT8, NVT4, {-1, -1, -1, -1};\nMIN.F NVT8, NVT8, {1, 1, 1, 1};\n"
            "MUL.F NVT8, NVT8, {32767, 32767, 32767, 32767};\nROUND.F NVT8, NVT8;\nTRUNC.S NVT8, NVT8;\n"
            "AND.U NVT8, NVT8, {65535, 65535, 65535, 65535};\nSHL.U NVT8.y, NVT8.y, {16, 0, 0, 0}.x;\n"
            "SHL.U NVT8.w, NVT8.w, {16, 0, 0, 0}.x;\nOR.U NVT5.x, NVT8.x, NVT8.y;\nOR.U NVT5.y, NVT8.z, NVT8.w;\n"},
                                                                            /* R16G16B16A16_SNORM */
    {20, 8, "AND.U NVT8, NVT4, {65535, 65535, 65535, 65535};\nSHL.U NVT8.y, NVT8.y, {16, 0, 0, 0}.x;\n"
            "SHL.U NVT8.w, NVT8.w, {16, 0, 0, 0}.x;\nOR.U NVT5.x, NVT8.x, NVT8.y;\nOR.U NVT5.y, NVT8.z, NVT8.w;\n"},
                                                                            /* R16G16B16A16_[US]INT */
};

/* store_uav_typed to a buffer view of a packed format: the element is packed
 * into one word, which is stored whole when the element is four bytes and
 * merged into its word otherwise (an atomic AND clearing the element's bits,
 * then an atomic OR setting them, so elements sharing the word are kept), or
 * into two words, both stored whole, for an element of eight bytes. */
static void nvfp_store_packed(struct nvfp_ctx *ctx, const char *base, const struct wined3d_shader_instruction *ins)
{
    char data[160], index[128];
    unsigned int i;

    nvfp_scratch(ctx, 8);
    nvfp_src(ctx, data, sizeof(data), &ins->src[1]);
    nvfp_src_scalar(ctx, index, sizeof(index), &ins->src[0], 0);
    /* NVT6.y: the class; NVT6.w: the element's bytes, 0 for no packed format. */
    nvfp_line(ctx, "SHR.U NVT6.y, %s.w, {3, 0, 0, 0}.x;\nAND.U NVT6.y, NVT6.y, {31, 0, 0, 0}.x;\n"
            "MOV.U NVT6.w, {0, 0, 0, 0}.x;\nMOV.U NVT5, {0, 0, 0, 0};\nMOV.U NVT4, %s;\n", base, data);
    for (i = 0; i < ARRAY_SIZE(nvfp_packed_formats); ++i)
        nvfp_line(ctx, "SEQ.U NVT6.x, NVT6.y, {%u, 0, 0, 0}.x;\nMOV.U.CC RC.x, NVT6.x;\nIF NE.x;\n%s"
                "MOV.U NVT6.w, {%u, 0, 0, 0}.x;\nENDIF;\n", nvfp_packed_formats[i].class,
                nvfp_packed_formats[i].pack, nvfp_packed_formats[i].bytes);
    /* NVT6.z: the byte offset; NVT3.x: its word; NVT6.x: the bit shift in it;
     * NVT8.z: an all-ones mask if the element lies inside the view. */
    nvfp_line(ctx, "MUL.U NVT6.z, %s, NVT6.w;\nSHR.U NVT3.x, NVT6.z, {2, 0, 0, 0}.x;\n"
            "AND.U NVT6.x, NVT6.z, {3, 0, 0, 0}.x;\nSHL.U NVT6.x, NVT6.x, {3, 0, 0, 0}.x;\n"
            "MAX.U NVT8.y, NVT6.w, {1, 0, 0, 0}.x;\nDIV.U NVT8.z, %s.z, NVT8.y;\nSLT.U NVT8.z, %s, NVT8.z;\n"
            "SNE.U NVT8.y, NVT6.w, {0, 0, 0, 0}.x;\nAND.U NVT8.z, NVT8.z, NVT8.y;\n", index, base, index);
    nvfp_address_cond(ctx, base, 0, "NVT8.z");
    nvfp_line(ctx, "IF NE.x;\nSGE.U NVT8.y, NVT6.w, {4, 0, 0, 0}.x;\nMOV.U.CC RC.y, NVT8.y;\n"
            "IF NE.y;\nSTORE.U32 NVT5.x, NVA.x;\nELSE;\n"
            "SHL.U NVT8.y, NVT6.w, {3, 0, 0, 0}.x;\nSHL.U NVT8.w, {1, 0, 0, 0}.x, NVT8.y;\n"
            "ADD.U NVT8.w, NVT8.w, {4294967295, 0, 0, 0}.x;\nAND.U NVT5.x, NVT5.x, NVT8.w;\n"
            "SHL.U NVT5.x, NVT5.x, NVT6.x;\nSHL.U NVT8.w, NVT8.w, NVT6.x;\nNOT.U NVT8.y, NVT8.w;\n"
            "ATOM.AND.U32 NVT8.x, NVT8.y, NVA.x;\nATOM.OR.U32 NVT8.x, NVT5.x, NVA.x;\nENDIF;\nENDIF;\n");
    nvfp_line(ctx, "SEQ.U NVT8.w, NVT6.w, {8, 0, 0, 0}.x;\nAND.U NVT8.w, NVT8.w, NVT8.z;\n");
    nvfp_address_cond(ctx, base, 1, "NVT8.w");
    nvfp_line(ctx, "IF NE.x;\nSTORE.U32 NVT5.y, NVA.x;\nENDIF;\n");
}

/* store_uav_typed writes each 32-bit channel to a texture shadow or buffer
 * view; a packed buffer format goes through nvfp_store_packed(). */
static void nvfp_store_typed(struct nvfp_ctx *ctx, const struct wined3d_shader_instruction *ins)
{
    char base[32], value[128];
    unsigned int uav, c;

    if (!nvfp_typed_uav(ctx, &ins->dst[0].reg, &uav, true))
        return;
    snprintf(base, sizeof(base), "@NVFPUAV%u@", uav);
    if (ctx->reg_maps->uav_resource_info[uav].type == WINED3D_SHADER_RESOURCE_TEXTURE_2D)
    {
        nvfp_texel(ctx, base, &ins->src[0]);
        for (c = 0; c < 4; ++c)
        {
            nvfp_line(ctx, "SLT.U NVT6.y, {%u, 0, 0, 0}.x, NVT6.x;\nAND.U NVT6.y, NVT6.y, NVT6.z;\n", c);
            nvfp_address_cond(ctx, base, c, "NVT6.y");
            nvfp_src_scalar(ctx, value, sizeof(value), &ins->src[1], c);
            nvfp_line(ctx, "IF NE.x;\nSTORE.U32 %s, NVA.x;\nENDIF;\n", value);
        }
        return;
    }
    nvfp_typed_element(ctx, base, &ins->src[0]);
    for (c = 0; c < 4; ++c)
    {
        nvfp_line(ctx, "SLT.U NVT6.w, {%u, 0, 0, 0}.x, NVT6.x;\nAND.U NVT6.w, NVT6.w, NVT6.z;\n", c);
        nvfp_address_cond(ctx, base, c, "NVT6.w");
        nvfp_src_scalar(ctx, value, sizeof(value), &ins->src[1], c);
        nvfp_line(ctx, "IF NE.x;\nSTORE.U32 %s, NVA.x;\nENDIF;\n", value);
    }
    nvfp_store_packed(ctx, base, ins);
}

/* ld_uav_typed. A texture view is read from its linear shadow: inside the
 * view the channels its format lacks read 0 and alpha 1 (1.0 for float data),
 * outside it every channel reads 0. A buffer view is read through its buffer
 * texture, which converts every format the view can have the same way. The
 * buffer texture is named @NVFPVIEWTEX<view>@, resolved by the assembler hook
 * from the carrier's tagged read of the view (nv_fastpath.c,
 * nvfp_resolve_view_texture()). */
static void nvfp_load_typed(struct nvfp_ctx *ctx, const struct wined3d_shader_instruction *ins)
{
    const struct wined3d_shader_src_param *res = &ins->src[1];
    unsigned int uav, c, t = nvfp_scratch(ctx, 7);
    char dst[128], a[128];
    const char *type;

    if (!nvfp_typed_uav(ctx, &res->reg, &uav, false))
        return;
    if (ctx->reg_maps->uav_resource_info[uav].type == WINED3D_SHADER_RESOURCE_TEXTURE_2D)
    {
        enum wined3d_data_type data_type = ctx->reg_maps->uav_resource_info[uav].data_type;
        unsigned int one = data_type == WINED3D_DATA_INT || data_type == WINED3D_DATA_UINT ? 1 : 0x3f800000;
        char base[32];

        snprintf(base, sizeof(base), "@NVFPUAV%u@", uav);
        nvfp_texel(ctx, base, &ins->src[0]);
        nvfp_scratch(ctx, 8);
        ctx->uses_cc = true;
        nvfp_line(ctx, "MOV.U NVT%u, {0, 0, 0, 0};\nMOV.U.CC RC.x, NVT6.z;\nIF NE.x;\n"
                "MOV.U NVT%u.w, {%u, 0, 0, 0}.x;\nENDIF;\n", t, t, one);
        for (c = 0; c < 4; ++c)
        {
            nvfp_line(ctx, "SLT.U NVT6.y, {%u, 0, 0, 0}.x, NVT6.x;\nAND.U NVT6.y, NVT6.y, NVT6.z;\n", c);
            nvfp_address_cond(ctx, base, c, "NVT6.y");
            nvfp_line(ctx, "IF NE.x;\nLOAD.U32 NVT8.x, NVA.x;\nMOV.U NVT%u.%c, NVT8.x;\nENDIF;\n",
                    t, nvfp_comp[c]);
        }
        for (c = 0; c < 4; ++c)
        {
            if (!(ins->dst[0].write_mask & (WINED3DSP_WRITEMASK_0 << c)))
                continue;
            nvfp_dst_component(ctx, dst, sizeof(dst), &ins->dst[0], c);
            nvfp_line(ctx, "MOV.U %s, NVT%u.%c;\n", dst, t,
                    nvfp_comp[nvfp_swizzle_component(res->swizzle, c)]);
        }
        return;
    }
    nvfp_scratch(ctx, 6);
    switch (ctx->reg_maps->uav_resource_info[uav].data_type)
    {
        case WINED3D_DATA_FLOAT:
        case WINED3D_DATA_UNORM:
        case WINED3D_DATA_SNORM: type = "F"; break;
        case WINED3D_DATA_INT:   type = "S"; break;
        default:                 type = "U"; break;
    }
    nvfp_src_scalar(ctx, a, sizeof(a), &ins->src[0], 0);
    nvfp_line(ctx, "MOV.U NVT6, {0, 0, 0, 0};\nMOV.U NVT6.x, %s;\n", a);
    nvfp_line(ctx, "TXF.%s NVT%u, NVT6, @NVFPVIEWTEX%u@, BUFFER;\n", type, t, uav);
    for (c = 0; c < 4; ++c)
    {
        if (!(ins->dst[0].write_mask & (WINED3DSP_WRITEMASK_0 << c)))
            continue;
        nvfp_dst_component(ctx, dst, sizeof(dst), &ins->dst[0], c);
        nvfp_line(ctx, "MOV.U %s, NVT%u.%c;\n", dst, t, nvfp_comp[nvfp_swizzle_component(res->swizzle, c)]);
    }
}

/* An atomic. A returnless one has the view in dst[0]; one that returns the
 * old value (imm_atomic_*) has the result in dst[0] and the view in dst[1].
 * Outside the view nothing is changed and the result is zero. */
static void nvfp_atomic(struct nvfp_ctx *ctx, const struct wined3d_shader_instruction *ins,
        const char *op, bool returns, bool cswap)
{
    const struct wined3d_shader_dst_param *view = &ins->dst[returns ? 1 : 0];
    char base[32], data[128], value[128], result[128];
    unsigned int uav, t = nvfp_scratch(ctx, 5);

    if (!nvfp_atomic_uav(ctx, &view->reg, &uav))
        return;
    snprintf(base, sizeof(base), "@NVFPUAV%u@", uav);
    if (ctx->reg_maps->uav_resource_info[uav].type == WINED3D_SHADER_RESOURCE_TEXTURE_2D)
    {
        nvfp_texel(ctx, base, &ins->src[0]);
        nvfp_address_cond(ctx, base, 0, "NVT6.z");
    }
    else
    {
        nvfp_word_index(ctx, uav, &ins->src[0], &ins->src[0], 1);
        nvfp_address(ctx, base, 0);
    }
    nvfp_src_scalar(ctx, data, sizeof(data), &ins->src[1], 0);
    nvfp_scratch(ctx, 8);
    /* The old value lands in NVT8.x, written to the destination only after
     * every operand is read (the destination may be one of them). */
    nvfp_line(ctx, "MOV.U NVT8.x, {0, 0, 0, 0}.x;\nIF NE.x;\n");
    if (cswap)
    {
        nvfp_src_scalar(ctx, value, sizeof(value), &ins->src[2], 0);
        /* x: the value compared with memory, y: the value stored. */
        nvfp_line(ctx, "MOV.U NVT%u.x, %s;\nMOV.U NVT%u.y, %s;\n", t, data, t, value);
        nvfp_line(ctx, "%s NVT8.x, NVT%u.xyxy, NVA.x;\n", op, t);
    }
    else
    {
        nvfp_line(ctx, "%s NVT8.x, %s, NVA.x;\n", op, data);
    }
    nvfp_line(ctx, "ENDIF;\n");
    if (returns && ins->dst[0].reg.type != WINED3DSPR_NULL)
    {
        nvfp_dst_component(ctx, result, sizeof(result), &ins->dst[0], nvfp_first_component(ins->dst[0].write_mask));
        nvfp_line(ctx, "MOV.U %s, NVT8.x;\n", result);
    }
}

/* An unordered-access-view counter (imm_atomic_alloc / imm_atomic_consume):
 * the 32-bit counter at its counter buffer's base. alloc returns the count
 * before the increment, consume the count after the decrement. */
static void nvfp_counter(struct nvfp_ctx *ctx, const struct wined3d_shader_instruction *ins, bool consume)
{
    char base[32], result[128];
    unsigned int uav;

    if (!nvfp_buffer_uav(ctx, &ins->src[0].reg, &uav))
        return;
    ctx->uses->counter_mask |= (uint64_t)1 << uav;
    snprintf(base, sizeof(base), "@NVFPCTR%u@", uav);
    nvfp_scratch(ctx, 3);
    nvfp_line(ctx, "MOV.U NVT3.x, {0, 0, 0, 0}.x;\n");
    nvfp_address(ctx, base, 0);
    nvfp_dst_component(ctx, result, sizeof(result), &ins->dst[0], nvfp_first_component(ins->dst[0].write_mask));
    nvfp_scratch(ctx, 8);
    nvfp_line(ctx, "MOV.U NVT8.x, {0, 0, 0, 0}.x;\nIF NE.x;\n");
    if (consume)
        nvfp_line(ctx, "ATOM.ADD.U32 NVT8.x, {4294967295, 0, 0, 0}.x, NVA.x;\n"
                "ADD.U NVT8.x, NVT8.x, {4294967295, 0, 0, 0}.x;\n");
    else
        nvfp_line(ctx, "ATOM.ADD.U32 NVT8.x, {1, 0, 0, 0}.x, NVA.x;\n");
    nvfp_line(ctx, "ENDIF;\nMOV.U %s, NVT8.x;\n", result);
}

/* ------------------------------------------------------------------ */
/* Texture sampling.                                                  */
/* ------------------------------------------------------------------ */

/* Whether the translator covers texture sampling: unless WINESKIN_NVFP_TEX is 0, off, no, n or false (any case),
 * which leaves a shader that samples untranslated. */
bool wined3d_nvfp_tex_enabled(void)
{
    static int enabled = -1;

    if (enabled < 0)
    {
        static const char *const off[] = {"0", "off", "no", "n", "false"};
        const char *env = getenv("WINESKIN_NVFP_TEX");
        unsigned int i;

        enabled = 1;
        for (i = 0; env && i < ARRAY_SIZE(off); ++i)
            if (!stricmp(env, off[i]))
                enabled = 0;
    }
    return enabled;
}

/* The prefix of a stage's GLSL names (glsl_shader.c, shader_glsl_get_prefix()). */
static const char *nvfp_glsl_prefix(enum wined3d_shader_type type)
{
    switch (type)
    {
        case WINED3D_SHADER_TYPE_VERTEX:   return "vs";
        case WINED3D_SHADER_TYPE_HULL:     return "hs";
        case WINED3D_SHADER_TYPE_DOMAIN:   return "ds";
        case WINED3D_SHADER_TYPE_GEOMETRY: return "gs";
        default:                           return "ps";
    }
}

/* A texture an instruction reads: the sampler map entry of its (resource, sampler) pair, "own", whose bind index
 * names the pair's uniforms in wined3d's GLSL (<prefix>_levels[], <prefix>_const<n>[]), and the entry whose
 * texture unit it reads, "entry": the same, or for a pair that shares another's unit that one
 * (wined3d_shader_get_sampler_aliases(), struct wined3d_nvfp_samplers). The body names the unit's texture
 * @NVFPTEX<bind index>@, which the assembler hook resolves from the carrier's read of the sampler at
 * NVFP_TEX_TAG(bind index) (glsl_shader.c, shader_glsl_nvfp_keep_resources(); nv_fastpath.c). "target" is the
 * texture target of the sampler wined3d's GLSL declares for the entry, "type" the data type suffix of its
 * results. A pair read as a constant ("constant") has no texture: its value and sizes are the uniform
 * <prefix>_const<bind index>[2] (glsl_shader.c, shader_glsl_constant_view()). A pair that reads a texture's
 * copy in an array ("pool", texture_pool_gl.c) samples a 2D array at coordinates its uniform <prefix>_pool<entry>
 * gives (nvfp_pool_coord()). */
struct nvfp_texture
{
    unsigned int own, entry;
    enum wined3d_shader_resource_type resource_type;
    const char *target, *type;
    char name[24];
    bool shadow, constant, pool, is_float;
};

static bool nvfp_texture_multisampled(enum wined3d_shader_resource_type type)
{
    return type == WINED3D_SHADER_RESOURCE_TEXTURE_2DMS || type == WINED3D_SHADER_RESOURCE_TEXTURE_2DMSARRAY;
}

/* The sampler map entry of the pair (resource_idx, sampler_idx), or ~0u. */
static unsigned int nvfp_find_sampler_entry(const struct nvfp_ctx *ctx, unsigned int resource_idx,
        unsigned int sampler_idx)
{
    const struct wined3d_shader_sampler_map *map = &ctx->reg_maps->sampler_map;
    unsigned int i;

    for (i = 0; i < map->count; ++i)
        if (map->entries[i].resource_idx == resource_idx && map->entries[i].sampler_idx == sampler_idx)
            return i;
    return ~0u;
}

/* Fills "tex" for the texture "resource" read with "sampler" (NULL for a read without sampler: ld, resinfo).
 * A buffer view is not a texture here (nvfp_srv_load() reads buffers). */
static bool nvfp_texture(struct nvfp_ctx *ctx, const struct wined3d_shader_src_param *resource,
        const struct wined3d_shader_src_param *sampler, struct nvfp_texture *tex)
{
    const struct wined3d_shader_reg_maps *reg_maps = ctx->reg_maps;
    const struct wined3d_shader_sampler_map *map = &reg_maps->sampler_map;
    unsigned int resource_idx, sampler_idx = WINED3D_SAMPLER_DEFAULT, alias;

    memset(tex, 0, sizeof(*tex));
    if (resource->reg.type != WINED3DSPR_RESOURCE || resource->reg.idx[0].rel_addr
            || (resource_idx = resource->reg.idx[0].offset) >= ARRAY_SIZE(reg_maps->resource_info))
    {
        nvfp_fail(ctx, "texture register");
        return false;
    }
    if (sampler)
    {
        if (sampler->reg.type != WINED3DSPR_SAMPLER || sampler->reg.idx[0].rel_addr
                || (sampler_idx = sampler->reg.idx[0].offset) >= 32)
        {
            nvfp_fail(ctx, "sampler register");
            return false;
        }
        tex->shadow = !!(reg_maps->sampler_comparison_mode & (1u << sampler_idx));
    }
    if ((tex->own = nvfp_find_sampler_entry(ctx, resource_idx, sampler_idx)) >= 64
            || map->entries[tex->own].bind_idx >= 0x1000)
    {
        nvfp_fail(ctx, "sampler map entry");
        return false;
    }
    tex->entry = tex->own;
    tex->resource_type = reg_maps->resource_info[resource_idx].type;
    switch (reg_maps->resource_info[resource_idx].data_type)
    {
        case WINED3D_DATA_FLOAT:
        case WINED3D_DATA_UNORM:
        case WINED3D_DATA_SNORM: tex->type = "F"; tex->is_float = true; break;
        case WINED3D_DATA_INT:   tex->type = "S"; break;
        case WINED3D_DATA_UINT:  tex->type = "U"; break;
        default:
            nvfp_fail(ctx, "texture data type");
            return false;
    }
    if (ctx->samplers && ctx->samplers->alias && tex->own < WINED3D_MAX_SAMPLER_ALIASES
            && ctx->samplers->alias[tex->own])
    {
        alias = ctx->samplers->alias[tex->own] - 1u;
        if (alias == WINED3D_SAMPLER_ALIAS_CONSTANT)
        {
            tex->constant = true;
            ctx->uses->constant_mask |= (uint64_t)1 << tex->own;
            return true;
        }
        /* The merged buffer texture holds buffer views only; an entry past the masks' bits is not followed. */
        if (alias >= map->count || alias >= 64 || map->entries[alias].bind_idx >= 0x1000)
        {
            nvfp_fail(ctx, "sampler that reads the merged buffer texture");
            return false;
        }
        tex->entry = alias;
    }
    if (ctx->samplers && tex->entry < 32 && (ctx->samplers->pool_mask & (1u << tex->entry)))
    {
        if (tex->resource_type != WINED3D_SHADER_RESOURCE_TEXTURE_2D || tex->shadow || tex->entry != tex->own)
        {
            nvfp_fail(ctx, "texture pool sampler");
            return false;
        }
        tex->pool = true;
        ctx->uses->pool_mask |= 1u << tex->entry;
    }
    switch (tex->resource_type)
    {
        case WINED3D_SHADER_RESOURCE_TEXTURE_1D:
            tex->target = tex->shadow ? "SHADOW1D" : "1D";
            break;
        case WINED3D_SHADER_RESOURCE_TEXTURE_1DARRAY:
            tex->target = tex->shadow ? "SHADOWARRAY1D" : "ARRAY1D";
            break;
        case WINED3D_SHADER_RESOURCE_TEXTURE_2D:
            tex->target = tex->pool ? "ARRAY2D" : tex->shadow ? "SHADOW2D" : "2D";
            break;
        case WINED3D_SHADER_RESOURCE_TEXTURE_2DARRAY:
            tex->target = tex->shadow ? "SHADOWARRAY2D" : "ARRAY2D";
            break;
        case WINED3D_SHADER_RESOURCE_TEXTURE_3D:
            tex->target = tex->shadow ? NULL : "3D";
            break;
        case WINED3D_SHADER_RESOURCE_TEXTURE_CUBE:
            tex->target = tex->shadow ? "SHADOWCUBE" : "CUBE";
            break;
        case WINED3D_SHADER_RESOURCE_TEXTURE_CUBEARRAY:
            tex->target = tex->shadow ? "SHADOWARRAYCUBE" : "ARRAYCUBE";
            break;
        case WINED3D_SHADER_RESOURCE_TEXTURE_2DMS:
            tex->target = tex->shadow ? NULL : "2DMS";
            break;
        case WINED3D_SHADER_RESOURCE_TEXTURE_2DMSARRAY:
            tex->target = tex->shadow ? NULL : "ARRAY2DMS";
            break;
        default:
            tex->target = NULL;
            break;
    }
    if (!tex->target)
    {
        nvfp_fail(ctx, "texture target");
        return false;
    }
    ctx->uses->sampler_mask |= (uint64_t)1 << tex->entry;
    snprintf(tex->name, sizeof(tex->name), "@NVFPTEX%u@", map->entries[tex->entry].bind_idx);
    return true;
}

/* A pair's uniform of wined3d's GLSL: <prefix>_levels[bind index] ("levels") or <prefix>_const<bind index>[i],
 * as a token the program link resolves (glsl_shader.c, shader_glsl_nvfp_resolve()). */
static void nvfp_levels_uniform(struct nvfp_ctx *ctx, char *out, size_t size, unsigned int entry)
{
    ctx->uses->levels_mask |= (uint64_t)1 << entry;
    snprintf(out, size, "@NVFPUNI:%s_levels[%u]@", nvfp_glsl_prefix(ctx->type),
            ctx->reg_maps->sampler_map.entries[entry].bind_idx);
}

static void nvfp_constant_uniform(struct nvfp_ctx *ctx, char *out, size_t size, const struct nvfp_texture *tex,
        unsigned int i)
{
    snprintf(out, size, "@NVFPUNI:%s_const%u[%u]@", nvfp_glsl_prefix(ctx->type),
            ctx->reg_maps->sampler_map.entries[tex->own].bind_idx, i);
}

/* Copies a whole source to NVT<t>, a texture instruction's float ("is_float") or integer operand, with a move of
 * that type: TXD on SHADOWARRAY2D and SHADOWCUBE targets reads coordinates that an integer move (MOV.U) wrote
 * wrongly (~/WineskinTests/nvexpand/tex/NOTES.md). */
static void nvfp_copy_src(struct nvfp_ctx *ctx, unsigned int t, const struct wined3d_shader_src_param *src,
        bool is_float)
{
    char s[128];

    ctx->float_imm = is_float;
    nvfp_src(ctx, s, sizeof(s), src);
    ctx->float_imm = false;
    nvfp_line(ctx, "MOV.%s NVT%u, %s;\n", is_float ? "F" : src->modifiers != WINED3DSPSM_NONE ? "S" : "U",
            nvfp_scratch(ctx, t), s);
}

/* Copies component 0 of a source to "dst" (a scratch register's component), as nvfp_copy_src() does. */
static void nvfp_copy_scalar(struct nvfp_ctx *ctx, const char *dst, const struct wined3d_shader_src_param *src,
        bool is_float)
{
    char s[128];

    ctx->float_imm = is_float;
    nvfp_src_scalar(ctx, s, sizeof(s), src, 0);
    ctx->float_imm = false;
    nvfp_line(ctx, "MOV.%s %s, %s;\n", is_float ? "F" : src->modifiers != WINED3DSPSM_NONE ? "S" : "U", dst, s);
}

/* The instruction's immediate texel offset as the operand of TEX, TXB, TXL, TXF and TXG, ", offset({u, v, w,
 * 0})", or with "tuple" as TXD takes it, ", (u, v)" with as many components as the target has coordinates
 * offset; empty without an offset. */
static void nvfp_texel_offset(const struct wined3d_shader_instruction *ins, const struct nvfp_texture *tex,
        bool tuple, char *out, size_t size)
{
    const struct wined3d_shader_texel_offset *o = &ins->texel_offset;

    out[0] = 0;
    if (!wined3d_shader_instruction_has_texel_offset(ins))
        return;
    if (!tuple)
    {
        snprintf(out, size, ", offset({%d, %d, %d, 0})", o->u, o->v, o->w);
        return;
    }
    switch (tex->resource_type)
    {
        case WINED3D_SHADER_RESOURCE_TEXTURE_1D:
        case WINED3D_SHADER_RESOURCE_TEXTURE_1DARRAY:
            snprintf(out, size, ", (%d)", o->u);
            break;
        case WINED3D_SHADER_RESOURCE_TEXTURE_3D:
            snprintf(out, size, ", (%d, %d, %d)", o->u, o->v, o->w);
            break;
        default:
            snprintf(out, size, ", (%d, %d)", o->u, o->v);
            break;
    }
}

/* Writes NVT<t> to the instruction's destination: destination component c gets component c of "swizzle" (the
 * resource swizzle), or with "replicate" component x (a comparison's result). A saturated destination of a float
 * result is clamped. */
static void nvfp_texture_result(struct nvfp_ctx *ctx, const struct wined3d_shader_instruction *ins, unsigned int t,
        uint32_t swizzle, bool replicate, bool is_float)
{
    const struct wined3d_shader_dst_param *dst = &ins->dst[0];
    bool sat = dst->modifiers & WINED3DSPDM_SATURATE;
    char opcode[32], d[128];
    unsigned int c;

    if (dst->reg.type == WINED3DSPR_NULL)
        return;
    if (sat && !is_float)
    {
        nvfp_fail(ctx, "saturate on an integer result");
        return;
    }
    nvfp_opcode(ctx, opcode, sizeof(opcode), "MOV", sat ? "F" : "U", dst);
    nvfp_dst(ctx, d, sizeof(d), dst);
    for (c = 0; c < 4; ++c)
    {
        if (!(dst->write_mask & (WINED3DSP_WRITEMASK_0 << c)))
            continue;
        nvfp_dst_component(ctx, d, sizeof(d), dst, c);
        nvfp_line(ctx, "%s %s, NVT%u.%c;\n", opcode, d, t,
                nvfp_comp[replicate ? 0 : nvfp_swizzle_component(swizzle, c)]);
    }
}

/* A pair that reads a texture's copy in an array samples at the coordinates in NVT6.xy clamped to the texel
 * centres of the image, scaled to its part of the layer, and with the layer in .z, as wined3d's GLSL does
 * (glsl_shader.c, shader_glsl_sample(); texture_pool_gl.c): the uniform's x and y are the image's width and
 * height in texels, z its layer. */
static void nvfp_pool_coord(struct nvfp_ctx *ctx, const struct nvfp_texture *tex)
{
    char pool[48];

    snprintf(pool, sizeof(pool), "@NVFPUNI:%s_pool%u@", nvfp_glsl_prefix(ctx->type), tex->entry);
    nvfp_scratch(ctx, 4);
    nvfp_scratch(ctx, 5);
    nvfp_line(ctx, "DIV.F NVT5.x, {0.5, 0.5, 0.5, 0.5}, %s.x;\nDIV.F NVT5.y, {0.5, 0.5, 0.5, 0.5}, %s.y;\n"
            "ADD.F NVT5.zw, {1, 1, 1, 1}, -NVT5.xxxy;\nMAX.F NVT6.xy, NVT6, NVT5;\nMIN.F NVT6.xy, NVT6, NVT5.zwzw;\n"
            "MUL.F NVT6.xy, NVT6, %s;\n", pool, pool, pool);
    nvfp_line(ctx, "TXQ NVT4, {0, 0, 0, 0}, %s, ARRAY2D;\nI2F.S NVT4.xy, NVT4;\n"
            "DIV.F NVT6.x, NVT6, NVT4.x;\nDIV.F NVT6.y, NVT6, NVT4.y;\nMOV.F NVT6.z, %s.z;\n", tex->name, pool);
}

/* The value of a pair read as a constant for a sample or gather: its bits, each component or four copies of
 * component "gather" (>= 0), into NVT7. */
static void nvfp_constant_value(struct nvfp_ctx *ctx, const struct nvfp_texture *tex, int gather)
{
    char value[48];

    nvfp_constant_uniform(ctx, value, sizeof(value), tex, 0);
    nvfp_scratch(ctx, 7);
    if (gather >= 0)
        nvfp_line(ctx, "MOV.U NVT7, %s.%c;\n", value, nvfp_comp[gather & 3]);
    else
        nvfp_line(ctx, "MOV.U NVT7, %s;\n", value);
}

/* sample, sample_b, sample_l and sample_d. */
static void nvfp_sample(struct nvfp_ctx *ctx, const struct wined3d_shader_instruction *ins)
{
    char offset[48], s[128];
    struct nvfp_texture tex;

    if (ins->src_count < (ins->handler_idx == WINED3DSIH_SAMPLE_GRAD ? 5u
            : ins->handler_idx == WINED3DSIH_SAMPLE ? 3u : 4u))
    {
        nvfp_fail(ctx, "operand count");
        return;
    }
    if (!nvfp_texture(ctx, &ins->src[1], &ins->src[2], &tex))
        return;
    if (tex.shadow || nvfp_texture_multisampled(tex.resource_type))
    {
        nvfp_fail(ctx, "sample of a comparison sampler or a multisample texture");
        return;
    }
    if (tex.constant)
    {
        nvfp_constant_value(ctx, &tex, -1);
        nvfp_texture_result(ctx, ins, 7, ins->src[1].swizzle, false, tex.is_float);
        return;
    }
    nvfp_scratch(ctx, 7);
    nvfp_copy_src(ctx, 6, &ins->src[0], true);
    if (tex.pool)
    {
        if (wined3d_shader_instruction_has_texel_offset(ins) || ins->handler_idx == WINED3DSIH_SAMPLE_GRAD)
        {
            nvfp_fail(ctx, "texture pool sampler");
            return;
        }
        nvfp_pool_coord(ctx, &tex);
    }
    switch (ins->handler_idx)
    {
        case WINED3DSIH_SAMPLE:
            nvfp_texel_offset(ins, &tex, false, offset, sizeof(offset));
            nvfp_line(ctx, "TEX.%s NVT7, NVT6, %s, %s%s;\n", tex.type, tex.name, tex.target, offset);
            break;

        /* The bias or level of detail is the coordinates' w, or for a cube array, whose coordinates take four
         * components, a second operand. */
        case WINED3DSIH_SAMPLE_B:
        case WINED3DSIH_SAMPLE_LOD:
            nvfp_texel_offset(ins, &tex, false, offset, sizeof(offset));
            if (tex.resource_type == WINED3D_SHADER_RESOURCE_TEXTURE_CUBEARRAY)
            {
                nvfp_copy_scalar(ctx, "NVT5.x", &ins->src[3], true);
                nvfp_scratch(ctx, 5);
                strcpy(s, "NVT5.x, ");
            }
            else
            {
                nvfp_copy_scalar(ctx, "NVT6.w", &ins->src[3], true);
                s[0] = 0;
            }
            nvfp_line(ctx, "%s.%s NVT7, NVT6, %s%s, %s%s;\n", ins->handler_idx == WINED3DSIH_SAMPLE_B ? "TXB" : "TXL",
                    tex.type, s, tex.name, tex.target, offset);
            break;

        default:
            nvfp_copy_src(ctx, 4, &ins->src[3], true);
            nvfp_copy_src(ctx, 5, &ins->src[4], true);
            nvfp_texel_offset(ins, &tex, true, offset, sizeof(offset));
            nvfp_line(ctx, "TXD.%s NVT7, NVT6, NVT4, NVT5, %s, %s%s;\n", tex.type, tex.name, tex.target, offset);
            break;
    }
    nvfp_texture_result(ctx, ins, 7, ins->src[1].swizzle, false, tex.is_float);
}

/* Where a comparison's reference goes for a shadow target: the coordinates' z or w, or for a cube array a second
 * operand, NVT5.x. */
static const char *nvfp_reference_component(const struct nvfp_texture *tex)
{
    switch (tex->resource_type)
    {
        case WINED3D_SHADER_RESOURCE_TEXTURE_1D:
        case WINED3D_SHADER_RESOURCE_TEXTURE_1DARRAY:
        case WINED3D_SHADER_RESOURCE_TEXTURE_2D:
            return "NVT6.z";
        case WINED3D_SHADER_RESOURCE_TEXTURE_CUBEARRAY:
            return "NVT5.x";
        default:
            return "NVT6.w";
    }
}

/* sample_c and sample_c_lz: the comparison's result, which the lookup writes to x, in every component. sample_c_lz
 * samples level 0: TXL takes
 * its level in w, which a 2D array's or cube's coordinates and reference fill, so those sample with zero
 * gradients, as wined3d's GLSL does (shader_glsl_gen_sample_c_lz_emulation()); a cube array samples at the level
 * the derivatives give, as there (shader_glsl_sample_c()). */
static void nvfp_sample_c(struct nvfp_ctx *ctx, const struct wined3d_shader_instruction *ins)
{
    struct nvfp_texture tex;
    const char *reference;
    char offset[48];

    if (ins->src_count < 4)
    {
        nvfp_fail(ctx, "operand count");
        return;
    }
    if (!nvfp_texture(ctx, &ins->src[1], &ins->src[2], &tex))
        return;
    if (!tex.shadow || tex.constant || tex.pool)
    {
        nvfp_fail(ctx, "comparison without a comparison sampler");
        return;
    }
    nvfp_scratch(ctx, 5);
    nvfp_scratch(ctx, 7);
    nvfp_copy_src(ctx, 6, &ins->src[0], true);
    reference = nvfp_reference_component(&tex);
    nvfp_copy_scalar(ctx, reference, &ins->src[3], true);
    if (tex.resource_type == WINED3D_SHADER_RESOURCE_TEXTURE_CUBEARRAY)
    {
        nvfp_line(ctx, "TEX.F NVT7.x, NVT6, NVT5.x, %s, %s;\n", tex.name, tex.target);
    }
    else if (ins->handler_idx == WINED3DSIH_SAMPLE_C)
    {
        nvfp_texel_offset(ins, &tex, false, offset, sizeof(offset));
        nvfp_line(ctx, "TEX.F NVT7.x, NVT6, %s, %s%s;\n", tex.name, tex.target, offset);
    }
    else if (!strcmp(reference, "NVT6.z"))
    {
        nvfp_texel_offset(ins, &tex, false, offset, sizeof(offset));
        nvfp_line(ctx, "MOV.F NVT6.w, {0, 0, 0, 0}.x;\nTXL.F NVT7.x, NVT6, %s, %s%s;\n", tex.name, tex.target, offset);
    }
    else
    {
        nvfp_texel_offset(ins, &tex, true, offset, sizeof(offset));
        nvfp_line(ctx, "TXD.F NVT7.x, NVT6, {0, 0, 0, 0}.x, {0, 0, 0, 0}.x, %s, %s%s;\n", tex.name, tex.target, offset);
    }
    nvfp_texture_result(ctx, ins, 7, WINED3DSP_NOSWIZZLE, true, true);
}

/* ld and ld2dms from a texture: the level of detail in the coordinates' w (for ld2dms level 0), for a
 * multisample texture the sample index of the third operand there, which wined3d's GLSL adds an offset to the
 * coordinates for (shader_glsl_ld()). A pair read as a constant gives its value at texel 0 of level 0 and of the
 * first layer, zero elsewhere and without a view. */
static void nvfp_texture_load(struct nvfp_ctx *ctx, const struct wined3d_shader_instruction *ins)
{
    const struct wined3d_shader_texel_offset *o = &ins->texel_offset;
    bool ms, ld2dms = ins->handler_idx == WINED3DSIH_LD2DMS;
    struct nvfp_texture tex;
    char offset[48];

    if (ins->src_count < (ld2dms ? 3u : 2u))
    {
        nvfp_fail(ctx, "operand count");
        return;
    }
    if (!nvfp_texture(ctx, &ins->src[1], NULL, &tex))
        return;
    if (tex.pool)
    {
        nvfp_fail(ctx, "texture pool sampler");
        return;
    }
    if ((ms = nvfp_texture_multisampled(tex.resource_type)) && ins->src_count < 3)
    {
        nvfp_fail(ctx, "multisample load without a sample index");
        return;
    }
    nvfp_scratch(ctx, 7);
    nvfp_copy_src(ctx, 6, &ins->src[0], false);
    if (tex.constant)
    {
        static const unsigned int coord_sizes[] = {[WINED3D_SHADER_RESOURCE_TEXTURE_1D] = 1,
                [WINED3D_SHADER_RESOURCE_TEXTURE_2D] = 2, [WINED3D_SHADER_RESOURCE_TEXTURE_3D] = 3,
                [WINED3D_SHADER_RESOURCE_TEXTURE_CUBE] = 3, [WINED3D_SHADER_RESOURCE_TEXTURE_1DARRAY] = 2,
                [WINED3D_SHADER_RESOURCE_TEXTURE_2DARRAY] = 3};
        static const unsigned int offset_sizes[] = {[WINED3D_SHADER_RESOURCE_TEXTURE_1D] = 1,
                [WINED3D_SHADER_RESOURCE_TEXTURE_2D] = 2, [WINED3D_SHADER_RESOURCE_TEXTURE_3D] = 3,
                [WINED3D_SHADER_RESOURCE_TEXTURE_CUBE] = 3, [WINED3D_SHADER_RESOURCE_TEXTURE_1DARRAY] = 1,
                [WINED3D_SHADER_RESOURCE_TEXTURE_2DARRAY] = 2};
        int offsets[3] = {o->u, o->v, o->w};
        char value[48], sizes[48];
        unsigned int c, coord_size, offset_size;

        if (tex.resource_type >= ARRAY_SIZE(coord_sizes) || !(coord_size = coord_sizes[tex.resource_type]))
        {
            nvfp_fail(ctx, "constant texture load");
            return;
        }
        offset_size = offset_sizes[tex.resource_type];
        for (c = offset_size; c < 3; ++c)
            offsets[c] = 0;
        nvfp_constant_uniform(ctx, value, sizeof(value), &tex, 0);
        nvfp_constant_uniform(ctx, sizes, sizeof(sizes), &tex, 1);
        nvfp_scratch(ctx, 4);
        nvfp_scratch(ctx, 5);
        ctx->uses_cc = true;
        /* NVT4.x: non-zero where a coordinate or the level is not zero, or the pair has no view (no levels). */
        nvfp_line(ctx, "ADD.S NVT6.xyz, NVT6, {%d, %d, %d, 0};\nSNE.U NVT5, NVT6, {0, 0, 0, 0};\n"
                "SEQ.U NVT4.x, %s.w, {0, 0, 0, 0}.x;\nOR.U NVT4.x, NVT4.x, NVT5.w;\n",
                offsets[0], offsets[1], offsets[2], sizes);
        for (c = 0; c < coord_size; ++c)
            nvfp_line(ctx, "OR.U NVT4.x, NVT4.x, NVT5.%c;\n", nvfp_comp[c]);
        nvfp_line(ctx, "MOV.U NVT7, {0, 0, 0, 0};\nMOV.U.CC RC.x, NVT4.x;\nMOV.U NVT7(EQ.x), %s;\n", value);
        nvfp_texture_result(ctx, ins, 7, ins->src[1].swizzle, false, tex.is_float);
        return;
    }
    if (ms)
    {
        nvfp_copy_scalar(ctx, "NVT6.w", &ins->src[2], false);
        if (wined3d_shader_instruction_has_texel_offset(ins))
            nvfp_line(ctx, "ADD.S NVT6.xy, NVT6, {%d, %d, 0, 0};\n", o->u, o->v);
        nvfp_line(ctx, "TXFMS.%s NVT7, NVT6, %s, %s;\n", tex.type, tex.name, tex.target);
    }
    else
    {
        if (ld2dms)
            nvfp_line(ctx, "MOV.U NVT6.w, {0, 0, 0, 0}.x;\n");
        nvfp_texel_offset(ins, &tex, false, offset, sizeof(offset));
        nvfp_line(ctx, "TXF.%s NVT7, NVT6, %s, %s%s;\n", tex.type, tex.name, tex.target, offset);
    }
    nvfp_texture_result(ctx, ins, 7, ins->src[1].swizzle, false, tex.is_float);
}

/* gather4, gather4_c, gather4_po and gather4_po_c: the component the sampler's swizzle selects of the four texels,
 * for a comparison the first component's comparisons (as wined3d's GLSL, whose comparing textureGather() has no
 * component). gather4_po's offsets are the low six bits of each component, sign-extended, as Direct3D takes them.
 * A pair read as a constant gathers four copies of its value's component. */
static void nvfp_gather(struct nvfp_ctx *ctx, const struct wined3d_shader_instruction *ins)
{
    bool po = ins->handler_idx == WINED3DSIH_GATHER4_PO || ins->handler_idx == WINED3DSIH_GATHER4_PO_C;
    bool comparison = ins->handler_idx == WINED3DSIH_GATHER4_C || ins->handler_idx == WINED3DSIH_GATHER4_PO_C;
    unsigned int r = po ? 2 : 1, component;
    char offset[48], name[32], s[16];
    struct nvfp_texture tex;

    if (ins->src_count < r + 2 + comparison)
    {
        nvfp_fail(ctx, "operand count");
        return;
    }
    if (!nvfp_texture(ctx, &ins->src[r], &ins->src[r + 1], &tex))
        return;
    component = comparison ? 0 : nvfp_swizzle_component(ins->src[r + 1].swizzle, 0);
    if (comparison != tex.shadow || tex.pool || (comparison && tex.constant)
            || (tex.resource_type != WINED3D_SHADER_RESOURCE_TEXTURE_2D
            && tex.resource_type != WINED3D_SHADER_RESOURCE_TEXTURE_2DARRAY
            && tex.resource_type != WINED3D_SHADER_RESOURCE_TEXTURE_CUBE
            && tex.resource_type != WINED3D_SHADER_RESOURCE_TEXTURE_CUBEARRAY))
    {
        nvfp_fail(ctx, "gather");
        return;
    }
    if (tex.constant)
    {
        nvfp_constant_value(ctx, &tex, component);
        nvfp_texture_result(ctx, ins, 7, ins->src[r].swizzle, false, tex.is_float);
        return;
    }
    nvfp_scratch(ctx, 5);
    nvfp_scratch(ctx, 7);
    nvfp_copy_src(ctx, 6, &ins->src[0], true);
    s[0] = 0;
    if (comparison)
    {
        const char *reference = nvfp_reference_component(&tex);

        nvfp_copy_scalar(ctx, reference, &ins->src[r + 2], true);
        if (!strcmp(reference, "NVT5.x"))
            strcpy(s, "NVT5.x, ");
    }
    if (po)
    {
        nvfp_copy_src(ctx, 4, &ins->src[1], false);
        nvfp_line(ctx, "SHL.U NVT4, NVT4, {26, 0, 0, 0}.x;\nSHR.S NVT4, NVT4, {26, 0, 0, 0}.x;\n");
        strcpy(offset, ", offset(NVT4)");
    }
    else
    {
        nvfp_texel_offset(ins, &tex, false, offset, sizeof(offset));
    }
    snprintf(name, sizeof(name), "%s%s%c", tex.name, component ? "." : "", component ? nvfp_comp[component] : 0);
    nvfp_line(ctx, "TXG.%s NVT7, NVT6, %s%s, %s%s;\n", tex.type, s, name, tex.target, offset);
    nvfp_texture_result(ctx, ins, 7, ins->src[r].swizzle, false, tex.is_float);
}

/* resinfo of a texture: at the level of the first operand, its size in each dimension the resource type has
 * (zero in the others), and its level count, which wined3d's GLSL reads from <prefix>_levels[] (glsl_shader.c,
 * shader_glsl_load_level_counts()), 1 for a multisample texture; as floats, or with _uint unsigned integers. A
 * pair read as a constant has its sizes and level count in its uniform's [1]: sizes at level 0, zero at others. */
static void nvfp_resinfo(struct nvfp_ctx *ctx, const struct wined3d_shader_instruction *ins)
{
    static const unsigned int sizes[] =
    {
        [WINED3D_SHADER_RESOURCE_TEXTURE_1D] = 1, [WINED3D_SHADER_RESOURCE_TEXTURE_2D] = 2,
        [WINED3D_SHADER_RESOURCE_TEXTURE_2DMS] = 2, [WINED3D_SHADER_RESOURCE_TEXTURE_3D] = 3,
        [WINED3D_SHADER_RESOURCE_TEXTURE_CUBE] = 2, [WINED3D_SHADER_RESOURCE_TEXTURE_1DARRAY] = 2,
        [WINED3D_SHADER_RESOURCE_TEXTURE_2DARRAY] = 3, [WINED3D_SHADER_RESOURCE_TEXTURE_2DMSARRAY] = 3,
        [WINED3D_SHADER_RESOURCE_TEXTURE_CUBEARRAY] = 3,
    };
    bool is_uint = ins->flags == WINED3DSI_RESINFO_UINT;
    char levels[48], lod[128], mask[8];
    struct nvfp_texture tex;
    unsigned int size;

    if (ins->src_count < 2 || ins->src[1].reg.type != WINED3DSPR_RESOURCE || (ins->flags && !is_uint))
    {
        nvfp_fail(ctx, "resinfo of an unordered access view or with _rcpFloat");
        return;
    }
    if (!nvfp_texture(ctx, &ins->src[1], NULL, &tex))
        return;
    if (tex.resource_type >= ARRAY_SIZE(sizes) || !(size = sizes[tex.resource_type]) || tex.pool)
    {
        nvfp_fail(ctx, "resinfo resource type");
        return;
    }
    nvfp_scratch(ctx, 5);
    nvfp_scratch(ctx, 7);
    nvfp_src_scalar(ctx, lod, sizeof(lod), &ins->src[0], 0);
    if (tex.constant)
    {
        nvfp_constant_uniform(ctx, levels, sizeof(levels), &tex, 1);
        nvfp_write_mask(mask, (WINED3DSP_WRITEMASK_0 << size) - 1);
        nvfp_line(ctx, "MOV.U NVT7, {0, 0, 0, 0};\nSEQ.U NVT5.x, %s, {0, 0, 0, 0}.x;\n"
                "AND.U NVT7%s, %s, NVT5.x;\nMOV.U NVT7.w, %s.w;\n", lod, mask, levels, levels);
    }
    else
    {
        nvfp_scratch(ctx, 6);
        nvfp_line(ctx, "MOV.U NVT6, {0, 0, 0, 0};\nMOV.U NVT6.x, %s;\nTXQ NVT7, NVT6.x, %s, %s;\n",
                lod, tex.name, tex.target);
        if (size < 3)
        {
            nvfp_write_mask(mask, WINED3DSP_WRITEMASK_2 | (size < 2 ? WINED3DSP_WRITEMASK_1 : 0));
            nvfp_line(ctx, "MOV.U NVT7%s, {0, 0, 0, 0};\n", mask);
        }
        if (nvfp_texture_multisampled(tex.resource_type))
        {
            nvfp_line(ctx, "MOV.U NVT7.w, {1, 0, 0, 0}.x;\n");
        }
        else
        {
            nvfp_levels_uniform(ctx, levels, sizeof(levels), tex.own);
            nvfp_line(ctx, "MOV.U NVT7.w, %s.x;\n", levels);
        }
    }
    if (!is_uint)
        nvfp_line(ctx, "I2F.U NVT7, NVT7;\n");
    nvfp_texture_result(ctx, ins, 7, ins->src[1].swizzle, false, !is_uint);
}

/* sampleinfo: the sample count of a texture, which wined3d's GLSL reads from <prefix>_levels[] for a multisample
 * texture (glsl_shader.c, shader_glsl_append_sample_count()) and is 1 for another, or of the render target,
 * gl_NumSamples (at least 1), as floats or with _uint unsigned integers. */
static void nvfp_sample_info(struct nvfp_ctx *ctx, const struct wined3d_shader_instruction *ins)
{
    const struct wined3d_shader_src_param *src = &ins->src[0];
    bool is_uint = ins->flags == WINED3DSI_SAMPLE_INFO_UINT;
    unsigned int resource_idx, entry;
    char levels[48];

    if (ins->src_count < 1 || (ins->flags && !is_uint))
    {
        nvfp_fail(ctx, "sampleinfo");
        return;
    }
    nvfp_scratch(ctx, 7);
    nvfp_line(ctx, "MOV.U NVT7, {0, 0, 0, 0};\n");
    if (src->reg.type == WINED3DSPR_RASTERIZER)
    {
        if (ctx->type != WINED3D_SHADER_TYPE_PIXEL)
        {
            nvfp_fail(ctx, "sampleinfo of the render target outside the pixel stage");
            return;
        }
        nvfp_line(ctx, "MAX.S NVT7.x, state.multisample.samples.x, {1, 0, 0, 0}.x;\n");
    }
    else if (src->reg.type != WINED3DSPR_RESOURCE || src->reg.idx[0].rel_addr
            || (resource_idx = src->reg.idx[0].offset) >= ARRAY_SIZE(ctx->reg_maps->resource_info))
    {
        nvfp_fail(ctx, "sampleinfo register");
        return;
    }
    else if (!nvfp_texture_multisampled(ctx->reg_maps->resource_info[resource_idx].type))
    {
        nvfp_line(ctx, "MOV.U NVT7.x, {1, 0, 0, 0}.x;\n");
    }
    else
    {
        if ((entry = nvfp_find_sampler_entry(ctx, resource_idx, WINED3D_SAMPLER_DEFAULT)) >= 64)
        {
            nvfp_fail(ctx, "sampler map entry");
            return;
        }
        nvfp_levels_uniform(ctx, levels, sizeof(levels), entry);
        nvfp_line(ctx, "MOV.U NVT7.x, %s.x;\n", levels);
    }
    if (!is_uint)
        nvfp_line(ctx, "I2F.U NVT7, NVT7;\n");
    nvfp_texture_result(ctx, ins, 7, src->swizzle, false, !is_uint);
}

/* lod: the level of detail a sample at the coordinates reads (clamped to the texture's levels) in x and the one
 * it computes in y, as textureQueryLOD() gives them; z and w are zero. */
static void nvfp_lod(struct nvfp_ctx *ctx, const struct wined3d_shader_instruction *ins)
{
    struct nvfp_texture tex;

    if (ins->src_count < 3 || ctx->type != WINED3D_SHADER_TYPE_PIXEL)
    {
        nvfp_fail(ctx, "lod outside the pixel stage");
        return;
    }
    if (!nvfp_texture(ctx, &ins->src[1], &ins->src[2], &tex))
        return;
    if (tex.constant || tex.pool || nvfp_texture_multisampled(tex.resource_type))
    {
        nvfp_fail(ctx, "lod of a constant, pool or multisample sampler");
        return;
    }
    nvfp_scratch(ctx, 7);
    nvfp_copy_src(ctx, 6, &ins->src[0], true);
    nvfp_line(ctx, "LOD.F NVT7, NVT6, %s, %s;\nMOV.U NVT7.zw, {0, 0, 0, 0};\n", tex.name, tex.target);
    nvfp_texture_result(ctx, ins, 7, ins->src[1].swizzle, false, true);
}

/* ------------------------------------------------------------------ */
/* Dispatch.                                                          */
/* ------------------------------------------------------------------ */

/* A return before the shader's end, inside if blocks: what the stage does at its end, then RET, which ends
 * the program (its call stack is empty). A vertex or domain shader's end writes its outputs
 * (@NVFPEPILOGUE@), a pixel shader's is @NVFPPSEND@, both replaced by the caller (glsl_shader.c); a geometry
 * shader has written its vertices. Not inside a loop, where RET would leave the loop's state behind, nor in a
 * hull shader's phases (nvfp_generate_hull()). */
static void nvfp_early_return(struct nvfp_ctx *ctx)
{
    if (ctx->loop_depth)
    {
        nvfp_fail(ctx, "ret inside a loop");
        return;
    }
    if (ctx->type == WINED3D_SHADER_TYPE_HULL)
    {
        nvfp_fail(ctx, "ret inside a hull shader phase's if block");
        return;
    }
    if (ctx->type == WINED3D_SHADER_TYPE_VERTEX || ctx->type == WINED3D_SHADER_TYPE_DOMAIN)
        nvfp_line(ctx, "@NVFPEPILOGUE@\n");
    else if (ctx->type == WINED3D_SHADER_TYPE_PIXEL)
        nvfp_line(ctx, "@NVFPPSEND@\n");
    nvfp_line(ctx, "RET;\n");
}

static void nvfp_handle(struct nvfp_ctx *ctx, const struct wined3d_shader_instruction *ins)
{
    ctx->rel_count = 0;
    if (ctx->ended && ins->handler_idx != WINED3DSIH_NOP)
    {
        /* An instruction after the program's ret: an early return, which the
         * structured NV flow has no form for here. */
        nvfp_fail(ctx, "instruction after ret");
        return;
    }

    switch (ins->handler_idx)
    {
        /* Declarations carry no code. */
        case WINED3DSIH_DCL:
        case WINED3DSIH_DCL_CONSTANT_BUFFER:
        case WINED3DSIH_DCL_GLOBAL_FLAGS:
        case WINED3DSIH_DCL_INPUT:
        case WINED3DSIH_DCL_INPUT_PS:
        case WINED3DSIH_DCL_INPUT_PS_SIV:
        case WINED3DSIH_DCL_INPUT_PS_SGV:
        case WINED3DSIH_DCL_INPUT_SGV:
        case WINED3DSIH_DCL_INPUT_SIV:
        case WINED3DSIH_DCL_OUTPUT_SIV:
        case WINED3DSIH_DCL_INPUT_PRIMITIVE:
        case WINED3DSIH_DCL_OUTPUT_TOPOLOGY:
        case WINED3DSIH_DCL_VERTICES_OUT:
        case WINED3DSIH_DCL_GS_INSTANCES:
        case WINED3DSIH_DCL_STREAM:
        case WINED3DSIH_DCL_TESSELLATOR_DOMAIN:
        case WINED3DSIH_DCL_INPUT_CONTROL_POINT_COUNT:
        case WINED3DSIH_DCL_OUTPUT:
        case WINED3DSIH_DCL_RESOURCE_RAW:
        case WINED3DSIH_DCL_RESOURCE_STRUCTURED:
        case WINED3DSIH_DCL_SAMPLER:
        case WINED3DSIH_DCL_TEMPS:
        case WINED3DSIH_DCL_UAV_RAW:
        case WINED3DSIH_DCL_UAV_STRUCTURED:
        case WINED3DSIH_DCL_UAV_TYPED:
        case WINED3DSIH_DCL_INDEXABLE_TEMP:
        case WINED3DSIH_DCL_HS_FORK_PHASE_INSTANCE_COUNT:
        case WINED3DSIH_DCL_HS_JOIN_PHASE_INSTANCE_COUNT:
        case WINED3DSIH_DCL_HS_MAX_TESSFACTOR:
        case WINED3DSIH_DCL_INDEX_RANGE:
        case WINED3DSIH_DCL_OUTPUT_CONTROL_POINT_COUNT:
        case WINED3DSIH_DCL_TESSELLATOR_OUTPUT_PRIMITIVE:
        case WINED3DSIH_DCL_TESSELLATOR_PARTITIONING:
        case WINED3DSIH_HS_CONTROL_POINT_PHASE:
        case WINED3DSIH_HS_DECLS:
        case WINED3DSIH_HS_FORK_PHASE:
        case WINED3DSIH_HS_JOIN_PHASE:
        case WINED3DSIH_DCL_IMMEDIATE_CONSTANT_BUFFER:
        case WINED3DSIH_NOP:
            break;

        /* A move is a bit copy; with a source modifier it is the float
         * operation the shader bytecode defines it as. */
        case WINED3DSIH_MOV:
            nvfp_vector(ctx, ins, "MOV", ins->src[0].modifiers == WINED3DSPSM_NONE
                    && !(ins->dst[0].modifiers & WINED3DSPDM_SATURATE) ? "U" : "F", 0, 1);
            break;
        case WINED3DSIH_MOVC: nvfp_movc(ctx, ins); break;
        case WINED3DSIH_SWAPC: nvfp_swapc(ctx, ins); break;
        case WINED3DSIH_F32TOF16: nvfp_half(ctx, ins, true); break;
        case WINED3DSIH_F16TOF32: nvfp_half(ctx, ins, false); break;

        case WINED3DSIH_IADD: nvfp_vector(ctx, ins, "ADD", "U", 0, 2); break;
        case WINED3DSIH_INEG: nvfp_negate(ctx, ins); break;
        case WINED3DSIH_AND:  nvfp_vector(ctx, ins, "AND", "U", 0, 2); break;
        case WINED3DSIH_OR:   nvfp_vector(ctx, ins, "OR", "U", 0, 2); break;
        case WINED3DSIH_XOR:  nvfp_vector(ctx, ins, "XOR", "U", 0, 2); break;
        case WINED3DSIH_NOT:  nvfp_vector(ctx, ins, "NOT", "U", 0, 1); break;
        case WINED3DSIH_UMAX: nvfp_vector(ctx, ins, "MAX", "U", 0, 2); break;
        case WINED3DSIH_UMIN: nvfp_vector(ctx, ins, "MIN", "U", 0, 2); break;
        case WINED3DSIH_IMAX: nvfp_vector(ctx, ins, "MAX", "S", 0, 2); break;
        case WINED3DSIH_IMIN: nvfp_vector(ctx, ins, "MIN", "S", 0, 2); break;
        case WINED3DSIH_IMAD: nvfp_vector(ctx, ins, "MAD", "S", 0, 3); break;
        case WINED3DSIH_COUNTBITS: nvfp_vector(ctx, ins, "BTC", "U", 0, 1); break;
        case WINED3DSIH_FIRSTBIT_LO: nvfp_vector(ctx, ins, "BTFL", "U", 0, 1); break;
        case WINED3DSIH_BFREV: nvfp_vector(ctx, ins, "BFR", "U", 0, 1); break;
        case WINED3DSIH_BFI:
        case WINED3DSIH_UBFE:
        case WINED3DSIH_IBFE: nvfp_bitfield(ctx, ins); break;
        case WINED3DSIH_FIRSTBIT_HI: nvfp_firstbit_hi(ctx, ins, "U"); break;
        case WINED3DSIH_FIRSTBIT_SHI: nvfp_firstbit_hi(ctx, ins, "S"); break;

        /* The integer multiplies and divides have two destinations: the high
         * word / quotient in dst[0] and the low word / remainder in dst[1]. */
        case WINED3DSIH_IMUL:
            nvfp_vector(ctx, ins, "MUL.HI", "S", 0, 2);
            nvfp_vector(ctx, ins, "MUL", "S", 1, 2);
            break;
        case WINED3DSIH_UMUL:
            nvfp_vector(ctx, ins, "MUL.HI", "U", 0, 2);
            nvfp_vector(ctx, ins, "MUL", "U", 1, 2);
            break;
        case WINED3DSIH_UDIV:
        {
            static const char *const ops[] = {"DIV", "MOD"};

            nvfp_divide(ctx, ins, ops, "U", 2);
            break;
        }

        case WINED3DSIH_ISHL: nvfp_shift(ctx, ins, "SHL", "U"); break;
        case WINED3DSIH_ISHR: nvfp_shift(ctx, ins, "SHR", "S"); break;
        case WINED3DSIH_USHR: nvfp_shift(ctx, ins, "SHR", "U"); break;

        case WINED3DSIH_IEQ: nvfp_compare(ctx, ins, "SEQ", "S"); break;
        case WINED3DSIH_INE: nvfp_compare(ctx, ins, "SNE", "S"); break;
        case WINED3DSIH_ILT: nvfp_compare(ctx, ins, "SLT", "S"); break;
        case WINED3DSIH_IGE: nvfp_compare(ctx, ins, "SGE", "S"); break;
        case WINED3DSIH_ULT: nvfp_compare(ctx, ins, "SLT", "U"); break;
        case WINED3DSIH_UGE: nvfp_compare(ctx, ins, "SGE", "U"); break;
        case WINED3DSIH_EQ:  nvfp_compare(ctx, ins, "SEQ", "F"); break;
        case WINED3DSIH_NE:  nvfp_compare(ctx, ins, "SNE", "F"); break;
        case WINED3DSIH_LT:  nvfp_compare(ctx, ins, "SLT", "F"); break;
        case WINED3DSIH_GE:  nvfp_compare(ctx, ins, "SGE", "F"); break;

        case WINED3DSIH_ADD: nvfp_vector(ctx, ins, "ADD", "F", 0, 2); break;
        case WINED3DSIH_MUL: nvfp_vector(ctx, ins, "MUL", "F", 0, 2); break;
        case WINED3DSIH_MAD: nvfp_vector(ctx, ins, "MAD", "F", 0, 3); break;
        case WINED3DSIH_DIV:
        {
            static const char *const ops[] = {"DIV"};

            nvfp_divide(ctx, ins, ops, "F", 1);
            break;
        }
        case WINED3DSIH_MIN: nvfp_vector(ctx, ins, "MIN", "F", 0, 2); break;
        case WINED3DSIH_MAX: nvfp_vector(ctx, ins, "MAX", "F", 0, 2); break;
        case WINED3DSIH_DP2: nvfp_vector(ctx, ins, "DP2", "F", 0, 2); break;
        case WINED3DSIH_DP3: nvfp_vector(ctx, ins, "DP3", "F", 0, 2); break;
        case WINED3DSIH_DP4: nvfp_vector(ctx, ins, "DP4", "F", 0, 2); break;
        case WINED3DSIH_FRC: nvfp_vector(ctx, ins, "FRC", "F", 0, 1); break;
        case WINED3DSIH_ROUND_NE: nvfp_vector(ctx, ins, "ROUND", "F", 0, 1); break;
        case WINED3DSIH_ROUND_NI: nvfp_vector(ctx, ins, "FLR", "F", 0, 1); break;
        case WINED3DSIH_ROUND_PI: nvfp_vector(ctx, ins, "CEIL", "F", 0, 1); break;
        case WINED3DSIH_ROUND_Z:  nvfp_vector(ctx, ins, "TRUNC", "F", 0, 1); break;
        case WINED3DSIH_DSX:
        case WINED3DSIH_DSX_COARSE:
        case WINED3DSIH_DSX_FINE:
            if (ctx->type != WINED3D_SHADER_TYPE_PIXEL)
                nvfp_fail(ctx, "derivative outside the pixel stage");
            nvfp_vector(ctx, ins, "DDX", "F", 0, 1);
            break;
        case WINED3DSIH_DSY:
        case WINED3DSIH_DSY_COARSE:
        case WINED3DSIH_DSY_FINE:
            if (ctx->type != WINED3D_SHADER_TYPE_PIXEL)
                nvfp_fail(ctx, "derivative outside the pixel stage");
            nvfp_vector(ctx, ins, "DDY", "F", 0, 1);
            break;

        case WINED3DSIH_RCP: nvfp_scalar(ctx, ins, "RCP", 0); break;
        case WINED3DSIH_SQRT: nvfp_sqrt(ctx, ins); break;
        case WINED3DSIH_RSQ: nvfp_scalar(ctx, ins, "RSQ", 0); break;
        case WINED3DSIH_EXP: nvfp_scalar(ctx, ins, "EX2", 0); break;
        case WINED3DSIH_LOG: nvfp_scalar(ctx, ins, "LG2", 0); break;
        case WINED3DSIH_SINCOS:
            if (ins->dst_count == 2 && ins->dst[0].reg.type != WINED3DSPR_NULL
                    && nvfp_same_register(&ins->dst[0].reg, &ins->src[0].reg)
                    && ins->dst[1].reg.type != WINED3DSPR_NULL)
            {
                nvfp_fail(ctx, "sincos sine overwriting its operand");
                break;
            }
            nvfp_scalar(ctx, ins, "SIN", 0);
            if (ins->dst_count == 2)
                nvfp_scalar(ctx, ins, "COS", 1);
            break;

        /* Conversions. */
        case WINED3DSIH_UTOF: nvfp_vector(ctx, ins, "I2F", "U", 0, 1); break;
        case WINED3DSIH_ITOF: nvfp_vector(ctx, ins, "I2F", "S", 0, 1); break;
        case WINED3DSIH_FTOU: nvfp_vector(ctx, ins, "TRUNC", "U", 0, 1); break;
        case WINED3DSIH_FTOI: nvfp_vector(ctx, ins, "TRUNC", "S", 0, 1); break;

        /* Flow control. */
        case WINED3DSIH_IF:
        {
            const char *cond = nvfp_condition(ctx, ins);
            nvfp_line(ctx, "IF %s;\n", cond);
            ++ctx->if_depth;
            break;
        }
        case WINED3DSIH_ELSE:    nvfp_line(ctx, "ELSE;\n"); break;
        case WINED3DSIH_ENDIF:
            nvfp_line(ctx, "ENDIF;\n");
            if (ctx->if_depth)
                --ctx->if_depth;
            break;
        case WINED3DSIH_LOOP:
            nvfp_line(ctx, "REP.S ;\n");
            ++ctx->loop_depth;
            break;
        case WINED3DSIH_ENDLOOP:
            nvfp_line(ctx, "ENDREP;\n");
            if (ctx->loop_depth)
                --ctx->loop_depth;
            break;
        case WINED3DSIH_BREAK:
            ctx->uses_cc = true;
            nvfp_line(ctx, "MOV.U.CC RC.x, {1, 0, 0, 0};\nBRK (NE.x);\n");
            break;
        case WINED3DSIH_CONTINUE:
            ctx->uses_cc = true;
            nvfp_line(ctx, "MOV.U.CC RC.x, {1, 0, 0, 0};\nCONT (NE.x);\n");
            break;
        case WINED3DSIH_BREAKC:
        case WINED3DSIH_BREAKP:
        {
            const char *cond = nvfp_condition(ctx, ins);
            nvfp_line(ctx, "BRK (%s);\n", cond);
            break;
        }
        case WINED3DSIH_CONTINUEP:
        {
            const char *cond = nvfp_condition(ctx, ins);
            nvfp_line(ctx, "CONT (%s);\n", cond);
            break;
        }
        /* A conditional discard (the shader bytecode's discard_z / discard_nz;
         * this wined3d's frontend names it texkill). */
        case WINED3DSIH_TEXKILL:
        {
            const char *cond;

            if (ctx->type != WINED3D_SHADER_TYPE_PIXEL)
            {
                nvfp_fail(ctx, "discard outside the pixel stage");
                break;
            }
            cond = nvfp_condition(ctx, ins);
            nvfp_line(ctx, "KIL %s;\n", cond);
            break;
        }

        /* The pixel stage's outputs are written where the instructions write
         * them; a vertex or domain shader's go from the NVO registers to the
         * stage's outputs in the caller's epilogue, and a geometry shader's at each
         * vertex it emits (@NVFPEMIT@, which the caller replaces with the
         * writes and the EMIT). A hull shader phase's ret ends the phase
         * (nvfp_generate_hull()). */
        case WINED3DSIH_RET:
            if (ctx->if_depth || ctx->loop_depth)
            {
                nvfp_early_return(ctx);
                break;
            }
            if (ctx->type == WINED3D_SHADER_TYPE_VERTEX || ctx->type == WINED3D_SHADER_TYPE_DOMAIN)
                nvfp_line(ctx, "@NVFPEPILOGUE@\n");
            ctx->ended = true;
            break;
        case WINED3DSIH_RETP:
        {
            const char *cond = nvfp_condition(ctx, ins);

            nvfp_line(ctx, "IF %s;\n", cond);
            nvfp_early_return(ctx);
            nvfp_line(ctx, "ENDIF;\n");
            break;
        }
        case WINED3DSIH_EMIT:
        case WINED3DSIH_EMIT_STREAM:
        case WINED3DSIH_CUT:
        case WINED3DSIH_CUT_STREAM:
            if (ctx->type != WINED3D_SHADER_TYPE_GEOMETRY
                    || ((ins->handler_idx == WINED3DSIH_EMIT_STREAM || ins->handler_idx == WINED3DSIH_CUT_STREAM)
                    && (ins->src_count < 1 || ins->src[0].reg.idx[0].offset)))
            {
                nvfp_fail(ctx, "emit or cut outside stream 0 of a geometry shader");
                break;
            }
            if (ins->handler_idx == WINED3DSIH_EMIT || ins->handler_idx == WINED3DSIH_EMIT_STREAM)
                nvfp_line(ctx, "@NVFPEMIT@\n");
            else
                nvfp_line(ctx, "ENDPRIM;\n");
            break;

        /* Buffer unordered-access-view memory. */
        case WINED3DSIH_STORE_RAW:
        case WINED3DSIH_STORE_STRUCTURED: nvfp_store(ctx, ins); break;
        case WINED3DSIH_LD_RAW:
        case WINED3DSIH_LD_STRUCTURED:
            if (ins->src[ins->handler_idx == WINED3DSIH_LD_STRUCTURED ? 2 : 1].reg.type == WINED3DSPR_UAV)
                nvfp_load(ctx, ins);
            else if (ins->src[ins->handler_idx == WINED3DSIH_LD_STRUCTURED ? 2 : 1].reg.type == WINED3DSPR_RESOURCE)
                nvfp_srv_load(ctx, ins);
            else
                nvfp_fail(ctx, "shader resource load");
            break;
        case WINED3DSIH_LD:
            if (ins->src[1].reg.type == WINED3DSPR_RESOURCE && !ins->src[1].reg.idx[0].rel_addr
                    && ins->src[1].reg.idx[0].offset < ARRAY_SIZE(ctx->reg_maps->resource_info)
                    && ctx->reg_maps->resource_info[ins->src[1].reg.idx[0].offset].type == WINED3D_SHADER_RESOURCE_BUFFER)
                nvfp_srv_load(ctx, ins);
            else if (wined3d_nvfp_tex_enabled())
                nvfp_texture_load(ctx, ins);
            else
                nvfp_fail(ctx, "texture load");
            break;

        /* Texture sampling. */
        case WINED3DSIH_LD2DMS:
        case WINED3DSIH_SAMPLE:
        case WINED3DSIH_SAMPLE_B:
        case WINED3DSIH_SAMPLE_LOD:
        case WINED3DSIH_SAMPLE_GRAD:
        case WINED3DSIH_SAMPLE_C:
        case WINED3DSIH_SAMPLE_C_LZ:
        case WINED3DSIH_GATHER4:
        case WINED3DSIH_GATHER4_C:
        case WINED3DSIH_GATHER4_PO:
        case WINED3DSIH_GATHER4_PO_C:
        case WINED3DSIH_RESINFO:
        case WINED3DSIH_SAMPLE_INFO:
        case WINED3DSIH_LOD:
            if (!wined3d_nvfp_tex_enabled())
                nvfp_fail(ctx, debug_d3dshaderinstructionhandler(ins->handler_idx));
            else if (ins->handler_idx == WINED3DSIH_LD2DMS)
                nvfp_texture_load(ctx, ins);
            else if (ins->handler_idx == WINED3DSIH_SAMPLE_C || ins->handler_idx == WINED3DSIH_SAMPLE_C_LZ)
                nvfp_sample_c(ctx, ins);
            else if (ins->handler_idx == WINED3DSIH_GATHER4 || ins->handler_idx == WINED3DSIH_GATHER4_C
                    || ins->handler_idx == WINED3DSIH_GATHER4_PO || ins->handler_idx == WINED3DSIH_GATHER4_PO_C)
                nvfp_gather(ctx, ins);
            else if (ins->handler_idx == WINED3DSIH_RESINFO)
                nvfp_resinfo(ctx, ins);
            else if (ins->handler_idx == WINED3DSIH_SAMPLE_INFO)
                nvfp_sample_info(ctx, ins);
            else if (ins->handler_idx == WINED3DSIH_LOD)
                nvfp_lod(ctx, ins);
            else
                nvfp_sample(ctx, ins);
            break;
        case WINED3DSIH_STORE_UAV_TYPED: nvfp_store_typed(ctx, ins); break;
        case WINED3DSIH_LD_UAV_TYPED:    nvfp_load_typed(ctx, ins); break;
        case WINED3DSIH_ATOMIC_AND:  nvfp_atomic(ctx, ins, "ATOM.AND.U32", false, false); break;
        case WINED3DSIH_ATOMIC_OR:   nvfp_atomic(ctx, ins, "ATOM.OR.U32", false, false); break;
        case WINED3DSIH_ATOMIC_XOR:  nvfp_atomic(ctx, ins, "ATOM.XOR.U32", false, false); break;
        case WINED3DSIH_ATOMIC_IADD: nvfp_atomic(ctx, ins, "ATOM.ADD.U32", false, false); break;
        case WINED3DSIH_ATOMIC_UMIN: nvfp_atomic(ctx, ins, "ATOM.MIN.U32", false, false); break;
        case WINED3DSIH_ATOMIC_UMAX: nvfp_atomic(ctx, ins, "ATOM.MAX.U32", false, false); break;
        case WINED3DSIH_ATOMIC_IMIN: nvfp_atomic(ctx, ins, "ATOM.MIN.S32", false, false); break;
        case WINED3DSIH_ATOMIC_IMAX: nvfp_atomic(ctx, ins, "ATOM.MAX.S32", false, false); break;
        case WINED3DSIH_ATOMIC_CMP_STORE: nvfp_atomic(ctx, ins, "ATOM.CSWAP.U32", false, true); break;
        case WINED3DSIH_IMM_ATOMIC_AND:  nvfp_atomic(ctx, ins, "ATOM.AND.U32", true, false); break;
        case WINED3DSIH_IMM_ATOMIC_OR:   nvfp_atomic(ctx, ins, "ATOM.OR.U32", true, false); break;
        case WINED3DSIH_IMM_ATOMIC_XOR:  nvfp_atomic(ctx, ins, "ATOM.XOR.U32", true, false); break;
        case WINED3DSIH_IMM_ATOMIC_IADD: nvfp_atomic(ctx, ins, "ATOM.ADD.U32", true, false); break;
        case WINED3DSIH_IMM_ATOMIC_UMIN: nvfp_atomic(ctx, ins, "ATOM.MIN.U32", true, false); break;
        case WINED3DSIH_IMM_ATOMIC_UMAX: nvfp_atomic(ctx, ins, "ATOM.MAX.U32", true, false); break;
        case WINED3DSIH_IMM_ATOMIC_IMIN: nvfp_atomic(ctx, ins, "ATOM.MIN.S32", true, false); break;
        case WINED3DSIH_IMM_ATOMIC_IMAX: nvfp_atomic(ctx, ins, "ATOM.MAX.S32", true, false); break;
        case WINED3DSIH_IMM_ATOMIC_EXCH: nvfp_atomic(ctx, ins, "ATOM.EXCH.U32", true, false); break;
        case WINED3DSIH_IMM_ATOMIC_CMP_EXCH: nvfp_atomic(ctx, ins, "ATOM.CSWAP.U32", true, true); break;
        case WINED3DSIH_IMM_ATOMIC_ALLOC:   nvfp_counter(ctx, ins, false); break;
        case WINED3DSIH_IMM_ATOMIC_CONSUME: nvfp_counter(ctx, ins, true); break;

        default:
            nvfp_fail(ctx, debug_d3dshaderinstructionhandler(ins->handler_idx));
            break;
    }
}

/* ------------------------------------------------------------------ */
/* Hull shaders.                                                      */
/* ------------------------------------------------------------------ */

/* The instructions of a hull shader phase, from its phase opcode to its last
 * ret, which the range leaves out (shader_record_shader_phase()). */
static void nvfp_hs_phase(struct nvfp_ctx *ctx, const struct wined3d_shader_frontend *fe, void *fe_data,
        struct wined3d_shader_instruction *ins, const struct wined3d_shader_phase *phase)
{
    struct wined3d_shader_version version;
    const DWORD *ptr;

    fe->shader_read_header(fe_data, &ptr, &version);
    ptr = phase->start;
    ctx->ended = false;
    while (!ctx->failed && !fe->shader_is_end(fe_data, &ptr) && ptr != phase->end)
    {
        fe->shader_read_instruction(fe_data, &ptr, ins);
        if (ins->handler_idx == WINED3DSIH_TABLE_SIZE)
            nvfp_fail(ctx, "invalid opcode");
        else if (ins->predicate)
            nvfp_fail(ctx, "predicate");
        else
            nvfp_handle(ctx, ins);
    }
}

/* The instances of a fork or join phase, one after another, each with its
 * instance id in NVF.x. */
static void nvfp_hs_phase_instances(struct nvfp_ctx *ctx, const struct wined3d_shader_frontend *fe, void *fe_data,
        struct wined3d_shader_instruction *ins, const struct wined3d_shader_phase *phase)
{
    unsigned int i;

    for (i = 0; i < max(phase->instance_count, 1); ++i)
    {
        if (phase->instance_count)
            nvfp_line(ctx, "MOV.S NVF.x, {%u, 0, 0, 0}.x;\n", i);
        nvfp_hs_phase(ctx, fe, fe_data, ins, phase);
    }
}

/* A hull shader's body (see the top of this file). Every invocation runs the
 * control-point phase, or without one the default that passes each input
 * control point's registers of the output signature on
 * (shader_glsl_generate_default_control_point_phase()); its outputs, in the
 * NVO temporaries, go to the program's per-vertex outputs at
 * @NVFPEPILOGUE@, which the caller replaces. The first invocation then runs
 * the fork and join phases, after every invocation's outputs are written, and
 * writes the patch constants they leave in NVQ[] as
 * shader_glsl_generate_patch_constant_setup() does: the tessellation factors
 * to the program's tessellation levels, the other constants to
 * @NVFPPOUT<user patch constant>@ (nv_fastpath.c). The input control points
 * are NVCP<register>[] (filled by wined3d_nvfp_generate_body()), the output
 * control points the patch phases read NVOCP<register>[], filled from
 * @NVFPOCP<control point>_<register>@ (nv_fastpath.c). */
static void nvfp_generate_hull(struct nvfp_ctx *ctx, const struct wined3d_shader_frontend *fe, void *fe_data,
        struct wined3d_shader_instruction *ins)
{
    const struct wined3d_shader_signature *patch_signature = &ctx->shader->patch_constant_signature;
    const struct wined3d_shader_signature *output_signature = &ctx->shader->output_signature;
    const struct wined3d_hull_shader *hs = &ctx->shader->u.hs;
    struct wined3d_string_buffer *body = ctx->buffer, patch;
    unsigned int i, c, r, user_constant;
    struct wined3d_shader_version version;
    const DWORD *ptr;
    uint32_t mask;
    char wmask[6];

    fe->shader_read_header(fe_data, &ptr, &version);
    while (!fe->shader_is_end(fe_data, &ptr))
    {
        fe->shader_read_instruction(fe_data, &ptr, ins);
        if (ins->handler_idx == WINED3DSIH_TABLE_SIZE)
        {
            nvfp_fail(ctx, "invalid opcode");
            return;
        }
        if (ins->handler_idx == WINED3DSIH_DCL_INPUT_CONTROL_POINT_COUNT)
            ctx->hs_input_count = ins->declaration.count;
    }
    ctx->hs_output_count = hs->output_vertex_count;
    for (i = 0; i < patch_signature->element_count; ++i)
        ctx->hs_patch_count = max(ctx->hs_patch_count, patch_signature->elements[i].register_idx + 1);
    if (!ctx->hs_input_count || ctx->hs_input_count > 32 || !ctx->hs_output_count || ctx->hs_output_count > 32
            || ctx->hs_patch_count > 32)
    {
        nvfp_fail(ctx, "control point or patch constant count");
        return;
    }
    if (!ctx->hs_patch_count)
        ctx->hs_patch_count = 1;

    ctx->hs_phase = NVFP_HS_CONTROL_POINT;
    if (hs->phases.control_point)
    {
        nvfp_hs_phase(ctx, fe, fe_data, ins, hs->phases.control_point);
    }
    else
    {
        ctx->rel_max = max(ctx->rel_max, 1);
        ctx->uses->invocation_id = true;
        nvfp_line(ctx, "MIN.U NVX0.x, primitive.invocation.x, {%u, 0, 0, 0}.x;\n", ctx->hs_input_count - 1);
        for (i = 0; i < output_signature->element_count; ++i)
        {
            const struct wined3d_shader_signature_element *e = &output_signature->elements[i];

            if (e->register_idx >= 32 || e->stream_idx || !(e->mask & WINED3DSP_WRITEMASK_ALL))
                continue;
            r = e->register_idx;
            ctx->uses->input_mask |= 1u << r;
            ctx->output_mask |= 1u << r;
            nvfp_write_mask(wmask, e->mask & WINED3DSP_WRITEMASK_ALL);
            nvfp_line(ctx, "MOV.U NVO%u%s, NVCP%u[NVX0.x];\n", r, wmask, r);
        }
    }
    nvfp_line(ctx, "@NVFPEPILOGUE@\n");
    if (ctx->failed)
        return;

    /* The patch phases, built apart: what they read decides what comes
     * before them. */
    if (!string_buffer_init(&patch))
    {
        nvfp_fail(ctx, "out of memory");
        return;
    }
    ctx->buffer = &patch;
    ctx->hs_phase = NVFP_HS_PATCH;
    for (i = 0; i < hs->phases.fork_count && !ctx->failed; ++i)
        nvfp_hs_phase_instances(ctx, fe, fe_data, ins, &hs->phases.fork[i]);
    for (i = 0; i < hs->phases.join_count && !ctx->failed; ++i)
        nvfp_hs_phase_instances(ctx, fe, fe_data, ins, &hs->phases.join[i]);
    for (i = 0, user_constant = 0; i < patch_signature->element_count && !ctx->failed; ++i)
    {
        const struct wined3d_shader_signature_element *e = &patch_signature->elements[i];
        unsigned int component = 0;

        while (component < 3 && !(e->mask & (WINED3DSP_WRITEMASK_0 << component)))
            ++component;
        if (!e->sysval_semantic)
        {
            nvfp_write_mask(wmask, e->mask & WINED3DSP_WRITEMASK_ALL);
            nvfp_line(ctx, "MOV.U @NVFPPOUT%u@%s, NVQ[%u];\n", user_constant++, wmask, e->register_idx);
            continue;
        }
        switch (e->sysval_semantic)
        {
            case WINED3D_SV_TESS_FACTOR_QUADEDGE:
            case WINED3D_SV_TESS_FACTOR_TRIEDGE:
            case WINED3D_SV_TESS_FACTOR_LINEDET:
            case WINED3D_SV_TESS_FACTOR_LINEDEN:
                nvfp_line(ctx, "MOV.F result.patch.tessouter[%u].x, NVQ[%u].%c;\n",
                        e->semantic_idx, e->register_idx, nvfp_comp[component]);
                break;
            case WINED3D_SV_TESS_FACTOR_QUADINT:
            case WINED3D_SV_TESS_FACTOR_TRIINT:
                nvfp_line(ctx, "MOV.F result.patch.tessinner[%u].x, NVQ[%u].%c;\n",
                        e->semantic_idx, e->register_idx, nvfp_comp[component]);
                break;
            default:
                nvfp_fail(ctx, "patch constant system value");
                break;
        }
    }
    ctx->buffer = body;

    ctx->uses_cc = true;
    nvfp_line(ctx, "SEQ.S NVH.x, primitive.invocation.x, {0, 0, 0, 0}.x;\n"
            "MOV.U.CC RC.x, NVH.x;\nIF NE.x;\n");
    for (i = 0; i < ctx->hs_patch_count; ++i)
        nvfp_line(ctx, "MOV.U NVQ[%u], {0, 0, 0, 0};\n", i);
    mask = ctx->uses->output_cp_mask;
    while (mask)
    {
        r = wined3d_bit_scan(&mask);
        for (c = 0; c < ctx->hs_output_count; ++c)
            nvfp_line(ctx, "MOV.U NVOCP%u[%u], @NVFPOCP%u_%u@;\n", r, c, c, r);
    }
    nvfp_line(ctx, "%s", patch.buffer);
    nvfp_line(ctx, "ENDIF;\n");
    string_buffer_free(&patch);
}

/* ------------------------------------------------------------------ */
/* Entry point.                                                       */
/* ------------------------------------------------------------------ */

/* Builds an NV_gpu_program5 program body (declarations of its own
 * temporaries followed by the instructions, without the driver's binding
 * declarations or END) from a graphics shader's instruction stream into
 * "buffer", which the caller supplies empty. Another stage's body than the
 * pixel stage's keeps its outputs in the temporaries NVO<register>, all zero
 * at the start; a vertex or domain shader's has the token @NVFPEPILOGUE@ at
 * its ret, a hull shader's at the end of its control-point phase
 * (nvfp_generate_hull()), and a geometry shader's @NVFPEMIT@ at each vertex
 * it emits, where the caller puts the instructions that write them to the
 * program's outputs. A domain shader's body reads its patch constants from
 * NVPC<register>, which the caller fills. Returns false when the shader uses
 * something the translator does not cover; the caller then keeps the splice
 * or the storeless path. */
bool wined3d_nvfp_generate_body(const struct wined3d_shader *shader, const struct wined3d_nvfp_samplers *samplers,
        struct wined3d_string_buffer *buffer, struct wined3d_nvfp_uses *uses)
{
    const struct wined3d_shader_reg_maps *reg_maps = &shader->reg_maps;
    const struct wined3d_shader_frontend *fe = shader->frontend;
    void *fe_data = shader->frontend_data;
    struct wined3d_shader_version version;
    struct wined3d_shader_instruction ins;
    struct wined3d_shader_context fake_ctx;
    struct wined3d_string_buffer body;
    struct nvfp_ctx ctx;
    const DWORD *ptr;
    unsigned int i;
    uint32_t mask;

    if ((reg_maps->shader_version.type != WINED3D_SHADER_TYPE_PIXEL
            && reg_maps->shader_version.type != WINED3D_SHADER_TYPE_VERTEX
            && reg_maps->shader_version.type != WINED3D_SHADER_TYPE_HULL
            && reg_maps->shader_version.type != WINED3D_SHADER_TYPE_GEOMETRY
            && reg_maps->shader_version.type != WINED3D_SHADER_TYPE_DOMAIN) || !fe || !fe_data)
        return false;
    if (!string_buffer_init(&body))
        return false;

    memset(&ctx, 0, sizeof(ctx));
    ctx.buffer = &body;
    ctx.shader = shader;
    ctx.reg_maps = reg_maps;
    ctx.type = reg_maps->shader_version.type;
    ctx.uses = uses;
    ctx.samplers = samplers;
    memset(uses, 0, sizeof(*uses));

    memset(&fake_ctx, 0, sizeof(fake_ctx));
    fake_ctx.shader = shader;
    fake_ctx.reg_maps = reg_maps;
    ins.ctx = &fake_ctx;

    if (ctx.type == WINED3D_SHADER_TYPE_HULL)
    {
        nvfp_generate_hull(&ctx, fe, fe_data, &ins);
    }
    else
    {
        fe->shader_read_header(fe_data, &ptr, &version);
        while (!ctx.failed && !fe->shader_is_end(fe_data, &ptr))
        {
            fe->shader_read_instruction(fe_data, &ptr, &ins);
            if (ins.handler_idx == WINED3DSIH_TABLE_SIZE)
            {
                nvfp_fail(&ctx, "invalid opcode");
                break;
            }
            if (ins.predicate)
            {
                nvfp_fail(&ctx, "predicate");
                break;
            }
            nvfp_handle(&ctx, &ins);
        }
        if (!ctx.failed && ctx.type != WINED3D_SHADER_TYPE_PIXEL && !ctx.ended)
            nvfp_fail(&ctx, "no ret");
    }

    if (!ctx.failed)
    {
        uint32_t outputs = reg_maps->output_registers | ctx.output_mask;

        if (ctx.type == WINED3D_SHADER_TYPE_PIXEL && shader->u.ps.force_early_depth_stencil)
            shader_addline(buffer, "OPTION NV_early_fragment_tests;\n");
        if (ctx.temp_count)
        {
            shader_addline(buffer, "TEMP R0");
            for (i = 1; i < ctx.temp_count; ++i)
                shader_addline(buffer, ", R%u", i);
            shader_addline(buffer, ";\n");
        }
        for (i = 0; i < ctx.scratch_count; ++i)
            shader_addline(buffer, "TEMP NVT%u;\n", i);
        if (ctx.uses_address)
            shader_addline(buffer, "LONG TEMP NVA;\n");
        if (ctx.uses_cc)
            shader_addline(buffer, "TEMP RC, HC;\n");
        if (ctx.type != WINED3D_SHADER_TYPE_PIXEL)
        {
            uses->output_mask = outputs;
            while (outputs)
            {
                i = wined3d_bit_scan(&outputs);
                shader_addline(buffer, "TEMP NVO%u;\nMOV.U NVO%u, {0, 0, 0, 0};\n", i, i);
            }
        }
        for (i = 0; i < ctx.rel_max; ++i)
            shader_addline(buffer, "TEMP NVX%u;\n", i);
        if (ctx.uses_icb_uint)
        {
            const struct wined3d_shader_immediate_constant_buffer *icb = reg_maps->icb;

            shader_addline(buffer, "UINT PARAM NVICBU[%u] = {", icb->vec4_count);
            for (i = 0; i < icb->vec4_count; ++i)
                shader_addline(buffer, "%s{%u, %u, %u, %u}", i ? ", " : " ", icb->data[4 * i], icb->data[4 * i + 1],
                        icb->data[4 * i + 2], icb->data[4 * i + 3]);
            shader_addline(buffer, " };\n");
        }
        /* The floats as nine significant digits, which give the same floats back; one with no decimal form
         * (NaN, infinity) is not translated. */
        if (ctx.uses_icb_float)
        {
            const struct wined3d_shader_immediate_constant_buffer *icb = reg_maps->icb;
            float f[4];

            for (i = 0; i < 4 * icb->vec4_count; ++i)
            {
                memcpy(f, &icb->data[i], sizeof(f[0]));
                if (!isfinite(f[0]))
                    break;
            }
            if (i < 4 * icb->vec4_count)
            {
                nvfp_fail(&ctx, "non-finite float in the immediate constant buffer");
            }
            else
            {
                shader_addline(buffer, "PARAM NVICBF[%u] = {", icb->vec4_count);
                for (i = 0; i < icb->vec4_count; ++i)
                {
                    memcpy(f, &icb->data[4 * i], sizeof(f));
                    shader_addline(buffer, "%s{%.9g, %.9g, %.9g, %.9g}", i ? ", " : " ", f[0], f[1], f[2], f[3]);
                }
                shader_addline(buffer, " };\n");
            }
        }
        for (mask = ctx.idxtemp_mask; mask;)
        {
            i = wined3d_bit_scan(&mask);
            shader_addline(buffer, "TEMP NVIX%u[%u];\n", i, nvfp_idxtemp_size(&ctx, i));
        }
        /* A hull shader's arrays (nvfp_generate_hull()): the input control
         * points' registers it reads, filled from @NVFPGSIN<control
         * point>_<register>@ (nv_fastpath.c, nvfp_resolve_gs_input()), the
         * output control points' it reads and the patch constants. */
        if (ctx.type == WINED3D_SHADER_TYPE_HULL)
        {
            unsigned int c, r;

            mask = uses->input_mask;
            shader_addline(buffer, "TEMP NVH;\nTEMP NVF;\nMOV.U NVF, {0, 0, 0, 0};\nTEMP NVQ[%u];\n",
                    ctx.hs_patch_count);
            while (mask)
            {
                r = wined3d_bit_scan(&mask);
                shader_addline(buffer, "TEMP NVCP%u[%u];\n", r, ctx.hs_input_count);
                for (c = 0; c < ctx.hs_input_count; ++c)
                    shader_addline(buffer, "MOV.U NVCP%u[%u], @NVFPGSIN%u_%u@;\n", r, c, c, r);
            }
            mask = uses->output_cp_mask;
            while (mask)
            {
                r = wined3d_bit_scan(&mask);
                shader_addline(buffer, "TEMP NVOCP%u[%u];\n", r, ctx.hs_output_count);
            }
        }
        nvfp_residency(&ctx, buffer);
        shader_addline(buffer, "%s", body.buffer);
    }
    string_buffer_free(&body);
    return !ctx.failed;
}
