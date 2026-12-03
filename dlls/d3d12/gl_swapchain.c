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
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

WINE_DEFAULT_DEBUG_CHANNEL(d3d12);
WINE_DECLARE_DEBUG_CHANNEL(d3d12_cmd);

struct gl_swapchain
{
    IDXGISwapChain3 iface;
    LONG refcount;
    HWND window;
    struct gl_swapchain *next;
    struct d3d12_gl_device *device;
    ID3D12CommandQueue *queue;
    IDXGISwapChain3 *native;
    ID3D12Resource *buffers[DXGI_MAX_SWAP_CHAIN_BUFFERS];
    DXGI_SWAP_CHAIN_DESC1 desc;
    UINT current;
};
static const IDXGISwapChain3Vtbl swapchain_vtbl;
static void swapchain_destroy_buffers(struct gl_swapchain *chain);

/* A window has one flip-model swapchain at a time. */
static struct gl_swapchain *swapchains;
static CRITICAL_SECTION swapchains_cs;
static CRITICAL_SECTION_DEBUG swapchains_cs_debug =
{
    0, 0, &swapchains_cs,
    {&swapchains_cs_debug.ProcessLocksList, &swapchains_cs_debug.ProcessLocksList},
    0, 0, {(DWORD_PTR)(__FILE__ ": swapchains_cs")}
};
static CRITICAL_SECTION swapchains_cs = {&swapchains_cs_debug, -1, 0, 0, 0, 0};

/* WINESKIN_D3D12_DUMP_PRESENT=<directory>: while <directory>\\trigger exists, the next presented image is
 * written to <directory>\\present.bmp and the trigger removed. */
/* A half float colour component, clamped to [0, 1], as a byte. */
static UINT half_to_byte(USHORT h)
{
    UINT exponent = (h >> 10) & 0x1f, mantissa = h & 0x3ff;
    float value;
    if (h & 0x8000) return 0;
    if (exponent == 0x1f) return 255;
    value = exponent ? (1.0f + mantissa / 1024.0f) * ldexpf(1.0f, (int)exponent - 15) : mantissa / 16777216.0f;
    return value >= 1.0f ? 255 : (UINT)(value * 255.0f + 0.5f);
}

static void swapchain_dump(struct gl_swapchain *chain, struct wined3d_texture *source)
{
    const DXGI_SWAP_CHAIN_DESC1 *desc = &chain->desc;
    char directory[MAX_PATH], path[MAX_PATH];
    BITMAPFILEHEADER file_header = {0};
    BITMAPINFOHEADER info = {0};
    struct wined3d_resource_desc staging_desc;
    struct wined3d_texture *staging;
    struct wined3d_resource *target;
    struct wined3d_map_desc mapped;
    DWORD length, written;
    UINT x, y, *row;
    HANDLE file;

    length = GetEnvironmentVariableA("WINESKIN_D3D12_DUMP_PRESENT", directory, sizeof(directory));
    if (!length || length >= sizeof(directory) - 20) return;
    snprintf(path, sizeof(path), "%s\\trigger", directory);
    if (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES) return;
    WARN("Writing %s\\present.bmp from a %ux%u back buffer of format %#x.\n", directory, desc->Width, desc->Height,
            desc->Format);
    wined3d_resource_get_desc(wined3d_texture_get_resource(source), &staging_desc);
    staging_desc.bind_flags = 0;
    staging_desc.size = 0;
    staging_desc.access = WINED3D_RESOURCE_ACCESS_CPU | WINED3D_RESOURCE_ACCESS_MAP_R;
    if (FAILED(d3d12_gl_texture_create(chain->device, &staging_desc, 1, 1, 0, &staging)))
    {
        DeleteFileA(path);
        return;
    }
    target = wined3d_texture_get_resource(staging);
    d3d12_gl_copy_whole(chain->device, target, wined3d_texture_get_resource(source));
    if (SUCCEEDED(d3d12_gl_map_read(chain->device, target, 0, &mapped)) && (row = malloc(desc->Width * 4)))
    {
        snprintf(path, sizeof(path), "%s\\present.bmp", directory);
        file = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (file != INVALID_HANDLE_VALUE)
        {
            file_header.bfType = 0x4d42;
            file_header.bfOffBits = sizeof(file_header) + sizeof(info);
            file_header.bfSize = file_header.bfOffBits + desc->Width * desc->Height * 4;
            info.biSize = sizeof(info);
            info.biWidth = desc->Width;
            info.biHeight = -(LONG)desc->Height;
            info.biPlanes = 1;
            info.biBitCount = 32;
            WriteFile(file, &file_header, sizeof(file_header), &written, NULL);
            WriteFile(file, &info, sizeof(info), &written, NULL);
            for (y = 0; y < desc->Height; ++y)
            {
                const UINT *texels = (const UINT *)((const BYTE *)mapped.data + (SIZE_T)y * mapped.row_pitch);
                for (x = 0; x < desc->Width; ++x)
                {
                    UINT t = texels[x], r, g, b;
                    if (desc->Format == DXGI_FORMAT_R16G16B16A16_FLOAT)
                    {
                        const USHORT *half = (const USHORT *)texels + x * 4;
                        r = half_to_byte(half[0]); g = half_to_byte(half[1]); b = half_to_byte(half[2]);
                    }
                    else if (desc->Format == DXGI_FORMAT_R10G10B10A2_UNORM)
                    {
                        r = (t & 0x3ff) >> 2; g = ((t >> 10) & 0x3ff) >> 2; b = ((t >> 20) & 0x3ff) >> 2;
                    }
                    else if (desc->Format == DXGI_FORMAT_B8G8R8A8_UNORM)
                    {
                        b = t & 0xff; g = (t >> 8) & 0xff; r = (t >> 16) & 0xff;
                    }
                    else
                    {
                        r = t & 0xff; g = (t >> 8) & 0xff; b = (t >> 16) & 0xff;
                    }
                    row[x] = b | (g << 8) | (r << 16) | 0xff000000;
                }
                WriteFile(file, row, desc->Width * 4, &written, NULL);
            }
            CloseHandle(file);
        }
        free(row);
        d3d12_gl_unmap(chain->device, target, 0);
    }
    wined3d_texture_decref(staging);
    /* The trigger goes once the picture is complete. */
    snprintf(path, sizeof(path), "%s\\trigger", directory);
    DeleteFileA(path);
}

static HRESULT swapchain_present_now(IUnknown *iface, UINT interval, UINT flags)
{
    struct gl_swapchain *chain = (struct gl_swapchain *)iface;
    struct wined3d_texture *src;
    ID3D11Resource *dst = NULL;
    LONGLONG present_start;
    HRESULT hr;
    BOOL fullscreen;
    TRACE("chain %p, interval %u, flags %#x.\n", chain, interval, flags);
    TRACE_(d3d12_cmd)("present.\n");
    if (interval > 4) return DXGI_ERROR_INVALID_CALL;
    /* Allowing tearing is permission to present without synchronization, not
     * a guarantee about the window server's scanout. DO_NOT_WAIT is separate. */
    /* DO_NOT_WAIT, RESTART and the sequence flags need nothing of a swapchain that presents at once. */
    flags &= DXGI_PRESENT_TEST | DXGI_PRESENT_ALLOW_TEARING;
    if (flags & DXGI_PRESENT_ALLOW_TEARING)
    {
        if (interval || !(chain->desc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING)) return DXGI_ERROR_INVALID_CALL;
        if (FAILED(hr = IDXGISwapChain3_GetFullscreenState(chain->native, &fullscreen, NULL))) return hr;
        if (fullscreen) return DXGI_ERROR_INVALID_CALL;
    }
    d3d12_gl_device_lock(chain->device);
    hr = InterlockedCompareExchange(&chain->device->removed_reason, S_OK, S_OK);
    if (FAILED(hr)) goto done;
    if (!(flags & DXGI_PRESENT_TEST))
    {
        src = d3d12_gl_resource_texture(chain->buffers[chain->current]);
        /* DXGI's swapchain is one of the Direct3D 11 device, and so is its buffer. */
        if (FAILED(hr = IDXGISwapChain3_GetBuffer(chain->native, 0, &IID_ID3D11Resource, (void **)&dst))) goto done;
        d3d12_gl_copy_whole(chain->device, chain->device->d3d11_frontend->lpVtbl->GetWineD3DResource(
                chain->device->d3d11_frontend, dst), wined3d_texture_get_resource(src));
        swapchain_dump(chain, src);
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
    if (dst) ID3D11Resource_Release(dst);
    d3d12_gl_device_unlock(chain->device);
    return hr;
}

static HRESULT swapchain_present(struct gl_swapchain *chain, UINT interval, UINT flags)
{
    return d3d12_gl_queue_present(chain->queue, swapchain_present_now, (IUnknown *)&chain->iface, interval, flags);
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
    if (!refcount)
    {
        struct gl_swapchain **cursor;
        EnterCriticalSection(&swapchains_cs);
        for (cursor = &swapchains; *cursor; cursor = &(*cursor)->next)
            if (*cursor == chain) { *cursor = chain->next; break; }
        LeaveCriticalSection(&swapchains_cs);
        swapchain_destroy_buffers(chain);
        if (chain->native) IDXGISwapChain3_Release(chain->native);
        ID3D12CommandQueue_Release(chain->queue);
        ID3D12Device9_Release(&chain->device->ID3D12Device_iface);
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
    return ID3D12Device9_QueryInterface(&chain->device->ID3D12Device_iface, riid, device);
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
    return IDXGISwapChain3_SetFullscreenState(chain->native, fullscreen, target);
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

static BOOL swapchain_format_supported(DXGI_FORMAT format)
{
    return format == DXGI_FORMAT_R8G8B8A8_UNORM || format == DXGI_FORMAT_B8G8R8A8_UNORM
            || format == DXGI_FORMAT_R10G10B10A2_UNORM || format == DXGI_FORMAT_R16G16B16A16_FLOAT;
}

/* The D3D12 back buffers: one texture per buffer of the native swapchain, copied into its buffer 0 at
 * each present. */
static HRESULT swapchain_create_buffers(struct gl_swapchain *chain)
{
    const D3D12_HEAP_PROPERTIES properties = {D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC resource_desc = {0};
    HRESULT hr;
    UINT i;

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
        if (FAILED(hr = d3d12_gl_resource_create(chain->device, &properties, D3D12_HEAP_FLAG_NONE, &resource_desc,
                D3D12_RESOURCE_STATE_PRESENT, NULL, &IID_ID3D12Resource, (void **)&chain->buffers[i]))) return hr;
        else d3d12_gl_resource_attach_swapchain(chain->buffers[i], (IUnknown *)&chain->iface);
    return S_OK;
}

static void swapchain_destroy_buffers(struct gl_swapchain *chain)
{
    UINT i;
    for (i = 0; i < ARRAY_SIZE(chain->buffers); ++i)
    {
        if (chain->buffers[i]) d3d12_gl_resource_detach_swapchain(chain->buffers[i]);
        chain->buffers[i] = NULL;
    }
}

static HRESULT STDMETHODCALLTYPE swapchain_ResizeBuffers(IDXGISwapChain3 *This,
        UINT buffer_count,
        UINT width,
        UINT height,
        DXGI_FORMAT format,
        UINT flags)
{
    struct gl_swapchain *chain = (struct gl_swapchain *)This;
    DXGI_SWAP_CHAIN_DESC1 desc;
    UINT i, refcount;
    HRESULT hr;

    TRACE("buffer count %u, %ux%u, format %#x, flags %#x.\n", buffer_count, width, height, format, flags);
    if (buffer_count > DXGI_MAX_SWAP_CHAIN_BUFFERS || (buffer_count == 1)) return DXGI_ERROR_INVALID_CALL;
    if (format != DXGI_FORMAT_UNKNOWN && !swapchain_format_supported(format)) return DXGI_ERROR_INVALID_CALL;
    d3d12_gl_device_lock(chain->device);
    /* The program releases every reference to the back buffers first. */
    for (i = 0; i < chain->desc.BufferCount; ++i)
    {
        ID3D12Resource_AddRef(chain->buffers[i]);
        refcount = ID3D12Resource_Release(chain->buffers[i]);
        if (refcount)
        {
            d3d12_gl_device_unlock(chain->device);
            WARN("Back buffer %u still has %u references.\n", i, refcount);
            return DXGI_ERROR_INVALID_CALL;
        }
    }
    swapchain_destroy_buffers(chain);
    hr = IDXGISwapChain3_ResizeBuffers(chain->native, buffer_count, width, height, format,
            flags & ~DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING);
    if (SUCCEEDED(hr) && SUCCEEDED(hr = IDXGISwapChain3_GetDesc1(chain->native, &desc)))
    {
        desc.Flags = flags;
        chain->desc = desc;
        chain->current = 0;
    }
    if (SUCCEEDED(hr)) hr = swapchain_create_buffers(chain);
    d3d12_gl_device_unlock(chain->device);
    return hr;
}

static HRESULT STDMETHODCALLTYPE swapchain_ResizeTarget(IDXGISwapChain3 *This,
        const DXGI_MODE_DESC *target_mode_desc)
{
    struct gl_swapchain *chain = (struct gl_swapchain *)This;
    return IDXGISwapChain3_ResizeTarget(chain->native, target_mode_desc);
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
    /* Dirty rectangles and scrolling are hints; presenting the whole buffer satisfies them. */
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
    return IDXGISwapChain3_SetSourceSize(chain->native, width, height);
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
    d3d12_gl_device_lock(chain->device);
    index = chain->current;
    d3d12_gl_device_unlock(chain->device);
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
    return swapchain_ResizeBuffers(This, buffer_count, width, height, format, flags);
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
    DXGI_SWAP_CHAIN_DESC1 native_desc;
    struct gl_swapchain *chain;
    IDXGIFactory2 *factory2;
    IDXGISwapChain1 *native;
    HRESULT hr;
    if (!out) return E_POINTER;
    *out = NULL;
    if (!factory || !window || !desc) return E_INVALIDARG;
    TRACE("window %p, %ux%u, format %u, buffers %u, effect %u, usage %#x, flags %#x.\n",
            window, desc->Width, desc->Height, desc->Format, desc->BufferCount,
            desc->SwapEffect, desc->BufferUsage, desc->Flags);
    /* D3D12 presents through flip-model swapchains of one sample. */
    if (desc->Stereo || !swapchain_format_supported(desc->Format) || desc->SampleDesc.Count != 1
            || desc->SampleDesc.Quality || desc->BufferCount < 2 || desc->BufferCount > DXGI_MAX_SWAP_CHAIN_BUFFERS
            || (desc->SwapEffect != DXGI_SWAP_EFFECT_FLIP_DISCARD && desc->SwapEffect != DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL)
            || !(desc->BufferUsage & DXGI_USAGE_RENDER_TARGET_OUTPUT)) return DXGI_ERROR_INVALID_CALL;
    {
        D3D12_COMMAND_QUEUE_DESC queue_desc;
        struct gl_swapchain *other;
        queue_desc = ID3D12CommandQueue_GetDesc(queue);
        /* Only direct queues present. */
        if (queue_desc.Type != D3D12_COMMAND_LIST_TYPE_DIRECT) return DXGI_ERROR_INVALID_CALL;
        EnterCriticalSection(&swapchains_cs);
        for (other = swapchains; other; other = other->next) if (other->window == window) break;
        LeaveCriticalSection(&swapchains_cs);
        if (other || window == GetDesktopWindow()) return E_ACCESSDENIED;
    }
    if (FAILED(hr = IDXGIFactory_QueryInterface(factory, &IID_IDXGIFactory2, (void **)&factory2))) return hr;
    /* Passing the real D3D11 device selects its WineD3D swapchain factory,
     * never this queue's factory or DXGI's Vulkan-specific D3D12 path. */
    native_desc = *desc;
    /* WineD3D uses the supplied sync interval for this behavior. Preserve the
     * public opt-in ourselves because the native descriptor drops this bit. */
    native_desc.Flags &= ~DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    hr = IDXGIFactory2_CreateSwapChainForHwnd(factory2, (IUnknown *)device->d3d11_device,
            window, &native_desc, fullscreen_desc, output, &native);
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
    ID3D12Device9_AddRef(&device->ID3D12Device_iface);
    ID3D12CommandQueue_AddRef(queue);
    hr = IDXGISwapChain1_QueryInterface(native, &IID_IDXGISwapChain3, (void **)&chain->native);
    IDXGISwapChain1_Release(native);
    if (FAILED(hr)) goto fail;
    if (FAILED(hr = IDXGISwapChain3_GetDesc1(chain->native, &chain->desc))) goto fail;
    chain->desc.Flags = desc->Flags;
    if (chain->desc.BufferCount < 2 || chain->desc.BufferCount > DXGI_MAX_SWAP_CHAIN_BUFFERS
            || !chain->desc.Width || !chain->desc.Height)
    { hr = DXGI_ERROR_INVALID_CALL; goto fail; }
    if (FAILED(hr = swapchain_create_buffers(chain))) goto fail;
    chain->window = window;
    EnterCriticalSection(&swapchains_cs);
    chain->next = swapchains;
    swapchains = chain;
    LeaveCriticalSection(&swapchains_cs);
    *out = (IDXGISwapChain1 *)&chain->iface;
    return S_OK;
fail:
    IDXGISwapChain3_Release(&chain->iface);
    return hr;
}
