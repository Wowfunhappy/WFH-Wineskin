/* The D3D12 frontend's wined3d objects: what it creates and binds through wined3d directly. */
#include "gl_private.h"
#include "wine/wined3d.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(d3d12);

static void STDMETHODCALLTYPE gl_wined3d_object_destroyed(void *parent)
{
}

static const struct wined3d_parent_ops gl_wined3d_parent_ops = {gl_wined3d_object_destroyed};

/* A sampler. Descriptors and root signatures hold it as an IUnknown. The device has one for each description
 * (device->samplers), so that equal samplers bind as one; the last reference goes under the device lock. */
struct gl_sampler
{
    IUnknown IUnknown_iface;
    LONG refcount;
    struct wine_rb_entry entry;
    struct d3d12_gl_device *device;
    struct wined3d_sampler *wined3d_sampler;
    D3D11_SAMPLER_DESC desc;
};

static int gl_sampler_compare(const void *key, const struct wine_rb_entry *entry)
{
    const struct gl_sampler *sampler = WINE_RB_ENTRY_VALUE(entry, struct gl_sampler, entry);
    return memcmp(key, &sampler->desc, sizeof(sampler->desc));
}

void d3d12_gl_samplers_init(struct d3d12_gl_device *device)
{
    wine_rb_init(&device->samplers, gl_sampler_compare);
}

static inline struct gl_sampler *sampler_from_IUnknown(IUnknown *iface)
{
    return CONTAINING_RECORD(iface, struct gl_sampler, IUnknown_iface);
}

static HRESULT STDMETHODCALLTYPE gl_sampler_QueryInterface(IUnknown *iface, REFIID iid, void **out)
{
    if (IsEqualGUID(iid, &IID_IUnknown))
    {
        IUnknown_AddRef(iface);
        *out = iface;
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE gl_sampler_AddRef(IUnknown *iface)
{
    return InterlockedIncrement(&sampler_from_IUnknown(iface)->refcount);
}

static ULONG STDMETHODCALLTYPE gl_sampler_Release(IUnknown *iface)
{
    struct gl_sampler *sampler = sampler_from_IUnknown(iface);
    LONG ref = sampler->refcount, prev;

    while (ref > 1)
    {
        if ((prev = InterlockedCompareExchange(&sampler->refcount, ref - 1, ref)) == ref) return ref - 1;
        ref = prev;
    }
    d3d12_gl_device_lock(sampler->device);
    if ((ref = InterlockedDecrement(&sampler->refcount)))
    {
        d3d12_gl_device_unlock(sampler->device);
        return ref;
    }
    wine_rb_remove(&sampler->device->samplers, &sampler->entry);
    d3d12_gl_device_unlock(sampler->device);
    wined3d_sampler_decref(sampler->wined3d_sampler);
    free(sampler);
    return 0;
}

static const IUnknownVtbl gl_sampler_vtbl =
{
    gl_sampler_QueryInterface,
    gl_sampler_AddRef,
    gl_sampler_Release,
};

static enum wined3d_texture_filter_type wined3d_filter_type(D3D11_FILTER_TYPE type)
{
    return type == D3D11_FILTER_TYPE_LINEAR ? WINED3D_TEXF_LINEAR : WINED3D_TEXF_POINT;
}

static HRESULT gl_sampler_init(struct gl_sampler *sampler)
{
    const D3D11_SAMPLER_DESC *desc = &sampler->desc;
    struct wined3d_sampler_desc wined3d_desc;
    HRESULT hr;

    memset(&wined3d_desc, 0, sizeof(wined3d_desc));
    wined3d_desc.address_u = (enum wined3d_texture_address)desc->AddressU;
    wined3d_desc.address_v = (enum wined3d_texture_address)desc->AddressV;
    wined3d_desc.address_w = (enum wined3d_texture_address)desc->AddressW;
    memcpy(wined3d_desc.border_color, desc->BorderColor, sizeof(wined3d_desc.border_color));
    wined3d_desc.mag_filter = wined3d_filter_type(D3D11_DECODE_MAG_FILTER(desc->Filter));
    wined3d_desc.min_filter = wined3d_filter_type(D3D11_DECODE_MIN_FILTER(desc->Filter));
    wined3d_desc.mip_filter = wined3d_filter_type(D3D11_DECODE_MIP_FILTER(desc->Filter));
    wined3d_desc.lod_bias = desc->MipLODBias;
    wined3d_desc.min_lod = desc->MinLOD;
    wined3d_desc.max_lod = max(desc->MinLOD, desc->MaxLOD);
    wined3d_desc.max_anisotropy = D3D11_DECODE_IS_ANISOTROPIC_FILTER(desc->Filter) && desc->MaxAnisotropy
            ? desc->MaxAnisotropy : 1;
    wined3d_desc.reduction_mode = (enum wined3d_filter_reduction_mode)D3D11_DECODE_FILTER_REDUCTION(desc->Filter);
    wined3d_desc.comparison_func = (enum wined3d_cmp_func)desc->ComparisonFunc;
    wined3d_desc.srgb_decode = TRUE;
    /* The creation queues a command stream operation, which the wined3d lock guards. */
    wined3d_mutex_lock();
    hr = wined3d_sampler_create(sampler->device->wined3d_device, &wined3d_desc, sampler, &gl_wined3d_parent_ops,
            &sampler->wined3d_sampler);
    wined3d_mutex_unlock();
    return hr;
}

/* The sampler of "desc", with the fields that have no effect on sampling cleared, so that equal samplers are found. */
HRESULT d3d12_gl_sampler_create(struct d3d12_gl_device *device, const D3D11_SAMPLER_DESC *desc,
        struct gl_sampler **out)
{
    D3D11_SAMPLER_DESC key = *desc;
    struct wine_rb_entry *entry;
    struct gl_sampler *sampler;
    HRESULT hr;

    *out = NULL;
    if (!D3D11_DECODE_IS_ANISOTROPIC_FILTER(key.Filter)) key.MaxAnisotropy = 0;
    if (!D3D11_DECODE_IS_COMPARISON_FILTER(key.Filter)) key.ComparisonFunc = D3D11_COMPARISON_NEVER;
    if (key.AddressU != D3D11_TEXTURE_ADDRESS_BORDER && key.AddressV != D3D11_TEXTURE_ADDRESS_BORDER
            && key.AddressW != D3D11_TEXTURE_ADDRESS_BORDER) memset(key.BorderColor, 0, sizeof(key.BorderColor));
    d3d12_gl_device_lock(device);
    if ((entry = wine_rb_get(&device->samplers, &key)))
    {
        sampler = WINE_RB_ENTRY_VALUE(entry, struct gl_sampler, entry);
        IUnknown_AddRef(&sampler->IUnknown_iface);
        d3d12_gl_device_unlock(device);
        *out = sampler;
        return S_OK;
    }
    if (!(sampler = calloc(1, sizeof(*sampler)))) hr = E_OUTOFMEMORY;
    else
    {
        sampler->IUnknown_iface.lpVtbl = &gl_sampler_vtbl;
        sampler->refcount = 1;
        sampler->device = device;
        sampler->desc = key;
        if (SUCCEEDED(hr = gl_sampler_init(sampler)))
        {
            wine_rb_put(&device->samplers, &sampler->desc, &sampler->entry);
            *out = sampler;
        }
        else
        {
            WARN("Failed to create a sampler, hr %#lx.\n", hr);
            free(sampler);
        }
    }
    d3d12_gl_device_unlock(device);
    return hr;
}

const D3D11_SAMPLER_DESC *d3d12_gl_sampler_desc(const struct gl_sampler *sampler)
{
    return &sampler->desc;
}

void d3d12_gl_set_samplers(struct d3d12_gl_device *device, enum d3d12_gl_stage stage, UINT start, UINT count,
        struct gl_sampler *const *samplers)
{
    static const enum wined3d_shader_type types[] =
    {
        WINED3D_SHADER_TYPE_VERTEX, WINED3D_SHADER_TYPE_HULL, WINED3D_SHADER_TYPE_DOMAIN,
        WINED3D_SHADER_TYPE_GEOMETRY, WINED3D_SHADER_TYPE_PIXEL, WINED3D_SHADER_TYPE_COMPUTE,
    };
    struct wined3d_sampler *wined3d_samplers[D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT];
    UINT i;

    if (count > ARRAY_SIZE(wined3d_samplers)) return;
    for (i = 0; i < count; ++i) wined3d_samplers[i] = samplers[i] ? samplers[i]->wined3d_sampler : NULL;
    wined3d_device_context_set_samplers(device->wined3d_context, types[stage], start, count, wined3d_samplers);
}
