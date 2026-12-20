/*
 * Copyright 2009, 2011 Henri Verbeet for CodeWeavers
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

#include "wined3d_private.h"
#include "wined3d_gl.h"
#include "wined3d_vk.h"

WINE_DEFAULT_DEBUG_CHANNEL(d3d);
WINE_DECLARE_DEBUG_CHANNEL(d3d_nvfp); /* WINESKIN: nv_fastpath.c */

#define WINED3D_VIEW_CUBE_ARRAY (WINED3D_VIEW_TEXTURE_CUBE | WINED3D_VIEW_TEXTURE_ARRAY)

static BOOL is_stencil_view_format(const struct wined3d_format *format)
{
    return format->id == WINED3DFMT_X24_TYPELESS_G8_UINT
            || format->id == WINED3DFMT_X32_TYPELESS_G8X24_UINT;
}

static GLenum get_texture_view_target(const struct wined3d_gl_info *gl_info,
        const struct wined3d_view_desc *desc, const struct wined3d_texture_gl *texture_gl)
{
    static const struct
    {
        GLenum texture_target;
        unsigned int view_flags;
        GLenum view_target;
        enum wined3d_gl_extension extension;
    }
    view_types[] =
    {
        {GL_TEXTURE_CUBE_MAP,  WINED3D_VIEW_TEXTURE_CUBE, GL_TEXTURE_CUBE_MAP},
        {GL_TEXTURE_3D,        0, GL_TEXTURE_3D},

        {GL_TEXTURE_2D,       0,                          GL_TEXTURE_2D},
        {GL_TEXTURE_2D,       WINED3D_VIEW_TEXTURE_ARRAY, GL_TEXTURE_2D_ARRAY},
        {GL_TEXTURE_2D_ARRAY, 0,                          GL_TEXTURE_2D},
        {GL_TEXTURE_2D_ARRAY, WINED3D_VIEW_TEXTURE_ARRAY, GL_TEXTURE_2D_ARRAY},
        {GL_TEXTURE_2D_ARRAY, WINED3D_VIEW_TEXTURE_CUBE,  GL_TEXTURE_CUBE_MAP},
        {GL_TEXTURE_2D_ARRAY, WINED3D_VIEW_CUBE_ARRAY,    GL_TEXTURE_CUBE_MAP_ARRAY, ARB_TEXTURE_CUBE_MAP_ARRAY},

        {GL_TEXTURE_2D_MULTISAMPLE,       0,                          GL_TEXTURE_2D_MULTISAMPLE},
        {GL_TEXTURE_2D_MULTISAMPLE,       WINED3D_VIEW_TEXTURE_ARRAY, GL_TEXTURE_2D_MULTISAMPLE_ARRAY},
        {GL_TEXTURE_2D_MULTISAMPLE_ARRAY, 0,                          GL_TEXTURE_2D_MULTISAMPLE},
        {GL_TEXTURE_2D_MULTISAMPLE_ARRAY, WINED3D_VIEW_TEXTURE_ARRAY, GL_TEXTURE_2D_MULTISAMPLE_ARRAY},

        {GL_TEXTURE_1D,       0,                          GL_TEXTURE_1D},
        {GL_TEXTURE_1D,       WINED3D_VIEW_TEXTURE_ARRAY, GL_TEXTURE_1D_ARRAY},
        {GL_TEXTURE_1D_ARRAY, 0,                          GL_TEXTURE_1D},
        {GL_TEXTURE_1D_ARRAY, WINED3D_VIEW_TEXTURE_ARRAY, GL_TEXTURE_1D_ARRAY},
    };
    unsigned int flags = desc->flags & (WINED3D_VIEW_BUFFER_RAW | WINED3D_VIEW_BUFFER_APPEND
            | WINED3D_VIEW_BUFFER_COUNTER | WINED3D_VIEW_TEXTURE_CUBE | WINED3D_VIEW_TEXTURE_ARRAY);
    unsigned int i;

    for (i = 0; i < ARRAY_SIZE(view_types); ++i)
    {
        if (view_types[i].texture_target != texture_gl->target || view_types[i].view_flags != flags)
            continue;
        if (gl_info->supported[view_types[i].extension])
            return view_types[i].view_target;

        FIXME("Extension %#x not supported.\n", view_types[i].extension);
    }

    FIXME("Unhandled view flags %#x for texture target %#x.\n", flags, texture_gl->target);
    return texture_gl->target;
}

static bool find_format_plane_idx(const struct wined3d_format *resource_format,
        const struct wined3d_format *plane_format, unsigned int *plane_idx)
{
    if (plane_format->typeless_id == resource_format->plane_formats[0]->typeless_id)
    {
        *plane_idx = 0;
        return true;
    }
    if (plane_format->typeless_id == resource_format->plane_formats[1]->typeless_id)
    {
        *plane_idx = 1;
        return true;
    }
    return false;
}

static const struct wined3d_format *validate_resource_view(const struct wined3d_view_desc *desc,
        struct wined3d_resource *resource, BOOL mip_slice, BOOL allow_srgb_toggle)
{
    const struct wined3d_adapter *adapter = resource->device->adapter;
    const struct wined3d_format *format;
    unsigned int plane_idx;

    format = wined3d_get_format(adapter, desc->format_id, resource->bind_flags);
    if (resource->type == WINED3D_RTYPE_BUFFER && (desc->flags & WINED3D_VIEW_BUFFER_RAW))
    {
        if (format->id != WINED3DFMT_R32_TYPELESS)
        {
            WARN("Invalid format %s for raw buffer view.\n", debug_d3dformat(format->id));
            return NULL;
        }

        format = wined3d_get_format(adapter, WINED3DFMT_R32_UINT, resource->bind_flags);
    }

    if (wined3d_format_is_typeless(format))
    {
        WARN("Trying to create view for typeless format %s.\n", debug_d3dformat(format->id));
        return NULL;
    }

    if (resource->type == WINED3D_RTYPE_BUFFER)
    {
        struct wined3d_buffer *buffer = buffer_from_resource(resource);
        unsigned int buffer_size, element_size;

        if (buffer->structure_byte_stride)
        {
            if (desc->format_id != WINED3DFMT_UNKNOWN)
            {
                WARN("Invalid format %s for structured buffer view.\n", debug_d3dformat(desc->format_id));
                return NULL;
            }

            format = wined3d_get_format(adapter, WINED3DFMT_R32_UINT, resource->bind_flags);
            element_size = buffer->structure_byte_stride;
        }
        else
        {
            element_size = format->byte_count;
        }

        if (!element_size)
            return NULL;

        buffer_size = buffer->resource.size / element_size;
        if (!wined3d_bound_range(desc->u.buffer.start_idx, desc->u.buffer.count, buffer_size))
            return NULL;
    }
    else
    {
        struct wined3d_texture *texture = texture_from_resource(resource);
        unsigned int depth_or_layer_count;

        if (resource->format->attrs & WINED3D_FORMAT_ATTR_PLANAR)
        {
            /* WINESKIN: a plane is viewed as unsigned normalised or unsigned integer numbers. */
            if (!find_format_plane_idx(resource->format, format, &plane_idx)
                    || !(format->attrs & WINED3D_FORMAT_ATTR_UNSIGNED)
                    || !(format->attrs & (WINED3D_FORMAT_ATTR_NORMALISED | WINED3D_FORMAT_ATTR_INTEGER)))
            // if (!find_format_plane_idx(resource->format, format, &plane_idx))
            {
                WARN("Invalid view format %s for planar format %s.\n",
                        debug_d3dformat(format->id), debug_d3dformat(resource->format->id));
                return NULL;
            }
        }
        else if (resource->format->id != format->id && !wined3d_format_is_typeless(resource->format)
                && (!allow_srgb_toggle || !wined3d_formats_are_srgb_variants(resource->format->id, format->id)))
        {
            WARN("Trying to create incompatible view for non typeless format %s.\n",
                    debug_d3dformat(format->id));
            return NULL;
        }

        if (mip_slice && resource->type == WINED3D_RTYPE_TEXTURE_3D)
            depth_or_layer_count = wined3d_texture_get_level_depth(texture, desc->u.texture.level_idx);
        else
            depth_or_layer_count = texture->layer_count;

        if (!desc->u.texture.level_count
                || (mip_slice && desc->u.texture.level_count != 1)
                || !wined3d_bound_range(desc->u.texture.level_idx, desc->u.texture.level_count, texture->level_count)
                || !desc->u.texture.layer_count
                || !wined3d_bound_range(desc->u.texture.layer_idx, desc->u.texture.layer_count, depth_or_layer_count))
            return NULL;
    }

    return format;
}

/* WINESKIN: see wined3d_rendertarget_view.uint_unorm; "storage" is the format of the texture the view
 * draws to. */
static unsigned int rendertarget_view_gl_uint_unorm(const struct wined3d_format *storage,
        const struct wined3d_format *view_format)
{
    struct wined3d_gl_texel_format stored, viewed;
    unsigned int i, size;

    wined3d_gl_texel_format_from_format(&stored, storage);
    wined3d_gl_texel_format_from_format(&viewed, view_format);
    if (stored.type != WINED3D_GL_TEXEL_UNORM || viewed.type != WINED3D_GL_TEXEL_UINT
            || memcmp(stored.bits, viewed.bits, sizeof(stored.bits)))
        return 0;
    if (viewed.bits[0] == 10 && viewed.bits[1] == 10 && viewed.bits[2] == 10 && viewed.bits[3] == 2)
        return WINED3D_RT_UINT_UNORM_10_10_10_2;
    size = viewed.bits[0];
    for (i = 1; i < 4; ++i)
    {
        if (viewed.bits[i] && viewed.bits[i] != size)
            size = 0;
    }
    if (size == 8)
        return WINED3D_RT_UINT_UNORM_8;
    if (size == 16)
        return WINED3D_RT_UINT_UNORM_16;
    FIXME("A %s render target view draws integers to a texture stored as %s.\n",
            debug_d3dformat(view_format->id), debug_d3dformat(storage->id));
    return 0;
}

/* WINESKIN: a view of a plane of a planar texture (struct wined3d_texture_gl). A view in the format the
 * plane is stored in is the plane's texture; a shader resource view of another kind of number is a texture
 * of its own (view_copy_gl.c). A render target view of another kind of number is the plane's texture too,
 * and "uint_unorm" gets how pixel shaders write to it (wined3d_rendertarget_view.uint_unorm). Called from
 * the command stream thread. */
static void create_plane_view(struct wined3d_gl_view *view, struct wined3d_texture_gl *texture_gl,
        const struct wined3d_format *view_format, bool shader_resource, unsigned int *uint_unorm)
{
    struct wined3d_context_gl *context_gl;
    struct wined3d_gl_plane plane;
    unsigned int plane_idx = 0;

    find_format_plane_idx(texture_gl->t.resource.format, view_format, &plane_idx);
    context_gl = wined3d_context_gl(context_acquire(texture_gl->t.resource.device, NULL, 0));
    wined3d_texture_gl_prepare_texture(texture_gl, context_gl, false);
    wined3d_texture_gl_get_plane(texture_gl, plane_idx, &plane);
    if (view_format->id != plane.format->id && shader_resource)
    {
        context_release(&context_gl->c);
        wined3d_gl_view_create_plane_copy(view, texture_gl, plane_idx, view_format);
        return;
    }
    if (view_format->id != plane.format->id)
        *uint_unorm = rendertarget_view_gl_uint_unorm(plane.format, view_format);
    view->target = GL_TEXTURE_2D;
    view->name = plane.name;
    view->plane_texture = true;
    context_release(&context_gl->c);
}

/* WINESKIN: "layers_from_desc": whoever uses the view takes its layers from its description when it has no
 * OpenGL view: the framebuffer attaches the layer of a render target view of one layer from the texture
 * (wined3d_context_gl_set_fbo_key_for_render_target()), and the OpenCL images, the NVIDIA fast path's shadow
 * layout and the draws for unordered access view stores take an unordered access view's layers from it
 * (cl_get_texture_view(), nvfp_texture_shadow_layout(), wined3d_context_gl_draw_uav_store_layers()). */
static void create_texture_view(struct wined3d_gl_view *view, GLenum view_target,
        const struct wined3d_view_desc *desc, struct wined3d_texture_gl *texture_gl,
        const struct wined3d_format *view_format, bool layers_from_desc)
{
    const struct wined3d_format_gl *view_format_gl;
    unsigned int level_idx, layer_idx, layer_count;
    const struct wined3d_gl_info *gl_info;
    struct wined3d_context_gl *context_gl;
    struct wined3d_context *context;
    GLuint texture_name;

    view_format_gl = wined3d_format_gl(view_format);
    view->target = view_target;

    if (texture_gl->t.resource.format->attrs & WINED3D_FORMAT_ATTR_PLANAR)
    {
        FIXME("Planar views are not implemented for OpenGL.\n");
        return;
    }

    context = context_acquire(texture_gl->t.resource.device, NULL, 0);
    context_gl = wined3d_context_gl(context);
    gl_info = context_gl->gl_info;

    if (!gl_info->supported[ARB_TEXTURE_VIEW])
    {
        context_release(context);
        /* WINESKIN: a view of all of a texture's layers, or of layers its users take from its description
         * (see above), in the texture's format, or in a format of its family when the texture is typeless or
         * stored for sRGB views (srgb_view_internal), is the texture itself, with the levels and the sRGB
         * decoding that the view asks for set where it is bound (wined3d_shader_resource_view_gl_apply_view()). */
        if (view_target == texture_gl->target && ((!desc->u.texture.layer_idx
                && desc->u.texture.layer_count >= texture_gl->t.layer_count) || layers_from_desc))
        {
            const struct wined3d_format *format = texture_gl->t.resource.format;
            const struct wined3d_format_gl *format_gl = wined3d_format_gl(format);
            bool srgb_storage = format_gl->srgb_view_internal && wined3d_gl_get_internal_format(
                    &texture_gl->t.resource, format_gl, false) == format_gl->srgb_view_internal;

            if (view_format->id == format->id || (view_format->typeless_id == format->typeless_id
                    && (wined3d_format_is_typeless(format) || srgb_storage)
                    && (view_format_gl->internal == format_gl->internal
                    || view_format_gl->internal == format_gl->srgb_view_internal)))
                return;
        }
        /* WINESKIN: what the view asks for */
        /* FIXME("OpenGL implementation does not support texture views.\n"); */
        FIXME("OpenGL implementation does not support texture views (texture %p %s %ux%u, %u levels, %u layers, target %#x;"
                " view %s, target %#x, levels %u+%u, layers %u+%u).\n", texture_gl,
                debug_d3dformat(texture_gl->t.resource.format->id), texture_gl->t.resource.width,
                texture_gl->t.resource.height, texture_gl->t.level_count, texture_gl->t.layer_count,
                texture_gl->target, debug_d3dformat(view_format->id), view_target, desc->u.texture.level_idx,
                desc->u.texture.level_count, desc->u.texture.layer_idx, desc->u.texture.layer_count);
        return;
    }

    wined3d_texture_gl_prepare_texture(texture_gl, context_gl, false);
    texture_name = wined3d_texture_gl_get_texture_name(texture_gl, context, FALSE);

    level_idx = desc->u.texture.level_idx;
    layer_idx = desc->u.texture.layer_idx;
    layer_count = desc->u.texture.layer_count;
    if (view_target == GL_TEXTURE_3D)
    {
        if (layer_idx || layer_count != wined3d_texture_get_level_depth(&texture_gl->t, level_idx))
            FIXME("Depth slice (%u-%u) not supported.\n", layer_idx, layer_count);
        layer_idx = 0;
        layer_count = 1;
    }

    gl_info->gl_ops.gl.p_glGenTextures(1, &view->name);
    GL_EXTCALL(glTextureView(view->name, view->target, texture_name, view_format_gl->internal,
            level_idx, desc->u.texture.level_count, layer_idx, layer_count));
    checkGLcall("create texture view");

    if (is_stencil_view_format(view_format))
    {
        static const GLint swizzle[] = {GL_ZERO, GL_RED, GL_ZERO, GL_ZERO};

        if (!gl_info->supported[ARB_STENCIL_TEXTURING])
        {
            context_release(context);
            FIXME("OpenGL implementation does not support stencil texturing.\n");
            return;
        }

        wined3d_context_gl_bind_texture(context_gl, view->target, view->name);
        gl_info->gl_ops.gl.p_glTexParameteriv(view->target, GL_TEXTURE_SWIZZLE_RGBA, swizzle);
        gl_info->gl_ops.gl.p_glTexParameteri(view->target, GL_DEPTH_STENCIL_TEXTURE_MODE, GL_STENCIL_INDEX);
        checkGLcall("initialize stencil view");

        context_invalidate_compute_state(context, STATE_COMPUTE_SHADER_RESOURCE_BINDING);
        context_invalidate_state(context, STATE_GRAPHICS_SHADER_RESOURCE_BINDING);
    }
    else if (!is_identity_fixup(view_format->color_fixup) && can_use_texture_swizzle(context->d3d_info, view_format))
    {
        GLint swizzle[4];

        wined3d_context_gl_bind_texture(context_gl, view->target, view->name);
        wined3d_gl_texture_swizzle_from_color_fixup(swizzle, view_format->color_fixup);
        gl_info->gl_ops.gl.p_glTexParameteriv(view->target, GL_TEXTURE_SWIZZLE_RGBA, swizzle);
        checkGLcall("set format swizzle");

        context_invalidate_compute_state(context, STATE_COMPUTE_SHADER_RESOURCE_BINDING);
        context_invalidate_state(context, STATE_GRAPHICS_SHADER_RESOURCE_BINDING);
    }

    context_release(context);
}

/* WINESKIN: copies the viewed part of the buffer to the view's own buffer;
 * see struct wined3d_gl_view. Context activation is done by the caller. */
void wined3d_gl_view_load_buffer_range(struct wined3d_gl_view *view, const struct wined3d_bo *bo,
        bool force, struct wined3d_context_gl *context_gl)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;

    if (!force && view->range_serial == bo->content_serial)
        return;
    view->range_serial = bo->content_serial;

    if (view->range_convert)
    {
        wined3d_context_gl_convert_buffer_elements(context_gl, view->range_convert, view->range_source,
                view->range_offset, view->range_size / view->range_convert->f.byte_count, view->range_bo);
        return;
    }

    wined3d_context_gl_bind_bo(context_gl, GL_COPY_READ_BUFFER, view->range_source);
    wined3d_context_gl_bind_bo(context_gl, GL_COPY_WRITE_BUFFER, view->range_bo);
    GL_EXTCALL(glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER,
            view->range_offset, 0, view->range_size));
    checkGLcall("copy buffer view range");
}

/* WINESKIN: the internal formats OpenGL 4.1 attaches a buffer to a buffer
 * texture with; glTexBuffer() fails with GL_INVALID_ENUM for others. */
static bool gl_buffer_texture_format_supported(GLenum internal)
{
    switch (internal)
    {
        case GL_R8: case GL_R16: case GL_R16F: case GL_R32F:
        case GL_R8I: case GL_R16I: case GL_R32I: case GL_R8UI: case GL_R16UI: case GL_R32UI:
        case GL_RG8: case GL_RG16: case GL_RG16F: case GL_RG32F:
        case GL_RG8I: case GL_RG16I: case GL_RG32I: case GL_RG8UI: case GL_RG16UI: case GL_RG32UI:
        case GL_RGB32F: case GL_RGB32I: case GL_RGB32UI:
        case GL_RGBA8: case GL_RGBA16: case GL_RGBA16F: case GL_RGBA32F:
        case GL_RGBA8I: case GL_RGBA16I: case GL_RGBA32I: case GL_RGBA8UI: case GL_RGBA16UI: case GL_RGBA32UI:
            return true;
        default:
            return false;
    }
}

/* WINESKIN: "words4": the view is of a structured buffer; see struct wined3d_gl_view. */
#define WINED3D_SPARE_BUFFER_TEXTURES 512

/* WINESKIN: a destroyed buffer view leaves its buffer texture, and the range buffer it is attached to, for the next
 * buffer view (create_buffer_texture()): glGenTextures(), glDeleteTextures() and glDeleteBuffers() each wait for
 * Apple's multithreaded OpenGL engine to run everything queued before them. Direct3D 12 programs make views of new
 * parts of their upload buffers every frame (BIT.TRIP Rerunner: 6 % of the command stream thread in glGenTextures()).
 * A kept texture stays attached to its storage; units holding a buffer texture are unbound before a buffer goes
 * away (wined3d_context_gl_unbind_buffer_textures()). Returns whether the view's texture is kept. */
bool wined3d_device_gl_keep_buffer_texture(struct wined3d_device_gl *device_gl, const struct wined3d_gl_view *view)
{
    struct wined3d_spare_buffer_texture *spare;

    if (view->target != GL_TEXTURE_BUFFER || !view->name || view->copy
            || device_gl->spare_buffer_texture_count >= WINED3D_SPARE_BUFFER_TEXTURES
            || !wined3d_array_reserve((void **)&device_gl->spare_buffer_textures, &device_gl->spare_buffer_textures_size,
            device_gl->spare_buffer_texture_count + 1, sizeof(*device_gl->spare_buffer_textures)))
        return false;
    spare = &device_gl->spare_buffer_textures[device_gl->spare_buffer_texture_count++];
    spare->name = view->name;
    spare->range_bo = view->range_bo;
    /* the storage of a converted view's range buffer is another size */
    spare->range_size = view->range_convert ? 0 : view->range_size;
    return true;
}

void wined3d_device_gl_destroy_spare_buffer_textures(struct wined3d_device_gl *device_gl,
        struct wined3d_context_gl *context_gl)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    SIZE_T i;

    for (i = 0; i < device_gl->spare_buffer_texture_count; ++i)
    {
        context_gl_resource_released(&device_gl->d, device_gl->spare_buffer_textures[i].name, FALSE);
        gl_info->gl_ops.gl.p_glDeleteTextures(1, &device_gl->spare_buffer_textures[i].name);
        if (device_gl->spare_buffer_textures[i].range_bo)
            GL_EXTCALL(glDeleteBuffers(1, &device_gl->spare_buffer_textures[i].range_bo));
    }
    checkGLcall("destroy spare buffer textures");
    device_gl->spare_buffer_texture_count = 0;
    free(device_gl->spare_buffer_textures);
    device_gl->spare_buffer_textures = NULL;
    device_gl->spare_buffer_textures_size = 0;
}

static void create_buffer_texture(struct wined3d_gl_view *view, struct wined3d_context_gl *context_gl,
        struct wined3d_buffer *buffer, const struct wined3d_format_gl *view_format_gl,
        unsigned int offset, unsigned int size, bool words4)
// static void create_buffer_texture(struct wined3d_gl_view *view, struct wined3d_context_gl *context_gl,
//         struct wined3d_buffer *buffer, const struct wined3d_format_gl *view_format_gl,
//         unsigned int offset, unsigned int size)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    const struct wined3d_bo_gl *bo_gl;
    bool convert; /* WINESKIN */
    GLuint words4_bo = 0; /* WINESKIN: what the texture of four words a texel is attached to */

    if (!gl_info->supported[ARB_TEXTURE_BUFFER_OBJECT])
    {
        FIXME("OpenGL implementation does not support buffer textures.\n");
        return;
    }

    wined3d_buffer_load_location(buffer, &context_gl->c, WINED3D_LOCATION_BUFFER);
    bo_gl = wined3d_bo_gl(buffer->buffer_object);
    offset += bo_gl->b.buffer_offset;

    if ((offset & (gl_info->limits.texture_buffer_offset_alignment - 1)))
    {
        FIXME("Buffer offset %u is not %u byte aligned.\n",
                offset, gl_info->limits.texture_buffer_offset_alignment);
        return;
    }

    /* WINESKIN: see buffer_convert_gl.c. */
    convert = !gl_info->supported[ARB_TEXTURE_BUFFER_RANGE]
            && !gl_buffer_texture_format_supported(view_format_gl->internal);
    if (convert && (!size || offset + size > bo_gl->size || !view_format_gl->f.byte_count
            || !wined3d_gl_buffer_view_format_convertible(gl_info, view_format_gl)))
    {
        FIXME("%s (internal format %#x) is not a buffer texture format.\n",
                debug_d3dformat(view_format_gl->f.id), view_format_gl->internal);
        convert = false;
    }

    view->target = GL_TEXTURE_BUFFER;
    if (!view->name)
    {
        /* WINESKIN: a spare of the same kind, see wined3d_device_gl_keep_buffer_texture() */
        struct wined3d_device_gl *device_gl = wined3d_device_gl(context_gl->c.device);
        bool range = !gl_info->supported[ARB_TEXTURE_BUFFER_RANGE] && (convert
                || (size && (offset || size != bo_gl->size) && offset + size <= bo_gl->size));
        SIZE_T i = device_gl->spare_buffer_texture_count;

        while (i && !view->range_bo && (!device_gl->spare_buffer_textures[i - 1].range_bo) == range)
            --i;
        if (i && !view->range_bo)
        {
            struct wined3d_spare_buffer_texture *spare = &device_gl->spare_buffer_textures[i - 1];

            view->name = spare->name;
            view->range_bo = spare->range_bo;
            view->range_size = spare->range_size;
            *spare = device_gl->spare_buffer_textures[--device_gl->spare_buffer_texture_count];
        }
        else
        {
            gl_info->gl_ops.gl.p_glGenTextures(1, &view->name);
        }
    }

    wined3d_context_gl_bind_texture(context_gl, GL_TEXTURE_BUFFER, view->name);
    if (gl_info->supported[ARB_TEXTURE_BUFFER_RANGE])
    {
        GL_EXTCALL(glTexBufferRange(GL_TEXTURE_BUFFER, view_format_gl->internal, bo_gl->id, offset, size));
    }
    /* WINESKIN: see buffer_convert_gl.c. */
    else if (convert)
    {
        GLsizeiptr converted_size = (GLsizeiptr)(size / view_format_gl->f.byte_count) * 4 * sizeof(float);

        if (!view->range_bo)
            GL_EXTCALL(glGenBuffers(1, &view->range_bo));
        wined3d_context_gl_bind_bo(context_gl, GL_COPY_WRITE_BUFFER, view->range_bo);
        if (view->range_size != size || view->range_convert != view_format_gl)
            GL_EXTCALL(glBufferData(GL_COPY_WRITE_BUFFER, converted_size, NULL, GL_STREAM_COPY));
        view->range_source = bo_gl->id;
        view->range_offset = offset;
        view->range_size = size;
        view->range_convert = view_format_gl;
        GL_EXTCALL(glTexBuffer(GL_TEXTURE_BUFFER, GL_RGBA32F, view->range_bo));
        wined3d_gl_view_load_buffer_range(view, &bo_gl->b, true, context_gl);
    }
    /* WINESKIN: see struct wined3d_gl_view. */
    else if (size && (offset || size != bo_gl->size) && offset + size <= bo_gl->size)
    {
        if (!view->range_bo)
            GL_EXTCALL(glGenBuffers(1, &view->range_bo));
        wined3d_context_gl_bind_bo(context_gl, GL_COPY_WRITE_BUFFER, view->range_bo);
        if (view->range_size != size)
            GL_EXTCALL(glBufferData(GL_COPY_WRITE_BUFFER, size, NULL, GL_STREAM_COPY));
        view->range_source = bo_gl->id;
        view->range_offset = offset;
        view->range_size = size;
        GL_EXTCALL(glTexBuffer(GL_TEXTURE_BUFFER, view_format_gl->internal, view->range_bo));
        wined3d_gl_view_load_buffer_range(view, &bo_gl->b, true, context_gl);
        if (!(size % 16)) /* WINESKIN */
            words4_bo = view->range_bo;
    }
    else
    {
        /* if (offset || size != buffer->resource.size)
            FIXME("OpenGL implementation does not support ARB_texture_buffer_range.\n"); (WINESKIN) */
        GL_EXTCALL(glTexBuffer(GL_TEXTURE_BUFFER, view_format_gl->internal, bo_gl->id));
        if (!(bo_gl->size % 16)) /* WINESKIN */
            words4_bo = bo_gl->id;
    }
    checkGLcall("Create buffer texture");

    /* WINESKIN: see struct wined3d_gl_view. */
    if (words4 && words4_bo && view_format_gl->internal == GL_R32UI)
    {
        if (!view->words4_name)
            gl_info->gl_ops.gl.p_glGenTextures(1, &view->words4_name);
        wined3d_context_gl_bind_texture(context_gl, GL_TEXTURE_BUFFER, view->words4_name);
        GL_EXTCALL(glTexBuffer(GL_TEXTURE_BUFFER, GL_RGBA32UI, words4_bo));
        checkGLcall("Create buffer texture of four words a texel");
    }
    else if (view->words4_name)
    {
        context_gl_resource_released(context_gl->c.device, view->words4_name, FALSE);
        gl_info->gl_ops.gl.p_glDeleteTextures(1, &view->words4_name);
        view->words4_name = 0;
    }

    context_invalidate_compute_state(&context_gl->c, STATE_COMPUTE_SHADER_RESOURCE_BINDING);
    context_invalidate_state(&context_gl->c, STATE_GRAPHICS_SHADER_RESOURCE_BINDING);
}

static void get_buffer_view_range(const struct wined3d_buffer *buffer,
        const struct wined3d_view_desc *desc, const struct wined3d_format *view_format,
        unsigned int *offset, unsigned int *size)
{
    if (desc->format_id == WINED3DFMT_UNKNOWN)
    {
        *offset = desc->u.buffer.start_idx * buffer->structure_byte_stride;
        *size = desc->u.buffer.count * buffer->structure_byte_stride;
    }
    else
    {
        *offset = desc->u.buffer.start_idx * view_format->byte_count;
        *size = desc->u.buffer.count * view_format->byte_count;
    }
}

/* WINESKIN: the part of its buffer a buffer view sees, in bytes. */
void wined3d_shader_resource_view_buffer_range(const struct wined3d_shader_resource_view *view,
        unsigned int *offset, unsigned int *size)
{
    get_buffer_view_range(buffer_from_resource(view->resource), &view->desc, view->format, offset, size);
}

static void create_buffer_view(struct wined3d_gl_view *view, struct wined3d_context *context,
        const struct wined3d_view_desc *desc, struct wined3d_buffer *buffer,
        const struct wined3d_format *view_format)
{
    unsigned int offset, size;

    get_buffer_view_range(buffer, desc, view_format, &offset, &size);
    /* WINESKIN: the last argument; see struct wined3d_gl_view. */
    create_buffer_texture(view, wined3d_context_gl(context), buffer, wined3d_format_gl(view_format), offset, size,
            desc->format_id == WINED3DFMT_UNKNOWN && !(desc->flags & WINED3D_VIEW_BUFFER_RAW));
    // create_buffer_texture(view, wined3d_context_gl(context), buffer, wined3d_format_gl(view_format), offset, size);
}

static void wined3d_view_invalidate_location(struct wined3d_resource *resource,
        const struct wined3d_view_desc *desc, DWORD location)
{
    unsigned int i, sub_resource_idx;
    struct wined3d_texture *texture;

    if (resource->type == WINED3D_RTYPE_BUFFER)
    {
        wined3d_buffer_invalidate_location(buffer_from_resource(resource), location);
        return;
    }

    texture = texture_from_resource(resource);
    if (resource->type == WINED3D_RTYPE_TEXTURE_3D)
    {
        wined3d_texture_invalidate_location(texture, desc->u.texture.level_idx, location);
        return;
    }

    sub_resource_idx = desc->u.texture.layer_idx * texture->level_count + desc->u.texture.level_idx;
    for (i = 0; i < desc->u.texture.layer_count; ++i, sub_resource_idx += texture->level_count)
        wined3d_texture_invalidate_location(texture, sub_resource_idx, location);
}

static void wined3d_view_load_location(struct wined3d_resource *resource,
        const struct wined3d_view_desc *desc, struct wined3d_context *context, DWORD location)
{
    unsigned int i, sub_resource_idx;
    struct wined3d_texture *texture;

    if (resource->type == WINED3D_RTYPE_BUFFER)
    {
        wined3d_buffer_load_location(buffer_from_resource(resource), context, location);
        return;
    }

    texture = texture_from_resource(resource);
    if (resource->type == WINED3D_RTYPE_TEXTURE_3D)
    {
        wined3d_texture_load_location(texture, desc->u.texture.level_idx, context, location);
        return;
    }

    sub_resource_idx = desc->u.texture.layer_idx * texture->level_count + desc->u.texture.level_idx;
    for (i = 0; i < desc->u.texture.layer_count; ++i, sub_resource_idx += texture->level_count)
        wined3d_texture_load_location(texture, sub_resource_idx, context, location);
}

ULONG CDECL wined3d_rendertarget_view_incref(struct wined3d_rendertarget_view *view)
{
    unsigned int refcount = InterlockedIncrement(&view->refcount);

    TRACE("%p increasing refcount to %u.\n", view, refcount);

    return refcount;
}

void wined3d_rendertarget_view_cleanup(struct wined3d_rendertarget_view *view)
{
    view->parent_ops->wined3d_object_destroyed(view->parent);
}

ULONG CDECL wined3d_rendertarget_view_decref(struct wined3d_rendertarget_view *view)
{
    unsigned int refcount = InterlockedDecrement(&view->refcount);

    TRACE("%p decreasing refcount to %u.\n", view, refcount);

    if (!refcount)
    {
        struct wined3d_resource *resource = view->resource;

        /* Release the resource after destroying the view.
         * See wined3d_shader_resource_view_decref(). */
        wined3d_mutex_lock();
        resource->device->adapter->adapter_ops->adapter_destroy_rendertarget_view(view);
        wined3d_mutex_unlock();
        wined3d_resource_decref(resource);
    }

    return refcount;
}

void * CDECL wined3d_rendertarget_view_get_parent(const struct wined3d_rendertarget_view *view)
{
    TRACE("view %p.\n", view);

    return view->parent;
}

void * CDECL wined3d_rendertarget_view_get_sub_resource_parent(const struct wined3d_rendertarget_view *view)
{
    struct wined3d_texture *texture;

    TRACE("view %p.\n", view);

    if (view->resource->type == WINED3D_RTYPE_BUFFER)
        return wined3d_buffer_get_parent(buffer_from_resource(view->resource));

    texture = texture_from_resource(view->resource);

    return texture->sub_resources[view->sub_resource_idx].parent;
}

void CDECL wined3d_rendertarget_view_set_parent(struct wined3d_rendertarget_view *view,
        void *parent, const struct wined3d_parent_ops *parent_ops)
{
    TRACE("view %p, parent %p, parent_ops %p.\n", view, parent, parent_ops);

    view->parent = parent;
    view->parent_ops = parent_ops;
}

struct wined3d_resource * CDECL wined3d_rendertarget_view_get_resource(const struct wined3d_rendertarget_view *view)
{
    TRACE("view %p.\n", view);

    return view->resource;
}

void wined3d_rendertarget_view_get_drawable_size(const struct wined3d_rendertarget_view *view,
        const struct wined3d_context *context, unsigned int *width, unsigned int *height)
{
    const struct wined3d_texture *texture;

    if (view->resource->type != WINED3D_RTYPE_TEXTURE_2D)
    {
        *width = view->width;
        *height = view->height;
        return;
    }

    texture = texture_from_resource(view->resource);
    if (texture->swapchain)
    {
        /* The drawable size of an onscreen drawable is the surface size.
         * (Actually: The window size, but the surface is created in window
         * size.) */
        *width = texture->resource.width;
        *height = texture->resource.height;
    }
    else
    {
        unsigned int level_idx = view->sub_resource_idx % texture->level_count;

        /* The drawable size of an FBO target is the OpenGL texture size,
         * which is the power of two size. */
        *width = wined3d_texture_get_level_width(texture, level_idx);
        *height = wined3d_texture_get_level_height(texture, level_idx);
    }
}

void wined3d_rendertarget_view_prepare_location(struct wined3d_rendertarget_view *view,
        struct wined3d_context *context, uint32_t location)
{
    struct wined3d_resource *resource = view->resource;
    unsigned int i, sub_resource_idx, layer_count;
    struct wined3d_texture *texture;

    if (resource->type == WINED3D_RTYPE_BUFFER)
    {
        FIXME("Not implemented for resources %s.\n", debug_d3dresourcetype(resource->type));
        return;
    }

    texture = texture_from_resource(resource);
    sub_resource_idx = view->sub_resource_idx;
    layer_count = resource->type != WINED3D_RTYPE_TEXTURE_3D ? view->layer_count : 1;
    for (i = 0; i < layer_count; ++i, sub_resource_idx += texture->level_count)
        wined3d_texture_prepare_location(texture, sub_resource_idx, context, location);
}

void wined3d_rendertarget_view_load_location(struct wined3d_rendertarget_view *view,
        struct wined3d_context *context, uint32_t location)
{
    wined3d_view_load_location(view->resource, &view->desc, context, location);
}

void wined3d_rendertarget_view_validate_location(struct wined3d_rendertarget_view *view, uint32_t location)
{
    struct wined3d_resource *resource = view->resource;
    unsigned int i, sub_resource_idx, layer_count;
    struct wined3d_texture *texture;

    if (resource->type == WINED3D_RTYPE_BUFFER)
    {
        FIXME("Not implemented for resources %s.\n", debug_d3dresourcetype(resource->type));
        return;
    }

    texture = texture_from_resource(resource);
    sub_resource_idx = view->sub_resource_idx;
    layer_count = resource->type != WINED3D_RTYPE_TEXTURE_3D ? view->layer_count : 1;
    for (i = 0; i < layer_count; ++i, sub_resource_idx += texture->level_count)
        wined3d_texture_validate_location(texture, sub_resource_idx, location);
}

void wined3d_rendertarget_view_invalidate_location(struct wined3d_rendertarget_view *view, uint32_t location)
{
    wined3d_view_invalidate_location(view->resource, &view->desc, location);
}

/* Note: This may return 0 if the selected layers do not have a location in common. */
DWORD wined3d_rendertarget_view_get_locations(const struct wined3d_rendertarget_view *view)
{
    struct wined3d_resource *resource = view->resource;
    unsigned int i, sub_resource_idx, layer_count;
    const struct wined3d_texture *texture;
    DWORD ret = ~0u;

    if (resource->type == WINED3D_RTYPE_BUFFER)
        return buffer_from_resource(resource)->locations;

    texture = texture_from_resource(resource);
    sub_resource_idx = view->sub_resource_idx;
    layer_count = resource->type != WINED3D_RTYPE_TEXTURE_3D ? view->layer_count : 1;
    for (i = 0; i < layer_count; ++i, sub_resource_idx += texture->level_count)
        ret &= texture->sub_resources[sub_resource_idx].locations;

    if (!ret)
        WARN("View %p (texture %p) layers do not have a location in common.\n", view, texture);

    return ret;
}

void wined3d_rendertarget_view_get_box(struct wined3d_rendertarget_view *view,
        struct wined3d_box *box)
{
    if (view->resource->type != WINED3D_RTYPE_TEXTURE_3D)
    {
        wined3d_box_set(box, 0, 0, view->width, view->height, 0, 1);
    }
    else
    {
        struct wined3d_texture *texture = texture_from_resource(view->resource);
        wined3d_texture_get_level_box(texture, view->sub_resource_idx, box);
    }
}

static void wined3d_render_target_view_gl_cs_init(void *object)
{
    struct wined3d_rendertarget_view_gl *view_gl = object;
    struct wined3d_resource *resource = view_gl->v.resource;
    const struct wined3d_view_desc *desc = &view_gl->v.desc;

    TRACE("view_gl %p.\n", view_gl);

    if (resource->type == WINED3D_RTYPE_BUFFER)
    {
        FIXME("Not implemented for resources %s.\n", debug_d3dresourcetype(resource->type));
    }
    else
    {
        struct wined3d_texture_gl *texture_gl = wined3d_texture_gl(texture_from_resource(resource));
        unsigned int depth_or_layer_count;

        wined3d_texture_gl_follow_view_format(texture_gl, view_gl->v.format); /* WINESKIN */

        if (resource->format->attrs & WINED3D_FORMAT_ATTR_PLANAR) /* WINESKIN */
        {
            create_plane_view(&view_gl->gl_view, texture_gl, view_gl->v.format, false, &view_gl->v.uint_unorm);
            return;
        }
        /* WINESKIN: see wined3d_rendertarget_view.uint_unorm */
        if (resource->format->id != view_gl->v.format->id
                && !wined3d_adapter_gl(resource->device->adapter)->gl_info.supported[ARB_TEXTURE_VIEW]
                && (view_gl->v.format->attrs & WINED3D_FORMAT_ATTR_INTEGER)
                && (view_gl->v.format->attrs & WINED3D_FORMAT_ATTR_UNSIGNED)
                && !(resource->format->attrs & (WINED3D_FORMAT_ATTR_INTEGER | WINED3D_FORMAT_ATTR_FLOAT))
                && !resource->format->depth_size && !resource->format->stencil_size)
            view_gl->v.uint_unorm = rendertarget_view_gl_uint_unorm(resource->format, view_gl->v.format);

        if (resource->type == WINED3D_RTYPE_TEXTURE_3D)
            depth_or_layer_count = wined3d_texture_get_level_depth(&texture_gl->t, desc->u.texture.level_idx);
        else
            depth_or_layer_count = texture_gl->t.layer_count;

        if (resource->format->id != view_gl->v.format->id
                || (view_gl->v.layer_count != 1 && view_gl->v.layer_count != depth_or_layer_count))
        {
            GLenum resource_class, view_class;

            resource_class = wined3d_format_gl(resource->format)->view_class;
            view_class = wined3d_format_gl(view_gl->v.format)->view_class;
            if (resource_class != view_class)
            {
                FIXME("Render target view not supported, resource format %s, view format %s.\n",
                        debug_d3dformat(resource->format->id), debug_d3dformat(view_gl->v.format->id));
                return;
            }
            if (texture_gl->t.swapchain && texture_gl->t.swapchain->state.desc.backbuffer_count > 1)
            {
                FIXME("Swapchain views not supported.\n");
                return;
            }

            create_texture_view(&view_gl->gl_view, texture_gl->target, desc, texture_gl, view_gl->v.format,
                    view_gl->v.layer_count == 1);
        }
    }
}

static HRESULT wined3d_rendertarget_view_init(struct wined3d_rendertarget_view *view,
        const struct wined3d_view_desc *desc, struct wined3d_resource *resource,
        void *parent, const struct wined3d_parent_ops *parent_ops)
{
    BOOL allow_srgb_toggle = FALSE;

    view->refcount = 1;
    view->parent = parent;
    view->parent_ops = parent_ops;

    if (resource->type != WINED3D_RTYPE_BUFFER)
    {
        struct wined3d_texture *texture = texture_from_resource(resource);

        if (texture->swapchain || (desc->flags & WINED3D_VIEW_ALLOW_SRGB_TOGGLE))
            allow_srgb_toggle = TRUE;
    }
    if (!(view->format = validate_resource_view(desc, resource, TRUE, allow_srgb_toggle)))
        return E_INVALIDARG;
    view->format_attrs = view->format->attrs;
    view->format_caps = view->format->caps[resource->gl_type];
    view->desc = *desc;

    if (resource->type == WINED3D_RTYPE_BUFFER)
    {
        view->sub_resource_idx = 0;
        view->layer_count = 1;
        view->width = desc->u.buffer.count;
        view->height = 1;
    }
    else
    {
        struct wined3d_texture *texture = texture_from_resource(resource);

        view->sub_resource_idx = desc->u.texture.level_idx;
        if (resource->type != WINED3D_RTYPE_TEXTURE_3D)
            view->sub_resource_idx += desc->u.texture.layer_idx * texture->level_count;
        view->layer_count = desc->u.texture.layer_count;
        view->width = wined3d_texture_get_level_width(texture, desc->u.texture.level_idx);
        view->height = wined3d_texture_get_level_height(texture, desc->u.texture.level_idx);
        /* WINESKIN: a view of the second plane of a planar texture has that plane's size. */
        if (resource->format->attrs & WINED3D_FORMAT_ATTR_PLANAR)
        {
            unsigned int plane_idx = 0;

            find_format_plane_idx(resource->format, view->format, &plane_idx);
            if (plane_idx)
            {
                view->width /= resource->format->uv_width;
                view->height /= resource->format->uv_height;
            }
        }
    }

    wined3d_resource_incref(view->resource = resource);

    return WINED3D_OK;
}

HRESULT wined3d_rendertarget_view_no3d_init(struct wined3d_rendertarget_view *view_no3d,
        const struct wined3d_view_desc *desc, struct wined3d_resource *resource,
        void *parent, const struct wined3d_parent_ops *parent_ops)
{
    TRACE("view_no3d %p, desc %s, resource %p, parent %p, parent_ops %p.\n",
            view_no3d, wined3d_debug_view_desc(desc, resource), resource, parent, parent_ops);

    return wined3d_rendertarget_view_init(view_no3d, desc, resource, parent, parent_ops);
}

HRESULT wined3d_rendertarget_view_gl_init(struct wined3d_rendertarget_view_gl *view_gl,
        const struct wined3d_view_desc *desc, struct wined3d_resource *resource,
        void *parent, const struct wined3d_parent_ops *parent_ops)
{
    HRESULT hr;

    TRACE("view_gl %p, desc %s, resource %p, parent %p, parent_ops %p.\n",
            view_gl, wined3d_debug_view_desc(desc, resource), resource, parent, parent_ops);

    if (FAILED(hr = wined3d_rendertarget_view_init(&view_gl->v, desc, resource, parent, parent_ops)))
        return hr;

    wined3d_cs_init_object(resource->device->cs, wined3d_render_target_view_gl_cs_init, view_gl);

    return hr;
}

VkImageViewType vk_image_view_type_from_wined3d(enum wined3d_resource_type type, uint32_t flags)
{
    switch (type)
    {
        case WINED3D_RTYPE_TEXTURE_1D:
            if (flags & WINED3D_VIEW_TEXTURE_ARRAY)
                return VK_IMAGE_VIEW_TYPE_1D_ARRAY;
            else
                return VK_IMAGE_VIEW_TYPE_1D;

        case WINED3D_RTYPE_TEXTURE_2D:
            if (flags & WINED3D_VIEW_TEXTURE_CUBE)
            {
                if (flags & WINED3D_VIEW_TEXTURE_ARRAY)
                    return VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
                else
                    return VK_IMAGE_VIEW_TYPE_CUBE;
            }
            if (flags & WINED3D_VIEW_TEXTURE_ARRAY)
                return VK_IMAGE_VIEW_TYPE_2D_ARRAY;
            else
                return VK_IMAGE_VIEW_TYPE_2D;

        case WINED3D_RTYPE_TEXTURE_3D:
            return VK_IMAGE_VIEW_TYPE_3D;

        default:
            ERR("Unhandled resource type %s.\n", debug_d3dresourcetype(type));
            return ~0u;
    }
}

static VkBufferView wined3d_view_vk_create_vk_buffer_view(struct wined3d_context_vk *context_vk,
        const struct wined3d_view_desc *desc, struct wined3d_buffer_vk *buffer_vk,
        const struct wined3d_format_vk *view_format_vk)
{
    const struct wined3d_vk_info *vk_info = context_vk->vk_info;
    VkBufferViewCreateInfo create_info;
    struct wined3d_device_vk *device_vk;
    VkBufferView vk_buffer_view;
    unsigned int offset, size;
    struct wined3d_bo_vk *bo;
    VkResult vr;

    get_buffer_view_range(&buffer_vk->b, desc, &view_format_vk->f, &offset, &size);
    wined3d_buffer_prepare_location(&buffer_vk->b, &context_vk->c, WINED3D_LOCATION_BUFFER);
    bo = wined3d_bo_vk(buffer_vk->b.buffer_object);

    create_info.sType = VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO;
    create_info.pNext = NULL;
    create_info.flags = 0;
    create_info.buffer = bo->vk_buffer;
    create_info.format = view_format_vk->vk_format;
    create_info.offset = bo->b.buffer_offset + offset;
    create_info.range = size;

    device_vk = wined3d_device_vk(buffer_vk->b.resource.device);
    if ((vr = VK_CALL(vkCreateBufferView(device_vk->vk_device, &create_info, NULL, &vk_buffer_view))) < 0)
    {
        ERR("Failed to create buffer view, vr %s.\n", wined3d_debug_vkresult(vr));
        return VK_NULL_HANDLE;
    }

    return vk_buffer_view;
}

static VkImageView wined3d_view_vk_create_vk_image_view(struct wined3d_context_vk *context_vk,
        const struct wined3d_view_desc *desc, struct wined3d_texture_vk *texture_vk,
        const struct wined3d_format_vk *view_format_vk, struct color_fixup_desc fixup, bool rtv,
        VkImageUsageFlags usage)
{
    const struct wined3d_resource *resource = &texture_vk->t.resource;
    const struct wined3d_vk_info *vk_info = context_vk->vk_info;
    const struct wined3d_format_vk *format_vk;
    VkImageViewUsageCreateInfoKHR usage_info;
    struct wined3d_device_vk *device_vk;
    VkImageViewCreateInfo create_info;
    VkImageView vk_image_view;
    VkResult vr;

    device_vk = wined3d_device_vk(resource->device);

    if (!wined3d_texture_vk_prepare_texture(texture_vk, context_vk))
    {
        ERR("Failed to prepare texture.\n");
        return VK_NULL_HANDLE;
    }

    /* Depth formats are a little complicated. For example, the typeless
     * format corresponding to depth/stencil view format WINED3DFMT_D32_FLOAT
     * is WINED3DFMT_R32_TYPELESS, and the corresponding shader resource view
     * format would be WINED3DFMT_R32_FLOAT. Vulkan depth/stencil formats are
     * only compatible with themselves, so it's not possible to create e.g. a
     * VK_FORMAT_R32_SFLOAT view on a VK_FORMAT_D32_SFLOAT image. In order to
     * make it work, we create Vulkan images for WINED3DFMT_R32_TYPELESS
     * resources with either a depth format (VK_FORMAT_D32_SFLOAT) or a colour
     * format, depending on whether the bind flags include
     * WINED3D_BIND_DEPTH_STENCIL or not. In order to then create a Vulkan
     * view on the image, we then replace the view format here with the
     * underlying resource format. However, that means it's still not possible
     * to create e.g. a WINED3DFMT_R32_UINT view on a WINED3DFMT_R32_TYPELESS
     * depth/stencil resource. */
    if (resource->bind_flags & WINED3D_BIND_DEPTH_STENCIL)
        format_vk = wined3d_format_vk(resource->format);
    else
        format_vk = view_format_vk;

    create_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    create_info.pNext = NULL;
    create_info.flags = 0;
    create_info.image = texture_vk->image.vk_image;
    create_info.viewType = vk_image_view_type_from_wined3d(resource->type, desc->flags);
    if (rtv && create_info.viewType == VK_IMAGE_VIEW_TYPE_3D)
    {
        if (desc->u.texture.layer_count > 1)
            create_info.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        else
            create_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
    }
    create_info.format = format_vk->vk_format;
    if (is_stencil_view_format(&view_format_vk->f))
    {
        create_info.components.r = VK_COMPONENT_SWIZZLE_ZERO;
        create_info.components.g = VK_COMPONENT_SWIZZLE_R;
        create_info.components.b = VK_COMPONENT_SWIZZLE_ZERO;
        create_info.components.a = VK_COMPONENT_SWIZZLE_ZERO;
    }
    else if (is_identity_fixup(fixup) || !can_use_texture_swizzle(context_vk->c.d3d_info, &format_vk->f))
    {
        create_info.components.r = VK_COMPONENT_SWIZZLE_IDENTITY;
        create_info.components.g = VK_COMPONENT_SWIZZLE_IDENTITY;
        create_info.components.b = VK_COMPONENT_SWIZZLE_IDENTITY;
        create_info.components.a = VK_COMPONENT_SWIZZLE_IDENTITY;
    }
    else
    {
        wined3d_vk_swizzle_from_color_fixup(&create_info.components, fixup);
    }
    if ((resource->bind_flags & WINED3D_BIND_DEPTH_STENCIL)
            && (view_format_vk->f.red_size || view_format_vk->f.green_size))
    {
        create_info.subresourceRange.aspectMask = 0;
        if (view_format_vk->f.red_size)
            create_info.subresourceRange.aspectMask |= VK_IMAGE_ASPECT_DEPTH_BIT;
        if (view_format_vk->f.green_size)
            create_info.subresourceRange.aspectMask |= VK_IMAGE_ASPECT_STENCIL_BIT;
    }
    else if (resource->format->attrs & WINED3D_FORMAT_ATTR_PLANAR)
    {
        unsigned int plane_idx = 0;

        find_format_plane_idx(resource->format, &view_format_vk->f, &plane_idx);
        create_info.subresourceRange.aspectMask = VK_IMAGE_ASPECT_PLANE_0_BIT << plane_idx;
    }
    else
    {
        create_info.subresourceRange.aspectMask = vk_aspect_mask_from_format(&format_vk->f);
    }
    create_info.subresourceRange.baseMipLevel = desc->u.texture.level_idx;
    create_info.subresourceRange.levelCount = desc->u.texture.level_count;
    if (create_info.viewType == VK_IMAGE_VIEW_TYPE_3D)
    {
        if (desc->u.texture.layer_idx || (desc->u.texture.layer_count != texture_vk->t.resource.depth
                && desc->u.texture.layer_count != ~0u))
            WARN("Partial 3D texture views are not supported.\n");
        create_info.subresourceRange.baseArrayLayer = 0;
        create_info.subresourceRange.layerCount = 1;
    }
    else
    {
        create_info.subresourceRange.baseArrayLayer = desc->u.texture.layer_idx;
        create_info.subresourceRange.layerCount = desc->u.texture.layer_count;
    }
    if (vk_info->supported[WINED3D_VK_KHR_MAINTENANCE2] || vk_info->api_version >= VK_API_VERSION_1_1)
    {
        usage_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO_KHR;
        usage_info.pNext = NULL;
        usage_info.usage = usage;
        create_info.pNext = &usage_info;
    }
    if ((vr = VK_CALL(vkCreateImageView(device_vk->vk_device, &create_info, NULL, &vk_image_view))) < 0)
    {
        ERR("Failed to create Vulkan image view, vr %s.\n", wined3d_debug_vkresult(vr));
        return VK_NULL_HANDLE;
    }

    return vk_image_view;
}

static void wined3d_render_target_view_vk_cs_init(void *object)
{
    struct wined3d_rendertarget_view_vk *view_vk = object;
    struct wined3d_view_desc *desc = &view_vk->v.desc;
    const struct wined3d_format_vk *format_vk;
    struct wined3d_texture_vk *texture_vk;
    struct wined3d_resource *resource;
    struct wined3d_context *context;
    VkImageUsageFlags vk_usage = 0;
    uint32_t default_flags = 0;

    TRACE("view_vk %p.\n", view_vk);

    resource = view_vk->v.resource;
    if (resource->type == WINED3D_RTYPE_BUFFER)
    {
        FIXME("Buffer views not implemented.\n");
        return;
    }

    texture_vk = wined3d_texture_vk(texture_from_resource(resource));
    format_vk = wined3d_format_vk(view_vk->v.format);

    if (texture_vk->t.layer_count > 1)
        default_flags |= WINED3D_VIEW_TEXTURE_ARRAY;

    if (resource->format->id == format_vk->f.id && desc->flags == default_flags
            && !desc->u.texture.level_idx && desc->u.texture.level_count == texture_vk->t.level_count
            && !desc->u.texture.layer_idx && desc->u.texture.layer_count == texture_vk->t.layer_count
            && !is_stencil_view_format(&format_vk->f) && resource->type != WINED3D_RTYPE_TEXTURE_3D
            && is_identity_fixup(format_vk->f.color_fixup))
    {
        TRACE("Creating identity render target view.\n");
        return;
    }

    if (texture_vk->t.swapchain && texture_vk->t.swapchain->state.desc.backbuffer_count > 1)
    {
        FIXME("Swapchain views not supported.\n");
        return;
    }

    if (resource->bind_flags & WINED3D_BIND_RENDER_TARGET)
        vk_usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (resource->bind_flags & WINED3D_BIND_DEPTH_STENCIL)
        vk_usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;

    context = context_acquire(resource->device, NULL, 0);
    view_vk->vk_image_view = wined3d_view_vk_create_vk_image_view(wined3d_context_vk(context),
            desc, texture_vk, format_vk, COLOR_FIXUP_IDENTITY, true, vk_usage);
    context_release(context);

    if (!view_vk->vk_image_view)
        return;

    TRACE("Created image view 0x%s.\n", wine_dbgstr_longlong(view_vk->vk_image_view));
}

HRESULT wined3d_rendertarget_view_vk_init(struct wined3d_rendertarget_view_vk *view_vk,
        const struct wined3d_view_desc *desc, struct wined3d_resource *resource,
        void *parent, const struct wined3d_parent_ops *parent_ops)
{
    HRESULT hr;

    TRACE("view_vk %p, desc %s, resource %p, parent %p, parent_ops %p.\n",
            view_vk, wined3d_debug_view_desc(desc, resource), resource, parent, parent_ops);

    if (FAILED(hr = wined3d_rendertarget_view_init(&view_vk->v, desc, resource, parent, parent_ops)))
        return hr;

    wined3d_cs_init_object(resource->device->cs, wined3d_render_target_view_vk_cs_init, view_vk);

    return hr;
}

HRESULT CDECL wined3d_rendertarget_view_create(const struct wined3d_view_desc *desc,
        struct wined3d_resource *resource, void *parent, const struct wined3d_parent_ops *parent_ops,
        struct wined3d_rendertarget_view **view)
{
    const struct wined3d_adapter_ops *adapter_ops;

    TRACE("desc %s, resource %p, parent %p, parent_ops %p, view %p.\n",
            wined3d_debug_view_desc(desc, resource), resource, parent, parent_ops, view);

    adapter_ops = resource->device->adapter->adapter_ops;
    return adapter_ops->adapter_create_rendertarget_view(desc, resource, parent, parent_ops, view);
}

HRESULT CDECL wined3d_rendertarget_view_create_from_sub_resource(struct wined3d_texture *texture,
        unsigned int sub_resource_idx, void *parent, const struct wined3d_parent_ops *parent_ops,
        struct wined3d_rendertarget_view **view)
{
    struct wined3d_view_desc desc;

    TRACE("texture %p, sub_resource_idx %u, parent %p, parent_ops %p, view %p.\n",
            texture, sub_resource_idx, parent, parent_ops, view);

    desc.format_id = texture->resource.format->id;
    desc.flags = 0;
    desc.u.texture.level_idx = sub_resource_idx % texture->level_count;
    desc.u.texture.level_count = 1;
    desc.u.texture.layer_idx = sub_resource_idx / texture->level_count;
    desc.u.texture.layer_count = 1;

    return wined3d_rendertarget_view_create(&desc, &texture->resource, parent, parent_ops, view);
}

ULONG CDECL wined3d_shader_resource_view_incref(struct wined3d_shader_resource_view *view)
{
    unsigned int refcount;

    if (view->desc.flags & WINED3D_VIEW_FORWARD_REFERENCE)
        return wined3d_resource_incref(view->resource);

    refcount = InterlockedIncrement(&view->refcount);
    TRACE("%p increasing refcount to %u.\n", view, refcount);

    return refcount;
}

void wined3d_shader_resource_view_cleanup(struct wined3d_shader_resource_view *view)
{
    view->parent_ops->wined3d_object_destroyed(view->parent);
}

void wined3d_shader_resource_view_destroy(struct wined3d_shader_resource_view *view)
{
    wined3d_mutex_lock();
    view->resource->device->adapter->adapter_ops->adapter_destroy_shader_resource_view(view);
    wined3d_mutex_unlock();
}

ULONG CDECL wined3d_shader_resource_view_decref(struct wined3d_shader_resource_view *view)
{
    unsigned int refcount;

    if (view->desc.flags & WINED3D_VIEW_FORWARD_REFERENCE)
        return wined3d_resource_decref(view->resource);

    refcount = InterlockedDecrement(&view->refcount);
    TRACE("%p decreasing refcount to %u.\n", view, refcount);

    if (!refcount)
    {
        struct wined3d_resource *resource = view->resource;

        /* Release the resource after destroying the view:
         * - adapter_destroy_shader_resource_view() needs a reference to the
         *   device, which the resource implicitly provides.
         * - We shouldn't free buffer resources until after we've removed the
         *   view from its bo_user list. */
        wined3d_shader_resource_view_destroy(view);
        wined3d_resource_decref(resource);
    }

    return refcount;
}

void * CDECL wined3d_shader_resource_view_get_parent(const struct wined3d_shader_resource_view *view)
{
    TRACE("view %p.\n", view);

    return view->parent;
}

void wined3d_shader_resource_view_gl_update(struct wined3d_shader_resource_view_gl *srv_gl,
        struct wined3d_context_gl *context_gl)
{
    struct wined3d_buffer *buffer = buffer_from_resource(srv_gl->v.resource);

    assert(!srv_gl->bo_user.valid);

    create_buffer_view(&srv_gl->gl_view, &context_gl->c, &srv_gl->v.desc, buffer, srv_gl->v.format);
    srv_gl->bo_user.valid = true;
    list_add_head(&buffer->buffer_object->users, &srv_gl->bo_user.entry);
}

static void wined3d_shader_resource_view_gl_cs_init(void *object)
{
    struct wined3d_shader_resource_view_gl *view_gl = object;
    struct wined3d_resource *resource = view_gl->v.resource;
    const struct wined3d_format *view_format;
    const struct wined3d_gl_info *gl_info;
    const struct wined3d_view_desc *desc;
    GLenum view_target;

    TRACE("view_gl %p.\n", view_gl);

    view_format = view_gl->v.format;
    gl_info = &wined3d_adapter_gl(resource->device->adapter)->gl_info;
    desc = &view_gl->v.desc;

    if (resource->type == WINED3D_RTYPE_BUFFER)
    {
        /* WINESKIN: the first draw that reads the view makes its buffer texture (context_gl_load_shader_resources());
         * the view is not valid until then. OpenCL kernels read the buffer itself and need no texture. */
        TRACE("Buffer view %p gets its buffer texture when a draw reads it.\n", view_gl);
    }
    else
    {
        struct wined3d_texture_gl *texture_gl = wined3d_texture_gl(texture_from_resource(resource));
        GLenum resource_class, view_class;

        wined3d_texture_gl_follow_view_format(texture_gl, view_format); /* WINESKIN */

        resource_class = wined3d_format_gl(resource->format)->view_class;
        view_class = wined3d_format_gl(view_format)->view_class;
        view_target = get_texture_view_target(gl_info, desc, texture_gl);

        if (resource->format->attrs & WINED3D_FORMAT_ATTR_PLANAR) /* WINESKIN */
        {
            create_plane_view(&view_gl->gl_view, texture_gl, view_format, true, NULL);
        }
        else
        if (resource->format->id == view_format->id && texture_gl->target == view_target
                && !desc->u.texture.level_idx && desc->u.texture.level_count == texture_gl->t.level_count
                && !desc->u.texture.layer_idx && desc->u.texture.layer_count == texture_gl->t.layer_count
                && !is_stencil_view_format(view_format))
        {
            TRACE("Creating identity shader resource view.\n");
        }
        else if (texture_gl->t.swapchain && texture_gl->t.swapchain->state.desc.backbuffer_count > 1)
        {
            FIXME("Swapchain shader resource views not supported.\n");
        }
        /* WINESKIN: see view_copy_gl.c. */
        else if (wined3d_gl_view_needs_copy(gl_info, texture_gl, desc, view_format, view_target))
        {
            wined3d_gl_view_create_copy(&view_gl->gl_view, texture_gl, desc, view_format, view_target);
        }
        else if (resource->format->typeless_id == view_format->typeless_id
                && resource_class == view_class)
        {
            create_texture_view(&view_gl->gl_view, view_target, desc, texture_gl, view_format, false);
        }
        else if (wined3d_format_is_depth_view(resource->format->id, view_format->id))
        {
            create_texture_view(&view_gl->gl_view, view_target, desc, texture_gl, resource->format, false);
        }
        else
        {
            FIXME("Shader resource view not supported, resource format %s, view format %s.\n",
                    debug_d3dformat(resource->format->id), debug_d3dformat(view_format->id));
        }
    }
}

static HRESULT wined3d_shader_resource_view_init(struct wined3d_shader_resource_view *view,
        const struct wined3d_view_desc *desc, struct wined3d_resource *resource,
        void *parent, const struct wined3d_parent_ops *parent_ops)
{
    BOOL allow_srgb_toggle = FALSE;

    view->refcount = 1;
    view->parent = parent;
    view->parent_ops = parent_ops;

    if (!(resource->bind_flags & WINED3D_BIND_SHADER_RESOURCE))
        return E_INVALIDARG;
    /* WINESKIN: with WINED3D_VIEW_ALLOW_SRGB_TOGGLE, a texture stored for
     * sRGB views (WINED3D_TEXTURE_WINESKIN_SRGB_VIEWS) is read through its
     * format's sRGB or linear counterpart: the view chooses whether reads
     * decode (wined3d_shader_resource_view_gl_apply_view()). */
    if (resource->type != WINED3D_RTYPE_BUFFER && (desc->flags & WINED3D_VIEW_ALLOW_SRGB_TOGGLE)
            && (texture_from_resource(resource)->flags & WINED3D_TEXTURE_WINESKIN_SRGB_VIEWS))
        allow_srgb_toggle = TRUE;
    if (!(view->format = validate_resource_view(desc, resource, FALSE, allow_srgb_toggle)))
        return E_INVALIDARG;
    view->desc = *desc;
    view->serial = wined3d_object_serial(); /* WINESKIN */

    /* If WINED3D_VIEW_FORWARD_REFERENCE, the view shouldn't take a reference
     * to the resource. However, the reference to the view returned by this
     * function should translate to a resource reference, so we increment the
     * resource's reference count anyway. */
    wined3d_resource_incref(view->resource = resource);

    return WINED3D_OK;
}

HRESULT wined3d_shader_resource_view_gl_init(struct wined3d_shader_resource_view_gl *view_gl,
        const struct wined3d_view_desc *desc, struct wined3d_resource *resource,
        void *parent, const struct wined3d_parent_ops *parent_ops)
{
    HRESULT hr;

    TRACE("view_gl %p, desc %s, resource %p, parent %p, parent_ops %p.\n",
            view_gl, wined3d_debug_view_desc(desc, resource), resource, parent, parent_ops);

    if (FAILED(hr = wined3d_shader_resource_view_init(&view_gl->v, desc, resource, parent, parent_ops)))
        return hr;

    list_init(&view_gl->bo_user.entry);
    /* WINESKIN: a buffer view has nothing to make on the command stream thread (see
     * wined3d_shader_resource_view_gl_cs_init()), and an operation there would enqueue an open batch of OpenCL
     * dispatches: programs make views of new ranges of a buffer between their dispatches (Uppercute on Vulkan: ~30 a
     * frame). */
    if (resource->type != WINED3D_RTYPE_BUFFER)
        wined3d_cs_init_object(resource->device->cs, wined3d_shader_resource_view_gl_cs_init, view_gl);

    return hr;
}

void wined3d_shader_resource_view_vk_update_buffer(struct wined3d_shader_resource_view_vk *srv_vk,
        struct wined3d_context_vk *context_vk)
{
    const struct wined3d_format_vk *view_format_vk = wined3d_format_vk(srv_vk->v.format);
    const struct wined3d_view_desc *desc = &srv_vk->v.desc;
    struct wined3d_resource *resource = srv_vk->v.resource;
    struct wined3d_view_vk *view_vk = &srv_vk->view_vk;
    struct wined3d_buffer_vk *buffer_vk;
    VkBufferView vk_buffer_view;

    assert(!view_vk->bo_user.valid);

    buffer_vk = wined3d_buffer_vk(buffer_from_resource(resource));
    wined3d_context_vk_destroy_vk_buffer_view(context_vk, view_vk->u.vk_buffer_view, view_vk->command_buffer_id);
    if ((vk_buffer_view = wined3d_view_vk_create_vk_buffer_view(context_vk, desc, buffer_vk, view_format_vk)))
    {
        view_vk->u.vk_buffer_view = vk_buffer_view;
        view_vk->bo_user.valid = true;
        list_add_head(&buffer_vk->b.buffer_object->users, &view_vk->bo_user.entry);
    }
}

void wined3d_shader_resource_view_vk_update_layout(struct wined3d_shader_resource_view_vk *srv_vk,
        VkImageLayout layout)
{
    srv_vk->view_vk.u.vk_image_info.imageLayout = layout;
}

static void wined3d_shader_resource_view_vk_cs_init(void *object)
{
    struct wined3d_shader_resource_view_vk *srv_vk = object;
    struct wined3d_view_desc *desc = &srv_vk->v.desc;
    struct wined3d_texture_vk *texture_vk;
    const struct wined3d_format *format;
    struct wined3d_buffer_vk *buffer_vk;
    struct wined3d_resource *resource;
    struct wined3d_context *context;
    VkBufferView vk_buffer_view;
    uint32_t default_flags = 0;
    VkImageView vk_image_view;
    struct wined3d_bo_vk *bo;

    TRACE("srv_vk %p.\n", srv_vk);

    resource = srv_vk->v.resource;
    format = srv_vk->v.format;

    if (resource->type == WINED3D_RTYPE_BUFFER)
    {
        buffer_vk = wined3d_buffer_vk(buffer_from_resource(resource));

        context = context_acquire(resource->device, NULL, 0);
        vk_buffer_view = wined3d_view_vk_create_vk_buffer_view(wined3d_context_vk(context),
                desc, buffer_vk, wined3d_format_vk(format));
        context_release(context);

        if (!vk_buffer_view)
            return;
        bo = wined3d_bo_vk(buffer_vk->b.buffer_object);

        TRACE("Created buffer view 0x%s.\n", wine_dbgstr_longlong(vk_buffer_view));

        srv_vk->view_vk.u.vk_buffer_view = vk_buffer_view;
        srv_vk->view_vk.bo_user.valid = true;
        list_add_head(&bo->b.users, &srv_vk->view_vk.bo_user.entry);

        return;
    }

    texture_vk = wined3d_texture_vk(texture_from_resource(resource));

    if (texture_vk->t.layer_count > 1)
        default_flags |= WINED3D_VIEW_TEXTURE_ARRAY;

    if (resource->format->id == format->id && desc->flags == default_flags
            && !desc->u.texture.level_idx && desc->u.texture.level_count == texture_vk->t.level_count
            && !desc->u.texture.layer_idx && desc->u.texture.layer_count == texture_vk->t.layer_count
            && !(resource->bind_flags & WINED3D_BIND_DEPTH_STENCIL))
    {
        TRACE("Creating identity shader resource view.\n");
        return;
    }

    if (texture_vk->t.swapchain && texture_vk->t.swapchain->state.desc.backbuffer_count > 1)
        FIXME("Swapchain shader resource views not supported.\n");

    context = context_acquire(resource->device, NULL, 0);
    vk_image_view = wined3d_view_vk_create_vk_image_view(wined3d_context_vk(context),
            desc, texture_vk, wined3d_format_vk(format), format->color_fixup, false, VK_IMAGE_USAGE_SAMPLED_BIT);
    context_release(context);

    if (!vk_image_view)
        return;

    TRACE("Created image view 0x%s.\n", wine_dbgstr_longlong(vk_image_view));

    srv_vk->view_vk.u.vk_image_info.imageView = vk_image_view;
    srv_vk->view_vk.u.vk_image_info.sampler = VK_NULL_HANDLE;
    if (texture_vk->layout == VK_IMAGE_LAYOUT_GENERAL)
        srv_vk->view_vk.u.vk_image_info.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    else
        srv_vk->view_vk.u.vk_image_info.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
}

HRESULT wined3d_shader_resource_view_vk_init(struct wined3d_shader_resource_view_vk *view_vk,
        const struct wined3d_view_desc *desc, struct wined3d_resource *resource,
        void *parent, const struct wined3d_parent_ops *parent_ops)
{
    HRESULT hr;

    TRACE("view_vk %p, desc %s, resource %p, parent %p, parent_ops %p.\n",
            view_vk, wined3d_debug_view_desc(desc, resource), resource, parent, parent_ops);

    if (FAILED(hr = wined3d_shader_resource_view_init(&view_vk->v, desc, resource, parent, parent_ops)))
        return hr;

    list_init(&view_vk->view_vk.bo_user.entry);
    wined3d_cs_init_object(resource->device->cs, wined3d_shader_resource_view_vk_cs_init, view_vk);

    return hr;
}

HRESULT CDECL wined3d_shader_resource_view_create(const struct wined3d_view_desc *desc,
        struct wined3d_resource *resource, void *parent, const struct wined3d_parent_ops *parent_ops,
        struct wined3d_shader_resource_view **view)
{
    const struct wined3d_adapter_ops *adapter_ops;

    TRACE("desc %s, resource %p, parent %p, parent_ops %p, view %p.\n",
            wined3d_debug_view_desc(desc, resource), resource, parent, parent_ops, view);

    adapter_ops = resource->device->adapter->adapter_ops;
    return adapter_ops->adapter_create_shader_resource_view(desc, resource, parent, parent_ops, view);
}

/* WINESKIN: makes shaders read each component of the view from "mapping": a
 * component of the view's format (0 to 3), zero (4) or one (5). It is called
 * before the view is first bound. */
void CDECL wined3d_shader_resource_view_set_component_mapping(struct wined3d_shader_resource_view *view,
        const uint8_t *mapping)
{
    TRACE("view %p, mapping {%u, %u, %u, %u}.\n", view, mapping[0], mapping[1], mapping[2], mapping[3]);

    memcpy(view->component_mapping, mapping, sizeof(view->component_mapping));
    view->component_mapping_set = true;
    view->serial = wined3d_object_serial(); /* WINESKIN */
}

/* WINESKIN: makes sampling through the view read no level of detail below "min_lod", a level of the
 * resource (Direct3D 12's ResourceMinLODClamp): the sampler object bound with the view has the larger
 * of its own minimum and this one (wined3d_sampler_gl_get_min_lod_name()). It is called before the
 * view is first bound. */
void CDECL wined3d_shader_resource_view_set_min_lod(struct wined3d_shader_resource_view *view, float min_lod)
{
    TRACE("view %p, min_lod %.8e.\n", view, min_lod);

    view->min_lod = min_lod;
    view->serial = wined3d_object_serial(); /* WINESKIN */
}

/* WINESKIN: binds the sampler object of "sampler_gl" with the view's minimum level of detail to the unit,
 * where the view has one above the sampler's; "source" is the sampler object bound to the unit. */
static void wined3d_shader_resource_view_gl_bind_min_lod(const struct wined3d_shader_resource_view_gl *view_gl,
        unsigned int unit, struct wined3d_sampler_gl *sampler_gl, GLuint source, const struct wined3d_context_gl *context_gl)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    float min_lod;

    if (view_gl->v.min_lod <= 0.0f || !gl_info->supported[ARB_SAMPLER_OBJECTS] || !source
            || view_gl->v.resource->type == WINED3D_RTYPE_BUFFER)
        return;
    /* The shader applies the view's minimum itself (wined3d_sampler_emulates_minmax()). */
    if (wined3d_sampler_emulates_minmax(&sampler_gl->s))
        return;
    /* The sampler's minimum is relative to the view's first level, as the texture's base level is. */
    min_lod = view_gl->v.min_lod - view_gl->v.desc.u.texture.level_idx;
    if (min_lod <= sampler_gl->s.desc.min_lod)
        return;
    GL_EXTCALL(glBindSampler(unit, wined3d_sampler_gl_get_min_lod_name(sampler_gl, source, min_lod, gl_info)));
    checkGLcall("bind min LOD sampler");
}

/* WINESKIN: without ARB_texture_view a view is bound as its texture, with
 * what the view selects applied to the texture and the unit:
 *
 * - A view of some of the texture's levels sets the texture's base and
 *   maximum level, so level 0 in the shader is the view's first level.
 * - A texture allocated with its format's srgb_view_internal is read as the
 *   view's format: sRGB views decode, other views skip decoding. The
 *   texture's parameter applies to texel fetches, the sampler's to sampling.
 *
 * - A view with a component mapping sets the texture's swizzle to the mapping,
 *   applied after the swizzle of the texture's format.
 *
 * Two views of one texture that differ in these and are bound for the same
 * draw both read as the one bound last. */
/* WINESKIN: returns the sampler object it binds to the unit, or 0 for none. */
static GLuint wined3d_shader_resource_view_gl_apply_view(struct wined3d_shader_resource_view_gl *view_gl,
        struct wined3d_texture_gl *texture_gl, unsigned int unit, struct wined3d_sampler_gl *sampler_gl,
        struct wined3d_context_gl *context_gl)
{
    const struct wined3d_format_gl *format_gl = wined3d_format_gl(
            (texture_gl->t.resource.format_caps & WINED3D_FORMAT_CAP_DECOMPRESS)
            ? wined3d_resource_get_decompress_format(&texture_gl->t.resource) : texture_gl->t.resource.format);
    const struct wined3d_view_desc *desc = &view_gl->v.desc;
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct gl_texture *gl_tex;
    BOOL decode;

    gl_tex = wined3d_texture_gl_get_gl_texture(texture_gl, FALSE);

    if (texture_gl->target != GL_TEXTURE_2D_MULTISAMPLE && texture_gl->target != GL_TEXTURE_2D_MULTISAMPLE_ARRAY)
    {
        if (desc->u.texture.level_idx || desc->u.texture.level_count < texture_gl->t.level_count)
        {
            gl_info->gl_ops.gl.p_glTexParameteri(texture_gl->target, GL_TEXTURE_BASE_LEVEL, desc->u.texture.level_idx);
            gl_info->gl_ops.gl.p_glTexParameteri(texture_gl->target, GL_TEXTURE_MAX_LEVEL,
                    desc->u.texture.level_idx + desc->u.texture.level_count - 1);
            checkGLcall("set view levels");
            gl_tex->sampler_desc.mip_base_level = desc->u.texture.level_idx;
            gl_tex->view_levels = true;
        }
        else if (gl_tex->view_levels)
        {
            gl_info->gl_ops.gl.p_glTexParameteri(texture_gl->target, GL_TEXTURE_BASE_LEVEL, 0);
            gl_info->gl_ops.gl.p_glTexParameteri(texture_gl->target, GL_TEXTURE_MAX_LEVEL,
                    texture_gl->t.level_count - 1);
            checkGLcall("reset view levels");
            gl_tex->sampler_desc.mip_base_level = 0;
            gl_tex->view_levels = false;
        }

        if (view_gl->v.component_mapping_set ? (!gl_tex->view_swizzle
                || memcmp(gl_tex->view_mapping, view_gl->v.component_mapping, sizeof(gl_tex->view_mapping)))
                : gl_tex->view_swizzle)
        {
            static const uint8_t identity[4] = {0, 1, 2, 3};
            const uint8_t *mapping = view_gl->v.component_mapping_set ? view_gl->v.component_mapping : identity;
            const struct wined3d_format *format = texture_gl->t.resource.format;
            GLint base[4] = {GL_RED, GL_GREEN, GL_BLUE, GL_ALPHA}, swizzle[4];
            unsigned int i;

            if (!is_identity_fixup(format->color_fixup) && can_use_texture_swizzle(context_gl->c.d3d_info, format))
                wined3d_gl_texture_swizzle_from_color_fixup(base, format->color_fixup);
            /* WINESKIN: see wined3d_texture_gl_alpha_one() */
            if (wined3d_texture_gl_alpha_one(&texture_gl->t))
                base[3] = GL_ONE;
            for (i = 0; i < 4; ++i)
                swizzle[i] = mapping[i] < 4 ? base[mapping[i]] : mapping[i] == 4 ? GL_ZERO : GL_ONE;
            gl_info->gl_ops.gl.p_glTexParameteriv(texture_gl->target, GL_TEXTURE_SWIZZLE_RGBA, swizzle);
            checkGLcall("set view swizzle");
            gl_tex->view_swizzle = view_gl->v.component_mapping_set;
            memcpy(gl_tex->view_mapping, mapping, sizeof(gl_tex->view_mapping));
        }
    }

    if (!format_gl->srgb_view_internal || wined3d_gl_get_internal_format(&texture_gl->t.resource,
            format_gl, false) != format_gl->srgb_view_internal)
        return 0;

    decode = !!(view_gl->v.format->caps[texture_gl->t.resource.gl_type] & WINED3D_FORMAT_CAP_SRGB_READ);
    if (gl_tex->sampler_desc.srgb_decode != decode)
    {
        gl_info->gl_ops.gl.p_glTexParameteri(texture_gl->target, GL_TEXTURE_SRGB_DECODE_EXT,
                decode ? GL_DECODE_EXT : GL_SKIP_DECODE_EXT);
        checkGLcall("set sRGB decode");
        gl_tex->sampler_desc.srgb_decode = decode;
    }
    if (!decode && gl_info->supported[ARB_SAMPLER_OBJECTS])
    {
        GLuint name = wined3d_sampler_gl_get_skip_decode_name(sampler_gl, gl_info);

        GL_EXTCALL(glBindSampler(unit, name));
        checkGLcall("bind sampler");
        return name;
    }
    return 0;
}

/* WINESKIN: "words4": the shader reads the resource as texels of four words; see struct wined3d_gl_view. */
/* WINESKIN: whether every read of the view gives one value, and that value, as the bits of its four
 * components read as "data_type": a view of one level and one layer (or of a cube's six faces, all holding
 * one value) of 1x1x1 texels, in a format read as it is stored (no sRGB, depth or stencil, colour fixup or
 * component mapping), of a texture that is only ever a shader resource. A shader with more samplers than
 * its stage has texture units reads such a view as a constant (wined3d_shader_get_sampler_aliases()). The
 * texel is read back (glGetTexImage(), which waits for the GPU) once for each content_serial of the
 * texture; a texture the GPU draws or stores to, which may change every frame, isn't one. The caller has
 * a context current. */
bool wined3d_shader_resource_view_gl_constant(struct wined3d_shader_resource_view *view,
        enum wined3d_data_type data_type, uint32_t value[4])
{
    struct wined3d_shader_resource_view_gl *view_gl = wined3d_shader_resource_view_gl(view);
    struct wined3d_context_gl *context_gl = wined3d_context_gl_get_current();
    unsigned int level, layer, level_count, layer_count, faces, read_level, read_layer, texels, i;
    const struct wined3d_format *format = view->format;
    const struct wined3d_gl_info *gl_info;
    struct wined3d_texture_gl *texture_gl;
    struct wined3d_texture *texture;
    GLenum target, binding, gl_format, gl_type;
    uint32_t *data;
    GLint bound = 0;
    GLuint name;
    bool integer;

    if (view->resource->type == WINED3D_RTYPE_BUFFER || !context_gl)
        return false;
    texture = wined3d_texture_from_resource(view->resource);
    texture_gl = wined3d_texture_gl(texture);
    if (view->const_state && view->const_serial == texture->content_serial && view->const_type == data_type)
    {
        memcpy(value, view->const_value, sizeof(view->const_value));
        return view->const_state == 1;
    }
    view->const_state = 2;
    view->const_serial = texture->content_serial;
    view->const_type = data_type;
    memset(view->const_value, 0, sizeof(view->const_value));
    memset(value, 0, 4 * sizeof(*value));

    integer = data_type == WINED3D_DATA_INT || data_type == WINED3D_DATA_UINT;
    level = view->desc.u.texture.level_idx;
    layer = view->desc.u.texture.layer_idx;
    if (level >= texture->level_count || layer >= texture->layer_count)
        return false;
    level_count = min(view->desc.u.texture.level_count, texture->level_count - level);
    layer_count = min(view->desc.u.texture.layer_count, texture->layer_count - layer);
    if (texture->resource.multisample_type || level_count != 1
            || (texture->resource.bind_flags & (WINED3D_BIND_RENDER_TARGET | WINED3D_BIND_DEPTH_STENCIL
            | WINED3D_BIND_UNORDERED_ACCESS))
            || wined3d_texture_get_level_width(texture, level) != 1
            || wined3d_texture_get_level_height(texture, level) != 1
            || wined3d_texture_get_level_depth(texture, level) != 1)
        return false;
    if (format->depth_size || format->stencil_size || wined3d_format_id_is_srgb(format->id)
            || !is_identity_fixup(format->color_fixup) || !!(format->attrs & WINED3D_FORMAT_ATTR_INTEGER) != integer)
        return false;
    if (view->component_mapping_set)
    {
        for (i = 0; i < 4; ++i)
        {
            if (view->component_mapping[i] != i)
                return false;
        }
    }
    if (view_gl->gl_view.name && !view_gl->gl_view.copy)
        return false;
    target = view_gl->gl_view.name ? view_gl->gl_view.target : texture_gl->target;
    faces = target == GL_TEXTURE_CUBE_MAP ? 6 : 1;
    if (layer_count != faces)
        return false;
    switch (target)
    {
        case GL_TEXTURE_1D: binding = GL_TEXTURE_BINDING_1D; break;
        case GL_TEXTURE_1D_ARRAY: binding = GL_TEXTURE_BINDING_1D_ARRAY; break;
        case GL_TEXTURE_2D: binding = GL_TEXTURE_BINDING_2D; break;
        case GL_TEXTURE_2D_ARRAY: binding = GL_TEXTURE_BINDING_2D_ARRAY; break;
        case GL_TEXTURE_3D: binding = GL_TEXTURE_BINDING_3D; break;
        case GL_TEXTURE_CUBE_MAP: binding = GL_TEXTURE_BINDING_CUBE_MAP; break;
        default:
            return false;
    }

    gl_info = context_gl->gl_info;
    wined3d_texture_load(texture, &context_gl->c, FALSE);
    if (view_gl->gl_view.name)
    {
        wined3d_gl_view_load_copy(&view_gl->gl_view, context_gl);
        name = view_gl->gl_view.name;
        read_level = read_layer = 0;
        texels = faces;
    }
    else
    {
        name = wined3d_texture_gl_get_gl_texture(texture_gl, FALSE)->name;
        read_level = level;
        read_layer = layer;
        /* glGetTexImage() reads every layer of the level of an array. */
        texels = target == GL_TEXTURE_1D_ARRAY || target == GL_TEXTURE_2D_ARRAY ? texture->layer_count : faces;
    }
    if (!(data = calloc(texels, 4 * sizeof(*data))))
        return false;
    gl_format = integer ? GL_RGBA_INTEGER : GL_RGBA;
    gl_type = data_type == WINED3D_DATA_INT ? GL_INT : data_type == WINED3D_DATA_UINT ? GL_UNSIGNED_INT : GL_FLOAT;

    wined3d_context_gl_bind_bo(context_gl, GL_PIXEL_PACK_BUFFER, 0);
    gl_info->gl_ops.gl.p_glGetIntegerv(binding, &bound);
    gl_info->gl_ops.gl.p_glBindTexture(target, name);
    if (faces == 6)
    {
        for (i = 0; i < 6; ++i)
            gl_info->gl_ops.gl.p_glGetTexImage(GL_TEXTURE_CUBE_MAP_POSITIVE_X + i, read_level, gl_format, gl_type, &data[i * 4]);
    }
    else
    {
        gl_info->gl_ops.gl.p_glGetTexImage(target, read_level, gl_format, gl_type, data);
    }
    gl_info->gl_ops.gl.p_glBindTexture(target, bound);
    checkGLcall("read a single-texel view");

    for (i = 1; i < faces; ++i)
    {
        if (memcmp(&data[i * 4], data, 4 * sizeof(*data)))
        {
            free(data);
            return false;
        }
    }
    memcpy(view->const_value, &data[read_layer * 4], sizeof(view->const_value));
    free(data);
    view->const_state = 1;
    memcpy(value, view->const_value, sizeof(view->const_value));
    return true;
}

void wined3d_shader_resource_view_gl_bind(struct wined3d_shader_resource_view_gl *view_gl,
        unsigned int unit, struct wined3d_sampler_gl *sampler_gl, struct wined3d_context_gl *context_gl, bool words4)
// void wined3d_shader_resource_view_gl_bind(struct wined3d_shader_resource_view_gl *view_gl,
//         unsigned int unit, struct wined3d_sampler_gl *sampler_gl, struct wined3d_context_gl *context_gl)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct wined3d_texture_gl *texture_gl;
    GLuint bound = 0; /* WINESKIN */

    wined3d_context_gl_active_texture(context_gl, gl_info, unit);

    /* WINESKIN: see struct wined3d_gl_view. */
    if (words4 && view_gl->gl_view.words4_name)
    {
        wined3d_context_gl_bind_texture(context_gl, GL_TEXTURE_BUFFER, view_gl->gl_view.words4_name);
        sampler_gl = wined3d_sampler_gl_pair(sampler_gl, view_gl->gl_view.words4_name, false, context_gl);
        wined3d_sampler_gl_bind(sampler_gl, unit, NULL, context_gl);
        return;
    }
    /* A view of format R32G32B32A32_UINT is one of four words a texel itself (the Direct3D 12 frontend
     * makes structured views of 16-byte structures so). */
    if (words4 && view_gl->v.format->id != WINED3DFMT_R32G32B32A32_UINT)
        FIXME("View %p has no texture of four words a texel.\n", view_gl);

    if (view_gl->gl_view.name)
    {
        wined3d_context_gl_bind_texture(context_gl, view_gl->gl_view.target, view_gl->gl_view.name);
        /* WINESKIN: a view with a texture of its own carries its component mapping on that texture; the
         * texture of a stencil view is laid out by it instead (wined3d_gl_view_copy_set_mapping()). */
        if (view_gl->v.component_mapping_set && !view_gl->v.component_mapping_applied
                && !wined3d_gl_view_copy_holds_stencil(&view_gl->gl_view))
        {
            GLint base[4] = {GL_RED, GL_GREEN, GL_BLUE, GL_ALPHA}, swizzle[4];
            const struct wined3d_format *format = view_gl->v.format;
            unsigned int i;

            if (!is_identity_fixup(format->color_fixup) && can_use_texture_swizzle(context_gl->c.d3d_info, format))
                wined3d_gl_texture_swizzle_from_color_fixup(base, format->color_fixup);
            for (i = 0; i < 4; ++i)
                swizzle[i] = view_gl->v.component_mapping[i] < 4 ? base[view_gl->v.component_mapping[i]]
                        : view_gl->v.component_mapping[i] == 4 ? GL_ZERO : GL_ONE;
            gl_info->gl_ops.gl.p_glTexParameteriv(view_gl->gl_view.target, GL_TEXTURE_SWIZZLE_RGBA, swizzle);
            checkGLcall("set view swizzle");
            view_gl->v.component_mapping_applied = true;
        }
        /* WINESKIN: see sampler_pair_gl.c; a buffer texture has no sampler state. */
        sampler_gl = wined3d_sampler_gl_pair(sampler_gl, view_gl->gl_view.name,
                view_gl->gl_view.target != GL_TEXTURE_BUFFER && (view_gl->v.format->attrs & WINED3D_FORMAT_ATTR_INTEGER),
                context_gl);
        wined3d_sampler_gl_bind(sampler_gl, unit, NULL, context_gl);
        wined3d_shader_resource_view_gl_bind_min_lod(view_gl, unit, sampler_gl, sampler_gl->name, context_gl);
        return;
    }

    if (view_gl->v.resource->type == WINED3D_RTYPE_BUFFER)
    {
        FIXME("Buffer shader resources not supported.\n");
        return;
    }

    texture_gl = wined3d_texture_gl(wined3d_texture_from_resource(view_gl->v.resource));
    wined3d_texture_gl_bind(texture_gl, context_gl, sampler_gl->s.desc.srgb_decode);
    /* WINESKIN: see sampler_pair_gl.c. */
    sampler_gl = wined3d_sampler_gl_pair(sampler_gl, wined3d_texture_gl_get_gl_texture(texture_gl,
            texture_gl->t.flags & WINED3D_TEXTURE_IS_SRGB)->name, (texture_gl->t.resource.format_attrs | view_gl->v.format->attrs)
            & WINED3D_FORMAT_ATTR_INTEGER, context_gl);
    wined3d_sampler_gl_bind(sampler_gl, unit, texture_gl, context_gl);
    if (!gl_info->supported[ARB_TEXTURE_VIEW]) /* WINESKIN */
        bound = wined3d_shader_resource_view_gl_apply_view(view_gl, texture_gl, unit, sampler_gl, context_gl);
    wined3d_shader_resource_view_gl_bind_min_lod(view_gl, unit, sampler_gl, bound ? bound : sampler_gl->name,
            context_gl); /* WINESKIN */
}

/* WINESKIN: the views of a shader whose counter or linear shadow (NVIDIA fast
 * path) a translated pixel shader may read through a buffer texture of its
 * own (wined3d_gl_limits_get_uav_texture_unit()). */
static uint64_t wined3d_shader_uav_aux_mask(const struct wined3d_shader_reg_maps *reg_maps)
{
    return (reg_maps->uav_counter_mask | reg_maps->nvfp_texture_uav_mask) & reg_maps->uav_mask;
}

/* WINESKIN: the texture unit a shader reads unordered access view "idx"
 * through, where OpenGL has no images, or for "idx" MAX_UNORDERED_ACCESS_VIEWS
 * + i the unit of view i's counter or linear shadow (NVIDIA fast path): from
 * the stage's last unit down, each view the shader declares in the order of
 * the views' indices, then the counter or shadow of each view that has one
 * (wined3d_shader_uav_aux_mask()), in the same order, then for a pixel shader
 * an occlusion query's counter (WINED3D_NVFP_QUERY_SLOT) and the depth buffer
 * it reads (WINED3D_EARLY_Z_SLOT). Returns ~0u for a view the shader doesn't
 * declare, or when the units left are the samplers'. */
unsigned int wined3d_gl_limits_get_uav_texture_unit(const struct wined3d_gl_limits *gl_limits,
        const struct wined3d_shader_reg_maps *reg_maps, unsigned int idx)
{
    unsigned int base, count, rank;
    uint64_t bit;

    if (idx < MAX_UNORDERED_ACCESS_VIEWS)
    {
        bit = (uint64_t)1 << idx;
        if (!(reg_maps->uav_mask & bit))
            return ~0u;
        rank = wined3d_popcount64(reg_maps->uav_mask & (bit - 1));
    }
    else if (idx < 2 * MAX_UNORDERED_ACCESS_VIEWS)
    {
        uint64_t aux = wined3d_shader_uav_aux_mask(reg_maps);

        bit = (uint64_t)1 << (idx - MAX_UNORDERED_ACCESS_VIEWS);
        if (!(aux & bit))
            return ~0u;
        rank = wined3d_popcount64(reg_maps->uav_mask) + wined3d_popcount64(aux & (bit - 1));
    }
    else if ((idx == WINED3D_NVFP_QUERY_SLOT || idx == WINED3D_EARLY_Z_SLOT)
            && reg_maps->shader_version.type == WINED3D_SHADER_TYPE_PIXEL)
    {
        rank = wined3d_popcount64(reg_maps->uav_mask) + wined3d_popcount64(wined3d_shader_uav_aux_mask(reg_maps))
                + (idx - WINED3D_NVFP_QUERY_SLOT);
    }
    else
    {
        return ~0u;
    }
    wined3d_gl_limits_get_texture_unit_range(gl_limits, reg_maps->shader_version.type, &base, &count);
    if (rank >= count || count - 1 - rank < reg_maps->sampler_map.count)
        return ~0u;
    return base + count - 1 - rank;
}

/* WINESKIN: the class of a packed typed-view format for the NVIDIA fast
 * path's translated stores (nvfp_shader.c, nvfp_packed_formats[]); 0 for any
 * other format. */
static unsigned int nvfp_packed_format_class(enum wined3d_format_id id)
{
    switch (id)
    {
        case WINED3DFMT_R8G8B8A8_UNORM:     return 1;
        case WINED3DFMT_R8G8B8A8_SNORM:     return 2;
        case WINED3DFMT_R8G8B8A8_UINT:
        case WINED3DFMT_R8G8B8A8_SINT:      return 3;
        case WINED3DFMT_R16G16_FLOAT:       return 4;
        case WINED3DFMT_R16G16_UNORM:       return 5;
        case WINED3DFMT_R16G16_SNORM:       return 6;
        case WINED3DFMT_R16G16_UINT:
        case WINED3DFMT_R16G16_SINT:        return 7;
        case WINED3DFMT_R10G10B10A2_UNORM:  return 8;
        case WINED3DFMT_R10G10B10A2_UINT:   return 9;
        case WINED3DFMT_R16_FLOAT:          return 10;
        case WINED3DFMT_R16_UNORM:          return 11;
        case WINED3DFMT_R16_SNORM:          return 12;
        case WINED3DFMT_R16_UINT:
        case WINED3DFMT_R16_SINT:           return 13;
        case WINED3DFMT_R8_UNORM:           return 14;
        case WINED3DFMT_R8_SNORM:           return 15;
        case WINED3DFMT_R8_UINT:
        case WINED3DFMT_R8_SINT:            return 16;
        case WINED3DFMT_R16G16B16A16_FLOAT: return 17;
        case WINED3DFMT_R16G16B16A16_UNORM: return 18;
        case WINED3DFMT_R16G16B16A16_SNORM: return 19;
        case WINED3DFMT_R16G16B16A16_UINT:
        case WINED3DFMT_R16G16B16A16_SINT:  return 20;
        default:                            return 0;
    }
}

/* WINESKIN: the format of a typed buffer view for the NVIDIA fast path: the number of its channels in bits
 * 0-2 when they have 32 bits, the class of a packed format in bits 3-7 (nvfp_packed_format_class()); 0 for
 * any other format. */
unsigned int wined3d_nvfp_typed_format(const struct wined3d_format *format)
{
    if (format->component_count >= 1 && format->component_count <= 4
            && format->byte_count == 4 * format->component_count && format->red_size == 32)
        return format->component_count;
    return nvfp_packed_format_class(format->id) << 3;
}

/* WINESKIN: only a translated shader reads view counters, so their
 * buffers are bound for the draw only while the translator is on. */
static bool nvfp_counters_enabled(void)
{
    return wined3d_glsl_nvfp_translate_enabled();
}

/* WINESKIN: the layout of a 2D texture view's linear shadow for the NVIDIA
 * fast path (nvfp_prepare_texture_shadow()): one level of the texture, every
 * layer, in the texture's own format of 1, 2 or 4 32-bit channels, as
 * glGetTexImage() packs it. The view's base addresses its layer. */
struct nvfp_shadow_layout
{
    struct wined3d_texture_gl *texture_gl;
    unsigned int level, layer, width, height, channels;
    unsigned int layer_size, size; /* in bytes */
    GLenum format, type;
};

static bool nvfp_texture_shadow_layout(const struct wined3d_unordered_access_view_gl *view_gl,
        struct nvfp_shadow_layout *layout)
{
    const struct wined3d_format *format, *view_format = view_gl->v.format;
    const struct wined3d_format_gl *format_gl;
    struct wined3d_texture_gl *texture_gl;
    unsigned int channels;
    UINT64 size;

    if (view_gl->v.resource->type != WINED3D_RTYPE_TEXTURE_2D || view_gl->v.desc.u.texture.layer_count != 1)
        return false;
    texture_gl = wined3d_texture_gl(texture_from_resource(view_gl->v.resource));
    if ((texture_gl->target != GL_TEXTURE_2D && texture_gl->target != GL_TEXTURE_2D_ARRAY)
            || view_gl->v.desc.u.texture.level_idx >= texture_gl->t.level_count
            || view_gl->v.desc.u.texture.layer_idx >= texture_gl->t.layer_count)
        return false;
    format = texture_gl->t.resource.format;
    format_gl = wined3d_format_gl(format);
    channels = format->component_count;
    if ((channels != 1 && channels != 2 && channels != 4) || format->byte_count != channels * 4
            || format->red_size != 32 || format->conv_byte_count || format->upload
            || view_format->byte_count != format->byte_count || view_format->component_count != channels)
        return false;
    switch (format_gl->format)
    {
        case GL_RED:
        case GL_RED_INTEGER:
            if (channels != 1)
                return false;
            break;
        case GL_RG:
        case GL_RG_INTEGER:
            if (channels != 2)
                return false;
            break;
        case GL_RGBA:
        case GL_RGBA_INTEGER:
            if (channels != 4)
                return false;
            break;
        default:
            return false;
    }
    if (format_gl->type != GL_FLOAT && format_gl->type != GL_UNSIGNED_INT && format_gl->type != GL_INT)
        return false;

    layout->texture_gl = texture_gl;
    layout->level = view_gl->v.desc.u.texture.level_idx;
    layout->layer = view_gl->v.desc.u.texture.layer_idx;
    layout->width = wined3d_texture_get_level_width(&texture_gl->t, layout->level);
    layout->height = wined3d_texture_get_level_height(&texture_gl->t, layout->level);
    layout->channels = channels;
    /* The base's w has 14 bits for each of width - 1 and height - 1. */
    if (layout->width > 16384 || layout->height > 16384)
        return false;
    size = (UINT64)layout->width * layout->height * channels * 4 * texture_gl->t.layer_count;
    if (size > 0x7fff0000)
        return false;
    layout->layer_size = layout->width * layout->height * channels * 4;
    layout->size = size;
    layout->format = format_gl->format;
    layout->type = format_gl->type;
    return true;
}

/* WINESKIN: whether the NVIDIA fast path gives a texture view a linear shadow
 * (nvfp_prepare_texture_shadow()), which a translated pixel shader needs to
 * reach the view (ps_compile_args.nvfp_shadow_mask). */
bool wined3d_unordered_access_view_gl_nvfp_shadowable(const struct wined3d_unordered_access_view *view)
{
    struct nvfp_shadow_layout layout;

    return nvfp_texture_shadow_layout(CONTAINING_RECORD(view, struct wined3d_unordered_access_view_gl, v), &layout);
}

/* WINESKIN: a 4-byte copy within a view's shadow, from its start to the word
 * after its texels. The draws' stores to the shadow go to its GPU address,
 * which the driver doesn't see: to the driver a draw only reads the shadow (as
 * the buffer texture that keeps it resident), and its own transfers from and
 * to the shadow are reads and writes it orders only against what it sees.
 * The copy is a write the driver orders after every earlier read of the
 * buffer and before every later one, so it separates a draw from the
 * transfers on either side of it. */
static void nvfp_shadow_order(struct wined3d_unordered_access_view_gl *view_gl, struct wined3d_context_gl *context_gl)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;

    wined3d_context_gl_bind_bo(context_gl, GL_COPY_READ_BUFFER, view_gl->nvfp_shadow_bo);
    wined3d_context_gl_bind_bo(context_gl, GL_COPY_WRITE_BUFFER, view_gl->nvfp_shadow_bo);
    GL_EXTCALL(glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, view_gl->nvfp_shadow_size, 4));
    wined3d_context_gl_bind_bo(context_gl, GL_COPY_READ_BUFFER, 0);
    wined3d_context_gl_bind_bo(context_gl, GL_COPY_WRITE_BUFFER, 0);
}

/* WINESKIN: a shadow's storage is given once, for one size (a shadow of another size is a new buffer: the driver
 * faults when storage it moved to video memory is re-specified while in use), in video memory: the GPU stores to it
 * and copies it to and from the texture, all ~10 times faster there than in system memory (a 7.9 MB write-back
 * 0.81 against 0.08 ms, ~/WineskinTests/nexprof/xfer). The driver puts there storage of static copy usage given
 * through the array or texture buffer target; given through a pixel pack or copy target, or of another usage, it
 * stays in system memory. WINESKIN_NVFP_SHADOW_SYSMEM=1 keeps shadows in system memory. */
static GLenum nvfp_shadow_usage(void)
{
    static int sysmem = -1;

    if (sysmem < 0)
    {
        const char *env = getenv("WINESKIN_NVFP_SHADOW_SYSMEM");
        sysmem = env && *env == '1';
    }
    return sysmem ? GL_DYNAMIC_DRAW : GL_STATIC_COPY;
}

/* WINESKIN: makes a 2D texture view's linear shadow current for a draw whose
 * translated pixel shader reaches view slot "slot" through it (nvfp_shader.c,
 * nvfp_texel()): the fast path has no validated GPU address of a texture's own
 * storage, so the shader reads and writes a buffer at its GPU address in
 * place of the texture, and wined3d_context_gl_sync_nvfp_texture_uavs()
 * writes it back after the draw. The shadow is read back from the texture
 * only when the texture changed since the shadow was last in step with it
 * (wined3d_texture.content_serial). The shadow's buffer texture goes to
 * "unit", where the carrier reads it so the buffer is resident for the draw
 * (shader_glsl_nvfp_translate()), and the slot's base to the view's layer of
 * the shadow. Returns whether the base addresses the shadow; otherwise it
 * stays zero and the shader accesses nothing through the slot. */
static bool nvfp_prepare_texture_shadow(struct wined3d_unordered_access_view_gl *view_gl,
        struct wined3d_context_gl *context_gl, unsigned int unit, unsigned int slot)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct nvfp_shadow_layout layout;
    UINT64 va = 0, resource_size = 0;
    unsigned int w;

    if (!nvfp_texture_shadow_layout(view_gl, &layout))
        return false;
    if (!view_gl->nvfp_shadow_bo || view_gl->nvfp_shadow_size != layout.size)
    {
        if (view_gl->nvfp_shadow_texture)
            gl_info->gl_ops.gl.p_glDeleteTextures(1, &view_gl->nvfp_shadow_texture);
        if (view_gl->nvfp_shadow_bo)
            GL_EXTCALL(glDeleteBuffers(1, &view_gl->nvfp_shadow_bo));
        view_gl->nvfp_shadow_texture = 0;
        view_gl->nvfp_shadow_loaded = false;
        GL_EXTCALL(glGenBuffers(1, &view_gl->nvfp_shadow_bo));
        wined3d_context_gl_bind_bo(context_gl, GL_TEXTURE_BUFFER, view_gl->nvfp_shadow_bo);
        GL_EXTCALL(glBufferData(GL_TEXTURE_BUFFER, layout.size + 16, NULL, nvfp_shadow_usage()));
        wined3d_context_gl_bind_bo(context_gl, GL_TEXTURE_BUFFER, 0);
        view_gl->nvfp_shadow_size = layout.size;
        /* The driver makes the buffer's GPU resource for its first use, which
         * the address lookup below looks for. */
        nvfp_shadow_order(view_gl, context_gl);
        gl_info->gl_ops.gl.p_glFinish();
        gl_info->gl_ops.gl.p_glGenTextures(1, &view_gl->nvfp_shadow_texture);
    }
    wined3d_context_gl_active_texture(context_gl, gl_info, unit);
    if (!view_gl->nvfp_shadow_loaded || view_gl->nvfp_shadow_serial != layout.texture_gl->t.content_serial)
    {
        struct gl_texture *gl_texture = wined3d_texture_gl_get_gl_texture(layout.texture_gl, false);

        wined3d_context_gl_bind_texture(context_gl, layout.texture_gl->target, gl_texture->name);
        wined3d_context_gl_bind_bo(context_gl, GL_PIXEL_PACK_BUFFER, view_gl->nvfp_shadow_bo);
        gl_info->gl_ops.gl.p_glGetTexImage(layout.texture_gl->target, layout.level, layout.format, layout.type, NULL);
        wined3d_context_gl_bind_bo(context_gl, GL_PIXEL_PACK_BUFFER, 0);
        view_gl->nvfp_shadow_serial = layout.texture_gl->t.content_serial;
        view_gl->nvfp_shadow_loaded = true;
    }
    /* The driver can give the shadow other storage at its first use after a transfer (the read back above), and
     * the draw's stores go to the address looked up below: the copy is that use. It also keeps the stores behind
     * the upload after the last draw through the shadow, which may still be reading it. */
    nvfp_shadow_order(view_gl, context_gl);
    wined3d_context_gl_bind_texture(context_gl, GL_TEXTURE_BUFFER, view_gl->nvfp_shadow_texture);
    GL_EXTCALL(glTexBuffer(GL_TEXTURE_BUFFER, GL_R32UI, view_gl->nvfp_shadow_bo));
    wined3d_context_gl_bind_bo(context_gl, GL_COPY_READ_BUFFER, view_gl->nvfp_shadow_bo);
    if (wined3d_nv_fastpath_buffer_va(&va, &resource_size) && va && layout.size <= resource_size)
    {
        w = (layout.width - 1) | (layout.height - 1) << 14 | (layout.channels == 1 ? 0 : layout.channels == 2 ? 1 : 2) << 28;
        wined3d_glsl_set_nvfp_base(context_gl, slot, va + (UINT64)layout.layer * layout.layer_size,
                layout.layer_size, w);
    }
    else
    {
        va = 0;
    }
    TRACE_(d3d_nvfp)("uav %u: shadow bo %u size %#x layer %u -> va %#llx resource size %#llx.\n", slot,
            view_gl->nvfp_shadow_bo, layout.size, layout.layer, (unsigned long long)va,
            (unsigned long long)resource_size);
    wined3d_context_gl_bind_bo(context_gl, GL_COPY_READ_BUFFER, 0);
    checkGLcall("prepare NVIDIA texture UAV shadow");
    return !!va;
}

/* WINESKIN: whether two texture views name the same texels: one level and
 * layer of one texture. */
static bool nvfp_same_subresource(const struct wined3d_unordered_access_view *a,
        const struct wined3d_unordered_access_view *b)
{
    return a->resource == b->resource && a->desc.u.texture.level_idx == b->desc.u.texture.level_idx
            && a->desc.u.texture.layer_idx == b->desc.u.texture.layer_idx;
}

/* WINESKIN: the texture unit a graphics stage of "state" reads view slot
 * "idx" (or, from MAX_UNORDERED_ACCESS_VIEWS, its counter or shadow) through,
 * of the first stage that has one (wined3d_gl_limits_get_uav_texture_unit());
 * ~0u if none has. */
static unsigned int nvfp_any_stage_unit(const struct wined3d_gl_info *gl_info, const struct wined3d_state *state,
        unsigned int idx)
{
    unsigned int type, unit;

    for (type = 0; type < WINED3D_SHADER_TYPE_GRAPHICS_COUNT; ++type)
    {
        if (state->shader[type] && (unit = wined3d_gl_limits_get_uav_texture_unit(&gl_info->limits,
                &state->shader[type]->reg_maps, idx)) != ~0u)
            return unit;
    }
    return ~0u;
}

/* WINESKIN: prepares the linear shadows of the texture views the draw's
 * shaders reach through them (nvfp_prepare_texture_shadow()), once the draw's
 * program is selected: only a translated stage reads shadows, so nothing is
 * prepared for any other (wined3d_glsl_nvfp_texture_views()). Each stage reads
 * a view's shadow on a unit of its own. Views of one level and layer of a
 * texture share the first one's shadow, so that the stores through each of
 * them land in the one copy that is written back.
 * context_gl->nvfp_shadow_draw_mask gets the slots whose shadows the program
 * writes, for wined3d_context_gl_sync_nvfp_texture_uavs(). Context activation
 * is done by the caller. */
void wined3d_context_gl_prepare_nvfp_texture_uavs(struct wined3d_context_gl *context_gl,
        const struct wined3d_state *state, struct wined3d_unordered_access_view * const *views)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    uint64_t mask, write_mask, prepared = 0, failed = 0, search;
    unsigned int i, j, unit, type;
    bool shared;

    context_gl->nvfp_shadow_draw_mask = 0;
    if (!gl_info->nv_fastpath)
        return;
    for (type = 0; type < WINED3D_SHADER_TYPE_GRAPHICS_COUNT; ++type)
    {
        const struct wined3d_shader *shader = state->shader[type];

        if (!shader)
            continue;
        wined3d_glsl_nvfp_texture_views(context_gl, type, &mask, &write_mask);
        while (mask)
        {
            struct wined3d_unordered_access_view_gl *view_gl;

            i = wined3d_bit_scan64(&mask);
            if (!views[i] || (failed & ((uint64_t)1 << i)) || (unit = wined3d_gl_limits_get_uav_texture_unit(
                    &gl_info->limits, &shader->reg_maps, MAX_UNORDERED_ACCESS_VIEWS + i)) == ~0u)
                continue;
            shared = false;
            search = prepared;
            j = 0;
            while (search && !shared)
            {
                j = wined3d_bit_scan64(&search);
                shared = nvfp_same_subresource(views[j], views[i]);
            }
            if (shared)
            {
                view_gl = wined3d_unordered_access_view_gl(views[j]);
                wined3d_context_gl_active_texture(context_gl, gl_info, unit);
                wined3d_context_gl_bind_texture(context_gl, GL_TEXTURE_BUFFER, view_gl->nvfp_shadow_texture);
                if (i != j)
                    wined3d_glsl_copy_nvfp_base(context_gl, i, j);
                if (write_mask & ((uint64_t)1 << i))
                    context_gl->nvfp_shadow_draw_mask |= (uint64_t)1 << j;
                continue;
            }
            view_gl = wined3d_unordered_access_view_gl(views[i]);
            if (!nvfp_prepare_texture_shadow(view_gl, context_gl, unit, i))
            {
                failed |= (uint64_t)1 << i;
                continue;
            }
            prepared |= (uint64_t)1 << i;
            if (write_mask & ((uint64_t)1 << i))
                context_gl->nvfp_shadow_draw_mask |= (uint64_t)1 << i;
        }
    }
}

/* WINESKIN: the driver makes a buffer object's GPU resource, whose address the
 * fast path looks up (wined3d_nv_fastpath_buffer_va()), for the storage's first
 * use on the GPU: before it, a buffer the CPU wrote has no resource, or, for a
 * buffer object whose name had storage before, the resource of the old storage.
 * A copy from the object, waited for, makes it. Leaves the object bound to
 * GL_COPY_READ_BUFFER. Returns whether the copy was made. */
static bool nvfp_make_resident(struct wined3d_context_gl *context_gl, struct wined3d_bo_gl *bo_gl)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;

    if (!context_gl->nvfp_scratch_bo)
    {
        GL_EXTCALL(glGenBuffers(1, &context_gl->nvfp_scratch_bo));
        wined3d_context_gl_bind_bo(context_gl, GL_COPY_WRITE_BUFFER, context_gl->nvfp_scratch_bo);
        GL_EXTCALL(glBufferData(GL_COPY_WRITE_BUFFER, 16, NULL, GL_DYNAMIC_COPY));
    }
    if (!context_gl->nvfp_scratch_bo)
        return false;
    wined3d_context_gl_bind_bo(context_gl, GL_COPY_READ_BUFFER, bo_gl->id);
    wined3d_context_gl_bind_bo(context_gl, GL_COPY_WRITE_BUFFER, context_gl->nvfp_scratch_bo);
    GL_EXTCALL(glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, bo_gl->b.buffer_offset, 0, 4));
    wined3d_context_gl_bind_bo(context_gl, GL_COPY_WRITE_BUFFER, 0);
    gl_info->gl_ops.gl.p_glFinish();
    bo_gl->nvfp_resident = true;
    checkGLcall("make NVIDIA fast-path buffer resident");
    return true;
}

/* WINESKIN: occlusion queries at a forced sample count. The query counts the
 * samples of the forced pattern its pixels cover (D3D11.3 functional spec
 * 20.4.6), where OpenGL's query counts the pixels: each pixel the draw keeps
 * adds the number of its covered samples less one to a counter of the query
 * through the NVIDIA fast path (glsl_shader.c, ps_compile_args.nvfp_query),
 * and the query's result is OpenGL's count plus the counter
 * (wined3d_occlusion_query_ops_poll()). The counter is a word of a small
 * buffer, which the pixel shader reads as a buffer texture so that it is
 * resident for the draw; a freed query's counter goes to the next query of the
 * context. Returns whether the query has a counter. Context activation is done by the caller. */
bool wined3d_context_gl_prepare_nvfp_query(struct wined3d_context_gl *context_gl, struct wined3d_occlusion_query *oq)
{
    static const uint32_t zero[4];
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct wined3d_nvfp_query_counter *counter = &oq->nvfp_counter;
    UINT64 size = 0;

    if (oq->nvfp_has_counter)
        return true;
    if (context_gl->nvfp_query_free_count)
    {
        *counter = context_gl->nvfp_query_free[--context_gl->nvfp_query_free_count];
        oq->nvfp_has_counter = true;
        wined3d_context_gl_clear_nvfp_query(context_gl, oq);
        return true;
    }
    if (!context_gl->nvfp_scratch_bo)
    {
        GL_EXTCALL(glGenBuffers(1, &context_gl->nvfp_scratch_bo));
        wined3d_context_gl_bind_bo(context_gl, GL_COPY_WRITE_BUFFER, context_gl->nvfp_scratch_bo);
        GL_EXTCALL(glBufferData(GL_COPY_WRITE_BUFFER, 16, NULL, GL_DYNAMIC_COPY));
    }
    memset(counter, 0, sizeof(*counter));
    GL_EXTCALL(glGenBuffers(1, &counter->bo));
    wined3d_context_gl_bind_bo(context_gl, GL_COPY_READ_BUFFER, counter->bo);
    GL_EXTCALL(glBufferData(GL_COPY_READ_BUFFER, sizeof(zero), zero, GL_DYNAMIC_COPY));
    /* A copy from the buffer, waited for, makes its GPU resource (nvfp_make_resident()). */
    wined3d_context_gl_bind_bo(context_gl, GL_COPY_WRITE_BUFFER, context_gl->nvfp_scratch_bo);
    GL_EXTCALL(glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0, 4));
    wined3d_context_gl_bind_bo(context_gl, GL_COPY_WRITE_BUFFER, 0);
    gl_info->gl_ops.gl.p_glFinish();
    if (!wined3d_nv_fastpath_buffer_va(&counter->va, &size) || !counter->va || size < 4)
    {
        TRACE_(d3d_nvfp)("query %p: counter bo %u has address %#llx size %#llx.\n", oq, counter->bo,
                (unsigned long long)counter->va, (unsigned long long)size);
        wined3d_context_gl_bind_bo(context_gl, GL_COPY_READ_BUFFER, 0);
        GL_EXTCALL(glDeleteBuffers(1, &counter->bo));
        memset(counter, 0, sizeof(*counter));
        checkGLcall("NVIDIA fast-path query counter");
        return false;
    }
    wined3d_context_gl_bind_bo(context_gl, GL_COPY_READ_BUFFER, 0);
    gl_info->gl_ops.gl.p_glGenTextures(1, &counter->tex);
    oq->nvfp_has_counter = true;
    TRACE_(d3d_nvfp)("query %p: counter bo %u -> va %#llx.\n", oq, counter->bo, (unsigned long long)counter->va);
    checkGLcall("NVIDIA fast-path query counter");
    return true;
}

/* WINESKIN: sets a query's counter to zero, by a copy that keeps its storage
 * and so its address. Context activation is done by the caller. */
void wined3d_context_gl_clear_nvfp_query(struct wined3d_context_gl *context_gl, struct wined3d_occlusion_query *oq)
{
    static const uint32_t zero[4];
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;

    if (!oq->nvfp_has_counter)
        return;
    if (!context_gl->nvfp_query_zero_bo)
    {
        GL_EXTCALL(glGenBuffers(1, &context_gl->nvfp_query_zero_bo));
        wined3d_context_gl_bind_bo(context_gl, GL_COPY_READ_BUFFER, context_gl->nvfp_query_zero_bo);
        GL_EXTCALL(glBufferData(GL_COPY_READ_BUFFER, sizeof(zero), zero, GL_STATIC_DRAW));
    }
    wined3d_context_gl_bind_bo(context_gl, GL_COPY_READ_BUFFER, context_gl->nvfp_query_zero_bo);
    wined3d_context_gl_bind_bo(context_gl, GL_COPY_WRITE_BUFFER, oq->nvfp_counter.bo);
    GL_EXTCALL(glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0, 4));
    wined3d_context_gl_bind_bo(context_gl, GL_COPY_READ_BUFFER, 0);
    wined3d_context_gl_bind_bo(context_gl, GL_COPY_WRITE_BUFFER, 0);
    checkGLcall("clear NVIDIA fast-path query counter");
}

/* WINESKIN: a query's counter, once the query's draws are complete (OpenGL's
 * query result is available): copied to a buffer the driver reads back, as
 * the driver doesn't see the draws write it. Context activation is done by
 * the caller. */
uint32_t wined3d_context_gl_read_nvfp_query(struct wined3d_context_gl *context_gl, struct wined3d_occlusion_query *oq)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    uint32_t value = 0;

    if (!oq->nvfp_has_counter)
        return 0;
    if (!context_gl->nvfp_query_read_bo)
    {
        GL_EXTCALL(glGenBuffers(1, &context_gl->nvfp_query_read_bo));
        wined3d_context_gl_bind_bo(context_gl, GL_COPY_WRITE_BUFFER, context_gl->nvfp_query_read_bo);
        GL_EXTCALL(glBufferData(GL_COPY_WRITE_BUFFER, 16, NULL, GL_STREAM_READ));
    }
    wined3d_context_gl_bind_bo(context_gl, GL_COPY_READ_BUFFER, oq->nvfp_counter.bo);
    wined3d_context_gl_bind_bo(context_gl, GL_COPY_WRITE_BUFFER, context_gl->nvfp_query_read_bo);
    GL_EXTCALL(glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0, 4));
    GL_EXTCALL(glGetBufferSubData(GL_COPY_WRITE_BUFFER, 0, sizeof(value), &value));
    wined3d_context_gl_bind_bo(context_gl, GL_COPY_READ_BUFFER, 0);
    wined3d_context_gl_bind_bo(context_gl, GL_COPY_WRITE_BUFFER, 0);
    checkGLcall("read NVIDIA fast-path query counter");
    TRACE_(d3d_nvfp)("query %p: counter %u.\n", oq, value);
    return value;
}

/* WINESKIN: binds the active occlusion query's counter for a draw that counts
 * through it (wined3d_context_gl.nvfp_query) to the pixel shader's unit for
 * it (WINED3D_NVFP_QUERY_SLOT). Context activation is done by the caller. */
void wined3d_context_gl_bind_nvfp_query(struct wined3d_context_gl *context_gl, const struct wined3d_shader *ps)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct wined3d_occlusion_query *oq = context_gl->active_occlusion_query;
    unsigned int unit;

    if (!context_gl->nvfp_query || !oq || !oq->nvfp_has_counter || !ps
            || (unit = wined3d_gl_limits_get_uav_texture_unit(&gl_info->limits, &ps->reg_maps,
            WINED3D_NVFP_QUERY_SLOT)) == ~0u)
        return;
    wined3d_context_gl_active_texture(context_gl, gl_info, unit);
    wined3d_context_gl_bind_texture(context_gl, GL_TEXTURE_BUFFER, oq->nvfp_counter.tex);
    GL_EXTCALL(glTexBuffer(GL_TEXTURE_BUFFER, GL_R32UI, oq->nvfp_counter.bo));
    checkGLcall("bind NVIDIA fast-path query counter");
}

/* WINESKIN: the NVIDIA fast path's base of buffer view "i" of a graphics stage, if "base_mask" has it
 * (wined3d_glsl_set_nvfp_base()). Returns the buffer's OpenGL buffer object, or NULL if the buffer has none. */
static struct wined3d_bo_gl *nvfp_set_buffer_view_base(struct wined3d_context_gl *context_gl,
        struct wined3d_unordered_access_view_gl *view_gl, unsigned int i, uint64_t base_mask)
{
    struct wined3d_buffer *buffer = buffer_from_resource(view_gl->v.resource);
    struct wined3d_bo_gl *bo_gl;
    unsigned int view_offset, view_size, total_offset;
    UINT64 va = 0, size = 0;

    /* The address a store or atomic targets is the OpenGL buffer's own
     * address plus where the view starts in it: the suballocation offset
     * plus the view's byte offset, matching the buffer texture's range
     * (create_buffer_texture). The size bounds the address to the view. */
    if (!buffer->buffer_object)
        return NULL;
    bo_gl = wined3d_bo_gl(buffer->buffer_object);
    get_buffer_view_range(buffer, &view_gl->v.desc, view_gl->v.format, &view_offset, &view_size);
    total_offset = view_offset + bo_gl->b.buffer_offset;
    if ((base_mask & ((uint64_t)1 << i)) && !bo_gl->nvfp_resident)
        nvfp_make_resident(context_gl, bo_gl);
    wined3d_context_gl_bind_bo(context_gl, GL_COPY_READ_BUFFER, bo_gl->id);
    if ((base_mask & ((uint64_t)1 << i)) && wined3d_nv_fastpath_buffer_va(&va, &size) && total_offset < size)
    {
        wined3d_glsl_set_nvfp_base(context_gl, i, va + total_offset,
                min((UINT64)view_size, size - total_offset), wined3d_nvfp_typed_format(view_gl->v.format));
        wined3d_context_gl_reference_nvfp_bo(context_gl, bo_gl);
    }
    TRACE_(d3d_nvfp)("uav %u: bo %u offset %#x size %#x -> va %#llx resource size %#llx.\n",
            i, bo_gl->id, total_offset, view_size, (unsigned long long)va, (unsigned long long)size);

    return bo_gl;
}

/* WINESKIN: the uniform block slot of the pixel stage that keeps buffer view "idx" in a draw's submission
 * for the NVIDIA fast path, when the shader's samplers leave no texture unit for the view. A buffer that a
 * shader reads as a uniform block is part of the submission as one it reads as a buffer texture is. The
 * views take the highest slots the shader has no constant buffer block in (a constant buffer whose
 * values are uniforms, wined3d_shader_cb_is_uniform(), has none). ~0u when the view has a texture unit, isn't
 * a pixel shader's buffer view, or no slot is left. */
unsigned int wined3d_nvfp_anchor_slot(const struct wined3d_gl_info *gl_info,
        const struct wined3d_shader_reg_maps *reg_maps, unsigned int idx)
{
    unsigned int base, count, slot, rank = 0, i;

    if (!gl_info->nv_fastpath || reg_maps->shader_version.type != WINED3D_SHADER_TYPE_PIXEL
            || idx >= MAX_UNORDERED_ACCESS_VIEWS || !(reg_maps->uav_mask & ((uint64_t)1 << idx))
            || reg_maps->uav_resource_info[idx].type != WINED3D_SHADER_RESOURCE_BUFFER
            || wined3d_gl_limits_get_uav_texture_unit(&gl_info->limits, reg_maps, idx) != ~0u)
        return ~0u;

    for (i = 0; i < idx; ++i)
    {
        if ((reg_maps->uav_mask & ((uint64_t)1 << i))
                && reg_maps->uav_resource_info[i].type == WINED3D_SHADER_RESOURCE_BUFFER
                && wined3d_gl_limits_get_uav_texture_unit(&gl_info->limits, reg_maps, i) == ~0u)
            ++rank;
    }
    wined3d_gl_limits_get_uniform_block_range(&gl_info->limits, WINED3D_SHADER_TYPE_PIXEL, &base, &count);
    for (slot = min(count, WINED3D_MAX_CBS); slot--;)
    {
        if (reg_maps->cb_sizes[slot] && !wined3d_shader_cb_is_uniform(gl_info, reg_maps, slot))
            continue;
        if (!rank--)
            return slot;
    }
    return ~0u;
}

/* WINESKIN: the constant buffers of the slots that held a view's buffer for an earlier draw and not for
 * this one. Context activation is done by the caller. */
void wined3d_context_gl_restore_nvfp_anchors(struct wined3d_context_gl *context_gl, const struct wined3d_state *state)
{
    uint32_t mask = context_gl->nvfp_anchor_slots & ~context_gl->nvfp_anchor_draw;
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    unsigned int base, count, slot;

    wined3d_gl_limits_get_uniform_block_range(&gl_info->limits, WINED3D_SHADER_TYPE_PIXEL, &base, &count);
    context_gl->nvfp_anchor_slots &= context_gl->nvfp_anchor_draw;
    while (mask)
    {
        const struct wined3d_constant_buffer_state *buffer_state;

        slot = wined3d_bit_scan(&mask);
        buffer_state = &state->cb[WINED3D_SHADER_TYPE_PIXEL][slot];
        if (buffer_state->buffer && buffer_state->buffer->buffer_object)
        {
            struct wined3d_bo_gl *bo_gl = wined3d_bo_gl(buffer_state->buffer->buffer_object);

            GL_EXTCALL(glBindBufferRange(GL_UNIFORM_BUFFER, base + slot, bo_gl->id,
                    bo_gl->b.buffer_offset + buffer_state->offset,
                    min(buffer_state->size, buffer_state->buffer->resource.size - buffer_state->offset)));
        }
        else
        {
            GL_EXTCALL(glBindBufferBase(GL_UNIFORM_BUFFER, base + slot, 0));
        }
    }
    checkGLcall("restore constant buffers");
}

/* WINESKIN: binds the unordered access views a shader reads to their texture
 * units (shader_glsl_declare_image_emulation). A view of the first level and
 * all layers of a texture is that texture; another view has a texture of its
 * own (wined3d_unordered_access_view_gl_load_copy). For a graphics stage, the
 * NVIDIA fast path's base of each buffer view in "base_mask" and its counter's
 * are resolved too (wined3d_glsl_set_nvfp_base()). */
static void wined3d_context_gl_bind_shader_uav_textures(struct wined3d_context_gl *context_gl,
        const struct wined3d_shader *shader, struct wined3d_unordered_access_view * const *views, uint64_t base_mask)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct wined3d_unordered_access_view_gl *view_gl;
    struct wined3d_sampler_gl *sampler_gl;
    unsigned int i, unit;
    uint64_t mask;

    sampler_gl = wined3d_sampler_gl(context_gl->c.device->default_sampler);
    mask = shader->reg_maps.uav_mask;
    while (mask)
    {
        i = wined3d_bit_scan64(&mask);
        if (!views[i])
            continue;
        if ((unit = wined3d_gl_limits_get_uav_texture_unit(&gl_info->limits, &shader->reg_maps, i)) == ~0u)
        {
            unsigned int slot = wined3d_nvfp_anchor_slot(gl_info, &shader->reg_maps, i), base, count;
            struct wined3d_bo_gl *bo_gl;

            if (slot == ~0u || views[i]->resource->type != WINED3D_RTYPE_BUFFER)
            {
                WARN("No texture unit for unordered access view %u.\n", i);
                continue;
            }
            if (!(bo_gl = nvfp_set_buffer_view_base(context_gl, wined3d_unordered_access_view_gl(views[i]), i, base_mask)))
                continue;
            wined3d_context_gl_bind_bo(context_gl, GL_COPY_READ_BUFFER, 0);
            wined3d_gl_limits_get_uniform_block_range(&gl_info->limits, WINED3D_SHADER_TYPE_PIXEL, &base, &count);
            GL_EXTCALL(glBindBufferRange(GL_UNIFORM_BUFFER, base + slot, bo_gl->id, 0, min(bo_gl->size, 16)));
            checkGLcall("bind a view's buffer as a uniform block");
            context_gl->nvfp_anchor_slots |= 1u << slot;
            context_gl->nvfp_anchor_draw |= 1u << slot;
            continue;
        }

        view_gl = wined3d_unordered_access_view_gl(views[i]);
        wined3d_context_gl_active_texture(context_gl, gl_info, unit);
        if (view_gl->gl_view.name)
        {
            wined3d_context_gl_bind_texture(context_gl, view_gl->gl_view.target, view_gl->gl_view.name);
            wined3d_sampler_gl_bind(sampler_gl, unit, NULL, context_gl);
        }
        else if (view_gl->v.resource->type != WINED3D_RTYPE_BUFFER)
        {
            struct wined3d_texture_gl *texture_gl = wined3d_texture_gl(texture_from_resource(view_gl->v.resource));

            wined3d_texture_gl_bind(texture_gl, context_gl, FALSE);
            wined3d_sampler_gl_bind(sampler_gl, unit, texture_gl, context_gl);
        }

        /* WINESKIN: give the NVIDIA fast path this buffer view's GPU address so
         * a store or atomic the shader runs addresses the right memory
         * (nv_fastpath.c, shader_glsl_nvfp_emit()). At this point the view's
         * buffer is resident, bound as a texture buffer for the draw. */
        if (gl_info->nv_fastpath && shader->reg_maps.shader_version.type != WINED3D_SHADER_TYPE_COMPUTE
                && view_gl->v.resource->type == WINED3D_RTYPE_BUFFER)
        {
            UINT64 va = 0, size = 0;

            if (!nvfp_set_buffer_view_base(context_gl, view_gl, i, base_mask))
                continue;

            /* The view's counter, for a translated shader's
             * imm_atomic_alloc/consume: its 32-bit word in the counter buffer,
             * which the context's buffer texture for the slot, bound to the
             * slot's counter unit, keeps resident for the draw. */
            if (view_gl->counter_bo.id && nvfp_counters_enabled()
                    && (unit = wined3d_gl_limits_get_uav_texture_unit(&gl_info->limits,
                    &shader->reg_maps, MAX_UNORDERED_ACCESS_VIEWS + i)) != ~0u)
            {
                if (!context_gl->nvfp_counter_tex[i])
                    gl_info->gl_ops.gl.p_glGenTextures(1, &context_gl->nvfp_counter_tex[i]);
                wined3d_context_gl_active_texture(context_gl, gl_info, unit);
                wined3d_context_gl_bind_texture(context_gl, GL_TEXTURE_BUFFER, context_gl->nvfp_counter_tex[i]);
                GL_EXTCALL(glTexBuffer(GL_TEXTURE_BUFFER, GL_R32UI, view_gl->counter_bo.id));
                if ((base_mask & ((uint64_t)1 << i)) && !view_gl->counter_bo.nvfp_resident)
                    nvfp_make_resident(context_gl, &view_gl->counter_bo);
                wined3d_context_gl_bind_bo(context_gl, GL_COPY_READ_BUFFER, view_gl->counter_bo.id);
                if ((base_mask & ((uint64_t)1 << i)) && wined3d_nv_fastpath_buffer_va(&va, &size) && va
                        && view_gl->counter_bo.b.buffer_offset + 4 <= size)
                {
                    wined3d_glsl_set_nvfp_base(context_gl, MAX_UNORDERED_ACCESS_VIEWS + i,
                            va + view_gl->counter_bo.b.buffer_offset, 4, 0);
                    wined3d_context_gl_reference_nvfp_bo(context_gl, &view_gl->counter_bo);
                }
                TRACE_(d3d_nvfp)("uav %u counter: bo %u offset %#lx -> va %#llx resource size %#llx.\n", i,
                        view_gl->counter_bo.id, (unsigned long)view_gl->counter_bo.b.buffer_offset,
                        (unsigned long long)va, (unsigned long long)size);
            }
            wined3d_context_gl_bind_bo(context_gl, GL_COPY_READ_BUFFER, 0);
        }
    }
    checkGLcall("bind unordered access view textures");
}

/* WINESKIN: binds the unordered access views a shader reads to their texture
 * units (wined3d_context_gl_bind_shader_uav_textures()). */
void wined3d_context_gl_bind_unordered_access_view_textures(struct wined3d_context_gl *context_gl,
        const struct wined3d_shader *shader, struct wined3d_unordered_access_view * const *views)
{
    if (context_gl->gl_info->nv_fastpath) /* WINESKIN: see wined3d_glsl_clear_nvfp_bases() */
        wined3d_glsl_clear_nvfp_bases(context_gl);
    wined3d_context_gl_bind_shader_uav_textures(context_gl, shader, views, ~(uint64_t)0);
}

/* WINESKIN: binds the draw's unordered access views, which every graphics
 * stage shares, to the texture units of each stage that reads them
 * (wined3d_context_gl_bind_shader_uav_textures()). The NVIDIA fast path's
 * base of a view (and of its counter) is resolved only where every stage that
 * declares the view has a unit or a uniform block slot (wined3d_nvfp_anchor_slot())
 * for it, so each stage that reaches the view's memory keeps it resident. */
void wined3d_context_gl_bind_graphics_uav_textures(struct wined3d_context_gl *context_gl,
        const struct wined3d_state *state)
{
    struct wined3d_unordered_access_view * const *views = state->unordered_access_view[WINED3D_PIPELINE_GRAPHICS];
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    uint64_t base_mask = ~(uint64_t)0, mask;
    unsigned int type, i;

    if (gl_info->nv_fastpath) /* see wined3d_glsl_clear_nvfp_bases() */
        wined3d_glsl_clear_nvfp_bases(context_gl);
    for (type = 0; type < WINED3D_SHADER_TYPE_GRAPHICS_COUNT; ++type)
    {
        if (!state->shader[type])
            continue;
        mask = state->shader[type]->reg_maps.uav_mask;
        while (mask)
        {
            i = wined3d_bit_scan64(&mask);
            if (wined3d_gl_limits_get_uav_texture_unit(&gl_info->limits, &state->shader[type]->reg_maps, i) == ~0u
                    && wined3d_nvfp_anchor_slot(gl_info, &state->shader[type]->reg_maps, i) == ~0u)
                base_mask &= ~((uint64_t)1 << i);
        }
    }
    for (type = 0; type < WINED3D_SHADER_TYPE_GRAPHICS_COUNT; ++type)
    {
        if (state->shader[type] && state->shader[type]->reg_maps.uav_mask)
            wined3d_context_gl_bind_shader_uav_textures(context_gl, state->shader[type], views, base_mask);
    }
}

/* WINESKIN: after a draw, writes the linear shadows its translated shaders
 * wrote (context_gl->nvfp_shadow_draw_mask, set by
 * wined3d_context_gl_prepare_nvfp_texture_uavs()) back to their views' level
 * and layer of the texture, which then holds the draw's stores; the shadow
 * stays in step with it. Nothing is written for a draw whose program the
 * assembler hook did not translate: its shaders stored nothing. The driver
 * draws an upload from a pixel buffer, and an active occlusion query does not
 * count it (wined3d_context_gl_suspend_occlusion_query()). Context activation
 * is done by the caller. */
void wined3d_context_gl_sync_nvfp_texture_uavs(struct wined3d_context_gl *context_gl,
        const struct wined3d_state *state, struct wined3d_unordered_access_view * const *views)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    uint64_t mask = context_gl->nvfp_shadow_draw_mask;
    struct wined3d_occlusion_query *query = NULL;
    bool suspended = false;
    unsigned int i, unit;

    context_gl->nvfp_shadow_draw_mask = 0;
    if (!mask || !wined3d_glsl_nvfp_program_active(context_gl))
        return;
    while (mask)
    {
        struct wined3d_unordered_access_view_gl *view_gl;
        struct nvfp_shadow_layout layout;
        struct gl_texture *gl_texture;
        unsigned int sub_resource_idx;

        i = wined3d_bit_scan64(&mask);
        if (!views[i] || (unit = nvfp_any_stage_unit(gl_info, state, MAX_UNORDERED_ACCESS_VIEWS + i)) == ~0u)
            continue;
        view_gl = wined3d_unordered_access_view_gl(views[i]);
        if (!view_gl->nvfp_shadow_bo || !nvfp_texture_shadow_layout(view_gl, &layout)
                || view_gl->nvfp_shadow_size != layout.size)
            continue;
        /* The upload reads the shadow after the draw's stores. */
        nvfp_shadow_order(view_gl, context_gl);
        if (!suspended)
        {
            query = wined3d_context_gl_suspend_occlusion_query(context_gl);
            suspended = true;
        }
        gl_texture = wined3d_texture_gl_get_gl_texture(layout.texture_gl, false);
        wined3d_context_gl_active_texture(context_gl, gl_info, unit);
        wined3d_context_gl_bind_texture(context_gl, layout.texture_gl->target, gl_texture->name);
        wined3d_context_gl_bind_bo(context_gl, GL_PIXEL_UNPACK_BUFFER, view_gl->nvfp_shadow_bo);
        if (layout.texture_gl->target == GL_TEXTURE_2D_ARRAY)
            GL_EXTCALL(glTexSubImage3D(layout.texture_gl->target, layout.level, 0, 0, layout.layer,
                    layout.width, layout.height, 1, layout.format, layout.type,
                    (const void *)(ULONG_PTR)((UINT64)layout.layer * layout.layer_size)));
        else
            gl_info->gl_ops.gl.p_glTexSubImage2D(layout.texture_gl->target, layout.level, 0, 0,
                    layout.width, layout.height, layout.format, layout.type, NULL);
        wined3d_context_gl_bind_bo(context_gl, GL_PIXEL_UNPACK_BUFFER, 0);
        sub_resource_idx = layout.layer * layout.texture_gl->t.level_count + layout.level;
        wined3d_texture_validate_location(&layout.texture_gl->t, sub_resource_idx, WINED3D_LOCATION_TEXTURE_RGB);
        wined3d_texture_invalidate_location(&layout.texture_gl->t, sub_resource_idx, ~WINED3D_LOCATION_TEXTURE_RGB);
        view_gl->nvfp_shadow_serial = layout.texture_gl->t.content_serial;
    }
    wined3d_context_gl_resume_occlusion_query(context_gl, query);
    checkGLcall("sync NVIDIA texture UAV shadows");
}

/* Context activation is done by the caller. */
static void shader_resource_view_gl_bind_and_dirtify(struct wined3d_shader_resource_view_gl *view_gl,
        struct wined3d_context_gl *context_gl)
{
    /* FIXME: Ideally we'd only do this when touching a binding that's used by
     * a shader. */
    context_invalidate_compute_state(&context_gl->c, STATE_COMPUTE_SHADER_RESOURCE_BINDING);
    context_invalidate_state(&context_gl->c, STATE_GRAPHICS_SHADER_RESOURCE_BINDING);

    wined3d_context_gl_bind_texture(context_gl, view_gl->gl_view.target, view_gl->gl_view.name);
}

/* WINESKIN: attaches level "level" (and layer "layer") of a texture to the framebuffer bound to "target". */
static void generate_mipmap_attach(const struct wined3d_gl_info *gl_info, GLenum target,
        const struct wined3d_texture_gl *texture_gl, GLuint name, unsigned int level, unsigned int layer)
{
    switch (texture_gl->target)
    {
        case GL_TEXTURE_1D_ARRAY:
        case GL_TEXTURE_2D_ARRAY:
        case GL_TEXTURE_CUBE_MAP_ARRAY:
            gl_info->fbo_ops.glFramebufferTextureLayer(target, GL_COLOR_ATTACHMENT0, name, level, layer);
            break;
        case GL_TEXTURE_CUBE_MAP:
            gl_info->fbo_ops.glFramebufferTexture2D(target, GL_COLOR_ATTACHMENT0,
                    GL_TEXTURE_CUBE_MAP_POSITIVE_X + layer, name, level);
            break;
        default:
            gl_info->fbo_ops.glFramebufferTexture2D(target, GL_COLOR_ATTACHMENT0, texture_gl->target, name, level);
            break;
    }
}

/* WINESKIN: a texture allocated with its format's srgb_view_internal holds
 * sRGB-encoded storage whatever its views are, and glGenerateMipmap() on it
 * averages in linear space. A view without sRGB reads averages the stored
 * values: each level is a linear blit of the one above, which 10.9's
 * glBlitFramebuffer() does without sRGB conversion. */
static void generate_mipmap_blit(struct wined3d_context_gl *context_gl, struct wined3d_texture_gl *texture_gl,
        unsigned int base_level, unsigned int level_count, unsigned int base_layer, unsigned int layer_count)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    GLuint name = wined3d_texture_gl_get_gl_texture(texture_gl, FALSE)->name;
    unsigned int i, level;
    GLuint fbos[2];

    gl_info->fbo_ops.glGenFramebuffers(2, fbos);
    gl_info->gl_ops.gl.p_glDisable(GL_SCISSOR_TEST);
    if (gl_info->supported[ARB_FRAMEBUFFER_SRGB])
        gl_info->gl_ops.gl.p_glDisable(GL_FRAMEBUFFER_SRGB);
    for (i = 0; i < layer_count; ++i)
    {
        for (level = base_level + 1; level < base_level + level_count; ++level)
        {
            gl_info->fbo_ops.glBindFramebuffer(GL_READ_FRAMEBUFFER, fbos[0]);
            generate_mipmap_attach(gl_info, GL_READ_FRAMEBUFFER, texture_gl, name, level - 1, base_layer + i);
            gl_info->fbo_ops.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbos[1]);
            generate_mipmap_attach(gl_info, GL_DRAW_FRAMEBUFFER, texture_gl, name, level, base_layer + i);
            gl_info->fbo_ops.glBlitFramebuffer(0, 0,
                    wined3d_texture_get_level_width(&texture_gl->t, level - 1),
                    wined3d_texture_get_level_height(&texture_gl->t, level - 1), 0, 0,
                    wined3d_texture_get_level_width(&texture_gl->t, level),
                    wined3d_texture_get_level_height(&texture_gl->t, level), GL_COLOR_BUFFER_BIT, GL_LINEAR);
        }
    }
    gl_info->fbo_ops.glBindFramebuffer(GL_READ_FRAMEBUFFER, context_gl->fbo_read_binding);
    gl_info->fbo_ops.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, context_gl->fbo_draw_binding);
    gl_info->fbo_ops.glDeleteFramebuffers(2, fbos);
    checkGLcall("generate mipmaps by blits");
    context_invalidate_state(&context_gl->c, STATE_RASTERIZER);
    context_invalidate_state(&context_gl->c, STATE_FRAMEBUFFER);
}

void wined3d_shader_resource_view_gl_generate_mipmap(struct wined3d_shader_resource_view_gl *view_gl,
        struct wined3d_context_gl *context_gl)
{
    const struct wined3d_format_gl *format_gl; /* WINESKIN */
    bool srgb_storage, srgb_view; /* WINESKIN */
    unsigned int i, j, layer_count, level_count, base_level, base_layer, sub_resource_idx;
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct wined3d_texture_gl *texture_gl;
    struct gl_texture *gl_tex;
    DWORD location;
    BOOL srgb;

    TRACE("view_gl %p.\n", view_gl);

    layer_count = view_gl->v.desc.u.texture.layer_count;
    level_count = view_gl->v.desc.u.texture.level_count;
    base_level = view_gl->v.desc.u.texture.level_idx;
    base_layer = view_gl->v.desc.u.texture.layer_idx;

    texture_gl = wined3d_texture_gl(texture_from_resource(view_gl->v.resource));
    srgb = !!(texture_gl->t.flags & WINED3D_TEXTURE_IS_SRGB);
    /* WINESKIN: see generate_mipmap_blit() */
    format_gl = wined3d_format_gl(texture_gl->t.resource.format);
    srgb_storage = format_gl->srgb_view_internal && !view_gl->gl_view.copy
            && wined3d_gl_get_internal_format(&texture_gl->t.resource, format_gl, false) == format_gl->srgb_view_internal
            && texture_gl->target != GL_TEXTURE_1D && texture_gl->target != GL_TEXTURE_3D
            && texture_gl->target != GL_TEXTURE_2D_MULTISAMPLE
            && texture_gl->target != GL_TEXTURE_2D_MULTISAMPLE_ARRAY;
    srgb_view = !!(view_gl->v.format->caps[texture_gl->t.resource.gl_type] & WINED3D_FORMAT_CAP_SRGB_READ);
    location = srgb ? WINED3D_LOCATION_TEXTURE_SRGB : WINED3D_LOCATION_TEXTURE_RGB;
    for (i = 0; i < layer_count; ++i)
    {
        sub_resource_idx = (base_layer + i) * texture_gl->t.level_count + base_level;
        if (!wined3d_texture_load_location(&texture_gl->t, sub_resource_idx, &context_gl->c, location))
            ERR("Failed to load source layer %u.\n", base_layer + i);
    }

    /* WINESKIN: a view that is a copy (view_copy_gl.c) has its mipmaps
     * generated in its own texture and copied to the texture. */
    if (view_gl->gl_view.copy)
    {
        wined3d_gl_view_copy_generate_mipmap(&view_gl->gl_view, context_gl);
        goto generated;
    }

    if (srgb_storage && !srgb_view) /* WINESKIN */
    {
        generate_mipmap_blit(context_gl, texture_gl, base_level, level_count, base_layer, layer_count);
        goto generated;
    }

    if (view_gl->gl_view.name)
    {
        shader_resource_view_gl_bind_and_dirtify(view_gl, context_gl);
    }
    else
    {
        wined3d_texture_gl_bind_and_dirtify(texture_gl, context_gl, srgb);
        gl_info->gl_ops.gl.p_glTexParameteri(texture_gl->target, GL_TEXTURE_BASE_LEVEL, base_level);
        gl_info->gl_ops.gl.p_glTexParameteri(texture_gl->target, GL_TEXTURE_MAX_LEVEL, base_level + level_count - 1);
    }

    if (gl_info->supported[ARB_SAMPLER_OBJECTS])
        GL_EXTCALL(glBindSampler(context_gl->active_texture, 0));
    gl_tex = wined3d_texture_gl_get_gl_texture(texture_gl, srgb);
    if (context_gl->c.d3d_info->wined3d_creation_flags & WINED3D_SRGB_READ_WRITE_CONTROL
            && gl_info->supported[EXT_TEXTURE_SRGB_DECODE])
    {
        gl_info->gl_ops.gl.p_glTexParameteri(texture_gl->target,
                GL_TEXTURE_SRGB_DECODE_EXT, GL_SKIP_DECODE_EXT);
        gl_tex->sampler_desc.srgb_decode = FALSE;
    }

    gl_info->fbo_ops.glGenerateMipmap(texture_gl->target);
    checkGLcall("glGenerateMipMap()");

generated: /* WINESKIN */
    for (i = 0; i < layer_count; ++i)
    {
        for (j = 1; j < level_count; ++j)
        {
            sub_resource_idx = (base_layer + i) * texture_gl->t.level_count + base_level + j;
            wined3d_texture_validate_location(&texture_gl->t, sub_resource_idx, location);
            wined3d_texture_invalidate_location(&texture_gl->t, sub_resource_idx, ~location);
        }
    }

    if (view_gl->gl_view.copy) /* WINESKIN: the view's texture and the texture hold the same. */
        wined3d_gl_view_copy_set_current(&view_gl->gl_view);

    if (!view_gl->gl_view.name && !(srgb_storage && !srgb_view)) /* WINESKIN: the blits leave the texture as it was */
    {
        gl_tex->sampler_desc.mip_base_level = base_level;
        gl_info->gl_ops.gl.p_glTexParameteri(texture_gl->target,
                GL_TEXTURE_MAX_LEVEL, texture_gl->t.level_count - 1);
    }
}

void wined3d_shader_resource_view_vk_generate_mipmap(struct wined3d_shader_resource_view_vk *srv_vk,
        struct wined3d_context_vk *context_vk)
{
    unsigned int i, j, layer_count, level_count, base_level, base_layer, sub_resource_idx;
    const struct wined3d_vk_info *vk_info = context_vk->vk_info;
    VkImageSubresourceRange vk_src_range, vk_dst_range;
    struct wined3d_texture_vk *texture_vk;
    VkCommandBuffer vk_command_buffer;
    VkImageBlit region;

    TRACE("srv_vk %p.\n", srv_vk);

    layer_count = srv_vk->v.desc.u.texture.layer_count;
    level_count = srv_vk->v.desc.u.texture.level_count;
    base_level = srv_vk->v.desc.u.texture.level_idx;
    base_layer = srv_vk->v.desc.u.texture.layer_idx;

    texture_vk = wined3d_texture_vk(texture_from_resource(srv_vk->v.resource));
    for (i = 0; i < layer_count; ++i)
    {
        sub_resource_idx = (base_layer + i) * texture_vk->t.level_count + base_level;
        if (!wined3d_texture_load_location(&texture_vk->t, sub_resource_idx,
                &context_vk->c, WINED3D_LOCATION_TEXTURE_RGB))
            ERR("Failed to load source layer %u.\n", base_layer + i);
    }

    if (context_vk->c.d3d_info->wined3d_creation_flags & WINED3D_SRGB_READ_WRITE_CONTROL)
        FIXME("Unhandled sRGB read/write control.\n");

    if (wined3d_format_vk(srv_vk->v.format)->vk_format != wined3d_format_vk(texture_vk->t.resource.format)->vk_format)
        FIXME("Ignoring view format %s.\n", debug_d3dformat(srv_vk->v.format->id));

    if (wined3d_resource_get_sample_count(&texture_vk->t.resource) > 1)
        FIXME("Unhandled multi-sampled resource.\n");

    if (!(vk_command_buffer = wined3d_context_vk_get_command_buffer(context_vk)))
    {
        ERR("Failed to get command buffer.\n");
        return;
    }

    vk_src_range.aspectMask = vk_aspect_mask_from_format(texture_vk->t.resource.format);
    vk_src_range.baseMipLevel = base_level;
    vk_src_range.levelCount = 1;
    vk_src_range.baseArrayLayer = base_layer;
    vk_src_range.layerCount = layer_count;

    vk_dst_range = vk_src_range;
    ++vk_dst_range.baseMipLevel;

    wined3d_context_vk_image_barrier(context_vk, vk_command_buffer,
            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            vk_access_mask_from_bind_flags(texture_vk->t.resource.bind_flags),
            VK_ACCESS_TRANSFER_READ_BIT,
            texture_vk->layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            texture_vk->image.vk_image, &vk_src_range);
    wined3d_context_vk_image_barrier(context_vk, vk_command_buffer,
            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            vk_access_mask_from_bind_flags(texture_vk->t.resource.bind_flags),
            VK_ACCESS_TRANSFER_WRITE_BIT,
            texture_vk->layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            texture_vk->image.vk_image, &vk_dst_range);

    region.srcSubresource.aspectMask = vk_src_range.aspectMask;
    region.srcSubresource.mipLevel = vk_src_range.baseMipLevel;
    region.srcSubresource.baseArrayLayer = vk_src_range.baseArrayLayer;
    region.srcSubresource.layerCount = vk_src_range.layerCount;
    region.srcOffsets[0].x = 0;
    region.srcOffsets[0].y = 0;
    region.srcOffsets[0].z = 0;

    region.dstSubresource.aspectMask = vk_dst_range.aspectMask;
    region.dstSubresource.mipLevel = vk_dst_range.baseMipLevel;
    region.dstSubresource.baseArrayLayer = vk_dst_range.baseArrayLayer;
    region.dstSubresource.layerCount = vk_dst_range.layerCount;
    region.dstOffsets[0].x = 0;
    region.dstOffsets[0].y = 0;
    region.dstOffsets[0].z = 0;

    for (i = 1; i < level_count; ++i)
    {
        region.srcOffsets[1].x = wined3d_texture_get_level_width(&texture_vk->t, vk_src_range.baseMipLevel);
        region.srcOffsets[1].y = wined3d_texture_get_level_height(&texture_vk->t, vk_src_range.baseMipLevel);
        region.srcOffsets[1].z = wined3d_texture_get_level_depth(&texture_vk->t, vk_src_range.baseMipLevel);

        region.dstOffsets[1].x = wined3d_texture_get_level_width(&texture_vk->t, vk_dst_range.baseMipLevel);
        region.dstOffsets[1].y = wined3d_texture_get_level_height(&texture_vk->t, vk_dst_range.baseMipLevel);
        region.dstOffsets[1].z = wined3d_texture_get_level_depth(&texture_vk->t, vk_dst_range.baseMipLevel);

        VK_CALL(vkCmdBlitImage(vk_command_buffer, texture_vk->image.vk_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                texture_vk->image.vk_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region, VK_FILTER_LINEAR));

        wined3d_context_vk_image_barrier(context_vk, vk_command_buffer,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                VK_ACCESS_TRANSFER_READ_BIT,
                vk_access_mask_from_bind_flags(texture_vk->t.resource.bind_flags),
                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, texture_vk->layout,
                texture_vk->image.vk_image, &vk_src_range);

        if (i == level_count - 1)
        {
            wined3d_context_vk_image_barrier(context_vk, vk_command_buffer,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                    VK_ACCESS_TRANSFER_WRITE_BIT,
                    vk_access_mask_from_bind_flags(texture_vk->t.resource.bind_flags),
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, texture_vk->layout,
                    texture_vk->image.vk_image, &vk_dst_range);
        }
        else
        {
            region.srcSubresource.mipLevel = ++vk_src_range.baseMipLevel;
            region.dstSubresource.mipLevel = ++vk_dst_range.baseMipLevel;

            wined3d_context_vk_image_barrier(context_vk, vk_command_buffer,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                    VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    texture_vk->image.vk_image, &vk_src_range);
            wined3d_context_vk_image_barrier(context_vk, vk_command_buffer,
                    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                    vk_access_mask_from_bind_flags(texture_vk->t.resource.bind_flags),
                    VK_ACCESS_TRANSFER_WRITE_BIT,
                    texture_vk->layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    texture_vk->image.vk_image, &vk_dst_range);
        }
    }

    for (i = 0; i < layer_count; ++i)
    {
        for (j = 1; j < level_count; ++j)
        {
            sub_resource_idx = (base_layer + i) * texture_vk->t.level_count + base_level + j;
            wined3d_texture_validate_location(&texture_vk->t, sub_resource_idx, WINED3D_LOCATION_TEXTURE_RGB);
            wined3d_texture_invalidate_location(&texture_vk->t, sub_resource_idx, ~WINED3D_LOCATION_TEXTURE_RGB);
        }
    }

    wined3d_context_vk_reference_texture(context_vk, texture_vk);
}

ULONG CDECL wined3d_unordered_access_view_incref(struct wined3d_unordered_access_view *view)
{
    unsigned int refcount = InterlockedIncrement(&view->refcount);

    TRACE("%p increasing refcount to %u.\n", view, refcount);

    return refcount;
}

void wined3d_unordered_access_view_cleanup(struct wined3d_unordered_access_view *view)
{
    view->parent_ops->wined3d_object_destroyed(view->parent);
}

ULONG CDECL wined3d_unordered_access_view_decref(struct wined3d_unordered_access_view *view)
{
    unsigned int refcount = InterlockedDecrement(&view->refcount);

    TRACE("%p decreasing refcount to %u.\n", view, refcount);

    if (!refcount)
    {
        struct wined3d_resource *resource = view->resource;

        /* Release the resource after destroying the view.
         * See wined3d_shader_resource_view_decref(). */
        wined3d_mutex_lock();
        resource->device->adapter->adapter_ops->adapter_destroy_unordered_access_view(view);
        wined3d_mutex_unlock();
        wined3d_resource_decref(resource);
    }

    return refcount;
}

void * CDECL wined3d_unordered_access_view_get_parent(const struct wined3d_unordered_access_view *view)
{
    TRACE("view %p.\n", view);

    return view->parent;
}

void wined3d_unordered_access_view_invalidate_location(struct wined3d_unordered_access_view *view,
        uint32_t location)
{
    /* WINESKIN: the GPU writes the buffer object; see struct wined3d_bo. */
    if (view->resource->type == WINED3D_RTYPE_BUFFER && buffer_from_resource(view->resource)->buffer_object)
        buffer_from_resource(view->resource)->buffer_object->cl_mirror_serial = 0;
    wined3d_view_invalidate_location(view->resource, &view->desc, location);
}

/* WINESKIN: a uint clear of a texture stored with alpha though its format has none (R11G11B10_FLOAT stored as
 * RGBA16F, wined3d_texture_gl_alpha_one()) sets each texel to the format's bits. Those floats have a half's
 * five-bit exponent and bias, so each channel is a half exactly, denormals included: its mantissa moved up to
 * the half's ten bits. The halves are uploaded; a kernel writing them as floats would flush the denormals. */
static void wined3d_unordered_access_view_gl_clear_halves(struct wined3d_unordered_access_view_gl *view_gl,
        const struct wined3d_uvec4 *clear_value, struct wined3d_context_gl *context_gl)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct wined3d_texture_gl *texture_gl = wined3d_texture_gl(texture_from_resource(view_gl->v.resource));
    const struct wined3d_format *format = texture_gl->t.resource.format;
    const unsigned int values[3] = {clear_value->x, clear_value->y, clear_value->z};
    const unsigned int sizes[3] = {format->red_size, format->green_size, format->blue_size};
    unsigned int level_count, base_level, layer_count, base_layer, level, layer, i;
    uint16_t texel[4], *data;
    SIZE_T count;

    for (i = 0; i < 3; ++i)
    {
        unsigned int mantissa_bits = sizes[i] - 5, bits = values[i] & ((1u << sizes[i]) - 1);

        texel[i] = ((bits >> mantissa_bits) << 10) | ((bits & ((1u << mantissa_bits) - 1)) << (10 - mantissa_bits));
    }
    texel[3] = 0x3c00; /* 1.0 */

    level_count = view_gl->v.desc.u.texture.level_count;
    base_level = view_gl->v.desc.u.texture.level_idx;
    layer_count = view_gl->v.desc.u.texture.layer_count;
    base_layer = view_gl->v.desc.u.texture.layer_idx;
    wined3d_context_gl_bind_bo(context_gl, GL_PIXEL_UNPACK_BUFFER, 0);
    wined3d_texture_gl_bind_and_dirtify(texture_gl, context_gl, FALSE);
    for (level = base_level; level < base_level + level_count; ++level)
    {
        unsigned int width = wined3d_texture_get_level_width(&texture_gl->t, level);
        unsigned int height = wined3d_texture_get_level_height(&texture_gl->t, level);
        unsigned int depth = wined3d_texture_get_level_depth(&texture_gl->t, level);
        unsigned int first = base_layer, layers = layer_count;

        if (texture_gl->target == GL_TEXTURE_3D)
        {
            first = min(base_layer, depth);
            layers = min(layer_count, depth - first);
        }
        count = (SIZE_T)width * height * (texture_gl->target == GL_TEXTURE_3D ? layers : 1);
        if (!(data = malloc(count * sizeof(texel))))
            return;
        for (i = 0; i < count; ++i)
            memcpy(&data[i * 4], texel, sizeof(texel));
        for (layer = 0; layer < (texture_gl->target == GL_TEXTURE_3D ? 1 : layers); ++layer)
        {
            unsigned int sub_resource_idx = texture_gl->target == GL_TEXTURE_3D ? level
                    : (first + layer) * texture_gl->t.level_count + level;

            /* A clear of part of a 3D level keeps the rest of it. */
            if (texture_gl->target == GL_TEXTURE_3D && layers != depth)
                wined3d_texture_load_location(&texture_gl->t, sub_resource_idx, &context_gl->c, WINED3D_LOCATION_TEXTURE_RGB);
            else
                wined3d_texture_prepare_location(&texture_gl->t, sub_resource_idx, &context_gl->c, WINED3D_LOCATION_TEXTURE_RGB);
            wined3d_texture_gl_bind_and_dirtify(texture_gl, context_gl, FALSE);
            switch (texture_gl->target)
            {
                case GL_TEXTURE_1D:
                    gl_info->gl_ops.gl.p_glTexSubImage1D(GL_TEXTURE_1D, level, 0, width, GL_RGBA, GL_HALF_FLOAT, data);
                    break;
                case GL_TEXTURE_1D_ARRAY:
                    gl_info->gl_ops.gl.p_glTexSubImage2D(GL_TEXTURE_1D_ARRAY, level, 0, first + layer, width, 1,
                            GL_RGBA, GL_HALF_FLOAT, data);
                    break;
                case GL_TEXTURE_2D_ARRAY:
                    GL_EXTCALL(glTexSubImage3D(GL_TEXTURE_2D_ARRAY, level, 0, 0, first + layer, width, height, 1,
                            GL_RGBA, GL_HALF_FLOAT, data));
                    break;
                case GL_TEXTURE_3D:
                    GL_EXTCALL(glTexSubImage3D(GL_TEXTURE_3D, level, 0, 0, first, width, height, layers,
                            GL_RGBA, GL_HALF_FLOAT, data));
                    break;
                case GL_TEXTURE_CUBE_MAP:
                    gl_info->gl_ops.gl.p_glTexSubImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + (first + layer) % 6, level,
                            0, 0, width, height, GL_RGBA, GL_HALF_FLOAT, data);
                    break;
                default:
                    gl_info->gl_ops.gl.p_glTexSubImage2D(texture_gl->target, level, 0, 0, width, height,
                            GL_RGBA, GL_HALF_FLOAT, data);
                    break;
            }
            wined3d_texture_validate_location(&texture_gl->t, sub_resource_idx, WINED3D_LOCATION_TEXTURE_RGB);
            wined3d_texture_invalidate_location(&texture_gl->t, sub_resource_idx, ~WINED3D_LOCATION_TEXTURE_RGB);
        }
        free(data);
    }
    checkGLcall("clear by halves");
}

void wined3d_unordered_access_view_gl_clear(struct wined3d_unordered_access_view_gl *view_gl,
        const struct wined3d_uvec4 *clear_value, struct wined3d_context_gl *context_gl, bool fp)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    const struct wined3d_format_gl *format_gl;
    struct wined3d_resource *resource;
    struct wined3d_buffer *buffer;
    struct wined3d_bo_gl *bo_gl;
    unsigned int offset, size;

    resource = view_gl->v.resource;
    /* WINESKIN: see wined3d_unordered_access_view_gl_clear_halves() */
    if (resource->type != WINED3D_RTYPE_BUFFER && !fp && !gl_info->supported[ARB_CLEAR_TEXTURE]
            && wined3d_texture_gl_alpha_one(texture_from_resource(resource)))
    {
        wined3d_cl_flush_batch(context_gl->c.device);
        wined3d_unordered_access_view_gl_clear_halves(view_gl, clear_value, context_gl);
        return;
    }
    /* WINESKIN: without ARB_clear_texture and ARB_clear_buffer_object
     * (macOS) the view is cleared on OpenCL (cl_compute.c). */
    if (!gl_info->supported[resource->type == WINED3D_RTYPE_BUFFER ? ARB_CLEAR_BUFFER_OBJECT : ARB_CLEAR_TEXTURE]
            && wined3d_cl_clear_uav(view_gl, clear_value, context_gl, fp))
        return;
    if (resource->type != WINED3D_RTYPE_BUFFER)
    {
        unsigned int layer_count, level_count, base_level, base_layer;
        unsigned int sub_resource_idx, width, height, depth, i, j;
        struct wined3d_texture_gl *texture_gl;
        const void *data = clear_value;
        GLenum gl_format, gl_type;
        uint32_t packed;

        if (!gl_info->supported[ARB_CLEAR_TEXTURE])
        {
            FIXME("OpenGL implementation does not support ARB_clear_texture.\n");
            return;
        }

        format_gl = wined3d_format_gl(resource->format);
        texture_gl = wined3d_texture_gl(texture_from_resource(resource));
        level_count = view_gl->v.desc.u.texture.level_count;
        base_level = view_gl->v.desc.u.texture.level_idx;

        if (resource->type == WINED3D_RTYPE_TEXTURE_3D)
        {
            layer_count = 1;
            base_layer = 0;
        }
        else
        {
            layer_count = view_gl->v.desc.u.texture.layer_count;
            base_layer = view_gl->v.desc.u.texture.layer_idx;
        }

        if (format_gl->f.byte_count <= 4 && !fp)
        {
            gl_format = format_gl->format;
            gl_type = format_gl->type;
            packed = wined3d_format_pack(&format_gl->f, clear_value);
            data = &packed;
        }
        else if (resource->format_attrs & WINED3D_FORMAT_ATTR_INTEGER)
        {
            gl_format = GL_RGBA_INTEGER;
            gl_type = GL_UNSIGNED_INT;
        }
        else
        {
            gl_format = GL_RGBA;
            gl_type = GL_FLOAT;
        }

        for (i = 0; i < layer_count; ++i)
        {
            for (j = 0; j < level_count; ++j)
            {
                sub_resource_idx = (base_layer + i) * texture_gl->t.level_count + base_level + j;
                wined3d_texture_prepare_location(&texture_gl->t, sub_resource_idx,
                        &context_gl->c, WINED3D_LOCATION_TEXTURE_RGB);

                width = wined3d_texture_get_level_width(&texture_gl->t, base_level + j);
                height = wined3d_texture_get_level_height(&texture_gl->t, base_level + j);
                depth = wined3d_texture_get_level_depth(&texture_gl->t, base_level + j);

                switch (texture_gl->target)
                {
                    case GL_TEXTURE_1D_ARRAY:
                        GL_EXTCALL(glClearTexSubImage(texture_gl->texture_rgb.name, base_level + j,
                                0, base_layer + i, 0, width, 1, 1, gl_format, gl_type, data));
                        break;

                    case GL_TEXTURE_2D_ARRAY:
                    case GL_TEXTURE_2D_MULTISAMPLE_ARRAY:
                    case GL_TEXTURE_CUBE_MAP:
                    case GL_TEXTURE_CUBE_MAP_ARRAY:
                        GL_EXTCALL(glClearTexSubImage(texture_gl->texture_rgb.name, base_level + j,
                                0, 0, base_layer + i, width, height, 1, gl_format, gl_type, data));
                        break;

                    default:
                        GL_EXTCALL(glClearTexSubImage(texture_gl->texture_rgb.name, base_level + j,
                                0, 0, 0, width, height, depth, gl_format, gl_type, data));
                        break;
                }

                wined3d_texture_validate_location(&texture_gl->t, sub_resource_idx, WINED3D_LOCATION_TEXTURE_RGB);
                wined3d_texture_invalidate_location(&texture_gl->t, sub_resource_idx, ~WINED3D_LOCATION_TEXTURE_RGB);
            }
        }

        return;
    }

    if (!gl_info->supported[ARB_CLEAR_BUFFER_OBJECT])
    {
        FIXME("OpenGL implementation does not support ARB_clear_buffer_object.\n");
        return;
    }

    format_gl = wined3d_format_gl(view_gl->v.format);
    if (format_gl->f.id != WINED3DFMT_R32_UINT && format_gl->f.id != WINED3DFMT_R32_SINT
            && format_gl->f.id != WINED3DFMT_R32G32B32A32_UINT
            && format_gl->f.id != WINED3DFMT_R32G32B32A32_SINT)
    {
        FIXME("Not implemented for format %s.\n", debug_d3dformat(format_gl->f.id));
        return;
    }

    if (fp)
    {
        FIXME("Floating-point buffer clears not implemented.\n");
        return;
    }

    buffer = buffer_from_resource(resource);
    get_buffer_view_range(buffer, &view_gl->v.desc, &format_gl->f, &offset, &size);

    if (!offset && size == buffer->resource.size)
    {
        wined3d_buffer_prepare_location(buffer, &context_gl->c, WINED3D_LOCATION_BUFFER);
    }
    else
    {
        wined3d_buffer_acquire_bo_for_write(buffer, &context_gl->c);
        wined3d_buffer_load_location(buffer, &context_gl->c, WINED3D_LOCATION_BUFFER);
    }
    wined3d_unordered_access_view_invalidate_location(&view_gl->v, ~WINED3D_LOCATION_BUFFER);

    bo_gl = wined3d_bo_gl(buffer->buffer_object);
    wined3d_context_gl_bind_bo(context_gl, bo_gl->binding, bo_gl->id);
    GL_EXTCALL(glClearBufferSubData(bo_gl->binding, format_gl->internal,
            bo_gl->b.buffer_offset + offset, size, format_gl->format, format_gl->type, clear_value));
    wined3d_context_gl_reference_bo(context_gl, bo_gl);
    checkGLcall("clear unordered access view");
}

void wined3d_unordered_access_view_set_counter(struct wined3d_unordered_access_view *view,
        unsigned int value)
{
    struct wined3d_bo_address dst, src;
    struct wined3d_context *context;
    struct wined3d_range range;

    if (!view->counter_bo)
        return;

    context = context_acquire(view->resource->device, NULL, 0);

    src.buffer_object = 0;
    src.addr = (void *)&value;

    dst.buffer_object = view->counter_bo;
    dst.addr = NULL;

    range.offset = 0;
    range.size = sizeof(value);
    wined3d_context_copy_bo_address(context, &dst, &src, 1, &range, WINED3D_MAP_WRITE | WINED3D_MAP_DISCARD);

    context_release(context);
}

void wined3d_unordered_access_view_copy_counter(struct wined3d_unordered_access_view *view,
        struct wined3d_buffer *buffer, unsigned int offset, struct wined3d_context *context)
{
    struct wined3d_const_bo_address src;

    if (!view->counter_bo)
        return;

    src.buffer_object = view->counter_bo;
    src.addr = NULL;

    wined3d_buffer_copy_bo_address(buffer, context, offset, &src, sizeof(uint32_t));
}

void wined3d_unordered_access_view_gl_update(struct wined3d_unordered_access_view_gl *uav_gl,
        struct wined3d_context_gl *context_gl)
{
    struct wined3d_buffer *buffer = buffer_from_resource(uav_gl->v.resource);

    assert(!uav_gl->bo_user.valid);
    create_buffer_view(&uav_gl->gl_view, &context_gl->c, &uav_gl->v.desc, buffer, uav_gl->v.format);
    uav_gl->bo_user.valid = true;
    list_add_head(&buffer->buffer_object->users, &uav_gl->bo_user.entry);
}

static void wined3d_unordered_access_view_gl_cs_init(void *object)
{
    struct wined3d_unordered_access_view_gl *view_gl = object;
    struct wined3d_resource *resource = view_gl->v.resource;
    struct wined3d_view_desc *desc = &view_gl->v.desc;
    const struct wined3d_gl_info *gl_info;

    TRACE("view_gl %p.\n", view_gl);

    gl_info = &wined3d_adapter_gl(resource->device->adapter)->gl_info;

    if (resource->type != WINED3D_RTYPE_BUFFER) /* WINESKIN */
        wined3d_texture_gl_follow_view_format(wined3d_texture_gl(texture_from_resource(resource)), view_gl->v.format);

    /* WINESKIN: without ARB_shader_image_load_store (macOS) only compute
     * shaders on OpenCL (cl_compute.c) read or write an unordered access view:
     * they use the resource's own GL objects, and a buffer view's counter. */
    if (!gl_info->supported[ARB_SHADER_IMAGE_LOAD_STORE])
    {
        if (resource->type == WINED3D_RTYPE_BUFFER
                && (desc->flags & (WINED3D_VIEW_BUFFER_COUNTER | WINED3D_VIEW_BUFFER_APPEND)))
        {
            struct wined3d_device_gl *device_gl = wined3d_device_gl(resource->device);
            struct wined3d_context_gl *context_gl;
            struct wined3d_bo_gl *bo = &view_gl->counter_bo;

            context_gl = wined3d_context_gl(context_acquire(&device_gl->d, NULL, 0));
            view_gl->v.counter_bo = &bo->b;
            wined3d_device_gl_create_bo(device_gl, context_gl, sizeof(uint32_t), GL_ARRAY_BUFFER,
                    GL_STATIC_DRAW, true, GL_MAP_READ_BIT | GL_MAP_WRITE_BIT | GL_CLIENT_STORAGE_BIT, bo);
            wined3d_unordered_access_view_set_counter(&view_gl->v, 0);
            context_release(&context_gl->c);
        }
        return;
    }

    if (resource->type == WINED3D_RTYPE_BUFFER)
    {
        struct wined3d_device_gl *device_gl = wined3d_device_gl(resource->device);
        struct wined3d_buffer *buffer = buffer_from_resource(resource);
        struct wined3d_context_gl *context_gl;

        context_gl = wined3d_context_gl(context_acquire(&device_gl->d, NULL, 0));
        create_buffer_view(&view_gl->gl_view, &context_gl->c, desc, buffer, view_gl->v.format);
        view_gl->bo_user.valid = true;
        list_add_head(&buffer->buffer_object->users, &view_gl->bo_user.entry);
        if (desc->flags & (WINED3D_VIEW_BUFFER_COUNTER | WINED3D_VIEW_BUFFER_APPEND))
        {
            struct wined3d_bo_gl *bo = &view_gl->counter_bo;

            view_gl->v.counter_bo = &bo->b;
            wined3d_device_gl_create_bo(device_gl, context_gl, sizeof(uint32_t), GL_ATOMIC_COUNTER_BUFFER,
                    GL_STATIC_DRAW, true, GL_MAP_READ_BIT | GL_MAP_WRITE_BIT | GL_CLIENT_STORAGE_BIT, bo);
            wined3d_unordered_access_view_set_counter(&view_gl->v, 0);
        }
        context_release(&context_gl->c);
    }
    else
    {
        struct wined3d_texture_gl *texture_gl = wined3d_texture_gl(texture_from_resource(resource));
        unsigned int depth_or_layer_count;

        if (resource->type == WINED3D_RTYPE_TEXTURE_3D)
            depth_or_layer_count = wined3d_texture_get_level_depth(&texture_gl->t, desc->u.texture.level_idx);
        else
            depth_or_layer_count = texture_gl->t.layer_count;

        if (desc->u.texture.layer_idx || desc->u.texture.layer_count != depth_or_layer_count)
        {
            create_texture_view(&view_gl->gl_view, get_texture_view_target(gl_info, desc, texture_gl),
                    desc, texture_gl, view_gl->v.format, true);
        }
    }
}

static HRESULT wined3d_unordered_access_view_init(struct wined3d_unordered_access_view *view,
        const struct wined3d_view_desc *desc, struct wined3d_resource *resource,
        void *parent, const struct wined3d_parent_ops *parent_ops)
{
    view->refcount = 1;
    view->parent = parent;
    view->parent_ops = parent_ops;

    if (!(resource->bind_flags & WINED3D_BIND_UNORDERED_ACCESS))
        return E_INVALIDARG;
    if (!(view->format = validate_resource_view(desc, resource, TRUE, FALSE)))
        return E_INVALIDARG;
    view->desc = *desc;

    wined3d_resource_incref(view->resource = resource);

    return WINED3D_OK;
}

HRESULT wined3d_unordered_access_view_gl_init(struct wined3d_unordered_access_view_gl *view_gl,
        const struct wined3d_view_desc *desc, struct wined3d_resource *resource,
        void *parent, const struct wined3d_parent_ops *parent_ops)
{
    HRESULT hr;

    TRACE("view_gl %p, desc %s, resource %p, parent %p, parent_ops %p.\n",
            view_gl, wined3d_debug_view_desc(desc, resource), resource, parent, parent_ops);

    if (FAILED(hr = wined3d_unordered_access_view_init(&view_gl->v, desc, resource, parent, parent_ops)))
        return hr;

    list_init(&view_gl->bo_user.entry);
    wined3d_cs_init_object(resource->device->cs, wined3d_unordered_access_view_gl_cs_init, view_gl);

    return hr;
}

static int compile_hlsl_cs(const struct vkd3d_shader_code *hlsl, struct vkd3d_shader_code *dxbc)
{
    struct vkd3d_shader_hlsl_source_info hlsl_info;
    struct vkd3d_shader_compile_info info;

    static const struct vkd3d_shader_compile_option options[] =
    {
        {VKD3D_SHADER_COMPILE_OPTION_API_VERSION, VKD3D_SHADER_API_VERSION_1_12},
    };

    info.type = VKD3D_SHADER_STRUCTURE_TYPE_COMPILE_INFO;
    info.next = &hlsl_info;
    info.source = *hlsl;
    info.source_type = VKD3D_SHADER_SOURCE_HLSL;
    info.target_type = VKD3D_SHADER_TARGET_DXBC_TPF;
    info.options = options;
    info.option_count = ARRAY_SIZE(options);
    info.log_level = VKD3D_SHADER_LOG_NONE;
    info.source_name = NULL;

    hlsl_info.type = VKD3D_SHADER_STRUCTURE_TYPE_HLSL_SOURCE_INFO;
    hlsl_info.next = NULL;
    hlsl_info.entry_point = "main";
    hlsl_info.secondary_code.code = NULL;
    hlsl_info.secondary_code.size = 0;
    hlsl_info.profile = "cs_5_0";

    return vkd3d_shader_compile(&info, dxbc, NULL);
}

struct wined3d_uav_clear_constants_vk
{
    VkClearColorValue color;
    VkOffset2D offset;
    VkExtent2D extent;
};

static VkPipeline create_uav_pipeline(struct wined3d_context_vk *context_vk,
        struct wined3d_pipeline_layout_vk *layout, const char *resource_filename,
        enum wined3d_shader_resource_type resource_type)
{
    VkComputePipelineCreateInfo pipeline_info;
    struct wined3d_shader_desc shader_desc;
    const struct wined3d_vk_info *vk_info;
    struct vkd3d_shader_code code, dxbc;
    struct wined3d_context *context;
    VkShaderModule shader_module;
    VkDevice vk_device;
    void *resource_ptr;
    VkPipeline result;
    HGLOBAL global;
    HMODULE module;
    HRSRC resource;
    VkResult vr;
    int ret;

    vk_info = context_vk->vk_info;
    context = &context_vk->c;

    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (const char *)create_uav_pipeline, &module))
    {
        ERR("Failed to get a reference to the current module, last error %ld.\n", GetLastError());
        return VK_NULL_HANDLE;
    }

    if (!(resource = FindResourceA(module, resource_filename, (const char *)RT_RCDATA)))
    {
        ERR("Failed to retrieve resource, last error %ld.\n", GetLastError());
        return VK_NULL_HANDLE;
    }

    if (!(global = LoadResource(module, resource)))
    {
        ERR("Failed to load resource, last error %ld.\n", GetLastError());
        return VK_NULL_HANDLE;
    }

    if (!(resource_ptr = LockResource(global)))
    {
        ERR("Failed to lock resource.\n");
        FreeResource(resource);
        return VK_NULL_HANDLE;
    }

    code.code = resource_ptr;
    code.size = SizeofResource(module, resource);

    if ((ret = compile_hlsl_cs(&code, &dxbc)) < 0)
    {
        ERR("Failed to compile shader, ret %d.\n", ret);
        FreeResource(resource);
        return VK_NULL_HANDLE;
    }

    if (FreeResource(resource))
        ERR("Failed to free resource.\n");

    shader_desc.byte_code = dxbc.code;
    shader_desc.byte_code_size = dxbc.size;

    shader_module = (VkShaderModule)context->device->adapter->shader_backend->shader_compile(context, &shader_desc,
            WINED3D_SHADER_TYPE_COMPUTE);
    if (shader_module == VK_NULL_HANDLE)
    {
        ERR("Failed to create shader.\n");
        vkd3d_shader_free_shader_code(&dxbc);
        return VK_NULL_HANDLE;
    }

    vkd3d_shader_free_shader_code(&dxbc);

    pipeline_info.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    pipeline_info.pNext = NULL;
    pipeline_info.flags = 0;
    pipeline_info.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    pipeline_info.stage.pNext = NULL;
    pipeline_info.stage.flags = 0;
    pipeline_info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    pipeline_info.stage.pName = "main";
    pipeline_info.stage.pSpecializationInfo = NULL;
    pipeline_info.stage.module = shader_module;
    pipeline_info.layout = layout->vk_pipeline_layout;
    pipeline_info.basePipelineHandle = VK_NULL_HANDLE;
    pipeline_info.basePipelineIndex = -1;

    vk_device = wined3d_device_vk(context->device)->vk_device;

    if ((vr = VK_CALL(vkCreateComputePipelines(vk_device, VK_NULL_HANDLE, 1, &pipeline_info, NULL, &result))) < 0)
    {
        ERR("Failed to create Vulkan compute pipeline, vr %s.\n", wined3d_debug_vkresult(vr));
        return VK_NULL_HANDLE;
    }

    VK_CALL(vkDestroyShaderModule(vk_device, shader_module, NULL));
    return result;
}

void wined3d_device_vk_uav_clear_state_init(struct wined3d_device_vk *device_vk)
{
    struct wined3d_uav_clear_state_vk *state = &device_vk->uav_clear_state;
    struct wined3d_context_vk *context_vk = &device_vk->context_vk;
    VkDescriptorSetLayoutBinding vk_set_bindings[2];

    vk_set_bindings[0].binding = 0;
    vk_set_bindings[0].descriptorCount = 1;
    vk_set_bindings[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    vk_set_bindings[0].pImmutableSamplers = NULL;
    vk_set_bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;

    vk_set_bindings[1].binding = 1;
    vk_set_bindings[1].descriptorCount = 1;
    vk_set_bindings[1].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    vk_set_bindings[1].pImmutableSamplers = NULL;

    vk_set_bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    state->image_layout = wined3d_context_vk_get_pipeline_layout(context_vk, vk_set_bindings, 2);

    vk_set_bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
    state->buffer_layout = wined3d_context_vk_get_pipeline_layout(context_vk, vk_set_bindings, 2);

    state->float_pipelines.buffer = create_uav_pipeline(context_vk, state->buffer_layout,
            "cs_uav_clear_buffer_float_code.hlsl", WINED3D_SHADER_RESOURCE_BUFFER);
    state->uint_pipelines.buffer = create_uav_pipeline(context_vk, state->buffer_layout,
            "cs_uav_clear_buffer_uint_code.hlsl", WINED3D_SHADER_RESOURCE_BUFFER);
    state->float_pipelines.image_1d = create_uav_pipeline(context_vk, state->image_layout,
            "cs_uav_clear_1d_float_code.hlsl", WINED3D_SHADER_RESOURCE_TEXTURE_1D);
    state->uint_pipelines.image_1d = create_uav_pipeline(context_vk, state->image_layout,
            "cs_uav_clear_1d_uint_code.hlsl", WINED3D_SHADER_RESOURCE_TEXTURE_1D);
    state->float_pipelines.image_1d_array = create_uav_pipeline(context_vk, state->image_layout,
            "cs_uav_clear_1d_array_float_code.hlsl", WINED3D_SHADER_RESOURCE_TEXTURE_1DARRAY);
    state->uint_pipelines.image_1d_array = create_uav_pipeline(context_vk, state->image_layout,
            "cs_uav_clear_1d_array_uint_code.hlsl", WINED3D_SHADER_RESOURCE_TEXTURE_1DARRAY);
    state->float_pipelines.image_2d = create_uav_pipeline(context_vk, state->image_layout,
            "cs_uav_clear_2d_float_code.hlsl", WINED3D_SHADER_RESOURCE_TEXTURE_2D);
    state->uint_pipelines.image_2d = create_uav_pipeline(context_vk, state->image_layout,
            "cs_uav_clear_2d_uint_code.hlsl", WINED3D_SHADER_RESOURCE_TEXTURE_2D);
    state->float_pipelines.image_2d_array = create_uav_pipeline(context_vk, state->image_layout,
            "cs_uav_clear_2d_array_float_code.hlsl", WINED3D_SHADER_RESOURCE_TEXTURE_2DARRAY);
    state->uint_pipelines.image_2d_array = create_uav_pipeline(context_vk, state->image_layout,
            "cs_uav_clear_2d_array_uint_code.hlsl", WINED3D_SHADER_RESOURCE_TEXTURE_2DARRAY);
    state->float_pipelines.image_3d = create_uav_pipeline(context_vk, state->image_layout,
            "cs_uav_clear_3d_float_code.hlsl", WINED3D_SHADER_RESOURCE_TEXTURE_3D);
    state->uint_pipelines.image_3d = create_uav_pipeline(context_vk, state->image_layout,
            "cs_uav_clear_3d_uint_code.hlsl", WINED3D_SHADER_RESOURCE_TEXTURE_3D);

    state->buffer_group_size.x = 128;
    state->buffer_group_size.y = 1;
    state->buffer_group_size.z = 1;
    state->image_1d_group_size.x = 64;
    state->image_1d_group_size.y = 1;
    state->image_1d_group_size.z = 1;
    state->image_1d_array_group_size.x = 64;
    state->image_1d_array_group_size.y = 1;
    state->image_1d_array_group_size.z = 1;
    state->image_2d_group_size.x = 8;
    state->image_2d_group_size.y = 8;
    state->image_2d_group_size.z = 1;
    state->image_2d_array_group_size.x = 8;
    state->image_2d_array_group_size.y = 8;
    state->image_2d_array_group_size.z = 1;
    state->image_3d_group_size.x = 8;
    state->image_3d_group_size.y = 8;
    state->image_3d_group_size.z = 1;
}

void wined3d_device_vk_uav_clear_state_cleanup(struct wined3d_device_vk *device_vk)
{
    struct wined3d_uav_clear_state_vk *state = &device_vk->uav_clear_state;
    const struct wined3d_vk_info *vk_info = &device_vk->vk_info;

    VK_CALL(vkDestroyPipeline(device_vk->vk_device, state->float_pipelines.buffer, NULL));
    VK_CALL(vkDestroyPipeline(device_vk->vk_device, state->float_pipelines.image_1d, NULL));
    VK_CALL(vkDestroyPipeline(device_vk->vk_device, state->float_pipelines.image_1d_array, NULL));
    VK_CALL(vkDestroyPipeline(device_vk->vk_device, state->float_pipelines.image_2d, NULL));
    VK_CALL(vkDestroyPipeline(device_vk->vk_device, state->float_pipelines.image_2d_array, NULL));
    VK_CALL(vkDestroyPipeline(device_vk->vk_device, state->float_pipelines.image_3d, NULL));

    VK_CALL(vkDestroyPipeline(device_vk->vk_device, state->uint_pipelines.buffer, NULL));
    VK_CALL(vkDestroyPipeline(device_vk->vk_device, state->uint_pipelines.image_1d, NULL));
    VK_CALL(vkDestroyPipeline(device_vk->vk_device, state->uint_pipelines.image_1d_array, NULL));
    VK_CALL(vkDestroyPipeline(device_vk->vk_device, state->uint_pipelines.image_2d, NULL));
    VK_CALL(vkDestroyPipeline(device_vk->vk_device, state->uint_pipelines.image_2d_array, NULL));
    VK_CALL(vkDestroyPipeline(device_vk->vk_device, state->uint_pipelines.image_3d, NULL));
}

void wined3d_unordered_access_view_vk_clear(struct wined3d_unordered_access_view_vk *view_vk,
        const struct wined3d_uvec4 *clear_value, struct wined3d_context_vk *context_vk, bool fp)
{
    struct wined3d_bo_address cb_source_address, cb_destination_address;
    const struct wined3d_format *view_format = view_vk->v.format;
    struct wined3d_view_desc *view_desc = &view_vk->v.desc;
    struct wined3d_uav_clear_constants_vk constants = {0};
    struct wined3d_device *device = context_vk->c.device;
    struct wined3d_shader_thread_group_size group_count;
    enum wined3d_format_id format_id = view_format->id;
    struct wined3d_uav_clear_pipelines_vk *pipelines;
    struct wined3d_texture_vk *texture_vk = NULL;
    struct wined3d_pipeline_layout_vk *layout;
    struct wined3d_uav_clear_state_vk *state;
    const struct wined3d_vk_info *vk_info;
    VkDescriptorImageInfo vk_image_info;
    struct wined3d_device_vk *device_vk;
    VkDescriptorBufferInfo buffer_info;
    struct wined3d_resource *resource;
    VkCommandBuffer vk_command_buffer;
    struct wined3d_bo_vk constants_bo;
    VkWriteDescriptorSet vk_writes[2];
    VkBufferView vk_buffer_view;
    struct wined3d_range range;
    VkMemoryBarrier vk_barrier;
    VkPipeline vk_pipeline;
    bool is_array;

    device_vk = wined3d_device_vk(device);
    state = &device_vk->uav_clear_state;
    pipelines = fp ? &state->float_pipelines : &state->uint_pipelines;

    resource = view_vk->v.resource;
    is_array = view_desc->flags & WINED3D_VIEW_TEXTURE_ARRAY;

    switch (resource->type)
    {
        case WINED3D_RTYPE_BUFFER:
            vk_pipeline = pipelines->buffer;
            group_count = state->buffer_group_size;
            break;
        case WINED3D_RTYPE_TEXTURE_1D:
            if (is_array)
            {
                vk_pipeline = pipelines->image_1d_array;
                group_count = state->image_1d_array_group_size;
            }
            else
            {
                vk_pipeline = pipelines->image_1d;
                group_count = state->image_1d_group_size;
            }
            break;
        case WINED3D_RTYPE_TEXTURE_2D:
            if (is_array)
            {
                vk_pipeline = pipelines->image_2d_array;
                group_count = state->image_2d_array_group_size;
            }
            else
            {
                vk_pipeline = pipelines->image_2d;
                group_count = state->image_2d_group_size;
            }
            break;
        case WINED3D_RTYPE_TEXTURE_3D:
            vk_pipeline = pipelines->image_3d;
            group_count = state->image_3d_group_size;
            break;

        default:
            ERR("Unhandled resource type %s.\n", debug_d3dresourcetype(resource->type));
            return;
    }

    if (vk_pipeline == VK_NULL_HANDLE)
    {
        ERR("Pipeline was not correctly initialized.\n");
        return;
    }

    vk_writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    vk_writes[0].pNext = NULL;
    vk_writes[0].dstBinding = 1;
    vk_writes[0].dstArrayElement = 0;
    vk_writes[0].descriptorCount = 1;
    vk_writes[0].pTexelBufferView = &vk_buffer_view;
    vk_writes[0].pImageInfo = &vk_image_info;

    if (resource->type == WINED3D_RTYPE_BUFFER)
    {
        struct wined3d_buffer *buffer = buffer_from_resource(resource);
        unsigned int offset, size;

        layout = state->buffer_layout;
        vk_writes[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;

        if (buffer->structure_byte_stride)
            constants.extent.width = view_desc->u.buffer.count * buffer->structure_byte_stride / 4;
        else
            constants.extent.width = view_desc->u.buffer.count;
        constants.extent.height = 1;

        get_buffer_view_range(buffer, view_desc, view_format, &offset, &size);
        if (!offset && size == buffer->resource.size)
        {
            wined3d_buffer_prepare_location(buffer, &context_vk->c, WINED3D_LOCATION_BUFFER);
        }
        else
        {
            wined3d_buffer_acquire_bo_for_write(buffer, &context_vk->c);
            wined3d_buffer_load_location(buffer, &context_vk->c, WINED3D_LOCATION_BUFFER);
        }
        wined3d_buffer_validate_location(buffer, WINED3D_LOCATION_BUFFER);
        wined3d_buffer_invalidate_location(buffer, ~WINED3D_LOCATION_BUFFER);
    }
    else
    {
        unsigned int layer_count, level_count, base_level, base_layer, i, j;

        texture_vk = wined3d_texture_vk(wined3d_texture_from_resource(resource));

        layout = state->image_layout;
        vk_writes[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;

        level_count = view_desc->u.texture.level_count;
        base_level = view_desc->u.texture.level_idx;
        if (resource->type == WINED3D_RTYPE_TEXTURE_3D)
        {
            layer_count = 1;
            base_layer = 0;
        }
        else
        {
            layer_count = view_desc->u.texture.layer_count;
            base_layer = view_desc->u.texture.layer_idx;
        }

        constants.extent.width  = wined3d_texture_get_level_width(&texture_vk->t, base_level);
        constants.extent.height = wined3d_texture_get_level_height(&texture_vk->t, base_level);
        group_count.z = (view_desc->u.texture.layer_count + group_count.z - 1) / group_count.z;

        for (i = 0; i < layer_count; ++i)
        {
            for (j = 0; j < level_count; ++j)
            {
                unsigned int sub_resource_idx = (base_layer + i) * texture_vk->t.level_count + base_level + j;

                wined3d_texture_prepare_location(&texture_vk->t, sub_resource_idx,
                        &context_vk->c, WINED3D_LOCATION_TEXTURE_RGB);
                wined3d_texture_validate_location(&texture_vk->t, sub_resource_idx, WINED3D_LOCATION_TEXTURE_RGB);
                wined3d_texture_invalidate_location(&texture_vk->t, sub_resource_idx, ~WINED3D_LOCATION_TEXTURE_RGB);
            }
        }
    }

    group_count.x = (constants.extent.width  + group_count.x - 1) / group_count.x;
    group_count.y = (constants.extent.height + group_count.y - 1) / group_count.y;

    constants.color.uint32[0] = clear_value->x;
    constants.color.uint32[1] = clear_value->y;
    constants.color.uint32[2] = clear_value->z;
    constants.color.uint32[3] = clear_value->w;

    if (!fp)
    {
        /* Make sure values are truncated, not saturated to some maximum value. */
        constants.color.uint32[0] &= wined3d_mask_from_size(view_format->red_size);
        constants.color.uint32[1] &= wined3d_mask_from_size(view_format->green_size);
        constants.color.uint32[2] &= wined3d_mask_from_size(view_format->blue_size);
        constants.color.uint32[3] &= wined3d_mask_from_size(view_format->alpha_size);

        if (view_format->id == WINED3DFMT_R11G11B10_FLOAT)
        {
            constants.color.uint32[0] |= constants.color.uint32[1] << 11;
            constants.color.uint32[0] |= constants.color.uint32[2] << 22;
            format_id = WINED3DFMT_R32_UINT;
        }
        else
        {
            format_id = wined3d_get_typed_format_id(context_vk->c.device->adapter, view_format,
                    WINED3D_CHANNEL_TYPE_UINT);
        }
    }

    if (format_id == WINED3DFMT_UNKNOWN)
    {
        ERR("Unsupported format %s.\n", debug_d3dformat(view_format->id));
        return;
    }

    if (resource->type == WINED3D_RTYPE_BUFFER)
    {
        if (format_id == view_format->id)
            vk_buffer_view = view_vk->view_vk.u.vk_buffer_view;
        else
        {
            vk_buffer_view = wined3d_view_vk_create_vk_buffer_view(context_vk, view_desc,
                    wined3d_buffer_vk(buffer_from_resource(resource)), wined3d_format_vk(
                        wined3d_get_format(context_vk->c.device->adapter, format_id, WINED3D_BIND_UNORDERED_ACCESS)));
            if (vk_buffer_view == VK_NULL_HANDLE)
                return;
        }
    }
    else
    {
        if (format_id == view_format->id)
        {
            vk_image_info = view_vk->view_vk.u.vk_image_info;
            if (!vk_image_info.imageView)
            {
                const VkDescriptorImageInfo *default_info;
                if (!(default_info = wined3d_texture_vk_get_default_image_info(texture_vk, context_vk)))
                    return;
                vk_image_info = *default_info;
            }
        }
        else
        {
            vk_image_info.sampler = VK_NULL_HANDLE;
            vk_image_info.imageLayout = texture_vk->layout;
            vk_image_info.imageView = wined3d_view_vk_create_vk_image_view(context_vk, view_desc, texture_vk,
                    wined3d_format_vk(wined3d_get_format(context_vk->c.device->adapter, format_id,
                        WINED3D_BIND_UNORDERED_ACCESS)),
                    COLOR_FIXUP_IDENTITY, false, VK_IMAGE_USAGE_STORAGE_BIT);

            if (vk_image_info.imageView == VK_NULL_HANDLE)
                return;
        }
    }

    vk_writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    vk_writes[1].pNext = NULL;
    vk_writes[1].dstBinding = 0;
    vk_writes[1].dstArrayElement = 0;
    vk_writes[1].descriptorCount = 1;
    vk_writes[1].pImageInfo = NULL;
    vk_writes[1].pTexelBufferView = NULL;
    vk_writes[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    vk_writes[1].pBufferInfo = &buffer_info;

    if (!wined3d_context_vk_create_bo(context_vk, sizeof(constants), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, &constants_bo))
    {
        ERR("Failed to create constants BO.\n");
        goto out;
    }

    cb_source_address.buffer_object = NULL;
    cb_source_address.addr = (BYTE *)&constants;
    cb_destination_address.buffer_object = &constants_bo.b;
    cb_destination_address.addr = 0;

    range.offset = 0;
    range.size = sizeof(constants);
    adapter_vk_copy_bo_address(&context_vk->c, &cb_destination_address,
            &cb_source_address, 1, &range, WINED3D_MAP_WRITE | WINED3D_MAP_DISCARD);

    buffer_info.buffer = constants_bo.vk_buffer;
    buffer_info.range = constants_bo.size;
    buffer_info.offset = constants_bo.b.buffer_offset;

    vk_info = context_vk->vk_info;

    if (!(vk_writes[0].dstSet = wined3d_context_vk_create_vk_descriptor_set(context_vk, layout->vk_set_layout)))
    {
        ERR("Failed to create descriptor set.\n");
        wined3d_context_vk_destroy_bo(context_vk, &constants_bo);
        goto out;
    }

    vk_writes[1].dstSet = vk_writes[0].dstSet;

    VK_CALL(vkUpdateDescriptorSets(device_vk->vk_device, 2, vk_writes, 0, NULL));

    vk_command_buffer = wined3d_context_vk_get_command_buffer(context_vk);
    wined3d_context_vk_end_current_render_pass(context_vk);

    wined3d_context_vk_reference_unordered_access_view(context_vk, view_vk);
    wined3d_context_vk_reference_bo(context_vk, &constants_bo);
    wined3d_context_vk_destroy_bo(context_vk, &constants_bo);

    vk_barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    vk_barrier.pNext = NULL;
    vk_barrier.srcAccessMask = vk_access_mask_from_bind_flags(resource->bind_flags);
    vk_barrier.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;

    VK_CALL(vkCmdPipelineBarrier(vk_command_buffer,
            vk_pipeline_stage_mask_from_bind_flags(resource->bind_flags),
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            0, 1, &vk_barrier, 0, NULL, 0, NULL));
    VK_CALL(vkCmdBindPipeline(vk_command_buffer, VK_PIPELINE_BIND_POINT_COMPUTE, vk_pipeline));
    VK_CALL(vkCmdBindDescriptorSets(vk_command_buffer, VK_PIPELINE_BIND_POINT_COMPUTE,
            layout->vk_pipeline_layout, 0, 1, &vk_writes[0].dstSet, 0, NULL));
    VK_CALL(vkCmdDispatch(vk_command_buffer, group_count.x, group_count.y, group_count.z));

    vk_barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    vk_barrier.dstAccessMask = vk_access_mask_from_bind_flags(resource->bind_flags);

    VK_CALL(vkCmdPipelineBarrier(vk_command_buffer,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            vk_pipeline_stage_mask_from_bind_flags(resource->bind_flags),
            0, 1, &vk_barrier, 0, NULL, 0, NULL));

    context_invalidate_compute_state(&context_vk->c, STATE_COMPUTE_SHADER);

out:
    if (format_id != view_format->id)
    {
        if (resource->type == WINED3D_RTYPE_BUFFER)
            wined3d_context_vk_destroy_vk_buffer_view(context_vk, vk_buffer_view, view_vk->view_vk.command_buffer_id);
        else
            wined3d_context_vk_destroy_vk_image_view(context_vk, vk_image_info.imageView,
                    view_vk->view_vk.command_buffer_id);
    }
}

void wined3d_unordered_access_view_vk_update(struct wined3d_unordered_access_view_vk *uav_vk,
        struct wined3d_context_vk *context_vk)
{
    const struct wined3d_format_vk *view_format_vk = wined3d_format_vk(uav_vk->v.format);
    const struct wined3d_view_desc *desc = &uav_vk->v.desc;
    struct wined3d_resource *resource = uav_vk->v.resource;
    struct wined3d_view_vk *view_vk = &uav_vk->view_vk;
    struct wined3d_buffer_vk *buffer_vk;
    VkBufferView vk_buffer_view;

    assert(!view_vk->bo_user.valid);

    buffer_vk = wined3d_buffer_vk(buffer_from_resource(resource));
    wined3d_context_vk_destroy_vk_buffer_view(context_vk, view_vk->u.vk_buffer_view, view_vk->command_buffer_id);
    if ((vk_buffer_view = wined3d_view_vk_create_vk_buffer_view(context_vk, desc, buffer_vk, view_format_vk)))
    {
        view_vk->u.vk_buffer_view = vk_buffer_view;
        view_vk->bo_user.valid = true;
        list_add_head(&buffer_vk->b.buffer_object->users, &view_vk->bo_user.entry);
    }
}

static void wined3d_unordered_access_view_vk_cs_init(void *object)
{
    struct wined3d_unordered_access_view_vk *uav_vk = object;
    struct wined3d_view_vk *view_vk = &uav_vk->view_vk;
    struct wined3d_view_desc *desc = &uav_vk->v.desc;
    const struct wined3d_format_vk *format_vk;
    const struct wined3d_vk_info *vk_info;
    struct wined3d_texture_vk *texture_vk;
    struct wined3d_context_vk *context_vk;
    struct wined3d_device_vk *device_vk;
    struct wined3d_buffer_vk *buffer_vk;
    VkBufferViewCreateInfo create_info;
    struct wined3d_resource *resource;
    VkBufferView vk_buffer_view;
    uint32_t default_flags = 0;
    VkImageView vk_image_view;
    VkResult vr;

    TRACE("uav_vk %p.\n", uav_vk);

    resource = uav_vk->v.resource;
    device_vk = wined3d_device_vk(resource->device);
    format_vk = wined3d_format_vk(uav_vk->v.format);

    if (resource->type == WINED3D_RTYPE_BUFFER)
    {
        buffer_vk = wined3d_buffer_vk(buffer_from_resource(resource));

        context_vk = wined3d_context_vk(context_acquire(&device_vk->d, NULL, 0));
        vk_info = context_vk->vk_info;

        if ((vk_buffer_view = wined3d_view_vk_create_vk_buffer_view(context_vk, desc, buffer_vk, format_vk)))
        {
            struct wined3d_bo_vk *bo = wined3d_bo_vk(buffer_vk->b.buffer_object);

            TRACE("Created buffer view 0x%s.\n", wine_dbgstr_longlong(vk_buffer_view));

            uav_vk->view_vk.u.vk_buffer_view = vk_buffer_view;
            uav_vk->view_vk.bo_user.valid = true;
            list_add_head(&bo->b.users, &view_vk->bo_user.entry);
        }

        if (desc->flags & (WINED3D_VIEW_BUFFER_COUNTER | WINED3D_VIEW_BUFFER_APPEND))
        {
            if (!wined3d_context_vk_create_bo(context_vk, sizeof(uint32_t), VK_BUFFER_USAGE_TRANSFER_SRC_BIT
                    | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT,
                    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &uav_vk->counter_bo))
            {
                ERR("Failed to create counter bo.\n");
                context_release(&context_vk->c);

                return;
            }

            wined3d_context_vk_end_current_render_pass(context_vk);
            VK_CALL(vkCmdFillBuffer(wined3d_context_vk_get_command_buffer(context_vk),
                    uav_vk->counter_bo.vk_buffer, uav_vk->counter_bo.b.buffer_offset, sizeof(uint32_t), 0));
            wined3d_context_vk_reference_bo(context_vk, &uav_vk->counter_bo);

            create_info.sType = VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO;
            create_info.pNext = NULL;
            create_info.flags = 0;
            create_info.buffer = uav_vk->counter_bo.vk_buffer;
            create_info.format = VK_FORMAT_R32_UINT;
            create_info.offset = uav_vk->counter_bo.b.buffer_offset;
            create_info.range = sizeof(uint32_t);
            if ((vr = VK_CALL(vkCreateBufferView(device_vk->vk_device,
                    &create_info, NULL, &uav_vk->vk_counter_view))) < 0)
            {
                ERR("Failed to create counter buffer view, vr %s.\n", wined3d_debug_vkresult(vr));
            }
            else
            {
                TRACE("Created counter buffer view 0x%s.\n", wine_dbgstr_longlong(uav_vk->vk_counter_view));

                uav_vk->v.counter_bo = &uav_vk->counter_bo.b;
            }
        }

        context_release(&context_vk->c);

        return;
    }

    texture_vk = wined3d_texture_vk(texture_from_resource(resource));

    if (texture_vk->t.layer_count > 1)
        default_flags |= WINED3D_VIEW_TEXTURE_ARRAY;

    if (resource->format->id == format_vk->f.id && desc->flags == default_flags
            && !desc->u.texture.level_idx && desc->u.texture.level_count == texture_vk->t.level_count
            && !desc->u.texture.layer_idx && desc->u.texture.layer_count == texture_vk->t.layer_count
            && !(resource->bind_flags & WINED3D_BIND_DEPTH_STENCIL) && resource->type != WINED3D_RTYPE_TEXTURE_3D)
    {
        TRACE("Creating identity unordered access view.\n");
        return;
    }

    if (texture_vk->t.swapchain && texture_vk->t.swapchain->state.desc.backbuffer_count > 1)
        FIXME("Swapchain unordered access views not supported.\n");

    context_vk = wined3d_context_vk(context_acquire(&device_vk->d, NULL, 0));
    vk_image_view = wined3d_view_vk_create_vk_image_view(context_vk, desc,
            texture_vk, format_vk, format_vk->f.color_fixup, false, VK_IMAGE_USAGE_STORAGE_BIT);
    context_release(&context_vk->c);

    if (!vk_image_view)
        return;

    TRACE("Created image view 0x%s.\n", wine_dbgstr_longlong(vk_image_view));

    view_vk->u.vk_image_info.imageView = vk_image_view;
    view_vk->u.vk_image_info.sampler = VK_NULL_HANDLE;
    view_vk->u.vk_image_info.imageLayout = texture_vk->layout;
}

HRESULT wined3d_unordered_access_view_vk_init(struct wined3d_unordered_access_view_vk *view_vk,
        const struct wined3d_view_desc *desc, struct wined3d_resource *resource,
        void *parent, const struct wined3d_parent_ops *parent_ops)
{
    HRESULT hr;

    TRACE("view_vk %p, desc %s, resource %p, parent %p, parent_ops %p.\n",
            view_vk, wined3d_debug_view_desc(desc, resource), resource, parent, parent_ops);

    if (FAILED(hr = wined3d_unordered_access_view_init(&view_vk->v, desc, resource, parent, parent_ops)))
        return hr;

    list_init(&view_vk->view_vk.bo_user.entry);
    wined3d_cs_init_object(resource->device->cs, wined3d_unordered_access_view_vk_cs_init, view_vk);

    return hr;
}

HRESULT CDECL wined3d_unordered_access_view_create(const struct wined3d_view_desc *desc,
        struct wined3d_resource *resource, void *parent, const struct wined3d_parent_ops *parent_ops,
        struct wined3d_unordered_access_view **view)
{
    const struct wined3d_adapter_ops *adapter_ops;

    TRACE("desc %s, resource %p, parent %p, parent_ops %p, view %p.\n",
            wined3d_debug_view_desc(desc, resource), resource, parent, parent_ops, view);

    adapter_ops = resource->device->adapter->adapter_ops;
    return adapter_ops->adapter_create_unordered_access_view(desc, resource, parent, parent_ops, view);
}

ULONG CDECL wined3d_decoder_output_view_incref(struct wined3d_decoder_output_view *view)
{
    unsigned int refcount;

    if (view->desc.flags & WINED3D_VIEW_FORWARD_REFERENCE)
        return wined3d_texture_incref(view->texture);

    refcount = InterlockedIncrement(&view->refcount);
    TRACE("%p increasing refcount to %u.\n", view, refcount);

    return refcount;
}

void wined3d_decoder_output_view_cleanup(struct wined3d_decoder_output_view *view)
{
    view->parent_ops->wined3d_object_destroyed(view->parent);
}

ULONG CDECL wined3d_decoder_output_view_decref(struct wined3d_decoder_output_view *view)
{
    unsigned int refcount;

    if (view->desc.flags & WINED3D_VIEW_FORWARD_REFERENCE)
        return wined3d_texture_decref(view->texture);

    refcount = InterlockedDecrement(&view->refcount);
    TRACE("%p decreasing refcount to %u.\n", view, refcount);

    if (!refcount)
    {
        struct wined3d_texture *texture = view->texture;

        /* Release the resource after destroying the view.
         * See wined3d_shader_resource_view_decref(). */
        wined3d_mutex_lock();
        texture->resource.device->adapter->adapter_ops->adapter_destroy_video_decoder_output_view(view);
        wined3d_mutex_unlock();
        wined3d_texture_decref(texture);
    }

    return refcount;
}

static HRESULT wined3d_decoder_output_view_init(struct wined3d_decoder_output_view *view,
        const struct wined3d_view_desc *desc, struct wined3d_texture *texture,
        void *parent, const struct wined3d_parent_ops *parent_ops)
{
    view->refcount = 1;
    view->parent = parent;
    view->parent_ops = parent_ops;

    if (!(texture->resource.bind_flags & WINED3D_BIND_DECODER_OUTPUT))
        return E_INVALIDARG;
    /* validate_resource_view() checks that we are creating a view of a plane,
     * which is required for all other types of views.
     * At the same time, the only parameter that Direct3D 11 passes, and
     * therefore the only parameter to validate, is the layer index. */
    if (desc->u.texture.layer_idx >= texture->layer_count)
        return E_INVALIDARG;
    view->desc = *desc;

    /* If WINED3D_VIEW_FORWARD_REFERENCE, the view shouldn't take a reference
     * to the resource. However, the reference to the view returned by this
     * function should translate to a resource reference, so we increment the
     * resource's reference count anyway. */
    wined3d_texture_incref(view->texture = texture);

    return WINED3D_OK;
}

HRESULT wined3d_decoder_output_view_vk_init(struct wined3d_decoder_output_view_vk *view_vk,
        const struct wined3d_view_desc *desc, struct wined3d_texture *texture,
        void *parent, const struct wined3d_parent_ops *parent_ops)
{
    TRACE("view_vk %p, desc %s, texture %p, parent %p, parent_ops %p.\n",
            view_vk, wined3d_debug_view_desc(desc, &texture->resource), texture, parent, parent_ops);

    return wined3d_decoder_output_view_init(&view_vk->v, desc, texture, parent, parent_ops);
}

HRESULT CDECL wined3d_decoder_output_view_create(const struct wined3d_view_desc *desc,
        struct wined3d_texture *texture, void *parent, const struct wined3d_parent_ops *parent_ops,
        struct wined3d_decoder_output_view **view)
{
    const struct wined3d_adapter_ops *adapter_ops;

    TRACE("desc %s, texture %p, parent %p, parent_ops %p, view %p.\n",
            wined3d_debug_view_desc(desc, &texture->resource), texture, parent, parent_ops, view);

    adapter_ops = texture->resource.device->adapter->adapter_ops;
    return adapter_ops->adapter_create_video_decoder_output_view(desc, texture, parent, parent_ops, view);
}
