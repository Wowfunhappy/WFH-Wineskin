/*
 * Experimental D3D12 presentation over WineD3D's OpenGL backend.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */
#include "gl_private.h"
#include "dxgi1_4.h"
#include "wine/debug.h"
#include <stdlib.h>

WINE_DEFAULT_DEBUG_CHANNEL(d3d12);
WINE_DECLARE_DEBUG_CHANNEL(d3d12_cmd);

struct gl_swapchain
{
    IDXGISwapChain3 iface;
    LONG refcount;
    struct d3d12_gl_device *device;
    ID3D12CommandQueue *queue;
    IDXGISwapChain3 *native;
    ID3D12Resource *buffers[3];
    DXGI_SWAP_CHAIN_DESC1 desc;
    UINT current;
};
static const IDXGISwapChain3Vtbl swapchain_vtbl;

static HRESULT swapchain_present(struct gl_swapchain *chain, UINT interval, UINT flags)
{
    ID3D11Texture2D *src = NULL, *dst = NULL;
    LONGLONG present_start;
    HRESULT hr;
    BOOL fullscreen;
    TRACE("chain %p, interval %u, flags %#x.\n", chain, interval, flags);
    TRACE_(d3d12_cmd)("present.\n");
    d3d12_gl_target_dump_present();
    if (interval > 4) return DXGI_ERROR_INVALID_CALL;
    /* Allowing tearing is permission to present without synchronization, not
     * a guarantee about the window server's scanout. DO_NOT_WAIT is separate. */
    if (flags & ~(DXGI_PRESENT_TEST | DXGI_PRESENT_ALLOW_TEARING)) return DXGI_ERROR_UNSUPPORTED;
    if (flags & DXGI_PRESENT_ALLOW_TEARING)
    {
        if (interval || !(chain->desc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING)) return DXGI_ERROR_INVALID_CALL;
        if (FAILED(hr = IDXGISwapChain3_GetFullscreenState(chain->native, &fullscreen, NULL))) return hr;
        if (fullscreen) return DXGI_ERROR_INVALID_CALL;
    }
    EnterCriticalSection(&chain->device->mutex);
    hr = InterlockedCompareExchange(&chain->device->removed_reason, S_OK, S_OK);
    if (FAILED(hr)) goto done;
    if (!(flags & DXGI_PRESENT_TEST))
    {
        if (FAILED(hr = d3d12_gl_texture_acquire(chain->device, chain->buffers[chain->current], &src))) goto done;
        if (FAILED(hr = IDXGISwapChain3_GetBuffer(chain->native, 0, &IID_ID3D11Texture2D, (void **)&dst))) goto done;
        ID3D11DeviceContext_CopyResource(chain->device->d3d11_context, (ID3D11Resource *)dst, (ID3D11Resource *)src);
        if (FAILED(hr = ID3D11Device_GetDeviceRemovedReason(chain->device->d3d11_device)))
        {
            d3d12_gl_device_mark_removed(chain->device, hr);
            goto done;
        }
    }
    present_start = d3d12_gl_perf_ticks();
    hr = IDXGISwapChain3_Present(chain->native, interval, flags);
    if (!(flags & DXGI_PRESENT_TEST)) d3d12_gl_perf_present(chain->device, d3d12_gl_perf_ticks() - present_start);
    if (hr == S_OK && !(flags & DXGI_PRESENT_TEST))
        chain->current = (chain->current + 1) % chain->desc.BufferCount;
    else if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_DEVICE_HUNG)
        d3d12_gl_device_mark_removed(chain->device, hr);
done:
    if (dst) ID3D11Texture2D_Release(dst);
    if (src) ID3D11Texture2D_Release(src);
    LeaveCriticalSection(&chain->device->mutex);
    return hr;
}

static HRESULT STDMETHODCALLTYPE swapchain_QueryInterface(IDXGISwapChain3 *This,
        REFIID riid,
        void **ppvObject)
{
    if (!ppvObject) return E_POINTER;
    *ppvObject = NULL;
    if (!IsEqualGUID(riid, &IID_IUnknown) && !IsEqualGUID(riid, &IID_IDXGIObject)
            && !IsEqualGUID(riid, &IID_IDXGIDeviceSubObject) && !IsEqualGUID(riid, &IID_IDXGISwapChain)
            && !IsEqualGUID(riid, &IID_IDXGISwapChain1) && !IsEqualGUID(riid, &IID_IDXGISwapChain2)
            && !IsEqualGUID(riid, &IID_IDXGISwapChain3)) return E_NOINTERFACE;
    *ppvObject = This;
    IDXGISwapChain3_AddRef(This);
    return S_OK;
}

static ULONG STDMETHODCALLTYPE swapchain_AddRef(IDXGISwapChain3 *This)
{
    struct gl_swapchain *chain = (struct gl_swapchain *)This;
    return InterlockedIncrement(&chain->refcount);
}

static ULONG STDMETHODCALLTYPE swapchain_Release(IDXGISwapChain3 *This)
{
    struct gl_swapchain *chain = (struct gl_swapchain *)This;
    ULONG refcount = InterlockedDecrement(&chain->refcount);
    UINT i;
    if (!refcount)
    {
        for (i = 0; i < ARRAY_SIZE(chain->buffers); ++i)
            if (chain->buffers[i]) ID3D12Resource_Release(chain->buffers[i]);
        if (chain->native) IDXGISwapChain3_Release(chain->native);
        ID3D12CommandQueue_Release(chain->queue);
        ID3D12Device2_Release(&chain->device->ID3D12Device_iface);
        free(chain);
    }
    return refcount;
}

static HRESULT STDMETHODCALLTYPE swapchain_SetPrivateData(IDXGISwapChain3 *This,
        REFGUID guid,
        UINT data_size,
        const void *data)
{
    struct gl_swapchain *chain = (struct gl_swapchain *)This;
    return IDXGISwapChain3_SetPrivateData(chain->native, guid, data_size, data);
}

static HRESULT STDMETHODCALLTYPE swapchain_SetPrivateDataInterface(IDXGISwapChain3 *This,
        REFGUID guid,
        const IUnknown *object)
{
    struct gl_swapchain *chain = (struct gl_swapchain *)This;
    return IDXGISwapChain3_SetPrivateDataInterface(chain->native, guid, object);
}

static HRESULT STDMETHODCALLTYPE swapchain_GetPrivateData(IDXGISwapChain3 *This,
        REFGUID guid,
        UINT *data_size,
        void *data)
{
    struct gl_swapchain *chain = (struct gl_swapchain *)This;
    return IDXGISwapChain3_GetPrivateData(chain->native, guid, data_size, data);
}

static HRESULT STDMETHODCALLTYPE swapchain_GetParent(IDXGISwapChain3 *This,
        REFIID riid,
        void **parent)
{
    struct gl_swapchain *chain = (struct gl_swapchain *)This;
    return IDXGISwapChain3_GetParent(chain->native, riid, parent);
}

static HRESULT STDMETHODCALLTYPE swapchain_GetDevice(IDXGISwapChain3 *This,
        REFIID riid,
        void **device)
{
    struct gl_swapchain *chain = (struct gl_swapchain *)This;
    return ID3D12Device2_QueryInterface(&chain->device->ID3D12Device_iface, riid, device);
}

static HRESULT STDMETHODCALLTYPE swapchain_Present(IDXGISwapChain3 *This,
        UINT sync_interval,
        UINT flags)
{
    struct gl_swapchain *chain = (struct gl_swapchain *)This;
    return swapchain_present(chain, sync_interval, flags);
}

static HRESULT STDMETHODCALLTYPE swapchain_GetBuffer(IDXGISwapChain3 *This,
        UINT buffer_idx,
        REFIID riid,
        void **surface)
{
    struct gl_swapchain *chain = (struct gl_swapchain *)This;
    if (!surface) return E_POINTER;
    *surface = NULL;
    if (buffer_idx >= chain->desc.BufferCount) return DXGI_ERROR_INVALID_CALL;
    return ID3D12Resource_QueryInterface(chain->buffers[buffer_idx], riid, surface);
}

static HRESULT STDMETHODCALLTYPE swapchain_SetFullscreenState(IDXGISwapChain3 *This,
        BOOL fullscreen,
        IDXGIOutput *target)
{
    struct gl_swapchain *chain = (struct gl_swapchain *)This;
    if (fullscreen) return DXGI_ERROR_UNSUPPORTED;
    if (target) return DXGI_ERROR_INVALID_CALL;
    return IDXGISwapChain3_SetFullscreenState(chain->native, FALSE, NULL);
}

static HRESULT STDMETHODCALLTYPE swapchain_GetFullscreenState(IDXGISwapChain3 *This,
        BOOL *fullscreen,
        IDXGIOutput **target)
{
    struct gl_swapchain *chain = (struct gl_swapchain *)This;
    return IDXGISwapChain3_GetFullscreenState(chain->native, fullscreen, target);
}

static HRESULT STDMETHODCALLTYPE swapchain_GetDesc(IDXGISwapChain3 *This,
        DXGI_SWAP_CHAIN_DESC *desc)
{
    struct gl_swapchain *chain = (struct gl_swapchain *)This;
    HRESULT hr;
    if (!desc) return E_POINTER;
    hr = IDXGISwapChain3_GetDesc(chain->native, desc);
    if (SUCCEEDED(hr)) desc->Flags = chain->desc.Flags;
    return hr;
}

static HRESULT STDMETHODCALLTYPE swapchain_ResizeBuffers(IDXGISwapChain3 *This,
        UINT buffer_count,
        UINT width,
        UINT height,
        DXGI_FORMAT format,
        UINT flags)
{
    /* RTV command snapshots and descriptor views need explicit use accounting
     * before backbuffers can be replaced safely. */
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE swapchain_ResizeTarget(IDXGISwapChain3 *This,
        const DXGI_MODE_DESC *target_mode_desc)
{
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE swapchain_GetContainingOutput(IDXGISwapChain3 *This,
        IDXGIOutput **output)
{
    struct gl_swapchain *chain = (struct gl_swapchain *)This;
    return IDXGISwapChain3_GetContainingOutput(chain->native, output);
}

static HRESULT STDMETHODCALLTYPE swapchain_GetFrameStatistics(IDXGISwapChain3 *This,
        DXGI_FRAME_STATISTICS *stats)
{
    struct gl_swapchain *chain = (struct gl_swapchain *)This;
    return IDXGISwapChain3_GetFrameStatistics(chain->native, stats);
}

static HRESULT STDMETHODCALLTYPE swapchain_GetLastPresentCount(IDXGISwapChain3 *This,
        UINT *last_present_count)
{
    struct gl_swapchain *chain = (struct gl_swapchain *)This;
    return IDXGISwapChain3_GetLastPresentCount(chain->native, last_present_count);
}

static HRESULT STDMETHODCALLTYPE swapchain_GetDesc1(IDXGISwapChain3 *This,
        DXGI_SWAP_CHAIN_DESC1 *pDesc)
{
    struct gl_swapchain *chain = (struct gl_swapchain *)This;
    if (!pDesc) return E_POINTER;
    *pDesc = chain->desc;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE swapchain_GetFullscreenDesc(IDXGISwapChain3 *This,
        DXGI_SWAP_CHAIN_FULLSCREEN_DESC *pDesc)
{
    struct gl_swapchain *chain = (struct gl_swapchain *)This;
    return IDXGISwapChain3_GetFullscreenDesc(chain->native, pDesc);
}

static HRESULT STDMETHODCALLTYPE swapchain_GetHwnd(IDXGISwapChain3 *This,
        HWND *pHwnd)
{
    struct gl_swapchain *chain = (struct gl_swapchain *)This;
    return IDXGISwapChain3_GetHwnd(chain->native, pHwnd);
}

static HRESULT STDMETHODCALLTYPE swapchain_GetCoreWindow(IDXGISwapChain3 *This,
        REFIID refiid,
        void **ppUnk)
{
    if (!ppUnk) return E_POINTER;
    *ppUnk = NULL;
    return DXGI_ERROR_INVALID_CALL;
}

static HRESULT STDMETHODCALLTYPE swapchain_Present1(IDXGISwapChain3 *This,
        UINT SyncInterval,
        UINT PresentFlags,
        const DXGI_PRESENT_PARAMETERS *pPresentParameters)
{
    struct gl_swapchain *chain = (struct gl_swapchain *)This;
    if (pPresentParameters && (pPresentParameters->DirtyRectsCount
            || pPresentParameters->pScrollRect || pPresentParameters->pScrollOffset)) return DXGI_ERROR_UNSUPPORTED;
    return swapchain_present(chain, SyncInterval, PresentFlags);
}

static BOOL STDMETHODCALLTYPE swapchain_IsTemporaryMonoSupported(IDXGISwapChain3 *This)
{
    struct gl_swapchain *chain = (struct gl_swapchain *)This;
    return IDXGISwapChain3_IsTemporaryMonoSupported(chain->native);
}

static HRESULT STDMETHODCALLTYPE swapchain_GetRestrictToOutput(IDXGISwapChain3 *This,
        IDXGIOutput **ppRestrictToOutput)
{
    struct gl_swapchain *chain = (struct gl_swapchain *)This;
    return IDXGISwapChain3_GetRestrictToOutput(chain->native, ppRestrictToOutput);
}

static HRESULT STDMETHODCALLTYPE swapchain_SetBackgroundColor(IDXGISwapChain3 *This,
        const DXGI_RGBA *pColor)
{
    struct gl_swapchain *chain = (struct gl_swapchain *)This;
    return IDXGISwapChain3_SetBackgroundColor(chain->native, pColor);
}

static HRESULT STDMETHODCALLTYPE swapchain_GetBackgroundColor(IDXGISwapChain3 *This,
        DXGI_RGBA *pColor)
{
    struct gl_swapchain *chain = (struct gl_swapchain *)This;
    return IDXGISwapChain3_GetBackgroundColor(chain->native, pColor);
}

static HRESULT STDMETHODCALLTYPE swapchain_SetRotation(IDXGISwapChain3 *This,
        DXGI_MODE_ROTATION Rotation)
{
    return Rotation == DXGI_MODE_ROTATION_IDENTITY ? S_OK : DXGI_ERROR_UNSUPPORTED;
}

static HRESULT STDMETHODCALLTYPE swapchain_GetRotation(IDXGISwapChain3 *This,
        DXGI_MODE_ROTATION *pRotation)
{
    if (!pRotation) return E_POINTER;
    *pRotation = DXGI_MODE_ROTATION_IDENTITY;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE swapchain_SetSourceSize(IDXGISwapChain3 *This,
        UINT width,
        UINT height)
{
    struct gl_swapchain *chain = (struct gl_swapchain *)This;
    return width == chain->desc.Width && height == chain->desc.Height ? S_OK : DXGI_ERROR_UNSUPPORTED;
}

static HRESULT STDMETHODCALLTYPE swapchain_GetSourceSize(IDXGISwapChain3 *This,
        UINT *width,
        UINT *height)
{
    struct gl_swapchain *chain = (struct gl_swapchain *)This;
    if (!width || !height) return E_POINTER;
    *width = chain->desc.Width;
    *height = chain->desc.Height;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE swapchain_SetMaximumFrameLatency(IDXGISwapChain3 *This,
        UINT max_latency)
{
    struct gl_swapchain *chain = (struct gl_swapchain *)This;
    return IDXGISwapChain3_SetMaximumFrameLatency(chain->native, max_latency);
}

static HRESULT STDMETHODCALLTYPE swapchain_GetMaximumFrameLatency(IDXGISwapChain3 *This,
        UINT *max_latency)
{
    struct gl_swapchain *chain = (struct gl_swapchain *)This;
    return IDXGISwapChain3_GetMaximumFrameLatency(chain->native, max_latency);
}

static HANDLE STDMETHODCALLTYPE swapchain_GetFrameLatencyWaitableObject(IDXGISwapChain3 *This)
{
    struct gl_swapchain *chain = (struct gl_swapchain *)This;
    return IDXGISwapChain3_GetFrameLatencyWaitableObject(chain->native);
}

static HRESULT STDMETHODCALLTYPE swapchain_SetMatrixTransform(IDXGISwapChain3 *This,
        const DXGI_MATRIX_3X2_F *matrix)
{
    struct gl_swapchain *chain = (struct gl_swapchain *)This;
    return IDXGISwapChain3_SetMatrixTransform(chain->native, matrix);
}

static HRESULT STDMETHODCALLTYPE swapchain_GetMatrixTransform(IDXGISwapChain3 *This,
        DXGI_MATRIX_3X2_F *matrix)
{
    struct gl_swapchain *chain = (struct gl_swapchain *)This;
    return IDXGISwapChain3_GetMatrixTransform(chain->native, matrix);
}

static UINT STDMETHODCALLTYPE swapchain_GetCurrentBackBufferIndex(IDXGISwapChain3 *This)
{
    struct gl_swapchain *chain = (struct gl_swapchain *)This;
    UINT index;
    EnterCriticalSection(&chain->device->mutex);
    index = chain->current;
    LeaveCriticalSection(&chain->device->mutex);
    return index;
}

static HRESULT STDMETHODCALLTYPE swapchain_CheckColorSpaceSupport(IDXGISwapChain3 *This,
        DXGI_COLOR_SPACE_TYPE colour_space,
        UINT *colour_space_support)
{
    if (!colour_space_support) return E_POINTER;
    *colour_space_support = colour_space == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709
            ? DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT : 0;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE swapchain_SetColorSpace1(IDXGISwapChain3 *This,
        DXGI_COLOR_SPACE_TYPE colour_space)
{
    return colour_space == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 ? S_OK : DXGI_ERROR_UNSUPPORTED;
}

static HRESULT STDMETHODCALLTYPE swapchain_ResizeBuffers1(IDXGISwapChain3 *This,
        UINT buffer_count,
        UINT width,
        UINT height,
        DXGI_FORMAT format,
        UINT flags,
        const UINT *node_mask,
        IUnknown *const *present_queue)
{
    return E_NOTIMPL;
}

static const IDXGISwapChain3Vtbl swapchain_vtbl =
{
    swapchain_QueryInterface,
    swapchain_AddRef,
    swapchain_Release,
    swapchain_SetPrivateData,
    swapchain_SetPrivateDataInterface,
    swapchain_GetPrivateData,
    swapchain_GetParent,
    swapchain_GetDevice,
    swapchain_Present,
    swapchain_GetBuffer,
    swapchain_SetFullscreenState,
    swapchain_GetFullscreenState,
    swapchain_GetDesc,
    swapchain_ResizeBuffers,
    swapchain_ResizeTarget,
    swapchain_GetContainingOutput,
    swapchain_GetFrameStatistics,
    swapchain_GetLastPresentCount,
    swapchain_GetDesc1,
    swapchain_GetFullscreenDesc,
    swapchain_GetHwnd,
    swapchain_GetCoreWindow,
    swapchain_Present1,
    swapchain_IsTemporaryMonoSupported,
    swapchain_GetRestrictToOutput,
    swapchain_SetBackgroundColor,
    swapchain_GetBackgroundColor,
    swapchain_SetRotation,
    swapchain_GetRotation,
    swapchain_SetSourceSize,
    swapchain_GetSourceSize,
    swapchain_SetMaximumFrameLatency,
    swapchain_GetMaximumFrameLatency,
    swapchain_GetFrameLatencyWaitableObject,
    swapchain_SetMatrixTransform,
    swapchain_GetMatrixTransform,
    swapchain_GetCurrentBackBufferIndex,
    swapchain_CheckColorSpaceSupport,
    swapchain_SetColorSpace1,
    swapchain_ResizeBuffers1
};

HRESULT d3d12_gl_swapchain_create(struct d3d12_gl_device *device, ID3D12CommandQueue *queue,
        IDXGIFactory *factory, HWND window, const DXGI_SWAP_CHAIN_DESC1 *desc,
        const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *fullscreen_desc, IDXGIOutput *output, IDXGISwapChain1 **out)
{
    const D3D12_HEAP_PROPERTIES properties = {D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC resource_desc = {0};
    DXGI_SWAP_CHAIN_DESC1 native_desc;
    struct gl_swapchain *chain;
    IDXGIFactory2 *factory2;
    IDXGISwapChain1 *native;
    HRESULT hr;
    UINT i;
    if (!out) return E_POINTER;
    *out = NULL;
    if (!factory || !window || !desc) return E_INVALIDARG;
    TRACE("window %p, %ux%u, format %u, buffers %u, effect %u, usage %#x, flags %#x.\n",
            window, desc->Width, desc->Height, desc->Format, desc->BufferCount,
            desc->SwapEffect, desc->BufferUsage, desc->Flags);
    if ((fullscreen_desc && !fullscreen_desc->Windowed) || output || desc->Stereo
            || (desc->Flags & ~DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING)
            || desc->Format != DXGI_FORMAT_R8G8B8A8_UNORM || desc->SampleDesc.Count != 1 || desc->SampleDesc.Quality
            || desc->BufferCount < 2 || desc->BufferCount > 3
            || (desc->SwapEffect != DXGI_SWAP_EFFECT_FLIP_DISCARD && desc->SwapEffect != DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL)
            || desc->Scaling != DXGI_SCALING_STRETCH
            || (desc->AlphaMode != DXGI_ALPHA_MODE_UNSPECIFIED && desc->AlphaMode != DXGI_ALPHA_MODE_IGNORE)
            || desc->BufferUsage != DXGI_USAGE_RENDER_TARGET_OUTPUT) return DXGI_ERROR_UNSUPPORTED;
    if (FAILED(hr = IDXGIFactory_QueryInterface(factory, &IID_IDXGIFactory2, (void **)&factory2))) return hr;
    /* Passing the real D3D11 device selects its WineD3D swapchain factory,
     * never this queue's factory or DXGI's Vulkan-specific D3D12 path. */
    native_desc = *desc;
    /* WineD3D uses the supplied sync interval for this behavior. Preserve the
     * public opt-in ourselves because the native descriptor drops this bit. */
    native_desc.Flags &= ~DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    hr = IDXGIFactory2_CreateSwapChainForHwnd(factory2, (IUnknown *)device->d3d11_device,
            window, &native_desc, fullscreen_desc, NULL, &native);
    IDXGIFactory2_Release(factory2);
    if (FAILED(hr)) return hr;
    if (!(chain = calloc(1, sizeof(*chain))))
    {
        IDXGISwapChain1_Release(native);
        return E_OUTOFMEMORY;
    }
    chain->iface.lpVtbl = &swapchain_vtbl;
    chain->refcount = 1;
    chain->device = device;
    chain->queue = queue;
    ID3D12Device2_AddRef(&device->ID3D12Device_iface);
    ID3D12CommandQueue_AddRef(queue);
    hr = IDXGISwapChain1_QueryInterface(native, &IID_IDXGISwapChain3, (void **)&chain->native);
    IDXGISwapChain1_Release(native);
    if (FAILED(hr)) goto fail;
    if (FAILED(hr = IDXGISwapChain3_GetDesc1(chain->native, &chain->desc))) goto fail;
    chain->desc.Flags = desc->Flags;
    if (chain->desc.BufferCount < 2 || chain->desc.BufferCount > 3 || !chain->desc.Width || !chain->desc.Height)
    { hr = DXGI_ERROR_UNSUPPORTED; goto fail; }
    resource_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    resource_desc.Width = chain->desc.Width;
    resource_desc.Height = chain->desc.Height;
    resource_desc.DepthOrArraySize = 1;
    resource_desc.MipLevels = 1;
    resource_desc.Format = chain->desc.Format;
    resource_desc.SampleDesc.Count = 1;
    resource_desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    resource_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    for (i = 0; i < chain->desc.BufferCount; ++i)
        if (FAILED(hr = d3d12_gl_resource_create(device, &properties, D3D12_HEAP_FLAG_NONE, &resource_desc,
                D3D12_RESOURCE_STATE_PRESENT, NULL, &IID_ID3D12Resource, (void **)&chain->buffers[i]))) goto fail;
    *out = (IDXGISwapChain1 *)&chain->iface;
    return S_OK;
fail:
    IDXGISwapChain3_Release(&chain->iface);
    return hr;
}
