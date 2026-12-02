/* Private interfaces and identities shared by the D3D12 GL frontend, Direct3D 11 and D3D11On12. */
#ifndef __WINE_D3D12_GL_H
#define __WINE_D3D12_GL_H

#include "d3d11on12.h"

/* Misc flags of textures the frontend creates through IWineD3D11Frontend::CreateTexture(); Direct3D 11's own
 * entry points reject them. UNALIGNED_BLOCKS: block-compressed levels of any size. SRGB_VIEWS: storage that
 * views of the format and of its sRGB counterpart both read and write as their formats say. */
#define D3D11_RESOURCE_MISC_WINE_UNALIGNED_BLOCKS 0x80000000u
#define D3D11_RESOURCE_MISC_WINE_SRGB_VIEWS       0x40000000u
#define D3D11_RESOURCE_MISC_WINE_PRIVATE (D3D11_RESOURCE_MISC_WINE_UNALIGNED_BLOCKS | D3D11_RESOURCE_MISC_WINE_SRGB_VIEWS)

static const GUID GUID_WineD3D12GLViewCasting =
        {0xe07b9e8c, 0xaf45, 0x4e2f, {0xb5, 0x36, 0x15, 0x93, 0x6f, 0x75, 0x73, 0x92}};
static const GUID GUID_WineD3D12GLDepthBounds =
        {0x2f7b446a, 0xe4f5, 0x4ad8, {0xa1, 0x31, 0x82, 0xc7, 0x37, 0x5e, 0x94, 0x01}};

struct wine_d3d12_gl_depth_bounds
{
    BOOL enable;
    FLOAT min, max;
};

/* What Direct3D 11 offers the frontend alone, through QueryInterface() of the Direct3D 11 device. */
static const GUID IID_IWineD3D11Frontend =
        {0x6fa00ff0, 0x50db, 0x40fc, {0xa0, 0x0c, 0x85, 0xe1, 0x40, 0x4b, 0x9a, 0x28}};

struct wined3d_buffer;
struct wined3d_device;
struct wined3d_device_context;
struct wined3d_resource;

typedef struct IWineD3D11Frontend IWineD3D11Frontend;
typedef struct IWineD3D11FrontendVtbl
{
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(IWineD3D11Frontend *iface, REFIID iid, void **out);
    ULONG (STDMETHODCALLTYPE *AddRef)(IWineD3D11Frontend *iface);
    ULONG (STDMETHODCALLTYPE *Release)(IWineD3D11Frontend *iface);
    /* A texture of "dimension" described by "desc" (a D3D11_TEXTURE1D_DESC, D3D11_TEXTURE2D_DESC or
     * D3D11_TEXTURE3D_DESC), whose MiscFlags may hold D3D11_RESOURCE_MISC_WINE_* flags. */
    HRESULT (STDMETHODCALLTYPE *CreateTexture)(IWineD3D11Frontend *iface, D3D11_RESOURCE_DIMENSION dimension,
            const void *desc, const D3D11_SUBRESOURCE_DATA *data, ID3D11Resource **texture);
    /* Whether the bounds set under GUID_WineD3D12GLDepthBounds are tested. */
    BOOL (STDMETHODCALLTYPE *DepthBoundsSupported)(IWineD3D11Frontend *iface);
    /* The Direct3D 12 device ID3D11On12Device::GetD3D12Device() gives, not referenced; NULL once it is
     * destroyed. */
    void (STDMETHODCALLTYPE *SetOn12Device)(IWineD3D11Frontend *iface, IUnknown *device);
    /* The graphics stages other than the pixel stage whose shaders' stores and atomics on unordered access
     * views take effect, as a mask of 1u << D3D12_SHADER_VISIBILITY_VERTEX, ... */
    UINT (STDMETHODCALLTYPE *UavShaderStages)(IWineD3D11Frontend *iface);
    /* The wined3d device, and its immediate context, under the Direct3D 11 device; neither is referenced. */
    void (STDMETHODCALLTYPE *GetWineD3DDevice)(IWineD3D11Frontend *iface, struct wined3d_device **device,
            struct wined3d_device_context **context);
    /* The wined3d resource of a Direct3D 11 resource of the device, and the wined3d buffer of a buffer, not
     * referenced. Either one keeps the Direct3D 11 object in memory. */
    struct wined3d_resource *(STDMETHODCALLTYPE *GetWineD3DResource)(IWineD3D11Frontend *iface,
            ID3D11Resource *resource);
    struct wined3d_buffer *(STDMETHODCALLTYPE *GetWineD3DBuffer)(IWineD3D11Frontend *iface, ID3D11Buffer *buffer);
} IWineD3D11FrontendVtbl;
struct IWineD3D11Frontend
{
    const IWineD3D11FrontendVtbl *lpVtbl;
};

/* D3D11On12 over the frontend, through QueryInterface() of the frontend's Direct3D 12 device. */
static const GUID IID_IWineD3D12GLOn12 =
        {0x8b533830, 0x84ce, 0x4d67, {0x8e, 0xe5, 0x45, 0xbb, 0x3b, 0x40, 0x01, 0x8f}};

typedef struct IWineD3D12GLOn12 IWineD3D12GLOn12;
typedef struct IWineD3D12GLOn12Vtbl
{
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(IWineD3D12GLOn12 *iface, REFIID iid, void **out);
    ULONG (STDMETHODCALLTYPE *AddRef)(IWineD3D12GLOn12 *iface);
    ULONG (STDMETHODCALLTYPE *Release)(IWineD3D12GLOn12 *iface);
    /* Gives Direct3D 11 work its place among the work of "queues", the device's direct queues, and returns
     * the device's Direct3D 11 device. */
    HRESULT (STDMETHODCALLTYPE *Attach)(IWineD3D12GLOn12 *iface, IUnknown *const *queues, UINT queue_count,
            ID3D11Device **device);
    /* The Direct3D 11 resource of a resource of the device, for Direct3D 11 uses "flags" names. */
    HRESULT (STDMETHODCALLTYPE *WrapResource)(IWineD3D12GLOn12 *iface, IUnknown *resource,
            const D3D11_RESOURCE_FLAGS *flags, REFIID iid, void **out);
    /* Direct3D 11 work on "resources" follows the work the attached queues hold back. */
    void (STDMETHODCALLTYPE *AcquireResources)(IWineD3D12GLOn12 *iface, ID3D11Resource *const *resources,
            UINT count);
    /* Direct3D 12 work that follows sees what Direct3D 11 wrote to "resources". */
    void (STDMETHODCALLTYPE *ReleaseResources)(IWineD3D12GLOn12 *iface, ID3D11Resource *const *resources,
            UINT count);
} IWineD3D12GLOn12Vtbl;
struct IWineD3D12GLOn12
{
    const IWineD3D12GLOn12Vtbl *lpVtbl;
};

#endif
