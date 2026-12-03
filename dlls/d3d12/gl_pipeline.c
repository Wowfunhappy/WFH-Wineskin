/* Experimental D3D12 root signature, graphics and compute pipeline objects.
 * Licensed under the GNU LGPL version 2.1 or (at your option) any later version.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "gl_private.h"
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
    struct d3d12_gl_general_root *general;
};
struct gl_pipeline
{
    ID3D12PipelineState ID3D12PipelineState_iface;
    LONG refcount;
    struct d3d12_gl_device *device;
    struct gl_root *root;
    struct d3d12_gl_general_pipeline *general;
    BOOL depth_bounds;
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
BOOL d3d12_gl_pipeline_depth_bounds_enabled(ID3D12PipelineState *iface)
{
    struct gl_pipeline *pipeline = pipeline_from_iface(iface);
    return pipeline && pipeline->depth_bounds;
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
    ID3D12RootSignatureDeserializer *deserializer;
    struct d3d12_gl_general_root *general;
    const D3D12_ROOT_SIGNATURE_DESC *desc;
    struct gl_root *root;
    HRESULT hr;
    void *object;
    TRACE("device %p, node %u, bytecode %p, size %Iu.\n", device, node, bytecode, size);
    if (out) *out = NULL;
    if (!bytecode || !size) return E_INVALIDARG;
    if (node > 1) return E_NOTIMPL;
    if (FAILED(hr = D3D12CreateRootSignatureDeserializer(bytecode, size,
            &IID_ID3D12RootSignatureDeserializer, (void **)&deserializer))) return hr;
    desc = ID3D12RootSignatureDeserializer_GetRootSignatureDesc(deserializer);
    trace_root_signature(desc);
    if (FAILED(hr = d3d12_gl_general_root_create(device, desc, &general))) ;
    else if (!(root = calloc(1, sizeof(*root)))) { d3d12_gl_general_root_destroy(general); hr = E_OUTOFMEMORY; }
    else
    {
        root->general = general;
        root->ID3D12RootSignature_iface.lpVtbl = &root_vtbl;
        root->refcount = 1;
        root->device = device;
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
    if (!ref)
    {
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
            desc->pRootSignature, !!root, root ? root->general->flags : 0, root ? root->general->parameter_count : 0,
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

BOOL d3d12_gl_vertex_format_size(DXGI_FORMAT format, UINT *size, UINT *alignment)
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
    return d3d12_gl_vertex_format_size(format, &size, &alignment);
}

HRESULT d3d12_gl_pipeline_validate(struct d3d12_gl_device *device, ID3D12PipelineState *iface)
{
    struct gl_pipeline *pipeline = pipeline_from_iface(iface);
    return pipeline && pipeline->device == device ? S_OK : E_INVALIDARG;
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
    if (desc->StreamOutput.NumEntries && !(root->general->flags & D3D12_ROOT_SIGNATURE_FLAG_ALLOW_STREAM_OUTPUT))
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

/* The object of a pipeline made since "start" with the result "hr". */
static HRESULT pipeline_finish(struct d3d12_gl_device *device, struct gl_root *root,
        struct d3d12_gl_general_pipeline *general, HRESULT hr, LONGLONG start, REFIID iid, void **out)
{
    struct gl_pipeline *pipeline;
    void *object;

    start = d3d12_gl_perf_ticks() - start;
    d3d12_gl_perf.pipeline_create_ticks += start;
    d3d12_gl_perf.pipeline_create_max = max(d3d12_gl_perf.pipeline_create_max, start);
    if (FAILED(hr))
    {
        ++d3d12_gl_perf.pipelines_rejected;
        return hr;
    }
    ++d3d12_gl_perf.pipelines_created;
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
    ID3D12Device9_AddRef(&device->ID3D12Device_iface);
    root_internal_addref(root);
    hr = ID3D12PipelineState_QueryInterface(&pipeline->ID3D12PipelineState_iface, iid, &object);
    if (SUCCEEDED(hr))
    {
        if (out) *out = object;
        else { IUnknown_Release((IUnknown *)object); hr = S_FALSE; }
    }
    ID3D12PipelineState_Release(&pipeline->ID3D12PipelineState_iface);
    return hr;
}

/* Names the shaders of a pipeline by the fingerprints dump_shader() uses. */
static void trace_graphics_result(const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc, HRESULT hr, const void *pipeline)
{
    const D3D12_RENDER_TARGET_BLEND_DESC *rt = &desc->BlendState.RenderTarget[0];
    UINT i;

    if (SUCCEEDED(hr))
    {
        TRACE_(d3d12_cmd)("pipeline %p: VS %s PS %s, blend %u (%u,%u,%u / %u,%u,%u) mask %#x, depth %u write %u func %u stencil %u, "
                "cull %u.\n", pipeline, wine_dbgstr_longlong(shader_hash(&desc->VS)), wine_dbgstr_longlong(shader_hash(&desc->PS)),
                rt->BlendEnable, rt->SrcBlend, rt->DestBlend, rt->BlendOp, rt->SrcBlendAlpha, rt->DestBlendAlpha,
                rt->BlendOpAlpha, rt->RenderTargetWriteMask, desc->DepthStencilState.DepthEnable,
                desc->DepthStencilState.DepthWriteMask, desc->DepthStencilState.DepthFunc,
                desc->DepthStencilState.StencilEnable, desc->RasterizerState.CullMode);
        return;
    }
    WARN("Graphics pipeline rejected, hr %#lx: VS %s, PS %s.\n", hr, wine_dbgstr_longlong(shader_hash(&desc->VS)),
            wine_dbgstr_longlong(shader_hash(&desc->PS)));
    for (i = 0; desc->InputLayout.pInputElementDescs && i < desc->InputLayout.NumElements && i < 32; ++i)
    {
        const D3D12_INPUT_ELEMENT_DESC *e = &desc->InputLayout.pInputElementDescs[i];
        WARN("Rejected pipeline's input %u: %s:%u format %u slot %u offset %#x class %u step %u.\n", i,
                debugstr_a(e->SemanticName), e->SemanticIndex, e->Format, e->InputSlot,
                e->AlignedByteOffset, e->InputSlotClass, e->InstanceDataStepRate);
    }
}

HRESULT d3d12_gl_pipeline_create(struct d3d12_gl_device *device, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc,
        REFIID iid, void **out)
{
    struct d3d12_gl_general_pipeline *general = NULL;
    struct gl_root *root;
    LONGLONG start;
    HRESULT hr;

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
    start = d3d12_gl_perf_ticks();
    trace_graphics_pipeline(desc);
    dump_shader("vs", &desc->VS); dump_shader("ps", &desc->PS);
    dump_shader("gs", &desc->GS); dump_shader("hs", &desc->HS); dump_shader("ds", &desc->DS);
    hr = d3d12_gl_general_graphics_create(device, desc, root->general, &general);
    hr = pipeline_finish(device, root, general, hr, start, iid, out);
    trace_graphics_result(desc, hr, out ? *out : NULL);
    return hr;
}

HRESULT d3d12_gl_compute_pipeline_create(struct d3d12_gl_device *device, const D3D12_COMPUTE_PIPELINE_STATE_DESC *desc,
        REFIID iid, void **out)
{
    struct d3d12_gl_general_pipeline *general = NULL;
    struct gl_root *root;
    LONGLONG start;
    HRESULT hr;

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
    start = d3d12_gl_perf_ticks();
    if (FAILED(hr = d3d12_gl_general_compute_create(device, desc, root->general, &general)))
        WARN("Compute pipeline rejected, hr %#lx.\n", hr);
    return pipeline_finish(device, root, general, hr, start, iid, out);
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
