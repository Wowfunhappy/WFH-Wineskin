/*
 * Experimental Direct3D 12 frontend over WineD3D's Direct3D 11 interface.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 */

#include <stdlib.h>
#include <string.h>
#include "gl_private.h"
#include "wine/wined3d.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(d3d12);

static HRESULT log_creation_result(const char *name, HRESULT hr)
{
    if (FAILED(hr)) WARN("%s returned %#lx.\n", name, hr);
    else TRACE("%s returned %#lx.\n", name, hr);
    return hr;
}

static struct d3d12_gl_device *impl_from_ID3D12Device(ID3D12Device9 *iface)
{
    return CONTAINING_RECORD(iface, struct d3d12_gl_device, ID3D12Device_iface);
}

static HRESULT STDMETHODCALLTYPE gl_device_QueryInterface(ID3D12Device9 *iface,
        REFIID riid, void **object)
{
    if (!object) return E_POINTER;
    *object = NULL;
    if (IsEqualGUID(riid, &IID_IWineD3D12GLOn12))
    {
        *object = &impl_from_ID3D12Device(iface)->IWineD3D12GLOn12_iface;
        ID3D12Device9_AddRef(iface);
        return S_OK;
    }
    if (IsEqualGUID(riid, &IID_IUnknown) || IsEqualGUID(riid, &IID_ID3D12Object)
            || IsEqualGUID(riid, &IID_ID3D12Device) || IsEqualGUID(riid, &IID_ID3D12Device1)
            || IsEqualGUID(riid, &IID_ID3D12Device2) || IsEqualGUID(riid, &IID_ID3D12Device3)
            || IsEqualGUID(riid, &IID_ID3D12Device4) || IsEqualGUID(riid, &IID_ID3D12Device5)
            || IsEqualGUID(riid, &IID_ID3D12Device6) || IsEqualGUID(riid, &IID_ID3D12Device7)
            || IsEqualGUID(riid, &IID_ID3D12Device8) || IsEqualGUID(riid, &IID_ID3D12Device9))
    {
        *object = iface;
        ID3D12Device9_AddRef(iface);
        return S_OK;
    }
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE gl_device_AddRef(ID3D12Device9 *iface)
{
    return InterlockedIncrement(&impl_from_ID3D12Device(iface)->refcount);
}

/* With D3D11On12, Direct3D 11 refers to the device without a reference (GetD3D12Device()): the last
 * reference goes, and Direct3D 11 forgets the device, under the wined3d lock that Direct3D 11 takes its
 * references under. */
static ULONG STDMETHODCALLTYPE gl_device_Release(ID3D12Device9 *iface)
{
    struct d3d12_gl_device *device = impl_from_ID3D12Device(iface);
    ULONG refcount;

    /* A pending queue signal owns a fence. If that fence is the device's only other reference, let the
     * signal worker release it before the application's final device reference is counted down. */
    if (InterlockedCompareExchange(&device->refcount, 0, 0) == 2)
        d3d12_gl_signal_worker_drain(device);
    if (device->on12)
    {
        wined3d_mutex_lock();
        if (!(refcount = InterlockedDecrement(&device->refcount)))
            device->d3d11_frontend->lpVtbl->SetOn12Device(device->d3d11_frontend, NULL);
        wined3d_mutex_unlock();
    }
    else refcount = InterlockedDecrement(&device->refcount);
    if (!refcount)
    {
        d3d12_gl_signal_worker_stop(device);
        if (device->new_query) wined3d_query_decref(device->new_query);
        d3d12_gl_run_cache_destroy(device);
        d3d12_gl_index_cache_destroy(device);
        d3d12_gl_view_cache_destroy(device);
        d3d12_gl_upload_mirrors_destroy(device);
        d3d12_gl_resolve_destroy(device);
        d3d12_gl_wrapped_destroy(device);
        if (device->on12_state) ID3DDeviceContextState_Release(device->on12_state);
        if (device->d3d11_frontend) device->d3d11_frontend->lpVtbl->Release(device->d3d11_frontend);
        ID3D11DeviceContext_Release(device->d3d11_context);
        ID3D11Device_Release(device->d3d11_device);
        DeleteCriticalSection(&device->mutex);
        free(device);
    }
    return refcount;
}

void d3d12_gl_device_lock_on12(struct d3d12_gl_device *device)
{
    wined3d_mutex_lock();
    EnterCriticalSection(&device->mutex);
}

void d3d12_gl_device_unlock_on12(struct d3d12_gl_device *device)
{
    LeaveCriticalSection(&device->mutex);
    wined3d_mutex_unlock();
}

/* Replay of queue work with D3D11On12: the frontend's Direct3D 11 context state replaces the application's,
 * which comes back after it. Caller holds the device lock. */
ID3DDeviceContextState *d3d12_gl_on12_enter(struct d3d12_gl_device *device)
{
    ID3DDeviceContextState *application_state = NULL;
    ID3D11DeviceContext1 *context1;

    if (!device->on12_state) return NULL;
    if (FAILED(ID3D11DeviceContext_QueryInterface(device->d3d11_context, &IID_ID3D11DeviceContext1,
            (void **)&context1))) return NULL;
    ID3D11DeviceContext1_SwapDeviceContextState(context1, device->on12_state, &application_state);
    ID3D11DeviceContext1_Release(context1);
    return application_state;
}

/* Primitive restart and depth bounds belong to no context state: they go back to what Direct3D 11 has
 * before the application's state comes back. */
void d3d12_gl_on12_leave(struct d3d12_gl_device *device, ID3DDeviceContextState *application_state)
{
    ID3D11DeviceContext1 *context1;

    if (!application_state) return;
    d3d12_gl_reset_hidden_state(device);
    if (SUCCEEDED(ID3D11DeviceContext_QueryInterface(device->d3d11_context, &IID_ID3D11DeviceContext1,
            (void **)&context1)))
    {
        ID3D11DeviceContext1_SwapDeviceContextState(context1, application_state, NULL);
        ID3D11DeviceContext1_Release(context1);
    }
    ID3DDeviceContextState_Release(application_state);
}

/* IWineD3D12GLOn12: D3D11On12 over the frontend. */

static struct d3d12_gl_device *impl_from_IWineD3D12GLOn12(IWineD3D12GLOn12 *iface)
{
    return CONTAINING_RECORD(iface, struct d3d12_gl_device, IWineD3D12GLOn12_iface);
}

static HRESULT STDMETHODCALLTYPE on12_QueryInterface(IWineD3D12GLOn12 *iface, REFIID iid, void **out)
{
    return ID3D12Device9_QueryInterface(&impl_from_IWineD3D12GLOn12(iface)->ID3D12Device_iface, iid, out);
}

static ULONG STDMETHODCALLTYPE on12_AddRef(IWineD3D12GLOn12 *iface)
{
    return ID3D12Device9_AddRef(&impl_from_IWineD3D12GLOn12(iface)->ID3D12Device_iface);
}

static ULONG STDMETHODCALLTYPE on12_Release(IWineD3D12GLOn12 *iface)
{
    return ID3D12Device9_Release(&impl_from_IWineD3D12GLOn12(iface)->ID3D12Device_iface);
}

/* The first D3D11On12 device turns on the wined3d lock under the device lock and gives the application a
 * Direct3D 11 context state of its own; the state the frontend used becomes the one it replays in. The
 * device lock is taken in the order it had, then the wined3d lock: no thread holds the device lock with
 * "on12" set before it is set here. */
static HRESULT STDMETHODCALLTYPE on12_Attach(IWineD3D12GLOn12 *iface, IUnknown *const *queues, UINT queue_count,
        ID3D11Device **out)
{
    struct d3d12_gl_device *device = impl_from_IWineD3D12GLOn12(iface);
    ID3DDeviceContextState *application_state = NULL, *frontend_state = NULL;
    D3D_FEATURE_LEVEL level = ID3D11Device_GetFeatureLevel(device->d3d11_device);
    ID3D11DeviceContext1 *context1 = NULL;
    ID3D11Device1 *device1 = NULL;
    HRESULT hr = S_OK;
    UINT i;

    *out = NULL;
    if (!device->d3d11_frontend) return E_NOTIMPL;
    for (;;)
    {
        if (device->on12)
        {
            d3d12_gl_device_lock(device);
            break;
        }
        EnterCriticalSection(&device->mutex);
        if (!device->on12)
        {
            wined3d_mutex_lock();
            break;
        }
        LeaveCriticalSection(&device->mutex);
    }
    for (i = 0; i < queue_count && SUCCEEDED(hr); ++i)
        hr = d3d12_gl_queue_attach_on12(device, queues[i]);
    if (SUCCEEDED(hr) && !device->on12_state)
    {
        if (SUCCEEDED(hr = ID3D11Device_QueryInterface(device->d3d11_device, &IID_ID3D11Device1, (void **)&device1))
                && SUCCEEDED(hr = ID3D11DeviceContext_QueryInterface(device->d3d11_context,
                &IID_ID3D11DeviceContext1, (void **)&context1))
                && SUCCEEDED(hr = ID3D11Device1_CreateDeviceContextState(device1, 0, &level, 1, D3D11_SDK_VERSION,
                &IID_ID3D11Device, NULL, &application_state)))
        {
            d3d12_gl_reset_hidden_state(device);
            ID3D11DeviceContext1_SwapDeviceContextState(context1, application_state, &frontend_state);
            device->on12_state = frontend_state;
            ID3DDeviceContextState_Release(application_state);
        }
        if (context1) ID3D11DeviceContext1_Release(context1);
        if (device1) ID3D11Device1_Release(device1);
    }
    if (SUCCEEDED(hr))
    {
        device->d3d11_frontend->lpVtbl->SetOn12Device(device->d3d11_frontend, (IUnknown *)&device->ID3D12Device_iface);
        ID3D11Device_AddRef(*out = device->d3d11_device);
        InterlockedExchange(&device->on12, TRUE);
    }
    if (device->on12) d3d12_gl_device_unlock(device);
    else
    {
        wined3d_mutex_unlock();
        LeaveCriticalSection(&device->mutex);
    }
    return hr;
}

static HRESULT STDMETHODCALLTYPE on12_WrapResource(IWineD3D12GLOn12 *iface, IUnknown *resource,
        const D3D11_RESOURCE_FLAGS *flags, REFIID iid, void **out)
{
    return d3d12_gl_resource_wrap(impl_from_IWineD3D12GLOn12(iface), resource, flags, iid, out);
}

/* Direct3D 11 work runs at once on the context the queues replay on, so it follows the work they replayed.
 * Work they hold back behind a Wait waits for a fence the CPU signals: it is waited for, for a while. */
static void STDMETHODCALLTYPE on12_AcquireResources(IWineD3D12GLOn12 *iface, ID3D11Resource *const *resources,
        UINT count)
{
    struct d3d12_gl_device *device = impl_from_IWineD3D12GLOn12(iface);
    DWORD start = GetTickCount();
    BOOL held;

    for (;;)
    {
        d3d12_gl_device_lock(device);
        held = d3d12_gl_queues_resume_on12(device);
        d3d12_gl_device_unlock(device);
        if (!held) return;
        if (GetTickCount() - start > 5000)
        {
            FIXME("Direct3D 11 work runs before Direct3D 12 work held behind a Wait.\n");
            return;
        }
        Sleep(1);
    }
}

static void STDMETHODCALLTYPE on12_ReleaseResources(IWineD3D12GLOn12 *iface, ID3D11Resource *const *resources,
        UINT count)
{
    d3d12_gl_wrapped_written(impl_from_IWineD3D12GLOn12(iface), resources, count);
}

static const IWineD3D12GLOn12Vtbl on12_vtbl =
{
    on12_QueryInterface,
    on12_AddRef,
    on12_Release,
    on12_Attach,
    on12_WrapResource,
    on12_AcquireResources,
    on12_ReleaseResources,
};

static HRESULT STDMETHODCALLTYPE gl_device_GetPrivateData(ID3D12Device9 *iface,
        REFGUID guid, UINT *data_size, void *data)
{
    return ID3D11Device_GetPrivateData(impl_from_ID3D12Device(iface)->d3d11_device, guid, data_size, data);
}

static HRESULT STDMETHODCALLTYPE gl_device_SetPrivateData(ID3D12Device9 *iface,
        REFGUID guid, UINT data_size, const void *data)
{
    return ID3D11Device_SetPrivateData(impl_from_ID3D12Device(iface)->d3d11_device, guid, data_size, data);
}

static HRESULT STDMETHODCALLTYPE gl_device_SetPrivateDataInterface(ID3D12Device9 *iface,
        REFGUID guid, const IUnknown *data)
{
    return ID3D11Device_SetPrivateDataInterface(impl_from_ID3D12Device(iface)->d3d11_device, guid, data);
}

static HRESULT STDMETHODCALLTYPE gl_device_SetName(ID3D12Device9 *iface, const WCHAR *name)
{
    char *utf8;
    int length;
    HRESULT hr;

    if (!name) return E_INVALIDARG;
    if (!(length = WideCharToMultiByte(CP_UTF8, 0, name, -1, NULL, 0, NULL, NULL)))
        return E_INVALIDARG;
    if (!(utf8 = malloc(length))) return E_OUTOFMEMORY;
    WideCharToMultiByte(CP_UTF8, 0, name, -1, utf8, length, NULL, NULL);
    hr = ID3D11Device_SetPrivateData(impl_from_ID3D12Device(iface)->d3d11_device,
            &WKPDID_D3DDebugObjectName, length - 1, utf8);
    free(utf8);
    return hr;
}

static UINT STDMETHODCALLTYPE gl_device_GetNodeCount(ID3D12Device9 *iface)
{
    return 1;
}

static HRESULT STDMETHODCALLTYPE gl_device_CreateCommandQueue(ID3D12Device9 *iface,
        const D3D12_COMMAND_QUEUE_DESC *desc, REFIID riid, void **command_queue)
{
    if (desc) TRACE("type %u, priority %d, flags %#x, node mask %#x.\n",
            desc->Type, desc->Priority, desc->Flags, desc->NodeMask);
    return log_creation_result(__func__, d3d12_gl_queue_create(impl_from_ID3D12Device(iface), desc, riid, command_queue));
}

static HRESULT STDMETHODCALLTYPE gl_device_CreateCommandAllocator(ID3D12Device9 *iface,
        D3D12_COMMAND_LIST_TYPE type, REFIID riid, void **command_allocator)
{
    return log_creation_result(__func__, d3d12_gl_allocator_create(impl_from_ID3D12Device(iface), type, riid, command_allocator));
}

static HRESULT STDMETHODCALLTYPE gl_device_CreateGraphicsPipelineState(ID3D12Device9 *iface,
        const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc, REFIID riid, void **pipeline_state)
{
    return log_creation_result(__func__, d3d12_gl_pipeline_create(impl_from_ID3D12Device(iface), desc, riid, pipeline_state));
}

static HRESULT STDMETHODCALLTYPE gl_device_CreateComputePipelineState(ID3D12Device9 *iface,
        const D3D12_COMPUTE_PIPELINE_STATE_DESC *desc, REFIID riid, void **pipeline_state)
{
    return log_creation_result(__func__, d3d12_gl_compute_pipeline_create(impl_from_ID3D12Device(iface), desc, riid, pipeline_state));
}

static HRESULT STDMETHODCALLTYPE gl_device_CreateCommandList(ID3D12Device9 *iface,
        UINT node_mask, D3D12_COMMAND_LIST_TYPE type, ID3D12CommandAllocator *command_allocator,
        ID3D12PipelineState *initial_pipeline_state, REFIID riid, void **command_list)
{
    return log_creation_result(__func__, d3d12_gl_list_create(impl_from_ID3D12Device(iface), node_mask, type,
            command_allocator, initial_pipeline_state, riid, command_list));
}

/* The formats every feature level 11_0 device stores to through typed UAVs. */
static BOOL typed_uav_store_format(DXGI_FORMAT format)
{
    switch (format)
    {
        case DXGI_FORMAT_R32G32B32A32_FLOAT: case DXGI_FORMAT_R32G32B32A32_UINT: case DXGI_FORMAT_R32G32B32A32_SINT:
        case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM: case DXGI_FORMAT_R16G16B16A16_UINT:
        case DXGI_FORMAT_R16G16B16A16_SNORM: case DXGI_FORMAT_R16G16B16A16_SINT:
        case DXGI_FORMAT_R32G32_FLOAT: case DXGI_FORMAT_R32G32_UINT: case DXGI_FORMAT_R32G32_SINT:
        case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R10G10B10A2_UINT: case DXGI_FORMAT_R11G11B10_FLOAT:
        case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UINT: case DXGI_FORMAT_R8G8B8A8_SNORM:
        case DXGI_FORMAT_R8G8B8A8_SINT:
        case DXGI_FORMAT_R16G16_FLOAT: case DXGI_FORMAT_R16G16_UNORM: case DXGI_FORMAT_R16G16_UINT:
        case DXGI_FORMAT_R16G16_SNORM: case DXGI_FORMAT_R16G16_SINT:
        case DXGI_FORMAT_R32_FLOAT: case DXGI_FORMAT_R32_UINT: case DXGI_FORMAT_R32_SINT:
        case DXGI_FORMAT_R8G8_UNORM: case DXGI_FORMAT_R8G8_UINT: case DXGI_FORMAT_R8G8_SNORM: case DXGI_FORMAT_R8G8_SINT:
        case DXGI_FORMAT_R16_FLOAT: case DXGI_FORMAT_R16_UNORM: case DXGI_FORMAT_R16_UINT: case DXGI_FORMAT_R16_SNORM:
        case DXGI_FORMAT_R16_SINT:
        case DXGI_FORMAT_R8_UNORM: case DXGI_FORMAT_R8_UINT: case DXGI_FORMAT_R8_SNORM: case DXGI_FORMAT_R8_SINT:
            return TRUE;
        default:
            return FALSE;
    }
}

/* Reports what this frontend does, whatever the Direct3D 11 device under it
 * could do: the feature level of the Direct3D 11 device (11_0 or 11_1), shader
 * models up to 6.5, resource binding tier
 * 1 and heap tier 2, the sample counts of the Direct3D 11 device, and the
 * formats its resource and input-layout code accepts. A capability structure
 * it has nothing for is all zeroes, which in each of them means "not
 * supported". */
static HRESULT STDMETHODCALLTYPE gl_device_CheckFeatureSupport(ID3D12Device9 *iface,
        D3D12_FEATURE feature, void *feature_data, UINT feature_data_size)
{
    struct d3d12_gl_device *device = impl_from_ID3D12Device(iface);
    BOOL depth, compressed, integer;
    UINT zeroed_size = 0, i;

    TRACE("feature %u, data %p, size %u.\n", feature, feature_data, feature_data_size);
    if (!feature_data) return E_INVALIDARG;
    switch (feature)
    {
        case D3D12_FEATURE_D3D12_OPTIONS:
        {
            D3D12_FEATURE_DATA_D3D12_OPTIONS *data = feature_data;
            if (feature_data_size != sizeof(*data)) return E_INVALIDARG;
            memset(data, 0, sizeof(*data));
            data->ResourceBindingTier = D3D12_RESOURCE_BINDING_TIER_1;
            data->ResourceHeapTier = D3D12_RESOURCE_HEAP_TIER_2;
            {
                D3D11_FEATURE_DATA_D3D11_OPTIONS d3d11_options = {0};
                if (SUCCEEDED(ID3D11Device_CheckFeatureSupport(device->d3d11_device, D3D11_FEATURE_D3D11_OPTIONS,
                        &d3d11_options, sizeof(d3d11_options))))
                    data->OutputMergerLogicOp = d3d11_options.OutputMergerLogicOp;
            }
            data->MaxGPUVirtualAddressBitsPerResource = 40;
            /* Typed UAV loads of every format of the additional set return correct values for buffer, 2D,
             * 2D array and 3D views (OpenCL compute). */
            data->TypedUAVLoadAdditionalFormats = TRUE;
            return S_OK;
        }
        case D3D12_FEATURE_ARCHITECTURE:
        case D3D12_FEATURE_ARCHITECTURE1:
        {
            /* Both structures start with the node index and the same three answers. */
            D3D12_FEATURE_DATA_ARCHITECTURE *data = feature_data;
            DXGI_ADAPTER_DESC adapter_desc = {{0}};
            IDXGIAdapter *adapter;
            IDXGIDevice *dxgi_device;
            if (feature_data_size != (feature == D3D12_FEATURE_ARCHITECTURE ? sizeof(D3D12_FEATURE_DATA_ARCHITECTURE)
                    : sizeof(D3D12_FEATURE_DATA_ARCHITECTURE1)) || data->NodeIndex) return E_INVALIDARG;
            memset(data, 0, feature_data_size);
            if (SUCCEEDED(ID3D11Device_QueryInterface(device->d3d11_device, &IID_IDXGIDevice, (void **)&dxgi_device)))
            {
                if (SUCCEEDED(IDXGIDevice_GetAdapter(dxgi_device, &adapter)))
                {
                    IDXGIAdapter_GetDesc(adapter, &adapter_desc);
                    IDXGIAdapter_Release(adapter);
                    /* A graphics card without memory of its own shares the system's. */
                    data->UMA = !adapter_desc.DedicatedVideoMemory;
                }
                IDXGIDevice_Release(dxgi_device);
            }
            return S_OK;
        }
        case D3D12_FEATURE_FEATURE_LEVELS:
        {
            D3D12_FEATURE_DATA_FEATURE_LEVELS *data = feature_data;
            if (feature_data_size != sizeof(*data) || !data->NumFeatureLevels || !data->pFeatureLevelsRequested)
                return E_INVALIDARG;
            data->MaxSupportedFeatureLevel = 0;
            for (i = 0; i < data->NumFeatureLevels; ++i)
                if (data->pFeatureLevelsRequested[i] <= ID3D11Device_GetFeatureLevel(device->d3d11_device)
                        && data->pFeatureLevelsRequested[i] > data->MaxSupportedFeatureLevel)
                    data->MaxSupportedFeatureLevel = data->pFeatureLevelsRequested[i];
            return S_OK;
        }
        case D3D12_FEATURE_FORMAT_SUPPORT:
        {
            D3D12_FEATURE_DATA_FORMAT_SUPPORT *data = feature_data;
            if (feature_data_size != sizeof(*data)) return E_INVALIDARG;
            data->Support1 = D3D12_FORMAT_SUPPORT1_NONE;
            data->Support2 = D3D12_FORMAT_SUPPORT2_NONE;
            if (data->Format == DXGI_FORMAT_UNKNOWN) data->Support1 |= D3D12_FORMAT_SUPPORT1_BUFFER;
            if (d3d12_gl_vertex_format_supported(data->Format)) data->Support1 |= D3D12_FORMAT_SUPPORT1_IA_VERTEX_BUFFER;
            if (data->Format == DXGI_FORMAT_R16_UINT || data->Format == DXGI_FORMAT_R32_UINT)
                data->Support1 |= D3D12_FORMAT_SUPPORT1_IA_INDEX_BUFFER;
            switch (data->Format)
            {
                /* The formats typed UAV loads read: R32 always, the rest with TypedUAVLoadAdditionalFormats. */
                case DXGI_FORMAT_R32_FLOAT: case DXGI_FORMAT_R32_UINT: case DXGI_FORMAT_R32_SINT:
                case DXGI_FORMAT_R32G32B32A32_FLOAT: case DXGI_FORMAT_R32G32B32A32_UINT:
                case DXGI_FORMAT_R32G32B32A32_SINT: case DXGI_FORMAT_R16G16B16A16_FLOAT:
                case DXGI_FORMAT_R16G16B16A16_UINT: case DXGI_FORMAT_R16G16B16A16_SINT:
                case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UINT: case DXGI_FORMAT_R8G8B8A8_SINT:
                case DXGI_FORMAT_R16_FLOAT: case DXGI_FORMAT_R16_UINT: case DXGI_FORMAT_R16_SINT:
                case DXGI_FORMAT_R8_UNORM: case DXGI_FORMAT_R8_UINT: case DXGI_FORMAT_R8_SINT:
                    data->Support2 |= D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD;
                    break;
                default:
                    break;
            }
            if (d3d12_gl_texture_format_info(data->Format, &depth, &compressed, &integer))
            {
                /* A use is reported when this frontend handles it and the
                 * native device does it for the format. Typeless depth storage
                 * is asked about as the depth format it is created for. */
                UINT native = 0;
                DXGI_FORMAT native_format = data->Format;
                if (native_format == DXGI_FORMAT_R32G8X24_TYPELESS) native_format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
                else if (native_format == DXGI_FORMAT_R32_TYPELESS) native_format = DXGI_FORMAT_D32_FLOAT;
                else if (native_format == DXGI_FORMAT_R24G8_TYPELESS) native_format = DXGI_FORMAT_D24_UNORM_S8_UINT;
                else if (native_format == DXGI_FORMAT_R16_TYPELESS) native_format = DXGI_FORMAT_D16_UNORM;
                if (FAILED(ID3D11Device_CheckFormatSupport(device->d3d11_device, native_format, &native))) native = 0;
                if (native & D3D11_FORMAT_SUPPORT_TEXTURE2D)
                {
                    data->Support1 |= D3D12_FORMAT_SUPPORT1_TEXTURE2D;
                    if (native & D3D11_FORMAT_SUPPORT_TEXTURE1D) data->Support1 |= D3D12_FORMAT_SUPPORT1_TEXTURE1D;
                    /* Multisample render targets, loads and resolves (ResolveSubresource, gl_resource.c). */
                    if (native & D3D11_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET)
                        data->Support1 |= D3D12_FORMAT_SUPPORT1_MULTISAMPLE_RENDERTARGET;
                    if (native & D3D11_FORMAT_SUPPORT_MULTISAMPLE_LOAD) data->Support1 |= D3D12_FORMAT_SUPPORT1_MULTISAMPLE_LOAD;
                    if (!depth && !integer && (native & D3D11_FORMAT_SUPPORT_MULTISAMPLE_RESOLVE))
                        data->Support1 |= D3D12_FORMAT_SUPPORT1_MULTISAMPLE_RESOLVE;
                    if (depth)
                    {
                        if (native & D3D11_FORMAT_SUPPORT_DEPTH_STENCIL) data->Support1 |= D3D12_FORMAT_SUPPORT1_DEPTH_STENCIL;
                        if (native & D3D11_FORMAT_SUPPORT_TEXTURECUBE) data->Support1 |= D3D12_FORMAT_SUPPORT1_TEXTURECUBE;
                        if (native & D3D11_FORMAT_SUPPORT_MIP) data->Support1 |= D3D12_FORMAT_SUPPORT1_MIP;
                    }
                    else
                    {
                        if (native & D3D11_FORMAT_SUPPORT_TEXTURE3D) data->Support1 |= D3D12_FORMAT_SUPPORT1_TEXTURE3D;
                        if (native & D3D11_FORMAT_SUPPORT_SHADER_LOAD) data->Support1 |= D3D12_FORMAT_SUPPORT1_SHADER_LOAD;
                        if (native & D3D11_FORMAT_SUPPORT_MIP) data->Support1 |= D3D12_FORMAT_SUPPORT1_MIP;
                        if (native & D3D11_FORMAT_SUPPORT_TEXTURECUBE) data->Support1 |= D3D12_FORMAT_SUPPORT1_TEXTURECUBE;
                        if (!integer && (native & D3D11_FORMAT_SUPPORT_SHADER_SAMPLE))
                            data->Support1 |= D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE;
                        if (!integer && (native & D3D11_FORMAT_SUPPORT_SHADER_GATHER))
                            data->Support1 |= D3D12_FORMAT_SUPPORT1_SHADER_GATHER;
                        /* Texture UAVs of 1D, 2D, 2D array and 3D views (gl_resource.c). */
                        if (typed_uav_store_format(data->Format)
                                && (native & D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW))
                        {
                            data->Support1 |= D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW;
                            data->Support2 |= D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE;
                        }
                        if (!compressed && (native & D3D11_FORMAT_SUPPORT_RENDER_TARGET))
                        {
                            data->Support1 |= D3D12_FORMAT_SUPPORT1_RENDER_TARGET;
                            if (!integer && (native & D3D11_FORMAT_SUPPORT_BLENDABLE))
                                data->Support1 |= D3D12_FORMAT_SUPPORT1_BLENDABLE;
                            if (integer)
                            {
                                D3D11_FEATURE_DATA_FORMAT_SUPPORT2 native2 = {native_format};
                                if (SUCCEEDED(ID3D11Device_CheckFeatureSupport(device->d3d11_device,
                                        D3D11_FEATURE_FORMAT_SUPPORT2, &native2, sizeof(native2)))
                                        && (native2.OutFormatSupport2 & D3D11_FORMAT_SUPPORT2_OUTPUT_MERGER_LOGIC_OP))
                                    data->Support2 |= D3D12_FORMAT_SUPPORT2_OUTPUT_MERGER_LOGIC_OP;
                            }
                        }
                    }
                }
            }
            TRACE("format %u: support %#x, %#x.\n", data->Format, data->Support1, data->Support2);
            return S_OK;
        }
        case D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS:
        {
            D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS *data = feature_data;
            UINT levels = 0;
            if (feature_data_size != sizeof(*data)) return E_INVALIDARG;
            data->NumQualityLevels = 0;
            if (!data->SampleCount || data->SampleCount > 32) return E_FAIL;
            /* A count no device supports has no quality levels. */
            if (data->SampleCount & (data->SampleCount - 1)) return S_OK;
            /* One sample is one quality level for every format; more come from the Direct3D 11 device. No
             * tiled resources. */
            if (data->SampleCount == 1)
                data->NumQualityLevels = 1;
            else if (!(data->Flags & D3D12_MULTISAMPLE_QUALITY_LEVELS_FLAG_TILED_RESOURCE)
                    && data->Format != DXGI_FORMAT_UNKNOWN
                    && SUCCEEDED(ID3D11Device_CheckMultisampleQualityLevels(device->d3d11_device, data->Format,
                    data->SampleCount, &levels)))
                data->NumQualityLevels = levels;
            return S_OK;
        }
        case D3D12_FEATURE_FORMAT_INFO:
        {
            D3D12_FEATURE_DATA_FORMAT_INFO *data = feature_data;
            if (feature_data_size != sizeof(*data)) return E_INVALIDARG;
            /* A property of the format, whether the device supports it or not: every DXGI format but
             * R1_UNORM (and values past the last) has one. Depth-stencil formats and the planar video formats
             * have two planes. */
            if (data->Format == DXGI_FORMAT_R1_UNORM || data->Format > DXGI_FORMAT_B4G4R4A4_UNORM) return E_INVALIDARG;
            switch (data->Format)
            {
                case DXGI_FORMAT_R32G8X24_TYPELESS: case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
                case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS: case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
                case DXGI_FORMAT_R24G8_TYPELESS: case DXGI_FORMAT_D24_UNORM_S8_UINT:
                case DXGI_FORMAT_R24_UNORM_X8_TYPELESS: case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
                case DXGI_FORMAT_NV12: case DXGI_FORMAT_P010: case DXGI_FORMAT_P016: case DXGI_FORMAT_NV11:
                    data->PlaneCount = 2;
                    break;
                default:
                    data->PlaneCount = 1;
                    break;
            }
            return S_OK;
        }
        case D3D12_FEATURE_GPU_VIRTUAL_ADDRESS_SUPPORT:
        {
            D3D12_FEATURE_DATA_GPU_VIRTUAL_ADDRESS_SUPPORT *data = feature_data;
            if (feature_data_size != sizeof(*data)) return E_INVALIDARG;
            data->MaxGPUVirtualAddressBitsPerResource = data->MaxGPUVirtualAddressBitsPerProcess = 40;
            return S_OK;
        }
        case D3D12_FEATURE_SHADER_MODEL:
        {
            D3D12_FEATURE_DATA_SHADER_MODEL *data = feature_data;
            if (feature_data_size != sizeof(*data)) return E_INVALIDARG;
            /* The value asked about must be a shader model: 5.1, or 6.0 to 6.9. */
            if (data->HighestShaderModel != D3D_SHADER_MODEL_5_1
                    && (data->HighestShaderModel < D3D_SHADER_MODEL_6_0 || data->HighestShaderModel > 0x69))
                return E_INVALIDARG;
            /* DXIL up to shader model 6.5 translates (vkd3d-shader to shader model 5.0), its optional features
             * reported off: wave operations, 64-bit integers, native 16-bit types, barycentrics, view instancing,
             * raytracing, mesh shaders, variable-rate shading and sampler feedback. */
            data->HighestShaderModel = min(data->HighestShaderModel, D3D_SHADER_MODEL_6_5);
            return S_OK;
        }
        case D3D12_FEATURE_ROOT_SIGNATURE:
        {
            D3D12_FEATURE_DATA_ROOT_SIGNATURE *data = feature_data;
            if (feature_data_size != sizeof(*data)) return E_INVALIDARG;
            /* Version 1.1 blobs deserialize into the 1.0 layout, whose ranges and flags are what binding uses. */
            if (data->HighestVersion < D3D_ROOT_SIGNATURE_VERSION_1_0) return E_INVALIDARG;
            data->HighestVersion = min(data->HighestVersion, D3D_ROOT_SIGNATURE_VERSION_1_1);
            return S_OK;
        }
        case D3D12_FEATURE_COMMAND_QUEUE_PRIORITY:
        {
            D3D12_FEATURE_DATA_COMMAND_QUEUE_PRIORITY *data = feature_data;
            if (feature_data_size != sizeof(*data)) return E_INVALIDARG;
            if (data->CommandListType != D3D12_COMMAND_LIST_TYPE_DIRECT
                    && data->CommandListType != D3D12_COMMAND_LIST_TYPE_BUNDLE
                    && data->CommandListType != D3D12_COMMAND_LIST_TYPE_COMPUTE
                    && data->CommandListType != D3D12_COMMAND_LIST_TYPE_COPY) return E_INVALIDARG;
            data->PriorityForTypeIsSupported = data->Priority == D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
            return S_OK;
        }
        case D3D12_FEATURE_PROTECTED_RESOURCE_SESSION_SUPPORT:
        {
            D3D12_FEATURE_DATA_PROTECTED_RESOURCE_SESSION_SUPPORT *data = feature_data;
            if (feature_data_size != sizeof(*data) || data->NodeIndex) return E_INVALIDARG;
            data->Support = D3D12_PROTECTED_RESOURCE_SESSION_SUPPORT_FLAG_NONE;
            return S_OK;
        }
        case D3D12_FEATURE_PROTECTED_RESOURCE_SESSION_TYPE_COUNT:
        {
            D3D12_FEATURE_DATA_PROTECTED_RESOURCE_SESSION_TYPE_COUNT *data = feature_data;
            if (feature_data_size != sizeof(*data) || data->NodeIndex) return E_INVALIDARG;
            data->Count = 0;
            return S_OK;
        }
        case D3D12_FEATURE_PROTECTED_RESOURCE_SESSION_TYPES:
        {
            D3D12_FEATURE_DATA_PROTECTED_RESOURCE_SESSION_TYPES *data = feature_data;
            if (feature_data_size != sizeof(*data) || data->NodeIndex || data->Count) return E_INVALIDARG;
            return S_OK;
        }
        case D3D12_FEATURE_SERIALIZATION:
        {
            D3D12_FEATURE_DATA_SERIALIZATION *data = feature_data;
            if (feature_data_size != sizeof(*data) || data->NodeIndex) return E_INVALIDARG;
            data->HeapSerializationTier = D3D12_HEAP_SERIALIZATION_TIER_0;
            return S_OK;
        }
        case D3D12_FEATURE_CROSS_NODE:
            zeroed_size = sizeof(D3D12_FEATURE_DATA_CROSS_NODE);
            break;
        case D3D12_FEATURE_DISPLAYABLE:
            zeroed_size = sizeof(D3D12_FEATURE_DATA_DISPLAYABLE);
            break;
        case D3D12_FEATURE_QUERY_META_COMMAND:
            return E_INVALIDARG;
        case D3D12_FEATURE_D3D12_OPTIONS3:
        {
            D3D12_FEATURE_DATA_D3D12_OPTIONS3 *data = feature_data;
            if (feature_data_size != sizeof(*data)) return E_INVALIDARG;
            memset(data, 0, sizeof(*data));
            data->WriteBufferImmediateSupportFlags = D3D12_COMMAND_LIST_SUPPORT_FLAG_DIRECT
                    | D3D12_COMMAND_LIST_SUPPORT_FLAG_BUNDLE | D3D12_COMMAND_LIST_SUPPORT_FLAG_COMPUTE
                    | D3D12_COMMAND_LIST_SUPPORT_FLAG_COPY;
            return S_OK;
        }
        case D3D12_FEATURE_D3D12_OPTIONS12:
        {
            D3D12_FEATURE_DATA_D3D12_OPTIONS12 *data = feature_data;
            if (feature_data_size != sizeof(*data)) return E_INVALIDARG;
            memset(data, 0, sizeof(*data));
            data->MSPrimitivesPipelineStatisticIncludesCulledPrimitives = D3D12_TRI_STATE_UNKNOWN;
            return S_OK;
        }
        case D3D12_FEATURE_D3D12_OPTIONS19:
        {
            D3D12_FEATURE_DATA_D3D12_OPTIONS19 *data = feature_data;
            if (feature_data_size != sizeof(*data)) return E_INVALIDARG;
            memset(data, 0, sizeof(*data));
            data->SupportedSampleCountsWithNoOutputs = 1;
            data->MaxSamplerDescriptorHeapSize = D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE;
            data->MaxSamplerDescriptorHeapSizeWithStaticSamplers = D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE;
            data->MaxViewDescriptorHeapSize = D3D12_MAX_SHADER_VISIBLE_DESCRIPTOR_HEAP_SIZE_TIER_1;
            return S_OK;
        }
        case D3D12_FEATURE_D3D12_OPTIONS21:
        {
            D3D12_FEATURE_DATA_D3D12_OPTIONS21 *data = feature_data;
            if (feature_data_size != sizeof(*data)) return E_INVALIDARG;
            memset(data, 0, sizeof(*data));
            data->ExecuteIndirectTier = D3D12_EXECUTE_INDIRECT_TIER_1_0;
            return S_OK;
        }
        case D3D12_FEATURE_D3D12_OPTIONS18:
        {
            D3D12_FEATURE_DATA_D3D12_OPTIONS18 *data = feature_data;
            if (feature_data_size != sizeof(*data)) return E_INVALIDARG;
            data->RenderPassesValid = TRUE;
            return S_OK;
        }
        case D3D12_FEATURE_EXISTING_HEAPS:
        {
            D3D12_FEATURE_DATA_EXISTING_HEAPS *data = feature_data;
            if (feature_data_size != sizeof(*data)) return E_INVALIDARG;
            data->Supported = TRUE;
            return S_OK;
        }
        case D3D12_FEATURE_D3D12_TIGHT_ALIGNMENT:
            zeroed_size = sizeof(D3D12_FEATURE_DATA_TIGHT_ALIGNMENT);
            break;
        case D3D12_FEATURE_D3D12_OPTIONS1: zeroed_size = sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS1); break;
        case D3D12_FEATURE_D3D12_OPTIONS2:
        {
            D3D12_FEATURE_DATA_D3D12_OPTIONS2 *data = feature_data;
            if (feature_data_size != sizeof(*data)) return E_INVALIDARG;
            memset(data, 0, sizeof(*data));
            data->DepthBoundsTestSupported = device->depth_bounds_supported;
            return S_OK;
        }
        case D3D12_FEATURE_SHADER_CACHE: zeroed_size = sizeof(D3D12_FEATURE_DATA_SHADER_CACHE); break;
        case D3D12_FEATURE_D3D12_OPTIONS4: zeroed_size = sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS4); break;
        case D3D12_FEATURE_D3D12_OPTIONS5: zeroed_size = sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS5); break;
        case D3D12_FEATURE_D3D12_OPTIONS6: zeroed_size = sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS6); break;
        case D3D12_FEATURE_D3D12_OPTIONS7: zeroed_size = sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS7); break;
        case D3D12_FEATURE_D3D12_OPTIONS8:
        {
            D3D12_FEATURE_DATA_D3D12_OPTIONS8 *data = feature_data;
            if (feature_data_size != sizeof(*data)) return E_INVALIDARG;
            data->UnalignedBlockTexturesSupported = TRUE;
            return S_OK;
        }
        case D3D12_FEATURE_D3D12_OPTIONS9: zeroed_size = sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS9); break;
        case D3D12_FEATURE_D3D12_OPTIONS10: zeroed_size = sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS10); break;
        case D3D12_FEATURE_D3D12_OPTIONS11: zeroed_size = sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS11); break;
        case D3D12_FEATURE_D3D12_OPTIONS13: zeroed_size = sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS13); break;
        case D3D12_FEATURE_D3D12_OPTIONS14: zeroed_size = sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS14); break;
        case D3D12_FEATURE_D3D12_OPTIONS15: zeroed_size = sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS15); break;
        case D3D12_FEATURE_D3D12_OPTIONS16: zeroed_size = sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS16); break;
        case D3D12_FEATURE_D3D12_OPTIONS17: zeroed_size = sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS17); break;
        case D3D12_FEATURE_D3D12_OPTIONS20: zeroed_size = sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS20); break;
        default:
            WARN("Feature %u is not known to the frontend.\n", feature);
            return E_INVALIDARG;
    }
    if (feature_data_size != zeroed_size) return E_INVALIDARG;
    memset(feature_data, 0, zeroed_size);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE gl_device_CreateDescriptorHeap(ID3D12Device9 *iface,
        const D3D12_DESCRIPTOR_HEAP_DESC *desc, REFIID riid, void **descriptor_heap)
{
    if (desc) TRACE("type %u, count %u, flags %#x, node mask %#x.\n",
            desc->Type, desc->NumDescriptors, desc->Flags, desc->NodeMask);
    return log_creation_result(__func__, d3d12_gl_heap_create(impl_from_ID3D12Device(iface), desc, riid, descriptor_heap));
}

static UINT STDMETHODCALLTYPE gl_device_GetDescriptorHandleIncrementSize(ID3D12Device9 *iface,
        D3D12_DESCRIPTOR_HEAP_TYPE descriptor_heap_type)
{
    return d3d12_gl_descriptor_size(descriptor_heap_type);
}

static HRESULT STDMETHODCALLTYPE gl_device_CreateRootSignature(ID3D12Device9 *iface,
        UINT node_mask, const void *bytecode, SIZE_T bytecode_length,
        REFIID riid, void **root_signature)
{
    return log_creation_result(__func__, d3d12_gl_root_create(impl_from_ID3D12Device(iface), node_mask, bytecode, bytecode_length, riid, root_signature));
}

static void STDMETHODCALLTYPE gl_device_CreateConstantBufferView(ID3D12Device9 *iface,
        const D3D12_CONSTANT_BUFFER_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE descriptor)
{
    struct d3d12_gl_device *device = impl_from_ID3D12Device(iface);
    HRESULT hr = d3d12_gl_create_cbv(device, desc, descriptor);
    if (FAILED(hr)) d3d12_gl_device_mark_removed(device, hr);
}

static void STDMETHODCALLTYPE gl_device_CreateShaderResourceView(ID3D12Device9 *iface,
        ID3D12Resource *resource, const D3D12_SHADER_RESOURCE_VIEW_DESC *desc,
        D3D12_CPU_DESCRIPTOR_HANDLE descriptor)
{
    struct d3d12_gl_device *device = impl_from_ID3D12Device(iface);
    HRESULT hr = d3d12_gl_create_srv(device, resource, desc, descriptor);
    D3D12_RESOURCE_DESC resource_desc = {0};
    if (FAILED(hr))
    {
        if (resource) resource_desc = ID3D12Resource_GetDesc(resource);
        WARN("Shader resource view failed, hr %#lx: view format %u dimension %u mapping %#x first mip %u mips %u; "
                "resource dimension %u, %I64ux%u, depth/array %u, mips %u, format %u, flags %#x.\n", hr,
                desc ? desc->Format : 0, desc ? desc->ViewDimension : 0, desc ? desc->Shader4ComponentMapping : 0,
                desc ? desc->Texture2D.MostDetailedMip : 0, desc ? desc->Texture2D.MipLevels : 0,
                resource_desc.Dimension, resource_desc.Width, resource_desc.Height, resource_desc.DepthOrArraySize,
                resource_desc.MipLevels, resource_desc.Format, resource_desc.Flags);
        d3d12_gl_device_mark_removed(device, hr);
    }
}

static void STDMETHODCALLTYPE gl_device_CreateUnorderedAccessView(ID3D12Device9 *iface,
        ID3D12Resource *resource, ID3D12Resource *counter_resource,
        const D3D12_UNORDERED_ACCESS_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE descriptor)
{
    struct d3d12_gl_device *device = impl_from_ID3D12Device(iface);
    HRESULT hr = d3d12_gl_create_uav(device, resource, counter_resource, desc, descriptor);
    if (FAILED(hr)) d3d12_gl_device_mark_removed(device, hr);
}

static void STDMETHODCALLTYPE gl_device_CreateRenderTargetView(ID3D12Device9 *iface,
        ID3D12Resource *resource, const D3D12_RENDER_TARGET_VIEW_DESC *desc,
        D3D12_CPU_DESCRIPTOR_HANDLE descriptor)
{
    struct d3d12_gl_device *device = impl_from_ID3D12Device(iface);
    HRESULT hr = d3d12_gl_create_rtv(device, resource, desc, descriptor);
    if (FAILED(hr)) d3d12_gl_device_mark_removed(device, hr);
}

static void STDMETHODCALLTYPE gl_device_CreateDepthStencilView(ID3D12Device9 *iface,
        ID3D12Resource *resource, const D3D12_DEPTH_STENCIL_VIEW_DESC *desc,
        D3D12_CPU_DESCRIPTOR_HANDLE descriptor)
{
    struct d3d12_gl_device *device = impl_from_ID3D12Device(iface);
    HRESULT hr = d3d12_gl_create_dsv(device, resource, desc, descriptor);
    if (FAILED(hr)) d3d12_gl_device_mark_removed(device, hr);
}

static void STDMETHODCALLTYPE gl_device_CreateSampler(ID3D12Device9 *iface,
        const D3D12_SAMPLER_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE descriptor)
{
    struct d3d12_gl_device *device = impl_from_ID3D12Device(iface);
    HRESULT hr = d3d12_gl_create_sampler(device, desc, descriptor);
    if (FAILED(hr)) d3d12_gl_device_mark_removed(device, hr);
}

static void STDMETHODCALLTYPE gl_device_CopyDescriptors(ID3D12Device9 *iface,
        UINT dst_descriptor_range_count, const D3D12_CPU_DESCRIPTOR_HANDLE *dst_descriptor_range_offsets,
        const UINT *dst_descriptor_range_sizes,
        UINT src_descriptor_range_count, const D3D12_CPU_DESCRIPTOR_HANDLE *src_descriptor_range_offsets,
        const UINT *src_descriptor_range_sizes,
        D3D12_DESCRIPTOR_HEAP_TYPE descriptor_heap_type)
{
    struct d3d12_gl_device *device = impl_from_ID3D12Device(iface);
    HRESULT hr = d3d12_gl_copy_descriptors(device, dst_descriptor_range_count, dst_descriptor_range_offsets,
            dst_descriptor_range_sizes, src_descriptor_range_count, src_descriptor_range_offsets,
            src_descriptor_range_sizes, descriptor_heap_type);
    if (FAILED(hr)) d3d12_gl_device_mark_removed(device, hr);
}

static void STDMETHODCALLTYPE gl_device_CopyDescriptorsSimple(ID3D12Device9 *iface,
        UINT descriptor_count, const D3D12_CPU_DESCRIPTOR_HANDLE dst_descriptor_range_offset,
        const D3D12_CPU_DESCRIPTOR_HANDLE src_descriptor_range_offset,
        D3D12_DESCRIPTOR_HEAP_TYPE descriptor_heap_type)
{
    struct d3d12_gl_device *device = impl_from_ID3D12Device(iface);
    HRESULT hr = d3d12_gl_copy_descriptors(device, 1, &dst_descriptor_range_offset,
            &descriptor_count, 1, &src_descriptor_range_offset, &descriptor_count, descriptor_heap_type);
    if (FAILED(hr)) d3d12_gl_device_mark_removed(device, hr);
}

static D3D12_RESOURCE_ALLOCATION_INFO * STDMETHODCALLTYPE gl_device_GetResourceAllocationInfo(
        ID3D12Device9 *iface, D3D12_RESOURCE_ALLOCATION_INFO *info, UINT visible_mask,
        UINT count, const D3D12_RESOURCE_DESC *resource_descs)
{
    UINT i;
    TRACE("visible mask %#x, count %u, descriptions %p.\n", visible_mask, count, resource_descs);
    for (i = 0; resource_descs && i < count && i < 32 && TRACE_ON(d3d12); ++i)
        TRACE("allocation request %u: dimension %u alignment %#I64x width %#I64x height %u layers %u mips %u format %u samples %u:%u layout %u flags %#x.\n",
                i, resource_descs[i].Dimension, resource_descs[i].Alignment, resource_descs[i].Width,
                resource_descs[i].Height, resource_descs[i].DepthOrArraySize, resource_descs[i].MipLevels,
                resource_descs[i].Format, resource_descs[i].SampleDesc.Count, resource_descs[i].SampleDesc.Quality,
                resource_descs[i].Layout, resource_descs[i].Flags);
    d3d12_gl_allocation_info(visible_mask, count, resource_descs, info, NULL);
    TRACE("allocation result: size %#I64x alignment %#I64x.\n", info->SizeInBytes, info->Alignment);
    return info;
}

static D3D12_HEAP_PROPERTIES * STDMETHODCALLTYPE gl_device_GetCustomHeapProperties(ID3D12Device9 *iface,
        D3D12_HEAP_PROPERTIES *heap_properties, UINT node_mask, D3D12_HEAP_TYPE heap_type)
{
    d3d12_gl_custom_heap_properties(impl_from_ID3D12Device(iface), heap_type, heap_properties);
    return heap_properties;
}

static HRESULT STDMETHODCALLTYPE gl_device_CreateCommittedResource(ID3D12Device9 *iface,
        const D3D12_HEAP_PROPERTIES *heap_properties, D3D12_HEAP_FLAGS heap_flags,
        const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_STATES initial_state,
        const D3D12_CLEAR_VALUE *optimized_clear_value, REFIID iid, void **resource)
{
    HRESULT hr;
    TRACE("committed heap type %u flags %#x, state %#x, clear %p.\n", heap_properties ? heap_properties->Type : 0,
            heap_flags, initial_state, optimized_clear_value);
    if (desc) TRACE("committed dimension %u width %#I64x height %u layers %u mips %u format %u samples %u:%u layout %u flags %#x alignment %#I64x.\n",
            desc->Dimension, desc->Width, desc->Height, desc->DepthOrArraySize, desc->MipLevels,
            desc->Format, desc->SampleDesc.Count, desc->SampleDesc.Quality, desc->Layout, desc->Flags, desc->Alignment);
    if (optimized_clear_value) TRACE("optimized clear format %u.\n", optimized_clear_value->Format);
    hr = d3d12_gl_resource_create(impl_from_ID3D12Device(iface), heap_properties, heap_flags,
            desc, initial_state, optimized_clear_value, iid, resource);
    if (FAILED(hr) && desc && heap_properties)
        WARN("Committed resource failed: heap type %u flags %#x, dimension %u, %I64ux%u, depth/array %u, mips %u, format %u, "
                "samples %u, layout %u, flags %#x, state %#x, clear %p.\n", heap_properties->Type, heap_flags,
                desc->Dimension, desc->Width, desc->Height, desc->DepthOrArraySize, desc->MipLevels, desc->Format,
                desc->SampleDesc.Count, desc->Layout, desc->Flags, initial_state, optimized_clear_value);
    return log_creation_result(__func__, hr);
}

static HRESULT STDMETHODCALLTYPE gl_device_CreateHeap(ID3D12Device9 *iface,
        const D3D12_HEAP_DESC *desc, REFIID iid, void **heap)
{
    TRACE("desc %p, iid %s.\n", desc, debugstr_guid(iid));
    if (desc)
        TRACE("size %#I64x, alignment %#I64x, type %u, CPU page %u, pool %u, creation mask %#x, "
                "visible mask %#x, flags %#x.\n", desc->SizeInBytes, desc->Alignment,
                desc->Properties.Type, desc->Properties.CPUPageProperty, desc->Properties.MemoryPoolPreference,
                desc->Properties.CreationNodeMask, desc->Properties.VisibleNodeMask, desc->Flags);
    return log_creation_result(__func__, d3d12_gl_memory_heap_create(impl_from_ID3D12Device(iface), desc, iid, heap));
}

static HRESULT STDMETHODCALLTYPE gl_device_CreatePlacedResource(ID3D12Device9 *iface,
        ID3D12Heap *heap, UINT64 heap_offset,
        const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_STATES initial_state,
        const D3D12_CLEAR_VALUE *optimized_clear_value, REFIID iid, void **resource)
{
    HRESULT hr;
    TRACE("heap %p, offset %#I64x, desc %p, state %#x, clear %p, iid %s.\n",
            heap, heap_offset, desc, initial_state, optimized_clear_value, debugstr_guid(iid));
    if (desc)
        TRACE("dimension %u, alignment %#I64x, width %#I64x, height %u, depth/array %u, "
                "mips %u, format %u, samples %u quality %u, layout %u, flags %#x.\n",
                desc->Dimension, desc->Alignment, desc->Width, desc->Height, desc->DepthOrArraySize,
                desc->MipLevels, desc->Format, desc->SampleDesc.Count, desc->SampleDesc.Quality,
                desc->Layout, desc->Flags);
    hr = d3d12_gl_placed_resource_create(impl_from_ID3D12Device(iface), heap, heap_offset,
            desc, initial_state, optimized_clear_value, iid, resource);
    if (FAILED(hr) && desc)
        WARN("Placed resource at %#I64x failed: dimension %u, %I64ux%u, depth/array %u, mips %u, format %u, "
                "samples %u, layout %u, flags %#x, state %#x.\n", heap_offset, desc->Dimension, desc->Width, desc->Height,
                desc->DepthOrArraySize, desc->MipLevels, desc->Format, desc->SampleDesc.Count, desc->Layout,
                desc->Flags, initial_state);
    return log_creation_result(__func__, hr);
}

static HRESULT STDMETHODCALLTYPE gl_device_CreateReservedResource(ID3D12Device9 *iface,
        const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_STATES initial_state,
        const D3D12_CLEAR_VALUE *optimized_clear_value, REFIID iid, void **resource)
{
    return log_creation_result(__func__, d3d12_gl_reserved_resource_create(impl_from_ID3D12Device(iface),
            desc, initial_state, optimized_clear_value, iid, resource));
}

static HRESULT STDMETHODCALLTYPE gl_device_CreateSharedHandle(ID3D12Device9 *iface,
        ID3D12DeviceChild *object, const SECURITY_ATTRIBUTES *attributes, DWORD access,
        const WCHAR *name, HANDLE *handle)
{
    FIXME("CreateSharedHandle is not implemented.\n");
    if (handle) *handle = NULL;
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE gl_device_OpenSharedHandle(ID3D12Device9 *iface,
        HANDLE handle, REFIID riid, void **object)
{
    FIXME("OpenSharedHandle is not implemented.\n");
    if (object) *object = NULL;
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE gl_device_OpenSharedHandleByName(ID3D12Device9 *iface,
        const WCHAR *name, DWORD access, HANDLE *handle)
{
    FIXME("OpenSharedHandleByName is not implemented.\n");
    if (handle) *handle = NULL;
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE gl_device_MakeResident(ID3D12Device9 *iface,
        UINT object_count, ID3D12Pageable * const *objects)
{
    /* Every object stays resident. */
    TRACE("object count %u.\n", object_count);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE gl_device_Evict(ID3D12Device9 *iface,
        UINT object_count, ID3D12Pageable * const *objects)
{
    TRACE("object count %u.\n", object_count);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE gl_device_CreateFence(ID3D12Device9 *iface,
        UINT64 initial_value, D3D12_FENCE_FLAGS flags, REFIID riid, void **fence)
{
    TRACE("initial value %#I64x, flags %#x, iid %s.\n", initial_value, flags, debugstr_guid(riid));
    return log_creation_result(__func__, d3d12_gl_fence_create(impl_from_ID3D12Device(iface), initial_value, flags, riid, fence));
}

static HRESULT STDMETHODCALLTYPE gl_device_GetDeviceRemovedReason(ID3D12Device9 *iface)
{
    struct d3d12_gl_device *device = impl_from_ID3D12Device(iface);
    HRESULT hr = InterlockedCompareExchange(&device->removed_reason, S_OK, S_OK);
    if (SUCCEEDED(hr))
    {
        hr = ID3D11Device_GetDeviceRemovedReason(device->d3d11_device);
        if (FAILED(hr)) d3d12_gl_device_mark_removed(device, hr);
    }
    return hr;
}

static void STDMETHODCALLTYPE gl_device_GetCopyableFootprints(ID3D12Device9 *iface,
        const D3D12_RESOURCE_DESC *desc, UINT first_sub_resource, UINT sub_resource_count,
        UINT64 base_offset, D3D12_PLACED_SUBRESOURCE_FOOTPRINT *layouts,
        UINT *row_counts, UINT64 *row_sizes, UINT64 *total_bytes)
{
    d3d12_gl_footprints(desc, first_sub_resource, sub_resource_count, base_offset,
            layouts, row_counts, row_sizes, total_bytes);
}

static HRESULT STDMETHODCALLTYPE gl_device_CreateQueryHeap(ID3D12Device9 *iface,
        const D3D12_QUERY_HEAP_DESC *desc, REFIID iid, void **heap)
{
    TRACE("desc %p, iid %s, heap %p.\n", desc, debugstr_guid(iid), heap);
    return log_creation_result(__func__, d3d12_gl_query_heap_create(impl_from_ID3D12Device(iface), desc, iid, heap));
}

static HRESULT STDMETHODCALLTYPE gl_device_SetStablePowerState(ID3D12Device9 *iface, BOOL enable)
{
    FIXME("SetStablePowerState is not implemented.\n");
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE gl_device_CreateCommandSignature(ID3D12Device9 *iface,
        const D3D12_COMMAND_SIGNATURE_DESC *desc, ID3D12RootSignature *root_signature,
        REFIID iid, void **command_signature)
{
    TRACE("desc %p, root signature %p, iid %s.\n", desc, root_signature, debugstr_guid(iid));
    return log_creation_result(__func__, d3d12_gl_command_signature_create(impl_from_ID3D12Device(iface), desc,
            root_signature, iid, command_signature));
}

static void STDMETHODCALLTYPE gl_device_GetResourceTiling(ID3D12Device9 *iface,
        ID3D12Resource *resource, UINT *total_tile_count,
        D3D12_PACKED_MIP_INFO *packed_mip_info, D3D12_TILE_SHAPE *standard_tile_shape,
        UINT *sub_resource_tiling_count, UINT first_sub_resource_tiling,
        D3D12_SUBRESOURCE_TILING *sub_resource_tilings)
{
    d3d12_gl_resource_tiling(impl_from_ID3D12Device(iface), resource, total_tile_count, packed_mip_info,
            standard_tile_shape, sub_resource_tiling_count, first_sub_resource_tiling, sub_resource_tilings);
}

static LUID * STDMETHODCALLTYPE gl_device_GetAdapterLuid(ID3D12Device9 *iface, LUID *luid)
{
    *luid = impl_from_ID3D12Device(iface)->adapter_luid;
    return luid;
}

static HRESULT STDMETHODCALLTYPE gl_device_CreatePipelineLibrary(ID3D12Device9 *iface,
        const void *blob, SIZE_T size, REFIID iid, void **library)
{
    return d3d12_gl_pipeline_library_create(impl_from_ID3D12Device(iface), blob, size, iid, library);
}

static HRESULT STDMETHODCALLTYPE gl_device_SetEventOnMultipleFenceCompletion(ID3D12Device9 *iface,
        ID3D12Fence *const *fences, const UINT64 *values, UINT count,
        D3D12_MULTIPLE_FENCE_WAIT_FLAGS flags, HANDLE event)
{
    TRACE("fences %p, values %p, count %u, flags %#x, event %p.\n", fences, values, count, flags, event);
    return d3d12_gl_fences_set_event(impl_from_ID3D12Device(iface), fences, values, count, flags, event);
}

static HRESULT STDMETHODCALLTYPE gl_device_SetResidencyPriority(ID3D12Device9 *iface,
        UINT count, ID3D12Pageable *const *objects, const D3D12_RESIDENCY_PRIORITY *priorities)
{
    FIXME("Residency priorities are not implemented.\n");
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE gl_device_CreatePipelineState(ID3D12Device9 *iface,
        const D3D12_PIPELINE_STATE_STREAM_DESC *desc, REFIID iid, void **pipeline)
{
    TRACE("desc %p, iid %s, pipeline %p.\n", desc, debugstr_guid(iid), pipeline);
    return log_creation_result(__func__, d3d12_gl_pipeline_stream_create(impl_from_ID3D12Device(iface), desc, iid, pipeline));
}

/* The heap covers the committed pages from "address" that share its protection, which must allow writes:
 * the heap's buffers are written through the memory. */
static HRESULT STDMETHODCALLTYPE gl_device_OpenExistingHeapFromAddress(ID3D12Device9 *iface,
        const void *address, REFIID iid, void **heap)
{
    static const DWORD writable = PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    MEMORY_BASIC_INFORMATION info;
    SIZE_T offset;

    if (heap) *heap = NULL;
    if (!address || !VirtualQuery(address, &info, sizeof(info)) || info.State != MEM_COMMIT
            || (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) || !(info.Protect & writable))
        return E_INVALIDARG;
    offset = (const BYTE *)address - (const BYTE *)info.BaseAddress;
    if (offset >= info.RegionSize) return E_INVALIDARG;
    return d3d12_gl_existing_heap_create(impl_from_ID3D12Device(iface), (void *)address,
            info.RegionSize - offset, FALSE, iid, heap);
}

static HRESULT STDMETHODCALLTYPE gl_device_OpenExistingHeapFromFileMapping(ID3D12Device9 *iface,
        HANDLE mapping, REFIID iid, void **heap)
{
    MEMORY_BASIC_INFORMATION info;
    void *address;

    if (!mapping || mapping == INVALID_HANDLE_VALUE) return E_INVALIDARG;
    if (!(address = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, 0)))
        return HRESULT_FROM_WIN32(GetLastError());
    if (!VirtualQuery(address, &info, sizeof(info)) || info.State != MEM_COMMIT || !info.RegionSize)
    {
        UnmapViewOfFile(address);
        return E_INVALIDARG;
    }
    return d3d12_gl_existing_heap_create(impl_from_ID3D12Device(iface), address,
            info.RegionSize, TRUE, iid, heap);
}

static HRESULT STDMETHODCALLTYPE gl_device_EnqueueMakeResident(ID3D12Device9 *iface,
        D3D12_RESIDENCY_FLAGS flags, UINT count, ID3D12Pageable *const *objects,
        ID3D12Fence *fence, UINT64 value)
{
    if ((flags & ~D3D12_RESIDENCY_FLAG_DENY_OVERBUDGET) || !fence) return E_INVALIDARG;
    return ID3D12Fence_Signal(fence, value);
}

static HRESULT STDMETHODCALLTYPE gl_device_CreateCommandList1(ID3D12Device9 *iface,
        UINT node_mask, D3D12_COMMAND_LIST_TYPE type, D3D12_COMMAND_LIST_FLAGS flags,
        REFIID iid, void **list)
{
    if (flags) return E_INVALIDARG;
    return d3d12_gl_list_create_closed(impl_from_ID3D12Device(iface), node_mask, type, iid, list);
}

static HRESULT STDMETHODCALLTYPE gl_device_CreateProtectedResourceSession(ID3D12Device9 *iface,
        const D3D12_PROTECTED_RESOURCE_SESSION_DESC *desc, REFIID iid, void **session)
{
    if (session) *session = NULL;
    return DXGI_ERROR_UNSUPPORTED;
}

static HRESULT STDMETHODCALLTYPE gl_device_CreateCommittedResource1(ID3D12Device9 *iface,
        const D3D12_HEAP_PROPERTIES *properties, D3D12_HEAP_FLAGS flags,
        const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_STATES state,
        const D3D12_CLEAR_VALUE *clear_value, ID3D12ProtectedResourceSession *session,
        REFIID iid, void **resource)
{
    if (session) return E_INVALIDARG;
    return gl_device_CreateCommittedResource(iface, properties, flags, desc, state, clear_value, iid, resource);
}

static HRESULT STDMETHODCALLTYPE gl_device_CreateHeap1(ID3D12Device9 *iface,
        const D3D12_HEAP_DESC *desc, ID3D12ProtectedResourceSession *session, REFIID iid, void **heap)
{
    if (session) return E_INVALIDARG;
    return gl_device_CreateHeap(iface, desc, iid, heap);
}

static HRESULT STDMETHODCALLTYPE gl_device_CreateReservedResource1(ID3D12Device9 *iface,
        const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_STATES state,
        const D3D12_CLEAR_VALUE *clear_value, ID3D12ProtectedResourceSession *session,
        REFIID iid, void **resource)
{
    if (session) return E_INVALIDARG;
    return gl_device_CreateReservedResource(iface, desc, state, clear_value, iid, resource);
}

static D3D12_RESOURCE_ALLOCATION_INFO * STDMETHODCALLTYPE gl_device_GetResourceAllocationInfo1(
        ID3D12Device9 *iface, D3D12_RESOURCE_ALLOCATION_INFO *info, UINT visible_mask,
        UINT count, const D3D12_RESOURCE_DESC *descs, D3D12_RESOURCE_ALLOCATION_INFO1 *info1)
{
    d3d12_gl_allocation_info(visible_mask, count, descs, info, info1);
    return info;
}

static HRESULT STDMETHODCALLTYPE gl_device_CreateLifetimeTracker(ID3D12Device9 *iface,
        ID3D12LifetimeOwner *owner, REFIID iid, void **tracker)
{
    FIXME("Lifetime trackers are not implemented.\n");
    if (tracker) *tracker = NULL;
    return E_NOTIMPL;
}

static void STDMETHODCALLTYPE gl_device_RemoveDevice(ID3D12Device9 *iface)
{
    d3d12_gl_device_mark_removed(impl_from_ID3D12Device(iface), DXGI_ERROR_DEVICE_REMOVED);
}

static HRESULT STDMETHODCALLTYPE gl_device_EnumerateMetaCommands(ID3D12Device9 *iface,
        UINT *count, D3D12_META_COMMAND_DESC *descs)
{
    if (!count) return E_INVALIDARG;
    *count = 0;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE gl_device_EnumerateMetaCommandParameters(ID3D12Device9 *iface,
        REFGUID command_id, D3D12_META_COMMAND_PARAMETER_STAGE stage, UINT *total_size,
        UINT *count, D3D12_META_COMMAND_PARAMETER_DESC *descs)
{
    return E_INVALIDARG;
}

static HRESULT STDMETHODCALLTYPE gl_device_CreateMetaCommand(ID3D12Device9 *iface,
        REFGUID command_id, UINT node_mask, const void *data, SIZE_T size,
        REFIID iid, void **meta_command)
{
    if (meta_command) *meta_command = NULL;
    return E_INVALIDARG;
}

static HRESULT STDMETHODCALLTYPE gl_device_CreateStateObject(ID3D12Device9 *iface,
        const D3D12_STATE_OBJECT_DESC *desc, REFIID iid, void **state_object)
{
    if (state_object) *state_object = NULL;
    return DXGI_ERROR_UNSUPPORTED;
}

static void STDMETHODCALLTYPE gl_device_GetRaytracingAccelerationStructurePrebuildInfo(ID3D12Device9 *iface,
        const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS *desc,
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO *info)
{
    WARN("Raytracing acceleration structures are not supported.\n");
    if (info) memset(info, 0, sizeof(*info));
}

static D3D12_DRIVER_MATCHING_IDENTIFIER_STATUS STDMETHODCALLTYPE gl_device_CheckDriverMatchingIdentifier(
        ID3D12Device9 *iface, D3D12_SERIALIZED_DATA_TYPE type,
        const D3D12_SERIALIZED_DATA_DRIVER_MATCHING_IDENTIFIER *identifier)
{
    return D3D12_DRIVER_MATCHING_IDENTIFIER_UNSUPPORTED_TYPE;
}

static HRESULT STDMETHODCALLTYPE gl_device_SetBackgroundProcessingMode(ID3D12Device9 *iface,
        D3D12_BACKGROUND_PROCESSING_MODE mode, D3D12_MEASUREMENTS_ACTION action,
        HANDLE event, BOOL *further_measurements_desired)
{
    if (mode > D3D12_BACKGROUND_PROCESSING_MODE_DISABLE_PROFILING_BY_SYSTEM
            || action > D3D12_MEASUREMENTS_ACTION_DISCARD_PREVIOUS) return E_INVALIDARG;
    if (further_measurements_desired) *further_measurements_desired = FALSE;
    if (event) SetEvent(event);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE gl_device_AddToStateObject(ID3D12Device9 *iface,
        const D3D12_STATE_OBJECT_DESC *addition, ID3D12StateObject *state_object,
        REFIID iid, void **new_state_object)
{
    if (new_state_object) *new_state_object = NULL;
    return DXGI_ERROR_UNSUPPORTED;
}

static HRESULT STDMETHODCALLTYPE gl_device_CreateProtectedResourceSession1(ID3D12Device9 *iface,
        const D3D12_PROTECTED_RESOURCE_SESSION_DESC1 *desc, REFIID iid, void **session)
{
    if (session) *session = NULL;
    return DXGI_ERROR_UNSUPPORTED;
}

static BOOL resource_desc_from_desc1(D3D12_RESOURCE_DESC *dst, const D3D12_RESOURCE_DESC1 *src)
{
    if (!src || src->SamplerFeedbackMipRegion.Width || src->SamplerFeedbackMipRegion.Height
            || src->SamplerFeedbackMipRegion.Depth) return FALSE;
    dst->Dimension = src->Dimension;
    dst->Alignment = src->Alignment;
    dst->Width = src->Width;
    dst->Height = src->Height;
    dst->DepthOrArraySize = src->DepthOrArraySize;
    dst->MipLevels = src->MipLevels;
    dst->Format = src->Format;
    dst->SampleDesc = src->SampleDesc;
    dst->Layout = src->Layout;
    dst->Flags = src->Flags;
    return TRUE;
}

static D3D12_RESOURCE_ALLOCATION_INFO * STDMETHODCALLTYPE gl_device_GetResourceAllocationInfo2(
        ID3D12Device9 *iface, D3D12_RESOURCE_ALLOCATION_INFO *info, UINT visible_mask,
        UINT count, const D3D12_RESOURCE_DESC1 *descs, D3D12_RESOURCE_ALLOCATION_INFO1 *info1)
{
    D3D12_RESOURCE_DESC *converted;
    UINT i;

    info->SizeInBytes = ~(UINT64)0;
    info->Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    if (!count) { info->SizeInBytes = 0; return info; }
    if (!descs || !(converted = calloc(count, sizeof(*converted)))) return info;
    for (i = 0; i < count; ++i)
        if (!resource_desc_from_desc1(&converted[i], &descs[i])) { free(converted); return info; }
    gl_device_GetResourceAllocationInfo1(iface, info, visible_mask, count, converted, info1);
    free(converted);
    return info;
}

static HRESULT STDMETHODCALLTYPE gl_device_CreateCommittedResource2(ID3D12Device9 *iface,
        const D3D12_HEAP_PROPERTIES *properties, D3D12_HEAP_FLAGS flags,
        const D3D12_RESOURCE_DESC1 *desc1, D3D12_RESOURCE_STATES state,
        const D3D12_CLEAR_VALUE *clear_value, ID3D12ProtectedResourceSession *session,
        REFIID iid, void **resource)
{
    D3D12_RESOURCE_DESC desc;
    if (session || !resource_desc_from_desc1(&desc, desc1)) return E_INVALIDARG;
    return gl_device_CreateCommittedResource(iface, properties, flags, &desc, state, clear_value, iid, resource);
}

static HRESULT STDMETHODCALLTYPE gl_device_CreatePlacedResource1(ID3D12Device9 *iface,
        ID3D12Heap *heap, UINT64 offset, const D3D12_RESOURCE_DESC1 *desc1,
        D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE *clear_value,
        REFIID iid, void **resource)
{
    D3D12_RESOURCE_DESC desc;
    if (!resource_desc_from_desc1(&desc, desc1)) return E_INVALIDARG;
    return gl_device_CreatePlacedResource(iface, heap, offset, &desc, state, clear_value, iid, resource);
}

static void STDMETHODCALLTYPE gl_device_CreateSamplerFeedbackUnorderedAccessView(ID3D12Device9 *iface,
        ID3D12Resource *target, ID3D12Resource *feedback, D3D12_CPU_DESCRIPTOR_HANDLE descriptor)
{
    WARN("Sampler feedback is not supported.\n");
}

static void STDMETHODCALLTYPE gl_device_GetCopyableFootprints1(ID3D12Device9 *iface,
        const D3D12_RESOURCE_DESC1 *desc1, UINT first, UINT count, UINT64 base_offset,
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT *layouts, UINT *rows, UINT64 *row_sizes, UINT64 *total)
{
    D3D12_RESOURCE_DESC desc;
    if (!resource_desc_from_desc1(&desc, desc1))
    {
        if (total) *total = ~(UINT64)0;
        return;
    }
    d3d12_gl_footprints(&desc, first, count, base_offset, layouts, rows, row_sizes, total);
}

static HRESULT STDMETHODCALLTYPE gl_device_CreateShaderCacheSession(ID3D12Device9 *iface,
        const D3D12_SHADER_CACHE_SESSION_DESC *desc, REFIID iid, void **session)
{
    return d3d12_gl_cache_session_create(impl_from_ID3D12Device(iface), desc, iid, session);
}

static HRESULT STDMETHODCALLTYPE gl_device_ShaderCacheControl(ID3D12Device9 *iface,
        D3D12_SHADER_CACHE_KIND_FLAGS kinds, D3D12_SHADER_CACHE_CONTROL_FLAGS control)
{
    return d3d12_gl_cache_control(impl_from_ID3D12Device(iface), kinds, control);
}

static HRESULT STDMETHODCALLTYPE gl_device_CreateCommandQueue1(ID3D12Device9 *iface,
        const D3D12_COMMAND_QUEUE_DESC *desc, REFIID creator_id, REFIID iid, void **queue)
{
    return d3d12_gl_queue_create(impl_from_ID3D12Device(iface), desc, iid, queue);
}

static const ID3D12Device9Vtbl gl_device_vtbl =
{
    gl_device_QueryInterface,
    gl_device_AddRef,
    gl_device_Release,
    gl_device_GetPrivateData,
    gl_device_SetPrivateData,
    gl_device_SetPrivateDataInterface,
    gl_device_SetName,
    gl_device_GetNodeCount,
    gl_device_CreateCommandQueue,
    gl_device_CreateCommandAllocator,
    gl_device_CreateGraphicsPipelineState,
    gl_device_CreateComputePipelineState,
    gl_device_CreateCommandList,
    gl_device_CheckFeatureSupport,
    gl_device_CreateDescriptorHeap,
    gl_device_GetDescriptorHandleIncrementSize,
    gl_device_CreateRootSignature,
    gl_device_CreateConstantBufferView,
    gl_device_CreateShaderResourceView,
    gl_device_CreateUnorderedAccessView,
    gl_device_CreateRenderTargetView,
    gl_device_CreateDepthStencilView,
    gl_device_CreateSampler,
    gl_device_CopyDescriptors,
    gl_device_CopyDescriptorsSimple,
    gl_device_GetResourceAllocationInfo,
    gl_device_GetCustomHeapProperties,
    gl_device_CreateCommittedResource,
    gl_device_CreateHeap,
    gl_device_CreatePlacedResource,
    gl_device_CreateReservedResource,
    gl_device_CreateSharedHandle,
    gl_device_OpenSharedHandle,
    gl_device_OpenSharedHandleByName,
    gl_device_MakeResident,
    gl_device_Evict,
    gl_device_CreateFence,
    gl_device_GetDeviceRemovedReason,
    gl_device_GetCopyableFootprints,
    gl_device_CreateQueryHeap,
    gl_device_SetStablePowerState,
    gl_device_CreateCommandSignature,
    gl_device_GetResourceTiling,
    gl_device_GetAdapterLuid,
    gl_device_CreatePipelineLibrary,
    gl_device_SetEventOnMultipleFenceCompletion,
    gl_device_SetResidencyPriority,
    gl_device_CreatePipelineState,
    gl_device_OpenExistingHeapFromAddress,
    gl_device_OpenExistingHeapFromFileMapping,
    gl_device_EnqueueMakeResident,
    gl_device_CreateCommandList1,
    gl_device_CreateProtectedResourceSession,
    gl_device_CreateCommittedResource1,
    gl_device_CreateHeap1,
    gl_device_CreateReservedResource1,
    gl_device_GetResourceAllocationInfo1,
    gl_device_CreateLifetimeTracker,
    gl_device_RemoveDevice,
    gl_device_EnumerateMetaCommands,
    gl_device_EnumerateMetaCommandParameters,
    gl_device_CreateMetaCommand,
    gl_device_CreateStateObject,
    gl_device_GetRaytracingAccelerationStructurePrebuildInfo,
    gl_device_CheckDriverMatchingIdentifier,
    gl_device_SetBackgroundProcessingMode,
    gl_device_AddToStateObject,
    gl_device_CreateProtectedResourceSession1,
    gl_device_GetResourceAllocationInfo2,
    gl_device_CreateCommittedResource2,
    gl_device_CreatePlacedResource1,
    gl_device_CreateSamplerFeedbackUnorderedAccessView,
    gl_device_GetCopyableFootprints1,
    gl_device_CreateShaderCacheSession,
    gl_device_ShaderCacheControl,
    gl_device_CreateCommandQueue1,
};

HRESULT d3d12_gl_device_create(IUnknown *adapter, D3D_FEATURE_LEVEL level, REFIID iid, void **out)
{
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    struct d3d12_gl_device *device;
    IDXGIAdapter *dxgi_adapter = NULL;
    IDXGIDevice *dxgi_device = NULL;
    DXGI_ADAPTER_DESC desc;
    HRESULT hr;

    if (out) *out = NULL;
    /* A level Direct3D 12 doesn't have is invalid; one it has but the device doesn't reach, unsupported. */
    if (level != D3D_FEATURE_LEVEL_11_0 && level != D3D_FEATURE_LEVEL_11_1 && level != D3D_FEATURE_LEVEL_12_0
            && level != D3D_FEATURE_LEVEL_12_1 && level != D3D_FEATURE_LEVEL_12_2) return E_INVALIDARG;
    if (level > D3D_FEATURE_LEVEL_11_1) return DXGI_ERROR_UNSUPPORTED;
    if (adapter && FAILED(hr = IUnknown_QueryInterface(adapter, &IID_IDXGIAdapter, (void **)&dxgi_adapter)))
        return hr;
    if (!(device = calloc(1, sizeof(*device))))
    {
        if (dxgi_adapter) IDXGIAdapter_Release(dxgi_adapter);
        return E_OUTOFMEMORY;
    }
    device->ID3D12Device_iface.lpVtbl = &gl_device_vtbl;
    device->IWineD3D12GLOn12_iface.lpVtbl = &on12_vtbl;
    device->refcount = 1;
    InitializeCriticalSection(&device->mutex);
    hr = D3D11CreateDevice(dxgi_adapter, dxgi_adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE,
            NULL, 0, levels, ARRAY_SIZE(levels), D3D11_SDK_VERSION, &device->d3d11_device,
            NULL, &device->d3d11_context);
    if (dxgi_adapter) IDXGIAdapter_Release(dxgi_adapter);
    if (SUCCEEDED(hr) && ID3D11Device_GetFeatureLevel(device->d3d11_device) < level)
    {
        ID3D11DeviceContext_Release(device->d3d11_context);
        ID3D11Device_Release(device->d3d11_device);
        hr = DXGI_ERROR_UNSUPPORTED;
    }
    if (FAILED(hr))
    {
        DeleteCriticalSection(&device->mutex);
        free(device);
        return hr;
    }
    device->uav_slot_count = ID3D11Device_GetFeatureLevel(device->d3d11_device) >= D3D_FEATURE_LEVEL_11_1
            ? D3D11_1_UAV_SLOT_COUNT : D3D11_PS_CS_UAV_REGISTER_COUNT;
    if (SUCCEEDED(ID3D11Device_QueryInterface(device->d3d11_device, &IID_IWineD3D11Frontend,
            (void **)&device->d3d11_frontend)))
    {
        device->depth_bounds_supported = device->d3d11_frontend->lpVtbl->DepthBoundsSupported(device->d3d11_frontend);
        device->d3d11_frontend->lpVtbl->GetWineD3DDevice(device->d3d11_frontend, &device->wined3d_device,
                &device->wined3d_context);
        d3d12_gl_device_objects_init(device);
        device->uav_shader_stages = device->d3d11_frontend->lpVtbl->UavShaderStages(device->d3d11_frontend);
    }
    else
    {
        WARN("Direct3D 11 has no frontend entry points.\n");
        ID3D11DeviceContext_Release(device->d3d11_context);
        ID3D11Device_Release(device->d3d11_device);
        DeleteCriticalSection(&device->mutex);
        free(device);
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (SUCCEEDED(hr = ID3D11Device_QueryInterface(device->d3d11_device, &IID_IDXGIDevice, (void **)&dxgi_device)))
    {
        hr = IDXGIDevice_GetAdapter(dxgi_device, &dxgi_adapter);
        IDXGIDevice_Release(dxgi_device);
        if (SUCCEEDED(hr))
        {
            hr = IDXGIAdapter_GetDesc(dxgi_adapter, &desc);
            IDXGIAdapter_Release(dxgi_adapter);
            if (SUCCEEDED(hr)) device->adapter_luid = desc.AdapterLuid;
        }
    }
    /* Without an output the call only asks whether the device can be made: S_FALSE, whatever the iid. */
    if (SUCCEEDED(hr) && !out) hr = S_FALSE;
    else if (SUCCEEDED(hr)) hr = ID3D12Device9_QueryInterface(&device->ID3D12Device_iface, iid, out);
    ID3D12Device9_Release(&device->ID3D12Device_iface);
    return hr;
}

