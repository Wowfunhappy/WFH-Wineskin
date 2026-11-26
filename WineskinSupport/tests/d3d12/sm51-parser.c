/* Parser-only fixtures: use the actual frontend, without creating a GPU device.
 * Build with -ffunction-sections and the normal wined3d include paths. */
#include "../../../dlls/wined3d/shader_sm4.c"
#include <stdio.h>

static unsigned int failures, checks;

static void check_scalar_destination_masks(void)
{
    DWORD code[] = {0x50, 10, 0x02000068, 1, 0x05000036, 0x00100001, 0, 0x00004001, 7, 0x0100003e};
    struct wined3d_shader_signature signature = {0};
    struct wined3d_shader_version version;
    struct wined3d_shader_instruction ins;
    const DWORD *ptr;
    void *data;
    UINT model, pass;
    BOOL ok, saw_move;

    for (model = 0x50; model <= 0x51; ++model)
    {
        ++checks;
        code[0] = model;
        data = sm4_shader_frontend.shader_init(code, sizeof(code), &signature);
        ok = !!data;
        for (pass = 0; data && pass < 2 && ok; ++pass)
        {
            saw_move = FALSE;
            sm4_shader_frontend.shader_read_header(data, &ptr, &version);
            while (!sm4_shader_frontend.shader_is_end(data, &ptr))
            {
                sm4_shader_frontend.shader_read_instruction(data, &ptr, &ins);
                if (ins.handler_idx == WINED3DSIH_TABLE_SIZE) { ok = FALSE; break; }
                if (ins.handler_idx == WINED3DSIH_MOV)
                {
                    saw_move = TRUE;
                    if (ins.dst_count != 1 || ins.dst[0].write_mask != WINED3DSP_WRITEMASK_0) ok = FALSE;
                }
            }
            if (!saw_move) ok = FALSE;
        }
        if (data) sm4_shader_frontend.shader_free(data);
        printf("%s: SM%u.%u scalar destination writes x\n", ok ? "PASS" : "FAIL", model >> 4, model & 15);
        if (!ok) ++failures;
    }
}

static void check_singleton_sample(const char *label, const DWORD *code, UINT count, BOOL valid,
        enum wined3d_shader_resource_type expected_type)
{
    struct wined3d_shader_signature signature = {0};
    struct wined3d_shader_version version;
    struct wined3d_shader_instruction ins;
    const DWORD *ptr;
    void *data = sm4_shader_frontend.shader_init(code, count * sizeof(*code), &signature);
    BOOL ok = !!data, invalid, sampled;
    UINT pass;

    ++checks;
    for (pass = 0; data && pass < 2 && ok; ++pass)
    {
        invalid = sampled = FALSE;
        sm4_shader_frontend.shader_read_header(data, &ptr, &version);
        while (!sm4_shader_frontend.shader_is_end(data, &ptr))
        {
            sm4_shader_frontend.shader_read_instruction(data, &ptr, &ins);
            if (ins.handler_idx == WINED3DSIH_TABLE_SIZE) { invalid = TRUE; break; }
            if (valid && ins.handler_idx == WINED3DSIH_DCL && ins.declaration.semantic.reg.reg.type == WINED3DSPR_RESOURCE
                    && ins.declaration.semantic.resource_type != expected_type) ok = FALSE;
            if (ins.handler_idx == WINED3DSIH_SAMPLE)
            {
                sampled = TRUE;
                if (valid && (ins.src[1].reg.type != WINED3DSPR_RESOURCE || ins.src[1].reg.idx[0].offset != 2
                        || ins.src[1].reg.idx[0].rel_addr || ins.src[2].reg.type != WINED3DSPR_SAMPLER
                        || ins.src[2].reg.idx[0].offset != 3 || ins.src[2].reg.idx[0].rel_addr)) ok = FALSE;
            }
        }
        if (invalid == valid || (valid && !sampled)) ok = FALSE;
    }
    if (data) sm4_shader_frontend.shader_free(data);
    printf("%s: %s\n", ok ? "PASS" : "FAIL", label);
    if (!ok) ++failures;
}

static void check_stream(const char *label, const DWORD *code, unsigned int count,
        BOOL valid, BOOL relative, unsigned int element)
{
    struct wined3d_shader_signature signature = {0};
    struct wined3d_shader_instruction ins;
    struct wined3d_shader_version version;
    const DWORD *ptr;
    void *data;
    unsigned int pass;
    BOOL ok = TRUE;

    ++checks;
    if (!(data = sm4_shader_frontend.shader_init(code, count * sizeof(*code), &signature)))
    {
        ok = !valid;
        goto done;
    }
    /* Analysis and backend emission reuse the frontend. Reparse the same
     * declarations to catch stale declaration-ID maps between passes. */
    for (pass = 0; pass < 2 && ok; ++pass)
    {
        BOOL invalid = FALSE, saw_cb = FALSE, saw_mov = FALSE;

        sm4_shader_frontend.shader_read_header(data, &ptr, &version);
        if (version.major != 5 || version.minor)
            ok = FALSE;
        while (!sm4_shader_frontend.shader_is_end(data, &ptr))
        {
            sm4_shader_frontend.shader_read_instruction(data, &ptr, &ins);
            if (ins.handler_idx == WINED3DSIH_TABLE_SIZE)
            {
                invalid = TRUE;
                break;
            }
            if (ins.handler_idx == WINED3DSIH_DCL_CONSTANT_BUFFER)
            {
                saw_cb = TRUE;
                if (valid && (ins.declaration.src.reg.idx[0].offset != 5
                        || ins.declaration.src.reg.idx[1].offset != 2))
                    ok = FALSE;
            }
            if (ins.handler_idx == WINED3DSIH_MOV)
            {
                const struct wined3d_shader_register *reg = &ins.src[0].reg;

                saw_mov = TRUE;
                if (valid && (reg->type != WINED3DSPR_CONSTBUFFER || reg->idx[0].offset != 5
                        || reg->idx[0].rel_addr || reg->idx[1].offset != element
                        || !!reg->idx[1].rel_addr != !!relative))
                    ok = FALSE;
                if (valid && relative && reg->idx[1].rel_addr
                        && (reg->idx[1].rel_addr->reg.type != WINED3DSPR_TEMP
                        || reg->idx[1].rel_addr->reg.idx[0].offset != 0
                        || reg->idx[1].rel_addr->swizzle != 0)) /* xxxx */
                    ok = FALSE;
            }
        }
        if (invalid == valid || (valid && (!saw_cb || !saw_mov)))
            ok = FALSE;
    }
    sm4_shader_frontend.shader_free(data);
done:
    printf("%s: %s\n", ok ? "PASS" : "FAIL", label);
    if (!ok) ++failures;
}

int main(void)
{
    /* Declaration ID 77 deliberately differs from binding b5 and exceeds 13. */
    static const DWORD immediate[] =
    {
        0x00000051, 21, 0x0108086a,
        0x07000059, 0x00308e46, 77, 5, 5, 2, 0,
        0x03000065, 0x001020f2, 0,
        0x07000036, 0x001020f2, 0, 0x00308e46, 77, 5, 1,
        0x0100003e,
    };
    static const DWORD relative_offset[] =
    {
        0x00000051, 25, 0x0108086a,
        0x07000859, 0x00308e46, 77, 5, 5, 2, 0,
        0x02000068, 1,
        0x03000065, 0x001020f2, 0,
        0x09000036, 0x001020f2, 0, 0x30308e46, 77, 5, 1, 0x0010000a, 0,
        0x0100003e,
    };
    static const DWORD legacy[] =
    {
        0x00000050, 17, 0x0100086a,
        0x04000059, 0x00208e46, 5, 2,
        0x03000065, 0x001020f2, 0,
        0x06000036, 0x001020f2, 0, 0x00208e46, 5, 1,
        0x0100003e,
    };
    static const unsigned int unsupported_declarations[] = {0x58, 0x5a, 0x9c, 0x9d, 0x9e, 0xa1, 0xa2};
    static const DWORD singleton[] =
    {
        0x51, 33,
        0x0600005a, 0x00306e46, 88, 3, 3, 0,
        0x07001858, 0x00307e46, 77, 2, 2, 0x5555, 0,
        0x03001062, 0x00101032, 0,
        0x03000065, 0x001020f2, 0,
        0x0b000045, 0x001020f2, 0, 0x00101046, 0, 0x00207e46, 77, 2, 0x00206000, 88, 3,
        0x0100003e,
    };
    DWORD code[40];
    unsigned int i;
    char label[96];

#define BASE() memcpy(code, immediate, sizeof(immediate))
#define INVALID(label) check_stream(label, code, code[1], FALSE, FALSE, 0)
    check_scalar_destination_masks();
    check_stream("SM5.0 CB behavior unchanged", legacy, ARRAY_SIZE(legacy), TRUE, FALSE, 1);
    check_stream("SM5.1 declaration ID differs from binding", immediate, ARRAY_SIZE(immediate), TRUE, FALSE, 1);
    check_stream("SM5.1 third index immediate plus relative", relative_offset, ARRAY_SIZE(relative_offset), TRUE, TRUE, 1);
    memcpy(code, relative_offset, sizeof(relative_offset));
    code[1] = 24; code[15] = 0x08000036; code[18] = 0x20308e46;
    code[21] = 0x0010000a; code[22] = 0; code[23] = 0x0100003e;
    check_stream("SM5.1 third index purely relative", code, 24, TRUE, TRUE, 0);
    BASE(); code[5] = code[17] = 0xfffffffe;
    check_stream("SM5.1 arbitrary declaration ID", code, 21, TRUE, FALSE, 1);
    BASE(); code[0] = 0x00010051;
    check_stream("SM5.1 vertex stage CB decoding", code, 21, TRUE, FALSE, 1);

    BASE(); code[9] = 1; INVALID("nonzero register space rejected");
    BASE(); code[7] = 6; INVALID("descriptor range rejected");
    BASE(); code[6] = code[7] = 14; INVALID("binding b14 rejected");
    BASE(); code[8] = 0; INVALID("zero-sized CB rejected");
    BASE(); code[8] = 4097; INVALID("oversized CB rejected");
    BASE(); code[17] = 78; INVALID("unknown declaration ID rejected");
    BASE(); code[18] = 6; INVALID("mismatched declaration binding rejected");
    BASE(); code[16] = 0x10308e46; INVALID("64-bit third index rejected");
    BASE(); code[16] = 0x04308e46; INVALID("relative descriptor binding rejected");
    BASE(); code[16] = 0x00208e46; INVALID("missing third index rejected");
    BASE(); code[13] = 0x06000036; code[19] = 0x0100003e; code[1] = 20;
    INVALID("truncated third index rejected");
    memcpy(code, relative_offset, sizeof(relative_offset));
    code[15] = 0x08000036; code[23] = 0x0100003e; code[1] = 24;
    INVALID("truncated relative-index operand rejected");
    BASE(); code[3] = 0x06000059; INVALID("truncated CB declaration rejected");
    BASE(); code[0] = 0x00050051; INVALID("SM5.1 compute stage rejected");

    BASE(); memcpy(code + 17, immediate + 10, 11 * sizeof(DWORD));
    memcpy(code + 10, immediate + 3, 7 * sizeof(DWORD));
    code[1] = 28; code[13] = code[14] = 6;
    INVALID("duplicate declaration ID rejected");
    code[12] = 78; code[13] = code[14] = 5;
    INVALID("duplicate constant-buffer binding rejected");
    for (i = 0; i < ARRAY_SIZE(unsupported_declarations); ++i)
    {
        code[0] = 0x51; code[1] = 3; code[2] = 0x01000000 | unsupported_declarations[i];
        sprintf(label, "SM5.1 descriptor declaration %#x rejected", unsupported_declarations[i]);
        INVALID(label);
    }
    check_singleton_sample("SM5.1 singleton SRV/sampler IDs differ from bindings", singleton, ARRAY_SIZE(singleton), TRUE,
            WINED3D_SHADER_RESOURCE_TEXTURE_2D);
#define TEXTURE_BASE() memcpy(code, singleton, sizeof(singleton))
#define TEXTURE_INVALID(label) check_singleton_sample(label, code, code[1], FALSE, WINED3D_SHADER_RESOURCE_NONE)
    TEXTURE_BASE(); code[8] = 0x07004058; code[16] = 0x00101072; code[24] = 0x00101246;
    check_singleton_sample("SM5.1 singleton Texture2DArray preserves three-coordinate operand", code, code[1], TRUE,
            WINED3D_SHADER_RESOURCE_TEXTURE_2DARRAY);
    TEXTURE_BASE(); code[8] = 0x07003058; code[16] = 0x00101072; code[24] = 0x00101246;
    check_singleton_sample("SM5.1 singleton TextureCube preserves cube type and direction operand", code, code[1], TRUE,
            WINED3D_SHADER_RESOURCE_TEXTURE_CUBE);
    TEXTURE_BASE(); code[12] = 255; TEXTURE_INVALID("SM5.1 SRV array remains rejected");
    TEXTURE_BASE(); code[6] = 255; TEXTURE_INVALID("SM5.1 sampler array remains rejected");
    TEXTURE_BASE(); code[14] = 1; TEXTURE_INVALID("SM5.1 singleton SRV space1 rejected");
    TEXTURE_BASE(); code[7] = 1; TEXTURE_INVALID("SM5.1 singleton sampler space1 rejected");
    TEXTURE_BASE(); code[2] |= 0x800; TEXTURE_INVALID("SM5.1 comparison sampler rejected");
    TEXTURE_BASE(); code[26] |= 0x04000000; TEXTURE_INVALID("SM5.1 relative descriptor operand rejected");
    TEXTURE_BASE(); code[27] = 78; TEXTURE_INVALID("SM5.1 mismatched SRV declaration ID rejected");
    TEXTURE_BASE(); code[30] = 89; TEXTURE_INVALID("SM5.1 mismatched sampler declaration ID rejected");
    TEXTURE_BASE(); code[11] = code[12] = 128; TEXTURE_INVALID("SM5.1 out-of-range SRV binding rejected");
    TEXTURE_BASE(); code[5] = code[6] = 16; TEXTURE_INVALID("SM5.1 out-of-range sampler binding rejected");
    TEXTURE_BASE(); code[8] = 0x07001058; TEXTURE_INVALID("SM5.1 unsupported 1D resource rejected");
    TEXTURE_BASE(); code[8] = 0x07002858; TEXTURE_INVALID("SM5.1 unsupported 3D resource rejected");
    TEXTURE_BASE(); code[8] = 0x07005058; TEXTURE_INVALID("SM5.1 unsupported CubeArray resource rejected");
    printf("%u parser fixtures, %u failures (no GPU or game tested)\n", checks, failures);
    return failures ? 1 : 0;
}
