/* CPU-only proof/rejection tests for the actual specializer. Game shader
 * bytes are loaded at runtime from the user's executable, never embedded. */
#include "../../../dlls/d3d12/gl_shader.c"
#include <stdio.h>

static HRESULT load_fixture(const char *path, UINT64 wanted, struct vkd3d_shader_code *shader)
{
    FILE *file = fopen(path, "rb");
    BYTE *bytes;
    long size;
    SIZE_T offset, i;
    UINT length;
    UINT64 hash;
    HRESULT hr = E_FAIL;
    memset(shader, 0, sizeof(*shader));
    if (!file) return E_FAIL;
    if (fseek(file, 0, SEEK_END) || (size = ftell(file)) < 32 || size > 128 * 1024 * 1024)
    { fclose(file); return E_INVALIDARG; }
    rewind(file);
    if (!(bytes = malloc(size))) { fclose(file); return E_OUTOFMEMORY; }
    if (fread(bytes, 1, size, file) != (SIZE_T)size) { free(bytes); fclose(file); return E_FAIL; }
    fclose(file);
    for (offset = 0; offset + 32 <= (SIZE_T)size; ++offset)
    {
        if (memcmp(bytes + offset, "DXBC", 4)) continue;
        memcpy(&length, bytes + offset + 24, 4);
        if (length < 32 || length > (SIZE_T)size - offset) continue;
        hash = 14695981039346656037ull;
        for (i = 0; i < length; ++i) hash = (hash ^ bytes[offset + i]) * 1099511628211ull;
        if (hash != wanted) continue;
        if (!(shader->code = malloc(length))) { hr = E_OUTOFMEMORY; break; }
        memcpy((void *)shader->code, bytes + offset, length);
        shader->size = length;
        hr = S_OK;
        break;
    }
    free(bytes);
    return hr;
}

static HRESULT mutate_origin(const struct vkd3d_shader_code *source, BOOL vertex,
        struct vkd3d_shader_code *output)
{
    D3D12_SHADER_BYTECODE bytecode = {source->code, source->size};
    struct shader_program program;
    struct instruction ins;
    struct operand_pool pool;
    struct operand *operands[5];
    DWORD *words = NULL;
    const DWORD *cursor, *end, *p;
    UINT i, dst, src;
    UINT id_output = ~0u;
    BOOL changed = FALSE;
    HRESULT hr = load_program(&bytecode, vertex ? 1 : 0, &program);
    if (hr != S_OK) goto done;
    if (vertex)
        for (i = 0; i < program.signatures.output.element_count; ++i)
            if (!strcmp(program.signatures.output.elements[i].semantic_name, "ID_VALUE")
                    && !program.signatures.output.elements[i].semantic_index)
                id_output = program.signatures.output.elements[i].register_index;
    if (!(words = malloc(program.count * sizeof(*words)))) { hr = E_OUTOFMEMORY; goto done; }
    memcpy(words, program.words, program.count * sizeof(*words));
    cursor = program.words + 2;
    end = program.words + program.count;
    while (cursor < end)
    {
        if (!read_instruction(&cursor, end, &ins)) { hr = E_INVALIDARG; goto done; }
        if ((vertex && ins.opcode != 0x36) || (!vertex && ins.opcode != 0x45 && ins.opcode != 0x48)) continue;
        pool.count = 0;
        p = ins.body;
        if (!wined3d_sm4_get_instruction_operand_count(ins.opcode, &dst, &src) || dst + src > ARRAY_SIZE(operands))
        { hr = E_FAIL; goto done; }
        for (i = 0; i < dst + src; ++i)
            if (!(operands[i] = read_operand(&pool, &p, ins.end, 0))) { hr = E_FAIL; goto done; }
        if (vertex)
        {
            UINT reg;
            if (!plain_register(operands[0], TPF_OUTPUT, &reg) || reg != id_output) continue;
            /* Replace direct input-ID copy with a temporary source. */
            words[operands[1]->start - program.words] &= ~0xff000u;
            words[operands[1]->start - program.words + 1] = 0;
        }
        else
        {
            const struct operand *relative = operands[3]->indices[1].relative;
            if (!relative) { hr = E_FAIL; goto done; }
            /* Texture index r0.x and sampler index r0.y are not equivalent. */
            words[relative->start - program.words] |= 0x10;
        }
        changed = TRUE;
        break;
    }
    if (!changed) { hr = E_FAIL; goto done; }
    program.dxbc.sections[program.section].data.code = words;
    hr = vkd3d_shader_serialize_dxbc(program.dxbc.section_count, program.dxbc.sections, output, NULL) < 0 ? E_FAIL : S_OK;
done:
    free(words);
    cleanup_program(&program);
    return hr;
}

static HRESULT move_vertex_id_output_register(const struct vkd3d_shader_code *source,
        struct vkd3d_shader_code *output)
{
    D3D12_SHADER_BYTECODE bytecode = {source->code, source->size};
    struct shader_program program;
    struct instruction ins;
    struct operand_pool pool;
    struct operand *operand;
    const DWORD *cursor, *end, *p;
    DWORD *words = NULL;
    BYTE *signature = NULL;
    UINT i, j, entries, name_offset, semantic_index, reg, replacement = 5;
    UINT declarations = 0, writes = 0, signatures = 0;
    HRESULT hr = load_program(&bytecode, 1, &program);

    if (hr != S_OK) goto done;
    if (!(words = malloc(program.count * sizeof(*words)))) { hr = E_OUTOFMEMORY; goto done; }
    memcpy(words, program.words, program.count * sizeof(*words));
    cursor = program.words + 2;
    end = program.words + program.count;
    while (cursor < end)
    {
        if (!read_instruction(&cursor, end, &ins)) { hr = E_INVALIDARG; goto done; }
        if (ins.opcode != 0x65 && ins.opcode != 0x36) continue;
        pool.count = 0;
        p = ins.body;
        if (!(operand = read_operand(&pool, &p, ins.end, 0))) { hr = E_INVALIDARG; goto done; }
        if (!plain_register(operand, TPF_OUTPUT, &reg) || reg != 4) continue;
        words[operand->end - program.words - 1] = replacement;
        if (ins.opcode == 0x65) ++declarations;
        else ++writes;
    }
    if (declarations != 1 || writes != 1) { hr = E_FAIL; goto done; }
    for (i = 0; i < program.dxbc.section_count; ++i)
    {
        struct vkd3d_shader_dxbc_section_desc *section = &program.dxbc.sections[i];
        if (section->tag != 0x4e47534f) continue; /* This fixture has an OSGN signature. */
        if (signature || section->data.size < 8) { hr = E_INVALIDARG; goto done; }
        if (!(signature = malloc(section->data.size))) { hr = E_OUTOFMEMORY; goto done; }
        memcpy(signature, section->data.code, section->data.size);
        memcpy(&entries, signature, sizeof(entries));
        if (entries > (section->data.size - 8) / 24) { hr = E_INVALIDARG; goto done; }
        for (j = 0; j < entries; ++j)
        {
            BYTE *entry = signature + 8 + j * 24;
            memcpy(&name_offset, entry, sizeof(name_offset));
            memcpy(&semantic_index, entry + 4, sizeof(semantic_index));
            memcpy(&reg, entry + 16, sizeof(reg));
            if (name_offset >= section->data.size || !memchr(signature + name_offset, 0,
                    section->data.size - name_offset)) { hr = E_INVALIDARG; goto done; }
            if (strcmp((char *)signature + name_offset, "ID_VALUE") || semantic_index || reg != 4) continue;
            memcpy(entry + 16, &replacement, sizeof(replacement));
            ++signatures;
        }
        section->data.code = signature;
    }
    if (signatures != 1) { hr = E_FAIL; goto done; }
    program.dxbc.sections[program.section].data.code = words;
    hr = vkd3d_shader_serialize_dxbc(program.dxbc.section_count, program.dxbc.sections, output, NULL) < 0 ? E_FAIL : S_OK;
done:
    free(words);
    free(signature);
    cleanup_program(&program);
    return hr;
}

static HRESULT weaken_array_guard(const struct vkd3d_shader_code *source, BOOL disjunction,
        struct vkd3d_shader_code *output)
{
    D3D12_SHADER_BYTECODE bytecode = {source->code, source->size};
    struct shader_program program;
    struct instruction ins;
    struct operand_pool pool;
    struct operand *operands[3];
    const DWORD *cursor, *end, *p;
    DWORD *words = NULL;
    UINT i, reg;
    BOOL changed = FALSE;
    HRESULT hr = load_program(&bytecode, 0, &program);
    if (hr != S_OK) goto done;
    if (!(words = malloc(program.count * sizeof(*words)))) { hr = E_OUTOFMEMORY; goto done; }
    memcpy(words, program.words, program.count * sizeof(*words));
    cursor = program.words + 2;
    end = program.words + program.count;
    while (cursor < end)
    {
        if (!read_instruction(&cursor, end, &ins)) { hr = E_INVALIDARG; goto done; }
        if (ins.opcode != (disjunction ? 0x01 : 0x27)) continue;
        pool.count = 0;
        p = ins.body;
        for (i = 0; i < 3; ++i)
            if (!(operands[i] = read_operand(&pool, &p, ins.end, 0))) { hr = E_INVALIDARG; goto done; }
        if (p != ins.end) { hr = E_INVALIDARG; goto done; }
        if (disjunction)
        {
            if (!plain_register(operands[1], TPF_TEMP, &reg) || !plain_register(operands[2], TPF_TEMP, &reg)) continue;
            /* (id != 0) OR another predicate can be true for id == 0. */
            words[ins.start - program.words] = (ins.token & ~0x7ffu) | 0x3c;
        }
        else
        {
            if (!plain_register(operands[1], TPF_INPUT, &reg) || reg != 5 || !immediate_zero(operands[2], 0)) continue;
            /* id != 1 does not imply id != 0. */
            words[operands[2]->end - program.words - 1] = 1;
        }
        changed = TRUE;
        break;
    }
    if (!changed) { hr = E_FAIL; goto done; }
    program.dxbc.sections[program.section].data.code = words;
    hr = vkd3d_shader_serialize_dxbc(program.dxbc.section_count, program.dxbc.sections, output, NULL) < 0 ? E_FAIL : S_OK;
done:
    free(words);
    cleanup_program(&program);
    return hr;
}

static HRESULT insert_before_opcode_stage(const struct vkd3d_shader_code *source, UINT stage, UINT opcode,
        const DWORD *insert, UINT insert_count, struct vkd3d_shader_code *output)
{
    D3D12_SHADER_BYTECODE bytecode = {source->code, source->size};
    struct shader_program program;
    struct instruction ins;
    const DWORD *cursor, *end;
    DWORD *words = NULL;
    UINT offset = 0;
    HRESULT hr = load_program(&bytecode, stage, &program);
    if (hr != S_OK) goto done;
    cursor = program.words + 2;
    end = program.words + program.count;
    while (cursor < end)
    {
        if (!read_instruction(&cursor, end, &ins)) { hr = E_INVALIDARG; goto done; }
        if (ins.opcode == opcode) { offset = ins.start - program.words; break; }
    }
    if (!offset) { hr = E_FAIL; goto done; }
    if (!(words = malloc((program.count + insert_count) * sizeof(*words)))) { hr = E_OUTOFMEMORY; goto done; }
    memcpy(words, program.words, offset * sizeof(*words));
    memcpy(words + offset, insert, insert_count * sizeof(*words));
    memcpy(words + offset + insert_count, program.words + offset, (program.count - offset) * sizeof(*words));
    words[1] = program.count + insert_count;
    program.dxbc.sections[program.section].data.code = words;
    program.dxbc.sections[program.section].data.size = words[1] * sizeof(*words);
    hr = vkd3d_shader_serialize_dxbc(program.dxbc.section_count, program.dxbc.sections, output, NULL) < 0 ? E_FAIL : S_OK;
done:
    free(words);
    cleanup_program(&program);
    return hr;
}

static HRESULT insert_before_opcode(const struct vkd3d_shader_code *source, UINT opcode,
        const DWORD *insert, UINT insert_count, struct vkd3d_shader_code *output)
{
    return insert_before_opcode_stage(source, 0, opcode, insert, insert_count, output);
}

static HRESULT mutate_vertex_fetch(const struct vkd3d_shader_code *source, UINT mode,
        struct vkd3d_shader_code *output)
{
    D3D12_SHADER_BYTECODE bytecode = {source->code, source->size};
    struct shader_program program;
    struct instruction ins;
    struct operand_pool pool;
    struct operand *ops[8];
    const DWORD *cursor, *end, *p;
    DWORD *words = NULL, saved[2];
    UINT dst, src, i;
    BOOL changed = FALSE;
    HRESULT hr = load_program(&bytecode, 1, &program);
    if (hr != S_OK) goto done;
    if (!(words = malloc(program.count * sizeof(*words)))) { hr = E_OUTOFMEMORY; goto done; }
    memcpy(words, program.words, program.count * sizeof(*words));
    cursor = program.words + 2; end = program.words + program.count;
    while (cursor < end)
    {
        if (!read_instruction(&cursor, end, &ins)) { hr = E_INVALIDARG; goto done; }
        if (ins.opcode != (mode == 0 ? 0x01 : mode == 1 ? 0x50 : 0x2d)) continue;
        if (!wined3d_sm4_get_instruction_operand_count(ins.opcode, &dst, &src) || dst + src > ARRAY_SIZE(ops))
        { hr = E_FAIL; goto done; }
        p = ins.body; pool.count = 0;
        for (i = 0; i < dst + src; ++i)
            if (!(ops[i] = read_operand(&pool, &p, ins.end, 0))) { hr = E_INVALIDARG; goto done; }
        if (mode == 0)
        {
            if (ops[1]->type != 8 || ops[2]->type != 4 || (ops[2]->token & 3) != 2) continue;
            words[(ops[2]->end - 4) - program.words] = 4;
        }
        else if (mode == 1)
        {
            if (ops[1]->end - ops[1]->start != 2 || ops[2]->end - ops[2]->start != 2)
            { hr = E_FAIL; goto done; }
            memcpy(saved, ops[1]->start, sizeof(saved));
            memcpy(words + (ops[1]->start - program.words), ops[2]->start, sizeof(saved));
            memcpy(words + (ops[2]->start - program.words), saved, sizeof(saved));
        }
        else
        {
            const struct operand *relative = ops[2]->indices[1].relative;
            UINT reg;
            if (!plain_register(relative, TPF_TEMP, &reg)) { hr = E_FAIL; goto done; }
            words[relative->start - program.words] = (relative->token & ~(0xff000u | 0x30u)) | 0x1000;
            words[relative->end - program.words - 1] = 7; /* SV_VertexID, not a uniform CB field. */
        }
        changed = TRUE; break;
    }
    if (!changed) { hr = E_FAIL; goto done; }
    program.dxbc.sections[program.section].data.code = words;
    hr = vkd3d_shader_serialize_dxbc(program.dxbc.section_count, program.dxbc.sections, output, NULL) < 0 ? E_FAIL : S_OK;
done:
    free(words); cleanup_program(&program); return hr;
}

static HRESULT make_main_index_literal(const struct vkd3d_shader_code *source, struct vkd3d_shader_code *output)
{
    D3D12_SHADER_BYTECODE bytecode = {source->code, source->size};
    struct shader_program program;
    struct instruction ins;
    struct operand_pool pool;
    struct operand *dst, *src;
    const DWORD *cursor, *end, *p;
    DWORD *words = NULL;
    UINT reg;
    BOOL changed = FALSE;
    HRESULT hr = load_program(&bytecode, 0, &program);
    if (hr != S_OK) goto done;
    if (!(words = malloc(program.count * sizeof(*words)))) { hr = E_OUTOFMEMORY; goto done; }
    memcpy(words, program.words, program.count * sizeof(*words));
    cursor = program.words + 2;
    end = program.words + program.count;
    while (cursor < end)
    {
        if (!read_instruction(&cursor, end, &ins)) { hr = E_INVALIDARG; goto done; }
        if (ins.opcode != 0x36) continue;
        pool.count = 0;
        p = ins.body;
        if (!(dst = read_operand(&pool, &p, ins.end, 0)) || !(src = read_operand(&pool, &p, ins.end, 0)))
        { hr = E_INVALIDARG; goto done; }
        if (!plain_register(dst, TPF_TEMP, &reg) || reg != 0 || ((dst->token >> 4) & 15) != 1
                || !plain_register(src, TPF_INPUT, &reg) || reg != 5 || src->end - src->start != 2) continue;
        words[src->start - program.words] = 0x00004001;
        words[src->start - program.words + 1] = 2;
        changed = TRUE;
        break;
    }
    if (!changed) { hr = E_FAIL; goto done; }
    program.dxbc.sections[program.section].data.code = words;
    hr = vkd3d_shader_serialize_dxbc(program.dxbc.section_count, program.dxbc.sections, output, NULL) < 0 ? E_FAIL : S_OK;
done:
    free(words);
    cleanup_program(&program);
    return hr;
}

static BOOL check_vector_literal_lanes(void)
{
    const DWORD tokens[] = {0x00004002, 224, 16, 0, 0x80000000};
    const DWORD *cursor = tokens;
    struct operand_pool pool = {0};
    struct operand *operand;
    struct shader_cb cbs[14] = {{0}};
    struct value_state state = {0};
    struct index_expression expression;
    UINT flat[32] = {0}, lane, component;

    if (!(operand = read_operand(&pool, &cursor, tokens + ARRAY_SIZE(tokens), 0))
            || cursor != tokens + ARRAY_SIZE(tokens)) return FALSE;
    for (lane = 0; lane < 4; ++lane)
    {
        expression = value_source(operand, lane, flat, cbs, &state);
        if (expression.kind != EXPRESSION_LITERAL || expression.literal != tokens[lane + 1]
                || immediate_zero(operand, lane) != (tokens[lane + 1] == 0)) return FALSE;
    }
    expression = value_source(operand, 4, flat, cbs, &state);
    return expression.kind == EXPRESSION_UNKNOWN && !immediate_zero(operand, 4)
            && !source_component(0x00101e46, 4, &component);
}

static HRESULT mutate_pixel_resource_dimension(const struct vkd3d_shader_code *source, UINT kind,
        struct vkd3d_shader_code *output)
{
    D3D12_SHADER_BYTECODE bytecode = {source->code, source->size};
    struct shader_program program;
    struct instruction ins;
    const DWORD *cursor, *end;
    DWORD *words = NULL;
    UINT changed = 0;
    HRESULT hr = load_program(&bytecode, 0, &program);
    if (hr != S_OK) goto done;
    if (!(words = malloc(program.count * sizeof(*words)))) { hr = E_OUTOFMEMORY; goto done; }
    memcpy(words, program.words, program.count * sizeof(*words));
    cursor = program.words + 2; end = program.words + program.count;
    while (cursor < end)
    {
        if (!read_instruction(&cursor, end, &ins)) { hr = E_INVALIDARG; goto done; }
        if (ins.opcode != 0x58) continue;
        words[ins.start - program.words] = (ins.token & ~0x7800u) | (kind << 11);
        ++changed;
    }
    if (changed != 1) { hr = E_FAIL; goto done; }
    program.dxbc.sections[program.section].data.code = words;
    hr = vkd3d_shader_serialize_dxbc(program.dxbc.section_count, program.dxbc.sections, output, NULL) < 0 ? E_FAIL : S_OK;
done:
    free(words); cleanup_program(&program); return hr;
}

static BOOL same_sample_coordinate(const struct vkd3d_shader_code *a, const struct vkd3d_shader_code *b)
{
    const struct vkd3d_shader_code *codes[2] = {a, b};
    struct shader_program programs[2] = {{0}};
    const DWORD *coordinates[2] = {NULL, NULL}, *cursor, *end, *p;
    UINT sizes[2] = {0, 0}, i;
    struct instruction ins;
    struct operand_pool pool;
    struct operand *operand;
    BOOL ok = FALSE;
    for (i = 0; i < 2; ++i)
    {
        D3D12_SHADER_BYTECODE bytecode = {codes[i]->code, codes[i]->size};
        if (load_program(&bytecode, 0, &programs[i]) != S_OK) goto done;
        cursor = programs[i].words + 2; end = programs[i].words + programs[i].count;
        while (cursor < end)
        {
            if (!read_instruction(&cursor, end, &ins)) goto done;
            if (ins.opcode != 0x45) continue;
            if (coordinates[i]) goto done;
            pool.count = 0; p = ins.body;
            if (!read_operand(&pool, &p, ins.end, 0) || !(operand = read_operand(&pool, &p, ins.end, 0))) goto done;
            coordinates[i] = operand->start;
            sizes[i] = operand->end - operand->start;
        }
    }
    ok = coordinates[0] && coordinates[1] && sizes[0] == sizes[1]
            && !memcmp(coordinates[0], coordinates[1], sizes[0] * sizeof(DWORD));
done:
    cleanup_program(&programs[0]); cleanup_program(&programs[1]); return ok;
}

static HRESULT make_lod_sample(const struct vkd3d_shader_code *source, UINT mode,
        struct vkd3d_shader_code *output)
{
    D3D12_SHADER_BYTECODE bytecode = {source->code, source->size};
    struct shader_program program = {0};
    struct instruction ins;
    const DWORD *cursor, *end;
    DWORD *words = NULL, extension = 1 | (1 << 9) | (15 << 13);
    UINT out = 2, begin, changed = 0;
    HRESULT hr = load_program(&bytecode, 0, &program);
    if (hr != S_OK) goto done;
    if (!(words = malloc(program.count * 4 * sizeof(*words)))) { hr = E_OUTOFMEMORY; goto done; }
    memcpy(words, program.words, 2 * sizeof(*words));
    cursor = program.words + 2; end = program.words + program.count;
    if (mode == 2) extension |= 0x40; /* Reserved sample-control bit. */
    if (mode == 3) extension = 2; /* Resource-dimension extension is not a texel offset. */
    if (mode == 4) extension |= 1 << 17; /* W offset is invalid for Texture2D. */
    while (cursor < end)
    {
        if (!read_instruction(&cursor, end, &ins)) { hr = E_INVALIDARG; goto done; }
        if (ins.opcode != 0x45)
        {
            memcpy(words + out, ins.start, (ins.end - ins.start) * sizeof(*words));
            out += ins.end - ins.start;
            continue;
        }
        if (ins.body != ins.start + 1) { hr = E_FAIL; goto done; }
        begin = out++;
        if (mode) words[out++] = extension;
        memcpy(words + out, ins.body, (ins.end - ins.body) * sizeof(*words));
        out += ins.end - ins.body;
        if (mode != 5) { words[out++] = 0x00004001; words[out++] = 0x40000000; } /* LOD 2.0. */
        words[begin] = (ins.token & ~0x7f0007ffu) | ((out - begin) << 24)
                | (mode ? TPF_MODIFIER : 0) | (mode == 5 ? 0x45 : 0x48);
        ++changed;
    }
    if (changed != 1) { hr = E_FAIL; goto done; }
    words[1] = out;
    program.dxbc.sections[program.section].data.code = words;
    program.dxbc.sections[program.section].data.size = out * sizeof(*words);
    hr = vkd3d_shader_serialize_dxbc(program.dxbc.section_count, program.dxbc.sections, output, NULL) < 0 ? E_FAIL : S_OK;
done:
    free(words); cleanup_program(&program); return hr;
}

/* Compare all non-binding load/sample operands, including LOD and instruction
 * extensions, across the rewrite. This also covers samples inside loops. */
static BOOL same_sample_operations(const struct vkd3d_shader_code *a, const struct vkd3d_shader_code *b)
{
    const struct vkd3d_shader_code *codes[2] = {a, b};
    struct shader_program programs[2] = {{0}};
    struct instruction ins[2];
    const DWORD *cursor[2], *end[2], *p;
    struct operand_pool pools[2];
    struct operand *operands[2][5];
    UINT i, j, dst, src, count, samples = 0;
    BOOL found[2], ok = FALSE;
    for (i = 0; i < 2; ++i)
    {
        D3D12_SHADER_BYTECODE bytecode = {codes[i]->code, codes[i]->size};
        if (load_program(&bytecode, 0, &programs[i]) != S_OK) goto done;
        cursor[i] = programs[i].words + 2; end[i] = programs[i].words + programs[i].count;
    }
    for (;;)
    {
        for (i = 0; i < 2; ++i)
        {
            found[i] = FALSE;
            while (cursor[i] < end[i])
            {
                if (!read_instruction(&cursor[i], end[i], &ins[i])) goto done;
                if (ins[i].opcode == 0x45 || ins[i].opcode == 0x48 || ins[i].opcode == 0x2d)
                { found[i] = TRUE; break; }
            }
        }
        if (!found[0] || !found[1]) { ok = found[0] == found[1] && samples; goto done; }
        if ((ins[0].token & ~0x7f000000u) != (ins[1].token & ~0x7f000000u)
                || ins[0].body - ins[0].start != ins[1].body - ins[1].start
                || memcmp(ins[0].start + 1, ins[1].start + 1,
                (ins[0].body - ins[0].start - 1) * sizeof(DWORD))) goto done;
        if (!wined3d_sm4_get_instruction_operand_count(ins[0].opcode, &dst, &src)) goto done;
        count = dst + src;
        if (count > 5) goto done;
        for (i = 0; i < 2; ++i)
        {
            pools[i].count = 0; p = ins[i].body;
            for (j = 0; j < count; ++j)
                if (!(operands[i][j] = read_operand(&pools[i], &p, ins[i].end, 0))) goto done;
            if (p != ins[i].end) goto done;
        }
        for (j = 0; j < count; ++j)
        {
            if (j == 2 || j == 3) continue;
            if (operands[0][j]->end - operands[0][j]->start != operands[1][j]->end - operands[1][j]->start
                    || memcmp(operands[0][j]->start, operands[1][j]->start,
                    (operands[0][j]->end - operands[0][j]->start) * sizeof(DWORD))) goto done;
        }
        ++samples;
    }
done:
    cleanup_program(&programs[0]); cleanup_program(&programs[1]); return ok;
}

static BOOL check_shader_pair_matrix(const char *path)
{
    struct vkd3d_shader_code shaders[64] = {{0}}, source, output;
    struct vkd3d_shader_dxbc_desc dxbc;
    struct d3d12_gl_shader_specialization metadata;
    struct d3d12_gl_vertex_specialization vertex_metadata;
    D3D12_INPUT_LAYOUT_DESC empty_layout = {0};
    D3D12_SHADER_BYTECODE vs, ps;
    FILE *file = fopen(path, "rb");
    BYTE *bytes = NULL;
    UINT stages[64], count = 0, vertex_count = 0, pixel_count = 0, i, j, k, length, version;
    UINT pairs = 0, accepted = 0, ordinary = 0, rejected = 0;
    UINT vertex_accepted = 0, vertex_ordinary = 0, vertex_rejected = 0;
    SIZE_T offset;
    long size;
    HRESULT hr;
    BOOL found, ok = FALSE;
    if (!file) return FALSE;
    if (fseek(file, 0, SEEK_END) || (size = ftell(file)) < 32 || size > 128 * 1024 * 1024) goto done;
    rewind(file);
    if (!(bytes = malloc(size)) || fread(bytes, 1, size, file) != (SIZE_T)size) goto done;
    fclose(file);
    file = NULL;
    for (offset = 0; offset + 32 <= (SIZE_T)size; ++offset)
    {
        if (memcmp(bytes + offset, "DXBC", 4)) continue;
        memcpy(&length, bytes + offset + 24, 4);
        if (length < 32 || length > (SIZE_T)size - offset) continue;
        source.code = bytes + offset;
        source.size = length;
        memset(&dxbc, 0, sizeof(dxbc));
        if (vkd3d_shader_parse_dxbc(&source, 0, &dxbc, NULL) < 0) continue;
        found = FALSE;
        version = 0;
        for (k = 0; k < dxbc.section_count; ++k)
            if ((dxbc.sections[k].tag == 0x58454853 || dxbc.sections[k].tag == 0x52444853)
                    && dxbc.sections[k].data.size >= 8)
            {
                memcpy(&version, dxbc.sections[k].data.code, 4);
                found = (version & 0xffff) == 0x51 && (version >> 16) <= 1;
                break;
            }
        vkd3d_shader_free_dxbc(&dxbc);
        if (!found) continue;
        if (count == ARRAY_SIZE(shaders) || !(shaders[count].code = malloc(length))) goto done;
        memcpy((void *)shaders[count].code, source.code, length);
        shaders[count].size = length;
        stages[count++] = version >> 16;
        if (version >> 16) ++vertex_count; else ++pixel_count;
        offset += length - 1;
    }
    if (vertex_count != 22 || pixel_count != 22)
    {
        printf("FAIL: robustness matrix found %u VS and %u PS, expected 22 each\n", vertex_count, pixel_count);
        goto done;
    }
    for (i = 0; i < count; ++i)
    {
        if (stages[i] != 1) continue;
        vs.pShaderBytecode = shaders[i].code; vs.BytecodeLength = shaders[i].size;
        memset(&output, 0, sizeof(output));
        hr = d3d12_gl_shader_specialize_vertex_fetch(&vs, &empty_layout, &vertex_metadata, &output);
        if (hr == S_OK && vertex_metadata.enabled && vertex_metadata.binding_count
                && vertex_metadata.binding_count <= 16 && output.code && output.size) ++vertex_accepted;
        else if (hr == S_FALSE && !vertex_metadata.enabled && !output.code) ++vertex_ordinary;
        else if ((hr == E_NOTIMPL || hr == E_INVALIDARG) && !vertex_metadata.enabled && !output.code) ++vertex_rejected;
        else
        {
            printf("FAIL: vertex matrix shader %u hr %#lx or output ownership\n", i, (unsigned long)hr);
            vkd3d_shader_free_shader_code(&output); goto done;
        }
        vkd3d_shader_free_shader_code(&output);
        for (j = 0; j < count; ++j)
        {
            if (stages[j]) continue;
            ps.pShaderBytecode = shaders[j].code; ps.BytecodeLength = shaders[j].size;
            memset(&output, 0, sizeof(output));
            hr = d3d12_gl_shader_specialize_flat_texture(&vs, &ps, &empty_layout, &metadata, &output);
            ++pairs;
            if (hr == S_OK && metadata.enabled && metadata.binding_count && metadata.binding_count <= 16
                    && output.code && output.size) ++accepted;
            else if (hr == S_FALSE && !metadata.enabled && !output.code) ++ordinary;
            else if ((hr == E_NOTIMPL || hr == E_INVALIDARG) && !metadata.enabled && !output.code) ++rejected;
            else
            {
                printf("FAIL: pair matrix VS%u PS%u returned unexpected hr %#lx or output ownership\n",
                        i, j, (unsigned long)hr);
                vkd3d_shader_free_shader_code(&output);
                goto done;
            }
            vkd3d_shader_free_shader_code(&output);
        }
    }
    printf("PASS: %u CPU-only shader pairs return safely (%u specialized, %u ordinary, %u rejected; no rendering claim)\n",
            pairs, accepted, ordinary, rejected);
    printf("PASS: 22 vertex-fetch proofs return safely (%u specialized, %u ordinary, %u rejected; no rendering claim)\n",
            vertex_accepted, vertex_ordinary, vertex_rejected);
    ok = pairs == 484;
done:
    if (file) fclose(file);
    free(bytes);
    for (i = 0; i < ARRAY_SIZE(shaders); ++i) free((void *)shaders[i].code);
    return ok;
}

int main(int argc, char **argv)
{
    static const DWORD guard_clobbers[2][7] =
    {
        /* add r0.x, l(1.0), l(1.0) */
        {0x07000000, 0x00100012, 0, 0x00004001, 0x3f800000, 0x00004001, 0x3f800000},
        /* sincos r0.x, r0.y, l(1.0): both destinations must invalidate proofs. */
        {0x0700004d, 0x00100012, 0, 0x00100022, 0, 0x00004001, 0x3f800000},
    };
    static const DWORD unsupported_control[2][3] =
    {
        {0x0304003f, 0x00004001, 0}, /* retc_nz l(0) */
        {0x0300003f, 0x00004001, 0}, /* retc_z l(0) */
    };
    static const DWORD different_branch_indices[] =
    {
        0x0304001f, 0x0010100a, 2, /* if_nz interpolated color.x */
        0x05000036, 0x00100012, 0, 0x00004001, 1,
        0x01000012,
        0x05000036, 0x00100012, 0, 0x00004001, 2,
        0x01000015,
    };
    static const DWORD loop_index_clobber[] =
    {
        0x01000030,
        0x07000000, 0x00100012, 0, 0x0010000a, 0, 0x00004001, 1,
        0x01000002, 0x01000016,
    };
    static const DWORD switch_missing_break[] =
    {
        0x0300004c, 0x0010100a, 4,
        0x03000006, 0x00004001, 1,
        0x05000036, 0x00100022, 0, 0x00004001, 0,
        0x01000002, 0x0100000a,
        0x05000036, 0x00100022, 0, 0x00004001, 1,
        0x01000017,
    };
    static const DWORD switch_untouched_index[] =
    {
        0x0300004c, 0x0010100a, 4,
        0x03000006, 0x00004001, 1,
        0x05000036, 0x00100022, 0, 0x00004001, 0,
        0x01000002, 0x0100000a,
        0x05000036, 0x00100022, 0, 0x00004001, 1,
        0x01000002, 0x01000017,
    };
    const char *path = argc > 1 ? argv[1]
            : "Z:/Users/Jonathan/WineskinTests/games/PennysBigBreakaway/Penny's Big Breakaway/PennysBigBreakaway.exe";
    D3D12_INPUT_ELEMENT_DESC elements[] =
    {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"ID_VALUE", 0, DXGI_FORMAT_R16G16B16A16_UINT, 0, 56, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    };
    D3D12_INPUT_LAYOUT_DESC layout = {elements, ARRAY_SIZE(elements)};
    D3D12_INPUT_ELEMENT_DESC array_elements[] =
    {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 32, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"ID_VALUE", 0, DXGI_FORMAT_R16G16B16A16_UINT, 0, 56, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    };
    D3D12_INPUT_LAYOUT_DESC array_layout = {array_elements, ARRAY_SIZE(array_elements)};
    D3D12_INPUT_ELEMENT_DESC sdf_elements[] =
    {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"COLOR", 1, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 32, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"ID_VALUE", 0, DXGI_FORMAT_R16G16B16A16_UINT, 0, 56, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    };
    D3D12_INPUT_LAYOUT_DESC sdf_layout = {sdf_elements, ARRAY_SIZE(sdf_elements)};
    D3D12_INPUT_ELEMENT_DESC multi_elements[] =
    {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 2, DXGI_FORMAT_R32G32_FLOAT, 0, 32, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"ID_VALUE", 0, DXGI_FORMAT_R16G16B16A16_UINT, 0, 56, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    };
    D3D12_INPUT_LAYOUT_DESC multi_layout = {multi_elements, ARRAY_SIZE(multi_elements)};
    D3D12_INPUT_ELEMENT_DESC skinned_elements[] =
    {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"NORMAL", 0, DXGI_FORMAT_R16G16B16A16_SNORM, 0, 32, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"JOINT_WEIGHT", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 48, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"JOINT_INDEX", 0, DXGI_FORMAT_R8G8B8A8_UINT, 0, 52, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"ID_VALUE", 0, DXGI_FORMAT_R16G16B16A16_UINT, 0, 56, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"SV_VertexID", 0, DXGI_FORMAT_R32_UINT, 0, D3D12_APPEND_ALIGNED_ELEMENT, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    };
    D3D12_INPUT_LAYOUT_DESC skinned_layout = {skinned_elements, ARRAY_SIZE(skinned_elements)};
    D3D12_INPUT_ELEMENT_DESC cube_elements[] =
    {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"ID_VALUE", 0, DXGI_FORMAT_R16G16B16A16_UINT, 0, 56, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    };
    D3D12_INPUT_LAYOUT_DESC cube_layout = {cube_elements, ARRAY_SIZE(cube_elements)};
    struct vkd3d_shader_code vs = {0}, ps = {0}, mutated = {0}, output = {0};
    struct vkd3d_shader_code array_vs = {0}, array_ps = {0};
    struct vkd3d_shader_code sdf_vs = {0}, sdf_ps = {0};
    struct vkd3d_shader_code multi_vs = {0}, multi_ps = {0};
    struct vkd3d_shader_code skinned_vs = {0}, skinned_ps = {0};
    struct vkd3d_shader_code cube_vs = {0}, cube_ps = {0}, instanced_vs = {0};
    struct d3d12_gl_shader_specialization metadata;
    struct d3d12_gl_vertex_specialization vertex_metadata;
    D3D12_SHADER_BYTECODE vs_code, ps_code, bad_code;
    struct vkd3d_shader_scan_descriptor_info descriptors = {VKD3D_SHADER_STRUCTURE_TYPE_SCAN_DESCRIPTOR_INFO};
    struct vkd3d_shader_compile_info scan = {VKD3D_SHADER_STRUCTURE_TYPE_COMPILE_INFO};
    UINT i;
    BOOL found_array;
    HRESULT hr = S_OK;
    int result = 1;
#define REQUIRE(test) do { if (!(test)) { printf("FAIL: %s (hr %#lx)\n", #test, (unsigned long)hr); goto done; } } while (0)
    REQUIRE(check_vector_literal_lanes());
    puts("PASS: all four immediate-vector lanes are bounded and retain raw UINT bits");
    hr = load_fixture(path, 0x30fa0ed61d6d2388ull, &vs); REQUIRE(SUCCEEDED(hr));
    hr = load_fixture(path, 0x05bbe50d5f193db8ull, &ps); REQUIRE(SUCCEEDED(hr));
    vs_code.pShaderBytecode = vs.code; vs_code.BytecodeLength = vs.size;
    ps_code.pShaderBytecode = ps.code; ps_code.BytecodeLength = ps.size;
    hr = d3d12_gl_shader_specialize_flat_texture(&vs_code, &ps_code, &layout, &metadata, &output);
    REQUIRE(hr == S_OK && metadata.enabled && metadata.input_slot == 0 && metadata.input_offset == 56
            && metadata.input_width == 2 && metadata.descriptor_count == 256 && metadata.zero_is_null
            && metadata.srv_dimension == D3D_SRV_DIMENSION_TEXTURE2D);
    scan.next = &descriptors; scan.source = output;
    scan.source_type = VKD3D_SHADER_SOURCE_DXBC_TPF; scan.target_type = VKD3D_SHADER_TARGET_SPIRV_BINARY;
    REQUIRE(vkd3d_shader_scan(&scan, NULL) >= 0 && descriptors.descriptor_count == 2);
    for (i = 0; i < descriptors.descriptor_count; ++i)
        REQUIRE(descriptors.descriptors[i].count == 1 && !descriptors.descriptors[i].register_index
                && !descriptors.descriptors[i].register_space);
    vkd3d_shader_free_scan_descriptor_info(&descriptors);
    memset(&descriptors, 0, sizeof(descriptors));
    vkd3d_shader_free_shader_code(&output);
    memset(&output, 0, sizeof(output));
    puts("PASS: actual shader pair proves UINT16 input origin and rewrites to two singleton bindings");

    elements[3].Format = DXGI_FORMAT_R16G16B16A16_UNORM;
    hr = d3d12_gl_shader_specialize_flat_texture(&vs_code, &ps_code, &layout, &metadata, &output);
    REQUIRE(hr == E_NOTIMPL && !metadata.enabled && !output.code);
    elements[3].Format = DXGI_FORMAT_R16G16B16A16_UINT;
    elements[3].InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA;
    hr = d3d12_gl_shader_specialize_flat_texture(&vs_code, &ps_code, &layout, &metadata, &output);
    REQUIRE(hr == S_OK && metadata.enabled && metadata.flat_count == 1 && metadata.flat_inputs[0].per_instance);
    vkd3d_shader_free_shader_code(&output); memset(&output, 0, sizeof(output));
    elements[3].InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
    puts("PASS: a normalized ID layout is rejected and a per-instance one is a per-instance selector");

    hr = mutate_origin(&vs, TRUE, &mutated); REQUIRE(SUCCEEDED(hr));
    bad_code.pShaderBytecode = mutated.code; bad_code.BytecodeLength = mutated.size;
    hr = d3d12_gl_shader_specialize_flat_texture(&bad_code, &ps_code, &layout, &metadata, &output);
    REQUIRE(hr == E_NOTIMPL && !metadata.enabled && !output.code);
    vkd3d_shader_free_shader_code(&mutated); memset(&mutated, 0, sizeof(mutated));
    puts("PASS: transformed vertex ID provenance is rejected");
    hr = mutate_origin(&ps, FALSE, &mutated); REQUIRE(SUCCEEDED(hr));
    bad_code.pShaderBytecode = mutated.code; bad_code.BytecodeLength = mutated.size;
    hr = d3d12_gl_shader_specialize_flat_texture(&vs_code, &bad_code, &layout, &metadata, &output);
    REQUIRE(hr == E_NOTIMPL && !metadata.enabled && !output.code);
    puts("PASS: differing texture/sampler indices are rejected");
    vkd3d_shader_free_shader_code(&mutated); memset(&mutated, 0, sizeof(mutated));
    /* Keep the semantic/type and direct vertex-input copy, but move both the
     * declaration and MOV destination to o5. PS still reads v4, so semantic
     * matching alone would prove the wrong register's value. */
    hr = move_vertex_id_output_register(&vs, &mutated); REQUIRE(SUCCEEDED(hr));
    bad_code.pShaderBytecode = mutated.code; bad_code.BytecodeLength = mutated.size;
    hr = d3d12_gl_shader_specialize_flat_texture(&bad_code, &ps_code, &layout, &metadata, &output);
    REQUIRE(hr == E_NOTIMPL && !metadata.enabled && !output.code);
    puts("PASS: matching semantics at incompatible VS/PS register locations are rejected");
    vkd3d_shader_free_shader_code(&mutated); memset(&mutated, 0, sizeof(mutated));

    hr = load_fixture(path, 0xd66009ce39a5c9d8ull, &array_vs); REQUIRE(SUCCEEDED(hr));
    hr = load_fixture(path, 0x3df5921816088878ull, &array_ps); REQUIRE(SUCCEEDED(hr));
    vs_code.pShaderBytecode = array_vs.code; vs_code.BytecodeLength = array_vs.size;
    ps_code.pShaderBytecode = array_ps.code; ps_code.BytecodeLength = array_ps.size;
    hr = d3d12_gl_shader_specialize_flat_texture(&vs_code, &ps_code, &array_layout, &metadata, &output);
    REQUIRE(hr == S_OK && metadata.enabled && metadata.input_slot == 0 && metadata.input_offset == 56
            && metadata.input_width == 2 && metadata.descriptor_count == 256 && metadata.zero_is_null
            && metadata.srv_dimension == D3D_SRV_DIMENSION_TEXTURE2DARRAY);
    descriptors.type = VKD3D_SHADER_STRUCTURE_TYPE_SCAN_DESCRIPTOR_INFO;
    scan.source = output;
    REQUIRE(vkd3d_shader_scan(&scan, NULL) >= 0 && descriptors.descriptor_count == 3);
    found_array = FALSE;
    for (i = 0; i < descriptors.descriptor_count; ++i)
    {
        REQUIRE(descriptors.descriptors[i].count == 1 && !descriptors.descriptors[i].register_index
                && !descriptors.descriptors[i].register_space);
        if (descriptors.descriptors[i].type == VKD3D_SHADER_DESCRIPTOR_TYPE_SRV)
        {
            REQUIRE(descriptors.descriptors[i].resource_type == VKD3D_SHADER_RESOURCE_TEXTURE_2DARRAY);
            found_array = TRUE;
        }
    }
    REQUIRE(found_array);
    vkd3d_shader_free_scan_descriptor_info(&descriptors);
    memset(&descriptors, 0, sizeof(descriptors));
    vkd3d_shader_free_shader_code(&output); memset(&output, 0, sizeof(output));
    puts("PASS: actual Texture2DArray pair preserves dimension and captures the AND guard before condition-temp reuse");
    for (i = 0; i < 2; ++i)
    {
        hr = weaken_array_guard(&array_ps, !!i, &mutated); REQUIRE(SUCCEEDED(hr));
        bad_code.pShaderBytecode = mutated.code; bad_code.BytecodeLength = mutated.size;
        hr = d3d12_gl_shader_specialize_flat_texture(&vs_code, &bad_code, &array_layout, &metadata, &output);
        REQUIRE(hr == S_OK && metadata.enabled && metadata.has_flat && metadata.binding_count == 1
                && !metadata.bindings[0].zero_is_null);
        vkd3d_shader_free_shader_code(&output); memset(&output, 0, sizeof(output));
        vkd3d_shader_free_shader_code(&mutated); memset(&mutated, 0, sizeof(mutated));
    }
    puts("PASS: compare-to-one and OR guards bind descriptor zero normally");
    for (i = 0; i < 2; ++i)
    {
        hr = insert_before_opcode(&array_ps, 0x1f, guard_clobbers[i], ARRAY_SIZE(guard_clobbers[i]), &mutated);
        REQUIRE(SUCCEEDED(hr));
        bad_code.pShaderBytecode = mutated.code; bad_code.BytecodeLength = mutated.size;
        hr = d3d12_gl_shader_specialize_flat_texture(&vs_code, &bad_code, &array_layout, &metadata, &output);
        REQUIRE(hr == S_OK && metadata.enabled && metadata.has_flat && metadata.binding_count == 1
                && !metadata.bindings[0].zero_is_null);
        vkd3d_shader_free_shader_code(&output); memset(&output, 0, sizeof(output));
        vkd3d_shader_free_shader_code(&mutated); memset(&mutated, 0, sizeof(mutated));
    }
    puts("PASS: arithmetic and multiple-output writes invalidate stale zero-ID guard proofs");

    hr = load_fixture(path, 0x525a98101693979full, &sdf_vs); REQUIRE(SUCCEEDED(hr));
    hr = load_fixture(path, 0x17c5eb3da134191eull, &sdf_ps); REQUIRE(SUCCEEDED(hr));
    vs_code.pShaderBytecode = sdf_vs.code; vs_code.BytecodeLength = sdf_vs.size;
    ps_code.pShaderBytecode = sdf_ps.code; ps_code.BytecodeLength = sdf_ps.size;
    hr = d3d12_gl_shader_specialize_flat_texture(&vs_code, &ps_code, &sdf_layout, &metadata, &output);
    REQUIRE(hr == S_OK && metadata.enabled && metadata.input_slot == 0 && metadata.input_offset == 56
            && metadata.input_width == 2 && metadata.descriptor_count == 256 && !metadata.zero_is_null
            && metadata.srv_dimension == D3D_SRV_DIMENSION_TEXTURE2D);
    descriptors.type = VKD3D_SHADER_STRUCTURE_TYPE_SCAN_DESCRIPTOR_INFO;
    scan.source = output;
    REQUIRE(vkd3d_shader_scan(&scan, NULL) >= 0 && descriptors.descriptor_count == 2);
    vkd3d_shader_free_scan_descriptor_info(&descriptors); memset(&descriptors, 0, sizeof(descriptors));
    vkd3d_shader_free_shader_code(&output); memset(&output, 0, sizeof(output));
    puts("PASS: actual SDF/color arithmetic pair specializes without treating descriptor zero as null");
    for (i = 0; i < 2; ++i)
    {
        hr = insert_before_opcode(&sdf_ps, 0x3e, unsupported_control[i], ARRAY_SIZE(unsupported_control[i]), &mutated);
        REQUIRE(SUCCEEDED(hr));
        bad_code.pShaderBytecode = mutated.code; bad_code.BytecodeLength = mutated.size;
        hr = d3d12_gl_shader_specialize_flat_texture(&vs_code, &bad_code, &sdf_layout, &metadata, &output);
        REQUIRE(hr == E_NOTIMPL && !metadata.enabled && !output.code);
        vkd3d_shader_free_shader_code(&mutated); memset(&mutated, 0, sizeof(mutated));
    }
    puts("PASS: unmodelled conditional return remains rejected");

    /* These modifications affect the index itself, rather than only its guard. */
    vs_code.pShaderBytecode = vs.code; vs_code.BytecodeLength = vs.size;
    for (i = 0; i < 3; ++i)
    {
        const DWORD *insert = i == 0 ? guard_clobbers[0] : i == 1 ? different_branch_indices : loop_index_clobber;
        UINT count = i == 0 ? ARRAY_SIZE(guard_clobbers[0]) : i == 1 ? ARRAY_SIZE(different_branch_indices) : ARRAY_SIZE(loop_index_clobber);
        hr = insert_before_opcode(&ps, 0x45, insert, count, &mutated); REQUIRE(SUCCEEDED(hr));
        bad_code.pShaderBytecode = mutated.code; bad_code.BytecodeLength = mutated.size;
        hr = d3d12_gl_shader_specialize_flat_texture(&vs_code, &bad_code, &layout, &metadata, &output);
        REQUIRE(hr == E_NOTIMPL && !metadata.enabled && !output.code);
        vkd3d_shader_free_shader_code(&mutated); memset(&mutated, 0, sizeof(mutated));
    }
    puts("PASS: index arithmetic clobber, unequal branch join and loop-carried index remain rejected");
    hr = insert_before_opcode(&ps, 0x45, switch_missing_break, ARRAY_SIZE(switch_missing_break), &mutated);
    REQUIRE(SUCCEEDED(hr));
    bad_code.pShaderBytecode = mutated.code; bad_code.BytecodeLength = mutated.size;
    hr = d3d12_gl_shader_specialize_flat_texture(&vs_code, &bad_code, &layout, &metadata, &output);
    REQUIRE(hr == E_INVALIDARG && !metadata.enabled && !output.code);
    vkd3d_shader_free_shader_code(&mutated); memset(&mutated, 0, sizeof(mutated));
    puts("PASS: malformed switch lacking its terminating break is rejected by source validation");
    hr = insert_before_opcode(&ps, 0x45, switch_untouched_index, ARRAY_SIZE(switch_untouched_index), &mutated);
    REQUIRE(SUCCEEDED(hr));
    bad_code.pShaderBytecode = mutated.code; bad_code.BytecodeLength = mutated.size;
    {
        struct shader_program parsed;
        hr = load_program(&bad_code, 0, &parsed);
        printf("Synthetic switch source validation: %#lx\n", (unsigned long)hr);
        cleanup_program(&parsed);
        REQUIRE(hr == S_OK);
    }
    hr = d3d12_gl_shader_specialize_flat_texture(&vs_code, &bad_code, &layout, &metadata, &output);
    REQUIRE(hr == S_OK && metadata.binding_count == 1 && metadata.bindings[0].index_kind == D3D12_GL_INDEX_FLAT);
    vkd3d_shader_free_shader_code(&output); memset(&output, 0, sizeof(output));
    vkd3d_shader_free_shader_code(&mutated); memset(&mutated, 0, sizeof(mutated));
    puts("PASS: switch preserves an untouched flat-index component");

    hr = load_fixture(path, 0x8397d7331bc92eb9ull, &multi_vs); REQUIRE(SUCCEEDED(hr));
    hr = load_fixture(path, 0x00defe37447c4dd0ull, &multi_ps); REQUIRE(SUCCEEDED(hr));
    vs_code.pShaderBytecode = multi_vs.code; vs_code.BytecodeLength = multi_vs.size;
    ps_code.pShaderBytecode = multi_ps.code; ps_code.BytecodeLength = multi_ps.size;
    hr = d3d12_gl_shader_specialize_flat_texture(&vs_code, &ps_code, &multi_layout, &metadata, &output);
    REQUIRE(hr == S_OK && metadata.enabled && metadata.has_flat && metadata.binding_count == 3);
    REQUIRE(metadata.bindings[0].index_kind == D3D12_GL_INDEX_FLAT && !metadata.bindings[0].zero_is_null);
    REQUIRE(metadata.bindings[1].index_kind == D3D12_GL_INDEX_LITERAL && metadata.bindings[1].literal == 1);
    REQUIRE(metadata.bindings[2].index_kind == D3D12_GL_INDEX_CBV && metadata.bindings[2].cb_register == 5
            && !metadata.bindings[2].cb_space && metadata.bindings[2].cb_vec == 2
            && metadata.bindings[2].cb_component == 3 && metadata.bindings[2].zero_is_null);
    descriptors.type = VKD3D_SHADER_STRUCTURE_TYPE_SCAN_DESCRIPTOR_INFO;
    scan.source = output;
    REQUIRE(vkd3d_shader_scan(&scan, NULL) >= 0 && descriptors.descriptor_count == 7);
    vkd3d_shader_free_scan_descriptor_info(&descriptors); memset(&descriptors, 0, sizeof(descriptors));
    vkd3d_shader_free_shader_code(&output); memset(&output, 0, sizeof(output));
    puts("PASS: actual multi-sample Penny pair lowers to flat, literal1 and guarded CB5[2].w binding pairs");
    hr = make_main_index_literal(&multi_ps, &mutated); REQUIRE(SUCCEEDED(hr));
    bad_code.pShaderBytecode = mutated.code; bad_code.BytecodeLength = mutated.size;
    hr = d3d12_gl_shader_specialize_flat_texture(&vs_code, &bad_code, NULL, &metadata, &output);
    REQUIRE(hr == S_OK && metadata.enabled && !metadata.has_flat && metadata.binding_count == 3);
    REQUIRE(metadata.bindings[0].index_kind == D3D12_GL_INDEX_LITERAL && metadata.bindings[0].literal == 2);
    puts("PASS: purely uniform/literal shader needs no flat vertex layout or draw splitting");
    vkd3d_shader_free_shader_code(&output); memset(&output, 0, sizeof(output));
    vkd3d_shader_free_shader_code(&mutated); memset(&mutated, 0, sizeof(mutated));
    hr = load_fixture(path, 0x086b4557e3164fceull, &skinned_vs); REQUIRE(SUCCEEDED(hr));
    hr = load_fixture(path, 0xe429f726714e96faull, &skinned_ps); REQUIRE(SUCCEEDED(hr));
    vs_code.pShaderBytecode = skinned_vs.code; vs_code.BytecodeLength = skinned_vs.size;
    ps_code.pShaderBytecode = skinned_ps.code; ps_code.BytecodeLength = skinned_ps.size;
    hr = d3d12_gl_shader_specialize_flat_texture(&vs_code, &ps_code, &skinned_layout, &metadata, &output);
    REQUIRE(hr == S_OK && metadata.enabled && metadata.has_flat && metadata.input_offset == 56);
    vkd3d_shader_free_shader_code(&output); memset(&output, 0, sizeof(output));
    hr = d3d12_gl_shader_specialize_vertex_fetch(&vs_code, &skinned_layout, &vertex_metadata, &output);
    REQUIRE(hr == S_OK && vertex_metadata.enabled && vertex_metadata.binding_count == 2);
    for (i = 0; i < 2; ++i)
    {
        const struct d3d12_gl_vertex_shader_binding *b = &vertex_metadata.bindings[i];
        REQUIRE(b->resource.index_kind == D3D12_GL_INDEX_CBV && b->resource.cb_register == 3
                && !b->resource.cb_space && b->resource.cb_vec == i && b->resource.cb_component == 1
                && b->resource.srv_dimension == D3D_SRV_DIMENSION_TEXTURE2DARRAY && b->guard_count == 2);
        REQUIRE(b->guards[0].cb_register == 0 && !b->guards[0].cb_space && !b->guards[0].cb_vec
                && !b->guards[0].cb_component && b->guards[0].mask == 1);
        REQUIRE(b->guards[1].cb_register == 3 && !b->guards[1].cb_space && !b->guards[1].cb_vec
                && !b->guards[1].cb_component && b->guards[1].mask == ~0u);
    }
    descriptors.type = VKD3D_SHADER_STRUCTURE_TYPE_SCAN_DESCRIPTOR_INFO; scan.source = output;
    REQUIRE(vkd3d_shader_scan(&scan, NULL) >= 0 && descriptors.descriptor_count == 6);
    vkd3d_shader_free_scan_descriptor_info(&descriptors); memset(&descriptors, 0, sizeof(descriptors));
    vkd3d_shader_free_shader_code(&output); memset(&output, 0, sizeof(output));
    puts("PASS: actual skinned VS lowers two uniform array LDs with IR-derived root-bit and count guards; PS ID forwarding remains proven");
    for (i = 0; i < 3; ++i)
    {
        UINT j;
        hr = mutate_vertex_fetch(&skinned_vs, i, &mutated); REQUIRE(SUCCEEDED(hr));
        bad_code.pShaderBytecode = mutated.code; bad_code.BytecodeLength = mutated.size;
        hr = d3d12_gl_shader_specialize_vertex_fetch(&bad_code, &skinned_layout, &vertex_metadata, &output);
        if (i == 2) REQUIRE(hr == E_NOTIMPL && !vertex_metadata.enabled && !output.code);
        else
        {
            REQUIRE(hr == S_OK && vertex_metadata.enabled && vertex_metadata.binding_count == 2);
            for (j = 0; j < 2; ++j)
            {
                REQUIRE(vertex_metadata.bindings[j].guards[0].cb_register == 0);
                if (!i) REQUIRE(vertex_metadata.bindings[j].guards[0].mask == 4);
                else REQUIRE(vertex_metadata.bindings[j].guard_count == 1);
            }
            vkd3d_shader_free_shader_code(&output); memset(&output, 0, sizeof(output));
        }
        vkd3d_shader_free_shader_code(&mutated); memset(&mutated, 0, sizeof(mutated));
    }
    puts("PASS: changed masks/comparisons change guard facts, while varying vertex descriptor indices reject");
    {
        const DWORD scalar_output_write[] = {0x05000036, 0x00102001, 5, 0x00004001, 7};
        hr = insert_before_opcode_stage(&skinned_vs, 1, 0x3e, scalar_output_write, ARRAY_SIZE(scalar_output_write), &mutated);
        REQUIRE(SUCCEEDED(hr));
        bad_code.pShaderBytecode = mutated.code; bad_code.BytecodeLength = mutated.size;
        hr = d3d12_gl_shader_specialize_flat_texture(&bad_code, &ps_code, &skinned_layout, &metadata, &output);
        REQUIRE(hr == E_NOTIMPL && !metadata.enabled && !output.code);
        vkd3d_shader_free_shader_code(&mutated); memset(&mutated, 0, sizeof(mutated));
    }
    {
        const DWORD scalar_index_write[] = {0x05000036, 0x00100001, 0, 0x00004001, 7};
        hr = insert_before_opcode(&ps, 0x45, scalar_index_write, ARRAY_SIZE(scalar_index_write), &mutated); REQUIRE(SUCCEEDED(hr));
        bad_code.pShaderBytecode = mutated.code; bad_code.BytecodeLength = mutated.size;
        vs_code.pShaderBytecode = vs.code; vs_code.BytecodeLength = vs.size;
        hr = d3d12_gl_shader_specialize_flat_texture(&vs_code, &bad_code, &layout, &metadata, &output);
        REQUIRE(hr == S_OK && metadata.enabled && !metadata.has_flat && metadata.binding_count == 1
                && metadata.bindings[0].index_kind == D3D12_GL_INDEX_LITERAL && metadata.bindings[0].literal == 7);
        vkd3d_shader_free_shader_code(&output); memset(&output, 0, sizeof(output));
        vkd3d_shader_free_shader_code(&mutated); memset(&mutated, 0, sizeof(mutated));
    }
    puts("PASS: scalar destinations cannot hide ID-output overwrites or retain stale temporary index provenance");
    hr = load_fixture(path, 0xd164d586676b996aull, &instanced_vs); REQUIRE(SUCCEEDED(hr));
    vs_code.pShaderBytecode = instanced_vs.code; vs_code.BytecodeLength = instanced_vs.size;
    ps_code.pShaderBytecode = skinned_ps.code; ps_code.BytecodeLength = skinned_ps.size;
    skinned_elements[7].SemanticName = "SV_InstanceID";
    hr = d3d12_gl_shader_specialize_flat_texture(&vs_code, &ps_code, &skinned_layout, &metadata, &output);
    REQUIRE(hr == S_OK && metadata.has_flat && metadata.input_slot == 0 && metadata.input_offset == 56
            && metadata.input_width == 2 && metadata.bindings[0].index_kind == D3D12_GL_INDEX_FLAT);
    vkd3d_shader_free_shader_code(&output); memset(&output, 0, sizeof(output));
    skinned_elements[7].SemanticName = "SV_VertexID";
    puts("PASS: actual instanced VS retains independent per-vertex selector proof; runtime must preserve instanced draw order");
    hr = load_fixture(path, 0x5ec8d75e1cdf9275ull, &cube_vs); REQUIRE(SUCCEEDED(hr));
    hr = load_fixture(path, 0xf98a78e42eace5a9ull, &cube_ps); REQUIRE(SUCCEEDED(hr));
    vs_code.pShaderBytecode = cube_vs.code; vs_code.BytecodeLength = cube_vs.size;
    ps_code.pShaderBytecode = cube_ps.code; ps_code.BytecodeLength = cube_ps.size;
    hr = d3d12_gl_shader_specialize_flat_texture(&vs_code, &ps_code, &cube_layout, &metadata, &output);
    REQUIRE(hr == S_OK && metadata.enabled && metadata.has_flat && metadata.binding_count == 1
            && metadata.bindings[0].index_kind == D3D12_GL_INDEX_FLAT
            && metadata.bindings[0].srv_dimension == D3D_SRV_DIMENSION_TEXTURECUBE
            && !metadata.bindings[0].zero_is_null);
    REQUIRE(same_sample_coordinate(&cube_ps, &output));
    descriptors.type = VKD3D_SHADER_STRUCTURE_TYPE_SCAN_DESCRIPTOR_INFO; scan.source = output;
    REQUIRE(vkd3d_shader_scan(&scan, NULL) >= 0 && descriptors.descriptor_count == 2);
    for (i = 0; i < descriptors.descriptor_count; ++i)
        if (descriptors.descriptors[i].type == VKD3D_SHADER_DESCRIPTOR_TYPE_SRV)
            REQUIRE(descriptors.descriptors[i].resource_type == VKD3D_SHADER_RESOURCE_TEXTURE_CUBE
                    && descriptors.descriptors[i].count == 1 && !descriptors.descriptors[i].register_index);
    vkd3d_shader_free_scan_descriptor_info(&descriptors); memset(&descriptors, 0, sizeof(descriptors));
    vkd3d_shader_free_shader_code(&output); memset(&output, 0, sizeof(output));
    puts("PASS: actual cube pair retains direction bytes and cube type, sampling descriptor zero normally");
    for (i = 0; i < 3; ++i)
    {
        UINT kind = i == 0 ? 3 : i == 1 ? 5 : 10;
        hr = mutate_pixel_resource_dimension(&cube_ps, kind, &mutated); REQUIRE(SUCCEEDED(hr));
        bad_code.pShaderBytecode = mutated.code; bad_code.BytecodeLength = mutated.size;
        hr = d3d12_gl_shader_specialize_flat_texture(&vs_code, &bad_code, &cube_layout, &metadata, &output);
        if (!i)
        {
            REQUIRE(hr == S_OK && metadata.bindings[0].srv_dimension == D3D_SRV_DIMENSION_TEXTURE2D);
            vkd3d_shader_free_shader_code(&output); memset(&output, 0, sizeof(output));
        }
        else REQUIRE(hr == E_NOTIMPL && !metadata.enabled && !output.code);
        vkd3d_shader_free_shader_code(&mutated); memset(&mutated, 0, sizeof(mutated));
    }
    puts("PASS: resource dimension follows the IR; unsupported 3D and CubeArray mutations reject");
    vs_code.pShaderBytecode = vs.code; vs_code.BytecodeLength = vs.size;
    for (i = 0; i < 6; ++i)
    {
        hr = make_lod_sample(&ps, i, &mutated); REQUIRE(SUCCEEDED(hr));
        bad_code.pShaderBytecode = mutated.code; bad_code.BytecodeLength = mutated.size;
        hr = d3d12_gl_shader_specialize_flat_texture(&vs_code, &bad_code, &layout, &metadata, &output);
        if (i == 0 || i == 1 || i == 5)
        {
            struct vkd3d_shader_code bad_sample = {0};
            REQUIRE(hr == S_OK && metadata.has_flat && metadata.binding_count == 1);
            REQUIRE(same_sample_operations(&mutated, &output));
            descriptors.type = VKD3D_SHADER_STRUCTURE_TYPE_SCAN_DESCRIPTOR_INFO; scan.source = output;
            REQUIRE(vkd3d_shader_scan(&scan, NULL) >= 0);
            vkd3d_shader_free_scan_descriptor_info(&descriptors); memset(&descriptors, 0, sizeof(descriptors));
            vkd3d_shader_free_shader_code(&output); memset(&output, 0, sizeof(output));
            if (i == 1 && argc > 3)
            {
                FILE *fixture = fopen(argv[3], "wb");
                SIZE_T written;
                REQUIRE(fixture != NULL);
                written = fwrite(mutated.code, 1, mutated.size, fixture);
                REQUIRE(!fclose(fixture) && written == mutated.size);
                puts("Wrote explicit LOD=2, offset=(1,-1) shader fixture for the pixel probe");
            }
            hr = mutate_origin(&mutated, FALSE, &bad_sample); REQUIRE(SUCCEEDED(hr));
            bad_code.pShaderBytecode = bad_sample.code; bad_code.BytecodeLength = bad_sample.size;
            hr = d3d12_gl_shader_specialize_flat_texture(&vs_code, &bad_code, &layout, &metadata, &output);
            vkd3d_shader_free_shader_code(&bad_sample);
            REQUIRE(FAILED(hr) && !output.code && !metadata.enabled);
        }
        else REQUIRE(FAILED(hr) && !output.code && !metadata.enabled);
        vkd3d_shader_free_shader_code(&mutated); memset(&mutated, 0, sizeof(mutated));
    }
    hr = make_lod_sample(&cube_ps, 1, &mutated); REQUIRE(SUCCEEDED(hr));
    vs_code.pShaderBytecode = cube_vs.code; vs_code.BytecodeLength = cube_vs.size;
    bad_code.pShaderBytecode = mutated.code; bad_code.BytecodeLength = mutated.size;
    hr = d3d12_gl_shader_specialize_flat_texture(&vs_code, &bad_code, &cube_layout, &metadata, &output);
    REQUIRE(FAILED(hr) && !output.code && !metadata.enabled);
    vkd3d_shader_free_shader_code(&mutated); memset(&mutated, 0, sizeof(mutated));
    puts("PASS: SAMPLE_L preserves LOD and signed texel offsets; SAMPLE offsets work; invalid extensions, cube/W offsets and mismatched indices reject");
    if (argc > 2)
    {
        static const struct
        {
            UINT64 vs, ps;
            UINT bindings, samplerless;
        }
        load_cases[] =
        {
            {0x7b4110218adaf290ull, 0x95dd8c09df836031ull, 2, 1},
            {0x7b4110218adaf290ull, 0x948dfece9aea7b73ull, 2, 1},
            {0x7b4110218adaf290ull, 0x3a52206c6454933dull, 3, 2},
            {0xee2564bc7d9055a0ull, 0xfebbd5533b6a8ab6ull, 1, 1},
            {0x6ddc7faf8a0fac16ull, 0xaab36d7f82036041ull, 1, 1},
        };
        struct vkd3d_shader_code fxaa_vs = {0}, fxaa_ps = {0};
        hr = load_fixture(argv[2], 0x6ddc7faf8a0fac16ull, &fxaa_vs); REQUIRE(SUCCEEDED(hr));
        hr = load_fixture(argv[2], 0xad1890fc0ddd6898ull, &fxaa_ps); REQUIRE(SUCCEEDED(hr));
        vs_code.pShaderBytecode = fxaa_vs.code; vs_code.BytecodeLength = fxaa_vs.size;
        ps_code.pShaderBytecode = fxaa_ps.code; ps_code.BytecodeLength = fxaa_ps.size;
        hr = d3d12_gl_shader_specialize_flat_texture(&vs_code, &ps_code, &layout, &metadata, &output);
        REQUIRE(hr == S_OK && metadata.enabled && metadata.has_flat && metadata.binding_count == 1
                && metadata.input_offset == 56 && !metadata.bindings[0].zero_is_null);
        REQUIRE(same_sample_operations(&fxaa_ps, &output));
        descriptors.type = VKD3D_SHADER_STRUCTURE_TYPE_SCAN_DESCRIPTOR_INFO; scan.source = output;
        REQUIRE(vkd3d_shader_scan(&scan, NULL) >= 0);
        vkd3d_shader_free_scan_descriptor_info(&descriptors); memset(&descriptors, 0, sizeof(descriptors));
        vkd3d_shader_free_shader_code(&output); memset(&output, 0, sizeof(output));
        free((void *)fxaa_vs.code); free((void *)fxaa_ps.code);
        puts("PASS: captured FXAA shader preserves all SAMPLE_L coordinates, offsets and LOD operands, including loop samples");
        for (i = 0; i < ARRAY_SIZE(load_cases); ++i)
        {
            struct vkd3d_shader_code load_vs = {0}, load_ps = {0};
            UINT j, samplerless = 0, samplers = 0;
            hr = load_fixture(argv[2], load_cases[i].vs, &load_vs); REQUIRE(SUCCEEDED(hr));
            hr = load_fixture(argv[2], load_cases[i].ps, &load_ps); REQUIRE(SUCCEEDED(hr));
            vs_code.pShaderBytecode = load_vs.code; vs_code.BytecodeLength = load_vs.size;
            ps_code.pShaderBytecode = load_ps.code; ps_code.BytecodeLength = load_ps.size;
            hr = d3d12_gl_shader_specialize_flat_texture(&vs_code, &ps_code, &layout, &metadata, &output);
            REQUIRE(hr == S_OK && metadata.enabled && metadata.has_flat && metadata.binding_count == load_cases[i].bindings);
            REQUIRE(same_sample_operations(&load_ps, &output));
            for (j = 0; j < metadata.binding_count; ++j) samplerless += !!metadata.bindings[j].samplerless;
            REQUIRE(samplerless == load_cases[i].samplerless);
            descriptors.type = VKD3D_SHADER_STRUCTURE_TYPE_SCAN_DESCRIPTOR_INFO; scan.source = output;
            REQUIRE(vkd3d_shader_scan(&scan, NULL) >= 0);
            for (j = 0; j < descriptors.descriptor_count; ++j)
                samplers += descriptors.descriptors[j].type == VKD3D_SHADER_DESCRIPTOR_TYPE_SAMPLER;
            REQUIRE(samplers == metadata.binding_count - samplerless);
            vkd3d_shader_free_scan_descriptor_info(&descriptors); memset(&descriptors, 0, sizeof(descriptors));
            vkd3d_shader_free_shader_code(&output); memset(&output, 0, sizeof(output));
            free((void *)load_vs.code); free((void *)load_ps.code);
        }
        puts("PASS: five captured pixel LD shaders preserve coordinates and lower samplerless bindings separately from SAMPLE_L pairs");
    }
    REQUIRE(check_shader_pair_matrix(path));
    result = 0;
done:
    vkd3d_shader_free_scan_descriptor_info(&descriptors);
    vkd3d_shader_free_shader_code(&output);
    vkd3d_shader_free_shader_code(&mutated);
    free((void *)vs.code);
    free((void *)ps.code);
    free((void *)array_vs.code);
    free((void *)array_ps.code);
    free((void *)sdf_vs.code);
    free((void *)sdf_ps.code);
    free((void *)multi_vs.code);
    free((void *)multi_ps.code);
    free((void *)skinned_vs.code);
    free((void *)skinned_ps.code);
    free((void *)cube_vs.code);
    free((void *)instanced_vs.code);
    free((void *)cube_ps.code);
    return result;
}
