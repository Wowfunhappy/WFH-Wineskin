/*
 * WINESKIN: an account of the OpenGL memory wined3d allocates, for finding
 * what fills video memory. With WINESKIN_GL_MEM=<file> (a Windows path, such
 * as Z:\tmp\glmem.txt) the entries of the OpenGL function table that make,
 * size and delete buffers, textures and renderbuffers count the bytes each
 * object holds (the texels of every level and face a texture was given, a
 * buffer's size, a renderbuffer's samples), and every 10 seconds the file
 * gets a report: the bytes of the live objects by kind (buffers by usage
 * hint, textures by target, renderbuffers) next to the bytes of the
 * resources wined3d counts against the adapter of the device whose context is
 * current (wined3d_adapter.vram_bytes_used, which QueryVideoMemoryInfo() reports
 * as the current usage). Texel sizes
 * come from the internal format (4x4 blocks for the compressed ones); a format
 * the tables here lack counts 4 bytes a texel and is reported. The report ends with the kinds of texture that
 * hold the most: textures of one target, internal format and size (of the lowest level given) together, the
 * MEMSTAT_TOP_KINDS largest. The objects are tracked by name in the contexts of one share group, and bindings
 * per context.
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

#include <stdio.h>
#include "wined3d_private.h"
#include "wined3d_gl.h"


#define MEMSTAT_CONTEXTS 16
#define MEMSTAT_UNITS 256
#define MEMSTAT_LEVELS 16
#define MEMSTAT_TOP_KINDS 20

enum memstat_tex_target {TEX_1D, TEX_1D_ARRAY, TEX_2D, TEX_2D_ARRAY, TEX_3D, TEX_CUBE, TEX_CUBE_ARRAY, TEX_RECT,
        TEX_2D_MS, TEX_2D_MS_ARRAY, TEX_BUFFER, TEX_TARGETS};
static const char *const tex_target_names[TEX_TARGETS] = {"1d", "1d array", "2d", "2d array", "3d", "cube",
        "cube array", "rectangle", "2d multisample", "2d multisample array", "buffer"};

enum memstat_buf_target {BUF_ARRAY, BUF_ELEMENT, BUF_PACK, BUF_UNPACK, BUF_COPY_READ, BUF_COPY_WRITE, BUF_UNIFORM,
        BUF_TEXTURE, BUF_XFB, BUF_INDIRECT, BUF_TARGETS};

struct memstat_context
{
    HGLRC rc;
    unsigned int unit;
    GLuint textures[MEMSTAT_UNITS][TEX_TARGETS];
    GLuint buffers[BUF_TARGETS];
    GLuint renderbuffer;
};

struct memstat_texture
{
    enum memstat_tex_target target;
    UINT64 bytes;
    UINT64 level_face[MEMSTAT_LEVELS][6];
    /* The internal format, the lowest level given and its size. */
    GLenum format;
    int base_level;
    GLsizei width, height, depth;
};

/* Textures of one target, internal format and size. */
struct memstat_kind
{
    enum memstat_tex_target target;
    GLenum format;
    GLsizei width, height, depth;
    unsigned int count;
    UINT64 bytes;
};

struct memstat_buffer
{
    UINT64 bytes;
    GLenum usage;
};

static struct
{
    CRITICAL_SECTION cs;
    FILE *file;
    LONGLONG next_report, frequency;
    struct memstat_context contexts[MEMSTAT_CONTEXTS];
    struct memstat_texture **textures;
    SIZE_T texture_size;
    struct memstat_buffer *buffers;
    SIZE_T buffer_size;
    UINT64 *renderbuffers;
    SIZE_T renderbuffer_size;
    unsigned int unknown_formats;
    GLenum last_unknown_format;
    struct memstat_kind *kinds;
    SIZE_T kinds_size;
    struct
    {
        void (WINE_GLAPI *glActiveTexture)(GLenum);
        void (WINE_GLAPI *glBindTexture)(GLenum, GLuint);
        void (WINE_GLAPI *glDeleteTextures)(GLsizei, const GLuint *);
        void (WINE_GLAPI *glTexImage1D)(GLenum, GLint, GLint, GLsizei, GLint, GLenum, GLenum, const void *);
        void (WINE_GLAPI *glTexImage2D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *);
        void (WINE_GLAPI *glTexImage3D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLsizei, GLint, GLenum, GLenum,
                const void *);
        void (WINE_GLAPI *glCompressedTexImage2D)(GLenum, GLint, GLenum, GLsizei, GLsizei, GLint, GLsizei,
                const void *);
        void (WINE_GLAPI *glCompressedTexImage3D)(GLenum, GLint, GLenum, GLsizei, GLsizei, GLsizei, GLint, GLsizei,
                const void *);
        void (WINE_GLAPI *glTexImage2DMultisample)(GLenum, GLsizei, GLenum, GLsizei, GLsizei, GLboolean);
        void (WINE_GLAPI *glTexImage3DMultisample)(GLenum, GLsizei, GLenum, GLsizei, GLsizei, GLsizei, GLboolean);
        void (WINE_GLAPI *glTexStorage2D)(GLenum, GLsizei, GLenum, GLsizei, GLsizei);
        void (WINE_GLAPI *glTexStorage3D)(GLenum, GLsizei, GLenum, GLsizei, GLsizei, GLsizei);
        void (WINE_GLAPI *glBindBuffer)(GLenum, GLuint);
        void (WINE_GLAPI *glBufferData)(GLenum, GLsizeiptr, const void *, GLenum);
        void (WINE_GLAPI *glDeleteBuffers)(GLsizei, const GLuint *);
        void (WINE_GLAPI *glBindRenderbuffer)(GLenum, GLuint);
        void (WINE_GLAPI *glRenderbufferStorage)(GLenum, GLenum, GLsizei, GLsizei);
        void (WINE_GLAPI *glRenderbufferStorageMultisample)(GLenum, GLsizei, GLenum, GLsizei, GLsizei);
        void (WINE_GLAPI *glDeleteRenderbuffers)(GLsizei, const GLuint *);
    } gl;
} memstat;

/* Bytes a 4x4 block of a compressed internal format; 0 for another format. */
static unsigned int memstat_block_bytes(GLenum format)
{
    switch (format)
    {
        case GL_COMPRESSED_RGB_S3TC_DXT1_EXT: case GL_COMPRESSED_RGBA_S3TC_DXT1_EXT:
        case GL_COMPRESSED_SRGB_S3TC_DXT1_EXT: case GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT1_EXT:
        case GL_COMPRESSED_RED_RGTC1: case GL_COMPRESSED_SIGNED_RED_RGTC1:
            return 8;
        case GL_COMPRESSED_RGBA_S3TC_DXT3_EXT: case GL_COMPRESSED_RGBA_S3TC_DXT5_EXT:
        case GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT3_EXT: case GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT5_EXT:
        case GL_COMPRESSED_RG_RGTC2: case GL_COMPRESSED_SIGNED_RG_RGTC2:
        case GL_COMPRESSED_RGBA_BPTC_UNORM: case GL_COMPRESSED_SRGB_ALPHA_BPTC_UNORM:
        case GL_COMPRESSED_RGB_BPTC_SIGNED_FLOAT: case GL_COMPRESSED_RGB_BPTC_UNSIGNED_FLOAT:
            return 16;
        default:
            return 0;
    }
}

/* Bytes of a w x h x d level of "format". */
static UINT64 memstat_level_bytes(GLenum format, GLsizei w, GLsizei h, GLsizei d);

/* Bytes a texel of an uncompressed internal format. */
static unsigned int memstat_texel_bytes(GLenum format)
{
    switch (format)
    {
        case GL_R8: case GL_R8I: case GL_R8UI: case GL_R8_SNORM: case GL_ALPHA8: case GL_LUMINANCE8:
        case GL_STENCIL_INDEX8:
            return 1;
        case GL_RG8: case GL_RG8I: case GL_RG8UI: case GL_RG8_SNORM: case GL_R16: case GL_R16F: case GL_R16I:
        case GL_R16UI: case GL_R16_SNORM: case GL_DEPTH_COMPONENT16: case GL_RGB565: case GL_RGB5_A1: case GL_RGBA4:
        case GL_LUMINANCE8_ALPHA8:
            return 2;
        case GL_RGB8:
            return 3;
        case GL_RGBA8: case GL_SRGB8_ALPHA8: case GL_RGBA8I: case GL_RGBA8UI: case GL_RGBA8_SNORM: case GL_RG16:
        case GL_RG16F: case GL_RG16I: case GL_RG16UI: case GL_RG16_SNORM: case GL_R32F: case GL_R32I: case GL_R32UI:
        case GL_R11F_G11F_B10F: case GL_RGB10_A2: case GL_RGB10_A2UI: case GL_RGB9_E5: case GL_DEPTH_COMPONENT24:
        case GL_DEPTH_COMPONENT32: case GL_DEPTH_COMPONENT32F: case GL_DEPTH24_STENCIL8: case GL_RGBA:
        case GL_SRGB8:
            return 4;
        case GL_RGB16F: case GL_RGB16: case GL_RGB16I: case GL_RGB16UI:
            return 6;
        case GL_RGBA16: case GL_RGBA16F: case GL_RGBA16I: case GL_RGBA16UI: case GL_RGBA16_SNORM: case GL_RG32F:
        case GL_RG32I: case GL_RG32UI: case GL_DEPTH32F_STENCIL8:
            return 8;
        case GL_RGB32F: case GL_RGB32I: case GL_RGB32UI:
            return 12;
        case GL_RGBA32F: case GL_RGBA32I: case GL_RGBA32UI:
            return 16;
        default:
            ++memstat.unknown_formats;
            memstat.last_unknown_format = format;
            return 4;
    }
}

static UINT64 memstat_level_bytes(GLenum format, GLsizei w, GLsizei h, GLsizei d)
{
    unsigned int block = memstat_block_bytes(format);

    if (block)
        return (UINT64)((max(w, 1) + 3) / 4) * ((max(h, 1) + 3) / 4) * block * max(d, 1);
    return (UINT64)max(w, 1) * max(h, 1) * max(d, 1) * memstat_texel_bytes(format);
}

static int memstat_tex_target(GLenum target, unsigned int *face)
{
    *face = 0;
    switch (target)
    {
        case GL_TEXTURE_1D: return TEX_1D;
        case GL_TEXTURE_1D_ARRAY: return TEX_1D_ARRAY;
        case GL_TEXTURE_2D: return TEX_2D;
        case GL_TEXTURE_2D_ARRAY: return TEX_2D_ARRAY;
        case GL_TEXTURE_3D: return TEX_3D;
        case GL_TEXTURE_CUBE_MAP: return TEX_CUBE;
        case GL_TEXTURE_CUBE_MAP_ARRAY: return TEX_CUBE_ARRAY;
        case GL_TEXTURE_RECTANGLE: return TEX_RECT;
        case GL_TEXTURE_2D_MULTISAMPLE: return TEX_2D_MS;
        case GL_TEXTURE_2D_MULTISAMPLE_ARRAY: return TEX_2D_MS_ARRAY;
        case GL_TEXTURE_BUFFER: return TEX_BUFFER;
        case GL_TEXTURE_CUBE_MAP_POSITIVE_X: case GL_TEXTURE_CUBE_MAP_NEGATIVE_X:
        case GL_TEXTURE_CUBE_MAP_POSITIVE_Y: case GL_TEXTURE_CUBE_MAP_NEGATIVE_Y:
        case GL_TEXTURE_CUBE_MAP_POSITIVE_Z: case GL_TEXTURE_CUBE_MAP_NEGATIVE_Z:
            *face = target - GL_TEXTURE_CUBE_MAP_POSITIVE_X;
            return TEX_CUBE;
        default: return -1;
    }
}

static int memstat_buf_target(GLenum target)
{
    switch (target)
    {
        case GL_ARRAY_BUFFER: return BUF_ARRAY;
        case GL_ELEMENT_ARRAY_BUFFER: return BUF_ELEMENT;
        case GL_PIXEL_PACK_BUFFER: return BUF_PACK;
        case GL_PIXEL_UNPACK_BUFFER: return BUF_UNPACK;
        case GL_COPY_READ_BUFFER: return BUF_COPY_READ;
        case GL_COPY_WRITE_BUFFER: return BUF_COPY_WRITE;
        case GL_UNIFORM_BUFFER: return BUF_UNIFORM;
        case GL_TEXTURE_BUFFER: return BUF_TEXTURE;
        case GL_TRANSFORM_FEEDBACK_BUFFER: return BUF_XFB;
        case GL_DRAW_INDIRECT_BUFFER: return BUF_INDIRECT;
        default: return -1;
    }
}

/* Called with memstat.cs held. */
static struct memstat_context *memstat_context(void)
{
    HGLRC rc = wglGetCurrentContext();
    unsigned int i;

    if (!rc)
        return NULL;
    for (i = 0; i < MEMSTAT_CONTEXTS; ++i)
    {
        if (memstat.contexts[i].rc == rc)
            return &memstat.contexts[i];
    }
    for (i = 0; i < MEMSTAT_CONTEXTS; ++i)
    {
        if (!memstat.contexts[i].rc)
        {
            memset(&memstat.contexts[i], 0, sizeof(memstat.contexts[i]));
            memstat.contexts[i].rc = rc;
            return &memstat.contexts[i];
        }
    }
    return NULL;
}

static int __cdecl memstat_kind_key_compare(const void *a, const void *b)
{
    const struct memstat_kind *x = a, *y = b;

    if (x->target != y->target) return x->target < y->target ? -1 : 1;
    if (x->format != y->format) return x->format < y->format ? -1 : 1;
    if (x->width != y->width) return x->width < y->width ? -1 : 1;
    if (x->height != y->height) return x->height < y->height ? -1 : 1;
    if (x->depth != y->depth) return x->depth < y->depth ? -1 : 1;
    return 0;
}

static int __cdecl memstat_kind_bytes_compare(const void *a, const void *b)
{
    const struct memstat_kind *x = a, *y = b;

    return x->bytes == y->bytes ? 0 : x->bytes > y->bytes ? -1 : 1;
}

/* The MEMSTAT_TOP_KINDS kinds of texture that hold the most bytes. Called with memstat.cs held. */
static void memstat_report_kinds(void)
{
    SIZE_T i, count = 0, merged = 0;

    for (i = 0; i < memstat.texture_size; ++i)
    {
        const struct memstat_texture *t = memstat.textures[i];
        struct memstat_kind *k;

        if (!t || !t->bytes)
            continue;
        if (!wined3d_array_reserve((void **)&memstat.kinds, &memstat.kinds_size, count + 1, sizeof(*memstat.kinds)))
            return;
        k = &memstat.kinds[count++];
        k->target = t->target;
        k->format = t->format;
        k->width = t->width;
        k->height = t->height;
        k->depth = t->depth;
        k->count = 1;
        k->bytes = t->bytes;
    }
    if (!count)
        return;
    qsort(memstat.kinds, count, sizeof(*memstat.kinds), memstat_kind_key_compare);
    for (i = 1; i < count; ++i)
    {
        if (!memstat_kind_key_compare(&memstat.kinds[merged], &memstat.kinds[i]))
        {
            memstat.kinds[merged].count += memstat.kinds[i].count;
            memstat.kinds[merged].bytes += memstat.kinds[i].bytes;
        }
        else
        {
            memstat.kinds[++merged] = memstat.kinds[i];
        }
    }
    ++merged;
    qsort(memstat.kinds, merged, sizeof(*memstat.kinds), memstat_kind_bytes_compare);
    fprintf(memstat.file, "  largest kinds of texture (target, internal format, size, count, MB):\n");
    for (i = 0; i < merged && i < MEMSTAT_TOP_KINDS; ++i)
    {
        const struct memstat_kind *k = &memstat.kinds[i];

        fprintf(memstat.file, "    %-12s %#6x %5dx%-5dx%-4d %6u %10.1f\n", tex_target_names[k->target], k->format,
                k->width, k->height, k->depth, k->count, k->bytes / 1048576.0);
    }
}

static void memstat_report(void)
{
    UINT64 tex[TEX_TARGETS] = {0}, buf_stream = 0, buf_static = 0, buf_dynamic = 0, rb = 0, total = 0;
    const struct wined3d_context_gl *context_gl = wined3d_context_gl_get_current();
    unsigned int tex_count[TEX_TARGETS] = {0}, buf_count = 0, rb_count = 0;
    LARGE_INTEGER now;
    SIZE_T i;

    QueryPerformanceCounter(&now);
    if (now.QuadPart < memstat.next_report)
        return;
    memstat.next_report = now.QuadPart + 10 * memstat.frequency;
    for (i = 0; i < memstat.texture_size; ++i)
    {
        if (!memstat.textures[i] || !memstat.textures[i]->bytes)
            continue;
        tex[memstat.textures[i]->target] += memstat.textures[i]->bytes;
        ++tex_count[memstat.textures[i]->target];
    }
    for (i = 0; i < memstat.buffer_size; ++i)
    {
        if (!memstat.buffers[i].bytes)
            continue;
        ++buf_count;
        switch (memstat.buffers[i].usage)
        {
            case GL_STREAM_DRAW: case GL_STREAM_READ: case GL_STREAM_COPY: buf_stream += memstat.buffers[i].bytes; break;
            case GL_STATIC_DRAW: case GL_STATIC_READ: case GL_STATIC_COPY: buf_static += memstat.buffers[i].bytes; break;
            default: buf_dynamic += memstat.buffers[i].bytes; break;
        }
    }
    for (i = 0; i < memstat.renderbuffer_size; ++i)
    {
        if (memstat.renderbuffers[i])
        {
            rb += memstat.renderbuffers[i];
            ++rb_count;
        }
    }
    for (i = 0; i < TEX_TARGETS; ++i)
        total += tex[i];
    total += buf_stream + buf_static + buf_dynamic + rb;
    fprintf(memstat.file, "%.1f s: OpenGL objects %.1f MB", (double)now.QuadPart / memstat.frequency, total / 1048576.0);
    if (context_gl && context_gl->c.device)
        fprintf(memstat.file, ", the adapter's resources %.1f MB",
                context_gl->c.device->adapter->vram_bytes_used / 1048576.0);
    fprintf(memstat.file, "\n");
    for (i = 0; i < TEX_TARGETS; ++i)
    {
        if (tex_count[i])
            fprintf(memstat.file, "  textures %-22s %6u %10.1f MB\n", tex_target_names[i], tex_count[i], tex[i] / 1048576.0);
    }
    fprintf(memstat.file, "  buffers %u: stream %.1f MB, static %.1f MB, dynamic %.1f MB\n", buf_count,
            buf_stream / 1048576.0, buf_static / 1048576.0, buf_dynamic / 1048576.0);
    fprintf(memstat.file, "  renderbuffers %u: %.1f MB\n", rb_count, rb / 1048576.0);
    if (memstat.unknown_formats)
        fprintf(memstat.file, "  %u texture levels of formats without a size here (last %#x), counted at 4 bytes a texel\n",
                memstat.unknown_formats, memstat.last_unknown_format);
    memstat_report_kinds();
    fflush(memstat.file);
}

static struct memstat_texture *memstat_texture(GLuint name, enum memstat_tex_target target)
{
    struct memstat_texture *t;

    if (!name || !wined3d_array_reserve((void **)&memstat.textures, &memstat.texture_size, name + 1,
            sizeof(*memstat.textures)))
        return NULL;
    if (!(t = memstat.textures[name]) && !(t = memstat.textures[name] = calloc(1, sizeof(*t))))
        return NULL;
    t->target = target;
    return t;
}

/* A level (and face) of the texture bound to "gl_target" on the active unit gets "bytes", in the internal
 * format "format" at the size w x h x d. */
static void memstat_set_level(GLenum gl_target, GLint level, UINT64 bytes, GLenum format, GLsizei w, GLsizei h,
        GLsizei d)
{
    struct memstat_context *ctx;
    struct memstat_texture *t;
    unsigned int face;
    int target;

    if ((target = memstat_tex_target(gl_target, &face)) < 0 || level < 0 || level >= MEMSTAT_LEVELS
            || !(ctx = memstat_context()) || ctx->unit >= MEMSTAT_UNITS
            || !(t = memstat_texture(ctx->textures[ctx->unit][target], target)))
        return;
    t->bytes -= t->level_face[level][face];
    t->level_face[level][face] = bytes;
    t->bytes += bytes;
    if (!t->format || level <= t->base_level || t->bytes == bytes)
    {
        t->format = format;
        t->base_level = level;
        t->width = w;
        t->height = h;
        t->depth = d;
    }
}

static void WINE_GLAPI memstat_glActiveTexture(GLenum unit)
{
    struct memstat_context *ctx;

    EnterCriticalSection(&memstat.cs);
    if ((ctx = memstat_context()))
        ctx->unit = unit - GL_TEXTURE0;
    LeaveCriticalSection(&memstat.cs);
    memstat.gl.glActiveTexture(unit);
}

static void WINE_GLAPI memstat_glBindTexture(GLenum target, GLuint name)
{
    struct memstat_context *ctx;
    unsigned int face;
    int t;

    EnterCriticalSection(&memstat.cs);
    if ((t = memstat_tex_target(target, &face)) >= 0 && (ctx = memstat_context()) && ctx->unit < MEMSTAT_UNITS)
        ctx->textures[ctx->unit][t] = name;
    LeaveCriticalSection(&memstat.cs);
    memstat.gl.glBindTexture(target, name);
}

static void WINE_GLAPI memstat_glDeleteTextures(GLsizei n, const GLuint *names)
{
    GLsizei i;

    EnterCriticalSection(&memstat.cs);
    for (i = 0; i < n; ++i)
    {
        if (names[i] < memstat.texture_size && memstat.textures[names[i]])
        {
            free(memstat.textures[names[i]]);
            memstat.textures[names[i]] = NULL;
        }
    }
    LeaveCriticalSection(&memstat.cs);
    memstat.gl.glDeleteTextures(n, names);
}

static void WINE_GLAPI memstat_glTexImage1D(GLenum target, GLint level, GLint format, GLsizei w, GLint border,
        GLenum f, GLenum type, const void *data)
{
    EnterCriticalSection(&memstat.cs);
    memstat_set_level(target, level, memstat_level_bytes(format, w, 1, 1), format, w, 1, 1);
    memstat_report();
    LeaveCriticalSection(&memstat.cs);
    memstat.gl.glTexImage1D(target, level, format, w, border, f, type, data);
}

static void WINE_GLAPI memstat_glTexImage2D(GLenum target, GLint level, GLint format, GLsizei w, GLsizei h,
        GLint border, GLenum f, GLenum type, const void *data)
{
    EnterCriticalSection(&memstat.cs);
    memstat_set_level(target, level, memstat_level_bytes(format, w, h, 1), format, w, h, 1);
    memstat_report();
    LeaveCriticalSection(&memstat.cs);
    memstat.gl.glTexImage2D(target, level, format, w, h, border, f, type, data);
}

static void WINE_GLAPI memstat_glTexImage3D(GLenum target, GLint level, GLint format, GLsizei w, GLsizei h,
        GLsizei d, GLint border, GLenum f, GLenum type, const void *data)
{
    EnterCriticalSection(&memstat.cs);
    memstat_set_level(target, level, memstat_level_bytes(format, w, h, d), format, w, h, d);
    memstat_report();
    LeaveCriticalSection(&memstat.cs);
    memstat.gl.glTexImage3D(target, level, format, w, h, d, border, f, type, data);
}

static void WINE_GLAPI memstat_glCompressedTexImage2D(GLenum target, GLint level, GLenum format, GLsizei w,
        GLsizei h, GLint border, GLsizei size, const void *data)
{
    EnterCriticalSection(&memstat.cs);
    memstat_set_level(target, level, size, format, w, h, 1);
    memstat_report();
    LeaveCriticalSection(&memstat.cs);
    memstat.gl.glCompressedTexImage2D(target, level, format, w, h, border, size, data);
}

static void WINE_GLAPI memstat_glCompressedTexImage3D(GLenum target, GLint level, GLenum format, GLsizei w,
        GLsizei h, GLsizei d, GLint border, GLsizei size, const void *data)
{
    EnterCriticalSection(&memstat.cs);
    memstat_set_level(target, level, size, format, w, h, d);
    memstat_report();
    LeaveCriticalSection(&memstat.cs);
    memstat.gl.glCompressedTexImage3D(target, level, format, w, h, d, border, size, data);
}

static void WINE_GLAPI memstat_glTexImage2DMultisample(GLenum target, GLsizei samples, GLenum format, GLsizei w,
        GLsizei h, GLboolean fixed)
{
    EnterCriticalSection(&memstat.cs);
    memstat_set_level(target, 0, (UINT64)w * h * samples * memstat_texel_bytes(format), format, w, h, 1);
    LeaveCriticalSection(&memstat.cs);
    memstat.gl.glTexImage2DMultisample(target, samples, format, w, h, fixed);
}

static void WINE_GLAPI memstat_glTexImage3DMultisample(GLenum target, GLsizei samples, GLenum format, GLsizei w,
        GLsizei h, GLsizei d, GLboolean fixed)
{
    EnterCriticalSection(&memstat.cs);
    memstat_set_level(target, 0, (UINT64)w * h * d * samples * memstat_texel_bytes(format), format, w, h, d);
    LeaveCriticalSection(&memstat.cs);
    memstat.gl.glTexImage3DMultisample(target, samples, format, w, h, d, fixed);
}

static void WINE_GLAPI memstat_glTexStorage2D(GLenum target, GLsizei levels, GLenum format, GLsizei w, GLsizei h)
{
    GLsizei i, f;

    EnterCriticalSection(&memstat.cs);
    for (i = 0; i < levels; ++i)
    {
        GLsizei lw = max(w >> i, 1), lh = max(target == GL_TEXTURE_1D_ARRAY ? h : h >> i, 1);
        UINT64 bytes = memstat_level_bytes(format, lw, lh, 1);
        if (target == GL_TEXTURE_CUBE_MAP)
            for (f = 0; f < 6; ++f) memstat_set_level(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, i, bytes, format, lw, lh, 1);
        else
            memstat_set_level(target, i, bytes, format, lw, lh, 1);
    }
    LeaveCriticalSection(&memstat.cs);
    memstat.gl.glTexStorage2D(target, levels, format, w, h);
}

static void WINE_GLAPI memstat_glTexStorage3D(GLenum target, GLsizei levels, GLenum format, GLsizei w, GLsizei h,
        GLsizei d)
{
    GLsizei i;

    EnterCriticalSection(&memstat.cs);
    for (i = 0; i < levels; ++i)
    {
        GLsizei lw = max(w >> i, 1), lh = max(h >> i, 1), ld = max(target == GL_TEXTURE_3D ? d >> i : d, 1);

        memstat_set_level(target, i, memstat_level_bytes(format, lw, lh, ld), format, lw, lh, ld);
    }
    LeaveCriticalSection(&memstat.cs);
    memstat.gl.glTexStorage3D(target, levels, format, w, h, d);
}

static void WINE_GLAPI memstat_glBindBuffer(GLenum target, GLuint name)
{
    struct memstat_context *ctx;
    int t;

    EnterCriticalSection(&memstat.cs);
    if ((t = memstat_buf_target(target)) >= 0 && (ctx = memstat_context()))
        ctx->buffers[t] = name;
    LeaveCriticalSection(&memstat.cs);
    memstat.gl.glBindBuffer(target, name);
}

static void WINE_GLAPI memstat_glBufferData(GLenum target, GLsizeiptr size, const void *data, GLenum usage)
{
    struct memstat_context *ctx;
    GLuint name;
    int t;

    EnterCriticalSection(&memstat.cs);
    if ((t = memstat_buf_target(target)) >= 0 && (ctx = memstat_context()) && (name = ctx->buffers[t])
            && wined3d_array_reserve((void **)&memstat.buffers, &memstat.buffer_size, name + 1, sizeof(*memstat.buffers)))
    {
        memstat.buffers[name].bytes = size;
        memstat.buffers[name].usage = usage;
    }
    memstat_report();
    LeaveCriticalSection(&memstat.cs);
    memstat.gl.glBufferData(target, size, data, usage);
}

static void WINE_GLAPI memstat_glDeleteBuffers(GLsizei n, const GLuint *names)
{
    GLsizei i;

    EnterCriticalSection(&memstat.cs);
    for (i = 0; i < n; ++i)
    {
        if (names[i] < memstat.buffer_size)
            memstat.buffers[names[i]].bytes = 0;
    }
    LeaveCriticalSection(&memstat.cs);
    memstat.gl.glDeleteBuffers(n, names);
}

static void WINE_GLAPI memstat_glBindRenderbuffer(GLenum target, GLuint name)
{
    struct memstat_context *ctx;

    EnterCriticalSection(&memstat.cs);
    if ((ctx = memstat_context()))
        ctx->renderbuffer = name;
    LeaveCriticalSection(&memstat.cs);
    memstat.gl.glBindRenderbuffer(target, name);
}

static void memstat_set_renderbuffer(UINT64 bytes)
{
    struct memstat_context *ctx;

    if ((ctx = memstat_context()) && ctx->renderbuffer && wined3d_array_reserve((void **)&memstat.renderbuffers,
            &memstat.renderbuffer_size, ctx->renderbuffer + 1, sizeof(*memstat.renderbuffers)))
        memstat.renderbuffers[ctx->renderbuffer] = bytes;
}

static void WINE_GLAPI memstat_glRenderbufferStorage(GLenum target, GLenum format, GLsizei w, GLsizei h)
{
    EnterCriticalSection(&memstat.cs);
    memstat_set_renderbuffer((UINT64)w * h * memstat_texel_bytes(format));
    LeaveCriticalSection(&memstat.cs);
    memstat.gl.glRenderbufferStorage(target, format, w, h);
}

static void WINE_GLAPI memstat_glRenderbufferStorageMultisample(GLenum target, GLsizei samples, GLenum format,
        GLsizei w, GLsizei h)
{
    EnterCriticalSection(&memstat.cs);
    memstat_set_renderbuffer((UINT64)w * h * max(samples, 1) * memstat_texel_bytes(format));
    LeaveCriticalSection(&memstat.cs);
    memstat.gl.glRenderbufferStorageMultisample(target, samples, format, w, h);
}

static void WINE_GLAPI memstat_glDeleteRenderbuffers(GLsizei n, const GLuint *names)
{
    GLsizei i;

    EnterCriticalSection(&memstat.cs);
    for (i = 0; i < n; ++i)
    {
        if (names[i] < memstat.renderbuffer_size)
            memstat.renderbuffers[names[i]] = 0;
    }
    LeaveCriticalSection(&memstat.cs);
    memstat.gl.glDeleteRenderbuffers(n, names);
}

/* After wined3d_gl_filter_install(), for each adapter (each wined3d instance has its own): the entries
 * here call on to what the table held, the same functions in every adapter's table. */
void wined3d_gl_memstat_install(struct wined3d_gl_info *gl_info)
{
    struct wined3d_gl_funcs *ops = &gl_info->gl_ops;
    struct wined3d_fbo_ops *fbo = &gl_info->fbo_ops;
    const char *path = getenv("WINESKIN_GL_MEM");
    LARGE_INTEGER frequency;

    if (!path || !*path)
        return;
    if (!memstat.file)
    {
        if (!(memstat.file = fopen(path, "w")))
            return;
        InitializeCriticalSection(&memstat.cs);
        QueryPerformanceFrequency(&frequency);
        memstat.frequency = frequency.QuadPart;
        fprintf(memstat.file, "OpenGL memory account of wined3d (gl_memstat.c), a report every 10 seconds\n");
    }

#define HOOK(table, name, field) do { if (table->field##name && table->field##name != (void *)memstat_##name) { \
        memstat.gl.name = (void *)table->field##name; table->field##name = (void *)memstat_##name; } } while (0)
    HOOK(ops, glActiveTexture, ext.p_);
    HOOK(ops, glBindTexture, gl.p_);
    HOOK(ops, glDeleteTextures, gl.p_);
    HOOK(ops, glTexImage1D, gl.p_);
    HOOK(ops, glTexImage2D, gl.p_);
    HOOK(ops, glTexImage3D, ext.p_);
    HOOK(ops, glCompressedTexImage2D, ext.p_);
    HOOK(ops, glCompressedTexImage3D, ext.p_);
    HOOK(ops, glTexImage2DMultisample, ext.p_);
    HOOK(ops, glTexImage3DMultisample, ext.p_);
    HOOK(ops, glTexStorage2D, ext.p_);
    HOOK(ops, glTexStorage3D, ext.p_);
    HOOK(ops, glBindBuffer, ext.p_);
    HOOK(ops, glBufferData, ext.p_);
    HOOK(ops, glDeleteBuffers, ext.p_);
    HOOK(fbo, glBindRenderbuffer, );
    HOOK(fbo, glRenderbufferStorage, );
    HOOK(fbo, glRenderbufferStorageMultisample, );
    HOOK(fbo, glDeleteRenderbuffers, );
#undef HOOK
    fflush(memstat.file);
}
