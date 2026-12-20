/*
 * Direct3D wine OpenGL include file
 *
 * Copyright 2002-2003 The wine-d3d team
 * Copyright 2002-2004 Jason Edmeades
 *                     Raphael Junqueira
 * Copyright 2007 Roderick Colenbrander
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

#ifndef __WINE_WINED3D_GL_H
#define __WINE_WINED3D_GL_H

#define WINE_GLAPI __stdcall

#include <stdbool.h>
#include <stdint.h>

#include "wine/wgl.h"

struct wined3d_swapchain_gl;
struct wined3d_texture_gl;

#define GL_COMPRESSED_LUMINANCE_ALPHA_3DC_ATI 0x8837  /* not in the gl spec */

/* OpenGL extensions. */
enum wined3d_gl_extension
{
    WINED3D_GL_EXT_NONE,

    /* APPLE */
    APPLE_FENCE,
    APPLE_FLOAT_PIXELS,
    APPLE_FLUSH_BUFFER_RANGE,
    APPLE_FLUSH_RENDER,
    APPLE_RGB_422,
    APPLE_YCBCR_422,
    /* ARB */
    ARB_BASE_INSTANCE,
    ARB_BLEND_FUNC_EXTENDED,
    ARB_BUFFER_STORAGE,
    ARB_CLEAR_BUFFER_OBJECT,
    ARB_CLEAR_TEXTURE,
    ARB_CLIP_CONTROL,
    ARB_COLOR_BUFFER_FLOAT,
    ARB_COMPUTE_SHADER,
    ARB_CONSERVATIVE_DEPTH,
    ARB_COPY_BUFFER,
    ARB_COPY_IMAGE,
    ARB_CULL_DISTANCE,
    ARB_DEBUG_OUTPUT,
    ARB_DEPTH_BUFFER_FLOAT,
    ARB_DEPTH_CLAMP,
    ARB_DEPTH_TEXTURE,
    ARB_DERIVATIVE_CONTROL,
    ARB_DRAW_BUFFERS,
    ARB_DRAW_BUFFERS_BLEND,
    ARB_DRAW_ELEMENTS_BASE_VERTEX,
    ARB_DRAW_INDIRECT,
    ARB_DRAW_INSTANCED,
    ARB_ES2_COMPATIBILITY,
    ARB_ES3_COMPATIBILITY,
    ARB_EXPLICIT_ATTRIB_LOCATION,
    ARB_FRAGMENT_COORD_CONVENTIONS,
    ARB_FRAGMENT_LAYER_VIEWPORT,
    ARB_FRAGMENT_PROGRAM,
    ARB_FRAGMENT_PROGRAM_SHADOW,
    ARB_FRAGMENT_SHADER,
    ARB_FRAMEBUFFER_NO_ATTACHMENTS,
    ARB_FRAMEBUFFER_OBJECT,
    ARB_FRAMEBUFFER_SRGB,
    ARB_GEOMETRY_SHADER4,
    ARB_GPU_SHADER5,
    ARB_HALF_FLOAT_PIXEL,
    ARB_HALF_FLOAT_VERTEX,
    ARB_INSTANCED_ARRAYS,
    ARB_INTERNALFORMAT_QUERY,
    ARB_INTERNALFORMAT_QUERY2,
    ARB_MAP_BUFFER_ALIGNMENT,
    ARB_MAP_BUFFER_RANGE,
    ARB_MULTISAMPLE,
    ARB_MULTITEXTURE,
    ARB_OCCLUSION_QUERY,
    ARB_PIPELINE_STATISTICS_QUERY,
    ARB_PIXEL_BUFFER_OBJECT,
    ARB_POINT_PARAMETERS,
    ARB_POINT_SPRITE,
    ARB_POLYGON_OFFSET_CLAMP,
    ARB_PROVOKING_VERTEX,
    ARB_QUERY_BUFFER_OBJECT,
    ARB_SAMPLE_SHADING,
    ARB_SAMPLER_OBJECTS,
    ARB_SEAMLESS_CUBE_MAP,
    ARB_SHADER_ATOMIC_COUNTERS,
    ARB_SHADER_VIEWPORT_LAYER_ARRAY,
    ARB_SHADER_BIT_ENCODING,
    ARB_SHADER_IMAGE_LOAD_STORE,
    ARB_SHADER_IMAGE_SIZE,
    ARB_SHADER_STENCIL_EXPORT,
    ARB_SHADER_STORAGE_BUFFER_OBJECT,
    ARB_SHADER_TEXTURE_IMAGE_SAMPLES,
    ARB_SHADER_TEXTURE_LOD,
    ARB_SHADING_LANGUAGE_100,
    ARB_SHADING_LANGUAGE_420PACK,
    ARB_SHADING_LANGUAGE_PACKING,
    ARB_SHADOW,
    ARB_STENCIL_TEXTURING,
    ARB_SYNC,
    ARB_TESSELLATION_SHADER,
    ARB_TEXTURE_BORDER_CLAMP,
    ARB_TEXTURE_BUFFER_OBJECT,
    ARB_TEXTURE_BUFFER_RANGE,
    ARB_TEXTURE_COMPRESSION,
    ARB_TEXTURE_COMPRESSION_BPTC,
    ARB_TEXTURE_COMPRESSION_RGTC,
    ARB_TEXTURE_CUBE_MAP,
    ARB_TEXTURE_CUBE_MAP_ARRAY,
    ARB_TEXTURE_ENV_COMBINE,
    ARB_TEXTURE_ENV_DOT3,
    ARB_TEXTURE_FILTER_ANISOTROPIC,
    ARB_TEXTURE_FILTER_MINMAX,
    ARB_TEXTURE_FLOAT,
    ARB_TEXTURE_GATHER,
    ARB_TEXTURE_MIRRORED_REPEAT,
    ARB_TEXTURE_MIRROR_CLAMP_TO_EDGE,
    ARB_TEXTURE_MULTISAMPLE,
    ARB_TEXTURE_NON_POWER_OF_TWO,
    ARB_TEXTURE_QUERY_LEVELS,
    ARB_TEXTURE_QUERY_LOD, /* WINESKIN */
    ARB_TEXTURE_RG,
    ARB_TEXTURE_RGB10_A2UI,
    ARB_TEXTURE_STORAGE,
    ARB_TEXTURE_STORAGE_MULTISAMPLE,
    ARB_TEXTURE_SWIZZLE,
    ARB_TEXTURE_VIEW,
    ARB_TIMER_QUERY,
    ARB_TRANSFORM_FEEDBACK2,
    ARB_TRANSFORM_FEEDBACK3,
    ARB_UNIFORM_BUFFER_OBJECT,
    ARB_VERTEX_ARRAY_BGRA,
    ARB_VERTEX_BUFFER_OBJECT,
    ARB_VERTEX_PROGRAM,
    ARB_VERTEX_SHADER,
    ARB_VERTEX_TYPE_10F_11F_11F_REV,
    ARB_VERTEX_TYPE_2_10_10_10_REV,
    ARB_VIEWPORT_ARRAY,
    ARB_TEXTURE_BARRIER,
    /* ATI */
    ATI_FRAGMENT_SHADER,
    ATI_SEPARATE_STENCIL,
    ATI_TEXTURE_COMPRESSION_3DC,
    ATI_TEXTURE_ENV_COMBINE3,
    ATI_TEXTURE_MIRROR_ONCE,
    /* EXT */
    EXT_BLEND_COLOR,
    EXT_BLEND_EQUATION_SEPARATE,
    EXT_BLEND_FUNC_SEPARATE,
    EXT_BLEND_MINMAX,
    EXT_BLEND_SUBTRACT,
    EXT_DEPTH_BOUNDS_TEST,
    EXT_DRAW_BUFFERS2,
    EXT_FOG_COORD,
    EXT_FRAMEBUFFER_BLIT,
    EXT_FRAMEBUFFER_MULTISAMPLE,
    EXT_FRAMEBUFFER_MULTISAMPLE_BLIT_SCALED,
    EXT_FRAMEBUFFER_OBJECT,
    EXT_GPU_PROGRAM_PARAMETERS,
    EXT_GPU_SHADER4,
    EXT_MEMORY_OBJECT,
    EXT_PACKED_DEPTH_STENCIL,
    EXT_PACKED_FLOAT,
    EXT_POINT_PARAMETERS,
    EXT_PROVOKING_VERTEX,
    EXT_SECONDARY_COLOR,
    EXT_SHADER_INTEGER_MIX,
    EXT_STENCIL_TWO_SIDE,
    EXT_STENCIL_WRAP,
    EXT_TEXTURE3D,
    EXT_TEXTURE_ARRAY,
    EXT_TEXTURE_COMPRESSION_RGTC,
    EXT_TEXTURE_COMPRESSION_S3TC,
    EXT_TEXTURE_ENV_COMBINE,
    EXT_TEXTURE_ENV_DOT3,
    EXT_TEXTURE_INTEGER,
    EXT_TEXTURE_LOD_BIAS,
    EXT_TEXTURE_MIRROR_CLAMP,
    EXT_TEXTURE_SHADOW_LOD,
    EXT_TEXTURE_SHARED_EXPONENT,
    EXT_TEXTURE_SNORM,
    EXT_TEXTURE_SRGB,
    EXT_TEXTURE_SRGB_DECODE,
    /* NVIDIA */
    NV_FENCE,
    NV_FOG_DISTANCE,
    NV_FRAGMENT_PROGRAM,
    NV_FRAGMENT_PROGRAM2,
    NV_FRAGMENT_PROGRAM_OPTION,
    NV_HALF_FLOAT,
    NV_LIGHT_MAX_EXPONENT,
    NV_POINT_SPRITE,
    NV_REGISTER_COMBINERS,
    NV_REGISTER_COMBINERS2,
    NV_TEXGEN_REFLECTION,
    NV_TEXTURE_ENV_COMBINE4,
    NV_TEXTURE_SHADER,
    NV_TEXTURE_SHADER2,
    NV_VERTEX_PROGRAM,
    NV_VERTEX_PROGRAM1_1,
    NV_VERTEX_PROGRAM2,
    NV_VERTEX_PROGRAM2_OPTION,
    NV_VERTEX_PROGRAM3,
    NV_TEXTURE_BARRIER,
    /* WGL extensions */
    WGL_ARB_PIXEL_FORMAT,
    WGL_EXT_SWAP_CONTROL,
    WGL_WINE_PIXEL_FORMAT_PASSTHROUGH,
    WGL_WINE_QUERY_RENDERER,
    /* Internally used */
    WINED3D_GL_BLEND_EQUATION,
    WINED3D_GL_LEGACY_CONTEXT,
    WINED3D_GL_NORMALIZED_TEXRECT,
    WINED3D_GL_PRIMITIVE_QUERY,
    WINED3D_GL_TIME_ELAPSED_QUERY, /* WINESKIN: see wined3d_gl_timeline_issue() in query.c */
    WINED3D_GL_VERSION_2_0,
    WINED3D_GL_VERSION_3_2,
    WINED3D_GLSL_130,

    WINED3D_GL_EXT_COUNT,
};

struct wined3d_fbo_ops
{
    GLboolean (WINE_GLAPI *glIsRenderbuffer)(GLuint renderbuffer);
    void (WINE_GLAPI *glBindRenderbuffer)(GLenum target, GLuint renderbuffer);
    void (WINE_GLAPI *glDeleteRenderbuffers)(GLsizei n, const GLuint *renderbuffers);
    void (WINE_GLAPI *glGenRenderbuffers)(GLsizei n, GLuint *renderbuffers);
    void (WINE_GLAPI *glRenderbufferStorage)(GLenum target, GLenum internalformat,
            GLsizei width, GLsizei height);
    void (WINE_GLAPI *glRenderbufferStorageMultisample)(GLenum target, GLsizei samples,
            GLenum internalformat, GLsizei width, GLsizei height);
    void (WINE_GLAPI *glGetRenderbufferParameteriv)(GLenum target, GLenum pname, GLint *params);
    GLboolean (WINE_GLAPI *glIsFramebuffer)(GLuint framebuffer);
    void (WINE_GLAPI *glBindFramebuffer)(GLenum target, GLuint framebuffer);
    void (WINE_GLAPI *glDeleteFramebuffers)(GLsizei n, const GLuint *framebuffers);
    void (WINE_GLAPI *glGenFramebuffers)(GLsizei n, GLuint *framebuffers);
    GLenum (WINE_GLAPI *glCheckFramebufferStatus)(GLenum target);
    void (WINE_GLAPI *glFramebufferTexture)(GLenum target, GLenum attachment,
            GLuint texture, GLint level);
    void (WINE_GLAPI *glFramebufferTexture1D)(GLenum target, GLenum attachment,
            GLenum textarget, GLuint texture, GLint level);
    void (WINE_GLAPI *glFramebufferTexture2D)(GLenum target, GLenum attachment,
            GLenum textarget, GLuint texture, GLint level);
    void (WINE_GLAPI *glFramebufferTexture3D)(GLenum target, GLenum attachment,
            GLenum textarget, GLuint texture, GLint level, GLint layer);
    void (WINE_GLAPI *glFramebufferTextureLayer)(GLenum target, GLenum attachment,
            GLuint texture, GLint level, GLint layer);
    void (WINE_GLAPI *glFramebufferRenderbuffer)(GLenum target, GLenum attachment,
            GLenum renderbuffertarget, GLuint renderbuffer);
    void (WINE_GLAPI *glGetFramebufferAttachmentParameteriv)(GLenum target, GLenum attachment,
            GLenum pname, GLint *params);
    void (WINE_GLAPI *glBlitFramebuffer)(GLint srcX0, GLint srcY0, GLint srcX1, GLint srcY1,
            GLint dstX0, GLint dstY0, GLint dstX1, GLint dstY1, GLbitfield mask, GLenum filter);
    void (WINE_GLAPI *glGenerateMipmap)(GLenum target);
};

struct wined3d_gl_limits
{
    unsigned int buffers;
    unsigned int lights;
    unsigned int ffp_textures;
    unsigned int texture_coords;
    unsigned int uniform_blocks[WINED3D_SHADER_TYPE_COUNT];
    unsigned int samplers[WINED3D_SHADER_TYPE_COUNT];
    unsigned int graphics_samplers;
    unsigned int combined_samplers;
    unsigned int general_combiners;
    unsigned int user_clip_distances;
    unsigned int texture_size;
    unsigned int texture3d_size;
    unsigned int anisotropy;
    float shininess;
    unsigned int samples;
    unsigned int vertex_attribs;

    unsigned int texture_buffer_offset_alignment;

    unsigned int framebuffer_width;
    unsigned int framebuffer_height;
    unsigned int viewport_subpixel_bits;

    unsigned int glsl_varyings;
    unsigned int glsl_vs_float_constants;
    unsigned int glsl_ps_float_constants;
    /* WINESKIN: the geometry, hull and domain stages' uniform vectors (cb_uniforms_gl.c). */
    unsigned int glsl_gs_float_constants, glsl_hs_float_constants, glsl_ds_float_constants;
    /* WINESKIN: what a geometry shader emits at most. */
    unsigned int gs_output_vertices, gs_total_output_components;

    unsigned int arb_vs_float_constants;
    unsigned int arb_vs_native_constants;
    unsigned int arb_vs_instructions;
    unsigned int arb_vs_temps;
    unsigned int arb_ps_float_constants;
    unsigned int arb_ps_local_constants;
    unsigned int arb_ps_native_constants;
    unsigned int arb_ps_instructions;
    unsigned int arb_ps_temps;
};

void wined3d_gl_limits_get_texture_unit_range(const struct wined3d_gl_limits *gl_limits,
        enum wined3d_shader_type shader_type, unsigned int *base, unsigned int *count);
void wined3d_gl_limits_get_uniform_block_range(const struct wined3d_gl_limits *gl_limits,
        enum wined3d_shader_type shader_type, unsigned int *base, unsigned int *count);

#define WINED3D_QUIRK_ARB_VS_OFFSET_LIMIT       0x00000001
#define WINED3D_QUIRK_GLSL_CLIP_VARYING         0x00000004
#define WINED3D_QUIRK_ALLOWS_SPECULAR_ALPHA     0x00000008
#define WINED3D_QUIRK_NV_CLIP_BROKEN            0x00000010
#define WINED3D_QUIRK_FBO_TEX_UPDATE            0x00000020
#define WINED3D_QUIRK_BROKEN_RGBA16             0x00000040
#define WINED3D_QUIRK_INFO_LOG_SPAM             0x00000080
#define WINED3D_QUIRK_LIMITED_TEX_FILTERING     0x00000100
#define WINED3D_QUIRK_BROKEN_ARB_FOG            0x00000200
#define WINED3D_QUIRK_NO_INDEPENDENT_BIT_DEPTHS 0x00000400
/* WINESKIN: a newly bound sampler object's GL_TEXTURE_SRGB_DECODE_EXT is ignored (wined3d_gl_sampler_srgb_decode_works()). */
#define WINED3D_QUIRK_SAMPLER_SRGB_DECODE_IGNORED 0x00000800
/* WINESKIN: gl_VertexID leaves out glDrawElementsBaseVertex()'s base vertex (wined3d_gl_vertex_id_has_base_vertex()). */
#define WINED3D_QUIRK_VERTEX_ID_NO_BASE_VERTEX  0x00001000
/* WINESKIN: the GLSL linker crashes on a tessellation evaluation shader that reads some elements of an input block's
 * array; the control points go from the hull to the domain shader in plain arrays (shader_glsl_generate_hull_shader()). */
#define WINED3D_QUIRK_NO_TESS_IO_BLOCKS         0x00002000
/* WINESKIN: a clear of every layer is dropped when the first layer was last cleared to the same value
 * (ffp_blitter_clear_rendertargets()). */
#define WINED3D_QUIRK_LAYERED_CLEAR_DROPPED     0x00004000

typedef void (WINE_GLAPI *wined3d_generic_attrib_func)(GLuint idx, const void *data);

struct wined3d_ffp_attrib_ops
{
    wined3d_generic_attrib_func generic[WINED3D_FFP_EMIT_COUNT];
};

struct wined3d_gl_funcs
{
#define USE_GL_FUNC(x) PFN_##x p_##x;
    struct
    {
        ALL_WGL_FUNCS
    } wgl;
    struct
    {
        ALL_GL_FUNCS
    } gl;
    struct
    {
        ALL_WGL_EXT_FUNCS
        ALL_GL_EXT_FUNCS
    } ext;
#undef USE_GL_FUNC
};

struct wined3d_gl_info
{
    unsigned int selected_gl_version;
    unsigned int glsl_version;
    struct wined3d_gl_limits limits;
    unsigned int reserved_glsl_constants, reserved_arb_constants;
    uint32_t quirks;
    BOOL supported[WINED3D_GL_EXT_COUNT];
    GLint wrap_lookup[WINED3D_TADDRESS_MIRROR_ONCE - WINED3D_TADDRESS_WRAP + 1];
    float filling_convention_offset;
    /* WINESKIN: the NVIDIA assembler hook is installed and a pixel shader's
     * buffer unordered-access-view stores and atomics run for real
     * (nv_fastpath.c, glsl_shader.c). */
    BOOL nv_fastpath;

    HGLRC (WINAPI *p_wglCreateContextAttribsARB)(HDC dc, HGLRC share, const GLint *attribs);
    struct wined3d_ffp_attrib_ops ffp_attrib_ops;
    struct wined3d_gl_funcs gl_ops;
    struct wined3d_fbo_ops fbo_ops;

    void (WINE_GLAPI *p_glDisableWINE)(GLenum cap);
    void (WINE_GLAPI *p_glEnableWINE)(GLenum cap);
};

#define GL_EXTCALL(f) (gl_info->gl_ops.ext.p_##f)

void install_gl_compat_wrapper(struct wined3d_gl_info *gl_info, enum wined3d_gl_extension ext);
void print_glsl_info_log(const struct wined3d_gl_info *gl_info, GLuint id, BOOL program);
void shader_glsl_validate_link(const struct wined3d_gl_info *gl_info, GLuint program);
GLenum wined3d_buffer_gl_binding_from_bind_flags(const struct wined3d_gl_info *gl_info, uint32_t bind_flags);
void wined3d_check_gl_call(const struct wined3d_gl_info *gl_info,
        const char *file, unsigned int line, const char *name);

struct min_lookup
{
    GLenum mip[WINED3D_TEXF_LINEAR + 1];
};

extern const struct min_lookup minMipLookup[WINED3D_TEXF_LINEAR + 1];
extern const GLenum magLookup[WINED3D_TEXF_LINEAR + 1];

static inline GLenum wined3d_gl_mag_filter(enum wined3d_texture_filter_type mag_filter)
{
    return magLookup[mag_filter];
}

static inline GLenum wined3d_gl_min_mip_filter(enum wined3d_texture_filter_type min_filter,
        enum wined3d_texture_filter_type mip_filter)
{
    return minMipLookup[min_filter].mip[mip_filter];
}

GLenum wined3d_gl_compare_func(enum wined3d_cmp_func f);
GLenum wined3d_gl_filter_reduction_mode(enum wined3d_filter_reduction_mode m);

const char *debug_fboattachment(GLenum attachment);
const char *debug_fbostatus(GLenum status);
const char *debug_glerror(GLenum error);

static inline bool wined3d_fence_supported(const struct wined3d_gl_info *gl_info)
{
    return gl_info->supported[ARB_SYNC] || gl_info->supported[NV_FENCE] || gl_info->supported[APPLE_FENCE];
}

/* Checking of API calls */
/* --------------------- */
#ifndef WINE_NO_DEBUG_MSGS
/* WINESKIN: on warn+d3d, not err+d3d: glGetError() waits for macOS's multithreaded OpenGL engine to run
 * every queued command, and a check after each call halves a game's frame rate whenever errors are
 * logged (a wrapper's logging option, err+all). */
#define checkGLcall(A)                                              \
    do                                                              \
    {                                                               \
        if (__WINE_IS_DEBUG_ON(_WARN, &__wine_dbch_d3d) /* WINESKIN */ \
                && !gl_info->supported[ARB_DEBUG_OUTPUT])           \
            wined3d_check_gl_call(gl_info, __FILE__, __LINE__, A);  \
    } while(0)
#else
#define checkGLcall(A) do {} while(0)
#endif

struct wined3d_bo_gl
{
    struct wined3d_bo b;

    GLuint id;

    struct wined3d_allocator_block *memory;

    GLsizeiptr size;
    GLenum binding;
    GLenum usage;

    GLbitfield flags;
    uint64_t command_fence_id;
    bool gl_stale; /* WINESKIN: the OpenGL buffer is older than the current copy, see cb_uniforms_gl.c */
    /* WINESKIN: the command fence of the last draw whose shaders may store to the buffer object through the
     * NVIDIA fast path (nv_fastpath.c, view.c); 0 when there was none. The driver sees such a draw only read the
     * buffer: it orders no later transfer from the buffer after the draw's stores, and it may serve a read to the
     * CPU from a copy of the buffer that is older than them. A transfer on the GPU is ordered by a barrier, a read to
     * the CPU goes through a buffer the driver knows to be written (wined3d_context_gl_copy_bo_address()). */
    uint64_t nvfp_fence_id;
    /* WINESKIN: the buffer object's storage was used on the GPU, which makes its
     * GPU resource, before the fast path looked up its address (view.c,
     * nvfp_make_resident()). */
    bool nvfp_resident;
};

/* WINESKIN: a flag of wined3d_device_gl_create_bo(), see wined3d_buffer_gl_shares_bo(); no OpenGL storage flag. */
#define WINED3D_BO_GL_SHARED            0x80000000u
#define WINED3D_BO_GL_SHARED_MAX_SIZE   (4 * 1024 * 1024)

static inline struct wined3d_bo_gl *wined3d_bo_gl(struct wined3d_bo *bo)
{
    return CONTAINING_RECORD(bo, struct wined3d_bo_gl, b);
}

static inline GLuint wined3d_bo_gl_id(struct wined3d_bo *bo)
{
    return bo ? wined3d_bo_gl(bo)->id : 0;
}

union wined3d_gl_fence_object
{
    GLuint id;
    GLsync sync;
};

enum wined3d_fence_result
{
    WINED3D_FENCE_OK,
    WINED3D_FENCE_WAITING,
    WINED3D_FENCE_NOT_STARTED,
    WINED3D_FENCE_WRONG_THREAD,
    WINED3D_FENCE_ERROR,
};

struct wined3d_fence
{
    struct list entry;
    union wined3d_gl_fence_object object;
    struct wined3d_context_gl *context_gl;
};

HRESULT wined3d_fence_create(struct wined3d_device *device, struct wined3d_fence **fence);
void wined3d_fence_destroy(struct wined3d_fence *fence);
void wined3d_fence_issue(struct wined3d_fence *fence, struct wined3d_device *device);
enum wined3d_fence_result wined3d_fence_wait(const struct wined3d_fence *fence, struct wined3d_device *device);
enum wined3d_fence_result wined3d_fence_test(const struct wined3d_fence *fence,
        struct wined3d_device *device, uint32_t flags);

HRESULT wined3d_query_gl_create(struct wined3d_device *device, enum wined3d_query_type type, void *parent,
        const struct wined3d_parent_ops *parent_ops, struct wined3d_query **query);
void wined3d_query_gl_destroy_buffer_object(struct wined3d_context_gl *context_gl, struct wined3d_query *query);

struct wined3d_event_query
{
    struct wined3d_query query;

    struct wined3d_fence fence;
    BOOL signalled;
    /* WINESKIN: in wined3d_device.cl_batch_queries while the fence waits for the open OpenCL batch */
    struct list cl_batch_entry;
};

/* WINESKIN: a 32-bit word an occlusion query's draws at a forced sample count
 * add to through the NVIDIA fast path, its buffer texture and its GPU address
 * (view.c, wined3d_context_gl_prepare_nvfp_query()). */
struct wined3d_nvfp_query_counter
{
    GLuint bo, tex;
    UINT64 va;
};

struct wined3d_occlusion_query
{
    struct wined3d_query query;

    struct list entry;
    GLuint id;
    struct wined3d_context_gl *context_gl;
    uint64_t samples;
    BOOL started;
    BOOL overlapped; /* WINESKIN: see wined3d_context_gl.active_occlusion_query */
    /* WINESKIN: the query's counter (wined3d_context_gl_prepare_nvfp_query()),
     * and whether a draw since the query began added to it. */
    struct wined3d_nvfp_query_counter nvfp_counter;
    bool nvfp_has_counter, nvfp_counted;
    /* WINESKIN: OpenGL queries of the query's earlier parts, whose counts add
     * to id's, whether an application's draw went to id since it began, and
     * whether id is ended for a transfer
     * (wined3d_context_gl_suspend_occlusion_query()). */
    GLuint *parts;
    SIZE_T parts_size;
    unsigned int part_count;
    bool drawn, suspended;
};

struct wined3d_timestamp_query
{
    struct wined3d_query query;

    struct list entry;
    GLuint id;
    struct wined3d_context_gl *context_gl;
    uint64_t timestamp;
    uint64_t serial; /* WINESKIN: its point on the context's timeline (query.c) */
};

void wined3d_gl_timeline_destroy(struct wined3d_context_gl *context_gl); /* WINESKIN */
void wined3d_gl_timeline_begin_work(struct wined3d_context_gl *context_gl); /* WINESKIN */

union wined3d_gl_so_statistics_query
{
    GLuint id[2];
    struct
    {
        GLuint written;
        GLuint generated;
    } query;
};

struct wined3d_so_statistics_query
{
    struct wined3d_query query;

    struct list entry;
    union wined3d_gl_so_statistics_query u;
    struct wined3d_context_gl *context_gl;
    unsigned int stream_idx;
    struct wined3d_query_data_so_statistics statistics;
    BOOL started;
    BOOL overlapped; /* WINESKIN: see wined3d_context_gl.active_so_statistics_query */
};

union wined3d_gl_pipeline_statistics_query
{
    GLuint id[11];
    struct
    {
        GLuint vertices;
        GLuint primitives;
        GLuint vertex_shader;
        GLuint tess_control_shader;
        GLuint tess_eval_shader;
        GLuint geometry_shader;
        GLuint geometry_primitives;
        GLuint fragment_shader;
        GLuint compute_shader;
        GLuint clipping_input;
        GLuint clipping_output;
    } query;
};

/* WINESKIN: the counts OpenGL makes for a draw while pipeline statistics queries are emulated
 * (wined3d_pipeline_emu_draw_begin()); the queries active at the draw share it. */
struct wined3d_pipeline_emu_part
{
    struct list entry; /* in wined3d_context_gl.pipeline_emu_parts */
    struct wined3d_context_gl *context_gl;
    GLuint samples_query;
    GLuint primitives_query;
    unsigned int sample_count;
    uint32_t primitive_counts; /* WINED3D_PIPELINE_EMU_* */
    unsigned int refcount;
    BOOL done;
    UINT64 samples;
    UINT64 primitives;
};

#define WINED3D_PIPELINE_EMU_GS_PRIMITIVES  0x1u
#define WINED3D_PIPELINE_EMU_CLIPPING       0x2u
#define WINED3D_PIPELINE_EMU_DS_INVOCATIONS 0x4u

struct wined3d_pipeline_statistics_query
{
    struct wined3d_query query;

    struct list entry;
    union wined3d_gl_pipeline_statistics_query u;
    struct wined3d_context_gl *context_gl;
    struct wined3d_query_data_pipeline_statistics statistics;
    BOOL started;

    /* WINESKIN: see wined3d_pipeline_emu_draw_begin(). */
    struct list emu_entry; /* in wined3d_device_gl.pipeline_emu_queries while active */
    BOOL emu_active;
    struct wined3d_pipeline_emu_part **emu_parts;
    SIZE_T emu_parts_size;
    SIZE_T emu_part_count;
};

struct wined3d_gl_view
{
    GLenum target;
    GLuint name;

    /* WINESKIN: a structured buffer's view has a second buffer texture, of four 32-bit words a texel
     * (GL_RGBA32UI), on the storage "name" is attached to when that is whole texels: a shader whose
     * structure is whole texels reads it (wined3d_shader_resource_words4()), one fetch for up to four
     * words. */
    GLuint words4_name;

    /* WINESKIN: without ARB_texture_buffer_range, the buffer texture of a
     * view of part of a buffer is attached to "range_bo", which holds a copy
     * of that part of "range_source", made again when the view is bound after
     * the buffer object was written (wined3d_gl_view_load_buffer_range). */
    GLuint range_bo, range_source;
    unsigned int range_offset, range_size;
    uint32_t range_serial; /* the buffer object's content_serial of the copy */
    /* WINESKIN: set for a view of a format that is not a buffer texture
     * format: "range_bo" holds the viewed elements as RGBA32F
     * (buffer_convert_gl.c). */
    const struct wined3d_format_gl *range_convert;

    /* WINESKIN: without ARB_texture_view, a view its texture can't stand for
     * is a texture of its own, "name", kept in step with the texture
     * (view_copy_gl.c). */
    struct wined3d_gl_view_copy *copy;

    /* WINESKIN: "name" is the texture of a plane of a planar texture
     * (wined3d_texture_gl_get_plane()), which the texture owns: a view in a
     * plane's stored format is that texture. */
    bool plane_texture;
};

/* WINESKIN */
void wined3d_gl_view_load_buffer_range(struct wined3d_gl_view *view, const struct wined3d_bo *bo,
        bool force, struct wined3d_context_gl *context_gl);

/* WINESKIN: texture_copy_gl.c */
enum wined3d_gl_texel_type
{
    WINED3D_GL_TEXEL_FLOAT,     /* float texels of other sizes; copied by value only */
    WINED3D_GL_TEXEL_FLOAT16,
    WINED3D_GL_TEXEL_FLOAT32,
    WINED3D_GL_TEXEL_UNORM,
    WINED3D_GL_TEXEL_SNORM,
    WINED3D_GL_TEXEL_UINT,
    WINED3D_GL_TEXEL_SINT,
    WINED3D_GL_TEXEL_DEPTH,
};

struct wined3d_gl_texel_format
{
    enum wined3d_gl_texel_type type;
    uint8_t bits[4];
    /* The stored values are sRGB encoded: a copy to a format without it decodes them. */
    bool srgb;
};

/* One image of a texture: a level of a layer, cube face or 3D slice.
 * "texture_gl" is set for a wined3d texture's own OpenGL texture. */
/* WINESKIN: an image of a texture for wined3d_context_gl_copy_texels() and the like; "level" of a
 * multisample source is the sample the copy reads. */
struct wined3d_gl_copy_image
{
    GLuint name;
    GLenum target;
    unsigned int level, layer;
    struct wined3d_texture_gl *texture_gl;
};

void wined3d_gl_texel_format_from_format(struct wined3d_gl_texel_format *texel, const struct wined3d_format *format);
void wined3d_gl_texel_format_from_internal(struct wined3d_gl_texel_format *texel, GLenum internal);
DWORD wined3d_texture_gl_blit_depth(struct wined3d_context_gl *context_gl,
        struct wined3d_texture *src_texture, unsigned int src_sub_resource_idx, const RECT *src_rect,
        struct wined3d_texture *dst_texture, unsigned int dst_sub_resource_idx, DWORD dst_location,
        const RECT *dst_rect);
bool wined3d_context_gl_copy_texels(struct wined3d_context_gl *context_gl,
        const struct wined3d_gl_copy_image *src, const struct wined3d_gl_texel_format *src_format,
        const struct wined3d_gl_copy_image *dst, const struct wined3d_gl_texel_format *dst_format,
        unsigned int width, unsigned int height, bool reinterpret);
GLuint wined3d_context_gl_get_exchange_texture(struct wined3d_context_gl *context_gl);
void wined3d_context_gl_blit_texels(struct wined3d_context_gl *context_gl,
        const struct wined3d_gl_copy_image *src, unsigned int src_x, unsigned int src_y,
        const struct wined3d_gl_copy_image *dst, unsigned int dst_x, unsigned int dst_y,
        unsigned int width, unsigned int height);
void wined3d_context_gl_read_texels(struct wined3d_context_gl *context_gl, const struct wined3d_gl_copy_image *src,
        unsigned int width, unsigned int height, GLenum format, GLenum type, void *data);
bool wined3d_context_gl_copy_stencil(struct wined3d_context_gl *context_gl, const struct wined3d_gl_copy_image *src,
        const struct wined3d_gl_copy_image *dst, unsigned int width, unsigned int height, const uint8_t *mapping);
void wined3d_context_gl_prepare_generated_draw(struct wined3d_context_gl *context_gl);

/* WINESKIN: view_copy_gl.c */
bool wined3d_gl_view_needs_copy(const struct wined3d_gl_info *gl_info, const struct wined3d_texture_gl *texture_gl,
        const struct wined3d_view_desc *desc, const struct wined3d_format *view_format, GLenum view_target);
void wined3d_gl_view_create_copy(struct wined3d_gl_view *view, struct wined3d_texture_gl *texture_gl,
        const struct wined3d_view_desc *desc, const struct wined3d_format *view_format, GLenum view_target);
void wined3d_gl_view_create_plane_copy(struct wined3d_gl_view *view, struct wined3d_texture_gl *texture_gl,
        unsigned int plane_idx, const struct wined3d_format *view_format);
void wined3d_gl_view_destroy_copy(const struct wined3d_gl_view *view);
void wined3d_gl_view_load_copy(const struct wined3d_gl_view *view, struct wined3d_context_gl *context_gl);
bool wined3d_gl_view_copy_holds_stencil(const struct wined3d_gl_view *view);
void wined3d_gl_view_copy_set_mapping(const struct wined3d_gl_view *view, const uint8_t *mapping);
void wined3d_gl_view_copy_generate_mipmap(const struct wined3d_gl_view *view, struct wined3d_context_gl *context_gl);
void wined3d_gl_view_copy_set_current(const struct wined3d_gl_view *view);
struct wined3d_unordered_access_view_gl;
void wined3d_unordered_access_view_gl_load_copy(struct wined3d_unordered_access_view_gl *view_gl,
        struct wined3d_context_gl *context_gl);

struct wined3d_rendertarget_info
{
    struct wined3d_gl_view gl_view;
    struct wined3d_resource *resource;
    unsigned int sub_resource_idx;
    unsigned int layer_count;
    unsigned int depth_slice; /* WINESKIN: the first depth slice of a view of a 3D texture */
};

struct wined3d_command_fence_gl
{
    uint64_t id;
    struct wined3d_fence *fence;
};

#define MAX_GL_FRAGMENT_SAMPLERS 32

struct wined3d_fbo_resource
{
    GLuint object;
    GLenum target;
    GLuint level, layer;
};

#define WINED3D_FBO_ENTRY_FLAG_ATTACHED      0x1
#define WINED3D_FBO_ENTRY_FLAG_DEPTH         0x2
#define WINED3D_FBO_ENTRY_FLAG_STENCIL       0x4

struct fbo_entry
{
    struct list entry;
    struct list hash_entry; /* WINESKIN: see WINED3D_FBO_HASH_SIZE */
    uint32_t flags;
    uint32_t rt_mask;
    GLuint id;
    struct wined3d_fbo_entry_key
    {
        uint32_t rb_namespace;
        struct wined3d_fbo_resource objects[WINED3D_MAX_RENDER_TARGETS + 1];
    } key;
};

struct wined3d_context_gl
{
    struct wined3d_context c;

    const struct wined3d_gl_info *gl_info;

    DWORD tid; /* Thread ID which owns this context at the moment. */

    uint32_t dc_is_private : 1;
    uint32_t dc_has_format : 1; /* Only meaningful for private DCs. */
    uint32_t fog_enabled : 1;
    uint32_t rebind_fbo : 1;
    uint32_t needs_set : 1;
    uint32_t internal_format_set : 1;
    uint32_t valid : 1;
    uint32_t padding : 25;

    uint32_t default_attrib_value_set;
    /* WINESKIN: locations whose disabled array still points into a buffer
     * (wined3d_context_gl_drop_stale_attrib_pointers()). */
    uint32_t stale_attrib_pointers;
    /* WINESKIN: stream output without transform feedback (so_emu_gl.c). */
    GLuint so_emu_fbo, so_emu_renderbuffer;
    unsigned int so_emu_height, so_emu_written;

    GLenum tracking_parm; /* Which source is tracking current colour. */
    GLenum untracked_materials[2];
    SIZE blit_size;
    unsigned int active_texture;

    GLenum *texture_type;

    /* The WGL context. */
    unsigned int level;
    HGLRC restore_ctx;
    HDC restore_dc;
    HGLRC gl_ctx;
    HDC dc;
    int pixel_format;
    HWND window;
    GLint aux_buffers;

    /* FBOs. */
    unsigned int fbo_entry_count;
    struct list fbo_list;
    struct list fbo_destroy_list;
    struct list fbo_hash[256]; /* WINESKIN: see WINED3D_FBO_HASH_SIZE */
    struct fbo_entry *current_fbo;
    GLuint fbo_read_binding;
    GLuint fbo_draw_binding;
    /* WINESKIN: the framebuffer objects of texture_copy_gl.c, see copy_get_fbo() */
    GLuint copy_fbos[2];
    /* WINESKIN: the pixel buffer a texture upload from client memory goes through
     * (wined3d_texture_gl_upload_data()) */
    GLuint upload_pbo;
    GLuint upload_staging; /* WINESKIN: see wined3d_context_gl_buffer_sub_data() */
    /* WINESKIN: texture_pool_gl.c: the pixel and the vertex shader's sampler map entries that read texture
     * copies with the bindings applied last, wined3d_texture_pool_generation then, and whether the shaders'
     * uniforms for them are to be loaded. */
    uint32_t ps_pool_mask, vs_pool_mask, pool_generation;
    /* WINESKIN: the vertex and pixel shader variants' lengths of the uniform arrays of dynamically indexed
     * constant buffers, by shader type (wined3d_shader_cb_dynamic_lengths()). */
    uint16_t cb_dynamic[WINED3D_SHADER_TYPE_GRAPHICS_COUNT][WINED3D_MAX_CBS + 1];
    unsigned int program_draw_serial; /* WINESKIN: see shader_glsl_count_program_draw() */
    /* WINESKIN: what wined3d_context_gl_bind_shader_resources() bound on each texture unit: the view's
     * texture, or with "pool" its copy, which the pool generation then names (texture_pool_gl.c) */
    struct wined3d_unit_binding
    {
        const struct wined3d_shader_resource_view *view;
        const struct wined3d_sampler *sampler;
        unsigned int view_serial, sampler_serial, unit_serial, param_serial, pool_generation;
        bool words4, pool;
    } unit_bindings[96];
    bool pool_dirty;
    /* WINESKIN: whether the pixel shader variant applied last tests alpha for coverage (struct
     * ps_compile_args). */
    bool ps_coverage_test;
    unsigned int forced_samples; /* WINESKIN: see wined3d_state_forced_samples(). */
    /* WINESKIN: the pixel shader's stores are its colour output (wined3d_state_uses_uav_store), and the
     * layer of the view they are drawn into. */
    bool ps_uav_store;
    unsigned int uav_store_layer;
    /* WINESKIN: a draw whose pixel shader, or another stage's shader, writes
     * an unordered access view through the NVIDIA fast path (nv_fastpath.c)
     * with no render target or depth buffer bound still needs a colour
     * attachment for the draw to run. "nvfp_dummy_rt" is a throwaway GL colour
     * texture, sized to cover the viewport, attached only to make such a draw's
     * framebuffer complete; the fragment shader's outputs to it are discarded
     * (the stores go to memory through the assembler hook). "ps_nvfp_dummy_rt"
     * is set while the current draw uses it. */
    GLuint nvfp_dummy_rt;
    unsigned int nvfp_dummy_rt_width, nvfp_dummy_rt_height;
    bool ps_nvfp_dummy_rt;
    /* WINESKIN: the current draw writes no colour, and has a draw buffer so that its pixel shader runs
     * (wined3d_ps_needs_nvfp_masked_rt()). */
    bool ps_nvfp_masked_rt;
    /* WINESKIN: each stage's shader's texture views whose bound view gets a
     * linear shadow (ps_compile_args.nvfp_shadow_mask,
     * vs_compile_args.nvfp_shadow_mask, ds_compile_args.nvfp_shadow_mask,
     * gs_compile_args.nvfp_shadow_mask, and the hull shader's variant,
     * find_glsl_hull_shader()), and the view slots whose shadows the draw's
     * translated program writes, to be written back after the draw
     * (wined3d_context_gl_sync_nvfp_texture_uavs). */
    uint64_t ps_nvfp_shadow_mask, vs_nvfp_shadow_mask, nvfp_shadow_draw_mask;
    uint64_t hs_nvfp_shadow_mask, ds_nvfp_shadow_mask, gs_nvfp_shadow_mask;
    /* WINESKIN: per-layer replay for layered colour targets at nonzero mips. */
    bool layered_mip_mode, layered_mip_pass;
    unsigned int layered_mip_layer;
    /* WINESKIN: each unordered access view's base: address low word, high
     * word, size and layout (wined3d_glsl_set_nvfp_base), resolved while the
     * view is bound, or for a texture view's shadow after the draw's program
     * is chosen, and uploaded to that program's nvfp_base[]
     * (wined3d_glsl_upload_nvfp_bases). An unresolved view has size zero,
     * outside which nothing is accessed. Entries
     * MAX_UNORDERED_ACCESS_VIEWS + i hold view i's counter buffer the same
     * way, for the program's nvfp_ctr[]. Bit i of nvfp_base_set[k] is set
     * for entry k * MAX_UNORDERED_ACCESS_VIEWS + i while it may hold other
     * than zero (wined3d_glsl_clear_nvfp_bases). */
    GLuint nvfp_base[2 * MAX_UNORDERED_ACCESS_VIEWS][4];
    uint64_t nvfp_base_set[2];
    /* WINESKIN: the pixel stage's uniform block slots that hold the buffer of a view instead of a constant
     * buffer, and those of the current draw (wined3d_nvfp_anchor_slot()). */
    uint32_t nvfp_anchor_slots, nvfp_anchor_draw;
    /* WINESKIN: buffer textures, one per view slot, over the counter buffer of
     * the view bound there, which a translated shader's carrier reads so the
     * counter is resident for its draws (shader_glsl_nvfp_translate). */
    GLuint nvfp_counter_tex[MAX_UNORDERED_ACCESS_VIEWS];
    /* WINESKIN: a small buffer the NVIDIA fast path copies a buffer object's
     * words into, so the driver makes the object's GPU resource (view.c,
     * nvfp_make_resident()). */
    GLuint nvfp_scratch_bo;
    /* WINESKIN: the draw counts its covered samples for the active occlusion
     * query through the NVIDIA fast path (ps_compile_args.nvfp_query); the
     * counters of freed queries kept for the next ones; a buffer of zeros the
     * counters are cleared from and one they are read back through. */
    bool nvfp_query;
    struct wined3d_nvfp_query_counter *nvfp_query_free;
    SIZE_T nvfp_query_free_size;
    unsigned int nvfp_query_free_count;
    GLuint nvfp_query_zero_bo, nvfp_query_read_bo;
    /* WINESKIN: the merged buffer texture (wined3d_context_gl_bind_merged_buffer()): a GL buffer of "size" bytes,
     * the GL_R32UI buffer texture on it, and what each member was copied from. */
    struct
    {
        GLuint bo, texture;
        unsigned int size;
        struct
        {
            GLuint source;
            unsigned int offset, size, dst;
            uint32_t serial;
        } members[WINED3D_MAX_SAMPLER_ALIASES];
    } merged;
    /* WINESKIN: the draw's geometry shader has a function (ps_compile_args.primitive_id). */
    bool ps_gs_function;
    /* WINESKIN: a draw since the last barrier may have stored to memory through the NVIDIA fast path
     * (wined3d_context_gl_order_nvfp_draw()). */
    bool nvfp_barrier;
    /* WINESKIN: the draw's geometry shader clamps the depth bias (wined3d_state_depth_bias_gs()). */
    bool depth_bias_gs;
    /* WINESKIN: the draw's ps_compile_args.early_z (wined3d_context_gl_find_early_z()), and the sampler object
     * its depth texture is read with. */
    uint16_t ps_early_z;
    GLuint early_z_sampler;
    /* WINESKIN: the program selected for the draw didn't link (glsl_shader.c); the draw is skipped. */
    bool glsl_program_failed;
    /* the internal formats wined3d_texture_gl_blit_depth() has found its framebuffers complete with */
    GLint copy_blit_checked[5];
    struct wined3d_rendertarget_info blit_targets[WINED3D_MAX_RENDER_TARGETS];
    uint32_t draw_buffers_mask; /* Enabled draw buffers, 31 max. */

    /* Queries. */
    struct list occlusion_queries;
    /* WINESKIN: the query OpenGL counts samples passed for, and the one it counts each stream's stream
     * output statistics for: OpenGL has one active query of a kind (and stream), where Direct3D's may
     * overlap. A query begun while another of its kind is active has no OpenGL query and completes
     * at once (see query.c). */
    struct wined3d_occlusion_query *active_occlusion_query;
    struct wined3d_so_statistics_query *active_so_statistics_query[WINED3D_MAX_STREAM_OUTPUT_BUFFERS];
    struct list fences;
    struct list timestamp_queries;
    struct list so_statistics_queries;
    struct list pipeline_statistics_queries;
    struct list pipeline_emu_parts; /* WINESKIN: struct wined3d_pipeline_emu_part */

    GLuint *free_occlusion_queries;
    SIZE_T free_occlusion_query_size;
    unsigned int free_occlusion_query_count;

    union wined3d_gl_fence_object *free_fences;
    SIZE_T free_fence_size;
    unsigned int free_fence_count;

    GLuint *free_timestamp_queries;
    SIZE_T free_timestamp_query_size;
    unsigned int free_timestamp_query_count;
    struct wined3d_gl_timeline *timeline; /* WINESKIN: see wined3d_gl_timeline_issue() in query.c */
    bool timeline_running; /* WINESKIN: a timeline query times the work since the latest point (query.c) */

    union wined3d_gl_so_statistics_query *free_so_statistics_queries;
    SIZE_T free_so_statistics_query_size;
    unsigned int free_so_statistics_query_count;

    union wined3d_gl_pipeline_statistics_query *free_pipeline_statistics_queries;
    SIZE_T free_pipeline_statistics_query_size;
    unsigned int free_pipeline_statistics_query_count;

    GLuint blit_vbo;
    GLuint dummy_array_vbo; /* WINESKIN: see wined3d_context_gl_draw_primitive_arrays() */
    unsigned int restart_index_size; /* WINESKIN: see wined3d_context_gl_set_restart_index() */

    unsigned int tex_unit_map[WINED3D_MAX_COMBINED_SAMPLERS];
    unsigned int rev_tex_unit_map[MAX_GL_FRAGMENT_SAMPLERS + WINED3D_MAX_VERTEX_SAMPLERS];

    /* Extension emulation. */
    GLint gl_fog_source;
    GLfloat fog_coord_value;
    GLfloat colour[4], fog_start, fog_end, fog_colour[4];

    GLuint dummy_arbfp_prog;

    struct
    {
        struct wined3d_command_fence_gl *fences;
        SIZE_T fences_size;
        SIZE_T fence_count;
    } submitted;
};

static inline struct wined3d_context_gl *wined3d_context_gl(struct wined3d_context *context)
{
    return CONTAINING_RECORD(context, struct wined3d_context_gl, c);
}

/* WINESKIN: called before a draw, dispatch or clear: the GPU work a timestamp's timeline times (query.c). */
static inline void wined3d_context_gl_timeline_work(struct wined3d_context_gl *context_gl)
{
    if (context_gl->timeline && !context_gl->timeline_running)
        wined3d_gl_timeline_begin_work(context_gl);
}

static inline const struct wined3d_context_gl *wined3d_context_gl_const(const struct wined3d_context *context)
{
    return CONTAINING_RECORD(context, struct wined3d_context_gl, c);
}

HGLRC context_create_wgl_attribs(const struct wined3d_gl_info *gl_info, HDC hdc, HGLRC share_ctx);
DWORD context_get_tls_idx(void);
void context_gl_apply_texture_draw_state(struct wined3d_context_gl *context_gl,
        struct wined3d_texture *texture, unsigned int sub_resource_idx, unsigned int location);
void context_gl_resource_released(struct wined3d_device *device, GLuint name, BOOL rb_namespace);

struct wined3d_context *wined3d_context_gl_acquire(const struct wined3d_device *device,
        struct wined3d_texture *texture, unsigned int sub_resource_idx);
void wined3d_context_gl_unbind_buffer_textures(struct wined3d_context_gl *context_gl); /* WINESKIN */
void wined3d_context_gl_active_texture(struct wined3d_context_gl *context_gl,
        const struct wined3d_gl_info *gl_info, unsigned int unit);
void wined3d_context_gl_alloc_fence(struct wined3d_context_gl *context_gl, struct wined3d_fence *fence);
void wined3d_context_gl_alloc_occlusion_query(struct wined3d_context_gl *context_gl,
        struct wined3d_occlusion_query *query);
void wined3d_context_gl_alloc_pipeline_statistics_query(struct wined3d_context_gl *context_gl,
        struct wined3d_pipeline_statistics_query *query);
void wined3d_context_gl_alloc_so_statistics_query(struct wined3d_context_gl *context_gl,
        struct wined3d_so_statistics_query *query);
void wined3d_context_gl_alloc_timestamp_query(struct wined3d_context_gl *context_gl,
        struct wined3d_timestamp_query *query);
void wined3d_context_gl_unshare_bo(struct wined3d_context_gl *context_gl, struct wined3d_bo_gl *bo); /* WINESKIN */
GLuint wined3d_context_gl_allocate_vram_chunk_buffer(struct wined3d_context_gl *context_gl,
        unsigned int pool, size_t size);
void wined3d_context_gl_apply_blit_state(struct wined3d_context_gl *context_gl, const struct wined3d_device *device);
BOOL wined3d_context_gl_apply_clear_state(struct wined3d_context_gl *context_gl, const struct wined3d_state *state,
        unsigned int rt_count, const struct wined3d_fb_state *fb);
void wined3d_context_gl_apply_fbo_state_explicit(struct wined3d_context_gl *context_gl, GLenum target,
        struct wined3d_resource *rt, unsigned int rt_sub_resource_idx,
        struct wined3d_resource *ds, unsigned int ds_sub_resource_idx, uint32_t location);
void wined3d_context_gl_bind_bo(struct wined3d_context_gl *context_gl, GLenum binding, GLuint name);
void wined3d_context_gl_bind_dummy_textures(const struct wined3d_context_gl *context_gl);
void wined3d_context_gl_bind_texture(struct wined3d_context_gl *context_gl, GLenum target, GLuint name);
void wined3d_context_gl_check_fbo_status(const struct wined3d_context_gl *context_gl, GLenum target);
/* WINESKIN: the size of a piece of a larger upload, and of the uploads that go through a staging buffer; see
 * wined3d_context_gl_buffer_sub_data() */
#define WINED3D_GL_UPLOAD_PIECE 0x2000
#define WINED3D_GL_UPLOAD_STAGING 0x10000
void wined3d_context_gl_buffer_sub_data(struct wined3d_context_gl *context_gl, GLenum target, GLintptr offset,
        GLsizeiptr size, const void *data);
void wined3d_context_gl_copy_bo_address(struct wined3d_context_gl *context_gl,
        const struct wined3d_bo_address *dst, const struct wined3d_bo_address *src,
        unsigned int range_count, const struct wined3d_range *ranges, uint32_t map_flags);
void wined3d_context_gl_destroy(struct wined3d_context_gl *context_gl);
void wined3d_context_gl_destroy_bo(struct wined3d_context_gl *context_gl, struct wined3d_bo_gl *bo);
void wined3d_context_gl_draw_shaded_quad(struct wined3d_context_gl *context_gl, struct wined3d_texture_gl *texture_gl,
        unsigned int sub_resource_idx, const RECT *src_rect, const RECT *dst_rect,
        enum wined3d_texture_filter_type filter);
void wined3d_context_gl_enable_clip_distances(struct wined3d_context_gl *context_gl, uint32_t mask);
void wined3d_context_gl_end_transform_feedback(struct wined3d_context_gl *context_gl);
/* WINESKIN: so_emu_gl.c. */
struct wined3d_so_emu_draw
{
    bool active, skip;
    struct wined3d_buffer *buffer;
    unsigned int offset, total;
    GLuint program;
    uint32_t clip_distance_mask;
};
bool wined3d_context_gl_so_emu_begin(struct wined3d_context_gl *context_gl, const struct wined3d_state *state,
        const struct wined3d_draw_parameters *parameters, struct wined3d_so_emu_draw *draw);
void wined3d_context_gl_so_emu_end(struct wined3d_context_gl *context_gl, const struct wined3d_state *state,
        const struct wined3d_so_emu_draw *draw);
void wined3d_context_gl_so_emu_reset(struct wined3d_context_gl *context_gl);
void wined3d_context_gl_so_emu_cleanup(struct wined3d_context_gl *context_gl);
/* WINESKIN: start instances without ARB_base_instance (base_instance_gl.c). */
void wined3d_context_gl_offset_instanced_arrays(struct wined3d_context_gl *context_gl,
        const struct wined3d_state *state, unsigned int start_instance);
unsigned int wined3d_context_gl_indirect_start_instance(struct wined3d_context_gl *context_gl,
        const struct wined3d_indirect_draw_parameters *parameters, bool indexed, uint32_t *args);
GLuint wined3d_so_emu_build_program(const struct wined3d_context_gl *context_gl, GLuint vs_id,
        const struct wined3d_shader *vshader, const struct wined3d_shader *gshader,
        enum wined3d_primitive_type primitive_type, unsigned int *components, GLint *scale_location);
GLuint wined3d_glsl_so_emu_program(struct wined3d_context_gl *context_gl, const struct wined3d_state *state,
        unsigned int *components, GLint *scale_location);
GLuint wined3d_glsl_so_emu_restore_program(struct wined3d_context_gl *context_gl);
/* WINESKIN: see glsl_shader.c. */
void wined3d_glsl_make_shader_room(struct wined3d_context_gl *context_gl);
void wined3d_context_gl_flush_bo_address(struct wined3d_context_gl *context_gl,
        const struct wined3d_const_bo_address *data, size_t size);
void wined3d_context_gl_free_fence(struct wined3d_fence *fence);
void wined3d_context_gl_free_occlusion_query(struct wined3d_occlusion_query *query);
void wined3d_context_gl_release_occlusion_query_parts(struct wined3d_context_gl *context_gl,
        struct wined3d_occlusion_query *query); /* WINESKIN */
struct wined3d_occlusion_query *wined3d_context_gl_suspend_occlusion_query(
        struct wined3d_context_gl *context_gl); /* WINESKIN */
void wined3d_context_gl_resume_occlusion_query(struct wined3d_context_gl *context_gl,
        struct wined3d_occlusion_query *query); /* WINESKIN */
void wined3d_context_gl_free_pipeline_statistics_query(struct wined3d_pipeline_statistics_query *query);
void wined3d_context_gl_free_so_statistics_query(struct wined3d_so_statistics_query *query);
void wined3d_context_gl_free_timestamp_query(struct wined3d_timestamp_query *query);
struct wined3d_context_gl *wined3d_context_gl_get_current(void);
GLenum wined3d_context_gl_get_offscreen_gl_buffer(const struct wined3d_context_gl *context_gl);
const unsigned int *wined3d_context_gl_get_tex_unit_mapping(const struct wined3d_context_gl *context_gl,
        const struct wined3d_shader_version *shader_version, unsigned int *base, unsigned int *count);
HRESULT wined3d_context_gl_init(struct wined3d_context_gl *context_gl, struct wined3d_swapchain_gl *swapchain_gl);
void *wined3d_context_gl_map_bo_address(struct wined3d_context_gl *context_gl,
        const struct wined3d_bo_address *data, size_t size, uint32_t flags);
struct wined3d_context_gl *wined3d_context_gl_reacquire(struct wined3d_context_gl *context_gl);
void wined3d_context_gl_release(struct wined3d_context_gl *context_gl);
BOOL wined3d_context_gl_set_current(struct wined3d_context_gl *context_gl);
void wined3d_context_gl_submit_command_fence(struct wined3d_context_gl *context_gl);
void wined3d_context_gl_issue_command_fence(struct wined3d_context_gl *context_gl); /* WINESKIN */
void wined3d_context_gl_texture_update(struct wined3d_context_gl *context_gl,
        const struct wined3d_texture_gl *texture_gl);
void wined3d_context_gl_unmap_bo_address(struct wined3d_context_gl *context_gl, const struct wined3d_bo_address *data,
        unsigned int range_count, const struct wined3d_range *ranges);
void wined3d_context_gl_update_stream_sources(struct wined3d_context_gl *context_gl, const struct wined3d_state *state);
void wined3d_context_gl_wait_command_fence(struct wined3d_context_gl *context_gl, uint64_t id);

void wined3d_fbo_blitter_create(struct wined3d_blitter **next, const struct wined3d_gl_info *gl_info);
void wined3d_ffp_blitter_create(struct wined3d_blitter **next, const struct wined3d_gl_info *gl_info);
struct wined3d_blitter *wined3d_glsl_blitter_create(struct wined3d_blitter **next, const struct wined3d_device *device);
void wined3d_raw_blitter_create(struct wined3d_blitter **next, const struct wined3d_gl_info *gl_info);

struct wined3d_caps_gl_ctx
{
    HDC dc;
    HWND wnd;
    HGLRC gl_ctx;
    HDC restore_dc;
    HGLRC restore_gl_ctx;

    const struct wined3d_gl_info *gl_info;
    GLuint test_vbo;
    GLuint test_program_id;

    const struct wined3d_gpu_description *gpu_description;
    UINT64 vram_bytes;
};

BOOL wined3d_caps_gl_ctx_test_viewport_subpixel_bits(struct wined3d_caps_gl_ctx *ctx);
bool wined3d_caps_gl_ctx_test_filling_convention(struct wined3d_caps_gl_ctx *ctx, float offset);

struct wined3d_adapter_gl
{
    struct wined3d_adapter a;

    struct wined3d_gl_info gl_info;

    /* Indexed by the WGL pixel format index minus 1. */
    struct wined3d_pixel_format *pixel_formats;
    unsigned int pixel_format_count;
};

static inline struct wined3d_adapter_gl *wined3d_adapter_gl(struct wined3d_adapter *adapter)
{
    return CONTAINING_RECORD(adapter, struct wined3d_adapter_gl, a);
}

static inline const struct wined3d_adapter_gl *wined3d_adapter_gl_const(const struct wined3d_adapter *adapter)
{
    return CONTAINING_RECORD(adapter, struct wined3d_adapter_gl, a);
}

BOOL wined3d_adapter_gl_init_format_info(struct wined3d_adapter *adapter, struct wined3d_caps_gl_ctx *ctx);

struct wined3d_allocator_chunk_gl
{
    struct wined3d_allocator_chunk c;
    unsigned int memory_type;
    GLuint gl_buffer;
};

static inline struct wined3d_allocator_chunk_gl *wined3d_allocator_chunk_gl(struct wined3d_allocator_chunk *chunk)
{
    return CONTAINING_RECORD(chunk, struct wined3d_allocator_chunk_gl, c);
}

struct wined3d_dummy_textures
{
    GLuint tex_1d;
    GLuint tex_2d;
    GLuint tex_rect;
    GLuint tex_3d;
    GLuint tex_cube;
    GLuint tex_cube_array;
    GLuint tex_1d_array;
    GLuint tex_2d_array;
    GLuint tex_buffer;
    GLuint tex_buffer_storage; /* WINESKIN: the buffer behind tex_buffer. */
    GLuint tex_2d_ms;
    GLuint tex_2d_ms_array;
};

struct wined3d_device_gl
{
    struct wined3d_device d;

    /* WINESKIN: texture names made ahead, see wined3d_context_gl_gen_texture() */
    GLuint texture_names[64];
    unsigned int texture_name_count;

    /* Textures for when no other textures are bound. */
    struct wined3d_dummy_textures dummy_textures;

    CRITICAL_SECTION allocator_cs;
    struct wined3d_allocator allocator;
    uint64_t completed_fence_id;
    uint64_t current_fence_id;
    uint64_t retired_bo_size;

    struct wined3d_retired_block_gl
    {
        struct wined3d_allocator_block *block;
        uint64_t fence_id;
    } *retired_blocks;
    SIZE_T retired_blocks_size;
    SIZE_T retired_block_count;

    HWND backup_wnd;
    HDC backup_dc;

    struct wined3d_bo_pool_gl *bo_pool; /* WINESKIN: see bo_pool_gl.c */
    /* WINESKIN: see wined3d_device_gl_keep_buffer_texture() */
    struct wined3d_spare_buffer_texture
    {
        GLuint name, range_bo;
        unsigned int range_size;
    } *spare_buffer_textures;
    SIZE_T spare_buffer_textures_size, spare_buffer_texture_count;
    struct wined3d_gl_copy_state *copy_state; /* WINESKIN: see texture_copy_gl.c */
    struct wined3d_gl_resolve_state *resolve_state; /* WINESKIN: see resolve_gl.c */
    struct wined3d_gl_buffer_convert_state *buffer_convert_state; /* WINESKIN: see buffer_convert_gl.c */

    /* WINESKIN: the active emulated pipeline statistics queries, see wined3d_pipeline_emu_draw_begin(). */
    struct list pipeline_emu_queries;
};

/* WINESKIN: cb_uniforms_gl.c */
struct wined3d_cb_uniform
{
    GLint location;
    uint8_t shader_type, idx;
    uint16_t count; /* vectors declared */
    bool loaded;
    /* What was loaded: the buffer object, its serials, the range. */
    const struct wined3d_bo *bo;
    uint32_t cl_serial, content_serial, mirror_serial;
    unsigned int offset, size;
    uint32_t *values; /* the "count" vectors the program holds, see cb_uniform_upload() */
};

struct wined3d_cb_uniforms
{
    unsigned int count;
    struct wined3d_cb_uniform *uniforms;
};

bool wined3d_shader_cb_is_uniform(const struct wined3d_gl_info *gl_info,
        const struct wined3d_shader_reg_maps *reg_maps, unsigned int idx);
void wined3d_shader_cb_dynamic_lengths(const struct wined3d_gl_info *gl_info, const struct wined3d_shader *shader,
        const struct wined3d_state *state, enum wined3d_shader_type type, uint16_t *lengths);
void wined3d_cb_uniforms_init(struct wined3d_cb_uniforms *u, const struct wined3d_gl_info *gl_info,
        GLuint program, const struct wined3d_shader * const *shaders, const uint16_t (*dynamic)[WINED3D_MAX_CBS + 1]);
bool wined3d_cb_uniforms_load(struct wined3d_cb_uniforms *u, struct wined3d_context_gl *context_gl,
        GLuint program, const struct wined3d_state *state);
void wined3d_cb_uniforms_cleanup(struct wined3d_cb_uniforms *u);

/* WINESKIN: sampler_pair_gl.c */
struct wined3d_sampler_gl *wined3d_sampler_gl_pair(struct wined3d_sampler_gl *sampler_gl, GLuint name,
        bool integer, const struct wined3d_context_gl *context_gl);
void wined3d_sampler_gl_unpair(const struct wined3d_sampler_gl *sampler_gl);
void wined3d_sampler_gl_unpair_device(const struct wined3d_device *device);
void wined3d_bo_gl_mirror_create(struct wined3d_bo_gl *bo_gl);
void wined3d_bo_mirror_map(struct wined3d_bo *bo, uint32_t old_serial);
void wined3d_bo_gl_mirror_unmap(struct wined3d_bo_gl *bo_gl, const struct wined3d_bo_address *data,
        unsigned int range_count, const struct wined3d_range *ranges);
void wined3d_bo_mirror_move(struct wined3d_bo *dst, struct wined3d_bo *src);
void wined3d_bo_gl_mirror_copy(struct wined3d_bo_gl *dst, uint32_t old_serial, size_t dst_offset,
        const struct wined3d_bo_gl *src, size_t src_offset, unsigned int range_count, const struct wined3d_range *ranges);
bool wined3d_bo_gl_mirror_write(struct wined3d_bo_gl *bo_gl, uint32_t old_serial, size_t offset, const void *data,
        unsigned int range_count, const struct wined3d_range *ranges);
void wined3d_bo_gl_update_stale(struct wined3d_context_gl *context_gl, struct wined3d_bo_gl *bo_gl);
GLuint wined3d_context_gl_begin_bo_read(struct wined3d_context_gl *context_gl, struct wined3d_bo_gl *bo,
        unsigned int offset, unsigned int size);
void wined3d_context_gl_end_bo_read(struct wined3d_context_gl *context_gl, GLuint id, unsigned int size, void *data);
void wined3d_cb_uniforms_update_blocks(const struct wined3d_cb_uniforms *u, struct wined3d_context_gl *context_gl,
        const struct wined3d_state *state);

/* WINESKIN: gl_filter.c */
void wined3d_gl_filter_install(struct wined3d_gl_info *gl_info);
void wined3d_gl_memstat_install(struct wined3d_gl_info *gl_info); /* WINESKIN */
struct gl_filter;
const struct gl_filter *wined3d_gl_filter_current(void);
unsigned int wined3d_gl_filter_unit_serial(const struct gl_filter *filter, unsigned int unit);
unsigned int wined3d_gl_filter_texture_param_serial(void);
void wined3d_gl_filter_add_context(HGLRC rc);
void wined3d_gl_filter_remove_context(HGLRC rc);

/* WINESKIN: bo_pool_gl.c */
GLuint wined3d_device_gl_take_pooled_bo(struct wined3d_device_gl *device_gl,
        GLsizeiptr size, GLenum usage, bool coherent);
bool wined3d_context_gl_pool_bo(struct wined3d_context_gl *context_gl, const struct wined3d_bo_gl *bo);
void wined3d_device_gl_destroy_bo_pool(struct wined3d_device_gl *device_gl, struct wined3d_context_gl *context_gl);
bool wined3d_device_gl_keep_buffer_texture(struct wined3d_device_gl *device_gl,
        const struct wined3d_gl_view *view); /* WINESKIN: view.c */
void wined3d_device_gl_destroy_spare_buffer_textures(struct wined3d_device_gl *device_gl,
        struct wined3d_context_gl *context_gl); /* WINESKIN: view.c */
/* WINESKIN: texture_copy_gl.c */
void wined3d_device_gl_destroy_copy_state(struct wined3d_device_gl *device_gl, struct wined3d_context_gl *context_gl);
/* WINESKIN: resolve_gl.c */
bool wined3d_context_gl_resolve_srgb(struct wined3d_context_gl *context_gl, struct wined3d_texture_gl *texture_gl,
        bool srgb, unsigned int layer, const RECT *src_rect, const RECT *dst_rect);
void wined3d_device_gl_destroy_resolve_state(struct wined3d_device_gl *device_gl, struct wined3d_context_gl *context_gl);
bool wined3d_gl_sampler_srgb_decode_works(const struct wined3d_gl_info *gl_info);
bool wined3d_gl_vertex_id_has_base_vertex(const struct wined3d_gl_info *gl_info); /* WINESKIN */
/* WINESKIN: buffer_convert_gl.c */
struct wined3d_format_gl;
bool wined3d_gl_buffer_view_format_convertible(const struct wined3d_gl_info *gl_info,
        const struct wined3d_format_gl *format_gl);
void wined3d_context_gl_convert_buffer_elements(struct wined3d_context_gl *context_gl,
        const struct wined3d_format_gl *format_gl, GLuint src, unsigned int offset, unsigned int count, GLuint dst);
void wined3d_device_gl_destroy_buffer_convert_state(struct wined3d_device_gl *device_gl,
        struct wined3d_context_gl *context_gl);

static inline struct wined3d_device_gl *wined3d_device_gl(struct wined3d_device *device)
{
    return CONTAINING_RECORD(device, struct wined3d_device_gl, d);
}

/* WINESKIN: pipeline statistics query emulation, see wined3d_pipeline_emu_draw_begin(). */
struct wined3d_pipeline_emu_part *wined3d_pipeline_emu_draw_begin(struct wined3d_context_gl *context_gl,
        const struct wined3d_state *state, const struct wined3d_draw_parameters *parameters);
void wined3d_pipeline_emu_draw_end(struct wined3d_context_gl *context_gl, struct wined3d_pipeline_emu_part *part);
void wined3d_pipeline_emu_dispatch(struct wined3d_device *device, const struct wined3d_state *state,
        const struct wined3d_dispatch_parameters *parameters);
void wined3d_context_gl_destroy_pipeline_emu_parts(struct wined3d_context_gl *context_gl);

static inline bool wined3d_pipeline_emu_active(struct wined3d_device *device)
{
    return !list_empty(&wined3d_device_gl(device)->pipeline_emu_queries);
}

static inline struct wined3d_device_gl *wined3d_device_gl_from_allocator(struct wined3d_allocator *allocator)
{
    return CONTAINING_RECORD(allocator, struct wined3d_device_gl, allocator);
}

static inline void wined3d_device_gl_allocator_lock(struct wined3d_device_gl *device_gl)
{
    EnterCriticalSection(&device_gl->allocator_cs);
}

static inline void wined3d_device_gl_allocator_unlock(struct wined3d_device_gl *device_gl)
{
    LeaveCriticalSection(&device_gl->allocator_cs);
}

static inline void wined3d_allocator_chunk_gl_lock(struct wined3d_allocator_chunk_gl *chunk_gl)
{
    wined3d_device_gl_allocator_lock(wined3d_device_gl_from_allocator(chunk_gl->c.allocator));
}

static inline void wined3d_allocator_chunk_gl_unlock(struct wined3d_allocator_chunk_gl *chunk_gl)
{
    wined3d_device_gl_allocator_unlock(wined3d_device_gl_from_allocator(chunk_gl->c.allocator));
}

bool wined3d_device_gl_create_bo(struct wined3d_device_gl *device_gl,
        struct wined3d_context_gl *context_gl, GLsizeiptr size, GLenum binding,
        GLenum usage, bool coherent, GLbitfield flags, struct wined3d_bo_gl *bo);
void wined3d_device_gl_create_primary_opengl_context_cs(void *object);
void wined3d_device_gl_delete_opengl_contexts_cs(void *object);
HDC wined3d_device_gl_get_backup_dc(struct wined3d_device_gl *device_gl);
GLbitfield wined3d_device_gl_get_memory_type_flags(unsigned int memory_type_idx);
GLenum wined3d_device_gl_get_memory_type_binding(unsigned int memory_type_idx);

GLbitfield wined3d_resource_gl_map_flags(const struct wined3d_bo_gl *bo, DWORD d3d_flags);
GLenum wined3d_resource_gl_legacy_map_flags(DWORD d3d_flags);
GLbitfield wined3d_resource_gl_storage_flags(const struct wined3d_resource *resource);

static inline void wined3d_context_gl_reference_bo(struct wined3d_context_gl *context_gl, struct wined3d_bo_gl *bo_gl)
{
    struct wined3d_device_gl *device_gl = wined3d_device_gl(context_gl->c.device);

    bo_gl->command_fence_id = device_gl->current_fence_id;
}

/* WINESKIN: see wined3d_bo_gl.nvfp_fence_id. */
static inline void wined3d_context_gl_reference_nvfp_bo(struct wined3d_context_gl *context_gl,
        struct wined3d_bo_gl *bo_gl)
{
    bo_gl->nvfp_fence_id = wined3d_device_gl(context_gl->c.device)->current_fence_id;
    context_gl->nvfp_barrier = true;
}

static inline void wined3d_context_gl_reference_buffer(struct wined3d_context_gl *context_gl,
        struct wined3d_buffer *buffer)
{
    if (buffer->buffer_object)
        wined3d_context_gl_reference_bo(context_gl, wined3d_bo_gl(buffer->buffer_object));
}

struct gl_texture
{
    struct wined3d_sampler_desc sampler_desc;
    GLuint name;
    bool view_levels; /* WINESKIN: see wined3d_shader_resource_view_gl_apply_view() */
    bool view_swizzle; /* WINESKIN: the texture's swizzle is that of "view_mapping" */
    uint8_t view_mapping[4];
};

struct wined3d_renderbuffer_entry
{
    struct list entry;
    GLuint id;
    unsigned int width, height;
};

struct wined3d_texture_gl
{
    struct wined3d_texture t;

    struct gl_texture texture_rgb, texture_srgb;
    /* WINESKIN: OpenGL 4.1 has no planar formats: a texture of a planar format (NV12) is a texture for
     * each plane, in the plane's unsigned normalised format (R8 and RG8) and size. "texture_rgb" is the
     * first plane, "uv_name" the second; WINED3D_LOCATION_TEXTURE_RGB is the two together. See
     * wined3d_texture_gl_get_plane(). */
    GLuint uv_name;

    GLenum target;

    GLuint rb_multisample;
    GLuint rb_resolved;

    struct list renderbuffers;
    const struct wined3d_renderbuffer_entry *current_renderbuffer;
};

static inline struct wined3d_texture_gl *wined3d_texture_gl(struct wined3d_texture *texture)
{
    return CONTAINING_RECORD(texture, struct wined3d_texture_gl, t);
}

static inline struct gl_texture *wined3d_texture_gl_get_gl_texture(struct wined3d_texture_gl *texture_gl, bool srgb)
{
    return srgb ? &texture_gl->texture_srgb : &texture_gl->texture_rgb;
}

static inline GLenum wined3d_texture_gl_get_sub_resource_target(const struct wined3d_texture_gl *texture_gl,
        unsigned int sub_resource_idx)
{
    static const GLenum cube_targets[] =
    {
        GL_TEXTURE_CUBE_MAP_POSITIVE_X_ARB,
        GL_TEXTURE_CUBE_MAP_NEGATIVE_X_ARB,
        GL_TEXTURE_CUBE_MAP_POSITIVE_Y_ARB,
        GL_TEXTURE_CUBE_MAP_NEGATIVE_Y_ARB,
        GL_TEXTURE_CUBE_MAP_POSITIVE_Z_ARB,
        GL_TEXTURE_CUBE_MAP_NEGATIVE_Z_ARB,
    };

    if (texture_gl->t.resource.usage & WINED3DUSAGE_LEGACY_CUBEMAP)
        return cube_targets[sub_resource_idx / texture_gl->t.level_count];
    return texture_gl->target;
}

/* WINESKIN: a plane of a planar texture: its OpenGL texture (GL_TEXTURE_2D, one level), the format it is
 * stored in and its size. */
struct wined3d_gl_plane
{
    GLuint name;
    const struct wined3d_format *format;
    unsigned int width, height;
};

void wined3d_texture_gl_get_plane(const struct wined3d_texture_gl *texture_gl, unsigned int plane_idx,
        struct wined3d_gl_plane *plane);

static inline GLuint wined3d_texture_gl_get_texture_name(const struct wined3d_texture_gl *texture_gl,
        const struct wined3d_context *context, bool srgb)
{
    if (srgb && needs_separate_srgb_gl_texture(context, &texture_gl->t))
        return texture_gl->texture_srgb.name;
    return texture_gl->texture_rgb.name;
}

static inline bool wined3d_texture_gl_is_multisample_location(const struct wined3d_texture_gl *texture_gl,
        uint32_t location)
{
    if (location == WINED3D_LOCATION_RB_MULTISAMPLE)
        return true;
    if (location != WINED3D_LOCATION_TEXTURE_RGB && location != WINED3D_LOCATION_TEXTURE_SRGB)
        return false;
    return texture_gl->target == GL_TEXTURE_2D_MULTISAMPLE || texture_gl->target == GL_TEXTURE_2D_MULTISAMPLE_ARRAY;
}

struct wined3d_blt_info
{
    GLenum bind_target;
    struct wined3d_vec3 texcoords[4];
};

void texture2d_get_blt_info(const struct wined3d_texture_gl *texture_gl, unsigned int sub_resource_idx,
        const RECT *rect, struct wined3d_blt_info *info);
void texture2d_read_from_framebuffer(struct wined3d_texture *texture, unsigned int sub_resource_idx,
        struct wined3d_context *context, DWORD src_location, DWORD dst_location);

void wined3d_gl_texture_swizzle_from_color_fixup(GLint swizzle[4], struct color_fixup_desc fixup);
GLenum wined3d_texture_get_gl_buffer(const struct wined3d_texture *texture);

void wined3d_texture_gl_apply_sampler_desc(struct wined3d_texture_gl *texture_gl,
        const struct wined3d_sampler_desc *sampler_desc, const struct wined3d_context_gl *context_gl);
void wined3d_texture_gl_bind(struct wined3d_texture_gl *texture_gl, struct wined3d_context_gl *context_gl, BOOL srgb);
void wined3d_texture_gl_bind_and_dirtify(struct wined3d_texture_gl *texture_gl,
        struct wined3d_context_gl *context_gl, BOOL srgb);
HRESULT wined3d_texture_gl_init(struct wined3d_texture_gl *texture_gl, struct wined3d_device *device,
        const struct wined3d_resource_desc *desc, unsigned int layer_count, unsigned int level_count,
        uint32_t flags, void *parent, const struct wined3d_parent_ops *parent_ops);
void wined3d_texture_gl_prepare_texture(struct wined3d_texture_gl *texture_gl,
        struct wined3d_context_gl *context_gl, bool srgb);
/* WINESKIN */
void wined3d_texture_gl_follow_view_format(struct wined3d_texture_gl *texture_gl,
        const struct wined3d_format *view_format);
void wined3d_texture_gl_set_compatible_renderbuffer(struct wined3d_texture_gl *texture_gl,
        struct wined3d_context_gl *context_gl, unsigned int level, const struct wined3d_rendertarget_info *rt);

struct wined3d_sampler_gl
{
    struct wined3d_sampler s;

    GLuint name;
    GLuint skip_decode_name; /* WINESKIN: see wined3d_sampler_gl_get_skip_decode_name() */
    /* WINESKIN: see wined3d_sampler_gl_get_min_lod_name() */
    struct
    {
        GLuint source;
        float min_lod;
        GLuint name;
    } min_lod_names[4];
    unsigned int min_lod_name_count;
};

GLuint wined3d_sampler_gl_get_skip_decode_name(struct wined3d_sampler_gl *sampler_gl,
        const struct wined3d_gl_info *gl_info); /* WINESKIN */
GLuint wined3d_sampler_gl_get_min_lod_name(struct wined3d_sampler_gl *sampler_gl, GLuint source, float min_lod,
        const struct wined3d_gl_info *gl_info); /* WINESKIN */

static inline struct wined3d_sampler_gl *wined3d_sampler_gl(struct wined3d_sampler *sampler)
{
    return CONTAINING_RECORD(sampler, struct wined3d_sampler_gl, s);
}

void wined3d_sampler_gl_bind(struct wined3d_sampler_gl *sampler_gl, unsigned int unit,
        struct wined3d_texture_gl *texture_gl, const struct wined3d_context_gl *context_gl);
void wined3d_sampler_gl_init(struct wined3d_sampler_gl *sampler_gl, struct wined3d_device *device,
        const struct wined3d_sampler_desc *desc, void *parent, const struct wined3d_parent_ops *parent_ops);

struct wined3d_buffer_gl
{
    struct wined3d_buffer b;
};

static inline struct wined3d_buffer_gl *wined3d_buffer_gl(struct wined3d_buffer *buffer)
{
    return CONTAINING_RECORD(buffer, struct wined3d_buffer_gl, b);
}

static inline const struct wined3d_buffer_gl *wined3d_buffer_gl_const(const struct wined3d_buffer *buffer)
{
    return CONTAINING_RECORD(buffer, struct wined3d_buffer_gl, b);
}

HRESULT wined3d_buffer_gl_init(struct wined3d_buffer_gl *buffer_gl, struct wined3d_device *device,
        const struct wined3d_buffer_desc *desc, const struct wined3d_sub_resource_data *data,
        void *parent, const struct wined3d_parent_ops *parent_ops);
bool wined3d_buffer_gl_map_waits_for_gpu(struct wined3d_buffer *buffer, uint32_t flags); /* WINESKIN */

struct wined3d_rendertarget_view_gl
{
    struct wined3d_rendertarget_view v;
    struct wined3d_gl_view gl_view;
};

static inline struct wined3d_rendertarget_view_gl *wined3d_rendertarget_view_gl(
        struct wined3d_rendertarget_view *view)
{
    return CONTAINING_RECORD(view, struct wined3d_rendertarget_view_gl, v);
}

HRESULT wined3d_rendertarget_view_gl_init(struct wined3d_rendertarget_view_gl *view_gl,
        const struct wined3d_view_desc *desc, struct wined3d_resource *resource,
        void *parent, const struct wined3d_parent_ops *parent_ops);

struct wined3d_shader_resource_view_gl
{
    struct wined3d_shader_resource_view v;
    struct wined3d_bo_user bo_user;
    struct wined3d_gl_view gl_view;
};

static inline struct wined3d_shader_resource_view_gl *wined3d_shader_resource_view_gl(
        struct wined3d_shader_resource_view *view)
{
    return CONTAINING_RECORD(view, struct wined3d_shader_resource_view_gl, v);
}

// void wined3d_shader_resource_view_gl_bind(struct wined3d_shader_resource_view_gl *view_gl, unsigned int unit,
//         struct wined3d_sampler_gl *sampler_gl, struct wined3d_context_gl *context_gl);
void wined3d_shader_resource_view_gl_bind(struct wined3d_shader_resource_view_gl *view_gl, unsigned int unit,
        struct wined3d_sampler_gl *sampler_gl, struct wined3d_context_gl *context_gl, bool words4) /* WINESKIN: words4 */;
void wined3d_shader_resource_view_gl_generate_mipmap(struct wined3d_shader_resource_view_gl *srv_gl,
        struct wined3d_context_gl *context_gl);
HRESULT wined3d_shader_resource_view_gl_init(struct wined3d_shader_resource_view_gl *view_gl,
        const struct wined3d_view_desc *desc, struct wined3d_resource *resource,
        void *parent, const struct wined3d_parent_ops *parent_ops);
void wined3d_shader_resource_view_gl_update(struct wined3d_shader_resource_view_gl *srv_gl,
        struct wined3d_context_gl *context_gl);

struct wined3d_unordered_access_view_gl
{
    struct wined3d_unordered_access_view v;
    struct wined3d_bo_user bo_user;
    struct wined3d_gl_view gl_view;
    struct wined3d_bo_gl counter_bo;
    /* WINESKIN: the linear shadow of a 2D texture view for the NVIDIA fast
     * path's translated pixel shaders (view.c, nvfp_prepare_texture_shadow()):
     * the buffer, sized for the view's level with every layer plus a word the
     * transfers' ordering copies write, the buffer texture over it that keeps
     * it resident for a draw, the size of the level in bytes, and the
     * texture's content_serial the shadow was last in step with, if loaded. */
    GLuint nvfp_shadow_bo;
    GLuint nvfp_shadow_texture;
    unsigned int nvfp_shadow_size;
    uint32_t nvfp_shadow_serial;
    bool nvfp_shadow_loaded;
};

static inline struct wined3d_unordered_access_view_gl *wined3d_unordered_access_view_gl(
        struct wined3d_unordered_access_view *view)
{
    return CONTAINING_RECORD(view, struct wined3d_unordered_access_view_gl, v);
}

void wined3d_unordered_access_view_gl_clear(struct wined3d_unordered_access_view_gl *view_gl,
        const struct wined3d_uvec4 *clear_value, struct wined3d_context_gl *context_gl, bool fp);
HRESULT wined3d_unordered_access_view_gl_init(struct wined3d_unordered_access_view_gl *view_gl,
        const struct wined3d_view_desc *desc, struct wined3d_resource *resource,
        void *parent, const struct wined3d_parent_ops *parent_ops);
void wined3d_unordered_access_view_gl_update(struct wined3d_unordered_access_view_gl *uav_gl,
        struct wined3d_context_gl *context_gl);

struct wined3d_swapchain_gl
{
    struct wined3d_swapchain s;
};

static inline struct wined3d_swapchain_gl *wined3d_swapchain_gl(struct wined3d_swapchain *swapchain)
{
    return CONTAINING_RECORD(swapchain, struct wined3d_swapchain_gl, s);
}

void wined3d_swapchain_gl_cleanup(struct wined3d_swapchain_gl *swapchain_gl);
struct wined3d_context_gl *wined3d_swapchain_gl_get_context(struct wined3d_swapchain_gl *swapchain_gl);
HRESULT wined3d_swapchain_gl_init(struct wined3d_swapchain_gl *swapchain_gl, struct wined3d_device *device,
        const struct wined3d_swapchain_desc *desc, struct wined3d_swapchain_state_parent *state_parent,
        void *parent, const struct wined3d_parent_ops *parent_ops);

struct wined3d_format_gl
{
    struct wined3d_format f;

    GLenum vtx_type;
    GLint vtx_format;

    GLint internal;
    GLint srgb_internal;
    GLint rt_internal;
    GLint format;
    GLint type;

    GLenum view_class;

    /* WINESKIN: without ARB_texture_view, the sRGB internal format typeless
     * and swapchain textures of a format with an sRGB variant, and textures
     * created with WINED3D_TEXTURE_CREATE_WINESKIN_SRGB_VIEWS, are allocated
     * with, so that their views read and write sRGB through
     * EXT_texture_sRGB_decode and ARB_framebuffer_sRGB
     * (wined3d_gl_get_internal_format); 0 for other formats. */
    GLint srgb_view_internal;

    /* WINESKIN: the internal format textures of this format with unordered
     * access are allocated with, where OpenCL can't share the format's own:
     * one it can, with the same channels and at least their precision, so
     * that kernels use the texture itself and not a shadow of it
     * (cl_compute.c). A format without alpha stored with it reads its alpha
     * as 1 (wined3d_texture_gl_alpha_one()). 0 for other formats. */
    GLint cl_uav_internal;
};

static inline const struct wined3d_format_gl *wined3d_format_gl(const struct wined3d_format *format)
{
    return CONTAINING_RECORD(format, struct wined3d_format_gl, f);
}

static inline GLuint wined3d_gl_get_internal_format(struct wined3d_resource *resource,
    const struct wined3d_format_gl *format_gl, bool srgb);

/* WINESKIN: whether a texture of a format without alpha is stored with alpha
 * (wined3d_format_gl.cl_uav_internal): its alpha reads as 1 through a texture
 * swizzle, and kernels read it as an image of WINED3D_CL_CHANNEL_FLOAT_RGB. */
static inline bool wined3d_texture_gl_alpha_one(struct wined3d_texture *texture)
{
    const struct wined3d_format_gl *format_gl = wined3d_format_gl(texture->resource.format);

    return format_gl->cl_uav_internal && !texture->resource.format->alpha_size
            && wined3d_gl_get_internal_format(&texture->resource, format_gl, false) == format_gl->cl_uav_internal;
}

/* WINESKIN: whether a texture is stored in its format's cl_uav_internal. The driver's conversions between
 * that storage and the format's own layout in memory (glTexSubImage*(), glReadPixels() and glGetTexImage()
 * with the format's type) lose bits the GPU's own conversion keeps: for R11G11B10_FLOAT in RGBA16F,
 * denormals and NaNs (~/WineskinTests/agw3d/native/r11probe.c). */
static inline bool wined3d_texture_gl_stored_as_cl_uav(struct wined3d_texture *texture)
{
    const struct wined3d_format_gl *format_gl = wined3d_format_gl(texture->resource.format);

    return format_gl->cl_uav_internal
            && wined3d_gl_get_internal_format(&texture->resource, format_gl, false) == format_gl->cl_uav_internal;
}

static inline GLuint wined3d_gl_get_internal_format(struct wined3d_resource *resource,
    const struct wined3d_format_gl *format_gl, bool srgb)
{
    /* WINESKIN: see wined3d_format_gl.srgb_view_internal. A texture with
     * unordered access keeps the format OpenCL shares (cl_compute.c): sRGB
     * formats have no unordered access views, and a shadow copy around every
     * dispatch costs more than its sRGB views are worth. */
    if (format_gl->cl_uav_internal && resource->type != WINED3D_RTYPE_BUFFER
            && (resource->bind_flags & WINED3D_BIND_UNORDERED_ACCESS))
        return format_gl->cl_uav_internal;
    if (format_gl->srgb_view_internal && resource->type != WINED3D_RTYPE_BUFFER
            && !(resource->bind_flags & WINED3D_BIND_UNORDERED_ACCESS)
            && (wined3d_format_is_typeless(resource->format) || texture_from_resource(resource)->swapchain
            || (texture_from_resource(resource)->flags & WINED3D_TEXTURE_WINESKIN_SRGB_VIEWS)))
        return format_gl->srgb_view_internal;
    if (srgb)
        return format_gl->srgb_internal;
    else if ((resource->bind_flags & WINED3D_BIND_RENDER_TARGET) && wined3d_resource_is_offscreen(resource))
        return format_gl->rt_internal;
    else
        return format_gl->internal;
}

/* WINESKIN: compute shaders on OpenCL, where OpenGL lacks ARB_compute_shader
 * (cl_compute.c, glsl_cl.h). */

#include "unixlib.h"

/* The OpenCL image a texture view's OpenGL texture gives: a dimension (enum
 * wined3d_cl_image_dim) and a channel class (enum wined3d_cl_channel). */
#define WINED3D_CL_IMAGE_KIND(dim, channel) ((dim) | ((channel) << 4))
#define WINED3D_CL_IMAGE_KIND_DIM(kind) ((kind) & 0xf)
#define WINED3D_CL_IMAGE_KIND_CHANNEL(kind) ((kind) >> 4)

/* A kernel is generated for each combination of image kinds bound to the
 * shader's texture views. Buffer views and unbound slots are 0. */
/* A kernel is built for the kinds of the images bound (WINED3D_CL_IMAGE_KIND).
 * For a typed buffer view the key is 0, or WINED3D_CL_BUFFER_KEY_32 with the
 * component count less one and WINED3D_CL_BUFFER_KEY_FLOAT for a view of a
 * format of 32-bit components, whose elements the kernel then reads and
 * writes as words: one that takes every format at run time is many times
 * larger, and the driver's compiler gives up on large ones. */
#define WINED3D_CL_BUFFER_KEY_COUNT_MASK 0x3u
#define WINED3D_CL_BUFFER_KEY_FLOAT      0x4u
#define WINED3D_CL_BUFFER_KEY_32         0x8u

struct wined3d_cl_kernel_key
{
    /* WINESKIN: the texture views bound with one level (or none), and the samplers bound that neither
     * bias the level of detail nor raise its minimum above 0 (or none): a kernel reads such a view, and
     * samples with such a sampler at an immediate level of detail of 0, from the view's first level
     * alone (shader_cl_first_level()). */
    uint32_t srv_one_level[MAX_SHADER_RESOURCE_VIEWS / 32];
    uint32_t lod_zero_samplers;
    uint8_t srv[MAX_SHADER_RESOURCE_VIEWS];
    uint8_t uav[MAX_UNORDERED_ACCESS_VIEWS];
    /* WINESKIN: the kernel takes its group counts from the buffer of an indirect dispatch
     * (WINED3D_CL_BINDING_INDIRECT) and runs every thread group in the work groups it is launched
     * with; see shader_glsl_generate_cl_kernel(). Four bytes, so that the key has no padding: keys are
     * compared whole (memcmp()). */
    uint32_t indirect;
    /* WINESKIN: the texture unordered access views the kernel reaches as texels in a buffer though it has no
     * atomics on them nor loads after stores, and the shader resource views it loads from there: views of a
     * texture whose texels the buffer holds as they are (cl_dispatch_compute()), so that the texels needn't
     * go back to the image and be copied out again. */
    uint32_t uav_texels[MAX_UNORDERED_ACCESS_VIEWS / 32];
    uint32_t srv_texels[MAX_SHADER_RESOURCE_VIEWS / 32];
};

enum wined3d_cl_binding_type
{
    WINED3D_CL_BINDING_CB,
    WINED3D_CL_BINDING_CB_OFFSET,
    WINED3D_CL_BINDING_SRV,
    WINED3D_CL_BINDING_SRV_INFO,
    WINED3D_CL_BINDING_SAMPLER,
    WINED3D_CL_BINDING_SAMPLER_CMP,
    WINED3D_CL_BINDING_UAV,
    WINED3D_CL_BINDING_UAV_READ,
    WINED3D_CL_BINDING_UAV_INFO,
    WINED3D_CL_BINDING_UAV_COUNTER,
    WINED3D_CL_BINDING_SRV_LEVEL,
    WINED3D_CL_BINDING_SAMPLER_LOD,
    WINED3D_CL_BINDING_INDIRECT,        /* WINESKIN: the buffer of an indirect dispatch's arguments */
    WINED3D_CL_BINDING_INDIRECT_OFFSET, /* WINESKIN: and where they are in it */
};

/* OpenCL 1.2 images have one level: a texture view that a kernel samples
 * with a level of detail, or loads from at a mip level, reaches it as one
 * image per level, at most WINED3D_CL_MAX_LEVELS of them. */
#define WINED3D_CL_MAX_LEVELS 12

struct wined3d_cl_binding
{
    uint8_t type;
    uint8_t slot;
    uint8_t level; /* WINED3D_CL_BINDING_SRV_LEVEL: the view's level */
};

/* WINESKIN: whether a compute shader's kernel reaches unordered access view "idx", of a texture, through a
 * buffer of its texels (WINED3D_CL_ARG_GL_TEXTURE_WORDS; see glsl_cl.h). */
static inline bool wined3d_cl_uav_texel_buffer(const struct wined3d_shader_reg_maps *reg_maps, unsigned int idx)
{
    return reg_maps->uav_resource_info[idx].type > WINED3D_SHADER_RESOURCE_BUFFER
            && ((reg_maps->uav_atomic_mask | reg_maps->uav_load_after_store_mask) & ((uint64_t)1 << idx));
}

/* WINESKIN: whether a kernel built for "key" reaches texture unordered access view "idx" through a buffer
 * (wined3d_cl_uav_texel_buffer(), wined3d_cl_kernel_key.uav_texels). */
static inline bool wined3d_cl_uav_reaches_texels(const struct wined3d_shader_reg_maps *reg_maps,
        const struct wined3d_cl_kernel_key *key, unsigned int idx)
{
    return wined3d_cl_uav_texel_buffer(reg_maps, idx)
            || (reg_maps->uav_resource_info[idx].type > WINED3D_SHADER_RESOURCE_BUFFER
            && (key->uav_texels[idx / 32] & (1u << (idx % 32))));
}

struct wined3d_cl_kernel
{
    struct wined3d_cl_kernel_key key;
    uint64_t handle;
    /* WINESKIN: how many OpenCL work groups a thread group is in each dimension; see
     * shader_cl_split_groups(). */
    unsigned int split[3];
    unsigned int binding_count;
    struct wined3d_cl_binding *bindings;
};

/* WINESKIN: texture_pool_gl.c */
bool wined3d_texture_gl_pool_begin_upload(struct wined3d_texture_gl *texture_gl, struct wined3d_context_gl *context_gl,
        bool simple, unsigned int x, unsigned int y, unsigned int width, unsigned int height, unsigned int *layer);
void wined3d_texture_gl_pool_release(struct wined3d_texture_gl *texture_gl);
void wined3d_device_gl_destroy_texture_pool(struct wined3d_device_gl *device_gl, struct wined3d_context_gl *context_gl);
uint32_t wined3d_context_gl_find_pool_mask(const struct wined3d_context_gl *context_gl,
        const struct wined3d_state *state, enum wined3d_shader_type type);
void wined3d_texture_pool_end_frame(void);
void wined3d_context_gl_bind_pool_texture(struct wined3d_context_gl *context_gl, const struct wined3d_state *state,
        enum wined3d_shader_type type, unsigned int idx, unsigned int unit, struct wined3d_sampler_gl *sampler_gl);
void wined3d_glsl_load_pool(struct wined3d_context_gl *context_gl, const struct wined3d_state *state);

/* WINESKIN: the sampler map entries of the "type" stage's shader that read texture copies with the bindings
 * applied last (texture_pool_gl.c). */
static inline uint32_t wined3d_context_gl_pool_mask(const struct wined3d_context_gl *context_gl,
        enum wined3d_shader_type type)
{
    if (type == WINED3D_SHADER_TYPE_PIXEL)
        return context_gl->ps_pool_mask;
    if (type == WINED3D_SHADER_TYPE_VERTEX)
        return context_gl->vs_pool_mask;
    return 0;
}

bool wined3d_cl_available(struct wined3d_context_gl *context_gl);
/* WINESKIN: the NVIDIA pixel-shader unordered-access-view fast path (nv_fastpath.c). */
bool wined3d_nv_fastpath_available(void);
bool wined3d_nv_fastpath_buffer_va(UINT64 *va, UINT64 *size);
/* WINESKIN: the SM5 -> NV_gpu_program5 translator for pixel, vertex, geometry and domain shaders (nvfp_shader.c).
 * struct wined3d_nvfp_uses lists what a translated body reads: the carrier
 * GLSL program keeps each of these live, so the driver's program declares
 * them, and the program link resolves their tokens (glsl_shader.c). */
#define WINED3D_NVFP_MAX_CB_REFS 256
struct wined3d_nvfp_uses
{
    uint64_t uav_mask;      /* views whose base, nvfp_base[i], the body reads */
    uint64_t texture_mask;  /* texture views whose base addresses a linear shadow buffer */
    uint64_t texture_write_mask; /* of those, the views it stores to or runs atomics on */
    uint64_t counter_mask;  /* views whose counter base, nvfp_ctr[i], it reads */
    uint32_t srv_mask[4];   /* buffer shader resource views whose buffer texture it reads (@NVFPSRVTEX<n>@) */
    uint64_t sampler_mask;  /* sampler map entries whose texture it samples (@NVFPTEX<bind index>@) */
    uint64_t levels_mask;   /* sampler map entries whose <prefix>_levels[bind index] it reads */
    uint64_t constant_mask; /* sampler map entries read as constants, whose <prefix>_const<bind index>[] it reads */
    uint32_t pool_mask;     /* sampler map entries whose <prefix>_pool<entry> it reads (texture_pool_gl.c) */
    uint32_t input_mask;    /* input registers it reads */
    uint32_t output_mask;   /* output registers it keeps in NVO temporaries (stages other than the pixel stage) */
    bool primitive_id, invocation_id; /* the primitive id and the instance (geometry) or output control
                                       * point (hull) id it reads */
    uint32_t patch_constant_mask; /* a domain shader's patch constant registers it reads */
    uint32_t output_cp_mask; /* a hull shader's output control point registers its patch phases read */
    bool domain_location;   /* a domain shader's domain location it reads */
    unsigned int cb_count;
    struct
    {
        unsigned short slot, offset;
    } cb[WINED3D_NVFP_MAX_CB_REFS];
};
/* How the samplers of the shader variant a body is generated for are read: "alias" is the variant's
 * ps_compile_args.sampler_alias (NULL where it has none), "pool_mask" the entries that read a texture's copy in an
 * array (texture_pool_gl.c). */
struct wined3d_nvfp_samplers
{
    const uint8_t *alias;
    uint32_t pool_mask;
};
bool wined3d_nvfp_generate_body(const struct wined3d_shader *shader, const struct wined3d_nvfp_samplers *samplers,
        struct wined3d_string_buffer *buffer, struct wined3d_nvfp_uses *uses);
bool wined3d_nvfp_tex_enabled(void);
bool wined3d_nv_fastpath_register_program(unsigned int id, const char *body);
int wined3d_nv_fastpath_program_state(unsigned int id);
uint32_t wined3d_cl_get_caps(void);
unsigned int wined3d_cl_get_max_write_images(void);
bool wined3d_cl_build_kernel(const char *source, const unsigned int *group_size, uint64_t *handle);
bool wined3d_cl_copy_uav_counter(struct wined3d_context_gl *context_gl, struct wined3d_unordered_access_view *view,
        struct wined3d_buffer *buffer, unsigned int offset); /* WINESKIN */
bool wined3d_cl_update_buffer(struct wined3d_context_gl *context_gl, struct wined3d_buffer *buffer,
        unsigned int offset, unsigned int size, const void *data); /* WINESKIN */
bool wined3d_cl_set_uav_counter(struct wined3d_context_gl *context_gl, struct wined3d_unordered_access_view *view,
        unsigned int value); /* WINESKIN */
bool wined3d_cl_clear_uav(struct wined3d_unordered_access_view_gl *view_gl, const struct wined3d_uvec4 *clear_value,
        struct wined3d_context_gl *context_gl, bool fp);
void wined3d_cl_release_kernel(uint64_t handle);
bool wined3d_cl_dispatch_compute(struct wined3d_context_gl *context_gl, const struct wined3d_state *state,
        const struct wined3d_dispatch_parameters *parameters);
void wined3d_cl_finish(void);
GLuint wined3d_cl_get_shadow_name(const struct wined3d_device *device, GLuint source, unsigned int level,
        GLenum *target);
bool wined3d_cl_forget_gl_object(bool texture, GLuint name);
void wined3d_cl_release_device(struct wined3d_context_gl *context_gl);
void wined3d_cl_precompile_start(struct wined3d_context_gl *context_gl); /* WINESKIN: cl_precompile.h */
/* WINESKIN: see struct wined3d_bo. */
uint32_t wined3d_cl_new_serial(void);
void wined3d_cl_update_mirror(struct wined3d_bo *bo, size_t bo_size, uint32_t old_serial, size_t offset,
        const void *data, unsigned int range_count, const struct wined3d_range *ranges, bool whole);

/* WINESKIN: a frame capture for debugging (frame_dump_gl.c). */
extern bool wined3d_gl_frame_dump_active;
extern bool wined3d_gl_gpu_times_active;
void wined3d_gl_gpu_times_draw(struct wined3d_context_gl *context_gl, const struct wined3d_state *state);
void wined3d_gl_gpu_times_batch(struct wined3d_context_gl *context_gl, bool begin);
void wined3d_gl_frame_dump_draw(struct wined3d_context_gl *context_gl, const struct wined3d_state *state,
        const struct wined3d_draw_parameters *parameters);
void wined3d_gl_frame_dump_draw_done(struct wined3d_context_gl *context_gl, const struct wined3d_state *state);
void wined3d_gl_frame_dump_dispatch(struct wined3d_context_gl *context_gl, const struct wined3d_state *state,
        const struct wined3d_dispatch_parameters *parameters, bool done);
void wined3d_gl_frame_dump_present(struct wined3d_context_gl *context_gl, const struct wined3d_swapchain *swapchain,
        const RECT *src_rect, const RECT *dst_rect);
void wined3d_gl_frame_dump_copy(const struct wined3d_resource *dst, unsigned int dst_sub_resource_idx,
        const struct wined3d_resource *src, unsigned int src_sub_resource_idx, uint32_t flags);
void wined3d_gl_frame_dump_copied(struct wined3d_resource *dst, unsigned int dst_sub_resource_idx,
        struct wined3d_resource *src, unsigned int src_sub_resource_idx);
void wined3d_gl_frame_dump_clear(const struct wined3d_fb_state *fb, unsigned int rt_count, uint32_t flags,
        const struct wined3d_color *colour, float depth, unsigned int stencil);

/* WINESKIN: with ARB_shader_image_load_store, unordered access views are
 * bound at the image units and atomic counter buffer bindings of their
 * indices: the first 8, which every implementation has. */
#define WINED3D_GL_IMAGE_VIEW_COUNT 8

/* WINESKIN: unordered access views of graphics shaders as textures, without
 * ARB_shader_image_load_store (shader_glsl_declare_image_emulation). */
unsigned int wined3d_gl_limits_get_uav_texture_unit(const struct wined3d_gl_limits *gl_limits,
        const struct wined3d_shader_reg_maps *reg_maps, unsigned int idx);
/* WINESKIN: the slot of wined3d_gl_limits_get_uav_texture_unit() of an occlusion query's counter. */
#define WINED3D_NVFP_QUERY_SLOT (2 * MAX_UNORDERED_ACCESS_VIEWS)
/* WINESKIN: its slot of the depth buffer a pixel shader reads (ps_compile_args.early_z). */
#define WINED3D_EARLY_Z_SLOT (2 * MAX_UNORDERED_ACCESS_VIEWS + 1)
bool wined3d_context_gl_prepare_nvfp_query(struct wined3d_context_gl *context_gl, struct wined3d_occlusion_query *oq);
void wined3d_context_gl_clear_nvfp_query(struct wined3d_context_gl *context_gl, struct wined3d_occlusion_query *oq);
uint32_t wined3d_context_gl_read_nvfp_query(struct wined3d_context_gl *context_gl, struct wined3d_occlusion_query *oq);
void wined3d_context_gl_bind_nvfp_query(struct wined3d_context_gl *context_gl, const struct wined3d_shader *ps);
void wined3d_glsl_set_uav_store_layer(struct wined3d_context_gl *context_gl, int layer, int first_primitive);
void wined3d_glsl_set_layer_pass(struct wined3d_context_gl *context_gl, int layer); /* WINESKIN */
/* WINESKIN: see nv_fastpath.c. */
void wined3d_glsl_clear_nvfp_bases(struct wined3d_context_gl *context_gl);
void wined3d_glsl_set_nvfp_base(struct wined3d_context_gl *context_gl,
        unsigned int idx, UINT64 va, UINT64 size, unsigned int w);
void wined3d_glsl_copy_nvfp_base(struct wined3d_context_gl *context_gl, unsigned int dst, unsigned int src);
void wined3d_glsl_upload_ps_constants(struct wined3d_context_gl *context_gl, const struct wined3d_state *state); /* WINESKIN */
void wined3d_glsl_upload_early_z(struct wined3d_context_gl *context_gl, const float *value); /* WINESKIN */
void wined3d_context_gl_order_nvfp_draw(struct wined3d_context_gl *context_gl) /* WINESKIN */;
bool wined3d_context_gl_merged_layout(const struct wined3d_context_gl *context_gl, const struct wined3d_shader *shader,
        const struct wined3d_state *state, unsigned int *words, unsigned int *sizes, unsigned int *total) /* WINESKIN */;
void wined3d_glsl_upload_nvfp_bases(struct wined3d_context_gl *context_gl, const struct wined3d_state *state);
bool wined3d_glsl_nvfp_program_active(struct wined3d_context_gl *context_gl);
void wined3d_glsl_nvfp_texture_views(struct wined3d_context_gl *context_gl, enum wined3d_shader_type type,
        uint64_t *mask, uint64_t *write_mask);
bool wined3d_glsl_nvfp_translate_enabled(void);
unsigned int wined3d_nvfp_anchor_slot(const struct wined3d_gl_info *gl_info,
        const struct wined3d_shader_reg_maps *reg_maps, unsigned int idx);
void wined3d_context_gl_restore_nvfp_anchors(struct wined3d_context_gl *context_gl, const struct wined3d_state *state);
void wined3d_context_gl_bind_unordered_access_view_textures(struct wined3d_context_gl *context_gl,
        const struct wined3d_shader *shader, struct wined3d_unordered_access_view * const *views);
void wined3d_context_gl_bind_graphics_uav_textures(struct wined3d_context_gl *context_gl,
        const struct wined3d_state *state);
bool wined3d_unordered_access_view_gl_nvfp_shadowable(const struct wined3d_unordered_access_view *view);
void wined3d_context_gl_prepare_nvfp_texture_uavs(struct wined3d_context_gl *context_gl,
        const struct wined3d_state *state, struct wined3d_unordered_access_view * const *views);
void wined3d_context_gl_sync_nvfp_texture_uavs(struct wined3d_context_gl *context_gl,
        const struct wined3d_state *state, struct wined3d_unordered_access_view * const *views);
const struct wined3d_cl_kernel *wined3d_glsl_get_cl_kernel(struct wined3d_context_gl *context_gl,
        struct wined3d_shader *shader, const struct wined3d_cl_kernel_key *key);
/* WINESKIN: compute shaders drawn as fragment shaders (glsl_cs_ps.h). */
bool wined3d_glsl_dispatch_as_draw(struct wined3d_context_gl *context_gl, const struct wined3d_state *state,
        const struct wined3d_dispatch_parameters *parameters);
void wined3d_context_gl_apply_fbo_state_targets(struct wined3d_context_gl *context_gl,
        const struct wined3d_rendertarget_info *targets, unsigned int count);
void wined3d_context_gl_load_compute_resources(struct wined3d_context_gl *context_gl, const struct wined3d_state *state);
const void *wined3d_cl_cb_host_data(const struct wined3d_state *state, const struct wined3d_shader_reg_maps *reg_maps,
        unsigned int slot, uint32_t *size);
bool wined3d_glsl_build_cl_clear_kernel(uint8_t kind, const unsigned int *group_size, uint64_t *handle);
bool wined3d_glsl_build_cl_store_kernel(uint8_t kind, uint64_t *handle);

/* WINESKIN: see wined3d_context_gl_gen_texture() in context_gl.c */
GLuint wined3d_context_gl_gen_texture(struct wined3d_context_gl *context_gl);

#endif /* __WINE_WINED3D_GL_H */
