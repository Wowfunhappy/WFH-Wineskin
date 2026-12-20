/*
 * Copyright 2008-2009 Henri Verbeet for CodeWeavers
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
 */

#ifndef __WINE_D3D11_PRIVATE_H
#define __WINE_D3D11_PRIVATE_H

#include "wine/debug.h"

#include <assert.h>

#define COBJMACROS
#include "winbase.h"
#include "wingdi.h"
#include "winuser.h"
#include "objbase.h"

#include "dxgi1_6.h"
#include "d3d11_4.h"
#include "d3d11on12.h"
#ifdef D3D11_INIT_GUID
#include "initguid.h"
#endif
#include "wine/wined3d.h"
#include "wine/d3d12_gl.h"
#include "wine/winedxgi.h"
#include "wine/rbtree.h"
#include "wine/list.h"

struct d3d_device;

extern const struct wined3d_parent_ops d3d_null_wined3d_parent_ops;

/* TRACE helper functions */
const char *debug_d3d10_primitive_topology(D3D10_PRIMITIVE_TOPOLOGY topology);
const char *debug_dxgi_format(DXGI_FORMAT format);
const char *debug_float4(const float *values);

DXGI_FORMAT dxgi_format_from_wined3dformat(enum wined3d_format_id format);
enum wined3d_format_id wined3dformat_from_dxgi_format(DXGI_FORMAT format);
void d3d11_primitive_topology_from_wined3d_primitive_type(enum wined3d_primitive_type primitive_type,
        unsigned int patch_vertex_count, D3D11_PRIMITIVE_TOPOLOGY *topology);
void wined3d_primitive_type_from_d3d11_primitive_topology(D3D11_PRIMITIVE_TOPOLOGY topology,
        enum wined3d_primitive_type *type, unsigned int *patch_vertex_count);
unsigned int wined3d_getdata_flags_from_d3d11_async_getdata_flags(unsigned int d3d11_flags);
uint32_t wined3d_usage_from_d3d11(enum D3D11_USAGE usage, UINT misc_flags);
struct wined3d_resource *wined3d_resource_from_d3d11_resource(ID3D11Resource *resource);
struct wined3d_resource *wined3d_resource_from_d3d10_resource(ID3D10Resource *resource);
DWORD wined3d_map_flags_from_d3d11_map_type(D3D11_MAP map_type);
DWORD wined3d_map_flags_from_d3d10_map_type(D3D10_MAP map_type);
DWORD wined3d_clear_flags_from_d3d11_clear_flags(UINT clear_flags);
unsigned int wined3d_access_from_d3d11(D3D11_USAGE usage, UINT cpu_access);
HRESULT d3d_device_create_dxgi_resource(IUnknown *device, struct wined3d_resource *wined3d_resource,
        IUnknown *outer, BOOL needs_surface, IUnknown **dxgi_resource);

enum D3D11_USAGE d3d11_usage_from_d3d10_usage(enum D3D10_USAGE usage);
enum D3D10_USAGE d3d10_usage_from_d3d11_usage(enum D3D11_USAGE usage);
UINT d3d11_bind_flags_from_d3d10_bind_flags(UINT bind_flags);
UINT d3d10_bind_flags_from_d3d11_bind_flags(UINT bind_flags);
UINT d3d11_cpu_access_flags_from_d3d10_cpu_access_flags(UINT cpu_access_flags);
UINT d3d10_cpu_access_flags_from_d3d11_cpu_access_flags(UINT cpu_access_flags);
UINT d3d11_resource_misc_flags_from_d3d10_resource_misc_flags(UINT resource_misc_flags);
UINT d3d10_resource_misc_flags_from_d3d11_resource_misc_flags(UINT resource_misc_flags);

bool validate_d3d11_resource_flags(D3D11_RESOURCE_DIMENSION resource_dimension, D3D11_USAGE usage,
        UINT bind_flags, UINT cpu_access_flags, UINT misc_flags, D3D_FEATURE_LEVEL feature_level);

HRESULT d3d_get_private_data(struct wined3d_private_store *store,
        REFGUID guid, UINT *data_size, void *data);
HRESULT d3d_set_private_data(struct wined3d_private_store *store,
        REFGUID guid, UINT data_size, const void *data);
HRESULT d3d_set_private_data_interface(struct wined3d_private_store *store,
        REFGUID guid, const IUnknown *object);

static inline unsigned int wined3d_bind_flags_from_d3d11(UINT bind_flags, UINT misc_flags)
{
    unsigned int wined3d_flags = bind_flags & (D3D11_BIND_VERTEX_BUFFER
            | D3D11_BIND_INDEX_BUFFER
            | D3D11_BIND_CONSTANT_BUFFER
            | D3D11_BIND_SHADER_RESOURCE
            | D3D11_BIND_STREAM_OUTPUT
            | D3D11_BIND_RENDER_TARGET
            | D3D11_BIND_DEPTH_STENCIL
            | D3D11_BIND_DECODER
            | D3D11_BIND_UNORDERED_ACCESS);

    if (misc_flags & D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS)
        wined3d_flags |= WINED3D_BIND_INDIRECT_BUFFER;

    return wined3d_flags;
}

static inline UINT d3d11_bind_flags_from_wined3d(unsigned int bind_flags)
{
    return bind_flags & (WINED3D_BIND_VERTEX_BUFFER
            | WINED3D_BIND_INDEX_BUFFER
            | WINED3D_BIND_CONSTANT_BUFFER
            | WINED3D_BIND_SHADER_RESOURCE
            | WINED3D_BIND_STREAM_OUTPUT
            | WINED3D_BIND_RENDER_TARGET
            | WINED3D_BIND_DEPTH_STENCIL
            | WINED3D_BIND_UNORDERED_ACCESS);
}

/* What makes a buffer or texture object a wrapper: an object of D3D11On12 over a wined3d buffer or texture of the
 * Direct3D 12 frontend, which may have several. A wrapper is not the wined3d object's parent: it is freed when nothing
 * holds it. Its references together are one hold and each view of it is one. Holds, and reference counts moving from
 * and to 0, change under the wined3d lock. */
struct d3d_wrapper
{
    void *object;
    IUnknown **dxgi_resource;
    unsigned int holds;
};

void d3d_wrapper_init(struct d3d_wrapper *wrapper, void *object, IUnknown **dxgi_resource);
void d3d_wrapper_unhold(struct d3d_wrapper *wrapper);
BOOL d3d11_resource_wrapper_hold(ID3D11Resource *resource);
void d3d11_resource_wrapper_unhold(ID3D11Resource *resource);
BOOL d3d11_resource_allows_bind(ID3D11Resource *resource, UINT bind_flags);

/* ID3D11Texture1D, ID3D10Texture1D */
struct d3d_texture1d
{
    ID3D11Texture1D ID3D11Texture1D_iface;
    ID3D10Texture1D ID3D10Texture1D_iface;
    LONG refcount;

    IUnknown *dxgi_resource;
    struct wined3d_texture *wined3d_texture;
    D3D11_TEXTURE1D_DESC desc;
    ID3D11Device5 *device;
    struct d3d_wrapper wrapper;
};

/* With "wrapper", the object is a wrapper of "wined3d_texture" (struct d3d_wrapper). */
HRESULT d3d_texture1d_create(struct d3d_device *device, const D3D11_TEXTURE1D_DESC *desc,
        struct wined3d_texture *wined3d_texture, BOOL wrapper, const D3D11_SUBRESOURCE_DATA *data,
        struct d3d_texture1d **texture);
struct d3d_texture1d *unsafe_impl_from_ID3D11Texture1D(ID3D11Texture1D *iface);
struct d3d_texture1d *unsafe_impl_from_ID3D10Texture1D(ID3D10Texture1D *iface);

/* ID3D11Texture2D, ID3D10Texture2D */
struct d3d_texture2d
{
    ID3D11Texture2D ID3D11Texture2D_iface;
    ID3D10Texture2D ID3D10Texture2D_iface;
    LONG refcount;

    IUnknown *dxgi_resource;
    struct wined3d_texture *wined3d_texture;
    struct wined3d_swapchain *swapchain;
    D3D11_TEXTURE2D_DESC desc;
    ID3D11Device5 *device;
    struct d3d_wrapper wrapper;

    /* WINESKIN: a texture shared between devices (D3D11_RESOURCE_MISC_SHARED, D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX)
     * is one of the textures of "shared", one for each device that made or opened it; see struct
     * d3d_shared_texture in texture.c. The fields below are under d3d_shared_cs. */
    IDXGIKeyedMutex IDXGIKeyedMutex_iface;
    struct d3d_shared_texture *shared;
    struct list shared_entry;               /* in d3d_shared_texture.members */
    UINT64 shared_version;                  /* d3d_shared_texture.version of what the wined3d texture holds */
    struct wined3d_texture *shared_staging; /* what another device's texture reads this one through */
    UINT64 shared_staged;                   /* d3d_shared_texture.version of what the staging texture holds */
    BOOL shared_dirty;                      /* a drawing view of it was bound or cleared since it was the writer */
    BOOL shared_parked;                     /* released, and kept for its device's next open */
};

/* WINESKIN: the number of textures shared between devices there are (struct d3d_shared_texture). */
extern LONG d3d_shared_texture_count;
void d3d_shared_texture_read(ID3D11Resource *resource);
void d3d_shared_texture_written(ID3D11Resource *resource);
void d3d_shared_texture_drawn(ID3D11Resource *resource);
BOOL d3d_device_draws_to_texture(struct d3d_device *device, const struct d3d_texture2d *texture);
void d3d_shared_textures_flush(ID3D11Device5 *device);
void d3d_shared_textures_release_device(ID3D11Device5 *device);
HRESULT d3d_shared_texture_open(struct d3d_device *device, HANDLE handle, REFIID iid, void **out);

static inline struct d3d_texture2d *impl_from_ID3D11Texture2D(ID3D11Texture2D *iface)
{
    return CONTAINING_RECORD(iface, struct d3d_texture2d, ID3D11Texture2D_iface);
}

HRESULT d3d_texture2d_create(struct d3d_device *device, const D3D11_TEXTURE2D_DESC *desc,
        struct wined3d_texture *wined3d_texture, BOOL wrapper,
        const D3D11_SUBRESOURCE_DATA *data, struct d3d_texture2d **out);
struct d3d_texture2d *unsafe_impl_from_ID3D11Texture2D(ID3D11Texture2D *iface);
struct d3d_texture2d *unsafe_impl_from_ID3D10Texture2D(ID3D10Texture2D *iface);

/* ID3D11Texture3D, ID3D10Texture3D */
struct d3d_texture3d
{
    ID3D11Texture3D ID3D11Texture3D_iface;
    ID3D10Texture3D ID3D10Texture3D_iface;
    LONG refcount;

    IUnknown *dxgi_resource;
    struct wined3d_texture *wined3d_texture;
    D3D11_TEXTURE3D_DESC desc;
    ID3D11Device5 *device;
    struct d3d_wrapper wrapper;
};

HRESULT d3d_texture3d_create(struct d3d_device *device, const D3D11_TEXTURE3D_DESC *desc,
        struct wined3d_texture *wined3d_texture, BOOL wrapper, const D3D11_SUBRESOURCE_DATA *data,
        struct d3d_texture3d **texture);
struct d3d_texture3d *unsafe_impl_from_ID3D11Texture3D(ID3D11Texture3D *iface);
struct d3d_texture3d *unsafe_impl_from_ID3D10Texture3D(ID3D10Texture3D *iface);

/* ID3D11Buffer, ID3D10Buffer */
struct d3d_buffer
{
    ID3D11Buffer ID3D11Buffer_iface;
    ID3D10Buffer ID3D10Buffer_iface;
    LONG refcount;

    IUnknown *dxgi_resource;
    struct wined3d_buffer *wined3d_buffer;
    D3D11_BUFFER_DESC desc;
    ID3D11Device5 *device;
    /* A wrapper that is referenced is in its device's "wrapper_buffers". */
    struct d3d_wrapper wrapper;
    struct list wrapper_entry;
};

HRESULT d3d_buffer_create(struct d3d_device *device, const D3D11_BUFFER_DESC *desc,
        struct wined3d_buffer *wined3d_buffer, BOOL wrapper, const D3D11_SUBRESOURCE_DATA *data,
        struct d3d_buffer **buffer);
struct d3d_buffer *unsafe_impl_from_ID3D11Buffer(ID3D11Buffer *iface);
struct d3d_buffer *unsafe_impl_from_ID3D10Buffer(ID3D10Buffer *iface);

/* ID3D11DepthStencilView, ID3D10DepthStencilView */
struct d3d_depthstencil_view
{
    ID3D11DepthStencilView ID3D11DepthStencilView_iface;
    ID3D10DepthStencilView ID3D10DepthStencilView_iface;
    LONG refcount;

    struct wined3d_private_store private_store;
    struct wined3d_rendertarget_view *wined3d_view;
    D3D11_DEPTH_STENCIL_VIEW_DESC desc;
    ID3D11Resource *resource;
    /* The view holds its resource, a wrapper (struct d3d_wrapper). */
    BOOL wrapper_hold;
    ID3D11Device5 *device;
};

HRESULT d3d_depthstencil_view_create(struct d3d_device *device, ID3D11Resource *resource,
        const D3D11_DEPTH_STENCIL_VIEW_DESC *desc, struct d3d_depthstencil_view **view);
struct d3d_depthstencil_view *unsafe_impl_from_ID3D11DepthStencilView(ID3D11DepthStencilView *iface);
struct d3d_depthstencil_view *unsafe_impl_from_ID3D10DepthStencilView(ID3D10DepthStencilView *iface);

/* ID3D11RenderTargetView, ID3D10RenderTargetView */
struct d3d_rendertarget_view
{
    ID3D11RenderTargetView ID3D11RenderTargetView_iface;
    ID3D10RenderTargetView ID3D10RenderTargetView_iface;
    LONG refcount;

    struct wined3d_private_store private_store;
    struct wined3d_rendertarget_view *wined3d_view;
    D3D11_RENDER_TARGET_VIEW_DESC desc;
    ID3D11Resource *resource;
    /* The view holds its resource, a wrapper (struct d3d_wrapper). */
    BOOL wrapper_hold;
    ID3D11Device5 *device;
};

HRESULT d3d_rendertarget_view_create(struct d3d_device *device, ID3D11Resource *resource,
        const D3D11_RENDER_TARGET_VIEW_DESC *desc, struct d3d_rendertarget_view **view);
struct d3d_rendertarget_view *unsafe_impl_from_ID3D11RenderTargetView(ID3D11RenderTargetView *iface);
struct d3d_rendertarget_view *unsafe_impl_from_ID3D10RenderTargetView(ID3D10RenderTargetView *iface);

/* ID3D11ShaderResourceView, ID3D10ShaderResourceView1 */
struct d3d_shader_resource_view
{
    ID3D11ShaderResourceView ID3D11ShaderResourceView_iface;
    ID3D10ShaderResourceView1 ID3D10ShaderResourceView1_iface;
    LONG refcount;

    struct wined3d_private_store private_store;
    struct wined3d_shader_resource_view *wined3d_view;
    D3D11_SHADER_RESOURCE_VIEW_DESC desc;
    ID3D11Resource *resource;
    /* The view holds its resource, a wrapper (struct d3d_wrapper). */
    BOOL wrapper_hold;
    ID3D11Device5 *device;
};

HRESULT d3d_shader_resource_view_create(struct d3d_device *device, ID3D11Resource *resource,
        const D3D11_SHADER_RESOURCE_VIEW_DESC *desc, struct d3d_shader_resource_view **view);
struct d3d_shader_resource_view *unsafe_impl_from_ID3D11ShaderResourceView(
        ID3D11ShaderResourceView *iface);
struct d3d_shader_resource_view *unsafe_impl_from_ID3D10ShaderResourceView(
        ID3D10ShaderResourceView *iface);

/* ID3D11UnorderedAccessView */
struct d3d11_unordered_access_view
{
    ID3D11UnorderedAccessView ID3D11UnorderedAccessView_iface;
    LONG refcount;

    struct wined3d_private_store private_store;
    struct wined3d_unordered_access_view *wined3d_view;
    D3D11_UNORDERED_ACCESS_VIEW_DESC desc;
    ID3D11Resource *resource;
    /* The view holds its resource, a wrapper (struct d3d_wrapper). */
    BOOL wrapper_hold;
    ID3D11Device5 *device;
};

HRESULT d3d11_unordered_access_view_create(struct d3d_device *device, ID3D11Resource *resource,
        const D3D11_UNORDERED_ACCESS_VIEW_DESC *desc, struct d3d11_unordered_access_view **view);
struct d3d11_unordered_access_view *unsafe_impl_from_ID3D11UnorderedAccessView(
        ID3D11UnorderedAccessView *iface);

struct d3d_video_decoder_output_view
{
    ID3D11VideoDecoderOutputView ID3D11VideoDecoderOutputView_iface;
    LONG refcount;

    struct wined3d_private_store private_store;
    struct wined3d_decoder_output_view *wined3d_view;
    D3D11_VIDEO_DECODER_OUTPUT_VIEW_DESC desc;
    ID3D11Resource *resource;
    struct d3d_device *device;
};

HRESULT d3d_video_decoder_output_view_create(struct d3d_device *device, ID3D11Resource *resource,
        const D3D11_VIDEO_DECODER_OUTPUT_VIEW_DESC *desc, struct d3d_video_decoder_output_view **view);
struct d3d_video_decoder_output_view *unsafe_impl_from_ID3D11VideoDecoderOutputView(
        ID3D11VideoDecoderOutputView *iface);

void wined3d_view_desc_from_d3d11_view(ID3D11View *iface, struct wined3d_view_desc *desc);

/* ID3D11InputLayout, ID3D10InputLayout */
struct d3d_input_layout
{
    ID3D11InputLayout ID3D11InputLayout_iface;
    ID3D10InputLayout ID3D10InputLayout_iface;
    LONG refcount;

    struct wined3d_private_store private_store;
    struct wined3d_vertex_declaration *wined3d_decl;
    ID3D11Device5 *device;
};

HRESULT d3d_input_layout_create(struct d3d_device *device,
        const D3D11_INPUT_ELEMENT_DESC *element_descs, UINT element_count,
        const void *shader_byte_code, SIZE_T shader_byte_code_length,
        struct d3d_input_layout **layout);
struct d3d_input_layout *unsafe_impl_from_ID3D11InputLayout(ID3D11InputLayout *iface);
struct d3d_input_layout *unsafe_impl_from_ID3D10InputLayout(ID3D10InputLayout *iface);

/* ID3D11VertexShader, ID3D10VertexShader */
struct d3d_vertex_shader
{
    ID3D11VertexShader ID3D11VertexShader_iface;
    ID3D10VertexShader ID3D10VertexShader_iface;
    LONG refcount;

    struct wined3d_private_store private_store;
    struct wined3d_shader *wined3d_shader;
    ID3D11Device5 *device;
};

HRESULT d3d_vertex_shader_create(struct d3d_device *device, const void *byte_code, SIZE_T byte_code_length,
        struct d3d_vertex_shader **shader);
struct d3d_vertex_shader *unsafe_impl_from_ID3D11VertexShader(ID3D11VertexShader *iface);
struct d3d_vertex_shader *unsafe_impl_from_ID3D10VertexShader(ID3D10VertexShader *iface);

/* ID3D11HullShader */
struct d3d11_hull_shader
{
    ID3D11HullShader ID3D11HullShader_iface;
    LONG refcount;

    struct wined3d_private_store private_store;
    struct wined3d_shader *wined3d_shader;
    ID3D11Device5 *device;
};

HRESULT d3d11_hull_shader_create(struct d3d_device *device, const void *byte_code, SIZE_T byte_code_length,
        struct d3d11_hull_shader **shader);
struct d3d11_hull_shader *unsafe_impl_from_ID3D11HullShader(ID3D11HullShader *iface);

/* ID3D11DomainShader */
struct d3d11_domain_shader
{
    ID3D11DomainShader ID3D11DomainShader_iface;
    LONG refcount;

    struct wined3d_private_store private_store;
    struct wined3d_shader *wined3d_shader;
    ID3D11Device5 *device;
};

HRESULT d3d11_domain_shader_create(struct d3d_device *device, const void *byte_code, SIZE_T byte_code_length,
        struct d3d11_domain_shader **shader);
struct d3d11_domain_shader *unsafe_impl_from_ID3D11DomainShader(ID3D11DomainShader *iface);

/* ID3D11GeometryShader, ID3D10GeometryShader */
struct d3d_geometry_shader
{
    ID3D11GeometryShader ID3D11GeometryShader_iface;
    ID3D10GeometryShader ID3D10GeometryShader_iface;
    LONG refcount;

    struct wined3d_private_store private_store;
    struct wined3d_shader *wined3d_shader;
    ID3D11Device5 *device;
};

HRESULT d3d_geometry_shader_create(struct d3d_device *device, const void *byte_code, SIZE_T byte_code_length,
        const D3D11_SO_DECLARATION_ENTRY *so_entries, unsigned int so_entry_count,
        const unsigned int *buffer_strides, unsigned int buffer_stride_count, unsigned int rasterizer_stream,
        struct d3d_geometry_shader **shader);
struct d3d_geometry_shader *unsafe_impl_from_ID3D11GeometryShader(ID3D11GeometryShader *iface);
struct d3d_geometry_shader *unsafe_impl_from_ID3D10GeometryShader(ID3D10GeometryShader *iface);

/* ID3D11PixelShader, ID3D10PixelShader */
struct d3d_pixel_shader
{
    ID3D11PixelShader ID3D11PixelShader_iface;
    ID3D10PixelShader ID3D10PixelShader_iface;
    LONG refcount;

    struct wined3d_private_store private_store;
    struct wined3d_shader *wined3d_shader;
    ID3D11Device5 *device;
};

HRESULT d3d_pixel_shader_create(struct d3d_device *device, const void *byte_code, SIZE_T byte_code_length,
        struct d3d_pixel_shader **shader);
struct d3d_pixel_shader *unsafe_impl_from_ID3D11PixelShader(ID3D11PixelShader *iface);
struct d3d_pixel_shader *unsafe_impl_from_ID3D10PixelShader(ID3D10PixelShader *iface);

/* ID3D11ComputeShader */
struct d3d11_compute_shader
{
    ID3D11ComputeShader ID3D11ComputeShader_iface;
    LONG refcount;

    struct wined3d_private_store private_store;
    struct wined3d_shader *wined3d_shader;
    ID3D11Device5 *device;
};

HRESULT d3d11_compute_shader_create(struct d3d_device *device, const void *byte_code, SIZE_T byte_code_length,
        struct d3d11_compute_shader **shader);
struct d3d11_compute_shader *unsafe_impl_from_ID3D11ComputeShader(ID3D11ComputeShader *iface);

/* ID3D11ClassLinkage */
struct d3d11_class_linkage
{
    ID3D11ClassLinkage ID3D11ClassLinkage_iface;
    LONG refcount;

    struct wined3d_private_store private_store;
    ID3D11Device5 *device;
};

HRESULT d3d11_class_linkage_create(struct d3d_device *device,
        struct d3d11_class_linkage **class_linkage);

/* ID3D11BlendState1, ID3D10BlendState1 */
struct d3d_blend_state
{
    ID3D11BlendState1 ID3D11BlendState1_iface;
    ID3D10BlendState1 ID3D10BlendState1_iface;
    LONG refcount;

    struct wined3d_private_store private_store;
    struct wined3d_blend_state *wined3d_state;
    D3D11_BLEND_DESC1 desc;
    struct wine_rb_entry entry;
    ID3D11Device5 *device;
};

static inline struct d3d_blend_state *impl_from_ID3D11BlendState1(ID3D11BlendState1 *iface)
{
    return CONTAINING_RECORD(iface, struct d3d_blend_state, ID3D11BlendState1_iface);
}

HRESULT d3d_blend_state_create(struct d3d_device *device, const D3D11_BLEND_DESC1 *desc,
        struct d3d_blend_state **state);
struct d3d_blend_state *unsafe_impl_from_ID3D11BlendState(ID3D11BlendState *iface);
struct d3d_blend_state *unsafe_impl_from_ID3D10BlendState(ID3D10BlendState *iface);

/* ID3D11DepthStencilState, ID3D10DepthStencilState */
struct d3d_depthstencil_state
{
    ID3D11DepthStencilState ID3D11DepthStencilState_iface;
    ID3D10DepthStencilState ID3D10DepthStencilState_iface;
    LONG refcount;

    struct wined3d_private_store private_store;
    struct wined3d_depth_stencil_state *wined3d_state;
    D3D11_DEPTH_STENCIL_DESC desc;
    struct wine_rb_entry entry;
    ID3D11Device5 *device;
};

static inline struct d3d_depthstencil_state *impl_from_ID3D11DepthStencilState(ID3D11DepthStencilState *iface)
{
    return CONTAINING_RECORD(iface, struct d3d_depthstencil_state, ID3D11DepthStencilState_iface);
}

HRESULT d3d_depthstencil_state_create(struct d3d_device *device, const D3D11_DEPTH_STENCIL_DESC *desc,
        struct d3d_depthstencil_state **state);
struct d3d_depthstencil_state *unsafe_impl_from_ID3D11DepthStencilState(
        ID3D11DepthStencilState *iface);
struct d3d_depthstencil_state *unsafe_impl_from_ID3D10DepthStencilState(
        ID3D10DepthStencilState *iface);

/* ID3D11RasterizerState, ID3D10RasterizerState */
struct d3d_rasterizer_state
{
    ID3D11RasterizerState2 ID3D11RasterizerState2_iface;
    ID3D10RasterizerState ID3D10RasterizerState_iface;
    LONG refcount;

    struct wined3d_private_store private_store;
    struct wined3d_rasterizer_state *wined3d_state;
    D3D11_RASTERIZER_DESC2 desc;
    struct wine_rb_entry entry;
    ID3D11Device5 *device;
};

HRESULT d3d_rasterizer_state_create(struct d3d_device *device, const D3D11_RASTERIZER_DESC2 *desc,
        struct d3d_rasterizer_state **state);
struct d3d_rasterizer_state *unsafe_impl_from_ID3D11RasterizerState(ID3D11RasterizerState *iface);
struct d3d_rasterizer_state *unsafe_impl_from_ID3D10RasterizerState(ID3D10RasterizerState *iface);

/* ID3D11SamplerState, ID3D10SamplerState */
struct d3d_sampler_state
{
    ID3D11SamplerState ID3D11SamplerState_iface;
    ID3D10SamplerState ID3D10SamplerState_iface;
    LONG refcount;

    struct wined3d_private_store private_store;
    struct wined3d_sampler *wined3d_sampler;
    D3D11_SAMPLER_DESC desc;
    struct wine_rb_entry entry;
    ID3D11Device5 *device;
};

HRESULT d3d_sampler_state_create(struct d3d_device *device, const D3D11_SAMPLER_DESC *desc,
        struct d3d_sampler_state **state);
struct d3d_sampler_state *unsafe_impl_from_ID3D11SamplerState(ID3D11SamplerState *iface);
struct d3d_sampler_state *unsafe_impl_from_ID3D10SamplerState(ID3D10SamplerState *iface);

/* ID3D11Query, ID3D10Query */
struct d3d_query
{
    ID3D11Query ID3D11Query_iface;
    ID3D10Query ID3D10Query_iface;
    LONG refcount;

    struct wined3d_private_store private_store;
    struct wined3d_query *wined3d_query;
    BOOL predicate;
    D3D11_QUERY_DESC desc;
    ID3D11Device5 *device;
};

HRESULT d3d_query_create(struct d3d_device *device, const D3D11_QUERY_DESC *desc, BOOL predicate,
        struct d3d_query **query);
struct d3d_query *unsafe_impl_from_ID3D11Query(ID3D11Query *iface);
struct d3d_query *unsafe_impl_from_ID3D10Query(ID3D10Query *iface);
struct d3d_query *unsafe_impl_from_ID3D11Asynchronous(ID3D11Asynchronous *iface);

struct d3d_device_context_state_entry
{
    struct d3d_device *device;
    struct wined3d_state *wined3d_state;
};

/* ID3DDeviceContextState */
struct d3d_device_context_state
{
    ID3DDeviceContextState ID3DDeviceContextState_iface;
    LONG refcount, private_refcount;

    struct wined3d_private_store private_store;
    D3D_FEATURE_LEVEL feature_level;
    GUID emulated_interface;

    struct d3d_device_context_state_entry *entries;
    SIZE_T entries_size;
    SIZE_T entry_count;

    struct wined3d_device *wined3d_device;
    ID3D11Device5 *device;
};

/* ID3D11DeviceContext */
struct d3d11_device_context
{
    ID3D11DeviceContext4 ID3D11DeviceContext4_iface;
    ID3D11Multithread ID3D11Multithread_iface;
    ID3D11VideoContext ID3D11VideoContext_iface;
    ID3DUserDefinedAnnotation ID3DUserDefinedAnnotation_iface;
    LONG refcount;

    D3D11_DEVICE_CONTEXT_TYPE type;
    struct wined3d_device_context *wined3d_context;
    struct d3d_device *device;

    struct wined3d_private_store private_store;
};

/* ID3D11Device, ID3D10Device1 */
struct d3d_device
{
    IUnknown IUnknown_inner;
    ID3D11Device5 ID3D11Device5_iface;
    ID3D11On12Device2 ID3D11On12Device2_iface;
    IWineD3D11Frontend IWineD3D11Frontend_iface;
    ID3D10Device1 ID3D10Device1_iface;
    ID3D10Multithread ID3D10Multithread_iface;
    IWineDXGIDeviceParent IWineDXGIDeviceParent_iface;
    ID3D11VideoDevice1 ID3D11VideoDevice1_iface;
    IUnknown *outer_unk;
    LONG refcount;

    BOOL d3d11_only;
    /* D3D11On12: the immediate context is a wined3d shared context on the Direct3D 12 frontend's wined3d device
     * (d3d_device_init_on12()). The device refers to the Direct3D 12 device and to the queues it was made for. */
    BOOL on12;
    ID3D12Device *d3d12_device;
    ID3D12CommandQueue **d3d12_queues;
    UINT d3d12_queue_count;
    /* The device's referenced wrappers of buffers (struct d3d_buffer), newest first. Under the wined3d lock. */
    struct list wrapper_buffers;

    struct d3d_device_context_state *state;
    struct d3d11_device_context immediate_context;

    struct wined3d_device_parent device_parent;
    struct wined3d_device *wined3d_device;

    struct wine_rb_tree blend_states;
    struct wine_rb_tree depthstencil_states;
    struct wine_rb_tree rasterizer_states;
    struct wine_rb_tree sampler_states;

    struct d3d_device_context_state **context_states;
    SIZE_T context_states_size;
    SIZE_T context_state_count;
};

struct d3d11_command_list
{
    ID3D11CommandList ID3D11CommandList_iface;
    LONG refcount;

    ID3D11Device5 *device;
    struct wined3d_command_list *wined3d_list;
    struct wined3d_private_store private_store;
};

static inline struct d3d_device *impl_from_ID3D11Device(ID3D11Device *iface)
{
    return CONTAINING_RECORD((ID3D11Device5 *)iface, struct d3d_device, ID3D11Device5_iface);
}

static inline struct d3d_device *impl_from_ID3D11Device5(ID3D11Device5 *iface)
{
    return CONTAINING_RECORD(iface, struct d3d_device, ID3D11Device5_iface);
}

static inline struct d3d_device *impl_from_ID3D10Device(ID3D10Device1 *iface)
{
    return CONTAINING_RECORD(iface, struct d3d_device, ID3D10Device1_iface);
}

void d3d_device_init(struct d3d_device *device, void *outer_unknown);
HRESULT d3d_device_init_on12(struct d3d_device *device, D3D_FEATURE_LEVEL feature_level);

struct d3d_video_decoder
{
    ID3D11VideoDecoder ID3D11VideoDecoder_iface;
    LONG refcount;

    struct wined3d_private_store private_store;
    struct d3d_device *device;
    struct wined3d_decoder *wined3d_decoder;
};

HRESULT d3d_video_decoder_create(struct d3d_device *device, const D3D11_VIDEO_DECODER_DESC *desc,
        const D3D11_VIDEO_DECODER_CONFIG *config, struct d3d_video_decoder **decoder);
struct d3d_video_decoder *unsafe_impl_from_ID3D11VideoDecoder(ID3D11VideoDecoder *iface);

HRESULT WINAPI DXGID3D10CreateDevice(HMODULE d3d10core, IDXGIFactory *factory, IDXGIAdapter *adapter,
        unsigned int flags, const D3D_FEATURE_LEVEL *feature_levels, unsigned int level_count, void **device);
HRESULT WINAPI DXGID3D10RegisterLayers(const struct dxgi_device_layer *layers, UINT layer_count);

#endif /* __WINE_D3D11_PRIVATE_H */
