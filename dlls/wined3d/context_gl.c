/*
 * Context and render target management in wined3d
 *
 * Copyright 2002-2004 Jason Edmeades
 * Copyright 2002-2004 Raphael Junqueira
 * Copyright 2004 Christian Costa
 * Copyright 2005 Oliver Stieber
 * Copyright 2006, 2008 Henri Verbeet
 * Copyright 2007-2011, 2013 Stefan Dösinger for CodeWeavers
 * Copyright 2009-2011 Henri Verbeet for CodeWeavers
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

#include "wined3d_private.h"
#include "wined3d_gl.h"

WINE_DEFAULT_DEBUG_CHANNEL(d3d);
WINE_DECLARE_DEBUG_CHANNEL(d3d_perf);
WINE_DECLARE_DEBUG_CHANNEL(d3d_sync);

/* #define WINED3D_MAX_FBO_ENTRIES 64 */
/* WINESKIN: a frame of Unreal Engine 3 (Life is Strange) uses more than 64 combinations of render targets;
 * the least recently used entry was always the next one needed, so 62% of FBO lookups re-attached an FBO
 * (1500 glFramebufferTexture2D() calls a frame, each revalidated by the driver). Entries are found through
 * a hash of their key (fbo_hash), the list keeps their order of use. */
#define WINED3D_MAX_FBO_ENTRIES 1024
#define WINED3D_FBO_HASH_SIZE 256

static unsigned int wined3d_fbo_key_hash(const struct wined3d_fbo_entry_key *key)
{
    const unsigned char *p = (const unsigned char *)key;
    unsigned int i, hash = 2166136261u;

    for (i = 0; i < sizeof(*key); ++i)
        hash = (hash ^ p[i]) * 16777619u;
    return (hash ^ (hash >> 16)) % WINED3D_FBO_HASH_SIZE;
}

static void wined3d_context_gl_hash_fbo_entry(struct wined3d_context_gl *context_gl, struct fbo_entry *entry)
{
    list_add_head(&context_gl->fbo_hash[wined3d_fbo_key_hash(&entry->key)], &entry->hash_entry);
}

static void wined3d_context_gl_unhash_fbo_entry(struct fbo_entry *entry)
{
    list_remove(&entry->hash_entry);
    list_init(&entry->hash_entry);
}
#define WINED3D_ALL_LAYERS (~0u)

static DWORD wined3d_context_tls_idx;

/* Note that except for WINED3DPT_POINTLIST and WINED3DPT_LINELIST these
 * actually have the same values in GL and D3D. */
static GLenum gl_primitive_type_from_d3d(enum wined3d_primitive_type primitive_type)
{
    switch (primitive_type)
    {
        case WINED3D_PT_POINTLIST:
            return GL_POINTS;

        case WINED3D_PT_LINELIST:
            return GL_LINES;

        case WINED3D_PT_LINESTRIP:
            return GL_LINE_STRIP;

        case WINED3D_PT_TRIANGLELIST:
            return GL_TRIANGLES;

        case WINED3D_PT_TRIANGLESTRIP:
            return GL_TRIANGLE_STRIP;

        case WINED3D_PT_TRIANGLEFAN:
            return GL_TRIANGLE_FAN;

        case WINED3D_PT_LINELIST_ADJ:
            return GL_LINES_ADJACENCY_ARB;

        case WINED3D_PT_LINESTRIP_ADJ:
            return GL_LINE_STRIP_ADJACENCY_ARB;

        case WINED3D_PT_TRIANGLELIST_ADJ:
            return GL_TRIANGLES_ADJACENCY_ARB;

        case WINED3D_PT_TRIANGLESTRIP_ADJ:
            return GL_TRIANGLE_STRIP_ADJACENCY_ARB;

        case WINED3D_PT_PATCH:
            return GL_PATCHES;

        default:
            FIXME("Unhandled primitive type %s.\n", debug_d3dprimitivetype(primitive_type));
        case WINED3D_PT_UNDEFINED:
            return ~0u;
    }
}

/* FBO helper functions */

/* Context activation is done by the caller. */
static void wined3d_context_gl_bind_fbo(struct wined3d_context_gl *context_gl, GLenum target, GLuint fbo)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;

    TRACE("context_gl %p, target %#x, fbo %u.\n", context_gl, target, fbo);

    switch (target)
    {
        case GL_READ_FRAMEBUFFER:
            if (context_gl->fbo_read_binding == fbo)
                return;
            context_gl->fbo_read_binding = fbo;
            break;

        case GL_DRAW_FRAMEBUFFER:
            if (context_gl->fbo_draw_binding == fbo)
                return;
            context_gl->fbo_draw_binding = fbo;
            break;

        case GL_FRAMEBUFFER:
            if (context_gl->fbo_read_binding == fbo
                    && context_gl->fbo_draw_binding == fbo)
                return;
            context_gl->fbo_read_binding = fbo;
            context_gl->fbo_draw_binding = fbo;
            break;

        default:
            FIXME("Unhandled target %#x.\n", target);
            break;
    }

    gl_info->fbo_ops.glBindFramebuffer(target, fbo);
    checkGLcall("glBindFramebuffer()");
}

/* Context activation is done by the caller. */
static void context_clean_fbo_attachments(const struct wined3d_gl_info *gl_info, GLenum target)
{
    unsigned int i;

    for (i = 0; i < gl_info->limits.buffers; ++i)
    {
        gl_info->fbo_ops.glFramebufferTexture2D(target, GL_COLOR_ATTACHMENT0 + i, GL_TEXTURE_2D, 0, 0);
        checkGLcall("glFramebufferTexture2D()");
    }
    gl_info->fbo_ops.glFramebufferTexture2D(target, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
    checkGLcall("glFramebufferTexture2D()");

    gl_info->fbo_ops.glFramebufferTexture2D(target, GL_STENCIL_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
    checkGLcall("glFramebufferTexture2D()");
}

/* Context activation is done by the caller. */
static void wined3d_context_gl_destroy_fbo(struct wined3d_context_gl *context_gl, GLuint fbo)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;

    wined3d_context_gl_bind_fbo(context_gl, GL_FRAMEBUFFER, fbo);
    context_clean_fbo_attachments(gl_info, GL_FRAMEBUFFER);
    wined3d_context_gl_bind_fbo(context_gl, GL_FRAMEBUFFER, 0);

    gl_info->fbo_ops.glDeleteFramebuffers(1, &fbo);
    checkGLcall("glDeleteFramebuffers()");
}

static void context_attach_depth_stencil_rb(const struct wined3d_gl_info *gl_info,
        GLenum fbo_target, uint32_t flags, GLuint rb)
{
    if (flags & WINED3D_FBO_ENTRY_FLAG_DEPTH)
    {
        gl_info->fbo_ops.glFramebufferRenderbuffer(fbo_target, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, rb);
        checkGLcall("glFramebufferRenderbuffer()");
    }

    if (flags & WINED3D_FBO_ENTRY_FLAG_STENCIL)
    {
        gl_info->fbo_ops.glFramebufferRenderbuffer(fbo_target, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, rb);
        checkGLcall("glFramebufferRenderbuffer()");
    }
}

static void wined3d_context_gl_attach_gl_texture_fbo(struct wined3d_context_gl *context_gl,
        GLenum fbo_target, GLenum attachment, const struct wined3d_fbo_resource *resource)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;

    if (!resource)
    {
        gl_info->fbo_ops.glFramebufferTexture2D(fbo_target, attachment, GL_TEXTURE_2D, 0, 0);
    }
    else if (resource->layer == WINED3D_ALL_LAYERS)
    {
        if (!gl_info->fbo_ops.glFramebufferTexture)
        {
            FIXME("OpenGL implementation doesn't support glFramebufferTexture().\n");
            return;
        }

        gl_info->fbo_ops.glFramebufferTexture(fbo_target, attachment,
                resource->object, resource->level);
    }
    else if (resource->target == GL_TEXTURE_1D_ARRAY || resource->target == GL_TEXTURE_2D_ARRAY
            || resource->target == GL_TEXTURE_3D
            || resource->target == GL_TEXTURE_2D_MULTISAMPLE_ARRAY) /* WINESKIN: one layer of it */
    {
        if (!gl_info->fbo_ops.glFramebufferTextureLayer)
        {
            FIXME("OpenGL implementation doesn't support glFramebufferTextureLayer().\n");
            return;
        }

        gl_info->fbo_ops.glFramebufferTextureLayer(fbo_target, attachment,
                resource->object, resource->level, resource->layer);
    }
    else if (resource->target == GL_TEXTURE_1D)
    {
        gl_info->fbo_ops.glFramebufferTexture1D(fbo_target, attachment,
                resource->target, resource->object, resource->level);
    }
    else
    {
        gl_info->fbo_ops.glFramebufferTexture2D(fbo_target, attachment,
                resource->target, resource->object, resource->level);
    }
    checkGLcall("attach texture to fbo");
}

/* Context activation is done by the caller. */
static void wined3d_context_gl_attach_depth_stencil_fbo(struct wined3d_context_gl *context_gl,
        GLenum fbo_target, const struct wined3d_fbo_resource *resource, BOOL rb_namespace,
        uint32_t flags)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;

    if (resource->object)
    {
        TRACE("Attach depth stencil %u.\n", resource->object);

        if (rb_namespace)
        {
            context_attach_depth_stencil_rb(gl_info, fbo_target,
                    flags, resource->object);
        }
        else
        {
            if (flags & WINED3D_FBO_ENTRY_FLAG_DEPTH)
                wined3d_context_gl_attach_gl_texture_fbo(context_gl, fbo_target, GL_DEPTH_ATTACHMENT, resource);

            if (flags & WINED3D_FBO_ENTRY_FLAG_STENCIL)
                wined3d_context_gl_attach_gl_texture_fbo(context_gl, fbo_target, GL_STENCIL_ATTACHMENT, resource);
        }

        if (!(flags & WINED3D_FBO_ENTRY_FLAG_DEPTH))
            wined3d_context_gl_attach_gl_texture_fbo(context_gl, fbo_target, GL_DEPTH_ATTACHMENT, NULL);

        if (!(flags & WINED3D_FBO_ENTRY_FLAG_STENCIL))
            wined3d_context_gl_attach_gl_texture_fbo(context_gl, fbo_target, GL_STENCIL_ATTACHMENT, NULL);
    }
    else
    {
        TRACE("Attach depth stencil 0.\n");

        wined3d_context_gl_attach_gl_texture_fbo(context_gl, fbo_target, GL_DEPTH_ATTACHMENT, NULL);
        wined3d_context_gl_attach_gl_texture_fbo(context_gl, fbo_target, GL_STENCIL_ATTACHMENT, NULL);
    }
}

/* Context activation is done by the caller. */
static void wined3d_context_gl_attach_surface_fbo(struct wined3d_context_gl *context_gl,
        GLenum fbo_target, unsigned int idx, const struct wined3d_fbo_resource *resource, BOOL rb_namespace)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;

    TRACE("Attach GL object %u to %u.\n", resource->object, idx);

    if (resource->object)
    {
        if (rb_namespace)
        {
            gl_info->fbo_ops.glFramebufferRenderbuffer(fbo_target, GL_COLOR_ATTACHMENT0 + idx,
                    GL_RENDERBUFFER, resource->object);
            checkGLcall("glFramebufferRenderbuffer()");
        }
        else
        {
            wined3d_context_gl_attach_gl_texture_fbo(context_gl, fbo_target, GL_COLOR_ATTACHMENT0 + idx, resource);
        }
    }
    else
    {
        wined3d_context_gl_attach_gl_texture_fbo(context_gl, fbo_target, GL_COLOR_ATTACHMENT0 + idx, NULL);
    }
}

static void context_dump_fbo_attachment(const struct wined3d_gl_info *gl_info, GLenum target,
        GLenum attachment)
{
    static const struct
    {
        GLenum target;
        GLenum binding;
        const char *str;
        enum wined3d_gl_extension extension;
    }
    texture_type[] =
    {
        {GL_TEXTURE_1D,                   GL_TEXTURE_BINDING_1D,                   "1d",          WINED3D_GL_EXT_NONE},
        {GL_TEXTURE_1D_ARRAY,             GL_TEXTURE_BINDING_1D_ARRAY,             "1d-array",    EXT_TEXTURE_ARRAY},
        {GL_TEXTURE_2D,                   GL_TEXTURE_BINDING_2D,                   "2d",          WINED3D_GL_EXT_NONE},
        {GL_TEXTURE_2D_ARRAY,             GL_TEXTURE_BINDING_2D_ARRAY,             "2d-array" ,   EXT_TEXTURE_ARRAY},
        {GL_TEXTURE_CUBE_MAP,             GL_TEXTURE_BINDING_CUBE_MAP,             "cube",        ARB_TEXTURE_CUBE_MAP},
        {GL_TEXTURE_2D_MULTISAMPLE,       GL_TEXTURE_BINDING_2D_MULTISAMPLE,       "2d-ms",       ARB_TEXTURE_MULTISAMPLE},
        {GL_TEXTURE_2D_MULTISAMPLE_ARRAY, GL_TEXTURE_BINDING_2D_MULTISAMPLE_ARRAY, "2d-array-ms", ARB_TEXTURE_MULTISAMPLE},
    };

    GLint type, name, samples, width, height, old_texture, level, face, fmt, tex_target;
    const char *tex_type_str = NULL;
    unsigned int i;

    gl_info->fbo_ops.glGetFramebufferAttachmentParameteriv(target, attachment,
            GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &name);
    gl_info->fbo_ops.glGetFramebufferAttachmentParameteriv(target, attachment,
            GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &type);

    if (type == GL_RENDERBUFFER)
    {
        gl_info->fbo_ops.glBindRenderbuffer(GL_RENDERBUFFER, name);
        gl_info->fbo_ops.glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_WIDTH, &width);
        gl_info->fbo_ops.glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_HEIGHT, &height);
        if (gl_info->limits.samples > 1)
            gl_info->fbo_ops.glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_SAMPLES, &samples);
        else
            samples = 1;
        gl_info->fbo_ops.glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_INTERNAL_FORMAT, &fmt);
        FIXME("    %s: renderbuffer %d, %dx%d, %d samples, format %#x.\n",
                debug_fboattachment(attachment), name, width, height, samples, fmt);
    }
    else if (type == GL_TEXTURE)
    {
        gl_info->fbo_ops.glGetFramebufferAttachmentParameteriv(target, attachment,
                GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_LEVEL, &level);
        gl_info->fbo_ops.glGetFramebufferAttachmentParameteriv(target, attachment,
                GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_CUBE_MAP_FACE, &face);

        if (gl_info->gl_ops.ext.p_glGetTextureParameteriv)
        {
            GL_EXTCALL(glGetTextureParameteriv(name, GL_TEXTURE_TARGET, &tex_target));

            for (i = 0; i < ARRAY_SIZE(texture_type); ++i)
            {
                if (texture_type[i].target == tex_target)
                {
                    tex_type_str = texture_type[i].str;
                    break;
                }
            }
            if (i == ARRAY_SIZE(texture_type))
                tex_type_str = wine_dbg_sprintf("%#x", tex_target);
        }
        else if (face)
        {
            gl_info->gl_ops.gl.p_glGetIntegerv(GL_TEXTURE_BINDING_CUBE_MAP, &old_texture);
            gl_info->gl_ops.gl.p_glBindTexture(GL_TEXTURE_CUBE_MAP, name);

            tex_target = GL_TEXTURE_CUBE_MAP;
            tex_type_str = "cube";
        }
        else
        {
            for (i = 0; i < ARRAY_SIZE(texture_type); ++i)
            {
                if (!gl_info->supported[texture_type[i].extension])
                    continue;

                gl_info->gl_ops.gl.p_glGetIntegerv(texture_type[i].binding, &old_texture);
                while (gl_info->gl_ops.gl.p_glGetError());

                gl_info->gl_ops.gl.p_glBindTexture(texture_type[i].target, name);
                if (!gl_info->gl_ops.gl.p_glGetError())
                {
                    tex_target = texture_type[i].target;
                    tex_type_str = texture_type[i].str;
                    break;
                }
                gl_info->gl_ops.gl.p_glBindTexture(texture_type[i].target, old_texture);
            }

            if (!tex_type_str)
            {
                FIXME("Cannot find type of texture %d.\n", name);
                return;
            }
        }

        if (gl_info->gl_ops.ext.p_glGetTextureParameteriv)
        {
            GL_EXTCALL(glGetTextureLevelParameteriv(name, level, GL_TEXTURE_INTERNAL_FORMAT, &fmt));
            GL_EXTCALL(glGetTextureLevelParameteriv(name, level, GL_TEXTURE_WIDTH, &width));
            GL_EXTCALL(glGetTextureLevelParameteriv(name, level, GL_TEXTURE_HEIGHT, &height));
            GL_EXTCALL(glGetTextureLevelParameteriv(name, level, GL_TEXTURE_SAMPLES, &samples));
        }
        else
        {
            gl_info->gl_ops.gl.p_glGetTexLevelParameteriv(tex_target, level, GL_TEXTURE_INTERNAL_FORMAT, &fmt);
            gl_info->gl_ops.gl.p_glGetTexLevelParameteriv(tex_target, level, GL_TEXTURE_WIDTH, &width);
            gl_info->gl_ops.gl.p_glGetTexLevelParameteriv(tex_target, level, GL_TEXTURE_HEIGHT, &height);
            if (gl_info->supported[ARB_TEXTURE_MULTISAMPLE])
                gl_info->gl_ops.gl.p_glGetTexLevelParameteriv(tex_target, level, GL_TEXTURE_SAMPLES, &samples);
            else
                samples = 1;

            gl_info->gl_ops.gl.p_glBindTexture(tex_target, old_texture);
        }

        FIXME("    %s: %s texture %d, %dx%d, %d samples, format %#x.\n",
                debug_fboattachment(attachment), tex_type_str, name, width, height, samples, fmt);
    }
    else if (type == GL_NONE)
    {
        FIXME("    %s: NONE.\n", debug_fboattachment(attachment));
    }
    else
    {
        ERR("    %s: Unknown attachment %#x.\n", debug_fboattachment(attachment), type);
    }

    checkGLcall("dump FBO attachment");
}

/* Context activation is done by the caller. */
void wined3d_context_gl_check_fbo_status(const struct wined3d_context_gl *context_gl, GLenum target)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    GLenum status;

    if (!FIXME_ON(d3d))
        return;

    status = gl_info->fbo_ops.glCheckFramebufferStatus(target);
    if (status == GL_FRAMEBUFFER_COMPLETE)
    {
        TRACE("FBO complete.\n");
    }
    else
    {
        unsigned int i;

        FIXME("FBO status %s (%#x).\n", debug_fbostatus(status), status);

        if (!context_gl->current_fbo)
        {
            ERR("FBO 0 is incomplete, driver bug?\n");
            return;
        }

        context_dump_fbo_attachment(gl_info, target, GL_DEPTH_ATTACHMENT);
        context_dump_fbo_attachment(gl_info, target, GL_STENCIL_ATTACHMENT);

        for (i = 0; i < gl_info->limits.buffers; ++i)
            context_dump_fbo_attachment(gl_info, target, GL_COLOR_ATTACHMENT0 + i);
    }
}

static inline DWORD context_generate_rt_mask(GLenum buffer)
{
    /* Should take care of all the GL_FRONT/GL_BACK/GL_AUXi/GL_NONE... cases */
    return buffer ? (1u << 31) | buffer : 0;
}

static inline DWORD context_generate_rt_mask_from_resource(struct wined3d_resource *resource)
{
    if (resource->type != WINED3D_RTYPE_TEXTURE_2D)
    {
        FIXME("Not implemented for %s resources.\n", debug_d3dresourcetype(resource->type));
        return 0;
    }

    return (1u << 31) | wined3d_texture_get_gl_buffer(texture_from_resource(resource));
}

/* Context activation is done by the caller. */
static void wined3d_context_gl_set_draw_buffer(struct wined3d_context_gl *context_gl, GLenum buffer)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct fbo_entry *current_fbo = context_gl->current_fbo;
    uint32_t new_mask = context_generate_rt_mask(buffer);
    uint32_t *current_mask;

    current_mask = current_fbo ? &current_fbo->rt_mask : &context_gl->draw_buffers_mask;
    if (new_mask == *current_mask)
        return;

    gl_info->gl_ops.gl.p_glDrawBuffer(buffer);
    checkGLcall("glDrawBuffer()");

    *current_mask = new_mask;
}

/* WINESKIN: the depth slice a view of a 3D texture starts at; 0 for other views. */
static unsigned int wined3d_rendertarget_view_depth_slice(const struct wined3d_rendertarget_view *view)
{
    return view->resource->type == WINED3D_RTYPE_TEXTURE_3D ? view->desc.u.texture.layer_idx : 0;
}

static inline void wined3d_context_gl_set_fbo_key_for_render_target(const struct wined3d_context_gl *context_gl,
        struct wined3d_fbo_entry_key *key, unsigned int idx, const struct wined3d_rendertarget_info *render_target,
        DWORD location)
{
    unsigned int sub_resource_idx = render_target->sub_resource_idx;
    struct wined3d_resource *resource = render_target->resource;
    struct wined3d_texture_gl *texture_gl;

    /* WINESKIN: a render target that is only a GL object, with no wined3d
     * resource behind it (the NVIDIA fast path's throwaway colour target,
     * nvfp_dummy_rt). */
    if (!resource && render_target->gl_view.name)
    {
        key->objects[idx].object = render_target->gl_view.name;
        key->objects[idx].target = render_target->gl_view.target;
        key->objects[idx].level = 0;
        key->objects[idx].layer = 0;
        return;
    }

    if (!resource || resource->format->id == WINED3DFMT_NULL || resource->type == WINED3D_RTYPE_BUFFER)
    {
        if (resource && resource->type == WINED3D_RTYPE_BUFFER)
            FIXME("Not implemented for %s resources.\n", debug_d3dresourcetype(resource->type));
        key->objects[idx].object = 0;
        key->objects[idx].target = 0;
        key->objects[idx].level = key->objects[idx].layer = 0;
        return;
    }

    if (render_target->gl_view.name)
    {
        key->objects[idx].object = render_target->gl_view.name;
        key->objects[idx].target = render_target->gl_view.target;
        key->objects[idx].level = 0;
        key->objects[idx].layer = (render_target->layer_count == 1 ? 0 : WINED3D_ALL_LAYERS);
        return;
    }

    texture_gl = wined3d_texture_gl(wined3d_texture_from_resource(resource));
    if (texture_gl->current_renderbuffer)
    {
        key->objects[idx].object = texture_gl->current_renderbuffer->id;
        key->objects[idx].target = 0;
        key->objects[idx].level = key->objects[idx].layer = 0;
        key->rb_namespace |= 1 << idx;
        return;
    }

    key->objects[idx].target = wined3d_texture_gl_get_sub_resource_target(texture_gl, sub_resource_idx);
    key->objects[idx].level = sub_resource_idx % texture_gl->t.level_count;
    key->objects[idx].layer = sub_resource_idx / texture_gl->t.level_count;

    if (render_target->layer_count != 1)
        key->objects[idx].layer = WINED3D_ALL_LAYERS;
    else if (resource->type == WINED3D_RTYPE_TEXTURE_3D) /* WINESKIN */
        key->objects[idx].layer = render_target->depth_slice; /* WINESKIN */

    switch (location)
    {
        case WINED3D_LOCATION_TEXTURE_RGB:
            key->objects[idx].object = wined3d_texture_gl_get_texture_name(texture_gl, &context_gl->c, FALSE);
            break;

        case WINED3D_LOCATION_TEXTURE_SRGB:
            key->objects[idx].object = wined3d_texture_gl_get_texture_name(texture_gl, &context_gl->c, TRUE);
            break;

        case WINED3D_LOCATION_RB_MULTISAMPLE:
            key->objects[idx].object = texture_gl->rb_multisample;
            key->objects[idx].target = 0;
            key->objects[idx].level = key->objects[idx].layer = 0;
            key->rb_namespace |= 1 << idx;
            break;

        case WINED3D_LOCATION_RB_RESOLVED:
            key->objects[idx].object = texture_gl->rb_resolved;
            key->objects[idx].target = 0;
            key->objects[idx].level = key->objects[idx].layer = 0;
            key->rb_namespace |= 1 << idx;
            break;
    }
}

static void wined3d_context_gl_generate_fbo_key(const struct wined3d_context_gl *context_gl,
        struct wined3d_fbo_entry_key *key, const struct wined3d_rendertarget_info *render_targets,
        const struct wined3d_rendertarget_info *depth_stencil, DWORD color_location, DWORD ds_location)
{
    unsigned int buffers = context_gl->gl_info->limits.buffers;
    unsigned int i;

    key->rb_namespace = 0;
    wined3d_context_gl_set_fbo_key_for_render_target(context_gl, key, 0, depth_stencil, ds_location);

    for (i = 0; i < buffers; ++i)
        wined3d_context_gl_set_fbo_key_for_render_target(context_gl, key, i + 1, &render_targets[i], color_location);

    memset(&key->objects[buffers + 1], 0, (ARRAY_SIZE(key->objects) - buffers - 1) * sizeof(*key->objects));
}

static struct fbo_entry *wined3d_context_gl_create_fbo_entry(const struct wined3d_context_gl *context_gl,
        const struct wined3d_rendertarget_info *render_targets, const struct wined3d_rendertarget_info *depth_stencil,
        DWORD color_location, DWORD ds_location)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct fbo_entry *entry;

    entry = malloc(sizeof(*entry));
    wined3d_context_gl_generate_fbo_key(context_gl, &entry->key,
            render_targets, depth_stencil, color_location, ds_location);
    entry->flags = 0;
    if (depth_stencil->resource)
    {
        if (depth_stencil->resource->format->depth_size)
            entry->flags |= WINED3D_FBO_ENTRY_FLAG_DEPTH;
        if (depth_stencil->resource->format->stencil_size)
            entry->flags |= WINED3D_FBO_ENTRY_FLAG_STENCIL;
    }
    entry->rt_mask = context_generate_rt_mask(GL_COLOR_ATTACHMENT0);
    gl_info->fbo_ops.glGenFramebuffers(1, &entry->id);
    checkGLcall("glGenFramebuffers()");
    TRACE("Created FBO %u.\n", entry->id);

    return entry;
}

/* Context activation is done by the caller. */
static void wined3d_context_gl_reuse_fbo_entry(struct wined3d_context_gl *context_gl, GLenum target,
        const struct wined3d_rendertarget_info *render_targets, const struct wined3d_rendertarget_info *depth_stencil,
        DWORD color_location, DWORD ds_location, struct fbo_entry *entry)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;

    wined3d_context_gl_bind_fbo(context_gl, target, entry->id);
    context_clean_fbo_attachments(gl_info, target);

    wined3d_context_gl_unhash_fbo_entry(entry); /* WINESKIN */
    wined3d_context_gl_generate_fbo_key(context_gl, &entry->key,
            render_targets, depth_stencil, color_location, ds_location);
    wined3d_context_gl_hash_fbo_entry(context_gl, entry); /* WINESKIN */
    entry->flags = 0;
    if (depth_stencil->resource)
    {
        if (depth_stencil->resource->format->depth_size)
            entry->flags |= WINED3D_FBO_ENTRY_FLAG_DEPTH;
        if (depth_stencil->resource->format->stencil_size)
            entry->flags |= WINED3D_FBO_ENTRY_FLAG_STENCIL;
    }
}

/* Context activation is done by the caller. */
static void wined3d_context_gl_destroy_fbo_entry(struct wined3d_context_gl *context_gl, struct fbo_entry *entry)
{
    if (entry->id)
    {
        TRACE("Destroy FBO %u.\n", entry->id);
        wined3d_context_gl_destroy_fbo(context_gl, entry->id);
    }
    --context_gl->fbo_entry_count;
    list_remove(&entry->entry);
    list_remove(&entry->hash_entry); /* WINESKIN */
    free(entry);
}

/* Context activation is done by the caller. */
static struct fbo_entry *wined3d_context_gl_find_fbo_entry(struct wined3d_context_gl *context_gl, GLenum target,
        const struct wined3d_rendertarget_info *render_targets, const struct wined3d_rendertarget_info *depth_stencil,
        DWORD color_location, DWORD ds_location)
{
    static const struct wined3d_rendertarget_info ds_null = {{0}};
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct wined3d_texture *rt_texture, *ds_texture;
    struct wined3d_fbo_entry_key fbo_key;
    unsigned int i, ds_level, rt_level;
    struct fbo_entry *entry;

    if (depth_stencil->resource && depth_stencil->resource->type != WINED3D_RTYPE_BUFFER
            && render_targets[0].resource && render_targets[0].resource->type != WINED3D_RTYPE_BUFFER
            && render_targets[0].resource->format->id != WINED3DFMT_NULL)
    {
        rt_texture = wined3d_texture_from_resource(render_targets[0].resource);
        rt_level = render_targets[0].sub_resource_idx % rt_texture->level_count;
        ds_texture = wined3d_texture_from_resource(depth_stencil->resource);
        ds_level = depth_stencil->sub_resource_idx % ds_texture->level_count;

        if (wined3d_texture_get_level_width(ds_texture, ds_level)
                < wined3d_texture_get_level_width(rt_texture, rt_level)
                || wined3d_texture_get_level_height(ds_texture, ds_level)
                < wined3d_texture_get_level_height(rt_texture, rt_level))
        {
            WARN("Depth stencil is smaller than the primary color buffer, disabling.\n");
            depth_stencil = &ds_null;
        }
        else if (ds_texture->resource.multisample_type != rt_texture->resource.multisample_type
                || (ds_texture->resource.multisample_type
                && ds_texture->resource.multisample_quality != rt_texture->resource.multisample_quality))
        {
            WARN("Color multisample type %u and quality %u, depth stencil has %u and %u, disabling ds buffer.\n",
                    rt_texture->resource.multisample_type, rt_texture->resource.multisample_quality,
                    ds_texture->resource.multisample_type, ds_texture->resource.multisample_quality);
            depth_stencil = &ds_null;
        }
        else if (depth_stencil->resource->type == WINED3D_RTYPE_TEXTURE_2D)
        {
            wined3d_texture_gl_set_compatible_renderbuffer(wined3d_texture_gl(ds_texture),
                    context_gl, ds_level, &render_targets[0]);
        }
    }

    wined3d_context_gl_generate_fbo_key(context_gl, &fbo_key,
            render_targets, depth_stencil, color_location, ds_location);

    if (TRACE_ON(d3d))
    {
        struct wined3d_resource *resource;
        unsigned int width, height;
        const char *resource_type;

        TRACE("Dumping FBO attachments:\n");
        for (i = 0; i < gl_info->limits.buffers; ++i)
        {
            if ((resource = render_targets[i].resource))
            {
                if (resource->type == WINED3D_RTYPE_BUFFER)
                {
                    width = resource->size;
                    height = 1;
                    resource_type = "buffer";
                }
                else
                {
                    rt_texture = wined3d_texture_from_resource(resource);
                    rt_level = render_targets[i].sub_resource_idx % rt_texture->level_count;
                    width = wined3d_texture_get_level_width(rt_texture, rt_level);
                    height = wined3d_texture_get_level_height(rt_texture, rt_level);
                    resource_type = "texture";
                }

                TRACE("    Color attachment %u: %p, %u format %s, %s %u, %ux%u, %u samples.\n",
                        i, resource, render_targets[i].sub_resource_idx, debug_d3dformat(resource->format->id),
                        fbo_key.rb_namespace & (1 << (i + 1)) ? "renderbuffer" : resource_type,
                        fbo_key.objects[i + 1].object, width, height, resource->multisample_type);
            }
        }
        if ((resource = depth_stencil->resource))
        {
            if (resource->type == WINED3D_RTYPE_BUFFER)
            {
                width = resource->size;
                height = 1;
                resource_type = "buffer";
            }
            else
            {
                ds_texture = wined3d_texture_from_resource(resource);
                ds_level = depth_stencil->sub_resource_idx % ds_texture->level_count;
                width = wined3d_texture_get_level_width(ds_texture, ds_level);
                height = wined3d_texture_get_level_height(ds_texture, ds_level);
                resource_type = "texture";
            }

            TRACE("    Depth attachment: %p, %u format %s, %s %u, %ux%u, %u samples.\n",
                    resource, depth_stencil->sub_resource_idx, debug_d3dformat(resource->format->id),
                    fbo_key.rb_namespace & (1 << 0) ? "renderbuffer" : resource_type,
                    fbo_key.objects[0].object, width, height, resource->multisample_type);
        }
    }

    /* LIST_FOR_EACH_ENTRY(entry, &context_gl->fbo_list, struct fbo_entry, entry) */
    LIST_FOR_EACH_ENTRY(entry, &context_gl->fbo_hash[wined3d_fbo_key_hash(&fbo_key)], struct fbo_entry, hash_entry) /* WINESKIN */
    {
        if (memcmp(&fbo_key, &entry->key, sizeof(fbo_key)))
            continue;

        list_remove(&entry->entry);
        list_add_head(&context_gl->fbo_list, &entry->entry);
        return entry;
    }

    if (context_gl->fbo_entry_count < WINED3D_MAX_FBO_ENTRIES)
    {
        entry = wined3d_context_gl_create_fbo_entry(context_gl,
                render_targets, depth_stencil, color_location, ds_location);
        list_add_head(&context_gl->fbo_list, &entry->entry);
        wined3d_context_gl_hash_fbo_entry(context_gl, entry); /* WINESKIN */
        ++context_gl->fbo_entry_count;
    }
    else
    {
        entry = LIST_ENTRY(list_tail(&context_gl->fbo_list), struct fbo_entry, entry);
        wined3d_context_gl_reuse_fbo_entry(context_gl, target, render_targets,
                depth_stencil, color_location, ds_location, entry);
        list_remove(&entry->entry);
        list_add_head(&context_gl->fbo_list, &entry->entry);
    }

    return entry;
}

/* Context activation is done by the caller. */
static void wined3d_context_gl_apply_fbo_entry(struct wined3d_context_gl *context_gl,
        GLenum target, struct fbo_entry *entry)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    GLuint read_binding, draw_binding;
    unsigned int i;

    if (entry->flags & WINED3D_FBO_ENTRY_FLAG_ATTACHED)
    {
        wined3d_context_gl_bind_fbo(context_gl, target, entry->id);
        return;
    }

    read_binding = context_gl->fbo_read_binding;
    draw_binding = context_gl->fbo_draw_binding;
    wined3d_context_gl_bind_fbo(context_gl, GL_FRAMEBUFFER, entry->id);

    if (gl_info->supported[ARB_FRAMEBUFFER_NO_ATTACHMENTS])
    {
        GL_EXTCALL(glFramebufferParameteri(GL_FRAMEBUFFER,
                GL_FRAMEBUFFER_DEFAULT_WIDTH, gl_info->limits.framebuffer_width));
        GL_EXTCALL(glFramebufferParameteri(GL_FRAMEBUFFER,
                GL_FRAMEBUFFER_DEFAULT_HEIGHT, gl_info->limits.framebuffer_height));
        GL_EXTCALL(glFramebufferParameteri(GL_FRAMEBUFFER, GL_FRAMEBUFFER_DEFAULT_LAYERS, 1));
        GL_EXTCALL(glFramebufferParameteri(GL_FRAMEBUFFER, GL_FRAMEBUFFER_DEFAULT_SAMPLES, 1));
    }

    /* Apply render targets */
    for (i = 0; i < gl_info->limits.buffers; ++i)
    {
        wined3d_context_gl_attach_surface_fbo(context_gl, target, i,
                &entry->key.objects[i + 1], entry->key.rb_namespace & (1 << (i + 1)));
    }

    wined3d_context_gl_attach_depth_stencil_fbo(context_gl, target,
            &entry->key.objects[0], entry->key.rb_namespace & 0x1, entry->flags);

    /* Set valid read and draw buffer bindings to satisfy pedantic pre-ES2_compatibility
     * GL contexts requirements. */
    gl_info->gl_ops.gl.p_glReadBuffer(GL_NONE);
    wined3d_context_gl_set_draw_buffer(context_gl, GL_NONE);
    if (target != GL_FRAMEBUFFER)
    {
        if (target == GL_READ_FRAMEBUFFER)
            wined3d_context_gl_bind_fbo(context_gl, GL_DRAW_FRAMEBUFFER, draw_binding);
        else
            wined3d_context_gl_bind_fbo(context_gl, GL_READ_FRAMEBUFFER, read_binding);
    }

    entry->flags |= WINED3D_FBO_ENTRY_FLAG_ATTACHED;
}

/* Context activation is done by the caller. */
static void wined3d_context_gl_apply_fbo_state(struct wined3d_context_gl *context_gl, GLenum target,
        const struct wined3d_rendertarget_info *render_targets,
        const struct wined3d_rendertarget_info *depth_stencil, DWORD color_location, DWORD ds_location)
{
    struct fbo_entry *entry, *entry2;

    LIST_FOR_EACH_ENTRY_SAFE(entry, entry2, &context_gl->fbo_destroy_list, struct fbo_entry, entry)
    {
        wined3d_context_gl_destroy_fbo_entry(context_gl, entry);
    }

    if (context_gl->rebind_fbo)
    {
        wined3d_context_gl_bind_fbo(context_gl, GL_FRAMEBUFFER, 0);
        context_gl->rebind_fbo = FALSE;
    }

    if (color_location == WINED3D_LOCATION_DRAWABLE)
    {
        context_gl->current_fbo = NULL;
        wined3d_context_gl_bind_fbo(context_gl, target, 0);
    }
    else
    {
        context_gl->current_fbo = wined3d_context_gl_find_fbo_entry(context_gl,
                target, render_targets, depth_stencil, color_location, ds_location);
        wined3d_context_gl_apply_fbo_entry(context_gl, target, context_gl->current_fbo);
    }
}

/* Context activation is done by the caller. */
void wined3d_context_gl_apply_fbo_state_explicit(struct wined3d_context_gl *context_gl, GLenum target,
        struct wined3d_resource *rt, unsigned int rt_sub_resource_idx,
        struct wined3d_resource *ds, unsigned int ds_sub_resource_idx, uint32_t location)
{
    struct wined3d_rendertarget_info ds_info = {{0}};

    memset(context_gl->blit_targets, 0, sizeof(context_gl->blit_targets));
    if (rt)
    {
        context_gl->blit_targets[0].resource = rt;
        context_gl->blit_targets[0].sub_resource_idx = rt_sub_resource_idx;
        context_gl->blit_targets[0].layer_count = 1;
    }

    if (ds)
    {
        ds_info.resource = ds;
        ds_info.sub_resource_idx = ds_sub_resource_idx;
        ds_info.layer_count = 1;
    }

    wined3d_context_gl_apply_fbo_state(context_gl, target, context_gl->blit_targets, &ds_info, location, location);
}

/* Context activation is done by the caller. */
void wined3d_context_gl_alloc_occlusion_query(struct wined3d_context_gl *context_gl,
        struct wined3d_occlusion_query *query)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;

    if (context_gl->free_occlusion_query_count)
    {
        query->id = context_gl->free_occlusion_queries[--context_gl->free_occlusion_query_count];
    }
    else
    {
        if (gl_info->supported[ARB_OCCLUSION_QUERY])
        {
            GL_EXTCALL(glGenQueries(1, &query->id));
            checkGLcall("glGenQueries");

            TRACE("Allocated occlusion query %u in context %p.\n", query->id, context_gl);
        }
        else
        {
            WARN("Occlusion queries not supported, not allocating query id.\n");
            query->id = 0;
        }
    }

    query->context_gl = context_gl;
    list_add_head(&context_gl->occlusion_queries, &query->entry);
}

/* WINESKIN: the OpenGL queries of a query's earlier parts go to the context's
 * free queries (wined3d_context_gl_suspend_occlusion_query()). */
void wined3d_context_gl_release_occlusion_query_parts(struct wined3d_context_gl *context_gl,
        struct wined3d_occlusion_query *query)
{
    if (!query->part_count)
        return;
    if (wined3d_array_reserve((void **)&context_gl->free_occlusion_queries,
            &context_gl->free_occlusion_query_size, context_gl->free_occlusion_query_count + query->part_count,
            sizeof(*context_gl->free_occlusion_queries)))
    {
        memcpy(&context_gl->free_occlusion_queries[context_gl->free_occlusion_query_count], query->parts,
                query->part_count * sizeof(*query->parts));
        context_gl->free_occlusion_query_count += query->part_count;
    }
    else
    {
        ERR("Failed to grow free list, leaking %u queries in context %p.\n", query->part_count, context_gl);
    }
    query->part_count = 0;
}

/* WINESKIN: NVIDIA's driver draws an upload to a texture from a pixel unpack
 * buffer, which is how wined3d uploads texels of uncompressed formats
 * (wined3d_texture_gl_stage_upload(), the write-back of a texture view's linear
 * shadow in view.c), and an occlusion query active meanwhile counts its texels
 * once a draw has gone to the query, where Direct3D's counts only the
 * application's draws (~/WineskinTests/nexprof/wbprobe/qprobe.c: a 512x512
 * upload after a draw of 256x256 pixels counted 327680). Before such a transfer
 * the active query's OpenGL query ends; after it,
 * wined3d_context_gl_resume_occlusion_query() begins it again. When an
 * application's draw went to it, the query keeps it as a part whose count adds
 * to the later parts' (wined3d_occlusion_query.parts) and begins a new one;
 * otherwise it begins the same one, whose count so far is none. Returns the
 * query to resume, NULL if none counts. Context activation is done by the
 * caller. */
struct wined3d_occlusion_query *wined3d_context_gl_suspend_occlusion_query(struct wined3d_context_gl *context_gl)
{
    struct wined3d_occlusion_query *query = context_gl->active_occlusion_query;
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    GLuint id;

    if (!query || query->overlapped || query->suspended || !query->id)
        return NULL;
    if (query->drawn)
    {
        if (!wined3d_array_reserve((void **)&query->parts, &query->parts_size,
                query->part_count + 1, sizeof(*query->parts)))
            return NULL;
        if (context_gl->free_occlusion_query_count)
            id = context_gl->free_occlusion_queries[--context_gl->free_occlusion_query_count];
        else
            GL_EXTCALL(glGenQueries(1, &id));
        if (!id)
            return NULL;
        GL_EXTCALL(glEndQuery(GL_SAMPLES_PASSED));
        query->parts[query->part_count++] = query->id;
        query->id = id;
        query->drawn = false;
    }
    else
    {
        GL_EXTCALL(glEndQuery(GL_SAMPLES_PASSED));
    }
    query->suspended = true;
    checkGLcall("suspend occlusion query");
    return query;
}

/* WINESKIN: see wined3d_context_gl_suspend_occlusion_query(). Context
 * activation is done by the caller. */
void wined3d_context_gl_resume_occlusion_query(struct wined3d_context_gl *context_gl,
        struct wined3d_occlusion_query *query)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;

    if (!query)
        return;
    GL_EXTCALL(glBeginQuery(GL_SAMPLES_PASSED, query->id));
    query->suspended = false;
    checkGLcall("resume occlusion query");
}

void wined3d_context_gl_free_occlusion_query(struct wined3d_occlusion_query *query)
{
    struct wined3d_context_gl *context_gl = query->context_gl;

    list_remove(&query->entry);
    query->context_gl = NULL;

    /* WINESKIN: the query's counter goes to the context's next query
     * (wined3d_context_gl_prepare_nvfp_query()). */
    if (query->nvfp_has_counter && wined3d_array_reserve((void **)&context_gl->nvfp_query_free,
            &context_gl->nvfp_query_free_size, context_gl->nvfp_query_free_count + 1,
            sizeof(*context_gl->nvfp_query_free)))
        context_gl->nvfp_query_free[context_gl->nvfp_query_free_count++] = query->nvfp_counter;
    query->nvfp_has_counter = false;
    query->nvfp_counted = false;

    wined3d_context_gl_release_occlusion_query_parts(context_gl, query); /* WINESKIN */
    if (!wined3d_array_reserve((void **)&context_gl->free_occlusion_queries,
            &context_gl->free_occlusion_query_size, context_gl->free_occlusion_query_count + 1,
            sizeof(*context_gl->free_occlusion_queries)))
    {
        ERR("Failed to grow free list, leaking query %u in context %p.\n", query->id, context_gl);
        return;
    }

    context_gl->free_occlusion_queries[context_gl->free_occlusion_query_count++] = query->id;
}

/* Context activation is done by the caller. */
void wined3d_context_gl_alloc_fence(struct wined3d_context_gl *context_gl, struct wined3d_fence *fence)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;

    if (context_gl->free_fence_count)
    {
        fence->object = context_gl->free_fences[--context_gl->free_fence_count];
    }
    else
    {
        if (gl_info->supported[ARB_SYNC])
        {
            /* Using ARB_sync, not much to do here. */
            fence->object.sync = NULL;
            TRACE("Allocated sync object in context %p.\n", context_gl);
        }
        else if (gl_info->supported[APPLE_FENCE])
        {
            GL_EXTCALL(glGenFencesAPPLE(1, &fence->object.id));
            checkGLcall("glGenFencesAPPLE");

            TRACE("Allocated fence %u in context %p.\n", fence->object.id, context_gl);
        }
        else if(gl_info->supported[NV_FENCE])
        {
            GL_EXTCALL(glGenFencesNV(1, &fence->object.id));
            checkGLcall("glGenFencesNV");

            TRACE("Allocated fence %u in context %p.\n", fence->object.id, context_gl);
        }
        else
        {
            WARN("Fences not supported, not allocating fence.\n");
            fence->object.id = 0;
        }
    }

    fence->context_gl = context_gl;
    list_add_head(&context_gl->fences, &fence->entry);
}

void wined3d_context_gl_free_fence(struct wined3d_fence *fence)
{
    struct wined3d_context_gl *context_gl = fence->context_gl;

    list_remove(&fence->entry);
    fence->context_gl = NULL;

    if (!wined3d_array_reserve((void **)&context_gl->free_fences,
            &context_gl->free_fence_size, context_gl->free_fence_count + 1,
            sizeof(*context_gl->free_fences)))
    {
        ERR("Failed to grow free list, leaking fence %u in context %p.\n", fence->object.id, context_gl);
        return;
    }

    context_gl->free_fences[context_gl->free_fence_count++] = fence->object;
}

/* Context activation is done by the caller. */
void wined3d_context_gl_alloc_timestamp_query(struct wined3d_context_gl *context_gl,
        struct wined3d_timestamp_query *query)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;

    if (context_gl->free_timestamp_query_count)
    {
        query->id = context_gl->free_timestamp_queries[--context_gl->free_timestamp_query_count];
    }
    else
    {
        GL_EXTCALL(glGenQueries(1, &query->id));
        checkGLcall("glGenQueries");

        TRACE("Allocated timestamp query %u in context %p.\n", query->id, context_gl);
    }

    query->context_gl = context_gl;
    list_add_head(&context_gl->timestamp_queries, &query->entry);
}

void wined3d_context_gl_free_timestamp_query(struct wined3d_timestamp_query *query)
{
    struct wined3d_context_gl *context_gl = query->context_gl;

    list_remove(&query->entry);
    query->context_gl = NULL;

    if (!wined3d_array_reserve((void **)&context_gl->free_timestamp_queries,
            &context_gl->free_timestamp_query_size, context_gl->free_timestamp_query_count + 1,
            sizeof(*context_gl->free_timestamp_queries)))
    {
        ERR("Failed to grow free list, leaking query %u in context %p.\n", query->id, context_gl);
        return;
    }

    context_gl->free_timestamp_queries[context_gl->free_timestamp_query_count++] = query->id;
}

void wined3d_context_gl_alloc_so_statistics_query(struct wined3d_context_gl *context_gl,
        struct wined3d_so_statistics_query *query)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;

    if (context_gl->free_so_statistics_query_count)
    {
        query->u = context_gl->free_so_statistics_queries[--context_gl->free_so_statistics_query_count];
    }
    else
    {
        GL_EXTCALL(glGenQueries(ARRAY_SIZE(query->u.id), query->u.id));
        checkGLcall("glGenQueries");

        TRACE("Allocated SO statistics queries %u, %u in context %p.\n",
                query->u.id[0], query->u.id[1], context_gl);
    }

    query->context_gl = context_gl;
    list_add_head(&context_gl->so_statistics_queries, &query->entry);
}

void wined3d_context_gl_free_so_statistics_query(struct wined3d_so_statistics_query *query)
{
    struct wined3d_context_gl *context_gl = query->context_gl;

    list_remove(&query->entry);
    query->context_gl = NULL;

    if (!wined3d_array_reserve((void **)&context_gl->free_so_statistics_queries,
            &context_gl->free_so_statistics_query_size, context_gl->free_so_statistics_query_count + 1,
            sizeof(*context_gl->free_so_statistics_queries)))
    {
        ERR("Failed to grow free list, leaking GL queries %u, %u in context %p.\n",
                query->u.id[0], query->u.id[1], context_gl);
        return;
    }

    context_gl->free_so_statistics_queries[context_gl->free_so_statistics_query_count++] = query->u;
}

void wined3d_context_gl_alloc_pipeline_statistics_query(struct wined3d_context_gl *context_gl,
        struct wined3d_pipeline_statistics_query *query)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;

    if (context_gl->free_pipeline_statistics_query_count)
    {
        query->u = context_gl->free_pipeline_statistics_queries[--context_gl->free_pipeline_statistics_query_count];
    }
    else
    {
        GL_EXTCALL(glGenQueries(ARRAY_SIZE(query->u.id), query->u.id));
        checkGLcall("glGenQueries");
    }

    query->context_gl = context_gl;
    list_add_head(&context_gl->pipeline_statistics_queries, &query->entry);
}

void wined3d_context_gl_free_pipeline_statistics_query(struct wined3d_pipeline_statistics_query *query)
{
    struct wined3d_context_gl *context_gl = query->context_gl;

    list_remove(&query->entry);
    query->context_gl = NULL;

    if (!wined3d_array_reserve((void **)&context_gl->free_pipeline_statistics_queries,
            &context_gl->free_pipeline_statistics_query_size, context_gl->free_pipeline_statistics_query_count + 1,
            sizeof(*context_gl->free_pipeline_statistics_queries)))
    {
        ERR("Failed to grow free list, leaking GL queries in context %p.\n", context_gl);
        return;
    }

    context_gl->free_pipeline_statistics_queries[context_gl->free_pipeline_statistics_query_count++] = query->u;
}

typedef void (context_fbo_entry_func_t)(struct wined3d_context_gl *context_gl, struct fbo_entry *entry);

static void wined3d_context_gl_enum_fbo_entries(const struct wined3d_device *device,
        GLuint name, BOOL rb_namespace, context_fbo_entry_func_t *callback)
{
    unsigned int i, j;

    for (i = 0; i < device->context_count; ++i)
    {
        struct wined3d_context_gl *context_gl = wined3d_context_gl(device->contexts[i]);
        const struct wined3d_gl_info *gl_info = context_gl->gl_info;
        struct fbo_entry *entry, *entry2;

        LIST_FOR_EACH_ENTRY_SAFE(entry, entry2, &context_gl->fbo_list, struct fbo_entry, entry)
        {
            for (j = 0; j < gl_info->limits.buffers + 1; ++j)
            {
                if (entry->key.objects[j].object == name
                        && !(entry->key.rb_namespace & (1 << j)) == !rb_namespace)
                {
                    callback(context_gl, entry);
                    break;
                }
            }
        }
    }
}

static void wined3d_context_gl_queue_fbo_entry_destruction(struct wined3d_context_gl *context_gl,
        struct fbo_entry *entry)
{
    list_remove(&entry->entry);
    list_add_head(&context_gl->fbo_destroy_list, &entry->entry);
    wined3d_context_gl_unhash_fbo_entry(entry); /* WINESKIN: not found again */
}

void context_gl_resource_released(struct wined3d_device *device, GLuint name, BOOL rb_namespace)
{
    wined3d_context_gl_enum_fbo_entries(device, name, rb_namespace,
            wined3d_context_gl_queue_fbo_entry_destruction);
}

void wined3d_context_gl_texture_update(struct wined3d_context_gl *context_gl,
        const struct wined3d_texture_gl *texture_gl)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct fbo_entry *entry = context_gl->current_fbo;
    unsigned int i;

    if (!entry || context_gl->rebind_fbo)
        return;

    for (i = 0; i < gl_info->limits.buffers + 1; ++i)
    {
        if (texture_gl->texture_rgb.name == entry->key.objects[i].object
                || texture_gl->texture_srgb.name == entry->key.objects[i].object)
        {
            TRACE("Updated texture %p is bound as attachment %u to the current FBO.\n", texture_gl, i);
            context_gl->rebind_fbo = TRUE;
            return;
        }
    }
}

static BOOL wined3d_context_gl_set_pixel_format(struct wined3d_context_gl *context_gl)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    BOOL private = context_gl->dc_is_private;
    int format = context_gl->pixel_format;
    HDC dc = context_gl->dc;
    int current;

    if (private && context_gl->dc_has_format)
        return TRUE;

    if (!private && WindowFromDC(dc) != context_gl->window)
        return FALSE;

    current = gl_info->gl_ops.wgl.p_wglGetPixelFormat(dc);
    if ((current == format) || (!current && context_gl->internal_format_set))
        goto success;

    /* By default WGL doesn't allow pixel format adjustments but we need it
     * here. For this reason there's a Wine specific wglSetPixelFormat()
     * which allows us to set the pixel format multiple times. Use it when we
     * can, because even though no pixel format may currently be set, the
     * application may try to set one later. */
    if (gl_info->supported[WGL_WINE_PIXEL_FORMAT_PASSTHROUGH])
    {
        if (!GL_EXTCALL(wglSetPixelFormatWINE(dc, format)))
        {
            ERR("wglSetPixelFormatWINE failed to set pixel format %d on device context %p.\n",
                    format, dc);
            return FALSE;
        }
        context_gl->internal_format_set = 1;
    }
    else if (current)
    {
        /* OpenGL doesn't allow pixel format adjustments. Print an error and
         * continue using the old format. There's a big chance that the old
         * format works although with a performance hit and perhaps rendering
         * errors. */
        ERR("Unable to set pixel format %d on device context %p. Already using format %d.\n",
                format, dc, current);
        return TRUE;
    }
    else if (!SetPixelFormat(dc, format, NULL))
    {
        /* This may also happen if the dc belongs to a destroyed window. */
        WARN("Failed to set pixel format %d on device context %p, last error %#lx.\n",
                format, dc, GetLastError());
        return FALSE;
    }

success:
    if (private)
        context_gl->dc_has_format = TRUE;
    return TRUE;
}

static BOOL wined3d_context_gl_set_gl_context(struct wined3d_context_gl *context_gl)
{
    struct wined3d_device_gl *device_gl = wined3d_device_gl(context_gl->c.device);
    BOOL backup = FALSE;

    TRACE("context_gl %p.\n", context_gl);

    if (!wined3d_context_gl_set_pixel_format(context_gl))
    {
        WARN("Failed to set pixel format %d on device context %p.\n",
                context_gl->pixel_format, context_gl->dc);
        backup = TRUE;
    }

    if (backup || !wglMakeCurrent(context_gl->dc, context_gl->gl_ctx))
    {
        WARN("Failed to make GL context %p current on device context %p, last error %#lx.\n",
                context_gl->gl_ctx, context_gl->dc, GetLastError());
        context_gl->valid = 0;
        WARN("Trying fallback to the backup window.\n");

        if (context_gl->c.destroyed)
        {
            FIXME("Unable to get backup dc for destroyed context %p.\n", context_gl);
            wined3d_context_gl_set_current(NULL);
            return FALSE;
        }

        if (!(context_gl->dc = wined3d_device_gl_get_backup_dc(device_gl)))
        {
            wined3d_context_gl_set_current(NULL);
            return FALSE;
        }

        TRACE("Using backup DC %p.\n", context_gl->dc);
        context_gl->dc_is_private = TRUE;
        context_gl->dc_has_format = FALSE;
        context_gl->internal_format_set = FALSE;

        if (!wined3d_context_gl_set_pixel_format(context_gl))
        {
            ERR("Failed to set pixel format %d on device context %p.\n",
                    context_gl->pixel_format, context_gl->dc);
            wined3d_context_gl_set_current(NULL);
            return FALSE;
        }

        if (!wglMakeCurrent(context_gl->dc, context_gl->gl_ctx))
        {
            ERR("Fallback to backup window (dc %p) failed too, last error %#lx.\n",
                    context_gl->dc, GetLastError());
            wined3d_context_gl_set_current(NULL);
            return FALSE;
        }

        context_gl->valid = 1;
    }
    context_gl->needs_set = 0;

    return TRUE;
}

static void context_restore_gl_context(const struct wined3d_gl_info *gl_info, HDC dc, HGLRC gl_ctx)
{
    if (!wglMakeCurrent(dc, gl_ctx))
    {
        ERR("Failed to restore GL context %p on device context %p, last error %#lx.\n",
                gl_ctx, dc, GetLastError());
        wined3d_context_gl_set_current(NULL);
    }
}

static void wined3d_context_gl_update_window(struct wined3d_context_gl *context_gl)
{
    if (!context_gl->c.swapchain)
        return;

    if (context_gl->window == context_gl->c.swapchain->win_handle &&
        context_gl->dc == context_gl->c.swapchain->dc)
        return;

    TRACE("Updating context %p window from %p to %p.\n",
            context_gl, context_gl->window, context_gl->c.swapchain->win_handle);

    context_gl->window = context_gl->c.swapchain->win_handle;
    context_gl->dc = context_gl->c.swapchain->dc;
    context_gl->dc_is_private = FALSE;
    context_gl->dc_has_format = FALSE;
    context_gl->needs_set = 1;
    context_gl->valid = 1;
    context_gl->internal_format_set = 0;
}

static void wined3d_context_gl_cleanup(struct wined3d_context_gl *context_gl)
{
    struct wined3d_pipeline_statistics_query *pipeline_statistics_query;
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct wined3d_so_statistics_query *so_statistics_query;
    struct wined3d_timestamp_query *timestamp_query;
    struct wined3d_occlusion_query *occlusion_query;
    struct wined3d_context_gl *current;
    struct fbo_entry *entry, *entry2;
    struct wined3d_fence *fence;
    HGLRC restore_ctx;
    HDC restore_dc;
    unsigned int i;

    TRACE("context_gl %p.\n", context_gl);

    restore_ctx = wglGetCurrentContext();
    restore_dc = wglGetCurrentDC();

    if (context_gl->valid && context_gl->gl_ctx != restore_ctx)
    {
        /* Attempting to restore a GL context corresponding to a wined3d
         * context is not particularly useful. Worse, when we're called from
         * wined3d_context_gl_destroy(), we subsequently clear the "current
         * D3D context" TLS value, which would cause
         * wined3d_context_gl_enter() to consider the GL context a non-D3D
         * context. */
        if ((current = wined3d_context_gl_get_current()) && current->gl_ctx == restore_ctx)
            restore_ctx = NULL;
        wined3d_context_gl_set_gl_context(context_gl);
    }
    else
    {
        restore_ctx = NULL;
    }

    if (context_gl->valid)
    {
        /* If we're here because we're switching away from a previously
         * destroyed context, acquiring a context in order to submit a fence
         * is problematic. In particular, we'd end up back here again in the
         * process of switching to the newly acquired context.
         *
         * If fences aren't supported there should be nothing to wait for
         * anyway, so just do nothing in that case. */
        if (context_gl->c.destroyed)
        {
            gl_info->gl_ops.gl.p_glFinish();
        }
        else if (context_gl->c.d3d_info->fences)
        {
            wined3d_context_gl_submit_command_fence(context_gl);
            wined3d_context_gl_wait_command_fence(context_gl,
                    wined3d_device_gl(context_gl->c.device)->current_fence_id - 1);
        }

        if (context_gl->dummy_arbfp_prog)
            GL_EXTCALL(glDeleteProgramsARB(1, &context_gl->dummy_arbfp_prog));

        if (context_gl->blit_vbo)
            GL_EXTCALL(glDeleteBuffers(1, &context_gl->blit_vbo));
        if (context_gl->dummy_array_vbo) /* WINESKIN */
            GL_EXTCALL(glDeleteBuffers(1, &context_gl->dummy_array_vbo));
        if (context_gl->nvfp_dummy_rt) /* WINESKIN: nv_fastpath.c */
            gl_info->gl_ops.gl.p_glDeleteTextures(1, &context_gl->nvfp_dummy_rt);
        gl_info->gl_ops.gl.p_glDeleteTextures(ARRAY_SIZE(context_gl->nvfp_counter_tex),
                context_gl->nvfp_counter_tex); /* WINESKIN: names 0 are ignored */
        if (context_gl->nvfp_scratch_bo) /* WINESKIN */
            GL_EXTCALL(glDeleteBuffers(1, &context_gl->nvfp_scratch_bo));
        /* WINESKIN: see wined3d_context_gl_prepare_nvfp_query(); names 0 are ignored. */
        for (i = 0; i < context_gl->nvfp_query_free_count; ++i)
        {
            GL_EXTCALL(glDeleteBuffers(1, &context_gl->nvfp_query_free[i].bo));
            gl_info->gl_ops.gl.p_glDeleteTextures(1, &context_gl->nvfp_query_free[i].tex);
        }
        GL_EXTCALL(glDeleteBuffers(1, &context_gl->nvfp_query_zero_bo));
        if (context_gl->early_z_sampler) /* WINESKIN: see wined3d_context_gl_bind_early_z() */
            GL_EXTCALL(glDeleteSamplers(1, &context_gl->early_z_sampler));
        GL_EXTCALL(glDeleteBuffers(1, &context_gl->nvfp_query_read_bo));
        if (context_gl->merged.bo) /* WINESKIN: see wined3d_context_gl_bind_merged_buffer() */
        {
            GL_EXTCALL(glDeleteBuffers(1, &context_gl->merged.bo));
            gl_info->gl_ops.gl.p_glDeleteTextures(1, &context_gl->merged.texture);
        }
        if (context_gl->upload_pbo) /* WINESKIN */
            GL_EXTCALL(glDeleteBuffers(1, &context_gl->upload_pbo));
        if (context_gl->upload_staging) /* WINESKIN */
            GL_EXTCALL(glDeleteBuffers(1, &context_gl->upload_staging));
        wined3d_context_gl_so_emu_cleanup(context_gl); /* WINESKIN */

        for (i = 0; i < context_gl->free_pipeline_statistics_query_count; ++i)
        {
            union wined3d_gl_pipeline_statistics_query *q = &context_gl->free_pipeline_statistics_queries[i];
            GL_EXTCALL(glDeleteQueries(ARRAY_SIZE(q->id), q->id));
        }

        for (i = 0; i < context_gl->free_so_statistics_query_count; ++i)
        {
            union wined3d_gl_so_statistics_query *q = &context_gl->free_so_statistics_queries[i];
            GL_EXTCALL(glDeleteQueries(ARRAY_SIZE(q->id), q->id));
        }

        wined3d_gl_timeline_destroy(context_gl); /* WINESKIN */
        if (context_gl->free_timestamp_query_count)
            GL_EXTCALL(glDeleteQueries(context_gl->free_timestamp_query_count, context_gl->free_timestamp_queries));

        if (gl_info->supported[ARB_SYNC])
        {
            for (i = 0; i < context_gl->free_fence_count; ++i)
            {
                GL_EXTCALL(glDeleteSync(context_gl->free_fences[i].sync));
            }
        }
        else if (gl_info->supported[APPLE_FENCE])
        {
            for (i = 0; i < context_gl->free_fence_count; ++i)
            {
                GL_EXTCALL(glDeleteFencesAPPLE(1, &context_gl->free_fences[i].id));
            }
        }
        else if (gl_info->supported[NV_FENCE])
        {
            for (i = 0; i < context_gl->free_fence_count; ++i)
            {
                GL_EXTCALL(glDeleteFencesNV(1, &context_gl->free_fences[i].id));
            }
        }

        if (context_gl->free_occlusion_query_count)
            GL_EXTCALL(glDeleteQueries(context_gl->free_occlusion_query_count, context_gl->free_occlusion_queries));

        checkGLcall("context cleanup");
    }
    free(context_gl->submitted.fences);
    free(context_gl->free_pipeline_statistics_queries);
    free(context_gl->free_so_statistics_queries);
    free(context_gl->free_timestamp_queries);
    wined3d_gl_timeline_destroy(context_gl); /* WINESKIN: an invalid context's; a valid one's is gone */
    free(context_gl->free_fences);
    free(context_gl->free_occlusion_queries);
    free(context_gl->nvfp_query_free); /* WINESKIN */

    wined3d_context_gl_destroy_pipeline_emu_parts(context_gl); /* WINESKIN */

    LIST_FOR_EACH_ENTRY(pipeline_statistics_query, &context_gl->pipeline_statistics_queries,
            struct wined3d_pipeline_statistics_query, entry)
    {
        if (context_gl->valid)
            GL_EXTCALL(glDeleteQueries(ARRAY_SIZE(pipeline_statistics_query->u.id), pipeline_statistics_query->u.id));
        pipeline_statistics_query->context_gl = NULL;
    }

    LIST_FOR_EACH_ENTRY(so_statistics_query, &context_gl->so_statistics_queries,
            struct wined3d_so_statistics_query, entry)
    {
        if (context_gl->valid)
            GL_EXTCALL(glDeleteQueries(ARRAY_SIZE(so_statistics_query->u.id), so_statistics_query->u.id));
        so_statistics_query->context_gl = NULL;
    }

    LIST_FOR_EACH_ENTRY(timestamp_query, &context_gl->timestamp_queries, struct wined3d_timestamp_query, entry)
    {
        if (context_gl->valid)
            GL_EXTCALL(glDeleteQueries(1, &timestamp_query->id));
        timestamp_query->context_gl = NULL;
    }

    LIST_FOR_EACH_ENTRY(fence, &context_gl->fences, struct wined3d_fence, entry)
    {
        if (context_gl->valid)
        {
            if (gl_info->supported[ARB_SYNC])
            {
                if (fence->object.sync)
                    GL_EXTCALL(glDeleteSync(fence->object.sync));
            }
            else if (gl_info->supported[APPLE_FENCE])
            {
                GL_EXTCALL(glDeleteFencesAPPLE(1, &fence->object.id));
            }
            else if (gl_info->supported[NV_FENCE])
            {
                GL_EXTCALL(glDeleteFencesNV(1, &fence->object.id));
            }
        }
        fence->context_gl = NULL;
    }

    LIST_FOR_EACH_ENTRY(occlusion_query, &context_gl->occlusion_queries, struct wined3d_occlusion_query, entry)
    {
        if (context_gl->valid)
            GL_EXTCALL(glDeleteQueries(1, &occlusion_query->id));
        if (context_gl->valid && occlusion_query->part_count) /* WINESKIN */
            GL_EXTCALL(glDeleteQueries(occlusion_query->part_count, occlusion_query->parts));
        occlusion_query->part_count = 0;
        occlusion_query->context_gl = NULL;
        /* WINESKIN: see wined3d_context_gl_prepare_nvfp_query(). */
        if (occlusion_query->nvfp_has_counter && context_gl->valid)
        {
            GL_EXTCALL(glDeleteBuffers(1, &occlusion_query->nvfp_counter.bo));
            gl_info->gl_ops.gl.p_glDeleteTextures(1, &occlusion_query->nvfp_counter.tex);
        }
        occlusion_query->nvfp_has_counter = false;
        occlusion_query->nvfp_counted = false;
    }

    LIST_FOR_EACH_ENTRY_SAFE(entry, entry2, &context_gl->fbo_destroy_list, struct fbo_entry, entry)
    {
        if (!context_gl->valid)
            entry->id = 0;
        wined3d_context_gl_destroy_fbo_entry(context_gl, entry);
    }

    LIST_FOR_EACH_ENTRY_SAFE(entry, entry2, &context_gl->fbo_list, struct fbo_entry, entry)
    {
        if (!context_gl->valid)
            entry->id = 0;
        wined3d_context_gl_destroy_fbo_entry(context_gl, entry);
    }

    free(context_gl->texture_type);

    if (restore_ctx)
        context_restore_gl_context(gl_info, restore_dc, restore_ctx);
    else if (wglGetCurrentContext() && !wglMakeCurrent(NULL, NULL))
        ERR("Failed to disable GL context.\n");

    wined3d_gl_filter_remove_context(context_gl->gl_ctx); /* WINESKIN */
    if (!wglDeleteContext(context_gl->gl_ctx))
    {
        unsigned int err = GetLastError();
        ERR("Failed to delete GL context %p, last error %#x.\n", context_gl->gl_ctx, err);
    }

    wined3d_context_cleanup(&context_gl->c);
}

DWORD context_get_tls_idx(void)
{
    return wined3d_context_tls_idx;
}

void context_set_tls_idx(DWORD idx)
{
    wined3d_context_tls_idx = idx;
}

struct wined3d_context_gl *wined3d_context_gl_get_current(void)
{
    return TlsGetValue(wined3d_context_tls_idx);
}

BOOL wined3d_context_gl_set_current(struct wined3d_context_gl *context_gl)
{
    struct wined3d_context_gl *old = wined3d_context_gl_get_current();

    if (old == context_gl)
    {
        TRACE("Already using D3D context %p.\n", context_gl);
        return TRUE;
    }

    if (old)
    {
        if (old->c.destroyed)
        {
            TRACE("Switching away from destroyed context %p.\n", old);
            wined3d_context_gl_cleanup(old);
            free((void *)old->gl_info);
            free(old);
        }
        else
        {
            if (wglGetCurrentContext())
            {
                const struct wined3d_gl_info *gl_info = old->gl_info;
                TRACE("Flushing context %p before switching to %p.\n", old, context_gl);
                gl_info->gl_ops.gl.p_glFlush();
            }
            old->c.current = 0;
        }
    }

    if (context_gl)
    {
        if (!context_gl->valid)
        {
            ERR("Trying to make invalid context %p current.\n", context_gl);
            return FALSE;
        }

        TRACE("Switching to D3D context %p, GL context %p, device context %p.\n",
                context_gl, context_gl->gl_ctx, context_gl->dc);
        if (!wined3d_context_gl_set_gl_context(context_gl))
            return FALSE;
        context_gl->c.current = 1;
    }
    else if (wglGetCurrentContext())
    {
        TRACE("Clearing current D3D context.\n");
        if (!wglMakeCurrent(NULL, NULL))
        {
            unsigned int err = GetLastError();
            ERR("Failed to clear current GL context, last error %#x.\n", err);
            TlsSetValue(wined3d_context_tls_idx, NULL);
            return FALSE;
        }
    }

    return TlsSetValue(wined3d_context_tls_idx, context_gl);
}

void wined3d_context_gl_release(struct wined3d_context_gl *context_gl)
{
    TRACE("Releasing context %p, level %u.\n", context_gl, context_gl->level);

    if (WARN_ON(d3d))
    {
        if (!context_gl->level)
            WARN("Context %p is not active.\n", context_gl);
        else if (context_gl != wined3d_context_gl_get_current())
            WARN("Context %p is not the current context.\n", context_gl);
    }

    if (!--context_gl->level)
    {
        if (context_gl->restore_ctx)
        {
            TRACE("Restoring GL context %p on device context %p.\n", context_gl->restore_ctx, context_gl->restore_dc);
            context_restore_gl_context(context_gl->gl_info, context_gl->restore_dc, context_gl->restore_ctx);
            context_gl->restore_ctx = NULL;
            context_gl->restore_dc = NULL;
        }

        if (context_gl->c.destroy_delayed)
        {
            TRACE("Destroying context %p.\n", context_gl);
            wined3d_context_gl_destroy(context_gl);
        }
    }
}

static void wined3d_context_gl_enter(struct wined3d_context_gl *context_gl, bool check_context)
{
    TRACE("Entering context %p, level %u.\n", context_gl, context_gl->level + 1);

    if (!context_gl->level++ && check_context)
    {
        const struct wined3d_context_gl *current_context = wined3d_context_gl_get_current();
        HGLRC current_gl = wglGetCurrentContext();

        if (current_gl && (!current_context || current_context->gl_ctx != current_gl))
        {
            TRACE("Another GL context (%p on device context %p) is already current.\n",
                    current_gl, wglGetCurrentDC());
            context_gl->restore_ctx = current_gl;
            context_gl->restore_dc = wglGetCurrentDC();
            context_gl->needs_set = 1;
        }
        else if (!context_gl->needs_set && !(context_gl->dc_is_private && context_gl->dc_has_format))
        {
            int current = context_gl->gl_info->gl_ops.wgl.p_wglGetPixelFormat(context_gl->dc);

            if ((current && current != context_gl->pixel_format) || (!current && !context_gl->internal_format_set))
                context_gl->needs_set = 1;
        }
    }
}

/* This function takes care of wined3d pixel format selection. */
static int context_choose_pixel_format(const struct wined3d_device *device, HDC hdc,
        const struct wined3d_format *color_format, const struct wined3d_format *ds_format,
        bool aux_buffers, bool swap_effect_copy)
{
    unsigned int cfg_count = wined3d_adapter_gl(device->adapter)->pixel_format_count;
    unsigned int current_value;
    PIXELFORMATDESCRIPTOR pfd;
    int iPixelFormat = 0;
    unsigned int i;

    TRACE("device %p, dc %p, color_format %s, ds_format %s, aux_buffers %#x, swap_effect_copy %#x.\n",
            device, hdc, debug_d3dformat(color_format->id), debug_d3dformat(ds_format->id),
            aux_buffers, swap_effect_copy);

    current_value = 0;
    for (i = 0; i < cfg_count; ++i)
    {
        const struct wined3d_pixel_format *cfg = &wined3d_adapter_gl(device->adapter)->pixel_formats[i];
        unsigned int value;

        /* For now only accept RGBA formats. Perhaps some day we will
         * allow floating point formats for pbuffers. */
        if (cfg->iPixelType != WGL_TYPE_RGBA_ARB)
            continue;
        /* In window mode we need a window drawable format and double buffering. */
        if (!(cfg->windowDrawable && cfg->doubleBuffer))
            continue;
        if (cfg->redSize < color_format->red_size)
            continue;
        if (cfg->greenSize < color_format->green_size)
            continue;
        if (cfg->blueSize < color_format->blue_size)
            continue;
        if (cfg->alphaSize < color_format->alpha_size)
            continue;
        if (cfg->depthSize < ds_format->depth_size)
            continue;
        if (ds_format->stencil_size && cfg->stencilSize != ds_format->stencil_size)
            continue;
        /* Check multisampling support. */
        if (cfg->numSamples)
            continue;

        value = 1;
        if (swap_effect_copy && cfg->swap_method == WGL_SWAP_COPY_ARB)
            value += 1;
        /* We try to locate a format which matches our requirements exactly. In case of
         * depth it is no problem to emulate 16-bit using e.g. 24-bit, so accept that. */
        if (cfg->depthSize == ds_format->depth_size)
            value += 2;
        if (cfg->stencilSize == ds_format->stencil_size)
            value += 4;
        if (cfg->alphaSize == color_format->alpha_size)
            value += 8;
        /* We like to have aux buffers in backbuffer mode */
        if (aux_buffers && cfg->auxBuffers)
            value += 16;
        if (cfg->redSize == color_format->red_size
                && cfg->greenSize == color_format->green_size
                && cfg->blueSize == color_format->blue_size)
            value += 32;

        if (value > current_value)
        {
            iPixelFormat = i + 1;
            current_value = value;
        }
    }

    if (!iPixelFormat)
    {
        ERR("Trying to locate a compatible pixel format because an exact match failed.\n");

        memset(&pfd, 0, sizeof(pfd));
        pfd.nSize      = sizeof(pfd);
        pfd.nVersion   = 1;
        pfd.dwFlags    = PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER | PFD_DRAW_TO_WINDOW;/*PFD_GENERIC_ACCELERATED*/
        pfd.iPixelType = PFD_TYPE_RGBA;
        pfd.cAlphaBits = color_format->alpha_size;
        pfd.cColorBits = color_format->red_size + color_format->green_size
                + color_format->blue_size + color_format->alpha_size;
        pfd.cDepthBits = ds_format->depth_size;
        pfd.cStencilBits = ds_format->stencil_size;
        pfd.iLayerType = PFD_MAIN_PLANE;

        if (!(iPixelFormat = ChoosePixelFormat(hdc, &pfd)))
        {
            /* Something is very wrong as ChoosePixelFormat() barely fails. */
            ERR("Can't find a suitable pixel format.\n");
            return 0;
        }
    }

    TRACE("Found iPixelFormat=%d for ColorFormat=%s, DepthStencilFormat=%s.\n",
            iPixelFormat, debug_d3dformat(color_format->id), debug_d3dformat(ds_format->id));
    return iPixelFormat;
}

/* Context activation is done by the caller. */
void wined3d_context_gl_bind_dummy_textures(const struct wined3d_context_gl *context_gl)
{
    const struct wined3d_dummy_textures *textures = &wined3d_device_gl(context_gl->c.device)->dummy_textures;
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    unsigned int i;

    for (i = 0; i < gl_info->limits.combined_samplers; ++i)
    {
        GL_EXTCALL(glActiveTexture(GL_TEXTURE0 + i));

        gl_info->gl_ops.gl.p_glBindTexture(GL_TEXTURE_1D, textures->tex_1d);
        gl_info->gl_ops.gl.p_glBindTexture(GL_TEXTURE_2D, textures->tex_2d);

        if (gl_info->supported[EXT_TEXTURE3D])
            gl_info->gl_ops.gl.p_glBindTexture(GL_TEXTURE_3D, textures->tex_3d);

        if (gl_info->supported[ARB_TEXTURE_CUBE_MAP])
            gl_info->gl_ops.gl.p_glBindTexture(GL_TEXTURE_CUBE_MAP, textures->tex_cube);

        if (gl_info->supported[ARB_TEXTURE_CUBE_MAP_ARRAY])
            gl_info->gl_ops.gl.p_glBindTexture(GL_TEXTURE_CUBE_MAP_ARRAY, textures->tex_cube_array);

        if (gl_info->supported[EXT_TEXTURE_ARRAY])
        {
            gl_info->gl_ops.gl.p_glBindTexture(GL_TEXTURE_1D_ARRAY, textures->tex_1d_array);
            gl_info->gl_ops.gl.p_glBindTexture(GL_TEXTURE_2D_ARRAY, textures->tex_2d_array);
        }

        if (gl_info->supported[ARB_TEXTURE_BUFFER_OBJECT])
            gl_info->gl_ops.gl.p_glBindTexture(GL_TEXTURE_BUFFER, textures->tex_buffer);

        if (gl_info->supported[ARB_TEXTURE_MULTISAMPLE])
        {
            gl_info->gl_ops.gl.p_glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, textures->tex_2d_ms);
            gl_info->gl_ops.gl.p_glBindTexture(GL_TEXTURE_2D_MULTISAMPLE_ARRAY, textures->tex_2d_ms_array);
        }
    }

    checkGLcall("bind dummy textures");
}

void wined3d_check_gl_call(const struct wined3d_gl_info *gl_info,
        const char *file, unsigned int line, const char *name)
{
    GLint err;

    if (gl_info->supported[ARB_DEBUG_OUTPUT] || (err = gl_info->gl_ops.gl.p_glGetError()) == GL_NO_ERROR)
    {
        TRACE("%s call ok %s / %u.\n", name, file, line);
        return;
    }

    do
    {
        ERR(">>>>>>> %s (%#x) from %s @ %s / %u.\n",
                debug_glerror(err), err, name, file,line);
        err = gl_info->gl_ops.gl.p_glGetError();
    } while (err != GL_NO_ERROR);
}

static BOOL context_debug_output_enabled(const struct wined3d_gl_info *gl_info)
{
    return gl_info->supported[ARB_DEBUG_OUTPUT]
            && (ERR_ON(d3d) || FIXME_ON(d3d) || WARN_ON(d3d_perf));
}

static void WINE_GLAPI wined3d_debug_callback(GLenum source, GLenum type, GLuint id,
        GLenum severity, GLsizei length, const char *message, void *ctx)
{
    switch (type)
    {
        case GL_DEBUG_TYPE_ERROR_ARB:
            ERR("%p: %s.\n", ctx, debugstr_an(message, length));
            break;

        case GL_DEBUG_TYPE_DEPRECATED_BEHAVIOR_ARB:
        case GL_DEBUG_TYPE_UNDEFINED_BEHAVIOR_ARB:
        case GL_DEBUG_TYPE_PORTABILITY_ARB:
            FIXME("%p: %s.\n", ctx, debugstr_an(message, length));
            break;

        case GL_DEBUG_TYPE_PERFORMANCE_ARB:
            WARN_(d3d_perf)("%p: %s.\n", ctx, debugstr_an(message, length));
            break;

        default:
            FIXME("ctx %p, type %#x: %s.\n", ctx, type, debugstr_an(message, length));
            break;
    }
}

HGLRC context_create_wgl_attribs(const struct wined3d_gl_info *gl_info, HDC hdc, HGLRC share_ctx)
{
    HGLRC ctx;
    unsigned int ctx_attrib_idx = 0;
    GLint ctx_attribs[7], ctx_flags = 0;

    if (context_debug_output_enabled(gl_info))
        ctx_flags = WGL_CONTEXT_DEBUG_BIT_ARB;
    ctx_attribs[ctx_attrib_idx++] = WGL_CONTEXT_MAJOR_VERSION_ARB;
    ctx_attribs[ctx_attrib_idx++] = gl_info->selected_gl_version >> 16;
    ctx_attribs[ctx_attrib_idx++] = WGL_CONTEXT_MINOR_VERSION_ARB;
    ctx_attribs[ctx_attrib_idx++] = gl_info->selected_gl_version & 0xffff;
    if (ctx_flags)
    {
        ctx_attribs[ctx_attrib_idx++] = WGL_CONTEXT_FLAGS_ARB;
        ctx_attribs[ctx_attrib_idx++] = ctx_flags;
    }
    ctx_attribs[ctx_attrib_idx] = 0;

    if (!(ctx = gl_info->p_wglCreateContextAttribsARB(hdc, share_ctx, ctx_attribs)))
    {
        if (gl_info->selected_gl_version >= MAKEDWORD_VERSION(3, 2))
        {
            if (ctx_flags)
            {
                ctx_flags |= WGL_CONTEXT_FORWARD_COMPATIBLE_BIT_ARB;
                ctx_attribs[ctx_attrib_idx - 1] = ctx_flags;
            }
            else
            {
                ctx_flags = WGL_CONTEXT_FORWARD_COMPATIBLE_BIT_ARB;
                ctx_attribs[ctx_attrib_idx++] = WGL_CONTEXT_FLAGS_ARB;
                ctx_attribs[ctx_attrib_idx++] = ctx_flags;
                ctx_attribs[ctx_attrib_idx] = 0;
            }
            if (!(ctx = gl_info->p_wglCreateContextAttribsARB(hdc, share_ctx, ctx_attribs)))
                WARN("Failed to create a WGL context with wglCreateContextAttribsARB, last error %#lx.\n",
                        GetLastError());
        }
    }
    return ctx;
}

static BOOL wined3d_context_gl_create_wgl_ctx(struct wined3d_context_gl *context_gl,
        struct wined3d_swapchain_gl *swapchain_gl, BOOL *new_drawable)
{
    enum wined3d_swap_effect swap_effect = swapchain_gl->s.state.desc.swap_effect;
    const struct wined3d_format *colour_format, *ds_format;
    struct wined3d_context *context = &context_gl->c;
    const struct wined3d_gl_info *gl_info;
    struct wined3d_resource *target;
    struct wined3d_adapter *adapter;
    unsigned int target_bind_flags;
    struct wined3d_device *device;
    bool swap_effect_copy;
    HGLRC ctx, share_ctx;

    device = context->device;
    adapter = device->adapter;
    gl_info = &wined3d_adapter_gl(adapter)->gl_info;

    target = &context->current_rt.texture->resource;
    target_bind_flags = target->bind_flags;

    swap_effect_copy = swap_effect == WINED3D_SWAP_EFFECT_COPY || swap_effect == WINED3D_SWAP_EFFECT_COPY_VSYNC;

    *new_drawable = !GetPixelFormat(context_gl->dc);

    /* When using FBOs for off-screen rendering, we only use the drawable for
     * presentation blits, and don't do any rendering to it. That means we
     * don't need depth or stencil buffers, and can mostly ignore the render
     * target format. This wouldn't necessarily be quite correct for 10bpc
     * display modes, but we don't currently support those.
     * Using the same format regardless of the colour/depth/stencil targets
     * makes it much less likely that different wined3d instances will set
     * conflicting pixel formats. */
    colour_format = wined3d_get_format(adapter, WINED3DFMT_B8G8R8A8_UNORM, target_bind_flags);
    ds_format = wined3d_get_format(adapter, WINED3DFMT_UNKNOWN, WINED3D_BIND_DEPTH_STENCIL);
    context_gl->pixel_format = context_choose_pixel_format(device,
            context_gl->dc, colour_format, ds_format, false, swap_effect_copy);

    if (!context_gl->pixel_format)
    {
        ERR("Failed to choose pixel format.\n");
        return FALSE;
    }

    wined3d_context_gl_enter(context_gl, true);

    if (!wined3d_context_gl_set_pixel_format(context_gl))
    {
        context_release(context);

        if (context_gl->dc_is_private)
        {
            ERR("Failed to set pixel format %d on device context %p.\n", context_gl->pixel_format, context_gl->dc);

            return FALSE;
        }

        WARN("Failed to set pixel format %d on device context %p, trying backup DC.\n",
                context_gl->pixel_format, context_gl->dc);

        if (!(context_gl->dc = wined3d_device_gl_get_backup_dc(wined3d_device_gl(device))))
        {
            ERR("Failed to retrieve the backup device context.\n");
            return FALSE;
        }
        context_gl->dc_is_private = TRUE;

        return wined3d_context_gl_create_wgl_ctx(context_gl, swapchain_gl, new_drawable);
    }

    share_ctx = device->context_count ? wined3d_context_gl(device->contexts[0])->gl_ctx : NULL;
    if (gl_info->p_wglCreateContextAttribsARB)
    {
        if (!(ctx = context_create_wgl_attribs(gl_info, context_gl->dc, share_ctx)))
        {
            ERR("Failed to create a WGL context.\n");
            context_release(context);
            return FALSE;
        }
    }
    else
    {
        if (!(ctx = wglCreateContext(context_gl->dc)))
        {
            ERR("Failed to create a WGL context.\n");
            context_release(context);
            return FALSE;
        }

        if (share_ctx && !wglShareLists(share_ctx, ctx))
        {
            ERR("wglShareLists(%p, %p) failed, last error %#lx.\n", share_ctx, ctx, GetLastError());
            context_release(context);
            if (!wglDeleteContext(ctx))
                ERR("wglDeleteContext(%p) failed, last error %#lx.\n", ctx, GetLastError());
            return FALSE;
        }
    }

    context_gl->dc_has_format = TRUE;
    context_gl->needs_set = 1;
    context_gl->valid = 1;
    context_gl->gl_ctx = ctx;
    wined3d_gl_filter_add_context(ctx); /* WINESKIN */

    return TRUE;
}

HRESULT wined3d_context_gl_init(struct wined3d_context_gl *context_gl, struct wined3d_swapchain_gl *swapchain_gl)
{
    struct wined3d_context *context = &context_gl->c;
    const struct wined3d_d3d_info *d3d_info;
    const struct wined3d_gl_info *gl_info;
    struct wined3d_device *device;
    BOOL new_drawable;
    unsigned int i;

    TRACE("context_gl %p, swapchain %p.\n", context_gl, swapchain_gl);

    wined3d_context_init(&context_gl->c, &swapchain_gl->s);

    device = context->device;
    gl_info = &wined3d_adapter_gl(device->adapter)->gl_info;
    context_gl->gl_info = gl_info;
    d3d_info = context->d3d_info;

    context_gl->tid = GetCurrentThreadId();
    context_gl->window = context->swapchain->win_handle;
    if (context_gl->window == GetDesktopWindow())
    {
        TRACE("Swapchain is created on the desktop window, trying backup device context.\n");
        context_gl->dc = NULL;
    }
    else if (!(context_gl->dc = swapchain_gl->s.dc))
        WARN("Failed to retrieve device context, trying swapchain backup.\n");

    if (!context_gl->dc)
    {
        if (!(context_gl->dc = wined3d_device_gl_get_backup_dc(wined3d_device_gl(device))))
        {
            ERR("Failed to retrieve a device context.\n");
            return E_FAIL;
        }
        context_gl->dc_is_private = TRUE;
    }

    list_init(&context_gl->fbo_list);
    list_init(&context_gl->fbo_destroy_list);
    for (i = 0; i < ARRAY_SIZE(context_gl->fbo_hash); ++i) /* WINESKIN */
        list_init(&context_gl->fbo_hash[i]);

    list_init(&context_gl->occlusion_queries);
    list_init(&context_gl->fences);
    list_init(&context_gl->timestamp_queries);
    list_init(&context_gl->so_statistics_queries);
    list_init(&context_gl->pipeline_statistics_queries);
    list_init(&context_gl->pipeline_emu_parts); /* WINESKIN */

    for (i = 0; i < ARRAY_SIZE(context_gl->tex_unit_map); ++i)
        context_gl->tex_unit_map[i] = WINED3D_UNMAPPED_STAGE;
    for (i = 0; i < ARRAY_SIZE(context_gl->rev_tex_unit_map); ++i)
        context_gl->rev_tex_unit_map[i] = WINED3D_UNMAPPED_STAGE;
    if (gl_info->limits.graphics_samplers >= WINED3D_MAX_COMBINED_SAMPLERS)
    {
        /* Initialize the texture unit mapping to a 1:1 mapping. */
        unsigned int base, count;

        wined3d_gl_limits_get_texture_unit_range(&gl_info->limits, WINED3D_SHADER_TYPE_PIXEL, &base, &count);
        if (base + WINED3D_MAX_FRAGMENT_SAMPLERS > ARRAY_SIZE(context_gl->rev_tex_unit_map))
        {
            ERR("Unexpected texture unit base index %u.\n", base);
            goto fail;
        }
        for (i = 0; i < min(count, WINED3D_MAX_FRAGMENT_SAMPLERS); ++i)
        {
            context_gl->tex_unit_map[i] = base + i;
            context_gl->rev_tex_unit_map[base + i] = i;
        }

        wined3d_gl_limits_get_texture_unit_range(&gl_info->limits, WINED3D_SHADER_TYPE_VERTEX, &base, &count);
        if (base + WINED3D_MAX_VERTEX_SAMPLERS > ARRAY_SIZE(context_gl->rev_tex_unit_map))
        {
            ERR("Unexpected texture unit base index %u.\n", base);
            goto fail;
        }
        for (i = 0; i < min(count, WINED3D_MAX_VERTEX_SAMPLERS); ++i)
        {
            context_gl->tex_unit_map[WINED3D_MAX_FRAGMENT_SAMPLERS + i] = base + i;
            context_gl->rev_tex_unit_map[base + i] = WINED3D_MAX_FRAGMENT_SAMPLERS + i;
        }
    }

    if (!(context_gl->texture_type = calloc(gl_info->limits.combined_samplers,
            sizeof(*context_gl->texture_type))))
        goto fail;

    if (!wined3d_context_gl_create_wgl_ctx(context_gl, swapchain_gl, &new_drawable))
        goto fail;

    /* Set up the context defaults. */

    context_gl->draw_buffers_mask = context_generate_rt_mask(GL_BACK);

    if (!wined3d_context_gl_set_current(context_gl))
    {
        ERR("Cannot activate context to set up defaults.\n");
        context_release(context);
        wined3d_gl_filter_remove_context(context_gl->gl_ctx); /* WINESKIN */
        if (!wglDeleteContext(context_gl->gl_ctx))
            ERR("wglDeleteContext(%p) failed, last error %#lx.\n", context_gl->gl_ctx, GetLastError());
        goto fail;
    }

    if (context_debug_output_enabled(gl_info))
    {
        GL_EXTCALL(glDebugMessageCallback(wined3d_debug_callback, context));
        if (TRACE_ON(d3d_sync))
            gl_info->gl_ops.gl.p_glEnable(GL_DEBUG_OUTPUT_SYNCHRONOUS);
        GL_EXTCALL(glDebugMessageControl(GL_DONT_CARE, GL_DONT_CARE, GL_DONT_CARE, 0, NULL, GL_FALSE));
        if (ERR_ON(d3d))
        {
            GL_EXTCALL(glDebugMessageControl(GL_DONT_CARE, GL_DEBUG_TYPE_ERROR,
                    GL_DONT_CARE, 0, NULL, GL_TRUE));
        }
        if (FIXME_ON(d3d))
        {
            GL_EXTCALL(glDebugMessageControl(GL_DONT_CARE, GL_DEBUG_TYPE_DEPRECATED_BEHAVIOR,
                    GL_DONT_CARE, 0, NULL, GL_TRUE));
            GL_EXTCALL(glDebugMessageControl(GL_DONT_CARE, GL_DEBUG_TYPE_UNDEFINED_BEHAVIOR,
                    GL_DONT_CARE, 0, NULL, GL_TRUE));
            GL_EXTCALL(glDebugMessageControl(GL_DONT_CARE, GL_DEBUG_TYPE_PORTABILITY,
                    GL_DONT_CARE, 0, NULL, GL_TRUE));
        }
        if (WARN_ON(d3d_perf))
        {
            GL_EXTCALL(glDebugMessageControl(GL_DONT_CARE, GL_DEBUG_TYPE_PERFORMANCE,
                    GL_DONT_CARE, 0, NULL, GL_TRUE));
        }
    }

    if (gl_info->supported[WINED3D_GL_LEGACY_CONTEXT])
        gl_info->gl_ops.gl.p_glGetIntegerv(GL_AUX_BUFFERS, &context_gl->aux_buffers);

    TRACE("Setting up the screen\n");

    if (gl_info->supported[WINED3D_GL_LEGACY_CONTEXT])
    {
        gl_info->gl_ops.gl.p_glLightModeli(GL_LIGHT_MODEL_LOCAL_VIEWER, GL_TRUE);
        checkGLcall("glLightModeli(GL_LIGHT_MODEL_LOCAL_VIEWER, GL_TRUE);");

        gl_info->gl_ops.gl.p_glTexEnvf(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_COMBINE_EXT);
        checkGLcall("glTexEnvf(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_COMBINE_EXT);");

        gl_info->gl_ops.gl.p_glLightModeli(GL_LIGHT_MODEL_COLOR_CONTROL, GL_SEPARATE_SPECULAR_COLOR);
        checkGLcall("glLightModeli(GL_LIGHT_MODEL_COLOR_CONTROL, GL_SEPARATE_SPECULAR_COLOR);");
    }
    else
    {
        GLuint vao;

        GL_EXTCALL(glGenVertexArrays(1, &vao));
        GL_EXTCALL(glBindVertexArray(vao));
        checkGLcall("creating VAO");
    }

    gl_info->gl_ops.gl.p_glPixelStorei(GL_PACK_ALIGNMENT, device->surface_alignment);
    checkGLcall("glPixelStorei(GL_PACK_ALIGNMENT, device->surface_alignment);");
    gl_info->gl_ops.gl.p_glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    checkGLcall("glPixelStorei(GL_UNPACK_ALIGNMENT, 1);");

    if (gl_info->supported[NV_TEXTURE_SHADER2])
    {
        /* Set up the previous texture input for all shader units. This applies to bump mapping, and in d3d
         * the previous texture where to source the offset from is always unit - 1.
         */
        for (i = 1; i < gl_info->limits.ffp_textures; ++i)
        {
            wined3d_context_gl_active_texture(context_gl, gl_info, i);
            gl_info->gl_ops.gl.p_glTexEnvi(GL_TEXTURE_SHADER_NV,
                    GL_PREVIOUS_TEXTURE_INPUT_NV, GL_TEXTURE0_ARB + i - 1);
            checkGLcall("glTexEnvi(GL_TEXTURE_SHADER_NV, GL_PREVIOUS_TEXTURE_INPUT_NV, ...");
        }
    }
    if (gl_info->supported[ARB_FRAGMENT_PROGRAM])
    {
        /* MacOS(radeon X1600 at least, but most likely others too) refuses to draw if GLSL and ARBFP are
         * enabled, but the currently bound arbfp program is 0. Enabling ARBFP with prog 0 is invalid, but
         * GLSL should bypass this. This causes problems in programs that never use the fixed function pipeline,
         * because the ARBFP extension is enabled by the ARBFP pipeline at context creation, but no program
         * is ever assigned.
         *
         * So make sure a program is assigned to each context. The first real ARBFP use will set a different
         * program and the dummy program is destroyed when the context is destroyed.
         */
        static const char dummy_program[] =
                "!!ARBfp1.0\n"
                "MOV result.color, fragment.color.primary;\n"
                "END\n";
        GL_EXTCALL(glGenProgramsARB(1, &context_gl->dummy_arbfp_prog));
        GL_EXTCALL(glBindProgramARB(GL_FRAGMENT_PROGRAM_ARB, context_gl->dummy_arbfp_prog));
        GL_EXTCALL(glProgramStringARB(GL_FRAGMENT_PROGRAM_ARB,
                GL_PROGRAM_FORMAT_ASCII_ARB, strlen(dummy_program), dummy_program));
    }

    if (gl_info->supported[ARB_POINT_SPRITE])
    {
        /* The actual effect of D3DRS_POINTSPRITEENABLE is more accurately
         * congruent to GL_COORD_REPLACE_ARB. GL_POINT_SPRITE_ARB, when
         * disabled, affects point rasterization (which we do not want),
         * implicitly disables GL_COORD_REPLACE_ARB, and causes gl_PointCoord
         * to return an undefined value.
         *
         * We implement D3DRS_POINTSPRITEENABLE by altering the shader to read
         * from gl_PointCoord or from the actual texcoord, so we do not need
         * GL_COORD_REPLACE_ARB, nor do we need to dynamically toggle
         * GL_POINT_SPRITE_ARB. */

        gl_info->gl_ops.gl.p_glEnable(GL_POINT_SPRITE_ARB);

        for (i = 0; i < gl_info->limits.ffp_textures; ++i)
        {
            wined3d_context_gl_active_texture(context_gl, gl_info, i);
            gl_info->gl_ops.gl.p_glTexEnvi(GL_POINT_SPRITE_ARB, GL_COORD_REPLACE_ARB, GL_TRUE);
            checkGLcall("glTexEnvi(GL_POINT_SPRITE_ARB, GL_COORD_REPLACE_ARB, GL_TRUE)");
        }
    }

    if (!gl_info->supported[ARB_CLIP_CONTROL] && gl_info->supported[WINED3D_GL_VERSION_2_0])
    {
        GL_EXTCALL(glPointParameteri(GL_POINT_SPRITE_COORD_ORIGIN, GL_LOWER_LEFT));
        checkGLcall("glPointParameteri(GL_POINT_SPRITE_COORD_ORIGIN, GL_LOWER_LEFT)");
    }

    if (gl_info->supported[ARB_PROVOKING_VERTEX])
    {
        GL_EXTCALL(glProvokingVertex(GL_FIRST_VERTEX_CONVENTION));
    }
    else if (gl_info->supported[EXT_PROVOKING_VERTEX])
    {
        GL_EXTCALL(glProvokingVertexEXT(GL_FIRST_VERTEX_CONVENTION_EXT));
    }
    if (!(d3d_info->wined3d_creation_flags & WINED3D_NO_PRIMITIVE_RESTART))
    {
        if (gl_info->supported[ARB_ES3_COMPATIBILITY])
        {
            gl_info->gl_ops.gl.p_glEnable(GL_PRIMITIVE_RESTART_FIXED_INDEX);
            checkGLcall("enable GL_PRIMITIVE_RESTART_FIXED_INDEX");
            context_gl->restart_index_size = ~0u;
        }
        /* WINESKIN: see wined3d_context_gl_set_restart_index() */
        else if (gl_info->gl_ops.ext.p_glPrimitiveRestartIndex)
        {
            gl_info->gl_ops.gl.p_glEnable(GL_PRIMITIVE_RESTART);
            GL_EXTCALL(glPrimitiveRestartIndex(0xffffffff));
            checkGLcall("enable GL_PRIMITIVE_RESTART");
            context_gl->restart_index_size = ~0u;
        }
        else
        {
            FIXME("OpenGL implementation does not support GL_PRIMITIVE_RESTART_FIXED_INDEX.\n");
        }
    }
    if (!(d3d_info->wined3d_creation_flags & WINED3D_LEGACY_CUBEMAP_FILTERING)
            && gl_info->supported[ARB_SEAMLESS_CUBE_MAP])
    {
        gl_info->gl_ops.gl.p_glEnable(GL_TEXTURE_CUBE_MAP_SEAMLESS);
        checkGLcall("enable seamless cube map filtering");
    }
    if (gl_info->supported[ARB_CLIP_CONTROL])
        GL_EXTCALL(glPointParameteri(GL_POINT_SPRITE_COORD_ORIGIN, GL_LOWER_LEFT));

    /* If this happens to be the first context for the device, dummy textures
     * are not created yet. In that case, they will be created (and bound) by
     * create_dummy_textures right after this context is initialized. */
    if (wined3d_device_gl(device)->dummy_textures.tex_2d)
        wined3d_context_gl_bind_dummy_textures(context_gl);

    /* Initialise all rectangles to avoid resetting unused ones later. */
    gl_info->gl_ops.gl.p_glScissor(0, 0, 0, 0);
    checkGLcall("glScissor");

    /* WINESKIN: a window not yet on screen (a hidden video window, a context made before its window
     * is shown) has no drawable yet, and its default framebuffer is incomplete. */
    // if (new_drawable)
    if (new_drawable && gl_info->fbo_ops.glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE)
    {
        gl_info->gl_ops.gl.p_glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
        gl_info->gl_ops.gl.p_glClearDepth(1.0f);
        gl_info->gl_ops.gl.p_glClearStencil(0);
        gl_info->gl_ops.gl.p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
        checkGLcall("glClear");
    }
    return WINED3D_OK;

fail:
    free(context_gl->texture_type);
    return E_FAIL;
}

void wined3d_context_gl_destroy(struct wined3d_context_gl *context_gl)
{
    struct wined3d_device *device = context_gl->c.device;

    TRACE("Destroying context %p.\n", context_gl);

    wined3d_from_cs(device->cs);

    /* We delay destroying a context when it is active. The context_release()
     * function invokes wined3d_context_gl_destroy() again while leaving the
     * last level. */
    if (context_gl->level)
    {
        TRACE("Delaying destruction of context %p.\n", context_gl);
        context_gl->c.destroy_delayed = 1;
        /* FIXME: Get rid of a pointer to swapchain from wined3d_context. */
        context_gl->c.swapchain = NULL;
        context_gl->c.device = NULL;
        return;
    }

    device_context_remove(device, &context_gl->c);

    if (context_gl->c.current && context_gl->tid != GetCurrentThreadId())
    {
        struct wined3d_gl_info *gl_info;

        /* Make a copy of gl_info for wined3d_context_gl_cleanup() use, the
         * one in wined3d_adapter may go away in the meantime. */
        gl_info = malloc(sizeof(*gl_info));
        *gl_info = *context_gl->gl_info;
        context_gl->gl_info = gl_info;
        context_gl->c.destroyed = 1;

        return;
    }

    wined3d_context_gl_cleanup(context_gl);
    TlsSetValue(context_get_tls_idx(), NULL);
    free(context_gl);
}

const unsigned int *wined3d_context_gl_get_tex_unit_mapping(const struct wined3d_context_gl *context_gl,
        const struct wined3d_shader_version *shader_version, unsigned int *base, unsigned int *count)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;

    if (!shader_version)
    {
        *base = 0;
        *count = WINED3D_MAX_FFP_TEXTURES;
        return context_gl->tex_unit_map;
    }

    if (shader_version->major >= 4)
    {
        wined3d_gl_limits_get_texture_unit_range(&gl_info->limits, shader_version->type, base, count);
        return NULL;
    }

    switch (shader_version->type)
    {
        case WINED3D_SHADER_TYPE_PIXEL:
            *base = 0;
            *count = WINED3D_MAX_FRAGMENT_SAMPLERS;
            break;
        case WINED3D_SHADER_TYPE_VERTEX:
            *base = WINED3D_MAX_FRAGMENT_SAMPLERS;
            *count = WINED3D_MAX_VERTEX_SAMPLERS;
            break;
        default:
            ERR("Unhandled shader type %#x.\n", shader_version->type);
            *base = 0;
            *count = 0;
    }

    return context_gl->tex_unit_map;
}

static void wined3d_context_gl_get_rt_size(const struct wined3d_context_gl *context_gl, SIZE *size)
{
    const struct wined3d_texture *rt = context_gl->c.current_rt.texture;
    unsigned int level;

    if (rt->swapchain)
    {
        const struct wined3d_swapchain_desc *desc = &rt->swapchain->state.desc;

        if (!desc->windowed)
        {
            size->cx = desc->backbuffer_width;
            size->cy = desc->backbuffer_height;
        }
        else
        {
            RECT client_rect;
            GetClientRect(context_gl->window, &client_rect);
            size->cx = client_rect.right - client_rect.left;
            size->cy = client_rect.bottom - client_rect.top;
        }

        return;
    }

    level = context_gl->c.current_rt.sub_resource_idx % rt->level_count;
    size->cx = wined3d_texture_get_level_width(rt, level);
    size->cy = wined3d_texture_get_level_height(rt, level);
}

void wined3d_context_gl_enable_clip_distances(struct wined3d_context_gl *context_gl, uint32_t enable_mask)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    unsigned int clip_distance_count, i;
    uint32_t disable_mask, current_mask;

    clip_distance_count = gl_info->limits.user_clip_distances;
    disable_mask = ~enable_mask;
    enable_mask &= wined3d_mask_from_size(clip_distance_count);
    disable_mask &= wined3d_mask_from_size(clip_distance_count);
    current_mask = context_gl->c.clip_distance_mask;
    context_gl->c.clip_distance_mask = enable_mask;

    enable_mask &= ~current_mask;
    while (enable_mask)
    {
        i = wined3d_bit_scan(&enable_mask);
        gl_info->gl_ops.gl.p_glEnable(GL_CLIP_DISTANCE0 + i);
    }
    disable_mask &= current_mask;
    while (disable_mask)
    {
        i = wined3d_bit_scan(&disable_mask);
        gl_info->gl_ops.gl.p_glDisable(GL_CLIP_DISTANCE0 + i);
    }
    checkGLcall("toggle clip distances");
}

static inline BOOL is_rt_mask_onscreen(DWORD rt_mask)
{
    return rt_mask & (1u << 31);
}

static inline GLenum draw_buffer_from_rt_mask(DWORD rt_mask)
{
    return rt_mask & ~(1u << 31);
}

/* Context activation is done by the caller. */
static void wined3d_context_gl_apply_draw_buffers(struct wined3d_context_gl *context_gl, uint32_t rt_mask)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    GLenum draw_buffers[WINED3D_MAX_RENDER_TARGETS];

    if (!rt_mask)
    {
        gl_info->gl_ops.gl.p_glDrawBuffer(GL_NONE);
    }
    else if (is_rt_mask_onscreen(rt_mask))
    {
        gl_info->gl_ops.gl.p_glDrawBuffer(draw_buffer_from_rt_mask(rt_mask));
    }
    else
    {
        unsigned int i = 0;

        while (rt_mask)
        {
            if (rt_mask & 1)
                draw_buffers[i] = GL_COLOR_ATTACHMENT0 + i;
            else
                draw_buffers[i] = GL_NONE;

            rt_mask >>= 1;
            ++i;
        }

        if (gl_info->supported[ARB_DRAW_BUFFERS])
        {
            GL_EXTCALL(glDrawBuffers(i, draw_buffers));
        }
        else
        {
            gl_info->gl_ops.gl.p_glDrawBuffer(draw_buffers[0]);
        }
    }

    checkGLcall("apply draw buffers");
}

/* Context activation is done by the caller. */
void wined3d_context_gl_active_texture(struct wined3d_context_gl *context_gl,
        const struct wined3d_gl_info *gl_info, unsigned int unit)
{
    GL_EXTCALL(glActiveTexture(GL_TEXTURE0 + unit));
    checkGLcall("glActiveTexture");
    context_gl->active_texture = unit;
}

void wined3d_context_gl_bind_bo(struct wined3d_context_gl *context_gl, GLenum binding, GLuint name)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;

    if (binding == GL_ELEMENT_ARRAY_BUFFER)
        context_invalidate_state(&context_gl->c, STATE_INDEXBUFFER);

    GL_EXTCALL(glBindBuffer(binding, name));
}

/* WINESKIN: a new texture name. With the multithreaded OpenGL engine of macOS glGenTextures() waits
 * until the engine has run every command queued before it; a program that makes textures or views
 * every frame (Ghostrunner: a fifth of the command stream thread) waits for the engine each time. The
 * names come 64 at a time, from one call; they are names of the device's share group, so any of its
 * contexts may make them. The caller is the command stream thread, with the context current. */
GLuint wined3d_context_gl_gen_texture(struct wined3d_context_gl *context_gl)
{
    struct wined3d_device_gl *device_gl = wined3d_device_gl(context_gl->c.device);
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;

    if (!device_gl->texture_name_count)
    {
        gl_info->gl_ops.gl.p_glGenTextures(ARRAY_SIZE(device_gl->texture_names), device_gl->texture_names);
        checkGLcall("glGenTextures");
        device_gl->texture_name_count = ARRAY_SIZE(device_gl->texture_names);
    }
    return device_gl->texture_names[--device_gl->texture_name_count];
}

void wined3d_context_gl_bind_texture(struct wined3d_context_gl *context_gl, GLenum target, GLuint name)
{
    const struct wined3d_dummy_textures *textures = &wined3d_device_gl(context_gl->c.device)->dummy_textures;
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    GLenum old_texture_type;
    unsigned int unit;

    if (name)
        gl_info->gl_ops.gl.p_glBindTexture(target, name);
    else
        target = GL_NONE;

    unit = context_gl->active_texture;
    old_texture_type = context_gl->texture_type[unit];
    if (old_texture_type != target)
    {
        switch (old_texture_type)
        {
            case GL_NONE:
                /* nothing to do */
                break;
            case GL_TEXTURE_1D:
                gl_info->gl_ops.gl.p_glBindTexture(GL_TEXTURE_1D, textures->tex_1d);
                break;
            case GL_TEXTURE_1D_ARRAY:
                gl_info->gl_ops.gl.p_glBindTexture(GL_TEXTURE_1D_ARRAY, textures->tex_1d_array);
                break;
            case GL_TEXTURE_2D:
                gl_info->gl_ops.gl.p_glBindTexture(GL_TEXTURE_2D, textures->tex_2d);
                break;
            case GL_TEXTURE_2D_ARRAY:
                gl_info->gl_ops.gl.p_glBindTexture(GL_TEXTURE_2D_ARRAY, textures->tex_2d_array);
                break;
            case GL_TEXTURE_CUBE_MAP:
                gl_info->gl_ops.gl.p_glBindTexture(GL_TEXTURE_CUBE_MAP, textures->tex_cube);
                break;
            case GL_TEXTURE_CUBE_MAP_ARRAY:
                gl_info->gl_ops.gl.p_glBindTexture(GL_TEXTURE_CUBE_MAP_ARRAY, textures->tex_cube_array);
                break;
            case GL_TEXTURE_3D:
                gl_info->gl_ops.gl.p_glBindTexture(GL_TEXTURE_3D, textures->tex_3d);
                break;
            case GL_TEXTURE_BUFFER:
                gl_info->gl_ops.gl.p_glBindTexture(GL_TEXTURE_BUFFER, textures->tex_buffer);
                break;
            case GL_TEXTURE_2D_MULTISAMPLE:
                gl_info->gl_ops.gl.p_glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, textures->tex_2d_ms);
                break;
            case GL_TEXTURE_2D_MULTISAMPLE_ARRAY:
                gl_info->gl_ops.gl.p_glBindTexture(GL_TEXTURE_2D_MULTISAMPLE_ARRAY, textures->tex_2d_ms_array);
                break;
            default:
                ERR("Unexpected texture target %#x.\n", old_texture_type);
        }

        context_gl->texture_type[unit] = target;
    }

    checkGLcall("bind texture");
}

static void wined3d_context_gl_poll_fences(struct wined3d_context_gl *context_gl)
{
    struct wined3d_device_gl *device_gl = wined3d_device_gl(context_gl->c.device);
    struct wined3d_command_fence_gl *f;
    SIZE_T i;

    for (i = 0; i < context_gl->submitted.fence_count; ++i)
    {
        f = &context_gl->submitted.fences[i];

        if (f->id > device_gl->completed_fence_id)
        {
            if (wined3d_fence_test(f->fence, &device_gl->d, 0) != WINED3D_FENCE_OK)
                continue;
            device_gl->completed_fence_id = f->id;
        }

        wined3d_fence_destroy(f->fence);
        if (i != context_gl->submitted.fence_count - 1)
            *f = context_gl->submitted.fences[context_gl->submitted.fence_count - 1];
        --context_gl->submitted.fence_count;
    }
}

static void wined3d_device_gl_free_memory(struct wined3d_device_gl *device_gl, struct wined3d_allocator_block *block)
{
    assert(block->chunk->allocator == &device_gl->allocator);
    wined3d_device_gl_allocator_lock(device_gl);
    wined3d_allocator_block_free(block);
    wined3d_device_gl_allocator_unlock(device_gl);
}

static void wined3d_context_gl_cleanup_resources(struct wined3d_context_gl *context_gl)
{
    struct wined3d_device_gl *device_gl = wined3d_device_gl(context_gl->c.device);
    struct wined3d_retired_block_gl *r, *blocks;
    SIZE_T count, i = 0;
    uint64_t id;

    wined3d_context_gl_poll_fences(context_gl);
    id = device_gl->completed_fence_id;

    blocks = device_gl->retired_blocks;
    count = device_gl->retired_block_count;
    while (i < count)
    {
        r = &blocks[i];

        if (r->fence_id > id)
        {
            ++i;
            continue;
        }

        wined3d_device_gl_free_memory(device_gl, r->block);
        if (i != --count)
            *r = blocks[count];
    }
    device_gl->retired_block_count = count;
}

void wined3d_context_gl_wait_command_fence(struct wined3d_context_gl *context_gl, uint64_t id)
{
    struct wined3d_device_gl *device_gl = wined3d_device_gl(context_gl->c.device);
    enum wined3d_fence_result ret;
    SIZE_T i;

    if (id <= device_gl->completed_fence_id
            || id > device_gl->current_fence_id) /* In case the fence ID wrapped. */
        return;

    for (i = 0; i < context_gl->submitted.fence_count; ++i)
    {
        if (context_gl->submitted.fences[i].id != id)
            continue;

        if ((ret = wined3d_fence_wait(context_gl->submitted.fences[i].fence, &device_gl->d)) != WINED3D_FENCE_OK)
            ERR("Failed to wait for command fence with id 0x%s, ret %#x.\n", wine_dbgstr_longlong(id), ret);
        wined3d_context_gl_cleanup_resources(context_gl);
        return;
    }

    ERR("Failed to find fence for command fence with id 0x%s.\n", wine_dbgstr_longlong(id));
}

void wined3d_context_gl_submit_command_fence(struct wined3d_context_gl *context_gl)
{
    wined3d_context_gl_issue_command_fence(context_gl); /* WINESKIN */
    wined3d_context_gl_cleanup_resources(context_gl);
}

/* WINESKIN: the fence of wined3d_context_gl_submit_command_fence() without its test of the fences issued before:
 * a test waits until macOS's multithreaded OpenGL engine has run every call queued before it. */
void wined3d_context_gl_issue_command_fence(struct wined3d_context_gl *context_gl)
{
    struct wined3d_device_gl *device_gl = wined3d_device_gl(context_gl->c.device);
    struct wined3d_command_fence_gl *f;
    HRESULT hr;

    if (!wined3d_array_reserve((void **)&context_gl->submitted.fences, &context_gl->submitted.fences_size,
            context_gl->submitted.fence_count + 1, sizeof(*context_gl->submitted.fences)))
        ERR("Failed to grow submitted command buffer array.\n");

    f = &context_gl->submitted.fences[context_gl->submitted.fence_count++];
    f->id = device_gl->current_fence_id;
    if (FAILED(hr = wined3d_fence_create(&device_gl->d, &f->fence)))
        ERR("Failed to create fence, hr %#lx.\n", hr);
    wined3d_fence_issue(f->fence, &device_gl->d);

    /* We don't expect this to ever happen, but handle it anyway. */
    if (!++device_gl->current_fence_id)
    {
        wined3d_context_gl_wait_command_fence(context_gl, device_gl->current_fence_id - 1);
        device_gl->completed_fence_id = 0;
        device_gl->current_fence_id = 1;
    }
    device_gl->retired_bo_size = 0;
}

static void wined3d_context_gl_destroy_allocator_block(struct wined3d_context_gl *context_gl,
        struct wined3d_allocator_block *block, uint64_t fence_id)
{
    struct wined3d_device_gl *device_gl = wined3d_device_gl(context_gl->c.device);
    struct wined3d_retired_block_gl *r;

    if (device_gl->completed_fence_id >= fence_id)
    {
        wined3d_device_gl_free_memory(device_gl, block);
        TRACE("Freed block %p.\n", block);
        return;
    }

    if (!wined3d_array_reserve((void **)&device_gl->retired_blocks,
            &device_gl->retired_blocks_size, device_gl->retired_block_count + 1,
            sizeof(*device_gl->retired_blocks)))
    {
        ERR("Leaking block %p.\n", block);
        return;
    }

    r = &device_gl->retired_blocks[device_gl->retired_block_count++];
    r->block = block;
    r->fence_id = fence_id;
}

/* WINESKIN: without ARB_buffer_storage, a chunk holds the buffer objects that share an OpenGL buffer
 * (wined3d_buffer_gl_shares_bo()), which are never mapped. */
GLuint wined3d_context_gl_allocate_vram_chunk_buffer(struct wined3d_context_gl *context_gl,
        unsigned int pool, size_t size)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    GLbitfield flags;
    GLenum binding;
    GLuint id = 0;

    TRACE("context_gl %p, pool %u, size %Iu.\n", context_gl, pool, size);

    GL_EXTCALL(glGenBuffers(1, &id));
    if (!id)
    {
        checkGLcall("buffer object creation");
        return 0;
    }
    binding = wined3d_device_gl_get_memory_type_binding(pool);
    wined3d_context_gl_bind_bo(context_gl, binding, id);

    if (!gl_info->supported[ARB_BUFFER_STORAGE]) /* WINESKIN */
    {
        GL_EXTCALL(glBufferData(binding, size, NULL, GL_STATIC_DRAW));
        checkGLcall("buffer object creation");
        TRACE("Created buffer object %u.\n", id);
        return id;
    }

    flags = wined3d_device_gl_get_memory_type_flags(pool) | GL_DYNAMIC_STORAGE_BIT;
    if (flags & (GL_MAP_READ_BIT | GL_MAP_WRITE_BIT))
        flags |= GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT;
    GL_EXTCALL(glBufferStorage(binding, size, NULL, flags));

    checkGLcall("buffer object creation");

    TRACE("Created buffer object %u.\n", id);

    return id;
}

static void *wined3d_allocator_chunk_gl_map(struct wined3d_allocator_chunk_gl *chunk_gl,
        struct wined3d_context_gl *context_gl)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    void *map_ptr;

    TRACE("chunk %p, gl_buffer %u, map_ptr %p.\n", chunk_gl, chunk_gl->gl_buffer, chunk_gl->c.map_ptr);

    wined3d_allocator_chunk_gl_lock(chunk_gl);

    if (!chunk_gl->c.map_ptr)
    {
        unsigned int flags = wined3d_device_gl_get_memory_type_flags(chunk_gl->memory_type) & ~GL_CLIENT_STORAGE_BIT;
        GLenum binding = wined3d_device_gl_get_memory_type_binding(chunk_gl->memory_type);

        flags |= GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT;
        if (!(flags & GL_MAP_READ_BIT))
            flags |= GL_MAP_UNSYNCHRONIZED_BIT;
        if (flags & GL_MAP_WRITE_BIT)
            flags |= GL_MAP_FLUSH_EXPLICIT_BIT;
        wined3d_context_gl_bind_bo(context_gl, binding, chunk_gl->gl_buffer);
        chunk_gl->c.map_ptr = GL_EXTCALL(glMapBufferRange(binding,
                0, WINED3D_ALLOCATOR_CHUNK_SIZE, flags));
        if (!chunk_gl->c.map_ptr)
        {
            wined3d_allocator_chunk_gl_unlock(chunk_gl);
            ERR("Failed to map chunk memory.\n");
            return NULL;
        }

        adapter_adjust_mapped_memory(context_gl->c.device->adapter, WINED3D_ALLOCATOR_CHUNK_SIZE);
    }

    ++chunk_gl->c.map_count;
    map_ptr = chunk_gl->c.map_ptr;

    wined3d_allocator_chunk_gl_unlock(chunk_gl);

    return map_ptr;
}

static void wined3d_allocator_chunk_gl_unmap(struct wined3d_allocator_chunk_gl *chunk_gl,
        struct wined3d_context_gl *context_gl)
{
    GLenum binding = wined3d_device_gl_get_memory_type_binding(chunk_gl->memory_type);
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;

    TRACE("chunk_gl %p, context_gl %p.\n", chunk_gl, context_gl);

    wined3d_allocator_chunk_gl_lock(chunk_gl);

    if (!--chunk_gl->c.map_count)
    {
        wined3d_context_gl_bind_bo(context_gl, binding, chunk_gl->gl_buffer);
        GL_EXTCALL(glUnmapBuffer(binding));
        chunk_gl->c.map_ptr = NULL;

        adapter_adjust_mapped_memory(context_gl->c.device->adapter, -WINED3D_ALLOCATOR_CHUNK_SIZE);
    }

    wined3d_allocator_chunk_gl_unlock(chunk_gl);
}

/* WINESKIN: moves a buffer object that shares an OpenGL buffer with others (wined3d_buffer_gl_shares_bo()) into an
 * OpenGL buffer of its own, for a mapping or an indirect draw that reads it as its index buffer. The contents are
 * copied on the GPU; the part of the shared buffer is freed once the GPU is done with it. */
void wined3d_context_gl_unshare_bo(struct wined3d_context_gl *context_gl, struct wined3d_bo_gl *bo)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct wined3d_bo_user *bo_user;
    GLuint id = 0;

    if (!bo->memory || gl_info->supported[ARB_BUFFER_STORAGE])
        return;

    TRACE("bo %p, GL buffer %u, offset %#Ix, size %#Ix.\n", bo, bo->id, bo->b.buffer_offset, bo->size);

    GL_EXTCALL(glGenBuffers(1, &id));
    if (!id)
    {
        ERR("Failed to create a buffer object.\n");
        return;
    }
    GL_EXTCALL(glBindBuffer(GL_COPY_WRITE_BUFFER, id));
    GL_EXTCALL(glBufferData(GL_COPY_WRITE_BUFFER, bo->size, NULL, bo->usage));
    GL_EXTCALL(glBindBuffer(GL_COPY_READ_BUFFER, bo->id));
    GL_EXTCALL(glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, bo->b.buffer_offset, 0, bo->size));
    checkGLcall("unshare buffer object");
    wined3d_context_gl_reference_bo(context_gl, bo);
    wined3d_context_gl_destroy_allocator_block(context_gl, bo->memory, bo->command_fence_id);

    bo->memory = NULL;
    bo->id = id;
    bo->b.buffer_offset = 0;
    bo->b.memory_offset = 0;
    LIST_FOR_EACH_ENTRY(bo_user, &bo->b.users, struct wined3d_bo_user, entry)
        bo_user->valid = false;
    list_init(&bo->b.users);
    /* the vertex and index buffer bindings name the shared buffer */
    device_invalidate_state(context_gl->c.device, STATE_STREAMSRC);
    device_invalidate_state(context_gl->c.device, STATE_INDEXBUFFER);
}

static void *wined3d_bo_gl_map(struct wined3d_bo_gl *bo, struct wined3d_context_gl *context_gl, uint32_t flags)
{
    struct wined3d_device_gl *device_gl = wined3d_device_gl(context_gl->c.device);
    const struct wined3d_gl_info *gl_info;
    struct wined3d_bo_user *bo_user;
    struct wined3d_bo_gl tmp;

    if (flags & WINED3D_MAP_NOOVERWRITE)
        goto map;

    if ((flags & WINED3D_MAP_DISCARD) && bo->command_fence_id > device_gl->completed_fence_id)
    {
        if (wined3d_device_gl_create_bo(device_gl, context_gl, bo->size,
                bo->binding, bo->usage, bo->b.coherent, bo->flags, &tmp))
        {
            LIST_FOR_EACH_ENTRY(bo_user, &bo->b.users, struct wined3d_bo_user, entry)
                bo_user->valid = false;
            list_init(&bo->b.users);

            wined3d_bo_mirror_move(&tmp.b, &bo->b); /* WINESKIN: cb_uniforms_gl.c */
            wined3d_context_gl_destroy_bo(context_gl, bo);
            *bo = tmp;
            list_init(&bo->b.users);

            goto map;
        }

        ERR("Failed to create new buffer object.\n");
    }

    if (context_gl->c.d3d_info->fences)
    {
        if (bo->command_fence_id == device_gl->current_fence_id)
            wined3d_context_gl_submit_command_fence(context_gl);
        wined3d_context_gl_wait_command_fence(context_gl, bo->command_fence_id);
    }

map:
    if (bo->b.map_ptr)
        return bo->b.map_ptr;

    wined3d_context_gl_unshare_bo(context_gl, bo); /* WINESKIN */

    if (bo->memory)
    {
        struct wined3d_allocator_chunk_gl *chunk_gl = wined3d_allocator_chunk_gl(bo->memory->chunk);

        if (!(bo->b.map_ptr = wined3d_allocator_chunk_gl_map(chunk_gl, context_gl)))
            ERR("Failed to map chunk.\n");
        return bo->b.map_ptr;
    }

    gl_info = context_gl->gl_info;
    wined3d_context_gl_bind_bo(context_gl, bo->binding, bo->id);

    if (gl_info->supported[ARB_BUFFER_STORAGE])
    {
        GLbitfield gl_flags;

        /* When mapping the bo persistently, we need to use the access flags
         * used to create the bo, instead of the access flags passed to the
         * map call. Otherwise, if for example the initial map call that
         * caused the bo to be persistently mapped was a read-only map,
         * subsequent write access to the bo would be undefined.
         *
         * Note that we use GL_MAP_PERSISTENT_BIT for non-persistent maps here
         * as well, in order to allow draws to succeed while referenced buffer
         * resources are mapped. On the other hand, we don't want to use the
         * access flags used to create the bo for non-persistent maps, because
         * that may imply dropping GL_MAP_UNSYNCHRONIZED_BIT. */
        gl_flags = bo->flags & ~GL_CLIENT_STORAGE_BIT;
        if (!(gl_flags & GL_MAP_READ_BIT))
            gl_flags |= GL_MAP_UNSYNCHRONIZED_BIT;
        if (gl_flags & GL_MAP_WRITE_BIT)
            gl_flags |= GL_MAP_FLUSH_EXPLICIT_BIT;
        gl_flags |= GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT;

        bo->b.map_ptr = GL_EXTCALL(glMapBufferRange(bo->binding, 0, bo->size, gl_flags));
    }
    else if (gl_info->supported[ARB_MAP_BUFFER_RANGE])
    {
        bo->b.map_ptr = GL_EXTCALL(glMapBufferRange(bo->binding, 0, bo->size, wined3d_resource_gl_map_flags(bo, flags)));
    }
    else
    {
        bo->b.map_ptr = GL_EXTCALL(glMapBuffer(bo->binding, wined3d_resource_gl_legacy_map_flags(flags)));
    }

    if (bo->b.map_ptr)
        adapter_adjust_mapped_memory(device_gl->d.adapter, bo->size);

    wined3d_context_gl_bind_bo(context_gl, bo->binding, 0);
    checkGLcall("Map buffer object");

    return bo->b.map_ptr;
}

static void wined3d_bo_gl_unmap(struct wined3d_bo_gl *bo, struct wined3d_context_gl *context_gl)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;

    if (context_gl->c.d3d_info->persistent_map
            && context_gl->c.device->adapter->mapped_size <= MAX_PERSISTENT_MAPPED_BYTES)
    {
        TRACE("Not unmapping BO %p.\n", bo);
        return;
    }

    wined3d_device_bo_map_lock(context_gl->c.device);
    /* The mapping is still in use by the client (viz. for an accelerated
     * NOOVERWRITE map). The client will trigger another unmap request when the
     * d3d application requests to unmap the BO. */
    if (bo->b.client_map_count)
    {
        wined3d_device_bo_map_unlock(context_gl->c.device);
        assert(context_gl->c.d3d_info->persistent_map);
        TRACE("BO %p is still in use by a client thread; not unmapping.\n", bo);
        return;
    }
    bo->b.map_ptr = NULL;
    wined3d_device_bo_map_unlock(context_gl->c.device);

    if (bo->memory)
    {
        struct wined3d_allocator_chunk_gl *chunk_gl = wined3d_allocator_chunk_gl(bo->memory->chunk);

        wined3d_allocator_chunk_gl_unmap(chunk_gl, context_gl);
        return;
    }

    wined3d_context_gl_bind_bo(context_gl, bo->binding, bo->id);
    GL_EXTCALL(glUnmapBuffer(bo->binding));
    wined3d_context_gl_bind_bo(context_gl, bo->binding, 0);
    checkGLcall("Unmap buffer object");

    adapter_adjust_mapped_memory(context_gl->c.device->adapter, -bo->size);
}

void *wined3d_context_gl_map_bo_address(struct wined3d_context_gl *context_gl,
        const struct wined3d_bo_address *data, size_t size, uint32_t flags)
{
    struct wined3d_bo *bo;
    void *map_ptr;

    if (!(bo = data->buffer_object))
        return data->addr;

    wined3d_bo_gl_update_stale(context_gl, wined3d_bo_gl(bo)); /* WINESKIN: cb_uniforms_gl.c */
    if (flags & WINED3D_MAP_WRITE) /* WINESKIN: see struct wined3d_bo */
    {
        uint32_t old_serial = bo->cl_serial;

        ++bo->content_serial;
        bo->cl_serial = wined3d_cl_new_serial();
        wined3d_bo_mirror_map(bo, old_serial); /* cb_uniforms_gl.c */
    }

    if (!(map_ptr = wined3d_bo_gl_map(wined3d_bo_gl(bo), context_gl, flags)))
    {
        ERR("Failed to map bo.\n");
        return NULL;
    }

    return (uint8_t *)map_ptr + bo->buffer_offset + (uintptr_t)data->addr;
}

static void flush_bo_ranges(struct wined3d_context_gl *context_gl, const struct wined3d_const_bo_address *data,
        unsigned int range_count, const struct wined3d_range *ranges)
{
    const struct wined3d_gl_info *gl_info;
    struct wined3d_bo_gl *bo;
    unsigned int i;

    if (!data->buffer_object || data->buffer_object->coherent)
        return;
    bo = wined3d_bo_gl(data->buffer_object);

    gl_info = context_gl->gl_info;
    wined3d_context_gl_bind_bo(context_gl, bo->binding, bo->id);

    if (gl_info->supported[ARB_MAP_BUFFER_RANGE])
    {
        /* The offset passed to glFlushMappedBufferRange() is relative to the
         * mapped range, but we map the whole buffer anyway. */
        for (i = 0; i < range_count; ++i)
        {
            GL_EXTCALL(glFlushMappedBufferRange(bo->binding,
                    bo->b.buffer_offset + (uintptr_t)data->addr + ranges[i].offset, ranges[i].size));
        }
    }
    else if (gl_info->supported[APPLE_FLUSH_BUFFER_RANGE])
    {
        for (i = 0; i < range_count; ++i)
        {
            GL_EXTCALL(glFlushMappedBufferRangeAPPLE(bo->binding,
                    bo->b.buffer_offset + (uintptr_t)data->addr + ranges[i].offset, ranges[i].size));
            checkGLcall("glFlushMappedBufferRangeAPPLE");
        }
    }

    wined3d_context_gl_bind_bo(context_gl, bo->binding, 0);
    checkGLcall("Flush buffer object");
}

void wined3d_context_gl_unmap_bo_address(struct wined3d_context_gl *context_gl,
        const struct wined3d_bo_address *data, unsigned int range_count, const struct wined3d_range *ranges)
{
    struct wined3d_bo_gl *bo;

    if (!data->buffer_object)
        return;
    bo = wined3d_bo_gl(data->buffer_object);

    assert(bo->b.map_ptr);

    wined3d_bo_gl_mirror_unmap(bo, data, range_count, ranges); /* WINESKIN: cb_uniforms_gl.c */
    flush_bo_ranges(context_gl, wined3d_const_bo_address(data), range_count, ranges);
    wined3d_bo_gl_unmap(bo, context_gl);
}

void wined3d_context_gl_flush_bo_address(struct wined3d_context_gl *context_gl,
        const struct wined3d_const_bo_address *data, size_t size)
{
    struct wined3d_range range;

    TRACE("context_gl %p, data %s, size %Iu.\n", context_gl, debug_const_bo_address(data), size);

    range.offset = (uintptr_t)data->addr;
    range.size = size;

    flush_bo_ranges(context_gl, data, 1, &range);
}

/* WINESKIN: the last draw that may have stored to "bo" through the NVIDIA fast path (wined3d_bo_gl.nvfp_fence_id)
 * has not completed. */
static bool wined3d_bo_gl_nvfp_pending(const struct wined3d_context_gl *context_gl, const struct wined3d_bo_gl *bo)
{
    const struct wined3d_device_gl *device_gl = wined3d_device_gl(context_gl->c.device);

    return bo->nvfp_fence_id && bo->nvfp_fence_id > device_gl->completed_fence_id && context_gl->c.d3d_info->fences;
}

/* WINESKIN: orders a draw after the stores the NVIDIA fast path made in earlier draws (wined3d_context_gl.nvfp_barrier).
 * The driver sees such a draw only read its buffers, so it orders nothing after it: a later draw reading the same
 * memory as a texture, vertices, indices or through the fast path can see older contents, with a flush, a fence or
 * nothing between the two (~/WineskinTests/nvexpand/probes, order.c; with glFinish too where the texture cache
 * keeps a line), and never with a texture barrier. Direct3D makes a draw's writes visible to the next draw. */
void wined3d_context_gl_order_nvfp_draw(struct wined3d_context_gl *context_gl)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;

    if (!context_gl->nvfp_barrier)
        return;
    context_gl->nvfp_barrier = false;
    if (gl_info->supported[NV_TEXTURE_BARRIER])
        GL_EXTCALL(glTextureBarrierNV());
    else if (gl_info->supported[ARB_TEXTURE_BARRIER])
        GL_EXTCALL(glTextureBarrier());
}

/* WINESKIN: orders a transfer on the GPU from "bo" after the stores the NVIDIA fast path has in flight to it. A texture
 * barrier does it on the GPU; without one the CPU waits for them. */
static void wined3d_context_gl_order_nvfp_bo(struct wined3d_context_gl *context_gl, const struct wined3d_bo_gl *bo)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct wined3d_device_gl *device_gl = wined3d_device_gl(context_gl->c.device);

    if (!wined3d_bo_gl_nvfp_pending(context_gl, bo))
        return;
    if (gl_info->supported[NV_TEXTURE_BARRIER])
    {
        GL_EXTCALL(glTextureBarrierNV());
        return;
    }
    if (bo->nvfp_fence_id == device_gl->current_fence_id)
        wined3d_context_gl_submit_command_fence(context_gl);
    wined3d_context_gl_wait_command_fence(context_gl, bo->nvfp_fence_id);
}

/* WINESKIN: reads a range of a buffer object the NVIDIA fast path has stored to. OpenGL does not know of these stores and
 * can return an older copy of the buffer it keeps on the CPU, so the range is copied on the GPU into a buffer of its own
 * first, which OpenGL knows to have been written. */
static void wined3d_context_gl_read_nvfp_bo(struct wined3d_context_gl *context_gl, const struct wined3d_bo_gl *bo,
        size_t offset, size_t size, void *data)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    GLuint copy;

    GL_EXTCALL(glGenBuffers(1, &copy));
    GL_EXTCALL(glBindBuffer(GL_COPY_READ_BUFFER, bo->id));
    GL_EXTCALL(glBindBuffer(GL_COPY_WRITE_BUFFER, copy));
    GL_EXTCALL(glBufferData(GL_COPY_WRITE_BUFFER, size, NULL, GL_STREAM_READ));
    GL_EXTCALL(glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, offset, 0, size));
    GL_EXTCALL(glGetBufferSubData(GL_COPY_WRITE_BUFFER, 0, size, data));
    GL_EXTCALL(glDeleteBuffers(1, &copy));
    checkGLcall("fast path buffer read");
}

/* WINESKIN: glBufferSubData(). macOS's multithreaded OpenGL engine copies an upload into its queue, but it waits for its thread to run
 * everything queued before (as long as a frame's draws take) where one upload is "large" (64 KB or more) or the uploads
 * queued come to 1-2 MB: 28 % of the command stream thread's time in Ori and the Blind Forest while a scene streams in. Pieces of
 * 8 KB use the queue best. From 64 KB on, the data goes into a staging buffer with one glBufferData() call, which copies it
 * without waiting whatever its size, and is copied on the GPU, in order with the draws.
 * ~/WineskinTests/perf/tools/mtupload: mtlarge (by size and piece), mtlarge4 (2-8 MB), mtinflight (a buffer the GPU still reads). */
void wined3d_context_gl_buffer_sub_data(struct wined3d_context_gl *context_gl, GLenum target, GLintptr offset,
        GLsizeiptr size, const void *data)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    const BYTE *src = data;

    if (size >= WINED3D_GL_UPLOAD_STAGING && gl_info->supported[ARB_COPY_BUFFER])
    {
        if (!context_gl->upload_staging)
            GL_EXTCALL(glGenBuffers(1, &context_gl->upload_staging));
        GL_EXTCALL(glBindBuffer(GL_COPY_READ_BUFFER, context_gl->upload_staging));
        GL_EXTCALL(glBufferData(GL_COPY_READ_BUFFER, size, data, GL_STREAM_COPY));
        GL_EXTCALL(glCopyBufferSubData(GL_COPY_READ_BUFFER, target, 0, offset, size));
        return;
    }

    while (size > WINED3D_GL_UPLOAD_PIECE)
    {
        GL_EXTCALL(glBufferSubData(target, offset, WINED3D_GL_UPLOAD_PIECE, src));
        offset += WINED3D_GL_UPLOAD_PIECE;
        src += WINED3D_GL_UPLOAD_PIECE;
        size -= WINED3D_GL_UPLOAD_PIECE;
    }
    GL_EXTCALL(glBufferSubData(target, offset, size, src));
}

/* WINESKIN: the first half of a read of "size" bytes of a buffer object from "offset" that waits for nothing: the bytes
 * are copied on the GPU, in the order of the commands, into a buffer of their own, whose name is returned.
 * wined3d_context_gl_end_bo_read() fetches them once the GPU has got that far (a fence issued after this call
 * says when). See wined3d_buffer_read_async(). */
GLuint wined3d_context_gl_begin_bo_read(struct wined3d_context_gl *context_gl, struct wined3d_bo_gl *bo,
        unsigned int offset, unsigned int size)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    GLuint id = 0;

    if (context_gl->c.transform_feedback_active
            && wined3d_context_is_graphics_state_dirty(&context_gl->c, STATE_STREAM_OUTPUT))
        wined3d_context_gl_end_transform_feedback(context_gl);
    wined3d_bo_gl_update_stale(context_gl, bo);
    wined3d_context_gl_order_nvfp_bo(context_gl, bo);

    GL_EXTCALL(glGenBuffers(1, &id));
    GL_EXTCALL(glBindBuffer(GL_COPY_WRITE_BUFFER, id));
    GL_EXTCALL(glBufferData(GL_COPY_WRITE_BUFFER, size, NULL, GL_STREAM_READ));
    GL_EXTCALL(glBindBuffer(GL_COPY_READ_BUFFER, bo->id));
    GL_EXTCALL(glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, bo->b.buffer_offset + offset, 0, size));
    checkGLcall("copy for a later read");
    wined3d_context_gl_reference_bo(context_gl, bo);
    return id;
}

/* WINESKIN: the second half: the bytes, and the end of the buffer that held them. */
void wined3d_context_gl_end_bo_read(struct wined3d_context_gl *context_gl, GLuint id, unsigned int size, void *data)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;

    GL_EXTCALL(glBindBuffer(GL_COPY_READ_BUFFER, id));
    if (data)
        GL_EXTCALL(glGetBufferSubData(GL_COPY_READ_BUFFER, 0, size, data));
    GL_EXTCALL(glBindBuffer(GL_COPY_READ_BUFFER, 0));
    GL_EXTCALL(glDeleteBuffers(1, &id));
    checkGLcall("read of a copy");
}

void wined3d_context_gl_copy_bo_address(struct wined3d_context_gl *context_gl,
        const struct wined3d_bo_address *dst, const struct wined3d_bo_address *src,
        unsigned int range_count, const struct wined3d_range *ranges, uint32_t map_flags)
{
    const struct wined3d_gl_info *gl_info;
    struct wined3d_bo_gl *src_bo, *dst_bo;
    BYTE *dst_ptr, *src_ptr;
    unsigned int i;
    uint32_t cl_serial = 0; /* WINESKIN */

    gl_info = context_gl->gl_info;
    src_bo = src->buffer_object ? wined3d_bo_gl(src->buffer_object) : NULL;
    dst_bo = dst->buffer_object ? wined3d_bo_gl(dst->buffer_object) : NULL;

    /* WINESKIN: transform feedback stays active after a draw until the next draw applies the stream-output
     * state. Once the targets have changed, it ends before a copy, so the copy reads what the draws wrote. */
    if (context_gl->c.transform_feedback_active
            && wined3d_context_is_graphics_state_dirty(&context_gl->c, STATE_STREAM_OUTPUT))
        wined3d_context_gl_end_transform_feedback(context_gl);
    if (src_bo) /* WINESKIN: cb_uniforms_gl.c */
        wined3d_bo_gl_update_stale(context_gl, src_bo);
    if (src_bo) /* WINESKIN: see wined3d_bo_gl.nvfp_fence_id */
        wined3d_context_gl_order_nvfp_bo(context_gl, src_bo);
    if (dst_bo) /* WINESKIN: see struct wined3d_bo */
    {
        ++dst_bo->b.content_serial;
        cl_serial = dst_bo->b.cl_serial;
        dst_bo->b.cl_serial = wined3d_cl_new_serial();
    }

    if (dst_bo && src_bo)
    {
        wined3d_bo_gl_update_stale(context_gl, dst_bo); /* WINESKIN: cb_uniforms_gl.c */
        if (gl_info->supported[ARB_COPY_BUFFER])
        {
            GL_EXTCALL(glBindBuffer(GL_COPY_READ_BUFFER, src_bo->id));
            GL_EXTCALL(glBindBuffer(GL_COPY_WRITE_BUFFER, dst_bo->id));

            for (i = 0; i < range_count; ++i)
                GL_EXTCALL(glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER,
                        src_bo->b.buffer_offset + (GLintptr)src->addr + ranges[i].offset,
                        dst_bo->b.buffer_offset + (GLintptr)dst->addr + ranges[i].offset, ranges[i].size));
            checkGLcall("direct buffer copy");
            wined3d_bo_gl_mirror_copy(dst_bo, cl_serial, (uintptr_t)dst->addr, /* WINESKIN: cb_uniforms_gl.c */
                    src_bo, (uintptr_t)src->addr, range_count, ranges);

            wined3d_context_gl_reference_bo(context_gl, src_bo);
            wined3d_context_gl_reference_bo(context_gl, dst_bo);
        }
        else
        {
            src_ptr = wined3d_context_gl_map_bo_address(context_gl, src,
                    src_bo->size - (uintptr_t)src->addr, WINED3D_MAP_READ);
            dst_ptr = wined3d_context_gl_map_bo_address(context_gl, dst,
                    dst_bo->size - (uintptr_t)dst->addr, map_flags);

            for (i = 0; i < range_count; ++i)
                memcpy(dst_ptr + ranges[i].offset, src_ptr + ranges[i].offset, ranges[i].size);

            wined3d_context_gl_unmap_bo_address(context_gl, dst, range_count, ranges);
            wined3d_context_gl_unmap_bo_address(context_gl, src, 0, NULL);
        }
    }
    else if (!dst_bo && src_bo && src_bo->nvfp_fence_id && gl_info->supported[ARB_COPY_BUFFER]) /* WINESKIN */
    {
        for (i = 0; i < range_count; ++i)
            wined3d_context_gl_read_nvfp_bo(context_gl, src_bo, src_bo->b.buffer_offset + (uintptr_t)src->addr
                    + ranges[i].offset, ranges[i].size, dst->addr + ranges[i].offset);
    }
    else if (!dst_bo && src_bo)
    {
        wined3d_context_gl_bind_bo(context_gl, src_bo->binding, src_bo->id);
        for (i = 0; i < range_count; ++i)
            GL_EXTCALL(glGetBufferSubData(src_bo->binding,
                    src_bo->b.buffer_offset + (GLintptr)src->addr + ranges[i].offset,
                    ranges[i].size, dst->addr + ranges[i].offset));
        checkGLcall("buffer download");

        wined3d_context_gl_reference_bo(context_gl, src_bo);
    }
    else if (dst_bo && !src_bo)
    {
        /* WINESKIN: an update that keeps the copy current reaches only the copy, see cb_uniforms_gl.c */
        if (!((map_flags & WINED3D_MAP_DISCARD) && (dst_bo->flags & GL_MAP_WRITE_BIT))
                && wined3d_bo_gl_mirror_write(dst_bo, cl_serial, (uintptr_t)dst->addr, src->addr, range_count, ranges))
            return;
        wined3d_bo_gl_update_stale(context_gl, dst_bo); /* WINESKIN */
        if ((map_flags & WINED3D_MAP_DISCARD) && (dst_bo->flags & GL_MAP_WRITE_BIT))
        {
            dst_ptr = wined3d_context_gl_map_bo_address(context_gl, dst, dst_bo->size, map_flags);
            memcpy(dst_ptr, src->addr, dst_bo->size);
            wined3d_context_gl_unmap_bo_address(context_gl, dst, range_count, ranges);
        }
        else
        {
            wined3d_context_gl_bind_bo(context_gl, dst_bo->binding, dst_bo->id);
            for (i = 0; i < range_count; ++i)
                wined3d_context_gl_buffer_sub_data(context_gl, dst_bo->binding, /* WINESKIN */
                        dst_bo->b.buffer_offset + (GLintptr)dst->addr + ranges[i].offset,
                        ranges[i].size, src->addr + ranges[i].offset);
            checkGLcall("buffer upload");

            wined3d_context_gl_reference_bo(context_gl, dst_bo);
        }
        /* WINESKIN: see struct wined3d_bo. */
        wined3d_cl_update_mirror(&dst_bo->b, dst_bo->size, cl_serial, (uintptr_t)dst->addr, src->addr,
                range_count, ranges, (map_flags & WINED3D_MAP_DISCARD) && (dst_bo->flags & GL_MAP_WRITE_BIT));
    }
    else
    {
        for (i = 0; i < range_count; ++i)
            memcpy(dst->addr + ranges[i].offset, src->addr + ranges[i].offset, ranges[i].size);
    }
}

/* WINESKIN: macOS OpenGL (the implementation with APPLE_rgb_422) leaves a buffer texture without
 * storage when its buffer is deleted, and GLEngine then reads through a NULL buffer on the next
 * buffer change while that texture is bound to a unit. Units holding a buffer texture get the
 * dummy buffer texture before a buffer goes away; shader resources are bound again at the next
 * draw or dispatch. */
void wined3d_context_gl_unbind_buffer_textures(struct wined3d_context_gl *context_gl)
{
    const struct wined3d_dummy_textures *textures = &wined3d_device_gl(context_gl->c.device)->dummy_textures;
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    unsigned int unit, active = context_gl->active_texture;
    bool rebound = false;

    if (!gl_info->supported[APPLE_RGB_422] || !gl_info->supported[ARB_TEXTURE_BUFFER_OBJECT])
        return;

    for (unit = 0; unit < gl_info->limits.combined_samplers; ++unit)
    {
        if (context_gl->texture_type[unit] != GL_TEXTURE_BUFFER)
            continue;
        wined3d_context_gl_active_texture(context_gl, gl_info, unit);
        gl_info->gl_ops.gl.p_glBindTexture(GL_TEXTURE_BUFFER, textures->tex_buffer);
        context_gl->texture_type[unit] = GL_NONE;
        rebound = true;
    }
    if (!rebound)
        return;

    wined3d_context_gl_active_texture(context_gl, gl_info, active);
    checkGLcall("unbind buffer textures");
    context_invalidate_compute_state(&context_gl->c, STATE_COMPUTE_SHADER_RESOURCE_BINDING);
    context_invalidate_state(&context_gl->c, STATE_GRAPHICS_SHADER_RESOURCE_BINDING);
}

void wined3d_context_gl_destroy_bo(struct wined3d_context_gl *context_gl, struct wined3d_bo_gl *bo)
{
    struct wined3d_device_gl *device_gl = wined3d_device_gl(context_gl->c.device);
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;

    TRACE("context_gl %p, bo %p.\n", context_gl, bo);

    assert(list_empty(&bo->b.users));

    free(bo->b.cl_mirror); /* WINESKIN: see struct wined3d_bo */
    bo->b.cl_mirror = NULL; /* WINESKIN */

    if (bo->memory)
    {
        unsigned int order = bo->memory->order;

        if (bo->b.map_ptr)
            wined3d_allocator_chunk_gl_unmap(wined3d_allocator_chunk_gl(bo->memory->chunk), context_gl);
        wined3d_context_gl_destroy_allocator_block(context_gl, bo->memory, bo->command_fence_id);

        if (bo->command_fence_id == device_gl->current_fence_id)
        {
            device_gl->retired_bo_size += WINED3D_ALLOCATOR_CHUNK_SIZE >> order;
            if (device_gl->retired_bo_size > WINED3D_RETIRED_BO_SIZE_THRESHOLD)
                wined3d_context_gl_submit_command_fence(context_gl);
        }

        bo->id = 0;
        return;
    }

    if (bo->b.map_ptr)
    {
        wined3d_context_gl_bind_bo(context_gl, bo->binding, bo->id);
        GL_EXTCALL(glUnmapBuffer(bo->binding));
        adapter_adjust_mapped_memory(context_gl->c.device->adapter, -bo->size);
    }

    /* WINESKIN: see bo_pool_gl.c. */
    if (wined3d_context_gl_pool_bo(context_gl, bo))
    {
        TRACE("Pooled GL buffer %u.\n", bo->id);
        bo->id = 0;
        return;
    }

    TRACE("Destroying GL buffer %u.\n", bo->id);

    wined3d_context_gl_unbind_buffer_textures(context_gl); /* WINESKIN */
    /* GL_EXTCALL(glDeleteBuffers(1, &bo->id)); */
    if (!wined3d_cl_forget_gl_object(false, bo->id)) /* WINESKIN: or OpenCL deletes it later */
        GL_EXTCALL(glDeleteBuffers(1, &bo->id));
    checkGLcall("buffer object destruction");
    bo->id = 0;
}

GLenum wined3d_context_gl_get_offscreen_gl_buffer(const struct wined3d_context_gl *context_gl)
{
    return GL_COLOR_ATTACHMENT0;
}

static uint32_t wined3d_context_gl_generate_rt_mask_no_fbo(const struct wined3d_context_gl *context_gl,
        struct wined3d_resource *rt)
{
    if (!rt || rt->format->id == WINED3DFMT_NULL)
        return 0;
    else if (rt->type != WINED3D_RTYPE_BUFFER && texture_from_resource(rt)->swapchain)
        return context_generate_rt_mask_from_resource(rt);
    else
        return context_generate_rt_mask(wined3d_context_gl_get_offscreen_gl_buffer(context_gl));
}

/* Context activation is done by the caller. */
void wined3d_context_gl_apply_blit_state(struct wined3d_context_gl *context_gl, const struct wined3d_device *device)
{
    struct wined3d_context *context = &context_gl->c;
    const struct wined3d_gl_info *gl_info;
    SIZE rt_size;

    TRACE("Setting up context %p for blitting.\n", context);

    gl_info = context_gl->gl_info;

    wined3d_context_gl_get_rt_size(context_gl, &rt_size);

    if (context->last_was_blit)
    {
        if (context_gl->blit_size.cx != rt_size.cx || context_gl->blit_size.cy != rt_size.cy)
        {
            gl_info->gl_ops.gl.p_glViewport(0, 0, rt_size.cx, rt_size.cy);
            context->viewport_count = WINED3D_MAX_VIEWPORTS;
            context_gl->blit_size = rt_size;
            /* No need to dirtify here, the states are still dirtified because
             * they weren't applied since the last context_apply_blit_state()
             * call. */
        }
        checkGLcall("blit state application");
        TRACE("Context is already set up for blitting, nothing to do.\n");
        return;
    }
    context->last_was_blit = TRUE;

    if (gl_info->supported[ARB_SAMPLER_OBJECTS])
        GL_EXTCALL(glBindSampler(0, 0));
    wined3d_context_gl_active_texture(context_gl, gl_info, 0);

    context_invalidate_compute_state(context, STATE_COMPUTE_SHADER_RESOURCE_BINDING);
    context_invalidate_state(context, STATE_GRAPHICS_SHADER_RESOURCE_BINDING);

    if (gl_info->supported[WINED3D_GL_LEGACY_CONTEXT])
    {
        gl_info->gl_ops.gl.p_glDisable(GL_ALPHA_TEST);
        context_invalidate_state(context, STATE_SHADER(WINED3D_SHADER_TYPE_PIXEL));
    }
    gl_info->gl_ops.gl.p_glDisable(GL_BLEND);
    gl_info->gl_ops.gl.p_glDisable(GL_COLOR_LOGIC_OP); /* WINESKIN: see blend_logic_op() */
    gl_info->gl_ops.gl.p_glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    context_invalidate_state(context, STATE_BLEND);
    gl_info->gl_ops.gl.p_glDisable(GL_CULL_FACE);
    gl_info->gl_ops.gl.p_glDisable(GL_SCISSOR_TEST);
    context_invalidate_state(context, STATE_RASTERIZER);
    gl_info->gl_ops.gl.p_glDisable(GL_DEPTH_TEST);
    gl_info->gl_ops.gl.p_glDisable(GL_STENCIL_TEST);
    context_invalidate_state(context, STATE_DEPTH_STENCIL);
    if (gl_info->supported[ARB_FRAMEBUFFER_SRGB])
    {
        gl_info->gl_ops.gl.p_glDisable(GL_FRAMEBUFFER_SRGB);
        context_invalidate_state(context, STATE_SHADER(WINED3D_SHADER_TYPE_PIXEL));
    }

    context->last_was_rhw = TRUE;
    context_invalidate_state(context, STATE_VDECL); /* because of last_was_rhw = TRUE */

    wined3d_context_gl_enable_clip_distances(context_gl, 0);
    context_invalidate_state(context, STATE_SHADER(WINED3D_SHADER_TYPE_VERTEX));

    /* FIXME: Make draw_textured_quad() able to work with a upper left origin. */
    if (gl_info->supported[ARB_CLIP_CONTROL])
        GL_EXTCALL(glClipControl(GL_LOWER_LEFT, GL_NEGATIVE_ONE_TO_ONE));
    gl_info->gl_ops.gl.p_glViewport(0, 0, rt_size.cx, rt_size.cy);
    context->viewport_count = WINED3D_MAX_VIEWPORTS;
    context_invalidate_state(context, STATE_VIEWPORT);

    device->shader_backend->shader_disable(device->shader_priv, context);

    context_gl->blit_size = rt_size;

    checkGLcall("blit state application");
}

static BOOL have_framebuffer_attachment(unsigned int rt_count, struct wined3d_rendertarget_view * const *rts,
        const struct wined3d_rendertarget_view *ds)
{
    unsigned int i;

    if (ds)
        return TRUE;

    for (i = 0; i < rt_count; ++i)
    {
        if (rts[i] && rts[i]->format->id != WINED3DFMT_NULL)
            return TRUE;
    }

    return FALSE;
}

/* Context activation is done by the caller. */
BOOL wined3d_context_gl_apply_clear_state(struct wined3d_context_gl *context_gl,
        const struct wined3d_state *state, unsigned int rt_count, const struct wined3d_fb_state *fb)
{
    struct wined3d_rendertarget_view * const *rts = fb->render_targets;
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct wined3d_rendertarget_view *dsv = fb->depth_stencil;
    uint32_t rt_mask = 0, *cur_mask;
    unsigned int i;

    if (isStateDirty(&context_gl->c, STATE_FRAMEBUFFER) || fb != &state->fb
            || rt_count != gl_info->limits.buffers)
    {
        struct wined3d_rendertarget_info ds_info = {{0}};

        if (!have_framebuffer_attachment(rt_count, rts, dsv))
        {
            WARN("Invalid render target config, need at least one attachment.\n");
            return FALSE;
        }

        if (!rt_count || wined3d_resource_is_offscreen(rts[0]->resource))
        {
            memset(context_gl->blit_targets, 0, sizeof(context_gl->blit_targets));
            for (i = 0; i < rt_count; ++i)
            {
                if (rts[i])
                {
                    struct wined3d_rendertarget_view_gl *rtv_gl = wined3d_rendertarget_view_gl(rts[i]);
                    context_gl->blit_targets[i].gl_view = rtv_gl->gl_view;
                    context_gl->blit_targets[i].resource = rtv_gl->v.resource;
                    context_gl->blit_targets[i].sub_resource_idx = rtv_gl->v.sub_resource_idx;
                    context_gl->blit_targets[i].layer_count = rtv_gl->v.layer_count;
                    context_gl->blit_targets[i].depth_slice /* WINESKIN */
                            = wined3d_rendertarget_view_depth_slice(&rtv_gl->v);
                }
                if (rts[i] && rts[i]->format->id != WINED3DFMT_NULL)
                    rt_mask |= (1u << i);
            }

            if (dsv)
            {
                struct wined3d_rendertarget_view_gl *dsv_gl = wined3d_rendertarget_view_gl(dsv);
                ds_info.gl_view = dsv_gl->gl_view;
                ds_info.resource = dsv_gl->v.resource;
                ds_info.sub_resource_idx = dsv_gl->v.sub_resource_idx;
                ds_info.layer_count = dsv_gl->v.layer_count;
                ds_info.depth_slice = wined3d_rendertarget_view_depth_slice(&dsv_gl->v); /* WINESKIN */
            }

            wined3d_context_gl_apply_fbo_state(context_gl, GL_FRAMEBUFFER, context_gl->blit_targets, &ds_info,
                    rt_count ? rts[0]->resource->draw_binding : 0, dsv ? dsv->resource->draw_binding : 0);
        }
        else
        {
            wined3d_context_gl_apply_fbo_state(context_gl, GL_FRAMEBUFFER, NULL, &ds_info,
                    WINED3D_LOCATION_DRAWABLE, WINED3D_LOCATION_DRAWABLE);
            rt_mask = context_generate_rt_mask_from_resource(rts[0]->resource);
        }

        /* If the framebuffer is not the device's fb the device's fb has to be reapplied
         * next draw. Otherwise we could mark the framebuffer state clean here, once the
         * state management allows this */
        context_invalidate_state(&context_gl->c, STATE_FRAMEBUFFER);
    }
    else if (!rt_count || wined3d_resource_is_offscreen(rts[0]->resource))
    {
        for (i = 0; i < rt_count; ++i)
        {
            if (rts[i] && rts[i]->format->id != WINED3DFMT_NULL)
                rt_mask |= (1u << i);
        }
    }
    else
    {
        rt_mask = wined3d_context_gl_generate_rt_mask_no_fbo(context_gl, rt_count ? rts[0]->resource : NULL);
    }

    cur_mask = context_gl->current_fbo ? &context_gl->current_fbo->rt_mask : &context_gl->draw_buffers_mask;

    if (rt_mask != *cur_mask)
    {
        wined3d_context_gl_apply_draw_buffers(context_gl, rt_mask);
        *cur_mask = rt_mask;
        context_invalidate_state(&context_gl->c, STATE_FRAMEBUFFER);
    }

    wined3d_context_gl_check_fbo_status(context_gl, GL_FRAMEBUFFER);

    context_gl->c.last_was_blit = FALSE;
    context_gl->c.last_was_ffp_blit = FALSE;

    /* Blending and clearing should be orthogonal, but tests on the nvidia
     * driver show that disabling blending when clearing improves the clearing
     * performance incredibly. */
    gl_info->gl_ops.gl.p_glDisable(GL_BLEND);
    gl_info->gl_ops.gl.p_glEnable(GL_SCISSOR_TEST);
    if (rt_count && gl_info->supported[ARB_FRAMEBUFFER_SRGB])
    {
        if (needs_srgb_write(context_gl->c.d3d_info, state, fb))
            gl_info->gl_ops.gl.p_glEnable(GL_FRAMEBUFFER_SRGB);
        else
            gl_info->gl_ops.gl.p_glDisable(GL_FRAMEBUFFER_SRGB);
        context_invalidate_state(&context_gl->c, STATE_SHADER(WINED3D_SHADER_TYPE_PIXEL));
    }
    checkGLcall("setting up state for clear");

    context_invalidate_state(&context_gl->c, STATE_BLEND);
    context_invalidate_state(&context_gl->c, STATE_RASTERIZER);
    context_invalidate_state(&context_gl->c, STATE_SCISSORRECT);

    return TRUE;
}

static uint32_t find_draw_buffers_mask(const struct wined3d_context_gl *context_gl, const struct wined3d_state *state)
{
    struct wined3d_rendertarget_view * const *rts = state->fb.render_targets;
    struct wined3d_shader *ps = state->shader[WINED3D_SHADER_TYPE_PIXEL];
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    unsigned int rt_mask, mask;
    unsigned int i;

    /* WINESKIN: the throwaway colour target is the first colour attachment, whatever pixel shader draws into it
     * (wined3d_ps_needs_nvfp_dummy_rt()). With no draw buffer the driver refuses the draw
     * (GL_INVALID_FRAMEBUFFER_OPERATION), and the shader's stores are lost. */
    if (context_gl->ps_nvfp_dummy_rt && context_gl->nvfp_dummy_rt)
        return 1;

    rt_mask = ps ? ps->reg_maps.rt_mask : 1;
    rt_mask &= wined3d_mask_from_size(gl_info->limits.buffers);
    if (state->blend_state && state->blend_state->dual_source)
        rt_mask = 1;

    mask = rt_mask;
    while (mask)
    {
        i = wined3d_bit_scan(&mask);
        if (!rts[i] || rts[i]->format->id == WINED3DFMT_NULL)
            rt_mask &= ~(1u << i);
    }

    /* WINESKIN: see wined3d_ps_needs_nvfp_masked_rt(). */
    for (i = 0; !rt_mask && context_gl->ps_nvfp_masked_rt && i < gl_info->limits.buffers; ++i)
    {
        if (rts[i] && rts[i]->format->id != WINED3DFMT_NULL)
            rt_mask = 1u << i;
    }

    return rt_mask;
}

void context_gl_apply_texture_draw_state(struct wined3d_context_gl *context_gl,
        struct wined3d_texture *texture, unsigned int sub_resource_idx, unsigned int location)
{
    const struct wined3d_format *format = texture->resource.format;
    struct wined3d_context *context = &context_gl->c;
    uint32_t rt_mask, *cur_mask;

    TRACE("context_gl %p, texture %p, sub_resource_idx %u, location %s.\n",
            context_gl, texture, sub_resource_idx, wined3d_debug_location(location));

    if (format->depth_size || format->stencil_size)
        wined3d_context_gl_apply_fbo_state_explicit(context_gl, GL_DRAW_FRAMEBUFFER, NULL,
                0, &texture->resource, sub_resource_idx, location);
    else
        wined3d_context_gl_apply_fbo_state_explicit(context_gl, GL_DRAW_FRAMEBUFFER, &texture->resource,
                sub_resource_idx, NULL, 0, location);

    if (location != WINED3D_LOCATION_DRAWABLE)
    {
        if (texture->resource.format->id == WINED3DFMT_NULL || format->depth_size || format->stencil_size)
            rt_mask = 0;
        else
            rt_mask = 1;
    }
    else
    {
        rt_mask = context_generate_rt_mask_from_resource(&texture->resource);
    }

    cur_mask = context_gl->current_fbo ? &context_gl->current_fbo->rt_mask : &context_gl->draw_buffers_mask;
    if (rt_mask != *cur_mask)
    {
        wined3d_context_gl_apply_draw_buffers(context_gl, rt_mask);
        *cur_mask = rt_mask;
    }

    wined3d_context_gl_check_fbo_status(context_gl, GL_DRAW_FRAMEBUFFER);

    context_invalidate_state(context, STATE_FRAMEBUFFER);
}

/* Context activation is done by the caller. */
void context_state_fb(struct wined3d_context *context, const struct wined3d_state *state, DWORD state_id)
{
    struct wined3d_context_gl *context_gl = wined3d_context_gl(context);
    uint32_t rt_mask = find_draw_buffers_mask(context_gl, state);
    const struct wined3d_rendertarget_view_gl *view_gl;
    struct wined3d_rendertarget_info ds_info = {{0}};
    const struct wined3d_fb_state *fb = &state->fb;
    DWORD color_location = 0;
    uint32_t *cur_mask;

    memset(context_gl->blit_targets, 0, sizeof(context_gl->blit_targets));
    for (unsigned int i = 0; i < context_gl->gl_info->limits.buffers; ++i)
    {
        if (!fb->render_targets[i])
            continue;

        view_gl = wined3d_rendertarget_view_gl(fb->render_targets[i]);
        context_gl->blit_targets[i].gl_view = view_gl->gl_view;
        context_gl->blit_targets[i].resource = view_gl->v.resource;
        context_gl->blit_targets[i].sub_resource_idx = view_gl->v.sub_resource_idx;
        context_gl->blit_targets[i].layer_count = view_gl->v.layer_count;
        context_gl->blit_targets[i].depth_slice /* WINESKIN */
                = wined3d_rendertarget_view_depth_slice(&view_gl->v);
        /* WINESKIN: see wined3d_context_gl_draw_layered_mip(). */
        if (context_gl->layered_mip_pass && view_gl->v.layer_count > 1)
        {
            const struct wined3d_texture *texture = texture_from_resource(view_gl->v.resource);
            context_gl->blit_targets[i].sub_resource_idx += context_gl->layered_mip_layer * texture->level_count;
            context_gl->blit_targets[i].layer_count = 1;
        }

        if (!color_location)
            color_location = view_gl->v.resource->draw_binding;
    }

    if (fb->depth_stencil)
    {
        view_gl = wined3d_rendertarget_view_gl(fb->depth_stencil);
        ds_info.gl_view = view_gl->gl_view;
        ds_info.resource = view_gl->v.resource;
        ds_info.sub_resource_idx = view_gl->v.sub_resource_idx;
        ds_info.layer_count = view_gl->v.layer_count;
        ds_info.depth_slice = wined3d_rendertarget_view_depth_slice(&view_gl->v); /* WINESKIN */
    }

    /* WINESKIN: the render target of a pixel shader whose stores are its
     * colour output is a layer of the view they go to
     * (wined3d_context_gl_draw_uav_store_layers). */
    if (context_gl->ps_uav_store && wined3d_state_uses_uav_store(state, context->d3d_info))
    {
        const struct wined3d_unordered_access_view *uav = state->unordered_access_view[WINED3D_PIPELINE_GRAPHICS]
                [state->shader[WINED3D_SHADER_TYPE_PIXEL]->reg_maps.uav_store_idx];
        const struct wined3d_texture *texture = texture_from_resource(uav->resource);

        context_gl->blit_targets[0].resource = uav->resource;
        context_gl->blit_targets[0].sub_resource_idx = (uav->desc.u.texture.layer_idx + context_gl->uav_store_layer)
                * texture->level_count + uav->desc.u.texture.level_idx;
        context_gl->blit_targets[0].layer_count = 1;
        color_location = WINED3D_LOCATION_TEXTURE_RGB;
        rt_mask = 1;
    }
    /* WINESKIN: a fast-path pixel shader that writes an unordered access view,
     * with no render target or depth buffer of its own, draws into the
     * throwaway colour target (wined3d_ps_needs_nvfp_dummy_rt). */
    else if (context_gl->ps_nvfp_dummy_rt && context_gl->nvfp_dummy_rt)
    {
        context_gl->blit_targets[0].gl_view.name = context_gl->nvfp_dummy_rt;
        context_gl->blit_targets[0].gl_view.target = GL_TEXTURE_2D;
        context_gl->blit_targets[0].layer_count = 1;
        color_location = WINED3D_LOCATION_TEXTURE_RGB;
    }

    wined3d_context_gl_apply_fbo_state(context_gl, GL_FRAMEBUFFER, context_gl->blit_targets, &ds_info,
            color_location, fb->depth_stencil ? fb->depth_stencil->resource->draw_binding : 0);

    cur_mask = context_gl->current_fbo ? &context_gl->current_fbo->rt_mask : &context_gl->draw_buffers_mask;
    if (rt_mask != *cur_mask)
    {
        wined3d_context_gl_apply_draw_buffers(context_gl, rt_mask);
        *cur_mask = rt_mask;
    }
}

static void wined3d_context_gl_map_stage(struct wined3d_context_gl *context_gl, unsigned int stage, unsigned int unit)
{
    unsigned int i = context_gl->rev_tex_unit_map[unit];
    unsigned int j = context_gl->tex_unit_map[stage];

    TRACE("Mapping stage %u to unit %u.\n", stage, unit);
    context_gl->tex_unit_map[stage] = unit;
    if (i != WINED3D_UNMAPPED_STAGE && i != stage)
        context_gl->tex_unit_map[i] = WINED3D_UNMAPPED_STAGE;

    context_gl->rev_tex_unit_map[unit] = stage;
    if (j != WINED3D_UNMAPPED_STAGE && j != unit)
        context_gl->rev_tex_unit_map[j] = WINED3D_UNMAPPED_STAGE;
}

static void context_invalidate_texture_stage(struct wined3d_context *context, DWORD stage)
{
    DWORD i;

    for (i = 0; i <= WINED3D_HIGHEST_TEXTURE_STATE; ++i)
        context_invalidate_state(context, STATE_TEXTURESTAGE(stage, i));
}

static bool use_ffp_ps(const struct wined3d_state *state)
{
    struct wined3d_shader *vs = state->shader[WINED3D_SHADER_TYPE_VERTEX];

    if (!use_vs(state))
        return true;
    if (vs && vs->reg_maps.shader_version.major >= 4)
        return false;
    return true;
}

static void context_update_fixed_function_usage_map(struct wined3d_context *context,
        const struct wined3d_state *state)
{
    UINT i = 0, start, end;

    context->fixed_function_usage_map = 0;

    if (use_ffp_ps(state))
    {
        for (i = 0; i < WINED3D_MAX_FFP_TEXTURES; ++i)
        {
            enum wined3d_texture_op color_op = state->texture_states[i][WINED3D_TSS_COLOR_OP];
            enum wined3d_texture_op alpha_op = state->texture_states[i][WINED3D_TSS_ALPHA_OP];
            DWORD color_arg1 = state->texture_states[i][WINED3D_TSS_COLOR_ARG1] & WINED3DTA_SELECTMASK;
            DWORD color_arg2 = state->texture_states[i][WINED3D_TSS_COLOR_ARG2] & WINED3DTA_SELECTMASK;
            DWORD color_arg3 = state->texture_states[i][WINED3D_TSS_COLOR_ARG0] & WINED3DTA_SELECTMASK;
            DWORD alpha_arg1 = state->texture_states[i][WINED3D_TSS_ALPHA_ARG1] & WINED3DTA_SELECTMASK;
            DWORD alpha_arg2 = state->texture_states[i][WINED3D_TSS_ALPHA_ARG2] & WINED3DTA_SELECTMASK;
            DWORD alpha_arg3 = state->texture_states[i][WINED3D_TSS_ALPHA_ARG0] & WINED3DTA_SELECTMASK;

            /* Not used, and disable higher stages. */
            if (color_op == WINED3D_TOP_DISABLE)
                break;

            if (((color_arg1 == WINED3DTA_TEXTURE) && color_op != WINED3D_TOP_SELECT_ARG2)
                    || ((color_arg2 == WINED3DTA_TEXTURE) && color_op != WINED3D_TOP_SELECT_ARG1)
                    || ((color_arg3 == WINED3DTA_TEXTURE)
                        && (color_op == WINED3D_TOP_MULTIPLY_ADD || color_op == WINED3D_TOP_LERP))
                    || ((alpha_arg1 == WINED3DTA_TEXTURE) && alpha_op != WINED3D_TOP_SELECT_ARG2)
                    || ((alpha_arg2 == WINED3DTA_TEXTURE) && alpha_op != WINED3D_TOP_SELECT_ARG1)
                    || ((alpha_arg3 == WINED3DTA_TEXTURE)
                        && (alpha_op == WINED3D_TOP_MULTIPLY_ADD || alpha_op == WINED3D_TOP_LERP)))
                context->fixed_function_usage_map |= (1u << i);

            if ((color_op == WINED3D_TOP_BUMPENVMAP || color_op == WINED3D_TOP_BUMPENVMAP_LUMINANCE)
                    && i < WINED3D_MAX_FFP_TEXTURES - 1)
                context->fixed_function_usage_map |= (1u << (i + 1));
        }
    }

    if (i < context->lowest_disabled_stage)
    {
        start = i;
        end = context->lowest_disabled_stage;
    }
    else
    {
        start = context->lowest_disabled_stage;
        end = i;
    }

    context->lowest_disabled_stage = i;
    for (i = start + 1; i < end; ++i)
    {
        context_invalidate_state(context, STATE_TEXTURESTAGE(i, WINED3D_TSS_COLOR_OP));
    }
}

static void wined3d_context_gl_map_fixed_function_samplers(struct wined3d_context_gl *context_gl,
        const struct wined3d_state *state)
{
    const struct wined3d_d3d_info *d3d_info = context_gl->c.d3d_info;
    unsigned int i, tex;
    uint32_t ffu_map;

    ffu_map = context_gl->c.fixed_function_usage_map;

    if (d3d_info->ffp_fragment_caps.max_textures == d3d_info->ffp_fragment_caps.max_blend_stages
            || context_gl->c.lowest_disabled_stage <= d3d_info->ffp_fragment_caps.max_textures)
    {
        while (ffu_map)
        {
            i = wined3d_bit_scan(&ffu_map);
            if (context_gl->tex_unit_map[i] != i)
            {
                wined3d_context_gl_map_stage(context_gl, i, i);
                context_invalidate_state(&context_gl->c, STATE_GRAPHICS_SHADER_RESOURCE_BINDING);
                context_invalidate_texture_stage(&context_gl->c, i);
            }
        }
        return;
    }

    /* Now work out the mapping */
    tex = 0;
    while (ffu_map)
    {
        i = wined3d_bit_scan(&ffu_map);
        if (context_gl->tex_unit_map[i] != tex)
        {
            wined3d_context_gl_map_stage(context_gl, i, tex);
            context_invalidate_state(&context_gl->c, STATE_GRAPHICS_SHADER_RESOURCE_BINDING);
            context_invalidate_texture_stage(&context_gl->c, i);
        }

        ++tex;
    }
}

static void wined3d_context_gl_map_psamplers(struct wined3d_context_gl *context_gl, const struct wined3d_state *state)
{
    const struct wined3d_d3d_info *d3d_info = context_gl->c.d3d_info;
    const struct wined3d_shader_resource_info *resource_info =
            state->shader[WINED3D_SHADER_TYPE_PIXEL]->reg_maps.resource_info;
    unsigned int i;

    for (i = 0; i < WINED3D_MAX_FRAGMENT_SAMPLERS; ++i)
    {
        if (resource_info[i].type && context_gl->tex_unit_map[i] != i)
        {
            wined3d_context_gl_map_stage(context_gl, i, i);
            context_invalidate_state(&context_gl->c, STATE_GRAPHICS_SHADER_RESOURCE_BINDING);
            if (i < d3d_info->ffp_fragment_caps.max_blend_stages)
                context_invalidate_texture_stage(&context_gl->c, i);
        }
    }
}

static BOOL wined3d_context_gl_unit_free_for_vs(const struct wined3d_context_gl *context_gl,
        const struct wined3d_shader_resource_info *ps_resource_info, unsigned int unit)
{
    unsigned int current_mapping = context_gl->rev_tex_unit_map[unit];

    /* Not currently used */
    if (current_mapping == WINED3D_UNMAPPED_STAGE)
        return TRUE;

    if (current_mapping < WINED3D_MAX_FRAGMENT_SAMPLERS)
    {
        /* Used by a fragment sampler */

        if (!ps_resource_info)
        {
            /* No pixel shader, check fixed function */
            return current_mapping >= WINED3D_MAX_FFP_TEXTURES
                    || !(context_gl->c.fixed_function_usage_map & (1u << current_mapping));
        }

        /* Pixel shader, check the shader's sampler map */
        return !ps_resource_info[current_mapping].type;
    }

    return TRUE;
}

static void wined3d_context_gl_map_vsamplers(struct wined3d_context_gl *context_gl,
        BOOL ps, const struct wined3d_state *state)
{
    const struct wined3d_shader_resource_info *vs_resource_info =
            state->shader[WINED3D_SHADER_TYPE_VERTEX]->reg_maps.resource_info;
    const struct wined3d_shader_resource_info *ps_resource_info = NULL;
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    int start = min(WINED3D_MAX_COMBINED_SAMPLERS, gl_info->limits.graphics_samplers) - 1;
    int i;

    /* Note that we only care if a resource is used or not, not the
     * resource's specific type. Otherwise we'd need to call
     * shader_update_samplers() here for 1.x pixelshaders. */
    if (ps)
        ps_resource_info = state->shader[WINED3D_SHADER_TYPE_PIXEL]->reg_maps.resource_info;

    for (i = 0; i < WINED3D_MAX_VERTEX_SAMPLERS; ++i)
    {
        DWORD vsampler_idx = i + WINED3D_MAX_FRAGMENT_SAMPLERS;
        if (vs_resource_info[i].type)
        {
            while (start >= 0)
            {
                if (wined3d_context_gl_unit_free_for_vs(context_gl, ps_resource_info, start))
                {
                    if (context_gl->tex_unit_map[vsampler_idx] != start)
                    {
                        wined3d_context_gl_map_stage(context_gl, vsampler_idx, start);
                        context_invalidate_state(&context_gl->c, STATE_GRAPHICS_SHADER_RESOURCE_BINDING);
                    }

                    --start;
                    break;
                }

                --start;
            }
            if (context_gl->tex_unit_map[vsampler_idx] == WINED3D_UNMAPPED_STAGE)
                WARN("Couldn't find a free texture unit for vertex sampler %u.\n", i);
        }
    }
}

static void wined3d_context_gl_update_tex_unit_map(struct wined3d_context_gl *context_gl,
        const struct wined3d_state *state)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    BOOL vs = use_vs(state);
    BOOL ps = use_ps(state);

    if (!ps)
        context_update_fixed_function_usage_map(&context_gl->c, state);

    /* Try to go for a 1:1 mapping of the samplers when possible. Pixel shaders
     * need a 1:1 map at the moment.
     * When the mapping of a stage is changed, sampler and ALL texture stage
     * states have to be reset. */

    if (gl_info->limits.graphics_samplers >= WINED3D_MAX_COMBINED_SAMPLERS)
        return;

    if (ps)
        wined3d_context_gl_map_psamplers(context_gl, state);
    else
        wined3d_context_gl_map_fixed_function_samplers(context_gl, state);

    if (vs)
        wined3d_context_gl_map_vsamplers(context_gl, ps, state);
}

/* Context activation is done by the caller. */
void context_state_drawbuf(struct wined3d_context *context, const struct wined3d_state *state, DWORD state_id)
{
    struct wined3d_context_gl *context_gl = wined3d_context_gl(context);
    uint32_t rt_mask, *cur_mask;

    if (isStateDirty(context, STATE_FRAMEBUFFER)) return;

    cur_mask = context_gl->current_fbo ? &context_gl->current_fbo->rt_mask : &context_gl->draw_buffers_mask;
    rt_mask = find_draw_buffers_mask(context_gl, state);
    if (rt_mask != *cur_mask)
    {
        wined3d_context_gl_apply_draw_buffers(context_gl, rt_mask);
        *cur_mask = rt_mask;
    }
}

static void wined3d_context_gl_bind_merged_buffer(struct wined3d_context_gl *context_gl,
        const struct wined3d_shader *shader, const struct wined3d_state *state, unsigned int unit);

static void wined3d_context_gl_bind_shader_resources(struct wined3d_context_gl *context_gl,
        const struct wined3d_state *state, enum wined3d_shader_type shader_type)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    unsigned int bind_idx, shader_sampler_count, base, count, i;
    const struct wined3d_device *device = context_gl->c.device;
    struct wined3d_shader_sampler_map_entry *entry;
    struct wined3d_shader_resource_view *view;
    const struct wined3d_shader *shader;
    const unsigned int *tex_unit_map;
    struct wined3d_sampler *sampler;
    uint8_t alias[WINED3D_MAX_SAMPLER_ALIASES]; /* WINESKIN */
    unsigned int unit_count; /* WINESKIN */
    bool aliased; /* WINESKIN */
    const struct gl_filter *filter; /* WINESKIN: see struct wined3d_unit_binding */

    if (!(shader = state->shader[shader_type]))
    {
        if (shader_type == WINED3D_SHADER_TYPE_PIXEL)
        {
            uint32_t ffu_map = context_gl->c.fixed_function_usage_map;

            while (ffu_map)
            {
                i = wined3d_bit_scan(&ffu_map);
                bind_idx = context_gl->tex_unit_map[i];

                view = state->shader_resource_view[WINED3D_SHADER_TYPE_PIXEL][i];
                sampler = state->sampler[WINED3D_SHADER_TYPE_PIXEL][i];

                if (view)
                {
                    wined3d_shader_resource_view_gl_bind(wined3d_shader_resource_view_gl(view),
                            bind_idx, wined3d_sampler_gl(sampler), context_gl, false); /* WINESKIN: false */
                }
                else
                {
                    WARN("No resource view bound at index %u.\n", i);
                    wined3d_context_gl_active_texture(context_gl, gl_info, bind_idx);
                    wined3d_context_gl_bind_texture(context_gl, GL_NONE, 0);
                    if (gl_info->supported[ARB_SAMPLER_OBJECTS])
                        GL_EXTCALL(glBindSampler(bind_idx, 0));
                }
            }
        }

        return;
    }

    tex_unit_map = wined3d_context_gl_get_tex_unit_mapping(context_gl,
            &shader->reg_maps.shader_version, &base, &count);

    shader_sampler_count = shader->reg_maps.sampler_map.count;
    /* WINESKIN: samplers that read the same thing share a unit
     * (wined3d_shader_get_sampler_aliases). */
    aliased = shader_type == WINED3D_SHADER_TYPE_PIXEL
            && wined3d_shader_get_sampler_aliases(shader, state, count, alias);
    // if (shader_sampler_count > count) (WINESKIN)
    if (shader_sampler_count > count && !aliased)
        FIXME("Shader %p needs %u samplers, but only %u are supported.\n",
                shader, shader_sampler_count, count);
    // count = min(shader_sampler_count, count); (WINESKIN)
    unit_count = count; /* WINESKIN */
    count = aliased ? shader_sampler_count : min(shader_sampler_count, count); /* WINESKIN */

    /* WINESKIN: a unit keeps a binding when the same view and sampler were bound to it last, with the same
     * copy of the texture (texture_pool_gl.c), and neither its bindings in OpenGL nor any texture's
     * parameters changed since: the GL state filter says so (wined3d_gl_filter_unit_serial()). The filter
     * leaves out the OpenGL calls of a binding that stays anyway, but not the work of finding them. Views and
     * samplers are told apart by serial (wined3d_object_serial()), as a new one can take a freed one's
     * address. In The Witness's harbour a draw visits 5.1 units and keeps 4.8 of them. */
    filter = wined3d_gl_filter_current();

    for (i = 0; i < count; ++i)
    {
        entry = &shader->reg_maps.sampler_map.entries[i];
        bind_idx = base + entry->bind_idx;
        if (aliased) /* WINESKIN: an entry that owns a unit takes the stage's next one. */
        {
            if (alias[i] != i || (bind_idx = wined3d_sampler_alias_unit(alias, i)) >= unit_count)
                continue;
            bind_idx += base;
        }
        if (tex_unit_map)
            bind_idx = tex_unit_map[bind_idx];

        if ((view = state->shader_resource_view[shader_type][entry->resource_idx]))
        {
            if (entry->sampler_idx == WINED3D_SAMPLER_DEFAULT)
                sampler = device->default_sampler;
            else if (!(sampler = state->sampler[shader_type][entry->sampler_idx]))
                sampler = device->null_sampler;
            /* WINESKIN: see struct wined3d_unit_binding */
            {
                /* WINESKIN: the texture's copy in an array, see texture_pool_gl.c */
                bool pool = i < WINED3D_MAX_POOL_SAMPLERS
                        && (wined3d_context_gl_pool_mask(context_gl, shader_type) & (1u << i));
                bool words4 = !pool && wined3d_shader_resource_words4(&shader->reg_maps, entry->resource_idx);
                struct wined3d_unit_binding *b = bind_idx < ARRAY_SIZE(context_gl->unit_bindings)
                        ? &context_gl->unit_bindings[bind_idx] : NULL;
                unsigned int unit_serial;

                if (b && b->view == view && b->view_serial == view->serial && b->sampler == sampler
                        && b->sampler_serial == sampler->serial && b->words4 == words4 && b->pool == pool
                        && (!pool || b->pool_generation == wined3d_texture_pool_generation)
                        && b->param_serial == wined3d_gl_filter_texture_param_serial()
                        && (unit_serial = wined3d_gl_filter_unit_serial(filter, bind_idx)) && unit_serial == b->unit_serial)
                    continue;
                if (pool)
                    wined3d_context_gl_bind_pool_texture(context_gl, state, shader_type, i, bind_idx,
                            wined3d_sampler_gl(sampler));
                else /* WINESKIN: the last argument; see struct wined3d_gl_view. */
                    wined3d_shader_resource_view_gl_bind(wined3d_shader_resource_view_gl(view),
                            bind_idx, wined3d_sampler_gl(sampler), context_gl, words4);
                /* A texture with a separate sRGB texture records which one a draw bound last
                 * (WINED3D_TEXTURE_IS_SRGB, wined3d_texture_gl_bind()): it is bound for each draw. */
                if (b && (b->unit_serial = wined3d_gl_filter_unit_serial(filter, bind_idx))
                        && (view->resource->type == WINED3D_RTYPE_BUFFER
                        || !needs_separate_srgb_gl_texture(&context_gl->c, texture_from_resource(view->resource))))
                {
                    b->view = view;
                    b->view_serial = view->serial;
                    b->sampler = sampler;
                    b->sampler_serial = sampler->serial;
                    b->words4 = words4;
                    b->pool = pool;
                    b->pool_generation = wined3d_texture_pool_generation;
                    b->param_serial = wined3d_gl_filter_texture_param_serial();
                }
                else if (b)
                {
                    b->view = NULL;
                }
            }
            // wined3d_shader_resource_view_gl_bind(wined3d_shader_resource_view_gl(view),
            //         bind_idx, wined3d_sampler_gl(sampler), context_gl);
        }
        else
        {
            WARN("No resource view bound at index %u, %u.\n", shader_type, entry->resource_idx);
            wined3d_context_gl_active_texture(context_gl, gl_info, bind_idx);
            wined3d_context_gl_bind_texture(context_gl, GL_NONE, 0);
            if (gl_info->supported[ARB_SAMPLER_OBJECTS])
                GL_EXTCALL(glBindSampler(bind_idx, 0));
        }
    }

    /* WINESKIN: the merged buffer texture takes the unit after those of the entries that own one. */
    if (aliased && (bind_idx = wined3d_sampler_alias_unit(alias, shader_sampler_count)) < unit_count)
    {
        for (i = 0; i < shader_sampler_count; ++i)
        {
            if (alias[i] == WINED3D_SAMPLER_ALIAS_MERGED)
                break;
        }
        if (i < shader_sampler_count)
        {
            bind_idx += base;
            if (tex_unit_map)
                bind_idx = tex_unit_map[bind_idx];
            wined3d_context_gl_bind_merged_buffer(context_gl, shader, state, bind_idx);
        }
    }
}

/* WINESKIN: where each pixel shader sampler map entry read from the merged buffer texture (alias
 * WINED3D_SAMPLER_ALIAS_MERGED, see shader_glsl_merged_view()) has its view's contents there: from word
 * words[i], sizes[i] bytes (zero without a view or a buffer object), each member starting on 16 bytes; *total is the texture's
 * size in bytes. Returns whether the draw has such entries. */
bool wined3d_context_gl_merged_layout(const struct wined3d_context_gl *context_gl, const struct wined3d_shader *shader,
        const struct wined3d_state *state, unsigned int *words, unsigned int *sizes, unsigned int *total)
{
    unsigned int base, count, i, offset, size, end = 0;
    uint8_t alias[WINED3D_MAX_SAMPLER_ALIASES];
    struct wined3d_shader_resource_view *view;
    bool any = false;

    wined3d_gl_limits_get_texture_unit_range(&context_gl->gl_info->limits, WINED3D_SHADER_TYPE_PIXEL, &base, &count);
    if (!shader || !wined3d_shader_get_sampler_aliases(shader, state, count, alias))
        return false;
    for (i = 0; i < shader->reg_maps.sampler_map.count; ++i)
    {
        words[i] = sizes[i] = 0;
        if (alias[i] != WINED3D_SAMPLER_ALIAS_MERGED)
            continue;
        any = true;
        words[i] = end / 4;
        view = state->shader_resource_view[WINED3D_SHADER_TYPE_PIXEL][shader->reg_maps.sampler_map.entries[i].resource_idx];
        if (!view || view->resource->type != WINED3D_RTYPE_BUFFER || !buffer_from_resource(view->resource)->buffer_object)
            continue;
        wined3d_shader_resource_view_buffer_range(view, &offset, &size);
        if (offset > view->resource->size || size > view->resource->size - offset)
            size = offset < view->resource->size ? view->resource->size - offset : 0;
        sizes[i] = size;
        end += (size + 15) & ~15u;
    }
    if (total)
        *total = end;
    return any;
}

/* WINESKIN: puts the contents of the draw's buffer views read from the merged buffer texture into that texture
 * and binds it to "unit" (wined3d_context_gl_merged_layout()). Each member is copied on the GPU, again only
 * when its buffer's contents, or where it comes from, changed. Context activation is done by the caller. */
static void wined3d_context_gl_bind_merged_buffer(struct wined3d_context_gl *context_gl,
        const struct wined3d_shader *shader, const struct wined3d_state *state, unsigned int unit)
{
    unsigned int words[WINED3D_MAX_SAMPLER_ALIASES], sizes[WINED3D_MAX_SAMPLER_ALIASES], total, i, offset, size;
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct wined3d_shader_resource_view *view;
    struct wined3d_buffer *buffer;
    struct wined3d_bo_gl *bo_gl;
    bool fresh = false;

    if (!wined3d_context_gl_merged_layout(context_gl, shader, state, words, sizes, &total))
        return;
    /* The texture is bound on its own unit, also to attach the buffer: binding it replaces what the unit had. */
    wined3d_context_gl_active_texture(context_gl, gl_info, unit);
    if (!context_gl->merged.bo)
    {
        GL_EXTCALL(glGenBuffers(1, &context_gl->merged.bo));
        gl_info->gl_ops.gl.p_glGenTextures(1, &context_gl->merged.texture);
    }
    if (total > context_gl->merged.size || !context_gl->merged.size)
    {
        context_gl->merged.size = max(max(total, 16u), context_gl->merged.size * 2);
        wined3d_context_gl_bind_bo(context_gl, GL_COPY_WRITE_BUFFER, context_gl->merged.bo);
        GL_EXTCALL(glBufferData(GL_COPY_WRITE_BUFFER, context_gl->merged.size, NULL, GL_STREAM_COPY));
        wined3d_context_gl_bind_texture(context_gl, GL_TEXTURE_BUFFER, context_gl->merged.texture);
        GL_EXTCALL(glTexBuffer(GL_TEXTURE_BUFFER, GL_R32UI, context_gl->merged.bo));
        fresh = true;
    }

    for (i = 0; i < shader->reg_maps.sampler_map.count; ++i)
    {
        if (!sizes[i])
            continue;
        view = state->shader_resource_view[WINED3D_SHADER_TYPE_PIXEL][shader->reg_maps.sampler_map.entries[i].resource_idx];
        buffer = buffer_from_resource(view->resource);
        if (!buffer->buffer_object)
            continue;
        bo_gl = wined3d_bo_gl(buffer->buffer_object);
        wined3d_shader_resource_view_buffer_range(view, &offset, &size);
        offset += bo_gl->b.buffer_offset;
        size = sizes[i];
        if (!fresh && context_gl->merged.members[i].source == bo_gl->id
                && context_gl->merged.members[i].offset == offset && context_gl->merged.members[i].size == size
                && context_gl->merged.members[i].dst == words[i] * 4
                && context_gl->merged.members[i].serial == bo_gl->b.content_serial)
            continue;
        wined3d_context_gl_order_nvfp_bo(context_gl, bo_gl);
        wined3d_context_gl_bind_bo(context_gl, GL_COPY_READ_BUFFER, bo_gl->id);
        wined3d_context_gl_bind_bo(context_gl, GL_COPY_WRITE_BUFFER, context_gl->merged.bo);
        GL_EXTCALL(glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, offset, words[i] * 4, size));
        wined3d_context_gl_reference_bo(context_gl, bo_gl);
        context_gl->merged.members[i].source = bo_gl->id;
        context_gl->merged.members[i].offset = offset;
        context_gl->merged.members[i].size = size;
        context_gl->merged.members[i].dst = words[i] * 4;
        context_gl->merged.members[i].serial = bo_gl->b.content_serial;
    }
    checkGLcall("merged buffer texture");

    wined3d_context_gl_active_texture(context_gl, gl_info, unit);
    wined3d_context_gl_bind_texture(context_gl, GL_TEXTURE_BUFFER, context_gl->merged.texture);
    if (gl_info->supported[ARB_SAMPLER_OBJECTS])
        GL_EXTCALL(glBindSampler(unit, 0));
    if (unit < ARRAY_SIZE(context_gl->unit_bindings))
        context_gl->unit_bindings[unit].view = NULL;
}

static void wined3d_context_gl_bind_unordered_access_views(struct wined3d_context_gl *context_gl,
        const struct wined3d_shader *shader, struct wined3d_unordered_access_view * const *views)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct wined3d_unordered_access_view_gl *view_gl;
    const struct wined3d_format_gl *format_gl;
    GLuint texture_name;
    unsigned int i;
    GLint level;

    if (!shader)
        return;

    /* WINESKIN: OpenGL without images reads the views as textures. */
    if (!gl_info->supported[ARB_SHADER_IMAGE_LOAD_STORE])
    {
        wined3d_context_gl_bind_unordered_access_view_textures(context_gl, shader, views);
        return;
    }

    for (i = 0; i < WINED3D_GL_IMAGE_VIEW_COUNT; ++i) /* WINESKIN */
    {
        if (!views[i])
        {
            if (shader->reg_maps.uav_resource_info[i].type)
                WARN("No unordered access view bound at index %u.\n", i);
            GL_EXTCALL(glBindImageTexture(i, 0, 0, GL_FALSE, 0, GL_READ_WRITE, GL_R8));
            continue;
        }

        view_gl = wined3d_unordered_access_view_gl(views[i]);
        if (view_gl->gl_view.name)
        {
            texture_name = view_gl->gl_view.name;
            level = 0;
        }
        else if (view_gl->v.resource->type != WINED3D_RTYPE_BUFFER)
        {
            struct wined3d_texture_gl *texture_gl = wined3d_texture_gl(texture_from_resource(view_gl->v.resource));
            texture_name = wined3d_texture_gl_get_texture_name(texture_gl, &context_gl->c, FALSE);
            level = view_gl->v.desc.u.texture.level_idx;
        }
        else
        {
            FIXME("Unsupported buffer unordered access view.\n");
            GL_EXTCALL(glBindImageTexture(i, 0, 0, GL_FALSE, 0, GL_READ_WRITE, GL_R8));
            continue;
        }

        format_gl = wined3d_format_gl(view_gl->v.format);
        GL_EXTCALL(glBindImageTexture(i, texture_name, level, GL_TRUE, 0, GL_READ_WRITE,
                format_gl->internal));

        if (view_gl->counter_bo.id)
            GL_EXTCALL(glBindBufferRange(GL_ATOMIC_COUNTER_BUFFER, i, view_gl->counter_bo.id,
                    view_gl->counter_bo.b.buffer_offset, view_gl->counter_bo.size));
    }
    checkGLcall("Bind unordered access views");
}

static bool is_resource_rtv_bound(const struct wined3d_state *state, const struct wined3d_resource *resource)
{
    unsigned int i;

    if (state->fb.depth_stencil && state->fb.depth_stencil->resource == resource)
        return true;

    if (!resource->rtv_bind_count_device)
        return false;

    for (i = 0; i < ARRAY_SIZE(state->fb.render_targets); ++i)
    {
        if (state->fb.render_targets[i] && state->fb.render_targets[i]->resource == resource)
            return true;
    }

    return false;
}

static void context_gl_load_shader_resources(struct wined3d_context_gl *context_gl,
        const struct wined3d_state *state, unsigned int shader_mask)
{
    struct wined3d_shader_sampler_map_entry *entry;
    struct wined3d_shader_resource_view_gl *srv_gl;
    struct wined3d_shader_resource_view *view;
    struct wined3d_sampler *sampler;
    struct wined3d_shader *shader;
    struct wined3d_buffer *buffer;
    unsigned int i, j;

    for (i = 0; i < WINED3D_SHADER_TYPE_COUNT; ++i)
    {
        if (!(shader_mask & (1u << i)))
            continue;

        if (!(shader = state->shader[i]))
        {
            if (i == WINED3D_SHADER_TYPE_PIXEL)
            {
                uint32_t ffu_map = context_gl->c.fixed_function_usage_map;

                while (ffu_map)
                {
                    i = wined3d_bit_scan(&ffu_map);

                    view = state->shader_resource_view[WINED3D_SHADER_TYPE_PIXEL][i];
                    sampler = state->sampler[WINED3D_SHADER_TYPE_PIXEL][i];

                    if (view)
                        wined3d_texture_load(texture_from_resource(view->resource),
                                &context_gl->c, sampler->desc.srgb_decode);
                }
            }

            continue;
        }

        for (j = 0; j < WINED3D_MAX_CBS; ++j)
        {
            if (!state->cb[i][j].buffer)
                continue;

            buffer = state->cb[i][j].buffer;
            wined3d_buffer_load(buffer, &context_gl->c, state);
            wined3d_context_gl_reference_buffer(context_gl, buffer);
            if (!buffer->bo_user.valid)
                device_invalidate_state(context_gl->c.device, STATE_CONSTANT_BUFFER(i));
        }

        for (j = 0; j < shader->reg_maps.sampler_map.count; ++j)
        {
            entry = &shader->reg_maps.sampler_map.entries[j];

            if (!(view = state->shader_resource_view[i][entry->resource_idx]))
                continue;

            if (is_resource_rtv_bound(state, view->resource))
                context_gl->c.uses_fbo_attached_resources = 1;

            if (view->resource->type == WINED3D_RTYPE_BUFFER)
            {
                buffer = buffer_from_resource(view->resource);
                wined3d_buffer_load(buffer, &context_gl->c, state);
                wined3d_context_gl_reference_buffer(context_gl, buffer);

                srv_gl = wined3d_shader_resource_view_gl(view);
                if (!srv_gl->bo_user.valid)
                    wined3d_shader_resource_view_gl_update(srv_gl, context_gl);
                /* WINESKIN: see struct wined3d_gl_view. */
                if (srv_gl->gl_view.range_bo && buffer->buffer_object)
                    wined3d_gl_view_load_buffer_range(&srv_gl->gl_view, buffer->buffer_object, false, context_gl);
            }
            else
            {
                BOOL srgb = TRUE;

                if (entry->sampler_idx != WINED3D_SAMPLER_DEFAULT
                        && (sampler = state->sampler[i][entry->sampler_idx]))
                    srgb = sampler->desc.srgb_decode;

                wined3d_texture_load(texture_from_resource(view->resource), &context_gl->c, srgb);
                srv_gl = wined3d_shader_resource_view_gl(view);
                if (srv_gl->gl_view.copy) /* WINESKIN: see view_copy_gl.c */
                {
                    if (srv_gl->v.component_mapping_set)
                        wined3d_gl_view_copy_set_mapping(&srv_gl->gl_view, srv_gl->v.component_mapping);
                    wined3d_gl_view_load_copy(&srv_gl->gl_view, context_gl);
                }
            }
        }
    }
}

/* WINESKIN: the framebuffer of a compute shader's draws (glsl_cs_ps.h): "count" colour targets, drawn
 * to in order, and no depth buffer. Context activation is done by the caller. */
void wined3d_context_gl_apply_fbo_state_targets(struct wined3d_context_gl *context_gl,
        const struct wined3d_rendertarget_info *targets, unsigned int count)
{
    struct wined3d_rendertarget_info ds_info = {{0}};
    uint32_t rt_mask = (1u << count) - 1, *cur_mask;

    memset(context_gl->blit_targets, 0, sizeof(context_gl->blit_targets));
    memcpy(context_gl->blit_targets, targets, count * sizeof(*targets));
    wined3d_context_gl_apply_fbo_state(context_gl, GL_FRAMEBUFFER, context_gl->blit_targets, &ds_info,
            WINED3D_LOCATION_TEXTURE_RGB, 0);
    cur_mask = context_gl->current_fbo ? &context_gl->current_fbo->rt_mask : &context_gl->draw_buffers_mask;
    if (rt_mask != *cur_mask)
    {
        wined3d_context_gl_apply_draw_buffers(context_gl, rt_mask);
        *cur_mask = rt_mask;
    }
    context_invalidate_state(&context_gl->c, STATE_FRAMEBUFFER);
}

/* WINESKIN: the constant buffers and resource views of a compute shader drawn as a fragment shader
 * (glsl_cs_ps.h). Context activation is done by the caller. */
void wined3d_context_gl_load_compute_resources(struct wined3d_context_gl *context_gl, const struct wined3d_state *state)
{
    context_gl_load_shader_resources(context_gl, state, 1u << WINED3D_SHADER_TYPE_COMPUTE);
}

static void context_gl_load_unordered_access_resources(struct wined3d_context_gl *context_gl,
        const struct wined3d_shader *shader, struct wined3d_unordered_access_view * const *views)
{
    struct wined3d_unordered_access_view_gl *uav_gl;
    struct wined3d_unordered_access_view *view;
    struct wined3d_texture *texture;
    struct wined3d_buffer *buffer;
    unsigned int i;

    context_gl->c.uses_uavs = 0;

    if (!shader)
        return;

    for (i = 0; i < MAX_UNORDERED_ACCESS_VIEWS; ++i)
    {
        if (!(view = views[i]))
            continue;

        if (view->resource->type == WINED3D_RTYPE_BUFFER)
        {
            buffer = buffer_from_resource(view->resource);
            wined3d_buffer_acquire_bo_for_write(buffer, &context_gl->c);
            wined3d_buffer_load_location(buffer, &context_gl->c, WINED3D_LOCATION_BUFFER);
            wined3d_unordered_access_view_invalidate_location(view, ~WINED3D_LOCATION_BUFFER);
            wined3d_context_gl_reference_buffer(context_gl, buffer);

            uav_gl = wined3d_unordered_access_view_gl(view);
            if (!uav_gl->bo_user.valid)
                wined3d_unordered_access_view_gl_update(uav_gl, context_gl);
        }
        else
        {
            texture = texture_from_resource(view->resource);
            wined3d_texture_load(texture, &context_gl->c, FALSE);
            /* WINESKIN: OpenGL without images reads the view as a texture
             * and writes nothing (shader_glsl_declare_image_emulation). */
            if (!context_gl->gl_info->supported[ARB_SHADER_IMAGE_LOAD_STORE])
                wined3d_unordered_access_view_gl_load_copy(wined3d_unordered_access_view_gl(view), context_gl);
            else
            wined3d_unordered_access_view_invalidate_location(view, ~WINED3D_LOCATION_TEXTURE_RGB);
        }

        context_gl->c.uses_uavs = 1;
    }
}

/* WINESKIN: the texture views among the operations of the shader of stage
 * "type" (a graphics stage) on them the NVIDIA fast path's
 * translator can carry (wined3d_shader_reg_maps.nvfp_texture_uav_mask)
 * whose bound view gets a linear shadow (view.c,
 * wined3d_unordered_access_view_gl_nvfp_shadowable()): which variant of the
 * shader the draw needs (ps_compile_args.nvfp_shadow_mask and the like,
 * wined3d_context_gl.ps_nvfp_shadow_mask). None does without the translator, or
 * when the pixel shader's stores are drawn into the view
 * (wined3d_state_uses_uav_store). */
static uint64_t wined3d_context_gl_nvfp_shadow_mask(const struct wined3d_context_gl *context_gl,
        const struct wined3d_state *state, enum wined3d_shader_type type)
{
    const struct wined3d_shader *ps = state->shader[type];
    const struct wined3d_unordered_access_view *view;
    uint64_t mask, ret = 0;
    unsigned int i;

    if (!context_gl->gl_info->nv_fastpath || !ps || !(mask = ps->reg_maps.nvfp_texture_uav_mask)
            || !wined3d_glsl_nvfp_translate_enabled() || wined3d_state_uses_uav_store(state, context_gl->c.d3d_info))
        return 0;
    while (mask)
    {
        i = wined3d_bit_scan64(&mask);
        if ((view = state->unordered_access_view[WINED3D_PIPELINE_GRAPHICS][i])
                && wined3d_unordered_access_view_gl_nvfp_shadowable(view))
            ret |= (uint64_t)1 << i;
    }
    return ret;
}

/* WINESKIN: the stage's field of wined3d_context_gl.ps_nvfp_shadow_mask and the like. */
static uint64_t *wined3d_context_gl_stage_nvfp_shadow_mask(struct wined3d_context_gl *context_gl,
        enum wined3d_shader_type type)
{
    switch (type)
    {
        case WINED3D_SHADER_TYPE_PIXEL:    return &context_gl->ps_nvfp_shadow_mask;
        case WINED3D_SHADER_TYPE_VERTEX:   return &context_gl->vs_nvfp_shadow_mask;
        case WINED3D_SHADER_TYPE_HULL:     return &context_gl->hs_nvfp_shadow_mask;
        case WINED3D_SHADER_TYPE_DOMAIN:   return &context_gl->ds_nvfp_shadow_mask;
        case WINED3D_SHADER_TYPE_GEOMETRY: return &context_gl->gs_nvfp_shadow_mask;
        default:                           return NULL;
    }
}

static void wined3d_context_gl_update_nvfp_shadow_mask(struct wined3d_context_gl *context_gl,
        const struct wined3d_state *state)
{
    unsigned int type;
    uint64_t mask;

    for (type = 0; type < WINED3D_SHADER_TYPE_GRAPHICS_COUNT; ++type)
    {
        uint64_t *stage_mask = wined3d_context_gl_stage_nvfp_shadow_mask(context_gl, type);

        mask = wined3d_context_gl_nvfp_shadow_mask(context_gl, state, type);
        if (mask != *stage_mask)
        {
            *stage_mask = mask;
            context_gl->c.shader_update_mask |= 1u << type;
        }
    }
}

/* WINESKIN: whether this draw's pixel shader writes an unordered access view
 * through the NVIDIA fast path (nv_fastpath.c), a buffer view or a texture
 * view with a shadow (context_gl->ps_nvfp_shadow_mask), or another stage's
 * shader may (with the translator, its buffer views and its texture views
 * with a shadow), and the draw has no render target or
 * depth buffer of its own: it needs a throwaway colour attachment so the
 * draw runs (wined3d_context_gl_ensure_nvfp_dummy_rt). */
static bool wined3d_ps_needs_nvfp_dummy_rt(struct wined3d_context_gl *context_gl,
        const struct wined3d_state *state)
{
    const struct wined3d_shader *ps = state->shader[WINED3D_SHADER_TYPE_PIXEL];
    bool has_fastpath_uav = false;
    unsigned int i, type;

    if (!context_gl->gl_info->nv_fastpath)
        return false;
    if (state->fb.depth_stencil)
        return false;
    for (i = 0; i < ARRAY_SIZE(state->fb.render_targets); ++i)
        if (state->fb.render_targets[i])
            return false;
    for (i = 0; ps && i < ARRAY_SIZE(ps->reg_maps.uav_resource_info); ++i)
        if (ps->reg_maps.uav_resource_info[i].type == WINED3D_SHADER_RESOURCE_BUFFER
                || (context_gl->ps_nvfp_shadow_mask & ((uint64_t)1 << i)))
            has_fastpath_uav = true;
    for (type = 0; type < WINED3D_SHADER_TYPE_GRAPHICS_COUNT && wined3d_glsl_nvfp_translate_enabled(); ++type)
    {
        const struct wined3d_shader *shader = state->shader[type];

        if (type == WINED3D_SHADER_TYPE_PIXEL || !shader)
            continue;
        for (i = 0; i < ARRAY_SIZE(shader->reg_maps.uav_resource_info); ++i)
            if (shader->reg_maps.uav_resource_info[i].type == WINED3D_SHADER_RESOURCE_BUFFER
                    || (*wined3d_context_gl_stage_nvfp_shadow_mask(context_gl, type) & ((uint64_t)1 << i)))
                has_fastpath_uav = true;
    }
    return has_fastpath_uav;
}

/* WINESKIN: whether this draw's pixel shader writes an unordered access view
 * through the NVIDIA fast path (nv_fastpath.c), and none of the render targets
 * that are bound. With no draw buffer the driver runs no fragment program, and
 * the stores are lost; with one whose colour mask is off it does. The first
 * target bound is then the draw buffer (find_draw_buffers_mask()), and no
 * colour is written (blend_writemask() in ffp_gl.c). */
static bool wined3d_ps_needs_nvfp_masked_rt(const struct wined3d_context_gl *context_gl,
        const struct wined3d_state *state)
{
    const struct wined3d_shader *ps = state->shader[WINED3D_SHADER_TYPE_PIXEL];
    const struct wined3d_rendertarget_view *rtv;
    bool has_fastpath_uav = false, has_rt = false;
    uint64_t uav_mask;
    unsigned int i;

    if (!context_gl->gl_info->nv_fastpath || !ps || !ps->reg_maps.uav_mask
            || (state->blend_state && state->blend_state->dual_source)
            || wined3d_state_uses_uav_store(state, context_gl->c.d3d_info))
        return false;
    for (i = 0; i < ARRAY_SIZE(state->fb.render_targets) && i < context_gl->gl_info->limits.buffers; ++i)
    {
        if (!(rtv = state->fb.render_targets[i]) || rtv->format->id == WINED3DFMT_NULL)
            continue;
        if (ps->reg_maps.rt_mask & (1u << i))
            return false;
        has_rt = true;
    }
    if (!has_rt)
        return false;
    uav_mask = ps->reg_maps.uav_mask;
    while (uav_mask && !has_fastpath_uav)
    {
        i = wined3d_bit_scan64(&uav_mask);
        has_fastpath_uav = ps->reg_maps.uav_resource_info[i].type == WINED3D_SHADER_RESOURCE_BUFFER
                || (context_gl->ps_nvfp_shadow_mask & ((uint64_t)1 << i));
    }
    return has_fastpath_uav;
}

/* WINESKIN: macOS draws only into the first layer of a layered colour
 * attachment at a nonzero mip, whatever layer the geometry stage selects. A
 * draw that selects layers there, with one 2D array view and no other
 * attachment, is replayed once for each layer of the view with that layer
 * attached alone (wined3d_context_gl_draw_layered_mip()). Its geometry shader
 * variant (gs_compile_args.layer_pass) emits only what goes to the attached
 * layer: wined3d's own geometry shaders the primitives whose first vertex
 * names it, the application's the vertices that name it. The vkd3d GLSL
 * backend's geometry shaders have no such variant. */
static bool wined3d_state_uses_layered_mip_pass(const struct wined3d_state *state)
{
    const struct wined3d_rendertarget_view *rtv = state->fb.render_targets[0];
    const struct wined3d_shader *gs = state->shader[WINED3D_SHADER_TYPE_GEOMETRY];
    unsigned int i;

    if (!rtv || rtv->resource->type != WINED3D_RTYPE_TEXTURE_2D || state->fb.depth_stencil
            || !gs || !gs->reg_maps.render_target_array || rtv->layer_count <= 1 || use_transform_feedback(state)
            || is_rasterization_disabled(gs)
            || (gs->function && wined3d_settings.shader_backend == WINED3D_SHADER_BACKEND_GLSL_VKD3D))
        return false;
    for (i = 1; i < ARRAY_SIZE(state->fb.render_targets); ++i)
        if (state->fb.render_targets[i])
            return false;
    return rtv->sub_resource_idx % texture_from_resource(rtv->resource)->level_count != 0;
}

/* WINESKIN: the throwaway colour texture for a no-render-target fast-path draw,
 * grown to cover the viewport. Returns its GL name, or 0 on failure (the draw,
 * which has no other attachment, is then skipped). STATE_FRAMEBUFFER is invalidated
 * when the texture is (re)created so the framebuffer re-binds it. */
static GLuint wined3d_context_gl_ensure_nvfp_dummy_rt(struct wined3d_context_gl *context_gl,
        const struct wined3d_state *state)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    unsigned int width = 1, height = 1, limit = gl_info->limits.texture_size;
    GLenum error;

    for (unsigned int i = 0; i < state->viewport_count; ++i)
    {
        double right = (double)state->viewports[i].x + state->viewports[i].width;
        double bottom = (double)state->viewports[i].y + state->viewports[i].height;

        /* The viewport bounds the fragments produced; the attachment clips to
         * its own size, so it must cover the viewport, up to the texture limit. */
        if (right > width)
            width = right >= limit ? limit : (unsigned int)right + ((double)(unsigned int)right < right);
        if (bottom > height)
            height = bottom >= limit ? limit : (unsigned int)bottom + ((double)(unsigned int)bottom < bottom);
    }
    if (context_gl->nvfp_dummy_rt && width <= context_gl->nvfp_dummy_rt_width
            && height <= context_gl->nvfp_dummy_rt_height)
        return context_gl->nvfp_dummy_rt;

    if (!context_gl->nvfp_dummy_rt)
        gl_info->gl_ops.gl.p_glGenTextures(1, &context_gl->nvfp_dummy_rt);
    if (!context_gl->nvfp_dummy_rt)
        return 0;
    /* Binds on the active unit; the shader-resource bindings are invalidated so
     * the unit is restored for the next draw. */
    wined3d_context_gl_bind_texture(context_gl, GL_TEXTURE_2D, context_gl->nvfp_dummy_rt);
    context_invalidate_state(&context_gl->c, STATE_GRAPHICS_SHADER_RESOURCE_BINDING);
    /* An unsigned-integer format: the sentinel fragment output at location 0 is
     * a uvec4, so the attachment there must be integer too. The contents are
     * discarded, so the 8-bit components do not matter. */
    while (gl_info->gl_ops.gl.p_glGetError());
    gl_info->gl_ops.gl.p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8UI, width, height, 0,
            GL_RGBA_INTEGER, GL_UNSIGNED_BYTE, NULL);
    gl_info->gl_ops.gl.p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    gl_info->gl_ops.gl.p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    gl_info->gl_ops.gl.p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    if ((error = gl_info->gl_ops.gl.p_glGetError()))
    {
        WARN("Could not size the fast-path dummy render target %ux%u, error %#x.\n", width, height, error);
        context_gl->nvfp_dummy_rt_width = context_gl->nvfp_dummy_rt_height = 0;
        return 0;
    }
    context_gl->nvfp_dummy_rt_width = width;
    context_gl->nvfp_dummy_rt_height = height;
    context_invalidate_state(&context_gl->c, STATE_FRAMEBUFFER);
    return context_gl->nvfp_dummy_rt;
}

static void context_gl_load_stream_output_buffers(struct wined3d_context_gl *context_gl,
        const struct wined3d_state *state)
{
    struct wined3d_buffer *buffer;
    unsigned int i;

    for (i = 0; i < ARRAY_SIZE(state->stream_output); ++i)
    {
        if (!(buffer = state->stream_output[i].buffer))
            continue;

        wined3d_buffer_acquire_bo_for_write(buffer, &context_gl->c);

        wined3d_buffer_load(buffer, &context_gl->c, state);
        wined3d_buffer_invalidate_location(buffer, ~WINED3D_LOCATION_BUFFER);
        if (buffer->buffer_object) /* WINESKIN: the GPU writes it; see struct wined3d_bo */
            buffer->buffer_object->cl_mirror_serial = 0;
        wined3d_context_gl_reference_buffer(context_gl, buffer);
        if (!buffer->bo_user.valid)
            device_invalidate_state(context_gl->c.device, STATE_STREAM_OUTPUT);
    }
}

/* WINESKIN: whether pixel shaders that write a conservative depth test the depth themselves
 * (wined3d_context_gl_find_early_z()). WINESKIN_NO_EARLY_Z=1 turns it off. */
static bool wined3d_early_z_enabled(void)
{
    static int enabled = -1;

    if (enabled < 0)
    {
        const char *env = getenv("WINESKIN_NO_EARLY_Z");

        enabled = !(env && *env && *env != '0');
    }
    return enabled;
}

/* WINESKIN: the margin of a pixel shader's own depth test (wined3d_context_gl_find_early_z()) for depth view
 * format "format": the test discards a fragment only when its rasterized depth fails by more than the margin.
 * Without clip control the depth of gl_FragCoord is off by up to ~6e-8 (wined3d_shader_frag_z()), and a
 * fixed-point format rounds the depth it stores to its unit: the margin is two units of a fixed-point format, and
 * 2^-23 for a floating-point one, or none where the test compares the position input's depth from the clip-space
 * depth (frag_z), which is Direct3D's. Returns false for a format without a known margin. */
static bool wined3d_early_z_margin(const struct wined3d_format *format, bool frag_z, float *margin)
{
    if (format->attrs & WINED3D_FORMAT_ATTR_FLOAT)
        *margin = frag_z ? 0.0f : 1.0f / 8388608.0f;
    else if (format->depth_size == 24)
        *margin = 1.0f / 8388608.0f;
    else if (format->depth_size == 16)
        *margin = 1.0f / 32768.0f;
    else
        return false;
    return true;
}

/* WINESKIN: OpenGL 4.1 has no conservative depth, so a pixel shader that writes its depth runs for every
 * fragment, hidden or not. A shader that writes SV_DepthGreaterEqual writes a depth no nearer than the
 * rasterized one: where the depth test is LESS or LESS_EQUAL, a fragment whose rasterized depth fails against the
 * stored depth fails with its written depth too, and the shader can discard it before its other work (mirrored
 * for SV_DepthLessEqual with GREATER or GREATER_EQUAL). The shader reads the stored depth from the draw's depth
 * buffer, bound as a texture to a unit of its own (WINED3D_EARLY_Z_SLOT). A read can return a depth older than
 * the draw's own writes, which is farther in the direction of the test, so it rejects less and never more; the
 * depth test itself still runs.
 *
 * Returns the draw's ps_compile_args.early_z, 0 where the shader runs as it is. That is every draw where a
 * discarded fragment could differ from one that fails the depth test, or where the rasterized depth the shader
 * can see is not surely the one the test would compare:
 * - a stencil test that writes when the stencil or the depth test fails, a shader with unordered access views
 *   (it stores also when its depth fails) or with forced early depth-stencil, a depth bounds test;
 * - a depth bias (the polygon offset is in gl_FragCoord.z and not in a written depth), a forced sample count;
 * - with the depth clip off, a viewport whose depth range is not 0 to 1 (the depth is clamped to the range);
 * - a depth buffer that is not a 2D texture or one layer of an array (a cube map has no texel fetch, and a
 *   fragment shader can't read the layer of a layered draw), one drawn through a renderbuffer, one with a format
 *   without a known margin (wined3d_early_z_margin()), one whose first component a texture swizzle moves, or one
 *   that a stage of the draw reads some levels of, or with a component mapping
 *   (wined3d_shader_resource_view_gl_apply_view() sets both on the texture itself);
 * - a shader whose samplers leave no unit.
 * In a multisample depth buffer the shader discards a fragment only when the depth fails against every sample
 * of the pixel: a written depth is the same for all of them. */
static uint16_t wined3d_context_gl_find_early_z(const struct wined3d_context_gl *context_gl,
        const struct wined3d_state *state)
{
    const struct wined3d_shader *shader = state->shader[WINED3D_SHADER_TYPE_PIXEL];
    const struct wined3d_depth_stencil_state *d = state->depth_stencil_state;
    const struct wined3d_rasterizer_state *r = state->rasterizer_state;
    const struct wined3d_rendertarget_view *dsv = state->fb.depth_stencil;
    const struct wined3d_shader_resource_view *view;
    const struct wined3d_texture_gl *texture_gl;
    enum wined3d_cmp_func func;
    unsigned int i, j, samples;
    const struct gl_texture *gl_tex;
    uint16_t early_z;
    float margin;

    if (!shader || (shader->u.ps.depth_output != WINED3DSPR_DEPTHOUTGE
            && shader->u.ps.depth_output != WINED3DSPR_DEPTHOUTLE))
        return 0;
    if (!dsv || !wined3d_early_z_enabled() || shader->reg_maps.uav_mask || shader->u.ps.force_early_depth_stencil
            || state->depth_bounds_enable)
        return 0;

    func = d ? d->desc.depth_func : WINED3D_CMP_LESS;
    if (d && !d->desc.depth)
        return 0;
    if (shader->u.ps.depth_output == WINED3DSPR_DEPTHOUTGE)
    {
        if (func != WINED3D_CMP_LESS && func != WINED3D_CMP_LESSEQUAL)
            return 0;
        early_z = func == WINED3D_CMP_LESS ? WINED3D_EARLY_Z_EQUAL : 0;
    }
    else
    {
        if (func != WINED3D_CMP_GREATER && func != WINED3D_CMP_GREATEREQUAL)
            return 0;
        early_z = func == WINED3D_CMP_GREATER ? WINED3D_EARLY_Z_EQUAL : 0;
    }
    if (d && d->desc.stencil && d->desc.stencil_write_mask && dsv->format->stencil_size
            && (d->desc.front.depth_fail_op != WINED3D_STENCIL_OP_KEEP
            || d->desc.back.depth_fail_op != WINED3D_STENCIL_OP_KEEP
            || (d->desc.front.fail_op != WINED3D_STENCIL_OP_KEEP && d->desc.front.func != WINED3D_CMP_ALWAYS)
            || (d->desc.back.fail_op != WINED3D_STENCIL_OP_KEEP && d->desc.back.func != WINED3D_CMP_ALWAYS)))
        return 0;

    if (r)
    {
        if (r->desc.depth_bias != 0.0f || r->desc.scale_bias != 0.0f || r->desc.forced_sample_count)
            return 0;
        if (!r->desc.depth_clip)
        {
            for (i = 0; i < state->viewport_count; ++i)
            {
                if (state->viewports[i].min_z != 0.0f || state->viewports[i].max_z != 1.0f)
                    return 0;
            }
        }
    }

    if (dsv->resource->type != WINED3D_RTYPE_TEXTURE_2D || dsv->layer_count != 1
            || dsv->resource->draw_binding != WINED3D_LOCATION_TEXTURE_RGB
            || !wined3d_early_z_margin(dsv->format, false, &margin))
        return 0;
    texture_gl = wined3d_texture_gl(texture_from_resource(dsv->resource));
    gl_tex = &texture_gl->texture_rgb;
    if (texture_gl->current_renderbuffer || !is_identity_fixup(texture_gl->t.resource.format->color_fixup)
            || (gl_tex->view_swizzle && gl_tex->view_mapping[0]))
        return 0;
    switch (texture_gl->target)
    {
        case GL_TEXTURE_2D:
            early_z |= WINED3D_EARLY_Z_2D;
            break;
        case GL_TEXTURE_2D_ARRAY:
            early_z |= WINED3D_EARLY_Z_2D_ARRAY;
            break;
        case GL_TEXTURE_2D_MULTISAMPLE:
        case GL_TEXTURE_2D_MULTISAMPLE_ARRAY:
            early_z |= texture_gl->target == GL_TEXTURE_2D_MULTISAMPLE
                    ? WINED3D_EARLY_Z_2D_MS : WINED3D_EARLY_Z_2D_MS_ARRAY;
            samples = wined3d_resource_get_sample_count(dsv->resource);
            if (!samples || samples > 32)
                return 0;
            early_z |= samples << WINED3D_EARLY_Z_SAMPLES_SHIFT;
            break;
        default:
            return 0;
    }
    if (wined3d_gl_limits_get_uav_texture_unit(&context_gl->gl_info->limits, &shader->reg_maps,
            WINED3D_EARLY_Z_SLOT) == ~0u)
        return 0;

    for (i = 0; i < WINED3D_SHADER_TYPE_GRAPHICS_COUNT; ++i)
    {
        const struct wined3d_shader *stage = state->shader[i];

        if (!stage)
            continue;
        for (j = 0; j < stage->reg_maps.sampler_map.count; ++j)
        {
            if ((view = state->shader_resource_view[i][stage->reg_maps.sampler_map.entries[j].resource_idx])
                    && view->resource == dsv->resource && (view->desc.u.texture.level_idx
                    || view->desc.u.texture.level_count < texture_gl->t.level_count
                    || (view->component_mapping_set && view->component_mapping[0])))
                return 0;
        }
    }
    return early_z;
}

/* WINESKIN: binds the draw's depth buffer to the unit the pixel shader reads it from, and gives the program the
 * level and layer of the depth view and the margin of its format (wined3d_context_gl_find_early_z()). The
 * sampler object makes the read plain: no comparison, no filter. The texture is the framebuffer's depth
 * attachment too, which takes a texture barrier before the draw: the shader then reads what the draws before it
 * wrote. Context activation is done by the caller. */
static void wined3d_context_gl_bind_early_z(struct wined3d_context_gl *context_gl, const struct wined3d_state *state)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    const struct wined3d_rendertarget_view *dsv = state->fb.depth_stencil;
    struct wined3d_texture_gl *texture_gl = wined3d_texture_gl(texture_from_resource(dsv->resource));
    struct gl_texture *gl_tex;
    float value[4] = {0.0f};
    unsigned int unit;

    if ((unit = wined3d_gl_limits_get_uav_texture_unit(&gl_info->limits,
            &state->shader[WINED3D_SHADER_TYPE_PIXEL]->reg_maps, WINED3D_EARLY_Z_SLOT)) == ~0u)
        return;
    if (!context_gl->early_z_sampler)
    {
        GL_EXTCALL(glGenSamplers(1, &context_gl->early_z_sampler));
        GL_EXTCALL(glSamplerParameteri(context_gl->early_z_sampler, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST));
        GL_EXTCALL(glSamplerParameteri(context_gl->early_z_sampler, GL_TEXTURE_MAG_FILTER, GL_NEAREST));
        GL_EXTCALL(glSamplerParameteri(context_gl->early_z_sampler, GL_TEXTURE_COMPARE_MODE, GL_NONE));
    }
    wined3d_context_gl_active_texture(context_gl, gl_info, unit);
    wined3d_texture_gl_bind(texture_gl, context_gl, FALSE);
    /* Levels that a view of an earlier draw left on the texture. */
    gl_tex = wined3d_texture_gl_get_gl_texture(texture_gl, FALSE);
    if (texture_gl->target != GL_TEXTURE_2D_MULTISAMPLE && texture_gl->target != GL_TEXTURE_2D_MULTISAMPLE_ARRAY
            && (gl_tex->view_levels || gl_tex->sampler_desc.mip_base_level))
    {
        gl_info->gl_ops.gl.p_glTexParameteri(texture_gl->target, GL_TEXTURE_BASE_LEVEL, 0);
        gl_info->gl_ops.gl.p_glTexParameteri(texture_gl->target, GL_TEXTURE_MAX_LEVEL, texture_gl->t.level_count - 1);
        gl_tex->sampler_desc.mip_base_level = 0;
        gl_tex->view_levels = false;
    }
    GL_EXTCALL(glBindSampler(unit, context_gl->early_z_sampler));
    checkGLcall("bind early depth test texture");
    if (unit < ARRAY_SIZE(context_gl->unit_bindings))
        context_gl->unit_bindings[unit].view = NULL;

    value[0] = dsv->sub_resource_idx % texture_gl->t.level_count;
    value[1] = dsv->sub_resource_idx / texture_gl->t.level_count;
    wined3d_early_z_margin(dsv->format, wined3d_shader_frag_z(state->shader[WINED3D_SHADER_TYPE_PIXEL],
            context_gl->c.d3d_info), &value[2]);
    wined3d_glsl_upload_early_z(context_gl, value);
    context_gl->c.uses_fbo_attached_resources = 1;
}

/* Context activation is done by the caller. */
static BOOL context_apply_draw_state(struct wined3d_context *context,
        const struct wined3d_device *device, const struct wined3d_state *state, BOOL indexed)
{
    const struct wined3d_state_entry *state_table = context->state_table;
    struct wined3d_context_gl *context_gl = wined3d_context_gl(context);
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    const struct wined3d_fb_state *fb = &state->fb;
    unsigned int i, base;
    uint32_t map;

    context->uses_fbo_attached_resources = 0;

    /* WINESKIN: the geometry shader variant and the framebuffer follow
     * wined3d_state_uses_layered_mip_pass(). */
    if (wined3d_state_uses_layered_mip_pass(state) != context_gl->layered_mip_mode)
    {
        context_gl->layered_mip_mode = !context_gl->layered_mip_mode;
        context->shader_update_mask |= 1u << WINED3D_SHADER_TYPE_GEOMETRY;
        context_invalidate_state(context, STATE_FRAMEBUFFER);
    }

    /* WINESKIN: the pixel shader variant follows which texture views get a
     * shadow (wined3d_context_gl_nvfp_shadow_mask). */
    wined3d_context_gl_update_nvfp_shadow_mask(context_gl, state);

    /* WINESKIN: a fast-path pixel shader that writes an unordered access
     * view with no render target of its own draws into a throwaway colour
     * target (nv_fastpath.c), so the fragment stage runs. The flag follows the
     * draw; its change invalidates the framebuffer, which binds or drops that
     * target (context_state_fb). */
    if (wined3d_ps_needs_nvfp_dummy_rt(context_gl, state))
    {
        if (!wined3d_context_gl_ensure_nvfp_dummy_rt(context_gl, state))
            return FALSE;
        if (!context_gl->ps_nvfp_dummy_rt)
        {
            context_gl->ps_nvfp_dummy_rt = true;
            context_invalidate_state(context, STATE_FRAMEBUFFER);
        }
    }
    else if (context_gl->ps_nvfp_dummy_rt)
    {
        context_gl->ps_nvfp_dummy_rt = false;
        context_invalidate_state(context, STATE_FRAMEBUFFER);
    }
    if (wined3d_ps_needs_nvfp_masked_rt(context_gl, state) != context_gl->ps_nvfp_masked_rt)
    {
        context_gl->ps_nvfp_masked_rt = !context_gl->ps_nvfp_masked_rt;
        context_invalidate_state(context, STATE_FRAMEBUFFER);
        context_invalidate_state(context, STATE_BLEND);
    }

    /* WINESKIN: upstream's condition:
    if (!have_framebuffer_attachment(gl_info->limits.buffers, fb->render_targets, fb->depth_stencil)) */
    if (!have_framebuffer_attachment(gl_info->limits.buffers, fb->render_targets, fb->depth_stencil)
            && !wined3d_state_uses_uav_store(state, context->d3d_info)
            && !context_gl->ps_nvfp_dummy_rt)
    {
        if (!gl_info->supported[ARB_FRAMEBUFFER_NO_ATTACHMENTS])
        {
            FIXME("OpenGL implementation does not support framebuffers with no attachments.\n");
            return FALSE;
        }
    }

    /* Preload resources before FBO setup. Texture preload in particular may
     * result in changes to the current FBO, due to using e.g. FBO blits for
     * updating a resource location. */
    wined3d_context_gl_update_tex_unit_map(context_gl, state);
    context_gl_load_shader_resources(context_gl, state, ~(1u << WINED3D_SHADER_TYPE_COMPUTE));
    /* WINESKIN: the views are the draw's when a stage other than the pixel
     * stage reads them too (wined3d_context_gl_bind_graphics_uav_textures). */
    {
        const struct wined3d_shader *uav_shader = state->shader[WINED3D_SHADER_TYPE_PIXEL];

        for (i = 0; !uav_shader && i < WINED3D_SHADER_TYPE_GRAPHICS_COUNT; ++i)
            if (state->shader[i] && state->shader[i]->reg_maps.uav_mask)
                uav_shader = state->shader[i];
        context_gl_load_unordered_access_resources(context_gl, uav_shader,
                state->unordered_access_view[WINED3D_PIPELINE_GRAPHICS]);
    }
    context_gl_load_stream_output_buffers(context_gl, state);
    /* TODO: Right now the dependency on the vertex shader is necessary
     * since wined3d_stream_info_from_declaration() depends on the reg_maps of
     * the current VS but maybe it's possible to relax the coupling in some
     * situations at least. */
    if (isStateDirty(context, STATE_VDECL) || isStateDirty(context, STATE_STREAMSRC)
            || isStateDirty(context, STATE_SHADER(WINED3D_SHADER_TYPE_VERTEX)))
    {
        context_update_stream_info(context, state);
    }

    map = context->stream_info.use_map;
    while (map)
    {
        const struct wined3d_stream_info_element *e;
        struct wined3d_buffer *buffer;

        e = &context->stream_info.elements[wined3d_bit_scan(&map)];
        buffer = state->streams[e->stream_idx].buffer;

        if (!buffer->bo_user.valid)
            device_invalidate_state(device, STATE_STREAMSRC);
        else
            wined3d_buffer_load(buffer, context, state);
    }
    /* Loading the buffers above may have invalidated the stream info. */
    if (wined3d_context_is_graphics_state_dirty(context, STATE_STREAMSRC))
        context_update_stream_info(context, state);

    map = context->stream_info.use_map;
    while (map)
    {
        const struct wined3d_stream_info_element *e;
        struct wined3d_buffer *buffer;

        e = &context->stream_info.elements[wined3d_bit_scan(&map)];
        buffer = state->streams[e->stream_idx].buffer;

        wined3d_context_gl_reference_buffer(context_gl, buffer);
    }

    if (indexed && state->index_buffer)
    {
        struct wined3d_buffer *buffer = state->index_buffer;

        if (context->stream_info.all_vbo)
        {
            wined3d_buffer_load(buffer, context, state);
            if (!buffer->bo_user.valid)
                device_invalidate_state(device, STATE_INDEXBUFFER);
            wined3d_context_gl_reference_buffer(context_gl, buffer);
        }
        else
        {
            wined3d_buffer_load_sysmem(buffer, context);
        }
    }

    /* WINESKIN: the pixel shader variant and the framebuffer follow whether
     * the shader's stores are its colour output (wined3d_state_uses_uav_store);
     * the variant also follows whether a geometry shader writes the primitive
     * ID (struct ps_compile_args). */
    if (wined3d_state_uses_uav_store(state, context->d3d_info) != context_gl->ps_uav_store)
    {
        context_gl->ps_uav_store = !context_gl->ps_uav_store;
        context->shader_update_mask |= 1u << WINED3D_SHADER_TYPE_PIXEL;
        context_invalidate_state(context, STATE_FRAMEBUFFER);
    }
    if (context_gl->ps_uav_store)
    {
        context_gl->uav_store_layer = 0;
        context_invalidate_state(context, STATE_FRAMEBUFFER);
    }
    if ((state->shader[WINED3D_SHADER_TYPE_GEOMETRY] && state->shader[WINED3D_SHADER_TYPE_GEOMETRY]->function)
            != context_gl->ps_gs_function)
    {
        context_gl->ps_gs_function = !context_gl->ps_gs_function;
        context->shader_update_mask |= 1u << WINED3D_SHADER_TYPE_PIXEL;
    }
    /* WINESKIN: the geometry and pixel shader variants and the polygon offset
     * follow whether the geometry shader clamps the depth bias
     * (wined3d_state_depth_bias_gs()). */
    if (wined3d_state_depth_bias_gs(state, context->d3d_info) != context_gl->depth_bias_gs)
    {
        context_gl->depth_bias_gs = !context_gl->depth_bias_gs;
        context->shader_update_mask |= (1u << WINED3D_SHADER_TYPE_PIXEL) | (1u << WINED3D_SHADER_TYPE_GEOMETRY);
        context_invalidate_state(context, STATE_RASTERIZER);
    }

    for (i = 0, base = 0; i < ARRAY_SIZE(context->dirty_graphics_states); ++i)
    {
        uint32_t dirty_mask = context->dirty_graphics_states[i];

        while (dirty_mask)
        {
            unsigned int state_id = base + wined3d_bit_scan(&dirty_mask);

            state_table[state_id].apply(context, state, state_id);
        }
        base += sizeof(dirty_mask) * CHAR_BIT;
    }

    memset(context->dirty_graphics_states, 0, sizeof(context->dirty_graphics_states));

    /* WINESKIN: the pixel shader variant follows whether the draw tests alpha for coverage (struct
     * ps_compile_args). */
    if (wined3d_state_uses_coverage_test(state) != context_gl->ps_coverage_test)
    {
        context_gl->ps_coverage_test = !context_gl->ps_coverage_test;
        context->shader_update_mask |= 1u << WINED3D_SHADER_TYPE_PIXEL;
    }
    /* WINESKIN: the pixel shader variant follows whether, and how, the shader tests the depth itself
     * (wined3d_context_gl_find_early_z()). */
    {
        uint16_t early_z = wined3d_context_gl_find_early_z(context_gl, state);

        if (early_z != context_gl->ps_early_z)
        {
            TRACE_(d3d_perf)("Pixel shader %p tests the depth itself: %#x.\n",
                    state->shader[WINED3D_SHADER_TYPE_PIXEL], early_z);
            context_gl->ps_early_z = early_z;
            context->shader_update_mask |= 1u << WINED3D_SHADER_TYPE_PIXEL;
        }
    }
    /* WINESKIN: the pixel and geometry shader variants follow the forced
     * sample count (wined3d_state_forced_samples(), which is never 1, and
     * ps_compile_args.forced_sample_one). */
    {
        unsigned int forced = wined3d_state_forced_samples(state, context->d3d_info);

        if (!forced && state->rasterizer_state && state->rasterizer_state->desc.forced_sample_count == 1)
            forced = 1;
        if (forced != context_gl->forced_samples)
        {
            context_gl->forced_samples = forced;
            context->shader_update_mask |= (1u << WINED3D_SHADER_TYPE_PIXEL) | (1u << WINED3D_SHADER_TYPE_GEOMETRY);
        }
    }
    /* WINESKIN: a draw at a forced sample count while an occlusion query is
     * active counts the query's samples through the NVIDIA fast path
     * (wined3d_context_gl_prepare_nvfp_query()); without it the query counts
     * pixels. */
    {
        struct wined3d_occlusion_query *oq = context_gl->active_occlusion_query;
        bool count = false;

        if (oq && !oq->overlapped && context_gl->forced_samples > 1 && state->shader[WINED3D_SHADER_TYPE_PIXEL]
                && context_gl->gl_info->nv_fastpath && wined3d_glsl_nvfp_translate_enabled())
        {
            if ((count = wined3d_context_gl_prepare_nvfp_query(context_gl, oq)))
                oq->nvfp_counted = true;
            else
                WARN_(d3d_perf)("Occlusion query %p counts pixels at a forced sample count.\n", oq);
        }
        if (count != context_gl->nvfp_query)
        {
            context_gl->nvfp_query = count;
            context->shader_update_mask |= 1u << WINED3D_SHADER_TYPE_PIXEL;
        }
    }

    /* WINESKIN: which samplers read texture copies, and with it the pixel and vertex shader variants,
     * follows the shaders, the bindings and the copies (texture_pool_gl.c). */
    if (context_gl->pool_generation != wined3d_texture_pool_generation
            || (context->shader_update_mask & ((1u << WINED3D_SHADER_TYPE_PIXEL) | (1u << WINED3D_SHADER_TYPE_VERTEX))))
        context->update_shader_resource_bindings = 1;
    if (context->update_shader_resource_bindings)
    {
        uint32_t ps_pool_mask = wined3d_context_gl_find_pool_mask(context_gl, state, WINED3D_SHADER_TYPE_PIXEL);
        uint32_t vs_pool_mask = wined3d_context_gl_find_pool_mask(context_gl, state, WINED3D_SHADER_TYPE_VERTEX);

        if (ps_pool_mask != context_gl->ps_pool_mask)
        {
            context_gl->ps_pool_mask = ps_pool_mask;
            context->shader_update_mask |= 1u << WINED3D_SHADER_TYPE_PIXEL;
        }
        if (vs_pool_mask != context_gl->vs_pool_mask)
        {
            context_gl->vs_pool_mask = vs_pool_mask;
            context->shader_update_mask |= 1u << WINED3D_SHADER_TYPE_VERTEX;
        }
        context_gl->pool_generation = wined3d_texture_pool_generation;
        context_gl->pool_dirty = ps_pool_mask || vs_pool_mask;
    }

    /* WINESKIN: the lengths of the uniform arrays of dynamically indexed constant buffers, and with them the
     * vertex and pixel shader variants, follow the shaders and the ranges bound (cb_uniforms_gl.c). */
    {
        static const enum wined3d_shader_type cb_types[] = {WINED3D_SHADER_TYPE_VERTEX, WINED3D_SHADER_TYPE_PIXEL};
        uint16_t lengths[WINED3D_MAX_CBS + 1];
        unsigned int t;

        for (t = 0; t < ARRAY_SIZE(cb_types); ++t)
        {
            wined3d_shader_cb_dynamic_lengths(gl_info, state->shader[cb_types[t]], state, cb_types[t], lengths);
            if (memcmp(lengths, context_gl->cb_dynamic[cb_types[t]], sizeof(lengths)))
            {
                memcpy(context_gl->cb_dynamic[cb_types[t]], lengths, sizeof(lengths));
                context->shader_update_mask |= 1u << cb_types[t];
            }
        }
    }

    if (context->update_shader_resource_bindings)
    {
        /* WINESKIN: which samplers share a unit, and with it the pixel shader
         * variant, follows the bindings (wined3d_shader_get_sampler_aliases). */
        if (state->shader[WINED3D_SHADER_TYPE_PIXEL]
                && state->shader[WINED3D_SHADER_TYPE_PIXEL]->reg_maps.sampler_map.count
                > gl_info->limits.samplers[WINED3D_SHADER_TYPE_PIXEL])
            context->shader_update_mask |= 1u << WINED3D_SHADER_TYPE_PIXEL;
        for (i = 0; i < WINED3D_SHADER_TYPE_GRAPHICS_COUNT; ++i)
            wined3d_context_gl_bind_shader_resources(context_gl, state, i);
        context->update_shader_resource_bindings = 0;
        if (gl_info->limits.combined_samplers == gl_info->limits.graphics_samplers)
            context->update_compute_shader_resource_bindings = 1;
    }

    /* WINESKIN: without images the views are textures on units that follow
     * the shader's samplers; they are bound for each draw that uses them. */
    if (context->uses_uavs && !gl_info->supported[ARB_SHADER_IMAGE_LOAD_STORE])
        context->update_unordered_access_view_bindings = 1;
    context_gl->nvfp_anchor_draw = 0; /* see wined3d_nvfp_anchor_slot() */
    if (context->update_unordered_access_view_bindings)
    {
        /* WINESKIN: without images every graphics stage reads the views as
         * textures on units of its own. */
        if (!gl_info->supported[ARB_SHADER_IMAGE_LOAD_STORE])
            wined3d_context_gl_bind_graphics_uav_textures(context_gl, state);
        else
            wined3d_context_gl_bind_unordered_access_views(context_gl,
                    state->shader[WINED3D_SHADER_TYPE_PIXEL],
                    state->unordered_access_view[WINED3D_PIPELINE_GRAPHICS]);
        context->update_unordered_access_view_bindings = 0;
        context->update_compute_unordered_access_view_bindings = 1;
    }

    wined3d_context_gl_check_fbo_status(context_gl, GL_FRAMEBUFFER);

    device->shader_backend->shader_apply_draw_state(device->shader_priv, context, state);
    if (context_gl->pool_dirty) /* WINESKIN: texture_pool_gl.c */
    {
        wined3d_glsl_load_pool(context_gl, state);
        context_gl->pool_dirty = false;
    }
    /* WINESKIN: the fast path's view bases (nv_fastpath.c), resolved while the
     * views were bound, with those of the texture views' shadows, which only
     * the selected program's translation reads, go to the program just
     * selected for the draw (wined3d_glsl_upload_nvfp_bases()). A draw without
     * views gives the program zero bases, in place of an earlier draw's. */
    if (gl_info->nv_fastpath)
    {
        context_gl->nvfp_shadow_draw_mask = 0;
        if (context->uses_uavs)
            wined3d_context_gl_prepare_nvfp_texture_uavs(context_gl, state,
                    state->unordered_access_view[WINED3D_PIPELINE_GRAPHICS]);
        else
            wined3d_glsl_clear_nvfp_bases(context_gl);
        wined3d_glsl_upload_nvfp_bases(context_gl, state);
    }
    if (context_gl->nvfp_anchor_slots & ~context_gl->nvfp_anchor_draw)
        wined3d_context_gl_restore_nvfp_anchors(context_gl, state);
    wined3d_glsl_upload_ps_constants(context_gl, state); /* WINESKIN */
    if (context_gl->ps_early_z) /* WINESKIN */
        wined3d_context_gl_bind_early_z(context_gl, state);
    context->shader_update_mask &= 1u << WINED3D_SHADER_TYPE_COMPUTE;
    context->constant_update_mask = 0;

    context->last_was_blit = FALSE;
    context->last_was_ffp_blit = FALSE;

    return TRUE;
}

static void wined3d_context_gl_apply_compute_state(struct wined3d_context_gl *context_gl,
        const struct wined3d_device *device, const struct wined3d_state *state)
{
    const struct wined3d_state_entry *state_table = context_gl->c.state_table;
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    unsigned int state_id, i;

    context_gl_load_shader_resources(context_gl, state, 1u << WINED3D_SHADER_TYPE_COMPUTE);
    context_gl_load_unordered_access_resources(context_gl, state->shader[WINED3D_SHADER_TYPE_COMPUTE],
            state->unordered_access_view[WINED3D_PIPELINE_COMPUTE]);

    for (i = 0, state_id = STATE_COMPUTE_OFFSET; i < ARRAY_SIZE(context_gl->c.dirty_compute_states); ++i)
    {
        unsigned int dirty_mask = context_gl->c.dirty_compute_states[i];

        while (dirty_mask)
        {
            unsigned int current_state_id = state_id + wined3d_bit_scan(&dirty_mask);
            state_table[current_state_id].apply(&context_gl->c, state, current_state_id);
        }
        state_id += sizeof(*context_gl->c.dirty_compute_states) * CHAR_BIT;
    }
    memset(context_gl->c.dirty_compute_states, 0, sizeof(*context_gl->c.dirty_compute_states));

    device->shader_backend->shader_apply_compute_state(device->shader_priv, &context_gl->c, state);

    if (context_gl->c.update_compute_shader_resource_bindings)
    {
        wined3d_context_gl_bind_shader_resources(context_gl, state, WINED3D_SHADER_TYPE_COMPUTE);
        context_gl->c.update_compute_shader_resource_bindings = 0;
        if (gl_info->limits.combined_samplers == gl_info->limits.graphics_samplers)
            context_gl->c.update_shader_resource_bindings = 1;
    }

    if (context_gl->c.update_compute_unordered_access_view_bindings)
    {
        wined3d_context_gl_bind_unordered_access_views(context_gl,
                state->shader[WINED3D_SHADER_TYPE_COMPUTE],
                state->unordered_access_view[WINED3D_PIPELINE_COMPUTE]);
        context_gl->c.update_compute_unordered_access_view_bindings = 0;
        context_gl->c.update_unordered_access_view_bindings = 1;
    }

    /* Updates to currently bound render targets aren't necessarily coherent
     * between the graphics and compute pipelines. Unbind any currently bound
     * FBO here to ensure preceding updates to its attachments by the graphics
     * pipeline are visible to the compute pipeline.
     *
     * Without this, the bloom effect in Nier:Automata is too bright on the
     * Mesa radeonsi driver, and presumably on other Mesa based drivers. */
    wined3d_context_gl_bind_fbo(context_gl, GL_FRAMEBUFFER, 0);
    context_invalidate_state(&context_gl->c, STATE_FRAMEBUFFER);

    context_gl->c.last_was_blit = FALSE;
    context_gl->c.last_was_ffp_blit = FALSE;
    context_gl->c.shader_update_mask &= ~(1u << WINED3D_SHADER_TYPE_COMPUTE);
}

void wined3d_context_gl_end_transform_feedback(struct wined3d_context_gl *context_gl)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;

    if (context_gl->c.transform_feedback_active)
    {
        GL_EXTCALL(glEndTransformFeedback());
        checkGLcall("glEndTransformFeedback");
        context_gl->c.transform_feedback_active = 0;
        context_gl->c.transform_feedback_paused = 0;
    }
}

static void wined3d_context_gl_pause_transform_feedback(struct wined3d_context_gl *context_gl, BOOL force)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;

    if (!context_gl->c.transform_feedback_active || context_gl->c.transform_feedback_paused)
        return;

    if (gl_info->supported[ARB_TRANSFORM_FEEDBACK2])
    {
        GL_EXTCALL(glPauseTransformFeedback());
        checkGLcall("glPauseTransformFeedback");
        context_gl->c.transform_feedback_paused = 1;
        return;
    }

    WARN("Cannot pause transform feedback operations.\n");

    if (force)
        wined3d_context_gl_end_transform_feedback(context_gl);
}

static void wined3d_context_gl_setup_target(struct wined3d_context_gl *context_gl,
        struct wined3d_texture *texture, unsigned int sub_resource_idx)
{
    if (context_gl->c.current_rt.texture == texture
            && context_gl->c.current_rt.sub_resource_idx == sub_resource_idx)
        return;

    /* To compensate the lack of format switching with some offscreen rendering methods and on onscreen buffers
     * the alpha blend state changes with different render target formats. */
    if (!context_gl->c.current_rt.texture)
    {
        context_invalidate_state(&context_gl->c, STATE_BLEND);
    }
    else
    {
        const struct wined3d_format *old = context_gl->c.current_rt.texture->resource.format;
        const struct wined3d_format *new = texture->resource.format;

        if (old->id != new->id)
        {
            /* Disable blending when the alpha mask has changed and when a format doesn't support blending. */
            if ((old->alpha_size && !new->alpha_size) || (!old->alpha_size && new->alpha_size)
                    || !(texture->resource.format_caps & WINED3D_FORMAT_CAP_POSTPIXELSHADER_BLENDING))
                context_invalidate_state(&context_gl->c, STATE_BLEND);
        }
    }

    context_gl->c.current_rt.texture = texture;
    context_gl->c.current_rt.sub_resource_idx = sub_resource_idx;
}

static void wined3d_context_gl_activate(struct wined3d_context_gl *context_gl,
        struct wined3d_texture *texture, unsigned int sub_resource_idx, bool check_context)
{
    wined3d_context_gl_enter(context_gl, check_context);
    if (texture && texture->swapchain && texture->swapchain != context_gl->c.swapchain)
    {
        TRACE("Switching context_gl %p from swapchain %p to swapchain %p.\n",
                context_gl, context_gl->c.swapchain, texture->swapchain);
        context_gl->c.swapchain = texture->swapchain;
    }
    wined3d_context_gl_update_window(context_gl);
    wined3d_context_gl_setup_target(context_gl, texture, sub_resource_idx);
    if (!context_gl->valid)
        return;

    if (context_gl != wined3d_context_gl_get_current())
    {
        if (!wined3d_context_gl_set_current(context_gl))
            ERR("Failed to activate the new context.\n");
    }
    else if (context_gl->needs_set)
    {
        wined3d_context_gl_set_gl_context(context_gl);
    }
}

struct wined3d_context *wined3d_context_gl_acquire(const struct wined3d_device *device,
        struct wined3d_texture *texture, unsigned int sub_resource_idx)
{
    struct wined3d_context_gl *current_context = wined3d_context_gl_get_current();
    struct wined3d_context_gl *context_gl;
    bool check_context = false;

    TRACE("device %p, texture %p, sub_resource_idx %u.\n", device, texture, sub_resource_idx);

    if (current_context && current_context->c.destroyed)
        current_context = NULL;

    if (!texture)
    {
        if (current_context
                && current_context->c.device == device)
        {
            texture = current_context->c.current_rt.texture;
            sub_resource_idx = current_context->c.current_rt.sub_resource_idx;
        }
        else
        {
            struct wined3d_swapchain *swapchain = device->swapchains[0];

            if (swapchain->back_buffers)
                texture = swapchain->back_buffers[0];
            else
                texture = swapchain->front_buffer;
            sub_resource_idx = 0;
        }
    }

    if (current_context && current_context->c.current_rt.texture == texture)
    {
        context_gl = current_context;
    }
    else if (!wined3d_resource_is_offscreen(&texture->resource))
    {
        TRACE("Rendering onscreen.\n");

        if (!(context_gl = wined3d_swapchain_gl_get_context(wined3d_swapchain_gl(texture->swapchain))))
            return NULL;
        check_context = true;
    }
    else
    {
        TRACE("Rendering offscreen.\n");

        /* Stay with the current context if possible. Otherwise use the
         * context for the primary swapchain. */
        if (current_context && current_context->c.device == device)
            context_gl = current_context;
        else if (!(context_gl = wined3d_swapchain_gl_get_context(wined3d_swapchain_gl(device->swapchains[0]))))
            return NULL;
    }

    wined3d_context_gl_activate(context_gl, texture, sub_resource_idx, check_context);

    return &context_gl->c;
}

struct wined3d_context_gl *wined3d_context_gl_reacquire(struct wined3d_context_gl *context_gl)
{
    struct wined3d_context *acquired_context;
    struct wined3d_device *device;

    if (!context_gl || context_gl->tid != GetCurrentThreadId())
        return NULL;

    device = context_gl->c.device;
    wined3d_from_cs(device->cs);

    if (context_gl->c.current_rt.texture)
    {
        wined3d_context_gl_activate(context_gl, context_gl->c.current_rt.texture,
                context_gl->c.current_rt.sub_resource_idx, false);
        return context_gl;
    }

    acquired_context = context_acquire(device, NULL, 0);
    if (acquired_context != &context_gl->c)
        ERR("Acquired context %p instead of %p.\n", acquired_context, &context_gl->c);
    return wined3d_context_gl(acquired_context);
}

void dispatch_compute(struct wined3d_device *device, const struct wined3d_state *state,
        const struct wined3d_dispatch_parameters *parameters)
{
    const struct wined3d_gl_info *gl_info;
    struct wined3d_context_gl *context_gl;

    context_gl = wined3d_context_gl(context_acquire(device, NULL, 0));
    if (!context_gl->valid)
    {
        context_release(&context_gl->c);
        WARN("Invalid context, skipping dispatch.\n");
        return;
    }
    gl_info = context_gl->gl_info;
    wined3d_context_gl_timeline_work(context_gl); /* WINESKIN */

    if (wined3d_pipeline_emu_active(device)) /* WINESKIN */
        wined3d_pipeline_emu_dispatch(device, state, parameters);

    if (!gl_info->supported[ARB_COMPUTE_SHADER])
    {
        /* WINESKIN: the dispatch runs as draws (glsl_cs_ps.h) or on OpenCL (cl_compute.c). */
        if (wined3d_gl_frame_dump_active) /* WINESKIN: frame_dump_gl.c */
            wined3d_gl_frame_dump_dispatch(context_gl, state, parameters, false);
        if (wined3d_glsl_dispatch_as_draw(context_gl, state, parameters)
                || wined3d_cl_dispatch_compute(context_gl, state, parameters))
        {
            if (wined3d_gl_frame_dump_active) /* WINESKIN: frame_dump_gl.c */
                wined3d_gl_frame_dump_dispatch(context_gl, state, parameters, true);
            context_release(&context_gl->c);
            return;
        }
        context_release(&context_gl->c);
        FIXME("OpenGL implementation does not support compute shaders.\n");
        return;
    }

    if (parameters->indirect)
        wined3d_buffer_load(parameters->u.indirect.buffer, &context_gl->c, state);

    wined3d_context_gl_apply_compute_state(context_gl, device, state);

    if (parameters->indirect)
    {
        const struct wined3d_indirect_dispatch_parameters *indirect = &parameters->u.indirect;
        struct wined3d_bo_gl *bo_gl = wined3d_bo_gl(indirect->buffer->buffer_object);

        GL_EXTCALL(glBindBuffer(GL_DISPATCH_INDIRECT_BUFFER, bo_gl->id));
        GL_EXTCALL(glDispatchComputeIndirect(bo_gl->b.buffer_offset + (GLintptr)indirect->offset));
        GL_EXTCALL(glBindBuffer(GL_DISPATCH_INDIRECT_BUFFER, 0));
        wined3d_context_gl_reference_bo(context_gl, bo_gl);
    }
    else
    {
        const struct wined3d_direct_dispatch_parameters *direct = &parameters->u.direct;
        GL_EXTCALL(glDispatchCompute(direct->group_count_x, direct->group_count_y, direct->group_count_z));
    }
    checkGLcall("dispatch compute");

    GL_EXTCALL(glMemoryBarrier(GL_ALL_BARRIER_BITS));
    checkGLcall("glMemoryBarrier");

    context_release(&context_gl->c);
}

/* Context activation is done by the caller. */
static void wined3d_context_gl_draw_primitive_arrays(struct wined3d_context_gl *context_gl,
        const struct wined3d_state *state, const void *idx_data, unsigned int idx_size, int base_vertex_idx,
        unsigned int start_idx, unsigned int count, unsigned int start_instance, unsigned int instance_count)
{
    GLenum idx_type = idx_size == 2 ? GL_UNSIGNED_SHORT : GL_UNSIGNED_INT;
    const struct wined3d_stream_info *si = &context_gl->c.stream_info;
    GLenum mode = gl_primitive_type_from_d3d(state->primitive_type);
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    unsigned int instanced_elements[ARRAY_SIZE(si->elements)];
    const struct wined3d_ffp_attrib_ops *ops;
    unsigned int instanced_element_count = 0;
    const void *indices;
    unsigned int i, j;

    ops = &gl_info->ffp_attrib_ops;

    /* WINESKIN: NVIDIA's driver on OS X 10.9 numbers the vertices of an indexed draw 0, 1, 2... in
     * gl_VertexID while no vertex attribute array is enabled; with one enabled, any one, gl_VertexID
     * is the index (~/WineskinTests/perf/tools/vertexid). A shader that takes everything from
     * buffers by vertex ID is drawn with an index buffer and no input layout: Control's user
     * interface draws its text that way, and every glyph landed on the wrong rectangle. A draw
     * without indices that starts at a vertex other than the first is numbered from 0 the same way
     * (~/WineskinTests/perf/tools/gsvp), where gl_VertexID starts at that vertex with an array
     * enabled, as base_vertex_id expects. For such a draw an array that no input of the vertex
     * shader reads is enabled: one byte, the same for every vertex and instance. */
    if ((idx_size || (start_idx && state->base_vertex_index)) && !context_gl->c.numbered_array_mask
            && gl_info->supported[ARB_INSTANCED_ARRAYS])
    {
        uint32_t unused = context_gl->default_attrib_value_set
                & wined3d_mask_from_size(gl_info->limits.vertex_attribs);
        unsigned int dummy_array = unused ? wined3d_log2i(unused) : gl_info->limits.vertex_attribs - 1;

        if (!context_gl->dummy_array_vbo)
        {
            static const uint32_t zero;

            GL_EXTCALL(glGenBuffers(1, &context_gl->dummy_array_vbo));
            GL_EXTCALL(glBindBuffer(GL_ARRAY_BUFFER, context_gl->dummy_array_vbo));
            GL_EXTCALL(glBufferData(GL_ARRAY_BUFFER, sizeof(zero), &zero, GL_STATIC_DRAW));
        }
        GL_EXTCALL(glBindBuffer(GL_ARRAY_BUFFER, context_gl->dummy_array_vbo));
        GL_EXTCALL(glVertexAttribPointer(dummy_array, 1, GL_UNSIGNED_BYTE, GL_FALSE, 0, NULL));
        GL_EXTCALL(glVertexAttribDivisor(dummy_array, 0x7fffffff));
        GL_EXTCALL(glEnableVertexAttribArray(dummy_array));
        context_gl->c.numbered_array_mask |= 1u << dummy_array;
        wined3d_context_gl_draw_primitive_arrays(context_gl, state, idx_data, idx_size, base_vertex_idx,
                start_idx, count, start_instance, instance_count);
        context_gl->c.numbered_array_mask &= ~(1u << dummy_array);
        GL_EXTCALL(glDisableVertexAttribArray(dummy_array));
        GL_EXTCALL(glVertexAttribDivisor(dummy_array, 0));
        GL_EXTCALL(glBindBuffer(GL_ARRAY_BUFFER, 0));
        context_gl->stale_attrib_pointers |= 1u << dummy_array;
        checkGLcall("draw without vertex attribute arrays");
        return;
    }

    indices = (const char *)idx_data + idx_size * start_idx;

    if (!instance_count)
    {
        if (!idx_size)
        {
            gl_info->gl_ops.gl.p_glDrawArrays(mode, start_idx, count);
            checkGLcall("glDrawArrays");
            return;
        }

        if (gl_info->supported[ARB_DRAW_ELEMENTS_BASE_VERTEX])
        {
            GL_EXTCALL(glDrawElementsBaseVertex(mode, count, idx_type, indices, base_vertex_idx));
            checkGLcall("glDrawElementsBaseVertex");
            return;
        }

        gl_info->gl_ops.gl.p_glDrawElements(mode, count, idx_type, indices);
        checkGLcall("glDrawElements");
        return;
    }

    if (start_instance && !(gl_info->supported[ARB_BASE_INSTANCE] && gl_info->supported[ARB_INSTANCED_ARRAYS])
            && !gl_info->supported[ARB_INSTANCED_ARRAYS]) /* WINESKIN: see base_instance_gl.c */
        FIXME("Start instance (%u) not supported.\n", start_instance);

    /* WINESKIN: see base_instance_gl.c. */
    if (start_instance && !gl_info->supported[ARB_BASE_INSTANCE] && gl_info->supported[ARB_INSTANCED_ARRAYS])
    {
        wined3d_context_gl_offset_instanced_arrays(context_gl, state, start_instance);
        wined3d_context_gl_draw_primitive_arrays(context_gl, state, idx_data, idx_size, base_vertex_idx,
                start_idx, count, 0, instance_count);
        wined3d_context_gl_offset_instanced_arrays(context_gl, state, 0);
        return;
    }

    if (gl_info->supported[ARB_INSTANCED_ARRAYS])
    {
        if (!idx_size)
        {
            if (gl_info->supported[ARB_BASE_INSTANCE])
            {
                GL_EXTCALL(glDrawArraysInstancedBaseInstance(mode, start_idx, count, instance_count, start_instance));
                checkGLcall("glDrawArraysInstancedBaseInstance");
                return;
            }

            GL_EXTCALL(glDrawArraysInstanced(mode, start_idx, count, instance_count));
            checkGLcall("glDrawArraysInstanced");
            return;
        }

        if (gl_info->supported[ARB_BASE_INSTANCE])
        {
            GL_EXTCALL(glDrawElementsInstancedBaseVertexBaseInstance(mode, count, idx_type,
                    indices, instance_count, base_vertex_idx, start_instance));
            checkGLcall("glDrawElementsInstancedBaseVertexBaseInstance");
            return;
        }
        if (gl_info->supported[ARB_DRAW_ELEMENTS_BASE_VERTEX])
        {
            GL_EXTCALL(glDrawElementsInstancedBaseVertex(mode, count, idx_type,
                    indices, instance_count, base_vertex_idx));
            checkGLcall("glDrawElementsInstancedBaseVertex");
            return;
        }

        GL_EXTCALL(glDrawElementsInstanced(mode, count, idx_type, indices, instance_count));
        checkGLcall("glDrawElementsInstanced");
        return;
    }

    /* Instancing emulation by mixing immediate mode and arrays. */

    /* This is a nasty thing. MSDN says no hardware supports this and
     * applications have to use software vertex processing. We don't support
     * this for now.
     *
     * Shouldn't be too hard to support with OpenGL, in theory just call
     * glDrawArrays() instead of drawElements(). But the stream frequency value
     * has a different meaning in that situation. */
    if (!idx_size)
    {
        FIXME("Non-indexed instanced drawing is not supported.\n");
        return;
    }

    for (i = 0; i < ARRAY_SIZE(si->elements); ++i)
    {
        if (!(si->use_map & (1u << i)))
            continue;

        if (state->streams[si->elements[i].stream_idx].flags & WINED3DSTREAMSOURCE_INSTANCEDATA)
            instanced_elements[instanced_element_count++] = i;
    }

    for (i = 0; i < instance_count; ++i)
    {
        /* Specify the instanced attributes using immediate mode calls. */
        for (j = 0; j < instanced_element_count; ++j)
        {
            const struct wined3d_stream_info_element *element;
            unsigned int element_idx;
            const BYTE *ptr;

            element_idx = instanced_elements[j];
            element = &si->elements[element_idx];
            ptr = element->data.addr + element->stride * i;
            if (element->data.buffer_object)
                ptr += (ULONG_PTR)wined3d_buffer_load_sysmem(state->streams[element->stream_idx].buffer,
                        &context_gl->c);
            ops->generic[element->format->emit_idx](element_idx, ptr);
        }

        if (gl_info->supported[ARB_DRAW_ELEMENTS_BASE_VERTEX])
        {
            GL_EXTCALL(glDrawElementsBaseVertex(mode, count, idx_type, indices, base_vertex_idx));
            checkGLcall("glDrawElementsBaseVertex");
        }
        else
        {
            gl_info->gl_ops.gl.p_glDrawElements(mode, count, idx_type, indices);
            checkGLcall("glDrawElements");
        }
    }
}

static void wined3d_context_gl_draw_indirect(struct wined3d_context_gl *context_gl, const struct wined3d_state *state,
        const struct wined3d_indirect_draw_parameters *parameters, unsigned int idx_size)
{
    struct wined3d_bo_gl *bo_gl = wined3d_bo_gl(parameters->buffer->buffer_object);
    GLenum gl_primitive_type = gl_primitive_type_from_d3d(state->primitive_type);
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    unsigned int dummy_array = ~0u; /* WINESKIN */
    const void *offset;

    if (!gl_info->supported[ARB_DRAW_INDIRECT])
    {
        FIXME("OpenGL implementation does not support indirect draws.\n");
        return;
    }

    /* WINESKIN: see base_instance_gl.c. */
    if (!gl_info->supported[ARB_BASE_INSTANCE])
    {
        uint32_t args[5];

        if (wined3d_context_gl_indirect_start_instance(context_gl, parameters, !!idx_size, args))
        {
            const struct wined3d_bo *idx_bo = idx_size ? state->index_buffer->buffer_object : NULL;
            const uint8_t *idx_data = NULL;

            /* No instances draw nothing, where a direct draw's 0 means not instanced. */
            if (!args[1])
                return;
            /* As wined3d_context_gl_draw_primitive() finds it for direct draws. */
            if (idx_size)
                idx_data = (!idx_bo || !context_gl->c.stream_info.all_vbo
                        ? (const uint8_t *)state->index_buffer->resource.heap_memory
                        : (const uint8_t *)idx_bo->buffer_offset) + state->index_offset;
            if (idx_size)
                wined3d_context_gl_draw_primitive_arrays(context_gl, state, idx_data, idx_size,
                        (int)args[3], args[2], args[0], args[4], args[1]);
            else
                wined3d_context_gl_draw_primitive_arrays(context_gl, state, NULL, 0, 0,
                        args[2], args[0], args[3], args[1]);
            return;
        }
    }

    /* WINESKIN: an indirect draw reads its indices from the start of the OpenGL buffer: an index buffer that shares one
     * moves to its own (wined3d_context_gl_unshare_bo()). */
    if (idx_size && state->index_buffer->buffer_object && !gl_info->supported[ARB_BUFFER_STORAGE]
            && wined3d_bo_gl(state->index_buffer->buffer_object)->memory)
    {
        struct wined3d_bo_gl *idx_bo_gl = wined3d_bo_gl(state->index_buffer->buffer_object);

        wined3d_context_gl_unshare_bo(context_gl, idx_bo_gl);
        GL_EXTCALL(glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, idx_bo_gl->id));
        if (state->index_buffer->resource.bind_flags & WINED3D_BIND_VERTEX_BUFFER)
            wined3d_context_gl_update_stream_sources(context_gl, state);
    }

    GL_EXTCALL(glBindBuffer(GL_DRAW_INDIRECT_BUFFER, bo_gl->id));

    /* WINESKIN: NVIDIA's driver on macOS 10.9 calls a null pointer for an indirect draw while no vertex
     * attribute array is enabled; a direct draw is fine (~/WineskinTests/perf/tools/indirect32). Under
     * the multithreaded OpenGL engine the fault ends the OpenGL call that runs the draw and leaves the
     * engine's queue locked: the next call that waits for the engine never returns (Bit.Trip Rerunner's
     * render thread then waits for the command stream forever). For such a draw an array that no input
     * of the vertex shader reads is enabled, pointing into the indirect buffer. */
    if (!context_gl->c.numbered_array_mask)
    {
        uint32_t unused = context_gl->default_attrib_value_set
                & wined3d_mask_from_size(gl_info->limits.vertex_attribs);

        dummy_array = unused ? wined3d_log2i(unused) : gl_info->limits.vertex_attribs - 1;
        GL_EXTCALL(glBindBuffer(GL_ARRAY_BUFFER, bo_gl->id));
        GL_EXTCALL(glVertexAttribPointer(dummy_array, 4, GL_UNSIGNED_BYTE, GL_FALSE, 0,
                (const void *)bo_gl->b.buffer_offset));
        GL_EXTCALL(glEnableVertexAttribArray(dummy_array));
    }

    offset = (const uint8_t *)bo_gl->b.buffer_offset + parameters->offset;
    if (idx_size)
    {
        GLenum idx_type = idx_size == 2 ? GL_UNSIGNED_SHORT : GL_UNSIGNED_INT;
        if (state->index_offset)
            FIXME("Ignoring index offset %u.\n", state->index_offset);
        GL_EXTCALL(glDrawElementsIndirect(gl_primitive_type, idx_type, offset));
    }
    else
    {
        GL_EXTCALL(glDrawArraysIndirect(gl_primitive_type, offset));
    }

    if (dummy_array != ~0u) /* WINESKIN: see above */
    {
        GL_EXTCALL(glDisableVertexAttribArray(dummy_array));
        GL_EXTCALL(glBindBuffer(GL_ARRAY_BUFFER, 0));
        context_gl->stale_attrib_pointers |= 1u << dummy_array;
    }

    GL_EXTCALL(glBindBuffer(GL_DRAW_INDIRECT_BUFFER, 0));
    wined3d_context_gl_reference_bo(context_gl, bo_gl);

    checkGLcall("draw indirect");
}

static GLenum gl_tfb_primitive_type_from_d3d(enum wined3d_primitive_type primitive_type)
{
    GLenum gl_primitive_type = gl_primitive_type_from_d3d(primitive_type);
    switch (gl_primitive_type)
    {
        case GL_POINTS:
            return GL_POINTS;

        case GL_LINE_STRIP:
        case GL_LINE_STRIP_ADJACENCY:
        case GL_LINES_ADJACENCY:
        case GL_LINES:
            return GL_LINES;

        case GL_TRIANGLE_FAN:
        case GL_TRIANGLE_STRIP:
        case GL_TRIANGLE_STRIP_ADJACENCY:
        case GL_TRIANGLES_ADJACENCY:
        case GL_TRIANGLES:
            return GL_TRIANGLES;

        default:
            return gl_primitive_type;
    }
}


/* Strip cuts apply only to indexed non-list draws. On OpenGL 4.1 the
 * programmable restart index substitutes for fixed-index restart: 0xffff for
 * 16-bit indices, 0xffffffff for 32-bit ones. Disable either mode for lists
 * (where the maximum index is a vertex) and non-indexed draws (some Mac
 * drivers incorrectly apply programmable restart to glDrawArrays()).
 * restart_index_size caches 0 for disabled, 2/4 for an indexed draw, or ~0u
 * for enabled during context setup before the first draw sets its state. */
static void wined3d_context_gl_set_restart_index(struct wined3d_context_gl *context_gl,
        unsigned int idx_size, enum wined3d_primitive_type primitive_type)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    BOOL fixed_index = gl_info->supported[ARB_ES3_COMPATIBILITY];
    GLenum cap = fixed_index ? GL_PRIMITIVE_RESTART_FIXED_INDEX : GL_PRIMITIVE_RESTART;

    if ((!fixed_index && !gl_info->gl_ops.ext.p_glPrimitiveRestartIndex)
            || (context_gl->c.d3d_info->wined3d_creation_flags & WINED3D_NO_PRIMITIVE_RESTART))
        return;
    if (wined3d_primitive_type_is_list(primitive_type)) idx_size = 0;
    if (context_gl->restart_index_size == idx_size) return;
    if (!idx_size)
    {
        gl_info->gl_ops.gl.p_glDisable(cap);
        checkGLcall("disable primitive restart");
    }
    else
    {
        if (!context_gl->restart_index_size)
        {
            gl_info->gl_ops.gl.p_glEnable(cap);
            checkGLcall("enable primitive restart");
        }
        if (!fixed_index)
        {
            GL_EXTCALL(glPrimitiveRestartIndex(idx_size == 2 ? 0xffff : 0xffffffff));
            checkGLcall("glPrimitiveRestartIndex");
        }
    }
    context_gl->restart_index_size = idx_size;
}

/* WINESKIN: draws for a pixel shader that writes a texture through an
 * unordered access view, on OpenGL without images
 * (wined3d_state_uses_uav_store): once for each layer of the view the stores
 * can reach, with the layer as the render target and the shader variant of
 * shader_glsl_declare_uav_store(). When every store goes to the layer of the
 * primitive's ID and the draw is a plain triangle list, a layer's pass draws
 * its one triangle. Blending doesn't apply to the stores. */
static void wined3d_context_gl_draw_uav_store_layers(struct wined3d_context_gl *context_gl,
        const struct wined3d_state *state, const struct wined3d_draw_parameters *parameters,
        const void *idx_data, unsigned int idx_size)
{
    const struct wined3d_shader_reg_maps *reg_maps = &state->shader[WINED3D_SHADER_TYPE_PIXEL]->reg_maps;
    struct wined3d_unordered_access_view *view
            = state->unordered_access_view[WINED3D_PIPELINE_GRAPHICS][reg_maps->uav_store_idx];
    unsigned int layer_count = max(view->desc.u.texture.layer_count, 1), layer;
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    bool single_triangles;

    single_triangles = reg_maps->uav_store_mode == WINED3D_UAV_STORE_PRIMITIVE_ID && !parameters->indirect
            && state->primitive_type == WINED3D_PT_TRIANGLELIST && !parameters->u.direct.instance_count
            && !state->shader[WINED3D_SHADER_TYPE_GEOMETRY] && !state->shader[WINED3D_SHADER_TYPE_HULL];
    if (reg_maps->uav_store_mode == WINED3D_UAV_STORE_CONST)
        layer_count = min(layer_count, 32);

    GL_EXTCALL(glDisablei(GL_BLEND, 0));
    GL_EXTCALL(glColorMaski(0, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE));
    for (layer = 0; layer < layer_count; ++layer)
    {
        if (reg_maps->uav_store_mode == WINED3D_UAV_STORE_CONST && !(reg_maps->uav_store_layers & (1u << layer)))
            continue;
        if (single_triangles && (layer + 1) * 3 > parameters->u.direct.index_count)
            break;
        context_gl->uav_store_layer = layer;
        context_state_fb(&context_gl->c, state, STATE_FRAMEBUFFER);
        wined3d_glsl_set_uav_store_layer(context_gl, layer, single_triangles ? layer : 0);
        if (parameters->indirect)
            wined3d_context_gl_draw_indirect(context_gl, state, &parameters->u.indirect, idx_size);
        else if (single_triangles)
            wined3d_context_gl_draw_primitive_arrays(context_gl, state, idx_data, idx_size,
                    parameters->u.direct.base_vertex_idx, parameters->u.direct.start_idx + layer * 3, 3,
                    parameters->u.direct.start_instance, parameters->u.direct.instance_count);
        else
            wined3d_context_gl_draw_primitive_arrays(context_gl, state, idx_data, idx_size,
                    parameters->u.direct.base_vertex_idx, parameters->u.direct.start_idx,
                    parameters->u.direct.index_count, parameters->u.direct.start_instance,
                    parameters->u.direct.instance_count);
    }
    checkGLcall("draw into unordered access view layers");

    context_gl->uav_store_layer = 0;
    context_invalidate_state(&context_gl->c, STATE_FRAMEBUFFER);
    context_invalidate_state(&context_gl->c, STATE_BLEND);
    wined3d_unordered_access_view_invalidate_location(view, ~WINED3D_LOCATION_TEXTURE_RGB);
}

/* WINESKIN: see wined3d_state_uses_layered_mip_pass(). Each pass attaches
 * one layer of the view (context_state_fb()) and tells the geometry shader
 * that layer. Returns false for a draw that isn't replayed. */
static bool wined3d_context_gl_draw_layered_mip(struct wined3d_context_gl *context_gl,
        const struct wined3d_state *state, const struct wined3d_draw_parameters *parameters,
        const void *idx_data, unsigned int idx_size)
{
    const struct wined3d_rendertarget_view *rtv = state->fb.render_targets[0];
    unsigned int layer;

    if (!context_gl->layered_mip_mode)
        return false;
    for (layer = 0; layer < rtv->layer_count; ++layer)
    {
        context_gl->layered_mip_pass = true;
        context_gl->layered_mip_layer = layer;
        context_state_fb(&context_gl->c, state, STATE_FRAMEBUFFER);
        wined3d_glsl_set_layer_pass(context_gl, layer);
        if (parameters->indirect)
            wined3d_context_gl_draw_indirect(context_gl, state, &parameters->u.indirect, idx_size);
        else
            wined3d_context_gl_draw_primitive_arrays(context_gl, state, idx_data, idx_size,
                    parameters->u.direct.base_vertex_idx, parameters->u.direct.start_idx,
                    parameters->u.direct.index_count, parameters->u.direct.start_instance,
                    parameters->u.direct.instance_count);
    }
    context_gl->layered_mip_pass = false;
    context_invalidate_state(&context_gl->c, STATE_FRAMEBUFFER);
    return true;
}

/* Routine common to the draw primitive and draw indexed primitive routines */
void draw_primitive(struct wined3d_device *device, const struct wined3d_state *state,
        const struct wined3d_draw_parameters *parameters)
{
    const struct wined3d_fb_state *fb = &state->fb;
    const struct wined3d_stream_info *stream_info;
    struct wined3d_rendertarget_view *dsv, *rtv;
    const struct wined3d_gl_info *gl_info;
    struct wined3d_context_gl *context_gl;
    struct wined3d_so_emu_draw so_emu; /* WINESKIN */
    struct wined3d_pipeline_emu_part *emu_part = NULL; /* WINESKIN */
    struct wined3d_context *context;
    bool rasterizer_discard = false;
    unsigned int i, idx_size = 0;
    const void *idx_data = NULL;

    TRACE("device %p, state %p, parameters %p.\n", device, state, parameters);

    if (!parameters->indirect && !parameters->u.direct.index_count)
        return;

    if (!parameters->indirect)
        TRACE("base_vertex_idx %d, start_idx %u, index_count %u, start_instance %u, instance_count %u.\n",
                parameters->u.direct.base_vertex_idx, parameters->u.direct.start_idx,
                parameters->u.direct.index_count, parameters->u.direct.start_instance,
                parameters->u.direct.instance_count);

    if (!(rtv = fb->render_targets[0]))
        rtv = fb->depth_stencil;

    if (rtv && rtv->resource->type == WINED3D_RTYPE_BUFFER)
    {
        FIXME("Buffer render targets not implemented.\n");
        return;
    }

    if (rtv)
        context = context_acquire(device, wined3d_texture_from_resource(rtv->resource), rtv->sub_resource_idx);
    else
        context = context_acquire(device, NULL, 0);
    context_gl = wined3d_context_gl(context);
    if (!context_gl->valid)
    {
        context_release(context);
        WARN("Invalid context, skipping draw.\n");
        return;
    }
    gl_info = context_gl->gl_info;

    wined3d_context_gl_order_nvfp_draw(context_gl); /* WINESKIN */
    wined3d_context_gl_timeline_work(context_gl); /* WINESKIN */
    if (wined3d_gl_frame_dump_active) /* WINESKIN: frame_dump_gl.c */
        wined3d_gl_frame_dump_draw(context_gl, state, parameters);
    if (wined3d_gl_gpu_times_active) /* WINESKIN: frame_dump_gl.c */
        wined3d_gl_gpu_times_draw(context_gl, state);

    if (!use_transform_feedback(state))
        wined3d_context_gl_pause_transform_feedback(context_gl, TRUE);

    for (i = 0; i < gl_info->limits.buffers; ++i)
    {
        if (!(rtv = fb->render_targets[i]) || rtv->format->id == WINED3DFMT_NULL)
            continue;

        if (wined3d_blend_state_get_writemask(state->blend_state, i))
        {
            wined3d_rendertarget_view_load_location(rtv, context, rtv->resource->draw_binding);
            wined3d_rendertarget_view_invalidate_location(rtv, ~rtv->resource->draw_binding);
        }
        else
        {
            wined3d_rendertarget_view_prepare_location(rtv, context, rtv->resource->draw_binding);
        }
    }

    if ((dsv = fb->depth_stencil))
    {
        /* We don't currently take the Z-compare function into account,
         * but we could skip loading the depthstencil for D3DCMP_NEVER and
         * D3DCMP_ALWAYS as well.
         * Also note that we never copy the stencil data. */
        uint32_t location = dsv->resource->draw_binding;

        if (wined3d_state_uses_depth_buffer(state))
            wined3d_rendertarget_view_load_location(dsv, context, location);
        else
            wined3d_rendertarget_view_prepare_location(dsv, context, location);
    }

    if (parameters->indirect)
        wined3d_buffer_load(parameters->u.indirect.buffer, context, state);

    if (!context_apply_draw_state(context, device, state, parameters->indexed))
    {
        context_release(context);
        WARN("Unable to apply draw state, skipping draw.\n");
        return;
    }

    /* WINESKIN: see struct glsl_shader_prog_link's link_failed. */
    if (context_gl->glsl_program_failed)
    {
        context_release(context);
        WARN("The program for the draw didn't link, skipping draw.\n");
        return;
    }

    if (dsv && (!state->depth_stencil_state || state->depth_stencil_state->writes_ds))
    {
        uint32_t location = dsv->resource->draw_binding;

        wined3d_rendertarget_view_validate_location(dsv, location);
        wined3d_rendertarget_view_invalidate_location(dsv, ~location);
    }

    stream_info = &context->stream_info;

    if (parameters->indexed)
    {
        struct wined3d_buffer *index_buffer = state->index_buffer;
        struct wined3d_bo *bo = index_buffer->buffer_object;

        if (!bo || !stream_info->all_vbo)
            idx_data = index_buffer->resource.heap_memory;
        else
            idx_data = (void *)bo->buffer_offset;
        idx_data = (const BYTE *)idx_data + state->index_offset;

        if (state->index_format == WINED3DFMT_R16_UINT)
            idx_size = 2;
        else
            idx_size = 4;
    }
    /* WINESKIN: WINED3D_RS_WINESKIN_NO_PRIMITIVE_RESTART draws strips without
     * restarting at the all-ones index. */
    wined3d_context_gl_set_restart_index(context_gl,
            state->render_states[WINED3D_RS_WINESKIN_NO_PRIMITIVE_RESTART] ? 0 : idx_size, state->primitive_type);

    /* WINESKIN: see so_emu_gl.c. */
    so_emu.active = false;
    // if (use_transform_feedback(state))
    if (use_transform_feedback(state) && !wined3d_context_gl_so_emu_begin(context_gl, state, parameters, &so_emu))
    {
        const struct wined3d_shader *shader = state->shader[WINED3D_SHADER_TYPE_GEOMETRY];

        if (is_rasterization_disabled(shader))
        {
            glEnable(GL_RASTERIZER_DISCARD);
            checkGLcall("enable rasterizer discard");
            rasterizer_discard = true;
        }

        if (context->transform_feedback_paused)
        {
            GL_EXTCALL(glResumeTransformFeedback());
            checkGLcall("glResumeTransformFeedback");
            context->transform_feedback_paused = 0;
        }
        else if (!context->transform_feedback_active)
        {
            enum wined3d_primitive_type primitive_type = shader->u.gs.output_type
                    ? shader->u.gs.output_type : state->primitive_type;
            GLenum mode;

            /* WINESKIN: the pass-through geometry shader after a domain shader emits the tessellator's
             * primitives (find_gs_compile_args()). */
            if (!shader->u.gs.output_type && state->shader[WINED3D_SHADER_TYPE_HULL])
            {
                switch (state->shader[WINED3D_SHADER_TYPE_HULL]->u.hs.tessellator_output_primitive)
                {
                    case WINED3D_TESSELLATOR_OUTPUT_POINT:
                        primitive_type = WINED3D_PT_POINTLIST;
                        break;
                    case WINED3D_TESSELLATOR_OUTPUT_LINE:
                        primitive_type = WINED3D_PT_LINELIST;
                        break;
                    default:
                        primitive_type = WINED3D_PT_TRIANGLELIST;
                        break;
                }
            }
            mode = gl_tfb_primitive_type_from_d3d(primitive_type);
            GL_EXTCALL(glBeginTransformFeedback(mode));
            checkGLcall("glBeginTransformFeedback");
            context->transform_feedback_active = 1;
        }
    }

    if (state->primitive_type == WINED3D_PT_PATCH)
    {
        GL_EXTCALL(glPatchParameteri(GL_PATCH_VERTICES, state->patch_vertex_count));
        checkGLcall("glPatchParameteri");
    }

    if (context->uses_fbo_attached_resources)
    {
        static unsigned int fixme_once;

        if (gl_info->supported[ARB_TEXTURE_BARRIER])
        {
            GL_EXTCALL(glTextureBarrier());
        }
        else if (gl_info->supported[NV_TEXTURE_BARRIER])
        {
            GL_EXTCALL(glTextureBarrierNV());
        }
        else
        {
            if (!fixme_once++)
                FIXME("Sampling attached render targets is not supported.\n");

            WARN("Sampling attached render targets is not supported, skipping draw.\n");
            context_release(context);
            return;
        }
        checkGLcall("glTextureBarrier");
    }

    /* WINESKIN: see wined3d_pipeline_emu_draw_begin(). */
    if (wined3d_pipeline_emu_active(device))
        emu_part = wined3d_pipeline_emu_draw_begin(context_gl, state, parameters);

    /* WINESKIN: upstream's dispatch:
    if (parameters->indirect)
    {
        wined3d_context_gl_draw_indirect(context_gl, state, &parameters->u.indirect, idx_size);
    }
    else
    {
        wined3d_context_gl_draw_primitive_arrays(context_gl, state, idx_data, idx_size,
                parameters->u.direct.base_vertex_idx, parameters->u.direct.start_idx,
                parameters->u.direct.index_count, parameters->u.direct.start_instance,
                parameters->u.direct.instance_count);
    } */
    /* WINESKIN: ahead of upstream's indirect and direct draws, direct or
     * indirect alike: a stream output draw that writes nothing, a pixel shader
     * whose stores are its colour output, a layered draw at a nonzero mip. */
    if (so_emu.active && so_emu.skip)
    {
    }
    else if (context_gl->ps_uav_store)
    {
        wined3d_context_gl_draw_uav_store_layers(context_gl, state, parameters, idx_data, idx_size);
    }
    else if (wined3d_context_gl_draw_layered_mip(context_gl, state, parameters, idx_data, idx_size))
    {
    }
    else if (parameters->indirect)
    {
        wined3d_context_gl_draw_indirect(context_gl, state, &parameters->u.indirect, idx_size);
    }
    else
    {
        wined3d_context_gl_draw_primitive_arrays(context_gl, state, idx_data, idx_size,
                parameters->u.direct.base_vertex_idx, parameters->u.direct.start_idx,
                parameters->u.direct.index_count, parameters->u.direct.start_instance,
                parameters->u.direct.instance_count);
    }
    if (context_gl->active_occlusion_query) /* WINESKIN: see wined3d_context_gl_suspend_occlusion_query() */
        context_gl->active_occlusion_query->drawn = true;
    if (emu_part) /* WINESKIN */
        wined3d_pipeline_emu_draw_end(context_gl, emu_part);
    if (so_emu.active) /* WINESKIN */
        wined3d_context_gl_so_emu_end(context_gl, state, &so_emu);
    /* WINESKIN: the texture views' shadows the draw wrote go back to their
     * textures (nv_fastpath.c, view.c), after the queries of the draw alone
     * end: the driver draws the uploads. */
    if (context_gl->nvfp_shadow_draw_mask)
        wined3d_context_gl_sync_nvfp_texture_uavs(context_gl, state,
                state->unordered_access_view[WINED3D_PIPELINE_GRAPHICS]);

    if (wined3d_gl_frame_dump_active) /* WINESKIN: frame_dump_gl.c */
        wined3d_gl_frame_dump_draw_done(context_gl, state);

    /* WINESKIN: OpenGL without images has no barriers; a draw there writes a view as a render target
     * (wined3d_context_gl_draw_uav_store_layers) or not at all. */
    if (context->uses_uavs && gl_info->supported[ARB_SHADER_IMAGE_LOAD_STORE])
    {
        GL_EXTCALL(glMemoryBarrier(GL_ALL_BARRIER_BITS));
        checkGLcall("glMemoryBarrier");
    }

    if (rasterizer_discard)
    {
        glDisable(GL_RASTERIZER_DISCARD);
        checkGLcall("disable rasterizer discard");
    }

    context_release(context);

    TRACE("Draw completed.\n");
}

static const void *get_vertex_attrib_pointer(const struct wined3d_stream_info_element *element,
        const struct wined3d_state *state)
{
    const uint8_t *offset = element->data.addr + state->load_base_vertex_index * element->stride;

    if (element->data.buffer_object)
        offset += element->data.buffer_object->buffer_offset;
    return offset;
}

static void wined3d_context_gl_unload_numbered_array(struct wined3d_context_gl *context_gl, unsigned int i)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;

    GL_EXTCALL(glDisableVertexAttribArray(i));
    checkGLcall("glDisableVertexAttribArray");
    if (gl_info->supported[ARB_INSTANCED_ARRAYS])
        GL_EXTCALL(glVertexAttribDivisor(i, 0));
    /* WINESKIN: see wined3d_context_gl_drop_stale_attrib_pointers(). */
    context_gl->stale_attrib_pointers |= 1u << i;

    context_gl->c.numbered_array_mask &= ~(1u << i);
}

/* WINESKIN: a disabled vertex attribute array keeps pointing into the buffer
 * it last read, and 10.9's OpenGL brings every buffer the vertex array object
 * names up to date before a draw, read or not. For a buffer the GPU has
 * written since (stream output, an OpenCL kernel), that submits the context's
 * command buffer to the kernel, at every draw for as long as the pointer
 * stays (0.03 ms each; a game that skins its meshes on the GPU and then draws
 * its full-screen passes with no vertex buffers pays it for each of them).
 * Disabled arrays therefore point at no buffer. This leaves no buffer bound
 * to GL_ARRAY_BUFFER. */
static void wined3d_context_gl_drop_stale_attrib_pointers(struct wined3d_context_gl *context_gl)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    uint32_t mask = context_gl->stale_attrib_pointers;

    if (!mask)
        return;
    GL_EXTCALL(glBindBuffer(GL_ARRAY_BUFFER, 0));
    while (mask)
        GL_EXTCALL(glVertexAttribPointer(wined3d_bit_scan(&mask), 4, GL_FLOAT, GL_FALSE, 0, NULL));
    checkGLcall("drop stale attribute pointers");
    context_gl->stale_attrib_pointers = 0;
}

static void wined3d_context_gl_unload_numbered_arrays(struct wined3d_context_gl *context_gl)
{
    uint32_t mask = context_gl->c.numbered_array_mask;
    unsigned int i;

    while (mask)
    {
        i = wined3d_bit_scan(&mask);
        wined3d_context_gl_unload_numbered_array(context_gl, i);
    }
}

/* WINESKIN: sets a constant (stride 0) attribute of "format" from "ptr":
 * up to four 8, 16 or 32-bit components, missing ones (0, 0, 0, 1). */
static bool wined3d_context_gl_load_stride0_attrib(struct wined3d_context_gl *context_gl, unsigned int idx,
        const struct wined3d_format *format, const BYTE *ptr, bool integer_inputs)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    const unsigned int sizes[4] = {format->red_size, format->green_size, format->blue_size, format->alpha_size};
    const unsigned int offsets[4] = {format->red_offset, format->green_offset, format->blue_offset, format->alpha_offset};
    bool is_signed = !(format->attrs & WINED3D_FORMAT_ATTR_UNSIGNED);
    GLfloat f[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    GLint v[4] = {0, 0, 0, 1};
    unsigned int c, bits;
    uint32_t raw;

    for (c = 0; c < 4; ++c)
    {
        if (!(bits = sizes[c]))
            continue;
        if ((bits != 8 && bits != 16 && bits != 32) || offsets[c] % 8)
            return false;
        if (bits == 8)
            raw = ptr[offsets[c] / 8];
        else if (bits == 16)
            raw = *(const uint16_t *)(ptr + offsets[c] / 8);
        else
            raw = *(const uint32_t *)(ptr + offsets[c] / 8);

        if (format->attrs & WINED3D_FORMAT_ATTR_FLOAT)
        {
            unsigned short half = raw;

            f[c] = bits == 16 ? float_16_to_32(&half) : *(const float *)&raw;
            continue;
        }
        if (is_signed && bits < 32)
            v[c] = (int32_t)(raw << (32 - bits)) >> (32 - bits);
        else
            v[c] = raw;
        if (format->attrs & WINED3D_FORMAT_ATTR_NORMALISED)
            f[c] = is_signed ? max((float)v[c] / (float)((1u << (bits - 1)) - 1), -1.0f)
                    : (float)raw / (float)(bits == 32 ? ~0u : (1u << bits) - 1);
        else
            f[c] = is_signed ? (float)v[c] : (float)raw;
    }

    if ((format->attrs & WINED3D_FORMAT_ATTR_INTEGER) && integer_inputs)
    {
        if (is_signed)
            GL_EXTCALL(glVertexAttribI4iv(idx, v));
        else
            GL_EXTCALL(glVertexAttribI4uiv(idx, (const GLuint *)v));
    }
    else
    {
        GL_EXTCALL(glVertexAttrib4f(idx, f[0], f[1], f[2], f[3]));
    }
    return true;
}

static void wined3d_context_gl_load_numbered_arrays(struct wined3d_context_gl *context_gl,
        const struct wined3d_stream_info *stream_info, const struct wined3d_state *state)
{
    struct wined3d_context *context = &context_gl->c;
    const struct wined3d_shader *vs = state->shader[WINED3D_SHADER_TYPE_VERTEX];
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    GLuint current_bo, bo;
    unsigned int i;
    bool r11g11b10, constant; /* WINESKIN: see wined3d_stream_info.r11g11b10_map, and "constant" below. */
    /* WINESKIN: the stream element loaded into each attribute location
     * (wined3d_vs_attrib_location). */
    unsigned int element_idx[MAX_ATTRIBS] = {0};
    uint32_t location_map = 0, use_map = stream_info->use_map;
    bool dropped = false;

    while (use_map)
    {
        unsigned int idx = wined3d_bit_scan(&use_map);
        unsigned int location = wined3d_vs_attrib_location(vs, gl_info->limits.vertex_attribs, idx);

        if (location >= gl_info->limits.vertex_attribs || (location_map & (1u << location)))
        {
            if (!vs || vs->reg_maps.input_registers_read & (1u << idx))
                dropped = true;
            continue;
        }
        element_idx[location] = idx;
        location_map |= 1u << location;
    }

    /* Default to no instancing. */
    current_bo = gl_info->supported[ARB_VERTEX_BUFFER_OBJECT] ? ~0u : 0;

    /* WINESKIN: attribute locations, not registers, are limited. */
    // if (stream_info->use_map & ~wined3d_mask_from_size(gl_info->limits.vertex_attribs))
    if (dropped)
    {
        static unsigned int once;

        if (!once++)
            FIXME("More than the supported %u vertex attributes are in use.\n", gl_info->limits.vertex_attribs);
    }

    for (i = 0; i < gl_info->limits.vertex_attribs; ++i)
    {
        /* WINESKIN: see element_idx. */
        // const struct wined3d_stream_info_element *element = &stream_info->elements[i];
        const struct wined3d_stream_info_element *element = &stream_info->elements[element_idx[i]];
        const struct wined3d_stream_state *stream;
        const struct wined3d_format_gl *format_gl;

        /* WINESKIN: see element_idx. */
        // if (!(stream_info->use_map & (1u << i)))
        if (!(location_map & (1u << i)))
        {
            if (context->numbered_array_mask & (1u << i))
                wined3d_context_gl_unload_numbered_array(context_gl, i);
            if (!(context_gl->default_attrib_value_set & (1u << i)))
                GL_EXTCALL(glVertexAttrib4f(i, 0.0f, 0.0f, 0.0f, 0.0f));
            context_gl->default_attrib_value_set |= 1u << i;
            continue;
        }

        format_gl = wined3d_format_gl(element->format);
        stream = &state->streams[element->stream_idx];
        r11g11b10 = stream_info->r11g11b10_map & (1u << element_idx[i]); /* WINESKIN */
        /* WINESKIN: an element of stride 0 in a buffer object, one value for every vertex and instance, is
         * read from the buffer object by the GPU: an array whose one element every instance reads (a
         * divisor that no instance count reaches). Read on the CPU, it would need the whole buffer in
         * system memory, read back from the GPU after each write there: a wait for the GPU at the draw,
         * ~1400 draws a frame in Life is Strange: Double Exposure, whose draws read a per-instance
         * R32_UINT of stride 0 from 64 KB buffers it writes during the frame. */
        constant = !element->stride && element->data.buffer_object && (format_gl->vtx_type || r11g11b10)
                && gl_info->supported[ARB_INSTANCED_ARRAYS];

        /* WINESKIN: a format without an OpenGL vertex type (init_format_vertex_info). */
        if (!format_gl->vtx_type && element->stride && !r11g11b10)
        {
            static unsigned int once;

            if (!once++)
                FIXME("Vertex arrays of format %s read as (0, 0, 0, 1).\n", debug_d3dformat(format_gl->f.id));
            if (context->numbered_array_mask & (1u << i))
                wined3d_context_gl_unload_numbered_array(context_gl, i);
            GL_EXTCALL(glVertexAttrib4f(i, 0.0f, 0.0f, 0.0f, 1.0f));
            context_gl->default_attrib_value_set &= ~(1u << i);
            continue;
        }

        if (gl_info->supported[ARB_INSTANCED_ARRAYS])
        {
            unsigned int divisor = 0;

            if (element->instanced)
                divisor = element->divisor ? element->divisor : UINT_MAX;
            if (constant) /* WINESKIN */
                divisor = UINT_MAX;
            GL_EXTCALL(glVertexAttribDivisor(i, divisor));
        }
        else if (element->divisor)
        {
            /* Unload instanced arrays, they will be loaded using immediate
             * mode instead. */
            if (context->numbered_array_mask & (1u << i))
                wined3d_context_gl_unload_numbered_array(context_gl, i);
            context_gl->default_attrib_value_set &= ~(1u << i);
            continue;
        }

        TRACE("Loading array %u %s.\n", i, debug_bo_address(&element->data));

        /* WINESKIN: upstream's condition:
        if (element->stride) */
        if (element->stride || constant)
        {
            const void *offset = get_vertex_attrib_pointer(element, state);
            unsigned int format_attrs = format_gl->f.attrs;

            bo = wined3d_bo_gl_id(element->data.buffer_object);
            if (current_bo != bo)
            {
                GL_EXTCALL(glBindBuffer(GL_ARRAY_BUFFER, bo));
                checkGLcall("glBindBuffer");
                current_bo = bo;
            }
            if (bo)
                wined3d_buffer_validate_user(stream->buffer);

            /* Use the VBO to find out if a vertex buffer exists, not the vb
             * pointer. vb can point to a user pointer data blob. In that case
             * current_bo will be 0. If there is a vertex buffer but no vbo we
             * won't be load converted attributes anyway. */
            /* WINESKIN: see wined3d_stream_info.r11g11b10_map. */
            if (r11g11b10)
            {
                GL_EXTCALL(glVertexAttribIPointer(i, 1, GL_UNSIGNED_INT, element->stride, offset));
            }
            else if (vs && vs->reg_maps.shader_version.major >= 4 && (format_attrs & WINED3D_FORMAT_ATTR_INTEGER))
            {
                GL_EXTCALL(glVertexAttribIPointer(i, format_gl->vtx_format,
                        format_gl->vtx_type, element->stride, offset));
            }
            else
            {
                GL_EXTCALL(glVertexAttribPointer(i, format_gl->vtx_format, format_gl->vtx_type,
                        !!(format_attrs & WINED3D_FORMAT_ATTR_NORMALISED), element->stride, offset));
            }

            /* WINESKIN: see wined3d_context_gl_drop_stale_attrib_pointers(). */
            context_gl->stale_attrib_pointers &= ~(1u << i);
            if (!(context->numbered_array_mask & (1u << i)))
            {
                GL_EXTCALL(glEnableVertexAttribArray(i));
                context->numbered_array_mask |= (1u << i);
            }
        }
        else
        {
            /* Stride = 0 means always the same values.
             * glVertexAttribPointer() doesn't do that. Instead disable the
             * pointer and set up the attribute statically. But we have to
             * figure out the system memory address. */
            const BYTE *ptr = element->data.addr;
            if (element->data.buffer_object)
                ptr += (ULONG_PTR)wined3d_buffer_load_sysmem(stream->buffer, context);

            if (context->numbered_array_mask & (1u << i))
                wined3d_context_gl_unload_numbered_array(context_gl, i);

            switch (format_gl->f.id)
            {
                case WINED3DFMT_R32_FLOAT:
                    GL_EXTCALL(glVertexAttrib1fv(i, (const GLfloat *)ptr));
                    break;
                case WINED3DFMT_R32G32_FLOAT:
                    GL_EXTCALL(glVertexAttrib2fv(i, (const GLfloat *)ptr));
                    break;
                case WINED3DFMT_R32G32B32_FLOAT:
                    GL_EXTCALL(glVertexAttrib3fv(i, (const GLfloat *)ptr));
                    break;
                case WINED3DFMT_R32G32B32A32_FLOAT:
                    GL_EXTCALL(glVertexAttrib4fv(i, (const GLfloat *)ptr));
                    break;
                case WINED3DFMT_R8G8B8A8_UINT:
                    GL_EXTCALL(glVertexAttrib4ubv(i, ptr));
                    break;
                case WINED3DFMT_B8G8R8A8_UNORM:
                    if (gl_info->supported[ARB_VERTEX_ARRAY_BGRA])
                    {
                        const DWORD *src = (const DWORD *)ptr;
                        DWORD c = *src & 0xff00ff00u;
                        c |= (*src & 0xff0000u) >> 16;
                        c |= (*src & 0xffu) << 16;
                        GL_EXTCALL(glVertexAttrib4Nubv(i, (GLubyte *)&c));
                        break;
                    }
                    /* else fallthrough */
                case WINED3DFMT_R8G8B8A8_UNORM:
                    GL_EXTCALL(glVertexAttrib4Nubv(i, ptr));
                    break;
                case WINED3DFMT_R16G16_SINT:
                    GL_EXTCALL(glVertexAttrib2sv(i, (const GLshort *)ptr));
                    break;
                case WINED3DFMT_R16G16B16A16_SINT:
                    GL_EXTCALL(glVertexAttrib4sv(i, (const GLshort *)ptr));
                    break;
                case WINED3DFMT_R16G16_SNORM:
                {
                    const GLshort s[4] = {((const GLshort *)ptr)[0], ((const GLshort *)ptr)[1], 0, 1};
                    GL_EXTCALL(glVertexAttrib4Nsv(i, s));
                    break;
                }
                case WINED3DFMT_R16G16_UNORM:
                {
                    const GLushort s[4] = {((const GLushort *)ptr)[0], ((const GLushort *)ptr)[1], 0, 1};
                    GL_EXTCALL(glVertexAttrib4Nusv(i, s));
                    break;
                }
                case WINED3DFMT_R16G16B16A16_SNORM:
                    GL_EXTCALL(glVertexAttrib4Nsv(i, (const GLshort *)ptr));
                    break;
                case WINED3DFMT_R16G16B16A16_UNORM:
                    GL_EXTCALL(glVertexAttrib4Nusv(i, (const GLushort *)ptr));
                    break;
                case WINED3DFMT_R10G10B10X2_UINT:
                    FIXME("Unsure about WINED3DDECLTYPE_UDEC3.\n");
                    /*glVertexAttrib3usvARB(i, (const GLushort *)ptr); Does not exist */
                    break;
                case WINED3DFMT_R10G10B10X2_SNORM:
                    FIXME("Unsure about WINED3DDECLTYPE_DEC3N.\n");
                    /*glVertexAttrib3NusvARB(i, (const GLushort *)ptr); Does not exist */
                    break;
                case WINED3DFMT_R16G16_FLOAT:
                    if (gl_info->supported[NV_HALF_FLOAT] && gl_info->supported[NV_VERTEX_PROGRAM])
                    {
                        /* Not supported by GL_ARB_half_float_vertex. */
                        GL_EXTCALL(glVertexAttrib2hvNV(i, (const GLhalfNV *)ptr));
                    }
                    else
                    {
                        float x = float_16_to_32(((const unsigned short *)ptr) + 0);
                        float y = float_16_to_32(((const unsigned short *)ptr) + 1);
                        GL_EXTCALL(glVertexAttrib2f(i, x, y));
                    }
                    break;
                case WINED3DFMT_R16G16B16A16_FLOAT:
                    if (gl_info->supported[NV_HALF_FLOAT] && gl_info->supported[NV_VERTEX_PROGRAM])
                    {
                        /* Not supported by GL_ARB_half_float_vertex. */
                        GL_EXTCALL(glVertexAttrib4hvNV(i, (const GLhalfNV *)ptr));
                    }
                    else
                    {
                        float x = float_16_to_32(((const unsigned short *)ptr) + 0);
                        float y = float_16_to_32(((const unsigned short *)ptr) + 1);
                        float z = float_16_to_32(((const unsigned short *)ptr) + 2);
                        float w = float_16_to_32(((const unsigned short *)ptr) + 3);
                        GL_EXTCALL(glVertexAttrib4f(i, x, y, z, w));
                    }
                    break;
                /* WINESKIN: see wined3d_stream_info.r11g11b10_map. */
                case WINED3DFMT_R11G11B10_FLOAT:
                    if (r11g11b10)
                    {
                        const GLuint v[4] = {*(const uint32_t *)ptr, 0, 0, 0};

                        GL_EXTCALL(glVertexAttribI4uiv(i, v));
                        break;
                    }
                    /* fall through */
                default:
                    /* WINESKIN: any other format is decoded here. */
                    if (wined3d_context_gl_load_stride0_attrib(context_gl, i, &format_gl->f, ptr,
                            vs && vs->reg_maps.shader_version.major >= 4))
                        break;
                    ERR("Unexpected declaration in stride 0 attributes.\n");
                    break;

            }
            context_gl->default_attrib_value_set &= ~(1u << i);
        }
    }
    /* WINESKIN */
    wined3d_context_gl_drop_stale_attrib_pointers(context_gl);
    checkGLcall("Loading numbered arrays");
}

void wined3d_context_gl_update_stream_sources(struct wined3d_context_gl *context_gl,
        const struct wined3d_state *state)
{
    wined3d_context_gl_load_numbered_arrays(context_gl, &context_gl->c.stream_info, state);
}

static void apply_texture_blit_state(const struct wined3d_gl_info *gl_info, struct gl_texture *texture,
        GLenum target, unsigned int level, enum wined3d_texture_filter_type filter)
{
    gl_info->gl_ops.gl.p_glTexParameteri(target, GL_TEXTURE_MAG_FILTER, wined3d_gl_mag_filter(filter));
    gl_info->gl_ops.gl.p_glTexParameteri(target, GL_TEXTURE_MIN_FILTER,
            wined3d_gl_min_mip_filter(filter, WINED3D_TEXF_NONE));
    gl_info->gl_ops.gl.p_glTexParameteri(target, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    gl_info->gl_ops.gl.p_glTexParameteri(target, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    if (gl_info->supported[EXT_TEXTURE_SRGB_DECODE])
        gl_info->gl_ops.gl.p_glTexParameteri(target, GL_TEXTURE_SRGB_DECODE_EXT, GL_SKIP_DECODE_EXT);
    gl_info->gl_ops.gl.p_glTexParameteri(target, GL_TEXTURE_BASE_LEVEL, level);

    /* We changed the filtering settings on the texture. Make sure they get
     * reset on subsequent draws. */
    texture->sampler_desc.mag_filter = WINED3D_TEXF_POINT;
    texture->sampler_desc.min_filter = WINED3D_TEXF_POINT;
    texture->sampler_desc.mip_filter = WINED3D_TEXF_NONE;
    texture->sampler_desc.address_u = WINED3D_TADDRESS_CLAMP;
    texture->sampler_desc.address_v = WINED3D_TADDRESS_CLAMP;
    texture->sampler_desc.srgb_decode = FALSE;
    texture->sampler_desc.mip_base_level = level;
}

/* Context activation is done by the caller. */
void wined3d_context_gl_draw_shaded_quad(struct wined3d_context_gl *context_gl, struct wined3d_texture_gl *texture_gl,
        unsigned int sub_resource_idx, const RECT *src_rect, const RECT *dst_rect,
        enum wined3d_texture_filter_type filter)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct wined3d_blt_info info;
    unsigned int level, w, h, i;
    SIZE dst_size;
    struct blit_vertex
    {
        float x, y;
        struct wined3d_vec3 texcoord;
    }
    quad[4];

    texture2d_get_blt_info(texture_gl, sub_resource_idx, src_rect, &info);

    level = sub_resource_idx % texture_gl->t.level_count;
    wined3d_context_gl_bind_texture(context_gl, info.bind_target, texture_gl->texture_rgb.name);
    apply_texture_blit_state(gl_info, &texture_gl->texture_rgb, info.bind_target, level, filter);
    gl_info->gl_ops.gl.p_glTexParameteri(info.bind_target, GL_TEXTURE_MAX_LEVEL, level);

    wined3d_context_gl_pause_transform_feedback(context_gl, FALSE);

    wined3d_context_gl_get_rt_size(context_gl, &dst_size);
    w = dst_size.cx;
    h = dst_size.cy;

    quad[0].x = dst_rect->left * 2.0f / w - 1.0f;
    quad[0].y = dst_rect->top * 2.0f / h - 1.0f;
    quad[0].texcoord = info.texcoords[0];

    quad[1].x = dst_rect->right * 2.0f / w - 1.0f;
    quad[1].y = dst_rect->top * 2.0f / h - 1.0f;
    quad[1].texcoord = info.texcoords[1];

    quad[2].x = dst_rect->left * 2.0f / w - 1.0f;
    quad[2].y = dst_rect->bottom * 2.0f / h - 1.0f;
    quad[2].texcoord = info.texcoords[2];

    quad[3].x = dst_rect->right * 2.0f / w - 1.0f;
    quad[3].y = dst_rect->bottom * 2.0f / h - 1.0f;
    quad[3].texcoord = info.texcoords[3];

    /* Draw a quad. */
    if (gl_info->supported[ARB_VERTEX_BUFFER_OBJECT])
    {
        if (!context_gl->blit_vbo)
            GL_EXTCALL(glGenBuffers(1, &context_gl->blit_vbo));
        GL_EXTCALL(glBindBuffer(GL_ARRAY_BUFFER, context_gl->blit_vbo));

        wined3d_context_gl_unload_numbered_arrays(context_gl);

        GL_EXTCALL(glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STREAM_DRAW));
        GL_EXTCALL(glVertexAttribPointer(0, 2, GL_FLOAT, FALSE, sizeof(*quad), NULL));
        GL_EXTCALL(glVertexAttribPointer(1, 3, GL_FLOAT, FALSE, sizeof(*quad),
                (void *)FIELD_OFFSET(struct blit_vertex, texcoord)));

        GL_EXTCALL(glEnableVertexAttribArray(0));
        GL_EXTCALL(glEnableVertexAttribArray(1));

        gl_info->gl_ops.gl.p_glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

        GL_EXTCALL(glBindBuffer(GL_ARRAY_BUFFER, 0));
        GL_EXTCALL(glDisableVertexAttribArray(1));
        GL_EXTCALL(glDisableVertexAttribArray(0));
    }
    else
    {
        gl_info->gl_ops.gl.p_glBegin(GL_TRIANGLE_STRIP);

        for (i = 0; i < ARRAY_SIZE(quad); ++i)
        {
            GL_EXTCALL(glVertexAttrib3fv(1, &quad[i].texcoord.x));
            GL_EXTCALL(glVertexAttrib2fv(0, &quad[i].x));
        }

        gl_info->gl_ops.gl.p_glEnd();
    }
    checkGLcall("draw");

    gl_info->gl_ops.gl.p_glTexParameteri(info.bind_target, GL_TEXTURE_MAX_LEVEL, texture_gl->t.level_count - 1);
    wined3d_context_gl_bind_texture(context_gl, info.bind_target, 0);
}

/* WINESKIN: the state for a draw that covers its target with a triangle
 * generated from gl_VertexID (texture_copy_gl.c): what
 * wined3d_context_gl_apply_blit_state() sets, on texture unit 0, with no
 * vertex arrays and no transform feedback. The caller binds the framebuffer
 * and sets the viewport, which this leaves alone (a context need not have a
 * render target). Context activation is done by the caller. */
void wined3d_context_gl_prepare_generated_draw(struct wined3d_context_gl *context_gl)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct wined3d_context *context = &context_gl->c;

    context->last_was_blit = FALSE;

    wined3d_context_gl_active_texture(context_gl, gl_info, 0);
    context_invalidate_compute_state(context, STATE_COMPUTE_SHADER_RESOURCE_BINDING);
    context_invalidate_state(context, STATE_GRAPHICS_SHADER_RESOURCE_BINDING);

    if (gl_info->supported[WINED3D_GL_LEGACY_CONTEXT])
        gl_info->gl_ops.gl.p_glDisable(GL_ALPHA_TEST);
    gl_info->gl_ops.gl.p_glDisable(GL_BLEND);
    gl_info->gl_ops.gl.p_glDisable(GL_COLOR_LOGIC_OP); /* WINESKIN: see blend_logic_op() */
    gl_info->gl_ops.gl.p_glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    context_invalidate_state(context, STATE_BLEND);
    gl_info->gl_ops.gl.p_glDisable(GL_CULL_FACE);
    gl_info->gl_ops.gl.p_glDisable(GL_SCISSOR_TEST);
    gl_info->gl_ops.gl.p_glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
    context_invalidate_state(context, STATE_RASTERIZER);
    gl_info->gl_ops.gl.p_glDisable(GL_DEPTH_TEST);
    gl_info->gl_ops.gl.p_glDisable(GL_STENCIL_TEST);
    context_invalidate_state(context, STATE_DEPTH_STENCIL);
    if (gl_info->supported[ARB_FRAMEBUFFER_SRGB])
        gl_info->gl_ops.gl.p_glDisable(GL_FRAMEBUFFER_SRGB);
    context_invalidate_state(context, STATE_SHADER(WINED3D_SHADER_TYPE_PIXEL));

    context_invalidate_state(context, STATE_VDECL);

    wined3d_context_gl_enable_clip_distances(context_gl, 0);
    context_invalidate_state(context, STATE_SHADER(WINED3D_SHADER_TYPE_VERTEX));
    if (gl_info->supported[ARB_CLIP_CONTROL])
        GL_EXTCALL(glClipControl(GL_LOWER_LEFT, GL_NEGATIVE_ONE_TO_ONE));
    context->viewport_count = WINED3D_MAX_VIEWPORTS;
    context_invalidate_state(context, STATE_VIEWPORT);
    context_invalidate_state(context, STATE_FRAMEBUFFER);

    context->device->shader_backend->shader_disable(context->device->shader_priv, context);

    wined3d_context_gl_pause_transform_feedback(context_gl, FALSE);
    wined3d_context_gl_unload_numbered_arrays(context_gl);
    wined3d_context_gl_drop_stale_attrib_pointers(context_gl);
    checkGLcall("generated draw state");
}
