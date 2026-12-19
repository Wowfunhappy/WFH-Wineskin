/*
 * Mac driver OpenGL support
 *
 * Copyright 2012 Alexandre Julliard
 * Copyright 2012, 2013 Ken Thomases for CodeWeavers Inc.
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

#if 0
#pragma makedep unix
#endif

#include "config.h"
#include "macdrv.h"

#include <dlfcn.h>

WINE_DEFAULT_DEBUG_CHANNEL(wgl);

struct gl_info {
    char *glExtensions;

    GLint max_viewport_dims[2];

    int max_major, max_minor;
};

static struct gl_info gl_info;


/* WINESKIN: with the multithreaded OpenGL engine glGenBuffers() waits for the engine to finish what it was
   given, as every call that returns something does: Life is Strange, which makes new buffers each frame,
   spends 36% of its command stream thread there when each name comes from the host. A context takes buffer
   names from the host this many at a time and gives them out itself (macdrv_glGenBuffers). A name the host gave and nobody bound yet names no
   buffer, so names left when the context goes are only names. */
#define BUFFER_NAME_BATCH 256

/* WINESKIN: the range glMapBufferRange() mapped on a legacy context, by target (macdrv_glMapBufferRange()) */
struct legacy_map
{
    GLenum                  target;
    GLintptr                offset;
};

/* WINESKIN: a vertex array object of a legacy context, by the program's name (macdrv_glBindVertexArray()) */
struct legacy_vao
{
    GLuint                  name;
    GLuint                  host;  /* the APPLE array; 0 until the name is first bound */
};

struct macdrv_context
{
    struct opengl_context   base;
    WineOpenGLContext      *context;
    int                     swap_interval;
    GLuint                  buffer_names[BUFFER_NAME_BATCH]; /* WINESKIN: see BUFFER_NAME_BATCH */
    unsigned int            buffer_name_count; /* WINESKIN */
    struct legacy_map       legacy_maps[8]; /* WINESKIN */
    unsigned int            legacy_map_count; /* WINESKIN */
    BOOL                    legacy_host; /* WINESKIN: the host context is a legacy (2.1) one */
    struct legacy_vao      *vaos; /* WINESKIN: the context's vertex array objects, by name, on a legacy host context */
    unsigned int            vao_count, vao_size; /* WINESKIN */
};

static struct macdrv_context *macdrv_context_from_opengl_context(struct opengl_context *base)
{
    return CONTAINING_RECORD(base, struct macdrv_context, base);
}

static inline struct macdrv_context *current_legacy_context(void); /* WINESKIN */

static void *opengl_handle;
static const struct opengl_funcs *funcs;
static const struct opengl_driver_funcs macdrv_driver_funcs;
static const struct opengl_drawable_funcs macdrv_surface_funcs;

static void (*pglCopyColorTable)(GLenum target, GLenum internalformat, GLint x, GLint y,
                                 GLsizei width);
static void (*pglCopyPixels)(GLint x, GLint y, GLsizei width, GLsizei height, GLenum type);
static const GLubyte *(*pglGetString)(GLenum name);
static PFN_glGetIntegerv pglGetIntegerv;
static void (*pglReadPixels)(GLint x, GLint y, GLsizei width, GLsizei height,
                             GLenum format, GLenum type, void *pixels);
static void (*pglGenBuffers)(GLsizei n, GLuint *buffers); /* WINESKIN */


struct color_mode {
    GLint   mode;
    int     bits_per_pixel;
    GLint   color_bits; /* including alpha_bits */
    int     red_bits, red_shift;
    int     green_bits, green_shift;
    int     blue_bits, blue_shift;
    GLint   alpha_bits, alpha_shift;
    BOOL    is_float;
    int     color_ordering;
};

/* The value of "color_ordering" is somewhat arbitrary.  It incorporates some
   observations of the behavior of Windows systems, but also subjective judgments
   about what color formats are more "normal" than others.

   On at least some Windows systems, integer color formats are listed before
   floating-point formats.  Within the integer formats, higher color bits were
   usually listed before lower color bits, while for floating-point formats it
   was the reverse.  However, that leads D3D to select 64-bit integer formats in
   preference to 32-bit formats when the latter would be sufficient.  It seems
   that a 32-bit format is much more likely to be normally used in that case.

   Also, there are certain odd color formats supported on the Mac which seem like
   they would be less appropriate than more common ones.  For instance, the color
   formats with alpha in a separate byte (e.g. kCGLRGB888A8Bit with R8G8B8 in one
   32-bit value and A8 in a separate 8-bit value) and the formats with 10-bit RGB
   components.

   For two color formats which differ only in whether or not they have alpha bits,
   we use the same ordering.  pixel_format_comparator() gives alpha bits a
   different weight than color formats.
 */
static const struct color_mode color_modes[] = {
    { kCGLRGB444Bit,        16,     12,     4,  8,      4,  4,      4,  0,      0,  0,  FALSE,  5 },
    { kCGLARGB4444Bit,      16,     16,     4,  8,      4,  4,      4,  0,      4,  12, FALSE,  5 },
    { kCGLRGB444A8Bit,      24,     20,     4,  8,      4,  4,      4,  0,      8,  16, FALSE,  10 },
    { kCGLRGB555Bit,        16,     15,     5,  10,     5,  5,      5,  0,      0,  0,  FALSE,  4 },
    { kCGLARGB1555Bit,      16,     16,     5,  10,     5,  5,      5,  0,      1,  15, FALSE,  4 },
    { kCGLRGB555A8Bit,      24,     23,     5,  10,     5,  5,      5,  0,      8,  16, FALSE,  9 },
    { kCGLRGB565Bit,        16,     16,     5,  11,     6,  5,      5,  0,      0,  0,  FALSE,  3 },
    { kCGLRGB565A8Bit,      24,     24,     5,  11,     6,  5,      5,  0,      8,  16, FALSE,  8 },
    { kCGLRGB888Bit,        32,     24,     8,  16,     8,  8,      8,  0,      0,  0,  FALSE,  0 },
    { kCGLARGB8888Bit,      32,     32,     8,  16,     8,  8,      8,  0,      8,  24, FALSE,  0 },
    { kCGLRGB888A8Bit,      40,     32,     8,  16,     8,  8,      8,  0,      8,  32, FALSE,  7 },
    { kCGLRGB101010Bit,     32,     30,     10, 20,     10, 10,     10, 0,      0,  0,  FALSE,  6 },
    { kCGLARGB2101010Bit,   32,     32,     10, 20,     10, 10,     10, 0,      2,  30, FALSE,  6 },
    { kCGLRGB101010_A8Bit,  40,     38,     10, 20,     10, 10,     10, 0,      8,  32, FALSE,  11 },
    { kCGLRGB121212Bit,     48,     36,     12, 24,     12, 12,     12, 0,      0,  0,  FALSE,  2 },
    { kCGLARGB12121212Bit,  48,     48,     12, 24,     12, 12,     12, 0,      12, 36, FALSE,  2 },
    { kCGLRGB161616Bit,     64,     48,     16, 48,     16, 32,     16, 16,     0,  0,  FALSE,  1 },
    { kCGLRGBA16161616Bit,  64,     64,     16, 48,     16, 32,     16, 16,     16, 0,  FALSE,  1 },
    { kCGLRGBFloat64Bit,    64,     48,     16, 32,     16, 16,     16, 0,      0,  0,  TRUE,   12 },
    { kCGLRGBAFloat64Bit,   64,     64,     16, 48,     16, 32,     16, 16,     16, 0,  TRUE,   12 },
    { kCGLRGBFloat128Bit,   128,    96,     32, 96,     32, 64,     32, 32,     0,  0,  TRUE,   13 },
    { kCGLRGBAFloat128Bit,  128,    128,    32, 96,     32, 64,     32, 32,     32, 0,  TRUE,   13 },
    { kCGLRGBFloat256Bit,   256,    192,    64, 192,    64, 128,    64, 64,     0,  0,  TRUE,   14 },
    { kCGLRGBAFloat256Bit,  256,    256,    64, 192,    64, 128,    64, 64,     64, 0,  TRUE,   15 },
};


static const struct {
    GLint   mode;
    int     bits;
} depth_stencil_modes[] = {
    { kCGL0Bit,     0 },
    { kCGL1Bit,     1 },
    { kCGL2Bit,     2 },
    { kCGL3Bit,     3 },
    { kCGL4Bit,     4 },
    { kCGL5Bit,     5 },
    { kCGL6Bit,     6 },
    { kCGL8Bit,     8 },
    { kCGL10Bit,    10 },
    { kCGL12Bit,    12 },
    { kCGL16Bit,    16 },
    { kCGL24Bit,    24 },
    { kCGL32Bit,    32 },
    { kCGL48Bit,    48 },
    { kCGL64Bit,    64 },
    { kCGL96Bit,    96 },
    { kCGL128Bit,   128 },
};


typedef struct {
    GLint   renderer_id;
    GLint   buffer_modes;
    GLint   color_modes;
    GLint   accum_modes;
    GLint   depth_modes;
    GLint   stencil_modes;
    GLint   max_aux_buffers;
    GLint   max_sample_buffers;
    GLint   max_samples;
    BOOL    offscreen;
    BOOL    accelerated;
    BOOL    backing_store;
    BOOL    window;
    BOOL    online;
} renderer_properties;


typedef struct {
    unsigned int window:1;
    unsigned int accelerated:1;
    unsigned int color_mode:5; /* index into color_modes table */
    unsigned int aux_buffers:3;
    unsigned int depth_bits:8;
    unsigned int stencil_bits:8;
    unsigned int accum_mode:5; /* 1 + index into color_modes table (0 means no accum buffer) */
    unsigned int double_buffer:1;
    unsigned int stereo:1;
    unsigned int sample_buffers:1;
    unsigned int samples:5;
    unsigned int backing_store:1;
} pixel_format;


typedef union
{
    pixel_format    format;
    UInt64          code;
} pixel_format_or_code;
C_ASSERT(sizeof(((pixel_format_or_code*)0)->format) <= sizeof(((pixel_format_or_code*)0)->code));


static pixel_format *pixel_formats;
static int nb_formats, nb_displayable_formats;
static CGLOpenGLProfile core_profile;


/**********************************************************************
 *              active_displays_mask
 */
static CGOpenGLDisplayMask active_displays_mask(void)
{
    CGError err;
    CGDirectDisplayID displays[32];
    uint32_t count, i;
    CGOpenGLDisplayMask mask;

    err = CGGetActiveDisplayList(ARRAY_SIZE(displays), displays, &count);
    if (err != kCGErrorSuccess)
    {
        displays[0] = CGMainDisplayID();
        count = 1;
    }

    mask = 0;
    for (i = 0; i < count; i++)
        mask |= CGDisplayIDToOpenGLDisplayMask(displays[i]);

    return mask;
}


static BOOL get_renderer_property(CGLRendererInfoObj renderer_info, GLint renderer_index,
                                  CGLRendererProperty property, GLint *value)
{
    CGLError err = CGLDescribeRenderer(renderer_info, renderer_index, property, value);
    if (err != kCGLNoError)
        WARN("CGLDescribeRenderer failed for property %d: %d %s\n", property, err, CGLErrorString(err));
    return (err == kCGLNoError);
}


static void get_renderer_properties(CGLRendererInfoObj renderer_info, int renderer_index, renderer_properties* properties)
{
    GLint value;

    memset(properties, 0, sizeof(*properties));

    if (get_renderer_property(renderer_info, renderer_index, kCGLRPRendererID, &value))
        properties->renderer_id = value & kCGLRendererIDMatchingMask;

    if (get_renderer_property(renderer_info, renderer_index, kCGLRPBufferModes, &value))
        properties->buffer_modes = value;

    if (get_renderer_property(renderer_info, renderer_index, kCGLRPColorModes, &value))
        properties->color_modes = value;

    if (get_renderer_property(renderer_info, renderer_index, kCGLRPAccumModes, &value))
        properties->accum_modes = value;

    if (get_renderer_property(renderer_info, renderer_index, kCGLRPDepthModes, &value))
        properties->depth_modes = value;

    if (get_renderer_property(renderer_info, renderer_index, kCGLRPStencilModes, &value))
        properties->stencil_modes = value;

    if (get_renderer_property(renderer_info, renderer_index, kCGLRPMaxAuxBuffers, &value))
        properties->max_aux_buffers = value;

    if (get_renderer_property(renderer_info, renderer_index, kCGLRPMaxSampleBuffers, &value))
        properties->max_sample_buffers = value;

    if (get_renderer_property(renderer_info, renderer_index, kCGLRPMaxSamples, &value))
        properties->max_samples = value;

    if (get_renderer_property(renderer_info, renderer_index, kCGLRPOffScreen, &value))
        properties->offscreen = (value != 0);

    if (get_renderer_property(renderer_info, renderer_index, kCGLRPAccelerated, &value))
        properties->accelerated = (value != 0);

    if (get_renderer_property(renderer_info, renderer_index, kCGLRPBackingStore, &value))
        properties->backing_store = (value != 0);

    if (get_renderer_property(renderer_info, renderer_index, kCGLRPWindow, &value))
        properties->window = (value != 0);

    if (get_renderer_property(renderer_info, renderer_index, kCGLRPOnline, &value))
        properties->online = (value != 0);
}


static void dump_renderer(const renderer_properties* renderer)
{
    int i;

    TRACE("Renderer ID: 0x%08x\n", renderer->renderer_id);
    TRACE("Buffer modes:\n");
    TRACE("    Monoscopic:    %s\n", (renderer->buffer_modes & kCGLMonoscopicBit) ? "YES" : "NO");
    TRACE("    Stereoscopic:  %s\n", (renderer->buffer_modes & kCGLStereoscopicBit) ? "YES" : "NO");
    TRACE("    Single buffer: %s\n", (renderer->buffer_modes & kCGLSingleBufferBit) ? "YES" : "NO");
    TRACE("    Double buffer: %s\n", (renderer->buffer_modes & kCGLDoubleBufferBit) ? "YES" : "NO");

    TRACE("Color buffer modes:\n");
    for (i = 0; i < ARRAY_SIZE(color_modes); i++)
    {
        if (renderer->color_modes & color_modes[i].mode)
        {
            TRACE("    Color size %d, Alpha size %d", color_modes[i].color_bits, color_modes[i].alpha_bits);
            if (color_modes[i].is_float)
                TRACE(", Float");
            TRACE("\n");
        }
    }

    TRACE("Accumulation buffer sizes: { ");
    for (i = 0; i < ARRAY_SIZE(color_modes); i++)
    {
        if (renderer->accum_modes & color_modes[i].mode)
            TRACE("%d, ", color_modes[i].color_bits);
    }
    TRACE("}\n");

    TRACE("Depth buffer sizes: { ");
    for (i = 0; i < ARRAY_SIZE(depth_stencil_modes); i++)
    {
        if (renderer->depth_modes & depth_stencil_modes[i].mode)
            TRACE("%d, ", depth_stencil_modes[i].bits);
    }
    TRACE("}\n");

    TRACE("Stencil buffer sizes: { ");
    for (i = 0; i < ARRAY_SIZE(depth_stencil_modes); i++)
    {
        if (renderer->stencil_modes & depth_stencil_modes[i].mode)
            TRACE("%d, ", depth_stencil_modes[i].bits);
    }
    TRACE("}\n");

    TRACE("Max. Auxiliary Buffers: %d\n", renderer->max_aux_buffers);
    TRACE("Max. Sample Buffers: %d\n", renderer->max_sample_buffers);
    TRACE("Max. Samples: %d\n", renderer->max_samples);
    TRACE("Offscreen: %s\n", renderer->offscreen ? "YES" : "NO");
    TRACE("Accelerated: %s\n", renderer->accelerated ? "YES" : "NO");
    TRACE("Backing store: %s\n", renderer->backing_store ? "YES" : "NO");
    TRACE("Window: %s\n", renderer->window ? "YES" : "NO");
    TRACE("Online: %s\n", renderer->online ? "YES" : "NO");
}


static inline UInt64 code_for_pixel_format(const pixel_format* format)
{
    pixel_format_or_code pfc;

    pfc.code = 0;
    pfc.format = *format;
    return pfc.code;
}


static inline pixel_format pixel_format_for_code(UInt64 code)
{
    pixel_format_or_code pfc;

    pfc.code = code;
    return pfc.format;
}


static const char *debugstr_pf(const pixel_format *pf)
{
    return wine_dbg_sprintf("w/a %u/%u col %u%s/%u dp/stn/ac/ax/b/db/str %u/%u/%u/%u/%u/%u/%u samp %u/%u %017llx",
                            pf->window,
                            pf->accelerated,
                            color_modes[pf->color_mode].color_bits,
                            (color_modes[pf->color_mode].is_float ? "f" : ""),
                            color_modes[pf->color_mode].alpha_bits,
                            pf->depth_bits,
                            pf->stencil_bits,
                            pf->accum_mode ? color_modes[pf->accum_mode - 1].color_bits : 0,
                            pf->aux_buffers,
                            pf->backing_store,
                            pf->double_buffer,
                            pf->stereo,
                            pf->sample_buffers,
                            pf->samples,
                            code_for_pixel_format(pf));
}


static unsigned int best_color_mode(GLint modes, GLint color_size, GLint alpha_size, GLint color_float)
{
    int best = -1;
    int i;

    for (i = 0; i < ARRAY_SIZE(color_modes); i++)
    {
        if ((modes & color_modes[i].mode) &&
            color_modes[i].color_bits >= color_size &&
            color_modes[i].alpha_bits >= alpha_size &&
            !color_modes[i].is_float == !color_float)
        {
            if (best < 0) /* no existing best choice */
                best = i;
            else if (color_modes[i].color_bits == color_size &&
                     color_modes[i].alpha_bits == alpha_size) /* candidate is exact match */
            {
                /* prefer it over a best which isn't exact or which has a higher bpp */
                if (color_modes[best].color_bits != color_size ||
                    color_modes[best].alpha_bits != alpha_size ||
                    color_modes[i].bits_per_pixel < color_modes[best].bits_per_pixel)
                    best = i;
            }
            else if (color_modes[i].color_bits < color_modes[best].color_bits ||
                     (color_modes[i].color_bits == color_modes[best].color_bits &&
                      color_modes[i].alpha_bits < color_modes[best].alpha_bits)) /* prefer closer */
                best = i;
        }
    }

    if (best < 0)
    {
        /* Couldn't find a match.  Return first one that renderer supports. */
        for (i = 0; i < ARRAY_SIZE(color_modes); i++)
        {
            if (modes & color_modes[i].mode)
                return i;
        }
    }

    return best;
}


static unsigned int best_accum_mode(GLint modes, GLint accum_size)
{
    int best = -1;
    int i;

    for (i = 0; i < ARRAY_SIZE(color_modes); i++)
    {
        if ((modes & color_modes[i].mode) && color_modes[i].color_bits >= accum_size)
        {
            /* Prefer the fewest color bits, then prefer more alpha bits, then
               prefer more bits per pixel. */
            if (best < 0)
                best = i;
            else if (color_modes[i].color_bits < color_modes[best].color_bits)
                best = i;
            else if (color_modes[i].color_bits == color_modes[best].color_bits)
            {
                if (color_modes[i].alpha_bits > color_modes[best].alpha_bits)
                    best = i;
                else if (color_modes[i].alpha_bits == color_modes[best].alpha_bits &&
                         color_modes[i].bits_per_pixel > color_modes[best].bits_per_pixel)
                    best = i;
            }
        }
    }

    if (best < 0)
    {
        /* Couldn't find a match.  Return last one that renderer supports. */
        for (i = ARRAY_SIZE(color_modes) - 1; i >= 0; i--)
        {
            if (modes & color_modes[i].mode)
                return i;
        }
    }

    return best;
}


static void enum_renderer_pixel_formats(renderer_properties renderer, CFMutableArrayRef pixel_format_array,
                                        CFMutableSetRef pixel_format_set)
{
    CGLPixelFormatAttribute attribs[64] = {
        kCGLPFAMinimumPolicy,
        kCGLPFAClosestPolicy,
        kCGLPFARendererID, renderer.renderer_id,
        kCGLPFASingleRenderer,
    };
    int n = 5, n_stack[16], n_stack_idx = -1;
    unsigned int tried_pixel_formats = 0, failed_pixel_formats = 0, dupe_pixel_formats = 0,
                 new_pixel_formats = 0;
    pixel_format request;
    unsigned int double_buffer;
    unsigned int accelerated = renderer.accelerated;

    if (accelerated)
    {
        attribs[n++] = kCGLPFAAccelerated;
        attribs[n++] = kCGLPFANoRecovery;
    }
    else if (!allow_software_rendering)
    {
        TRACE("ignoring software renderer because AllowSoftwareRendering is off\n");
        return;
    }

    n_stack[++n_stack_idx] = n;
    for (double_buffer = 0; double_buffer <= 1; double_buffer++)
    {
        unsigned int aux;

        n = n_stack[n_stack_idx];

        if ((!double_buffer && !(renderer.buffer_modes & kCGLSingleBufferBit)) ||
            (double_buffer && !(renderer.buffer_modes & kCGLDoubleBufferBit)))
            continue;

        if (double_buffer)
            attribs[n++] = kCGLPFADoubleBuffer;
        memset(&request, 0, sizeof(request));
        request.accelerated = accelerated;
        request.double_buffer = double_buffer;

        /* Don't bother with in-between aux buffers values: either 0 or max. */
        n_stack[++n_stack_idx] = n;
        for (aux = 0; aux <= renderer.max_aux_buffers; aux += renderer.max_aux_buffers)
        {
            unsigned int color_mode;

            n = n_stack[n_stack_idx];

            attribs[n++] = kCGLPFAAuxBuffers;
            attribs[n++] = aux;
            request.aux_buffers = aux;

            n_stack[++n_stack_idx] = n;
            for (color_mode = 0; color_mode < ARRAY_SIZE(color_modes); color_mode++)
            {
                unsigned int depth_mode;

                n = n_stack[n_stack_idx];

                if (!(renderer.color_modes & color_modes[color_mode].mode))
                    continue;

                attribs[n++] = kCGLPFAColorSize;
                attribs[n++] = color_modes[color_mode].color_bits;
                attribs[n++] = kCGLPFAAlphaSize;
                attribs[n++] = color_modes[color_mode].alpha_bits;
                if (color_modes[color_mode].is_float)
                    attribs[n++] = kCGLPFAColorFloat;
                request.color_mode = color_mode;

                n_stack[++n_stack_idx] = n;
                for (depth_mode = 0; depth_mode < ARRAY_SIZE(depth_stencil_modes); depth_mode++)
                {
                    unsigned int stencil_mode;

                    n = n_stack[n_stack_idx];

                    if (!(renderer.depth_modes & depth_stencil_modes[depth_mode].mode))
                        continue;

                    attribs[n++] = kCGLPFADepthSize;
                    attribs[n++] = depth_stencil_modes[depth_mode].bits;
                    request.depth_bits = depth_stencil_modes[depth_mode].bits;

                    n_stack[++n_stack_idx] = n;
                    for (stencil_mode = 0; stencil_mode < ARRAY_SIZE(depth_stencil_modes); stencil_mode++)
                    {
                        unsigned int stereo;

                        n = n_stack[n_stack_idx];

                        if (!(renderer.stencil_modes & depth_stencil_modes[stencil_mode].mode))
                            continue;
                        if (accelerated && depth_stencil_modes[depth_mode].bits != 24 &&
                            depth_stencil_modes[depth_mode].bits != 32 && stencil_mode > 0)
                            continue;

                        attribs[n++] = kCGLPFAStencilSize;
                        attribs[n++] = depth_stencil_modes[stencil_mode].bits;
                        request.stencil_bits = depth_stencil_modes[stencil_mode].bits;

                        /* FIXME: Could trim search space a bit here depending on GPU.
                                  For ATI Radeon HD 4850, kCGLRGBA16161616Bit implies stereo-capable. */
                        n_stack[++n_stack_idx] = n;
                        for (stereo = 0; stereo <= 1; stereo++)
                        {
                            int accum_mode;

                            n = n_stack[n_stack_idx];

                            if ((!stereo && !(renderer.buffer_modes & kCGLMonoscopicBit)) ||
                                (stereo && !(renderer.buffer_modes & kCGLStereoscopicBit)))
                                continue;

                            if (stereo)
                                attribs[n++] = kCGLPFAStereo;
                            request.stereo = stereo;

                            /* Starts at -1 for a 0 accum size */
                            n_stack[++n_stack_idx] = n;
                            for (accum_mode = -1; accum_mode < (int) ARRAY_SIZE(color_modes); accum_mode++)
                            {
                                unsigned int target_pass;

                                n = n_stack[n_stack_idx];

                                if (accum_mode >= 0)
                                {
                                    if (!(renderer.accum_modes & color_modes[accum_mode].mode))
                                        continue;

                                    attribs[n++] = kCGLPFAAccumSize;
                                    attribs[n++] = color_modes[accum_mode].color_bits;
                                    request.accum_mode = accum_mode + 1;
                                }
                                else
                                    request.accum_mode = 0;

                                n_stack[++n_stack_idx] = n;
                                for (target_pass = 0; target_pass <= accelerated; target_pass++)
                                {
                                    unsigned int samples, max_samples;

                                    n = n_stack[n_stack_idx];

                                    attribs[n++] = kCGLPFAWindow;
                                    request.window = 1;

                                    /* FIXME: Could trim search space a bit here depending on GPU.
                                              For Nvidia GeForce 8800 GT, limited to 4 samples for color_bits >= 128.
                                              For ATI Radeon HD 4850, can't multi-sample for color_bits >= 64. */
                                    n_stack[++n_stack_idx] = n;
                                    max_samples = renderer.max_sample_buffers ? max(1, renderer.max_samples) : 1;
                                    for (samples = 1; samples <= max_samples; samples *= 2)
                                    {
                                        unsigned int backing_store, min_backing_store, max_backing_store;

                                        n = n_stack[n_stack_idx];

                                        if (samples > 1)
                                        {
                                            attribs[n++] = kCGLPFASampleBuffers;
                                            attribs[n++] = renderer.max_sample_buffers;
                                            attribs[n++] = kCGLPFASamples;
                                            attribs[n++] = samples;
                                            request.sample_buffers = renderer.max_sample_buffers;
                                            request.samples = samples;
                                        }
                                        else
                                            request.sample_buffers = request.samples = 0;

                                        if (renderer.backing_store && double_buffer)
                                        {
                                            /* The software renderer seems to always preserve the backing store, whether
                                               we ask for it or not.  So don't bother not asking for it. */
                                            min_backing_store = accelerated ? 0 : 1;
                                            max_backing_store = 1;
                                        }
                                        else
                                            min_backing_store = max_backing_store = 0;
                                        n_stack[++n_stack_idx] = n;
                                        for (backing_store = min_backing_store; backing_store <= max_backing_store; backing_store++)
                                        {
                                            CGLPixelFormatObj pix;
                                            GLint virtualScreens;
                                            CGLError err;

                                            n = n_stack[n_stack_idx];

                                            if (backing_store)
                                                attribs[n++] = kCGLPFABackingStore;
                                            request.backing_store = backing_store;

                                            attribs[n] = 0;

                                            err = CGLChoosePixelFormat(attribs, &pix, &virtualScreens);
                                            if (err == kCGLNoError && pix)
                                            {
                                                pixel_format pf;
                                                GLint value, color_size, alpha_size, color_float;
                                                UInt64 pf_code;
                                                CFNumberRef code_object;
                                                BOOL dupe;

                                                memset(&pf, 0, sizeof(pf));

                                                if (CGLDescribePixelFormat(pix, 0, kCGLPFAAccelerated, &value) == kCGLNoError)
                                                    pf.accelerated = value;
                                                if (CGLDescribePixelFormat(pix, 0, kCGLPFAAuxBuffers, &value) == kCGLNoError)
                                                    pf.aux_buffers = value;
                                                if (CGLDescribePixelFormat(pix, 0, kCGLPFADepthSize, &value) == kCGLNoError)
                                                    pf.depth_bits = value;
                                                if (CGLDescribePixelFormat(pix, 0, kCGLPFADoubleBuffer, &value) == kCGLNoError)
                                                    pf.double_buffer = value;
                                                if (pf.double_buffer &&
                                                    CGLDescribePixelFormat(pix, 0, kCGLPFABackingStore, &value) == kCGLNoError)
                                                    pf.backing_store = value;
                                                if (CGLDescribePixelFormat(pix, 0, kCGLPFASampleBuffers, &value) == kCGLNoError)
                                                    pf.sample_buffers = value;
                                                if (pf.sample_buffers &&
                                                    CGLDescribePixelFormat(pix, 0, kCGLPFASamples, &value) == kCGLNoError)
                                                    pf.samples = value;
                                                if (CGLDescribePixelFormat(pix, 0, kCGLPFAStencilSize, &value) == kCGLNoError)
                                                    pf.stencil_bits = value;
                                                if (CGLDescribePixelFormat(pix, 0, kCGLPFAStereo, &value) == kCGLNoError)
                                                    pf.stereo = value;
                                                if (CGLDescribePixelFormat(pix, 0, kCGLPFAWindow, &value) == kCGLNoError)
                                                    pf.window = value;

                                                if (CGLDescribePixelFormat(pix, 0, kCGLPFAColorSize, &color_size) != kCGLNoError)
                                                    color_size = 0;
                                                if (CGLDescribePixelFormat(pix, 0, kCGLPFAAlphaSize, &alpha_size) != kCGLNoError)
                                                    alpha_size = 0;
                                                if (CGLDescribePixelFormat(pix, 0, kCGLPFAColorFloat, &color_float) != kCGLNoError)
                                                    color_float = 0;
                                                pf.color_mode = best_color_mode(renderer.color_modes, color_size, alpha_size, color_float);

                                                if (CGLDescribePixelFormat(pix, 0, kCGLPFAAccumSize, &value) == kCGLNoError && value)
                                                    pf.accum_mode = best_accum_mode(renderer.accum_modes, value) + 1;

                                                CGLReleasePixelFormat(pix);

                                                pf_code = code_for_pixel_format(&pf);

                                                code_object = CFNumberCreate(NULL, kCFNumberSInt64Type, &pf_code);
                                                if ((dupe = CFSetContainsValue(pixel_format_set, code_object)))
                                                    dupe_pixel_formats++;
                                                else
                                                {
                                                    CFSetAddValue(pixel_format_set, code_object);
                                                    CFArrayAppendValue(pixel_format_array, code_object);
                                                    new_pixel_formats++;
                                                }
                                                CFRelease(code_object);

                                                if (pf_code == code_for_pixel_format(&request))
                                                    TRACE("%s%s\n", debugstr_pf(&pf), dupe ? " (duplicate)" : "");
                                                else
                                                {
                                                    TRACE("%s remapped from %s%s\n", debugstr_pf(&pf), debugstr_pf(&request),
                                                          dupe ? " (duplicate)" : "");
                                                }
                                            }
                                            else
                                            {
                                                failed_pixel_formats++;
                                                TRACE("%s failed request err %d %s\n", debugstr_pf(&request), err, err ? CGLErrorString(err) : "");
                                            }

                                            tried_pixel_formats++;
                                        }

                                        n_stack_idx--;
                                    }

                                    n_stack_idx--;
                                }

                                n_stack_idx--;
                            }

                            n_stack_idx--;
                        }

                        n_stack_idx--;
                    }

                    n_stack_idx--;
                }

                n_stack_idx--;
            }

            n_stack_idx--;
        }

        n_stack_idx--;
    }

    n_stack_idx--;

    TRACE("Number of pixel format attribute combinations: %u\n", tried_pixel_formats);
    TRACE(" Number which failed to choose a pixel format: %u\n", failed_pixel_formats);
    TRACE("   Number which chose redundant pixel formats: %u\n", dupe_pixel_formats);
    TRACE("Number of new pixel formats for this renderer: %u\n", new_pixel_formats);
}


/* The docs for WGL_ARB_pixel_format say:
    Indices are assigned to pixel formats in the following order:
    1. Accelerated pixel formats that are displayable
    2. Accelerated pixel formats that are displayable and which have
       extended attributes
    3. Generic pixel formats
    4. Accelerated pixel formats that are non displayable
 */
static int pixel_format_category(pixel_format pf)
{
    /* non-displayable */
    if (!pf.window)
        return 4;

    /* non-accelerated a.k.a. software a.k.a. generic */
    if (!pf.accelerated)
        return 3;

    /* extended attributes that can't be represented in PIXELFORMATDESCRIPTOR */
    if (color_modes[pf.color_mode].is_float)
        return 2;

    /* accelerated, displayable, no extended attributes */
    return 1;
}


static CFComparisonResult pixel_format_comparator(const void *val1, const void *val2, void *context)
{
    CFNumberRef number1 = val1;
    CFNumberRef number2 = val2;
    UInt64 code1, code2;
    pixel_format pf1, pf2;
    int category1, category2;

    CFNumberGetValue(number1, kCFNumberLongLongType, &code1);
    CFNumberGetValue(number2, kCFNumberLongLongType, &code2);
    pf1 = pixel_format_for_code(code1);
    pf2 = pixel_format_for_code(code2);
    category1 = pixel_format_category(pf1);
    category2 = pixel_format_category(pf2);

    if (category1 < category2)
        return kCFCompareLessThan;
    if (category1 > category2)
        return kCFCompareGreaterThan;

    /* Within a category, sort the "best" formats toward the front since that's
       what wglChoosePixelFormatARB() has to do.  The ordering implemented here
       matches at least one Windows 7 machine's behavior.
     */
    /* Accelerated before unaccelerated. */
    if (pf1.accelerated && !pf2.accelerated)
        return kCFCompareLessThan;
    if (!pf1.accelerated && pf2.accelerated)
        return kCFCompareGreaterThan;

    /* Explicit color mode ordering. */
    if (color_modes[pf1.color_mode].color_ordering < color_modes[pf2.color_mode].color_ordering)
        return kCFCompareLessThan;
    if (color_modes[pf1.color_mode].color_ordering > color_modes[pf2.color_mode].color_ordering)
        return kCFCompareGreaterThan;

    /* Fewer samples before more samples. */
    if (pf1.samples < pf2.samples)
        return kCFCompareLessThan;
    if (pf1.samples > pf2.samples)
        return kCFCompareGreaterThan;

    /* Monoscopic before stereoscopic.  (This is a guess.) */
    if (!pf1.stereo && pf2.stereo)
        return kCFCompareLessThan;
    if (pf1.stereo && !pf2.stereo)
        return kCFCompareGreaterThan;

    /* Single buffered before double buffered. */
    if (!pf1.double_buffer && pf2.double_buffer)
        return kCFCompareLessThan;
    if (pf1.double_buffer && !pf2.double_buffer)
        return kCFCompareGreaterThan;

    /* Possibly-optimized double buffering before backing-store-preserving
       double buffering. */
    if (!pf1.backing_store && pf2.backing_store)
        return kCFCompareLessThan;
    if (pf1.backing_store && !pf2.backing_store)
        return kCFCompareGreaterThan;

    /* Bigger depth buffer before smaller depth buffer. */
    if (pf1.depth_bits > pf2.depth_bits)
        return kCFCompareLessThan;
    if (pf1.depth_bits < pf2.depth_bits)
        return kCFCompareGreaterThan;

    /* Smaller stencil buffer before bigger stencil buffer. */
    if (pf1.stencil_bits < pf2.stencil_bits)
        return kCFCompareLessThan;
    if (pf1.stencil_bits > pf2.stencil_bits)
        return kCFCompareGreaterThan;

    /* Smaller alpha bits before larger alpha bits. */
    if (color_modes[pf1.color_mode].alpha_bits < color_modes[pf2.color_mode].alpha_bits)
        return kCFCompareLessThan;
    if (color_modes[pf1.color_mode].alpha_bits > color_modes[pf2.color_mode].alpha_bits)
        return kCFCompareGreaterThan;

    /* Smaller accum buffer before larger accum buffer.  (This is a guess.) */
    if (pf1.accum_mode)
    {
        if (pf2.accum_mode)
        {
            if (color_modes[pf1.accum_mode - 1].color_bits - color_modes[pf1.accum_mode - 1].alpha_bits <
                color_modes[pf2.accum_mode - 1].color_bits - color_modes[pf2.accum_mode - 1].alpha_bits)
                return kCFCompareLessThan;
            if (color_modes[pf1.accum_mode - 1].color_bits - color_modes[pf1.accum_mode - 1].alpha_bits >
                color_modes[pf2.accum_mode - 1].color_bits - color_modes[pf2.accum_mode - 1].alpha_bits)
                return kCFCompareGreaterThan;

            if (color_modes[pf1.accum_mode - 1].bits_per_pixel < color_modes[pf2.accum_mode - 1].bits_per_pixel)
                return kCFCompareLessThan;
            if (color_modes[pf1.accum_mode - 1].bits_per_pixel > color_modes[pf2.accum_mode - 1].bits_per_pixel)
                return kCFCompareGreaterThan;

            if (color_modes[pf1.accum_mode - 1].alpha_bits < color_modes[pf2.accum_mode - 1].alpha_bits)
                return kCFCompareLessThan;
            if (color_modes[pf1.accum_mode - 1].alpha_bits > color_modes[pf2.accum_mode - 1].alpha_bits)
                return kCFCompareGreaterThan;
        }
        else
            return kCFCompareGreaterThan;
    }
    else if (pf2.accum_mode)
        return kCFCompareLessThan;

    /* Fewer auxiliary buffers before more auxiliary buffers.  (This is a guess.) */
    if (pf1.aux_buffers < pf2.aux_buffers)
        return kCFCompareLessThan;
    if (pf1.aux_buffers > pf2.aux_buffers)
        return kCFCompareGreaterThan;

    /* If we get here, arbitrarily sort based on code. */
    if (code1 < code2)
        return kCFCompareLessThan;
    if (code1 > code2)
        return kCFCompareGreaterThan;
    return kCFCompareEqualTo;
}


static UINT macdrv_init_pixel_formats(UINT *onscreen_count)
{
    CGLRendererInfoObj renderer_info;
    GLint rendererCount;
    CGLError err;
    CFMutableSetRef pixel_format_set;
    CFMutableArrayRef pixel_format_array;
    int i;
    CFRange range;

    TRACE("()\n");

    err = CGLQueryRendererInfo(CGDisplayIDToOpenGLDisplayMask(CGMainDisplayID()), &renderer_info, &rendererCount);
    if (err)
    {
        WARN("CGLQueryRendererInfo failed (%d) %s\n", err, CGLErrorString(err));
        return 0;
    }

    pixel_format_set = CFSetCreateMutable(NULL, 0, &kCFTypeSetCallBacks);
    if (!pixel_format_set)
    {
        WARN("CFSetCreateMutable failed\n");
        CGLDestroyRendererInfo(renderer_info);
        return 0;
    }

    pixel_format_array = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
    if (!pixel_format_array)
    {
        WARN("CFArrayCreateMutable failed\n");
        CFRelease(pixel_format_set);
        CGLDestroyRendererInfo(renderer_info);
        return 0;
    }

    for (i = 0; i < rendererCount; i++)
    {
        renderer_properties renderer;

        get_renderer_properties(renderer_info, i, &renderer);
        if (TRACE_ON(wgl))
        {
            TRACE("renderer_properties %d:\n", i);
            dump_renderer(&renderer);
        }

        enum_renderer_pixel_formats(renderer, pixel_format_array, pixel_format_set);
    }

    CFRelease(pixel_format_set);
    CGLDestroyRendererInfo(renderer_info);

    range = CFRangeMake(0, CFArrayGetCount(pixel_format_array));
    if (range.length)
    {
        pixel_formats = malloc(range.length * sizeof(*pixel_formats));
        if (pixel_formats)
        {
            CFArraySortValues(pixel_format_array, range, pixel_format_comparator, NULL);
            for (i = 0; i < range.length; i++)
            {
                CFNumberRef number = CFArrayGetValueAtIndex(pixel_format_array, i);
                UInt64 code;

                CFNumberGetValue(number, kCFNumberLongLongType, &code);
                pixel_formats[i] = pixel_format_for_code(code);
                if (pixel_formats[i].window)
                    nb_displayable_formats++;
            }

            nb_formats = range.length;
            TRACE("Total number of unique pixel formats: %d\n", nb_formats);
        }
        else
        {
            WARN("failed to allocate pixel format list\n");
            nb_formats = 0;
        }
    }
    else
        WARN("got no pixel formats\n");

    CFRelease(pixel_format_array);

    *onscreen_count = nb_displayable_formats;
    return nb_formats;
}


static inline BOOL is_valid_pixel_format(int format)
{
    return format > 0 && format <= nb_formats;
}


static inline BOOL is_displayable_pixel_format(int format)
{
    return format > 0 && format <= nb_displayable_formats;
}


static const pixel_format *get_pixel_format(int format, BOOL allow_nondisplayable)
{
    /* Check if the pixel format is valid. Note that it is legal to pass an invalid
     * format in case of probing the number of pixel formats.
     */
    if (is_valid_pixel_format(format) && (is_displayable_pixel_format(format) || allow_nondisplayable))
    {
        TRACE("Returning format %d\n", format);
        return &pixel_formats[format - 1];
    }
    return NULL;
}

/* WINESKIN: a Mac without an accelerated renderer for its main display, such as a virtual machine,
   renders in software rather than not at all. */
static BOOL software_only;

static BOOL has_accelerated_renderer(void)
{
    CGLPixelFormatAttribute attribs[] =
    {
        kCGLPFADisplayMask, CGDisplayIDToOpenGLDisplayMask(CGMainDisplayID()), kCGLPFAAccelerated, 0,
    };
    CGLPixelFormatObj pix;
    GLint screens;

    if (CGLChoosePixelFormat(attribs, &pix, &screens) || !pix) return FALSE;
    CGLReleasePixelFormat(pix);
    return TRUE;
}

static CGLContextObj init_context(CGLOpenGLProfile profile)
{
    CGLPixelFormatAttribute attribs[] =
    {
        kCGLPFADisplayMask, CGDisplayIDToOpenGLDisplayMask(CGMainDisplayID()),
        /* WINESKIN: without an accelerated renderer, the software renderer is probed. */
        /* kCGLPFAAccelerated, kCGLPFAOpenGLProfile, (CGLPixelFormatAttribute)profile, 0, */
        kCGLPFAOpenGLProfile, (CGLPixelFormatAttribute)profile,
        software_only ? 0 : kCGLPFAAccelerated, 0,
    };
    CGLPixelFormatObj pix;
    CGLContextObj context;
    GLint screens;
    CGLError err;

    if ((err = CGLChoosePixelFormat(attribs, &pix, &screens)) || !pix)
    {
        WARN("CGLChoosePixelFormat() failed with error %d %s\n", err, CGLErrorString(err));
        return NULL;
    }
    if ((err = CGLCreateContext(pix, NULL, &context)) || !context)
    {
        WARN("CGLCreateContext() failed with error %d %s\n", err, CGLErrorString(err));
        context = NULL;
    }
    CGLReleasePixelFormat(pix);

    if ((err = CGLSetCurrentContext(context)))
    {
        WARN("CGLSetCurrentContext() failed with error %d %s\n", err, CGLErrorString(err));
        CGLReleaseContext(context);
        return NULL;
    }

    return context;
}

static BOOL init_gl_info(void)
{
    static const char legacy_extensions[] = " WGL_EXT_extensions_string";
    static const char legacy_ext_swap_control[] = " WGL_EXT_swap_control";

    CGLContextObj context;
    CGLContextObj old_context = CGLGetCurrentContext();
    const char *str;
    size_t length;

    if (!(context = init_context(kCGLOGLPVersion_Legacy))) return FALSE;
    str = (const char*)pglGetString(GL_EXTENSIONS);
    length = strlen(str) + sizeof(legacy_extensions);
    if (allow_vsync)
        length += strlen(legacy_ext_swap_control);
    gl_info.glExtensions = malloc(length);
    strcpy(gl_info.glExtensions, str);
    strcat(gl_info.glExtensions, legacy_extensions);
    if (allow_vsync)
        strcat(gl_info.glExtensions, legacy_ext_swap_control);

    pglGetIntegerv(GL_MAX_VIEWPORT_DIMS, gl_info.max_viewport_dims);

    str = (const char*)pglGetString(GL_VERSION);
    sscanf(str, "%d.%d", &gl_info.max_major, &gl_info.max_minor);
    TRACE("GL version   : %s\n", str);
    TRACE("GL renderer  : %s\n", pglGetString(GL_RENDERER));

    CGLSetCurrentContext(old_context);
    CGLReleaseContext(context);
    core_profile = kCGLOGLPVersion_Legacy;

    if (!(context = init_context(kCGLOGLPVersion_GL3_Core))) return TRUE;
    str = (const char*)pglGetString(GL_VERSION);
    TRACE("GL3_Core context version: %s\n", str);
    sscanf(str, "%d.%d", &gl_info.max_major, &gl_info.max_minor);
    CGLSetCurrentContext(old_context);
    CGLReleaseContext(context);
    core_profile = kCGLOGLPVersion_GL3_Core;

    if (!(context = init_context(kCGLOGLPVersion_GL4_Core))) return TRUE;
    str = (const char*)pglGetString(GL_VERSION);
    TRACE("GL4_Core context version: %s\n", str);
    sscanf(str, "%d.%d", &gl_info.max_major, &gl_info.max_minor);
    CGLSetCurrentContext(old_context);
    CGLReleaseContext(context);
    core_profile = kCGLOGLPVersion_GL4_Core;

    return TRUE;
}

static BOOL macdrv_surface_create(struct client_surface *client, int format, struct opengl_drawable **drawable)
{
    TRACE("client %s, format %d, drawable %p\n", debugstr_client_surface(client), format, drawable);
    return !!(*drawable = opengl_drawable_create(&macdrv_surface_funcs, format, client, NULL));
}

static void macdrv_surface_destroy(struct opengl_drawable *base)
{
    TRACE("drawable %s\n", debugstr_opengl_drawable(base));
}

/* WINESKIN: a window's buffers swapped by a presenter (cocoa_present_gl.m). One thread can destroy the window while another
 * presents to it: the pointer is read and cleared under the mutex, and who presents holds a reference. */
static pthread_mutex_t presenter_mutex = PTHREAD_MUTEX_INITIALIZER;

static BOOL drawable_presents_framebuffer(struct opengl_drawable *drawable)
{
    struct macdrv_client_surface *surface;

    if (!drawable->client) return FALSE;
    surface = impl_from_client_surface(drawable->client);
    return surface->presents_framebuffer && !surface->remote;
}

/* A reference to the drawable's presenter, which its first swap makes; NULL once the window is gone. */
static struct macdrv_gl_presenter *drawable_presenter(struct opengl_drawable *drawable)
{
    struct macdrv_client_surface *surface = impl_from_client_surface(drawable->client);
    struct macdrv_gl_presenter *presenter;

    pthread_mutex_lock(&presenter_mutex);
    if (!surface->presenter && !surface->detached) surface->presenter = macdrv_gl_presenter_create(surface->cocoa_view);
    if ((presenter = surface->presenter)) macdrv_gl_presenter_retain(presenter);
    pthread_mutex_unlock(&presenter_mutex);
    return presenter;
}

void macdrv_opengl_surface_detach(struct macdrv_client_surface *surface)
{
    struct macdrv_gl_presenter *presenter;

    pthread_mutex_lock(&presenter_mutex);
    presenter = surface->presenter;
    surface->presenter = NULL;
    surface->detached = TRUE;
    pthread_mutex_unlock(&presenter_mutex);
    macdrv_gl_presenter_destroy(presenter);
}

/* WINESKIN: whether a presenter swaps a new window drawable's buffers, where one can show what the drawable would: whole
 * frames of an opaque surface with 8 bits a colour. The program then draws into a framebuffer surface (win32u). Formats
 * with multisampling, stereo, accumulation or auxiliary buffers or a copying swap draw into the window themselves.
 * It is on in 64-bit processes (swap_thread); the Mac Driver setting SwapThread=y or n sets it for both kinds, and
 * WINESKIN_SWAP_THREAD=0 or 1 in the environment goes before the setting. */
static BOOL macdrv_surface_presents_framebuffer(struct opengl_drawable *drawable)
{
    const pixel_format *pf = &pixel_formats[drawable->format - 1];
    const struct color_mode *mode = &color_modes[pf->color_mode];
    struct macdrv_client_surface *surface;
    static int enabled = -1;

    if (enabled < 0)
    {
        const char *env = getenv("WINESKIN_SWAP_THREAD");
        enabled = env && *env ? atoi(env) : swap_thread;
    }
    if (!enabled || !drawable->client || gl_surface_mode != GL_SURFACE_IN_FRONT_OPAQUE) return FALSE;
    if (!pf->double_buffer || pf->backing_store || pf->stereo || pf->sample_buffers || pf->accum_mode || pf->aux_buffers)
        return FALSE;
    if (mode->is_float || mode->red_bits != 8) return FALSE;

    surface = impl_from_client_surface(drawable->client);
    if (surface->remote || !surface->cocoa_view) return FALSE;
    TRACE("%s\n", debugstr_opengl_drawable(drawable));
    return surface->presents_framebuffer = TRUE;
}

static void macdrv_context_select_drawable(struct macdrv_context *context, struct opengl_drawable *drawable)
{
    GLint enabled;

    TRACE("context %p, drawable %s\n", context, debugstr_opengl_drawable(drawable));

    if (drawable && drawable->client)
    {
        struct macdrv_client_surface *surface = impl_from_client_surface(drawable->client);
        RECT rect = surface->client.virtual_rect;
        /* WINESKIN: see remote_gl.c */
        if (surface->remote)
        {
            macdrv_remote_gl_make_current(context->context, surface->remote);
            return;
        }
        macdrv_remote_gl_forget(context->context); /* WINESKIN */
        if (surface->presents_framebuffer) /* WINESKIN: see cocoa_present_gl.m */
        {
            macdrv_gl_presenter_make_current(context->context);
            return;
        }
        macdrv_make_context_current(context->context, surface->cocoa_view, cgrect_from_rect(rect));
        return;
    }

    /* WINESKIN: see macdrv_remote_gl_context_attached() */
    if (macdrv_remote_gl_context_attached(context->context)) return;

    if (CGLIsEnabled(context->base.host_context, kCGLCESurfaceBackingSize, &enabled) != kCGLNoError) enabled = 0;
    if (enabled) CGLDisable(context->base.host_context, kCGLCESurfaceBackingSize);
    macdrv_context_backing_size_disabled(context->context); /* WINESKIN */
    macdrv_make_context_current(context->context, NULL, CGRectNull);
}


/***********************************************************************
 *              macdrv_opengl_surface_moved
 *
 * WINESKIN: see client_surface_check_moved() in window.c. Called with win32u's client surface lock held.
 */
void macdrv_opengl_surface_moved(struct client_surface *client)
{
    struct macdrv_context *context = macdrv_context_from_opengl_context(NtCurrentTeb()->glReserved2);
    struct opengl_drawable *draw, *read;

    if (!context) return;
    draw = context->base.draw;
    read = context->base.read;
    if (!(draw && draw->client == client) && !(read && read->client == client)) return;

    TRACE("context %p follows %s\n", context, debugstr_client_surface(client));
    macdrv_context_select_drawable(context, draw);
}


/**********************************************************************
 *              set_swap_interval
 */
static BOOL set_swap_interval(struct macdrv_context *context, long interval)
{
    CGLError err;

    /* if (!allow_vsync || !context->base.draw->client) interval = 0; */
    /* WINESKIN: win32u's internal context (a framebuffer surface flushing the drawable it presents through) has none */
    if (!allow_vsync || !context->base.draw || !context->base.draw->client) interval = 0;

    if (interval < 0) interval = -interval;
    if (context->swap_interval == interval) return TRUE;

    /* In theory, for single-buffered contexts, there's no such thing as a swap
       so the swap interval shouldn't matter.  But OS X will synchronize flushes
       of single-buffered contexts if the interval is set to non-zero. */
    if (interval && !pixel_formats[context->base.attrs.format - 1].double_buffer)
        interval = 0;

    /* WINESKIN: with PacedVerticalSync the buffer swap itself doesn't wait for the display: the context
       paces its swaps to it (-[WineOpenGLContext wine_paceToDisplay:]). Not a context with a backing store
       (a copy swap, D3DSWAPEFFECT_COPY: Game Maker 8): its swap copies the frame into the surface the window
       server shows, between two refreshes it is seen half copied (tearing, composited too), and the copy
       waits for the display. */
    {
        BOOL paced = paced_vertical_sync && !pixel_formats[context->base.attrs.format - 1].backing_store;
        GLint host_interval = paced ? 0 : interval;

        macdrv_set_opengl_context_swap_interval(context->context, interval, paced);

        err = CGLSetParameter(context->base.host_context, kCGLCPSwapInterval, &host_interval);
    }
    /* err = CGLSetParameter(context->base.host_context, kCGLCPSwapInterval, (GLint*)&interval); */
    if (err != kCGLNoError)
        WARN("CGLSetParameter(kCGLCPSwapInterval) failed; error %d %s\n", err, CGLErrorString(err));
    context->swap_interval = interval;

    return err == kCGLNoError;
}


/**********************************************************************
 *              get_iokit_display_property
 */
static BOOL get_iokit_display_property(CGLRendererInfoObj renderer_info, GLint renderer, CFStringRef property, GLuint* value)
{
    GLint accelerated;
    GLint display_mask;
    int i;

    if (!get_renderer_property(renderer_info, renderer, kCGLRPAccelerated, &accelerated) || !accelerated)
    {
        TRACE("assuming unaccelerated renderers don't have IOKit properties\n");
        return FALSE;
    }

    if (!get_renderer_property(renderer_info, renderer, kCGLRPDisplayMask, &display_mask))
    {
        WARN("failed to get kCGLRPDisplayMask\n");
        return FALSE;
    }

    for (i = 0; i < sizeof(GLint) * 8; i++)
    {
        GLint this_display_mask = (GLint)(1U << i);
        if (this_display_mask & display_mask)
        {
            CGDirectDisplayID display_id = CGOpenGLDisplayMaskToDisplayID(this_display_mask);
            io_service_t service;
            CFDataRef data;
            uint32_t prop_value;

            if (!display_id)
                continue;
            service = CGDisplayIOServicePort(display_id);
            if (!service)
            {
                WARN("CGDisplayIOServicePort(%u) failed\n", display_id);
                continue;
            }

            data = IORegistryEntrySearchCFProperty(service, kIOServicePlane, property, NULL,
                                                   kIORegistryIterateRecursively | kIORegistryIterateParents);
            if (!data)
            {
                WARN("IORegistryEntrySearchCFProperty(%s) failed for display %u\n", debugstr_cf(property), display_id);
                continue;
            }
            if (CFGetTypeID(data) != CFDataGetTypeID())
            {
                WARN("property %s is not a data object: %s\n", debugstr_cf(property), debugstr_cf(data));
                CFRelease(data);
                continue;
            }
            if (CFDataGetLength(data) != sizeof(prop_value))
            {
                WARN("%s data for display %u has unexpected length %llu\n", debugstr_cf(property), display_id,
                     (unsigned long long)CFDataGetLength(data));
                CFRelease(data);
                continue;
            }

            CFDataGetBytes(data, CFRangeMake(0, sizeof(prop_value)), (UInt8*)&prop_value);
            CFRelease(data);
            *value = prop_value;
            return TRUE;
        }
    }

    return FALSE;
}


/**********************************************************************
 *              create_pixel_format_for_renderer
 *
 * Helper for macdrv_wglQueryRendererIntegerWINE().  Caller is
 * responsible for releasing the pixel format object.
 */
static CGLPixelFormatObj create_pixel_format_for_renderer(CGLRendererInfoObj renderer_info, GLint renderer, BOOL core)
{
    GLint renderer_id;
    CGLPixelFormatAttribute attrs[] = {
        kCGLPFARendererID, 0,
        kCGLPFASingleRenderer,
        0, 0, /* reserve spots for kCGLPFAOpenGLProfile, kCGLOGLPVersion_3_2_Core */
        0
    };
    CGError err;
    CGLPixelFormatObj pixel_format;
    GLint virtual_screens;

    if (core)
    {
        attrs[3] = kCGLPFAOpenGLProfile;
        attrs[4] = (CGLPixelFormatAttribute)kCGLOGLPVersion_3_2_Core;
    }

    if (!get_renderer_property(renderer_info, renderer, kCGLRPRendererID, &renderer_id))
        return NULL;

    attrs[1] = renderer_id;
    err = CGLChoosePixelFormat(attrs, &pixel_format, &virtual_screens);
    if (err != kCGLNoError)
        pixel_format = NULL;
    return pixel_format;
}


/**********************************************************************
 *              map_renderer_index
 *
 * We can't create pixel formats for all renderers listed.  For example,
 * in a dual-GPU system, the integrated GPU is typically unavailable
 * when the discrete GPU is active.
 *
 * This function conceptually creates a list of "good" renderers from the
 * list of all renderers.  It treats the input "renderer" parameter as an
 * index into that list of good renderers and returns the corresponding
 * index into the list of all renderers.
 */
static GLint map_renderer_index(CGLRendererInfoObj renderer_info, GLint renderer_count, GLint renderer)
{
    GLint good_count, i;

    good_count = 0;
    for (i = 0; i < renderer_count; i++)
    {
        CGLPixelFormatObj pix = create_pixel_format_for_renderer(renderer_info, i, FALSE);
        if (pix)
        {
            CGLReleasePixelFormat(pix);
            good_count++;
            if (good_count > renderer)
                break;
        }
        else
            TRACE("skipping bad renderer %d\n", i);
    }

    TRACE("mapped requested renderer %d to index %d\n", renderer, i);
    return i;
}


/**********************************************************************
 *              get_gl_string
 */
static const char* get_gl_string(CGLPixelFormatObj pixel_format, GLenum name)
{
    const char* ret = NULL;
    CGLContextObj context, old_context;
    CGLError err;

    err = CGLCreateContext(pixel_format, NULL, &context);
    if (err == kCGLNoError && context)
    {
        old_context = CGLGetCurrentContext();
        err = CGLSetCurrentContext(context);
        if (err == kCGLNoError)
        {
            ret = (const char*)pglGetString(name);
            CGLSetCurrentContext(old_context);
        }
        else
            WARN("CGLSetCurrentContext failed: %d %s\n", err, CGLErrorString(err));
        CGLReleaseContext(context);
    }
    else
        WARN("CGLCreateContext failed: %d %s\n", err, CGLErrorString(err));

    return ret;
}


/**********************************************************************
 *              get_fallback_renderer_version
 */
static void get_fallback_renderer_version(GLuint *value)
{
    BOOL got_it = FALSE;
    CFURLRef url = CFURLCreateWithFileSystemPath(NULL, CFSTR("/System/Library/Frameworks/OpenGL.framework"),
                                                 kCFURLPOSIXPathStyle, TRUE);
    if (url)
    {
        CFBundleRef bundle = CFBundleCreate(NULL, url);
        CFRelease(url);
        if (bundle)
        {
            CFStringRef version = CFBundleGetValueForInfoDictionaryKey(bundle, kCFBundleVersionKey);
            if (version && CFGetTypeID(version) == CFStringGetTypeID())
            {
                size_t len = CFStringGetMaximumSizeForEncoding(CFStringGetLength(version), kCFStringEncodingUTF8);
                char* buf = malloc(len);
                if (buf && CFStringGetCString(version, buf, len, kCFStringEncodingUTF8))
                {
                    unsigned int major, minor, bugfix;
                    int count = sscanf(buf, "%u.%u.%u", &major, &minor, &bugfix);
                    if (count >= 2)
                    {
                        value[0] = major;
                        value[1] = minor;
                        if (count == 3)
                            value[2] = bugfix;
                        else
                            value[2] = 0;
                        got_it = TRUE;
                    }
                }
                free(buf);
            }
            CFRelease(bundle);
        }
    }

    if (!got_it)
    {
        /* Use the version of the OpenGL framework from OS X 10.6, which is the
           earliest version that the Mac driver supports. */
        value[0] = 1;
        value[1] = 6;
        value[2] = 14;
    }
}


/**********************************************************************
 *              parse_renderer_version
 *
 * Get the renderer version from the OpenGL version string.  Assumes
 * the string is of the form
 * <GL major>.<GL minor>[.<GL bugfix>] <vendor>-<major>.<minor>[.<bugfix>]
 * where major, minor, and bugfix are what we're interested in.  This
 * form for the vendor specific information is not generally applicable,
 * but seems reliable on OS X.
 */
static BOOL parse_renderer_version(const char* version, GLuint *value)
{
    const char* p = strchr(version, ' ');
    int count;
    unsigned int major, minor, bugfix;

    if (p) p = strchr(p + 1, '-');
    if (!p) return FALSE;

    count = sscanf(p + 1, "%u.%u.%u", &major, &minor, &bugfix);
    if (count < 2)
        return FALSE;

    value[0] = major;
    value[1] = minor;
    if (count == 3)
        value[2] = bugfix;
    else
        value[2] = 0;

    return TRUE;
}


/**********************************************************************
 *              query_renderer_integer
 */
static BOOL query_renderer_integer(CGLRendererInfoObj renderer_info, GLint renderer, GLenum attribute, GLuint *value)
{
    BOOL ret = FALSE;
    CGLError err;

    if (TRACE_ON(wgl))
    {
        GLint renderer_id;
        if (!get_renderer_property(renderer_info, renderer, kCGLRPRendererID, &renderer_id))
            renderer_id = 0;
        TRACE("renderer %d (ID 0x%08x) attribute 0x%04x value %p\n", renderer, renderer_id, attribute, value);
    }

    switch (attribute)
    {
        case WGL_RENDERER_ACCELERATED_WINE:
            if (!get_renderer_property(renderer_info, renderer, kCGLRPAccelerated, (GLint*)value))
                break;
            *value = !!*value;
            ret = TRUE;
            TRACE("WGL_RENDERER_ACCELERATED_WINE -> %u\n", *value);
            break;

        case WGL_RENDERER_DEVICE_ID_WINE:
            ret = get_iokit_display_property(renderer_info, renderer, CFSTR("device-id"), value);
            if (!ret)
            {
                *value = 0xffffffff;
                ret = TRUE;
            }
            TRACE("WGL_RENDERER_DEVICE_ID_WINE -> 0x%04x\n", *value);
            break;

        case WGL_RENDERER_OPENGL_COMPATIBILITY_PROFILE_VERSION_WINE:
        case WGL_RENDERER_OPENGL_CORE_PROFILE_VERSION_WINE:
        {
            BOOL core = (attribute == WGL_RENDERER_OPENGL_CORE_PROFILE_VERSION_WINE);
            CGLPixelFormatObj pixel_format = create_pixel_format_for_renderer(renderer_info, renderer, core);

            if (pixel_format)
            {
                const char* version = get_gl_string(pixel_format, GL_VERSION);

                CGLReleasePixelFormat(pixel_format);
                if (version)
                {
                    unsigned int major, minor;

                    if (sscanf(version, "%u.%u", &major, &minor) == 2)
                    {
                        value[0] = major;
                        value[1] = minor;
                        ret = TRUE;
                    }
                }
            }

            if (!ret)
            {
                value[0] = value[1] = 0;
                ret = TRUE;
            }
            TRACE("%s -> %u.%u\n", core ? "WGL_RENDERER_OPENGL_CORE_PROFILE_VERSION_WINE" :
                  "WGL_RENDERER_OPENGL_COMPATIBILITY_PROFILE_VERSION_WINE", value[0], value[1]);
            break;
        }

        case WGL_RENDERER_PREFERRED_PROFILE_WINE:
        {
            CGLPixelFormatObj pixel_format = create_pixel_format_for_renderer(renderer_info, renderer, TRUE);

            if (pixel_format)
            {
                CGLReleasePixelFormat(pixel_format);
                *value = WGL_CONTEXT_CORE_PROFILE_BIT_ARB;
                TRACE("WGL_RENDERER_PREFERRED_PROFILE_WINE -> WGL_CONTEXT_CORE_PROFILE_BIT_ARB (0x%04x)\n", *value);
            }
            else
            {
                *value = WGL_CONTEXT_COMPATIBILITY_PROFILE_BIT_ARB;
                TRACE("WGL_RENDERER_PREFERRED_PROFILE_WINE -> WGL_CONTEXT_COMPATIBILITY_PROFILE_BIT_ARB (0x%04x)\n", *value);
            }
            ret = TRUE;
            break;
        }

        case WGL_RENDERER_UNIFIED_MEMORY_ARCHITECTURE_WINE:
            /* FIXME: no API to query this */
            *value = 0;
            ret = TRUE;
            TRACE("WGL_RENDERER_UNIFIED_MEMORY_ARCHITECTURE_WINE -> %u\n", *value);
            break;

        case WGL_RENDERER_VENDOR_ID_WINE:
            ret = get_iokit_display_property(renderer_info, renderer, CFSTR("vendor-id"), value);
            if (!ret)
            {
                *value = 0xffffffff;
                ret = TRUE;
            }
            TRACE("WGL_RENDERER_VENDOR_ID_WINE -> 0x%04x\n", *value);
            break;

        case WGL_RENDERER_VERSION_WINE:
        {
            CGLPixelFormatObj pixel_format = create_pixel_format_for_renderer(renderer_info, renderer, TRUE);

            if (!pixel_format)
                pixel_format = create_pixel_format_for_renderer(renderer_info, renderer, FALSE);
            if (pixel_format)
            {
                const char* version = get_gl_string(pixel_format, GL_VERSION);

                CGLReleasePixelFormat(pixel_format);
                if (version)
                    ret = parse_renderer_version(version, value);
            }

            if (!ret)
            {
                get_fallback_renderer_version(value);
                ret = TRUE;
            }
            TRACE("WGL_RENDERER_VERSION_WINE -> %u.%u.%u\n", value[0], value[1], value[2]);
            break;
        }

        case WGL_RENDERER_VIDEO_MEMORY_WINE:
            err = CGLDescribeRenderer(renderer_info, renderer, kCGLRPVideoMemoryMegabytes, (GLint*)value);
            if (err != kCGLNoError && err != kCGLBadProperty)
                WARN("CGLDescribeRenderer(kCGLRPVideoMemoryMegabytes) failed: %d %s\n", err, CGLErrorString(err));
            if (err != kCGLNoError)
            {
                if (get_renderer_property(renderer_info, renderer, kCGLRPVideoMemory, (GLint*)value))
                    *value /= 1024 * 1024;
                else
                    *value = 0;
            }
            ret = TRUE;
            TRACE("WGL_RENDERER_VIDEO_MEMORY_WINE -> %uMB\n", *value);
            break;

        default:
            FIXME("unrecognized attribute 0x%04x\n", attribute);
            break;
    }

    return ret;
}


/**********************************************************************
 *              macdrv_glCopyColorTable
 *
 * Hook into glCopyColorTable as part of the implementation of
 * wglMakeContextCurrentARB.  If the context has a separate readable,
 * temporarily make that current, do glCopyColorTable, and then set it
 * back to the drawable.  This is modeled after what Mesa GLX's Apple
 * implementation does.
 */
static void macdrv_glCopyColorTable(GLenum target, GLenum internalformat, GLint x, GLint y,
                                    GLsizei width)
{
    struct macdrv_context *context = macdrv_context_from_opengl_context(NtCurrentTeb()->glReserved2);
    struct opengl_drawable *draw = context->base.draw, *read = context->base.read;

    if (draw != read) macdrv_context_select_drawable(context, read);
    pglCopyColorTable(target, internalformat, x, y, width);
    if (draw != read) macdrv_context_select_drawable(context, draw);
}


/**********************************************************************
 *              macdrv_glCopyPixels
 *
 * Hook into glCopyPixels as part of the implementation of
 * wglMakeContextCurrentARB.  If the context has a separate readable,
 * temporarily make that current, do glCopyPixels, and then set it back
 * to the drawable.  This is modeled after what Mesa GLX's Apple
 * implementation does.
 */
static void macdrv_glCopyPixels(GLint x, GLint y, GLsizei width, GLsizei height, GLenum type)
{
    struct macdrv_context *context = macdrv_context_from_opengl_context(NtCurrentTeb()->glReserved2);
    struct opengl_drawable *draw = context->base.draw, *read = context->base.read;

    if (draw != read) macdrv_context_select_drawable(context, read);
    pglCopyPixels(x, y, width, height, type);
    if (draw != read) macdrv_context_select_drawable(context, draw);
}

/* WINESKIN: swaps the drawable's buffers, on the context or through the drawable's presenter. */
static void present_drawable(struct macdrv_context *context, struct opengl_drawable *drawable)
{
    struct macdrv_gl_presenter *presenter;

    if (!drawable_presents_framebuffer(drawable))
    {
        macdrv_flush_opengl_context(context->context);
        return;
    }
    if (!(presenter = drawable_presenter(drawable))) return;
    macdrv_gl_presenter_present(presenter, context->context, cgrect_from_rect(drawable->client->virtual_rect),
                                allow_vsync ? abs(drawable->interval) : 0);
    macdrv_gl_presenter_release(presenter);
}

static void macdrv_surface_flush(struct opengl_drawable *base, UINT flags)
{
    struct macdrv_context *context = macdrv_context_from_opengl_context(NtCurrentTeb()->glReserved2);

    TRACE("%s flags %#x\n", debugstr_opengl_drawable(base), flags);

    if (!context) return;
    if ((flags & GL_FLUSH_INTERVAL) && !drawable_presents_framebuffer(base)) set_swap_interval(context, base->interval); /* WINESKIN: presenter */
    if (flags & GL_FLUSH_UPDATED) macdrv_context_select_drawable(context, base);
    if (flags & GL_FLUSH_PRESENT)
    {
        present_drawable(context, base); /* WINESKIN */
        client_surface_present(base->client);
    }
}


/**********************************************************************
 *              macdrv_glGetString
 *
 * Hook into glGetString in order to return some legacy WGL extensions
 * that couldn't be advertised via the standard
 * WGL_ARB_extensions_string mechanism. Some programs, especially
 * older ones, expect to find certain older extensions, such as
 * WGL_EXT_extensions_string itself, in the standard GL extensions
 * string, and won't query any other WGL extensions unless they find
 * that particular extension there.
 */
static const GLubyte *macdrv_glGetString(GLenum name)
{
    if (name == GL_EXTENSIONS && gl_info.glExtensions)
        return (const GLubyte *)gl_info.glExtensions;
    /* WINESKIN: GLSL 1.30 on a legacy context presented as 3.0 (macdrv_glShaderSource()) */
    else if (name == GL_SHADING_LANGUAGE_VERSION && current_legacy_context())
        return (const GLubyte *)"1.30";
    else
        return pglGetString(name);
}


/**********************************************************************
 *              macdrv_glReadPixels
 *
 * Hook into glReadPixels as part of the implementation of
 * wglMakeContextCurrentARB.  If the context has a separate readable,
 * temporarily make that current, do glReadPixels, and then set it back
 * to the drawable.  This is modeled after what Mesa GLX's Apple
 * implementation does.
 */
static void macdrv_glReadPixels(GLint x, GLint y, GLsizei width, GLsizei height,
                                GLenum format, GLenum type, void *pixels)
{
    struct macdrv_context *context = macdrv_context_from_opengl_context(NtCurrentTeb()->glReserved2);
    struct opengl_drawable *draw = context->base.draw, *read = context->base.read;

    if (draw != read) macdrv_context_select_drawable(context, read);
    pglReadPixels(x, y, width, height, format, type, pixels);
    if (draw != read) macdrv_context_select_drawable(context, draw);
}


/* WINESKIN: see BUFFER_NAME_BATCH */
static void macdrv_glGenBuffers(GLsizei n, GLuint *buffers)
{
    struct opengl_context *base = NtCurrentTeb()->glReserved2;
    struct macdrv_context *context;

    if (!base || n <= 0 || n > BUFFER_NAME_BATCH)
    {
        pglGenBuffers(n, buffers);
        return;
    }
    context = macdrv_context_from_opengl_context(base);
    if (context->buffer_name_count < n)
    {
        pglGenBuffers(BUFFER_NAME_BATCH - context->buffer_name_count, context->buffer_names + context->buffer_name_count);
        context->buffer_name_count = BUFFER_NAME_BATCH;
    }
    context->buffer_name_count -= n;
    memcpy(buffers, context->buffer_names + context->buffer_name_count, n * sizeof(*buffers));
}


/* WINESKIN: OpenGL 3.0 on a legacy context. macOS has no compatibility profile above 2.1, and its 2.1 context has
 * almost all that 3.0 adds as extensions (~/WineskinTests/sketchup/legacy-ext.txt). win32u presents some legacy
 * contexts as 3.0 (win32u_context_create(), opengl_context_init()). macOS's 2.1 context has no entry for a 3.0 name (a
 * call faults in GLEngine), so on such a context the 3.0 functions that 2.1 has under other names call those names,
 * glMapBufferRange(), glFlushMappedBufferRange() and glClearBuffer*() are made of 2.1 calls, glGet*() answers the
 * four values only 3.0 has, vertex array objects are the context's own (macdrv_glBindVertexArray()), and shaders of
 * GLSL 1.30 are compiled as GLSL 1.20 (macdrv_glShaderSource()). On any other context the same names call the host's
 * functions (~/WineskinTests/sketchup/gl30probe.c). current_legacy_context() is the current context if it is
 * presented as 3.0, current_legacy_host_context() if its host context is a legacy one, whatever version it shows. */
static inline struct macdrv_context *current_legacy_context(void)
{
    struct opengl_context *base = NtCurrentTeb()->glReserved2;

    return base && base->legacy_gl30 ? macdrv_context_from_opengl_context(base) : NULL;
}

static inline struct macdrv_context *current_legacy_host_context(void)
{
    struct opengl_context *base = NtCurrentTeb()->glReserved2;
    struct macdrv_context *context;

    if (!base) return NULL;
    context = macdrv_context_from_opengl_context(base);
    return context->legacy_host ? context : NULL;
}

/* name, legacy name, parameters, arguments */
#define LEGACY_GL30_VOID_FUNCS \
    X(glColorMaski, glColorMaskIndexedEXT, (GLuint index, GLboolean r, GLboolean g, GLboolean b, GLboolean a), (index, r, g, b, a)) \
    X(glGetBooleani_v, glGetBooleanIndexedvEXT, (GLenum target, GLuint index, GLboolean *data), (target, index, data)) \
    X(glGetIntegeri_v, glGetIntegerIndexedvEXT, (GLenum target, GLuint index, GLint *data), (target, index, data)) \
    X(glEnablei, glEnableIndexedEXT, (GLenum target, GLuint index), (target, index)) \
    X(glDisablei, glDisableIndexedEXT, (GLenum target, GLuint index), (target, index)) \
    X(glBeginTransformFeedback, glBeginTransformFeedbackEXT, (GLenum mode), (mode)) \
    X(glEndTransformFeedback, glEndTransformFeedbackEXT, (void), ()) \
    X(glBindBufferRange, glBindBufferRangeEXT, (GLenum target, GLuint index, GLuint buffer, GLintptr offset, GLsizeiptr size), \
            (target, index, buffer, offset, size)) \
    X(glBindBufferBase, glBindBufferBaseEXT, (GLenum target, GLuint index, GLuint buffer), (target, index, buffer)) \
    X(glTransformFeedbackVaryings, glTransformFeedbackVaryingsEXT, \
            (GLuint program, GLsizei count, const GLchar *const *varyings, GLenum mode), (program, count, varyings, mode)) \
    X(glGetTransformFeedbackVarying, glGetTransformFeedbackVaryingEXT, (GLuint program, GLuint index, GLsizei size, \
            GLsizei *length, GLsizei *var_size, GLenum *type, GLchar *name), (program, index, size, length, var_size, type, name)) \
    X(glClampColor, glClampColorARB, (GLenum target, GLenum clamp), (target, clamp)) \
    X(glBeginConditionalRender, glBeginConditionalRenderNV, (GLuint id, GLenum mode), (id, mode)) \
    X(glEndConditionalRender, glEndConditionalRenderNV, (void), ()) \
    X(glVertexAttribIPointer, glVertexAttribIPointerEXT, (GLuint index, GLint size, GLenum type, GLsizei stride, \
            const void *pointer), (index, size, type, stride, pointer)) \
    X(glGetVertexAttribIiv, glGetVertexAttribIivEXT, (GLuint index, GLenum pname, GLint *params), (index, pname, params)) \
    X(glGetVertexAttribIuiv, glGetVertexAttribIuivEXT, (GLuint index, GLenum pname, GLuint *params), (index, pname, params)) \
    X(glVertexAttribI1i, glVertexAttribI1iEXT, (GLuint index, GLint x), (index, x)) \
    X(glVertexAttribI2i, glVertexAttribI2iEXT, (GLuint index, GLint x, GLint y), (index, x, y)) \
    X(glVertexAttribI3i, glVertexAttribI3iEXT, (GLuint index, GLint x, GLint y, GLint z), (index, x, y, z)) \
    X(glVertexAttribI4i, glVertexAttribI4iEXT, (GLuint index, GLint x, GLint y, GLint z, GLint w), (index, x, y, z, w)) \
    X(glVertexAttribI1ui, glVertexAttribI1uiEXT, (GLuint index, GLuint x), (index, x)) \
    X(glVertexAttribI2ui, glVertexAttribI2uiEXT, (GLuint index, GLuint x, GLuint y), (index, x, y)) \
    X(glVertexAttribI3ui, glVertexAttribI3uiEXT, (GLuint index, GLuint x, GLuint y, GLuint z), (index, x, y, z)) \
    X(glVertexAttribI4ui, glVertexAttribI4uiEXT, (GLuint index, GLuint x, GLuint y, GLuint z, GLuint w), (index, x, y, z, w)) \
    X(glVertexAttribI1iv, glVertexAttribI1ivEXT, (GLuint index, const GLint *v), (index, v)) \
    X(glVertexAttribI2iv, glVertexAttribI2ivEXT, (GLuint index, const GLint *v), (index, v)) \
    X(glVertexAttribI3iv, glVertexAttribI3ivEXT, (GLuint index, const GLint *v), (index, v)) \
    X(glVertexAttribI4iv, glVertexAttribI4ivEXT, (GLuint index, const GLint *v), (index, v)) \
    X(glVertexAttribI1uiv, glVertexAttribI1uivEXT, (GLuint index, const GLuint *v), (index, v)) \
    X(glVertexAttribI2uiv, glVertexAttribI2uivEXT, (GLuint index, const GLuint *v), (index, v)) \
    X(glVertexAttribI3uiv, glVertexAttribI3uivEXT, (GLuint index, const GLuint *v), (index, v)) \
    X(glVertexAttribI4uiv, glVertexAttribI4uivEXT, (GLuint index, const GLuint *v), (index, v)) \
    X(glVertexAttribI4bv, glVertexAttribI4bvEXT, (GLuint index, const GLbyte *v), (index, v)) \
    X(glVertexAttribI4sv, glVertexAttribI4svEXT, (GLuint index, const GLshort *v), (index, v)) \
    X(glVertexAttribI4ubv, glVertexAttribI4ubvEXT, (GLuint index, const GLubyte *v), (index, v)) \
    X(glVertexAttribI4usv, glVertexAttribI4usvEXT, (GLuint index, const GLushort *v), (index, v)) \
    X(glGetUniformuiv, glGetUniformuivEXT, (GLuint program, GLint location, GLuint *params), (program, location, params)) \
    X(glUniform1ui, glUniform1uiEXT, (GLint location, GLuint v0), (location, v0)) \
    X(glUniform2ui, glUniform2uiEXT, (GLint location, GLuint v0, GLuint v1), (location, v0, v1)) \
    X(glUniform3ui, glUniform3uiEXT, (GLint location, GLuint v0, GLuint v1, GLuint v2), (location, v0, v1, v2)) \
    X(glUniform4ui, glUniform4uiEXT, (GLint location, GLuint v0, GLuint v1, GLuint v2, GLuint v3), (location, v0, v1, v2, v3)) \
    X(glUniform1uiv, glUniform1uivEXT, (GLint location, GLsizei count, const GLuint *value), (location, count, value)) \
    X(glUniform2uiv, glUniform2uivEXT, (GLint location, GLsizei count, const GLuint *value), (location, count, value)) \
    X(glUniform3uiv, glUniform3uivEXT, (GLint location, GLsizei count, const GLuint *value), (location, count, value)) \
    X(glUniform4uiv, glUniform4uivEXT, (GLint location, GLsizei count, const GLuint *value), (location, count, value)) \
    X(glTexParameterIiv, glTexParameterIivEXT, (GLenum target, GLenum pname, const GLint *params), (target, pname, params)) \
    X(glTexParameterIuiv, glTexParameterIuivEXT, (GLenum target, GLenum pname, const GLuint *params), (target, pname, params)) \
    X(glGetTexParameterIiv, glGetTexParameterIivEXT, (GLenum target, GLenum pname, GLint *params), (target, pname, params)) \
    X(glGetTexParameterIuiv, glGetTexParameterIuivEXT, (GLenum target, GLenum pname, GLuint *params), (target, pname, params))

/* name, legacy name, return type, parameters, arguments */
#define LEGACY_GL30_RET_FUNCS \
    R(glIsEnabledi, glIsEnabledIndexedEXT, GLboolean, (GLenum target, GLuint index), (target, index))

#define X(name, legacy, params, args) \
    static PFN_##name p_##name; \
    static PFN_##legacy p_##legacy; \
    static void macdrv_##name params \
    { \
        if (current_legacy_context()) p_##legacy args; \
        else p_##name args; \
    }
LEGACY_GL30_VOID_FUNCS
#undef X

#define R(name, legacy, type, params, args) \
    static PFN_##name p_##name; \
    static PFN_##legacy p_##legacy; \
    static type macdrv_##name params \
    { \
        if (current_legacy_context()) return p_##legacy args; \
        return p_##name args; \
    }
LEGACY_GL30_RET_FUNCS
#undef R

#define LEGACY_GL30_OTHER_FUNCS \
    L(glMapBufferRange) \
    L(glFlushMappedBufferRange) \
    L(glUnmapBuffer) \
    L(glMapBuffer) \
    L(glBufferData) \
    L(glGetBufferParameteriv) \
    L(glBufferParameteriAPPLE) \
    L(glFlushMappedBufferRangeAPPLE) \
    L(glClearBufferiv) \
    L(glClearBufferuiv) \
    L(glClearBufferfv) \
    L(glClearBufferfi) \
    L(glClear) \
    L(glClearColor) \
    L(glClearColorIiEXT) \
    L(glClearColorIuiEXT) \
    L(glClearDepth) \
    L(glClearStencil) \
    L(glGetFloatv) \
    L(glGetBooleanv) \
    L(glGetDoublev) \
    L(glDrawBuffer) \
    L(glDrawBuffers) \
    L(glGetStringi) \
    L(glGetInteger64v) \
    L(glGetQueryObjectiv) \
    L(glGetAttachedShaders) \
    L(glIsShader)

/* macdrv_glBindVertexArray() */
#define LEGACY_VAO_FUNCS \
    L(glGenVertexArrays) \
    L(glBindVertexArray) \
    L(glDeleteVertexArrays) \
    L(glIsVertexArray) \
    L(glGenVertexArraysAPPLE) \
    L(glBindVertexArrayAPPLE) \
    L(glDeleteVertexArraysAPPLE) \
    L(glIsVertexArrayAPPLE)

#define L(fn) static PFN_##fn p_##fn;
LEGACY_GL30_OTHER_FUNCS
LEGACY_VAO_FUNCS
#undef L

/* the range mapped through glMapBufferRange() on a legacy context, by target */
static struct legacy_map *legacy_map_entry(struct macdrv_context *context, GLenum target, BOOL add)
{
    unsigned int i;

    for (i = 0; i < context->legacy_map_count; ++i)
        if (context->legacy_maps[i].target == target) return &context->legacy_maps[i];
    if (!add || context->legacy_map_count == ARRAY_SIZE(context->legacy_maps)) return NULL;
    context->legacy_maps[context->legacy_map_count].target = target;
    return &context->legacy_maps[context->legacy_map_count++];
}

/* glMapBufferRange() on a legacy context maps the whole buffer and returns the range's place in it. APPLE_flush_buffer_range
 * gives the explicit flushes (GL_BUFFER_FLUSHING_UNMAP_APPLE off) and unsynchronized maps (GL_BUFFER_SERIALIZED_MODIFY_APPLE
 * off), which glUnmapBuffer() turns back on; GL_MAP_INVALIDATE_BUFFER_BIT gives the buffer new storage first. */
static void *macdrv_glMapBufferRange(GLenum target, GLintptr offset, GLsizeiptr length, GLbitfield access)
{
    struct macdrv_context *context;
    struct legacy_map *map;
    GLenum mode;
    char *ptr;

    if (!(context = current_legacy_context())) return p_glMapBufferRange(target, offset, length, access);

    if (access & GL_MAP_INVALIDATE_BUFFER_BIT)
    {
        GLint size, usage;

        p_glGetBufferParameteriv(target, GL_BUFFER_SIZE, &size);
        p_glGetBufferParameteriv(target, GL_BUFFER_USAGE, &usage);
        p_glBufferData(target, size, NULL, usage);
    }
    if ((access & (GL_MAP_READ_BIT | GL_MAP_WRITE_BIT)) == (GL_MAP_READ_BIT | GL_MAP_WRITE_BIT)) mode = GL_READ_WRITE;
    else if (access & GL_MAP_READ_BIT) mode = GL_READ_ONLY;
    else mode = GL_WRITE_ONLY;
    p_glBufferParameteriAPPLE(target, GL_BUFFER_SERIALIZED_MODIFY_APPLE, !(access & GL_MAP_UNSYNCHRONIZED_BIT));
    p_glBufferParameteriAPPLE(target, GL_BUFFER_FLUSHING_UNMAP_APPLE, !(access & GL_MAP_FLUSH_EXPLICIT_BIT));
    if (!(ptr = p_glMapBuffer(target, mode))) return NULL;
    if ((map = legacy_map_entry(context, target, TRUE))) map->offset = offset;
    return ptr + offset;
}

static void macdrv_glFlushMappedBufferRange(GLenum target, GLintptr offset, GLsizeiptr length)
{
    struct macdrv_context *context;
    struct legacy_map *map;

    if (!(context = current_legacy_context()))
    {
        p_glFlushMappedBufferRange(target, offset, length);
        return;
    }
    map = legacy_map_entry(context, target, FALSE);
    p_glFlushMappedBufferRangeAPPLE(target, (map ? map->offset : 0) + offset, length);
}

static GLboolean macdrv_glUnmapBuffer(GLenum target)
{
    struct macdrv_context *context;
    struct legacy_map *map;
    GLboolean ret;

    ret = p_glUnmapBuffer(target);
    if ((context = current_legacy_context()) && (map = legacy_map_entry(context, target, FALSE)))
    {
        p_glBufferParameteriAPPLE(target, GL_BUFFER_SERIALIZED_MODIFY_APPLE, GL_TRUE);
        p_glBufferParameteriAPPLE(target, GL_BUFFER_FLUSHING_UNMAP_APPLE, GL_TRUE);
        *map = context->legacy_maps[--context->legacy_map_count];
    }
    return ret;
}

/* glClearBuffer*() of a colour buffer on a legacy context: glClear() with that buffer the only draw buffer, under its
 * own colour mask; the clear colour comes back afterwards (an integer one has no query in 2.1 and stays). */
static void legacy_clear_colour(GLint drawbuffer, const GLfloat *f, const GLint *i, const GLuint *u)
{
    GLint draw_buffers[16], buffer, max = 1, count = 0, n;
    GLboolean mask[4], mask0[4];
    GLfloat colour[4];

    pglGetIntegerv(GL_MAX_DRAW_BUFFERS, &max);
    if (drawbuffer < 0 || drawbuffer >= max || max > ARRAY_SIZE(draw_buffers)) return;
    for (n = 0; n < max; ++n)
    {
        pglGetIntegerv(GL_DRAW_BUFFER0 + n, &draw_buffers[n]);
        if (draw_buffers[n] != GL_NONE) count = n + 1;
    }
    if ((buffer = draw_buffers[drawbuffer]) == GL_NONE) return;

    p_glGetBooleanIndexedvEXT(GL_COLOR_WRITEMASK, drawbuffer, mask);
    p_glGetBooleanIndexedvEXT(GL_COLOR_WRITEMASK, 0, mask0);
    p_glDrawBuffer(buffer);
    p_glColorMaskIndexedEXT(0, mask[0], mask[1], mask[2], mask[3]);
    if (f)
    {
        p_glGetFloatv(GL_COLOR_CLEAR_VALUE, colour);
        p_glClearColor(f[0], f[1], f[2], f[3]);
        p_glClear(GL_COLOR_BUFFER_BIT);
        p_glClearColor(colour[0], colour[1], colour[2], colour[3]);
    }
    else
    {
        if (i) p_glClearColorIiEXT(i[0], i[1], i[2], i[3]);
        else p_glClearColorIuiEXT(u[0], u[1], u[2], u[3]);
        p_glClear(GL_COLOR_BUFFER_BIT);
    }
    p_glColorMaskIndexedEXT(0, mask0[0], mask0[1], mask0[2], mask0[3]);
    if (count <= 1) p_glDrawBuffer(count ? draw_buffers[0] : GL_NONE);
    else p_glDrawBuffers(count, (const GLenum *)draw_buffers);
}

static void legacy_clear_depth_stencil(const GLfloat *depth, const GLint *stencil)
{
    GLfloat old_depth = 1.0f;
    GLint old_stencil = 0;

    if (depth)
    {
        p_glGetFloatv(GL_DEPTH_CLEAR_VALUE, &old_depth);
        p_glClearDepth(*depth);
    }
    if (stencil)
    {
        pglGetIntegerv(GL_STENCIL_CLEAR_VALUE, &old_stencil);
        p_glClearStencil(*stencil);
    }
    p_glClear((depth ? GL_DEPTH_BUFFER_BIT : 0) | (stencil ? GL_STENCIL_BUFFER_BIT : 0));
    if (depth) p_glClearDepth(old_depth);
    if (stencil) p_glClearStencil(old_stencil);
}

static void macdrv_glClearBufferfv(GLenum buffer, GLint drawbuffer, const GLfloat *value)
{
    if (!current_legacy_context()) p_glClearBufferfv(buffer, drawbuffer, value);
    else if (buffer == GL_COLOR) legacy_clear_colour(drawbuffer, value, NULL, NULL);
    else if (buffer == GL_DEPTH && !drawbuffer) legacy_clear_depth_stencil(value, NULL);
}

static void macdrv_glClearBufferiv(GLenum buffer, GLint drawbuffer, const GLint *value)
{
    if (!current_legacy_context()) p_glClearBufferiv(buffer, drawbuffer, value);
    else if (buffer == GL_COLOR) legacy_clear_colour(drawbuffer, NULL, value, NULL);
    else if (buffer == GL_STENCIL && !drawbuffer) legacy_clear_depth_stencil(NULL, value);
}

static void macdrv_glClearBufferuiv(GLenum buffer, GLint drawbuffer, const GLuint *value)
{
    if (!current_legacy_context()) p_glClearBufferuiv(buffer, drawbuffer, value);
    else if (buffer == GL_COLOR) legacy_clear_colour(drawbuffer, NULL, NULL, value);
}

static void macdrv_glClearBufferfi(GLenum buffer, GLint drawbuffer, GLfloat depth, GLint stencil)
{
    if (!current_legacy_context()) p_glClearBufferfi(buffer, drawbuffer, depth, stencil);
    else if (buffer == GL_DEPTH_STENCIL && !drawbuffer) legacy_clear_depth_stencil(&depth, &stencil);
}

/* the program's name of the vertex array object bound on a legacy host context (macdrv_glBindVertexArray()); the host
 * has the binding, which glPopClientAttrib() restores too */
static GLuint legacy_vertex_array_binding(struct macdrv_context *context)
{
    GLint host = 0;
    unsigned int i;

    pglGetIntegerv(GL_VERTEX_ARRAY_BINDING_APPLE, &host);
    for (i = 0; host && i < context->vao_count; ++i)
        if (context->vaos[i].host == host) return context->vaos[i].name;
    return 0;
}

/* The four values of a glGet*() that 3.0 adds and 2.1 has under no name. opengl32 answers them from the context's own
 * attributes after asking the driver, and a 2.1 context would take the name for an error (GL_INVALID_ENUM). The bound
 * vertex array object of a legacy host context is the program's name of it. */
static BOOL legacy_gl30_value(GLenum pname, GLint *value)
{
    struct macdrv_context *context;

    if (pname == GL_VERTEX_ARRAY_BINDING && (context = current_legacy_host_context()))
    {
        *value = legacy_vertex_array_binding(context);
        return TRUE;
    }
    if (!current_legacy_context()) return FALSE;
    switch (pname)
    {
    case GL_MAJOR_VERSION: *value = 3; return TRUE;
    case GL_MINOR_VERSION: *value = 0; return TRUE;
    case GL_CONTEXT_FLAGS: *value = 0; return TRUE;
    case GL_NUM_EXTENSIONS: *value = 0; return TRUE;
    }
    return FALSE;
}

static void macdrv_glGetIntegerv(GLenum pname, GLint *data)
{
    GLint value;

    if (legacy_gl30_value(pname, &value)) *data = value;
    else pglGetIntegerv(pname, data);
}

static void macdrv_glGetBooleanv(GLenum pname, GLboolean *data)
{
    GLint value;

    if (legacy_gl30_value(pname, &value)) *data = value != 0;
    else p_glGetBooleanv(pname, data);
}

static void macdrv_glGetFloatv(GLenum pname, GLfloat *data)
{
    GLint value;

    if (legacy_gl30_value(pname, &value)) *data = value;
    else p_glGetFloatv(pname, data);
}

static void macdrv_glGetDoublev(GLenum pname, GLdouble *data)
{
    GLint value;

    if (legacy_gl30_value(pname, &value)) *data = value;
    else p_glGetDoublev(pname, data);
}

static void macdrv_glGetInteger64v(GLenum pname, GLint64 *data)
{
    GLint value;

    if (legacy_gl30_value(pname, &value)) *data = value;
    else p_glGetInteger64v(pname, data);
}

/* opengl32 answers GL_EXTENSIONS itself, the one name 3.0 has */
static const GLubyte *macdrv_glGetStringi(GLenum name, GLuint index)
{
    if (current_legacy_context()) return NULL;
    return p_glGetStringi(name, index);
}

/* WINESKIN: vertex array objects on a legacy host context. Its arrays are APPLE_vertex_array_object ones, which belong
 * to the share group, and win32u creates every context in its root context's share group: a context would see the
 * arrays of every other context, and a new context's first array would not be 1. Arrays are not shared on Windows. Each
 * legacy host context has names of its own here, given out from 1 up, each for an APPLE array made when the name is
 * first bound (a name glGenVertexArrays() gave names no array until then); the arrays go with the context. The APPLE
 * functions use the same names: binding an APPLE name nobody generated makes it, as that extension says, while
 * glBindVertexArray() of such a name is GL_INVALID_OPERATION. */
static struct legacy_vao *find_legacy_vao(struct macdrv_context *context, GLuint name, unsigned int *pos)
{
    unsigned int lo = 0, hi = context->vao_count;

    while (lo < hi)
    {
        unsigned int mid = (lo + hi) / 2;
        if (context->vaos[mid].name == name)
        {
            if (pos) *pos = mid;
            return &context->vaos[mid];
        }
        if (context->vaos[mid].name < name) lo = mid + 1;
        else hi = mid;
    }
    if (pos) *pos = lo;
    return NULL;
}

static struct legacy_vao *add_legacy_vao(struct macdrv_context *context, GLuint name)
{
    struct legacy_vao *vao;
    unsigned int pos;

    if ((vao = find_legacy_vao(context, name, &pos))) return vao;
    if (context->vao_count == context->vao_size)
    {
        unsigned int size = context->vao_size ? context->vao_size * 2 : 16;
        struct legacy_vao *vaos = realloc(context->vaos, size * sizeof(*vaos));
        if (!vaos) return NULL;
        context->vaos = vaos;
        context->vao_size = size;
    }
    memmove(context->vaos + pos + 1, context->vaos + pos, (context->vao_count - pos) * sizeof(*context->vaos));
    context->vao_count++;
    context->vaos[pos].name = name;
    context->vaos[pos].host = 0;
    return &context->vaos[pos];
}

/* a name above every name in use, or the first free one */
static GLuint new_legacy_vao_name(struct macdrv_context *context)
{
    GLuint name = context->vao_count ? context->vaos[context->vao_count - 1].name + 1 : 1;
    unsigned int i;

    if (name) return name;
    for (i = 0, name = 1; i < context->vao_count && context->vaos[i].name == name; ++i, ++name) {}
    return name;
}

/* the error a call gives that GL has no 2.1 call for: GL_INVALID_OPERATION, from a query of an object that is never a
 * query (name 0), which changes nothing */
static void legacy_invalid_operation(void)
{
    GLint value;

    p_glGetQueryObjectiv(0, GL_QUERY_RESULT_AVAILABLE, &value);
}

static void legacy_gen_vertex_arrays(struct macdrv_context *context, GLsizei n, GLuint *arrays)
{
    struct legacy_vao *vao;
    GLsizei i;

    if (n < 0)
    {
        p_glGenVertexArraysAPPLE(n, arrays);  /* GL_INVALID_VALUE */
        return;
    }
    for (i = 0; i < n; ++i)
    {
        GLuint name = new_legacy_vao_name(context);
        if (!(vao = add_legacy_vao(context, name)))
        {
            ERR("out of memory\n");
            return;
        }
        arrays[i] = name;
    }
}

static void legacy_bind_vertex_array(struct macdrv_context *context, GLuint array, BOOL apple)
{
    struct legacy_vao *vao = NULL;

    if (array && !(vao = find_legacy_vao(context, array, NULL)))
    {
        if (!apple)
        {
            legacy_invalid_operation();
            return;
        }
        if (!(vao = add_legacy_vao(context, array)))
        {
            ERR("out of memory\n");
            return;
        }
    }
    if (vao && !vao->host) p_glGenVertexArraysAPPLE(1, &vao->host);
    p_glBindVertexArrayAPPLE(vao ? vao->host : 0);
}

static void legacy_delete_vertex_arrays(struct macdrv_context *context, GLsizei n, const GLuint *arrays)
{
    struct legacy_vao *vao;
    unsigned int pos;
    GLsizei i;

    if (n < 0)
    {
        p_glDeleteVertexArraysAPPLE(n, arrays);  /* GL_INVALID_VALUE */
        return;
    }
    for (i = 0; i < n; ++i)
    {
        if (!arrays[i] || !(vao = find_legacy_vao(context, arrays[i], &pos))) continue;
        /* the host binds array 0 when the bound array goes */
        if (vao->host) p_glDeleteVertexArraysAPPLE(1, &vao->host);
        memmove(context->vaos + pos, context->vaos + pos + 1, (context->vao_count - pos - 1) * sizeof(*context->vaos));
        context->vao_count--;
    }
}

static GLboolean legacy_is_vertex_array(struct macdrv_context *context, GLuint array)
{
    struct legacy_vao *vao;

    return array && (vao = find_legacy_vao(context, array, NULL)) && vao->host;
}

/* the arrays of a legacy host context that is going, with the context current for the time (no other thread has it) */
static void destroy_legacy_vaos(struct macdrv_context *context)
{
    CGLContextObj previous = CGLGetCurrentContext();
    unsigned int i, count = 0;
    GLuint *hosts;

    if (!context->vao_count || !(hosts = malloc(context->vao_count * sizeof(*hosts)))) goto done;
    for (i = 0; i < context->vao_count; ++i)
        if (context->vaos[i].host) hosts[count++] = context->vaos[i].host;
    if (count)
    {
        CGLSetCurrentContext(context->base.host_context);
        p_glDeleteVertexArraysAPPLE(count, hosts);
        CGLSetCurrentContext(previous);
    }
    free(hosts);
done:
    free(context->vaos);
    context->vaos = NULL;
    context->vao_count = context->vao_size = 0;
}

static void macdrv_glGenVertexArrays(GLsizei n, GLuint *arrays)
{
    struct macdrv_context *context = current_legacy_host_context();

    if (context) legacy_gen_vertex_arrays(context, n, arrays);
    else p_glGenVertexArrays(n, arrays);
}

static void macdrv_glGenVertexArraysAPPLE(GLsizei n, GLuint *arrays)
{
    struct macdrv_context *context = current_legacy_host_context();

    if (context) legacy_gen_vertex_arrays(context, n, arrays);
    else p_glGenVertexArraysAPPLE(n, arrays);
}

static void macdrv_glBindVertexArray(GLuint array)
{
    struct macdrv_context *context = current_legacy_host_context();

    if (context) legacy_bind_vertex_array(context, array, FALSE);
    else p_glBindVertexArray(array);
}

static void macdrv_glBindVertexArrayAPPLE(GLuint array)
{
    struct macdrv_context *context = current_legacy_host_context();

    if (context) legacy_bind_vertex_array(context, array, TRUE);
    else p_glBindVertexArrayAPPLE(array);
}

static void macdrv_glDeleteVertexArrays(GLsizei n, const GLuint *arrays)
{
    struct macdrv_context *context = current_legacy_host_context();

    if (context) legacy_delete_vertex_arrays(context, n, arrays);
    else p_glDeleteVertexArrays(n, arrays);
}

static void macdrv_glDeleteVertexArraysAPPLE(GLsizei n, const GLuint *arrays)
{
    struct macdrv_context *context = current_legacy_host_context();

    if (context) legacy_delete_vertex_arrays(context, n, arrays);
    else p_glDeleteVertexArraysAPPLE(n, arrays);
}

static GLboolean macdrv_glIsVertexArray(GLuint array)
{
    struct macdrv_context *context = current_legacy_host_context();

    if (context) return legacy_is_vertex_array(context, array);
    return p_glIsVertexArray(array);
}

static GLboolean macdrv_glIsVertexArrayAPPLE(GLuint array)
{
    struct macdrv_context *context = current_legacy_host_context();

    if (context) return legacy_is_vertex_array(context, array);
    return p_glIsVertexArrayAPPLE(array);
}

/* WINESKIN: GLSL 1.30, the shading language of OpenGL 3.0, on a legacy context: a shader of "#version 130" is compiled as
 * glsl130_translate() makes it, GLSL 1.20 with EXT_gpu_shader4. glGetShaderSource() returns the program's own
 * source, kept here by share group and shader until the shader's name names another shader. A fragment shader's
 * output array is outputs of its own for its elements, which glBindFragDataLocation() binds with the array and
 * glGetFragDataLocation() finds by the array's name; glLinkProgram() binds those of an array the program bound to no
 * location to the first locations free for them, as GL places an array's elements one after another. */
struct glsl_source
{
    struct glsl_source *next;
    CGLShareGroupObj    group;
    GLuint              shader;
    struct glsl130_info info;
    GLint               length;  /* without the terminating zero */
    char                text[1];
};

/* a location glBindFragDataLocation() gave an output */
struct frag_binding
{
    struct frag_binding *next;
    CGLShareGroupObj    group;
    GLuint              program;
    GLuint              location;
    char                name[1];
};

static struct glsl_source *glsl_sources;
static struct frag_binding *frag_bindings;
static pthread_mutex_t glsl_sources_lock = PTHREAD_MUTEX_INITIALIZER;

#define LEGACY_GLSL_FUNCS \
    L(glShaderSource) \
    L(glShaderSourceARB) \
    L(glGetShaderSource) \
    L(glGetShaderSourceARB) \
    L(glGetShaderiv) \
    L(glGetObjectParameterivARB) \
    L(glCreateShader) \
    L(glCreateShaderObjectARB) \
    L(glCreateProgram) \
    L(glCreateProgramObjectARB) \
    L(glDeleteProgram) \
    L(glDeleteObjectARB) \
    L(glBindFragDataLocation) \
    L(glBindFragDataLocationEXT) \
    L(glGetFragDataLocation) \
    L(glGetFragDataLocationEXT) \
    L(glLinkProgram) \
    L(glLinkProgramARB)

#define L(fn) static PFN_##fn p_##fn;
LEGACY_GLSL_FUNCS
#undef L

/* the source kept for a shader of the current context's share group; glsl_sources_lock held */
static struct glsl_source **find_glsl_source(struct macdrv_context *context, GLuint shader)
{
    CGLShareGroupObj group = CGLGetShareGroup(context->base.host_context);
    struct glsl_source **entry;

    for (entry = &glsl_sources; *entry; entry = &(*entry)->next)
        if ((*entry)->group == group && (*entry)->shader == shader) break;
    return entry;
}

static void forget_glsl_source(struct macdrv_context *context, GLuint shader)
{
    struct glsl_source **entry, *old;

    pthread_mutex_lock(&glsl_sources_lock);
    if ((old = *(entry = find_glsl_source(context, shader))))
    {
        *entry = old->next;
        free(old);
    }
    pthread_mutex_unlock(&glsl_sources_lock);
}

/* the locations a program of the current context's share group bound, all or the one of a name */
static void forget_frag_bindings(struct macdrv_context *context, GLuint program, const char *name)
{
    CGLShareGroupObj group = CGLGetShareGroup(context->base.host_context);
    struct frag_binding **entry, *old;

    pthread_mutex_lock(&glsl_sources_lock);
    for (entry = &frag_bindings; (old = *entry);)
    {
        if (old->group == group && old->program == program && (!name || !strcmp(old->name, name)))
        {
            *entry = old->next;
            free(old);
        }
        else entry = &old->next;
    }
    pthread_mutex_unlock(&glsl_sources_lock);
}

/* compiles a shader of GLSL 1.30 as GLSL 1.20 with EXT_gpu_shader4; FALSE: the source goes to the host as it is */
static BOOL legacy_shader_source(struct macdrv_context *context, GLuint shader, GLsizei count,
                                 const GLchar *const *strings, const GLint *lengths, BOOL arb)
{
    struct glsl_source *source, **entry;
    struct glsl130_info info;
    GLint type = 0, i, length;
    char *text;

    forget_glsl_source(context, shader);
    if (count <= 0 || !strings || !glsl130_is_shader(strings, lengths, count)) return FALSE;
    p_glGetShaderiv(shader, GL_SHADER_TYPE, &type);
    if (type != GL_VERTEX_SHADER && type != GL_FRAGMENT_SHADER) return FALSE;
    if (!(text = glsl130_translate(strings, lengths, count, type == GL_FRAGMENT_SHADER,
                                   (const char *)pglGetString(GL_EXTENSIONS), &info)))
        return FALSE;

    if (TRACE_ON(wgl))
    {
        const char *line = text, *end;

        TRACE("shader %u as GLSL 1.20:\n", shader);
        while (*line)
        {
            if (!(end = strchr(line, '\n'))) end = line + strlen(line);
            TRACE("    %.*s\n", (int)(end - line), line);
            line = *end ? end + 1 : end;
        }
    }
    if (info.gaps & GLSL130_GAP_CLIP_DISTANCE) WARN("shader %u: gl_ClipDistance has no GLSL 1.20 form\n", shader);
    if (info.gaps & GLSL130_GAP_OUTPUT_ARRAY) WARN("shader %u: a fragment output array of no known size left as it is\n", shader);
    if (info.gaps & GLSL130_GAP_SWITCH) WARN("shader %u: a switch statement left as it is\n", shader);
    if (info.gaps & GLSL130_GAP_SAMPLER) WARN("shader %u: a texture function of an unknown sampler left as it is\n", shader);
    if (info.gaps & GLSL130_GAP_SHADOW_SIZE) WARN("shader %u: textureSize() of a shadow sampler has no GLSL 1.20 form\n", shader);
    if (arb) p_glShaderSourceARB(shader, 1, (const GLcharARB **)&text, NULL);
    else p_glShaderSource(shader, 1, (const GLchar *const *)&text, NULL);
    free(text);

    for (i = 0, length = 0; i < count; ++i)
        if (strings[i]) length += lengths && lengths[i] >= 0 ? lengths[i] : strlen(strings[i]);
    if (!(source = malloc(offsetof(struct glsl_source, text[length + 1])))) return TRUE;
    source->group = CGLGetShareGroup(context->base.host_context);
    source->shader = shader;
    source->info = info;
    source->length = length;
    for (i = 0, length = 0; i < count; ++i)
    {
        GLint len;
        if (!strings[i]) continue;
        len = lengths && lengths[i] >= 0 ? lengths[i] : strlen(strings[i]);
        memcpy(source->text + length, strings[i], len);
        length += len;
    }
    source->text[length] = 0;
    pthread_mutex_lock(&glsl_sources_lock);
    entry = find_glsl_source(context, shader);
    source->next = *entry;
    *entry = source;
    pthread_mutex_unlock(&glsl_sources_lock);
    return TRUE;
}

static void macdrv_glShaderSource(GLuint shader, GLsizei count, const GLchar *const *strings, const GLint *lengths)
{
    struct macdrv_context *context = current_legacy_context();

    if (!context || !legacy_shader_source(context, shader, count, strings, lengths, FALSE))
        p_glShaderSource(shader, count, strings, lengths);
}

static void macdrv_glShaderSourceARB(GLhandleARB shader, GLsizei count, const GLcharARB **strings, const GLint *lengths)
{
    struct macdrv_context *context = current_legacy_context();

    if (!context || !legacy_shader_source(context, shader, count, (const GLchar *const *)strings, lengths, TRUE))
        p_glShaderSourceARB(shader, count, strings, lengths);
}

/* the program's own source of a translated shader, or -1 */
static GLint kept_glsl_source(GLuint shader, GLsizei size, GLchar *text)
{
    struct macdrv_context *context = current_legacy_context();
    struct glsl_source *source;
    GLint ret = -1;

    /* glIsShader() is FALSE for the name of a deleted shader */
    if (!context || !p_glIsShader(shader)) return -1;
    pthread_mutex_lock(&glsl_sources_lock);
    if ((source = *find_glsl_source(context, shader)))
    {
        ret = source->length;
        if (text && size > 0)
        {
            if (ret > size - 1) ret = size - 1;
            memcpy(text, source->text, ret);
            text[ret] = 0;
        }
    }
    pthread_mutex_unlock(&glsl_sources_lock);
    return ret;
}

static void macdrv_glGetShaderSource(GLuint shader, GLsizei size, GLsizei *length, GLchar *text)
{
    GLint ret = kept_glsl_source(shader, size, text);

    if (ret < 0) p_glGetShaderSource(shader, size, length, text);
    else if (length) *length = ret;
}

static void macdrv_glGetShaderSourceARB(GLhandleARB shader, GLsizei size, GLsizei *length, GLcharARB *text)
{
    GLint ret = kept_glsl_source(shader, size, text);

    if (ret < 0) p_glGetShaderSourceARB(shader, size, length, text);
    else if (length) *length = ret;
}

static void macdrv_glGetShaderiv(GLuint shader, GLenum pname, GLint *params)
{
    GLint length;

    if (pname == GL_SHADER_SOURCE_LENGTH && (length = kept_glsl_source(shader, 0, NULL)) >= 0) *params = length + 1;
    else p_glGetShaderiv(shader, pname, params);
}

static void macdrv_glGetObjectParameterivARB(GLhandleARB object, GLenum pname, GLint *params)
{
    GLint length;

    if (pname == GL_OBJECT_SHADER_SOURCE_LENGTH_ARB && (length = kept_glsl_source(object, 0, NULL)) >= 0)
        *params = length + 1;
    else p_glGetObjectParameterivARB(object, pname, params);
}

/* A shader a program still has outlives its deletion: what is kept for a name goes when the name is a new object's. */
static GLuint macdrv_glCreateShader(GLenum type)
{
    struct macdrv_context *context = current_legacy_host_context();
    GLuint shader = p_glCreateShader(type);

    if (context && shader) forget_glsl_source(context, shader);
    return shader;
}

static GLhandleARB macdrv_glCreateShaderObjectARB(GLenum type)
{
    struct macdrv_context *context = current_legacy_host_context();
    GLhandleARB shader = p_glCreateShaderObjectARB(type);

    if (context && shader) forget_glsl_source(context, shader);
    return shader;
}

static GLuint macdrv_glCreateProgram(void)
{
    struct macdrv_context *context = current_legacy_host_context();
    GLuint program = p_glCreateProgram();

    if (context && program)
    {
        forget_glsl_source(context, program);
        forget_frag_bindings(context, program, NULL);
    }
    return program;
}

static GLhandleARB macdrv_glCreateProgramObjectARB(void)
{
    struct macdrv_context *context = current_legacy_host_context();
    GLhandleARB program = p_glCreateProgramObjectARB();

    if (context && program)
    {
        forget_glsl_source(context, program);
        forget_frag_bindings(context, program, NULL);
    }
    return program;
}

static void macdrv_glDeleteProgram(GLuint program)
{
    struct macdrv_context *context = current_legacy_host_context();

    if (context && program) forget_frag_bindings(context, program, NULL);
    p_glDeleteProgram(program);
}

static void macdrv_glDeleteObjectARB(GLhandleARB object)
{
    struct macdrv_context *context = current_legacy_host_context();

    if (context && object) forget_frag_bindings(context, object, NULL);
    p_glDeleteObjectARB(object);
}

/* the name of an element of an output array, "name" (element 0) or "name[index]", for glGetFragDataLocation() */
static BOOL output_element_name(const char *name, char *buffer, size_t size)
{
    const char *bracket = strchr(name, '[');
    unsigned int index = 0;
    char *end;
    int len;

    if (bracket)
    {
        index = strtoul(bracket + 1, &end, 10);
        if (end == bracket + 1 || strcmp(end, "]")) return FALSE;
        len = bracket - name;
    }
    else len = strlen(name);
    return len && snprintf(buffer, size, GLSL130_OUTPUT_ELEMENT, len, name, index) < size;
}

static void legacy_bind_frag_data_location(struct macdrv_context *context, GLuint program, GLuint colour,
                                           const GLchar *name)
{
    struct frag_binding *binding;
    GLint max = 0, i;
    char element[96];

    p_glBindFragDataLocationEXT(program, colour, name);
    if (!name || strchr(name, '[') || !strncmp(name, "gl_", 3)) return;
    pglGetIntegerv(GL_MAX_DRAW_BUFFERS, &max);
    if (colour >= max) return;
    for (i = 0; colour + i < max; ++i)
        if (snprintf(element, sizeof(element), GLSL130_OUTPUT_ELEMENT, (int)strlen(name), name, i) < sizeof(element))
            p_glBindFragDataLocationEXT(program, colour + i, element);

    forget_frag_bindings(context, program, name);
    if (!(binding = malloc(offsetof(struct frag_binding, name[strlen(name) + 1])))) return;
    binding->group = CGLGetShareGroup(context->base.host_context);
    binding->program = program;
    binding->location = colour;
    strcpy(binding->name, name);
    pthread_mutex_lock(&glsl_sources_lock);
    binding->next = frag_bindings;
    frag_bindings = binding;
    pthread_mutex_unlock(&glsl_sources_lock);
}

static void macdrv_glBindFragDataLocation(GLuint program, GLuint colour, const GLchar *name)
{
    struct macdrv_context *context = current_legacy_host_context();

    if (context) legacy_bind_frag_data_location(context, program, colour, name);
    else p_glBindFragDataLocation(program, colour, name);
}

static void macdrv_glBindFragDataLocationEXT(GLuint program, GLuint colour, const GLchar *name)
{
    struct macdrv_context *context = current_legacy_host_context();

    if (context) legacy_bind_frag_data_location(context, program, colour, name);
    else p_glBindFragDataLocationEXT(program, colour, name);
}

static GLint legacy_get_frag_data_location(GLuint program, const GLchar *name)
{
    GLint ret = p_glGetFragDataLocationEXT(program, name);
    char element[96];

    if (ret == -1 && name && output_element_name(name, element, sizeof(element)))
        ret = p_glGetFragDataLocationEXT(program, element);
    return ret;
}

static GLint macdrv_glGetFragDataLocation(GLuint program, const GLchar *name)
{
    if (current_legacy_host_context()) return legacy_get_frag_data_location(program, name);
    return p_glGetFragDataLocation(program, name);
}

static GLint macdrv_glGetFragDataLocationEXT(GLuint program, const GLchar *name)
{
    if (current_legacy_host_context()) return legacy_get_frag_data_location(program, name);
    return p_glGetFragDataLocationEXT(program, name);
}

/* the elements of each output array of the program's fragment shaders that the program bound to no location: the first
 * locations free for all of them, after the program's bindings and the arrays placed before */
static void place_output_arrays(struct macdrv_context *context, GLuint program)
{
    CGLShareGroupObj group = CGLGetShareGroup(context->base.host_context);
    struct { const char *name; unsigned int size; BOOL bound; } arrays[4 * GLSL130_MAX_OUTPUT_ARRAYS];
    unsigned int count = 0, a, k, used = 0, start;
    struct frag_binding *binding;
    struct glsl_source *source;
    GLuint shaders[16];
    GLsizei shader_count = 0, s;
    GLint max = 0;
    char element[96];

    p_glGetAttachedShaders(program, ARRAY_SIZE(shaders), &shader_count, shaders);
    if (shader_count <= 0) return;
    pglGetIntegerv(GL_MAX_DRAW_BUFFERS, &max);
    if (max > 32) max = 32;

    pthread_mutex_lock(&glsl_sources_lock);
    for (s = 0; s < shader_count; ++s)
    {
        if (!(source = *find_glsl_source(context, shaders[s]))) continue;
        for (a = 0; a < source->info.output_array_count && count < ARRAY_SIZE(arrays); ++a)
        {
            arrays[count].name = source->info.output_arrays[a].name;
            arrays[count].size = source->info.output_arrays[a].size;
            arrays[count++].bound = FALSE;
        }
    }
    for (binding = frag_bindings; count && binding; binding = binding->next)
    {
        unsigned int size = 1;

        if (binding->group != group || binding->program != program) continue;
        for (a = 0; a < count; ++a)
        {
            if (strcmp(arrays[a].name, binding->name)) continue;
            arrays[a].bound = TRUE;
            size = arrays[a].size;
        }
        for (k = 0; k < size && binding->location + k < max; ++k) used |= 1u << (binding->location + k);
    }
    for (a = 0; a < count; ++a)
    {
        unsigned int mask;

        if (arrays[a].bound || arrays[a].size > max) continue;
        mask = arrays[a].size == 32 ? ~0u : (1u << arrays[a].size) - 1;
        for (start = 0; start + arrays[a].size <= max && (used & (mask << start)); ++start) {}
        if (start + arrays[a].size > max) continue;
        used |= mask << start;
        for (k = 0; k < arrays[a].size; ++k)
        {
            snprintf(element, sizeof(element), GLSL130_OUTPUT_ELEMENT, (int)strlen(arrays[a].name), arrays[a].name, k);
            p_glBindFragDataLocationEXT(program, start + k, element);
        }
    }
    pthread_mutex_unlock(&glsl_sources_lock);
}

static void macdrv_glLinkProgram(GLuint program)
{
    struct macdrv_context *context = current_legacy_host_context();

    if (context) place_output_arrays(context, program);
    p_glLinkProgram(program);
}

static void macdrv_glLinkProgramARB(GLhandleARB program)
{
    struct macdrv_context *context = current_legacy_host_context();

    if (context) place_output_arrays(context, program);
    p_glLinkProgramARB(program);
}


/***********************************************************************
 *              macdrv_wglCreateContextAttribsARB
 *
 * WGL_ARB_create_context: wglCreateContextAttribsARB
 */
static struct opengl_context *macdrv_context_create(const struct opengl_context_attrs *attrs, struct opengl_context *share)
{
    CGLContextObj host_share = share ? share->host_context : NULL;
    CGLPixelFormatAttribute attribs[64], *attrib = attribs;
    struct macdrv_context *context;
    const pixel_format *pf;
    CGLPixelFormatObj pix;
    GLint virtualScreens;
    CGLError err;

    TRACE("attrs %s, share %p\n", debugstr_opengl_context_attrs( attrs ), share);

    if (attrs->major > gl_info.max_major || (attrs->major == gl_info.max_major && attrs->minor > gl_info.max_minor))
    {
        WARN("Profile version %u.%u not supported\n", attrs->major, attrs->minor);
        RtlSetLastWin32Error(ERROR_INVALID_VERSION_ARB);
        return NULL;
    }

    if (!(pf = get_pixel_format(attrs->format, TRUE /* non-displayable */)))
    {
        ERR("Invalid pixel format %d, expect problems!\n", attrs->format);
        RtlSetLastWin32Error(ERROR_INVALID_PIXEL_FORMAT);
        return NULL;
    }

    *attrib++ = kCGLPFAMinimumPolicy;
    *attrib++ = kCGLPFAClosestPolicy;

    if (pf->accelerated)
    {
        *attrib++ = kCGLPFAAccelerated;
        *attrib++ = kCGLPFANoRecovery;
    }
    else
    {
        *attrib++ = kCGLPFARendererID;
        *attrib++ = kCGLRendererGenericFloatID;
    }

    *attrib++ = kCGLPFADoubleBuffer;

    if (attrs->profile & WGL_CONTEXT_COMPATIBILITY_PROFILE_BIT_ARB)
    {
        *attrib++ = kCGLPFAAuxBuffers;
        *attrib++ = pf->aux_buffers;
    }

    *attrib++ = kCGLPFAColorSize;
    *attrib++ = color_modes[pf->color_mode].color_bits;
    *attrib++ = kCGLPFAAlphaSize;
    *attrib++ = color_modes[pf->color_mode].alpha_bits;

    if (color_modes[pf->color_mode].is_float) *attrib++ = kCGLPFAColorFloat;

    *attrib++ = kCGLPFADepthSize;
    *attrib++ = pf->depth_bits;

    *attrib++ = kCGLPFAStencilSize;
    *attrib++ = pf->stencil_bits;

    if (pf->stereo) *attrib++ = kCGLPFAStereo;

    if (pf->accum_mode && attrs->profile & WGL_CONTEXT_COMPATIBILITY_PROFILE_BIT_ARB)
    {
        *attrib++ = kCGLPFAAccumSize;
        *attrib++ = color_modes[pf->accum_mode - 1].color_bits;
    }

    if (pf->sample_buffers && pf->samples)
    {
        *attrib++ = kCGLPFASampleBuffers;
        *attrib++ = pf->sample_buffers;
        *attrib++ = kCGLPFASamples;
        *attrib++ = pf->samples;
    }

    if (pf->backing_store) *attrib++ = kCGLPFABackingStore;

    if (attrs->profile & WGL_CONTEXT_CORE_PROFILE_BIT_ARB)
    {
        *attrib++ = kCGLPFAOpenGLProfile;
        *attrib++ = (CGLPixelFormatAttribute)core_profile;
    }

    *attrib++ = 0;

    if ((err = CGLChoosePixelFormat(attribs, &pix, &virtualScreens)) || !pix)
    {
        WARN("CGLChoosePixelFormat() failed with error %d %s\n", err, CGLErrorString(err));
        RtlSetLastWin32Error(ERROR_INVALID_OPERATION);
        return FALSE;
    }

    if (!(context = calloc(1, sizeof(*context)))) return NULL;

    err = CGLCreateContext(pix, host_share, (CGLContextObj *)&context->base.host_context);
    CGLReleasePixelFormat(pix);
    if (err || !context->base.host_context)
    {
        context->base.host_context = NULL;
        WARN("CGLCreateContext() failed with error %d %s\n", err, CGLErrorString(err));
        RtlSetLastWin32Error(ERROR_INVALID_OPERATION);
        free(context);
        return FALSE;
    }

    /* WINESKIN: the multithreaded OpenGL engine runs the driver's command processing on a
     * thread of its own, so the thread that issues OpenGL calls (wined3d's command stream)
     * only queues them. */
    if (multithreaded_opengl)
    {
        err = CGLEnable(context->base.host_context, kCGLCEMPEngine);
        if (err) WARN("CGLEnable(kCGLCEMPEngine) failed with error %d %s\n", err, CGLErrorString(err));
    }

    if (gl_surface_mode == GL_SURFACE_IN_FRONT_TRANSPARENT)
    {
        GLint opacity = 0;
        err = CGLSetParameter(context->base.host_context, kCGLCPSurfaceOpacity, &opacity);
        if (err) WARN("CGLSetParameter(kCGLCPSurfaceOpacity) failed with error %d %s; leaving opaque\n", err, CGLErrorString(err));
    }
    else if (gl_surface_mode == GL_SURFACE_BEHIND)
    {
        GLint order = -1;
        err = CGLSetParameter(context->base.host_context, kCGLCPSurfaceOrder, &order);
        if (err) WARN("CGLSetParameter(kCGLCPSurfaceOrder) failed with error %d %s; leaving in front\n", err, CGLErrorString(err));
    }

    if (!(context->context = macdrv_create_opengl_context(context->base.host_context)))
    {
        WARN("macdrv_create_opengl_context() failed\n");
        RtlSetLastWin32Error(ERROR_INVALID_OPERATION);
        CGLReleaseContext(context->base.host_context);
        free(context);
        return NULL;
    }
    context->swap_interval = INT_MIN;
    context->legacy_host = !(attrs->profile & WGL_CONTEXT_CORE_PROFILE_BIT_ARB);

    TRACE("created context %p/%p/%p\n", context, context->context, context->base.host_context);
    return &context->base;
}

static BOOL macdrv_pbuffer_create(HDC hdc, int format, SIZE size, BOOL largest, GLenum texture_format, GLenum texture_target,
                                  GLint max_level, struct opengl_drawable **drawable)
{
    return FALSE;
}

static BOOL macdrv_context_activate(struct opengl_context *base, struct opengl_drawable *draw, struct opengl_drawable *read)
{
    struct macdrv_context *context = macdrv_context_from_opengl_context(base);

    TRACE("context %p, draw %s, read %s\n", context, debugstr_opengl_drawable(draw), debugstr_opengl_drawable(read));

    if (NtCurrentTeb()->glReserved2) funcs->p_glFlush();

    macdrv_context_select_drawable(context, draw);
    CGLSetCurrentContext(context->base.host_context);
    return TRUE;
}


/**********************************************************************
 *              macdrv_wglQueryCurrentRendererIntegerWINE
 *
 * WGL_WINE_query_renderer: wglQueryCurrentRendererIntegerWINE
 */
static BOOL macdrv_wglQueryCurrentRendererIntegerWINE(GLenum attribute, GLuint *value)
{
    BOOL ret = FALSE;
    struct macdrv_context *context = macdrv_context_from_opengl_context(NtCurrentTeb()->glReserved2);
    CGLPixelFormatObj pixel_format;
    CGLError err;
    GLint virtual_screen;
    GLint display_mask;
    GLint pf_renderer_id;
    CGLRendererInfoObj renderer_info;
    GLint renderer_count;
    GLint renderer;

    TRACE("context %p/%p/%p attribute 0x%04x value %p\n", context, (context ? context->context : NULL),
          (context ? context->base.host_context : NULL), attribute, value);

    if (attribute == WGL_RENDERER_VERSION_WINE)
    {
        if (!parse_renderer_version((const char*)pglGetString(GL_VERSION), value))
            get_fallback_renderer_version(value);
        TRACE("WGL_RENDERER_VERSION_WINE -> %u.%u.%u\n", value[0], value[1], value[2]);
        return TRUE;
    }

    pixel_format = CGLGetPixelFormat(context->base.host_context);
    err = CGLGetVirtualScreen(context->base.host_context, &virtual_screen);
    if (err != kCGLNoError)
    {
        WARN("CGLGetVirtualScreen failed: %d %s\n", err, CGLErrorString(err));
        return FALSE;
    }

    err = CGLDescribePixelFormat(pixel_format, virtual_screen, kCGLPFADisplayMask, &display_mask);
    if (err != kCGLNoError)
    {
        WARN("CGLDescribePixelFormat(kCGLPFADisplayMask) failed: %d %s\n", err, CGLErrorString(err));
        return FALSE;
    }

    err = CGLDescribePixelFormat(pixel_format, virtual_screen, kCGLPFARendererID, &pf_renderer_id);
    if (err != kCGLNoError)
    {
        WARN("CGLDescribePixelFormat(kCGLPFARendererID) failed: %d %s\n", err, CGLErrorString(err));
        return FALSE;
    }

    err = CGLQueryRendererInfo(display_mask, &renderer_info, &renderer_count);
    if (err != kCGLNoError)
    {
        WARN("CGLQueryRendererInfo failed: %d %s\n", err, CGLErrorString(err));
        return FALSE;
    }

    for (renderer = 0; renderer < renderer_count; renderer++)
    {
        GLint renderer_id;

        if (!get_renderer_property(renderer_info, renderer, kCGLRPRendererID, &renderer_id))
            continue;

        if (renderer_id == pf_renderer_id)
        {
            ret = query_renderer_integer(renderer_info, renderer, attribute, value);
            break;
        }
    }

    if (renderer >= renderer_count)
        ERR("failed to find renderer ID 0x%08x for display mask 0x%08x\n", pf_renderer_id, display_mask);

    CGLDestroyRendererInfo(renderer_info);
    return ret;
}


/**********************************************************************
 *              macdrv_wglQueryCurrentRendererStringWINE
 *
 * WGL_WINE_query_renderer: wglQueryCurrentRendererStringWINE
 */
static const char *macdrv_wglQueryCurrentRendererStringWINE(GLenum attribute)
{
    const char* ret = NULL;
    struct macdrv_context *context = macdrv_context_from_opengl_context(NtCurrentTeb()->glReserved2);

    TRACE("context %p/%p/%p attribute 0x%04x\n", context, (context ? context->context : NULL),
          (context ? context->base.host_context : NULL), attribute);

    switch (attribute)
    {
        case WGL_RENDERER_DEVICE_ID_WINE:
        {
            ret = (const char*)pglGetString(GL_RENDERER);
            TRACE("WGL_RENDERER_DEVICE_ID_WINE -> %s\n", debugstr_a(ret));
            break;
        }

        case WGL_RENDERER_VENDOR_ID_WINE:
        {
            ret = (const char*)pglGetString(GL_VENDOR);
            TRACE("WGL_RENDERER_VENDOR_ID_WINE -> %s\n", debugstr_a(ret));
            break;
        }

        default:
            FIXME("unrecognized attribute 0x%04x\n", attribute);
            break;
    }

    return ret;
}


/**********************************************************************
 *              macdrv_wglQueryRendererIntegerWINE
 *
 * WGL_WINE_query_renderer: wglQueryRendererIntegerWINE
 */
static BOOL macdrv_wglQueryRendererIntegerWINE(HDC dc, GLint renderer, GLenum attribute, GLuint *value)
{
    BOOL ret = FALSE;
    CGLRendererInfoObj renderer_info;
    GLint renderer_count;
    CGLError err;

    TRACE("dc %p renderer %d attribute 0x%04x value %p\n", dc, renderer, attribute, value);

    err = CGLQueryRendererInfo(active_displays_mask(), &renderer_info, &renderer_count);
    if (err != kCGLNoError)
    {
        WARN("CGLQueryRendererInfo failed: %d %s\n", err, CGLErrorString(err));
        return FALSE;
    }

    renderer = map_renderer_index(renderer_info, renderer_count, renderer);

    if (renderer < renderer_count)
        ret = query_renderer_integer(renderer_info, renderer, attribute, value);
    else
        TRACE("requested information for renderer %d exceeding count %d\n", renderer, renderer_count);

    CGLDestroyRendererInfo(renderer_info);
    return ret;
}


/**********************************************************************
 *              macdrv_wglQueryRendererStringWINE
 *
 * WGL_WINE_query_renderer: wglQueryRendererStringWINE
 */
static const char *macdrv_wglQueryRendererStringWINE(HDC dc, GLint renderer, GLenum attribute)
{
    const char* ret = NULL;
    CGLRendererInfoObj renderer_info;
    GLint renderer_count;
    CGLError err;

    TRACE("dc %p renderer %d attribute 0x%04x\n", dc, renderer, attribute);

    err = CGLQueryRendererInfo(active_displays_mask(), &renderer_info, &renderer_count);
    if (err != kCGLNoError)
    {
        WARN("CGLQueryRendererInfo failed: %d %s\n", err, CGLErrorString(err));
        return FALSE;
    }

    renderer = map_renderer_index(renderer_info, renderer_count, renderer);

    if (renderer >= renderer_count)
    {
        TRACE("requested information for renderer %d exceeding count %d\n", renderer, renderer_count);
        goto done;
    }

    switch (attribute)
    {
        case WGL_RENDERER_DEVICE_ID_WINE:
        case WGL_RENDERER_VENDOR_ID_WINE:
        {
            BOOL device = (attribute == WGL_RENDERER_DEVICE_ID_WINE);
            CGLPixelFormatObj pixel_format = create_pixel_format_for_renderer(renderer_info, renderer, TRUE);

            if (!pixel_format)
                pixel_format = create_pixel_format_for_renderer(renderer_info, renderer, FALSE);
            if (pixel_format)
            {
                ret = get_gl_string(pixel_format, device ? GL_RENDERER : GL_VENDOR);
                CGLReleasePixelFormat(pixel_format);
            }

            TRACE("%s -> %s\n", device ? "WGL_RENDERER_DEVICE_ID_WINE" : "WGL_RENDERER_VENDOR_ID_WINE", debugstr_a(ret));
            break;
        }

        default:
            FIXME("unrecognized attribute 0x%04x\n", attribute);
            break;
    }

done:
    CGLDestroyRendererInfo(renderer_info);
    return ret;
}

static void macdrv_init_extensions(struct opengl_funcs *funcs, BOOLEAN extensions[GL_EXTENSION_COUNT])
{
    extensions[WGL_WINE_query_renderer] = 1;
    funcs->p_wglQueryCurrentRendererIntegerWINE = macdrv_wglQueryCurrentRendererIntegerWINE;
    funcs->p_wglQueryCurrentRendererStringWINE = macdrv_wglQueryCurrentRendererStringWINE;
    funcs->p_wglQueryRendererIntegerWINE = macdrv_wglQueryRendererIntegerWINE;
    funcs->p_wglQueryRendererStringWINE = macdrv_wglQueryRendererStringWINE;
}

/**********************************************************************
 *              macdrv_OpenGLInit
 */
UINT macdrv_OpenGLInit(UINT version, const struct opengl_funcs *opengl_funcs, const struct opengl_driver_funcs **driver_funcs)
{
    TRACE("()\n");

    if (version != WINE_OPENGL_DRIVER_VERSION)
    {
        ERR("version mismatch, opengl32 wants %u but macdrv has %u\n", version, WINE_OPENGL_DRIVER_VERSION);
        return STATUS_INVALID_PARAMETER;
    }
    funcs = opengl_funcs;

    opengl_handle = dlopen("/System/Library/Frameworks/OpenGL.framework/OpenGL", RTLD_LAZY|RTLD_LOCAL|RTLD_NOLOAD);
    if (!opengl_handle)
    {
        ERR("Failed to load OpenGL: %s\n", dlerror());
        ERR("OpenGL support is disabled.\n");
        return STATUS_NOT_SUPPORTED;
    }

#define LOAD_FUNCPTR(func) \
        if (!(p##func = dlsym(opengl_handle, #func))) \
        { \
            ERR( "%s not found in libGL, disabling OpenGL.\n", #func ); \
            goto failed; \
        }
    LOAD_FUNCPTR(glCopyPixels);
    LOAD_FUNCPTR(glGetIntegerv);
    LOAD_FUNCPTR(glGetString);
    LOAD_FUNCPTR(glReadPixels);
    LOAD_FUNCPTR(glCopyColorTable);
    LOAD_FUNCPTR(glGenBuffers); /* WINESKIN */
    /* WINESKIN: see current_legacy_context() */
#define X(fn, legacy, params, args) p_##fn = dlsym(opengl_handle, #fn); p_##legacy = dlsym(opengl_handle, #legacy);
    LEGACY_GL30_VOID_FUNCS
#undef X
#define R(fn, legacy, type, params, args) p_##fn = dlsym(opengl_handle, #fn); p_##legacy = dlsym(opengl_handle, #legacy);
    LEGACY_GL30_RET_FUNCS
#undef R
#define L(fn) p_##fn = dlsym(opengl_handle, #fn);
    LEGACY_GL30_OTHER_FUNCS
    LEGACY_GLSL_FUNCS
    LEGACY_VAO_FUNCS
#undef L

    /* WINESKIN: see has_accelerated_renderer. */
    if ((software_only = !has_accelerated_renderer()))
    {
        WARN("No accelerated OpenGL renderer; rendering in software.\n");
        allow_software_rendering = true;
    }

    if (!init_gl_info())
        goto failed;

#undef LOAD_FUNCPTR

    *driver_funcs = &macdrv_driver_funcs;
    return STATUS_SUCCESS;

failed:
    dlclose(opengl_handle);
    opengl_handle = NULL;
    return STATUS_NOT_SUPPORTED;
}

static BOOL macdrv_describe_pixel_format(int format, struct wgl_pixel_format *descr)
{
    const pixel_format *pf = pixel_formats + format - 1;
    const struct color_mode *mode;

    if (format <= 0 || format > nb_formats) return FALSE;

    memset(descr, 0, sizeof(*descr));
    descr->pfd.nSize        = sizeof(*descr);
    descr->pfd.nVersion     = 1;

    descr->pfd.dwFlags      = PFD_SUPPORT_OPENGL | PFD_DRAW_TO_BITMAP;
    if (pf->window)         descr->pfd.dwFlags |= PFD_DRAW_TO_WINDOW;
    if (!pf->accelerated)   descr->pfd.dwFlags |= PFD_GENERIC_FORMAT;
    else                    descr->pfd.dwFlags |= PFD_SUPPORT_COMPOSITION;
    if (pf->double_buffer)  descr->pfd.dwFlags |= PFD_DOUBLEBUFFER;
    if (pf->stereo)         descr->pfd.dwFlags |= PFD_STEREO;
    if (pf->backing_store)  descr->pfd.dwFlags |= PFD_SWAP_COPY;
    if (!pf->double_buffer) descr->pfd.dwFlags |= PFD_SUPPORT_GDI;

    descr->pfd.iPixelType   = PFD_TYPE_RGBA;

    mode = &color_modes[pf->color_mode];
    /* If the mode doesn't have alpha, return bits per pixel instead of color bits.
       On Windows, color bits sometimes exceeds r+g+b (e.g. it's 32 for an
       R8G8B8A0 pixel format).  If an app depends on that and expects that
       cColorBits >= 32 for such a pixel format, we need to accommodate that. */
    if (mode->alpha_bits)
        descr->pfd.cColorBits = mode->color_bits;
    else
        descr->pfd.cColorBits = mode->bits_per_pixel;
    descr->pfd.cRedBits     = mode->red_bits;
    descr->pfd.cRedShift    = mode->red_shift;
    descr->pfd.cGreenBits   = mode->green_bits;
    descr->pfd.cGreenShift  = mode->green_shift;
    descr->pfd.cBlueBits    = mode->blue_bits;
    descr->pfd.cBlueShift   = mode->blue_shift;
    descr->pfd.cAlphaBits   = mode->alpha_bits;
    descr->pfd.cAlphaShift  = mode->alpha_shift;

    if (pf->accum_mode)
    {
        mode = &color_modes[pf->accum_mode - 1];
        descr->pfd.cAccumBits      = mode->color_bits;
        descr->pfd.cAccumRedBits   = mode->red_bits;
        descr->pfd.cAccumGreenBits = mode->green_bits;
        descr->pfd.cAccumBlueBits  = mode->blue_bits;
        descr->pfd.cAccumAlphaBits = mode->alpha_bits;
    }

    descr->pfd.cDepthBits   = pf->depth_bits;
    descr->pfd.cStencilBits = pf->stencil_bits;
    descr->pfd.cAuxBuffers  = pf->aux_buffers;
    descr->pfd.iLayerType   = PFD_MAIN_PLANE;

    if (pf->double_buffer && pf->backing_store) descr->swap_method = WGL_SWAP_COPY_ARB;
    else descr->swap_method = WGL_SWAP_UNDEFINED_ARB;

    /* WGL_EXT_pixel_format_packed_float may be supported, which should in theory
       make another pixel type available: WGL_TYPE_RGBA_UNSIGNED_FLOAT_EXT.
       However, Mac contexts don't support rendering to unsigned floating-point
       formats, even when GL_EXT_packed_float is supported. */
    if (color_modes[pf->color_mode].is_float) descr->pixel_type = WGL_TYPE_RGBA_FLOAT_ARB;
    else descr->pixel_type = WGL_TYPE_RGBA_ARB;

    descr->sample_buffers = pf->sample_buffers;
    descr->samples = pf->samples;

    /* sRGB is only supported for 8-bit integer color components */
    if (color_modes[pf->color_mode].red_bits == 8 &&
        color_modes[pf->color_mode].green_bits == 8 &&
        color_modes[pf->color_mode].blue_bits == 8 &&
        !color_modes[pf->color_mode].is_float)
        descr->framebuffer_srgb_capable = GL_TRUE;
    else
        descr->framebuffer_srgb_capable = GL_FALSE;

    descr->draw_to_pbuffer = GL_TRUE;
    descr->bind_to_texture_rgb = GL_TRUE;
    descr->bind_to_texture_rectangle_rgb = GL_TRUE;

    descr->bind_to_texture_rgba = color_modes[pf->color_mode].alpha_bits ? GL_TRUE : GL_FALSE;
    descr->bind_to_texture_rectangle_rgba = color_modes[pf->color_mode].alpha_bits ? GL_TRUE : GL_FALSE;

    descr->max_pbuffer_width = gl_info.max_viewport_dims[0];
    descr->max_pbuffer_height = gl_info.max_viewport_dims[1];
    descr->max_pbuffer_pixels = gl_info.max_viewport_dims[0] * gl_info.max_viewport_dims[1];

    return TRUE;
}

static BOOL macdrv_context_destroy(struct opengl_context *base)
{
    struct macdrv_context *context = macdrv_context_from_opengl_context(base);

    TRACE("deleting context %p/%p/%p\n", context, context->context, context->base.host_context);
    destroy_legacy_vaos(context);
    macdrv_dispose_opengl_context(context->context);
    CGLReleaseContext(context->base.host_context);
    free(context);

    return TRUE;
}

static void *macdrv_get_proc_address(const char *name)
{
    /* redirect some standard OpenGL functions */
    if (!strcmp(name, "glCopyPixels")) return macdrv_glCopyPixels;
    if (!strcmp(name, "glGetString")) return macdrv_glGetString;
    if (!strcmp(name, "glReadPixels")) return macdrv_glReadPixels;

    /* redirect some OpenGL extension functions */
    if (!strcmp(name, "glCopyColorTable")) return macdrv_glCopyColorTable;
    /* WINESKIN: see BUFFER_NAME_BATCH */
    if (!strcmp(name, "glGenBuffers") || !strcmp(name, "glGenBuffersARB")) return macdrv_glGenBuffers;
    /* WINESKIN: see current_legacy_context() */
#define X(fn, legacy, params, args) if (!strcmp(name, #fn)) return p_##legacy ? (void *)macdrv_##fn : (void *)p_##fn;
    LEGACY_GL30_VOID_FUNCS
#undef X
#define R(fn, legacy, type, params, args) if (!strcmp(name, #fn)) return p_##legacy ? (void *)macdrv_##fn : (void *)p_##fn;
    LEGACY_GL30_RET_FUNCS
#undef R
    if (!strcmp(name, "glMapBufferRange")) return macdrv_glMapBufferRange;
    if (!strcmp(name, "glFlushMappedBufferRange")) return macdrv_glFlushMappedBufferRange;
    if (!strcmp(name, "glUnmapBuffer")) return macdrv_glUnmapBuffer;
    if (!strcmp(name, "glClearBufferfv")) return macdrv_glClearBufferfv;
    if (!strcmp(name, "glClearBufferiv")) return macdrv_glClearBufferiv;
    if (!strcmp(name, "glClearBufferuiv")) return macdrv_glClearBufferuiv;
    if (!strcmp(name, "glClearBufferfi")) return macdrv_glClearBufferfi;
    if (!strcmp(name, "glGetStringi")) return macdrv_glGetStringi;
    if (!strcmp(name, "glGetIntegerv")) return macdrv_glGetIntegerv;
    if (!strcmp(name, "glGetBooleanv")) return macdrv_glGetBooleanv;
    if (!strcmp(name, "glGetFloatv")) return macdrv_glGetFloatv;
    if (!strcmp(name, "glGetDoublev")) return macdrv_glGetDoublev;
    if (!strcmp(name, "glGetInteger64v")) return p_glGetInteger64v ? (void *)macdrv_glGetInteger64v : NULL;
#define L(fn) if (!strcmp(name, #fn)) return p_##fn ? (void *)macdrv_##fn : NULL;
    LEGACY_GLSL_FUNCS
    LEGACY_VAO_FUNCS
#undef L
    return dlsym(opengl_handle, name);
}

static BOOL macdrv_surface_swap(struct opengl_drawable *base)
{
    struct macdrv_context *context = macdrv_context_from_opengl_context(NtCurrentTeb()->glReserved2);

    TRACE("%s context %p/%p/%p\n", debugstr_opengl_drawable(base), context, (context ? context->context : NULL),
          (context ? context->base.host_context : NULL));

    if (context)
    {
        macdrv_context_select_drawable(context, base);
        present_drawable(context, base); /* WINESKIN */
    }
    client_surface_present(base->client);
    return TRUE;
}

static BOOL macdrv_cleanup_thread(void)
{
    struct macdrv_context *context;

    if (!(context = macdrv_context_from_opengl_context(NtCurrentTeb()->glReserved2))) return TRUE;
    macdrv_context_select_drawable(context, NULL);
    CGLSetCurrentContext(NULL);
    return TRUE;
}

static const struct opengl_driver_funcs macdrv_driver_funcs =
{
    .p_get_proc_address = macdrv_get_proc_address,
    .p_init_pixel_formats = macdrv_init_pixel_formats,
    .p_describe_pixel_format = macdrv_describe_pixel_format,
    .p_init_extensions = macdrv_init_extensions,
    .p_surface_create = macdrv_surface_create,
    .p_context_create = macdrv_context_create,
    .p_context_destroy = macdrv_context_destroy,
    .p_context_activate = macdrv_context_activate,
    .p_pbuffer_create = macdrv_pbuffer_create,
    .p_cleanup_thread = macdrv_cleanup_thread,
    .broken_sharing = TRUE,
    .p_surface_presents_framebuffer = macdrv_surface_presents_framebuffer, /* WINESKIN */
};

static const struct opengl_drawable_funcs macdrv_surface_funcs =
{
    .size = sizeof(struct opengl_drawable),
    .destroy = macdrv_surface_destroy,
    .flush = macdrv_surface_flush,
    .swap = macdrv_surface_swap,
};
