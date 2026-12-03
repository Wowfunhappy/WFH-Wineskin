/* The DXGI device under the D3D12 frontend's device: DXGI makes it with its wined3d device. The frontend's object above it, a
 * "layer" to DXGI, is the wined3d device's parent and takes the buffers of DXGI's swapchains. */
#include "gl_private.h"
#include "wine/winedxgi.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(d3d12);

/* A swapchain buffer's wined3d texture has this object as its parent, which IDXGISwapChain::GetBuffer() asks for the
 * interface. References to it are one on the texture, and it stays in memory as long as that. */
struct gl_back_buffer
{
    IUnknown IUnknown_iface;
    LONG refcount;
    struct wined3d_texture *texture;
};
static const GUID IID_gl_back_buffer =
        {0x91d3f0a7, 0x2e58, 0x4b6c, {0xa1, 0x0f, 0x73, 0xc9, 0x5e, 0x84, 0xd2, 0x36}};

static struct gl_back_buffer *back_buffer_from_IUnknown(IUnknown *iface)
{
    return CONTAINING_RECORD(iface, struct gl_back_buffer, IUnknown_iface);
}

static HRESULT STDMETHODCALLTYPE back_buffer_QueryInterface(IUnknown *iface, REFIID iid, void **out)
{
    if (IsEqualGUID(iid, &IID_gl_back_buffer) || IsEqualGUID(iid, &IID_IUnknown))
    {
        IUnknown_AddRef(iface);
        *out = iface;
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE back_buffer_AddRef(IUnknown *iface)
{
    struct gl_back_buffer *buffer = back_buffer_from_IUnknown(iface);
    ULONG ref = InterlockedIncrement(&buffer->refcount);

    if (ref == 1) wined3d_texture_incref(buffer->texture);
    return ref;
}

static ULONG STDMETHODCALLTYPE back_buffer_Release(IUnknown *iface)
{
    struct gl_back_buffer *buffer = back_buffer_from_IUnknown(iface);
    ULONG ref = InterlockedDecrement(&buffer->refcount);

    if (!ref) wined3d_texture_decref(buffer->texture);
    return ref;
}

static const IUnknownVtbl back_buffer_vtbl = {back_buffer_QueryInterface, back_buffer_AddRef, back_buffer_Release};

static void STDMETHODCALLTYPE back_buffer_wined3d_object_destroyed(void *parent)
{
    free(parent);
}

static const struct wined3d_parent_ops back_buffer_wined3d_parent_ops = {back_buffer_wined3d_object_destroyed};

HRESULT d3d12_gl_dxgi_back_buffer(IDXGISwapChain3 *swapchain, struct wined3d_texture **texture)
{
    IUnknown *buffer;
    HRESULT hr;

    if (FAILED(hr = IDXGISwapChain3_GetBuffer(swapchain, 0, &IID_gl_back_buffer, (void **)&buffer)))
    {
        WARN("Failed to get the back buffer, hr %#lx.\n", hr);
        return hr;
    }
    wined3d_texture_incref(*texture = back_buffer_from_IUnknown(buffer)->texture);
    IUnknown_Release(buffer);
    return S_OK;
}

/* DXGI allocates it behind its device, whose references it shares. */
struct gl_layer
{
    IUnknown IUnknown_inner;
    IWineDXGIDeviceParent IWineDXGIDeviceParent_iface;
    LONG refcount;
    IUnknown *outer;
    struct wined3d_device_parent device_parent;
    struct wined3d_device *wined3d_device; /* The DXGI device has the reference. */
};

static struct gl_layer *layer_from_inner(IUnknown *iface)
{
    return CONTAINING_RECORD(iface, struct gl_layer, IUnknown_inner);
}

static struct gl_layer *layer_from_IWineDXGIDeviceParent(IWineDXGIDeviceParent *iface)
{
    return CONTAINING_RECORD(iface, struct gl_layer, IWineDXGIDeviceParent_iface);
}

static HRESULT STDMETHODCALLTYPE layer_inner_QueryInterface(IUnknown *iface, REFIID iid, void **out)
{
    struct gl_layer *layer = layer_from_inner(iface);

    if (IsEqualGUID(iid, &IID_IWineDXGIDeviceParent))
    {
        IWineDXGIDeviceParent_AddRef(&layer->IWineDXGIDeviceParent_iface);
        *out = &layer->IWineDXGIDeviceParent_iface;
        return S_OK;
    }
    if (IsEqualGUID(iid, &IID_IUnknown))
    {
        IUnknown_AddRef(iface);
        *out = iface;
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE layer_inner_AddRef(IUnknown *iface)
{
    return InterlockedIncrement(&layer_from_inner(iface)->refcount);
}

static ULONG STDMETHODCALLTYPE layer_inner_Release(IUnknown *iface)
{
    return InterlockedDecrement(&layer_from_inner(iface)->refcount);
}

static const IUnknownVtbl layer_inner_vtbl = {layer_inner_QueryInterface, layer_inner_AddRef, layer_inner_Release};

static HRESULT STDMETHODCALLTYPE layer_QueryInterface(IWineDXGIDeviceParent *iface, REFIID iid, void **out)
{
    return IUnknown_QueryInterface(layer_from_IWineDXGIDeviceParent(iface)->outer, iid, out);
}

static ULONG STDMETHODCALLTYPE layer_AddRef(IWineDXGIDeviceParent *iface)
{
    return IUnknown_AddRef(layer_from_IWineDXGIDeviceParent(iface)->outer);
}

static ULONG STDMETHODCALLTYPE layer_Release(IWineDXGIDeviceParent *iface)
{
    return IUnknown_Release(layer_from_IWineDXGIDeviceParent(iface)->outer);
}

static struct wined3d_device_parent * STDMETHODCALLTYPE layer_get_wined3d_device_parent(IWineDXGIDeviceParent *iface)
{
    return &layer_from_IWineDXGIDeviceParent(iface)->device_parent;
}

/* DXGI calls it for each buffer after making and after resizing a swapchain, which can keep the textures. Caller holds
 * the wined3d lock. */
static HRESULT STDMETHODCALLTYPE layer_register_swapchain_texture(IWineDXGIDeviceParent *iface,
        struct wined3d_texture *texture, unsigned int texture_flags, IDXGISurface **surface)
{
    struct gl_layer *layer = layer_from_IWineDXGIDeviceParent(iface);
    struct wined3d_resource *resource = wined3d_texture_get_resource(texture);
    struct gl_back_buffer *buffer;
    IWineDXGIDevice *dxgi_device;
    IUnknown *dxgi_resource;
    HRESULT hr;

    TRACE("iface %p, texture %p, texture_flags %#x, surface %p.\n", iface, texture, texture_flags, surface);

    *surface = NULL;
    if (!wined3d_texture_get_parent(texture))
    {
        if (!(buffer = calloc(1, sizeof(*buffer)))) return E_OUTOFMEMORY;
        buffer->IUnknown_iface.lpVtbl = &back_buffer_vtbl;
        buffer->texture = texture;
        wined3d_resource_set_parent(resource, buffer, &back_buffer_wined3d_parent_ops);
    }
    if (FAILED(hr = IUnknown_QueryInterface(layer->outer, &IID_IWineDXGIDevice, (void **)&dxgi_device))) return hr;
    hr = IWineDXGIDevice_create_resource(dxgi_device, resource, 0, NULL, NULL, TRUE, (void **)&dxgi_resource);
    IWineDXGIDevice_Release(dxgi_device);
    if (FAILED(hr)) return hr;
    hr = IUnknown_QueryInterface(dxgi_resource, &IID_IDXGISurface, (void **)surface);
    IUnknown_Release(dxgi_resource);
    return hr;
}

static const IWineDXGIDeviceParentVtbl layer_vtbl =
{
    layer_QueryInterface,
    layer_AddRef,
    layer_Release,
    layer_get_wined3d_device_parent,
    layer_register_swapchain_texture,
};

static void CDECL layer_wined3d_device_created(struct wined3d_device_parent *device_parent,
        struct wined3d_device *wined3d_device)
{
    CONTAINING_RECORD(device_parent, struct gl_layer, device_parent)->wined3d_device = wined3d_device;
}

static void CDECL layer_mode_changed(struct wined3d_device_parent *device_parent)
{
}

static void CDECL layer_activate(struct wined3d_device_parent *device_parent, BOOL activate)
{
}

static void STDMETHODCALLTYPE null_wined3d_object_destroyed(void *parent)
{
}

static const struct wined3d_parent_ops null_wined3d_parent_ops = {null_wined3d_object_destroyed};

static HRESULT CDECL layer_texture_sub_resource_created(struct wined3d_device_parent *device_parent,
        enum wined3d_resource_type type, struct wined3d_texture *wined3d_texture, unsigned int sub_resource_idx,
        void **parent, const struct wined3d_parent_ops **parent_ops)
{
    *parent = NULL;
    *parent_ops = &null_wined3d_parent_ops;
    return S_OK;
}

static const struct wined3d_device_parent_ops layer_device_parent_ops =
{
    layer_wined3d_device_created,
    layer_mode_changed,
    layer_activate,
    layer_texture_sub_resource_created,
};

static HRESULT WINAPI layer_init(enum dxgi_device_layer_id id, DWORD *count, DWORD *values)
{
    return S_OK;
}

static UINT WINAPI layer_get_size(enum dxgi_device_layer_id id, struct layer_get_size_args *args, DWORD unknown0)
{
    return sizeof(struct gl_layer);
}

static HRESULT WINAPI layer_create(enum dxgi_device_layer_id id, void **layer_base, DWORD unknown0,
        void *device_object, REFIID riid, void **device_layer)
{
    struct gl_layer *layer = *layer_base;

    layer->IUnknown_inner.lpVtbl = &layer_inner_vtbl;
    layer->IWineDXGIDeviceParent_iface.lpVtbl = &layer_vtbl;
    layer->refcount = 1;
    layer->outer = device_object;
    layer->device_parent.ops = &layer_device_parent_ops;
    *device_layer = &layer->IUnknown_inner;
    return S_OK;
}

static HRESULT adapter_device_factory(IDXGIAdapter *adapter, IWineDXGIDeviceFactory **factory)
{
    if (SUCCEEDED(IDXGIAdapter_QueryInterface(adapter, &IID_IWineDXGIDeviceFactory, (void **)factory))) return S_OK;
    WARN("Adapter %p doesn't make DXGI devices for this version of Direct3D 12.\n", adapter);
    return DXGI_ERROR_UNSUPPORTED;
}

HRESULT d3d12_gl_dxgi_device_factory(IUnknown *dxgi_device, IWineDXGIDeviceFactory **factory)
{
    IDXGIAdapter *adapter;
    IDXGIDevice *device;
    HRESULT hr;

    if (FAILED(hr = IUnknown_QueryInterface(dxgi_device, &IID_IDXGIDevice, (void **)&device))) return hr;
    hr = IDXGIDevice_GetAdapter(device, &adapter);
    IDXGIDevice_Release(device);
    if (FAILED(hr)) return hr;
    hr = adapter_device_factory(adapter, factory);
    IDXGIAdapter_Release(adapter);
    return hr;
}

/* Makes the device's DXGI device, wined3d device and immediate context, of the first of the feature levels the adapter
 * has. */
HRESULT d3d12_gl_dxgi_device_create(struct d3d12_gl_device *device, IDXGIAdapter *adapter,
        const D3D_FEATURE_LEVEL *levels, UINT level_count)
{
    static const struct dxgi_device_layer dxgi_layer =
            {DXGI_DEVICE_LAYER_D3D10_DEVICE, layer_init, layer_get_size, layer_create};
    IWineDXGIDeviceFactory *factory;
    IWineDXGIDeviceParent *parent;
    HRESULT hr;

    if (FAILED(hr = adapter_device_factory(adapter, &factory))) return hr;
    hr = factory->lpVtbl->CreateDevice(factory, &dxgi_layer, 0, levels, level_count, NULL, &device->dxgi_device);
    factory->lpVtbl->Release(factory);
    if (FAILED(hr)) return hr;
    if (FAILED(hr = IUnknown_QueryInterface(device->dxgi_device, &IID_IWineDXGIDeviceParent, (void **)&parent)))
    {
        IUnknown_Release(device->dxgi_device);
        return hr;
    }
    device->wined3d_device = layer_from_IWineDXGIDeviceParent(parent)->wined3d_device;
    IWineDXGIDeviceParent_Release(parent);
    device->wined3d_context = wined3d_device_get_immediate_context(device->wined3d_device);
    device->feature_level = (D3D_FEATURE_LEVEL)wined3d_state_get_feature_level(wined3d_device_get_state(device->wined3d_device));
    return S_OK;
}
