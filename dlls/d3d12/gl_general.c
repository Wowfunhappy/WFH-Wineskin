/* D3D12 root signatures, pipelines and resource binding for the D3D12 frontend.
 * Licensed under the GNU LGPL version 2.1 or (at your option) any later version.
 *
 * Every shader stage is translated by vkd3d-shader into shader model 5.0 bytecode for the wined3d
 * device. Each descriptor the shader declares gets a wined3d slot of its type in that stage, and the
 * pipeline records where the slot's value comes from: a descriptor-table entry, a root descriptor, root
 * constants or a static sampler. Before each draw or dispatch, d3d12_gl_general_bind_resources() reads
 * those sources from the bound root arguments and binds them.
 *
 * Accesses to a descriptor array whose index the CPU can evaluate have a slot for each index instead of one for each
 * element (gl_index.c, struct vkd3d_shader_descriptor_index_info). Indices of literals and constant buffer words always do.
 * Those that depend on vertex or instance data have them when the array's elements don't fit: with slots a draw is split
 * where the index changes, with elements the shader tests the index. Such a slot is a window of up to 8 registers where
 * the stage has room (choose_windows()): the shader tests the index against the keys of the registers, and a draw is split
 * where it needs more elements than that. A draw that is split uses the pipeline's wide form, with windows of up to 16
 * registers, if the stage has room for more than 8 (d3d12_gl_general_wide()).
 */
#include <stdlib.h>
#include <string.h>
#include "gl_private.h"
#include "vkd3d_shader.h"
#include "wine/debug.h"
WINE_DEFAULT_DEBUG_CHANNEL(d3d12);

#define GENERAL_CB_SLOTS D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT
#define GENERAL_SRV_SLOTS D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT
#define GENERAL_SAMPLER_SLOTS D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT
/* The most UAV slots a wined3d device has; it binds device->uav_slot_count of them. */
#define GENERAL_UAV_SLOTS D3D11_1_UAV_SLOT_COUNT
/* The textures and buffers a stage of an OpenGL program reads. */
#define GENERAL_TEXTURE_UNITS 16
/* Expressions whose slots can have windows in a stage; those after them have one register. */
#define GENERAL_INDEX_GROUPS 15
#define TAG(a, b, c, d) ((UINT)(a) | ((UINT)(b) << 8) | ((UINT)(c) << 16) | ((UINT)(d) << 24))

static BOOL visible(D3D12_SHADER_VISIBILITY visibility, enum d3d12_gl_stage stage)
{
    static const D3D12_SHADER_VISIBILITY stage_visibility[] =
    {
        D3D12_SHADER_VISIBILITY_VERTEX, D3D12_SHADER_VISIBILITY_HULL, D3D12_SHADER_VISIBILITY_DOMAIN,
        D3D12_SHADER_VISIBILITY_GEOMETRY, D3D12_SHADER_VISIBILITY_PIXEL, D3D12_SHADER_VISIBILITY_ALL,
    };
    return visibility == D3D12_SHADER_VISIBILITY_ALL || visibility == stage_visibility[stage];
}

/* Root signatures. */

struct root_range_check
{
    D3D12_DESCRIPTOR_RANGE_TYPE type;
    UINT space, base, count;
    D3D12_SHADER_VISIBILITY visibility;
};

static int root_range_compare(const void *a, const void *b)
{
    const struct root_range_check *x = a, *y = b;
    if (x->type != y->type) return x->type < y->type ? -1 : 1;
    if (x->space != y->space) return x->space < y->space ? -1 : 1;
    if (x->base != y->base) return x->base < y->base ? -1 : 1;
    return 0;
}

/* Two ranges of one type and space visible to a common stage must not share a register. */
static HRESULT root_ranges_validate(struct root_range_check *ranges, UINT count)
{
    UINT stage, i, j;
    qsort(ranges, count, sizeof(*ranges), root_range_compare);
    for (stage = D3D12_SHADER_VISIBILITY_VERTEX; stage <= D3D12_SHADER_VISIBILITY_PIXEL; ++stage)
    {
        for (i = 0; i < count; i = j)
        {
            const struct root_range_check *range = &ranges[i], *next;
            for (j = i + 1; j < count; ++j)
            {
                next = &ranges[j];
                if (range->visibility != D3D12_SHADER_VISIBILITY_ALL && next->visibility != D3D12_SHADER_VISIBILITY_ALL
                        && range->visibility != next->visibility) continue;
                if (range->type == next->type && range->space == next->space
                        && (range->count == UINT_MAX || (UINT64)range->base + range->count > next->base))
                    return E_INVALIDARG;
                break;
            }
        }
    }
    return S_OK;
}

static void map_static_sampler(D3D11_SAMPLER_DESC *dst, const D3D12_STATIC_SAMPLER_DESC *src)
{
    dst->Filter = (D3D11_FILTER)src->Filter;
    dst->AddressU = (D3D11_TEXTURE_ADDRESS_MODE)src->AddressU;
    dst->AddressV = (D3D11_TEXTURE_ADDRESS_MODE)src->AddressV;
    dst->AddressW = (D3D11_TEXTURE_ADDRESS_MODE)src->AddressW;
    dst->MipLODBias = src->MipLODBias;
    dst->MaxAnisotropy = src->MaxAnisotropy;
    dst->ComparisonFunc = (D3D11_COMPARISON_FUNC)src->ComparisonFunc;
    memset(dst->BorderColor, 0, sizeof(dst->BorderColor));
    switch (src->BorderColor)
    {
        case D3D12_STATIC_BORDER_COLOR_OPAQUE_WHITE:
            dst->BorderColor[0] = dst->BorderColor[1] = dst->BorderColor[2] = 1.0f;
            /* fall through */
        case D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK:
            dst->BorderColor[3] = 1.0f;
            break;
        default:
            break;
    }
    dst->MinLOD = src->MinLOD;
    dst->MaxLOD = src->MaxLOD;
}

void d3d12_gl_general_root_destroy(struct d3d12_gl_general_root *root)
{
    UINT i;
    if (!root) return;
    /* A root signature whose creation failed can have counts without arrays. */
    for (i = 0; root->parameters && i < root->parameter_count; ++i) free(root->parameters[i].ranges);
    for (i = 0; root->static_samplers && i < root->static_sampler_count; ++i)
        d3d12_gl_sampler_release(root->static_samplers[i].state);
    free(root->parameters);
    free(root->static_samplers);
    free(root);
}

HRESULT d3d12_gl_general_root_create(struct d3d12_gl_device *device, const D3D12_ROOT_SIGNATURE_DESC *desc,
        struct d3d12_gl_general_root **out)
{
    struct root_range_check *checks = NULL;
    struct d3d12_gl_general_root *root;
    UINT i, j, check_count = 0, check_capacity = 0, cost = 0;
    HRESULT hr = S_OK;

    *out = NULL;
    if (desc->NumParameters > D3D12_GL_MAX_ROOT_PARAMETERS || (desc->NumParameters && !desc->pParameters)
            || (desc->NumStaticSamplers && !desc->pStaticSamplers)) return E_INVALIDARG;
    if (!(root = calloc(1, sizeof(*root)))) return E_OUTOFMEMORY;
    root->flags = desc->Flags;
    root->parameter_count = desc->NumParameters;
    root->static_sampler_count = desc->NumStaticSamplers;
    if ((root->parameter_count && !(root->parameters = calloc(root->parameter_count, sizeof(*root->parameters))))
            || (root->static_sampler_count && !(root->static_samplers = calloc(root->static_sampler_count,
            sizeof(*root->static_samplers)))))
    {
        hr = E_OUTOFMEMORY;
        goto done;
    }
    for (i = 0; i < desc->NumParameters; ++i) check_capacity += desc->pParameters[i].ParameterType
            == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE ? desc->pParameters[i].DescriptorTable.NumDescriptorRanges : 1;
    check_capacity += desc->NumStaticSamplers;
    if (check_capacity && !(checks = calloc(check_capacity, sizeof(*checks)))) { hr = E_OUTOFMEMORY; goto done; }

    for (i = 0; i < desc->NumParameters; ++i)
    {
        const D3D12_ROOT_PARAMETER *p = &desc->pParameters[i];
        struct d3d12_gl_general_parameter *parameter = &root->parameters[i];

        if (p->ShaderVisibility > D3D12_SHADER_VISIBILITY_PIXEL) { hr = E_INVALIDARG; goto done; }
        parameter->type = p->ParameterType;
        parameter->visibility = p->ShaderVisibility;
        switch (p->ParameterType)
        {
            case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE:
            {
                const D3D12_ROOT_DESCRIPTOR_TABLE *table = &p->DescriptorTable;
                BOOL unbounded = FALSE, sampler = FALSE;
                UINT64 offset = 0;

                ++cost;
                if (table->NumDescriptorRanges && !table->pDescriptorRanges) { hr = E_INVALIDARG; goto done; }
                if (table->NumDescriptorRanges && !(parameter->ranges = calloc(table->NumDescriptorRanges,
                        sizeof(*parameter->ranges)))) { hr = E_OUTOFMEMORY; goto done; }
                parameter->range_count = table->NumDescriptorRanges;
                for (j = 0; j < table->NumDescriptorRanges; ++j)
                {
                    const D3D12_DESCRIPTOR_RANGE *r = &table->pDescriptorRanges[j];
                    struct d3d12_gl_general_range *range = &parameter->ranges[j];

                    if (r->RangeType > D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER || !r->NumDescriptors)
                    { hr = E_INVALIDARG; goto done; }
                    if (j && sampler != (r->RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER))
                    { hr = E_INVALIDARG; goto done; }
                    sampler = r->RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
                    if (r->NumDescriptors != UINT_MAX && (UINT64)r->BaseShaderRegister + r->NumDescriptors > UINT_MAX + 1ull)
                    { hr = E_INVALIDARG; goto done; }
                    if (r->OffsetInDescriptorsFromTableStart == D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND)
                    {
                        if (unbounded) { hr = E_INVALIDARG; goto done; }
                    }
                    else offset = r->OffsetInDescriptorsFromTableStart;
                    if (r->NumDescriptors != UINT_MAX && offset + r->NumDescriptors > UINT_MAX + 1ull)
                    { hr = E_INVALIDARG; goto done; }
                    range->type = r->RangeType;
                    range->space = r->RegisterSpace;
                    range->base = r->BaseShaderRegister;
                    range->count = r->NumDescriptors;
                    range->offset = offset;
                    if (r->NumDescriptors == UINT_MAX) unbounded = TRUE;
                    else offset += r->NumDescriptors;
                    checks[check_count].type = r->RangeType;
                    checks[check_count].space = r->RegisterSpace;
                    checks[check_count].base = r->BaseShaderRegister;
                    checks[check_count].count = r->NumDescriptors;
                    checks[check_count++].visibility = p->ShaderVisibility;
                }
                break;
            }
            case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS:
                cost += p->Constants.Num32BitValues;
                parameter->reg = p->Constants.ShaderRegister;
                parameter->space = p->Constants.RegisterSpace;
                parameter->constant_count = p->Constants.Num32BitValues;
                checks[check_count].type = D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
                goto root_register;
            case D3D12_ROOT_PARAMETER_TYPE_CBV:
            case D3D12_ROOT_PARAMETER_TYPE_SRV:
            case D3D12_ROOT_PARAMETER_TYPE_UAV:
                cost += 2;
                parameter->reg = p->Descriptor.ShaderRegister;
                parameter->space = p->Descriptor.RegisterSpace;
                checks[check_count].type = p->ParameterType == D3D12_ROOT_PARAMETER_TYPE_CBV ? D3D12_DESCRIPTOR_RANGE_TYPE_CBV
                        : p->ParameterType == D3D12_ROOT_PARAMETER_TYPE_SRV ? D3D12_DESCRIPTOR_RANGE_TYPE_SRV
                        : D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
            root_register:
                checks[check_count].space = parameter->space;
                checks[check_count].base = parameter->reg;
                checks[check_count].count = 1;
                checks[check_count++].visibility = p->ShaderVisibility;
                break;
            default:
                hr = E_INVALIDARG;
                goto done;
        }
    }
    if (cost > D3D12_MAX_ROOT_COST) { hr = E_INVALIDARG; goto done; }

    for (i = 0; i < desc->NumStaticSamplers; ++i)
    {
        const D3D12_STATIC_SAMPLER_DESC *s = &desc->pStaticSamplers[i];
        D3D11_SAMPLER_DESC sampler_desc;

        if (s->ShaderVisibility > D3D12_SHADER_VISIBILITY_PIXEL) { hr = E_INVALIDARG; goto done; }
        root->static_samplers[i].reg = s->ShaderRegister;
        root->static_samplers[i].space = s->RegisterSpace;
        root->static_samplers[i].visibility = s->ShaderVisibility;
        map_static_sampler(&sampler_desc, s);
        if (FAILED(hr = d3d12_gl_sampler_create(device, &sampler_desc, &root->static_samplers[i].state))) goto done;
        checks[check_count].type = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
        checks[check_count].space = s->RegisterSpace;
        checks[check_count].base = s->ShaderRegister;
        checks[check_count].count = 1;
        checks[check_count++].visibility = s->ShaderVisibility;
    }
    hr = root_ranges_validate(checks, check_count);

done:
    free(checks);
    if (FAILED(hr)) d3d12_gl_general_root_destroy(root);
    else *out = root;
    return hr;
}

/* Shader translation. */

static D3D12_DESCRIPTOR_RANGE_TYPE descriptor_class(enum vkd3d_shader_descriptor_type type)
{
    switch (type)
    {
        case VKD3D_SHADER_DESCRIPTOR_TYPE_SRV: return D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        case VKD3D_SHADER_DESCRIPTOR_TYPE_UAV: return D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        case VKD3D_SHADER_DESCRIPTOR_TYPE_CBV: return D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
        default: return D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
    }
}

/* Finds where the descriptor in register "reg" of "space" comes from for the stage. */
HRESULT d3d12_gl_general_find_source(const struct d3d12_gl_general_root *root, enum d3d12_gl_stage stage,
        D3D12_DESCRIPTOR_RANGE_TYPE type, UINT space, UINT reg, struct d3d12_gl_general_binding *binding)
{
    UINT i, j;

    for (i = 0; i < root->parameter_count; ++i)
    {
        const struct d3d12_gl_general_parameter *p = &root->parameters[i];

        if (!visible(p->visibility, stage)) continue;
        switch (p->type)
        {
            case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE:
                for (j = 0; j < p->range_count; ++j)
                {
                    const struct d3d12_gl_general_range *r = &p->ranges[j];
                    if (r->type != type || r->space != space || reg < r->base
                            || (r->count != UINT_MAX && reg - r->base >= r->count)) continue;
                    binding->source = D3D12_GL_SOURCE_TABLE;
                    binding->parameter = i;
                    binding->offset = r->offset + (reg - r->base);
                    return S_OK;
                }
                break;
            case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS:
                if (type != D3D12_DESCRIPTOR_RANGE_TYPE_CBV || p->space != space || p->reg != reg) break;
                binding->source = D3D12_GL_SOURCE_ROOT_CONSTANTS;
                binding->parameter = i;
                binding->size = (p->constant_count * 4 + 15) & ~15u;
                return S_OK;
            case D3D12_ROOT_PARAMETER_TYPE_CBV:
            case D3D12_ROOT_PARAMETER_TYPE_SRV:
            case D3D12_ROOT_PARAMETER_TYPE_UAV:
                if (p->space != space || p->reg != reg) break;
                if (p->type == D3D12_ROOT_PARAMETER_TYPE_CBV && type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV)
                    binding->source = D3D12_GL_SOURCE_ROOT_CBV;
                else if (p->type == D3D12_ROOT_PARAMETER_TYPE_SRV && type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV)
                    binding->source = D3D12_GL_SOURCE_ROOT_SRV;
                else if (p->type == D3D12_ROOT_PARAMETER_TYPE_UAV && type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV)
                    binding->source = D3D12_GL_SOURCE_ROOT_UAV;
                else break;
                binding->parameter = i;
                return S_OK;
            default:
                break;
        }
    }
    if (type == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER)
    {
        for (i = 0; i < root->static_sampler_count; ++i)
        {
            if (!visible(root->static_samplers[i].visibility, stage) || root->static_samplers[i].space != space
                    || root->static_samplers[i].reg != reg) continue;
            binding->source = D3D12_GL_SOURCE_STATIC_SAMPLER;
            binding->parameter = i;
            return S_OK;
        }
    }
    WARN("Stage %u uses %u register %u, space %u, which the root signature does not provide.\n", stage, type, reg, space);
    return E_INVALIDARG;
}

static UINT tpf_word(const struct vkd3d_shader_code *code, SIZE_T index)
{
    UINT value;
    memcpy(&value, (const BYTE *)code->code + index * 4, 4);
    return value;
}

/* Reads the constant-buffer sizes and structure strides of a shader model 5.0 program (the SHDR or SHEX
 * chunk of a DXBC container). */
static void scan_declarations(const struct vkd3d_shader_code *dxbc, UINT cb_size[GENERAL_CB_SLOTS],
        UINT srv_stride[GENERAL_SRV_SLOTS], UINT uav_stride[GENERAL_UAV_SLOTS])
{
    struct vkd3d_shader_code code;
    UINT chunk_count, i, offset, tag, size, count, cursor, token, opcode, length, operand, reg;

    if (dxbc->size < 32) return;
    chunk_count = tpf_word(dxbc, 7);
    for (i = 0; i < chunk_count && 32 + i * 4 + 4 <= dxbc->size; ++i)
    {
        offset = tpf_word(dxbc, 8 + i);
        if (offset + 8 > dxbc->size) return;
        tag = tpf_word(dxbc, offset / 4);
        size = tpf_word(dxbc, offset / 4 + 1);
        if (tag != TAG('S','H','D','R') && tag != TAG('S','H','E','X')) continue;
        if (offset + 8 + size > dxbc->size || size < 8) return;
        code.code = (const BYTE *)dxbc->code + offset + 8;
        code.size = size;
        count = min(tpf_word(&code, 1), size / 4);
        for (cursor = 2; cursor < count; cursor += length)
        {
            token = tpf_word(&code, cursor);
            opcode = token & 0x7ff;
            length = (token >> 24) & 0x7f;
            if (opcode == 0x35 && cursor + 1 < count) length = tpf_word(&code, cursor + 1);
            if (!length || length > count - cursor) return;
            if (length < 3) continue;
            operand = cursor + 1;
            if (tpf_word(&code, operand) & 0x80000000) ++operand;
            if (operand + 2 >= cursor + length) continue;
            reg = tpf_word(&code, operand + 1);
            switch (opcode)
            {
                case 0x59: /* dcl_constantbuffer */
                    if (reg < GENERAL_CB_SLOTS) cb_size[reg] = tpf_word(&code, operand + 2) * 16;
                    break;
                case 0xa2: /* dcl_resource_structured */
                    if (reg < GENERAL_SRV_SLOTS) srv_stride[reg] = tpf_word(&code, operand + 2);
                    break;
                case 0x9e: /* dcl_uav_structured */
                    if (reg < GENERAL_UAV_SLOTS) uav_stride[reg] = tpf_word(&code, operand + 2);
                    break;
            }
        }
    }
}

/* The vertices of each primitive a geometry shader (output topology) or hull shader (tessellator output
 * primitive) produces, or 0 when the shader declares neither. */
static UINT scan_output_vertices(const struct vkd3d_shader_code *dxbc)
{
    struct vkd3d_shader_code code;
    UINT chunk_count, i, offset, tag, size, count, cursor, token, opcode, length, value;

    if (dxbc->size < 32) return 0;
    chunk_count = tpf_word(dxbc, 7);
    for (i = 0; i < chunk_count && 32 + i * 4 + 4 <= dxbc->size; ++i)
    {
        offset = tpf_word(dxbc, 8 + i);
        if (offset + 8 > dxbc->size) return 0;
        tag = tpf_word(dxbc, offset / 4);
        size = tpf_word(dxbc, offset / 4 + 1);
        if (tag != TAG('S','H','D','R') && tag != TAG('S','H','E','X')) continue;
        if (offset + 8 + size > dxbc->size || size < 8) return 0;
        code.code = (const BYTE *)dxbc->code + offset + 8;
        code.size = size;
        count = min(tpf_word(&code, 1), size / 4);
        for (cursor = 2; cursor < count; cursor += length)
        {
            token = tpf_word(&code, cursor);
            opcode = token & 0x7ff;
            length = (token >> 24) & 0x7f;
            if (opcode == 0x35 && cursor + 1 < count) length = tpf_word(&code, cursor + 1);
            if (!length || length > count - cursor) return 0;
            value = (token >> 11) & 0x3f;
            if (opcode == 0x5c) /* dcl_outputtopology: point list 1, line strip 3, triangle strip 5 */
                return value == 1 ? 1 : value == 3 ? 2 : 3;
            if (opcode == 0x97) /* dcl_tessellator_output_primitive: point 1, line 2, triangles 3, 4 */
                return (value & 0xf) == 1 ? 1 : (value & 0xf) == 2 ? 2 : 3;
        }
    }
    return 0;
}

static BOOL dxbc_has_chunk(const D3D12_SHADER_BYTECODE *code, UINT tag)
{
    const BYTE *data = code->pShaderBytecode;
    UINT count, i, offset, value;

    if (code->BytecodeLength < 32 || memcmp(data, "DXBC", 4)) return FALSE;
    memcpy(&count, data + 28, 4);
    for (i = 0; i < count && 32 + i * 4 + 4 <= code->BytecodeLength; ++i)
    {
        memcpy(&offset, data + 32 + i * 4, 4);
        if (offset + 4 > code->BytecodeLength) return FALSE;
        memcpy(&value, data + offset, 4);
        if (value == tag) return TRUE;
    }
    return FALSE;
}

static void stage_cleanup(struct d3d12_gl_general_stage *stage)
{
    UINT i;
    if (stage->shader) wined3d_shader_decref(stage->shader);
    for (i = 0; i < ARRAY_SIZE(stage->constant_buffers); ++i)
    {
        d3d12_gl_buffer_release(stage->constant_buffers[i]);
        free(stage->constant_shadow[i]);
    }
    d3d12_gl_buffer_release(stage->offset_buffer);
    for (i = 0; i < stage->binding_count; ++i) free(stage->bindings[i].segments);
    free(stage->bindings);
    memset(stage, 0, sizeof(*stage));
}

/* Which descriptor array indices have slots. */
enum index_mode
{
    INDEX_INPUTS,    /* those of literals, constant buffers, vertex and instance data */
    INDEX_CONSTANTS, /* those of literals and constant buffers */
    INDEX_ELEMENTS,  /* none */
};

/* The scan of one stage, for the pipeline's index plan, and what the stages after it and the choice of a mode need. */
struct stage_index
{
    enum index_mode mode;
    const D3D12_INPUT_LAYOUT_DESC *layout; /* the vertex shader's */
    const struct vkd3d_shader_descriptor_index_info *vs; /* the pixel shader's inputs */
    UINT window_limit; /* the largest window, 1 for none */
    struct vkd3d_shader_descriptor_index_info info;
    struct vkd3d_shader_scan_signature_info signatures;
    /* An array has a register for each of its elements; not all of them have one; the registers such arrays have. */
    BOOL elements, truncated;
    UINT element_count;
    /* Another mode may do better than more elements than a stage has texture units. */
    BOOL refuse;
};

static void stage_index_cleanup(struct stage_index *index)
{
    vkd3d_shader_free_descriptor_index_info(&index->info);
    vkd3d_shader_free_scan_signature_info(&index->signatures);
    memset(&index->signatures, 0, sizeof(index->signatures));
}

/* Where the elements of a descriptor array come from: each root signature range has a run of them. */
static HRESULT array_segments(const struct d3d12_gl_general_root *root, enum d3d12_gl_stage stage,
        const struct vkd3d_shader_descriptor_info *d, struct d3d12_gl_general_binding *binding)
{
    D3D12_DESCRIPTOR_RANGE_TYPE type = binding->type;
    UINT64 end = d->count == ~0u ? 0x100000000ull : (UINT64)d->register_index + d->count, reg, next;
    struct d3d12_gl_general_binding source;
    struct d3d12_gl_general_segment *segment;
    UINT i, j, capacity = 0;

    binding->base = d->register_index;
    binding->count = d->count;
    binding->resource_type = d->resource_type;
    for (i = 0; i < root->parameter_count; ++i) capacity += max(1, root->parameters[i].range_count);
    capacity += root->static_sampler_count;
    if (!(binding->segments = calloc(max(1, capacity), sizeof(*binding->segments)))) return E_OUTOFMEMORY;
    for (reg = d->register_index; reg < end; reg = next)
    {
        memset(&source, 0, sizeof(source));
        if (FAILED(d3d12_gl_general_find_source(root, stage, type, d->register_space, reg, &source)))
        {
            /* The next register that something has. */
            next = end;
            for (i = 0; i < root->parameter_count; ++i)
            {
                const struct d3d12_gl_general_parameter *p = &root->parameters[i];

                if (p->type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE)
                {
                    if (p->space == d->register_space && p->reg > reg) next = min(next, p->reg);
                    continue;
                }
                for (j = 0; j < p->range_count; ++j)
                    if (p->ranges[j].space == d->register_space && p->ranges[j].base > reg)
                        next = min(next, p->ranges[j].base);
            }
            for (i = 0; i < root->static_sampler_count; ++i)
                if (root->static_samplers[i].space == d->register_space && root->static_samplers[i].reg > reg)
                    next = min(next, root->static_samplers[i].reg);
            continue;
        }
        next = reg + 1;
        if (source.source == D3D12_GL_SOURCE_TABLE)
        {
            const struct d3d12_gl_general_parameter *p = &root->parameters[source.parameter];

            for (j = 0; j < p->range_count; ++j)
            {
                const struct d3d12_gl_general_range *range = &p->ranges[j];

                if (range->type != type || range->space != d->register_space || reg < range->base
                        || (range->count != UINT_MAX && reg - range->base >= range->count)) continue;
                next = range->count == UINT_MAX ? end : min(end, (UINT64)range->base + range->count);
                break;
            }
        }
        if (binding->segment_count == capacity) return E_INVALIDARG;
        segment = &binding->segments[binding->segment_count++];
        segment->first = reg - d->register_index;
        segment->count = min(next - reg, 0xffffffffu);
        segment->source = source.source;
        segment->parameter = source.parameter;
        segment->offset = source.offset;
    }
    if (binding->segment_count) return S_OK;
    WARN("Stage %u uses an array of type %u at register %u, space %u, which the root signature does not provide.\n",
            stage, type, d->register_index, d->register_space);
    return E_INVALIDARG;
}

/* Scans a shader. The vertex shader's inputs that d3d12_gl_index_plan_create() can't give values, and the pixel shader's that the
 * vertex shader's report doesn't have, are no part of any index. */
static HRESULT scan_stage(enum d3d12_gl_stage stage, struct vkd3d_shader_compile_info *info, struct stage_index *index,
        struct vkd3d_shader_scan_descriptor_info *descriptors)
{
    UINT i, pass, missing;
    UINT8 masks[32];
    char *messages;
    int ret;

    memset(&index->info, 0, sizeof(index->info));
    index->info.type = VKD3D_SHADER_STRUCTURE_TYPE_DESCRIPTOR_INDEX_INFO;
    index->info.next = descriptors;
    memset(&index->signatures, 0, sizeof(index->signatures));
    index->signatures.type = VKD3D_SHADER_STRUCTURE_TYPE_SCAN_SIGNATURE_INFO;
    index->signatures.next = &index->info;
    if (index->mode == INDEX_INPUTS && (stage == D3D12_GL_STAGE_VS || stage == D3D12_GL_STAGE_PS))
    {
        index->info.flags = VKD3D_SHADER_DESCRIPTOR_INDEX_INPUTS | VKD3D_SHADER_DESCRIPTOR_INDEX_INPUT_MASKS;
        if (stage == D3D12_GL_STAGE_VS)
        {
            index->info.flags |= VKD3D_SHADER_DESCRIPTOR_INDEX_OUTPUTS;
            memset(index->info.input_masks, 0xf, sizeof(index->info.input_masks));
        }
        for (i = 0; stage == D3D12_GL_STAGE_PS && index->vs && i < index->vs->output_count; ++i)
            if (index->vs->outputs[i].io.register_index < ARRAY_SIZE(index->info.input_masks))
                index->info.input_masks[index->vs->outputs[i].io.register_index] |= 1u << index->vs->outputs[i].io.component;
    }
    info->next = index->mode == INDEX_ELEMENTS ? (void *)descriptors : (void *)&index->signatures;
    for (pass = 0; pass < 2; ++pass)
    {
        messages = NULL;
        ret = vkd3d_shader_scan(info, &messages);
        if (ret < 0) WARN("Stage %u: scan failed, ret %d: %s\n", stage, ret, debugstr_a(messages));
        vkd3d_shader_free_messages(messages);
        if (ret < 0) return E_INVALIDARG;
        if (pass || stage != D3D12_GL_STAGE_VS || index->mode != INDEX_INPUTS) return S_OK;
        d3d12_gl_index_input_masks(&index->signatures.input, index->layout, masks);
        for (i = 0, missing = 0; i < index->info.node_count; ++i)
        {
            const struct vkd3d_shader_index_node *node = &index->info.nodes[i];
            if (node->op == VKD3D_SHADER_INDEX_OP_INPUT && (node->u.io.register_index >= ARRAY_SIZE(masks)
                    || !(masks[node->u.io.register_index] & (1u << node->u.io.component)))) ++missing;
        }
        if (!missing) return S_OK;
        TRACE("Stage %u: the index reports use %u inputs without known data.\n", stage, missing);
        memcpy(index->info.input_masks, masks, sizeof(masks));
        stage_index_cleanup(index);
        index->signatures.type = VKD3D_SHADER_STRUCTURE_TYPE_SCAN_SIGNATURE_INFO;
        index->signatures.next = &index->info;
        vkd3d_shader_free_scan_descriptor_info(descriptors);
        descriptors->descriptors = NULL;
        descriptors->descriptor_count = 0;
    }
    return S_OK;
}

/* The largest window: 8, or what WINESKIN_D3D12_INDEX_WINDOW says, 1 for none. */
static UINT window_limit(void)
{
    static LONG limit;
    char value[8];

    if (!limit)
        limit = GetEnvironmentVariableA("WINESKIN_D3D12_INDEX_WINDOW", value, sizeof(value)) == 1
                && *value >= '1' && *value <= '0' + D3D12_GL_INDEX_WINDOW ? *value - '0' : D3D12_GL_INDEX_WINDOW;
    return limit;
}

/* Whether the value of an index can differ inside a draw. "vs" has the pixel shader's inputs. */
static BOOL index_node_varies(const struct vkd3d_shader_descriptor_index_info *info,
        const struct vkd3d_shader_descriptor_index_info *vs, BOOL pixel, UINT node)
{
    const struct vkd3d_shader_index_node *n = &info->nodes[node];
    UINT i;

    if (!(n->flags & VKD3D_SHADER_INDEX_NODE_FLAG_INPUTS)) return FALSE;
    if (n->op == VKD3D_SHADER_INDEX_OP_INPUT && pixel)
    {
        for (i = 0; vs && i < vs->output_count; ++i)
            if (vs->outputs[i].io.register_index == n->u.io.register_index
                    && vs->outputs[i].io.component == n->u.io.component)
                return index_node_varies(vs, NULL, FALSE, vs->outputs[i].node);
        return TRUE;
    }
    if (n->op == VKD3D_SHADER_INDEX_OP_INPUT || n->op == VKD3D_SHADER_INDEX_OP_INSTANCE_ID
            || n->op == VKD3D_SHADER_INDEX_OP_VERTEX_ID) return TRUE;
    for (i = 0; i < d3d12_gl_index_operand_count(n->op); ++i)
        if (index_node_varies(info, vs, pixel, n->u.operands[i])) return TRUE;
    return FALSE;
}

struct window_group
{
    UINT node, window, slots[4];
};

static UINT group_window(const struct window_group *groups, UINT group)
{
    return group == ~0u ? 1 : groups[group].window;
}

/* The texture units and registers that windows take, in "over" those of which there are too many. */
static BOOL windows_fit(const struct window_group *groups, UINT group_count, const UINT fixed[4], const UINT limits[4],
        const UINT (*pairs)[2], UINT pair_count, BOOL over[5])
{
    UINT i, type, count;
    BOOL fit = TRUE;

    for (i = 0, count = 0; i < pair_count; ++i)
        count += pairs[i][0] == pairs[i][1] ? group_window(groups, pairs[i][0])
                : group_window(groups, pairs[i][0]) * group_window(groups, pairs[i][1]);
    over[4] = count > GENERAL_TEXTURE_UNITS;
    for (type = 0; type < 4; ++type)
    {
        for (i = 0, count = fixed[type]; i < group_count; ++i) count += groups[i].slots[type] * groups[i].window;
        over[type] = count > limits[type];
    }
    for (i = 0; i < 5; ++i) fit &= !over[i];
    return fit;
}

/* Gives the slots whose index varies inside a draw as many registers as the stage has room for, all slots of one
 * expression the same number. "code" is the translation with one register for each slot. Returns whether a slot has
 * more. */
static BOOL choose_windows(enum d3d12_gl_stage stage, struct stage_index *index, const struct vkd3d_shader_code *code,
        const UINT next_slot[4], const UINT slot_limit[4])
{
    struct vkd3d_shader_scan_combined_resource_sampler_info combined = {VKD3D_SHADER_STRUCTURE_TYPE_SCAN_COMBINED_RESOURCE_SAMPLER_INFO};
    struct vkd3d_shader_compile_info info = {VKD3D_SHADER_STRUCTURE_TYPE_COMPILE_INFO};
    UINT i, j, g, type, group_count = 0, pair_count, fixed[4], limits[4], (*pairs)[2], best, key = 4;
    struct window_group groups[GENERAL_INDEX_GROUPS];
    BOOL any = FALSE, over[5];

    if (index->window_limit <= 1 || index->mode != INDEX_INPUTS || (stage != D3D12_GL_STAGE_VS && stage != D3D12_GL_STAGE_PS)
            || next_slot[D3D12_DESCRIPTOR_RANGE_TYPE_CBV] >= GENERAL_CB_SLOTS) return FALSE;
    memset(groups, 0, sizeof(groups));
    memcpy(fixed, next_slot, sizeof(fixed));
    memcpy(limits, slot_limit, sizeof(limits));
    /* One constant buffer has the keys. */
    --limits[D3D12_DESCRIPTOR_RANGE_TYPE_CBV];
    for (i = 0; i < index->info.slot_count; ++i)
    {
        const struct vkd3d_shader_descriptor_index_slot *slot = &index->info.slots[i];

        for (j = 0; j < i; ++j) if (index->info.slots[j].node == slot->node) break;
        if (j < i || group_count == ARRAY_SIZE(groups)
                || !index_node_varies(&index->info, index->vs, stage == D3D12_GL_STAGE_PS, slot->node)) continue;
        for (j = i; j < index->info.slot_count; ++j)
            if (index->info.slots[j].node == slot->node
                    && !(index->info.slots[j].flags & VKD3D_SHADER_DESCRIPTOR_INDEX_SLOT_FLAG_WINDOW)) break;
        if (j < index->info.slot_count) continue;
        groups[group_count].node = slot->node;
        groups[group_count++].window = index->window_limit;
    }
    if (!group_count) return FALSE;
    for (i = 0; i < index->info.slot_count; ++i)
        for (g = 0; g < group_count; ++g)
        {
            if (groups[g].node != index->info.slots[i].node) continue;
            type = descriptor_class(index->info.slots[i].descriptor.type);
            ++groups[g].slots[type];
            --fixed[type];
        }

    /* The pairs of textures and samplers, by the groups of both. */
    info.source = *code;
    info.source_type = VKD3D_SHADER_SOURCE_DXBC_TPF;
    info.target_type = VKD3D_SHADER_TARGET_DXBC_TPF;
    info.next = &combined;
    if (vkd3d_shader_scan(&info, NULL) < 0) return FALSE;
    pair_count = combined.combined_sampler_count;
    if (!(pairs = malloc(max(pair_count, 1) * sizeof(*pairs))))
    {
        vkd3d_shader_free_scan_combined_resource_sampler_info(&combined);
        return FALSE;
    }
    for (i = 0; i < pair_count; ++i)
    {
        pairs[i][0] = pairs[i][1] = ~0u;
        for (j = 0; j < index->info.slot_count; ++j)
            for (g = 0; g < group_count; ++g)
            {
                const struct vkd3d_shader_descriptor_index_slot *slot = &index->info.slots[j];

                if (groups[g].node != slot->node) continue;
                type = descriptor_class(slot->descriptor.type);
                if (type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV && slot->slot == combined.combined_samplers[i].resource_index)
                    pairs[i][0] = g;
                if (type == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER && slot->slot == combined.combined_samplers[i].sampler_index)
                    pairs[i][1] = g;
            }
        /* A buffer or a load has no sampler, and takes as many units as it has registers. */
        if (combined.combined_samplers[i].sampler_index == VKD3D_SHADER_DUMMY_SAMPLER_INDEX) pairs[i][1] = ~0u;
    }
    vkd3d_shader_free_scan_combined_resource_sampler_info(&combined);

    /* The largest windows become smaller first. */
    while (!windows_fit(groups, group_count, fixed, limits, pairs, pair_count, over))
    {
        for (g = 0, best = ~0u; g < group_count; ++g)
        {
            BOOL part = FALSE;

            for (type = 0; type < 4; ++type) part |= over[type] && groups[g].slots[type];
            for (i = 0; i < pair_count && over[4]; ++i) part |= pairs[i][0] == g || pairs[i][1] == g;
            if (part && groups[g].window > 1 && (best == ~0u || groups[g].window > groups[best].window)) best = g;
        }
        if (best == ~0u) break;
        --groups[best].window;
    }
    free(pairs);

    for (g = 0; g < group_count; ++g)
    {
        if (groups[g].window == 1) continue;
        any = TRUE;
        TRACE("Stage %u: the index of node %u has a window of %u registers for %u textures and buffers, %u samplers and %u "
                "constant buffers.\n", stage, groups[g].node, groups[g].window, groups[g].slots[D3D12_DESCRIPTOR_RANGE_TYPE_SRV],
                groups[g].slots[D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER], groups[g].slots[D3D12_DESCRIPTOR_RANGE_TYPE_CBV]);
        for (i = 0; i < index->info.slot_count; ++i)
        {
            if (index->info.slots[i].node != groups[g].node) continue;
            index->info.slots[i].window = groups[g].window;
            index->info.slots[i].key = key;
        }
        key += (groups[g].window + 3) & ~3u;
    }
    return any;
}

/* Gives the registers of a scanned shader their slots, records the bindings and translates it. "next_slot" has the first free
 * slots. */
static HRESULT translate_registers(const struct d3d12_gl_general_root *root, enum d3d12_gl_stage stage,
        struct vkd3d_shader_compile_info *info, const struct vkd3d_shader_scan_descriptor_info *descriptors,
        const UINT slot_limit[4], UINT next_slot[4], struct d3d12_gl_general_stage *out, struct vkd3d_shader_code *translated,
        struct stage_index *index)
{
    struct vkd3d_shader_system_value_offset_info offset_info = {VKD3D_SHADER_STRUCTURE_TYPE_SYSTEM_VALUE_OFFSET_INFO};
    struct vkd3d_shader_interface_info interface_info = {VKD3D_SHADER_STRUCTURE_TYPE_INTERFACE_INFO};
    UINT srv_stride[GENERAL_SRV_SLOTS] = {0}, uav_stride[GENERAL_UAV_SLOTS] = {0};
    struct vkd3d_shader_resource_binding *bindings = NULL;
    UINT i, j, count, binding_count = 0;
    char *messages = NULL;
    HRESULT hr = S_OK;
    int ret;

    memset(translated, 0, sizeof(*translated));
    index->elements = index->truncated = FALSE;
    index->element_count = 0;
    if (descriptors->descriptor_count && !(bindings = calloc(descriptors->descriptor_count, sizeof(*bindings))))
    { hr = E_OUTOFMEMORY; goto done; }
    for (i = 0, count = index->info.slot_count; i < descriptors->descriptor_count; ++i)
    {
        UINT n = descriptors->descriptors[i].count;
        if (descriptors->descriptors[i].flags & VKD3D_SHADER_DESCRIPTOR_INFO_FLAG_INDEX_SLOTS) continue;
        count += n == ~0u ? GENERAL_SRV_SLOTS : min(n, GENERAL_SRV_SLOTS);
    }
    if (count && !(out->bindings = calloc(count, sizeof(*out->bindings)))) { hr = E_OUTOFMEMORY; goto done; }

    for (i = 0; i < descriptors->descriptor_count; ++i)
    {
        const struct vkd3d_shader_descriptor_info *d = &descriptors->descriptors[i];
        D3D12_DESCRIPTOR_RANGE_TYPE type = descriptor_class(d->type);
        UINT n = d->count, first_slot = next_slot[type];

        if (d->flags & VKD3D_SHADER_DESCRIPTOR_INFO_FLAG_INDEX_SLOTS) continue;
        if (n == ~0u)
        {
            /* An unbounded array reaches the registers the root signature provides from its first one on,
             * within the slots its stage has left. */
            struct d3d12_gl_general_binding probe;
            UINT limit = slot_limit[type] - next_slot[type];
            for (n = 0; n < limit; ++n)
            {
                memset(&probe, 0, sizeof(probe));
                if (FAILED(d3d12_gl_general_find_source(root, stage, type, d->register_space, d->register_index + n, &probe)))
                    break;
            }
            if (n == limit && SUCCEEDED(d3d12_gl_general_find_source(root, stage, type, d->register_space,
                    d->register_index + n, &probe))) index->truncated = TRUE;
            if (!n) n = 1;
            TRACE("Stage %u: unbounded %u array at register %u, space %u, has %u descriptors.\n",
                    stage, type, d->register_index, d->register_space, n);
        }
        if (!n || n > slot_limit[type] - next_slot[type])
        {
            WARN("Stage %u: %u descriptors of type %u exceed the %u wined3d slots.\n", stage, n, type, slot_limit[type]);
            hr = E_NOTIMPL;
            goto done;
        }
        if (d->count != 1)
        {
            index->elements = TRUE;
            if (type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV) index->element_count += n;
            if (index->refuse && (index->truncated || index->element_count > GENERAL_TEXTURE_UNITS)) { hr = E_NOTIMPL; goto done; }
        }
        for (j = 0; j < n; ++j)
        {
            struct d3d12_gl_general_binding *binding = &out->bindings[out->binding_count];
            memset(binding, 0, sizeof(*binding));
            binding->type = type;
            binding->slot = first_slot + j;
            binding->counter = !!(d->flags & VKD3D_SHADER_DESCRIPTOR_INFO_FLAG_UAV_COUNTER);
            if (FAILED(hr = d3d12_gl_general_find_source(root, stage, type, d->register_space, d->register_index + j, binding)))
            {
                /* Elements of an array past the root signature's range are never read. */
                if (j && d->count != 1) { hr = S_OK; binding->source = D3D12_GL_SOURCE_NONE; }
                else goto done;
            }
            ++out->binding_count;
        }
        next_slot[type] += n;
        bindings[binding_count].type = d->type;
        bindings[binding_count].register_space = d->register_space;
        bindings[binding_count].register_index = d->register_index;
        bindings[binding_count].shader_visibility = VKD3D_SHADER_VISIBILITY_ALL;
        bindings[binding_count].binding.binding = first_slot;
        bindings[binding_count].binding.count = n;
        ++binding_count;
    }

    /* The slots of known indices. One with a literal index is the binding of that descriptor. */
    for (i = 0; i < index->info.slot_count; ++i)
    {
        struct vkd3d_shader_descriptor_index_slot *slot = &index->info.slots[i];
        const struct vkd3d_shader_index_node *node = &index->info.nodes[slot->node];
        struct d3d12_gl_general_binding *binding = &out->bindings[out->binding_count];
        D3D12_DESCRIPTOR_RANGE_TYPE type = descriptor_class(slot->descriptor.type);

        if (slot->window > slot_limit[type] - min(next_slot[type], slot_limit[type]))
        {
            WARN("Stage %u: the slots of descriptor array indices of type %u exceed the %u wined3d slots.\n",
                    stage, type, slot_limit[type]);
            hr = E_NOTIMPL;
            goto done;
        }
        memset(binding, 0, sizeof(*binding));
        binding->type = type;
        binding->slot = slot->slot = next_slot[type];
        next_slot[type] += slot->window;
        binding->window = slot->window;
        binding->key = slot->key;
        binding->counter = !!(slot->descriptor.flags & VKD3D_SHADER_DESCRIPTOR_INFO_FLAG_UAV_COUNTER);
        ++out->binding_count;
        if (node->op == VKD3D_SHADER_INDEX_OP_LITERAL)
        {
            if (FAILED(hr = d3d12_gl_general_find_source(root, stage, type, slot->descriptor.register_space,
                    node->u.literal, binding))) goto done;
            continue;
        }
        binding->node = slot->node;
        if (FAILED(hr = array_segments(root, stage, &slot->descriptor, binding))) goto done;
    }
    out->offset_slot = next_slot[D3D12_DESCRIPTOR_RANGE_TYPE_CBV];

    interface_info.bindings = bindings;
    interface_info.binding_count = binding_count;
    info->next = &interface_info;
    if (index->mode != INDEX_ELEMENTS)
    {
        /* The compilation takes the descriptor index information alone; see struct vkd3d_shader_descriptor_index_info. */
        interface_info.next = &index->info;
        index->info.next = NULL;
    }
    if (index->mode == INDEX_INPUTS && out->offset_slot < GENERAL_CB_SLOTS)
    {
        for (i = 0; i < index->signatures.input.element_count; ++i)
            if (index->signatures.input.elements[i].sysval_semantic
                    == (stage == D3D12_GL_STAGE_VS ? VKD3D_SHADER_SV_INSTANCE_ID : VKD3D_SHADER_SV_PRIMITIVE_ID))
                out->offsets_system_value = TRUE;
        offset_info.constant_buffer = out->offset_slot;
        index->info.next = &offset_info;
        index->info.window_constant_buffer = out->offset_slot;
    }
    ret = vkd3d_shader_compile(info, translated, &messages);
    index->info.next = NULL;
    if (ret < 0)
    {
        WARN("Stage %u: translation failed, ret %d: %s\n", stage, ret, debugstr_a(messages));
        hr = ret == VKD3D_ERROR_NOT_IMPLEMENTED ? E_NOTIMPL : ret == VKD3D_ERROR_OUT_OF_MEMORY ? E_OUTOFMEMORY : E_INVALIDARG;
        goto done;
    }
    if (messages && *messages) TRACE("Stage %u: %s\n", stage, debugstr_a(messages));

    scan_declarations(translated, out->cb_size, srv_stride, uav_stride);
    for (i = 0; i < out->binding_count; ++i)
    {
        struct d3d12_gl_general_binding *binding = &out->bindings[i];
        if (binding->type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV) binding->stride = srv_stride[binding->slot];
        else if (binding->type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV) binding->stride = uav_stride[binding->slot];
        else if (binding->type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV && !binding->size)
            binding->size = out->cb_size[binding->slot] ? out->cb_size[binding->slot] : D3D11_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16;
    }

done:
    vkd3d_shader_free_messages(messages);
    free(bindings);
    if (FAILED(hr)) vkd3d_shader_free_shader_code(translated);
    return hr;
}

static void stage_bindings_cleanup(struct d3d12_gl_general_stage *stage)
{
    UINT i;

    for (i = 0; i < stage->binding_count; ++i) free(stage->bindings[i].segments);
    free(stage->bindings);
    stage->bindings = NULL;
    stage->binding_count = 0;
    memset(stage->cb_size, 0, sizeof(stage->cb_size));
}

/* Translates one stage's shader and records its bindings. The stage's UAVs take the wined3d UAV slots
 * from *uav_next up to uav_limit (pixel shaders share the slots with render targets); *uav_next gets the
 * first slot after them. */
static HRESULT translate_stage(struct d3d12_gl_device *device, const struct d3d12_gl_general_root *root,
        enum d3d12_gl_stage stage, const D3D12_SHADER_BYTECODE *bytecode, UINT *uav_next, UINT uav_limit,
        struct d3d12_gl_general_stage *out, struct vkd3d_shader_code *translated, struct stage_index *index)
{
    struct vkd3d_shader_scan_descriptor_info descriptors = {VKD3D_SHADER_STRUCTURE_TYPE_SCAN_DESCRIPTOR_INFO};
    struct vkd3d_shader_compile_info info = {VKD3D_SHADER_STRUCTURE_TYPE_COMPILE_INFO};
    UINT first_slot[4] = {0, 0, 0, 0}, next_slot[4], slot_limit[4], i;
    HRESULT hr;

    memset(translated, 0, sizeof(*translated));
    slot_limit[D3D12_DESCRIPTOR_RANGE_TYPE_SRV] = GENERAL_SRV_SLOTS;
    slot_limit[D3D12_DESCRIPTOR_RANGE_TYPE_UAV] = min(uav_limit, GENERAL_UAV_SLOTS);
    slot_limit[D3D12_DESCRIPTOR_RANGE_TYPE_CBV] = GENERAL_CB_SLOTS;
    slot_limit[D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER] = GENERAL_SAMPLER_SLOTS;
    first_slot[D3D12_DESCRIPTOR_RANGE_TYPE_UAV] = min(*uav_next, slot_limit[D3D12_DESCRIPTOR_RANGE_TYPE_UAV]);

    info.source.code = bytecode->pShaderBytecode;
    info.source.size = bytecode->BytecodeLength;
    info.source_type = dxbc_has_chunk(bytecode, TAG('D','X','I','L'))
            ? VKD3D_SHADER_SOURCE_DXBC_DXIL : VKD3D_SHADER_SOURCE_DXBC_TPF;
    info.target_type = VKD3D_SHADER_TARGET_DXBC_TPF;
    info.log_level = VKD3D_SHADER_LOG_WARNING;
    if (FAILED(hr = scan_stage(stage, &info, index, &descriptors))) return hr;

    memcpy(next_slot, first_slot, sizeof(next_slot));
    hr = translate_registers(root, stage, &info, &descriptors, slot_limit, next_slot, out, translated, index);
    if (SUCCEEDED(hr) && choose_windows(stage, index, translated, next_slot, slot_limit))
    {
        vkd3d_shader_free_shader_code(translated);
        stage_bindings_cleanup(out);
        memcpy(next_slot, first_slot, sizeof(next_slot));
        hr = translate_registers(root, stage, &info, &descriptors, slot_limit, next_slot, out, translated, index);
        if (FAILED(hr))
        {
            WARN("Stage %u: no translation with windows, hr %#lx.\n", stage, hr);
            for (i = 0; i < index->info.slot_count; ++i) index->info.slots[i].window = 1;
            stage_bindings_cleanup(out);
            memcpy(next_slot, first_slot, sizeof(next_slot));
            hr = translate_registers(root, stage, &info, &descriptors, slot_limit, next_slot, out, translated, index);
        }
    }
    vkd3d_shader_free_scan_descriptor_info(&descriptors);
    if (SUCCEEDED(hr)) *uav_next = next_slot[D3D12_DESCRIPTOR_RANGE_TYPE_UAV];
    return hr;
}

/* Whether a translated program reads no more textures and buffers than a stage of an OpenGL program can. A texture read
 * with two samplers counts twice. */
static BOOL fits_texture_units(const struct vkd3d_shader_code *code)
{
    struct vkd3d_shader_scan_combined_resource_sampler_info pairs = {VKD3D_SHADER_STRUCTURE_TYPE_SCAN_COMBINED_RESOURCE_SAMPLER_INFO};
    struct vkd3d_shader_compile_info info = {VKD3D_SHADER_STRUCTURE_TYPE_COMPILE_INFO};
    BOOL fits;

    info.source = *code;
    info.source_type = VKD3D_SHADER_SOURCE_DXBC_TPF;
    info.target_type = VKD3D_SHADER_TARGET_DXBC_TPF;
    info.next = &pairs;
    if (vkd3d_shader_scan(&info, NULL) < 0) return FALSE;
    fits = pairs.combined_sampler_count <= GENERAL_TEXTURE_UNITS;
    vkd3d_shader_free_scan_combined_resource_sampler_info(&pairs);
    return fits;
}

/* Pipelines. */

/* What a pipeline is made from, for making it with a register for each array element. The root signature belongs to the
 * pipeline object, which outlives the struct d3d12_gl_general_pipeline. */
struct gl_general_source
{
    const struct d3d12_gl_general_root *root;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC graphics;
    D3D12_COMPUTE_PIPELINE_STATE_DESC compute;
    BOOL is_compute;
};

static void bytecode_free(D3D12_SHADER_BYTECODE *code)
{
    free((void *)code->pShaderBytecode);
}

static void general_source_destroy(struct gl_general_source *source)
{
    UINT i;

    if (!source) return;
    bytecode_free(&source->graphics.VS);
    bytecode_free(&source->graphics.HS);
    bytecode_free(&source->graphics.DS);
    bytecode_free(&source->graphics.GS);
    bytecode_free(&source->graphics.PS);
    bytecode_free(&source->compute.CS);
    for (i = 0; source->graphics.InputLayout.pInputElementDescs && i < source->graphics.InputLayout.NumElements; ++i)
        free((void *)source->graphics.InputLayout.pInputElementDescs[i].SemanticName);
    free((void *)source->graphics.InputLayout.pInputElementDescs);
    free(source);
}

static BOOL bytecode_copy(D3D12_SHADER_BYTECODE *dst, const D3D12_SHADER_BYTECODE *src)
{
    void *data;

    if (!src->BytecodeLength) return TRUE;
    if (!(data = malloc(src->BytecodeLength))) return FALSE;
    memcpy(data, src->pShaderBytecode, src->BytecodeLength);
    dst->pShaderBytecode = data;
    dst->BytecodeLength = src->BytecodeLength;
    return TRUE;
}

/* Without stream output, which the copy leaves out. */
static struct gl_general_source *general_source_create(const struct d3d12_gl_general_root *root,
        const D3D12_GRAPHICS_PIPELINE_STATE_DESC *graphics, const D3D12_COMPUTE_PIPELINE_STATE_DESC *compute)
{
    struct gl_general_source *source;
    D3D12_INPUT_ELEMENT_DESC *elements = NULL;
    UINT i;

    if ((graphics && graphics->StreamOutput.NumEntries) || !(source = calloc(1, sizeof(*source)))) return NULL;
    source->root = root;
    if (compute)
    {
        source->is_compute = TRUE;
        if (bytecode_copy(&source->compute.CS, &compute->CS)) return source;
        general_source_destroy(source);
        return NULL;
    }
    source->graphics = *graphics;
    memset(&source->graphics.VS, 0, sizeof(source->graphics.VS));
    memset(&source->graphics.HS, 0, sizeof(source->graphics.HS));
    memset(&source->graphics.DS, 0, sizeof(source->graphics.DS));
    memset(&source->graphics.GS, 0, sizeof(source->graphics.GS));
    memset(&source->graphics.PS, 0, sizeof(source->graphics.PS));
    memset(&source->graphics.StreamOutput, 0, sizeof(source->graphics.StreamOutput));
    memset(&source->graphics.CachedPSO, 0, sizeof(source->graphics.CachedPSO));
    source->graphics.pRootSignature = NULL;
    source->graphics.InputLayout.pInputElementDescs = NULL;
    if (graphics->InputLayout.NumElements
            && !(elements = calloc(graphics->InputLayout.NumElements, sizeof(*elements)))) goto fail;
    source->graphics.InputLayout.pInputElementDescs = elements;
    for (i = 0; i < graphics->InputLayout.NumElements; ++i)
    {
        elements[i] = graphics->InputLayout.pInputElementDescs[i];
        elements[i].SemanticName = strdup(elements[i].SemanticName);
        if (!elements[i].SemanticName) goto fail;
    }
    if (bytecode_copy(&source->graphics.VS, &graphics->VS) && bytecode_copy(&source->graphics.HS, &graphics->HS)
            && bytecode_copy(&source->graphics.DS, &graphics->DS) && bytecode_copy(&source->graphics.GS, &graphics->GS)
            && bytecode_copy(&source->graphics.PS, &graphics->PS)) return source;
fail:
    general_source_destroy(source);
    return NULL;
}

void d3d12_gl_general_pipeline_destroy(struct d3d12_gl_general_pipeline *pipeline)
{
    UINT i;
    if (!pipeline) return;
    d3d12_gl_general_pipeline_destroy(pipeline->elements);
    d3d12_gl_general_pipeline_destroy(pipeline->narrow);
    d3d12_gl_general_pipeline_destroy(pipeline->wide);
    general_source_destroy(pipeline->source);
    d3d12_gl_index_plan_destroy(pipeline->index);
    for (i = 0; i < D3D12_GL_STAGE_COUNT; ++i) stage_cleanup(&pipeline->stages[i]);
    if (pipeline->stream_output) wined3d_shader_decref(pipeline->stream_output);
    d3d12_gl_input_layout_release(pipeline->input_layout);
    d3d12_gl_state_release(pipeline->rasterizer);
    d3d12_gl_state_release(pipeline->blend);
    d3d12_gl_state_release(pipeline->depth);
    free(pipeline);
}


static HRESULT create_constant_buffers(struct d3d12_gl_device *device, struct d3d12_gl_general_stage *stage)
{
    UINT size, i;
    HRESULT hr;

    for (i = 0; i < stage->binding_count; ++i)
    {
        const struct d3d12_gl_general_binding *binding = &stage->bindings[i];
        UINT slot;

        if (binding->type != D3D12_DESCRIPTOR_RANGE_TYPE_CBV) continue;
        size = min(binding->size, D3D11_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16);
        for (slot = binding->slot; slot < binding->slot + max(binding->window, 1); ++slot)
        {
            stage->constant_size[slot] = size;
            if (FAILED(hr = d3d12_gl_buffer_create(device, size, WINED3D_BIND_CONSTANT_BUFFER, NULL,
                    &stage->constant_buffers[slot])))
                return hr;
        }
    }
    /* The shader has the offset buffer if it declares the constant buffer after the others. */
    if (stage->offset_slot < GENERAL_CB_SLOTS && stage->cb_size[stage->offset_slot])
    {
        size = min(stage->cb_size[stage->offset_slot], sizeof(stage->offset_values));
        stage->constant_size[stage->offset_slot] = size;
        if (FAILED(hr = d3d12_gl_buffer_create(device, size, WINED3D_BIND_CONSTANT_BUFFER, stage->offset_values,
                &stage->offset_buffer)))
            return hr;
    }
    return S_OK;
}

static void pipeline_stages_cleanup(struct d3d12_gl_general_pipeline *pipeline, struct vkd3d_shader_code *codes, UINT count)
{
    UINT i;

    for (i = 0; i < D3D12_GL_STAGE_COUNT; ++i) stage_cleanup(&pipeline->stages[i]);
    for (i = 0; i < count; ++i) vkd3d_shader_free_shader_code(&codes[i]);
    memset(codes, 0, count * sizeof(*codes));
    d3d12_gl_index_plan_destroy(pipeline->index);
    pipeline->index = NULL;
}

static HRESULT compute_create(struct d3d12_gl_device *device, const D3D12_COMPUTE_PIPELINE_STATE_DESC *desc,
        const struct d3d12_gl_general_root *root, enum index_mode mode, struct d3d12_gl_general_pipeline **out)
{
    struct d3d12_gl_index_stage infos[D3D12_GL_STAGE_COUNT] = {{0}};
    struct d3d12_gl_general_pipeline *pipeline;
    struct vkd3d_shader_code code = {0};
    struct stage_index index;
    UINT uav_next = 0;
    HRESULT hr;

    *out = NULL;
    if (!desc->CS.pShaderBytecode || !desc->CS.BytecodeLength) return E_INVALIDARG;
    if (!(pipeline = calloc(1, sizeof(*pipeline)))) return E_OUTOFMEMORY;
    pipeline->compute = TRUE;
    memset(&index, 0, sizeof(index));
    index.mode = mode;
    if (SUCCEEDED(hr = translate_stage(device, root, D3D12_GL_STAGE_CS, &desc->CS, &uav_next, device->uav_slot_count,
            &pipeline->stages[D3D12_GL_STAGE_CS], &code, &index)))
    {
        infos[D3D12_GL_STAGE_CS].info = &index.info;
        infos[D3D12_GL_STAGE_CS].signatures = &index.signatures;
        hr = d3d12_gl_index_plan_create(root, NULL, infos, pipeline);
    }
    stage_index_cleanup(&index);
    if (SUCCEEDED(hr)) hr = d3d12_gl_shader_create(device, D3D12_GL_STAGE_CS, code.code, code.size, NULL, &pipeline->stages[D3D12_GL_STAGE_CS].shader);
    if (SUCCEEDED(hr)) hr = create_constant_buffers(device, &pipeline->stages[D3D12_GL_STAGE_CS]);
    vkd3d_shader_free_shader_code(&code);
    if (FAILED(hr)) d3d12_gl_general_pipeline_destroy(pipeline);
    else *out = pipeline;
    return hr;
}

HRESULT d3d12_gl_general_compute_create(struct d3d12_gl_device *device, const D3D12_COMPUTE_PIPELINE_STATE_DESC *desc,
        const struct d3d12_gl_general_root *root, struct d3d12_gl_general_pipeline **out)
{
    HRESULT hr = compute_create(device, desc, root, INDEX_CONSTANTS, out);

    if (hr == E_NOTIMPL) hr = compute_create(device, desc, root, INDEX_ELEMENTS, out);
    if (SUCCEEDED(hr) && d3d12_gl_index_reads_constants((*out)->index))
        (*out)->source = general_source_create(root, NULL, desc);
    return hr;
}

static BOOL stencil_face_valid(const D3D12_DEPTH_STENCILOP_DESC *face)
{
    return face->StencilFailOp >= D3D12_STENCIL_OP_KEEP && face->StencilFailOp <= D3D12_STENCIL_OP_DECR
            && face->StencilDepthFailOp >= D3D12_STENCIL_OP_KEEP && face->StencilDepthFailOp <= D3D12_STENCIL_OP_DECR
            && face->StencilPassOp >= D3D12_STENCIL_OP_KEEP && face->StencilPassOp <= D3D12_STENCIL_OP_DECR
            && face->StencilFunc >= D3D12_COMPARISON_FUNC_NEVER && face->StencilFunc <= D3D12_COMPARISON_FUNC_ALWAYS;
}

/* Translates a graphics pipeline's shaders with the slots of "mode". "fits": no array has more elements than its stage can
 * read. With "refuse" such arrays end the translation before the work of it. */
static HRESULT graphics_translate(struct d3d12_gl_device *device, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc,
        const struct d3d12_gl_general_root *root, enum index_mode mode, BOOL refuse, UINT window,
        struct d3d12_gl_general_pipeline *pipeline, struct vkd3d_shader_code codes[D3D12_GL_STAGE_CS], BOOL *fits)
{
    const D3D12_SHADER_BYTECODE *stages[D3D12_GL_STAGE_CS] = {&desc->VS, &desc->HS, &desc->DS, &desc->GS, &desc->PS};
    struct d3d12_gl_index_stage infos[D3D12_GL_STAGE_COUNT] = {{0}};
    struct stage_index indices[D3D12_GL_STAGE_CS];
    HRESULT hr = S_OK;
    UINT i, uav_next;

    *fits = TRUE;
    memset(indices, 0, sizeof(indices));
    /* The graphics stages' UAVs share the output merger's slots after the render targets, each stage's after
     * those of the stages before it. The pixel shader's UAVs take slots, and a vertex, hull, domain or
     * geometry shader's where wined3d stores through them in that stage (device->uav_shader_stages); a
     * pipeline whose shader of another stage has UAVs is not supported. */
    uav_next = desc->NumRenderTargets;
    for (i = 0; i < D3D12_GL_STAGE_CS && SUCCEEDED(hr); ++i)
    {
        static const D3D12_SHADER_VISIBILITY visibility[D3D12_GL_STAGE_CS] =
        {
            D3D12_SHADER_VISIBILITY_VERTEX, D3D12_SHADER_VISIBILITY_HULL, D3D12_SHADER_VISIBILITY_DOMAIN,
            D3D12_SHADER_VISIBILITY_GEOMETRY, D3D12_SHADER_VISIBILITY_PIXEL,
        };
        BOOL uavs = i == D3D12_GL_STAGE_PS || (device->uav_shader_stages & (1u << visibility[i]));

        if (!stages[i]->BytecodeLength) continue;
        if (!stages[i]->pShaderBytecode) { hr = E_INVALIDARG; break; }
        indices[i].mode = mode;
        indices[i].refuse = refuse;
        indices[i].window_limit = window;
        indices[i].layout = &desc->InputLayout;
        if (i == D3D12_GL_STAGE_PS) indices[i].vs = &indices[D3D12_GL_STAGE_VS].info;
        if (FAILED(hr = translate_stage(device, root, i, stages[i], &uav_next, uavs ? device->uav_slot_count : uav_next,
                &pipeline->stages[i], &codes[i], &indices[i]))) break;
        if (indices[i].elements && (indices[i].truncated || !fits_texture_units(&codes[i]))) *fits = FALSE;
        infos[i].info = &indices[i].info;
        infos[i].signatures = &indices[i].signatures;
    }
    if (SUCCEEDED(hr)) hr = d3d12_gl_index_plan_create(root, &desc->InputLayout, infos, pipeline);
    for (i = 0; i < D3D12_GL_STAGE_CS; ++i) stage_index_cleanup(&indices[i]);
    if (FAILED(hr)) pipeline_stages_cleanup(pipeline, codes, D3D12_GL_STAGE_CS);
    return hr;
}

/* The translation of a graphics pipeline that its arrays need: indices that vary inside a draw have slots, and split draws, only
 * when the elements of their arrays don't fit. */
static HRESULT graphics_translate_best(struct d3d12_gl_device *device, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc,
        const struct d3d12_gl_general_root *root, UINT window, struct d3d12_gl_general_pipeline *pipeline,
        struct vkd3d_shader_code codes[D3D12_GL_STAGE_CS])
{
    /* Splitting needs the vertex shader's outputs to be the pixel shader's inputs, and changes what stream output counts. */
    BOOL splits = !desc->HS.BytecodeLength && !desc->DS.BytecodeLength && !desc->GS.BytecodeLength
            && !desc->StreamOutput.NumEntries, fits;
    HRESULT hr;

    hr = graphics_translate(device, desc, root, INDEX_CONSTANTS, splits, window, pipeline, codes, &fits);
    if (hr == E_INVALIDARG || (SUCCEEDED(hr) && (fits || !splits))) return hr;
    if (splits)
    {
        if (SUCCEEDED(hr)) pipeline_stages_cleanup(pipeline, codes, D3D12_GL_STAGE_CS);
        hr = graphics_translate(device, desc, root, INDEX_INPUTS, FALSE, window, pipeline, codes, &fits);
        if (SUCCEEDED(hr) && d3d12_gl_index_varies(pipeline->index)) return hr;
        /* Nothing more has a slot than without the inputs. */
        if (SUCCEEDED(hr)) pipeline_stages_cleanup(pipeline, codes, D3D12_GL_STAGE_CS);
        hr = graphics_translate(device, desc, root, INDEX_CONSTANTS, FALSE, window, pipeline, codes, &fits);
    }
    if (FAILED(hr) && hr != E_INVALIDARG)
        hr = graphics_translate(device, desc, root, INDEX_ELEMENTS, FALSE, window, pipeline, codes, &fits);
    return hr;
}

/* Whether the order of a draw's primitives has no effect: they write no colour and no unordered access view, and the depth they
 * leave is the nearest or farthest of them. */
static BOOL graphics_order_free(const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc,
        const struct d3d12_gl_general_pipeline *pipeline)
{
    UINT i, stage;

    for (i = 0; i < desc->NumRenderTargets; ++i)
        if (desc->BlendState.RenderTarget[desc->BlendState.IndependentBlendEnable ? i : 0].RenderTargetWriteMask) return FALSE;
    for (stage = 0; stage < D3D12_GL_STAGE_CS; ++stage)
        for (i = 0; i < pipeline->stages[stage].binding_count; ++i)
            if (pipeline->stages[stage].bindings[i].type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV) return FALSE;
    return desc->DepthStencilState.DepthEnable && !desc->DepthStencilState.StencilEnable
            && desc->DepthStencilState.DepthWriteMask == D3D12_DEPTH_WRITE_MASK_ALL
            && (desc->DepthStencilState.DepthFunc == D3D12_COMPARISON_FUNC_LESS
            || desc->DepthStencilState.DepthFunc == D3D12_COMPARISON_FUNC_LESS_EQUAL
            || desc->DepthStencilState.DepthFunc == D3D12_COMPARISON_FUNC_GREATER
            || desc->DepthStencilState.DepthFunc == D3D12_COMPARISON_FUNC_GREATER_EQUAL);
}

static BOOL reads_vertex_id(const struct vkd3d_shader_code *code)
{
    struct vkd3d_shader_signature signature;
    BOOL ret = FALSE;
    UINT i;

    if (vkd3d_shader_parse_input_signature(code, &signature, NULL) < 0) return TRUE;
    for (i = 0; i < signature.element_count; ++i)
        if (signature.elements[i].sysval_semantic == VKD3D_SHADER_SV_VERTEX_ID) ret = TRUE;
    vkd3d_shader_free_shader_signature(&signature);
    return ret;
}

static HRESULT graphics_create(struct d3d12_gl_device *device, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc,
        const struct d3d12_gl_general_root *root, BOOL elements, UINT window, struct d3d12_gl_general_pipeline **out)
{
    struct vkd3d_shader_code codes[D3D12_GL_STAGE_CS] = {{0}}, *so_code;
    struct d3d12_gl_general_pipeline *pipeline;
    UINT i, rt_count = desc->NumRenderTargets;
    BOOL fits = TRUE;
    HRESULT hr = S_OK;

    *out = NULL;
    if (!desc->VS.pShaderBytecode || !desc->VS.BytecodeLength) return E_INVALIDARG;
    if (!!desc->HS.BytecodeLength != !!desc->DS.BytecodeLength) return E_INVALIDARG;
    if (rt_count > D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT) return E_INVALIDARG;
    if (desc->InputLayout.NumElements > D3D12_IA_VERTEX_INPUT_STRUCTURE_ELEMENT_COUNT
            || (desc->InputLayout.NumElements && !desc->InputLayout.pInputElementDescs)) return E_INVALIDARG;
    if (desc->InputLayout.NumElements && !(root->flags & D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT))
        return E_INVALIDARG;
    if (desc->StreamOutput.NumEntries > D3D12_SO_STREAM_COUNT * D3D12_SO_OUTPUT_COMPONENT_COUNT
            || (desc->StreamOutput.NumEntries && !desc->StreamOutput.pSODeclaration)) return E_INVALIDARG;
    /* An undefined topology type accepts every topology of a draw. */
    if (desc->PrimitiveTopologyType > D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH) return E_INVALIDARG;
    if (desc->PrimitiveTopologyType != D3D12_PRIMITIVE_TOPOLOGY_TYPE_UNDEFINED
            && (desc->PrimitiveTopologyType == D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH) != !!desc->HS.BytecodeLength)
        return E_INVALIDARG;
    if (desc->DepthStencilState.DepthEnable
            && (desc->DepthStencilState.DepthFunc < D3D12_COMPARISON_FUNC_NEVER
            || desc->DepthStencilState.DepthFunc > D3D12_COMPARISON_FUNC_ALWAYS)) return E_INVALIDARG;
    if (desc->DepthStencilState.DepthWriteMask > D3D12_DEPTH_WRITE_MASK_ALL) return E_INVALIDARG;
    if (desc->DepthStencilState.StencilEnable && (!stencil_face_valid(&desc->DepthStencilState.FrontFace)
            || !stencil_face_valid(&desc->DepthStencilState.BackFace))) return E_INVALIDARG;
    /* Forced sample counts are the standard sample patterns' (target-independent rasterization). */
    if (desc->RasterizerState.ConservativeRaster || desc->RasterizerState.ForcedSampleCount > 16
            || (desc->RasterizerState.ForcedSampleCount & (desc->RasterizerState.ForcedSampleCount - 1)))
        return E_INVALIDARG;
    if (desc->RasterizerState.FillMode < D3D12_FILL_MODE_WIREFRAME || desc->RasterizerState.FillMode > D3D12_FILL_MODE_SOLID
            || desc->RasterizerState.CullMode < D3D12_CULL_MODE_NONE || desc->RasterizerState.CullMode > D3D12_CULL_MODE_BACK)
        return E_INVALIDARG;

    if (!(pipeline = calloc(1, sizeof(*pipeline)))) return E_OUTOFMEMORY;
    pipeline->sample_mask = desc->SampleMask;
    pipeline->strip_cut = desc->IBStripCutValue;
    pipeline->rasterized_stream = desc->StreamOutput.NumEntries ? desc->StreamOutput.RasterizedStream : 0;

    if (elements) hr = graphics_translate(device, desc, root, INDEX_ELEMENTS, FALSE, window, pipeline, codes, &fits);
    else hr = graphics_translate_best(device, desc, root, window, pipeline, codes);
    if (SUCCEEDED(hr) && !fits) hr = E_NOTIMPL;
    if (FAILED(hr)) goto done;
    for (i = 0; i < D3D12_GL_STAGE_CS; ++i)
    {
        if (!codes[i].size) continue;
        if (FAILED(hr = d3d12_gl_shader_create(device, i, codes[i].code, codes[i].size, NULL, &pipeline->stages[i].shader))) goto done;
        if (FAILED(hr = create_constant_buffers(device, &pipeline->stages[i]))) goto done;
    }
    pipeline->order_free = graphics_order_free(desc, pipeline);
    pipeline->unblended = TRUE;
    for (i = 0; i < rt_count; ++i)
    {
        const D3D12_RENDER_TARGET_BLEND_DESC *rt = &desc->BlendState.RenderTarget[desc->BlendState.IndependentBlendEnable ? i : 0];
        if (rt->BlendEnable || rt->LogicOpEnable) pipeline->unblended = FALSE;
    }
    pipeline->vertex_id = reads_vertex_id(&codes[D3D12_GL_STAGE_VS]);

    if (desc->StreamOutput.NumEntries)
    {
        /* wined3d streams out through a geometry shader; a vertex shader's outputs go through the
         * pass-through geometry shader made from the vertex shader itself. */
        so_code = codes[D3D12_GL_STAGE_GS].size ? &codes[D3D12_GL_STAGE_GS]
                : codes[D3D12_GL_STAGE_DS].size ? &codes[D3D12_GL_STAGE_DS] : &codes[D3D12_GL_STAGE_VS];
        for (i = 0; i < desc->StreamOutput.NumStrides && i < D3D12_SO_BUFFER_SLOT_COUNT; ++i)
            pipeline->so_strides[i] = desc->StreamOutput.pBufferStrides[i];
        for (i = 0; i < desc->StreamOutput.NumEntries; ++i)
            if (desc->StreamOutput.pSODeclaration[i].OutputSlot < D3D12_SO_BUFFER_SLOT_COUNT)
                pipeline->so_streams[desc->StreamOutput.pSODeclaration[i].OutputSlot]
                        = desc->StreamOutput.pSODeclaration[i].Stream;
        if (codes[D3D12_GL_STAGE_GS].size) pipeline->so_vertices = scan_output_vertices(&codes[D3D12_GL_STAGE_GS]);
        else if (codes[D3D12_GL_STAGE_HS].size) pipeline->so_vertices = scan_output_vertices(&codes[D3D12_GL_STAGE_HS]);
        if (FAILED(hr = d3d12_gl_shader_create(device, D3D12_GL_STAGE_GS, so_code->code, so_code->size, &desc->StreamOutput,
                &pipeline->stream_output))) goto done;
    }

    if (desc->InputLayout.NumElements && FAILED(hr = d3d12_gl_input_layout_create(device,
            desc->InputLayout.pInputElementDescs, desc->InputLayout.NumElements, codes[D3D12_GL_STAGE_VS].code,
            codes[D3D12_GL_STAGE_VS].size, &pipeline->input_layout))) goto done;
    if (FAILED(hr = d3d12_gl_rasterizer_state_create(device, &desc->RasterizerState, &pipeline->rasterizer))) goto done;
    if (FAILED(hr = d3d12_gl_blend_state_create(device, &desc->BlendState, rt_count, !!desc->PS.BytecodeLength,
            &pipeline->blend))) goto done;
    hr = d3d12_gl_depth_stencil_state_create(device, &desc->DepthStencilState, &pipeline->depth);

done:
    for (i = 0; i < D3D12_GL_STAGE_CS; ++i) vkd3d_shader_free_shader_code(&codes[i]);
    if (FAILED(hr)) d3d12_gl_general_pipeline_destroy(pipeline);
    else *out = pipeline;
    return hr;
}

HRESULT d3d12_gl_general_graphics_create(struct d3d12_gl_device *device, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc,
        const struct d3d12_gl_general_root *root, struct d3d12_gl_general_pipeline **out)
{
    HRESULT hr = graphics_create(device, desc, root, FALSE, window_limit(), out);

    if (SUCCEEDED(hr) && d3d12_gl_index_has_windows((*out)->index)
            && FAILED(graphics_create(device, desc, root, FALSE, 1, &(*out)->narrow)))
    {
        WARN("No form of the pipeline without windows.\n");
        (*out)->narrow = NULL;
    }
    if (SUCCEEDED(hr))
    {
        /* A window that is as large as this form's can be may be larger in the wide form. */
        (*out)->widens = window_limit() == D3D12_GL_INDEX_WINDOW && d3d12_gl_index_window_full((*out)->index);
        if ((*out)->widens || d3d12_gl_index_reads_constants((*out)->index))
            (*out)->source = general_source_create(root, desc, NULL);
        if (!(*out)->source) (*out)->widens = FALSE;
    }
    return hr;
}

struct d3d12_gl_general_pipeline *d3d12_gl_general_elements(struct d3d12_gl_device *device,
        struct d3d12_gl_general_pipeline *pipeline)
{
    HRESULT hr;

    if (pipeline->elements_tried) return pipeline->elements;
    pipeline->elements_tried = TRUE;
    if (!pipeline->source || !d3d12_gl_index_reads_constants(pipeline->index)) return NULL;
    hr = pipeline->source->is_compute
            ? compute_create(device, &pipeline->source->compute, pipeline->source->root, INDEX_ELEMENTS, &pipeline->elements)
            : graphics_create(device, &pipeline->source->graphics, pipeline->source->root, TRUE, 1, &pipeline->elements);
    TRACE("Pipeline %p with a register for each array element: %p, hr %#lx.\n", pipeline, pipeline->elements, hr);
    if (FAILED(hr)) pipeline->elements = NULL;
    return pipeline->elements;
}

/* The pipeline's wide form, made at the first draw that is more than one piece. NULL when it has none. */
struct d3d12_gl_general_pipeline *d3d12_gl_general_wide(struct d3d12_gl_device *device,
        struct d3d12_gl_general_pipeline *pipeline)
{
    struct d3d12_gl_general_pipeline *wide = NULL;
    HRESULT hr;

    if (pipeline->wide || !pipeline->widens) return pipeline->wide;
    hr = graphics_create(device, &pipeline->source->graphics, pipeline->source->root, FALSE, D3D12_GL_INDEX_WINDOW_WIDE, &wide);
    if (SUCCEEDED(hr) && !d3d12_gl_index_plan_widen(wide->index, pipeline->index))
    {
        d3d12_gl_general_pipeline_destroy(wide);
        wide = NULL;
    }
    TRACE("Pipeline %p with wider windows: %p, hr %#lx.\n", pipeline, wide, hr);
    if (!(pipeline->wide = wide)) pipeline->widens = FALSE;
    return wide;
}

/* Binding. */

void d3d12_gl_general_bind_pipeline(struct d3d12_gl_device *device, const struct d3d12_gl_general_pipeline *pipeline,
        const float blend_factor[4], UINT stencil_ref)
{
    const struct d3d12_gl_general_stage *s = pipeline->stages;

    if (pipeline->compute)
    {
        d3d12_gl_set_shader(device, D3D12_GL_STAGE_CS, s[D3D12_GL_STAGE_CS].shader);
        return;
    }
    d3d12_gl_set_shader(device, D3D12_GL_STAGE_VS, s[D3D12_GL_STAGE_VS].shader);
    d3d12_gl_set_shader(device, D3D12_GL_STAGE_HS, s[D3D12_GL_STAGE_HS].shader);
    d3d12_gl_set_shader(device, D3D12_GL_STAGE_DS, s[D3D12_GL_STAGE_DS].shader);
    d3d12_gl_set_shader(device, D3D12_GL_STAGE_GS, pipeline->stream_output ? pipeline->stream_output : s[D3D12_GL_STAGE_GS].shader);
    d3d12_gl_set_shader(device, D3D12_GL_STAGE_PS, s[D3D12_GL_STAGE_PS].shader);
    d3d12_gl_set_input_layout(device, pipeline->input_layout);
    d3d12_gl_set_rasterizer_state(device, pipeline->rasterizer);
    d3d12_gl_set_blend_state(device, pipeline->blend, blend_factor, pipeline->sample_mask);
    d3d12_gl_set_depth_stencil_state(device, pipeline->depth, stencil_ref);
    d3d12_gl_set_strip_cut(device, pipeline->strip_cut);
}

/* Writes "bytes" bytes of "data" to the start of the stage's constant buffer of a slot, and zeros after them,
 * unless the buffer holds just that. */
static HRESULT write_constant_buffer(struct d3d12_gl_device *device, struct d3d12_gl_general_stage *s, UINT slot,
        const void *data, UINT bytes)
{
    UINT cb_size = s->constant_size[slot], used = s->constant_used[slot];
    BYTE *shadow = s->constant_shadow[slot];

    if (shadow && used <= bytes && (!bytes || !memcmp(shadow, data, bytes)))
    {
        ++d3d12_gl_perf.general_cb_skips;
        return S_OK;
    }
    if (!shadow)
    {
        if (!(shadow = calloc(1, cb_size))) return E_OUTOFMEMORY;
        s->constant_shadow[slot] = shadow;
        used = 0;
    }
    s->constant_gpu[slot].bytes = 0;
    if (bytes) memcpy(shadow, data, bytes);
    if (used > bytes) memset(shadow + bytes, 0, used - bytes);
    s->constant_used[slot] = bytes;
    d3d12_gl_buffer_update(device, s->constant_buffers[slot], 0, D3D12_GL_WHOLE_BUFFER, shadow);
    return S_OK;
}

/* Fills a pipeline-owned constant buffer from GPU memory (or with zeros for a null address). */
static HRESULT update_constant_buffer(struct d3d12_gl_device *device, struct d3d12_gl_general_stage *s, UINT slot,
        D3D12_GPU_VIRTUAL_ADDRESS address, UINT64 size)
{
    struct d3d12_gl_buffer_reference reference = {0};
    struct wined3d_buffer *cb = s->constant_buffers[slot];
    UINT cb_size = s->constant_size[slot];
    UINT bytes;
    HRESULT hr;

    if (!address || FAILED(d3d12_gl_buffer_reference_acquire(device, address, &reference)))
    {
        if (address) WARN("Constant buffer address %s is not in a buffer.\n", wine_dbgstr_longlong(address));
        return write_constant_buffer(device, s, slot, NULL, 0);
    }
    bytes = (UINT)min(min(size, (UINT64)cb_size), reference.size);
    ++d3d12_gl_perf.general_cb_updates;
    d3d12_gl_perf.general_cb_bytes += bytes;
    TRACE("constant buffer %p from %s: %s, buffer %p offset %#I64x, %u bytes.\n", cb, wine_dbgstr_longlong(address),
            reference.cpu_data ? "CPU" : "GPU", reference.buffer, reference.offset, bytes);
    hr = S_OK;
    if (reference.cpu_data)
        hr = write_constant_buffer(device, s, slot, reference.cpu_data, bytes);
    else if (reference.buffer)
    {
        UINT64 id = 0, serial = 0;
        BOOL known = d3d12_gl_buffer_reference_identity(device, &reference, &id, &serial);

        if (known && s->constant_gpu[slot].bytes >= bytes && s->constant_gpu[slot].id == id
                && s->constant_gpu[slot].offset == reference.offset && d3d12_gl_buffer_reference_unchanged(device, &reference,
                s->constant_gpu[slot].serial, 0, bytes, &s->constant_gpu[slot].serial))
        {
            ++d3d12_gl_perf.general_cb_skips;
            d3d12_gl_buffer_reference_release(&reference);
            return S_OK;
        }
        /* Only the view's bytes are copied: what a shader reads past a view's size is undefined. */
        free(s->constant_shadow[slot]);
        s->constant_shadow[slot] = NULL;
        d3d12_gl_buffer_copy(device, cb, 0, reference.buffer, (UINT)reference.offset, bytes);
        s->constant_gpu[slot].id = id;
        s->constant_gpu[slot].serial = serial;
        s->constant_gpu[slot].offset = reference.offset;
        s->constant_gpu[slot].bytes = known ? bytes : 0;
    }
    else hr = E_INVALIDARG;
    d3d12_gl_buffer_reference_release(&reference);
    return hr;
}

static HRESULT update_root_constants(struct d3d12_gl_device *device, struct d3d12_gl_general_stage *s, UINT slot,
        const UINT *values, UINT count)
{
    return write_constant_buffer(device, s, slot, values, min(count * 4, s->constant_size[slot]));
}

/* A view of a root SRV or UAV: a buffer from the given address to its end. Structured buffers are viewed as
 * d3d12_gl_create_srv() and d3d12_gl_create_uav() view them: as words, or as texels of four words where the GL
 * layer reads structures that way. */
static HRESULT root_buffer_view(struct d3d12_gl_device *device, D3D12_GPU_VIRTUAL_ADDRESS address, BOOL uav,
        UINT stride, struct gl_view **out)
{
    struct d3d12_gl_buffer_reference reference = {0};
    struct wined3d_resource_desc buffer_desc;
    struct wined3d_buffer *buffer = NULL;
    struct wined3d_resource *resource;
    UINT offset, size;
    HRESULT hr;

    *out = NULL;
    if (!address) return S_OK;
    ++d3d12_gl_perf.general_views_created;
    if (FAILED(hr = d3d12_gl_buffer_reference_acquire(device, address, &reference))) return hr;
    /* CPU-visible memory is read through its GPU copy. */
    if (FAILED(hr = d3d12_gl_buffer_gpu_copy(device, &reference, &buffer, &offset))) goto done;
    if (offset % 4) { hr = E_NOTIMPL; goto done; }
    resource = wined3d_buffer_get_resource(buffer);
    wined3d_resource_get_desc(resource, &buffer_desc);
    size = buffer_desc.size - offset;
    if (uav)
    {
        D3D11_UNORDERED_ACCESS_VIEW_DESC desc = {DXGI_FORMAT_R32_TYPELESS, D3D11_UAV_DIMENSION_BUFFER};
        desc.Buffer.FirstElement = offset / 4;
        desc.Buffer.NumElements = size / 4;
        desc.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
        hr = d3d12_gl_view_create(device, D3D12_GL_VIEW_UAV, resource, &desc, sizeof(desc), NULL, 0.0f, out);
    }
    else if (stride && !(stride % 16) && !(offset % 16))
    {
        D3D11_SHADER_RESOURCE_VIEW_DESC desc = {DXGI_FORMAT_R32G32B32A32_UINT, D3D11_SRV_DIMENSION_BUFFER};
        desc.Buffer.FirstElement = offset / 16;
        desc.Buffer.NumElements = size / 16;
        hr = d3d12_gl_view_create(device, D3D12_GL_VIEW_SRV, resource, &desc, sizeof(desc), NULL, 0.0f, out);
    }
    else
    {
        D3D11_SHADER_RESOURCE_VIEW_DESC desc = {DXGI_FORMAT_R32_TYPELESS, D3D11_SRV_DIMENSION_BUFFEREX};
        desc.BufferEx.FirstElement = offset / 4;
        desc.BufferEx.NumElements = size / 4;
        desc.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
        hr = d3d12_gl_view_create(device, D3D12_GL_VIEW_SRV, resource, &desc, sizeof(desc), NULL, 0.0f, out);
    }
done:
    d3d12_gl_buffer_release(buffer);
    d3d12_gl_buffer_reference_release(&reference);
    return hr;
}

static void release_views(struct gl_view *const *views, UINT count)
{
    UINT i;
    for (i = 0; i < count; ++i) d3d12_gl_view_release(views[i]);
}

static void release_samplers(struct gl_sampler *const *samplers, UINT count)
{
    UINT i;
    for (i = 0; i < count; ++i) d3d12_gl_sampler_release(samplers[i]);
}

/* A UAV counter's value, read from its D3D12 counter resource for the view's hidden counter. */
static UINT counter_read(struct d3d12_gl_device *device, ID3D12Resource *counter, UINT64 offset)
{
    struct d3d12_gl_buffer_reference reference = {0};
    UINT value = 0;

    if (SUCCEEDED(d3d12_gl_buffer_reference_acquire(device, ID3D12Resource_GetGPUVirtualAddress(counter) + offset,
            &reference)))
    {
        if (FAILED(d3d12_gl_buffer_read(device, &reference, 0, sizeof(value), &value))) value = 0;
        d3d12_gl_buffer_reference_release(&reference);
    }
    return value;
}

/* After a draw or dispatch: hidden counters go back to their counter resources, and what the UAVs wrote
 * is no longer what any CPU-side copy holds. */
void d3d12_gl_general_writes_finish(struct d3d12_gl_device *device, struct d3d12_gl_general_writes *writes)
{
    UINT i;

    for (i = 0; i < writes->counter_count; ++i)
    {
        struct d3d12_gl_buffer_reference reference = {0};
        struct wined3d_buffer *buffer;
        UINT offset;

        if (d3d12_gl_buffer_alive(device, writes->counters[i])
                && SUCCEEDED(d3d12_gl_buffer_reference_acquire(device, ID3D12Resource_GetGPUVirtualAddress(
                writes->counters[i]) + writes->counter_offsets[i], &reference)))
        {
            if (SUCCEEDED(d3d12_gl_buffer_gpu_copy(device, &reference, &buffer, &offset)))
            {
                d3d12_gl_copy_uav_counter(device, buffer, offset, writes->counter_views[i]);
                wined3d_buffer_decref(buffer);
            }
            else WARN("Counter resource %p has no GPU buffer.\n", writes->counters[i]);
            d3d12_gl_buffer_reference_release(&reference);
            d3d12_gl_resource_gpu_written(device, writes->counters[i]);
        }
        d3d12_gl_view_release(writes->counter_views[i]);
    }
    for (i = 0; i < writes->resource_count; ++i)
        d3d12_gl_resource_gpu_written(device, writes->resources[i]);
    for (i = 0; i < writes->address_count; ++i)
    {
        struct d3d12_gl_buffer_reference reference = {0};
        if (FAILED(d3d12_gl_buffer_reference_acquire(device, writes->addresses[i], &reference))) continue;
        d3d12_gl_buffer_gpu_written(device, writes->addresses[i], reference.size);
        d3d12_gl_buffer_reference_release(&reference);
    }
    memset(writes, 0, sizeof(*writes));
}

/* Where the descriptor of an array element comes from, NULL for nowhere. */
static const struct d3d12_gl_general_segment *element_segment(const struct d3d12_gl_general_binding *binding, UINT element)
{
    UINT i;

    if (element == ~0u) return NULL;
    for (i = 0; i < binding->segment_count; ++i)
        if (element - binding->segments[i].first < binding->segments[i].count) return &binding->segments[i];
    return NULL;
}

UINT d3d12_gl_general_element(const struct d3d12_gl_general_binding *binding, UINT value)
{
    UINT element = value - binding->base;

    return (binding->count == ~0u || element < binding->count) && element_segment(binding, element) ? element : ~0u;
}

/* Whether a descriptor has the dimension the shader reads its array with. */
static BOOL view_fits(const struct d3d12_gl_general_binding *binding, const struct gl_view *view)
{
    static const D3D11_SRV_DIMENSION srv[] =
    {
        [VKD3D_SHADER_RESOURCE_TEXTURE_1D] = D3D11_SRV_DIMENSION_TEXTURE1D,
        [VKD3D_SHADER_RESOURCE_TEXTURE_2D] = D3D11_SRV_DIMENSION_TEXTURE2D,
        [VKD3D_SHADER_RESOURCE_TEXTURE_2DMS] = D3D11_SRV_DIMENSION_TEXTURE2DMS,
        [VKD3D_SHADER_RESOURCE_TEXTURE_3D] = D3D11_SRV_DIMENSION_TEXTURE3D,
        [VKD3D_SHADER_RESOURCE_TEXTURE_CUBE] = D3D11_SRV_DIMENSION_TEXTURECUBE,
        [VKD3D_SHADER_RESOURCE_TEXTURE_1DARRAY] = D3D11_SRV_DIMENSION_TEXTURE1DARRAY,
        [VKD3D_SHADER_RESOURCE_TEXTURE_2DARRAY] = D3D11_SRV_DIMENSION_TEXTURE2DARRAY,
        [VKD3D_SHADER_RESOURCE_TEXTURE_2DMSARRAY] = D3D11_SRV_DIMENSION_TEXTURE2DMSARRAY,
        [VKD3D_SHADER_RESOURCE_TEXTURE_CUBEARRAY] = D3D11_SRV_DIMENSION_TEXTURECUBEARRAY,
    };
    static const D3D11_UAV_DIMENSION uav[] =
    {
        [VKD3D_SHADER_RESOURCE_BUFFER] = D3D11_UAV_DIMENSION_BUFFER,
        [VKD3D_SHADER_RESOURCE_TEXTURE_1D] = D3D11_UAV_DIMENSION_TEXTURE1D,
        [VKD3D_SHADER_RESOURCE_TEXTURE_2D] = D3D11_UAV_DIMENSION_TEXTURE2D,
        [VKD3D_SHADER_RESOURCE_TEXTURE_3D] = D3D11_UAV_DIMENSION_TEXTURE3D,
        [VKD3D_SHADER_RESOURCE_TEXTURE_1DARRAY] = D3D11_UAV_DIMENSION_TEXTURE1DARRAY,
        [VKD3D_SHADER_RESOURCE_TEXTURE_2DARRAY] = D3D11_UAV_DIMENSION_TEXTURE2DARRAY,
    };
    UINT type = binding->resource_type;

    if (binding->type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV)
    {
        if (type == VKD3D_SHADER_RESOURCE_BUFFER)
            return view->desc.srv.ViewDimension == D3D11_SRV_DIMENSION_BUFFER
                    || view->desc.srv.ViewDimension == D3D11_SRV_DIMENSION_BUFFEREX;
        return type < ARRAY_SIZE(srv) && srv[type] && view->desc.srv.ViewDimension == srv[type];
    }
    if (binding->type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV)
        return type < ARRAY_SIZE(uav) && uav[type] && view->desc.uav.ViewDimension == uav[type];
    return TRUE;
}

HRESULT d3d12_gl_general_bind_element(struct d3d12_gl_device *device, const struct d3d12_gl_general_root *root,
        const struct d3d12_gl_general_arguments *arguments, struct d3d12_gl_general_pipeline *pipeline,
        enum d3d12_gl_stage stage, const struct d3d12_gl_general_binding *binding, UINT window)
{
    BOOL sampler = binding->type == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
    UINT element = binding->elements[window], slot = binding->slot + window;
    const struct d3d12_gl_general_segment *segment = element_segment(binding, element);
    struct d3d12_gl_general_stage *s = &pipeline->stages[stage];
    const struct d3d12_gl_general_argument *argument;
    struct d3d12_gl_descriptor_value value = {0};
    struct gl_sampler *static_sampler;
    struct gl_view *view;
    HRESULT hr = S_OK;

    if (segment && segment->source == D3D12_GL_SOURCE_STATIC_SAMPLER)
    {
        static_sampler = root->static_samplers[segment->parameter].state;
        d3d12_gl_set_samplers(device, stage, slot, 1, &static_sampler);
        return S_OK;
    }
    argument = segment ? &arguments->parameters[segment->parameter] : NULL;
    if (segment && segment->source == D3D12_GL_SOURCE_TABLE && argument->table.ptr)
    {
        D3D12_DESCRIPTOR_HEAP_TYPE type = sampler ? D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER
                : D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        D3D12_GPU_DESCRIPTOR_HANDLE handle = argument->table;

        handle.ptr += (UINT64)(segment->offset + (element - segment->first)) * d3d12_gl_descriptor_size(type);
        ++d3d12_gl_perf.general_descriptor_reads;
        if (FAILED(d3d12_gl_descriptor_read(device, handle, type, &value))) memset(&value, 0, sizeof(value));
    }
    if (binding->type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV)
    {
        /* The constant buffer of the slot stays bound and gets the contents. */
        if (segment && segment->source == D3D12_GL_SOURCE_ROOT_CONSTANTS)
            hr = update_root_constants(device, s, slot, argument->constants, root->parameters[segment->parameter].constant_count);
        else if (segment && segment->source == D3D12_GL_SOURCE_ROOT_CBV)
            hr = update_constant_buffer(device, s, slot, argument->address, s->constant_size[slot]);
        else if (value.type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV && !value.null)
            hr = update_constant_buffer(device, s, slot, value.cbv_address, value.cbv_size);
        else hr = update_constant_buffer(device, s, slot, 0, 0);
        d3d12_gl_descriptor_value_cleanup(&value);
        return hr;
    }
    if (value.object && (value.type != binding->type || (!sampler && !view_fits(binding, (struct gl_view *)value.object))))
        d3d12_gl_descriptor_value_cleanup(&value);
    if (sampler) d3d12_gl_set_samplers(device, stage, slot, 1, (struct gl_sampler **)&value.object);
    else
    {
        view = (struct gl_view *)value.object;
        d3d12_gl_set_shader_resources(device, stage, slot, 1, &view);
    }
    d3d12_gl_descriptor_value_cleanup(&value);
    return S_OK;
}

static void set_offset_word(struct d3d12_gl_general_stage *s, UINT word, UINT value)
{
    if (s->offset_values[word] == value) return;
    s->offset_values[word] = value;
    s->offsets_changed = TRUE;
}

void d3d12_gl_general_set_key(struct d3d12_gl_general_pipeline *pipeline, enum d3d12_gl_stage stage, UINT word, UINT value)
{
    set_offset_word(&pipeline->stages[stage], word, value);
}

void d3d12_gl_general_set_offsets(struct d3d12_gl_device *device, struct d3d12_gl_general_pipeline *pipeline, UINT instance,
        UINT primitive)
{
    UINT stage;

    for (stage = D3D12_GL_STAGE_VS; stage <= D3D12_GL_STAGE_PS; stage += D3D12_GL_STAGE_PS)
    {
        struct d3d12_gl_general_stage *s = &pipeline->stages[stage];

        if (!s->offset_buffer) continue;
        if (s->offsets_system_value)
            set_offset_word(s, stage == D3D12_GL_STAGE_PS, stage == D3D12_GL_STAGE_PS ? primitive : instance);
        if (!s->offsets_changed) continue;
        s->offsets_changed = FALSE;
        ++d3d12_gl_perf.index_key_updates;
        d3d12_gl_buffer_update(device, s->offset_buffer, 0, D3D12_GL_WHOLE_BUFFER, s->offset_values);
    }
}

HRESULT d3d12_gl_general_bind_resources(struct d3d12_gl_device *device, struct d3d12_gl_general_pipeline *pipeline,
        const struct d3d12_gl_general_root *root, const struct d3d12_gl_general_arguments *arguments,
        struct gl_view *const *rtvs, UINT rtv_count, struct gl_view *dsv,
        struct d3d12_gl_general_writes *writes)
{
    static const D3D12_DESCRIPTOR_HEAP_TYPE heap_types[] =
    {
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER,
    };
    struct gl_view *srvs[GENERAL_SRV_SLOTS], *uavs[GENERAL_UAV_SLOTS], *view;
    struct gl_sampler *samplers[GENERAL_SAMPLER_SLOTS];
    struct wined3d_buffer *cbs[GENERAL_CB_SLOTS];
    UINT counts[GENERAL_UAV_SLOTS];
    UINT first = pipeline->compute ? D3D12_GL_STAGE_CS : D3D12_GL_STAGE_VS;
    UINT last = pipeline->compute ? D3D12_GL_STAGE_CS : D3D12_GL_STAGE_PS;
    UINT stage, i, w, srv_count, sampler_count, cb_count, uav_first = GENERAL_UAV_SLOTS;
    BOOL have_uavs = FALSE;
    LONGLONG start = d3d12_gl_perf_ticks();
    HRESULT hr = S_OK;

    ++d3d12_gl_perf.general_binds;
    memset(uavs, 0, sizeof(uavs));
    memset(writes, 0, sizeof(*writes));
    /* The output-merger bindings come first: wined3d refuses a shader resource that is bound as a render
     * target, so a draw's views are checked against its own targets, and a dispatch has none. */
    d3d12_gl_set_render_targets(device, pipeline->compute ? 0 : rtv_count, rtvs, pipeline->compute ? NULL : dsv);
    for (i = 0; i < ARRAY_SIZE(counts); ++i) counts[i] = ~0u;
    for (stage = first; stage <= last; ++stage)
    {
        struct d3d12_gl_general_stage *s = &pipeline->stages[stage];

        if (!s->shader) continue;
        memset(srvs, 0, sizeof(srvs));
        memset(samplers, 0, sizeof(samplers));
        memset(cbs, 0, sizeof(cbs));
        srv_count = sampler_count = cb_count = 0;
        for (i = 0, w = 0; i < s->binding_count && SUCCEEDED(hr); w + 1 < s->bindings[i].window ? ++w : (++i, w = 0))
        {
            const struct d3d12_gl_general_binding *b = &s->bindings[i];
            UINT parameter = b->parameter, offset = b->offset, slot = b->slot + w;
            enum d3d12_gl_source source = b->source;
            const struct d3d12_gl_general_argument *argument;
            struct d3d12_gl_descriptor_value value = {0};
            IUnknown *object = NULL;

            if (b->segments)
            {
                const struct d3d12_gl_general_segment *segment = element_segment(b, b->elements[w]);

                source = D3D12_GL_SOURCE_NONE;
                if (segment)
                {
                    source = segment->source;
                    parameter = segment->parameter;
                    offset = segment->offset + (b->elements[w] - segment->first);
                }
            }
            /* A slot without a descriptor is null, or a constant buffer of zeros, whatever it held. */
            if (b->type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV) srv_count = max(srv_count, slot + 1);
            else if (b->type == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER) sampler_count = max(sampler_count, slot + 1);
            else if (b->type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV)
            {
                cb_count = max(cb_count, slot + 1);
                if (source == D3D12_GL_SOURCE_NONE)
                {
                    hr = update_constant_buffer(device, s, slot, 0, 0);
                    cbs[slot] = s->constant_buffers[slot];
                }
            }
            argument = &arguments->parameters[parameter];
            switch (source)
            {
                case D3D12_GL_SOURCE_NONE:
                    continue;
                case D3D12_GL_SOURCE_TABLE:
                {
                    D3D12_GPU_DESCRIPTOR_HANDLE handle = argument->table;
                    D3D12_DESCRIPTOR_HEAP_TYPE heap_type = heap_types[b->type];
                    if (!handle.ptr) continue;
                    handle.ptr += (UINT64)offset * d3d12_gl_descriptor_size(heap_type);
                    ++d3d12_gl_perf.general_descriptor_reads;
                    if (FAILED(d3d12_gl_descriptor_read(device, handle, heap_type, &value)))
                    {
                        WARN("Stage %u slot %u: descriptor %#I64x is not in a heap.\n", stage, slot, handle.ptr);
                        continue;
                    }
                    if (value.null || value.type != b->type
                            || (b->segments && value.object && b->type != D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER
                            && !view_fits(b, (struct gl_view *)value.object)))
                    {
                        d3d12_gl_descriptor_value_cleanup(&value);
                        if (b->type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV)
                        {
                            hr = update_constant_buffer(device, s, slot, 0, 0);
                            cbs[slot] = s->constant_buffers[slot];
                        }
                        continue;
                    }
                    if (b->type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV)
                        hr = update_constant_buffer(device, s, slot,
                                value.cbv_address, value.cbv_size);
                    else if ((object = value.object)) IUnknown_AddRef(object);
                    if (b->type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV && object)
                    {
                        if (value.resource && writes->resource_count < ARRAY_SIZE(writes->resources))
                            writes->resources[writes->resource_count++] = value.resource;
                        if (b->counter && value.counter && writes->counter_count < ARRAY_SIZE(writes->counters)
                                && d3d12_gl_buffer_alive(device, value.counter))
                        {
                            counts[slot] = counter_read(device, value.counter, value.counter_offset);
                            /* Binding with ~0 keeps the counter. */
                            view = (struct gl_view *)object;
                            if (counts[slot] == ~0u) d3d12_gl_set_uav_counter(device, view, ~0u);
                            writes->counters[writes->counter_count] = value.counter;
                            writes->counter_offsets[writes->counter_count] = value.counter_offset;
                            d3d12_gl_view_addref(writes->counter_views[writes->counter_count++] = view);
                        }
                    }
                    d3d12_gl_descriptor_value_cleanup(&value);
                    break;
                }
                case D3D12_GL_SOURCE_ROOT_CBV:
                    hr = update_constant_buffer(device, s, slot,
                            argument->address, s->constant_size[slot]);
                    break;
                case D3D12_GL_SOURCE_ROOT_CONSTANTS:
                    hr = update_root_constants(device, s, slot,
                            argument->constants, root->parameters[parameter].constant_count);
                    break;
                case D3D12_GL_SOURCE_ROOT_SRV:
                case D3D12_GL_SOURCE_ROOT_UAV:
                    hr = root_buffer_view(device, argument->address, source == D3D12_GL_SOURCE_ROOT_UAV,
                            b->stride, &view);
                    if (view) object = &view->IUnknown_iface;
                    if (source == D3D12_GL_SOURCE_ROOT_UAV && argument->address
                            && writes->address_count < ARRAY_SIZE(writes->addresses))
                        writes->addresses[writes->address_count++] = argument->address;
                    break;
                case D3D12_GL_SOURCE_STATIC_SAMPLER:
                    object = (IUnknown *)root->static_samplers[parameter].state;
                    IUnknown_AddRef(object);
                    break;
            }
            switch (b->type)
            {
                case D3D12_DESCRIPTOR_RANGE_TYPE_CBV:
                    cbs[slot] = s->constant_buffers[slot];
                    break;
                case D3D12_DESCRIPTOR_RANGE_TYPE_SRV:
                    srvs[slot] = (struct gl_view *)object;
                    break;
                case D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER:
                    samplers[slot] = (struct gl_sampler *)object;
                    break;
                case D3D12_DESCRIPTOR_RANGE_TYPE_UAV:
                    d3d12_gl_view_release(uavs[slot]);
                    uavs[slot] = (struct gl_view *)object;
                    uav_first = min(uav_first, slot);
                    have_uavs = TRUE;
                    break;
            }
        }
        if (FAILED(hr))
        {
            release_views(srvs, ARRAY_SIZE(srvs));
            release_samplers(samplers, ARRAY_SIZE(samplers));
            break;
        }
        if (s->offset_buffer)
        {
            cbs[s->offset_slot] = s->offset_buffer;
            cb_count = max(cb_count, s->offset_slot + 1);
        }
        /* Every slot the shader can read is set, so nothing from an earlier pipeline stays bound. */
        srv_count = max(srv_count, s->srv_bound);
        sampler_count = max(sampler_count, s->sampler_bound);
        cb_count = max(cb_count, s->cb_bound);
        s->srv_bound = srv_count;
        s->sampler_bound = sampler_count;
        s->cb_bound = cb_count;
        if (cb_count) d3d12_gl_set_constant_buffers(device, stage, 0, cb_count, cbs);
        if (srv_count) d3d12_gl_set_shader_resources(device, stage, 0, srv_count, srvs);
        if (sampler_count) d3d12_gl_set_samplers(device, stage, 0, sampler_count, samplers);
        release_views(srvs, ARRAY_SIZE(srvs));
        release_samplers(samplers, ARRAY_SIZE(samplers));
    }

    if (SUCCEEDED(hr))
    {
        if (pipeline->compute)
        {
            if (have_uavs) d3d12_gl_set_compute_uavs(device, 0, device->uav_slot_count, uavs, counts);
        }
        else if (have_uavs)
        {
            uav_first = max(uav_first, rtv_count);
            d3d12_gl_set_render_targets_and_uavs(device, rtv_count, rtvs, dsv, uav_first,
                    device->uav_slot_count - uav_first, &uavs[uav_first], &counts[uav_first]);
        }
        else d3d12_gl_set_render_targets(device, rtv_count, rtvs, dsv);
    }
    release_views(uavs, ARRAY_SIZE(uavs));
    if (FAILED(hr))
    {
        release_views(writes->counter_views, writes->counter_count);
        memset(writes, 0, sizeof(*writes));
    }
    d3d12_gl_perf.general_bind_ticks += d3d12_gl_perf_ticks() - start;
    return hr;
}
