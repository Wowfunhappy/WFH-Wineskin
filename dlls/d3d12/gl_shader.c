/* Proven flat-index specialization for a narrow SM5.1 descriptor-array subset.
 * Copyright 2026
 * Licensed under the GNU LGPL version 2.1 or (at your option) any later version.
 */
#include <stdlib.h>
#include <string.h>
#include "gl_private.h"
#include "vkd3d_shader.h"
#include "wine/wined3d.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(d3d12);

#define TPF_RESOURCE 7
#define TPF_SAMPLER 6
#define TPF_INPUT 1
#define TPF_OUTPUT 2
#define TPF_TEMP 0
#define TPF_MODIFIER 0x80000000u
#define TPF_INDEX_BITS 0x7fc00000u

struct operand;
struct operand_index
{
    UINT representation;
    UINT64 offset;
    struct operand *relative;
};
struct operand
{
    const DWORD *start, *end;
    DWORD token;
    UINT type, index_count, modifier, precision;
    BOOL nonuniform;
    struct operand_index indices[3];
};
struct operand_pool
{
    struct operand nodes[32];
    UINT count;
};
struct instruction
{
    const DWORD *start, *body, *end;
    DWORD token;
    UINT opcode;
};
struct shader_program
{
    struct vkd3d_shader_dxbc_desc dxbc;
    struct vkd3d_shader_scan_signature_info signatures;
    const DWORD *words;
    UINT count, section;
};
struct selector
{
    UINT input, component;
};

/* All five index representations are consumed, including nested relative
 * operands. Semantic restrictions are checked separately from token walking. */
static struct operand *read_operand(struct operand_pool *pool, const DWORD **cursor,
        const DWORD *end, UINT depth)
{
    struct operand *operand;
    DWORD token, extended;
    UINT i, extension_count = 0, components;

    if (*cursor >= end || depth > 8 || pool->count == ARRAY_SIZE(pool->nodes)) return NULL;
    operand = &pool->nodes[pool->count++];
    memset(operand, 0, sizeof(*operand));
    operand->start = *cursor;
    operand->token = token = *(*cursor)++;
    operand->type = (token >> 12) & 0xff;
    operand->index_count = (token >> 20) & 3;
    while (token & TPF_MODIFIER)
    {
        if (*cursor >= end || ++extension_count > 1) return NULL;
        extended = token = *(*cursor)++;
        if ((extended & 0x3f) != 1 || (extended & ~(TPF_MODIFIER | 0x3ffffu))) return NULL;
        operand->modifier = (extended >> 6) & 0xff;
        operand->precision = (extended >> 14) & 7;
        operand->nonuniform = !!(extended & 0x20000);
    }
    for (i = 0; i < operand->index_count; ++i)
    {
        struct operand_index *index = &operand->indices[i];
        index->representation = (operand->token >> (22 + i * 3)) & 7;
        if (index->representation > 4) return NULL;
        if (index->representation == 0 || index->representation == 3)
        {
            if (*cursor >= end) return NULL;
            index->offset = *(*cursor)++;
        }
        else if (index->representation == 1 || index->representation == 4)
        {
            if (end - *cursor < 2) return NULL;
            index->offset = (*cursor)[0] | ((UINT64)(*cursor)[1] << 32);
            *cursor += 2;
        }
        if (index->representation >= 2
                && !(index->relative = read_operand(pool, cursor, end, depth + 1))) return NULL;
    }
    if (operand->type == 4 || operand->type == 5)
    {
        components = operand->token & 3;
        if (components != 1 && components != 2) return NULL;
        components = (components == 1 ? 1 : 4) * (operand->type == 5 ? 2 : 1);
        if (end - *cursor < components) return NULL;
        *cursor += components;
    }
    operand->end = *cursor;
    return operand;
}

static BOOL read_instruction(const DWORD **cursor, const DWORD *end, struct instruction *ins)
{
    UINT length, extensions = 0;
    DWORD token;

    if (*cursor >= end) return FALSE;
    ins->start = *cursor;
    ins->token = token = *(*cursor)++;
    ins->opcode = token & 0x7ff;
    length = (token >> 24) & 0x7f;
    if (!length)
    {
        if (*cursor >= end || ins->opcode != 0x35) return FALSE;
        length = **cursor;
    }
    if (!length || end - ins->start < length) return FALSE;
    ins->end = ins->start + length;
    while (token & TPF_MODIFIER)
    {
        if (*cursor >= ins->end || ++extensions > 4) return FALSE;
        token = *(*cursor)++;
    }
    ins->body = *cursor;
    *cursor = ins->end;
    return TRUE;
}

static BOOL pixel_instruction_extensions_supported(const struct instruction *ins)
{
    if (!(ins->token & TPF_MODIFIER)) return TRUE;
    /* SAMPLE_CONTROLS holds three signed four-bit texel offsets. Preserve
     * this token verbatim; other extensions have separate semantics.
     * See Microsoft's D3D12TokenizedProgramFormat.hpp, extended opcodes. */
    return (ins->opcode == 0x45 || ins->opcode == 0x48)
            && ins->body == ins->start + 2 && (ins->start[1] & 0x3f) == 1
            && !(ins->start[1] & ~0x001ffe01u);
}

static BOOL plain_register(const struct operand *operand, UINT type, UINT *index)
{
    if (!operand || operand->type != type || operand->index_count != 1
            || operand->indices[0].representation || operand->modifier || operand->precision || operand->nonuniform)
        return FALSE;
    *index = operand->indices[0].offset;
    return TRUE;
}

static BOOL destination_mask(const struct operand *operand, UINT *mask)
{
    if ((operand->token & 3) == 1) { *mask = 1; return TRUE; }
    if ((operand->token & 3) != 2 || ((operand->token >> 2) & 3)) return FALSE;
    *mask = (operand->token >> 4) & 15;
    return TRUE;
}

static BOOL source_component(DWORD token, UINT destination_component, UINT *component)
{
    if (destination_component >= 4) return FALSE;
    if ((token & 3) == 1) { *component = 0; return TRUE; }
    if ((token & 3) != 2) return FALSE;
    if (((token >> 2) & 3) == 2) *component = (token >> 4) & 3;
    else if (((token >> 2) & 3) == 1) *component = (token >> (4 + destination_component * 2)) & 3;
    else return FALSE;
    return TRUE;
}

static void cleanup_program(struct shader_program *program)
{
    vkd3d_shader_free_scan_signature_info(&program->signatures);
    vkd3d_shader_free_dxbc(&program->dxbc);
}

static HRESULT load_program(const D3D12_SHADER_BYTECODE *bytecode, UINT stage, struct shader_program *program)
{
    static const struct vkd3d_shader_compile_option option =
        {VKD3D_SHADER_COMPILE_OPTION_API_VERSION, VKD3D_SHADER_API_VERSION_1_19};
    struct vkd3d_shader_code code = {bytecode->pShaderBytecode, bytecode->BytecodeLength};
    struct vkd3d_shader_compile_info scan = {VKD3D_SHADER_STRUCTURE_TYPE_COMPILE_INFO};
    char *messages = NULL;
    int ret;
    UINT i;

    memset(program, 0, sizeof(*program));
    program->signatures.type = VKD3D_SHADER_STRUCTURE_TYPE_SCAN_SIGNATURE_INFO;
    if (!code.code || !code.size || vkd3d_shader_parse_dxbc(&code, 0, &program->dxbc, NULL) < 0) return E_INVALIDARG;
    for (i = 0; i < program->dxbc.section_count; ++i)
    {
        const struct vkd3d_shader_dxbc_section_desc *section = &program->dxbc.sections[i];
        if (section->tag != 0x58454853 && section->tag != 0x52444853) continue;
        if (program->words || section->data.size < 8 || section->data.size % sizeof(DWORD)
                || section->data.size / sizeof(DWORD) > 65536) return E_INVALIDARG;
        program->words = section->data.code;
        program->count = section->data.size / sizeof(DWORD);
        program->section = i;
        if (program->words[1] != program->count) return E_INVALIDARG;
        if ((program->words[0] >> 16) != stage) return E_INVALIDARG;
        if ((program->words[0] & 0xffff) != 0x51) return S_FALSE;
    }
    if (!program->words) return E_INVALIDARG;
    scan.next = &program->signatures;
    scan.source = code;
    scan.source_type = VKD3D_SHADER_SOURCE_DXBC_TPF;
    scan.target_type = VKD3D_SHADER_TARGET_SPIRV_BINARY;
    scan.options = &option;
    scan.option_count = 1;
    scan.log_level = VKD3D_SHADER_LOG_WARNING;
    ret = vkd3d_shader_scan(&scan, &messages);
    if (ret < 0) WARN("Source shader signature scan failed, error %d: %s.\n", ret, debugstr_a(messages));
    vkd3d_shader_free_messages(messages);
    if (ret < 0) return E_INVALIDARG;
    return S_OK;
}

static const struct vkd3d_shader_signature_element *find_register_component(
        const struct vkd3d_shader_signature *signature, UINT reg, UINT component)
{
    const struct vkd3d_shader_signature_element *found = NULL;
    UINT i;
    for (i = 0; i < signature->element_count; ++i)
    {
        const struct vkd3d_shader_signature_element *e = &signature->elements[i];
        if (e->register_index != reg || !(e->mask & (1u << component))) continue;
        if (found) return NULL;
        found = e;
    }
    return found;
}

static UINT component_ordinal(UINT mask, UINT component)
{
    UINT i, ordinal = 0;
    for (i = 0; i < component; ++i) if (mask & (1u << i)) ++ordinal;
    return ordinal;
}

static BOOL uint_signature(const struct vkd3d_shader_signature_element *element)
{
    return element && element->component_type == VKD3D_SHADER_COMPONENT_UINT
            && element->sysval_semantic == VKD3D_SHADER_SV_NONE && !element->stream_index
            && !element->min_precision;
}

/* This fact means only "value != 0 implies this flat input != 0". It is
 * sufficient for skipping descriptor zero, without assuming that an unrelated
 * material-enable predicate is true or that a predicate temporary stays live. */
static BOOL immediate_zero(const struct operand *operand, UINT component)
{
    UINT dimension;
    if (component >= 4 || !operand || operand->type != 4 || operand->index_count || operand->modifier
            || operand->precision || operand->nonuniform) return FALSE;
    dimension = operand->token & 3;
    if (dimension == 1) return operand->end[-1] == 0;
    return dimension == 2 && (operand->end - 4)[component] == 0;
}

enum expression_kind {EXPRESSION_UNKNOWN, EXPRESSION_FLAT, EXPRESSION_CBV, EXPRESSION_LITERAL};
struct index_expression
{
    UINT kind, reg, space, vec, component, literal, addend;
};
struct value_state
{
    struct index_expression values[32][4], nonzero[32][4];
};
struct shader_cb
{
    BOOL defined;
    UINT id, size, space;
};
struct shader_range
{
    UINT id, space;
    D3D_SRV_DIMENSION dimension;
};
struct pixel_analysis
{
    BOOL has_flat;
    UINT flat_count;
    struct selector flats[D3D12_GL_MAX_FLAT_SELECTORS];
    UINT binding_count;
    struct d3d12_gl_shader_binding bindings[16];
    struct index_expression expressions[16];
};
enum control_kind {CONTROL_IF, CONTROL_LOOP, CONTROL_SWITCH};
struct control_frame
{
    enum control_kind kind;
    BOOL has_else, nonzero_branch;
    struct index_expression condition;
    struct value_state entry, true_exit;
    UINT writes[32];
};

static BOOL expression_equal(const struct index_expression *a, const struct index_expression *b)
{
    return a->kind == b->kind && (!a->kind || !memcmp(a, b, sizeof(*a)));
}

static struct index_expression value_source(const struct operand *operand, UINT lane, const UINT flat[32],
        const struct shader_cb cbs[14], const struct value_state *state)
{
    struct index_expression result = {0};
    UINT reg, component, dimension;
    if (lane >= 4 || !operand || operand->modifier || operand->precision || operand->nonuniform) return result;
    if (operand->type == 4 && !operand->index_count)
    {
        dimension = operand->token & 3;
        if (dimension != 1 && dimension != 2) return result;
        result.kind = EXPRESSION_LITERAL;
        result.literal = dimension == 1 ? operand->end[-1] : (operand->end - 4)[lane];
        return result;
    }
    if (!source_component(operand->token, lane, &component)) return result;
    if (plain_register(operand, TPF_INPUT, &reg) && reg < 32 && (flat[reg] & (1u << component)))
    {
        result.kind = EXPRESSION_FLAT;
        result.reg = reg;
        result.component = component;
    }
    else if (plain_register(operand, TPF_TEMP, &reg) && reg < 32)
        result = state->values[reg][component];
    else if (operand->type == 8 && operand->index_count == 3
            && !operand->indices[0].representation && !operand->indices[1].representation
            && !operand->indices[2].representation && (reg = operand->indices[1].offset) < 14
            && cbs[reg].defined && cbs[reg].id == operand->indices[0].offset
            && operand->indices[2].offset < cbs[reg].size)
    {
        result.kind = EXPRESSION_CBV;
        result.reg = reg;
        result.space = cbs[reg].space;
        result.vec = operand->indices[2].offset;
        result.component = component;
    }
    return result;
}

static struct index_expression nonzero_value(const struct operand *operand, UINT lane, const UINT flat[32],
        const struct shader_cb cbs[14], const struct value_state *state)
{
    struct index_expression result = value_source(operand, lane, flat, cbs, state);
    UINT reg, component;
    if (!result.kind && plain_register(operand, TPF_TEMP, &reg) && reg < 32
            && source_component(operand->token, lane, &component)) result = state->nonzero[reg][component];
    return result;
}

static void track_values(const struct instruction *ins, struct operand *const *operands,
        UINT dst_count, UINT src_count, const UINT flat[32], const struct shader_cb cbs[14], struct value_state *state)
{
    struct index_expression values[4] = {{0}}, facts[4] = {{0}}, a, b;
    UINT destination, reg, component, mask;
    if (dst_count == 1 && plain_register(operands[0], TPF_TEMP, &reg) && reg < 32
            && destination_mask(operands[0], &mask)
            && !(ins->token & 0x00fff800))
    {
        for (component = 0; component < 4; ++component)
        {
            if (!(mask & (1u << component))) continue;
            if (ins->opcode == 0x36 && src_count == 1)
            {
                values[component] = value_source(operands[1], component, flat, cbs, state);
                facts[component] = nonzero_value(operands[1], component, flat, cbs, state);
            }
            else if (ins->opcode == 0x27 && src_count == 2)
            {
                if (immediate_zero(operands[2], component))
                    facts[component] = nonzero_value(operands[1], component, flat, cbs, state);
                else if (immediate_zero(operands[1], component))
                    facts[component] = nonzero_value(operands[2], component, flat, cbs, state);
            }
            else if (ins->opcode == 0x01 && src_count == 2)
            {
                a = nonzero_value(operands[1], component, flat, cbs, state);
                b = nonzero_value(operands[2], component, flat, cbs, state);
                facts[component] = a.kind ? a : b;
            }
        }
    }
    for (destination = 0; destination < dst_count; ++destination)
    {
        if (operands[destination]->type != TPF_TEMP) continue;
        if (!plain_register(operands[destination], TPF_TEMP, &reg) || reg >= 32
                || !destination_mask(operands[destination], &mask))
        { memset(state, 0, sizeof(*state)); return; }
        for (component = 0; component < 4; ++component)
            if (mask & (1u << component))
            {
                state->values[reg][component] = values[component];
                state->nonzero[reg][component] = facts[component];
            }
    }
}

static void join_values(struct value_state *out, const struct value_state *a, const struct value_state *b)
{
    const struct index_expression unknown = {0};
    UINT reg, component;
    for (reg = 0; reg < 32; ++reg)
        for (component = 0; component < 4; ++component)
        {
            out->values[reg][component] = expression_equal(&a->values[reg][component], &b->values[reg][component])
                    ? a->values[reg][component] : unknown;
            out->nonzero[reg][component] = expression_equal(&a->nonzero[reg][component], &b->nonzero[reg][component])
                    ? a->nonzero[reg][component] : unknown;
        }
}

static void kill_written(struct value_state *state, const UINT writes[32])
{
    UINT reg, component;
    for (reg = 0; reg < 32; ++reg)
        for (component = 0; component < 4; ++component)
            if (writes[reg] & (1u << component))
            {
                memset(&state->values[reg][component], 0, sizeof(state->values[reg][component]));
                memset(&state->nonzero[reg][component], 0, sizeof(state->nonzero[reg][component]));
            }
}

static BOOL known_control(UINT opcode)
{
    switch (opcode)
    {
        case 0x02: case 0x03: case 0x06: case 0x07: case 0x08: case 0x0a: case 0x0d:
        case 0x12: case 0x15: case 0x16: case 0x17: case 0x1f: case 0x30: case 0x3e: case 0x4c:
            return TRUE;
        default: return FALSE;
    }
}

static HRESULT block_writes(const DWORD *cursor, const DWORD *end, UINT opening, UINT writes[32])
{
    const DWORD *p;
    struct instruction ins;
    struct operand_pool pool;
    struct operand *operand;
    UINT depth = 1, closing = opening == 0x30 ? 0x16 : 0x17, dst, src, i, reg, mask;
    memset(writes, 0, 32 * sizeof(*writes));
    while (cursor < end)
    {
        if (!read_instruction(&cursor, end, &ins)) return E_INVALIDARG;
        if (ins.opcode == opening) ++depth;
        if (ins.opcode == closing && !--depth) return S_OK;
        if (known_control(ins.opcode)) continue;
        if (!wined3d_sm4_get_instruction_operand_count(ins.opcode, &dst, &src) || !dst) return E_NOTIMPL;
        p = ins.body;
        pool.count = 0;
        for (i = 0; i < dst + src; ++i)
        {
            if (!(operand = read_operand(&pool, &p, ins.end, 0))) return E_INVALIDARG;
            if (i >= dst || operand->type != TPF_TEMP) continue;
            if (!plain_register(operand, TPF_TEMP, &reg) || reg >= 32 || !destination_mask(operand, &mask))
                memset(writes, 0xff, 32 * sizeof(*writes));
            else writes[reg] |= mask;
        }
        if (p != ins.end) return E_INVALIDARG;
    }
    return E_INVALIDARG;
}

static const struct shader_range *find_range(const struct shader_range *ranges, UINT count, UINT id)
{
    UINT i;
    for (i = 0; i < count; ++i) if (ranges[i].id == id) return &ranges[i];
    return NULL;
}

static BOOL descriptor_expression(const struct operand *operand, UINT type,
        const struct shader_range *ranges, UINT range_count, const UINT flat[32], const struct shader_cb cbs[14],
        const struct value_state *state, const struct shader_range **range, struct index_expression *expression)
{
    const struct operand_index *index;
    memset(expression, 0, sizeof(*expression));
    if (operand->type != type || operand->index_count != 2 || operand->modifier || operand->precision
            || operand->indices[0].representation
            || !(*range = find_range(ranges, range_count, operand->indices[0].offset))) return FALSE;
    index = &operand->indices[1];
    if (!index->representation)
    {
        expression->kind = EXPRESSION_LITERAL;
        expression->literal = index->offset;
    }
    else if (index->representation == 2 || index->representation == 3)
    {
        if (!index->relative || ((index->relative->token & 3) != 1
                && ((index->relative->token >> 2) & 3) != 2)) return FALSE;
        *expression = value_source(index->relative, 0, flat, cbs, state);
        if (!expression->kind) return FALSE;
        if (expression->kind == EXPRESSION_LITERAL) expression->literal += (UINT)index->offset;
        else expression->addend += (UINT)index->offset;
    }
    else return FALSE;
    return expression->kind != EXPRESSION_LITERAL || expression->literal < 256;
}

static HRESULT add_binding(struct pixel_analysis *analysis, const struct index_expression *expression,
        const struct shader_range *resource, const struct shader_range *sampler,
        const struct control_frame *frames, UINT depth, UINT *slot)
{
    struct d3d12_gl_shader_binding binding = {0};
    BOOL guarded = FALSE;
    UINT i;
    if (expression->kind == EXPRESSION_FLAT)
    {
        for (i = 0; i < analysis->flat_count; ++i)
            if (analysis->flats[i].input == expression->reg && analysis->flats[i].component == expression->component) break;
        if (i == analysis->flat_count)
        {
            if (i == ARRAY_SIZE(analysis->flats)) return E_NOTIMPL;
            analysis->flats[i].input = expression->reg;
            analysis->flats[i].component = expression->component;
            ++analysis->flat_count;
        }
        analysis->has_flat = TRUE;
        binding.index_kind = D3D12_GL_INDEX_FLAT;
        binding.flat_selector = i;
    }
    else if (expression->kind == EXPRESSION_CBV)
    {
        binding.index_kind = D3D12_GL_INDEX_CBV;
        binding.cb_register = expression->reg;
        binding.cb_space = expression->space;
        binding.cb_vec = expression->vec;
        binding.cb_component = expression->component;
    }
    else if (expression->kind == EXPRESSION_LITERAL)
    {
        binding.index_kind = D3D12_GL_INDEX_LITERAL;
        binding.literal = expression->literal;
    }
    else return E_NOTIMPL;
    binding.addend = (INT)expression->addend;
    binding.srv_register_space = resource->space;
    binding.samplerless = !sampler;
    binding.sampler_register_space = sampler ? sampler->space : 0;
    binding.descriptor_count = 256;
    binding.srv_dimension = resource->dimension;
    for (i = 0; i < depth; ++i)
        if (frames[i].kind == CONTROL_IF && frames[i].nonzero_branch != frames[i].has_else
                && frames[i].condition.kind && expression_equal(&frames[i].condition, expression)) guarded = TRUE;
    for (i = 0; i < analysis->binding_count; ++i)
    {
        const struct d3d12_gl_shader_binding *existing = &analysis->bindings[i];
        if (expression_equal(&analysis->expressions[i], expression)
                && existing->srv_register_space == binding.srv_register_space
                && existing->sampler_register_space == binding.sampler_register_space
                && existing->samplerless == binding.samplerless
                && existing->srv_dimension == binding.srv_dimension)
        {
            analysis->bindings[i].zero_is_null &= guarded;
            *slot = i;
            return S_OK;
        }
    }
    if (analysis->binding_count == ARRAY_SIZE(analysis->bindings)) return E_NOTIMPL;
    binding.zero_is_null = guarded;
    *slot = analysis->binding_count++;
    analysis->bindings[*slot] = binding;
    analysis->expressions[*slot] = *expression;
    return S_OK;
}

static HRESULT specialize_pixel_shader(const struct shader_program *program, struct pixel_analysis *analysis,
        DWORD **output, UINT *output_count)
{
    const DWORD *cursor = program->words + 2, *end = program->words + program->count, *p;
    struct operand_pool pool;
    struct instruction ins;
    struct operand *operands[8], *op;
    struct shader_cb cbs[14] = {{0}};
    struct shader_range resources[32], samplers[32];
    struct value_state state = {0};
    struct control_frame *frames = NULL, *frame;
    struct index_expression resource_index, sampler_index;
    const struct shader_range *resource, *sampler;
    UINT flat[32] = {0}, resource_count = 0, sampler_count = 0, depth = 0;
    UINT src_count, dst_count, i, j, binding, out = 2, declaration_end = 0, instruction_start, tail;
    BOOL candidate = FALSE, started = FALSE, returned = FALSE;
    DWORD *words = NULL, *final_words = NULL;
    HRESULT hr = E_NOTIMPL;

    while (cursor < end)
    {
        if (!read_instruction(&cursor, end, &ins)) return E_INVALIDARG;
        if (ins.opcode == 0x58 || ins.opcode == 0x5a) candidate = TRUE;
    }
    if (!candidate) return S_FALSE;
    if (!(words = malloc(program->count * sizeof(*words))) || !(frames = calloc(16, sizeof(*frames))))
    { hr = E_OUTOFMEMORY; goto done; }
    memcpy(words, program->words, 2 * sizeof(*words));
    cursor = program->words + 2;
    while (cursor < end)
    {
        pool.count = 0;
        if (!read_instruction(&cursor, end, &ins)) { hr = E_INVALIDARG; goto done; }
        if (returned || !pixel_instruction_extensions_supported(&ins)) goto done;
        p = ins.body;
        if (ins.opcode == 0x58 || ins.opcode == 0x5a)
        {
            struct shader_range *range;
            UINT kind = (ins.token >> 11) & 15;
            if (started || !(op = read_operand(&pool, &p, ins.end, 0)) || op->index_count != 3
                    || op->modifier || op->precision || op->nonuniform || op->end - op->start != 4
                    || op->indices[0].representation || op->indices[1].representation
                    || op->indices[2].representation || op->indices[1].offset || op->indices[2].offset != 255) goto done;
            if (ins.opcode == 0x58)
            {
                if (resource_count == 32 || op->type != TPF_RESOURCE || (kind != 3 && kind != 8 && kind != 6)
                        || ins.end - p != 2 || p[0] != 0x5555
                        || find_range(resources, resource_count, op->indices[0].offset)) goto done;
                range = &resources[resource_count++];
                range->dimension = kind == 3 ? D3D_SRV_DIMENSION_TEXTURE2D
                        : kind == 8 ? D3D_SRV_DIMENSION_TEXTURE2DARRAY : D3D_SRV_DIMENSION_TEXTURECUBE;
                range->space = p[1];
            }
            else
            {
                if (sampler_count == 32 || op->type != TPF_SAMPLER || kind || ins.end - p != 1
                        || find_range(samplers, sampler_count, op->indices[0].offset)) goto done;
                range = &samplers[sampler_count++];
                range->dimension = D3D_SRV_DIMENSION_UNKNOWN;
                range->space = p[0];
            }
            range->id = op->indices[0].offset;
            continue;
        }
        instruction_start = out;
        memcpy(words + out, ins.start, (ins.end - ins.start) * sizeof(*words));
        out += ins.end - ins.start;
        switch (ins.opcode)
        {
            case 0x59:
                if (started || ins.end - p != 6 || !(op = read_operand(&pool, &p, ins.end, 0))
                        || op->type != 8 || op->index_count != 3 || op->modifier || op->precision || op->nonuniform
                        || op->indices[0].representation || op->indices[1].representation || op->indices[2].representation
                        || ins.end - p != 2 || (binding = op->indices[1].offset) >= 14
                        || op->indices[2].offset != binding || !p[0] || p[0] > 4096 || p[1] || cbs[binding].defined) goto done;
                for (i = 0; i < 14; ++i) if (cbs[i].defined && cbs[i].id == op->indices[0].offset) goto done;
                cbs[binding].defined = TRUE;
                cbs[binding].id = op->indices[0].offset;
                cbs[binding].size = p[0];
                cbs[binding].space = p[1];
                continue;
            case 0x62: case 0x63: case 0x64: case 0x65:
                tail = ins.opcode == 0x63 || ins.opcode == 0x64;
                if (started || ins.end - p < tail || !(op = read_operand(&pool, &p, ins.end - tail, 0))
                        || p != ins.end - tail || !plain_register(op, ins.opcode == 0x65 ? TPF_OUTPUT : TPF_INPUT, &i)
                        || i >= 32) goto done;
                if (ins.opcode != 0x65 && ((ins.token >> 11) & 15) == 1) flat[i] |= (op->token >> 4) & 15;
                continue;
            case 0x68:
                if (started || ins.end - p != 1 || p[0] > 32) goto done;
                continue;
            case 0x6a:
                if (started || p != ins.end) goto done;
                continue;
            default:
                break;
        }
        if (!started) { started = TRUE; declaration_end = instruction_start; }
        switch (ins.opcode)
        {
            case 0x1f: /* IF */
                if (depth == 16 || !(op = read_operand(&pool, &p, ins.end, 0)) || p != ins.end
                        || ((op->token & 3) != 1 && ((op->token >> 2) & 3) != 2)) goto done;
                frame = &frames[depth++];
                memset(frame, 0, sizeof(*frame));
                frame->kind = CONTROL_IF;
                frame->nonzero_branch = !!(ins.token & 0x40000);
                frame->condition = nonzero_value(op, 0, flat, cbs, &state);
                frame->entry = state;
                continue;
            case 0x12: /* ELSE */
                if (!depth || frames[depth - 1].kind != CONTROL_IF || frames[depth - 1].has_else || p != ins.end) goto done;
                frame = &frames[depth - 1];
                frame->true_exit = state;
                state = frame->entry;
                frame->has_else = TRUE;
                continue;
            case 0x15: /* ENDIF */
                if (!depth || frames[depth - 1].kind != CONTROL_IF || p != ins.end) goto done;
                frame = &frames[--depth];
                if (frame->has_else) join_values(&state, &frame->true_exit, &state);
                else join_values(&state, &state, &frame->entry);
                continue;
            case 0x30: case 0x4c: /* LOOP / SWITCH */
                if (depth == 16) goto done;
                if (ins.opcode == 0x4c && !(op = read_operand(&pool, &p, ins.end, 0))) goto done;
                if (p != ins.end) goto done;
                frame = &frames[depth++];
                memset(frame, 0, sizeof(*frame));
                frame->kind = ins.opcode == 0x30 ? CONTROL_LOOP : CONTROL_SWITCH;
                if (FAILED(hr = block_writes(cursor, end, ins.opcode, frame->writes))) goto done;
                hr = E_NOTIMPL;
                kill_written(&state, frame->writes);
                continue;
            case 0x16: case 0x17: /* ENDLOOP / ENDSWITCH */
                if (!depth || p != ins.end || frames[depth - 1].kind != (ins.opcode == 0x16 ? CONTROL_LOOP : CONTROL_SWITCH)) goto done;
                kill_written(&state, frames[--depth].writes);
                continue;
            case 0x06: case 0x0a: /* CASE / DEFAULT: no assumptions across case entry or fall-through. */
                if (!depth || frames[depth - 1].kind != CONTROL_SWITCH) goto done;
                if (ins.opcode == 0x06 && !(op = read_operand(&pool, &p, ins.end, 0))) goto done;
                if (p != ins.end) goto done;
                kill_written(&state, frames[depth - 1].writes);
                continue;
            case 0x02: case 0x03: case 0x07: case 0x08: /* BREAK / CONTINUE */
                for (i = depth; i; --i)
                    if (frames[i - 1].kind == CONTROL_LOOP || (ins.opcode <= 0x03 && frames[i - 1].kind == CONTROL_SWITCH)) break;
                if (!i) goto done;
                if ((ins.opcode == 0x03 || ins.opcode == 0x08) && !(op = read_operand(&pool, &p, ins.end, 0))) goto done;
                if (p != ins.end) goto done;
                continue;
            case 0x0d: /* Known pixel discard is preserved; it does not change index values. */
                if (!(op = read_operand(&pool, &p, ins.end, 0)) || p != ins.end) goto done;
                continue;
            case 0x3e:
                if (depth || p != ins.end || cursor != end) goto done;
                returned = TRUE;
                continue;
            default:
                break;
        }
        if (!wined3d_sm4_get_instruction_operand_count(ins.opcode, &dst_count, &src_count)
                || !dst_count || dst_count + src_count > ARRAY_SIZE(operands)) goto done;
        for (i = 0; i < dst_count + src_count; ++i)
            if (!(operands[i] = read_operand(&pool, &p, ins.end, 0))) { hr = E_INVALIDARG; goto done; }
        if (p != ins.end) { hr = E_INVALIDARG; goto done; }
        if (ins.opcode == 0x45 || ins.opcode == 0x48 || ins.opcode == 0x2d)
        {
            BOOL load = ins.opcode == 0x2d;
            struct operand *texture = operands[2], *sampling = load ? NULL : operands[3];
            sampler = NULL;
            if (dst_count != 1 || src_count != (load ? 2 : ins.opcode == 0x48 ? 4 : 3) || (ins.token & 0x00fff800)
                    || !descriptor_expression(texture, TPF_RESOURCE, resources, resource_count, flat, cbs, &state,
                    &resource, &resource_index)) goto done;
            if (load)
            {
                if (resource->dimension == D3D_SRV_DIMENSION_TEXTURECUBE) goto done;
            }
            else if (!descriptor_expression(sampling, TPF_SAMPLER, samplers, sampler_count, flat, cbs, &state,
                    &sampler, &sampler_index) || !expression_equal(&resource_index, &sampler_index)) goto done;
            /* These 2D/array resources have no W texel offset. Cube samples
             * cannot carry immediate offsets, including explicit zero ones. */
            if ((ins.token & TPF_MODIFIER) && (resource->dimension == D3D_SRV_DIMENSION_TEXTURECUBE
                    || (ins.start[1] & 0x001e0000u))) goto done;
            if (FAILED(hr = add_binding(analysis, &resource_index, resource, sampler, frames, depth, &binding))) goto done;
            hr = E_NOTIMPL;
            out = instruction_start;
            memcpy(words + out, ins.start, (texture->start - ins.start) * sizeof(*words));
            out += texture->start - ins.start;
            words[out++] = texture->token & ~(TPF_MODIFIER | TPF_INDEX_BITS);
            words[out++] = binding;
            words[out++] = binding;
            p = texture->end;
            if (sampling)
            {
                memcpy(words + out, p, (sampling->start - p) * sizeof(*words));
                out += sampling->start - p;
                words[out++] = sampling->token & ~(TPF_MODIFIER | TPF_INDEX_BITS);
                words[out++] = binding;
                words[out++] = binding;
                p = sampling->end;
            }
            memcpy(words + out, p, (ins.end - p) * sizeof(*words));
            out += ins.end - p;
            words[instruction_start] = (ins.token & ~0x7f000000u) | ((out - instruction_start) << 24);
        }
        else
            for (i = 0; i < pool.count; ++i)
                if (pool.nodes[i].type == TPF_RESOURCE || pool.nodes[i].type == TPF_SAMPLER
                        || pool.nodes[i].type == 30 || pool.nodes[i].type == 31) goto done;
        track_values(&ins, operands, dst_count, src_count, flat, cbs, &state);
    }
    if (!returned || depth || !analysis->binding_count || !declaration_end
            || out > 65536 - analysis->binding_count * 13) goto done;
    if (!(final_words = malloc((out + analysis->binding_count * 13) * sizeof(*words))))
    { hr = E_OUTOFMEMORY; goto done; }
    memcpy(final_words, words, declaration_end * sizeof(*words));
    j = declaration_end;
    for (i = 0; i < analysis->binding_count; ++i)
    {
        UINT kind;
        switch (analysis->bindings[i].srv_dimension)
        {
            case D3D_SRV_DIMENSION_TEXTURE2D: kind = 3; break;
            case D3D_SRV_DIMENSION_TEXTURE2DARRAY: kind = 8; break;
            case D3D_SRV_DIMENSION_TEXTURECUBE: kind = 6; break;
            default: goto done;
        }
        final_words[j++] = 0x07000058 | (kind << 11);
        final_words[j++] = 0x00307e46;
        final_words[j++] = i; final_words[j++] = i; final_words[j++] = i;
        final_words[j++] = 0x5555; final_words[j++] = 0;
        if (!analysis->bindings[i].samplerless)
        {
            final_words[j++] = 0x0600005a;
            final_words[j++] = 0x00306e46;
            final_words[j++] = i; final_words[j++] = i; final_words[j++] = i; final_words[j++] = 0;
        }
    }
    memcpy(final_words + j, words + declaration_end, (out - declaration_end) * sizeof(*words));
    final_words[1] = j + out - declaration_end;
    *output = final_words;
    *output_count = final_words[1];
    final_words = NULL;
    hr = S_OK;
done:
    if (FAILED(hr) && cursor > program->words + 2)
        WARN("Index specialization stopped at opcode %#x, word %Iu, hr %#lx.\n",
                ins.opcode, ins.start - program->words, hr);
    free(final_words);
    free(words);
    free(frames);
    return hr;
}

static BOOL valid_immediate_buffer(const struct instruction *ins)
{
    SIZE_T count = ins->end - ins->body;
    return ((ins->token >> 11) & 15) == 3 && count && ins->body[0] == ins->end - ins->start
            && !((count - 1) % 4) && count - 1 <= 4096;
}

/* Vertex fetches only use uniform descriptor indices. Guard expressions are
 * necessary conditions for an access; they never pre-evaluate coordinates. */
struct vertex_flow_state
{
    struct value_state raw;
    struct index_expression zero[32][4];
    UINT guard_count;
    struct index_expression guards[4]; /* CBV expression, literal stores bit mask. */
};
struct vertex_flow_frame
{
    enum control_kind kind;
    BOOL has_else;
    struct vertex_flow_state entry, true_exit;
    struct index_expression true_guard, false_guard;
    UINT writes[32];
};
struct vertex_analysis
{
    struct d3d12_gl_vertex_specialization specialization;
    struct index_expression expressions[16];
    UINT flat_count;
    struct selector flats[D3D12_GL_MAX_FLAT_SELECTORS];
};

static struct index_expression vertex_guard_source(const struct operand *operand, UINT lane, BOOL nonzero,
        const struct shader_cb cbs[14], const struct vertex_flow_state *state)
{
    const UINT no_flat[32] = {0};
    struct index_expression result = {0};
    UINT reg, component;
    if (nonzero)
    {
        result = value_source(operand, lane, no_flat, cbs, &state->raw);
        if (result.kind == EXPRESSION_CBV && !result.addend)
        {
            result.literal = ~0u;
            return result;
        }
        memset(&result, 0, sizeof(result));
    }
    if (plain_register(operand, TPF_TEMP, &reg) && reg < 32
            && source_component(operand->token, lane, &component))
        result = nonzero ? state->raw.nonzero[reg][component] : state->zero[reg][component];
    return result;
}

static BOOL add_vertex_guard(struct vertex_flow_state *state, const struct index_expression *guard)
{
    UINT i;
    if (!guard->kind) return TRUE;
    for (i = 0; i < state->guard_count; ++i)
        if (expression_equal(&state->guards[i], guard)) return TRUE;
    if (state->guard_count == ARRAY_SIZE(state->guards)) return FALSE;
    state->guards[state->guard_count++] = *guard;
    return TRUE;
}

static void vertex_track_values(const struct instruction *ins, struct operand *const *operands,
        UINT dst_count, UINT src_count, const UINT inputs[32], const struct shader_cb cbs[14],
        struct vertex_flow_state *state)
{
    const UINT no_flat[32] = {0};
    struct index_expression values[4] = {{0}}, nz[4] = {{0}}, z[4] = {{0}}, a, b;
    UINT destination, reg, lane, mask;
    if (dst_count == 1 && plain_register(operands[0], TPF_TEMP, &reg) && reg < 32
            && destination_mask(operands[0], &mask)
            && !(ins->token & 0x00fff800))
    {
        for (lane = 0; lane < 4; ++lane)
        {
            if (!(mask & (1u << lane))) continue;
            if (ins->opcode == 0x36 && src_count == 1)
            {
                values[lane] = value_source(operands[1], lane, inputs, cbs, &state->raw);
                nz[lane] = vertex_guard_source(operands[1], lane, TRUE, cbs, state);
                z[lane] = vertex_guard_source(operands[1], lane, FALSE, cbs, state);
            }
            else if ((ins->opcode == 0x27 || ins->opcode == 0x20) && src_count == 2)
            {
                const struct operand *other = immediate_zero(operands[2], lane) ? operands[1]
                        : immediate_zero(operands[1], lane) ? operands[2] : NULL;
                if (other)
                {
                    nz[lane] = vertex_guard_source(other, lane, ins->opcode == 0x27, cbs, state);
                    z[lane] = vertex_guard_source(other, lane, ins->opcode == 0x20, cbs, state);
                }
            }
            else if (ins->opcode == 0x01 && src_count == 2) /* AND(CB, mask). */
            {
                a = value_source(operands[1], lane, no_flat, cbs, &state->raw);
                b = value_source(operands[2], lane, no_flat, cbs, &state->raw);
                if (a.kind == EXPRESSION_CBV && !a.addend && b.kind == EXPRESSION_LITERAL)
                { nz[lane] = a; nz[lane].literal = b.literal; }
                else if (b.kind == EXPRESSION_CBV && !b.addend && a.kind == EXPRESSION_LITERAL)
                { nz[lane] = b; nz[lane].literal = a.literal; }
                else
                {
                    a = vertex_guard_source(operands[1], lane, TRUE, cbs, state);
                    b = vertex_guard_source(operands[2], lane, TRUE, cbs, state);
                    nz[lane] = a.kind ? a : b;
                }
            }
            else if (ins->opcode == 0x54 && src_count == 2) /* UMIN(K>0, value) preserves zero/nonzero. */
            {
                a = value_source(operands[1], lane, no_flat, cbs, &state->raw);
                b = value_source(operands[2], lane, no_flat, cbs, &state->raw);
                if (a.kind == EXPRESSION_LITERAL && a.literal)
                {
                    nz[lane] = vertex_guard_source(operands[2], lane, TRUE, cbs, state);
                    z[lane] = vertex_guard_source(operands[2], lane, FALSE, cbs, state);
                }
                else if (b.kind == EXPRESSION_LITERAL && b.literal)
                {
                    nz[lane] = vertex_guard_source(operands[1], lane, TRUE, cbs, state);
                    z[lane] = vertex_guard_source(operands[1], lane, FALSE, cbs, state);
                }
            }
            else if (ins->opcode == 0x50 && src_count == 2) /* !(unsigned a >= count) implies count != 0. */
                z[lane] = vertex_guard_source(operands[2], lane, TRUE, cbs, state);
            else if (ins->opcode == 0x4f && src_count == 2)
                nz[lane] = vertex_guard_source(operands[2], lane, TRUE, cbs, state);
        }
    }
    for (destination = 0; destination < dst_count; ++destination)
    {
        if (operands[destination]->type != TPF_TEMP) continue;
        if (!plain_register(operands[destination], TPF_TEMP, &reg) || reg >= 32
                || !destination_mask(operands[destination], &mask))
        {
            memset(&state->raw, 0, sizeof(state->raw));
            memset(state->zero, 0, sizeof(state->zero));
            return;
        }
        for (lane = 0; lane < 4; ++lane)
            if (mask & (1u << lane))
            {
                state->raw.values[reg][lane] = values[lane];
                state->raw.nonzero[reg][lane] = nz[lane];
                state->zero[reg][lane] = z[lane];
            }
    }
}

static void vertex_kill_written(struct vertex_flow_state *state, const UINT writes[32])
{
    UINT reg, lane;
    kill_written(&state->raw, writes);
    for (reg = 0; reg < 32; ++reg)
        for (lane = 0; lane < 4; ++lane)
            if (writes[reg] & (1u << lane)) memset(&state->zero[reg][lane], 0, sizeof(state->zero[reg][lane]));
}

static void vertex_join(struct vertex_flow_state *out, const struct vertex_flow_state *a,
        const struct vertex_flow_state *b)
{
    const struct index_expression unknown = {0};
    struct index_expression guards[4];
    UINT reg, lane, i, j, count = 0;
    for (i = 0; i < a->guard_count; ++i)
        for (j = 0; j < b->guard_count; ++j)
            if (expression_equal(&a->guards[i], &b->guards[j])) { guards[count++] = a->guards[i]; break; }
    join_values(&out->raw, &a->raw, &b->raw);
    for (reg = 0; reg < 32; ++reg)
        for (lane = 0; lane < 4; ++lane)
            out->zero[reg][lane] = expression_equal(&a->zero[reg][lane], &b->zero[reg][lane])
                    ? a->zero[reg][lane] : unknown;
    out->guard_count = count;
    memcpy(out->guards, guards, count * sizeof(*guards));
}

static HRESULT add_vertex_binding(struct vertex_analysis *analysis, const struct index_expression *index,
        const struct shader_range *range, const struct shader_range *sampler,
        const struct vertex_flow_state *state, UINT *slot)
{
    struct d3d12_gl_vertex_shader_binding binding = {0}, *existing;
    struct d3d12_gl_shader_guard *guard;
    UINT i, j, count;
    if (index->kind == EXPRESSION_CBV)
    {
        binding.resource.index_kind = D3D12_GL_INDEX_CBV;
        binding.resource.cb_register = index->reg;
        binding.resource.cb_space = index->space;
        binding.resource.cb_vec = index->vec;
        binding.resource.cb_component = index->component;
    }
    else if (index->kind == EXPRESSION_LITERAL)
    {
        binding.resource.index_kind = D3D12_GL_INDEX_LITERAL;
        binding.resource.literal = index->literal;
    }
    else if (index->kind == EXPRESSION_FLAT)
    {
        for (i = 0; i < analysis->flat_count; ++i)
            if (analysis->flats[i].input == index->reg && analysis->flats[i].component == index->component) break;
        if (i == analysis->flat_count)
        {
            if (i == ARRAY_SIZE(analysis->flats)) return E_NOTIMPL;
            analysis->flats[i].input = index->reg;
            analysis->flats[i].component = index->component;
            ++analysis->flat_count;
        }
        binding.resource.index_kind = D3D12_GL_INDEX_FLAT;
        binding.resource.flat_selector = i;
    }
    else return E_NOTIMPL;
    binding.resource.addend = (INT)index->addend;
    binding.resource.srv_register_space = range->space;
    binding.resource.samplerless = !sampler;
    binding.resource.sampler_register_space = sampler ? sampler->space : 0;
    binding.resource.descriptor_count = 256;
    binding.resource.srv_dimension = range->dimension;
    binding.guard_count = state->guard_count;
    for (i = 0; i < state->guard_count; ++i)
    {
        guard = &binding.guards[i];
        guard->cb_register = state->guards[i].reg;
        guard->cb_space = state->guards[i].space;
        guard->cb_vec = state->guards[i].vec;
        guard->cb_component = state->guards[i].component;
        guard->mask = state->guards[i].literal;
    }
    for (i = 0; i < analysis->specialization.binding_count; ++i)
    {
        existing = &analysis->specialization.bindings[i];
        if (!expression_equal(&analysis->expressions[i], index)
                || existing->resource.srv_register_space != range->space
                || existing->resource.srv_dimension != range->dimension
                || existing->resource.samplerless != binding.resource.samplerless
                || existing->resource.sampler_register_space != binding.resource.sampler_register_space) continue;
        /* Every retained guard must hold at every access to this binding. */
        count = 0;
        for (j = 0; j < existing->guard_count; ++j)
        {
            UINT k;
            for (k = 0; k < binding.guard_count; ++k)
                if (!memcmp(&existing->guards[j], &binding.guards[k], sizeof(binding.guards[k])))
                { existing->guards[count++] = existing->guards[j]; break; }
        }
        existing->guard_count = count;
        *slot = i;
        return S_OK;
    }
    if (analysis->specialization.binding_count == 16) return E_NOTIMPL;
    *slot = analysis->specialization.binding_count++;
    analysis->specialization.bindings[*slot] = binding;
    analysis->expressions[*slot] = *index;
    return S_OK;
}

static HRESULT specialize_vertex_fetches(const struct shader_program *program, struct vertex_analysis *analysis,
        DWORD **output, UINT *output_count)
{
    const DWORD *cursor = program->words + 2, *end = program->words + program->count, *p;
    struct instruction ins;
    struct operand_pool pool;
    struct operand *operands[8], *op;
    struct shader_cb cbs[14] = {{0}};
    struct shader_range resources[32], samplers[32], *range;
    const struct shader_range *selected_range, *selected_sampler;
    struct vertex_flow_state state = {0};
    struct vertex_flow_frame *frames = NULL, *frame;
    struct index_expression index, sampler_index, guard;
    UINT inputs[32] = {0};
    UINT resource_count = 0, sampler_count = 0, depth = 0, dst, src, i, j, binding, out = 2, declaration_end = 0, begin, tail;
    BOOL candidate = FALSE, started = FALSE, returned = FALSE;
    DWORD *words = NULL, *final_words = NULL;
    HRESULT hr = E_NOTIMPL;
    while (cursor < end)
    {
        if (!read_instruction(&cursor, end, &ins)) return E_INVALIDARG;
        if (ins.opcode == 0x58 || ins.opcode == 0x5a) candidate = TRUE;
    }
    if (!candidate) return S_FALSE;
    if (!(words = malloc(program->count * sizeof(*words))) || !(frames = calloc(16, sizeof(*frames))))
    { hr = E_OUTOFMEMORY; goto done; }
    memcpy(words, program->words, 2 * sizeof(*words));
    cursor = program->words + 2;
    while (cursor < end)
    {
        pool.count = 0;
        if (!read_instruction(&cursor, end, &ins)) { hr = E_INVALIDARG; goto done; }
        if (returned || !pixel_instruction_extensions_supported(&ins)) goto done;
        p = ins.body;
        if (ins.opcode == 0x58 || ins.opcode == 0x5a)
        {
            UINT kind = (ins.token >> 11) & 15;
            if (started || !(op = read_operand(&pool, &p, ins.end, 0))
                    || op->index_count != 3 || op->modifier || op->precision || op->nonuniform
                    || op->indices[0].representation || op->indices[1].representation || op->indices[2].representation
                    || op->indices[1].offset || op->indices[2].offset != 255) goto done;
            if (ins.opcode == 0x58)
            {
                if (resource_count == 32 || op->type != TPF_RESOURCE || ins.end - p != 2
                        || (kind != 3 && kind != 8) || p[0] != 0x5555
                        || find_range(resources, resource_count, op->indices[0].offset)) goto done;
                range = &resources[resource_count++];
                range->space = p[1];
                range->dimension = kind == 3 ? D3D_SRV_DIMENSION_TEXTURE2D : D3D_SRV_DIMENSION_TEXTURE2DARRAY;
            }
            else
            {
                if (sampler_count == 32 || op->type != TPF_SAMPLER || kind || ins.end - p != 1
                        || find_range(samplers, sampler_count, op->indices[0].offset)) goto done;
                range = &samplers[sampler_count++];
                range->space = p[0];
                range->dimension = D3D_SRV_DIMENSION_UNKNOWN;
            }
            range->id = op->indices[0].offset;
            continue;
        }
        begin = out;
        memcpy(words + out, ins.start, (ins.end - ins.start) * sizeof(*words));
        out += ins.end - ins.start;
        switch (ins.opcode)
        {
            case 0x35:
                if (started || !valid_immediate_buffer(&ins)) goto done;
                continue;
            case 0x59:
                if (started || ins.end - p != 6 || !(op = read_operand(&pool, &p, ins.end, 0))
                        || op->type != 8 || op->index_count != 3 || op->modifier || op->precision || op->nonuniform
                        || op->indices[0].representation || op->indices[1].representation || op->indices[2].representation
                        || ins.end - p != 2 || (binding = op->indices[1].offset) >= 14
                        || op->indices[2].offset != binding || !p[0] || p[0] > 4096 || p[1] || cbs[binding].defined) goto done;
                for (i = 0; i < 14; ++i) if (cbs[i].defined && cbs[i].id == op->indices[0].offset) goto done;
                cbs[binding].defined = TRUE; cbs[binding].id = op->indices[0].offset;
                cbs[binding].size = p[0]; cbs[binding].space = p[1];
                continue;
            case 0x5f: case 0x60: case 0x61: case 0x65: case 0x67:
                tail = ins.opcode == 0x60 || ins.opcode == 0x61 || ins.opcode == 0x67;
                if (started || ins.end - p < tail || !(op = read_operand(&pool, &p, ins.end - tail, 0))
                        || p != ins.end - tail) goto done;
                if (ins.opcode == 0x5f && plain_register(op, TPF_INPUT, &i) && i < 32) inputs[i] |= (op->token >> 4) & 15;
                continue;
            case 0x68:
                if (started || ins.end - p != 1 || p[0] > 32) goto done;
                continue;
            case 0x6a:
                if (started || p != ins.end) goto done;
                continue;
            default: break;
        }
        if (!started) { started = TRUE; declaration_end = begin; }
        switch (ins.opcode)
        {
            case 0x1f:
                if (depth == 16 || !(op = read_operand(&pool, &p, ins.end, 0)) || p != ins.end) goto done;
                frame = &frames[depth++]; memset(frame, 0, sizeof(*frame)); frame->kind = CONTROL_IF;
                frame->entry = state;
                frame->true_guard = vertex_guard_source(op, 0, !!(ins.token & 0x40000), cbs, &state);
                frame->false_guard = vertex_guard_source(op, 0, !(ins.token & 0x40000), cbs, &state);
                if (!add_vertex_guard(&state, &frame->true_guard)) goto done;
                continue;
            case 0x12:
                if (!depth || frames[depth - 1].kind != CONTROL_IF || frames[depth - 1].has_else || p != ins.end) goto done;
                frame = &frames[depth - 1]; frame->true_exit = state; state = frame->entry; frame->has_else = TRUE;
                if (!add_vertex_guard(&state, &frame->false_guard)) goto done;
                continue;
            case 0x15:
                if (!depth || frames[depth - 1].kind != CONTROL_IF || p != ins.end) goto done;
                frame = &frames[--depth];
                if (frame->has_else) vertex_join(&state, &frame->true_exit, &state);
                else vertex_join(&state, &state, &frame->entry);
                continue;
            case 0x30: case 0x4c:
                if (depth == 16 || (ins.opcode == 0x4c && !(op = read_operand(&pool, &p, ins.end, 0))) || p != ins.end) goto done;
                frame = &frames[depth++]; memset(frame, 0, sizeof(*frame));
                frame->kind = ins.opcode == 0x30 ? CONTROL_LOOP : CONTROL_SWITCH;
                frame->entry = state;
                if (FAILED(hr = block_writes(cursor, end, ins.opcode, frame->writes))) goto done;
                hr = E_NOTIMPL; vertex_kill_written(&state, frame->writes);
                continue;
            case 0x16: case 0x17:
                if (!depth || p != ins.end || frames[depth - 1].kind != (ins.opcode == 0x16 ? CONTROL_LOOP : CONTROL_SWITCH)) goto done;
                frame = &frames[--depth]; vertex_kill_written(&state, frame->writes);
                state.guard_count = frame->entry.guard_count;
                memcpy(state.guards, frame->entry.guards, state.guard_count * sizeof(state.guards[0]));
                continue;
            case 0x06: case 0x0a:
                if (!depth || frames[depth - 1].kind != CONTROL_SWITCH
                        || (ins.opcode == 0x06 && !(op = read_operand(&pool, &p, ins.end, 0))) || p != ins.end) goto done;
                frame = &frames[depth - 1]; vertex_kill_written(&state, frame->writes);
                state.guard_count = frame->entry.guard_count;
                memcpy(state.guards, frame->entry.guards, state.guard_count * sizeof(state.guards[0]));
                continue;
            case 0x02: case 0x03: case 0x07: case 0x08:
                for (i = depth; i; --i)
                    if (frames[i - 1].kind == CONTROL_LOOP || (ins.opcode == 0x02 && frames[i - 1].kind == CONTROL_SWITCH)) break;
                if (!i) goto done;
                if (ins.opcode == 0x03 || ins.opcode == 0x08)
                {
                    if (!(op = read_operand(&pool, &p, ins.end, 0))) goto done;
                    /* On fall-through the break/continue condition was false. */
                    guard = vertex_guard_source(op, 0, !(ins.token & 0x40000), cbs, &state);
                    if (!add_vertex_guard(&state, &guard)) goto done;
                }
                if (p != ins.end) goto done;
                continue;
            case 0x3e:
                if (depth || p != ins.end || cursor != end) goto done;
                returned = TRUE;
                continue;
            default: break;
        }
        if (!wined3d_sm4_get_instruction_operand_count(ins.opcode, &dst, &src)
                || !dst || dst + src > ARRAY_SIZE(operands)) goto done;
        for (i = 0; i < dst + src; ++i)
            if (!(operands[i] = read_operand(&pool, &p, ins.end, 0))) { hr = E_INVALIDARG; goto done; }
        if (p != ins.end) { hr = E_INVALIDARG; goto done; }
        if (ins.opcode == 0x2d || ins.opcode == 0x48)
        {
            BOOL load = ins.opcode == 0x2d;
            struct operand *resource = operands[2], *sampling = load ? NULL : operands[3];
            selected_sampler = NULL;
            if (dst != 1 || src != (load ? 2 : 4) || (ins.token & 0x00fff800)
                    || !descriptor_expression(resource, TPF_RESOURCE, resources, resource_count,
                    inputs, cbs, &state.raw, &selected_range, &index)) goto done;
            if (!load && (!descriptor_expression(sampling, TPF_SAMPLER, samplers, sampler_count,
                    inputs, cbs, &state.raw, &selected_sampler, &sampler_index)
                    || !expression_equal(&index, &sampler_index))) goto done;
            if (FAILED(hr = add_vertex_binding(analysis, &index, selected_range, selected_sampler, &state, &binding))) goto done;
            hr = E_NOTIMPL;
            out = begin;
            memcpy(words + out, ins.start, (resource->start - ins.start) * sizeof(*words));
            out += resource->start - ins.start;
            words[out++] = resource->token & ~(TPF_MODIFIER | TPF_INDEX_BITS);
            words[out++] = binding; words[out++] = binding;
            p = resource->end;
            if (sampling)
            {
                memcpy(words + out, p, (sampling->start - p) * sizeof(*words));
                out += sampling->start - p;
                words[out++] = sampling->token & ~(TPF_MODIFIER | TPF_INDEX_BITS);
                words[out++] = binding; words[out++] = binding;
                p = sampling->end;
            }
            memcpy(words + out, p, (ins.end - p) * sizeof(*words));
            out += ins.end - p;
            words[begin] = (ins.token & ~0x7f000000u) | ((out - begin) << 24);
        }
        else for (i = 0; i < pool.count; ++i)
            if (pool.nodes[i].type == TPF_RESOURCE || pool.nodes[i].type == TPF_SAMPLER
                    || pool.nodes[i].type == 30 || pool.nodes[i].type == 31) goto done;
        vertex_track_values(&ins, operands, dst, src, inputs, cbs, &state);
    }
    binding = analysis->specialization.binding_count;
    if (!returned || depth || !binding || !declaration_end || out > 65536 - binding * 13) goto done;
    if (!(final_words = malloc((out + binding * 13) * sizeof(*words)))) { hr = E_OUTOFMEMORY; goto done; }
    memcpy(final_words, words, declaration_end * sizeof(*words));
    j = declaration_end;
    for (i = 0; i < binding; ++i)
    {
        const struct d3d12_gl_shader_binding *b = &analysis->specialization.bindings[i].resource;
        final_words[j++] = 0x07000058 | ((b->srv_dimension == D3D_SRV_DIMENSION_TEXTURE2D ? 3u : 8u) << 11);
        final_words[j++] = 0x00307e46;
        final_words[j++] = i; final_words[j++] = i; final_words[j++] = i;
        final_words[j++] = 0x5555; final_words[j++] = 0;
        if (!b->samplerless)
        {
            final_words[j++] = 0x0600005a;
            final_words[j++] = 0x00306e46;
            final_words[j++] = i; final_words[j++] = i; final_words[j++] = i; final_words[j++] = 0;
        }
    }
    memcpy(final_words + j, words + declaration_end, (out - declaration_end) * sizeof(*words));
    final_words[1] = j + out - declaration_end;
    *output = final_words; *output_count = final_words[1]; final_words = NULL;
    analysis->specialization.enabled = TRUE;
    hr = S_OK;
done:
    if (FAILED(hr) && cursor > program->words + 2)
        WARN("Vertex fetch proof stopped at opcode %#x, word %Iu, hr %#lx.\n", ins.opcode, ins.start - program->words, hr);
    free(final_words); free(words); free(frames);
    return hr;
}

static BOOL immediate_lane(const struct operand *operand, UINT lane, UINT *value)
{
    UINT dimension;
    if (lane >= 4 || !operand || operand->type != 4 || operand->index_count || operand->modifier
            || operand->precision || operand->nonuniform) return FALSE;
    dimension = operand->token & 3;
    if (dimension == 1) *value = operand->end[-1];
    else if (dimension == 2) *value = (operand->end - 4)[lane];
    else return FALSE;
    return TRUE;
}

/* The output component is written once, outside control flow, from one input
 * component: copied, masked with a literal, or shifted right by a literal. */
static HRESULT vertex_input_origin(const struct shader_program *vs, UINT output_register, UINT output_component,
        UINT *input_register, UINT *input_component, UINT *shift, UINT *value_mask)
{
    const struct operand *source;
    const DWORD *cursor = vs->words + 2, *end = vs->words + vs->count, *p;
    struct operand_pool pool;
    struct operand *operands[8], *op;
    struct instruction ins;
    enum control_kind controls[16];
    UINT writes = 0, dst_count, src_count, i, reg, depth = 0, mask;
    BOOL returned = FALSE, started = FALSE;

    while (cursor < end)
    {
        pool.count = 0;
        if (!read_instruction(&cursor, end, &ins)) return E_INVALIDARG;
        if (returned || (ins.token & TPF_MODIFIER)) return E_NOTIMPL;
        p = ins.body;
        switch (ins.opcode)
        {
            case 0x35:
                if (started || !valid_immediate_buffer(&ins)) return E_NOTIMPL;
                continue;
            case 0x58:
                if (started || !(op = read_operand(&pool, &p, ins.end, 0)) || ins.end - p != 2) return E_NOTIMPL;
                continue;
            case 0x59: /* dcl_constantbuffer */
                if (started || ins.end - p != 6) return E_NOTIMPL;
                continue;
            case 0x5f: /* dcl_input */
            case 0x65: /* dcl_output */
                if (started || !(op = read_operand(&pool, &p, ins.end, 0)) || p != ins.end) return E_NOTIMPL;
                continue;
            case 0x60: /* dcl_input_sgv */
            case 0x61: /* dcl_input_siv */
            case 0x67: /* dcl_output_siv */
                if (started || !(op = read_operand(&pool, &p, ins.end, 0)) || ins.end - p != 1) return E_NOTIMPL;
                continue;
            case 0x68: /* dcl_temps */
                if (started || ins.end - p != 1) return E_NOTIMPL;
                continue;
            case 0x6a: /* dcl_globalFlags */
                if (started || p != ins.end) return E_NOTIMPL;
                continue;
            case 0x3e: /* ret */
                if (depth || p != ins.end || cursor != end) return E_NOTIMPL;
                returned = TRUE;
                continue;
            case 0x1f: case 0x30: case 0x4c:
                started = TRUE;
                if (depth == ARRAY_SIZE(controls)) return E_NOTIMPL;
                if (ins.opcode != 0x30 && !(op = read_operand(&pool, &p, ins.end, 0))) return E_INVALIDARG;
                if (p != ins.end) return E_INVALIDARG;
                controls[depth++] = ins.opcode == 0x1f ? CONTROL_IF : ins.opcode == 0x30 ? CONTROL_LOOP : CONTROL_SWITCH;
                continue;
            case 0x15: case 0x16: case 0x17:
                if (!depth || p != ins.end || controls[depth - 1]
                        != (ins.opcode == 0x15 ? CONTROL_IF : ins.opcode == 0x16 ? CONTROL_LOOP : CONTROL_SWITCH)) return E_NOTIMPL;
                --depth;
                continue;
            case 0x12:
                if (!depth || controls[depth - 1] != CONTROL_IF || p != ins.end) return E_NOTIMPL;
                continue;
            case 0x06: case 0x0a:
                if (!depth || controls[depth - 1] != CONTROL_SWITCH) return E_NOTIMPL;
                if (ins.opcode == 0x06 && !(op = read_operand(&pool, &p, ins.end, 0))) return E_INVALIDARG;
                if (p != ins.end) return E_INVALIDARG;
                continue;
            case 0x02: case 0x03: case 0x07: case 0x08:
                for (i = depth; i; --i)
                    if (controls[i - 1] == CONTROL_LOOP || (ins.opcode == 0x02 && controls[i - 1] == CONTROL_SWITCH)) break;
                if (!i) return E_NOTIMPL;
                if ((ins.opcode == 0x03 || ins.opcode == 0x08) && !(op = read_operand(&pool, &p, ins.end, 0))) return E_INVALIDARG;
                if (p != ins.end) return E_INVALIDARG;
                continue;
            default:
                started = TRUE;
                break;
        }
        if (!wined3d_sm4_get_instruction_operand_count(ins.opcode, &dst_count, &src_count)
                || !dst_count || dst_count + src_count > ARRAY_SIZE(operands)) return E_NOTIMPL;
        for (i = 0; i < dst_count + src_count; ++i)
            if (!(operands[i] = read_operand(&pool, &p, ins.end, 0))) return E_INVALIDARG;
        if (p != ins.end) return E_INVALIDARG;
        for (i = 0; i < pool.count; ++i)
            if (pool.nodes[i].type == 30 || pool.nodes[i].type == 31) return E_NOTIMPL;
        for (i = 0; i < dst_count; ++i)
        {
            if (operands[i]->type != TPF_OUTPUT) continue;
            if (!plain_register(operands[i], TPF_OUTPUT, &reg) || !destination_mask(operands[i], &mask)) return E_NOTIMPL;
            if (reg != output_register || !(mask & (1u << output_component))) continue;
            if (++writes != 1 || depth || dst_count != 1 || (ins.token & 0x00fff800)) return E_NOTIMPL;
            source = operands[1];
            *shift = 0;
            *value_mask = ~0u;
            if (ins.opcode == 0x36 && src_count == 1) {}
            else if (ins.opcode == 0x01 && src_count == 2)
            {
                if (immediate_lane(operands[1], output_component, value_mask)) source = operands[2];
                else if (!immediate_lane(operands[2], output_component, value_mask)) return E_NOTIMPL;
            }
            else if (ins.opcode == 0x55 && src_count == 2)
            {
                if (!immediate_lane(operands[2], output_component, shift)) return E_NOTIMPL;
                *shift &= 31;
            }
            else return E_NOTIMPL;
            if (!plain_register(source, TPF_INPUT, input_register)
                    || !source_component(source->token, output_component, input_component)) return E_NOTIMPL;
        }
    }
    return returned && !depth && writes == 1 ? S_OK : E_NOTIMPL;
}

static BOOL uint_format(DXGI_FORMAT format, UINT *width, UINT *components)
{
    switch (format)
    {
        case DXGI_FORMAT_R8_UINT: *width = 1; *components = 1; return TRUE;
        case DXGI_FORMAT_R8G8_UINT: *width = 1; *components = 2; return TRUE;
        case DXGI_FORMAT_R8G8B8A8_UINT: *width = 1; *components = 4; return TRUE;
        case DXGI_FORMAT_R16_UINT: *width = 2; *components = 1; return TRUE;
        case DXGI_FORMAT_R16G16_UINT: *width = 2; *components = 2; return TRUE;
        case DXGI_FORMAT_R16G16B16A16_UINT: *width = 2; *components = 4; return TRUE;
        case DXGI_FORMAT_R32_UINT: *width = 4; *components = 1; return TRUE;
        case DXGI_FORMAT_R32G32_UINT: *width = 4; *components = 2; return TRUE;
        case DXGI_FORMAT_R32G32B32_UINT: *width = 4; *components = 3; return TRUE;
        case DXGI_FORMAT_R32G32B32A32_UINT: *width = 4; *components = 4; return TRUE;
        default: return FALSE;
    }
}

/* Locates the vertex buffer bytes behind one integer vertex shader input component. */
static HRESULT resolve_vertex_attribute(const struct shader_program *vs, UINT input_register, UINT input_component,
        const D3D12_INPUT_LAYOUT_DESC *layout, struct d3d12_gl_flat_input *input)
{
    const struct vkd3d_shader_signature_element *vertex_input;
    const D3D12_INPUT_ELEMENT_DESC *element = NULL;
    UINT i, ordinal, width, components;

    if (!layout || layout->NumElements > 32 || (layout->NumElements && !layout->pInputElementDescs)) return E_INVALIDARG;
    vertex_input = find_register_component(&vs->signatures.input, input_register, input_component);
    if (!uint_signature(vertex_input)) return E_NOTIMPL;
    ordinal = component_ordinal(vertex_input->mask, input_component);
    for (i = 0; i < layout->NumElements; ++i)
    {
        const D3D12_INPUT_ELEMENT_DESC *e = &layout->pInputElementDescs[i];
        if (!e->SemanticName || e->InputSlot >= 32) return E_INVALIDARG;
        if (stricmp(e->SemanticName, vertex_input->semantic_name) || e->SemanticIndex != vertex_input->semantic_index)
            continue;
        if (element) return E_NOTIMPL;
        element = e;
    }
    if (!element || !uint_format(element->Format, &width, &components) || ordinal >= components
            || element->AlignedByteOffset == D3D12_APPEND_ALIGNED_ELEMENT
            || element->AlignedByteOffset > 2048 - components * width) return E_NOTIMPL;
    input->slot = element->InputSlot;
    input->offset = element->AlignedByteOffset + ordinal * width;
    input->width = width;
    input->per_instance = element->InputSlotClass == D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA;
    input->step = element->InstanceDataStepRate;
    return S_OK;
}

static HRESULT resolve_input(const struct shader_program *vs, const struct shader_program *ps,
        const struct selector *selector, const D3D12_INPUT_LAYOUT_DESC *layout,
        struct d3d12_gl_flat_input *input)
{
    const struct vkd3d_shader_signature_element *pixel_input, *vertex_output = NULL;
    UINT i, ordinal, component, input_register, input_component;
    HRESULT hr;

    if (!layout || layout->NumElements > 32 || (layout->NumElements && !layout->pInputElementDescs)) return E_INVALIDARG;
    pixel_input = find_register_component(&ps->signatures.input, selector->input, selector->component);
    if (!uint_signature(pixel_input)) return E_NOTIMPL;
    for (i = 0; i < ps->signatures.input.element_count; ++i)
        if (ps->signatures.input.elements[i].sysval_semantic == VKD3D_SHADER_SV_PRIMITIVE_ID) return E_NOTIMPL;
    /* Instance ID does not affect a proven per-vertex selector. Execution
     * preserves an instanced draw intact when it has one selector run, and
     * rejects multi-instance draws needing splits rather than resetting IDs. */
    for (i = 0; i < vs->signatures.output.element_count; ++i)
    {
        const struct vkd3d_shader_signature_element *e = &vs->signatures.output.elements[i];
        if (stricmp(e->semantic_name, pixel_input->semantic_name) || e->semantic_index != pixel_input->semantic_index)
            continue;
        if (vertex_output) return E_NOTIMPL;
        vertex_output = e;
    }
    /* SM4+ adjacent stages exchange register locations, not values relocated
     * by semantic name. Prove the value the pixel shader actually reads. */
    if (!uint_signature(vertex_output) || vertex_output->register_index != pixel_input->register_index)
        return E_NOTIMPL;
    ordinal = component_ordinal(pixel_input->mask, selector->component);
    for (component = 0; component < 4; ++component)
        if (vertex_output->mask & (1u << component))
        {
            if (!ordinal) break;
            --ordinal;
        }
    if (component == 4 || component != selector->component
            || !(vertex_output->used_mask & (1u << component))) return E_NOTIMPL;
    if (FAILED(hr = vertex_input_origin(vs, vertex_output->register_index, component, &input_register, &input_component,
            &input->shift, &input->mask)))
        return hr;
    return resolve_vertex_attribute(vs, input_register, input_component, layout, input);
}

HRESULT d3d12_gl_shader_specialize_flat_texture(const D3D12_SHADER_BYTECODE *vs_bytecode,
        const D3D12_SHADER_BYTECODE *ps_bytecode, const D3D12_INPUT_LAYOUT_DESC *layout,
        struct d3d12_gl_shader_specialization *specialization, struct vkd3d_shader_code *rewritten_ps)
{
    struct shader_program vs = {0}, ps = {0};
    struct vkd3d_shader_dxbc_section_desc *sections = NULL;
    struct pixel_analysis analysis = {0};
    DWORD *words = NULL;
    UINT word_count = 0, i, count = 0;
    HRESULT hr;

    if (!vs_bytecode || !ps_bytecode || !specialization || !rewritten_ps) return E_INVALIDARG;
    memset(specialization, 0, sizeof(*specialization));
    memset(rewritten_ps, 0, sizeof(*rewritten_ps));
    if ((hr = load_program(ps_bytecode, 0, &ps)) != S_OK) goto done;
    if ((hr = specialize_pixel_shader(&ps, &analysis, &words, &word_count)) != S_OK) goto done;
    if (analysis.has_flat)
    {
        if ((hr = load_program(vs_bytecode, 1, &vs)) != S_OK)
        {
            if (hr == S_FALSE) hr = E_NOTIMPL;
            goto done;
        }
        for (i = 0; i < analysis.flat_count; ++i)
            if (FAILED(hr = resolve_input(&vs, &ps, &analysis.flats[i], layout, &specialization->flat_inputs[i]))) goto done;
        specialization->flat_count = analysis.flat_count;
        specialization->input_slot = specialization->flat_inputs[0].slot;
        specialization->input_offset = specialization->flat_inputs[0].offset;
        specialization->input_width = specialization->flat_inputs[0].width;
    }
    if (!(sections = calloc(ps.dxbc.section_count, sizeof(*sections)))) { hr = E_OUTOFMEMORY; goto done; }
    for (i = 0; i < ps.dxbc.section_count; ++i)
    {
        /* Reflection, statistics and debug records describe the original
         * bindings/instruction offsets. Signatures remain unchanged. */
        UINT tag = ps.dxbc.sections[i].tag;
        if (tag == 0x46454452 || tag == 0x54415453 || tag == 0x47424453 || tag == 0x42445053) continue;
        sections[count] = ps.dxbc.sections[i];
        if (i == ps.section)
        {
            sections[count].data.code = words;
            sections[count].data.size = word_count * sizeof(*words);
        }
        ++count;
    }
    if (vkd3d_shader_serialize_dxbc(count, sections, rewritten_ps, NULL) < 0) { hr = E_FAIL; goto done; }
    specialization->enabled = TRUE;
    specialization->has_flat = analysis.has_flat;
    specialization->binding_count = analysis.binding_count;
    memcpy(specialization->bindings, analysis.bindings, analysis.binding_count * sizeof(analysis.bindings[0]));
    specialization->descriptor_count = analysis.bindings[0].descriptor_count;
    specialization->zero_is_null = analysis.bindings[0].zero_is_null;
    specialization->srv_dimension = analysis.bindings[0].srv_dimension;
    specialization->srv_register_space = analysis.bindings[0].srv_register_space;
    specialization->sampler_register_space = analysis.bindings[0].sampler_register_space;
    hr = S_OK;
    TRACE("Specialized %u texture pairs, flat %u, vertex slot %u offset %u width %u, first zero guard %u.\n",
            specialization->binding_count, specialization->has_flat,
            specialization->input_slot, specialization->input_offset, specialization->input_width,
            specialization->zero_is_null);
done:
    if (hr != S_OK) memset(specialization, 0, sizeof(*specialization));
    free(words);
    free(sections);
    cleanup_program(&vs);
    cleanup_program(&ps);
    return hr;
}

HRESULT d3d12_gl_shader_specialize_vertex_fetch(const D3D12_SHADER_BYTECODE *bytecode, const D3D12_INPUT_LAYOUT_DESC *layout,
        struct d3d12_gl_vertex_specialization *specialization, struct vkd3d_shader_code *rewritten)
{
    struct shader_program program = {0};
    struct vertex_analysis analysis = {0};
    struct vkd3d_shader_dxbc_section_desc *sections = NULL;
    DWORD *words = NULL;
    UINT word_count = 0, i, count = 0;
    HRESULT hr;

    if (!bytecode || !specialization || !rewritten) return E_INVALIDARG;
    memset(specialization, 0, sizeof(*specialization));
    memset(rewritten, 0, sizeof(*rewritten));
    if ((hr = load_program(bytecode, 1, &program)) != S_OK) goto done;
    if ((hr = specialize_vertex_fetches(&program, &analysis, &words, &word_count)) != S_OK) goto done;
    for (i = 0; i < analysis.flat_count; ++i)
    {
        struct d3d12_gl_flat_input *input = &analysis.specialization.flat_inputs[i];
        if (FAILED(hr = resolve_vertex_attribute(&program, analysis.flats[i].input, analysis.flats[i].component,
                layout, input))) goto done;
        input->mask = ~0u;
        input->vertex_stage = TRUE;
    }
    analysis.specialization.flat_count = analysis.flat_count;
    if (!(sections = calloc(program.dxbc.section_count, sizeof(*sections)))) { hr = E_OUTOFMEMORY; goto done; }
    for (i = 0; i < program.dxbc.section_count; ++i)
    {
        UINT tag = program.dxbc.sections[i].tag;
        if (tag == 0x46454452 || tag == 0x54415453 || tag == 0x47424453 || tag == 0x42445053) continue;
        sections[count] = program.dxbc.sections[i];
        if (i == program.section)
        {
            sections[count].data.code = words;
            sections[count].data.size = word_count * sizeof(*words);
        }
        ++count;
    }
    if (vkd3d_shader_serialize_dxbc(count, sections, rewritten, NULL) < 0) { hr = E_FAIL; goto done; }
    *specialization = analysis.specialization;
    TRACE("Specialized %u uniform vertex fetch bindings.\n", specialization->binding_count);
    hr = S_OK;
done:
    free(words);
    free(sections);
    cleanup_program(&program);
    return hr;
}
