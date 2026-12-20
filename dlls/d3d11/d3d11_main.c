/*
 * Direct3D 11
 *
 * Copyright 2008 Henri Verbeet for CodeWeavers
 * Copyright 2013 Austin English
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
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 *
 */

#define D3D11_INIT_GUID
#include "d3d11_private.h"

WINE_DEFAULT_DEBUG_CHANNEL(d3d11);

const GUID IID_ID3D11On12Device =
        {0x85611e73, 0x70a9, 0x490e, {0x96, 0x14, 0xa9, 0xe3, 0x02, 0x77, 0x79, 0x04}};
const GUID IID_ID3D11On12Device1 =
        {0xbdb64df4, 0xea2f, 0x4c70, {0xb8, 0x61, 0xaa, 0xab, 0x12, 0x58, 0xbb, 0x5d}};
const GUID IID_ID3D11On12Device2 =
        {0xdc90f331, 0x4740, 0x43fa, {0x86, 0x6e, 0x67, 0xf1, 0x2c, 0xb5, 0x82, 0x23}};

static const char *debug_d3d_driver_type(D3D_DRIVER_TYPE driver_type)
{
    switch (driver_type)
    {
#define D3D11_TO_STR(x) case x: return #x
        D3D11_TO_STR(D3D_DRIVER_TYPE_UNKNOWN);
        D3D11_TO_STR(D3D_DRIVER_TYPE_HARDWARE);
        D3D11_TO_STR(D3D_DRIVER_TYPE_REFERENCE);
        D3D11_TO_STR(D3D_DRIVER_TYPE_NULL);
        D3D11_TO_STR(D3D_DRIVER_TYPE_SOFTWARE);
        D3D11_TO_STR(D3D_DRIVER_TYPE_WARP);
#undef D3D11_TO_STR
        default:
            return wine_dbg_sprintf("Unrecognized D3D_DRIVER_TYPE %#x\n", driver_type);
    }
}

static HRESULT WINAPI layer_init(enum dxgi_device_layer_id id, DWORD *count, DWORD *values)
{
    TRACE("id %#x, count %p, values %p\n", id, count, values);

    if (id != DXGI_DEVICE_LAYER_D3D10_DEVICE)
    {
        WARN("Unknown layer id %#x\n", id);
        return E_NOTIMPL;
    }

    return S_OK;
}

static UINT WINAPI layer_get_size(enum dxgi_device_layer_id id, struct layer_get_size_args *args, DWORD unknown0)
{
    TRACE("id %#x, args %p, unknown0 %#lx.\n", id, args, unknown0);

    if (id != DXGI_DEVICE_LAYER_D3D10_DEVICE)
    {
        WARN("Unknown layer id %#x\n", id);
        return 0;
    }

    return sizeof(struct d3d_device);
}

static HRESULT WINAPI layer_create(enum dxgi_device_layer_id id, void **layer_base, DWORD unknown0,
        void *device_object, REFIID riid, void **device_layer)
{
    struct d3d_device *object;

    TRACE("id %#x, layer_base %p, unknown0 %#lx, device_object %p, riid %s, device_layer %p.\n",
            id, layer_base, unknown0, device_object, debugstr_guid(riid), device_layer);

    if (id != DXGI_DEVICE_LAYER_D3D10_DEVICE)
    {
        WARN("Unknown layer id %#x\n", id);
        *device_layer = NULL;
        return E_NOTIMPL;
    }

    object = *layer_base;
    d3d_device_init(object, device_object);
    *device_layer = &object->IUnknown_inner;

    TRACE("Created d3d10 device at %p\n", object);

    return S_OK;
}

HRESULT WINAPI D3D11CoreRegisterLayers(void)
{
    static const struct dxgi_device_layer layers[] =
    {
        {DXGI_DEVICE_LAYER_D3D10_DEVICE, layer_init, layer_get_size, layer_create},
    };

    DXGID3D10RegisterLayers(layers, ARRAY_SIZE(layers));

    return S_OK;
}

HRESULT WINAPI D3D11CoreCreateDevice(IDXGIFactory *factory, IDXGIAdapter *adapter, UINT flags,
        const D3D_FEATURE_LEVEL *feature_levels, UINT levels, ID3D11Device **device)
{
    struct d3d_device *d3d_device;
    IUnknown *dxgi_device;
    HMODULE d3d11;
    HRESULT hr;

    TRACE("factory %p, adapter %p, flags %#x, feature_levels %p, levels %u, device %p.\n",
            factory, adapter, flags, feature_levels, levels, device);

    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
            | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (const WCHAR *)D3D11CoreCreateDevice, &d3d11);
    hr = DXGID3D10CreateDevice(d3d11, factory, adapter, flags, feature_levels, levels, (void **)&dxgi_device);
    if (FAILED(hr))
    {
        WARN("Failed to create device, returning %#lx.\n", hr);
        return hr;
    }

    hr = IUnknown_QueryInterface(dxgi_device, &IID_ID3D11Device, (void **)device);
    IUnknown_Release(dxgi_device);
    if (FAILED(hr))
    {
        ERR("Failed to query ID3D11Device interface, returning E_FAIL.\n");
        return E_FAIL;
    }

    if (!(d3d_device = impl_from_ID3D11Device(*device)))
    {
        ERR("Failed to retrieve device impl, returning E_FAIL.\n");
        return E_FAIL;
    }
    d3d_device->d3d11_only = TRUE;

    return S_OK;
}

static HRESULT d3d11_create_device(IDXGIAdapter *adapter, D3D_DRIVER_TYPE driver_type, HMODULE swrast, UINT flags,
        const D3D_FEATURE_LEVEL *feature_levels, UINT levels, UINT sdk_version, ID3D11Device **device_out,
        D3D_FEATURE_LEVEL *obtained_feature_level, ID3D11DeviceContext **immediate_context)
{
    static const D3D_FEATURE_LEVEL default_feature_levels[] =
    {
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0,
        D3D_FEATURE_LEVEL_9_3,
        D3D_FEATURE_LEVEL_9_2,
        D3D_FEATURE_LEVEL_9_1,
    };
    IDXGIFactory *factory;
    ID3D11Device *device;
    HRESULT hr;

    TRACE("adapter %p, driver_type %s, swrast %p, flags %#x, feature_levels %p, levels %u, sdk_version %u, "
            "device %p, obtained_feature_level %p, immediate_context %p.\n",
            adapter, debug_d3d_driver_type(driver_type), swrast, flags, feature_levels, levels, sdk_version,
            device_out, obtained_feature_level, immediate_context);

    if (device_out)
        *device_out = NULL;
    if (obtained_feature_level)
        *obtained_feature_level = 0;
    if (immediate_context)
        *immediate_context = NULL;

    /* WINESKIN: see wined3d_api_enabled() */
    if ((adapter || driver_type == D3D_DRIVER_TYPE_HARDWARE) && !wined3d_api_enabled(WINED3D_API_DIRECTX11))
    {
        WARN("Direct3D 11 is off, returning DXGI_ERROR_UNSUPPORTED.\n");
        return DXGI_ERROR_UNSUPPORTED;
    }

    if (adapter)
    {
        hr = IDXGIAdapter_GetParent(adapter, &IID_IDXGIFactory, (void **)&factory);
        if (FAILED(hr))
        {
            WARN("Failed to get dxgi factory, returning %#lx.\n", hr);
            return hr;
        }
        IDXGIAdapter_AddRef(adapter);
    }
    else
    {
        /* Windows allows device creation to succeed in this case even if the
         * chosen device lacks video support. See also dxgi_device_init(). */
        if (driver_type == D3D_DRIVER_TYPE_HARDWARE)
            flags &= ~D3D11_CREATE_DEVICE_VIDEO_SUPPORT;

        hr = CreateDXGIFactory1(&IID_IDXGIFactory, (void **)&factory);
        if (FAILED(hr))
        {
            WARN("Failed to create dxgi factory, returning %#lx.\n", hr);
            return hr;
        }

        switch(driver_type)
        {
            case D3D_DRIVER_TYPE_WARP:
                FIXME("WARP driver not implemented, falling back to hardware.\n");
            case D3D_DRIVER_TYPE_HARDWARE:
            {
                hr = IDXGIFactory_EnumAdapters(factory, 0, &adapter);
                if (FAILED(hr))
                {
                    WARN("No adapters found, returning %#lx.\n", hr);
                    IDXGIFactory_Release(factory);
                    return hr;
                }
                break;
            }

            case D3D_DRIVER_TYPE_NULL:
                FIXME("NULL device not implemented, falling back to refrast.\n");
                /* fall through, for now */
            case D3D_DRIVER_TYPE_REFERENCE:
            {
                HMODULE refrast = LoadLibraryA("d3d11ref.dll");
                if (!refrast)
                {
                    WARN("Failed to load refrast, returning E_FAIL.\n");
                    IDXGIFactory_Release(factory);
                    return E_FAIL;
                }
                hr = IDXGIFactory_CreateSoftwareAdapter(factory, refrast, &adapter);
                FreeLibrary(refrast);
                if (FAILED(hr))
                {
                    WARN("Failed to create a software adapter, returning %#lx.\n", hr);
                    IDXGIFactory_Release(factory);
                    return hr;
                }
                break;
            }

            case D3D_DRIVER_TYPE_SOFTWARE:
            {
                if (!swrast)
                {
                    WARN("Software device requested, but NULL swrast passed, returning E_FAIL.\n");
                    IDXGIFactory_Release(factory);
                    return E_FAIL;
                }
                hr = IDXGIFactory_CreateSoftwareAdapter(factory, swrast, &adapter);
                if (FAILED(hr))
                {
                    WARN("Failed to create a software adapter, returning %#lx.\n", hr);
                    IDXGIFactory_Release(factory);
                    return hr;
                }
                break;
            }

            default:
                FIXME("Unhandled driver type %#x.\n", driver_type);
                IDXGIFactory_Release(factory);
                return E_FAIL;
        }
    }

    if (!feature_levels)
    {
        feature_levels = default_feature_levels;
        levels = ARRAY_SIZE(default_feature_levels);
    }
    hr = D3D11CoreCreateDevice(factory, adapter, flags, feature_levels, levels, &device);
    IDXGIAdapter_Release(adapter);
    IDXGIFactory_Release(factory);
    if (FAILED(hr))
    {
        WARN("Failed to create a device, returning %#lx.\n", hr);
        return hr;
    }

    TRACE("Created ID3D11Device %p.\n", device);

    if (obtained_feature_level)
        *obtained_feature_level = ID3D11Device_GetFeatureLevel(device);

    if (immediate_context)
        ID3D11Device_GetImmediateContext(device, immediate_context);

    if (device_out)
        *device_out = device;
    else
        ID3D11Device_Release(device);

    return (device_out || immediate_context) ? S_OK : S_FALSE;
}

HRESULT WINAPI D3D11CreateDevice(IDXGIAdapter *adapter, D3D_DRIVER_TYPE driver_type, HMODULE swrast, UINT flags,
        const D3D_FEATURE_LEVEL *feature_levels, UINT levels, UINT sdk_version, ID3D11Device **device_out,
        D3D_FEATURE_LEVEL *obtained_feature_level, ID3D11DeviceContext **immediate_context)
{
    return d3d11_create_device(adapter, driver_type, swrast, flags, feature_levels,
            levels, sdk_version, device_out, obtained_feature_level, immediate_context);
}

HRESULT WINAPI D3D11CreateDeviceAndSwapChain(IDXGIAdapter *adapter, D3D_DRIVER_TYPE driver_type,
        HMODULE swrast, UINT flags, const D3D_FEATURE_LEVEL *feature_levels, UINT levels,
        UINT sdk_version, const DXGI_SWAP_CHAIN_DESC *swapchain_desc, IDXGISwapChain **swapchain,
        ID3D11Device **device_out, D3D_FEATURE_LEVEL *obtained_feature_level, ID3D11DeviceContext **immediate_context)
{
    DXGI_SWAP_CHAIN_DESC desc;
    IDXGIDevice *dxgi_device;
    IDXGIFactory *factory;
    ID3D11Device *device;
    HRESULT hr;

    TRACE("adapter %p, driver_type %s, swrast %p, flags %#x, feature_levels %p, levels %u, sdk_version %u, "
            "swapchain_desc %p, swapchain %p, device %p, obtained_feature_level %p, immediate_context %p.\n",
            adapter, debug_d3d_driver_type(driver_type), swrast, flags, feature_levels, levels, sdk_version,
            swapchain_desc, swapchain, device_out, obtained_feature_level, immediate_context);

    if (swapchain)
        *swapchain = NULL;
    if (device_out)
        *device_out = NULL;

    /* Avoid forwarding to D3D11CreateDevice(), since it breaks applications
     * hooking these entry-points. */
    if (FAILED(hr = d3d11_create_device(adapter, driver_type, swrast, flags, feature_levels,
            levels, sdk_version, &device, obtained_feature_level, immediate_context)))
    {
        WARN("Failed to create a device, returning %#lx.\n", hr);
        return hr;
    }

    if (swapchain)
    {
        if (FAILED(hr = ID3D11Device_QueryInterface(device, &IID_IDXGIDevice, (void **)&dxgi_device)))
        {
            ERR("Failed to get a dxgi device from the d3d11 device, returning %#lx.\n", hr);
            goto cleanup;
        }

        hr = IDXGIDevice_GetAdapter(dxgi_device, &adapter);
        IDXGIDevice_Release(dxgi_device);
        if (FAILED(hr))
        {
            ERR("Failed to get the device adapter, returning %#lx.\n", hr);
            goto cleanup;
        }

        hr = IDXGIAdapter_GetParent(adapter, &IID_IDXGIFactory, (void **)&factory);
        IDXGIAdapter_Release(adapter);
        if (FAILED(hr))
        {
            ERR("Failed to get the adapter factory, returning %#lx.\n", hr);
            goto cleanup;
        }

        desc = *swapchain_desc;
        hr = IDXGIFactory_CreateSwapChain(factory, (IUnknown *)device, &desc, swapchain);
        IDXGIFactory_Release(factory);
        if (FAILED(hr))
        {
            WARN("Failed to create a swapchain, returning %#lx.\n", hr);
            goto cleanup;
        }

        TRACE("Created IDXGISwapChain %p.\n", *swapchain);
    }

    if (device_out)
        *device_out = device;
    else
        ID3D11Device_Release(device);

    return (swapchain || device_out || immediate_context) ? S_OK : S_FALSE;

cleanup:
    ID3D11Device_Release(device);
    if (obtained_feature_level)
        *obtained_feature_level = 0;
    if (immediate_context)
    {
        ID3D11DeviceContext_Release(*immediate_context);
        *immediate_context = NULL;
    }

    return hr;
}

static HRESULT WINAPI on12_layer_create(enum dxgi_device_layer_id id, void **layer_base, DWORD unknown0,
        void *device_object, REFIID riid, void **device_layer)
{
    HRESULT hr;

    if (SUCCEEDED(hr = layer_create(id, layer_base, unknown0, device_object, riid, device_layer)))
        ((struct d3d_device *)*layer_base)->on12 = TRUE;
    return hr;
}

/* A Direct3D 11 device on the wined3d device of "owner", the Direct3D 12 frontend's DXGI device, with an immediate
 * context of its own (d3d_device_init_on12()). */
static HRESULT on12_device_create(IWineDXGIDeviceFactory *factory, IUnknown *owner, D3D_FEATURE_LEVEL feature_level,
        IUnknown **device)
{
    static const struct dxgi_device_layer layer =
            {DXGI_DEVICE_LAYER_D3D10_DEVICE, layer_init, layer_get_size, on12_layer_create};
    ID3D11Device *d3d11_device;
    struct d3d_device *impl;
    HRESULT hr;

    if (FAILED(hr = factory->lpVtbl->CreateDevice(factory, &layer, 0, NULL, 0, owner, device)))
        return hr;
    if (FAILED(hr = IUnknown_QueryInterface(*device, &IID_ID3D11Device, (void **)&d3d11_device)))
    {
        IUnknown_Release(*device);
        *device = NULL;
        return hr;
    }
    impl = impl_from_ID3D11Device(d3d11_device);
    ID3D11Device_Release(d3d11_device);
    impl->d3d11_only = TRUE;
    if (FAILED(hr = d3d_device_init_on12(impl, feature_level)))
    {
        WARN("Failed to give the device its context, hr %#lx.\n", hr);
        IUnknown_Release(*device);
        *device = NULL;
    }
    return hr;
}

/* D3D11On12 over the Direct3D 12 GL frontend: each call makes a Direct3D 11 device, on the wined3d device the frontend
 * replays its queues on, so that all share every resource. A device has a context and state of its own, refers to the
 * Direct3D 12 device and to the queues given here, and the frontend keeps its work in order with theirs. */
HRESULT WINAPI D3D11On12CreateDevice(IUnknown *device, UINT flags,
        const D3D_FEATURE_LEVEL *feature_levels, UINT feature_level_count,
        IUnknown * const *queues, UINT queue_count, UINT node_mask,
        ID3D11Device **d3d11_device, ID3D11DeviceContext **d3d11_immediate_context,
        D3D_FEATURE_LEVEL *obtained_feature_level)
{
    static const UINT known_flags = D3D11_CREATE_DEVICE_SINGLETHREADED | D3D11_CREATE_DEVICE_DEBUG
            | D3D11_CREATE_DEVICE_PREVENT_INTERNAL_THREADING_OPTIMIZATIONS | D3D11_CREATE_DEVICE_BGRA_SUPPORT
            | D3D11_CREATE_DEVICE_DEBUGGABLE | D3D11_CREATE_DEVICE_PREVENT_ALTERING_LAYER_SETTINGS_FROM_REGISTRY
            | D3D11_CREATE_DEVICE_DISABLE_GPU_TIMEOUT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    static const D3D_FEATURE_LEVEL d3d12_levels[] =
    {
        D3D_FEATURE_LEVEL_12_2, D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_0, D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0, D3D_FEATURE_LEVEL_9_3,
        D3D_FEATURE_LEVEL_9_2, D3D_FEATURE_LEVEL_9_1,
    };
    D3D12_FEATURE_DATA_FEATURE_LEVELS levels = {ARRAY_SIZE(d3d12_levels), d3d12_levels};
    D3D_FEATURE_LEVEL selected_level = 0;
    ID3D12CommandQueue **command_queues;
    ID3D11Device *native_device;
    IWineD3D12GLOn12 *bridge;
    struct d3d_device *impl;
    ID3D12Device *d3d12;
    UINT i;
    HRESULT hr;

    TRACE("device %p, flags %#x, feature_levels %p, feature_level_count %u, "
            "queues %p, queue_count %u, node_mask 0x%08x, "
            "d3d11_device %p, d3d11_immediate_context %p, obtained_feature_level %p.\n",
            device, flags, feature_levels, feature_level_count, queues, queue_count,
            node_mask, d3d11_device, d3d11_immediate_context, obtained_feature_level);
    if (d3d11_device) *d3d11_device = NULL;
    if (d3d11_immediate_context) *d3d11_immediate_context = NULL;
    if (obtained_feature_level) *obtained_feature_level = 0;
    if (!device || !queues || !queue_count || node_mask > 1 || (flags & ~known_flags)
            || (feature_level_count && !feature_levels)) return E_INVALIDARG;
    for (i = 0; i < queue_count; ++i) if (!queues[i]) return E_INVALIDARG;
    /* WINESKIN: see wined3d_api_enabled() */
    if (!wined3d_api_enabled(WINED3D_API_DIRECTX11))
    {
        WARN("Direct3D 11 is off, returning DXGI_ERROR_UNSUPPORTED.\n");
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (flags & (D3D11_CREATE_DEVICE_DEBUG | D3D11_CREATE_DEVICE_VIDEO_SUPPORT))
        FIXME("Ignoring flags %#x.\n", flags & (D3D11_CREATE_DEVICE_DEBUG | D3D11_CREATE_DEVICE_VIDEO_SUPPORT));
    if (FAILED(IUnknown_QueryInterface(device, &IID_ID3D12Device, (void **)&d3d12)))
        return E_INVALIDARG;
    if (FAILED(IUnknown_QueryInterface(device, &IID_IWineD3D12GLOn12, (void **)&bridge)))
    {
        FIXME("D3D11On12 is implemented only over the Direct3D 12 GL frontend.\n");
        ID3D12Device_Release(d3d12);
        return E_NOTIMPL;
    }

    /* The first requested level the Direct3D 12 device has, or the device's own. */
    hr = ID3D12Device_CheckFeatureSupport(d3d12, D3D12_FEATURE_FEATURE_LEVELS, &levels, sizeof(levels));
    if (FAILED(hr) || !levels.MaxSupportedFeatureLevel)
    {
        bridge->lpVtbl->Release(bridge);
        ID3D12Device_Release(d3d12);
        return FAILED(hr) ? hr : E_FAIL;
    }
    if (!feature_level_count) selected_level = levels.MaxSupportedFeatureLevel;
    for (i = 0; i < feature_level_count && !selected_level; ++i)
        if (feature_levels[i] <= levels.MaxSupportedFeatureLevel) selected_level = feature_levels[i];
    if (!selected_level)
    {
        WARN("None of the requested feature levels is supported.\n");
        bridge->lpVtbl->Release(bridge);
        ID3D12Device_Release(d3d12);
        return E_INVALIDARG;
    }

    if (!(command_queues = calloc(queue_count, sizeof(*command_queues))))
    {
        bridge->lpVtbl->Release(bridge);
        ID3D12Device_Release(d3d12);
        return E_OUTOFMEMORY;
    }
    hr = bridge->lpVtbl->Attach(bridge, queues, queue_count, selected_level, on12_device_create, &native_device);
    bridge->lpVtbl->Release(bridge);
    if (FAILED(hr))
    {
        free(command_queues);
        ID3D12Device_Release(d3d12);
        return hr;
    }
    /* Attach() checked the queues. */
    for (i = 0; i < queue_count; ++i)
        IUnknown_QueryInterface(queues[i], &IID_ID3D12CommandQueue, (void **)&command_queues[i]);
    impl = impl_from_ID3D11Device(native_device);
    impl->d3d12_queues = command_queues;
    impl->d3d12_queue_count = queue_count;
    impl->d3d12_device = d3d12;
    if (selected_level != ID3D11Device_GetFeatureLevel(native_device))
        FIXME("Feature level %#x; the device validates at %#x.\n", selected_level,
                ID3D11Device_GetFeatureLevel(native_device));
    if (d3d11_immediate_context)
        ID3D11Device_GetImmediateContext(native_device, d3d11_immediate_context);
    if (obtained_feature_level) *obtained_feature_level = selected_level;
    if (d3d11_device) *d3d11_device = native_device;
    else ID3D11Device_Release(native_device);
    return S_OK;
}
