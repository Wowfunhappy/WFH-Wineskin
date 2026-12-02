/* General D3D12 root signatures, pipelines and resource binding for the D3D12 frontend.
 * Licensed under the GNU LGPL version 2.1 or (at your option) any later version.
 *
 * Every shader stage is translated by vkd3d-shader into shader model 5.0 bytecode for the Direct3D 11
 * device. Each descriptor the shader declares gets a Direct3D 11 slot of its type in that stage, and the
 * pipeline records where the slot's value comes from: a descriptor-table entry, a root descriptor, root
 * constants or a static sampler. Before each draw or dispatch, d3d12_gl_general_bind_resources() reads
 * those sources from the bound root arguments and binds them.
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
/* The most UAV slots a Direct3D 11 device has; it binds device->uav_slot_count of them. */
#define GENERAL_UAV_SLOTS D3D11_1_UAV_SLOT_COUNT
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
    for (i = 0; i < root->parameter_count; ++i) free(root->parameters[i].ranges);
    for (i = 0; i < root->static_sampler_count; ++i)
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
static HRESULT find_source(const struct d3d12_gl_general_root *root, enum d3d12_gl_stage stage,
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
    if (stage->shader) ID3D11DeviceChild_Release(stage->shader);
    for (i = 0; i < ARRAY_SIZE(stage->constant_buffers); ++i)
    {
        if (stage->constant_buffers[i]) ID3D11Buffer_Release(stage->constant_buffers[i]);
        free(stage->constant_shadow[i]);
    }
    free(stage->bindings);
    memset(stage, 0, sizeof(*stage));
}

/* Translates one stage's shader and records its bindings. The stage's UAVs take the Direct3D 11 UAV slots
 * from *uav_next up to uav_limit (pixel shaders share the slots with render targets); *uav_next gets the
 * first slot after them. */
static HRESULT translate_stage(struct d3d12_gl_device *device, const struct d3d12_gl_general_root *root,
        enum d3d12_gl_stage stage, const D3D12_SHADER_BYTECODE *bytecode, UINT *uav_next, UINT uav_limit,
        struct d3d12_gl_general_stage *out, struct vkd3d_shader_code *translated)
{
    struct vkd3d_shader_scan_descriptor_info descriptors = {VKD3D_SHADER_STRUCTURE_TYPE_SCAN_DESCRIPTOR_INFO};
    struct vkd3d_shader_interface_info interface_info = {VKD3D_SHADER_STRUCTURE_TYPE_INTERFACE_INFO};
    struct vkd3d_shader_compile_info info = {VKD3D_SHADER_STRUCTURE_TYPE_COMPILE_INFO};
    UINT next_slot[4] = {0, 0, 0, 0}, slot_limit[4], i, j, count, binding_count = 0;
    UINT srv_stride[GENERAL_SRV_SLOTS] = {0}, uav_stride[GENERAL_UAV_SLOTS] = {0};
    struct vkd3d_shader_resource_binding *bindings = NULL;
    char *messages = NULL;
    HRESULT hr = S_OK;
    int ret;

    memset(translated, 0, sizeof(*translated));
    slot_limit[D3D12_DESCRIPTOR_RANGE_TYPE_SRV] = GENERAL_SRV_SLOTS;
    slot_limit[D3D12_DESCRIPTOR_RANGE_TYPE_UAV] = min(uav_limit, GENERAL_UAV_SLOTS);
    slot_limit[D3D12_DESCRIPTOR_RANGE_TYPE_CBV] = GENERAL_CB_SLOTS;
    slot_limit[D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER] = GENERAL_SAMPLER_SLOTS;
    next_slot[D3D12_DESCRIPTOR_RANGE_TYPE_UAV] = min(*uav_next, slot_limit[D3D12_DESCRIPTOR_RANGE_TYPE_UAV]);

    info.source.code = bytecode->pShaderBytecode;
    info.source.size = bytecode->BytecodeLength;
    info.source_type = dxbc_has_chunk(bytecode, TAG('D','X','I','L'))
            ? VKD3D_SHADER_SOURCE_DXBC_DXIL : VKD3D_SHADER_SOURCE_DXBC_TPF;
    info.target_type = VKD3D_SHADER_TARGET_DXBC_TPF;
    info.log_level = VKD3D_SHADER_LOG_WARNING;
    info.next = &descriptors;
    if ((ret = vkd3d_shader_scan(&info, &messages)) < 0)
    {
        WARN("Stage %u: scan failed, ret %d: %s\n", stage, ret, debugstr_a(messages));
        vkd3d_shader_free_messages(messages);
        return E_INVALIDARG;
    }
    vkd3d_shader_free_messages(messages);
    messages = NULL;

    if (descriptors.descriptor_count && !(bindings = calloc(descriptors.descriptor_count, sizeof(*bindings))))
    { hr = E_OUTOFMEMORY; goto done; }
    for (i = 0, count = 0; i < descriptors.descriptor_count; ++i)
    {
        UINT n = descriptors.descriptors[i].count;
        count += n == ~0u ? GENERAL_SRV_SLOTS : n;
    }
    if (count && !(out->bindings = calloc(count, sizeof(*out->bindings)))) { hr = E_OUTOFMEMORY; goto done; }

    for (i = 0; i < descriptors.descriptor_count; ++i)
    {
        const struct vkd3d_shader_descriptor_info *d = &descriptors.descriptors[i];
        D3D12_DESCRIPTOR_RANGE_TYPE type = descriptor_class(d->type);
        UINT n = d->count, first_slot = next_slot[type];

        if (n == ~0u)
        {
            /* An unbounded array reaches the registers the root signature provides from its first one on,
             * within the slots its stage has left. */
            struct d3d12_gl_general_binding probe;
            UINT limit = slot_limit[type] - next_slot[type];
            for (n = 0; n < limit; ++n)
            {
                memset(&probe, 0, sizeof(probe));
                if (FAILED(find_source(root, stage, type, d->register_space, d->register_index + n, &probe))) break;
            }
            if (!n) n = 1;
            TRACE("Stage %u: unbounded %u array at register %u, space %u, has %u descriptors.\n",
                    stage, type, d->register_index, d->register_space, n);
        }
        if (!n || n > slot_limit[type] - next_slot[type])
        {
            WARN("Stage %u: %u descriptors of type %u exceed the %u Direct3D 11 slots.\n", stage, n, type, slot_limit[type]);
            hr = E_NOTIMPL;
            goto done;
        }
        for (j = 0; j < n; ++j)
        {
            struct d3d12_gl_general_binding *binding = &out->bindings[out->binding_count];
            memset(binding, 0, sizeof(*binding));
            binding->type = type;
            binding->slot = first_slot + j;
            binding->counter = !!(d->flags & VKD3D_SHADER_DESCRIPTOR_INFO_FLAG_UAV_COUNTER);
            if (FAILED(hr = find_source(root, stage, type, d->register_space, d->register_index + j, binding)))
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

    interface_info.bindings = bindings;
    interface_info.binding_count = binding_count;
    info.next = &interface_info;
    if ((ret = vkd3d_shader_compile(&info, translated, &messages)) < 0)
    {
        WARN("Stage %u: translation failed, ret %d: %s\n", stage, ret, debugstr_a(messages));
        hr = ret == VKD3D_ERROR_NOT_IMPLEMENTED ? E_NOTIMPL : E_INVALIDARG;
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
    vkd3d_shader_free_scan_descriptor_info(&descriptors);
    free(bindings);
    if (FAILED(hr)) vkd3d_shader_free_shader_code(translated);
    else *uav_next = next_slot[D3D12_DESCRIPTOR_RANGE_TYPE_UAV];
    return hr;
}

/* Pipelines. */

void d3d12_gl_general_pipeline_destroy(struct d3d12_gl_general_pipeline *pipeline)
{
    UINT i;
    if (!pipeline) return;
    for (i = 0; i < D3D12_GL_STAGE_COUNT; ++i) stage_cleanup(&pipeline->stages[i]);
    if (pipeline->stream_output) ID3D11GeometryShader_Release(pipeline->stream_output);
    if (pipeline->input_layout) ID3D11InputLayout_Release(pipeline->input_layout);
    if (pipeline->rasterizer) ID3D11RasterizerState_Release(pipeline->rasterizer);
    if (pipeline->blend) ID3D11BlendState_Release(pipeline->blend);
    if (pipeline->depth) ID3D11DepthStencilState_Release(pipeline->depth);
    free(pipeline);
}

static HRESULT create_stage_shader(struct d3d12_gl_device *device, enum d3d12_gl_stage stage,
        const struct vkd3d_shader_code *code, struct d3d12_gl_general_stage *out)
{
    ID3D11Device *d3d11 = device->d3d11_device;
    switch (stage)
    {
        case D3D12_GL_STAGE_VS: return ID3D11Device_CreateVertexShader(d3d11, code->code, code->size, NULL, (ID3D11VertexShader **)&out->shader);
        case D3D12_GL_STAGE_HS: return ID3D11Device_CreateHullShader(d3d11, code->code, code->size, NULL, (ID3D11HullShader **)&out->shader);
        case D3D12_GL_STAGE_DS: return ID3D11Device_CreateDomainShader(d3d11, code->code, code->size, NULL, (ID3D11DomainShader **)&out->shader);
        case D3D12_GL_STAGE_GS: return ID3D11Device_CreateGeometryShader(d3d11, code->code, code->size, NULL, (ID3D11GeometryShader **)&out->shader);
        case D3D12_GL_STAGE_PS: return ID3D11Device_CreatePixelShader(d3d11, code->code, code->size, NULL, (ID3D11PixelShader **)&out->shader);
        case D3D12_GL_STAGE_CS: return ID3D11Device_CreateComputeShader(d3d11, code->code, code->size, NULL, (ID3D11ComputeShader **)&out->shader);
        default: return E_INVALIDARG;
    }
}

static HRESULT create_constant_buffers(struct d3d12_gl_device *device, struct d3d12_gl_general_stage *stage)
{
    D3D11_BUFFER_DESC desc = {0, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER};
    HRESULT hr;
    UINT i;

    for (i = 0; i < stage->binding_count; ++i)
    {
        const struct d3d12_gl_general_binding *binding = &stage->bindings[i];
        if (binding->type != D3D12_DESCRIPTOR_RANGE_TYPE_CBV) continue;
        desc.ByteWidth = min(binding->size, D3D11_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16);
        stage->constant_size[binding->slot] = desc.ByteWidth;
        if (FAILED(hr = ID3D11Device_CreateBuffer(device->d3d11_device, &desc, NULL,
                &stage->constant_buffers[binding->slot]))) return hr;
    }
    return S_OK;
}

HRESULT d3d12_gl_general_compute_create(struct d3d12_gl_device *device, const D3D12_COMPUTE_PIPELINE_STATE_DESC *desc,
        const struct d3d12_gl_general_root *root, struct d3d12_gl_general_pipeline **out)
{
    struct d3d12_gl_general_pipeline *pipeline;
    struct vkd3d_shader_code code;
    UINT uav_next = 0;
    HRESULT hr;

    *out = NULL;
    if (!desc->CS.pShaderBytecode || !desc->CS.BytecodeLength) return E_INVALIDARG;
    if (!(pipeline = calloc(1, sizeof(*pipeline)))) return E_OUTOFMEMORY;
    pipeline->compute = TRUE;
    if (SUCCEEDED(hr = translate_stage(device, root, D3D12_GL_STAGE_CS, &desc->CS, &uav_next, device->uav_slot_count,
            &pipeline->stages[D3D12_GL_STAGE_CS], &code)))
    {
        hr = create_stage_shader(device, D3D12_GL_STAGE_CS, &code, &pipeline->stages[D3D12_GL_STAGE_CS]);
        vkd3d_shader_free_shader_code(&code);
    }
    if (SUCCEEDED(hr)) hr = create_constant_buffers(device, &pipeline->stages[D3D12_GL_STAGE_CS]);
    if (FAILED(hr)) d3d12_gl_general_pipeline_destroy(pipeline);
    else *out = pipeline;
    return hr;
}

static HRESULT create_blend_state(struct d3d12_gl_device *device, const D3D12_BLEND_DESC *src, UINT rt_count,
        BOOL pixel_shader, ID3D11BlendState **out)
{
    D3D11_BLEND_DESC1 desc1 = {0};
    ID3D11Device1 *device1;
    BOOL logic_op = FALSE;
    HRESULT hr;
    UINT i;

    desc1.AlphaToCoverageEnable = src->AlphaToCoverageEnable;
    desc1.IndependentBlendEnable = src->IndependentBlendEnable;
    for (i = 0; i < 8; ++i)
    {
        const D3D12_RENDER_TARGET_BLEND_DESC *rt = &src->RenderTarget[src->IndependentBlendEnable ? i : 0];
        D3D11_RENDER_TARGET_BLEND_DESC1 *dst = &desc1.RenderTarget[i];

        dst->SrcBlend = dst->SrcBlendAlpha = D3D11_BLEND_ONE;
        dst->DestBlend = dst->DestBlendAlpha = D3D11_BLEND_ZERO;
        dst->BlendOp = dst->BlendOpAlpha = D3D11_BLEND_OP_ADD;
        dst->LogicOp = D3D11_LOGIC_OP_NOOP;
        dst->RenderTargetWriteMask = pixel_shader ? D3D11_COLOR_WRITE_ENABLE_ALL : 0;
        if (i >= rt_count && src->IndependentBlendEnable) continue;
        if (rt->BlendEnable && rt->LogicOpEnable) return E_INVALIDARG;
        if (rt->BlendEnable && (rt->SrcBlend > D3D12_BLEND_INV_SRC1_ALPHA || rt->DestBlend > D3D12_BLEND_INV_SRC1_ALPHA
                || rt->SrcBlendAlpha > D3D12_BLEND_INV_SRC1_ALPHA || rt->DestBlendAlpha > D3D12_BLEND_INV_SRC1_ALPHA))
            return E_NOTIMPL;
        dst->BlendEnable = rt->BlendEnable;
        if (rt->BlendEnable)
        {
            dst->SrcBlend = (D3D11_BLEND)rt->SrcBlend;
            dst->DestBlend = (D3D11_BLEND)rt->DestBlend;
            dst->BlendOp = (D3D11_BLEND_OP)rt->BlendOp;
            dst->SrcBlendAlpha = (D3D11_BLEND)rt->SrcBlendAlpha;
            dst->DestBlendAlpha = (D3D11_BLEND)rt->DestBlendAlpha;
            dst->BlendOpAlpha = (D3D11_BLEND_OP)rt->BlendOpAlpha;
        }
        dst->LogicOpEnable = rt->LogicOpEnable;
        if (rt->LogicOpEnable)
        {
            dst->LogicOp = (D3D11_LOGIC_OP)rt->LogicOp;
            logic_op = TRUE;
        }
        /* Without a pixel shader nothing writes the render targets. */
        dst->RenderTargetWriteMask = pixel_shader ? rt->RenderTargetWriteMask : 0;
    }
    if (SUCCEEDED(ID3D11Device_QueryInterface(device->d3d11_device, &IID_ID3D11Device1, (void **)&device1)))
    {
        hr = ID3D11Device1_CreateBlendState1(device1, &desc1, (ID3D11BlendState1 **)out);
        ID3D11Device1_Release(device1);
        return hr;
    }
    if (logic_op) return E_NOTIMPL;
    {
        D3D11_BLEND_DESC desc = {desc1.AlphaToCoverageEnable, desc1.IndependentBlendEnable};
        for (i = 0; i < 8; ++i)
        {
            desc.RenderTarget[i].BlendEnable = desc1.RenderTarget[i].BlendEnable;
            desc.RenderTarget[i].SrcBlend = desc1.RenderTarget[i].SrcBlend;
            desc.RenderTarget[i].DestBlend = desc1.RenderTarget[i].DestBlend;
            desc.RenderTarget[i].BlendOp = desc1.RenderTarget[i].BlendOp;
            desc.RenderTarget[i].SrcBlendAlpha = desc1.RenderTarget[i].SrcBlendAlpha;
            desc.RenderTarget[i].DestBlendAlpha = desc1.RenderTarget[i].DestBlendAlpha;
            desc.RenderTarget[i].BlendOpAlpha = desc1.RenderTarget[i].BlendOpAlpha;
            desc.RenderTarget[i].RenderTargetWriteMask = desc1.RenderTarget[i].RenderTargetWriteMask;
        }
        return ID3D11Device_CreateBlendState(device->d3d11_device, &desc, out);
    }
}

static BOOL stencil_face_valid(const D3D12_DEPTH_STENCILOP_DESC *face)
{
    return face->StencilFailOp >= D3D12_STENCIL_OP_KEEP && face->StencilFailOp <= D3D12_STENCIL_OP_DECR
            && face->StencilDepthFailOp >= D3D12_STENCIL_OP_KEEP && face->StencilDepthFailOp <= D3D12_STENCIL_OP_DECR
            && face->StencilPassOp >= D3D12_STENCIL_OP_KEEP && face->StencilPassOp <= D3D12_STENCIL_OP_DECR
            && face->StencilFunc >= D3D12_COMPARISON_FUNC_NEVER && face->StencilFunc <= D3D12_COMPARISON_FUNC_ALWAYS;
}

HRESULT d3d12_gl_general_graphics_create(struct d3d12_gl_device *device, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc,
        const struct d3d12_gl_general_root *root, struct d3d12_gl_general_pipeline **out)
{
    const D3D12_SHADER_BYTECODE *stages[D3D12_GL_STAGE_CS] = {&desc->VS, &desc->HS, &desc->DS, &desc->GS, &desc->PS};
    D3D11_INPUT_ELEMENT_DESC elements[D3D12_IA_VERTEX_INPUT_STRUCTURE_ELEMENT_COUNT];
    D3D11_SO_DECLARATION_ENTRY so_entries[D3D11_SO_STREAM_COUNT * D3D11_SO_OUTPUT_COMPONENT_COUNT];
    struct vkd3d_shader_code codes[D3D12_GL_STAGE_CS] = {{0}}, *so_code;
    D3D11_RASTERIZER_DESC rasterizer = {0};
    D3D11_DEPTH_STENCIL_DESC depth = {0};
    struct d3d12_gl_general_pipeline *pipeline;
    UINT i, rt_count = desc->NumRenderTargets, uav_next;
    HRESULT hr = S_OK;

    *out = NULL;
    if (!desc->VS.pShaderBytecode || !desc->VS.BytecodeLength) return E_INVALIDARG;
    if (!!desc->HS.BytecodeLength != !!desc->DS.BytecodeLength) return E_INVALIDARG;
    if (rt_count > D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT) return E_INVALIDARG;
    if (desc->InputLayout.NumElements > ARRAY_SIZE(elements)
            || (desc->InputLayout.NumElements && !desc->InputLayout.pInputElementDescs)) return E_INVALIDARG;
    if (desc->InputLayout.NumElements && !(root->flags & D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT))
        return E_INVALIDARG;
    if (desc->StreamOutput.NumEntries > ARRAY_SIZE(so_entries)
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
    pipeline->rt_count = rt_count;
    pipeline->dsv_format = desc->DSVFormat;
    pipeline->topology_type = desc->PrimitiveTopologyType;
    pipeline->strip_cut = desc->IBStripCutValue;
    pipeline->rasterized_stream = desc->StreamOutput.NumEntries ? desc->StreamOutput.RasterizedStream : 0;

    /* The graphics stages' UAVs share the output merger's slots after the render targets, each stage's after
     * those of the stages before it. The pixel shader's UAVs take slots, and a vertex, hull, domain or
     * geometry shader's where Direct3D 11 stores through them in that stage (device->uav_shader_stages); a
     * pipeline whose shader of another stage has UAVs is not supported. */
    uav_next = rt_count;
    for (i = 0; i < D3D12_GL_STAGE_CS; ++i)
    {
        static const D3D12_SHADER_VISIBILITY visibility[D3D12_GL_STAGE_CS] =
        {
            D3D12_SHADER_VISIBILITY_VERTEX, D3D12_SHADER_VISIBILITY_HULL, D3D12_SHADER_VISIBILITY_DOMAIN,
            D3D12_SHADER_VISIBILITY_GEOMETRY, D3D12_SHADER_VISIBILITY_PIXEL,
        };
        BOOL uavs = i == D3D12_GL_STAGE_PS || (device->uav_shader_stages & (1u << visibility[i]));

        if (!stages[i]->BytecodeLength) continue;
        if (!stages[i]->pShaderBytecode) { hr = E_INVALIDARG; goto done; }
        if (FAILED(hr = translate_stage(device, root, i, stages[i], &uav_next,
                uavs ? device->uav_slot_count : uav_next, &pipeline->stages[i], &codes[i])))
            goto done;
        if (FAILED(hr = create_stage_shader(device, i, &codes[i], &pipeline->stages[i]))) goto done;
        if (FAILED(hr = create_constant_buffers(device, &pipeline->stages[i]))) goto done;
    }

    if (desc->StreamOutput.NumEntries)
    {
        /* Direct3D 11 streams out through a geometry shader; a vertex shader's outputs go through the
         * pass-through geometry shader made from the vertex shader itself. */
        so_code = codes[D3D12_GL_STAGE_GS].size ? &codes[D3D12_GL_STAGE_GS]
                : codes[D3D12_GL_STAGE_DS].size ? &codes[D3D12_GL_STAGE_DS] : &codes[D3D12_GL_STAGE_VS];
        for (i = 0; i < desc->StreamOutput.NumEntries; ++i)
        {
            const D3D12_SO_DECLARATION_ENTRY *e = &desc->StreamOutput.pSODeclaration[i];
            so_entries[i].Stream = e->Stream;
            so_entries[i].SemanticName = e->SemanticName;
            so_entries[i].SemanticIndex = e->SemanticIndex;
            so_entries[i].StartComponent = e->StartComponent;
            so_entries[i].ComponentCount = e->ComponentCount;
            so_entries[i].OutputSlot = e->OutputSlot;
        }
        for (i = 0; i < desc->StreamOutput.NumStrides && i < D3D12_SO_BUFFER_SLOT_COUNT; ++i)
            pipeline->so_strides[i] = desc->StreamOutput.pBufferStrides[i];
        for (i = 0; i < desc->StreamOutput.NumEntries; ++i)
            if (desc->StreamOutput.pSODeclaration[i].OutputSlot < D3D12_SO_BUFFER_SLOT_COUNT)
                pipeline->so_streams[desc->StreamOutput.pSODeclaration[i].OutputSlot]
                        = desc->StreamOutput.pSODeclaration[i].Stream;
        if (codes[D3D12_GL_STAGE_GS].size) pipeline->so_vertices = scan_output_vertices(&codes[D3D12_GL_STAGE_GS]);
        else if (codes[D3D12_GL_STAGE_HS].size) pipeline->so_vertices = scan_output_vertices(&codes[D3D12_GL_STAGE_HS]);
        if (FAILED(hr = ID3D11Device_CreateGeometryShaderWithStreamOutput(device->d3d11_device, so_code->code,
                so_code->size, so_entries, desc->StreamOutput.NumEntries, desc->StreamOutput.pBufferStrides,
                desc->StreamOutput.NumStrides, desc->StreamOutput.RasterizedStream, NULL, &pipeline->stream_output)))
            goto done;
    }

    for (i = 0; i < desc->InputLayout.NumElements; ++i)
    {
        const D3D12_INPUT_ELEMENT_DESC *e = &desc->InputLayout.pInputElementDescs[i];
        elements[i].SemanticName = e->SemanticName;
        elements[i].SemanticIndex = e->SemanticIndex;
        elements[i].Format = e->Format;
        elements[i].InputSlot = e->InputSlot;
        elements[i].AlignedByteOffset = e->AlignedByteOffset;
        elements[i].InputSlotClass = (D3D11_INPUT_CLASSIFICATION)e->InputSlotClass;
        elements[i].InstanceDataStepRate = e->InstanceDataStepRate;
    }
    if (desc->InputLayout.NumElements && FAILED(hr = ID3D11Device_CreateInputLayout(device->d3d11_device, elements,
            desc->InputLayout.NumElements, codes[D3D12_GL_STAGE_VS].code, codes[D3D12_GL_STAGE_VS].size,
            &pipeline->input_layout))) goto done;

    rasterizer.FillMode = (D3D11_FILL_MODE)desc->RasterizerState.FillMode;
    rasterizer.CullMode = (D3D11_CULL_MODE)desc->RasterizerState.CullMode;
    rasterizer.FrontCounterClockwise = desc->RasterizerState.FrontCounterClockwise;
    rasterizer.DepthBias = desc->RasterizerState.DepthBias;
    rasterizer.DepthBiasClamp = desc->RasterizerState.DepthBiasClamp;
    rasterizer.SlopeScaledDepthBias = desc->RasterizerState.SlopeScaledDepthBias;
    rasterizer.DepthClipEnable = desc->RasterizerState.DepthClipEnable;
    rasterizer.ScissorEnable = TRUE; /* D3D12 rasterization always applies scissors. */
    rasterizer.MultisampleEnable = desc->RasterizerState.MultisampleEnable;
    rasterizer.AntialiasedLineEnable = desc->RasterizerState.AntialiasedLineEnable;
    if (desc->RasterizerState.ForcedSampleCount)
    {
        D3D11_RASTERIZER_DESC1 rasterizer1;
        ID3D11Device1 *device1;

        memcpy(&rasterizer1, &rasterizer, sizeof(rasterizer));
        rasterizer1.ForcedSampleCount = desc->RasterizerState.ForcedSampleCount;
        if (FAILED(hr = ID3D11Device_QueryInterface(device->d3d11_device, &IID_ID3D11Device1, (void **)&device1)))
            goto done;
        hr = ID3D11Device1_CreateRasterizerState1(device1, &rasterizer1, (ID3D11RasterizerState1 **)&pipeline->rasterizer);
        ID3D11Device1_Release(device1);
        if (FAILED(hr)) goto done;
    }
    else if (FAILED(hr = ID3D11Device_CreateRasterizerState(device->d3d11_device, &rasterizer, &pipeline->rasterizer)))
        goto done;

    if (FAILED(hr = create_blend_state(device, &desc->BlendState, rt_count, !!desc->PS.BytecodeLength,
            &pipeline->blend))) goto done;

    /* The depth buffer bound at draw time decides; a pipeline whose DSV format is unknown still tests it. */
    depth.DepthEnable = desc->DepthStencilState.DepthEnable;
    depth.DepthWriteMask = depth.DepthEnable ? (D3D11_DEPTH_WRITE_MASK)desc->DepthStencilState.DepthWriteMask
            : D3D11_DEPTH_WRITE_MASK_ZERO;
    depth.DepthFunc = depth.DepthEnable ? (D3D11_COMPARISON_FUNC)desc->DepthStencilState.DepthFunc : D3D11_COMPARISON_ALWAYS;
    depth.StencilEnable = desc->DepthStencilState.StencilEnable;
    depth.StencilReadMask = desc->DepthStencilState.StencilReadMask;
    depth.StencilWriteMask = desc->DepthStencilState.StencilWriteMask;
    depth.FrontFace.StencilFailOp = depth.FrontFace.StencilDepthFailOp = depth.FrontFace.StencilPassOp = D3D11_STENCIL_OP_KEEP;
    depth.FrontFace.StencilFunc = D3D11_COMPARISON_ALWAYS;
    depth.BackFace = depth.FrontFace;
    if (depth.StencilEnable)
    {
        memcpy(&depth.FrontFace, &desc->DepthStencilState.FrontFace, sizeof(depth.FrontFace));
        memcpy(&depth.BackFace, &desc->DepthStencilState.BackFace, sizeof(depth.BackFace));
    }
    hr = ID3D11Device_CreateDepthStencilState(device->d3d11_device, &depth, &pipeline->depth);

done:
    for (i = 0; i < D3D12_GL_STAGE_CS; ++i) vkd3d_shader_free_shader_code(&codes[i]);
    if (FAILED(hr)) d3d12_gl_general_pipeline_destroy(pipeline);
    else *out = pipeline;
    return hr;
}

/* Binding. */

/* Indexed strip draws restart at the all-ones index unless the pipeline's
 * IBStripCutValue is DISABLED (a WINESKIN private-data GUID on the D3D11
 * context, applied by wined3d). The frontend sets it, and depth bounds, only
 * when they differ from what it set last. */
void d3d12_gl_set_strip_cut(struct d3d12_gl_device *device, D3D12_INDEX_BUFFER_STRIP_CUT_VALUE strip_cut)
{
    static const GUID primitive_restart_guid =
            {0x3a9f6c12, 0x8e4b, 0x4d27, {0xb1, 0xf5, 0x6c, 0x0d, 0x92, 0xe4, 0xa7, 0x13}};
    BOOL enable = strip_cut != D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;

    if (device->strip_cut_known && device->primitive_restart == enable) return;
    ID3D11DeviceContext_SetPrivateData(device->d3d11_context, &primitive_restart_guid, sizeof(enable), &enable);
    device->primitive_restart = enable;
    device->strip_cut_known = TRUE;
}

/* Bounds are tested only where wined3d can (OPTIONS2.DepthBoundsTestSupported); disabled bounds are
 * equal whatever their values. */
void d3d12_gl_set_depth_bounds(struct d3d12_gl_device *device, BOOL enable, FLOAT min, FLOAT max)
{
    struct wine_d3d12_gl_depth_bounds bounds = {!!enable, min, max};

    if (!device->depth_bounds_supported) return;
    if (device->depth_bounds_known && device->depth_bounds_enable == bounds.enable
            && (!bounds.enable || (device->depth_bounds_min == min && device->depth_bounds_max == max)))
        return;
    ID3D11DeviceContext_SetPrivateData(device->d3d11_context, &GUID_WineD3D12GLDepthBounds,
            sizeof(bounds), &bounds);
    device->depth_bounds_enable = bounds.enable;
    device->depth_bounds_min = min;
    device->depth_bounds_max = max;
    device->depth_bounds_known = TRUE;
}

/* ClearState() of the Direct3D 11 context: what the frontend set of primitive restart and depth bounds
 * is unknown after it. */
void d3d12_gl_clear_state(struct d3d12_gl_device *device)
{
    ID3D11DeviceContext_ClearState(device->d3d11_context);
    device->strip_cut_known = device->depth_bounds_known = FALSE;
}

/* Primitive restart on and depth bounds off, as Direct3D 11 has them. */
void d3d12_gl_reset_hidden_state(struct d3d12_gl_device *device)
{
    d3d12_gl_set_strip_cut(device, D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFF);
    d3d12_gl_set_depth_bounds(device, FALSE, 0.0f, 1.0f);
}

void d3d12_gl_general_bind_pipeline(struct d3d12_gl_device *device, const struct d3d12_gl_general_pipeline *pipeline,
        const float blend_factor[4], UINT stencil_ref)
{
    ID3D11DeviceContext *context = device->d3d11_context;
    const struct d3d12_gl_general_stage *s = pipeline->stages;

    if (pipeline->compute)
    {
        ID3D11DeviceContext_CSSetShader(context, (ID3D11ComputeShader *)s[D3D12_GL_STAGE_CS].shader, NULL, 0);
        return;
    }
    ID3D11DeviceContext_VSSetShader(context, (ID3D11VertexShader *)s[D3D12_GL_STAGE_VS].shader, NULL, 0);
    ID3D11DeviceContext_HSSetShader(context, (ID3D11HullShader *)s[D3D12_GL_STAGE_HS].shader, NULL, 0);
    ID3D11DeviceContext_DSSetShader(context, (ID3D11DomainShader *)s[D3D12_GL_STAGE_DS].shader, NULL, 0);
    ID3D11DeviceContext_GSSetShader(context, pipeline->stream_output ? pipeline->stream_output
            : (ID3D11GeometryShader *)s[D3D12_GL_STAGE_GS].shader, NULL, 0);
    ID3D11DeviceContext_PSSetShader(context, (ID3D11PixelShader *)s[D3D12_GL_STAGE_PS].shader, NULL, 0);
    ID3D11DeviceContext_IASetInputLayout(context, pipeline->input_layout);
    ID3D11DeviceContext_RSSetState(context, pipeline->rasterizer);
    ID3D11DeviceContext_OMSetBlendState(context, pipeline->blend, blend_factor, pipeline->sample_mask);
    ID3D11DeviceContext_OMSetDepthStencilState(context, pipeline->depth, stencil_ref);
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
    if (bytes) memcpy(shadow, data, bytes);
    if (used > bytes) memset(shadow + bytes, 0, used - bytes);
    s->constant_used[slot] = bytes;
    ID3D11DeviceContext_UpdateSubresource(device->d3d11_context, (ID3D11Resource *)s->constant_buffers[slot],
            0, NULL, shadow, 0, 0);
    return S_OK;
}

/* Fills a pipeline-owned constant buffer from GPU memory (or with zeros for a null address). */
static HRESULT update_constant_buffer(struct d3d12_gl_device *device, struct d3d12_gl_general_stage *s, UINT slot,
        D3D12_GPU_VIRTUAL_ADDRESS address, UINT64 size)
{
    struct d3d12_gl_buffer_reference reference = {0};
    ID3D11Buffer *cb = s->constant_buffers[slot];
    UINT cb_size = s->constant_size[slot];
    D3D11_BOX box = {0, 0, 0, 0, 1, 1};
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
        /* Only the view's bytes are copied: what a shader reads past a view's size is undefined. */
        box.left = (UINT)reference.offset;
        box.right = box.left + bytes;
        free(s->constant_shadow[slot]);
        s->constant_shadow[slot] = NULL;
        ID3D11DeviceContext_CopySubresourceRegion(device->d3d11_context, (ID3D11Resource *)cb, 0, 0, 0, 0,
                (ID3D11Resource *)reference.buffer, 0, &box);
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

/* A view of a root SRV or UAV: a buffer from the given address to its end, raw or structured as the shader
 * declares it. */
static HRESULT root_buffer_view(struct d3d12_gl_device *device, D3D12_GPU_VIRTUAL_ADDRESS address, BOOL uav,
        UINT stride, IUnknown **out)
{
    struct d3d12_gl_buffer_reference reference = {0};
    D3D11_BUFFER_DESC buffer_desc;
    UINT element = stride ? stride : 4, offset;
    ID3D11Buffer *buffer = NULL;
    HRESULT hr;

    *out = NULL;
    if (!address) return S_OK;
    ++d3d12_gl_perf.general_views_created;
    if (FAILED(hr = d3d12_gl_buffer_reference_acquire(device, address, &reference))) return hr;
    /* CPU-visible memory is read through its GPU copy. */
    if (FAILED(hr = d3d12_gl_buffer_gpu_copy(device, &reference, &buffer, &offset))) goto done;
    reference.buffer = buffer;
    reference.offset = offset;
    if (reference.offset % element) { hr = E_NOTIMPL; goto done; }
    ID3D11Buffer_GetDesc(reference.buffer, &buffer_desc);
    if (uav)
    {
        D3D11_UNORDERED_ACCESS_VIEW_DESC desc = {stride ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R32_TYPELESS,
                D3D11_UAV_DIMENSION_BUFFER};
        desc.Buffer.FirstElement = (UINT)(reference.offset / element);
        desc.Buffer.NumElements = (UINT)((buffer_desc.ByteWidth - reference.offset) / element);
        desc.Buffer.Flags = stride ? 0 : D3D11_BUFFER_UAV_FLAG_RAW;
        hr = ID3D11Device_CreateUnorderedAccessView(device->d3d11_device, (ID3D11Resource *)reference.buffer,
                &desc, (ID3D11UnorderedAccessView **)out);
    }
    else
    {
        D3D11_SHADER_RESOURCE_VIEW_DESC desc = {stride ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R32_TYPELESS,
                D3D11_SRV_DIMENSION_BUFFEREX};
        desc.BufferEx.FirstElement = (UINT)(reference.offset / element);
        desc.BufferEx.NumElements = (UINT)((buffer_desc.ByteWidth - reference.offset) / element);
        desc.BufferEx.Flags = stride ? 0 : D3D11_BUFFEREX_SRV_FLAG_RAW;
        hr = ID3D11Device_CreateShaderResourceView(device->d3d11_device, (ID3D11Resource *)reference.buffer,
                &desc, (ID3D11ShaderResourceView **)out);
    }
done:
    if (buffer) ID3D11Buffer_Release(buffer);
    d3d12_gl_buffer_reference_release(&reference);
    return hr;
}

static void release_array(IUnknown **objects, UINT count)
{
    UINT i;
    for (i = 0; i < count; ++i) if (objects[i]) IUnknown_Release(objects[i]);
}

/* A UAV counter's value, read from its D3D12 counter resource for the Direct3D 11 hidden counter. */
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
        ID3D11Buffer *buffer;
        UINT offset;

        if (d3d12_gl_buffer_alive(device, writes->counters[i])
                && SUCCEEDED(d3d12_gl_buffer_reference_acquire(device, ID3D12Resource_GetGPUVirtualAddress(
                writes->counters[i]) + writes->counter_offsets[i], &reference)))
        {
            if (SUCCEEDED(d3d12_gl_buffer_gpu_copy(device, &reference, &buffer, &offset)))
            {
                ID3D11DeviceContext_CopyStructureCount(device->d3d11_context, buffer, offset,
                        (ID3D11UnorderedAccessView *)writes->counter_views[i]);
                ID3D11Buffer_Release(buffer);
            }
            else WARN("Counter resource %p has no Direct3D 11 buffer.\n", writes->counters[i]);
            d3d12_gl_buffer_reference_release(&reference);
            d3d12_gl_resource_gpu_written(device, writes->counters[i]);
        }
        IUnknown_Release(writes->counter_views[i]);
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

HRESULT d3d12_gl_general_bind_resources(struct d3d12_gl_device *device, struct d3d12_gl_general_pipeline *pipeline,
        const struct d3d12_gl_general_root *root, const struct d3d12_gl_general_arguments *arguments,
        ID3D11RenderTargetView *const *rtvs, UINT rtv_count, ID3D11DepthStencilView *dsv,
        struct d3d12_gl_general_writes *writes)
{
    static const D3D12_DESCRIPTOR_HEAP_TYPE heap_types[] =
    {
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER,
    };
    ID3D11DeviceContext *context = device->d3d11_context;
    IUnknown *srvs[GENERAL_SRV_SLOTS], *samplers[GENERAL_SAMPLER_SLOTS], *uavs[GENERAL_UAV_SLOTS];
    ID3D11Buffer *cbs[GENERAL_CB_SLOTS];
    UINT counts[GENERAL_UAV_SLOTS];
    UINT first = pipeline->compute ? D3D12_GL_STAGE_CS : D3D12_GL_STAGE_VS;
    UINT last = pipeline->compute ? D3D12_GL_STAGE_CS : D3D12_GL_STAGE_PS;
    UINT stage, i, srv_count, sampler_count, cb_count, uav_count, uav_first = GENERAL_UAV_SLOTS;
    BOOL have_uavs = FALSE;
    LONGLONG start = d3d12_gl_perf_ticks();
    HRESULT hr = S_OK;

    ++d3d12_gl_perf.general_binds;
    memset(uavs, 0, sizeof(uavs));
    memset(writes, 0, sizeof(*writes));
    /* The output-merger bindings come first: Direct3D 11 refuses a shader resource that is bound as a render
     * target, so a draw's views are checked against its own targets, and a dispatch has none. */
    ID3D11DeviceContext_OMSetRenderTargets(context, pipeline->compute ? 0 : rtv_count, pipeline->compute ? NULL : rtvs,
            pipeline->compute ? NULL : dsv);
    for (i = 0; i < ARRAY_SIZE(counts); ++i) counts[i] = ~0u;
    for (stage = first; stage <= last; ++stage)
    {
        struct d3d12_gl_general_stage *s = &pipeline->stages[stage];

        if (!s->shader) continue;
        memset(srvs, 0, sizeof(srvs));
        memset(samplers, 0, sizeof(samplers));
        memset(cbs, 0, sizeof(cbs));
        srv_count = sampler_count = cb_count = 0;
        for (i = 0; i < s->binding_count && SUCCEEDED(hr); ++i)
        {
            const struct d3d12_gl_general_binding *b = &s->bindings[i];
            const struct d3d12_gl_general_argument *argument = &arguments->parameters[b->parameter];
            struct d3d12_gl_descriptor_value value = {0};
            IUnknown *object = NULL;

            switch (b->source)
            {
                case D3D12_GL_SOURCE_NONE:
                    continue;
                case D3D12_GL_SOURCE_TABLE:
                {
                    D3D12_GPU_DESCRIPTOR_HANDLE handle = argument->table;
                    D3D12_DESCRIPTOR_HEAP_TYPE heap_type = heap_types[b->type];
                    if (!handle.ptr) continue;
                    handle.ptr += (UINT64)b->offset * d3d12_gl_descriptor_size(heap_type);
                    ++d3d12_gl_perf.general_descriptor_reads;
                    if (FAILED(d3d12_gl_descriptor_read(device, handle, heap_type, &value)))
                    {
                        WARN("Stage %u slot %u: descriptor %#I64x is not in a heap.\n", stage, b->slot, handle.ptr);
                        continue;
                    }
                    if (value.null || value.type != b->type)
                    {
                        d3d12_gl_descriptor_value_cleanup(&value);
                        if (b->type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV)
                            hr = update_constant_buffer(device, s, b->slot, 0, 0);
                        continue;
                    }
                    if (b->type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV)
                        hr = update_constant_buffer(device, s, b->slot,
                                value.cbv_address, value.cbv_size);
                    else if ((object = value.object)) IUnknown_AddRef(object);
                    if (b->type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV && object)
                    {
                        if (value.resource && writes->resource_count < ARRAY_SIZE(writes->resources))
                            writes->resources[writes->resource_count++] = value.resource;
                        if (b->counter && value.counter && writes->counter_count < ARRAY_SIZE(writes->counters)
                                && d3d12_gl_buffer_alive(device, value.counter))
                        {
                            counts[b->slot] = counter_read(device, value.counter, value.counter_offset);
                            if (counts[b->slot] == ~0u && FAILED(ID3D11UnorderedAccessView_SetPrivateData(
                                    (ID3D11UnorderedAccessView *)object, &GUID_WineD3D12GLUAVCounter,
                                    sizeof(counts[b->slot]), &counts[b->slot])))
                                WARN("Failed to set UAV counter value %#x.\n", counts[b->slot]);
                            writes->counters[writes->counter_count] = value.counter;
                            writes->counter_offsets[writes->counter_count] = value.counter_offset;
                            writes->counter_views[writes->counter_count++] = object;
                            IUnknown_AddRef(object);
                        }
                    }
                    d3d12_gl_descriptor_value_cleanup(&value);
                    break;
                }
                case D3D12_GL_SOURCE_ROOT_CBV:
                    hr = update_constant_buffer(device, s, b->slot,
                            argument->address, s->constant_size[b->slot]);
                    break;
                case D3D12_GL_SOURCE_ROOT_CONSTANTS:
                    hr = update_root_constants(device, s, b->slot,
                            argument->constants, root->parameters[b->parameter].constant_count);
                    break;
                case D3D12_GL_SOURCE_ROOT_SRV:
                case D3D12_GL_SOURCE_ROOT_UAV:
                    hr = root_buffer_view(device, argument->address, b->source == D3D12_GL_SOURCE_ROOT_UAV,
                            b->stride, &object);
                    if (b->source == D3D12_GL_SOURCE_ROOT_UAV && argument->address
                            && writes->address_count < ARRAY_SIZE(writes->addresses))
                        writes->addresses[writes->address_count++] = argument->address;
                    break;
                case D3D12_GL_SOURCE_STATIC_SAMPLER:
                    object = (IUnknown *)root->static_samplers[b->parameter].state;
                    IUnknown_AddRef(object);
                    break;
            }
            switch (b->type)
            {
                case D3D12_DESCRIPTOR_RANGE_TYPE_CBV:
                    cbs[b->slot] = s->constant_buffers[b->slot];
                    cb_count = max(cb_count, b->slot + 1);
                    break;
                case D3D12_DESCRIPTOR_RANGE_TYPE_SRV:
                    srvs[b->slot] = object;
                    srv_count = max(srv_count, b->slot + 1);
                    break;
                case D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER:
                    samplers[b->slot] = object;
                    sampler_count = max(sampler_count, b->slot + 1);
                    break;
                case D3D12_DESCRIPTOR_RANGE_TYPE_UAV:
                    if (uavs[b->slot]) IUnknown_Release(uavs[b->slot]);
                    uavs[b->slot] = object;
                    uav_first = min(uav_first, b->slot);
                    have_uavs = TRUE;
                    break;
            }
        }
        if (FAILED(hr))
        {
            release_array(srvs, ARRAY_SIZE(srvs));
            release_array(samplers, ARRAY_SIZE(samplers));
            break;
        }
        /* Every slot the shader can read is set, so nothing from an earlier pipeline stays bound. */
        srv_count = max(srv_count, s->srv_bound);
        sampler_count = max(sampler_count, s->sampler_bound);
        cb_count = max(cb_count, s->cb_bound);
        s->srv_bound = srv_count;
        s->sampler_bound = sampler_count;
        s->cb_bound = cb_count;
        switch (stage)
        {
#define BIND(prefix) \
            if (cb_count) ID3D11DeviceContext_##prefix##SetConstantBuffers(context, 0, cb_count, cbs); \
            if (srv_count) ID3D11DeviceContext_##prefix##SetShaderResources(context, 0, srv_count, \
                    (ID3D11ShaderResourceView *const *)srvs); \
            if (sampler_count) d3d12_gl_set_samplers(device, D3D12_GL_STAGE_##prefix, 0, sampler_count, \
                    (struct gl_sampler *const *)samplers); \
            break;
            case D3D12_GL_STAGE_VS: BIND(VS)
            case D3D12_GL_STAGE_HS: BIND(HS)
            case D3D12_GL_STAGE_DS: BIND(DS)
            case D3D12_GL_STAGE_GS: BIND(GS)
            case D3D12_GL_STAGE_PS: BIND(PS)
            case D3D12_GL_STAGE_CS: BIND(CS)
#undef BIND
        }
        release_array(srvs, ARRAY_SIZE(srvs));
        release_array(samplers, ARRAY_SIZE(samplers));
    }

    if (SUCCEEDED(hr))
    {
        if (pipeline->compute)
        {
            uav_count = have_uavs ? device->uav_slot_count : 0;
            if (uav_count) ID3D11DeviceContext_CSSetUnorderedAccessViews(context, 0, uav_count,
                    (ID3D11UnorderedAccessView *const *)uavs, counts);
        }
        else if (have_uavs)
        {
            uav_first = max(uav_first, rtv_count);
            ID3D11DeviceContext_OMSetRenderTargetsAndUnorderedAccessViews(context, rtv_count, rtvs, dsv,
                    uav_first, device->uav_slot_count - uav_first,
                    (ID3D11UnorderedAccessView *const *)&uavs[uav_first], &counts[uav_first]);
        }
        else ID3D11DeviceContext_OMSetRenderTargets(context, rtv_count, rtvs, dsv);
    }
    release_array(uavs, ARRAY_SIZE(uavs));
    if (FAILED(hr))
    {
        release_array(writes->counter_views, writes->counter_count);
        memset(writes, 0, sizeof(*writes));
    }
    d3d12_gl_perf.general_bind_ticks += d3d12_gl_perf_ticks() - start;
    return hr;
}
