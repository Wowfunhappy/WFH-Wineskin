/*
 * WINESKIN: a translator from wined3d's shader instruction stream to NVIDIA
 * NV_gpu_program5 fragment-program text ("!!NVfp5.0 ..."), for macOS 10.9,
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
 * An output register is result_color<n>, the name the driver's compiler
 * declares for the same output. The other bindings are tokens: an input
 * register is @NVFPIN<register>@, a constant buffer's vec4
 * @NVFPCB<slot>_<vec4 offset>@ and a view's base @NVFPUAV<view>@ (a counter's
 * @NVFPCTR<view>@), a view's buffer texture @NVFPVIEWTEX<view>@, and
 * "@NVFPRESIDENCY@" stands for the fetches that keep the views resident
 * (nvfp_residency()). The program link resolves them (glsl_shader.c) to what the
 * driver's program names them, and the assembler hook (nv_fastpath.c,
 * nvfp_resolve_body()) checks each against that program's declarations. The
 * caller gets the list of what the body reads (struct wined3d_nvfp_uses).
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

struct nvfp_ctx
{
    struct wined3d_string_buffer *buffer;    /* the instruction body being built */
    const struct wined3d_shader *shader;
    const struct wined3d_shader_reg_maps *reg_maps;
    struct wined3d_nvfp_uses *uses;          /* what the body reads */
    unsigned int temp_count;                 /* R registers in use */
    unsigned int scratch_count;              /* NVT registers in use */
    bool uses_cc;                            /* RC/HC are written */
    bool uses_address;                       /* the 64-bit address temporary NVA is used */
    bool ended;                              /* the final ret was seen */
    bool failed;                             /* an unhandled construct was hit */
    bool float_imm;                          /* immediates are operands of a float opcode */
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
            if (reg->idx[0].rel_addr || reg->idx[0].offset >= 32)
            {
                nvfp_fail(ctx, "relative input address");
                snprintf(out, size, "R0");
                break;
            }
            ctx->uses->input_mask |= 1u << reg->idx[0].offset;
            snprintf(out, size, "@NVFPIN%u@", reg->idx[0].offset);
            break;

        case WINED3DSPR_COVERAGE:
            snprintf(out, size, "fragment.samplemask");
            break;

        case WINED3DSPR_OUTPUT:
        case WINED3DSPR_COLOROUT:
        {
            /* A render-target output is result.color[n], aliased result_color<n>
             * in the declarations the driver generated and the hook keeps, n
             * being the target the output signature gives the register (the
             * location of wined3d's color_out<n>). */
            const struct wined3d_shader_signature *signature = &ctx->shader->output_signature;
            unsigned int i, target = ~0u;

            if (reg->idx[0].rel_addr)
            {
                nvfp_fail(ctx, "relative output address");
                snprintf(out, size, "R0");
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
    if (src->reg.type != WINED3DSPR_IMMCONST && src->swizzle != WINED3DSP_NOSWIZZLE)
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
    swizzle[1] = nvfp_comp[src->reg.type == WINED3DSPR_IMMCONST ? c : nvfp_swizzle_component(src->swizzle, c)];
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

/* A shift: the shader bytecode uses the low five bits of the count; the NV
 * shifts do not mask it, so the count is masked first (at translation time for
 * an immediate). */
static void nvfp_shift(struct nvfp_ctx *ctx, const struct wined3d_shader_instruction *ins,
        const char *op, const char *type)
{
    char opcode[32], dst[128], value[128], count[128];
    const struct wined3d_shader_src_param *n = &ins->src[1];

    if (ins->dst[0].reg.type == WINED3DSPR_NULL)
        return;
    nvfp_opcode(ctx, opcode, sizeof(opcode), op, type, &ins->dst[0]);
    nvfp_dst(ctx, dst, sizeof(dst), &ins->dst[0]);
    nvfp_src(ctx, value, sizeof(value), &ins->src[0]);
    if (n->reg.type == WINED3DSPR_IMMCONST)
    {
        unsigned int v[4], i, k = n->reg.immconst_type == WINED3D_IMMCONST_SCALAR ? 1 : 4;

        if (n->modifiers != WINED3DSPSM_NONE)
        {
            nvfp_fail(ctx, "modified shift count");
            return;
        }
        for (i = 0; i < 4; ++i)
            v[i] = n->reg.u.immconst_data[i < k ? i : 0] & 0x1f;
        snprintf(count, sizeof(count), "{%u, %u, %u, %u}", v[0], v[1], v[2], v[3]);
    }
    else
    {
        char raw[128];
        unsigned int t = nvfp_scratch(ctx, 1);

        nvfp_src(ctx, raw, sizeof(raw), n);
        nvfp_line(ctx, "AND.U NVT%u, %s, {31, 31, 31, 31};\n", t, raw);
        snprintf(count, sizeof(count), "NVT%u", t);
    }
    nvfp_line(ctx, "%s %s, %s, %s;\n", opcode, dst, value, count);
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
static void nvfp_word_index(struct nvfp_ctx *ctx, unsigned int uav,
        const struct wined3d_shader_src_param *index, const struct wined3d_shader_src_param *offset,
        unsigned int offset_component)
{
    const struct wined3d_shader_resource_info *info = &ctx->reg_maps->uav_resource_info[uav];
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
 * The address may lie below 4 GB: the driver places some buffers there. */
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
    {2, 4, "PK4B NVT5.x, NVT4;\n"},                                         /* R8G8B8A8_SNORM */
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
    {15, 1, "PK4B NVT5.x, NVT4;\n"},                                        /* R8_SNORM */
    {16, 1, "MOV.U NVT5.x, NVT4.x;\n"},                                     /* R8_[US]INT */
};

/* store_uav_typed to a buffer view of a packed format: the element is packed
 * into one word, which is stored whole when the element is four bytes and
 * merged into its word otherwise (an atomic AND clearing the element's bits,
 * then an atomic OR setting them, so elements sharing the word are kept). */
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
    nvfp_line(ctx, "IF NE.x;\nSEQ.U NVT8.y, NVT6.w, {4, 0, 0, 0}.x;\nMOV.U.CC RC.y, NVT8.y;\n"
            "IF NE.y;\nSTORE.U32 NVT5.x, NVA.x;\nELSE;\n"
            "SHL.U NVT8.y, NVT6.w, {3, 0, 0, 0}.x;\nSHL.U NVT8.w, {1, 0, 0, 0}.x, NVT8.y;\n"
            "ADD.U NVT8.w, NVT8.w, {4294967295, 0, 0, 0}.x;\nAND.U NVT5.x, NVT5.x, NVT8.w;\n"
            "SHL.U NVT5.x, NVT5.x, NVT6.x;\nSHL.U NVT8.w, NVT8.w, NVT6.x;\nNOT.U NVT8.y, NVT8.w;\n"
            "ATOM.AND.U32 NVT8.x, NVT8.y, NVA.x;\nATOM.OR.U32 NVT8.x, NVT5.x, NVA.x;\nENDIF;\nENDIF;\n");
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
        case WINED3D_DATA_FLOAT: type = "F"; break;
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
/* Dispatch.                                                          */
/* ------------------------------------------------------------------ */

static void nvfp_handle(struct nvfp_ctx *ctx, const struct wined3d_shader_instruction *ins)
{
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
        case WINED3DSIH_DCL_OUTPUT:
        case WINED3DSIH_DCL_RESOURCE_RAW:
        case WINED3DSIH_DCL_RESOURCE_STRUCTURED:
        case WINED3DSIH_DCL_SAMPLER:
        case WINED3DSIH_DCL_TEMPS:
        case WINED3DSIH_DCL_UAV_RAW:
        case WINED3DSIH_DCL_UAV_STRUCTURED:
        case WINED3DSIH_DCL_UAV_TYPED:
        case WINED3DSIH_NOP:
            break;

        /* A move is a bit copy; with a source modifier it is the float
         * operation the shader bytecode defines it as. */
        case WINED3DSIH_MOV:
            nvfp_vector(ctx, ins, "MOV", ins->src[0].modifiers == WINED3DSPSM_NONE
                    && !(ins->dst[0].modifiers & WINED3DSPDM_SATURATE) ? "U" : "F", 0, 1);
            break;
        case WINED3DSIH_MOVC: nvfp_movc(ctx, ins); break;

        case WINED3DSIH_IADD: nvfp_vector(ctx, ins, "ADD", "U", 0, 2); break;
        case WINED3DSIH_INEG: nvfp_vector(ctx, ins, "MOV", "U", 0, 1); break;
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
        case WINED3DSIH_DSX_FINE: nvfp_vector(ctx, ins, "DDX", "F", 0, 1); break;
        case WINED3DSIH_DSY:
        case WINED3DSIH_DSY_COARSE:
        case WINED3DSIH_DSY_FINE: nvfp_vector(ctx, ins, "DDY", "F", 0, 1); break;

        case WINED3DSIH_RCP: nvfp_scalar(ctx, ins, "RCP", 0); break;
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
            break;
        }
        case WINED3DSIH_ELSE:    nvfp_line(ctx, "ELSE;\n"); break;
        case WINED3DSIH_ENDIF:   nvfp_line(ctx, "ENDIF;\n"); break;
        case WINED3DSIH_LOOP:    nvfp_line(ctx, "REP.S ;\n"); break;
        case WINED3DSIH_ENDLOOP: nvfp_line(ctx, "ENDREP;\n"); break;
        case WINED3DSIH_BREAK:
            ctx->uses_cc = true;
            nvfp_line(ctx, "MOV.U.CC RC.x, {1, 0, 0, 0};\nBRK (NE.x);\n");
            break;
        case WINED3DSIH_CONTINUE:
            ctx->uses_cc = true;
            nvfp_line(ctx, "MOV.U.CC RC.x, {1, 0, 0, 0};\nCONT (NE.x);\n");
            break;
        case WINED3DSIH_BREAKC:
        {
            const char *cond = nvfp_condition(ctx, ins);
            nvfp_line(ctx, "BRK (%s);\n", cond);
            break;
        }
        /* A conditional discard (the shader bytecode's discard_z / discard_nz;
         * this wined3d's frontend names it texkill). */
        case WINED3DSIH_TEXKILL:
        {
            const char *cond = nvfp_condition(ctx, ins);
            nvfp_line(ctx, "KIL %s;\n", cond);
            break;
        }

        case WINED3DSIH_RET:
            ctx->ended = true;
            break;

        /* Buffer unordered-access-view memory. */
        case WINED3DSIH_STORE_RAW:
        case WINED3DSIH_STORE_STRUCTURED: nvfp_store(ctx, ins); break;
        case WINED3DSIH_LD_RAW:
        case WINED3DSIH_LD_STRUCTURED:
            if (ins->src[ins->handler_idx == WINED3DSIH_LD_STRUCTURED ? 2 : 1].reg.type == WINED3DSPR_UAV)
                nvfp_load(ctx, ins);
            else
                nvfp_fail(ctx, "shader resource load");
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
/* Entry point.                                                       */
/* ------------------------------------------------------------------ */

/* Builds an NV_gpu_program5 fragment-program body (declarations of its own
 * temporaries followed by the instructions, without the driver's binding
 * declarations or END) from a pixel shader's instruction stream into "buffer",
 * which the caller supplies empty. Returns false when the shader uses something
 * the translator does not cover; the caller then keeps the splice or the storeless path. */
bool wined3d_nvfp_generate_ps_body(const struct wined3d_shader *shader,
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

    if (reg_maps->shader_version.type != WINED3D_SHADER_TYPE_PIXEL || !fe || !fe_data)
        return false;
    if (!string_buffer_init(&body))
        return false;

    memset(&ctx, 0, sizeof(ctx));
    ctx.buffer = &body;
    ctx.shader = shader;
    ctx.reg_maps = reg_maps;
    ctx.uses = uses;
    memset(uses, 0, sizeof(*uses));

    memset(&fake_ctx, 0, sizeof(fake_ctx));
    fake_ctx.shader = shader;
    fake_ctx.reg_maps = reg_maps;
    ins.ctx = &fake_ctx;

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

    if (!ctx.failed)
    {
        if (shader->u.ps.force_early_depth_stencil)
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
        nvfp_residency(&ctx, buffer);
        shader_addline(buffer, "%s", body.buffer);
    }
    string_buffer_free(&body);
    return !ctx.failed;
}
