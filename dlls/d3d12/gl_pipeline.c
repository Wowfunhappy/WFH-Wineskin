/* Experimental D3D12 graphics and compute pipeline support.
 * Licensed under the GNU LGPL version 2.1 or (at your option) any later version.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "gl_private.h"
#include "vkd3d_shader.h"
#include "wine/debug.h"
WINE_DEFAULT_DEBUG_CHANNEL(d3d12);
WINE_DECLARE_DEBUG_CHANNEL(d3d12_cmd);

struct gl_root
{
    ID3D12RootSignature ID3D12RootSignature_iface;
    LONG refcount;
    /* Pipelines keep their root signature alive without a reference the program sees. */
    LONG internal_refcount;
    struct d3d12_gl_device *device;
    D3D12_ROOT_SIGNATURE_FLAGS flags;
    BOOL compute_uav;
    ID3D12RootSignatureDeserializer *deserializer;
    const D3D12_ROOT_SIGNATURE_DESC *desc;
    /* The layout every pipeline can use, and whether the tailored pipelines accept it too. */
    struct d3d12_gl_general_root *general;
    BOOL tailored;
};
struct gl_pipeline
{
    ID3D12PipelineState ID3D12PipelineState_iface;
    LONG refcount;
    struct d3d12_gl_device *device;
    struct gl_root *root;
    /* The general form runs on every command list; a tailored pipeline also has the fields below. */
    struct d3d12_gl_general_pipeline *general;
    BOOL tailored;
    ID3D11VertexShader *vs;
    ID3D11PixelShader *ps;
    ID3D11ComputeShader *cs;
    ID3D11RasterizerState *rasterizer;
    ID3D11BlendState *blend;
    ID3D11DepthStencilState *depth;
    ID3D11InputLayout *input_layout;
    struct d3d12_gl_vertex_input vertex_input;
    struct d3d12_gl_shader_specialization specialization;
    struct d3d12_gl_vertex_specialization vertex_specialization;
    UINT sample_mask;
    UINT color_count;
    D3D12_PRIMITIVE_TOPOLOGY_TYPE topology_type;
    D3D12_INDEX_BUFFER_STRIP_CUT_VALUE strip_cut;
    DXGI_FORMAT dsv_format;
    BOOL depth_bounds;
    BOOL textured;
    BOOL order_dependent;
    BOOL used;
    UINT64 vs_hash, ps_hash;
    UINT cb_sizes[2][14];
    UINT cb_parameters[2][14];
    ID3D11Buffer *constant_buffers[2][14];
    /* What each native constant buffer holds, so a draw that binds the same
     * constants again uploads nothing: a copy of its first "bytes" bytes when
     * they came from CPU memory, or the GPU range they were copied from and
     * that backing's write serial. */
    struct
    {
        BYTE *data;
        UINT bytes;
        BOOL gpu;
        UINT64 gpu_id, gpu_serial, gpu_offset;
    } constant_state[2][14];
};
static const ID3D12RootSignatureVtbl root_vtbl;
static const ID3D12PipelineStateVtbl pipeline_vtbl;
static struct gl_root *root_from_iface(ID3D12RootSignature *iface)
{
    if (!iface || iface->lpVtbl != &root_vtbl) return NULL;
    return CONTAINING_RECORD(iface, struct gl_root, ID3D12RootSignature_iface);
}
static struct gl_pipeline *pipeline_from_iface(ID3D12PipelineState *iface)
{
    if (!iface || iface->lpVtbl != &pipeline_vtbl) return NULL;
    return CONTAINING_RECORD(iface, struct gl_pipeline, ID3D12PipelineState_iface);
}
struct d3d12_gl_general_pipeline *d3d12_gl_pipeline_general(ID3D12PipelineState *iface)
{
    struct gl_pipeline *pipeline = pipeline_from_iface(iface);
    return pipeline ? pipeline->general : NULL;
}
struct d3d12_gl_general_root *d3d12_gl_root_general(ID3D12RootSignature *iface)
{
    struct gl_root *root = root_from_iface(iface);
    return root ? root->general : NULL;
}
BOOL d3d12_gl_pipeline_tailored(ID3D12PipelineState *iface)
{
    struct gl_pipeline *pipeline = pipeline_from_iface(iface);
    return pipeline && pipeline->tailored;
}
BOOL d3d12_gl_pipeline_depth_bounds_enabled(ID3D12PipelineState *iface)
{
    struct gl_pipeline *pipeline = pipeline_from_iface(iface);
    return pipeline && pipeline->depth_bounds;
}
BOOL d3d12_gl_root_tailored(ID3D12RootSignature *iface)
{
    struct gl_root *root = root_from_iface(iface);
    return root && root->tailored;
}
static HRESULT STDMETHODCALLTYPE root_QueryInterface(ID3D12RootSignature *iface, REFIID iid, void **out)
{
    if (!out) return E_POINTER;
    *out = NULL;
    if (!IsEqualGUID(iid, &IID_IUnknown) && !IsEqualGUID(iid, &IID_ID3D12Object)
            && !IsEqualGUID(iid, &IID_ID3D12DeviceChild) && !IsEqualGUID(iid, &IID_ID3D12RootSignature)) return E_NOINTERFACE;
    *out = iface;
    ID3D12RootSignature_AddRef(iface);
    return S_OK;
}
static ULONG STDMETHODCALLTYPE root_AddRef(ID3D12RootSignature *iface)
{ return InterlockedIncrement(&root_from_iface(iface)->refcount); }
static void root_destroy(struct gl_root *root)
{
    ID3D12RootSignatureDeserializer_Release(root->deserializer);
    d3d12_gl_general_root_destroy(root->general);
    ID3D12Device9_Release(&root->device->ID3D12Device_iface);
    d3d12_gl_private_destroy(&root->ID3D12RootSignature_iface);
    free(root);
}
static void root_internal_addref(struct gl_root *root)
{
    InterlockedIncrement(&root->internal_refcount);
}
static void root_internal_release(struct gl_root *root)
{
    if (!InterlockedDecrement(&root->internal_refcount) && !InterlockedCompareExchange(&root->refcount, 0, 0))
        root_destroy(root);
}
static ULONG STDMETHODCALLTYPE root_Release(ID3D12RootSignature *iface)
{
    struct gl_root *root = root_from_iface(iface);
    ULONG ref = InterlockedDecrement(&root->refcount);
    if (!ref && !InterlockedCompareExchange(&root->internal_refcount, 0, 0)) root_destroy(root);
    return ref;
}
static HRESULT STDMETHODCALLTYPE root_GetPrivateData(ID3D12RootSignature *iface, REFGUID guid, UINT *size, void *data)
{
    return d3d12_gl_private_get(iface, guid, size, data);
}
static HRESULT STDMETHODCALLTYPE root_SetPrivateData(ID3D12RootSignature *iface, REFGUID guid, UINT size, const void *data)
{
    return d3d12_gl_private_set(iface, guid, size, data);
}
static HRESULT STDMETHODCALLTYPE root_SetPrivateDataInterface(ID3D12RootSignature *iface, REFGUID guid, const IUnknown *data)
{
    return d3d12_gl_private_set_interface(iface, guid, data);
}
static HRESULT STDMETHODCALLTYPE root_SetName(ID3D12RootSignature *iface, const WCHAR *name)
{
    return d3d12_gl_private_set_name(iface, name);
}
static HRESULT STDMETHODCALLTYPE root_GetDevice(ID3D12RootSignature *iface, REFIID iid, void **out)
{ return ID3D12Device9_QueryInterface(&root_from_iface(iface)->device->ID3D12Device_iface, iid, out); }
static const ID3D12RootSignatureVtbl root_vtbl =
{
    root_QueryInterface, root_AddRef, root_Release,
    root_GetPrivateData, root_SetPrivateData, root_SetPrivateDataInterface, root_SetName, root_GetDevice,
};

static BOOL supported_root_layout(const D3D12_ROOT_SIGNATURE_DESC *desc)
{
    const D3D12_ROOT_PARAMETER *p;
    const D3D12_DESCRIPTOR_RANGE *range;
    UINT i, j, cost = 0;
    BOOL sampler;
    if (desc->NumParameters > D3D12_GL_MAX_ROOT_PARAMETERS || desc->NumStaticSamplers) return FALSE;
    for (i = 0; i < desc->NumParameters; ++i)
    {
        p = &desc->pParameters[i];
        if (p->ShaderVisibility > D3D12_SHADER_VISIBILITY_PIXEL) return FALSE;
        switch (p->ParameterType)
        {
            case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS:
                if (!p->Constants.Num32BitValues || p->Constants.Num32BitValues > 64) return FALSE;
                cost += p->Constants.Num32BitValues;
                break;
            case D3D12_ROOT_PARAMETER_TYPE_CBV:
            case D3D12_ROOT_PARAMETER_TYPE_SRV:
            case D3D12_ROOT_PARAMETER_TYPE_UAV:
                cost += 2;
                break;
            case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE:
                if (!p->DescriptorTable.NumDescriptorRanges || p->DescriptorTable.NumDescriptorRanges > 64) return FALSE;
                sampler = p->DescriptorTable.pDescriptorRanges[0].RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
                for (j = 0; j < p->DescriptorTable.NumDescriptorRanges; ++j)
                {
                    range = &p->DescriptorTable.pDescriptorRanges[j];
                    if (!range->NumDescriptors || range->RangeType > D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER
                            || sampler != (range->RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER)) return FALSE;
                }
                ++cost;
                break;
            default:
                return FALSE;
        }
        if (cost > 64) return FALSE;
    }
    return TRUE;
}

static BOOL roots_compatible(const struct gl_root *a, const struct gl_root *b)
{
    const D3D12_ROOT_PARAMETER *x, *y;
    UINT i, j;
    if (a == b) return TRUE;
    if (a->flags != b->flags || a->desc->NumParameters != b->desc->NumParameters) return FALSE;
    for (i = 0; i < a->desc->NumParameters; ++i)
    {
        x = &a->desc->pParameters[i];
        y = &b->desc->pParameters[i];
        if (x->ParameterType != y->ParameterType || x->ShaderVisibility != y->ShaderVisibility) return FALSE;
        if (x->ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE)
        {
            if (x->DescriptorTable.NumDescriptorRanges != y->DescriptorTable.NumDescriptorRanges) return FALSE;
            for (j = 0; j < x->DescriptorTable.NumDescriptorRanges; ++j)
                if (memcmp(&x->DescriptorTable.pDescriptorRanges[j], &y->DescriptorTable.pDescriptorRanges[j],
                        sizeof(D3D12_DESCRIPTOR_RANGE))) return FALSE;
        }
        else if (x->ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS)
        {
            if (memcmp(&x->Constants, &y->Constants, sizeof(x->Constants))) return FALSE;
        }
        else if (memcmp(&x->Descriptor, &y->Descriptor, sizeof(x->Descriptor))) return FALSE;
    }
    return TRUE;
}

static void trace_root_signature(const D3D12_ROOT_SIGNATURE_DESC *desc)
{
    const D3D12_ROOT_PARAMETER *parameter;
    const D3D12_DESCRIPTOR_RANGE *range;
    UINT i, j, ranges_left = 64;
    if (!TRACE_ON(d3d12)) return;
    TRACE("root parameters %u, static samplers %u, flags %#x.\n",
            desc->NumParameters, desc->NumStaticSamplers, desc->Flags);
    for (i = 0; i < desc->NumParameters && i < 64; ++i)
    {
        parameter = &desc->pParameters[i];
        TRACE("root parameter %u: type %u, visibility %u.\n", i,
                parameter->ParameterType, parameter->ShaderVisibility);
        switch (parameter->ParameterType)
        {
            case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE:
                TRACE("root parameter %u: descriptor ranges %u.\n", i, parameter->DescriptorTable.NumDescriptorRanges);
                for (j = 0; j < parameter->DescriptorTable.NumDescriptorRanges && ranges_left; ++j, --ranges_left)
                {
                    range = &parameter->DescriptorTable.pDescriptorRanges[j];
                    TRACE("root parameter %u range %u: type %u, count %u, register %u, space %u, offset %#x.\n",
                            i, j, range->RangeType, range->NumDescriptors, range->BaseShaderRegister,
                            range->RegisterSpace, range->OffsetInDescriptorsFromTableStart);
                }
                break;
            case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS:
                TRACE("root parameter %u: constants %u, register %u, space %u.\n", i,
                        parameter->Constants.Num32BitValues, parameter->Constants.ShaderRegister,
                        parameter->Constants.RegisterSpace);
                break;
            case D3D12_ROOT_PARAMETER_TYPE_CBV:
            case D3D12_ROOT_PARAMETER_TYPE_SRV:
            case D3D12_ROOT_PARAMETER_TYPE_UAV:
                TRACE("root parameter %u: register %u, space %u.\n", i,
                        parameter->Descriptor.ShaderRegister, parameter->Descriptor.RegisterSpace);
                break;
            default:
                break;
        }
    }
}

HRESULT d3d12_gl_root_create(struct d3d12_gl_device *device, UINT node, const void *bytecode, SIZE_T size,
        REFIID iid, void **out)
{
    const D3D12_ROOT_SIGNATURE_FLAGS supported_flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT
            | D3D12_ROOT_SIGNATURE_FLAG_DENY_VERTEX_SHADER_ROOT_ACCESS | D3D12_ROOT_SIGNATURE_FLAG_DENY_PIXEL_SHADER_ROOT_ACCESS
            | D3D12_ROOT_SIGNATURE_FLAG_DENY_GEOMETRY_SHADER_ROOT_ACCESS | D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS
            | D3D12_ROOT_SIGNATURE_FLAG_DENY_DOMAIN_SHADER_ROOT_ACCESS;
    ID3D12RootSignatureDeserializer *deserializer;
    struct d3d12_gl_general_root *general;
    const D3D12_ROOT_SIGNATURE_DESC *desc;
    struct gl_root *root;
    HRESULT hr;
    void *object;
    BOOL compute_uav;
    TRACE("device %p, node %u, bytecode %p, size %Iu.\n", device, node, bytecode, size);
    if (out) *out = NULL;
    if (!bytecode || !size) return E_INVALIDARG;
    if (node > 1) return E_NOTIMPL;
    if (FAILED(hr = D3D12CreateRootSignatureDeserializer(bytecode, size,
            &IID_ID3D12RootSignatureDeserializer, (void **)&deserializer))) return hr;
    desc = ID3D12RootSignatureDeserializer_GetRootSignatureDesc(deserializer);
    trace_root_signature(desc);
    compute_uav = desc->NumParameters == 1 && !desc->Flags
            && desc->pParameters[0].ParameterType == D3D12_ROOT_PARAMETER_TYPE_UAV
            && desc->pParameters[0].ShaderVisibility == D3D12_SHADER_VISIBILITY_ALL
            && !desc->pParameters[0].Descriptor.ShaderRegister && !desc->pParameters[0].Descriptor.RegisterSpace;
    if (FAILED(hr = d3d12_gl_general_root_create(device, desc, &general))) ;
    else if (!(root = calloc(1, sizeof(*root)))) { d3d12_gl_general_root_destroy(general); hr = E_OUTOFMEMORY; }
    else
    {
        root->general = general;
        root->tailored = !(desc->Flags & ~supported_flags) && supported_root_layout(desc);
        root->ID3D12RootSignature_iface.lpVtbl = &root_vtbl;
        root->refcount = 1;
        root->device = device;
        root->flags = desc->Flags;
        root->compute_uav = compute_uav;
        root->deserializer = deserializer;
        root->desc = desc;
        ID3D12RootSignatureDeserializer_AddRef(deserializer);
        ID3D12Device9_AddRef(&device->ID3D12Device_iface);
        hr = ID3D12RootSignature_QueryInterface(&root->ID3D12RootSignature_iface, iid, &object);
        if (SUCCEEDED(hr))
        {
            if (out) *out = object;
            else { IUnknown_Release((IUnknown *)object); hr = S_FALSE; }
        }
        ID3D12RootSignature_Release(&root->ID3D12RootSignature_iface);
    }
    ID3D12RootSignatureDeserializer_Release(deserializer);
    return hr;
}

HRESULT d3d12_gl_root_validate(struct d3d12_gl_device *device, ID3D12RootSignature *iface)
{
    struct gl_root *root = root_from_iface(iface);
    return root && root->device == device ? S_OK : E_INVALIDARG;
}

HRESULT d3d12_gl_graphics_table_validate(struct d3d12_gl_device *device, ID3D12RootSignature *iface,
        UINT parameter, D3D12_DESCRIPTOR_HEAP_TYPE *type)
{
    struct gl_root *root = root_from_iface(iface);
    const D3D12_ROOT_PARAMETER *p;
    if (!type || !root || root->device != device || parameter >= root->desc->NumParameters) return E_INVALIDARG;
    p = &root->desc->pParameters[parameter];
    if (p->ParameterType != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) return E_INVALIDARG;
    *type = p->DescriptorTable.pDescriptorRanges[0].RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER
            ? D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER : D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    return S_OK;
}

BOOL d3d12_gl_graphics_uses_tables(struct d3d12_gl_device *device, ID3D12RootSignature *iface)
{
    struct gl_root *root = root_from_iface(iface);
    UINT i;
    if (!root || root->device != device) return FALSE;
    for (i = 0; i < root->desc->NumParameters; ++i)
        if (root->desc->pParameters[i].ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) return TRUE;
    return FALSE;
}

BOOL d3d12_gl_pipeline_uses_tables(struct d3d12_gl_device *device, ID3D12PipelineState *iface)
{
    struct gl_pipeline *pipeline = pipeline_from_iface(iface);
    return pipeline && pipeline->device == device && pipeline->textured;
}

static HRESULT find_texture_table_register_stage(const struct gl_root *root, BOOL sampler,
        UINT space, UINT reg, UINT stage, UINT *parameter, UINT *offset)
{
    const D3D12_ROOT_PARAMETER *p;
    const D3D12_DESCRIPTOR_RANGE *range;
    UINT i, j;
    UINT64 next_offset, range_offset;
    BOOL found = FALSE;
    D3D12_SHADER_VISIBILITY visibility = stage ? D3D12_SHADER_VISIBILITY_PIXEL : D3D12_SHADER_VISIBILITY_VERTEX;
    if (root->flags & (stage ? D3D12_ROOT_SIGNATURE_FLAG_DENY_PIXEL_SHADER_ROOT_ACCESS
            : D3D12_ROOT_SIGNATURE_FLAG_DENY_VERTEX_SHADER_ROOT_ACCESS)) return E_INVALIDARG;
    for (i = 0; i < root->desc->NumParameters; ++i)
    {
        p = &root->desc->pParameters[i];
        if (p->ParameterType != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE
                || (p->ShaderVisibility != D3D12_SHADER_VISIBILITY_ALL && p->ShaderVisibility != visibility)) continue;
        next_offset = 0;
        for (j = 0; j < p->DescriptorTable.NumDescriptorRanges; ++j)
        {
            range = &p->DescriptorTable.pDescriptorRanges[j];
            range_offset = range->OffsetInDescriptorsFromTableStart == D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND
                    ? next_offset : range->OffsetInDescriptorsFromTableStart;
            next_offset = range_offset + range->NumDescriptors;
            if (range->RangeType != (sampler ? D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER : D3D12_DESCRIPTOR_RANGE_TYPE_SRV)
                    || range->RegisterSpace != space || reg < range->BaseShaderRegister
                    || reg - range->BaseShaderRegister >= range->NumDescriptors) continue;
            range_offset += reg - range->BaseShaderRegister;
            if (found || range_offset > 0xffffffffu) return E_INVALIDARG;
            found = TRUE;
            *parameter = i;
            *offset = range_offset;
        }
    }
    return found ? S_OK : E_INVALIDARG;
}

static HRESULT find_texture_table_register(const struct gl_root *root, BOOL sampler,
        UINT space, UINT reg, UINT *parameter, UINT *offset)
{
    return find_texture_table_register_stage(root, sampler, space, reg, 1, parameter, offset);
}

HRESULT d3d12_gl_graphics_table_binding_slot(struct d3d12_gl_device *device, ID3D12PipelineState *iface,
        ID3D12RootSignature *root_iface, UINT slot, BOOL sampler, UINT index, UINT *parameter, UINT *offset)
{
    struct gl_pipeline *pipeline = pipeline_from_iface(iface);
    struct gl_root *root = root_from_iface(root_iface);
    const struct d3d12_gl_shader_binding *binding;
    UINT reg = 0, space = 0;
    if (!pipeline || !root || pipeline->device != device || root->device != device || !pipeline->textured
            || !roots_compatible(pipeline->root, root)) return E_INVALIDARG;
    if (pipeline->specialization.enabled)
    {
        if (slot >= pipeline->specialization.binding_count) return E_INVALIDARG;
        binding = &pipeline->specialization.bindings[slot];
        if (index >= binding->descriptor_count || (sampler && binding->samplerless)) return E_INVALIDARG;
        reg = sampler ? binding->sampler_base_register : binding->srv_base_register;
        space = sampler ? binding->sampler_register_space : binding->srv_register_space;
        if (index > 0xffffffffu - reg) return E_INVALIDARG;
        reg += index;
    }
    else if (slot || index) return E_INVALIDARG;
    return find_texture_table_register(root, sampler, space, reg, parameter, offset);
}

HRESULT d3d12_gl_graphics_table_binding_index(struct d3d12_gl_device *device, ID3D12PipelineState *iface,
        ID3D12RootSignature *root_iface, BOOL sampler, UINT index, UINT *parameter, UINT *offset)
{
    return d3d12_gl_graphics_table_binding_slot(device, iface, root_iface, 0, sampler, index, parameter, offset);
}

HRESULT d3d12_gl_graphics_table_binding(struct d3d12_gl_device *device, ID3D12PipelineState *iface,
        ID3D12RootSignature *root_iface, BOOL sampler, UINT *parameter, UINT *offset)
{
    return d3d12_gl_graphics_table_binding_index(device, iface, root_iface, sampler, 0, parameter, offset);
}

/* The fingerprints the shader captures and logs name a pipeline's shaders by. */
void d3d12_gl_pipeline_hashes(ID3D12PipelineState *iface, UINT64 *vs, UINT64 *ps)
{
    struct gl_pipeline *pipeline = pipeline_from_iface(iface);
    *vs = pipeline ? pipeline->vs_hash : 0;
    *ps = pipeline ? pipeline->ps_hash : 0;
}

/* Blending makes the result depend on the order primitives are drawn in. */
BOOL d3d12_gl_pipeline_order_dependent(struct d3d12_gl_device *device, ID3D12PipelineState *iface)
{
    struct gl_pipeline *pipeline = pipeline_from_iface(iface);
    return !pipeline || pipeline->device != device || pipeline->order_dependent;
}

HRESULT d3d12_gl_specialization_get(struct d3d12_gl_device *device, ID3D12PipelineState *iface,
        struct d3d12_gl_shader_specialization *out)
{
    struct gl_pipeline *pipeline = pipeline_from_iface(iface);
    if (!pipeline || pipeline->device != device || pipeline->cs || !out) return E_INVALIDARG;
    *out = pipeline->specialization;
    return S_OK;
}

HRESULT d3d12_gl_root_constants_validate(struct d3d12_gl_device *device, ID3D12RootSignature *iface,
        UINT parameter, UINT offset, UINT count)
{
    struct gl_root *root = root_from_iface(iface);
    const D3D12_ROOT_PARAMETER *p;
    if (!root || root->device != device || parameter >= root->desc->NumParameters) return E_INVALIDARG;
    p = &root->desc->pParameters[parameter];
    if (p->ParameterType != D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS || offset > p->Constants.Num32BitValues
            || count > p->Constants.Num32BitValues - offset) return E_INVALIDARG;
    return S_OK;
}

HRESULT d3d12_gl_root_cbv_validate(struct d3d12_gl_device *device, ID3D12RootSignature *iface, UINT parameter)
{
    struct gl_root *root = root_from_iface(iface);
    return root && root->device == device && parameter < root->desc->NumParameters
            && root->desc->pParameters[parameter].ParameterType == D3D12_ROOT_PARAMETER_TYPE_CBV ? S_OK : E_INVALIDARG;
}

static HRESULT STDMETHODCALLTYPE pipeline_QueryInterface(ID3D12PipelineState *iface, REFIID iid, void **out)
{
    if (!out) return E_POINTER;
    *out = NULL;
    if (!IsEqualGUID(iid, &IID_IUnknown) && !IsEqualGUID(iid, &IID_ID3D12Object)
            && !IsEqualGUID(iid, &IID_ID3D12DeviceChild) && !IsEqualGUID(iid, &IID_ID3D12Pageable)
            && !IsEqualGUID(iid, &IID_ID3D12PipelineState)) return E_NOINTERFACE;
    *out = iface;
    ID3D12PipelineState_AddRef(iface);
    return S_OK;
}
static ULONG STDMETHODCALLTYPE pipeline_AddRef(ID3D12PipelineState *iface)
{ return InterlockedIncrement(&pipeline_from_iface(iface)->refcount); }
static ULONG STDMETHODCALLTYPE pipeline_Release(ID3D12PipelineState *iface)
{
    struct gl_pipeline *pipeline = pipeline_from_iface(iface);
    ULONG ref = InterlockedDecrement(&pipeline->refcount);
    UINT stage, reg;
    if (!ref)
    {
        for (stage = 0; stage < 2; ++stage)
            for (reg = 0; reg < 14; ++reg)
            {
                if (pipeline->constant_buffers[stage][reg]) ID3D11Buffer_Release(pipeline->constant_buffers[stage][reg]);
                free(pipeline->constant_state[stage][reg].data);
            }
        if (pipeline->vs) ID3D11VertexShader_Release(pipeline->vs);
        if (pipeline->ps) ID3D11PixelShader_Release(pipeline->ps);
        if (pipeline->cs) ID3D11ComputeShader_Release(pipeline->cs);
        if (pipeline->rasterizer) ID3D11RasterizerState_Release(pipeline->rasterizer);
        if (pipeline->blend) ID3D11BlendState_Release(pipeline->blend);
        if (pipeline->depth) ID3D11DepthStencilState_Release(pipeline->depth);
        if (pipeline->input_layout) ID3D11InputLayout_Release(pipeline->input_layout);
        d3d12_gl_general_pipeline_destroy(pipeline->general);
        root_internal_release(pipeline->root);
        ID3D12Device9_Release(&pipeline->device->ID3D12Device_iface);
        d3d12_gl_private_destroy(iface);
        free(pipeline);
    }
    return ref;
}
static HRESULT STDMETHODCALLTYPE pipeline_GetPrivateData(ID3D12PipelineState *iface, REFGUID guid, UINT *size, void *data)
{
    return d3d12_gl_private_get(iface, guid, size, data);
}
static HRESULT STDMETHODCALLTYPE pipeline_SetPrivateData(ID3D12PipelineState *iface, REFGUID guid, UINT size, const void *data)
{
    return d3d12_gl_private_set(iface, guid, size, data);
}
static HRESULT STDMETHODCALLTYPE pipeline_SetPrivateDataInterface(ID3D12PipelineState *iface, REFGUID guid, const IUnknown *data)
{
    return d3d12_gl_private_set_interface(iface, guid, data);
}
static HRESULT STDMETHODCALLTYPE pipeline_SetName(ID3D12PipelineState *iface, const WCHAR *name)
{
    return d3d12_gl_private_set_name(iface, name);
}
static HRESULT STDMETHODCALLTYPE pipeline_GetDevice(ID3D12PipelineState *iface, REFIID iid, void **out)
{ return ID3D12Device9_QueryInterface(&pipeline_from_iface(iface)->device->ID3D12Device_iface, iid, out); }
static HRESULT STDMETHODCALLTYPE pipeline_GetCachedBlob(ID3D12PipelineState *iface, ID3DBlob **out)
{ if (out) *out = NULL; return E_NOTIMPL; }
static const ID3D12PipelineStateVtbl pipeline_vtbl =
{
    pipeline_QueryInterface, pipeline_AddRef, pipeline_Release,
    pipeline_GetPrivateData, pipeline_SetPrivateData, pipeline_SetPrivateDataInterface, pipeline_SetName,
    pipeline_GetDevice, pipeline_GetCachedBlob,
};

static UINT shader_word(const BYTE *code, UINT index)
{
    UINT value;
    memcpy(&value, code + (SIZE_T)index * 4, 4);
    return value;
}

/* DCL_CONSTANT_BUFFER carries the allocation size even when RDEF is absent.
 * SM5.1 adds declaration ID, register range and space; the ID is not b#. */
static HRESULT scan_cb_sizes(const struct vkd3d_shader_code *code, UINT version, UINT sizes[14])
{
    const BYTE *data = code->code;
    UINT cursor = 2, count, token, opcode, length, reg, vectors;
    BOOL sm51 = (version & 0xffff) == 0x51;
    if (code->size < 8 || code->size % 4) return E_INVALIDARG;
    count = shader_word(data, 1);
    if (count != code->size / 4) return E_INVALIDARG;
    while (cursor < count)
    {
        token = shader_word(data, cursor);
        opcode = token & 0x7ff;
        length = (token >> 24) & 0x7f;
        if (opcode == 0x35 && cursor + 1 < count) length = shader_word(data, cursor + 1);
        if (!length || length > count - cursor) return E_INVALIDARG;
        if (opcode == 0x59)
        {
            if (length != (sm51 ? 7 : 4)) return E_NOTIMPL;
            if (sm51)
            {
                reg = shader_word(data, cursor + 3);
                if (shader_word(data, cursor + 4) != reg || shader_word(data, cursor + 6)) return E_NOTIMPL;
                vectors = shader_word(data, cursor + 5);
            }
            else
            {
                reg = shader_word(data, cursor + 2);
                vectors = shader_word(data, cursor + 3);
            }
            if (reg >= 14 || !vectors || vectors > 4096 || sizes[reg]) return E_NOTIMPL;
            sizes[reg] = vectors * 16;
        }
        cursor += length;
    }
    return S_OK;
}

static enum vkd3d_shader_resource_type shader_resource_type(D3D_SRV_DIMENSION dimension)
{
    switch (dimension)
    {
        case D3D_SRV_DIMENSION_TEXTURE2D: return VKD3D_SHADER_RESOURCE_TEXTURE_2D;
        case D3D_SRV_DIMENSION_TEXTURE2DARRAY: return VKD3D_SHADER_RESOURCE_TEXTURE_2DARRAY;
        case D3D_SRV_DIMENSION_TEXTURECUBE: return VKD3D_SHADER_RESOURCE_TEXTURE_CUBE;
        case D3D_SRV_DIMENSION_TEXTURE2DMS: return VKD3D_SHADER_RESOURCE_TEXTURE_2DMS;
        case D3D_SRV_DIMENSION_TEXTURE2DMSARRAY: return VKD3D_SHADER_RESOURCE_TEXTURE_2DMSARRAY;
        default: return VKD3D_SHADER_RESOURCE_NONE;
    }
}

static HRESULT validate_shader(const D3D12_SHADER_BYTECODE *bytecode, UINT stage,
        UINT cb_sizes[14], BOOL *textured, BOOL input_layout, const struct d3d12_gl_shader_specialization *specialization,
        const struct d3d12_gl_vertex_specialization *vertex_specialization, D3D_SRV_DIMENSION *singleton_dimension)
{
    static const struct vkd3d_shader_compile_option options[] =
    {
        {VKD3D_SHADER_COMPILE_OPTION_API_VERSION, VKD3D_SHADER_API_VERSION_1_19},
    };
    struct vkd3d_shader_code code = {bytecode->pShaderBytecode, bytecode->BytecodeLength};
    struct vkd3d_shader_scan_descriptor_info descriptors = {VKD3D_SHADER_STRUCTURE_TYPE_SCAN_DESCRIPTOR_INFO};
    struct vkd3d_shader_compile_info scan = {VKD3D_SHADER_STRUCTURE_TYPE_COMPILE_INFO};
    struct vkd3d_shader_signature signature = {0};
    struct vkd3d_shader_dxbc_desc dxbc;
    BOOL found = FALSE, sm51 = FALSE;
    HRESULT hr = S_OK;
    UINT i, version, srv_mask = 0, sampler_mask = 0, expected_mask = 1, expected_sampler_mask;
    BOOL vertex_fetch = stage == 1 && vertex_specialization && vertex_specialization->enabled;
    UINT binding_count = vertex_fetch ? vertex_specialization->binding_count
            : (specialization && specialization->enabled ? specialization->binding_count : 1);
    if (textured) *textured = FALSE;
    if (singleton_dimension) *singleton_dimension = D3D_SRV_DIMENSION_TEXTURE2D;
    if (!binding_count || binding_count > D3D12_GL_MAX_SHADER_BINDINGS) return E_NOTIMPL;
    expected_mask = (1u << binding_count) - 1;
    expected_sampler_mask = expected_mask;
    if (vertex_fetch)
    {
        for (i = 0; i < binding_count; ++i)
            if (vertex_specialization->bindings[i].resource.samplerless) expected_sampler_mask &= ~(1u << i);
    }
    else if (specialization && specialization->enabled)
        for (i = 0; i < binding_count; ++i)
            if (specialization->bindings[i].samplerless) expected_sampler_mask &= ~(1u << i);
    if (!code.code || !code.size) return E_INVALIDARG;
    if (vkd3d_shader_parse_dxbc(&code, 0, &dxbc, NULL) < 0) return E_INVALIDARG;
    for (i = 0; i < dxbc.section_count; ++i)
    {
        if (dxbc.sections[i].tag != 0x52444853 && dxbc.sections[i].tag != 0x58454853) continue;
        if (dxbc.sections[i].data.size < 8 || found) { hr = E_INVALIDARG; break; }
        memcpy(&version, dxbc.sections[i].data.code, sizeof(version));
        if ((version >> 16) != stage || (version & 0xffff) < 0x40
                || (version & 0xffff) > (stage == 5 ? 0x50 : 0x51))
        { hr = E_NOTIMPL; break; }
        sm51 = (version & 0xffff) == 0x51;
        if (cb_sizes && FAILED(hr = scan_cb_sizes(&dxbc.sections[i].data, version, cb_sizes))) break;
        found = TRUE;
    }
    vkd3d_shader_free_dxbc(&dxbc);
    if (FAILED(hr) || !found) return FAILED(hr) ? hr : E_INVALIDARG;
    scan.next = &descriptors;
    scan.source = code;
    scan.source_type = VKD3D_SHADER_SOURCE_DXBC_TPF;
    scan.target_type = VKD3D_SHADER_TARGET_SPIRV_BINARY;
    scan.options = options;
    scan.option_count = ARRAY_SIZE(options);
    scan.log_level = VKD3D_SHADER_LOG_WARNING;
    if (vkd3d_shader_scan(&scan, NULL) < 0) hr = E_INVALIDARG;
    else if (stage == 5)
    {
        const struct vkd3d_shader_descriptor_info *d = descriptors.descriptors;
        if (descriptors.descriptor_count != 1 || d->type != VKD3D_SHADER_DESCRIPTOR_TYPE_UAV
                || d->register_index || d->register_space || d->count != 1
                || d->resource_type != VKD3D_SHADER_RESOURCE_BUFFER
                || !(d->flags & VKD3D_SHADER_DESCRIPTOR_INFO_FLAG_RAW_BUFFER)
                || (d->flags & VKD3D_SHADER_DESCRIPTOR_INFO_FLAG_UAV_COUNTER)) hr = E_NOTIMPL;
    }
    else
    {
        for (i = 0; i < descriptors.descriptor_count; ++i)
        {
            const struct vkd3d_shader_descriptor_info *d = &descriptors.descriptors[i];
            if (d->register_space || d->count != 1) { hr = E_NOTIMPL; break; }
            if (d->type == VKD3D_SHADER_DESCRIPTOR_TYPE_CBV)
            {
                if (!cb_sizes || d->register_index >= 14 || !cb_sizes[d->register_index]) { hr = E_NOTIMPL; break; }
                continue;
            }
            if ((!vertex_fetch && stage != 0) || (sm51 && !vertex_fetch && (!specialization || !specialization->enabled))
                    || d->register_index >= binding_count) { hr = E_NOTIMPL; break; }
            {
                UINT bit = 1u << d->register_index;
                D3D_SRV_DIMENSION dimension = vertex_fetch
                        ? vertex_specialization->bindings[d->register_index].resource.srv_dimension
                        : (specialization && specialization->enabled
                        ? specialization->bindings[d->register_index].srv_dimension : D3D_SRV_DIMENSION_TEXTURE2D);
                /* Static SM4/5 singleton array resources require no descriptor
                 * specialization; retain their actual shader-declared type. */
                if (!vertex_fetch && !sm51 && (!specialization || !specialization->enabled)
                        && d->type == VKD3D_SHADER_DESCRIPTOR_TYPE_SRV
                        && d->resource_type == VKD3D_SHADER_RESOURCE_TEXTURE_2DARRAY)
                    dimension = D3D_SRV_DIMENSION_TEXTURE2DARRAY;
                if (singleton_dimension && d->type == VKD3D_SHADER_DESCRIPTOR_TYPE_SRV) *singleton_dimension = dimension;
                if (d->type == VKD3D_SHADER_DESCRIPTOR_TYPE_SRV && !(srv_mask & bit)
                        && d->resource_type == shader_resource_type(dimension)
                        && d->resource_data_type == VKD3D_SHADER_RESOURCE_DATA_FLOAT && !d->flags)
                    srv_mask |= bit;
                else if (d->type == VKD3D_SHADER_DESCRIPTOR_TYPE_SAMPLER && !(sampler_mask & bit)
                        && !(d->flags & VKD3D_SHADER_DESCRIPTOR_INFO_FLAG_SAMPLER_COMPARISON_MODE))
                    sampler_mask |= bit;
                else { hr = E_NOTIMPL; break; }
            }
        }
        if (vertex_fetch)
        {
            if (srv_mask != expected_mask || sampler_mask != expected_sampler_mask) hr = E_NOTIMPL;
        }
        else if ((srv_mask || sampler_mask || (specialization && specialization->enabled))
                && (srv_mask != expected_mask || sampler_mask != expected_sampler_mask)) hr = E_NOTIMPL;
        if (textured) *textured = srv_mask && srv_mask == expected_mask && sampler_mask == expected_sampler_mask;
    }
    vkd3d_shader_free_scan_descriptor_info(&descriptors);
    if (FAILED(hr) || stage != 1 || input_layout) return hr;
    if (vkd3d_shader_parse_input_signature(&code, &signature, NULL) < 0) return E_INVALIDARG;
    for (i = 0; i < signature.element_count; ++i)
    {
        if (signature.elements[i].sysval_semantic != VKD3D_SHADER_SV_VERTEX_ID
                && signature.elements[i].sysval_semantic != VKD3D_SHADER_SV_INSTANCE_ID)
        { hr = E_NOTIMPL; break; }
    }
    vkd3d_shader_free_shader_signature(&signature);
    return hr;
}

static HRESULT find_cb_parameter(const struct gl_root *root, UINT stage, UINT reg, UINT bytes, UINT *parameter)
{
    const D3D12_ROOT_PARAMETER *p;
    D3D12_SHADER_VISIBILITY visibility = stage ? D3D12_SHADER_VISIBILITY_PIXEL : D3D12_SHADER_VISIBILITY_VERTEX;
    UINT i;
    BOOL found = FALSE;
    if (root->flags & (stage ? D3D12_ROOT_SIGNATURE_FLAG_DENY_PIXEL_SHADER_ROOT_ACCESS
            : D3D12_ROOT_SIGNATURE_FLAG_DENY_VERTEX_SHADER_ROOT_ACCESS)) return E_INVALIDARG;
    for (i = 0; i < root->desc->NumParameters; ++i)
    {
        p = &root->desc->pParameters[i];
        if (p->ShaderVisibility != D3D12_SHADER_VISIBILITY_ALL && p->ShaderVisibility != visibility) continue;
        if (p->ParameterType == D3D12_ROOT_PARAMETER_TYPE_CBV)
        {
            if (p->Descriptor.RegisterSpace || p->Descriptor.ShaderRegister != reg) continue;
        }
        else if (p->ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS)
        {
            if (p->Constants.RegisterSpace || p->Constants.ShaderRegister != reg) continue;
            if (bytes > ((p->Constants.Num32BitValues + 3) & ~3u) * 4) return E_NOTIMPL;
        }
        else continue;
        if (found) return E_INVALIDARG;
        found = TRUE;
        *parameter = i;
    }
    return found ? S_OK : E_INVALIDARG;
}

static HRESULT find_descriptor_cb_stage(const struct gl_root *root, const struct d3d12_gl_shader_binding *binding,
        UINT stage, UINT *parameter, UINT *offset)
{
    const D3D12_ROOT_PARAMETER *p;
    HRESULT hr;
    if (binding->cb_space || binding->cb_register >= 14 || binding->cb_vec >= 4096 || binding->cb_component >= 4)
        return E_NOTIMPL;
    *offset = (binding->cb_vec * 4 + binding->cb_component) * 4;
    if (FAILED(hr = find_cb_parameter(root, stage, binding->cb_register, *offset + 4, parameter))) return hr;
    p = &root->desc->pParameters[*parameter];
    if (p->ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS && *offset / 4 >= p->Constants.Num32BitValues)
        return E_INVALIDARG;
    return S_OK;
}

static HRESULT find_descriptor_cb(const struct gl_root *root, const struct d3d12_gl_shader_binding *binding,
        UINT *parameter, UINT *offset)
{
    return find_descriptor_cb_stage(root, binding, 1, parameter, offset);
}

static struct d3d12_gl_shader_binding guard_source(const struct d3d12_gl_shader_guard *guard)
{
    struct d3d12_gl_shader_binding source = {0};
    source.index_kind = D3D12_GL_INDEX_CBV;
    source.cb_register = guard->cb_register;
    source.cb_space = guard->cb_space;
    source.cb_vec = guard->cb_vec;
    source.cb_component = guard->cb_component;
    return source;
}

static HRESULT validate_vertex_specialization(const struct gl_root *root,
        const struct d3d12_gl_vertex_specialization *specialization)
{
    const struct d3d12_gl_vertex_shader_binding *binding;
    struct d3d12_gl_shader_binding source;
    UINT i, j, parameter, offset;
    HRESULT hr;
    if (!specialization->enabled || !specialization->binding_count
            || specialization->binding_count > D3D12_GL_MAX_SHADER_BINDINGS) return E_NOTIMPL;
    for (i = 0; i < specialization->binding_count; ++i)
    {
        binding = &specialization->bindings[i];
        source = binding->resource;
        if (!source.descriptor_count || (source.srv_dimension != D3D_SRV_DIMENSION_TEXTURE2D
                && source.srv_dimension != D3D_SRV_DIMENSION_TEXTURE2DARRAY) || binding->guard_count > 4) return E_NOTIMPL;
        if (source.index_kind == D3D12_GL_INDEX_CBV)
        {
            if (FAILED(hr = find_descriptor_cb_stage(root, &source, 0, &parameter, &offset))) return hr;
        }
        else if (source.index_kind == D3D12_GL_INDEX_FLAT)
        {
            if (source.flat_selector >= specialization->flat_count) return E_INVALIDARG;
        }
        else if (source.index_kind != D3D12_GL_INDEX_LITERAL) return E_NOTIMPL;
        else if (source.literal + (UINT)source.addend >= source.descriptor_count) return E_INVALIDARG;
        for (j = 0; j < binding->guard_count; ++j)
        {
            if (!binding->guards[j].mask) return E_NOTIMPL;
            source = guard_source(&binding->guards[j]);
            if (FAILED(hr = find_descriptor_cb_stage(root, &source, 0, &parameter, &offset))) return hr;
        }
        source = binding->resource;
        if (source.descriptor_count - 1 > 0xffffffffu - source.srv_base_register) return E_INVALIDARG;
        if (FAILED(hr = find_texture_table_register_stage(root, FALSE, source.srv_register_space,
                source.srv_base_register, 0, &parameter, &offset))
                || FAILED(hr = find_texture_table_register_stage(root, FALSE, source.srv_register_space,
                source.srv_base_register + source.descriptor_count - 1, 0, &parameter, &offset))) return hr;
        if (!source.samplerless && (FAILED(hr = find_texture_table_register_stage(root, TRUE,
                source.sampler_register_space, source.sampler_base_register, 0, &parameter, &offset))
                || FAILED(hr = find_texture_table_register_stage(root, TRUE, source.sampler_register_space,
                source.sampler_base_register + source.descriptor_count - 1, 0, &parameter, &offset)))) return hr;
    }
    return S_OK;
}

/* Appends the vertex stage's selectors to the pixel stage's, sharing equal
 * ones, and points the vertex bindings at the merged list. */
static HRESULT merge_flat_inputs(struct d3d12_gl_shader_specialization *specialization,
        struct d3d12_gl_vertex_specialization *vertex, D3D12_PRIMITIVE_TOPOLOGY_TYPE topology)
{
    UINT map[D3D12_GL_MAX_FLAT_SELECTORS], i, j;
    for (i = 0; i < vertex->flat_count; ++i)
    {
        const struct d3d12_gl_flat_input *in = &vertex->flat_inputs[i];
        for (j = 0; j < specialization->flat_count; ++j)
        {
            struct d3d12_gl_flat_input *existing = &specialization->flat_inputs[j];
            if (existing->slot != in->slot || existing->offset != in->offset || existing->width != in->width
                    || existing->shift != in->shift || existing->mask != in->mask) continue;
            existing->vertex_stage = TRUE;
            break;
        }
        if (j == specialization->flat_count)
        {
            if (j == D3D12_GL_MAX_FLAT_SELECTORS) return E_NOTIMPL;
            specialization->flat_inputs[specialization->flat_count++] = *in;
        }
        map[i] = j;
    }
    for (i = 0; i < vertex->binding_count; ++i)
        if (vertex->bindings[i].resource.index_kind == D3D12_GL_INDEX_FLAT)
            vertex->bindings[i].resource.flat_selector = map[vertex->bindings[i].resource.flat_selector];
    specialization->has_flat = !!specialization->flat_count;
    for (i = 0; i < specialization->flat_count; ++i)
    {
        const struct d3d12_gl_flat_input *in = &specialization->flat_inputs[i];
        if (in->slot >= 32 || (in->width != 1 && in->width != 2 && in->width != 4)) return E_NOTIMPL;
        if (!in->per_instance && topology != D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE) return E_NOTIMPL;
    }
    return S_OK;
}

static HRESULT validate_specialization(const struct gl_root *root, const struct d3d12_gl_shader_specialization *specialization,
        const struct d3d12_gl_vertex_input *input, D3D12_PRIMITIVE_TOPOLOGY_TYPE topology)
{
    const struct d3d12_gl_shader_binding *binding;
    UINT i, parameter, offset;
    BOOL has_flat = FALSE;
    HRESULT hr;
    if (!specialization->enabled || !specialization->binding_count
            || specialization->binding_count > D3D12_GL_MAX_SHADER_BINDINGS) return E_NOTIMPL;
    for (i = 0; i < specialization->binding_count; ++i)
    {
        binding = &specialization->bindings[i];
        if (!binding->descriptor_count || (binding->srv_dimension != D3D_SRV_DIMENSION_TEXTURE2D
                && binding->srv_dimension != D3D_SRV_DIMENSION_TEXTURE2DARRAY
                && binding->srv_dimension != D3D_SRV_DIMENSION_TEXTURECUBE)) return E_NOTIMPL;
        if (binding->index_kind == D3D12_GL_INDEX_FLAT) has_flat = TRUE;
        else if (binding->index_kind == D3D12_GL_INDEX_CBV)
        {
            if (FAILED(hr = find_descriptor_cb(root, binding, &parameter, &offset))) return hr;
        }
        else if (binding->index_kind == D3D12_GL_INDEX_LITERAL)
        {
            if (binding->literal + (UINT)binding->addend >= binding->descriptor_count) return E_INVALIDARG;
        }
        else return E_NOTIMPL;
    }
    if (has_flat != !!specialization->has_flat || has_flat != !!specialization->flat_count
            || specialization->flat_count > D3D12_GL_MAX_FLAT_SELECTORS) return E_INVALIDARG;
    for (i = 0; i < specialization->binding_count; ++i)
        if (specialization->bindings[i].index_kind == D3D12_GL_INDEX_FLAT
                && specialization->bindings[i].flat_selector >= specialization->flat_count) return E_INVALIDARG;
    return S_OK;
}

static BOOL valid_stencil_face(const D3D12_DEPTH_STENCILOP_DESC *face)
{
    return face->StencilFailOp >= D3D12_STENCIL_OP_KEEP && face->StencilFailOp <= D3D12_STENCIL_OP_DECR
            && face->StencilDepthFailOp >= D3D12_STENCIL_OP_KEEP && face->StencilDepthFailOp <= D3D12_STENCIL_OP_DECR
            && face->StencilPassOp >= D3D12_STENCIL_OP_KEEP && face->StencilPassOp <= D3D12_STENCIL_OP_DECR
            && face->StencilFunc >= D3D12_COMPARISON_FUNC_NEVER && face->StencilFunc <= D3D12_COMPARISON_FUNC_ALWAYS;
}

static void map_stencil_face(D3D11_DEPTH_STENCILOP_DESC *dst, const D3D12_DEPTH_STENCILOP_DESC *src)
{
    dst->StencilFailOp = (D3D11_STENCIL_OP)src->StencilFailOp;
    dst->StencilDepthFailOp = (D3D11_STENCIL_OP)src->StencilDepthFailOp;
    dst->StencilPassOp = (D3D11_STENCIL_OP)src->StencilPassOp;
    dst->StencilFunc = (D3D11_COMPARISON_FUNC)src->StencilFunc;
}

static UINT64 shader_hash(const D3D12_SHADER_BYTECODE *code)
{
    const BYTE *bytes = code->pShaderBytecode;
    UINT64 hash = 14695981039346656037ull;
    SIZE_T i;
    if (!bytes || code->BytecodeLength > 16 * 1024 * 1024) return 0;
    for (i = 0; i < code->BytecodeLength; ++i) hash = (hash ^ bytes[i]) * 1099511628211ull;
    return hash;
}

/* Optional local diagnostic capture. Shader bytes stay outside the source
 * tree; publish complete files without replacing an existing fingerprint. */
static void dump_shader(const char *stage, const D3D12_SHADER_BYTECODE *code)
{
    char directory[MAX_PATH], path[MAX_PATH], temporary[MAX_PATH];
    DWORD length, written = 0;
    UINT64 hash;
    HANDLE file;
    BOOL complete;
    if (!code->pShaderBytecode || code->BytecodeLength < 32 || code->BytecodeLength > 16 * 1024 * 1024) return;
    length = GetEnvironmentVariableA("WINESKIN_D3D12_DUMP_SHADERS", directory, sizeof(directory));
    if (!length || length >= sizeof(directory) - 80) return;
    hash = shader_hash(code);
    snprintf(path, sizeof(path), "%s\\%s-%08lx%08lx.dxbc", directory, stage, (DWORD)(hash >> 32), (DWORD)hash);
    if (GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES) return;
    snprintf(temporary, sizeof(temporary), "%s.tmp-%08lx-%08lx", path, GetCurrentProcessId(), GetCurrentThreadId());
    file = CreateFileA(temporary, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) { WARN("Could not create shader capture, error %lu.\n", GetLastError()); return; }
    complete = WriteFile(file, code->pShaderBytecode, code->BytecodeLength, &written, NULL)
            && written == code->BytecodeLength;
    CloseHandle(file);
    if (!complete || !MoveFileExA(temporary, path, MOVEFILE_WRITE_THROUGH)) DeleteFileA(temporary);
}

static void trace_graphics_pipeline(const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc)
{
    const D3D12_INPUT_ELEMENT_DESC *e;
    const D3D12_RENDER_TARGET_BLEND_DESC *blend;
    struct gl_root *root;
    UINT i;
    if (!TRACE_ON(d3d12) || !desc) return;
    root = root_from_iface(desc->pRootSignature);
    TRACE("PSO root %p owned %u flags %#x parameters %u, SO entries %u strides %u rasterized %#x, stripcut %u node %#x cached bytes %Iu.\n",
            desc->pRootSignature, !!root, root ? root->flags : 0, root ? root->desc->NumParameters : 0,
            desc->StreamOutput.NumEntries, desc->StreamOutput.NumStrides, desc->StreamOutput.RasterizedStream,
            desc->IBStripCutValue, desc->NodeMask, desc->CachedPSO.CachedBlobSizeInBytes);
    TRACE("PSO blend alpha-to-coverage %u independent %u.\n",
            desc->BlendState.AlphaToCoverageEnable, desc->BlendState.IndependentBlendEnable);
    for (i = 0; i < 8; ++i)
    {
        blend = &desc->BlendState.RenderTarget[i];
        TRACE("PSO blend RT %u enabled %u logic-enabled %u src %u dst %u op %u src-alpha %u dst-alpha %u alpha-op %u logic-op %u mask %#x.\n",
                i, blend->BlendEnable, blend->LogicOpEnable, blend->SrcBlend, blend->DestBlend, blend->BlendOp,
                blend->SrcBlendAlpha, blend->DestBlendAlpha, blend->BlendOpAlpha, blend->LogicOp, blend->RenderTargetWriteMask);
    }
    TRACE("PSO VS bytes %Iu fnv1a64 %s, PS bytes %Iu fnv1a64 %s.\n",
            desc->VS.BytecodeLength, wine_dbgstr_longlong(shader_hash(&desc->VS)),
            desc->PS.BytecodeLength, wine_dbgstr_longlong(shader_hash(&desc->PS)));
    TRACE("PSO GS bytes %Iu fnv1a64 %s, HS bytes %Iu fnv1a64 %s, DS bytes %Iu fnv1a64 %s.\n",
            desc->GS.BytecodeLength, wine_dbgstr_longlong(shader_hash(&desc->GS)),
            desc->HS.BytecodeLength, wine_dbgstr_longlong(shader_hash(&desc->HS)),
            desc->DS.BytecodeLength, wine_dbgstr_longlong(shader_hash(&desc->DS)));
    TRACE("PSO input elements %u, topology %u, render targets %u, DSV format %u, depth %u/write %u/func %u, stencil %u.\n",
            desc->InputLayout.NumElements, desc->PrimitiveTopologyType, desc->NumRenderTargets, desc->DSVFormat,
            desc->DepthStencilState.DepthEnable, desc->DepthStencilState.DepthWriteMask,
            desc->DepthStencilState.DepthFunc, desc->DepthStencilState.StencilEnable);
    TRACE("PSO raster fill %u cull %u frontCCW %u depthclip %u bias %d clamp %g slope %g, MS %u AAline %u forced %u conservative %u, sample %u:%u mask %#x flags %#x.\n",
            desc->RasterizerState.FillMode, desc->RasterizerState.CullMode, desc->RasterizerState.FrontCounterClockwise,
            desc->RasterizerState.DepthClipEnable, desc->RasterizerState.DepthBias, desc->RasterizerState.DepthBiasClamp,
            desc->RasterizerState.SlopeScaledDepthBias, desc->RasterizerState.MultisampleEnable,
            desc->RasterizerState.AntialiasedLineEnable, desc->RasterizerState.ForcedSampleCount,
            desc->RasterizerState.ConservativeRaster, desc->SampleDesc.Count, desc->SampleDesc.Quality,
            desc->SampleMask, desc->Flags);
    for (i = 0; i < desc->NumRenderTargets && i < 8; ++i) TRACE("PSO RTV %u format %u.\n", i, desc->RTVFormats[i]);
    for (i = 0; desc->InputLayout.pInputElementDescs && i < desc->InputLayout.NumElements && i < 32; ++i)
    {
        e = &desc->InputLayout.pInputElementDescs[i];
        TRACE("PSO input %u semantic %s:%u format %u slot %u offset %#x class %u step %u.\n",
                i, debugstr_a(e->SemanticName), e->SemanticIndex, e->Format, e->InputSlot,
                e->AlignedByteOffset, e->InputSlotClass, e->InstanceDataStepRate);
    }
}

static BOOL vertex_format_size(DXGI_FORMAT format, UINT *size, UINT *alignment)
{
    *alignment = 4;
    switch (format)
    {
        case DXGI_FORMAT_R32G32B32A32_FLOAT: case DXGI_FORMAT_R32G32B32A32_UINT: case DXGI_FORMAT_R32G32B32A32_SINT:
            *size = 16; return TRUE;
        case DXGI_FORMAT_R32G32B32_FLOAT: case DXGI_FORMAT_R32G32B32_UINT: case DXGI_FORMAT_R32G32B32_SINT:
            *size = 12; return TRUE;
        case DXGI_FORMAT_R32G32_FLOAT: case DXGI_FORMAT_R32G32_UINT: case DXGI_FORMAT_R32G32_SINT:
            *size = 8; return TRUE;
        case DXGI_FORMAT_R32_FLOAT: case DXGI_FORMAT_R32_UINT: case DXGI_FORMAT_R32_SINT:
        case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R10G10B10A2_UINT: case DXGI_FORMAT_R11G11B10_FLOAT:
            *size = 4; return TRUE;
        case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM: case DXGI_FORMAT_R16G16B16A16_SNORM:
        case DXGI_FORMAT_R16G16B16A16_UINT: case DXGI_FORMAT_R16G16B16A16_SINT:
            *size = 8; *alignment = 2; return TRUE;
        case DXGI_FORMAT_R16G16_FLOAT: case DXGI_FORMAT_R16G16_UNORM: case DXGI_FORMAT_R16G16_SNORM:
        case DXGI_FORMAT_R16G16_UINT: case DXGI_FORMAT_R16G16_SINT:
            *size = 4; *alignment = 2; return TRUE;
        case DXGI_FORMAT_R16_FLOAT: case DXGI_FORMAT_R16_UNORM: case DXGI_FORMAT_R16_SNORM:
        case DXGI_FORMAT_R16_UINT: case DXGI_FORMAT_R16_SINT:
            *size = 2; *alignment = 2; return TRUE;
        case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_SNORM:
        case DXGI_FORMAT_R8G8B8A8_UINT: case DXGI_FORMAT_R8G8B8A8_SINT:
            *size = 4; *alignment = 1; return TRUE;
        case DXGI_FORMAT_R8G8_UNORM: case DXGI_FORMAT_R8G8_SNORM: case DXGI_FORMAT_R8G8_UINT: case DXGI_FORMAT_R8G8_SINT:
            *size = 2; *alignment = 1; return TRUE;
        case DXGI_FORMAT_R8_UNORM: case DXGI_FORMAT_R8_SNORM: case DXGI_FORMAT_R8_UINT: case DXGI_FORMAT_R8_SINT:
            *size = 1; *alignment = 1; return TRUE;
        default:
            return FALSE;
    }
}

BOOL d3d12_gl_vertex_format_supported(DXGI_FORMAT format)
{
    UINT size, alignment;
    return vertex_format_size(format, &size, &alignment);
}

static HRESULT map_input_layout(const D3D12_INPUT_LAYOUT_DESC *desc, const D3D12_SHADER_BYTECODE *vs,
        D3D11_INPUT_ELEMENT_DESC elements[32], UINT *element_count, struct d3d12_gl_vertex_input *input)
{
    const struct vkd3d_shader_code code = {vs->pShaderBytecode, vs->BytecodeLength};
    struct vkd3d_shader_signature signature = {0};
    const struct vkd3d_shader_signature_element *semantic;
    const D3D12_INPUT_ELEMENT_DESC *e;
    D3D11_INPUT_ELEMENT_DESC *mapped;
    UINT i, j, size, alignment, offset, slot, next_offset[32] = {0};
    BOOL instance;
    HRESULT hr = S_OK;
    *element_count = 0;
    if (desc->NumElements > 32 || (desc->NumElements && !desc->pInputElementDescs)) return E_INVALIDARG;
    if (vkd3d_shader_parse_input_signature(&code, &signature, NULL) < 0) return E_INVALIDARG;
    for (i = 0; i < desc->NumElements; ++i)
    {
        e = &desc->pInputElementDescs[i];
        if (!e->SemanticName) { hr = E_INVALIDARG; goto done; }
        semantic = NULL;
        for (j = 0; j < signature.element_count; ++j)
            if (!stricmp(e->SemanticName, signature.elements[j].semantic_name)
                    && e->SemanticIndex == signature.elements[j].semantic_index)
            { semantic = &signature.elements[j]; break; }
        /* System-generated IDs are supplied by Draw, not a byte beyond the
         * application's vertex stride, also when the layout lists them. */
        if (semantic && (semantic->sysval_semantic == VKD3D_SHADER_SV_VERTEX_ID
                || semantic->sysval_semantic == VKD3D_SHADER_SV_INSTANCE_ID)) continue;
        if ((slot = e->InputSlot) >= 32
                || (e->InputSlotClass != D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA
                && e->InputSlotClass != D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA))
        { hr = E_INVALIDARG; goto done; }
        instance = e->InputSlotClass == D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA;
        if ((!instance && e->InstanceDataStepRate) || !vertex_format_size(e->Format, &size, &alignment))
        { hr = E_NOTIMPL; goto done; }
        offset = e->AlignedByteOffset;
        if (offset == D3D12_APPEND_ALIGNED_ELEMENT) offset = (next_offset[slot] + alignment - 1) & ~(alignment - 1);
        if (offset > 2048 || size > 2048 - offset || offset % alignment) { hr = E_NOTIMPL; goto done; }
        next_offset[slot] = offset + size;
        /* Unused physical elements still determine subsequent APPEND offsets,
         * but cannot create a buffer requirement in this shader. */
        if (!semantic) continue;
        if ((input->slot_mask & (1u << slot))
                && (input->per_instance[slot] != instance || input->step[slot] != e->InstanceDataStepRate))
        { hr = E_INVALIDARG; goto done; }
        input->slot_mask |= 1u << slot;
        input->per_instance[slot] = instance;
        input->step[slot] = e->InstanceDataStepRate;
        input->extent[slot] = max(input->extent[slot], offset + size);
        mapped = &elements[(*element_count)++];
        mapped->SemanticName = e->SemanticName;
        mapped->SemanticIndex = e->SemanticIndex;
        mapped->Format = e->Format;
        mapped->InputSlot = slot;
        mapped->AlignedByteOffset = offset;
        mapped->InputSlotClass = (D3D11_INPUT_CLASSIFICATION)e->InputSlotClass;
        mapped->InstanceDataStepRate = e->InstanceDataStepRate;
    }
done:
    vkd3d_shader_free_shader_signature(&signature);
    return hr;
}

HRESULT d3d12_gl_vertex_input_get(struct d3d12_gl_device *device, ID3D12PipelineState *iface,
        struct d3d12_gl_vertex_input *input)
{
    struct gl_pipeline *pipeline = pipeline_from_iface(iface);
    if (!pipeline || pipeline->device != device || pipeline->cs || !input) return E_INVALIDARG;
    *input = pipeline->vertex_input;
    return S_OK;
}

static HRESULT reject_graphics_pipeline(HRESULT hr, const char *reason)
{
    WARN("Graphics PSO rejected at %s, hr %#lx.\n", reason, hr);
    return hr;
}

static HRESULT tailored_graphics_create(struct d3d12_gl_device *device, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc,
        REFIID iid, void **out)
{
    struct gl_pipeline *pipeline = NULL;
    struct gl_root *root;
    D3D11_BLEND_DESC blend = {0};
    D3D11_RASTERIZER_DESC rasterizer = {0};
    D3D11_DEPTH_STENCIL_DESC depth = {0};
    D3D11_BUFFER_DESC cb_desc = {0};
    UINT cb_sizes[2][14] = {{0}}, cb_parameters[2][14] = {{0}}, stage, reg, parameter, offset;
    BOOL textured = FALSE;
    D3D11_INPUT_ELEMENT_DESC elements[32];
    UINT element_count;
    struct d3d12_gl_vertex_input vertex_input = {0};
    struct d3d12_gl_shader_specialization specialization = {0};
    struct vkd3d_shader_code rewritten_ps = {0}, rewritten_vs = {0};
    struct d3d12_gl_vertex_specialization vertex_specialization = {0};
    D3D12_SHADER_BYTECODE ps_bytecode, vs_bytecode;
    D3D_SRV_DIMENSION singleton_dimension = D3D_SRV_DIMENSION_TEXTURE2D;
    const D3D12_RENDER_TARGET_BLEND_DESC *rt;
    HRESULT hr;
    void *object;
    UINT i;
    const char *failure_stage = "descriptor validation";
    LONGLONG create_start;
    if (out) *out = NULL;
    create_start = d3d12_gl_perf_ticks();
    trace_graphics_pipeline(desc);
    if (desc)
    {
        dump_shader("vs", &desc->VS); dump_shader("ps", &desc->PS);
        dump_shader("gs", &desc->GS); dump_shader("hs", &desc->HS); dump_shader("ds", &desc->DS);
    }
    if (!desc || !(root = root_from_iface(desc->pRootSignature)) || root->device != device)
        return reject_graphics_pipeline(E_INVALIDARG, "root ownership");
    if (!root->tailored) return E_NOTIMPL;
    if (desc->DS.BytecodeLength || desc->HS.BytecodeLength || desc->GS.BytecodeLength)
        return reject_graphics_pipeline(E_NOTIMPL, "geometry/tessellation stages");
    /* Without declarations, stream-output strides and RasterizedStream are
     * inactive, including D3D12_SO_NO_RASTERIZED_STREAM in zero-entry structs. */
    if (desc->StreamOutput.NumEntries)
        return reject_graphics_pipeline(E_NOTIMPL, "active stream-output declarations");
    /* The command frontend currently accepts only point/line/triangle lists.
     * Strip-cut settings have no effect on lists, but invalid enums still fail. */
    if (desc->IBStripCutValue != D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED
            && desc->IBStripCutValue != D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFF
            && desc->IBStripCutValue != D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFFFFFF)
        return reject_graphics_pipeline(E_INVALIDARG, "invalid index strip-cut value");
    if (desc->PrimitiveTopologyType != D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE
            && desc->PrimitiveTopologyType != D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE
            && desc->PrimitiveTopologyType != D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT)
        return reject_graphics_pipeline(E_NOTIMPL, "primitive topology type");
    if (desc->NumRenderTargets > 8)
        return reject_graphics_pipeline(E_INVALIDARG, "render-target count");
    if (desc->DSVFormat != DXGI_FORMAT_UNKNOWN && desc->DSVFormat != DXGI_FORMAT_D32_FLOAT
            && desc->DSVFormat != DXGI_FORMAT_D24_UNORM_S8_UINT && desc->DSVFormat != DXGI_FORMAT_D32_FLOAT_S8X24_UINT
            && desc->DSVFormat != DXGI_FORMAT_D16_UNORM)
        return reject_graphics_pipeline(E_NOTIMPL, "depth-stencil format");
    /* The sample count is the render targets'; Direct3D 11 takes it from them. */
    if (!desc->SampleDesc.Count || desc->SampleDesc.Count > 32 || (desc->SampleDesc.Count & (desc->SampleDesc.Count - 1)))
        return reject_graphics_pipeline(E_INVALIDARG, "sample count");
    if (desc->NodeMask > 1 || desc->CachedPSO.CachedBlobSizeInBytes || desc->Flags)
        return reject_graphics_pipeline(E_NOTIMPL, "node/cached-PSO/flags");
    if (desc->RasterizerState.ForcedSampleCount || desc->RasterizerState.ConservativeRaster
            || desc->RasterizerState.DepthBiasClamp != 0.0f)
        return reject_graphics_pipeline(E_NOTIMPL, "rasterizer forced samples/conservative/bias clamp");
    if (desc->InputLayout.NumElements && !(root->flags & D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT))
        return reject_graphics_pipeline(E_INVALIDARG, "root disables input assembler");
    if (FAILED(hr = map_input_layout(&desc->InputLayout, &desc->VS, elements, &element_count, &vertex_input)))
        return reject_graphics_pipeline(hr, "input-layout mapping");
    if ((desc->DepthStencilState.DepthEnable || desc->DepthStencilState.StencilEnable)
            && desc->DSVFormat == DXGI_FORMAT_UNKNOWN) return reject_graphics_pipeline(E_INVALIDARG, "depth/stencil without DSV format");
    if (desc->DepthStencilState.StencilEnable && desc->DSVFormat != DXGI_FORMAT_D24_UNORM_S8_UINT && desc->DSVFormat != DXGI_FORMAT_D32_FLOAT_S8X24_UINT)
        return reject_graphics_pipeline(E_INVALIDARG, "stencil with depth-only format");
    if (desc->DepthStencilState.DepthEnable
            && (desc->DepthStencilState.DepthFunc < D3D12_COMPARISON_FUNC_NEVER
            || desc->DepthStencilState.DepthFunc > D3D12_COMPARISON_FUNC_ALWAYS
            || (desc->DepthStencilState.DepthWriteMask != D3D12_DEPTH_WRITE_MASK_ZERO
            && desc->DepthStencilState.DepthWriteMask != D3D12_DEPTH_WRITE_MASK_ALL)))
        return reject_graphics_pipeline(E_INVALIDARG, "depth function/write-mask");
    if (desc->DepthStencilState.StencilEnable
            && (!valid_stencil_face(&desc->DepthStencilState.FrontFace)
            || !valid_stencil_face(&desc->DepthStencilState.BackFace)))
        return reject_graphics_pipeline(E_INVALIDARG, "stencil operations");
    for (i = 0; i < ARRAY_SIZE(blend.RenderTarget); ++i)
    {
        /* Unused descriptors may contain arbitrary values and cannot reject
         * or affect this PSO. Without independent blending, every target
         * uses the first descriptor. */
        if (i >= desc->NumRenderTargets)
        {
            blend.RenderTarget[i].SrcBlend = blend.RenderTarget[i].SrcBlendAlpha = D3D11_BLEND_ONE;
            blend.RenderTarget[i].DestBlend = blend.RenderTarget[i].DestBlendAlpha = D3D11_BLEND_ZERO;
            blend.RenderTarget[i].BlendOp = blend.RenderTarget[i].BlendOpAlpha = D3D11_BLEND_OP_ADD;
            continue;
        }
        rt = &desc->BlendState.RenderTarget[desc->BlendState.IndependentBlendEnable ? i : 0];
        if (rt->LogicOpEnable) return reject_graphics_pipeline(E_NOTIMPL, "active render-target logic operation");
        /* Factors introduced after D3D11 have no matching state enum. */
        if (rt->BlendEnable && (rt->SrcBlend > D3D12_BLEND_INV_SRC1_ALPHA || rt->DestBlend > D3D12_BLEND_INV_SRC1_ALPHA
                || rt->SrcBlendAlpha > D3D12_BLEND_INV_SRC1_ALPHA || rt->DestBlendAlpha > D3D12_BLEND_INV_SRC1_ALPHA))
            return reject_graphics_pipeline(E_NOTIMPL, "active render-target blend factors");
        blend.RenderTarget[i].BlendEnable = rt->BlendEnable;
        blend.RenderTarget[i].SrcBlend = rt->BlendEnable ? (D3D11_BLEND)rt->SrcBlend : D3D11_BLEND_ONE;
        blend.RenderTarget[i].DestBlend = rt->BlendEnable ? (D3D11_BLEND)rt->DestBlend : D3D11_BLEND_ZERO;
        blend.RenderTarget[i].BlendOp = rt->BlendEnable ? (D3D11_BLEND_OP)rt->BlendOp : D3D11_BLEND_OP_ADD;
        blend.RenderTarget[i].SrcBlendAlpha = rt->BlendEnable ? (D3D11_BLEND)rt->SrcBlendAlpha : D3D11_BLEND_ONE;
        blend.RenderTarget[i].DestBlendAlpha = rt->BlendEnable ? (D3D11_BLEND)rt->DestBlendAlpha : D3D11_BLEND_ZERO;
        blend.RenderTarget[i].BlendOpAlpha = rt->BlendEnable ? (D3D11_BLEND_OP)rt->BlendOpAlpha : D3D11_BLEND_OP_ADD;
        blend.RenderTarget[i].RenderTargetWriteMask = rt->RenderTargetWriteMask;
    }
    vs_bytecode = desc->VS;
    failure_stage = "vertex resource specialization";
    hr = d3d12_gl_shader_specialize_vertex_fetch(&desc->VS, &desc->InputLayout, &vertex_specialization, &rewritten_vs);
    if (FAILED(hr)) goto done;
    if (hr == S_FALSE) memset(&vertex_specialization, 0, sizeof(vertex_specialization));
    else
    {
        failure_stage = "vertex resource specialization metadata";
        if (FAILED(hr = validate_vertex_specialization(root, &vertex_specialization))) goto done;
        vs_bytecode.pShaderBytecode = rewritten_vs.code;
        vs_bytecode.BytecodeLength = rewritten_vs.size;
        TRACE("Specializing %u draw-uniform vertex resources, rewritten VS bytes %Iu.\n",
                vertex_specialization.binding_count, rewritten_vs.size);
    }
    ps_bytecode = desc->PS;
    if (desc->PS.BytecodeLength)
    {
    failure_stage = "shader specialization";
    hr = d3d12_gl_shader_specialize_flat_texture(&desc->VS, &desc->PS, &desc->InputLayout,
            &specialization, &rewritten_ps);
    if (FAILED(hr)) goto done;
    if (hr == S_FALSE) memset(&specialization, 0, sizeof(specialization));
    if (hr == S_OK)
    {
        failure_stage = "shader specialization metadata";
        if (FAILED(hr = validate_specialization(root, &specialization, &vertex_input, desc->PrimitiveTopologyType))) goto done;
        TRACE("Specializing %u texture/sampler bindings, flat %u slot %u offset %u width %u, rewritten PS bytes %Iu.\n",
                specialization.binding_count, specialization.has_flat, specialization.input_slot,
                specialization.input_offset, specialization.input_width, rewritten_ps.size);
        for (i = 0; i < specialization.binding_count; ++i)
        {
            const struct d3d12_gl_shader_binding *binding = &specialization.bindings[i];
            TRACE("Binding %u index kind %u cb b%u space%u vec%u component%u literal%u addend%d, SRV space%u base%u sampler space%u base%u count%u dim%u zero-null%u.\n",
                    i, binding->index_kind, binding->cb_register, binding->cb_space, binding->cb_vec, binding->cb_component,
                    binding->literal, binding->addend, binding->srv_register_space, binding->srv_base_register,
                    binding->sampler_register_space, binding->sampler_base_register, binding->descriptor_count,
                    binding->srv_dimension, binding->zero_is_null);
        }
        ps_bytecode.pShaderBytecode = rewritten_ps.code;
        ps_bytecode.BytecodeLength = rewritten_ps.size;
    }
    }
    failure_stage = "flat selector merge";
    if (FAILED(hr = merge_flat_inputs(&specialization, &vertex_specialization, desc->PrimitiveTopologyType))) goto done;
    failure_stage = "vertex shader validation";
    if (FAILED(hr = validate_shader(&vs_bytecode, 1, cb_sizes[0], NULL, !!element_count, NULL,
            vertex_specialization.enabled ? &vertex_specialization : NULL, NULL))) goto done;
    failure_stage = "pixel shader validation";
    if (desc->PS.BytecodeLength && FAILED(hr = validate_shader(&ps_bytecode, 0, cb_sizes[1], &textured, FALSE,
            specialization.enabled ? &specialization : NULL, NULL, &singleton_dimension))) goto done;
    if (!specialization.enabled) specialization.srv_dimension = singleton_dimension;
    if (textured)
    {
        UINT slot, sampler, count = specialization.enabled ? specialization.binding_count : 1;
        failure_stage = "root texture/sampler table mapping";
        for (slot = 0; slot < count; ++slot)
        {
            const struct d3d12_gl_shader_binding *binding = &specialization.bindings[slot];
            UINT last = specialization.enabled ? binding->descriptor_count - 1 : 0;
            for (sampler = 0; sampler < 2; ++sampler)
            {
                UINT space = sampler ? binding->sampler_register_space : binding->srv_register_space;
                UINT base = sampler ? binding->sampler_base_register : binding->srv_base_register;
                if (sampler && specialization.enabled && binding->samplerless) continue;
                if (last > 0xffffffffu - base) { hr = E_INVALIDARG; goto done; }
                if (FAILED(hr = find_texture_table_register(root, !!sampler, space, base, &parameter, &offset))
                        || FAILED(hr = find_texture_table_register(root, !!sampler, space, base + last, &parameter, &offset))) goto done;
            }
        }
    }
    failure_stage = "root constant-buffer mapping";
    for (stage = 0; stage < 2; ++stage)
        for (reg = 0; reg < 14; ++reg)
            if (cb_sizes[stage][reg] && FAILED(hr = find_cb_parameter(root, stage, reg,
                    cb_sizes[stage][reg], &cb_parameters[stage][reg]))) goto done;
    blend.AlphaToCoverageEnable = desc->BlendState.AlphaToCoverageEnable;
    blend.IndependentBlendEnable = desc->BlendState.IndependentBlendEnable;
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
        map_stencil_face(&depth.FrontFace, &desc->DepthStencilState.FrontFace);
        map_stencil_face(&depth.BackFace, &desc->DepthStencilState.BackFace);
    }
    failure_stage = "pipeline allocation";
    if (!(pipeline = calloc(1, sizeof(*pipeline)))) { hr = E_OUTOFMEMORY; goto done; }
    pipeline->ID3D12PipelineState_iface.lpVtbl = &pipeline_vtbl;
    pipeline->refcount = 1;
    pipeline->device = device;
    pipeline->root = root;
    pipeline->tailored = TRUE;
    pipeline->sample_mask = desc->SampleMask;
    pipeline->color_count = desc->NumRenderTargets;
    pipeline->topology_type = desc->PrimitiveTopologyType;
    pipeline->strip_cut = desc->IBStripCutValue;
    pipeline->dsv_format = desc->DSVFormat;
    pipeline->textured = textured;
    pipeline->vs_hash = shader_hash(&desc->VS);
    pipeline->ps_hash = shader_hash(&desc->PS);
    for (i = 0; i < desc->NumRenderTargets; ++i)
        if (blend.RenderTarget[i].BlendEnable) pipeline->order_dependent = TRUE;
    pipeline->vertex_input = vertex_input;
    pipeline->specialization = specialization;
    pipeline->vertex_specialization = vertex_specialization;
    memcpy(pipeline->cb_sizes, cb_sizes, sizeof(cb_sizes));
    memcpy(pipeline->cb_parameters, cb_parameters, sizeof(cb_parameters));
    ID3D12Device9_AddRef(&device->ID3D12Device_iface);
    root_internal_addref(root);
    failure_stage = "native vertex shader creation";
    if (FAILED(hr = ID3D11Device_CreateVertexShader(device->d3d11_device, vs_bytecode.pShaderBytecode,
            vs_bytecode.BytecodeLength, NULL, &pipeline->vs))) goto done;
    failure_stage = "native pixel shader creation";
    if (ps_bytecode.BytecodeLength && FAILED(hr = ID3D11Device_CreatePixelShader(device->d3d11_device,
            ps_bytecode.pShaderBytecode, ps_bytecode.BytecodeLength, NULL, &pipeline->ps))) goto done;
    failure_stage = "native blend-state creation";
    if (FAILED(hr = ID3D11Device_CreateBlendState(device->d3d11_device, &blend, &pipeline->blend))) goto done;
    failure_stage = "native rasterizer-state creation";
    if (FAILED(hr = ID3D11Device_CreateRasterizerState(device->d3d11_device, &rasterizer, &pipeline->rasterizer))) goto done;
    failure_stage = "native depth-stencil-state creation";
    if (FAILED(hr = ID3D11Device_CreateDepthStencilState(device->d3d11_device, &depth, &pipeline->depth))) goto done;
    if (element_count)
    {
        failure_stage = "native input-layout creation";
        if (FAILED(hr = ID3D11Device_CreateInputLayout(device->d3d11_device, elements, element_count,
                vs_bytecode.pShaderBytecode, vs_bytecode.BytecodeLength, &pipeline->input_layout))) goto done;
    }
    cb_desc.Usage = D3D11_USAGE_DEFAULT;
    cb_desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    failure_stage = "native constant-buffer allocation";
    for (stage = 0; stage < 2; ++stage)
        for (reg = 0; reg < 14; ++reg)
        {
            if (!(cb_desc.ByteWidth = cb_sizes[stage][reg])) continue;
            if (FAILED(hr = ID3D11Device_CreateBuffer(device->d3d11_device, &cb_desc, NULL,
                    &pipeline->constant_buffers[stage][reg]))) goto done;
        }
    TRACE_(d3d12_cmd)("pipeline %p: VS %s PS %s, blend %u (%u,%u,%u / %u,%u,%u) mask %#x, depth %u write %u func %u stencil %u, cull %u, "
            "textured %u, specialized %u bindings %u flat selectors, %u vertex bindings.\n", pipeline,
            wine_dbgstr_longlong(shader_hash(&desc->VS)), wine_dbgstr_longlong(shader_hash(&desc->PS)),
            blend.RenderTarget[0].BlendEnable, blend.RenderTarget[0].SrcBlend, blend.RenderTarget[0].DestBlend,
            blend.RenderTarget[0].BlendOp, blend.RenderTarget[0].SrcBlendAlpha, blend.RenderTarget[0].DestBlendAlpha,
            blend.RenderTarget[0].BlendOpAlpha, blend.RenderTarget[0].RenderTargetWriteMask,
            depth.DepthEnable, depth.DepthWriteMask, depth.DepthFunc, depth.StencilEnable, rasterizer.CullMode,
            textured, specialization.enabled ? specialization.binding_count : 0, specialization.flat_count,
            vertex_specialization.enabled ? vertex_specialization.binding_count : 0);
    failure_stage = "requested pipeline interface";
    hr = ID3D12PipelineState_QueryInterface(&pipeline->ID3D12PipelineState_iface, iid, &object);
    if (SUCCEEDED(hr))
    {
        if (out) *out = object;
        else { IUnknown_Release((IUnknown *)object); hr = S_FALSE; }
    }
done:
    if (FAILED(hr))
    {
        reject_graphics_pipeline(hr, failure_stage);
        WARN("Rejected PSO shaders: VS %s, PS %s.\n", wine_dbgstr_longlong(shader_hash(&desc->VS)),
                wine_dbgstr_longlong(shader_hash(&desc->PS)));
        for (i = 0; desc->InputLayout.pInputElementDescs && i < desc->InputLayout.NumElements && i < 32; ++i)
        {
            const D3D12_INPUT_ELEMENT_DESC *e = &desc->InputLayout.pInputElementDescs[i];
            WARN("Rejected PSO input %u: %s:%u format %u slot %u offset %#x class %u step %u.\n", i,
                    debugstr_a(e->SemanticName), e->SemanticIndex, e->Format, e->InputSlot,
                    e->AlignedByteOffset, e->InputSlotClass, e->InstanceDataStepRate);
        }
    }
    create_start = d3d12_gl_perf_ticks() - create_start;
    if (FAILED(hr)) ++d3d12_gl_perf.pipelines_rejected;
    else ++d3d12_gl_perf.pipelines_created;
    d3d12_gl_perf.pipeline_create_ticks += create_start;
    d3d12_gl_perf.pipeline_create_max = max(d3d12_gl_perf.pipeline_create_max, create_start);
    if (pipeline) ID3D12PipelineState_Release(&pipeline->ID3D12PipelineState_iface);
    vkd3d_shader_free_shader_code(&rewritten_ps);
    vkd3d_shader_free_shader_code(&rewritten_vs);
    return hr;
}

HRESULT d3d12_gl_pipeline_validate(struct d3d12_gl_device *device, ID3D12PipelineState *iface)
{
    struct gl_pipeline *pipeline = pipeline_from_iface(iface);
    return pipeline && pipeline->device == device ? S_OK : E_INVALIDARG;
}
HRESULT d3d12_gl_validate_draw(struct d3d12_gl_device *device, ID3D12PipelineState *pipeline_iface,
        ID3D12RootSignature *root_iface, D3D12_PRIMITIVE_TOPOLOGY topology)
{
    struct gl_pipeline *pipeline = pipeline_from_iface(pipeline_iface);
    struct gl_root *root = root_from_iface(root_iface);
    UINT i;
    if (!pipeline || !root || pipeline->device != device || root->device != device
            || pipeline->cs) return E_INVALIDARG;
    if (!roots_compatible(pipeline->root, root)) return E_INVALIDARG;
    switch (topology)
    {
        case D3D_PRIMITIVE_TOPOLOGY_POINTLIST:
            if (pipeline->topology_type != D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT) return E_INVALIDARG;
            break;
        case D3D_PRIMITIVE_TOPOLOGY_LINELIST:
            if (pipeline->topology_type != D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE) return E_INVALIDARG;
            break;
        case D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST:
            if (pipeline->topology_type != D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE) return E_INVALIDARG;
            break;
        default:
            return E_NOTIMPL;
    }
    for (i = 0; i < pipeline->specialization.flat_count; ++i)
        if (!pipeline->specialization.flat_inputs[i].per_instance
                && topology != D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST) return E_NOTIMPL;
    return S_OK;
}
HRESULT d3d12_gl_validate_depth_attachment(struct d3d12_gl_device *device, ID3D12PipelineState *iface,
        ID3D11DepthStencilView *view)
{
    struct gl_pipeline *pipeline = pipeline_from_iface(iface);
    D3D11_DEPTH_STENCIL_VIEW_DESC desc;
    if (!pipeline || pipeline->device != device || pipeline->cs) return E_INVALIDARG;
    /* Depth and stencil tests pass when no depth-stencil view is bound. */
    if (!view) return S_OK;
    ID3D11DepthStencilView_GetDesc(view, &desc);
    if (desc.Format != pipeline->dsv_format && pipeline->dsv_format != DXGI_FORMAT_UNKNOWN)
        WARN("Depth view format %#x differs from pipeline DSV format %#x.\n", desc.Format, pipeline->dsv_format);
    return S_OK;
}

HRESULT d3d12_gl_pipeline_bind_depth(struct d3d12_gl_device *device, ID3D12PipelineState *iface, UINT stencil_ref)
{
    struct gl_pipeline *pipeline = pipeline_from_iface(iface);
    if (!pipeline || pipeline->device != device || pipeline->cs) return E_INVALIDARG;
    ID3D11DeviceContext_OMSetDepthStencilState(device->d3d11_context, pipeline->depth, stencil_ref);
    return S_OK;
}

HRESULT d3d12_gl_pipeline_bind(struct d3d12_gl_device *device, ID3D12PipelineState *iface)
{
    struct gl_pipeline *pipeline = pipeline_from_iface(iface);
    const float blend_factor[] = {1.0f, 1.0f, 1.0f, 1.0f};
    if (!pipeline || pipeline->device != device) return E_INVALIDARG;
    if (!pipeline->used)
    {
        pipeline->used = TRUE;
        ++d3d12_gl_perf.pipeline_first_uses;
    }
    if (pipeline->cs)
    {
        ID3D11DeviceContext_CSSetShader(device->d3d11_context, pipeline->cs, NULL, 0);
        ID3D11DeviceContext_VSSetShader(device->d3d11_context, NULL, NULL, 0);
        ID3D11DeviceContext_PSSetShader(device->d3d11_context, NULL, NULL, 0);
        ID3D11DeviceContext_GSSetShader(device->d3d11_context, NULL, NULL, 0);
        ID3D11DeviceContext_HSSetShader(device->d3d11_context, NULL, NULL, 0);
        ID3D11DeviceContext_DSSetShader(device->d3d11_context, NULL, NULL, 0);
        return S_OK;
    }
    ID3D11DeviceContext_CSSetShader(device->d3d11_context, NULL, NULL, 0);
    ID3D11DeviceContext_VSSetShader(device->d3d11_context, pipeline->vs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(device->d3d11_context, pipeline->ps, NULL, 0);
    ID3D11DeviceContext_GSSetShader(device->d3d11_context, NULL, NULL, 0);
    ID3D11DeviceContext_HSSetShader(device->d3d11_context, NULL, NULL, 0);
    ID3D11DeviceContext_DSSetShader(device->d3d11_context, NULL, NULL, 0);
    ID3D11DeviceContext_IASetInputLayout(device->d3d11_context, pipeline->input_layout);
    ID3D11DeviceContext_RSSetState(device->d3d11_context, pipeline->rasterizer);
    ID3D11DeviceContext_OMSetBlendState(device->d3d11_context, pipeline->blend, blend_factor, pipeline->sample_mask);
    ID3D11DeviceContext_OMSetDepthStencilState(device->d3d11_context, pipeline->depth, 0);
    d3d12_gl_set_strip_cut(device, pipeline->strip_cut);
    return S_OK;
}

HRESULT d3d12_gl_compute_root_validate(struct d3d12_gl_device *device, ID3D12RootSignature *iface, UINT index)
{
    struct gl_root *root = root_from_iface(iface);
    return root && root->device == device && root->compute_uav && !index ? S_OK : E_INVALIDARG;
}

static HRESULT tailored_compute_create(struct d3d12_gl_device *device, const D3D12_COMPUTE_PIPELINE_STATE_DESC *desc,
        REFIID iid, void **out)
{
    struct gl_pipeline *pipeline;
    struct gl_root *root;
    void *object;
    HRESULT hr;
    if (out) *out = NULL;
    if (!desc || !(root = root_from_iface(desc->pRootSignature)) || root->device != device || !root->compute_uav)
        return E_INVALIDARG;
    if (desc->NodeMask > 1 || desc->Flags || desc->CachedPSO.CachedBlobSizeInBytes) return E_NOTIMPL;
    if (FAILED(hr = validate_shader(&desc->CS, 5, NULL, NULL, FALSE, NULL, NULL, NULL))) return hr;
    if (!(pipeline = calloc(1, sizeof(*pipeline)))) return E_OUTOFMEMORY;
    pipeline->ID3D12PipelineState_iface.lpVtbl = &pipeline_vtbl;
    pipeline->refcount = 1;
    pipeline->device = device;
    pipeline->root = root;
    pipeline->tailored = TRUE;
    ID3D12Device9_AddRef(&device->ID3D12Device_iface);
    root_internal_addref(root);
    if (SUCCEEDED(hr = ID3D11Device_CreateComputeShader(device->d3d11_device, desc->CS.pShaderBytecode,
            desc->CS.BytecodeLength, NULL, &pipeline->cs)))
    {
        hr = ID3D12PipelineState_QueryInterface(&pipeline->ID3D12PipelineState_iface, iid, &object);
        if (SUCCEEDED(hr))
        {
            if (out) *out = object;
            else { IUnknown_Release((IUnknown *)object); hr = S_FALSE; }
        }
    }
    ID3D12PipelineState_Release(&pipeline->ID3D12PipelineState_iface);
    return hr;
}

HRESULT d3d12_gl_validate_dispatch(struct d3d12_gl_device *device, ID3D12PipelineState *pipeline_iface,
        ID3D12RootSignature *root_iface, ID3D11UnorderedAccessView *uav)
{
    struct gl_pipeline *pipeline = pipeline_from_iface(pipeline_iface);
    struct gl_root *root = root_from_iface(root_iface);
    if (!pipeline || !root || pipeline->device != device || root->device != device
            || !pipeline->cs || !root->compute_uav || !uav) return E_INVALIDARG;
    return S_OK;
}

HRESULT d3d12_gl_compute_bind(struct d3d12_gl_device *device, ID3D12PipelineState *iface, ID3D11UnorderedAccessView *uav)
{
    struct gl_pipeline *pipeline = pipeline_from_iface(iface);
    if (!pipeline || pipeline->device != device || !pipeline->cs || !uav) return E_INVALIDARG;
    ID3D11DeviceContext_CSSetShader(device->d3d11_context, pipeline->cs, NULL, 0);
    ID3D11DeviceContext_CSSetUnorderedAccessViews(device->d3d11_context, 0, 1, &uav, NULL);
    return S_OK;
}

HRESULT d3d12_gl_graphics_arguments_validate(struct d3d12_gl_device *device, ID3D12PipelineState *iface,
        ID3D12RootSignature *root_iface, const struct d3d12_gl_root_argument *arguments)
{
    struct gl_pipeline *pipeline = pipeline_from_iface(iface);
    struct gl_root *root = root_from_iface(root_iface);
    const D3D12_ROOT_PARAMETER *p;
    const struct d3d12_gl_root_argument *argument;
    UINT parameter, slot, offset;
    HRESULT hr;
    if (!pipeline || !root || !arguments || pipeline->device != device || root->device != device
            || pipeline->cs || !roots_compatible(pipeline->root, root)) return E_INVALIDARG;
    /* Root constants the application has not set read as zero. A declared
     * constant buffer the application leaves unbound is one the shader does not
     * read for this draw. */
    for (slot = 0; slot < pipeline->specialization.binding_count; ++slot)
    {
        const struct d3d12_gl_shader_binding *binding = &pipeline->specialization.bindings[slot];
        if (binding->index_kind != D3D12_GL_INDEX_CBV) continue;
        if (FAILED(hr = find_descriptor_cb(root, binding, &parameter, &offset))) return hr;
        p = &root->desc->pParameters[parameter];
        argument = &arguments[parameter];
        if (p->ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS)
        {
            if (!(argument->constants_defined & ((UINT64)1 << (offset / 4))))
            {
                WARN("Descriptor index word %u of root parameter %u is not set.\n", offset / 4, parameter);
                return E_INVALIDARG;
            }
        }
        else if (!argument->cbv.owner || (!argument->cbv.cpu_data && !argument->cbv.buffer)
                || offset > argument->cbv.size || 4 > argument->cbv.size - offset)
        {
            WARN("Descriptor index at byte %u of root parameter %u has no readable constant buffer view.\n", offset, parameter);
            return E_INVALIDARG;
        }
    }
    return S_OK;
}

/* Uploads CPU constants to a native constant buffer unless it holds them. */
static void update_constants(struct d3d12_gl_device *device, struct gl_pipeline *pipeline, UINT stage, UINT reg,
        const void *data, UINT bytes)
{
    UINT size = pipeline->cb_sizes[stage][reg];
    D3D11_BOX box = {0, 0, 0, bytes, 1, 1};
    if (!pipeline->constant_state[stage][reg].data)
        pipeline->constant_state[stage][reg].data = malloc(size);
    else if (!pipeline->constant_state[stage][reg].gpu && pipeline->constant_state[stage][reg].bytes >= bytes
            && !memcmp(pipeline->constant_state[stage][reg].data, data, bytes))
    {
        ++d3d12_gl_perf.constant_skips;
        return;
    }
    ++d3d12_gl_perf.constant_updates;
    d3d12_gl_perf.constant_bytes += bytes;
    ID3D11DeviceContext_UpdateSubresource(device->d3d11_context,
            (ID3D11Resource *)pipeline->constant_buffers[stage][reg], 0, bytes < size ? &box : NULL, data, 0, 0);
    pipeline->constant_state[stage][reg].gpu = FALSE;
    if (pipeline->constant_state[stage][reg].data)
    {
        memcpy(pipeline->constant_state[stage][reg].data, data, bytes);
        pipeline->constant_state[stage][reg].bytes = max(pipeline->constant_state[stage][reg].bytes, bytes);
    }
    else pipeline->constant_state[stage][reg].bytes = 0;
}

HRESULT d3d12_gl_graphics_bind_constants(struct d3d12_gl_device *device, ID3D12PipelineState *iface,
        ID3D12RootSignature *root_iface, const struct d3d12_gl_root_argument *arguments)
{
    struct gl_pipeline *pipeline = pipeline_from_iface(iface);
    struct gl_root *root = root_from_iface(root_iface);
    const struct d3d12_gl_root_argument *argument;
    const D3D12_ROOT_PARAMETER *p;
    UINT values[64], stage, reg, bytes, words, parameter;
    UINT64 id, serial;
    D3D11_BOX box = {0};
    HRESULT hr;
    if (FAILED(hr = d3d12_gl_graphics_arguments_validate(device, iface, root_iface, arguments))) return hr;
    for (stage = 0; stage < 2; ++stage)
        for (reg = 0; reg < 14; ++reg)
        {
            if (!(bytes = pipeline->cb_sizes[stage][reg])) continue;
            parameter = pipeline->cb_parameters[stage][reg];
            p = &root->desc->pParameters[parameter];
            argument = &arguments[parameter];
            if (p->ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS)
            {
                memset(values, 0, sizeof(values));
                words = min(p->Constants.Num32BitValues, bytes / 4);
                memcpy(values, argument->constants, words * 4);
                update_constants(device, pipeline, stage, reg, values, min(bytes, sizeof(values)));
            }
            else if (!argument->cbv.owner || (!argument->cbv.cpu_data && !argument->cbv.buffer))
                continue;
            else if (argument->cbv.cpu_data)
                update_constants(device, pipeline, stage, reg, argument->cbv.cpu_data, min(bytes, argument->cbv.size));
            else
            {
                bytes = min(bytes, argument->cbv.size);
                if (argument->cbv.offset > 0xffffffffu || bytes > 0xffffffffu - argument->cbv.offset) return E_INVALIDARG;
                /* The same GPU range, unwritten since it was copied, is what
                 * the native buffer holds. */
                if (pipeline->constant_state[stage][reg].gpu && pipeline->constant_state[stage][reg].bytes >= bytes
                        && pipeline->constant_state[stage][reg].gpu_offset == argument->cbv.offset
                        && d3d12_gl_buffer_reference_identity(device, &argument->cbv, &id, &serial)
                        && id == pipeline->constant_state[stage][reg].gpu_id
                        && d3d12_gl_buffer_reference_unchanged(device, &argument->cbv,
                        pipeline->constant_state[stage][reg].gpu_serial, 0, bytes,
                        &pipeline->constant_state[stage][reg].gpu_serial))
                {
                    ++d3d12_gl_perf.constant_skips;
                    continue;
                }
                box.left = argument->cbv.offset;
                box.right = box.left + bytes;
                box.bottom = box.back = 1;
                ++d3d12_gl_perf.constant_gpu_copies;
                ID3D11DeviceContext_CopySubresourceRegion(device->d3d11_context,
                        (ID3D11Resource *)pipeline->constant_buffers[stage][reg], 0, 0, 0, 0,
                        (ID3D11Resource *)argument->cbv.buffer, 0, &box);
                pipeline->constant_state[stage][reg].gpu = d3d12_gl_buffer_reference_identity(device, &argument->cbv,
                        &pipeline->constant_state[stage][reg].gpu_id, &pipeline->constant_state[stage][reg].gpu_serial);
                pipeline->constant_state[stage][reg].gpu_offset = argument->cbv.offset;
                pipeline->constant_state[stage][reg].bytes = pipeline->constant_state[stage][reg].gpu ? bytes : 0;
            }
        }
    ID3D11DeviceContext_VSSetConstantBuffers(device->d3d11_context, 0, 14, pipeline->constant_buffers[0]);
    ID3D11DeviceContext_PSSetConstantBuffers(device->d3d11_context, 0, 14, pipeline->constant_buffers[1]);
    return ID3D11Device_GetDeviceRemovedReason(device->d3d11_device);
}

HRESULT d3d12_gl_descriptor_index_evaluate(struct d3d12_gl_device *device, ID3D12PipelineState *iface,
        ID3D12RootSignature *root_iface, const struct d3d12_gl_root_argument *arguments,
        UINT slot, const UINT *flat, UINT *index)
{
    struct gl_pipeline *pipeline = pipeline_from_iface(iface);
    struct gl_root *root = root_from_iface(root_iface);
    const struct d3d12_gl_shader_binding *binding;
    const struct d3d12_gl_root_argument *argument;
    UINT parameter, offset, value;
    HRESULT hr;
    if (!index || !pipeline || !root || !arguments || pipeline->device != device || root->device != device
            || !pipeline->specialization.enabled || slot >= pipeline->specialization.binding_count
            || !roots_compatible(pipeline->root, root)) return E_INVALIDARG;
    binding = &pipeline->specialization.bindings[slot];
    if (binding->index_kind == D3D12_GL_INDEX_LITERAL) value = binding->literal;
    else if (binding->index_kind == D3D12_GL_INDEX_FLAT)
    {
        if (!flat || binding->flat_selector >= pipeline->specialization.flat_count) return E_INVALIDARG;
        value = flat[binding->flat_selector];
    }
    else if (binding->index_kind == D3D12_GL_INDEX_CBV)
    {
        if (FAILED(hr = find_descriptor_cb(root, binding, &parameter, &offset))) return hr;
        argument = &arguments[parameter];
        if (root->desc->pParameters[parameter].ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS)
        {
            if (!(argument->constants_defined & ((UINT64)1 << (offset / 4)))) return E_INVALIDARG;
            value = argument->constants[offset / 4];
        }
        else
        {
            if (!argument->cbv.owner || offset > argument->cbv.size || 4 > argument->cbv.size - offset) return E_INVALIDARG;
            if (FAILED(hr = d3d12_gl_buffer_read(device, &argument->cbv, offset, sizeof(value), &value))) return hr;
        }
    }
    else return E_NOTIMPL;
    value += (UINT)binding->addend; /* D3D integer index arithmetic wraps at 32 bits. */
    if (value >= binding->descriptor_count) return E_INVALIDARG;
    *index = value;
    return S_OK;
}

static HRESULT read_vertex_uniform_word(struct d3d12_gl_device *device, const struct gl_root *root,
        const struct d3d12_gl_shader_binding *source, const struct d3d12_gl_root_argument *arguments, UINT *value)
{
    const struct d3d12_gl_root_argument *argument;
    UINT parameter, offset;
    HRESULT hr;
    if (FAILED(hr = find_descriptor_cb_stage(root, source, 0, &parameter, &offset))) return hr;
    argument = &arguments[parameter];
    if (root->desc->pParameters[parameter].ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS)
    {
        if (!(argument->constants_defined & ((UINT64)1 << (offset / 4)))) return E_INVALIDARG;
        *value = argument->constants[offset / 4];
        return S_OK;
    }
    if (!argument->cbv.owner || offset > argument->cbv.size || 4 > argument->cbv.size - offset) return E_INVALIDARG;
    return d3d12_gl_buffer_read(device, &argument->cbv, offset, 4, value);
}

HRESULT d3d12_gl_graphics_bind_vertex_resources(struct d3d12_gl_device *device, ID3D12PipelineState *iface,
        ID3D12RootSignature *root_iface, const struct d3d12_gl_root_argument *arguments,
        ID3D12DescriptorHeap *heap, ID3D12DescriptorHeap *sampler_heap,
        const D3D12_GPU_DESCRIPTOR_HANDLE *handles, const BOOL *set, const UINT *flat)
{
    struct gl_pipeline *pipeline = pipeline_from_iface(iface);
    struct gl_root *root = root_from_iface(root_iface);
    const struct d3d12_gl_vertex_shader_binding *binding;
    struct d3d12_gl_shader_binding source;
    ID3D11ShaderResourceView *views[D3D12_GL_MAX_SHADER_BINDINGS] = {NULL};
    ID3D11SamplerState *samplers[D3D12_GL_MAX_SHADER_BINDINGS] = {NULL};
    D3D11_SHADER_RESOURCE_VIEW_DESC view_desc;
    D3D12_GPU_DESCRIPTOR_HANDLE handle;
    UINT slot, guard, value, parameter, offset;
    UINT64 delta;
    BOOL active;
    HRESULT hr = S_OK;
    if (!pipeline || !root || pipeline->device != device || root->device != device || pipeline->cs
            || !arguments || !handles || !set || !roots_compatible(pipeline->root, root)) return E_INVALIDARG;
    for (slot = 0; slot < pipeline->vertex_specialization.binding_count; ++slot)
    {
        binding = &pipeline->vertex_specialization.bindings[slot];
        active = TRUE;
        /* Necessary guards are evaluated before descriptor words. An inactive
         * morph may reuse the same CB memory for unrelated bone matrices. */
        for (guard = 0; guard < binding->guard_count; ++guard)
        {
            source = guard_source(&binding->guards[guard]);
            if (FAILED(hr = read_vertex_uniform_word(device, root, &source, arguments, &value))) goto done;
            if (!(value & binding->guards[guard].mask)) { active = FALSE; break; }
        }
        if (!active) continue;
        source = binding->resource;
        if (source.index_kind == D3D12_GL_INDEX_LITERAL) value = source.literal;
        else if (source.index_kind == D3D12_GL_INDEX_FLAT)
        {
            if (!flat || source.flat_selector >= pipeline->specialization.flat_count) { hr = E_INVALIDARG; goto done; }
            value = flat[source.flat_selector];
        }
        else if (FAILED(hr = read_vertex_uniform_word(device, root, &source, arguments, &value))) goto done;
        value += (UINT)source.addend;
        if (value >= source.descriptor_count) { hr = E_INVALIDARG; goto done; }
        if (source.zero_is_null && !value) continue;
        if (value > 0xffffffffu - source.srv_base_register) { hr = E_INVALIDARG; goto done; }
        if (FAILED(hr = find_texture_table_register_stage(root, FALSE, source.srv_register_space,
                source.srv_base_register + value, 0, &parameter, &offset))) goto done;
        if (!heap || !set[parameter]) { hr = E_INVALIDARG; goto done; }
        delta = (UINT64)offset * d3d12_gl_descriptor_size(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        if (handles[parameter].ptr > ~(UINT64)0 - delta) { hr = E_INVALIDARG; goto done; }
        handle.ptr = handles[parameter].ptr + delta;
        if (FAILED(hr = d3d12_gl_srv_acquire(device, heap, handle, &views[slot]))) goto done;
        ++d3d12_gl_perf.vertex_srv_binds;
        if (views[slot])
        {
            ID3D11ShaderResourceView_GetDesc(views[slot], &view_desc);
            if (view_desc.ViewDimension != source.srv_dimension) { hr = E_INVALIDARG; goto done; }
        }
        if (source.samplerless) continue;
        if (FAILED(hr = find_texture_table_register_stage(root, TRUE, source.sampler_register_space,
                source.sampler_base_register + value, 0, &parameter, &offset))) goto done;
        if (!sampler_heap || !set[parameter]) { hr = E_INVALIDARG; goto done; }
        delta = (UINT64)offset * d3d12_gl_descriptor_size(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
        if (handles[parameter].ptr > ~(UINT64)0 - delta) { hr = E_INVALIDARG; goto done; }
        handle.ptr = handles[parameter].ptr + delta;
        if (FAILED(hr = d3d12_gl_sampler_acquire(device, sampler_heap, handle, &samplers[slot]))) goto done;
    }
    /* With nothing to bind and nothing bound there is nothing to change. */
    if (pipeline->vertex_specialization.binding_count || device->vertex_resources_bound)
    {
        ID3D11DeviceContext_VSSetShaderResources(device->d3d11_context, 0, D3D12_GL_MAX_SHADER_BINDINGS, views);
        ID3D11DeviceContext_VSSetSamplers(device->d3d11_context, 0, D3D12_GL_MAX_SHADER_BINDINGS, samplers);
        device->vertex_resources_bound = !!pipeline->vertex_specialization.binding_count;
    }
done:
    for (slot = 0; slot < D3D12_GL_MAX_SHADER_BINDINGS; ++slot)
    {
        if (views[slot]) ID3D11ShaderResourceView_Release(views[slot]);
        if (samplers[slot]) ID3D11SamplerState_Release(samplers[slot]);
    }
    return hr;
}

static BOOL bytecode_has_root_signature(const D3D12_SHADER_BYTECODE *code)
{
    const BYTE *data = code->pShaderBytecode;
    UINT count, i, offset;

    if (!data || code->BytecodeLength < 32 || memcmp(data, "DXBC", 4)) return FALSE;
    memcpy(&count, data + 28, 4);
    for (i = 0; i < count && 32 + i * 4 + 4 <= code->BytecodeLength; ++i)
    {
        memcpy(&offset, data + 32 + i * 4, 4);
        if (offset + 4 <= code->BytecodeLength && !memcmp(data + offset, "RTS0", 4)) return TRUE;
    }
    return FALSE;
}

/* The root signature a pipeline without one takes from the first of its shaders that holds one. */
static HRESULT embedded_root_create(struct d3d12_gl_device *device, const D3D12_SHADER_BYTECODE *const *stages,
        UINT count, ID3D12RootSignature **out)
{
    UINT i;
    *out = NULL;
    for (i = 0; i < count; ++i)
    {
        if (!bytecode_has_root_signature(stages[i])) continue;
        return d3d12_gl_root_create(device, 1, stages[i]->pShaderBytecode, stages[i]->BytecodeLength,
                &IID_ID3D12RootSignature, (void **)out);
    }
    return E_INVALIDARG;
}

static BOOL blend_dual_source(D3D12_BLEND blend)
{
    return blend == D3D12_BLEND_SRC1_COLOR || blend == D3D12_BLEND_INV_SRC1_COLOR
            || blend == D3D12_BLEND_SRC1_ALPHA || blend == D3D12_BLEND_INV_SRC1_ALPHA;
}

static BOOL rt_dual_source(const D3D12_RENDER_TARGET_BLEND_DESC *rt)
{
    return rt->BlendEnable && (blend_dual_source(rt->SrcBlend) || blend_dual_source(rt->DestBlend)
            || blend_dual_source(rt->SrcBlendAlpha) || blend_dual_source(rt->DestBlendAlpha));
}

/* The checks a graphics pipeline description fails on Windows whatever the pipeline translates to. */
static HRESULT graphics_desc_validate(const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc, const struct gl_root *root)
{
    UINT i;

    if (desc->NumRenderTargets > D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT) return E_INVALIDARG;
    for (i = desc->NumRenderTargets; i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
        if (desc->RTVFormats[i] != DXGI_FORMAT_UNKNOWN) return E_INVALIDARG;
    if (desc->BlendState.IndependentBlendEnable)
    {
        for (i = 0; i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
            if (desc->BlendState.RenderTarget[i].LogicOpEnable) return E_INVALIDARG;
    }
    if (desc->StreamOutput.NumEntries && !(root->flags & D3D12_ROOT_SIGNATURE_FLAG_ALLOW_STREAM_OUTPUT))
        return E_INVALIDARG;
    /* Dual-source blending writes one render target, and no other target may blend. */
    if (rt_dual_source(&desc->BlendState.RenderTarget[0]))
    {
        if (desc->NumRenderTargets > 1) return E_INVALIDARG;
        if (desc->BlendState.IndependentBlendEnable)
        {
            for (i = 1; i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
                if (desc->BlendState.RenderTarget[i].BlendEnable) return E_INVALIDARG;
        }
    }
    return S_OK;
}

/* A pipeline gets its general form whenever vkd3d-shader can translate it, and its tailored form when the
 * tailored paths accept it; it needs at least one. */
static HRESULT pipeline_finish(struct d3d12_gl_device *device, struct gl_root *root, HRESULT tailored_hr, void *tailored,
        struct d3d12_gl_general_pipeline *general, HRESULT general_hr, REFIID iid, void **out)
{
    struct gl_pipeline *pipeline;
    HRESULT hr;

    if (SUCCEEDED(tailored_hr))
    {
        if (tailored && (pipeline = pipeline_from_iface((ID3D12PipelineState *)tailored)))
            pipeline->general = general;
        else d3d12_gl_general_pipeline_destroy(general);
        if (out) *out = tailored;
        else if (tailored)
        {
            IUnknown_Release((IUnknown *)tailored);
            tailored_hr = S_FALSE;
        }
        return tailored_hr;
    }
    if (FAILED(general_hr)) return general_hr;
    if (!(pipeline = calloc(1, sizeof(*pipeline))))
    {
        d3d12_gl_general_pipeline_destroy(general);
        return E_OUTOFMEMORY;
    }
    pipeline->ID3D12PipelineState_iface.lpVtbl = &pipeline_vtbl;
    pipeline->refcount = 1;
    pipeline->device = device;
    pipeline->root = root;
    pipeline->general = general;
    pipeline->color_count = general->rt_count;
    pipeline->topology_type = general->topology_type;
    pipeline->strip_cut = general->strip_cut;
    pipeline->dsv_format = general->dsv_format;
    ID3D12Device9_AddRef(&device->ID3D12Device_iface);
    root_internal_addref(root);
    hr = ID3D12PipelineState_QueryInterface(&pipeline->ID3D12PipelineState_iface, iid, out ? out : (void **)&tailored);
    if (SUCCEEDED(hr) && !out)
    {
        ID3D12PipelineState_Release((ID3D12PipelineState *)tailored);
        hr = S_FALSE;
    }
    ID3D12PipelineState_Release(&pipeline->ID3D12PipelineState_iface);
    return hr;
}

HRESULT d3d12_gl_pipeline_create(struct d3d12_gl_device *device, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc,
        REFIID iid, void **out)
{
    struct d3d12_gl_general_pipeline *general = NULL;
    void *tailored = NULL;
    HRESULT hr, general_hr;
    struct gl_root *root;

    if (out) *out = NULL;
    if (!desc) return E_INVALIDARG;
    if (!desc->pRootSignature)
    {
        /* A root signature embedded in one of the shaders. */
        const D3D12_SHADER_BYTECODE *stages[] = {&desc->VS, &desc->PS, &desc->DS, &desc->HS, &desc->GS};
        D3D12_GRAPHICS_PIPELINE_STATE_DESC copy = *desc;
        ID3D12RootSignature *embedded;
        if (FAILED(hr = embedded_root_create(device, stages, ARRAY_SIZE(stages), &embedded))) return hr;
        copy.pRootSignature = embedded;
        hr = d3d12_gl_pipeline_create(device, &copy, iid, out);
        ID3D12RootSignature_Release(embedded);
        return hr;
    }
    if (!(root = root_from_iface(desc->pRootSignature)) || root->device != device) return E_INVALIDARG;
    if (desc->NodeMask > 1) return E_INVALIDARG;
    if (FAILED(hr = graphics_desc_validate(desc, root))) return hr;
    general_hr = d3d12_gl_general_graphics_create(device, desc, root->general, &general);
    if (FAILED(general_hr)) WARN("No general form, hr %#lx.\n", general_hr);
    hr = tailored_graphics_create(device, desc, iid, &tailored);
    /* An invalid description fails in both forms; the general form decides. */
    if (FAILED(hr) && general_hr == E_INVALIDARG) return E_INVALIDARG;
    return pipeline_finish(device, root, hr, tailored, general, general_hr, iid, out);
}

HRESULT d3d12_gl_compute_pipeline_create(struct d3d12_gl_device *device, const D3D12_COMPUTE_PIPELINE_STATE_DESC *desc,
        REFIID iid, void **out)
{
    struct d3d12_gl_general_pipeline *general = NULL;
    void *tailored = NULL;
    HRESULT hr, general_hr;
    struct gl_root *root;

    if (out) *out = NULL;
    if (!desc) return E_INVALIDARG;
    if (!desc->pRootSignature)
    {
        const D3D12_SHADER_BYTECODE *stages[] = {&desc->CS};
        D3D12_COMPUTE_PIPELINE_STATE_DESC copy = *desc;
        ID3D12RootSignature *embedded;
        if (FAILED(hr = embedded_root_create(device, stages, ARRAY_SIZE(stages), &embedded))) return hr;
        copy.pRootSignature = embedded;
        hr = d3d12_gl_compute_pipeline_create(device, &copy, iid, out);
        ID3D12RootSignature_Release(embedded);
        return hr;
    }
    if (!(root = root_from_iface(desc->pRootSignature)) || root->device != device) return E_INVALIDARG;
    if (desc->NodeMask > 1) return E_INVALIDARG;
    general_hr = d3d12_gl_general_compute_create(device, desc, root->general, &general);
    if (FAILED(general_hr)) WARN("No general form, hr %#lx.\n", general_hr);
    hr = root->tailored && root->compute_uav ? tailored_compute_create(device, desc, iid, &tailored) : E_NOTIMPL;
    if (FAILED(hr) && general_hr == E_INVALIDARG) return E_INVALIDARG;
    return pipeline_finish(device, root, hr, tailored, general, general_hr, iid, out);
}

/* Pipeline state streams: a sequence of (type, value) subobjects, each aligned to a pointer. Subobjects
 * that are absent take the defaults of the D3D12 helper structures. */
struct pipeline_stream_desc
{
    ID3D12RootSignature *root_signature;
    D3D12_SHADER_BYTECODE vs, ps, ds, hs, gs, cs, as, ms;
    D3D12_STREAM_OUTPUT_DESC stream_output;
    D3D12_BLEND_DESC blend_state;
    UINT sample_mask;
    D3D12_RASTERIZER_DESC rasterizer_state;
    D3D12_DEPTH_STENCIL_DESC1 depth_stencil_state;
    D3D12_INPUT_LAYOUT_DESC input_layout;
    D3D12_INDEX_BUFFER_STRIP_CUT_VALUE strip_cut_value;
    D3D12_PRIMITIVE_TOPOLOGY_TYPE primitive_topology_type;
    struct D3D12_RT_FORMAT_ARRAY rtv_formats;
    DXGI_FORMAT dsv_format;
    DXGI_SAMPLE_DESC sample_desc;
    UINT node_mask;
    D3D12_CACHED_PIPELINE_STATE cached_pso;
    D3D12_PIPELINE_STATE_FLAGS flags;
    D3D12_VIEW_INSTANCING_DESC view_instancing;
};

HRESULT d3d12_gl_pipeline_stream_create(struct d3d12_gl_device *device, const D3D12_PIPELINE_STATE_STREAM_DESC *stream,
        REFIID iid, void **out)
{
#define INFO(type, field) {TYPE_ALIGNMENT(type), sizeof(type), FIELD_OFFSET(struct pipeline_stream_desc, field)}
    static const struct { SIZE_T alignment, size, offset; } info[] =
    {
        [D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE] = INFO(ID3D12RootSignature *, root_signature),
        [D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS] = INFO(D3D12_SHADER_BYTECODE, vs),
        [D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS] = INFO(D3D12_SHADER_BYTECODE, ps),
        [D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS] = INFO(D3D12_SHADER_BYTECODE, ds),
        [D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS] = INFO(D3D12_SHADER_BYTECODE, hs),
        [D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS] = INFO(D3D12_SHADER_BYTECODE, gs),
        [D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS] = INFO(D3D12_SHADER_BYTECODE, cs),
        [D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT] = INFO(D3D12_STREAM_OUTPUT_DESC, stream_output),
        [D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND] = INFO(D3D12_BLEND_DESC, blend_state),
        [D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK] = INFO(UINT, sample_mask),
        [D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER] = INFO(D3D12_RASTERIZER_DESC, rasterizer_state),
        [D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL] = INFO(D3D12_DEPTH_STENCIL_DESC, depth_stencil_state),
        [D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT] = INFO(D3D12_INPUT_LAYOUT_DESC, input_layout),
        [D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE] = INFO(D3D12_INDEX_BUFFER_STRIP_CUT_VALUE, strip_cut_value),
        [D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY] = INFO(D3D12_PRIMITIVE_TOPOLOGY_TYPE, primitive_topology_type),
        [D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS] = INFO(struct D3D12_RT_FORMAT_ARRAY, rtv_formats),
        [D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT] = INFO(DXGI_FORMAT, dsv_format),
        [D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC] = INFO(DXGI_SAMPLE_DESC, sample_desc),
        [D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK] = INFO(UINT, node_mask),
        [D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO] = INFO(D3D12_CACHED_PIPELINE_STATE, cached_pso),
        [D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS] = INFO(D3D12_PIPELINE_STATE_FLAGS, flags),
        [D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1] = INFO(D3D12_DEPTH_STENCIL_DESC1, depth_stencil_state),
        [D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING] = INFO(D3D12_VIEW_INSTANCING_DESC, view_instancing),
        [D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS] = INFO(D3D12_SHADER_BYTECODE, as),
        [D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS] = INFO(D3D12_SHADER_BYTECODE, ms),
    };
#undef INFO
    struct pipeline_stream_desc desc = {0};
    const BYTE *bytes;
    UINT64 defined = 0;
    SIZE_T i, start;
    UINT type;

    if (out) *out = NULL;
    if (!stream || !stream->SizeInBytes || !stream->pPipelineStateSubobjectStream) return E_INVALIDARG;
    desc.depth_stencil_state.DepthEnable = TRUE;
    desc.depth_stencil_state.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    desc.depth_stencil_state.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
    desc.depth_stencil_state.StencilReadMask = D3D12_DEFAULT_STENCIL_READ_MASK;
    desc.depth_stencil_state.StencilWriteMask = D3D12_DEFAULT_STENCIL_WRITE_MASK;
    desc.depth_stencil_state.FrontFace.StencilFunc = desc.depth_stencil_state.BackFace.StencilFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    desc.depth_stencil_state.FrontFace.StencilFailOp = desc.depth_stencil_state.BackFace.StencilFailOp = D3D12_STENCIL_OP_KEEP;
    desc.depth_stencil_state.FrontFace.StencilDepthFailOp = desc.depth_stencil_state.BackFace.StencilDepthFailOp = D3D12_STENCIL_OP_KEEP;
    desc.depth_stencil_state.FrontFace.StencilPassOp = desc.depth_stencil_state.BackFace.StencilPassOp = D3D12_STENCIL_OP_KEEP;
    desc.rasterizer_state.FillMode = D3D12_FILL_MODE_SOLID;
    desc.rasterizer_state.CullMode = D3D12_CULL_MODE_BACK;
    desc.rasterizer_state.DepthClipEnable = TRUE;
    desc.blend_state.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    desc.sample_desc.Count = 1;
    desc.sample_mask = D3D12_DEFAULT_SAMPLE_MASK;

    bytes = stream->pPipelineStateSubobjectStream;
    for (i = 0; i < stream->SizeInBytes; )
    {
        if (stream->SizeInBytes - i < sizeof(type)) return E_INVALIDARG;
        memcpy(&type, bytes + i, sizeof(type));
        if (type >= ARRAY_SIZE(info) || !info[type].size || (defined & (1ull << type))) return E_INVALIDARG;
        defined |= 1ull << type;
        start = (sizeof(type) + info[type].alignment - 1) & ~(info[type].alignment - 1);
        if (start > stream->SizeInBytes - i || info[type].size > stream->SizeInBytes - i - start) return E_INVALIDARG;
        memcpy((BYTE *)&desc + info[type].offset, bytes + i + start, info[type].size);
        i += (start + info[type].size + sizeof(void *) - 1) & ~(sizeof(void *) - 1);
    }
    if (desc.as.BytecodeLength || desc.ms.BytecodeLength) return E_INVALIDARG;
    if (desc.vs.BytecodeLength && desc.cs.BytecodeLength) return E_INVALIDARG;
    if (desc.cs.BytecodeLength)
    {
        D3D12_COMPUTE_PIPELINE_STATE_DESC compute = {desc.root_signature, desc.cs, desc.node_mask, desc.cached_pso, desc.flags};
        return d3d12_gl_compute_pipeline_create(device, &compute, iid, out);
    }
    if (desc.vs.BytecodeLength)
    {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC graphics = {0};
        struct gl_pipeline *pipeline;
        HRESULT hr;
        graphics.pRootSignature = desc.root_signature;
        graphics.VS = desc.vs;
        graphics.PS = desc.ps;
        graphics.DS = desc.ds;
        graphics.HS = desc.hs;
        graphics.GS = desc.gs;
        graphics.StreamOutput = desc.stream_output;
        graphics.BlendState = desc.blend_state;
        graphics.SampleMask = desc.sample_mask;
        graphics.RasterizerState = desc.rasterizer_state;
        memcpy(&graphics.DepthStencilState, &desc.depth_stencil_state, sizeof(graphics.DepthStencilState));
        graphics.InputLayout = desc.input_layout;
        graphics.IBStripCutValue = desc.strip_cut_value;
        graphics.PrimitiveTopologyType = desc.primitive_topology_type;
        graphics.NumRenderTargets = desc.rtv_formats.NumRenderTargets;
        memcpy(graphics.RTVFormats, desc.rtv_formats.RTFormats, sizeof(graphics.RTVFormats));
        graphics.DSVFormat = desc.dsv_format;
        graphics.SampleDesc = desc.sample_desc;
        graphics.NodeMask = desc.node_mask;
        graphics.CachedPSO = desc.cached_pso;
        graphics.Flags = desc.flags;
        hr = d3d12_gl_pipeline_create(device, &graphics, iid, out);
        if (SUCCEEDED(hr) && out && *out
                && (pipeline = pipeline_from_iface((ID3D12PipelineState *)*out)))
            pipeline->depth_bounds = desc.depth_stencil_state.DepthBoundsTestEnable;
        return hr;
    }
    return E_INVALIDARG;
}
