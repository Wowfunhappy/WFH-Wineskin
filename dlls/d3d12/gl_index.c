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
 * instance selectors its instances, into runs of equal values. Runs are drawn in the API's order, adjacent ones together where the
 * elements come out equal. A draw of several instances and several runs of primitives draws the runs of each instance in turn,
 * unless the order of its primitives has no effect (order_free()): those draw each group of primitives with equal selectors
 * once, for all instances.
 *
 * The runs of primitives depend on the index buffer and on the vertex buffers the selectors read. They are cached by where those
 * bytes are in GPU buffers, and valid until the bytes are written again. Primitive strips are drawn as lists, so that a part that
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
    /* The bindings whose elements are the same for a whole draw, and those that vary in it, with their elements in the part
     * being looked at, in the part to draw next and in what is bound. */
    UINT fixed_count, varying_count;
    struct index_binding { enum d3d12_gl_stage stage; UINT binding; } *fixed, *varying;
    UINT *elements, *pending, *bound;
    /* One of them is a constant buffer or an unordered access view: each part binds all resources. */
    BOOL bind_all;
};

static UINT node_operands(enum vkd3d_shader_index_op op)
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
    free(plan->elements);
    free(plan->pending);
    free(plan->bound);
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
        for (j = 0; j < node_operands(nodes[i].node.op); ++j) used[nodes[i].node.u.operands[j]] = 1;
    }
    for (i = 0; i < count; ++i)
    {
        struct vkd3d_shader_index_node *node = &program->nodes[program->node_count];

        if (!used[i]) continue;
        *node = nodes[i].node;
        for (j = 0; j < node_operands(node->op); ++j) node->u.operands[j] = map[node->u.operands[j]];
        if (nodes[i].depends && !node_operands(node->op))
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
                    for (j = 0; j < node_operands(node->node.op); ++j)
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
        for (j = 0; j < node_operands(nodes[i].node.op); ++j)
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
    plan->elements = calloc(binding_count, sizeof(*plan->elements));
    plan->pending = calloc(binding_count, sizeof(*plan->pending));
    plan->bound = calloc(binding_count, sizeof(*plan->bound));
    if (!plan->nodes || !plan->values || !plan->constants || !plan->sources || !plan->fixed || !plan->varying || !plan->elements
            || !plan->pending || !plan->bound) goto done;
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
            for (j = 0; j < node_operands(node->op); ++j) node->u.operands[j] = draw_map[node->u.operands[j]];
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
            if (!(plan->nodes[binding->node].flags & VKD3D_SHADER_INDEX_NODE_FLAG_INPUTS))
            {
                plan->fixed[plan->fixed_count].stage = stage;
                plan->fixed[plan->fixed_count++].binding = i;
                continue;
            }
            plan->varying[plan->varying_count].stage = stage;
            plan->varying[plan->varying_count++].binding = i;
            if (binding->type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV || binding->type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV)
                plan->bind_all = TRUE;
        }
    }
    /* Literals keep their values. */
    vkd3d_shader_evaluate_index_nodes(plan->nodes, plan->node_count, plan->values, 0);
    plan->id = InterlockedIncrement64(&next_id);
    pipeline->index = plan;
    TRACE("Index plan %s: %u nodes, %u constant buffer words, %u bindings, %u of them vary; %u vertex and %u instance selectors.\n",
            wine_dbgstr_longlong(plan->id), plan->node_count, plan->constant_count, binding_count, plan->varying_count,
            plan->vertex.selector_count, plan->instance.selector_count);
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

UINT d3d12_gl_index_value(const struct d3d12_gl_index_plan *plan, UINT node)
{
    return plan->values[node];
}

BOOL d3d12_gl_index_varies(const struct d3d12_gl_index_plan *plan)
{
    return plan && plan->varying_count;
}

BOOL d3d12_gl_index_reads_constants(const struct d3d12_gl_index_plan *plan)
{
    return plan && plan->constant_count;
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

/* A run of primitives, or of instances, whose selectors have the same values. */
struct index_run
{
    UINT first, count;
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
    UINT *tuples; /* selector_count values for each run */
    UINT primitive_count, primitive_vertices;
    /* A vertex shader's access has different selectors at the vertices of one primitive. */
    BOOL mixed;
    /* Strips as lists, or lists in the order of their runs; NULL for the draw's own order. */
    ID3D11Buffer *indices;
    DXGI_FORMAT index_format;
    /* What the cache counts: these arrays and "indices". */
    SIZE_T bytes;
};

struct gl_index_cache
{
    struct gl_index_runs *buckets[INDEX_CACHE_BUCKETS];
    UINT count;
    SIZE_T bytes;
    /* 0, 1, 2..., for draws without an index buffer whose vertex shader reads SV_VertexID. */
    ID3D11Buffer *identity;
    UINT identity_count;
};

static void runs_destroy(struct gl_index_runs *runs)
{
    if (!runs) return;
    if (runs->indices) ID3D11Buffer_Release(runs->indices);
    free(runs->runs);
    free(runs->tuples);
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
    if (device->index_cache->identity) ID3D11Buffer_Release(device->index_cache->identity);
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

/* Adds an element to the runs: the next primitive or instance. */
static BOOL runs_append(struct gl_index_runs *runs, const UINT *tuple)
{
    UINT size = runs->selector_count * sizeof(*tuple);
    struct index_run *new_runs;
    UINT *new_tuples, capacity;

    if (runs->run_count && !memcmp(&runs->tuples[(SIZE_T)(runs->run_count - 1) * runs->selector_count], tuple, size))
    {
        ++runs->runs[runs->run_count - 1].count;
        return TRUE;
    }
    if (runs->run_count == runs->run_capacity)
    {
        capacity = max(8, runs->run_capacity * 2);
        if (!(new_runs = realloc(runs->runs, capacity * sizeof(*new_runs)))) return FALSE;
        runs->runs = new_runs;
        if (!(new_tuples = realloc(runs->tuples, (SIZE_T)capacity * size))) return FALSE;
        runs->tuples = new_tuples;
        runs->run_capacity = capacity;
    }
    runs->runs[runs->run_count].first = runs->run_count
            ? runs->runs[runs->run_count - 1].first + runs->runs[runs->run_count - 1].count : 0;
    runs->runs[runs->run_count].count = 1;
    memcpy(&runs->tuples[(SIZE_T)runs->run_count * runs->selector_count], tuple, size);
    ++runs->run_count;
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

static UINT *sort_tuples;
static UINT sort_selectors;

/* Runs by their values, those with equal values in their order. The device lock guards the context. */
static int __cdecl run_compare(const void *a, const void *b)
{
    UINT x = *(const UINT *)a, y = *(const UINT *)b;
    int order = memcmp(&sort_tuples[(SIZE_T)x * sort_selectors], &sort_tuples[(SIZE_T)y * sort_selectors],
            sort_selectors * sizeof(UINT));

    if (order) return order;
    return x < y ? -1 : x > y;
}

/* Joins the runs with equal values and orders the primitives ("primitives", "size" vertices each) accordingly. */
static HRESULT runs_regroup(struct gl_index_runs *runs, UINT **primitives, UINT size)
{
    UINT *order, *sorted, *tuples, i, j, n = 0, first = 0;
    struct index_run *new_runs;
    HRESULT hr = S_OK;

    order = malloc(runs->run_count * sizeof(*order));
    sorted = malloc((SIZE_T)runs->primitive_count * size * sizeof(*sorted));
    tuples = malloc((SIZE_T)runs->run_count * runs->selector_count * sizeof(*tuples));
    new_runs = malloc(runs->run_count * sizeof(*new_runs));
    if (!order || !sorted || !tuples || !new_runs) { hr = E_OUTOFMEMORY; goto done; }
    for (i = 0; i < runs->run_count; ++i) order[i] = i;
    sort_tuples = runs->tuples;
    sort_selectors = runs->selector_count;
    qsort(order, runs->run_count, sizeof(*order), run_compare);
    for (i = 0; i < runs->run_count; ++i)
    {
        const struct index_run *run = &runs->runs[order[i]];
        const UINT *tuple = &runs->tuples[(SIZE_T)order[i] * runs->selector_count];

        memcpy(&sorted[(SIZE_T)first * size], &(*primitives)[(SIZE_T)run->first * size],
                (SIZE_T)run->count * size * sizeof(*sorted));
        if (n && !memcmp(&tuples[(SIZE_T)(n - 1) * runs->selector_count], tuple, runs->selector_count * sizeof(*tuple)))
            new_runs[n - 1].count += run->count;
        else
        {
            new_runs[n].first = first;
            new_runs[n].count = run->count;
            for (j = 0; j < runs->selector_count; ++j) tuples[(SIZE_T)n * runs->selector_count + j] = tuple[j];
            ++n;
        }
        first += run->count;
    }
    free(*primitives);
    *primitives = sorted;
    sorted = NULL;
    free(runs->runs);
    free(runs->tuples);
    runs->runs = new_runs;
    runs->tuples = tuples;
    runs->run_count = runs->run_capacity = n;
    new_runs = NULL;
    tuples = NULL;
done:
    free(order);
    free(sorted);
    free(tuples);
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
    UINT *tuple = NULL, *other, *primitives = NULL, primitive_capacity = 0, size = 0;
    BOOL whole = FALSE, keep = regroup || !topology_list_size(draw->topology);
    INT64 vertex, first = 0, last = -1;
    struct assembler assembler;
    D3D11_BUFFER_DESC desc = {0};
    D3D11_SUBRESOURCE_DATA data = {0};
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
        for (k = 0; k < (whole ? n : 1); ++k)
        {
            UINT index = index_at(indices, index_size, vertices[k]);

            vertex = draw->indexed ? (INT64)index + draw->base_vertex : (INT64)draw->start + index;
            /* A vertex outside the buffers has zeros. */
            program_evaluate(program, streams, vertex < 0 ? 0 : stream_count, vertex, 0, index, k ? other : tuple);
            for (i = 0; k && i < program->selector_count; ++i)
                if (program->vertex_stage[i] && tuple[i] != other[i]) runs->mixed = TRUE;
        }
        if (!runs_append(runs, tuple)) { hr = E_OUTOFMEMORY; goto done; }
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
        runs->primitive_vertices = size;
        runs->index_format = DXGI_FORMAT_R32_UINT;
        desc.ByteWidth = runs->primitive_count * size * sizeof(*primitives);
        desc.Usage = D3D11_USAGE_IMMUTABLE;
        desc.BindFlags = D3D11_BIND_INDEX_BUFFER;
        data.pSysMem = primitives;
        hr = ID3D11Device_CreateBuffer(device->d3d11_device, &desc, &data, &runs->indices);
        if (SUCCEEDED(hr)) runs->bytes = desc.ByteWidth;
    }
    runs->bytes += sizeof(*runs) + (SIZE_T)runs->run_capacity * (sizeof(*runs->runs) + runs->selector_count * sizeof(*runs->tuples));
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
    UINT stream_count = 0, i, *tuple = NULL;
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
        if (!runs_append(runs, tuple)) { hr = E_OUTOFMEMORY; goto done; }
    }
    draw->instance_runs = runs;
    runs = NULL;
done:
    for (i = 0; i < stream_count; ++i) free(streams[i].data);
    free(tuple);
    runs_destroy(runs);
    return hr;
}

/* WINESKIN_D3D12_REGROUP=1 takes every draw without blending as one whose primitives' order has no effect, as the tailored
 * path does: for telling what the order costs. */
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
    if (draw->counted || pipeline->stages[D3D12_GL_STAGE_PS].offset_buffer) return FALSE;
    return pipeline->order_free || (pipeline->unblended && regroup_unblended());
}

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
        binding->element = d3d12_gl_general_element(pipeline, binding);
    }
    if (!draw || !plan->varying_count || !draw->count || !draw->instances) return S_OK;
    if (plan->vertex.selector_count
            && (hr = vertex_runs_get(device, pipeline, draw, order_free(pipeline, draw), wait)) != S_OK) return hr;
    return plan->instance.selector_count ? instance_runs_get(device, pipeline, draw, wait) : S_OK;
}

void d3d12_gl_index_draw_cleanup(struct d3d12_gl_index_draw *draw)
{
    if (!draw->vertex_runs_cached) runs_destroy(draw->vertex_runs);
    runs_destroy(draw->instance_runs);
    draw->vertex_runs = draw->instance_runs = NULL;
    draw->vertex_runs_cached = FALSE;
}

/* Drawing. */

static HRESULT identity_indices(struct d3d12_gl_device *device, UINT count, ID3D11Buffer **out)
{
    struct gl_index_cache *cache = cache_get(device);
    D3D11_SUBRESOURCE_DATA data = {0};
    D3D11_BUFFER_DESC desc = {0};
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
        desc.ByteWidth = size * sizeof(*indices);
        desc.Usage = D3D11_USAGE_IMMUTABLE;
        desc.BindFlags = D3D11_BIND_INDEX_BUFFER;
        data.pSysMem = indices;
        hr = ID3D11Device_CreateBuffer(device->d3d11_device, &desc, &data, out);
        free(indices);
        if (FAILED(hr)) return hr;
        if (cache->identity) ID3D11Buffer_Release(cache->identity);
        cache->identity = *out;
        cache->identity_count = size;
    }
    *out = cache->identity;
    return S_OK;
}

/* A part of a draw: primitives of instances. */
struct index_piece
{
    UINT first, count, first_instance, instances;
};

struct emission
{
    struct d3d12_gl_device *device;
    struct d3d12_gl_general_pipeline *pipeline;
    const struct d3d12_gl_general_root *root;
    const struct d3d12_gl_general_arguments *arguments;
    struct d3d12_gl_index_draw *draw;
    struct gl_view *const *rtvs, *dsv;
    UINT rtv_count;
    /* The primitives of the whole draw, the vertices of each, and whether the draw's indices are made here. */
    UINT primitives, vertices;
    BOOL indexed, own_indices;
    struct index_piece pending;
    BOOL have_pending, have_bound;
    UINT pieces;
};

static HRESULT emit_flush(struct emission *e)
{
    const struct d3d12_gl_index_draw *draw = e->draw;
    struct d3d12_gl_index_plan *plan = e->pipeline->index;
    ID3D11DeviceContext *context = e->device->d3d11_context;
    struct d3d12_gl_general_writes writes;
    UINT i, start, count, start_instance;
    HRESULT hr;

    if (!e->have_pending) return S_OK;
    e->have_pending = FALSE;
    ++e->pieces;
    if (!e->have_bound || plan->bind_all)
    {
        for (i = 0; i < plan->varying_count; ++i)
            e->pipeline->stages[plan->varying[i].stage].bindings[plan->varying[i].binding].element
                    = plan->bound[i] = plan->pending[i];
        if (FAILED(hr = d3d12_gl_general_bind_resources(e->device, e->pipeline, e->root, e->arguments, e->rtvs, e->rtv_count,
                e->dsv, &writes))) return hr;
        e->have_bound = TRUE;
    }
    else
    {
        memset(&writes, 0, sizeof(writes));
        for (i = 0; i < plan->varying_count; ++i)
        {
            if (plan->bound[i] == plan->pending[i]) continue;
            plan->bound[i] = plan->pending[i];
            ++d3d12_gl_perf.index_rebinds;
            d3d12_gl_general_bind_element(e->device, e->root, e->arguments, plan->varying[i].stage,
                    &e->pipeline->stages[plan->varying[i].stage].bindings[plan->varying[i].binding], plan->bound[i]);
        }
    }
    d3d12_gl_general_set_offsets(e->device, e->pipeline, e->pending.first_instance, e->pending.first);
    start = e->pending.first * e->vertices;
    count = e->pending.count * e->vertices;
    start_instance = draw->start_instance + e->pending.first_instance;
    if (e->pending.count == e->primitives && !e->own_indices)
    {
        /* All of it, with the vertices a partial primitive has at its end, and strips as they are. */
        start = 0;
        count = draw->count;
    }
    ++d3d12_gl_perf.native_draws;
    d3d12_gl_perf.native_elements += (UINT64)count * e->pending.instances;
    if (e->own_indices)
        ID3D11DeviceContext_DrawIndexedInstanced(context, count, e->pending.instances, start,
                draw->indexed ? draw->base_vertex : (INT)draw->start, start_instance);
    else if (draw->indexed)
        ID3D11DeviceContext_DrawIndexedInstanced(context, count, e->pending.instances, draw->start + start,
                draw->base_vertex, start_instance);
    else
        ID3D11DeviceContext_DrawInstanced(context, count, e->pending.instances, draw->start + start, start_instance);
    d3d12_gl_general_writes_finish(e->device, &writes);
    return S_OK;
}

/* The next part in the draw's order, with the selectors' values in the plan. */
static HRESULT emit_piece(struct emission *e, const struct index_piece *piece)
{
    struct d3d12_gl_index_plan *plan = e->pipeline->index;
    HRESULT hr;
    UINT i;

    vkd3d_shader_evaluate_index_nodes(plan->nodes, plan->node_count, plan->values, VKD3D_SHADER_INDEX_NODE_FLAG_INPUTS);
    for (i = 0; i < plan->varying_count; ++i)
        plan->elements[i] = d3d12_gl_general_element(e->pipeline,
                &e->pipeline->stages[plan->varying[i].stage].bindings[plan->varying[i].binding]);
    if (e->have_pending && !memcmp(plan->elements, plan->pending, plan->varying_count * sizeof(*plan->elements)))
    {
        struct index_piece *pending = &e->pending;

        if (pending->first_instance == piece->first_instance && pending->instances == piece->instances
                && pending->first + pending->count == piece->first)
        {
            pending->count += piece->count;
            return S_OK;
        }
        if (!pending->first && !piece->first && pending->count == e->primitives && piece->count == e->primitives
                && pending->first_instance + pending->instances == piece->first_instance)
        {
            pending->instances += piece->instances;
            return S_OK;
        }
    }
    if (FAILED(hr = emit_flush(e))) return hr;
    memcpy(plan->pending, plan->elements, plan->varying_count * sizeof(*plan->elements));
    e->pending = *piece;
    e->have_pending = TRUE;
    return S_OK;
}

static void set_selectors(struct d3d12_gl_index_plan *plan, const struct index_program *program, const struct gl_index_runs *runs,
        UINT run)
{
    UINT i;

    for (i = 0; i < program->selector_count; ++i)
        plan->values[program->targets[i]] = runs->tuples[(SIZE_T)run * program->selector_count + i];
}

HRESULT d3d12_gl_index_draw(struct d3d12_gl_device *device, struct d3d12_gl_general_pipeline *pipeline,
        const struct d3d12_gl_general_root *root, const struct d3d12_gl_general_arguments *arguments,
        struct d3d12_gl_index_draw *draw, struct gl_view *const *rtvs, UINT rtv_count, struct gl_view *dsv)
{
    const struct gl_index_runs *vertex_runs = draw->vertex_runs, *instance_runs = draw->instance_runs;
    UINT vertex_count = vertex_runs ? vertex_runs->run_count : 1, instance_count = instance_runs ? instance_runs->run_count : 1;
    struct d3d12_gl_index_plan *plan = pipeline->index;
    enum wined3d_format_id saved_format = WINED3DFMT_UNKNOWN;
    struct wined3d_buffer *saved_indices = NULL;
    UINT saved_offset = 0, i, v, instance, n;
    struct emission e = {device, pipeline, root, arguments, draw, rtvs, dsv, rtv_count};
    ID3D11Buffer *indices = NULL;
    BOOL restore = FALSE;
    static BOOL warned;
    HRESULT hr = S_OK;

    ++d3d12_gl_perf.index_draws;
    if (!draw->count || !draw->instances || !vertex_count) return S_OK;
    if (vertex_runs && vertex_runs->mixed && !warned)
    {
        warned = TRUE;
        FIXME("A vertex shader's descriptor index differs inside a primitive; its first vertex gives it.\n");
    }
    e.primitives = vertex_runs ? vertex_runs->primitive_count : 1;
    e.vertices = vertex_runs ? vertex_runs->primitive_vertices : draw->count;

    if (vertex_count > 1)
    {
        if (vertex_runs->indices) indices = vertex_runs->indices;
        else if (!draw->indexed && pipeline->vertex_id && FAILED(hr = identity_indices(device, draw->count, &indices))) return hr;
        if (indices)
        {
            static const D3D12_PRIMITIVE_TOPOLOGY lists[] = {D3D_PRIMITIVE_TOPOLOGY_POINTLIST, D3D_PRIMITIVE_TOPOLOGY_LINELIST,
                    D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST};

            if ((saved_indices = wined3d_device_context_get_index_buffer(device->wined3d_context, &saved_format, &saved_offset)))
                wined3d_buffer_incref(saved_indices);
            d3d12_gl_set_index_buffer(device, indices, DXGI_FORMAT_R32_UINT, 0);
            if (vertex_runs->indices)
            {
                d3d12_gl_set_topology(device, lists[vertex_runs->primitive_vertices - 1]);
                d3d12_gl_set_strip_cut(device, D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED);
            }
            e.own_indices = restore = TRUE;
        }
    }

    if (vertex_count > 1 && draw->instances > 1 && !order_free(pipeline, draw))
    {
        /* Each instance in turn, all of its primitives in order. */
        ++d3d12_gl_perf.index_instance_loops;
        for (i = 0, instance = 0; i < instance_count && SUCCEEDED(hr); ++i)
        {
            n = instance_runs ? instance_runs->runs[i].count : draw->instances;
            for (; n && SUCCEEDED(hr); --n, ++instance)
                for (v = 0; v < vertex_count && SUCCEEDED(hr); ++v)
                {
                    struct index_piece piece = {vertex_runs->runs[v].first, vertex_runs->runs[v].count, instance, 1};

                    if (instance_runs) set_selectors(plan, &plan->instance, instance_runs, i);
                    set_selectors(plan, &plan->vertex, vertex_runs, v);
                    hr = emit_piece(&e, &piece);
                }
        }
    }
    else
    {
        for (i = 0; i < instance_count && SUCCEEDED(hr); ++i)
        {
            if (instance_runs) set_selectors(plan, &plan->instance, instance_runs, i);
            for (v = 0; v < vertex_count && SUCCEEDED(hr); ++v)
            {
                struct index_piece piece = {0, e.primitives, 0, draw->instances};

                if (instance_runs)
                {
                    piece.first_instance = instance_runs->runs[i].first;
                    piece.instances = instance_runs->runs[i].count;
                }
                if (vertex_runs)
                {
                    set_selectors(plan, &plan->vertex, vertex_runs, v);
                    piece.first = vertex_runs->runs[v].first;
                    piece.count = vertex_runs->runs[v].count;
                }
                hr = emit_piece(&e, &piece);
            }
        }
    }
    if (SUCCEEDED(hr)) hr = emit_flush(&e);

    if (restore)
    {
        wined3d_device_context_set_index_buffer(device->wined3d_context, saved_indices, saved_format, saved_offset);
        if (saved_indices) wined3d_buffer_decref(saved_indices);
        if (vertex_runs->indices)
        {
            d3d12_gl_set_topology(device, draw->topology);
            d3d12_gl_set_strip_cut(device, pipeline->strip_cut);
        }
    }
    if (vertex_count > 1 && order_free(pipeline, draw)) ++d3d12_gl_perf.index_regrouped;
    d3d12_gl_perf.index_pieces += e.pieces;
    if (e.pieces > 1) ++d3d12_gl_perf.index_split_draws;
    if (e.pieces > d3d12_gl_perf.index_worst_pieces)
    {
        d3d12_gl_perf.index_worst_pieces = e.pieces;
        d3d12_gl_perf.index_worst_primitives = e.primitives;
    }
    return hr;
}
