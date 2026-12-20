/*
 * Copyright 2009 Henri Verbeet for CodeWeavers
 * Copyright 2015 Józef Kucia for CodeWeavers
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

#include "d3d11_private.h"

WINE_DEFAULT_DEBUG_CHANNEL(d3d11);

/* ID3D11Texture1D methods */

static inline struct d3d_texture1d *impl_from_ID3D11Texture1D(ID3D11Texture1D *iface)
{
    return CONTAINING_RECORD(iface, struct d3d_texture1d, ID3D11Texture1D_iface);
}

static HRESULT STDMETHODCALLTYPE d3d11_texture1d_QueryInterface(ID3D11Texture1D *iface, REFIID iid, void **out)
{
    struct d3d_texture1d *texture = impl_from_ID3D11Texture1D(iface);
    HRESULT hr;

    TRACE("iface %p, iid %s, out %p.\n", iface, debugstr_guid(iid), out);

    if (IsEqualGUID(iid, &IID_ID3D11Texture1D)
            || IsEqualGUID(iid, &IID_ID3D11Resource)
            || IsEqualGUID(iid, &IID_ID3D11DeviceChild)
            || IsEqualGUID(iid, &IID_IUnknown))
    {
        *out = iface;
        IUnknown_AddRef(iface);
        return S_OK;
    }

    if (IsEqualGUID(iid, &IID_ID3D10Texture1D)
            || IsEqualGUID(iid, &IID_ID3D10Resource)
            || IsEqualGUID(iid, &IID_ID3D10DeviceChild))
    {
        *out = &texture->ID3D10Texture1D_iface;
        IUnknown_AddRef((IUnknown *)*out);
        return S_OK;
    }

    TRACE("Forwarding to dxgi resource.\n");

    if (FAILED(hr = IUnknown_QueryInterface(texture->dxgi_resource, iid, out)))
    {
        WARN("%s not implemented, returning %#lx.\n", debugstr_guid(iid), hr);
        *out = NULL;
    }

    return hr;
}

static ULONG STDMETHODCALLTYPE d3d11_texture1d_AddRef(ID3D11Texture1D *iface)
{
    struct d3d_texture1d *texture = impl_from_ID3D11Texture1D(iface);
    BOOL wrapper = !!texture->wrapper.object;
    ULONG refcount;

    if (wrapper)
        wined3d_mutex_lock();
    refcount = InterlockedIncrement(&texture->refcount);

    TRACE("%p increasing refcount to %lu.\n", texture, refcount);

    if (refcount == 1)
    {
        ID3D11Device5_AddRef(texture->device);
        wined3d_texture_incref(texture->wined3d_texture);
        if (wrapper)
            ++texture->wrapper.holds;
    }
    if (wrapper)
        wined3d_mutex_unlock();

    return refcount;
}

static ULONG STDMETHODCALLTYPE d3d11_texture1d_Release(ID3D11Texture1D *iface)
{
    struct d3d_texture1d *texture = impl_from_ID3D11Texture1D(iface);
    BOOL wrapper = !!texture->wrapper.object;
    ULONG refcount;

    if (wrapper)
        wined3d_mutex_lock();
    refcount = InterlockedDecrement(&texture->refcount);

    TRACE("%p decreasing refcount to %lu.\n", texture, refcount);

    if (!refcount)
    {
        ID3D11Device5 *device = texture->device;
        wined3d_texture_decref(texture->wined3d_texture);
        if (wrapper)
        {
            d3d_wrapper_unhold(&texture->wrapper);
            wined3d_mutex_unlock();
        }
        /* Release the device last, it may cause the wined3d device to be
         * destroyed. */
        ID3D11Device5_Release(device);
    }
    else if (wrapper)
    {
        wined3d_mutex_unlock();
    }

    return refcount;
}

static void STDMETHODCALLTYPE d3d11_texture1d_GetDevice(ID3D11Texture1D *iface, ID3D11Device **device)
{
    struct d3d_texture1d *texture = impl_from_ID3D11Texture1D(iface);

    TRACE("iface %p, device %p.\n", iface, device);

    *device = (ID3D11Device *)texture->device;
    ID3D11Device_AddRef(*device);
}

static HRESULT STDMETHODCALLTYPE d3d11_texture1d_GetPrivateData(ID3D11Texture1D *iface,
        REFGUID guid, UINT *data_size, void *data)
{
    struct d3d_texture1d *texture = impl_from_ID3D11Texture1D(iface);
    IDXGIResource *dxgi_resource;
    HRESULT hr;

    TRACE("iface %p, guid %s, data_size %p, data %p.\n", iface, debugstr_guid(guid), data_size, data);

    if (SUCCEEDED(hr = IUnknown_QueryInterface(texture->dxgi_resource, &IID_IDXGIResource, (void **)&dxgi_resource)))
    {
        hr = IDXGIResource_GetPrivateData(dxgi_resource, guid, data_size, data);
        IDXGIResource_Release(dxgi_resource);
    }

    return hr;
}

static HRESULT STDMETHODCALLTYPE d3d11_texture1d_SetPrivateData(ID3D11Texture1D *iface,
        REFGUID guid, UINT data_size, const void *data)
{
    struct d3d_texture1d *texture = impl_from_ID3D11Texture1D(iface);
    IDXGIResource *dxgi_resource;
    HRESULT hr;

    TRACE("iface %p, guid %s, data_size %u, data %p.\n", iface, debugstr_guid(guid), data_size, data);

    if (SUCCEEDED(hr = IUnknown_QueryInterface(texture->dxgi_resource, &IID_IDXGIResource, (void **)&dxgi_resource)))
    {
        hr = IDXGIResource_SetPrivateData(dxgi_resource, guid, data_size, data);
        IDXGIResource_Release(dxgi_resource);
    }

    return hr;
}

static HRESULT STDMETHODCALLTYPE d3d11_texture1d_SetPrivateDataInterface(ID3D11Texture1D *iface,
        REFGUID guid, const IUnknown *data)
{
    struct d3d_texture1d *texture = impl_from_ID3D11Texture1D(iface);
    IDXGIResource *dxgi_resource;
    HRESULT hr;

    TRACE("iface %p, guid %s, data %p.\n", iface, debugstr_guid(guid), data);

    if (SUCCEEDED(hr = IUnknown_QueryInterface(texture->dxgi_resource, &IID_IDXGIResource, (void **)&dxgi_resource)))
    {
        hr = IDXGIResource_SetPrivateDataInterface(dxgi_resource, guid, data);
        IDXGIResource_Release(dxgi_resource);
    }

    return hr;
}

static void STDMETHODCALLTYPE d3d11_texture1d_GetType(ID3D11Texture1D *iface,
        D3D11_RESOURCE_DIMENSION *resource_dimension)
{
    TRACE("iface %p, resource_dimension %p.\n", iface, resource_dimension);

    *resource_dimension = D3D11_RESOURCE_DIMENSION_TEXTURE1D;
}

static void STDMETHODCALLTYPE d3d11_texture1d_SetEvictionPriority(ID3D11Texture1D *iface, UINT eviction_priority)
{
    FIXME("iface %p, eviction_priority %#x stub!\n", iface, eviction_priority);
}

static UINT STDMETHODCALLTYPE d3d11_texture1d_GetEvictionPriority(ID3D11Texture1D *iface)
{
    FIXME("iface %p stub!\n", iface);

    return 0;
}

static void STDMETHODCALLTYPE d3d11_texture1d_GetDesc(ID3D11Texture1D *iface, D3D11_TEXTURE1D_DESC *desc)
{
    struct d3d_texture1d *texture = impl_from_ID3D11Texture1D(iface);

    TRACE("iface %p, desc %p.\n", iface, desc);

    *desc = texture->desc;
}

static const struct ID3D11Texture1DVtbl d3d11_texture1d_vtbl =
{
    /* IUnknown methods */
    d3d11_texture1d_QueryInterface,
    d3d11_texture1d_AddRef,
    d3d11_texture1d_Release,
    /* ID3D11DeviceChild methods */
    d3d11_texture1d_GetDevice,
    d3d11_texture1d_GetPrivateData,
    d3d11_texture1d_SetPrivateData,
    d3d11_texture1d_SetPrivateDataInterface,
    /* ID3D11Resource methods */
    d3d11_texture1d_GetType,
    d3d11_texture1d_SetEvictionPriority,
    d3d11_texture1d_GetEvictionPriority,
    /* ID3D11Texture1D methods */
    d3d11_texture1d_GetDesc,
};

struct d3d_texture1d *unsafe_impl_from_ID3D11Texture1D(ID3D11Texture1D *iface)
{
    if (!iface)
        return NULL;
    assert(iface->lpVtbl == &d3d11_texture1d_vtbl);
    return CONTAINING_RECORD(iface, struct d3d_texture1d, ID3D11Texture1D_iface);
}

static inline struct d3d_texture1d *impl_from_ID3D10Texture1D(ID3D10Texture1D *iface)
{
    return CONTAINING_RECORD(iface, struct d3d_texture1d, ID3D10Texture1D_iface);
}

/* IUnknown methods */

static HRESULT STDMETHODCALLTYPE d3d10_texture1d_QueryInterface(ID3D10Texture1D *iface, REFIID iid, void **out)
{
    struct d3d_texture1d *texture = impl_from_ID3D10Texture1D(iface);

    TRACE("iface %p, iid %s, out %p.\n", iface, debugstr_guid(iid), out);

    return d3d11_texture1d_QueryInterface(&texture->ID3D11Texture1D_iface, iid, out);
}

static ULONG STDMETHODCALLTYPE d3d10_texture1d_AddRef(ID3D10Texture1D *iface)
{
    struct d3d_texture1d *texture = impl_from_ID3D10Texture1D(iface);

    TRACE("iface %p.\n", iface);

    return d3d11_texture1d_AddRef(&texture->ID3D11Texture1D_iface);
}

static void STDMETHODCALLTYPE d3d_texture1d_wined3d_object_released(void *parent)
{
    struct d3d_texture1d *texture = parent;

    if (texture->dxgi_resource)
        IUnknown_Release(texture->dxgi_resource);
    free(texture);
}

static ULONG STDMETHODCALLTYPE d3d10_texture1d_Release(ID3D10Texture1D *iface)
{
    struct d3d_texture1d *texture = impl_from_ID3D10Texture1D(iface);

    TRACE("iface %p.\n", iface);

    return d3d11_texture1d_Release(&texture->ID3D11Texture1D_iface);
}

/* ID3D10DeviceChild methods */

static void STDMETHODCALLTYPE d3d10_texture1d_GetDevice(ID3D10Texture1D *iface, ID3D10Device **device)
{
    struct d3d_texture1d *texture = impl_from_ID3D10Texture1D(iface);

    TRACE("iface %p, device %p.\n", iface, device);

    ID3D11Device5_QueryInterface(texture->device, &IID_ID3D10Device, (void **)device);
}

static HRESULT STDMETHODCALLTYPE d3d10_texture1d_GetPrivateData(ID3D10Texture1D *iface,
        REFGUID guid, UINT *data_size, void *data)
{
    struct d3d_texture1d *texture = impl_from_ID3D10Texture1D(iface);

    TRACE("iface %p, guid %s, data_size %p, data %p.\n", iface, debugstr_guid(guid), data_size, data);

    return d3d11_texture1d_GetPrivateData(&texture->ID3D11Texture1D_iface, guid, data_size, data);
}

static HRESULT STDMETHODCALLTYPE d3d10_texture1d_SetPrivateData(ID3D10Texture1D *iface,
        REFGUID guid, UINT data_size, const void *data)
{
    struct d3d_texture1d *texture = impl_from_ID3D10Texture1D(iface);

    TRACE("iface %p, guid %s, data_size %u, data %p.\n", iface, debugstr_guid(guid), data_size, data);

    return d3d11_texture1d_SetPrivateData(&texture->ID3D11Texture1D_iface, guid, data_size, data);
}

static HRESULT STDMETHODCALLTYPE d3d10_texture1d_SetPrivateDataInterface(ID3D10Texture1D *iface,
        REFGUID guid, const IUnknown *data)
{
    struct d3d_texture1d *texture = impl_from_ID3D10Texture1D(iface);

    TRACE("iface %p, guid %s, data %p.\n", iface, debugstr_guid(guid), data);

    return d3d11_texture1d_SetPrivateDataInterface(&texture->ID3D11Texture1D_iface, guid, data);
}

/* ID3D10Resource methods */

static void STDMETHODCALLTYPE d3d10_texture1d_GetType(ID3D10Texture1D *iface,
        D3D10_RESOURCE_DIMENSION *resource_dimension)
{
    TRACE("iface %p, resource_dimension %p\n", iface, resource_dimension);

    *resource_dimension = D3D10_RESOURCE_DIMENSION_TEXTURE1D;
}

static void STDMETHODCALLTYPE d3d10_texture1d_SetEvictionPriority(ID3D10Texture1D *iface, UINT eviction_priority)
{
    FIXME("iface %p, eviction_priority %u stub!\n", iface, eviction_priority);
}

static UINT STDMETHODCALLTYPE d3d10_texture1d_GetEvictionPriority(ID3D10Texture1D *iface)
{
    FIXME("iface %p stub!\n", iface);

    return 0;
}

/* ID3D10Texture1D methods */

static HRESULT STDMETHODCALLTYPE d3d10_texture1d_Map(ID3D10Texture1D *iface, UINT sub_resource_idx,
        D3D10_MAP map_type, UINT map_flags, void **data)
{
    struct d3d_texture1d *texture = impl_from_ID3D10Texture1D(iface);
    struct wined3d_map_desc wined3d_map_desc;
    HRESULT hr;

    TRACE("iface %p, sub_resource_idx %u, map_type %u, map_flags %#x, data %p.\n",
            iface, sub_resource_idx, map_type, map_flags, data);

    if (map_flags)
        FIXME("Ignoring map_flags %#x.\n", map_flags);

    if (SUCCEEDED(hr = wined3d_resource_map(wined3d_texture_get_resource(texture->wined3d_texture), sub_resource_idx,
            &wined3d_map_desc, NULL, wined3d_map_flags_from_d3d10_map_type(map_type))))
    {
        *data = wined3d_map_desc.data;
    }

    return hr;
}

static void STDMETHODCALLTYPE d3d10_texture1d_Unmap(ID3D10Texture1D *iface, UINT sub_resource_idx)
{
    struct d3d_texture1d *texture = impl_from_ID3D10Texture1D(iface);

    TRACE("iface %p, sub_resource_idx %u.\n", iface, sub_resource_idx);

    wined3d_resource_unmap(wined3d_texture_get_resource(texture->wined3d_texture), sub_resource_idx);
}

static void STDMETHODCALLTYPE d3d10_texture1d_GetDesc(ID3D10Texture1D *iface, D3D10_TEXTURE1D_DESC *desc)
{
    struct d3d_texture1d *texture = impl_from_ID3D10Texture1D(iface);
    D3D11_TEXTURE1D_DESC d3d11_desc;

    TRACE("iface %p, desc %p.\n", iface, desc);

    d3d11_texture1d_GetDesc(&texture->ID3D11Texture1D_iface, &d3d11_desc);

    desc->Width = d3d11_desc.Width;
    desc->MipLevels = d3d11_desc.MipLevels;
    desc->ArraySize = d3d11_desc.ArraySize;
    desc->Format = d3d11_desc.Format;
    desc->Usage = d3d10_usage_from_d3d11_usage(d3d11_desc.Usage);
    desc->BindFlags = d3d10_bind_flags_from_d3d11_bind_flags(d3d11_desc.BindFlags);
    desc->CPUAccessFlags = d3d10_cpu_access_flags_from_d3d11_cpu_access_flags(d3d11_desc.CPUAccessFlags);
    desc->MiscFlags = d3d10_resource_misc_flags_from_d3d11_resource_misc_flags(d3d11_desc.MiscFlags);
}

static const struct ID3D10Texture1DVtbl d3d10_texture1d_vtbl =
{
    /* IUnknown methods */
    d3d10_texture1d_QueryInterface,
    d3d10_texture1d_AddRef,
    d3d10_texture1d_Release,
    /* ID3D10DeviceChild methods */
    d3d10_texture1d_GetDevice,
    d3d10_texture1d_GetPrivateData,
    d3d10_texture1d_SetPrivateData,
    d3d10_texture1d_SetPrivateDataInterface,
    /* ID3D10Resource methods */
    d3d10_texture1d_GetType,
    d3d10_texture1d_SetEvictionPriority,
    d3d10_texture1d_GetEvictionPriority,
    /* ID3D10Texture1D methods */
    d3d10_texture1d_Map,
    d3d10_texture1d_Unmap,
    d3d10_texture1d_GetDesc,
};

struct d3d_texture1d *unsafe_impl_from_ID3D10Texture1D(ID3D10Texture1D *iface)
{
    if (!iface)
        return NULL;
    assert(iface->lpVtbl == &d3d10_texture1d_vtbl);
    return CONTAINING_RECORD(iface, struct d3d_texture1d, ID3D10Texture1D_iface);
}

static const struct wined3d_parent_ops d3d_texture1d_wined3d_parent_ops =
{
    d3d_texture1d_wined3d_object_released,
};

HRESULT d3d_device_create_dxgi_resource(IUnknown *device, struct wined3d_resource *wined3d_resource,
        IUnknown *outer, BOOL needs_surface, IUnknown **dxgi_resource)
{
    IWineDXGIDevice *wine_device;
    HRESULT hr;

    if (FAILED(hr = IUnknown_QueryInterface(device, &IID_IWineDXGIDevice, (void **)&wine_device)))
    {
        ERR("Device should implement IWineDXGIDevice.\n");
        return E_FAIL;
    }

    hr = IWineDXGIDevice_create_resource(wine_device, wined3d_resource, 0, NULL, outer,
            needs_surface, (void **)dxgi_resource);
    IWineDXGIDevice_Release(wine_device);
    if (FAILED(hr))
    {
        ERR("Failed to create DXGI resource, returning %#.lx\n", hr);
        *dxgi_resource = NULL;
    }

    return hr;
}

HRESULT d3d_texture1d_create(struct d3d_device *device, const D3D11_TEXTURE1D_DESC *desc,
        struct wined3d_texture *wined3d_texture, BOOL wrapper, const D3D11_SUBRESOURCE_DATA *data,
        struct d3d_texture1d **out)
{
    struct wined3d_resource_desc wined3d_desc;
    struct d3d_texture1d *texture;
    unsigned int levels;
    BOOL needs_surface;
    DWORD flags = 0;
    HRESULT hr;

    if (!(texture = calloc(1, sizeof(*texture))))
        return E_OUTOFMEMORY;

    texture->ID3D11Texture1D_iface.lpVtbl = &d3d11_texture1d_vtbl;
    texture->ID3D10Texture1D_iface.lpVtbl = &d3d10_texture1d_vtbl;
    texture->refcount = 1;
    texture->desc = *desc;
    levels = desc->MipLevels ? desc->MipLevels : wined3d_log2i(desc->Width) + 1;
    texture->desc.MipLevels = levels;

    wined3d_desc.resource_type = WINED3D_RTYPE_TEXTURE_1D;
    wined3d_desc.format = wined3dformat_from_dxgi_format(desc->Format);
    wined3d_desc.multisample_type = WINED3D_MULTISAMPLE_NONE;
    wined3d_desc.multisample_quality = 0;
    wined3d_desc.usage = wined3d_usage_from_d3d11(desc->Usage, desc->MiscFlags);
    wined3d_desc.bind_flags = wined3d_bind_flags_from_d3d11(desc->BindFlags, desc->MiscFlags);
    wined3d_desc.access = wined3d_access_from_d3d11(desc->Usage,
            desc->Usage == D3D11_USAGE_DEFAULT ? 0 : desc->CPUAccessFlags);
    wined3d_desc.width = desc->Width;
    wined3d_desc.height = 1;
    wined3d_desc.depth = 1;
    wined3d_desc.size = 0;

    if (desc->MiscFlags & D3D11_RESOURCE_MISC_GDI_COMPATIBLE)
        flags |= WINED3D_TEXTURE_CREATE_GET_DC;

    wined3d_mutex_lock();
    if (wined3d_texture)
    {
        if (wrapper)
            d3d_wrapper_init(&texture->wrapper, texture, &texture->dxgi_resource);
        else
            wined3d_resource_set_parent(wined3d_texture_get_resource(wined3d_texture),
                    texture, &d3d_texture1d_wined3d_parent_ops);
        wined3d_texture_incref(wined3d_texture);
        texture->wined3d_texture = wined3d_texture;
    }
    else if (FAILED(hr = wined3d_texture_create(device->wined3d_device, &wined3d_desc,
            desc->ArraySize, levels, flags, (struct wined3d_sub_resource_data *)data,
            texture, &d3d_texture1d_wined3d_parent_ops, &texture->wined3d_texture)))
    {
        WARN("Failed to create wined3d texture, hr %#lx.\n", hr);
        free(texture);
        wined3d_mutex_unlock();
        if (hr == WINED3DERR_NOTAVAILABLE || hr == WINED3DERR_INVALIDCALL)
            hr = E_INVALIDARG;
        return hr;
    }

    needs_surface = desc->MipLevels == 1 && desc->ArraySize == 1;
    hr = d3d_device_create_dxgi_resource((IUnknown *)&device->ID3D10Device1_iface,
            wined3d_texture_get_resource(texture->wined3d_texture), (IUnknown *)&texture->ID3D10Texture1D_iface,
            needs_surface, &texture->dxgi_resource);
    if (FAILED(hr))
    {
        ERR("Failed to create DXGI resource, returning %#.lx\n", hr);
        wined3d_texture_decref(texture->wined3d_texture);
        if (wrapper)
            free(texture);
        wined3d_mutex_unlock();
        return hr;
    }
    wined3d_mutex_unlock();

    ID3D11Device5_AddRef(texture->device = &device->ID3D11Device5_iface);

    TRACE("Created texture %p.\n", texture);
    *out = texture;

    return S_OK;
}

/* ID3D11Texture2D methods */

/* WINESKIN: 2D textures shared between Direct3D 11 devices of one process (D3D11_RESOURCE_MISC_SHARED and
 * D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX; IDXGIResource::GetSharedHandle(), ID3D11Device::OpenSharedResource(),
 * IDXGIKeyedMutex).
 *
 * A wined3d device's OpenGL contexts share nothing with another device's, so a shared texture is a wined3d
 * texture on each device that made or opened it (the members), and the contents are carried from one to
 * another through system memory where Direct3D has them agree:
 * - "version" counts the writes, and "writer" is the member whose wined3d texture holds that version. A member
 *   that is to be read while it holds an older one is brought up to date first (d3d_shared_texture_pull()):
 *   the writer's texture is copied to its staging texture on its own device (d3d_shared_texture_stage()), and
 *   that is mapped and uploaded on the reader's device. The copy to the staging texture waits for the writer's
 *   device; the thread that releases a keyed mutex after writing makes it there, so that the thread that
 *   acquires the mutex next does not wait.
 * - A member is read where a keyed mutex is acquired, where it is the source of a copy, and where one of its
 *   views is bound (to a shader stage, as a render target, depth-stencil or unordered access view) or
 *   cleared.
 * - A member is written by copies and updates into it, and a texture made with initial data is the writer
 *   from the start. Draws are not followed one by one: a member that had a render target, depth-stencil or
 *   unordered access view bound or cleared since it last became the writer (d3d_texture2d.shared_dirty), or
 *   has one bound in its device's immediate context, becomes the writer where its keyed mutex is released,
 *   or without a mutex where its device's context is flushed (which is where Direct3D has other devices see
 *   what was drawn).
 *
 * A member whose last reference is released while another device still holds the texture stays, parked
 * (d3d_texture2d.shared_parked: the shared texture holds its wined3d texture), and is the texture the next
 * OpenSharedResource() of its device gives: a program that opens a texture for each frame it takes from it
 * (Unreal's Electra player) would have OpenGL make and delete two textures a frame otherwise. A keyed mutex
 * it holds is abandoned. Parked members go when the last other reference to the shared texture goes, or
 * with their device. A handle opens while some member has a reference.
 *
 * The handle is the kind Direct3D gives shared resources that are not NT handles: a number that stands for
 * the texture while it exists, which nothing closes. Another process cannot open it. A texture shared by
 * an NT handle (D3D11_RESOURCE_MISC_SHARED_NTHANDLE) has no such handle, and nothing opens it; its keyed
 * mutex is there for its own device. */
struct d3d_shared_texture
{
    struct list entry;              /* in d3d_shared_textures */
    HANDLE handle;
    struct list members;            /* struct d3d_texture2d, by shared_entry */
    UINT64 version;
    struct d3d_texture2d *writer;
    /* the keyed mutex; "abandoned": a member went away while it held the mutex */
    struct d3d_texture2d *owner;
    UINT64 key;
    BOOL abandoned;
};

LONG d3d_shared_texture_count = 0;

static struct list d3d_shared_textures = LIST_INIT(d3d_shared_textures);
static ULONG_PTR d3d_shared_next_handle;
static CONDITION_VARIABLE d3d_shared_cv = CONDITION_VARIABLE_INIT;
static CRITICAL_SECTION d3d_shared_cs;
static CRITICAL_SECTION_DEBUG d3d_shared_cs_debug =
{
    0, 0, &d3d_shared_cs,
    {&d3d_shared_cs_debug.ProcessLocksList, &d3d_shared_cs_debug.ProcessLocksList},
    0, 0, {(DWORD_PTR)(__FILE__ ": d3d_shared_cs")}
};
static CRITICAL_SECTION d3d_shared_cs = {&d3d_shared_cs_debug, -1, 0, 0, 0, 0};

/* What dxgi's resource answers IDXGIResource::GetSharedHandle() with (dlls/dxgi/resource.c). */
static const GUID wineskin_shared_handle_guid = {0x8d2a2c5e, 0x2a0f, 0x4c0c, {0x9a, 0x51, 0x3f, 0x4e, 0x6b, 0x1d, 0x77, 0x21}};

static inline struct d3d_texture2d *impl_from_IDXGIKeyedMutex(IDXGIKeyedMutex *iface)
{
    return CONTAINING_RECORD(iface, struct d3d_texture2d, IDXGIKeyedMutex_iface);
}

static BOOL d3d_texture2d_desc_is_shared(const D3D11_TEXTURE2D_DESC *desc)
{
    return !!(desc->MiscFlags & (D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX));
}

static struct d3d_texture2d *d3d_shared_texture_from_resource(ID3D11Resource *resource)
{
    D3D11_RESOURCE_DIMENSION dimension;
    struct d3d_texture2d *texture;

    if (!resource)
        return NULL;
    ID3D11Resource_GetType(resource, &dimension);
    if (dimension != D3D11_RESOURCE_DIMENSION_TEXTURE2D)
        return NULL;
    texture = unsafe_impl_from_ID3D11Texture2D((ID3D11Texture2D *)resource);
    return texture->shared ? texture : NULL;
}

static void d3d_texture2d_set_shared_handle(struct d3d_texture2d *texture, HANDLE handle)
{
    IDXGIResource *dxgi_resource;

    if (FAILED(IUnknown_QueryInterface(texture->dxgi_resource, &IID_IDXGIResource, (void **)&dxgi_resource)))
        return;
    IDXGIResource_SetPrivateData(dxgi_resource, &wineskin_shared_handle_guid, sizeof(handle), &handle);
    IDXGIResource_Release(dxgi_resource);
}

static void d3d_texture2d_leave_shared(struct d3d_texture2d *texture);

/* Makes "texture" a member of "shared", or of a new shared texture, in place of the one it is a member of.
 * The caller holds d3d_shared_cs, and tells dxgi's resource the handle after it has left it
 * (d3d_texture2d_set_shared_handle() takes wined3d's lock, which an object's destruction holds while it
 * waits for d3d_shared_cs). Returns FALSE when there is no memory. */
static BOOL d3d_texture2d_join_shared(struct d3d_texture2d *texture, struct d3d_shared_texture *shared)
{
    if (texture->shared)
        d3d_texture2d_leave_shared(texture);
    if (!shared)
    {
        if (!(shared = calloc(1, sizeof(*shared))))
            return FALSE;
        /* The low bits are those of the handles Windows gives; the handles count up. */
        if (!(texture->desc.MiscFlags & D3D11_RESOURCE_MISC_SHARED_NTHANDLE))
            shared->handle = (HANDLE)(ULONG_PTR)(0x40000002 | (++d3d_shared_next_handle << 2));
        list_init(&shared->members);
        list_add_tail(&d3d_shared_textures, &shared->entry);
    }
    texture->shared = shared;
    texture->shared_version = 0;
    list_add_tail(&shared->members, &texture->shared_entry);
    InterlockedIncrement(&d3d_shared_texture_count);
    TRACE("Texture %p is a member of shared texture %p (handle %p).\n", texture, shared, shared->handle);
    return TRUE;
}

/* Takes "texture" out of its shared texture; the caller holds d3d_shared_cs. */
static void d3d_texture2d_leave_shared(struct d3d_texture2d *texture)
{
    struct d3d_shared_texture *shared = texture->shared;

    list_remove(&texture->shared_entry);
    texture->shared = NULL;
    InterlockedDecrement(&d3d_shared_texture_count);
    if (shared->writer == texture)
        shared->writer = NULL;
    if (shared->owner == texture)
    {
        shared->owner = NULL;
        shared->abandoned = TRUE;
        WakeAllConditionVariable(&d3d_shared_cv);
    }
    if (list_empty(&shared->members))
    {
        list_remove(&shared->entry);
        free(shared);
    }
}

/* Copies "texture", its shared texture's writer, to its staging texture and waits until the copy is there;
 * the caller holds d3d_shared_cs. */
static void d3d_shared_texture_stage(struct d3d_texture2d *texture)
{
    struct wined3d_device_context *context;
    struct wined3d_map_desc map_desc;
    struct wined3d_resource *staging;

    if (!texture->shared_staging || texture->shared_staged == texture->shared->version)
        return;
    context = wined3d_device_get_immediate_context(impl_from_ID3D11Device5(texture->device)->wined3d_device);
    staging = wined3d_texture_get_resource(texture->shared_staging);
    wined3d_device_context_copy_resource(context, staging, wined3d_texture_get_resource(texture->wined3d_texture));
    if (SUCCEEDED(wined3d_device_context_map(context, staging, 0, &map_desc, NULL, WINED3D_MAP_READ)))
        wined3d_device_context_unmap(context, staging, 0);
    texture->shared_staged = texture->shared->version;
}

/* Brings "texture" up to date with its shared texture's writer; the caller holds d3d_shared_cs. */
static void d3d_shared_texture_pull(struct d3d_texture2d *texture)
{
    struct d3d_shared_texture *shared = texture->shared;
    struct wined3d_device_context *src_context, *dst_context;
    struct wined3d_resource *staging, *dst_resource;
    struct d3d_texture2d *src = shared->writer;
    unsigned int i, level, sub_resource_count;
    struct wined3d_map_desc map_desc;
    struct wined3d_box box;

    if (texture->shared_version == shared->version)
        return;
    texture->shared_version = shared->version;
    if (!src || src == texture)
        return;
    if (!src->shared_staging)
    {
        FIXME("Texture %p has no staging texture; texture %p keeps what it has.\n", src, texture);
        return;
    }

    TRACE("Texture %p takes version %s of shared texture %p from texture %p.\n",
            texture, wine_dbgstr_longlong(shared->version), shared, src);

    src_context = wined3d_device_get_immediate_context(impl_from_ID3D11Device5(src->device)->wined3d_device);
    dst_context = wined3d_device_get_immediate_context(impl_from_ID3D11Device5(texture->device)->wined3d_device);
    staging = wined3d_texture_get_resource(src->shared_staging);
    dst_resource = wined3d_texture_get_resource(texture->wined3d_texture);
    d3d_shared_texture_stage(src);
    sub_resource_count = texture->desc.MipLevels * texture->desc.ArraySize;
    for (i = 0; i < sub_resource_count; ++i)
    {
        if (FAILED(wined3d_device_context_map(src_context, staging, i, &map_desc, NULL, WINED3D_MAP_READ)))
        {
            ERR("Failed to map sub-resource %u of the staging texture of texture %p.\n", i, src);
            continue;
        }
        level = i % texture->desc.MipLevels;
        wined3d_box_set(&box, 0, 0, max(1, texture->desc.Width >> level), max(1, texture->desc.Height >> level), 0, 1);
        wined3d_device_context_update_sub_resource(dst_context, dst_resource, i, &box,
                map_desc.data, map_desc.row_pitch, map_desc.slice_pitch, 0);
        wined3d_device_context_unmap(src_context, staging, i);
    }
}

/* "texture" holds a new version of its shared texture; the caller holds d3d_shared_cs. */
static void d3d_shared_texture_set_writer(struct d3d_texture2d *texture)
{
    struct d3d_shared_texture *shared = texture->shared;

    texture->shared_version = ++shared->version;
    shared->writer = texture;
    texture->shared_dirty = FALSE;
}

/* Whether "texture" may hold what no other member has: see struct d3d_shared_texture. The caller holds
 * d3d_shared_cs. */
static BOOL d3d_shared_texture_drawn_to(struct d3d_texture2d *texture)
{
    return texture->shared_dirty || d3d_device_draws_to_texture(impl_from_ID3D11Device5(texture->device), texture);
}

/* "resource" is about to be read: the source of a copy, or with a view bound. */
void d3d_shared_texture_read(ID3D11Resource *resource)
{
    struct d3d_texture2d *texture;

    if (!(texture = d3d_shared_texture_from_resource(resource)))
        return;
    EnterCriticalSection(&d3d_shared_cs);
    d3d_shared_texture_pull(texture);
    LeaveCriticalSection(&d3d_shared_cs);
}

/* "resource" is about to be written by a copy or an update. What it holds is brought up to date first, for
 * a write that leaves part of it as it is. */
void d3d_shared_texture_written(ID3D11Resource *resource)
{
    struct d3d_texture2d *texture;

    if (!(texture = d3d_shared_texture_from_resource(resource)))
        return;
    EnterCriticalSection(&d3d_shared_cs);
    d3d_shared_texture_pull(texture);
    d3d_shared_texture_set_writer(texture);
    LeaveCriticalSection(&d3d_shared_cs);
}

/* A render target, depth-stencil or unordered access view of "resource" is bound or cleared: what it holds is
 * brought up to date, and it counts as drawn to. */
void d3d_shared_texture_drawn(ID3D11Resource *resource)
{
    struct d3d_texture2d *texture;

    if (!(texture = d3d_shared_texture_from_resource(resource)))
        return;
    EnterCriticalSection(&d3d_shared_cs);
    d3d_shared_texture_pull(texture);
    texture->shared_dirty = TRUE;
    LeaveCriticalSection(&d3d_shared_cs);
}

/* The context of "device" is flushed: what was drawn to its shared textures without a keyed mutex is what
 * other devices see from here on. */
void d3d_shared_textures_flush(ID3D11Device5 *device)
{
    struct d3d_shared_texture *shared;
    struct d3d_texture2d *texture;

    EnterCriticalSection(&d3d_shared_cs);
    LIST_FOR_EACH_ENTRY(shared, &d3d_shared_textures, struct d3d_shared_texture, entry)
    {
        LIST_FOR_EACH_ENTRY(texture, &shared->members, struct d3d_texture2d, shared_entry)
        {
            if (texture->device != device || (texture->desc.MiscFlags & D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX)
                    || !d3d_shared_texture_drawn_to(texture))
                continue;
            d3d_shared_texture_set_writer(texture);
        }
    }
    LeaveCriticalSection(&d3d_shared_cs);
}

/* Takes a parked member of "shared", or of any shared texture when "device" is given, one of that device,
 * out of its parking; the caller holds d3d_shared_cs and releases the member's wined3d texture after leaving
 * it. */
static struct d3d_texture2d *d3d_shared_texture_unpark_one(struct d3d_shared_texture *shared, ID3D11Device5 *device)
{
    struct d3d_shared_texture *cur;
    struct d3d_texture2d *member;

    LIST_FOR_EACH_ENTRY(cur, &d3d_shared_textures, struct d3d_shared_texture, entry)
    {
        if (shared && cur != shared)
            continue;
        LIST_FOR_EACH_ENTRY(member, &cur->members, struct d3d_texture2d, shared_entry)
        {
            if (member->shared_parked && (!device || member->device == device))
            {
                member->shared_parked = FALSE;
                return member;
            }
        }
    }
    return NULL;
}

static struct d3d_texture2d *d3d_shared_texture_live_member(struct d3d_shared_texture *shared,
        const struct d3d_texture2d *except)
{
    struct d3d_texture2d *member;

    LIST_FOR_EACH_ENTRY(member, &shared->members, struct d3d_texture2d, shared_entry)
    {
        if (member != except && member->refcount)
            return member;
    }
    return NULL;
}

/* "texture" is about to go, or to be parked: a member with a reference takes over what it holds, if it is
 * the writer or was drawn to. The caller holds d3d_shared_cs. */
static void d3d_shared_texture_hand_over(struct d3d_texture2d *texture, struct d3d_texture2d *live)
{
    struct d3d_shared_texture *shared = texture->shared;

    if (shared->writer != texture && d3d_shared_texture_drawn_to(texture))
        d3d_shared_texture_set_writer(texture);
    if (shared->writer == texture)
    {
        d3d_shared_texture_pull(live);
        shared->writer = live;
    }
}

/* The last reference to "texture" goes. While a member of another device has a reference, that one takes
 * over what "texture" holds, a keyed mutex "texture" holds is abandoned, and "texture" is parked: returns
 * TRUE then, and the texture keeps its wined3d texture. Otherwise the shared texture's parked members go;
 * the lock is released around each one's release, and a member that got a reference meanwhile
 * (d3d_shared_texture_open() of a parked one) is found when it is taken again. When this returns FALSE no
 * member has a reference, and d3d_shared_texture_open() makes none until one has. */
static BOOL d3d_shared_texture_release_member(struct d3d_texture2d *texture)
{
    struct d3d_texture2d *other, *live;
    struct d3d_shared_texture *shared;

    EnterCriticalSection(&d3d_shared_cs);
    if (!(shared = texture->shared) || texture->shared_parked)
    {
        /* A parked member that was referenced again through one of its views stays parked. */
        LeaveCriticalSection(&d3d_shared_cs);
        return FALSE;
    }
    for (;;)
    {
        if ((live = d3d_shared_texture_live_member(shared, texture)))
        {
            d3d_shared_texture_hand_over(texture, live);
            if (shared->owner == texture)
            {
                shared->owner = NULL;
                shared->abandoned = TRUE;
                WakeAllConditionVariable(&d3d_shared_cv);
            }
            texture->shared_parked = TRUE;
            LeaveCriticalSection(&d3d_shared_cs);
            return TRUE;
        }
        if (!(other = d3d_shared_texture_unpark_one(shared, NULL)))
            break;
        /* "shared" is there while "texture" is a member. */
        LeaveCriticalSection(&d3d_shared_cs);
        wined3d_texture_decref(other->wined3d_texture);
        EnterCriticalSection(&d3d_shared_cs);
    }
    LeaveCriticalSection(&d3d_shared_cs);
    return FALSE;
}

/* "device" goes: so do the parked members it has. */
void d3d_shared_textures_release_device(ID3D11Device5 *device)
{
    struct d3d_texture2d *member, *live;

    EnterCriticalSection(&d3d_shared_cs);
    while ((member = d3d_shared_texture_unpark_one(NULL, device)))
    {
        if ((live = d3d_shared_texture_live_member(member->shared, member)))
            d3d_shared_texture_hand_over(member, live);
        LeaveCriticalSection(&d3d_shared_cs);
        wined3d_texture_decref(member->wined3d_texture);
        EnterCriticalSection(&d3d_shared_cs);
    }
    LeaveCriticalSection(&d3d_shared_cs);
}

static struct d3d_shared_texture *d3d_shared_texture_from_handle(HANDLE handle)
{
    struct d3d_shared_texture *shared;

    LIST_FOR_EACH_ENTRY(shared, &d3d_shared_textures, struct d3d_shared_texture, entry)
    {
        if (shared->handle && shared->handle == handle)
            return shared;
    }
    return NULL;
}

HRESULT d3d_shared_texture_open(struct d3d_device *device, HANDLE handle, REFIID iid, void **out)
{
    struct d3d_texture2d *member, *texture = NULL;
    struct d3d_shared_texture *shared;
    D3D11_TEXTURE2D_DESC desc;
    BOOL unparked = FALSE;
    HRESULT hr;

    *out = NULL;
    EnterCriticalSection(&d3d_shared_cs);
    if (!(shared = d3d_shared_texture_from_handle(handle)) || !d3d_shared_texture_live_member(shared, NULL))
    {
        LeaveCriticalSection(&d3d_shared_cs);
        WARN("Handle %p is not a shared texture of this process that something refers to.\n", handle);
        return E_INVALIDARG;
    }
    /* An open of the device that has it already is that device's texture. */
    LIST_FOR_EACH_ENTRY(member, &shared->members, struct d3d_texture2d, shared_entry)
    {
        if (member->device == &device->ID3D11Device5_iface && (member->refcount || member->shared_parked))
        {
            texture = member;
            ID3D11Texture2D_AddRef(&texture->ID3D11Texture2D_iface);
            unparked = texture->shared_parked;
            texture->shared_parked = FALSE;
            break;
        }
    }
    member = LIST_ENTRY(list_head(&shared->members), struct d3d_texture2d, shared_entry);
    desc = member->desc;
    LeaveCriticalSection(&d3d_shared_cs);
    /* The reference the parked member's wined3d texture was held by. */
    if (unparked)
        wined3d_texture_decref(texture->wined3d_texture);

    if (!texture)
    {
        /* The new texture is a shared texture of its own until it joins the one of the handle, if that is
         * still there. */
        if (FAILED(hr = d3d_texture2d_create(device, &desc, NULL, FALSE, NULL, &texture)))
            return hr;
        EnterCriticalSection(&d3d_shared_cs);
        if ((shared = d3d_shared_texture_from_handle(handle)) && d3d_shared_texture_live_member(shared, NULL)
                && texture->shared)
            d3d_texture2d_join_shared(texture, shared);
        else
            shared = NULL;
        LeaveCriticalSection(&d3d_shared_cs);
        if (!shared)
        {
            ID3D11Texture2D_Release(&texture->ID3D11Texture2D_iface);
            return E_INVALIDARG;
        }
        d3d_texture2d_set_shared_handle(texture, handle);
    }
    hr = ID3D11Texture2D_QueryInterface(&texture->ID3D11Texture2D_iface, iid, out);
    ID3D11Texture2D_Release(&texture->ID3D11Texture2D_iface);
    return hr;
}

static HRESULT STDMETHODCALLTYPE d3d_keyed_mutex_QueryInterface(IDXGIKeyedMutex *iface, REFIID iid, void **out)
{
    struct d3d_texture2d *texture = impl_from_IDXGIKeyedMutex(iface);

    return ID3D11Texture2D_QueryInterface(&texture->ID3D11Texture2D_iface, iid, out);
}

static ULONG STDMETHODCALLTYPE d3d_keyed_mutex_AddRef(IDXGIKeyedMutex *iface)
{
    struct d3d_texture2d *texture = impl_from_IDXGIKeyedMutex(iface);

    return ID3D11Texture2D_AddRef(&texture->ID3D11Texture2D_iface);
}

static ULONG STDMETHODCALLTYPE d3d_keyed_mutex_Release(IDXGIKeyedMutex *iface)
{
    struct d3d_texture2d *texture = impl_from_IDXGIKeyedMutex(iface);

    return ID3D11Texture2D_Release(&texture->ID3D11Texture2D_iface);
}

static HRESULT STDMETHODCALLTYPE d3d_keyed_mutex_SetPrivateData(IDXGIKeyedMutex *iface,
        REFGUID guid, UINT data_size, const void *data)
{
    struct d3d_texture2d *texture = impl_from_IDXGIKeyedMutex(iface);

    return ID3D11Texture2D_SetPrivateData(&texture->ID3D11Texture2D_iface, guid, data_size, data);
}

static HRESULT STDMETHODCALLTYPE d3d_keyed_mutex_SetPrivateDataInterface(IDXGIKeyedMutex *iface,
        REFGUID guid, const IUnknown *object)
{
    struct d3d_texture2d *texture = impl_from_IDXGIKeyedMutex(iface);

    return ID3D11Texture2D_SetPrivateDataInterface(&texture->ID3D11Texture2D_iface, guid, object);
}

static HRESULT STDMETHODCALLTYPE d3d_keyed_mutex_GetPrivateData(IDXGIKeyedMutex *iface,
        REFGUID guid, UINT *data_size, void *data)
{
    struct d3d_texture2d *texture = impl_from_IDXGIKeyedMutex(iface);

    return ID3D11Texture2D_GetPrivateData(&texture->ID3D11Texture2D_iface, guid, data_size, data);
}

static HRESULT STDMETHODCALLTYPE d3d_keyed_mutex_GetParent(IDXGIKeyedMutex *iface, REFIID iid, void **parent)
{
    struct d3d_texture2d *texture = impl_from_IDXGIKeyedMutex(iface);
    IDXGIResource *dxgi_resource;
    HRESULT hr;

    if (FAILED(hr = IUnknown_QueryInterface(texture->dxgi_resource, &IID_IDXGIResource, (void **)&dxgi_resource)))
        return hr;
    hr = IDXGIResource_GetParent(dxgi_resource, iid, parent);
    IDXGIResource_Release(dxgi_resource);
    return hr;
}

static HRESULT STDMETHODCALLTYPE d3d_keyed_mutex_GetDevice(IDXGIKeyedMutex *iface, REFIID iid, void **device)
{
    struct d3d_texture2d *texture = impl_from_IDXGIKeyedMutex(iface);

    return ID3D11Device5_QueryInterface(texture->device, iid, device);
}

static HRESULT STDMETHODCALLTYPE d3d_keyed_mutex_AcquireSync(IDXGIKeyedMutex *iface, UINT64 key, DWORD milliseconds)
{
    struct d3d_texture2d *texture = impl_from_IDXGIKeyedMutex(iface);
    DWORD start = GetTickCount(), elapsed;
    struct d3d_shared_texture *shared;

    TRACE("iface %p, key %s, milliseconds %lu.\n", iface, wine_dbgstr_longlong(key), milliseconds);

    EnterCriticalSection(&d3d_shared_cs);
    if (!(shared = texture->shared))
    {
        LeaveCriticalSection(&d3d_shared_cs);
        return E_FAIL;
    }
    if (shared->owner == texture)
    {
        LeaveCriticalSection(&d3d_shared_cs);
        WARN("Texture %p holds the mutex already.\n", texture);
        return DXGI_ERROR_INVALID_CALL;
    }
    while (shared->abandoned || shared->owner || shared->key != key)
    {
        if (shared->abandoned)
        {
            LeaveCriticalSection(&d3d_shared_cs);
            return WAIT_ABANDONED;
        }
        elapsed = GetTickCount() - start;
        if (milliseconds != INFINITE && elapsed >= milliseconds)
        {
            LeaveCriticalSection(&d3d_shared_cs);
            return WAIT_TIMEOUT;
        }
        SleepConditionVariableCS(&d3d_shared_cv, &d3d_shared_cs,
                milliseconds == INFINITE ? INFINITE : milliseconds - elapsed);
        if (texture->shared != shared)
        {
            LeaveCriticalSection(&d3d_shared_cs);
            return E_FAIL;
        }
    }
    shared->owner = texture;
    d3d_shared_texture_pull(texture);
    LeaveCriticalSection(&d3d_shared_cs);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE d3d_keyed_mutex_ReleaseSync(IDXGIKeyedMutex *iface, UINT64 key)
{
    struct d3d_texture2d *texture = impl_from_IDXGIKeyedMutex(iface);
    struct d3d_shared_texture *shared;

    TRACE("iface %p, key %s.\n", iface, wine_dbgstr_longlong(key));

    EnterCriticalSection(&d3d_shared_cs);
    if (!(shared = texture->shared) || shared->owner != texture)
    {
        LeaveCriticalSection(&d3d_shared_cs);
        WARN("Texture %p does not hold the mutex.\n", texture);
        return DXGI_ERROR_INVALID_CALL;
    }
    /* What was drawn to it while it was held is in its wined3d texture. */
    if (d3d_shared_texture_drawn_to(texture))
        d3d_shared_texture_set_writer(texture);
    shared->owner = NULL;
    shared->key = key;
    WakeAllConditionVariable(&d3d_shared_cv);
    if (shared->writer == texture)
        d3d_shared_texture_stage(texture);
    LeaveCriticalSection(&d3d_shared_cs);
    return S_OK;
}

static const struct IDXGIKeyedMutexVtbl d3d_keyed_mutex_vtbl =
{
    /* IUnknown methods */
    d3d_keyed_mutex_QueryInterface,
    d3d_keyed_mutex_AddRef,
    d3d_keyed_mutex_Release,
    /* IDXGIObject methods */
    d3d_keyed_mutex_SetPrivateData,
    d3d_keyed_mutex_SetPrivateDataInterface,
    d3d_keyed_mutex_GetPrivateData,
    d3d_keyed_mutex_GetParent,
    /* IDXGIDeviceSubObject methods */
    d3d_keyed_mutex_GetDevice,
    /* IDXGIKeyedMutex methods */
    d3d_keyed_mutex_AcquireSync,
    d3d_keyed_mutex_ReleaseSync,
};

static HRESULT STDMETHODCALLTYPE d3d11_texture2d_QueryInterface(ID3D11Texture2D *iface, REFIID riid, void **object)
{
    struct d3d_texture2d *texture = impl_from_ID3D11Texture2D(iface);
    HRESULT hr;

    TRACE("iface %p, riid %s, object %p.\n", iface, debugstr_guid(riid), object);

    if (IsEqualGUID(riid, &IID_ID3D11Texture2D)
            || IsEqualGUID(riid, &IID_ID3D11Resource)
            || IsEqualGUID(riid, &IID_ID3D11DeviceChild)
            || IsEqualGUID(riid, &IID_IUnknown))
    {
        *object = &texture->ID3D11Texture2D_iface;
        IUnknown_AddRef((IUnknown *)*object);
        return S_OK;
    }
    else if (IsEqualGUID(riid, &IID_ID3D10Texture2D)
            || IsEqualGUID(riid, &IID_ID3D10Resource)
            || IsEqualGUID(riid, &IID_ID3D10DeviceChild))
    {
        *object = &texture->ID3D10Texture2D_iface;
        IUnknown_AddRef((IUnknown *)*object);
        return S_OK;
    }
    /* WINESKIN: see struct d3d_shared_texture */
    else if (IsEqualGUID(riid, &IID_IDXGIKeyedMutex) && texture->shared
            && (texture->desc.MiscFlags & D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX))
    {
        *object = &texture->IDXGIKeyedMutex_iface;
        IUnknown_AddRef((IUnknown *)*object);
        return S_OK;
    }

    TRACE("Forwarding to dxgi resource.\n");

    if (FAILED(hr = IUnknown_QueryInterface(texture->dxgi_resource, riid, object)))
    {
        WARN("%s not implemented, returning %#lx.\n", debugstr_guid(riid), hr);
        *object = NULL;
    }

    return hr;
}

static ULONG STDMETHODCALLTYPE d3d11_texture2d_AddRef(ID3D11Texture2D *iface)
{
    struct d3d_texture2d *texture = impl_from_ID3D11Texture2D(iface);
    BOOL wrapper = !!texture->wrapper.object;
    ULONG refcount;

    if (wrapper)
        wined3d_mutex_lock();
    refcount = InterlockedIncrement(&texture->refcount);

    TRACE("%p increasing refcount to %lu.\n", texture, refcount);

    if (refcount == 1)
    {
        ID3D11Device5_AddRef(texture->device);
        wined3d_texture_incref(texture->wined3d_texture);
        if (texture->swapchain)
            wined3d_swapchain_incref(texture->swapchain);
        if (wrapper)
            ++texture->wrapper.holds;
    }
    if (wrapper)
        wined3d_mutex_unlock();

    return refcount;
}

static ULONG STDMETHODCALLTYPE d3d11_texture2d_Release(ID3D11Texture2D *iface)
{
    struct d3d_texture2d *texture = impl_from_ID3D11Texture2D(iface);
    BOOL wrapper = !!texture->wrapper.object;
    ULONG refcount;

    if (wrapper)
        wined3d_mutex_lock();
    refcount = InterlockedDecrement(&texture->refcount);

    TRACE("%p decreasing refcount to %lu.\n", texture, refcount);

    if (!refcount)
    {
        ID3D11Device5 *device = texture->device;
        if (texture->swapchain)
            wined3d_swapchain_decref(texture->swapchain);
        /* WINESKIN: see struct d3d_shared_texture */
        if (texture->shared && !wrapper && d3d_shared_texture_release_member(texture))
        {
            ID3D11Device5_Release(device);
            return refcount;
        }
        /* Releasing the texture may free the d3d11 object, so do not access it
         * after releasing the texture. */
        wined3d_texture_decref(texture->wined3d_texture);
        if (wrapper)
        {
            d3d_wrapper_unhold(&texture->wrapper);
            wined3d_mutex_unlock();
        }
        /* Release the device last, it may cause the wined3d device to be
         * destroyed. */
        ID3D11Device5_Release(device);
    }
    else if (wrapper)
    {
        wined3d_mutex_unlock();
    }

    return refcount;
}

static void STDMETHODCALLTYPE d3d11_texture2d_GetDevice(ID3D11Texture2D *iface, ID3D11Device **device)
{
    struct d3d_texture2d *texture = impl_from_ID3D11Texture2D(iface);

    TRACE("iface %p, device %p.\n", iface, device);

    *device = (ID3D11Device *)texture->device;
    ID3D11Device_AddRef(*device);
}

static HRESULT STDMETHODCALLTYPE d3d11_texture2d_GetPrivateData(ID3D11Texture2D *iface,
        REFGUID guid, UINT *data_size, void *data)
{
    struct d3d_texture2d *texture = impl_from_ID3D11Texture2D(iface);
    IDXGIResource *dxgi_resource;
    HRESULT hr;

    TRACE("iface %p, guid %s, data_size %p, data %p.\n", iface, debugstr_guid(guid), data_size, data);

    if (SUCCEEDED(hr = IUnknown_QueryInterface(texture->dxgi_resource, &IID_IDXGIResource, (void **)&dxgi_resource)))
    {
        hr = IDXGIResource_GetPrivateData(dxgi_resource, guid, data_size, data);
        IDXGIResource_Release(dxgi_resource);
    }

    return hr;
}

static HRESULT STDMETHODCALLTYPE d3d11_texture2d_SetPrivateData(ID3D11Texture2D *iface,
        REFGUID guid, UINT data_size, const void *data)
{
    struct d3d_texture2d *texture = impl_from_ID3D11Texture2D(iface);
    IDXGIResource *dxgi_resource;
    HRESULT hr;

    TRACE("iface %p, guid %s, data_size %u, data %p.\n", iface, debugstr_guid(guid), data_size, data);

    if (SUCCEEDED(hr = IUnknown_QueryInterface(texture->dxgi_resource, &IID_IDXGIResource, (void **)&dxgi_resource)))
    {
        hr = IDXGIResource_SetPrivateData(dxgi_resource, guid, data_size, data);
        IDXGIResource_Release(dxgi_resource);
    }

    return hr;
}

static HRESULT STDMETHODCALLTYPE d3d11_texture2d_SetPrivateDataInterface(ID3D11Texture2D *iface,
        REFGUID guid, const IUnknown *data)
{
    struct d3d_texture2d *texture = impl_from_ID3D11Texture2D(iface);
    IDXGIResource *dxgi_resource;
    HRESULT hr;

    TRACE("iface %p, guid %s, data %p.\n", iface, debugstr_guid(guid), data);

    if (SUCCEEDED(hr = IUnknown_QueryInterface(texture->dxgi_resource, &IID_IDXGIResource, (void **)&dxgi_resource)))
    {
        hr = IDXGIResource_SetPrivateDataInterface(dxgi_resource, guid, data);
        IDXGIResource_Release(dxgi_resource);
    }

    return hr;
}

static void STDMETHODCALLTYPE d3d11_texture2d_GetType(ID3D11Texture2D *iface,
        D3D11_RESOURCE_DIMENSION *resource_dimension)
{
    TRACE("iface %p, resource_dimension %p.\n", iface, resource_dimension);

    *resource_dimension = D3D11_RESOURCE_DIMENSION_TEXTURE2D;
}

static void STDMETHODCALLTYPE d3d11_texture2d_SetEvictionPriority(ID3D11Texture2D *iface, UINT eviction_priority)
{
    FIXME("iface %p, eviction_priority %#x stub!\n", iface, eviction_priority);
}

static UINT STDMETHODCALLTYPE d3d11_texture2d_GetEvictionPriority(ID3D11Texture2D *iface)
{
    FIXME("iface %p stub!\n", iface);

    return 0;
}

static void STDMETHODCALLTYPE d3d11_texture2d_GetDesc(ID3D11Texture2D *iface, D3D11_TEXTURE2D_DESC *desc)
{
    struct d3d_texture2d *texture = impl_from_ID3D11Texture2D(iface);
    struct wined3d_resource_desc wined3d_desc;

    TRACE("iface %p, desc %p.\n", iface, desc);

    *desc = texture->desc;

    wined3d_mutex_lock();
    wined3d_resource_get_desc(wined3d_texture_get_resource(texture->wined3d_texture), &wined3d_desc);
    wined3d_mutex_unlock();

    /* FIXME: Resizing swapchain buffers can cause these to change. We'd like
     * to get everything from wined3d, but e.g. bind flags don't exist as such
     * there (yet). */
    desc->Width = wined3d_desc.width;
    desc->Height = wined3d_desc.height;
    desc->Format = dxgi_format_from_wined3dformat(wined3d_desc.format);
    desc->SampleDesc.Count = wined3d_desc.multisample_type == WINED3D_MULTISAMPLE_NONE
        ? 1 : wined3d_desc.multisample_type;
    desc->SampleDesc.Quality = wined3d_desc.multisample_quality;
}

static const struct ID3D11Texture2DVtbl d3d11_texture2d_vtbl =
{
    /* IUnknown methods */
    d3d11_texture2d_QueryInterface,
    d3d11_texture2d_AddRef,
    d3d11_texture2d_Release,
    /* ID3D11DeviceChild methods */
    d3d11_texture2d_GetDevice,
    d3d11_texture2d_GetPrivateData,
    d3d11_texture2d_SetPrivateData,
    d3d11_texture2d_SetPrivateDataInterface,
    /* ID3D11Resource methods */
    d3d11_texture2d_GetType,
    d3d11_texture2d_SetEvictionPriority,
    d3d11_texture2d_GetEvictionPriority,
    /* ID3D11Texture2D methods */
    d3d11_texture2d_GetDesc,
};

struct d3d_texture2d *unsafe_impl_from_ID3D11Texture2D(ID3D11Texture2D *iface)
{
    if (!iface)
        return NULL;
    assert(iface->lpVtbl == &d3d11_texture2d_vtbl);
    return CONTAINING_RECORD(iface, struct d3d_texture2d, ID3D11Texture2D_iface);
}

/* IUnknown methods */

static inline struct d3d_texture2d *impl_from_ID3D10Texture2D(ID3D10Texture2D *iface)
{
    return CONTAINING_RECORD(iface, struct d3d_texture2d, ID3D10Texture2D_iface);
}

static HRESULT STDMETHODCALLTYPE d3d10_texture2d_QueryInterface(ID3D10Texture2D *iface, REFIID riid, void **object)
{
    struct d3d_texture2d *texture = impl_from_ID3D10Texture2D(iface);

    TRACE("iface %p, riid %s, object %p.\n", iface, debugstr_guid(riid), object);

    return d3d11_texture2d_QueryInterface(&texture->ID3D11Texture2D_iface, riid, object);
}

static ULONG STDMETHODCALLTYPE d3d10_texture2d_AddRef(ID3D10Texture2D *iface)
{
    struct d3d_texture2d *texture = impl_from_ID3D10Texture2D(iface);

    TRACE("iface %p.\n", iface);

    return d3d11_texture2d_AddRef(&texture->ID3D11Texture2D_iface);
}

static void STDMETHODCALLTYPE d3d_texture2d_wined3d_object_released(void *parent)
{
    struct d3d_texture2d *texture = parent;

    /* WINESKIN: see struct d3d_shared_texture */
    EnterCriticalSection(&d3d_shared_cs);
    if (texture->shared)
        d3d_texture2d_leave_shared(texture);
    LeaveCriticalSection(&d3d_shared_cs);
    if (texture->shared_staging)
        wined3d_texture_decref(texture->shared_staging);

    if (texture->dxgi_resource) IUnknown_Release(texture->dxgi_resource);
    free(texture);
}

static ULONG STDMETHODCALLTYPE d3d10_texture2d_Release(ID3D10Texture2D *iface)
{
    struct d3d_texture2d *texture = impl_from_ID3D10Texture2D(iface);

    TRACE("iface %p.\n", iface);

    return d3d11_texture2d_Release(&texture->ID3D11Texture2D_iface);
}

/* ID3D10DeviceChild methods */

static void STDMETHODCALLTYPE d3d10_texture2d_GetDevice(ID3D10Texture2D *iface, ID3D10Device **device)
{
    struct d3d_texture2d *texture = impl_from_ID3D10Texture2D(iface);

    TRACE("iface %p, device %p.\n", iface, device);

    ID3D11Device5_QueryInterface(texture->device, &IID_ID3D10Device, (void **)device);
}

static HRESULT STDMETHODCALLTYPE d3d10_texture2d_GetPrivateData(ID3D10Texture2D *iface,
        REFGUID guid, UINT *data_size, void *data)
{
    struct d3d_texture2d *texture = impl_from_ID3D10Texture2D(iface);

    TRACE("iface %p, guid %s, data_size %p, data %p.\n", iface, debugstr_guid(guid), data_size, data);

    return d3d11_texture2d_GetPrivateData(&texture->ID3D11Texture2D_iface, guid, data_size, data);
}

static HRESULT STDMETHODCALLTYPE d3d10_texture2d_SetPrivateData(ID3D10Texture2D *iface,
        REFGUID guid, UINT data_size, const void *data)
{
    struct d3d_texture2d *texture = impl_from_ID3D10Texture2D(iface);

    TRACE("iface %p, guid %s, data_size %u, data %p.\n", iface, debugstr_guid(guid), data_size, data);

    return d3d11_texture2d_SetPrivateData(&texture->ID3D11Texture2D_iface, guid, data_size, data);
}

static HRESULT STDMETHODCALLTYPE d3d10_texture2d_SetPrivateDataInterface(ID3D10Texture2D *iface,
        REFGUID guid, const IUnknown *data)
{
    struct d3d_texture2d *texture = impl_from_ID3D10Texture2D(iface);

    TRACE("iface %p, guid %s, data %p.\n", iface, debugstr_guid(guid), data);

    return d3d11_texture2d_SetPrivateDataInterface(&texture->ID3D11Texture2D_iface, guid, data);
}

/* ID3D10Resource methods */

static void STDMETHODCALLTYPE d3d10_texture2d_GetType(ID3D10Texture2D *iface,
        D3D10_RESOURCE_DIMENSION *resource_dimension)
{
    TRACE("iface %p, resource_dimension %p\n", iface, resource_dimension);

    *resource_dimension = D3D10_RESOURCE_DIMENSION_TEXTURE2D;
}

static void STDMETHODCALLTYPE d3d10_texture2d_SetEvictionPriority(ID3D10Texture2D *iface, UINT eviction_priority)
{
    FIXME("iface %p, eviction_priority %u stub!\n", iface, eviction_priority);
}

static UINT STDMETHODCALLTYPE d3d10_texture2d_GetEvictionPriority(ID3D10Texture2D *iface)
{
    FIXME("iface %p stub!\n", iface);

    return 0;
}

/* ID3D10Texture2D methods */

static HRESULT STDMETHODCALLTYPE d3d10_texture2d_Map(ID3D10Texture2D *iface, UINT sub_resource_idx,
        D3D10_MAP map_type, UINT map_flags, D3D10_MAPPED_TEXTURE2D *mapped_texture)
{
    struct d3d_texture2d *texture = impl_from_ID3D10Texture2D(iface);
    struct wined3d_map_desc wined3d_map_desc;
    HRESULT hr;

    TRACE("iface %p, sub_resource_idx %u, map_type %u, map_flags %#x, mapped_texture %p.\n",
            iface, sub_resource_idx, map_type, map_flags, mapped_texture);

    if (map_flags)
        FIXME("Ignoring map_flags %#x.\n", map_flags);

    if (SUCCEEDED(hr = wined3d_resource_map(wined3d_texture_get_resource(texture->wined3d_texture), sub_resource_idx,
            &wined3d_map_desc, NULL, wined3d_map_flags_from_d3d10_map_type(map_type))))
    {
        mapped_texture->pData = wined3d_map_desc.data;
        mapped_texture->RowPitch = wined3d_map_desc.row_pitch;
    }

    return hr;
}

static void STDMETHODCALLTYPE d3d10_texture2d_Unmap(ID3D10Texture2D *iface, UINT sub_resource_idx)
{
    struct d3d_texture2d *texture = impl_from_ID3D10Texture2D(iface);

    TRACE("iface %p, sub_resource_idx %u.\n", iface, sub_resource_idx);

    wined3d_resource_unmap(wined3d_texture_get_resource(texture->wined3d_texture), sub_resource_idx);
}

static void STDMETHODCALLTYPE d3d10_texture2d_GetDesc(ID3D10Texture2D *iface, D3D10_TEXTURE2D_DESC *desc)
{
    struct d3d_texture2d *texture = impl_from_ID3D10Texture2D(iface);
    D3D11_TEXTURE2D_DESC d3d11_desc;

    TRACE("iface %p, desc %p\n", iface, desc);

    d3d11_texture2d_GetDesc(&texture->ID3D11Texture2D_iface, &d3d11_desc);

    desc->Width = d3d11_desc.Width;
    desc->Height = d3d11_desc.Height;
    desc->MipLevels = d3d11_desc.MipLevels;
    desc->ArraySize = d3d11_desc.ArraySize;
    desc->Format = d3d11_desc.Format;
    desc->SampleDesc = d3d11_desc.SampleDesc;
    desc->Usage = d3d10_usage_from_d3d11_usage(d3d11_desc.Usage);
    desc->BindFlags = d3d10_bind_flags_from_d3d11_bind_flags(d3d11_desc.BindFlags);
    desc->CPUAccessFlags = d3d10_cpu_access_flags_from_d3d11_cpu_access_flags(d3d11_desc.CPUAccessFlags);
    desc->MiscFlags = d3d10_resource_misc_flags_from_d3d11_resource_misc_flags(d3d11_desc.MiscFlags);
}

static const struct ID3D10Texture2DVtbl d3d10_texture2d_vtbl =
{
    /* IUnknown methods */
    d3d10_texture2d_QueryInterface,
    d3d10_texture2d_AddRef,
    d3d10_texture2d_Release,
    /* ID3D10DeviceChild methods */
    d3d10_texture2d_GetDevice,
    d3d10_texture2d_GetPrivateData,
    d3d10_texture2d_SetPrivateData,
    d3d10_texture2d_SetPrivateDataInterface,
    /* ID3D10Resource methods */
    d3d10_texture2d_GetType,
    d3d10_texture2d_SetEvictionPriority,
    d3d10_texture2d_GetEvictionPriority,
    /* ID3D10Texture2D methods */
    d3d10_texture2d_Map,
    d3d10_texture2d_Unmap,
    d3d10_texture2d_GetDesc,
};

struct d3d_texture2d *unsafe_impl_from_ID3D10Texture2D(ID3D10Texture2D *iface)
{
    if (!iface)
        return NULL;
    assert(iface->lpVtbl == &d3d10_texture2d_vtbl);
    return CONTAINING_RECORD(iface, struct d3d_texture2d, ID3D10Texture2D_iface);
}

static const struct wined3d_parent_ops d3d_texture2d_wined3d_parent_ops =
{
    d3d_texture2d_wined3d_object_released,
};

static BOOL is_gdi_compatible_texture(const D3D11_TEXTURE2D_DESC *desc)
{
    if (!(desc->Format == DXGI_FORMAT_B8G8R8A8_UNORM
            || desc->Format == DXGI_FORMAT_B8G8R8A8_TYPELESS
            || desc->Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB))
        return FALSE;

    if (desc->Usage != D3D11_USAGE_DEFAULT)
        return FALSE;

    return TRUE;
}

static BOOL validate_texture2d_desc(const D3D11_TEXTURE2D_DESC *desc, D3D_FEATURE_LEVEL feature_level)
{
    if (!validate_d3d11_resource_flags(D3D11_RESOURCE_DIMENSION_TEXTURE2D,
            desc->Usage, desc->BindFlags, desc->CPUAccessFlags, desc->MiscFlags, feature_level))
        return FALSE;

    if (desc->MiscFlags & D3D11_RESOURCE_MISC_TEXTURECUBE
            && desc->ArraySize < 6)
    {
        WARN("Invalid array size %u for cube texture.\n", desc->ArraySize);
        return FALSE;
    }

    if (desc->MiscFlags & D3D11_RESOURCE_MISC_GDI_COMPATIBLE
            && !is_gdi_compatible_texture(desc))
    {
        WARN("Incompatible description used to create GDI compatible texture.\n");
        return FALSE;
    }

    if (desc->MiscFlags & D3D11_RESOURCE_MISC_GENERATE_MIPS
            && (~desc->BindFlags & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE)))
    {
        WARN("D3D11_RESOURCE_MISC_GENERATE_MIPS used without D3D11_BIND_RENDER_TARGET and "
                "D3D11_BIND_SHADER_RESOURCE.\n");
        return FALSE;
    }

    return TRUE;
}

HRESULT d3d_texture2d_create(struct d3d_device *device, const D3D11_TEXTURE2D_DESC *desc,
        struct wined3d_texture *wined3d_texture, BOOL wrapper, const D3D11_SUBRESOURCE_DATA *data,
        struct d3d_texture2d **out)
{
    struct d3d_texture2d *texture;
    BOOL needs_surface;
    DWORD flags = 0;
    HRESULT hr;

    if (!validate_texture2d_desc(desc, device->state->feature_level))
    {
        WARN("Failed to validate texture desc.\n");
        return E_INVALIDARG;
    }

    if (!(texture = calloc(1, sizeof(*texture))))
        return E_OUTOFMEMORY;

    texture->ID3D11Texture2D_iface.lpVtbl = &d3d11_texture2d_vtbl;
    texture->ID3D10Texture2D_iface.lpVtbl = &d3d10_texture2d_vtbl;
    texture->IDXGIKeyedMutex_iface.lpVtbl = &d3d_keyed_mutex_vtbl; /* WINESKIN */
    texture->refcount = 1;
    wined3d_mutex_lock();
    texture->desc = *desc;

    if (wined3d_texture)
    {
        if (wrapper)
            d3d_wrapper_init(&texture->wrapper, texture, &texture->dxgi_resource);
        else
            wined3d_resource_set_parent(wined3d_texture_get_resource(wined3d_texture),
                    texture, &d3d_texture2d_wined3d_parent_ops);
        wined3d_texture_incref(wined3d_texture);
        texture->wined3d_texture = wined3d_texture;

        if ((texture->swapchain = wined3d_texture_get_swapchain(wined3d_texture)))
            wined3d_swapchain_incref(texture->swapchain);
    }
    else
    {
        struct wined3d_resource_desc wined3d_desc;
        unsigned int levels;

        wined3d_desc.resource_type = WINED3D_RTYPE_TEXTURE_2D;
        wined3d_desc.format = wined3dformat_from_dxgi_format(desc->Format);
        wined3d_desc.multisample_type = desc->SampleDesc.Count > 1 ? desc->SampleDesc.Count : WINED3D_MULTISAMPLE_NONE;
        wined3d_desc.multisample_quality = desc->SampleDesc.Quality;
        wined3d_desc.usage = wined3d_usage_from_d3d11(desc->Usage, desc->MiscFlags);
        wined3d_desc.bind_flags = wined3d_bind_flags_from_d3d11(desc->BindFlags, desc->MiscFlags);
        wined3d_desc.access = wined3d_access_from_d3d11(desc->Usage,
                desc->Usage == D3D11_USAGE_DEFAULT ? 0 : desc->CPUAccessFlags);
        wined3d_desc.width = desc->Width;
        wined3d_desc.height = desc->Height;
        wined3d_desc.depth = 1;
        wined3d_desc.size = 0;

        levels = desc->MipLevels ? desc->MipLevels : wined3d_log2i(max(desc->Width, desc->Height)) + 1;

        if (desc->MiscFlags & D3D11_RESOURCE_MISC_GDI_COMPATIBLE)
            flags |= WINED3D_TEXTURE_CREATE_GET_DC;

        if (FAILED(hr = wined3d_texture_create(device->wined3d_device, &wined3d_desc,
                desc->ArraySize, levels, flags, (struct wined3d_sub_resource_data *)data,
                texture, &d3d_texture2d_wined3d_parent_ops, &texture->wined3d_texture)))
        {
            WARN("Failed to create wined3d texture, hr %#lx.\n", hr);
            free(texture);
            wined3d_mutex_unlock();
            if (hr == WINED3DERR_NOTAVAILABLE || hr == WINED3DERR_INVALIDCALL)
                hr = E_INVALIDARG;
            return hr;
        }
        texture->desc.MipLevels = levels;

        /* WINESKIN: what another device's texture reads this one through (struct d3d_shared_texture). */
        if (!device->on12 && desc->SampleDesc.Count <= 1 && desc->Usage == D3D11_USAGE_DEFAULT
                && d3d_texture2d_desc_is_shared(desc))
        {
            wined3d_desc.usage = 0;
            wined3d_desc.bind_flags = 0;
            wined3d_desc.access = WINED3D_RESOURCE_ACCESS_CPU | WINED3D_RESOURCE_ACCESS_MAP_R
                    | WINED3D_RESOURCE_ACCESS_MAP_W;
            if (FAILED(wined3d_texture_create(device->wined3d_device, &wined3d_desc, desc->ArraySize, levels,
                    0, NULL, NULL, &d3d_null_wined3d_parent_ops, &texture->shared_staging)))
            {
                WARN("Failed to create a staging texture for shared texture %p.\n", texture);
                texture->shared_staging = NULL;
            }
        }
    }

    needs_surface = desc->MipLevels == 1 && desc->ArraySize == 1;
    hr = d3d_device_create_dxgi_resource((IUnknown *)&device->ID3D10Device1_iface,
            wined3d_texture_get_resource(texture->wined3d_texture), (IUnknown *)&texture->ID3D10Texture2D_iface,
            needs_surface, &texture->dxgi_resource);
    if (FAILED(hr))
    {
        ERR("Failed to create DXGI resource, returning %#.lx\n", hr);
        if (wrapper && texture->swapchain)
            wined3d_swapchain_decref(texture->swapchain);
        wined3d_texture_decref(texture->wined3d_texture);
        if (wrapper)
            free(texture);
        wined3d_mutex_unlock();
        return hr;
    }
    wined3d_mutex_unlock();

    ID3D11Device5_AddRef(texture->device = &device->ID3D11Device5_iface);

    /* WINESKIN: see struct d3d_shared_texture */
    if (texture->shared_staging)
    {
        HANDLE handle = NULL;

        EnterCriticalSection(&d3d_shared_cs);
        if (d3d_texture2d_join_shared(texture, NULL))
        {
            handle = texture->shared->handle;
            if (data)
                d3d_shared_texture_set_writer(texture);
        }
        else
            WARN("Texture %p is not shared.\n", texture);
        LeaveCriticalSection(&d3d_shared_cs);
        if (handle)
            d3d_texture2d_set_shared_handle(texture, handle);
    }

    TRACE("Created texture %p.\n", texture);
    *out = texture;

    return S_OK;
}

/* ID3D11Texture3D methods */

static inline struct d3d_texture3d *impl_from_ID3D11Texture3D(ID3D11Texture3D *iface)
{
    return CONTAINING_RECORD(iface, struct d3d_texture3d, ID3D11Texture3D_iface);
}

static HRESULT STDMETHODCALLTYPE d3d11_texture3d_QueryInterface(ID3D11Texture3D *iface, REFIID riid, void **object)
{
    struct d3d_texture3d *texture = impl_from_ID3D11Texture3D(iface);
    HRESULT hr;

    TRACE("iface %p, riid %s, object %p.\n", iface, debugstr_guid(riid), object);

    if (IsEqualGUID(riid, &IID_ID3D11Texture3D)
            || IsEqualGUID(riid, &IID_ID3D11Resource)
            || IsEqualGUID(riid, &IID_ID3D11DeviceChild)
            || IsEqualGUID(riid, &IID_IUnknown))
    {
        IUnknown_AddRef(iface);
        *object = iface;
        return S_OK;
    }
    else if (IsEqualGUID(riid, &IID_ID3D10Texture3D)
            || IsEqualGUID(riid, &IID_ID3D10Resource)
            || IsEqualGUID(riid, &IID_ID3D10DeviceChild))
    {
        IUnknown_AddRef(iface);
        *object = &texture->ID3D10Texture3D_iface;
        return S_OK;
    }

    TRACE("Forwarding to dxgi resource.\n");

    if (FAILED(hr = IUnknown_QueryInterface(texture->dxgi_resource, riid, object)))
    {
        WARN("%s not implemented, returning %#lx.\n", debugstr_guid(riid), hr);
        *object = NULL;
    }

    return hr;
}

static ULONG STDMETHODCALLTYPE d3d11_texture3d_AddRef(ID3D11Texture3D *iface)
{
    struct d3d_texture3d *texture = impl_from_ID3D11Texture3D(iface);
    BOOL wrapper = !!texture->wrapper.object;
    ULONG refcount;

    if (wrapper)
        wined3d_mutex_lock();
    refcount = InterlockedIncrement(&texture->refcount);

    TRACE("%p increasing refcount to %lu.\n", texture, refcount);

    if (refcount == 1)
    {
        ID3D11Device5_AddRef(texture->device);
        wined3d_texture_incref(texture->wined3d_texture);
        if (wrapper)
            ++texture->wrapper.holds;
    }
    if (wrapper)
        wined3d_mutex_unlock();

    return refcount;
}

static void STDMETHODCALLTYPE d3d_texture3d_wined3d_object_released(void *parent)
{
    struct d3d_texture3d *texture = parent;

    if (texture->dxgi_resource)
        IUnknown_Release(texture->dxgi_resource);
    free(parent);
}

static ULONG STDMETHODCALLTYPE d3d11_texture3d_Release(ID3D11Texture3D *iface)
{
    struct d3d_texture3d *texture = impl_from_ID3D11Texture3D(iface);
    BOOL wrapper = !!texture->wrapper.object;
    ULONG refcount;

    if (wrapper)
        wined3d_mutex_lock();
    refcount = InterlockedDecrement(&texture->refcount);

    TRACE("%p decreasing refcount to %lu.\n", texture, refcount);

    if (!refcount)
    {
        ID3D11Device5 *device = texture->device;

        wined3d_texture_decref(texture->wined3d_texture);
        if (wrapper)
        {
            d3d_wrapper_unhold(&texture->wrapper);
            wined3d_mutex_unlock();
        }
        /* Release the device last, it may cause the wined3d device to be
         * destroyed. */
        ID3D11Device5_Release(device);
    }
    else if (wrapper)
    {
        wined3d_mutex_unlock();
    }

    return refcount;
}

static void STDMETHODCALLTYPE d3d11_texture3d_GetDevice(ID3D11Texture3D *iface, ID3D11Device **device)
{
    struct d3d_texture3d *texture = impl_from_ID3D11Texture3D(iface);

    TRACE("iface %p, device %p.\n", iface, device);

    *device = (ID3D11Device *)texture->device;
    ID3D11Device_AddRef(*device);
}

static HRESULT STDMETHODCALLTYPE d3d11_texture3d_GetPrivateData(ID3D11Texture3D *iface,
        REFGUID guid, UINT *data_size, void *data)
{
    struct d3d_texture3d *texture = impl_from_ID3D11Texture3D(iface);
    IDXGIResource *dxgi_resource;
    HRESULT hr;

    TRACE("iface %p, guid %s, data_size %p, data %p.\n", iface, debugstr_guid(guid), data_size, data);

    if (SUCCEEDED(hr = IUnknown_QueryInterface(texture->dxgi_resource, &IID_IDXGIResource, (void **)&dxgi_resource)))
    {
        hr = IDXGIResource_GetPrivateData(dxgi_resource, guid, data_size, data);
        IDXGIResource_Release(dxgi_resource);
    }

    return hr;
}

static HRESULT STDMETHODCALLTYPE d3d11_texture3d_SetPrivateData(ID3D11Texture3D *iface,
        REFGUID guid, UINT data_size, const void *data)
{
    struct d3d_texture3d *texture = impl_from_ID3D11Texture3D(iface);
    IDXGIResource *dxgi_resource;
    HRESULT hr;

    TRACE("iface %p, guid %s, data_size %u, data %p.\n", iface, debugstr_guid(guid), data_size, data);

    if (SUCCEEDED(hr = IUnknown_QueryInterface(texture->dxgi_resource, &IID_IDXGIResource, (void **)&dxgi_resource)))
    {
        hr = IDXGIResource_SetPrivateData(dxgi_resource, guid, data_size, data);
        IDXGIResource_Release(dxgi_resource);
    }

    return hr;
}

static HRESULT STDMETHODCALLTYPE d3d11_texture3d_SetPrivateDataInterface(ID3D11Texture3D *iface,
        REFGUID guid, const IUnknown *data)
{
    struct d3d_texture3d *texture = impl_from_ID3D11Texture3D(iface);
    IDXGIResource *dxgi_resource;
    HRESULT hr;

    TRACE("iface %p, guid %s, data %p.\n", iface, debugstr_guid(guid), data);

    if (SUCCEEDED(hr = IUnknown_QueryInterface(texture->dxgi_resource, &IID_IDXGIResource, (void **)&dxgi_resource)))
    {
        hr = IDXGIResource_SetPrivateDataInterface(dxgi_resource, guid, data);
        IDXGIResource_Release(dxgi_resource);
    }

    return hr;
}

static void STDMETHODCALLTYPE d3d11_texture3d_GetType(ID3D11Texture3D *iface,
        D3D11_RESOURCE_DIMENSION *resource_dimension)
{
    TRACE("iface %p, resource_dimension %p.\n", iface, resource_dimension);

    *resource_dimension = D3D11_RESOURCE_DIMENSION_TEXTURE3D;
}

static void STDMETHODCALLTYPE d3d11_texture3d_SetEvictionPriority(ID3D11Texture3D *iface, UINT eviction_priority)
{
    FIXME("iface %p, eviction_priority %#x stub!\n", iface, eviction_priority);
}

static UINT STDMETHODCALLTYPE d3d11_texture3d_GetEvictionPriority(ID3D11Texture3D *iface)
{
    FIXME("iface %p stub!\n", iface);

    return 0;
}

static void STDMETHODCALLTYPE d3d11_texture3d_GetDesc(ID3D11Texture3D *iface, D3D11_TEXTURE3D_DESC *desc)
{
    struct d3d_texture3d *texture = impl_from_ID3D11Texture3D(iface);

    TRACE("iface %p, desc %p.\n", iface, desc);

    *desc = texture->desc;
}

static const struct ID3D11Texture3DVtbl d3d11_texture3d_vtbl =
{
    /* IUnknown methods */
    d3d11_texture3d_QueryInterface,
    d3d11_texture3d_AddRef,
    d3d11_texture3d_Release,
    /* ID3D11DeviceChild methods */
    d3d11_texture3d_GetDevice,
    d3d11_texture3d_GetPrivateData,
    d3d11_texture3d_SetPrivateData,
    d3d11_texture3d_SetPrivateDataInterface,
    /* ID3D11Resource methods */
    d3d11_texture3d_GetType,
    d3d11_texture3d_SetEvictionPriority,
    d3d11_texture3d_GetEvictionPriority,
    /* ID3D11Texture3D methods */
    d3d11_texture3d_GetDesc,
};

/* ID3D10Texture3D methods */

static inline struct d3d_texture3d *impl_from_ID3D10Texture3D(ID3D10Texture3D *iface)
{
    return CONTAINING_RECORD(iface, struct d3d_texture3d, ID3D10Texture3D_iface);
}

static HRESULT STDMETHODCALLTYPE d3d10_texture3d_QueryInterface(ID3D10Texture3D *iface, REFIID riid, void **object)
{
    struct d3d_texture3d *texture = impl_from_ID3D10Texture3D(iface);

    TRACE("iface %p, riid %s, object %p.\n", iface, debugstr_guid(riid), object);

    return d3d11_texture3d_QueryInterface(&texture->ID3D11Texture3D_iface, riid, object);
}

static ULONG STDMETHODCALLTYPE d3d10_texture3d_AddRef(ID3D10Texture3D *iface)
{
    struct d3d_texture3d *texture = impl_from_ID3D10Texture3D(iface);

    TRACE("iface %p.\n", iface);

    return d3d11_texture3d_AddRef(&texture->ID3D11Texture3D_iface);
}

static ULONG STDMETHODCALLTYPE d3d10_texture3d_Release(ID3D10Texture3D *iface)
{
    struct d3d_texture3d *texture = impl_from_ID3D10Texture3D(iface);

    TRACE("iface %p.\n", iface);

    return d3d11_texture3d_Release(&texture->ID3D11Texture3D_iface);
}

static void STDMETHODCALLTYPE d3d10_texture3d_GetDevice(ID3D10Texture3D *iface, ID3D10Device **device)
{
    struct d3d_texture3d *texture = impl_from_ID3D10Texture3D(iface);

    TRACE("iface %p, device %p.\n", iface, device);

    ID3D11Device5_QueryInterface(texture->device, &IID_ID3D10Device, (void **)device);
}

static HRESULT STDMETHODCALLTYPE d3d10_texture3d_GetPrivateData(ID3D10Texture3D *iface,
        REFGUID guid, UINT *data_size, void *data)
{
    struct d3d_texture3d *texture = impl_from_ID3D10Texture3D(iface);

    TRACE("iface %p, guid %s, data_size %p, data %p.\n", iface, debugstr_guid(guid), data_size, data);

    return d3d11_texture3d_GetPrivateData(&texture->ID3D11Texture3D_iface, guid, data_size, data);
}

static HRESULT STDMETHODCALLTYPE d3d10_texture3d_SetPrivateData(ID3D10Texture3D *iface,
        REFGUID guid, UINT data_size, const void *data)
{
    struct d3d_texture3d *texture = impl_from_ID3D10Texture3D(iface);

    TRACE("iface %p, guid %s, data_size %u, data %p.\n", iface, debugstr_guid(guid), data_size, data);

    return d3d11_texture3d_SetPrivateData(&texture->ID3D11Texture3D_iface, guid, data_size, data);
}

static HRESULT STDMETHODCALLTYPE d3d10_texture3d_SetPrivateDataInterface(ID3D10Texture3D *iface,
        REFGUID guid, const IUnknown *data)
{
    struct d3d_texture3d *texture = impl_from_ID3D10Texture3D(iface);

    TRACE("iface %p, guid %s, data %p.\n", iface, debugstr_guid(guid), data);

    return d3d11_texture3d_SetPrivateDataInterface(&texture->ID3D11Texture3D_iface, guid, data);
}

static void STDMETHODCALLTYPE d3d10_texture3d_GetType(ID3D10Texture3D *iface,
        D3D10_RESOURCE_DIMENSION *resource_dimension)
{
    TRACE("iface %p, resource_dimension %p.\n", iface, resource_dimension);

    *resource_dimension = D3D10_RESOURCE_DIMENSION_TEXTURE3D;
}

static void STDMETHODCALLTYPE d3d10_texture3d_SetEvictionPriority(ID3D10Texture3D *iface, UINT eviction_priority)
{
    FIXME("iface %p, eviction_priority %u stub!\n", iface, eviction_priority);
}

static UINT STDMETHODCALLTYPE d3d10_texture3d_GetEvictionPriority(ID3D10Texture3D *iface)
{
    FIXME("iface %p stub!\n", iface);

    return 0;
}

static HRESULT STDMETHODCALLTYPE d3d10_texture3d_Map(ID3D10Texture3D *iface, UINT sub_resource_idx,
        D3D10_MAP map_type, UINT map_flags, D3D10_MAPPED_TEXTURE3D *mapped_texture)
{
    struct d3d_texture3d *texture = impl_from_ID3D10Texture3D(iface);
    struct wined3d_map_desc wined3d_map_desc;
    HRESULT hr;

    TRACE("iface %p, sub_resource_idx %u, map_type %u, map_flags %#x, mapped_texture %p.\n",
            iface, sub_resource_idx, map_type, map_flags, mapped_texture);

    if (map_flags)
        FIXME("Ignoring map_flags %#x.\n", map_flags);

    if (SUCCEEDED(hr = wined3d_resource_map(wined3d_texture_get_resource(texture->wined3d_texture), sub_resource_idx,
            &wined3d_map_desc, NULL, wined3d_map_flags_from_d3d10_map_type(map_type))))
    {
        mapped_texture->pData = wined3d_map_desc.data;
        mapped_texture->RowPitch = wined3d_map_desc.row_pitch;
        mapped_texture->DepthPitch = wined3d_map_desc.slice_pitch;
    }

    return hr;
}

static void STDMETHODCALLTYPE d3d10_texture3d_Unmap(ID3D10Texture3D *iface, UINT sub_resource_idx)
{
    struct d3d_texture3d *texture = impl_from_ID3D10Texture3D(iface);

    TRACE("iface %p, sub_resource_idx %u.\n", iface, sub_resource_idx);

    wined3d_resource_unmap(wined3d_texture_get_resource(texture->wined3d_texture), sub_resource_idx);
}

static void STDMETHODCALLTYPE d3d10_texture3d_GetDesc(ID3D10Texture3D *iface, D3D10_TEXTURE3D_DESC *desc)
{
    struct d3d_texture3d *texture = impl_from_ID3D10Texture3D(iface);
    D3D11_TEXTURE3D_DESC d3d11_desc;

    TRACE("iface %p, desc %p.\n", iface, desc);

    d3d11_texture3d_GetDesc(&texture->ID3D11Texture3D_iface, &d3d11_desc);

    desc->Width = d3d11_desc.Width;
    desc->Height = d3d11_desc.Height;
    desc->Depth = d3d11_desc.Depth;
    desc->MipLevels = d3d11_desc.MipLevels;
    desc->Format = d3d11_desc.Format;
    desc->Usage = d3d10_usage_from_d3d11_usage(d3d11_desc.Usage);
    desc->BindFlags = d3d10_bind_flags_from_d3d11_bind_flags(d3d11_desc.BindFlags);
    desc->CPUAccessFlags = d3d10_cpu_access_flags_from_d3d11_cpu_access_flags(d3d11_desc.CPUAccessFlags);
    desc->MiscFlags = d3d10_resource_misc_flags_from_d3d11_resource_misc_flags(d3d11_desc.MiscFlags);
}

static const struct ID3D10Texture3DVtbl d3d10_texture3d_vtbl =
{
    /* IUnknown methods */
    d3d10_texture3d_QueryInterface,
    d3d10_texture3d_AddRef,
    d3d10_texture3d_Release,
    /* ID3D10DeviceChild methods */
    d3d10_texture3d_GetDevice,
    d3d10_texture3d_GetPrivateData,
    d3d10_texture3d_SetPrivateData,
    d3d10_texture3d_SetPrivateDataInterface,
    /* ID3D10Resource methods */
    d3d10_texture3d_GetType,
    d3d10_texture3d_SetEvictionPriority,
    d3d10_texture3d_GetEvictionPriority,
    /* ID3D10Texture3D methods */
    d3d10_texture3d_Map,
    d3d10_texture3d_Unmap,
    d3d10_texture3d_GetDesc,
};

struct d3d_texture3d *unsafe_impl_from_ID3D10Texture3D(ID3D10Texture3D *iface)
{
    if (!iface)
        return NULL;
    assert(iface->lpVtbl == &d3d10_texture3d_vtbl);
    return CONTAINING_RECORD(iface, struct d3d_texture3d, ID3D10Texture3D_iface);
}

struct d3d_texture3d *unsafe_impl_from_ID3D11Texture3D(ID3D11Texture3D *iface)
{
    if (!iface)
        return NULL;
    assert(iface->lpVtbl == &d3d11_texture3d_vtbl);
    return impl_from_ID3D11Texture3D(iface);
}

static const struct wined3d_parent_ops d3d_texture3d_wined3d_parent_ops =
{
    d3d_texture3d_wined3d_object_released,
};

static HRESULT d3d_texture3d_init(struct d3d_texture3d *texture, struct d3d_device *device,
        const D3D11_TEXTURE3D_DESC *desc, struct wined3d_texture *wined3d_texture, BOOL wrapper,
        const D3D11_SUBRESOURCE_DATA *data)
{
    struct wined3d_resource_desc wined3d_desc;
    unsigned int levels;
    HRESULT hr;

    if (desc->MiscFlags & D3D11_RESOURCE_MISC_GENERATE_MIPS
            && (~desc->BindFlags & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE)))
    {
        WARN("D3D11_RESOURCE_MISC_GENERATE_MIPS used without D3D11_BIND_RENDER_TARGET "
                "and D3D11_BIND_SHADER_RESOURCE.\n");
        return E_INVALIDARG;
    }

    texture->ID3D11Texture3D_iface.lpVtbl = &d3d11_texture3d_vtbl;
    texture->ID3D10Texture3D_iface.lpVtbl = &d3d10_texture3d_vtbl;
    texture->refcount = 1;
    wined3d_mutex_lock();
    texture->desc = *desc;

    wined3d_desc.resource_type = WINED3D_RTYPE_TEXTURE_3D;
    wined3d_desc.format = wined3dformat_from_dxgi_format(desc->Format);
    wined3d_desc.multisample_type = WINED3D_MULTISAMPLE_NONE;
    wined3d_desc.multisample_quality = 0;
    wined3d_desc.usage = wined3d_usage_from_d3d11(desc->Usage, desc->MiscFlags);
    wined3d_desc.bind_flags = wined3d_bind_flags_from_d3d11(desc->BindFlags, desc->MiscFlags);
    wined3d_desc.access = wined3d_access_from_d3d11(desc->Usage,
            desc->Usage == D3D11_USAGE_DEFAULT ? 0 : desc->CPUAccessFlags);
    wined3d_desc.width = desc->Width;
    wined3d_desc.height = desc->Height;
    wined3d_desc.depth = desc->Depth;
    wined3d_desc.size = 0;

    levels = desc->MipLevels ? desc->MipLevels : wined3d_log2i(max(max(desc->Width, desc->Height), desc->Depth)) + 1;

    if (wined3d_texture)
    {
        if (wrapper)
            d3d_wrapper_init(&texture->wrapper, texture, &texture->dxgi_resource);
        else
            wined3d_resource_set_parent(wined3d_texture_get_resource(wined3d_texture),
                    texture, &d3d_texture3d_wined3d_parent_ops);
        wined3d_texture_incref(wined3d_texture);
        texture->wined3d_texture = wined3d_texture;
    }
    else if (FAILED(hr = wined3d_texture_create(device->wined3d_device, &wined3d_desc,
            1, levels, 0, (struct wined3d_sub_resource_data *)data, texture,
            &d3d_texture3d_wined3d_parent_ops, &texture->wined3d_texture)))
    {
        WARN("Failed to create wined3d texture, hr %#lx.\n", hr);
        wined3d_mutex_unlock();
        if (hr == WINED3DERR_INVALIDCALL)
            hr = E_INVALIDARG;
        return hr;
    }

    hr = d3d_device_create_dxgi_resource((IUnknown *)&device->ID3D10Device1_iface,
            wined3d_texture_get_resource(texture->wined3d_texture), (IUnknown *)&texture->ID3D10Texture3D_iface,
            FALSE, &texture->dxgi_resource);
    if (FAILED(hr))
    {
        ERR("Failed to create DXGI resource, returning %#.lx\n", hr);
        wined3d_texture_decref(texture->wined3d_texture);
        wined3d_mutex_unlock();
        return hr;
    }
    wined3d_mutex_unlock();
    texture->desc.MipLevels = levels;

    ID3D11Device5_AddRef(texture->device = &device->ID3D11Device5_iface);

    return S_OK;
}

HRESULT d3d_texture3d_create(struct d3d_device *device, const D3D11_TEXTURE3D_DESC *desc,
        struct wined3d_texture *wined3d_texture, BOOL wrapper, const D3D11_SUBRESOURCE_DATA *data,
        struct d3d_texture3d **texture)
{
    struct d3d_texture3d *object;
    HRESULT hr;

    if (!(object = calloc(1, sizeof(*object))))
        return E_OUTOFMEMORY;

    if (FAILED(hr = d3d_texture3d_init(object, device, desc, wined3d_texture, wrapper, data)))
    {
        WARN("Failed to initialise texture, hr %#lx.\n", hr);
        free(object);
        return hr;
    }

    TRACE("Created texture %p.\n", object);
    *texture = object;

    return S_OK;
}
