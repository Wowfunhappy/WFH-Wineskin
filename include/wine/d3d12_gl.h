/* Private interfaces and identities shared by the D3D12 GL frontend, Direct3D 11, D3D11On12 and DXGI. */
#ifndef __WINE_D3D12_GL_H
#define __WINE_D3D12_GL_H

#include "d3d11on12.h"

/* Layered device */
enum dxgi_device_layer_id
{
    DXGI_DEVICE_LAYER_DEBUG1        = 0x8,
    DXGI_DEVICE_LAYER_THREAD_SAFE   = 0x10,
    DXGI_DEVICE_LAYER_DEBUG2        = 0x20,
    DXGI_DEVICE_LAYER_SWITCH_TO_REF = 0x30,
    DXGI_DEVICE_LAYER_D3D10_DEVICE  = 0xffffffff,
};

struct layer_get_size_args
{
    DWORD unknown0;
    DWORD unknown1;
    DWORD *unknown2;
    DWORD *unknown3;
    IDXGIAdapter *adapter;
    WORD interface_major;
    WORD interface_minor;
    WORD version_build;
    WORD version_revision;
};

struct dxgi_device_layer
{
    enum dxgi_device_layer_id id;
    HRESULT (WINAPI *init)(enum dxgi_device_layer_id id, DWORD *count, DWORD *values);
    UINT (WINAPI *get_size)(enum dxgi_device_layer_id id, struct layer_get_size_args *args, DWORD unknown0);
    HRESULT (WINAPI *create)(enum dxgi_device_layer_id id, void **layer_base, DWORD unknown0,
            void *device_object, REFIID riid, void **device_layer);
};

/* Private data of a Direct3D 11 texture whose views can be of its format's sRGB counterpart (a BOOL). */
static const GUID GUID_WineD3D12GLViewCasting =
        {0xe07b9e8c, 0xaf45, 0x4e2f, {0xb5, 0x36, 0x15, 0x93, 0x6f, 0x75, 0x73, 0x92}};

struct wined3d_buffer;
struct wined3d_resource;
struct wined3d_texture;

/* Makes DXGI devices for the Direct3D version above them, through QueryInterface() of a DXGI adapter. */
static const GUID IID_IWineDXGIDeviceFactory =
        {0x7c0e61d8, 0x4f2b, 0x4b57, {0x9d, 0x1c, 0x5e, 0xa8, 0x36, 0xf0, 0x72, 0x4b}};

typedef struct IWineDXGIDeviceFactory IWineDXGIDeviceFactory;
typedef struct IWineDXGIDeviceFactoryVtbl
{
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(IWineDXGIDeviceFactory *iface, REFIID iid, void **out);
    ULONG (STDMETHODCALLTYPE *AddRef)(IWineDXGIDeviceFactory *iface);
    ULONG (STDMETHODCALLTYPE *Release)(IWineDXGIDeviceFactory *iface);
    /* A DXGI device of the adapter with an object of "layer" above it, which implements IWineDXGIDeviceParent. It has a
     * wined3d device of its own, of the first of the feature levels the adapter has, or that of "owner", a DXGI device
     * this interface made, and then refers to the owner. */
    HRESULT (STDMETHODCALLTYPE *CreateDevice)(IWineDXGIDeviceFactory *iface, const struct dxgi_device_layer *layer,
            UINT flags, const D3D_FEATURE_LEVEL *feature_levels, UINT level_count, IUnknown *owner, IUnknown **device);
} IWineDXGIDeviceFactoryVtbl;
struct IWineDXGIDeviceFactory
{
    const IWineDXGIDeviceFactoryVtbl *lpVtbl;
};

/* What a Direct3D 11 device of D3D11On12 offers the frontend, through its QueryInterface(). */
static const GUID IID_IWineD3D11Frontend =
        {0x4b0d7a35, 0x92e1, 0x4c68, {0x8f, 0x3a, 0x61, 0xd2, 0x0e, 0x5b, 0x97, 0xc4}};

typedef struct IWineD3D11Frontend IWineD3D11Frontend;
typedef struct IWineD3D11FrontendVtbl
{
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(IWineD3D11Frontend *iface, REFIID iid, void **out);
    ULONG (STDMETHODCALLTYPE *AddRef)(IWineD3D11Frontend *iface);
    ULONG (STDMETHODCALLTYPE *Release)(IWineD3D11Frontend *iface);
    /* A new Direct3D 11 object of the device over a wined3d buffer or texture of the frontend, referenced for the
     * caller and described by "desc" (a D3D11_TEXTURE1D_DESC, D3D11_TEXTURE2D_DESC or D3D11_TEXTURE3D_DESC for a
     * texture of "dimension"). The object refers to the wined3d object and is not its parent; a wined3d object can have
     * several, of one device or more. */
    HRESULT (STDMETHODCALLTYPE *WrapBuffer)(IWineD3D11Frontend *iface, const D3D11_BUFFER_DESC *desc,
            struct wined3d_buffer *buffer, ID3D11Resource **resource);
    HRESULT (STDMETHODCALLTYPE *WrapTexture)(IWineD3D11Frontend *iface, D3D11_RESOURCE_DIMENSION dimension,
            const void *desc, struct wined3d_texture *texture, ID3D11Resource **resource);
} IWineD3D11FrontendVtbl;
struct IWineD3D11Frontend
{
    const IWineD3D11FrontendVtbl *lpVtbl;
};

/* Makes a Direct3D 11 device of D3D11On12, of "feature_level", on the wined3d device of the DXGI device "owner". */
typedef HRESULT (*wine_d3d11on12_create)(IWineDXGIDeviceFactory *factory, IUnknown *owner,
        D3D_FEATURE_LEVEL feature_level, IUnknown **device);

/* D3D11On12 over the frontend, through QueryInterface() of the frontend's Direct3D 12 device. Each Direct3D 11 device
 * of D3D11On12 refers to the Direct3D 12 device and to the queues it was made for. */
static const GUID IID_IWineD3D12GLOn12 =
        {0x27c9f1de, 0x6a43, 0x4f0b, {0xb2, 0x75, 0x9c, 0x10, 0xe8, 0x4d, 0x3a, 0x56}};

typedef struct IWineD3D12GLOn12 IWineD3D12GLOn12;
typedef struct IWineD3D12GLOn12Vtbl
{
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(IWineD3D12GLOn12 *iface, REFIID iid, void **out);
    ULONG (STDMETHODCALLTYPE *AddRef)(IWineD3D12GLOn12 *iface);
    ULONG (STDMETHODCALLTYPE *Release)(IWineD3D12GLOn12 *iface);
    /* A new Direct3D 11 device, made by "create", whose work keeps its place among the work of "queues", direct
     * queues of the device. */
    HRESULT (STDMETHODCALLTYPE *Attach)(IWineD3D12GLOn12 *iface, IUnknown *const *queues, UINT queue_count,
            D3D_FEATURE_LEVEL feature_level, wine_d3d11on12_create create, ID3D11Device **device);
    /* The Direct3D 11 resource of a resource of the device for "d3d11", a Direct3D 11 device Attach() made, for
     * Direct3D 11 uses "flags" names. */
    HRESULT (STDMETHODCALLTYPE *WrapResource)(IWineD3D12GLOn12 *iface, IWineD3D11Frontend *d3d11,
            IUnknown *resource, const D3D11_RESOURCE_FLAGS *flags, REFIID iid, void **out);
    /* Direct3D 11 work on "resources" follows the work "queues" hold back. */
    void (STDMETHODCALLTYPE *AcquireResources)(IWineD3D12GLOn12 *iface, ID3D12CommandQueue *const *queues,
            UINT queue_count, ID3D11Resource *const *resources, UINT count);
    /* Direct3D 12 work that follows sees what Direct3D 11 wrote to "resources", the wined3d resources of Direct3D 11
     * objects; those that are not resources of the device are passed over. */
    void (STDMETHODCALLTYPE *ReleaseResources)(IWineD3D12GLOn12 *iface, struct wined3d_resource *const *resources,
            UINT count);
} IWineD3D12GLOn12Vtbl;
struct IWineD3D12GLOn12
{
    const IWineD3D12GLOn12Vtbl *lpVtbl;
};

#endif
