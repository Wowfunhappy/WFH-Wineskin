/*
 * WINESKIN: a frame capture for debugging rendering on the OpenGL backend.
 *
 * With WINESKIN_D3D_FRAME_DUMP set to a directory (a Windows path, such as
 * Z:\tmp\dump), creating a file named "go" in it captures the next frame, or
 * as many frames as the number in the file, one after the other in one listing (a
 * file named "go-indirect" the frame after the next one that dispatches a
 * compute shader with indirect arguments):
 * - frame.txt lists the frame's draws and compute dispatches in order, with
 *   their shaders (an indirect one with the arguments its buffer holds), the
 *   render target, and the textures the pixel or compute shader reads; draws to one render target in a row are a pass. After each
 *   draw come the samples it passed, the OpenGL draw buffers, color masks,
 *   depth state and program it ran with, and its OpenGL errors. Copies
 *   between textures and clears are listed where they happen ("copy:",
 *   "clear:");
 * - pNNNN.ppm is the first render target (or the depth buffer) as each pass
 *   left it (pNNNN-K.ppm the other render targets), cNNNN-cbK.bin and
 *   cNNNN-tK.bin the constant buffers and buffer views a dispatch reads (at
 *   most 1 MB of each), cNNNN-tK.ppm its small textures, and cNNNN-uK.ppm an unordered access view after a dispatch, at
 *   most 1920 pixels wide; float targets are tone-mapped (x / (1 + x)) and
 *   gamma-encoded. frame.txt has each image's range, mean and count of
 *   values that are not finite.
 * WINESKIN_D3D_FRAME_DUMP_PROBE=<x>,<y> prints the colour targets' values at
 * that pixel after each draw that changed them ("PROBE"), and each image the
 * dump reads (the textures of DETAILS=2) gets its texel at that position,
 * scaled from the pass's target to the image ("at probe").
 * WINESKIN_D3D_FRAME_DUMP_NEAR=<depth> finds the draws that flood a shadow map:
 * a draw into a depth-only target reports how many texels of each quarter of
 * the target hold at least that depth when the counts change ("NEAR"). The
 * first draw that adds more than 1000 to one of the first two quarters also
 * gets its details: vertex streams, vertex and pixel shader constant buffers
 * (32 words of each) and textures, viewport and rasterizer state, what OpenGL
 * has bound for the program's first samplers, the vertex shader's textures
 * (dNNNN-vs-tK.ppm, and dNNNN-vs-tK-view.ppm for a view that is a texture of
 * its own) and the shaders' byte code (vs-<pointer>.dxbc, ps-<pointer>.dxbc;
 * ~/WineskinTests/compat/tools/dxdis disassembles it). Later draws with the
 * same vertex shader list their details too. WINESKIN_D3D_FRAME_DUMP_DETAILS
 * lists them for every draw with the byte code of its shaders (gs-<pointer>.dxbc
 * too), and writes for each pass's first draw the pixel shader's constant
 * buffers (dNNNN-ps-cbK.bin). WINESKIN_D3D_FRAME_DUMP_DETAILS=2 also writes the
 * pixel shader's first 16 textures (ps-tNNN, for a 3D texture ps-tNNN-zK too, its
 * other slices, and each level and layer of a view that is a texture of its own),
 * each pass's depth/stencil buffer (pNNNN-depth), and each copy's destination and
 * source as the copy left them (copyNNNN-dst, copyNNNN-src, with the locations and
 * OpenGL formats in frame.txt). A target of at most 65536 texels is also written with
 * its values ("name"-WxHxC.f32).
 * Reading the targets back waits for the GPU; nothing runs when the variable
 * is not set.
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
#include <math.h>
#include "wined3d_private.h"
#include "wined3d_gl.h"

struct dump_target
{
    GLuint name;
    GLenum target;
    unsigned int level, layer, width, height;
    bool depth, integer;
    enum wined3d_format_id format;
};

static struct
{
    int enabled; /* 0: not looked up, 1: on, -1: off */
    char dir[MAX_PATH];
    bool active;
    /* Waiting for a frame with an indirect dispatch, and having seen one. */
    bool armed, triggered;
    unsigned int frames_left; /* frames still to capture after the current one */
    bool ps_textures;
    FILE *log;
    unsigned int pass, draw, dispatch, copy;
    struct dump_target target;
    /* The pass's other render targets. */
    struct dump_target targets[WINED3D_MAX_RENDER_TARGETS];
    /* The pass's depth/stencil buffer, when it has render targets too (written with
       WINESKIN_D3D_FRAME_DUMP_DETAILS=2) */
    struct dump_target depth_target;
    const struct wined3d_shader *last_ps;
    GLuint query;
    bool query_active;
    bool near_counts, all_details;
    bool probe;
    unsigned int probe_x, probe_y;
    float probe_values[4][4];
    unsigned int details_pass;
    const struct wined3d_shader *near_vs;
    float near_depth;
    unsigned int near[4];
} dump;

bool wined3d_gl_frame_dump_active;

/* A name for a shader that is the same in every run (FNV-1a of its byte code). */
unsigned int wined3d_shader_byte_code_hash(const struct wined3d_shader *shader)
{
    const uint8_t *data = (const uint8_t *)shader->byte_code;
    unsigned int hash = 0x811c9dc5, i;

    if (!data)
        return 0;
    for (i = 0; i < shader->byte_code_size; ++i)
        hash = (hash ^ data[i]) * 0x01000193;
    return hash;
}

static bool dump_enabled(void)
{
    const char *env;

    if (!dump.enabled)
    {
        if ((env = getenv("WINESKIN_D3D_FRAME_DUMP")) && *env && strlen(env) < MAX_PATH - 32)
        {
            strcpy(dump.dir, env);
            dump.enabled = 1;
        }
        else
        {
            dump.enabled = -1;
        }
    }
    return dump.enabled > 0;
}

static void dump_get_target(struct dump_target *target, struct wined3d_resource *resource,
        unsigned int level, unsigned int layer, const struct wined3d_format *format)
{
    struct wined3d_texture_gl *texture_gl;

    memset(target, 0, sizeof(*target));
    if (!resource || resource->type == WINED3D_RTYPE_BUFFER)
        return;
    texture_gl = wined3d_texture_gl(texture_from_resource(resource));
    target->name = texture_gl->texture_rgb.name ? texture_gl->texture_rgb.name : texture_gl->texture_srgb.name;
    target->target = texture_gl->target;
    target->level = level;
    target->layer = layer;
    target->width = wined3d_texture_get_level_width(&texture_gl->t, level);
    target->height = wined3d_texture_get_level_height(&texture_gl->t, level);
    /* a view that reads a depth texture's depth as a colour (R32_FLOAT_X8X24_TYPELESS) reads a depth image */
    target->depth = format->depth_size || format->stencil_size
            || resource->format->depth_size || resource->format->stencil_size;
    target->integer = !target->depth && (format->attrs & WINED3D_FORMAT_ATTR_INTEGER);
    target->format = format->id;
}

static void dump_view_target(struct dump_target *target, const struct wined3d_rendertarget_view *view)
{
    struct wined3d_texture *texture;

    memset(target, 0, sizeof(*target));
    if (!view || view->resource->type == WINED3D_RTYPE_BUFFER)
        return;
    texture = texture_from_resource(view->resource);
    dump_get_target(target, view->resource, view->sub_resource_idx % texture->level_count,
            view->resource->type == WINED3D_RTYPE_TEXTURE_3D ? 0
            : view->sub_resource_idx / texture->level_count, view->format);
}

/* Reads a level of a 2D texture the way a draw sees it: a shader fetches each texel into a float
 * framebuffer, which is read. The state it touches is put back. Returns whether "data" was filled. */
static bool dump_fetch_level(const struct wined3d_gl_info *gl_info, GLuint name, unsigned int level,
        unsigned int width, unsigned int height, float *data)
{
    static const char *vs_source = "#version 150\nvoid main()\n{\n"
            "    gl_Position = vec4(gl_VertexID == 1 ? 3.0 : -1.0, gl_VertexID == 2 ? 3.0 : -1.0, 0.0, 1.0);\n}\n";
    static const char *ps_source = "#version 150\nuniform sampler2D s;\nuniform int level;\nout vec4 o;\n"
            "void main()\n{\n    o = texelFetch(s, ivec2(gl_FragCoord.xy), level);\n}\n";
    GLint program = 0, draw_fbo = 0, read_fbo = 0, vao = 0, texture = 0, sampler = 0, viewport[4], status = 0;
    GLboolean blend, depth, scissor, stencil, cull, srgb, discard, mask[4];
    GLuint vs, ps, fetch, target, fbo, array;
    bool ok = false;
    GLint location;

    gl_info->gl_ops.gl.p_glGetIntegerv(GL_CURRENT_PROGRAM, &program);
    gl_info->gl_ops.gl.p_glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw_fbo);
    gl_info->gl_ops.gl.p_glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read_fbo);
    gl_info->gl_ops.gl.p_glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao);
    gl_info->gl_ops.gl.p_glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture);
    gl_info->gl_ops.gl.p_glGetIntegerv(GL_SAMPLER_BINDING, &sampler);
    gl_info->gl_ops.gl.p_glGetIntegerv(GL_VIEWPORT, viewport);
    GL_EXTCALL(glGetBooleani_v(GL_COLOR_WRITEMASK, 0, mask));
    blend = gl_info->gl_ops.gl.p_glIsEnabled(GL_BLEND);
    depth = gl_info->gl_ops.gl.p_glIsEnabled(GL_DEPTH_TEST);
    scissor = gl_info->gl_ops.gl.p_glIsEnabled(GL_SCISSOR_TEST);
    stencil = gl_info->gl_ops.gl.p_glIsEnabled(GL_STENCIL_TEST);
    cull = gl_info->gl_ops.gl.p_glIsEnabled(GL_CULL_FACE);
    srgb = gl_info->gl_ops.gl.p_glIsEnabled(GL_FRAMEBUFFER_SRGB);
    discard = gl_info->gl_ops.gl.p_glIsEnabled(GL_RASTERIZER_DISCARD);

    vs = GL_EXTCALL(glCreateShader(GL_VERTEX_SHADER));
    GL_EXTCALL(glShaderSource(vs, 1, &vs_source, NULL));
    GL_EXTCALL(glCompileShader(vs));
    ps = GL_EXTCALL(glCreateShader(GL_FRAGMENT_SHADER));
    GL_EXTCALL(glShaderSource(ps, 1, &ps_source, NULL));
    GL_EXTCALL(glCompileShader(ps));
    fetch = GL_EXTCALL(glCreateProgram());
    GL_EXTCALL(glAttachShader(fetch, vs));
    GL_EXTCALL(glAttachShader(fetch, ps));
    GL_EXTCALL(glLinkProgram(fetch));
    GL_EXTCALL(glGetProgramiv(fetch, GL_LINK_STATUS, &status));

    gl_info->gl_ops.gl.p_glGenTextures(1, &target);
    gl_info->gl_ops.gl.p_glBindTexture(GL_TEXTURE_2D, target);
    gl_info->gl_ops.gl.p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, width, height, 0, GL_RGBA, GL_FLOAT, NULL);
    gl_info->gl_ops.gl.p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    gl_info->fbo_ops.glGenFramebuffers(1, &fbo);
    gl_info->fbo_ops.glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    gl_info->fbo_ops.glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target, 0);
    GL_EXTCALL(glGenVertexArrays(1, &array));

    if (status && gl_info->fbo_ops.glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE)
    {
        gl_info->gl_ops.gl.p_glDisable(GL_BLEND);
        gl_info->gl_ops.gl.p_glDisable(GL_DEPTH_TEST);
        gl_info->gl_ops.gl.p_glDisable(GL_SCISSOR_TEST);
        gl_info->gl_ops.gl.p_glDisable(GL_STENCIL_TEST);
        gl_info->gl_ops.gl.p_glDisable(GL_CULL_FACE);
        gl_info->gl_ops.gl.p_glDisable(GL_FRAMEBUFFER_SRGB);
        gl_info->gl_ops.gl.p_glDisable(GL_RASTERIZER_DISCARD);
        GL_EXTCALL(glColorMaski(0, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE));
        gl_info->gl_ops.gl.p_glViewport(0, 0, width, height);
        GL_EXTCALL(glUseProgram(fetch));
        location = GL_EXTCALL(glGetUniformLocation(fetch, "level"));
        GL_EXTCALL(glUniform1i(location, level));
        GL_EXTCALL(glBindVertexArray(array));
        GL_EXTCALL(glBindSampler(0, 0));
        gl_info->gl_ops.gl.p_glBindTexture(GL_TEXTURE_2D, name);
        {
            GLint active = 0;

            gl_info->gl_ops.gl.p_glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
            GL_EXTCALL(glBindSampler(active - GL_TEXTURE0, 0));
            location = GL_EXTCALL(glGetUniformLocation(fetch, "s"));
            GL_EXTCALL(glUniform1i(location, active - GL_TEXTURE0));
            gl_info->gl_ops.gl.p_glDrawArrays(GL_TRIANGLES, 0, 3);
            gl_info->gl_ops.gl.p_glReadBuffer(GL_COLOR_ATTACHMENT0);
            gl_info->gl_ops.gl.p_glReadPixels(0, 0, width, height, GL_RGBA, GL_FLOAT, data);
            GL_EXTCALL(glBindSampler(active - GL_TEXTURE0, sampler));
        }
        ok = true;

        if (blend) gl_info->gl_ops.gl.p_glEnable(GL_BLEND);
        if (depth) gl_info->gl_ops.gl.p_glEnable(GL_DEPTH_TEST);
        if (scissor) gl_info->gl_ops.gl.p_glEnable(GL_SCISSOR_TEST);
        if (stencil) gl_info->gl_ops.gl.p_glEnable(GL_STENCIL_TEST);
        if (cull) gl_info->gl_ops.gl.p_glEnable(GL_CULL_FACE);
        if (srgb) gl_info->gl_ops.gl.p_glEnable(GL_FRAMEBUFFER_SRGB);
        if (discard) gl_info->gl_ops.gl.p_glEnable(GL_RASTERIZER_DISCARD);
        GL_EXTCALL(glColorMaski(0, mask[0], mask[1], mask[2], mask[3]));
        gl_info->gl_ops.gl.p_glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
    }

    GL_EXTCALL(glUseProgram(program));
    GL_EXTCALL(glBindVertexArray(vao));
    gl_info->gl_ops.gl.p_glBindTexture(GL_TEXTURE_2D, texture);
    gl_info->fbo_ops.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, draw_fbo);
    gl_info->fbo_ops.glBindFramebuffer(GL_READ_FRAMEBUFFER, read_fbo);
    GL_EXTCALL(glDeleteVertexArrays(1, &array));
    gl_info->fbo_ops.glDeleteFramebuffers(1, &fbo);
    gl_info->gl_ops.gl.p_glDeleteTextures(1, &target);
    GL_EXTCALL(glDeleteProgram(fetch));
    GL_EXTCALL(glDeleteShader(vs));
    GL_EXTCALL(glDeleteShader(ps));
    return ok;
}

/* Reads a texture level's layer back and writes it as "name".ppm. */
static void dump_write(struct wined3d_context_gl *context_gl, const struct dump_target *target, const char *name)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    unsigned int x, y, c, step, w, h, channels, bad = 0;
    float min[4], max[4], *data, *p;
    char path[MAX_PATH + 64];
    GLenum attachment, status;
    double sum[4] = {0};
    uint8_t *row;
    bool by_image;
    GLuint fbo;
    FILE *f;

    if (!target->name || !target->width || !target->height)
        return;
    if (target->target == GL_TEXTURE_2D_MULTISAMPLE || target->target == GL_TEXTURE_2D_MULTISAMPLE_ARRAY)
    {
        fprintf(dump.log, "  %s: multisample texture %u, not read\n", name, target->name);
        return;
    }
    channels = target->depth ? 1 : 4;
    if (!(data = malloc((size_t)target->width * target->height * channels * sizeof(*data))))
        return;

    attachment = target->depth ? GL_DEPTH_ATTACHMENT : GL_COLOR_ATTACHMENT0;
    gl_info->fbo_ops.glGenFramebuffers(1, &fbo);
    gl_info->fbo_ops.glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
    switch (target->target)
    {
        case GL_TEXTURE_2D_ARRAY:
        case GL_TEXTURE_3D:
        case GL_TEXTURE_1D_ARRAY:
        case GL_TEXTURE_CUBE_MAP_ARRAY:
            gl_info->fbo_ops.glFramebufferTextureLayer(GL_READ_FRAMEBUFFER, attachment,
                    target->name, target->level, target->layer);
            break;
        case GL_TEXTURE_CUBE_MAP:
            gl_info->fbo_ops.glFramebufferTexture2D(GL_READ_FRAMEBUFFER, attachment,
                    GL_TEXTURE_CUBE_MAP_POSITIVE_X + target->layer % 6, target->name, target->level);
            break;
        default:
            gl_info->fbo_ops.glFramebufferTexture2D(GL_READ_FRAMEBUFFER, attachment,
                    target->target, target->name, target->level);
            break;
    }
    gl_info->gl_ops.gl.p_glReadBuffer(target->depth ? GL_NONE : GL_COLOR_ATTACHMENT0);
    status = gl_info->fbo_ops.glCheckFramebufferStatus(GL_READ_FRAMEBUFFER);
    /* A 2D texture that can't be a framebuffer attachment (a compressed one) is read through a shader, or
     * with glGetTexImage() when that fails. With WINESKIN_D3D_FRAME_DUMP_FETCH set every 2D colour texture
     * is read through a shader, which shows what a draw samples. */
    by_image = target->target == GL_TEXTURE_2D && !target->depth && !target->integer
            && (status != GL_FRAMEBUFFER_COMPLETE || getenv("WINESKIN_D3D_FRAME_DUMP_FETCH"));
    if (status != GL_FRAMEBUFFER_COMPLETE && !by_image)
    {
        fprintf(dump.log, "  %s: texture %u (target %#x, level %u, layer %u) is not readable, status %#x\n",
                name, target->name, target->target, target->level, target->layer, status);
    }
    else
    {
        wined3d_context_gl_bind_bo(context_gl, GL_PIXEL_PACK_BUFFER, 0);
        gl_info->gl_ops.gl.p_glPixelStorei(GL_PACK_ALIGNMENT, 1);
        gl_info->gl_ops.gl.p_glPixelStorei(GL_PACK_ROW_LENGTH, 0);
        if (by_image && dump_fetch_level(gl_info, target->name, target->level, target->width, target->height, data))
        {
            fprintf(dump.log, "  %s: read through a shader\n", name);
        }
        else if (by_image)
        {
            GLint bound = 0;

            gl_info->gl_ops.gl.p_glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
            gl_info->gl_ops.gl.p_glBindTexture(GL_TEXTURE_2D, target->name);
            gl_info->gl_ops.gl.p_glGetTexImage(GL_TEXTURE_2D, target->level, GL_RGBA, GL_FLOAT, data);
            gl_info->gl_ops.gl.p_glBindTexture(GL_TEXTURE_2D, bound);
        }
        else if (target->depth)
        {
            gl_info->gl_ops.gl.p_glReadPixels(0, 0, target->width, target->height,
                    GL_DEPTH_COMPONENT, GL_FLOAT, data);
        }
        else if (target->integer)
        {
            /* Integer texels are read as integers and shown as value / 255. */
            int32_t *ints = (int32_t *)data;
            size_t i, count = (size_t)target->width * target->height * 4;

            gl_info->gl_ops.gl.p_glReadPixels(0, 0, target->width, target->height,
                    GL_RGBA_INTEGER, GL_INT, data);
            for (i = 0; i < count; ++i)
                data[i] = ints[i] / 255.0f;
        }
        else
        {
            gl_info->gl_ops.gl.p_glReadPixels(0, 0, target->width, target->height, GL_RGBA, GL_FLOAT, data);
        }
        while (gl_info->gl_ops.gl.p_glGetError());

        for (c = 0; c < channels; ++c)
        {
            min[c] = INFINITY;
            max[c] = -INFINITY;
        }
        for (p = data, y = 0; y < target->height; ++y)
        {
            for (x = 0; x < target->width; ++x)
            {
                for (c = 0; c < channels; ++c, ++p)
                {
                    if (!isfinite(*p))
                    {
                        ++bad;
                        continue;
                    }
                    if (*p < min[c]) min[c] = *p;
                    if (*p > max[c]) max[c] = *p;
                    sum[c] += *p;
                }
            }
        }
        fprintf(dump.log, "  %s: texture %u %s %ux%u level %u layer %u, not finite %u;", name, target->name,
                debug_d3dformat(target->format), target->width, target->height, target->level, target->layer, bad);
        for (c = 0; c < channels; ++c)
            fprintf(dump.log, " [%g %g mean %g]", min[c], max[c],
                    sum[c] / ((double)target->width * target->height));
        /* The texel under the PROBE pixel, its position scaled from the pass's target to this image (integer
         * texels as integers). */
        if (dump.probe && dump.target.width && dump.target.height && target != &dump.target)
        {
            unsigned int px = min((unsigned int)((uint64_t)dump.probe_x * target->width / dump.target.width), target->width - 1);
            unsigned int py = min((unsigned int)((uint64_t)dump.probe_y * target->height / dump.target.height), target->height - 1);

            p = data + ((size_t)py * target->width + px) * channels;
            fprintf(dump.log, " at probe %u,%u:", px, py);
            for (c = 0; c < channels; ++c)
                fprintf(dump.log, target->integer ? " %.0f" : " %.9g", target->integer ? p[c] * 255.0f : p[c]);
        }
        fprintf(dump.log, "\n");

        /* A small image is also written with its values: "name".f32, floats, the channels of a texel in
         * turn, rows from the top (a texture of 16-bit floats that holds a histogram shows nothing as
         * colours). */
        if ((size_t)target->width * target->height <= 65536)
        {
            sprintf(path, "%s\\%s-%ux%ux%u.f32", dump.dir, name, target->width, target->height, channels);
            if ((f = fopen(path, "wb")))
            {
                fwrite(data, sizeof(*data), (size_t)target->width * target->height * channels, f);
                fclose(f);
            }
        }

        step = (target->width + 1919) / 1920;
        w = target->width / step;
        h = target->height / step;
        sprintf(path, "%s\\%s.ppm", dump.dir, name);
        if (w && h && (row = malloc(w * 3)) && (f = fopen(path, "wb")))
        {
            bool tonemap = !target->depth && !target->integer && max[0] > 1.001f;

            fprintf(f, "P6\n%u %u\n255\n", w, h);
            for (y = 0; y < h; ++y)
            {
                for (x = 0; x < w; ++x)
                {
                    p = &data[((size_t)y * step * target->width + x * step) * channels];
                    for (c = 0; c < 3; ++c)
                    {
                        float v = p[channels == 1 ? 0 : c];

                        if (!isfinite(v))
                            v = c ? 0.0f : 1.0f;
                        else if (v < 0.0f)
                            v = 0.0f;
                        if (tonemap)
                            v = powf(v / (1.0f + v), 1.0f / 2.2f);
                        else if (v > 1.0f)
                            v = 1.0f;
                        row[x * 3 + c] = (uint8_t)(v * 255.0f + 0.5f);
                    }
                }
                fwrite(row, 1, w * 3, f);
            }
            fclose(f);
            free(row);
        }
    }

    /* the read framebuffer wined3d has bound, which its framebuffer blits take as bound */
    gl_info->fbo_ops.glBindFramebuffer(GL_READ_FRAMEBUFFER, context_gl->fbo_read_binding);
    gl_info->fbo_ops.glDeleteFramebuffers(1, &fbo);
    while (gl_info->gl_ops.gl.p_glGetError());
    context_invalidate_state(&context_gl->c, STATE_FRAMEBUFFER);
    free(data);
}

/* Prints the first words of a buffer's OpenGL buffer object. */
static void dump_buffer_words(struct wined3d_context_gl *context_gl, struct wined3d_buffer *buffer,
        unsigned int offset, unsigned int count)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct wined3d_bo_gl *bo_gl;
    uint32_t words[32] = {0};
    unsigned int i;

    if (!buffer->buffer_object)
    {
        fprintf(dump.log, " (no buffer object)\n");
        return;
    }
    bo_gl = wined3d_bo_gl(buffer->buffer_object);
    count = min(count, ARRAY_SIZE(words));
    if (offset >= buffer->resource.size)
        count = 0;
    count = min(count, (buffer->resource.size - offset) / 4);
    /* The OpenGL buffer lags a constant buffer that programs load as uniforms (cb_uniforms_gl.c). */
    wined3d_bo_gl_update_stale(context_gl, bo_gl);
    /* through the copy binding, which no draw state uses */
    GL_EXTCALL(glBindBuffer(GL_COPY_READ_BUFFER, bo_gl->id));
    GL_EXTCALL(glGetBufferSubData(GL_COPY_READ_BUFFER, bo_gl->b.buffer_offset + offset, count * 4, words));
    GL_EXTCALL(glBindBuffer(GL_COPY_READ_BUFFER, 0));
    while (gl_info->gl_ops.gl.p_glGetError());
    fprintf(dump.log, " bo %u +%u:", bo_gl->id, offset);
    for (i = 0; i < count; ++i)
        fprintf(dump.log, " %#x", words[i]);
    fprintf(dump.log, "\n");
}

/* Writes up to "max_size" bytes of a buffer's OpenGL buffer object to "name".bin. */
static void dump_buffer_file_max(struct wined3d_context_gl *context_gl, struct wined3d_buffer *buffer,
        unsigned int offset, const char *name, unsigned int max_size)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct wined3d_bo_gl *bo_gl;
    char path[MAX_PATH + 64];
    unsigned int size;
    void *data;
    FILE *f;

    if (!buffer->buffer_object || offset >= buffer->resource.size)
        return;
    size = min(buffer->resource.size - offset, max_size);
    if (!(data = malloc(size)))
        return;
    bo_gl = wined3d_bo_gl(buffer->buffer_object);
    wined3d_bo_gl_update_stale(context_gl, bo_gl);
    wined3d_context_gl_bind_bo(context_gl, bo_gl->binding, bo_gl->id);
    GL_EXTCALL(glGetBufferSubData(bo_gl->binding, bo_gl->b.buffer_offset + offset, size, data));
    wined3d_context_gl_bind_bo(context_gl, bo_gl->binding, 0);
    while (gl_info->gl_ops.gl.p_glGetError());
    sprintf(path, "%s\\%s.bin", dump.dir, name);
    if ((f = fopen(path, "wb")))
    {
        fwrite(data, 1, size, f);
        fclose(f);
    }
    free(data);
}

static void dump_buffer_file(struct wined3d_context_gl *context_gl, struct wined3d_buffer *buffer,
        unsigned int offset, const char *name)
{
    dump_buffer_file_max(context_gl, buffer, offset, name, 0x100000);
}

/* Writes the stored blocks of level 0 of a compressed texture (up to 128 MB) to "name".blocks; the texture's other
 * levels are not written. */
static void dump_compressed_blocks(struct wined3d_context_gl *context_gl, const struct dump_target *target,
        const struct wined3d_format *format, const char *name)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    char path[MAX_PATH + 64];
    GLint size = 0;
    void *data;
    FILE *f;

    if (!(format->attrs & WINED3D_FORMAT_ATTR_COMPRESSED) || target->target != GL_TEXTURE_2D || target->level)
        return;
    wined3d_context_gl_bind_texture(context_gl, GL_TEXTURE_2D, target->name);
    gl_info->gl_ops.gl.p_glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_COMPRESSED_IMAGE_SIZE, &size);
    if (size > 0 && size <= 0x8000000 && (data = malloc(size)))
    {
        wined3d_context_gl_bind_bo(context_gl, GL_PIXEL_PACK_BUFFER, 0);
        GL_EXTCALL(glGetCompressedTexImage(GL_TEXTURE_2D, 0, data));
        sprintf(path, "%s\\%s.blocks", dump.dir, name);
        if ((f = fopen(path, "wb")))
        {
            fwrite(data, 1, size, f);
            fclose(f);
        }
        free(data);
    }
    wined3d_context_gl_bind_texture(context_gl, GL_TEXTURE_2D, 0);
    while (gl_info->gl_ops.gl.p_glGetError());
}

static void dump_end_pass(struct wined3d_context_gl *context_gl)
{
    unsigned int i;
    char name[32];

    if (!dump.target.name)
        return;
    sprintf(name, "p%04u", dump.pass);
    dump_write(context_gl, &dump.target, name);
    for (i = 1; i < ARRAY_SIZE(dump.targets); ++i)
    {
        sprintf(name, "p%04u-%u", dump.pass, i);
        dump_write(context_gl, &dump.targets[i], name);
    }
    if (dump.ps_textures)
    {
        sprintf(name, "p%04u-depth", dump.pass);
        dump_write(context_gl, &dump.depth_target, name);
    }
    memset(&dump.target, 0, sizeof(dump.target));
    memset(dump.targets, 0, sizeof(dump.targets));
    memset(&dump.depth_target, 0, sizeof(dump.depth_target));
    ++dump.pass;
}

/* The elements a buffer view covers, the OpenGL buffer its buffer texture reads (its own copy of the viewed range,
 * "range", with the RGBA32F elements of a converted format) and its first 8 elements as the shader reads them, with
 * the buffer's words at the view's first element. */
static void dump_buffer_view_elements(struct wined3d_context_gl *context_gl, const struct wined3d_shader_resource_view *view)
{
    const struct wined3d_gl_view *gl_view = &wined3d_shader_resource_view_gl((struct wined3d_shader_resource_view *)view)->gl_view;
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    unsigned int element_size = view->format->byte_count, i;
    uint32_t words[32] = {0};

    if (view->format->id == WINED3DFMT_UNKNOWN)
        element_size = view->desc.flags & WINED3D_VIEW_BUFFER_RAW ? 4 : 0;
    fprintf(dump.log, "         view: elements %u+%u of %u bytes", view->desc.u.buffer.start_idx,
            view->desc.u.buffer.count, element_size);
    if (gl_view->range_bo)
        fprintf(dump.log, ", range buffer %u = bytes %u+%u of buffer %u%s%s", gl_view->range_bo, gl_view->range_offset,
                gl_view->range_size, gl_view->range_source, gl_view->range_convert ? " converted from " : "",
                gl_view->range_convert ? debug_d3dformat(gl_view->range_convert->f.id) : "");
    fprintf(dump.log, "\n");
    if (element_size)
    {
        fprintf(dump.log, "         source at the first element:");
        dump_buffer_words(context_gl, buffer_from_resource(view->resource),
                view->desc.u.buffer.start_idx * element_size, 16);
    }
    if (!gl_view->range_bo)
        return;
    GL_EXTCALL(glBindBuffer(GL_COPY_READ_BUFFER, gl_view->range_bo));
    GL_EXTCALL(glGetBufferSubData(GL_COPY_READ_BUFFER, 0, gl_view->range_convert ? 32 * 4
            : min(gl_view->range_size, 16 * 4), words));
    GL_EXTCALL(glBindBuffer(GL_COPY_READ_BUFFER, 0));
    while (gl_info->gl_ops.gl.p_glGetError());
    fprintf(dump.log, "         range buffer:");
    if (gl_view->range_convert)
    {
        for (i = 0; i < 8; ++i)
        {
            const float *f = (const float *)&words[i * 4];
            fprintf(dump.log, " {%.4g %.4g %.4g %.4g}", f[0], f[1], f[2], f[3]);
        }
    }
    else
    {
        for (i = 0; i < min(gl_view->range_size / 4, 16); ++i)
            fprintf(dump.log, " %#x", words[i]);
    }
    fprintf(dump.log, "\n");
}

static void dump_shader_resources(const struct wined3d_state *state, enum wined3d_shader_type type)
{
    const struct wined3d_shader *shader = state->shader[type];
    unsigned int i, count = 0;

    if (!shader)
        return;
    for (i = 0; i < ARRAY_SIZE(shader->reg_maps.resource_info); ++i)
    {
        const struct wined3d_shader_resource_view *view = state->shader_resource_view[type][i];
        struct wined3d_texture_gl *texture_gl;

        if (!shader->reg_maps.resource_info[i].type)
            continue;
        ++count;
        if (!view)
        {
            fprintf(dump.log, "      t%u: none\n", i);
        }
        else if (view->resource->type == WINED3D_RTYPE_BUFFER)
        {
            fprintf(dump.log, "      t%u: buffer %p %s, %u bytes", i, view->resource,
                    debug_d3dformat(view->format->id), view->resource->size);
            /* the buffer's first words, with the details of draws, and what the view reads */
            if (dump.all_details && type != WINED3D_SHADER_TYPE_COMPUTE && wined3d_context_gl_get_current())
            {
                fprintf(dump.log, ";");
                dump_buffer_words(wined3d_context_gl_get_current(), buffer_from_resource(view->resource), 0, 40);
                dump_buffer_view_elements(wined3d_context_gl_get_current(), view);
            }
            else
                fprintf(dump.log, "\n");
        }
        else
        {
            texture_gl = wined3d_texture_gl(texture_from_resource(view->resource));
            fprintf(dump.log, "      t%u: texture %u (view %u) %s as %s, %ux%ux%u, target %#x, levels %u+%u,"
                    " layers %u+%u\n", i,
                    texture_gl->texture_rgb.name ? texture_gl->texture_rgb.name : texture_gl->texture_srgb.name,
                    wined3d_shader_resource_view_gl((struct wined3d_shader_resource_view *)view)->gl_view.name,
                    debug_d3dformat(view->resource->format->id), debug_d3dformat(view->format->id),
                    texture_gl->t.resource.width, texture_gl->t.resource.height, texture_gl->t.resource.depth,
                    texture_gl->target, view->desc.u.texture.level_idx, view->desc.u.texture.level_count,
                    view->desc.u.texture.layer_idx, view->desc.u.texture.layer_count);
        }
    }
    fprintf(dump.log, "      (%u resources declared)\n", count);
}

/* WINESKIN_GPU_TIMES=1: what the GPU spends on each render target. Every 240th frame (every <n>th with
 * WINESKIN_GPU_TIMES_EVERY=<n>) runs with a GL_TIME_ELAPSED query around each run of draws to one
 * render target; at the frame's end the times
 * are added up by target and printed, largest first, with the frame's own duration and, for each
 * target, the time the command stream took to issue its runs: a query's time runs from the GPU
 * reaching its start to the GPU reaching its end, so a run the command stream issues slowly, waiting
 * in between, shows that wait as GPU time. Clears and copies between the runs are in
 * no query; each OpenCL batch is a run of its own. WINESKIN_GPU_TIMES=draws times each draw on its own
 * and adds the times up by vertex and pixel shader instead, naming the shaders by the pointers a frame
 * dump names their byte code by (vs-<pointer>.dxbc, ps-<pointer>.dxbc). */
#define GPU_TIMES_MAX_PASSES 4096
#define GPU_TIMES_INTERVAL 240

static struct
{
    int enabled; /* 0: not looked up, 1: on, 2: by draw, -1: off */
    unsigned int frame, pass_count, interval;
    bool query_open;
    LONGLONG frame_start;
    struct
    {
        GLuint query, name;
        unsigned int level, layer, width, height, draws;
        enum wined3d_format_id format;
        LONGLONG cpu_start, cpu_time; /* when the run's first draw was issued, and how long until the next run's */
        const void *vs, *ps; /* with WINESKIN_GPU_TIMES=draws */
    } passes[GPU_TIMES_MAX_PASSES];
} gpu_times;

bool wined3d_gl_gpu_times_active;

static LONGLONG gpu_times_now(void)
{
    LARGE_INTEGER t;

    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

void wined3d_gl_gpu_times_draw(struct wined3d_context_gl *context_gl, const struct wined3d_state *state)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    const struct wined3d_rendertarget_view *view;
    struct dump_target target;
    unsigned int i;

    if (!(view = state->fb.render_targets[0]))
        view = state->fb.depth_stencil;
    dump_view_target(&target, view);
    i = gpu_times.pass_count;
    if (gpu_times.enabled != 2 && i && gpu_times.query_open && gpu_times.passes[i - 1].name == target.name
            && gpu_times.passes[i - 1].level == target.level && gpu_times.passes[i - 1].layer == target.layer)
    {
        ++gpu_times.passes[i - 1].draws;
        return;
    }
    if (gpu_times.query_open)
    {
        GL_EXTCALL(glEndQuery(GL_TIME_ELAPSED));
        gpu_times.query_open = false;
        gpu_times.passes[i - 1].cpu_time = gpu_times_now() - gpu_times.passes[i - 1].cpu_start;
    }
    if (i == GPU_TIMES_MAX_PASSES)
        return;
    if (!gpu_times.passes[i].query)
        GL_EXTCALL(glGenQueries(1, &gpu_times.passes[i].query));
    gpu_times.passes[i].name = target.name;
    gpu_times.passes[i].level = target.level;
    gpu_times.passes[i].layer = target.layer;
    gpu_times.passes[i].width = target.width;
    gpu_times.passes[i].height = target.height;
    gpu_times.passes[i].format = target.format;
    gpu_times.passes[i].draws = 1;
    gpu_times.passes[i].cpu_start = gpu_times_now();
    gpu_times.passes[i].cpu_time = 0;
    gpu_times.passes[i].vs = state->shader[WINED3D_SHADER_TYPE_VERTEX];
    gpu_times.passes[i].ps = state->shader[WINED3D_SHADER_TYPE_PIXEL];
    GL_EXTCALL(glBeginQuery(GL_TIME_ELAPSED, gpu_times.passes[i].query));
    gpu_times.query_open = true;
    ++gpu_times.pass_count;
}

/* An OpenCL batch is about to be enqueued ("begin"), or has been: it is a run of its own, named 0. */
void wined3d_gl_gpu_times_batch(struct wined3d_context_gl *context_gl, bool begin)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    unsigned int i = gpu_times.pass_count;

    if (gpu_times.query_open)
    {
        GL_EXTCALL(glEndQuery(GL_TIME_ELAPSED));
        gpu_times.query_open = false;
        gpu_times.passes[i - 1].cpu_time = gpu_times_now() - gpu_times.passes[i - 1].cpu_start;
    }
    if (!begin || i == GPU_TIMES_MAX_PASSES)
        return;
    if (!gpu_times.passes[i].query)
        GL_EXTCALL(glGenQueries(1, &gpu_times.passes[i].query));
    memset(&gpu_times.passes[i].name, 0, sizeof(gpu_times.passes[i]) - offsetof(typeof(gpu_times.passes[i]), name));
    gpu_times.passes[i].layer = ~0u;
    gpu_times.passes[i].draws = 1;
    gpu_times.passes[i].cpu_start = gpu_times_now();
    GL_EXTCALL(glBeginQuery(GL_TIME_ELAPSED, gpu_times.passes[i].query));
    gpu_times.query_open = true;
    ++gpu_times.pass_count;
}

static void gpu_times_present(struct wined3d_context_gl *context_gl)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    unsigned int i, j, count, printed;
    LARGE_INTEGER freq;
    GLuint64 ns[GPU_TIMES_MAX_PASSES], total = 0;
    LONGLONG now;

    if (!gpu_times.enabled)
    {
        const char *env = getenv("WINESKIN_GPU_TIMES");

        gpu_times.enabled = !env ? -1 : !strcmp(env, "draws") ? 2 : 1;
        env = getenv("WINESKIN_GPU_TIMES_EVERY");
        if (!env || !(gpu_times.interval = strtoul(env, NULL, 10)))
            gpu_times.interval = GPU_TIMES_INTERVAL;
    }
    if (gpu_times.enabled < 0)
        return;
    now = gpu_times_now();
    if (wined3d_gl_gpu_times_active)
    {
        wined3d_gl_gpu_times_active = false;
        count = gpu_times.pass_count;
        if (gpu_times.query_open)
        {
            GL_EXTCALL(glEndQuery(GL_TIME_ELAPSED));
            gpu_times.query_open = false;
            gpu_times.passes[count - 1].cpu_time = now - gpu_times.passes[count - 1].cpu_start;
        }
        /* A query whose result doesn't come within a second costs this frame its sample: a blocking read of
         * such a query can wait without end (Nex Machina, now and then). */
        {
            GLuint available = 1;
            unsigned int tries = 0;

            gl_info->gl_ops.gl.p_glFlush();
            for (i = 0; i < count && available; ++i)
            {
                while ((GL_EXTCALL(glGetQueryObjectuiv(gpu_times.passes[i].query, GL_QUERY_RESULT_AVAILABLE,
                        &available)), !available) && ++tries < 1000)
                    Sleep(1);
            }
            if (!available)
            {
                MESSAGE("GPUTIMES frame skipped: its queries' results didn't come within a second.\n");
                gpu_times.pass_count = 0;
                gpu_times.frame_start = gpu_times_now();
                return;
            }
        }
        for (i = 0; i < count; ++i)
        {
            ns[i] = 0;
            GL_EXTCALL(glGetQueryObjectui64v(gpu_times.passes[i].query, GL_QUERY_RESULT, &ns[i]));
            total += ns[i];
        }
        /* A target's runs are added to its first (by draw: a pair of shaders' draws, to the first). */
        for (i = 0; i < count; ++i)
        {
            for (j = 0; j < i; ++j)
            {
                if (gpu_times.passes[j].draws && (gpu_times.enabled == 2
                        ? gpu_times.passes[j].name && gpu_times.passes[i].name
                        && gpu_times.passes[j].vs == gpu_times.passes[i].vs && gpu_times.passes[j].ps == gpu_times.passes[i].ps
                        : gpu_times.passes[j].name == gpu_times.passes[i].name))
                {
                    ns[j] += ns[i];
                    gpu_times.passes[j].cpu_time += gpu_times.passes[i].cpu_time;
                    gpu_times.passes[j].draws += gpu_times.passes[i].draws;
                    gpu_times.passes[j].layer = ~0u; /* several */
                    gpu_times.passes[i].draws = 0;
                    ns[i] = 0;
                    break;
                }
            }
        }
        QueryPerformanceFrequency(&freq);
        MESSAGE("GPUTIMES frame %.1f ms on the command stream; GPU %.2f ms in %u runs of draws:\n",
                (now - gpu_times.frame_start) * 1000.0 / freq.QuadPart, total / 1e6, count);
        for (printed = 0; printed < 10; ++printed)
        {
            for (i = 0, j = ~0u; i < count; ++i)
            {
                if (gpu_times.passes[i].draws && (j == ~0u || ns[i] > ns[j]))
                    j = i;
            }
            if (j == ~0u)
                break;
            if (!gpu_times.passes[j].name)
                MESSAGE("GPUTIMES   GPU %6.2f ms, issued in %6.2f ms: %4u OpenCL batches\n", ns[j] / 1e6,
                        gpu_times.passes[j].cpu_time * 1000.0 / freq.QuadPart, gpu_times.passes[j].draws);
            else if (gpu_times.enabled == 2)
                MESSAGE("GPUTIMES   GPU %6.2f ms, issued in %6.2f ms: %4u draws  vs %p ps %p, first into texture %u %s %ux%u\n",
                        ns[j] / 1e6, gpu_times.passes[j].cpu_time * 1000.0 / freq.QuadPart, gpu_times.passes[j].draws,
                        gpu_times.passes[j].vs, gpu_times.passes[j].ps, gpu_times.passes[j].name,
                        debug_d3dformat(gpu_times.passes[j].format), gpu_times.passes[j].width, gpu_times.passes[j].height);
            else
            MESSAGE("GPUTIMES   GPU %6.2f ms, issued in %6.2f ms: %4u draws  texture %u %s %ux%u\n", ns[j] / 1e6,
                    gpu_times.passes[j].cpu_time * 1000.0 / freq.QuadPart, gpu_times.passes[j].draws,
                    gpu_times.passes[j].name, debug_d3dformat(gpu_times.passes[j].format),
                    gpu_times.passes[j].width, gpu_times.passes[j].height);
            gpu_times.passes[j].draws = 0;
        }
    }
    gpu_times.pass_count = 0;
    gpu_times.frame_start = gpu_times_now();
    if (!(++gpu_times.frame % gpu_times.interval))
        wined3d_gl_gpu_times_active = true;
}

static void dump_shader_code(const struct wined3d_state *state);

void wined3d_gl_frame_dump_draw(struct wined3d_context_gl *context_gl, const struct wined3d_state *state,
        const struct wined3d_draw_parameters *parameters)
{
    const struct wined3d_rendertarget_view *view;
    struct dump_target target;
    unsigned int i;

    if (!dump.active)
        return;

    if (!(view = state->fb.render_targets[0]))
        view = state->fb.depth_stencil;
    dump_view_target(&target, view);
    if (target.name != dump.target.name || target.level != dump.target.level || target.layer != dump.target.layer)
    {
        dump_end_pass(context_gl);
        dump.target = target;
        dump.last_ps = (void *)~(ULONG_PTR)0;
        fprintf(dump.log, "pass %u: target texture %u %s %ux%u level %u layer %u; targets", dump.pass,
                target.name, debug_d3dformat(target.format), target.width, target.height, target.level,
                target.layer);
        for (i = 0; i < ARRAY_SIZE(state->fb.render_targets); ++i)
        {
            if (i)
                dump_view_target(&dump.targets[i], state->fb.render_targets[i]);
            if ((view = state->fb.render_targets[i]) && view->resource->type != WINED3D_RTYPE_BUFFER)
                fprintf(dump.log, " %u:%u(%s)", i,
                        wined3d_texture_gl(texture_from_resource(view->resource))->texture_rgb.name,
                        debug_d3dformat(view->format->id));
        }
        if (state->fb.render_targets[0])
            dump_view_target(&dump.depth_target, state->fb.depth_stencil);
        if ((view = state->fb.depth_stencil) && view->resource->type != WINED3D_RTYPE_BUFFER)
            fprintf(dump.log, " depth:%u(%s)",
                    wined3d_texture_gl(texture_from_resource(view->resource))->texture_rgb.name,
                    debug_d3dformat(view->format->id));
        fprintf(dump.log, "\n");
    }

    fprintf(dump.log, "  draw %u: vs %p hs %p gs %p ps %p", dump.draw++, state->shader[WINED3D_SHADER_TYPE_VERTEX],
            state->shader[WINED3D_SHADER_TYPE_HULL], state->shader[WINED3D_SHADER_TYPE_GEOMETRY],
            state->shader[WINED3D_SHADER_TYPE_PIXEL]);
    if (parameters->indirect)
    {
        fprintf(dump.log, " %sindirect, buffer %p", parameters->indexed ? "indexed " : "", parameters->u.indirect.buffer);
        wined3d_cl_finish();
        dump_buffer_words(context_gl, parameters->u.indirect.buffer, parameters->u.indirect.offset,
                parameters->indexed ? 5 : 4);
    }
    else
        fprintf(dump.log, " %s%u x%u\n", parameters->indexed ? "indexed " : "",
                parameters->u.direct.index_count, parameters->u.direct.instance_count);
    if (state->shader[WINED3D_SHADER_TYPE_PIXEL] != dump.last_ps)
    {
        dump.last_ps = state->shader[WINED3D_SHADER_TYPE_PIXEL];
        dump_shader_resources(state, WINED3D_SHADER_TYPE_PIXEL);
    }

    /* With the details, the shaders' byte code and the pixel pipeline's unordered access views are known
     * of a draw that is skipped too. */
    if (dump.all_details)
    {
        unsigned int u;

        dump_shader_code(state);
        for (u = 0; u < MAX_UNORDERED_ACCESS_VIEWS; ++u)
        {
            const struct wined3d_unordered_access_view *uav = state->unordered_access_view[WINED3D_PIPELINE_GRAPHICS][u];

            if (!uav)
                continue;
            if (uav->resource->type == WINED3D_RTYPE_BUFFER)
                fprintf(dump.log, "      ps u%u: buffer %p %s, %u bytes\n", u, uav->resource,
                        debug_d3dformat(uav->format->id), uav->resource->size);
            else
                fprintf(dump.log, "      ps u%u: texture %p %s as %s, %ux%ux%u, level %u, layers %u+%u\n", u, uav->resource,
                        debug_d3dformat(uav->resource->format->id), debug_d3dformat(uav->format->id),
                        uav->resource->width, uav->resource->height, uav->resource->depth,
                        uav->desc.u.texture.level_idx, uav->desc.u.texture.layer_idx, uav->desc.u.texture.layer_count);
        }
    }

    /* Count the samples the draw passes, unless the application is counting. */
    {
        const struct wined3d_gl_info *gl_info = context_gl->gl_info;
        GLint current[2] = {0};

        GL_EXTCALL(glGetQueryiv(GL_SAMPLES_PASSED, GL_CURRENT_QUERY, &current[0]));
        GL_EXTCALL(glGetQueryiv(GL_ANY_SAMPLES_PASSED, GL_CURRENT_QUERY, &current[1]));
        while (gl_info->gl_ops.gl.p_glGetError());
        if (dump.query_active)
        {
            /* The previous draw was skipped. */
            GL_EXTCALL(glEndQuery(GL_SAMPLES_PASSED));
            dump.query_active = false;
            fprintf(dump.log, "    -> skipped\n");
        }
        else if (!current[0] && !current[1])
        {
            if (!dump.query)
                GL_EXTCALL(glGenQueries(1, &dump.query));
            GL_EXTCALL(glBeginQuery(GL_SAMPLES_PASSED, dump.query));
            dump.query_active = true;
        }
    }
}

/* Writes the byte code of the draw's shaders, each once a capture. */
static void dump_shader_code(const struct wined3d_state *state)
{
    char path[MAX_PATH + 64];
    unsigned int i;
    FILE *f;

    for (i = 0; i < 4; ++i)
    {
        static const enum wined3d_shader_type types[] = {WINED3D_SHADER_TYPE_VERTEX, WINED3D_SHADER_TYPE_PIXEL,
                WINED3D_SHADER_TYPE_GEOMETRY, WINED3D_SHADER_TYPE_COMPUTE};
        static const char * const names[] = {"vs", "ps", "gs", "cs"};
        const struct wined3d_shader *shader = state->shader[types[i]];

        if (!shader || !shader->byte_code)
            continue;
        sprintf(path, "%s\\%s-%p.dxbc", dump.dir, names[i], shader);
        if ((f = fopen(path, "rb")))
        {
            fclose(f);
            continue;
        }
        if ((f = fopen(path, "wb")))
        {
            fwrite(shader->byte_code, 1, shader->byte_code_size, f);
            fclose(f);
        }
    }
}

/* Prints the details of a draw (see the top of the file); with "files" it also writes the vertex shader's
 * textures and the shaders' byte code. */
static void dump_draw_details(struct wined3d_context_gl *context_gl, const struct wined3d_state *state, bool files)
{
    const struct wined3d_stream_info *si = &context_gl->c.stream_info;
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    GLint program = 0;
    char path[MAX_PATH + 64];
    unsigned int i;
    FILE *f;

    fprintf(dump.log, "\n");
    for (i = 0; i < ARRAY_SIZE(si->elements); ++i)
    {
        const struct wined3d_stream_info_element *e = &si->elements[i];

        if (!(si->use_map & (1u << i)))
            continue;
        fprintf(dump.log, "      in%u: %s stream %u stride %u offset %Iu instanced %u divisor %u, bo %u, buffer %p size %u\n",
                i, debug_d3dformat(e->format->id), e->stream_idx, (unsigned int)e->stride, (size_t)e->data.addr,
                e->instanced, e->divisor, wined3d_bo_gl_id(e->data.buffer_object),
                state->streams[e->stream_idx].buffer,
                state->streams[e->stream_idx].buffer ? state->streams[e->stream_idx].buffer->resource.size : 0);
    }
    for (i = 0; i < 14; ++i)
    {
        const struct wined3d_constant_buffer_state *cb = &state->cb[WINED3D_SHADER_TYPE_VERTEX][i];

        if (cb->buffer)
        {
            fprintf(dump.log, "      vs cb%u: buffer %p, %u bytes, offset %u size %u, locations %#x;", i, cb->buffer,
                    cb->buffer->resource.size, cb->offset, cb->size, (unsigned int)cb->buffer->locations);
            dump_buffer_words(context_gl, cb->buffer, cb->offset, 32);
            if (dump.ps_textures)
            {
                char name[32];

                sprintf(name, "d%04u-vs-cb%u", dump.draw - 1, i);
                dump_buffer_file(context_gl, cb->buffer, cb->offset, name);
            }
        }
    }
    dump_shader_resources(state, WINED3D_SHADER_TYPE_VERTEX);
    dump_shader_resources(state, WINED3D_SHADER_TYPE_PIXEL);
    for (i = 0; i < 4; ++i)
    {
        const struct wined3d_constant_buffer_state *cb = &state->cb[WINED3D_SHADER_TYPE_PIXEL][i];

        if (cb->buffer)
        {
            fprintf(dump.log, "      ps cb%u: buffer %p, %u bytes, offset %u size %u, locations %#x;", i, cb->buffer,
                    cb->buffer->resource.size, cb->offset, cb->size, (unsigned int)cb->buffer->locations);
            dump_buffer_words(context_gl, cb->buffer, cb->offset, 32);
            if (files)
            {
                char name[32];

                sprintf(name, "d%04u-ps-cb%u", dump.draw - 1, i);
                dump_buffer_file(context_gl, cb->buffer, cb->offset, name);
            }
        }
    }
    /* The index buffer's first words, from the draw's first index. */
    if (state->index_buffer)
    {
        fprintf(dump.log, "      indices (%s, offset %u):", debug_d3dformat(state->index_format), state->index_offset);
        dump_buffer_words(context_gl, state->index_buffer, state->index_offset, 32);
    }
    dump_shader_code(state);

    /* With WINESKIN_D3D_FRAME_DUMP_DETAILS=2, the pixel shader's first textures too (ps-t<name>.ppm, once a
     * capture for each OpenGL texture), and the vertex shader's constant buffers (dNNNN-vs-cbK.bin). A view
     * that is a texture of its own (view_copy_gl.c) has each of its levels and layers written, and the
     * texture's level and layer it is copied from beside it (ps-v<view>-L<level>-F<layer> and
     * ps-t<texture>-L<level>-F<layer>). */
    for (i = 0; dump.ps_textures && i < 16; ++i)
    {
        const struct wined3d_shader_resource_view *view = state->shader_resource_view[WINED3D_SHADER_TYPE_PIXEL][i];
        const struct wined3d_gl_view *gl_view;
        struct dump_target target, copy_target;
        unsigned int level, layer;
        char name[48];

        /* A buffer, once a capture for each OpenGL buffer object (ps-buf<name>.bin, up to 8 MB). */
        if (view && view->resource->type == WINED3D_RTYPE_BUFFER && buffer_from_resource(view->resource)->buffer_object)
        {
            sprintf(name, "ps-buf%u", wined3d_bo_gl(buffer_from_resource(view->resource)->buffer_object)->id);
            sprintf(path, "%s\\%s.bin", dump.dir, name);
            if ((f = fopen(path, "rb")))
                fclose(f);
            else
                dump_buffer_file_max(context_gl, buffer_from_resource(view->resource), 0, name, 0x800000);
        }
        if (!view || view->resource->type == WINED3D_RTYPE_BUFFER)
            continue;
        dump_get_target(&target, view->resource, view->desc.u.texture.level_idx, view->desc.u.texture.layer_idx, view->format);
        sprintf(name, "ps-t%u", target.name);
        sprintf(path, "%s\\%s.ppm", dump.dir, name);
        if ((f = fopen(path, "rb")))
        {
            fclose(f);
            continue;
        }
        dump_write(context_gl, &target, name);
        dump_compressed_blocks(context_gl, &target, view->format, name);
        /* The other slices of a 3D texture (ps-t<name>-z<slice>, at most 63 of them). */
        for (layer = 1; view->resource->type == WINED3D_RTYPE_TEXTURE_3D && layer
                < min(64, wined3d_texture_get_level_depth(texture_from_resource(view->resource),
                view->desc.u.texture.level_idx)); ++layer)
        {
            target.layer = layer;
            sprintf(name, "ps-t%u-z%u", target.name, layer);
            dump_write(context_gl, &target, name);
        }
        /* With WINESKIN_D3D_FRAME_DUMP_FETCH, the view's further levels too (ps-t<name>-m<level>). */
        for (level = 1; getenv("WINESKIN_D3D_FRAME_DUMP_FETCH") && level < view->desc.u.texture.level_count; ++level)
        {
            dump_get_target(&copy_target, view->resource, view->desc.u.texture.level_idx + level,
                    view->desc.u.texture.layer_idx, view->format);
            sprintf(name, "ps-t%u-m%u", copy_target.name, level);
            dump_write(context_gl, &copy_target, name);
        }

        gl_view = &wined3d_shader_resource_view_gl((struct wined3d_shader_resource_view *)view)->gl_view;
        if (!gl_view->name || !gl_view->copy)
            continue;
        for (level = 0; level < view->desc.u.texture.level_count; ++level)
        {
            for (layer = 0; layer < (gl_view->target == GL_TEXTURE_3D ? 1 : view->desc.u.texture.layer_count); ++layer)
            {
                dump_get_target(&copy_target, view->resource, view->desc.u.texture.level_idx + level,
                        view->desc.u.texture.layer_idx + layer, view->format);
                sprintf(name, "ps-t%u-L%u-F%u", copy_target.name, copy_target.level, copy_target.layer);
                dump_write(context_gl, &copy_target, name);
                copy_target.name = gl_view->name;
                copy_target.target = gl_view->target;
                copy_target.level = level;
                copy_target.layer = layer;
                sprintf(name, "ps-v%u-L%u-F%u", gl_view->name, level, layer);
                dump_write(context_gl, &copy_target, name);
            }
        }
    }
    if (!files)
        return;
    for (i = 0; i < 4; ++i)
    {
        const struct wined3d_shader_resource_view *view = state->shader_resource_view[WINED3D_SHADER_TYPE_VERTEX][i];
        struct dump_target target;
        char name[32];

        if (!view || view->resource->type == WINED3D_RTYPE_BUFFER)
            continue;
        dump_get_target(&target, view->resource, view->desc.u.texture.level_idx, view->desc.u.texture.layer_idx, view->format);
        sprintf(name, "d%04u-vs-t%u", dump.draw - 1, i);
        dump_write(context_gl, &target, name);
        if (wined3d_shader_resource_view_gl((struct wined3d_shader_resource_view *)view)->gl_view.name)
        {
            const struct wined3d_gl_view *gl_view
                    = &wined3d_shader_resource_view_gl((struct wined3d_shader_resource_view *)view)->gl_view;

            target.name = gl_view->name;
            target.target = gl_view->target;
            target.level = target.layer = 0;
            sprintf(name, "d%04u-vs-t%u-view", dump.draw - 1, i);
            dump_write(context_gl, &target, name);
        }
    }
    fprintf(dump.log, "      index buffer %p offset %u, base vertex %d\n", state->index_buffer, state->index_offset,
            state->base_vertex_index);

    fprintf(dump.log, "      viewport %g %g %gx%g z %g..%g", state->viewports[0].x, state->viewports[0].y,
            state->viewports[0].width, state->viewports[0].height, state->viewports[0].min_z,
            state->viewports[0].max_z);
    if (state->rasterizer_state)
        fprintf(dump.log, "; depth clip %u, bias %d clamp %g slope %g, cull %u front ccw %u, scissor %u",
                state->rasterizer_state->desc.depth_clip, (int)state->rasterizer_state->desc.depth_bias,
                state->rasterizer_state->desc.depth_bias_clamp, state->rasterizer_state->desc.scale_bias,
                state->rasterizer_state->desc.cull_mode, state->rasterizer_state->desc.front_ccw,
                state->rasterizer_state->desc.scissor);
    fprintf(dump.log, "; GL depth clamp %u, polygon offset %u\n", gl_info->gl_ops.gl.p_glIsEnabled(GL_DEPTH_CLAMP),
            gl_info->gl_ops.gl.p_glIsEnabled(GL_POLYGON_OFFSET_FILL));

    /* What OpenGL has bound where the program's first samplers read. */
    gl_info->gl_ops.gl.p_glGetIntegerv(GL_CURRENT_PROGRAM, &program);
    if (program)
    {
        GLint active = 0;

        gl_info->gl_ops.gl.p_glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
        for (i = 0; i < 8; ++i)
        {
            GLint location, unit = -1, texture = 0, array = 0, sampler = 0, value[6] = {0};
            char name[32];

            sprintf(name, "%s_sampler%u", i < 4 ? "vs" : "ps", i & 3);
            if ((location = GL_EXTCALL(glGetUniformLocation(program, name))) == -1)
                continue;
            GL_EXTCALL(glGetUniformiv(program, location, &unit));
            GL_EXTCALL(glActiveTexture(GL_TEXTURE0 + unit));
            gl_info->gl_ops.gl.p_glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture);
            gl_info->gl_ops.gl.p_glGetIntegerv(GL_TEXTURE_BINDING_2D_ARRAY, &array);
            gl_info->gl_ops.gl.p_glGetIntegerv(GL_SAMPLER_BINDING, &sampler);
            if (sampler)
            {
                GL_EXTCALL(glGetSamplerParameteriv(sampler, GL_TEXTURE_MIN_FILTER, &value[0]));
                GL_EXTCALL(glGetSamplerParameteriv(sampler, GL_TEXTURE_MAG_FILTER, &value[1]));
                GL_EXTCALL(glGetSamplerParameteriv(sampler, GL_TEXTURE_WRAP_S, &value[2]));
                GL_EXTCALL(glGetSamplerParameteriv(sampler, GL_TEXTURE_COMPARE_MODE, &value[3]));
            }
            gl_info->gl_ops.gl.p_glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, &value[4]);
            gl_info->gl_ops.gl.p_glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, &value[5]);
            fprintf(dump.log, "      GL %s: unit %d, 2D texture %d (max level %d, min filter %#x), 2D array %d, sampler %d"
                    " (min %#x mag %#x wrap %#x compare %#x)\n", name, unit, texture, value[4], value[5], array,
                    sampler, value[0], value[1], value[2], value[3]);
        }
        GL_EXTCALL(glActiveTexture(active));
        while (gl_info->gl_ops.gl.p_glGetError());
    }

}

void wined3d_gl_frame_dump_draw_done(struct wined3d_context_gl *context_gl, const struct wined3d_state *state)
{
    const struct wined3d_shader *ps = state->shader[WINED3D_SHADER_TYPE_PIXEL];
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    GLint value, program = 0, func = 0;
    GLboolean mask[4], depth_mask = 0;
    unsigned int i;
    GLenum error;

    if (!dump.active)
        return;

    fprintf(dump.log, "    ->");
    if (dump.query_active)
    {
        GLuint samples = 0;

        GL_EXTCALL(glEndQuery(GL_SAMPLES_PASSED));
        GL_EXTCALL(glGetQueryObjectuiv(dump.query, GL_QUERY_RESULT, &samples));
        dump.query_active = false;
        fprintf(dump.log, " samples %u;", samples);
    }
    /* With WINESKIN_D3D_FRAME_DUMP_NEAR set, a draw into a depth-only target reports how many texels of each
     * quarter of the target hold at least the depth it names (counted on every 4th row and column). */
    /* With WINESKIN_D3D_FRAME_DUMP_PROBE=<x>,<y>, the values of the first four colour targets at that pixel
     * (counted from the target's first row) after each draw that changed one of them. */
    if (dump.probe && !dump.target.depth)
    {
        GLint draw_fbo = 0, read_fbo = 0, read_buffer = 0;
        float values[4][4];

        memset(values, 0, sizeof(values));
        gl_info->gl_ops.gl.p_glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw_fbo);
        gl_info->gl_ops.gl.p_glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read_fbo);
        gl_info->fbo_ops.glBindFramebuffer(GL_READ_FRAMEBUFFER, draw_fbo);
        gl_info->gl_ops.gl.p_glGetIntegerv(GL_READ_BUFFER, &read_buffer);
        wined3d_context_gl_bind_bo(context_gl, GL_PIXEL_PACK_BUFFER, 0);
        for (i = 0; i < 4; ++i)
        {
            if (!state->fb.render_targets[i] || state->fb.render_targets[i]->resource->type == WINED3D_RTYPE_BUFFER)
                continue;
            gl_info->gl_ops.gl.p_glReadBuffer(GL_COLOR_ATTACHMENT0 + i);
            gl_info->gl_ops.gl.p_glReadPixels(dump.probe_x, dump.probe_y, 1, 1, GL_RGBA, GL_FLOAT, values[i]);
        }
        gl_info->gl_ops.gl.p_glReadBuffer(read_buffer);
        gl_info->fbo_ops.glBindFramebuffer(GL_READ_FRAMEBUFFER, read_fbo);
        while (gl_info->gl_ops.gl.p_glGetError());
        if (memcmp(values, dump.probe_values, sizeof(values)))
        {
            fprintf(dump.log, " PROBE");
            for (i = 0; i < 4; ++i)
            {
                if (state->fb.render_targets[i])
                    fprintf(dump.log, " %u:{%g %g %g %g}", i, values[i][0], values[i][1], values[i][2], values[i][3]);
            }
            fprintf(dump.log, ";");
            memcpy(dump.probe_values, values, sizeof(values));
        }
    }
    if (dump.all_details)
    {
        dump_draw_details(context_gl, state, dump.details_pass != dump.pass);
        dump.details_pass = dump.pass;
    }
    if (dump.target.depth && dump.near_counts)
    {
        unsigned int w = dump.target.width, h = dump.target.height, x, y, count[4] = {0};
        GLint draw_fbo = 0, read_fbo = 0;
        float *data;

        if ((data = malloc((size_t)w * h * sizeof(*data))))
        {
            gl_info->gl_ops.gl.p_glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw_fbo);
            gl_info->gl_ops.gl.p_glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read_fbo);
            gl_info->fbo_ops.glBindFramebuffer(GL_READ_FRAMEBUFFER, draw_fbo);
            wined3d_context_gl_bind_bo(context_gl, GL_PIXEL_PACK_BUFFER, 0);
            gl_info->gl_ops.gl.p_glPixelStorei(GL_PACK_ALIGNMENT, 1);
            gl_info->gl_ops.gl.p_glPixelStorei(GL_PACK_ROW_LENGTH, 0);
            gl_info->gl_ops.gl.p_glReadPixels(0, 0, w, h, GL_DEPTH_COMPONENT, GL_FLOAT, data);
            gl_info->fbo_ops.glBindFramebuffer(GL_READ_FRAMEBUFFER, read_fbo);
            for (y = 0; y < h; y += 4)
                for (x = 0; x < w; x += 4)
                    if (data[(size_t)y * w + x] >= dump.near_depth)
                        ++count[(y >= h / 2) * 2 + (x >= w / 2)];
            if (memcmp(count, dump.near, sizeof(count)))
                fprintf(dump.log, " NEAR %u %u %u %u (%+d %+d %+d %+d);", count[0], count[1], count[2], count[3],
                        (int)(count[0] - dump.near[0]), (int)(count[1] - dump.near[1]),
                        (int)(count[2] - dump.near[2]), (int)(count[3] - dump.near[3]));
            if (count[0] > dump.near[0] + 1000 || count[1] > dump.near[1] + 1000)
            {
                dump_draw_details(context_gl, state, !dump.near_vs);
                dump.near_vs = state->shader[WINED3D_SHADER_TYPE_VERTEX];
            }
            else if (!dump.all_details && dump.near_vs && dump.near_vs == state->shader[WINED3D_SHADER_TYPE_VERTEX])
            {
                dump_draw_details(context_gl, state, false);
            }
            memcpy(dump.near, count, sizeof(count));
            free(data);
        }
    }
    fprintf(dump.log, " ps rt_mask %#x; buffers", ps ? (unsigned int)ps->reg_maps.rt_mask : 0);
    for (i = 0; i < 8; ++i)
    {
        value = 0;
        gl_info->gl_ops.gl.p_glGetIntegerv(GL_DRAW_BUFFER0 + i, &value);
        memset(mask, 0, sizeof(mask));
        GL_EXTCALL(glGetBooleani_v(GL_COLOR_WRITEMASK, i, mask));
        if (value)
            fprintf(dump.log, " %u:%#x/%u%u%u%u", i, value, mask[0], mask[1], mask[2], mask[3]);
    }
    gl_info->gl_ops.gl.p_glGetIntegerv(GL_CURRENT_PROGRAM, &program);
    gl_info->gl_ops.gl.p_glGetIntegerv(GL_DEPTH_FUNC, &func);
    gl_info->gl_ops.gl.p_glGetBooleanv(GL_DEPTH_WRITEMASK, &depth_mask);
    fprintf(dump.log, "; program %d, depth %s func %#x write %u, stencil %u, blend %u, discard %u, srgb %u",
            program, gl_info->gl_ops.gl.p_glIsEnabled(GL_DEPTH_TEST) ? "on" : "off", func, depth_mask,
            gl_info->gl_ops.gl.p_glIsEnabled(GL_STENCIL_TEST), gl_info->gl_ops.gl.p_glIsEnabled(GL_BLEND),
            gl_info->gl_ops.gl.p_glIsEnabled(GL_RASTERIZER_DISCARD),
            gl_info->gl_ops.gl.p_glIsEnabled(GL_FRAMEBUFFER_SRGB));
    /* With the details: what OpenGL has bound on the unit of each of the program's samplers, after the draw. */
    if (dump.all_details && program)
    {
        GLint count = 0, active = 0, u;

        GL_EXTCALL(glGetProgramiv(program, GL_ACTIVE_UNIFORMS, &count));
        gl_info->gl_ops.gl.p_glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
        for (u = 0; u < count; ++u)
        {
            GLint size = 0, unit = -1, texture = 0, array = 0, volume = 0, cube = 0, sampler = 0, filter[2] = {0}, max_level = 0, location;
            GLenum type = 0;
            char name[64];

            name[0] = 0;
            GL_EXTCALL(glGetActiveUniform(program, u, sizeof(name), NULL, &size, &type, name));
            if (type != GL_SAMPLER_2D && type != GL_SAMPLER_2D_ARRAY && type != GL_SAMPLER_CUBE && type != GL_SAMPLER_3D
                    && type != GL_SAMPLER_2D_SHADOW && type != GL_INT_SAMPLER_2D && type != GL_INT_SAMPLER_3D
                    && type != GL_INT_SAMPLER_2D_ARRAY && type != GL_UNSIGNED_INT_SAMPLER_2D && type != GL_UNSIGNED_INT_SAMPLER_3D
                    && type != GL_UNSIGNED_INT_SAMPLER_2D_ARRAY)
                continue;
            if ((location = GL_EXTCALL(glGetUniformLocation(program, name))) == -1)
                continue;
            GL_EXTCALL(glGetUniformiv(program, location, &unit));
            GL_EXTCALL(glActiveTexture(GL_TEXTURE0 + unit));
            gl_info->gl_ops.gl.p_glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture);
            gl_info->gl_ops.gl.p_glGetIntegerv(GL_TEXTURE_BINDING_2D_ARRAY, &array);
            gl_info->gl_ops.gl.p_glGetIntegerv(GL_TEXTURE_BINDING_3D, &volume);
            gl_info->gl_ops.gl.p_glGetIntegerv(GL_TEXTURE_BINDING_CUBE_MAP, &cube);
            gl_info->gl_ops.gl.p_glGetIntegerv(GL_SAMPLER_BINDING, &sampler);
            if (sampler)
            {
                GL_EXTCALL(glGetSamplerParameteriv(sampler, GL_TEXTURE_MIN_FILTER, &filter[0]));
                GL_EXTCALL(glGetSamplerParameteriv(sampler, GL_TEXTURE_MAG_FILTER, &filter[1]));
            }
            if (volume)
                gl_info->gl_ops.gl.p_glGetTexParameteriv(GL_TEXTURE_3D, GL_TEXTURE_MAX_LEVEL, &max_level);
            fprintf(dump.log, "\n      GL %s (type %#x): unit %d, 2D texture %d, 2D array %d, 3D texture %d (max level %d), cube %d,"
                    " sampler %d (min %#x mag %#x)", name, type, unit, texture, array, volume, max_level, cube, sampler,
                    filter[0], filter[1]);
        }
        GL_EXTCALL(glActiveTexture(active));
    }
    i = 0;
    while ((error = gl_info->gl_ops.gl.p_glGetError()))
    {
        fprintf(dump.log, ", GL error %#x", error);
        ++i;
    }
    fprintf(dump.log, "\n");
    if (i && program)
    {
        GLint link = 0, valid = 0;
        char info[1024];

        info[0] = 0;
        GL_EXTCALL(glValidateProgram(program));
        GL_EXTCALL(glGetProgramiv(program, GL_LINK_STATUS, &link));
        GL_EXTCALL(glGetProgramiv(program, GL_VALIDATE_STATUS, &valid));
        GL_EXTCALL(glGetProgramInfoLog(program, sizeof(info), NULL, info));
        fprintf(dump.log, "    program %d: link status %d, validate status %d: %s\n", program, link, valid, info);
        while (gl_info->gl_ops.gl.p_glGetError());
    }
}

void wined3d_gl_frame_dump_dispatch(struct wined3d_context_gl *context_gl, const struct wined3d_state *state,
        const struct wined3d_dispatch_parameters *parameters, bool done)
{
    const struct wined3d_shader *shader = state->shader[WINED3D_SHADER_TYPE_COMPUTE];
    struct dump_target target;
    char name[32];
    unsigned int i;

    if (dump.armed && parameters->indirect)
        dump.triggered = true;
    if (!dump.active || !shader)
        return;

    if (!done)
    {
        dump_end_pass(context_gl);
        fprintf(dump.log, "dispatch %u: cs %p (%08x)", dump.dispatch, shader, wined3d_shader_byte_code_hash(shader));
        if (parameters->indirect)
        {
            fprintf(dump.log, " indirect, buffer %p", parameters->u.indirect.buffer);
            wined3d_cl_finish();
            dump_buffer_words(context_gl, parameters->u.indirect.buffer, parameters->u.indirect.offset, 3);
        }
        else
            fprintf(dump.log, " %ux%ux%u groups\n", parameters->u.direct.group_count_x,
                    parameters->u.direct.group_count_y, parameters->u.direct.group_count_z);
        dump_shader_resources(state, WINED3D_SHADER_TYPE_COMPUTE);
        dump_shader_code(state);
        for (i = 0; i < WINED3D_MAX_CBS; ++i)
        {
            const struct wined3d_constant_buffer_state *cb = &state->cb[WINED3D_SHADER_TYPE_COMPUTE][i];

            if (!shader->reg_maps.cb_sizes[i] || !cb->buffer)
                continue;
            fprintf(dump.log, "      cb%u: buffer %p, %u bytes, offset %u, locations %#x;", i, cb->buffer,
                    cb->buffer->resource.size, cb->offset, (unsigned int)cb->buffer->locations);
            dump_buffer_words(context_gl, cb->buffer, cb->offset, 16);
            fprintf(dump.log, "      cb%u words 112..:", i);
            dump_buffer_words(context_gl, cb->buffer, cb->offset + 448, 16);
        }
        return;
    }

    wined3d_cl_finish();
    /* Small textures the shader reads, and the shadow textures OpenCL reads in their place. */
    for (i = 0; i < ARRAY_SIZE(shader->reg_maps.resource_info); ++i)
    {
        const struct wined3d_shader_resource_view *view = state->shader_resource_view[WINED3D_SHADER_TYPE_COMPUTE][i];
        struct dump_target shadow;

        if (shader->reg_maps.resource_info[i].type <= WINED3D_SHADER_RESOURCE_BUFFER || !view
                || view->resource->type == WINED3D_RTYPE_BUFFER)
            continue;
        dump_get_target(&target, view->resource, view->desc.u.texture.level_idx, view->desc.u.texture.layer_idx,
                view->format);
        shadow = target;
        if ((shadow.name = wined3d_cl_get_shadow_name(context_gl->c.device, target.name, target.level,
                &shadow.target)))
        {
            shadow.level = 0;
            shadow.depth = false;
            sprintf(name, "c%04u-t%u-shadow", dump.dispatch, i);
            dump_write(context_gl, &shadow, name);
        }
        if (target.width * target.height <= 4096)
        {
            sprintf(name, "c%04u-t%u", dump.dispatch, i);
            dump_write(context_gl, &target, name);
        }
    }
    for (i = 0; i < WINED3D_MAX_CBS; ++i)
    {
        const struct wined3d_constant_buffer_state *cb = &state->cb[WINED3D_SHADER_TYPE_COMPUTE][i];

        if (!shader->reg_maps.cb_sizes[i] || !cb->buffer)
            continue;
        fprintf(dump.log, "      cb%u after:", i);
        dump_buffer_words(context_gl, cb->buffer, cb->offset, 16);
        sprintf(name, "c%04u-cb%u", dump.dispatch, i);
        dump_buffer_file(context_gl, cb->buffer, cb->offset, name);
    }
    for (i = 0; i < ARRAY_SIZE(shader->reg_maps.resource_info); ++i)
    {
        const struct wined3d_shader_resource_view *view = state->shader_resource_view[WINED3D_SHADER_TYPE_COMPUTE][i];

        if (!shader->reg_maps.resource_info[i].type || !view || view->resource->type != WINED3D_RTYPE_BUFFER)
            continue;
        sprintf(name, "c%04u-t%u", dump.dispatch, i);
        dump_buffer_file(context_gl, buffer_from_resource(view->resource), 0, name);
    }
    for (i = 0; i < 16; ++i)
    {
        const struct wined3d_sampler *sampler = state->sampler[WINED3D_SHADER_TYPE_COMPUTE][i];

        if (sampler)
            fprintf(dump.log, "      s%u: address %u %u %u, filter min %u mag %u mip %u, compare %u\n", i,
                    sampler->desc.address_u, sampler->desc.address_v, sampler->desc.address_w,
                    sampler->desc.min_filter, sampler->desc.mag_filter, sampler->desc.mip_filter,
                    (unsigned int)sampler->desc.comparison_func);
    }
    for (i = 0; i < MAX_UNORDERED_ACCESS_VIEWS; ++i)
    {
        const struct wined3d_unordered_access_view *view = state->unordered_access_view[WINED3D_PIPELINE_COMPUTE][i];

        if (!shader->reg_maps.uav_resource_info[i].type || !view)
            continue;
        if (view->resource->type == WINED3D_RTYPE_BUFFER)
        {
            fprintf(dump.log, "      u%u: buffer %p %s, %u bytes;", i, view->resource,
                    debug_d3dformat(view->format->id), view->resource->size);
            dump_buffer_words(context_gl, buffer_from_resource(view->resource), 0, 32);
            continue;
        }
        dump_get_target(&target, view->resource, view->desc.u.texture.level_idx,
                view->resource->type == WINED3D_RTYPE_TEXTURE_3D
                ? wined3d_texture_get_level_depth(texture_from_resource(view->resource),
                view->desc.u.texture.level_idx) / 2 : view->desc.u.texture.layer_idx, view->format);
        target.depth = false;
        sprintf(name, "c%04u-u%u", dump.dispatch, i);
        dump_write(context_gl, &target, name);
    }
    ++dump.dispatch;
}

static unsigned int dump_resource_name(const struct wined3d_resource *resource)
{
    if (!resource || resource->type == WINED3D_RTYPE_BUFFER)
        return 0;
    return wined3d_texture_gl(texture_from_resource((struct wined3d_resource *)resource))->texture_rgb.name;
}

/* Prints a copy between resources. */
void wined3d_gl_frame_dump_copy(const struct wined3d_resource *dst, unsigned int dst_sub_resource_idx,
        const struct wined3d_resource *src, unsigned int src_sub_resource_idx, uint32_t flags)
{
    if (!dump.active || !dump.log || dst->type == WINED3D_RTYPE_BUFFER)
        return;
    /* with each texture's OpenGL internal format, its bind flags and whether its format can be a depth
       attachment (the copy's way depends on these) */
    fprintf(dump.log, "copy: texture %u (%s, internal %#x, bind %#x%s) sub-resource %u <- texture %u (%s, internal %#x,"
            " bind %#x%s) sub-resource %u, flags %#x\n",
            dump_resource_name(dst), debug_d3dformat(dst->format->id), wined3d_format_gl(dst->format)->internal,
            dst->bind_flags, dst->format->caps[WINED3D_GL_RES_TYPE_TEX_2D] & WINED3D_FORMAT_CAP_DEPTH_STENCIL
            ? ", depth/stencil" : "", dst_sub_resource_idx,
            dump_resource_name(src), debug_d3dformat(src->format->id), wined3d_format_gl(src->format)->internal,
            src->bind_flags, src->format->caps[WINED3D_GL_RES_TYPE_TEX_2D] & WINED3D_FORMAT_CAP_DEPTH_STENCIL
            ? ", depth/stencil" : "", src_sub_resource_idx, flags);
}

/* With WINESKIN_D3D_FRAME_DUMP_DETAILS=2, a copy's source and destination as the copy left them
 * (copyNNNN-src, copyNNNN-dst). */
void wined3d_gl_frame_dump_copied(struct wined3d_resource *dst, unsigned int dst_sub_resource_idx,
        struct wined3d_resource *src, unsigned int src_sub_resource_idx)
{
    struct wined3d_context *context;
    struct dump_target target;
    struct wined3d_texture *texture;
    char name[32];

    if (!dump.active || !dump.log || !dump.ps_textures || dst->type != WINED3D_RTYPE_TEXTURE_2D
            || src->type != WINED3D_RTYPE_TEXTURE_2D)
        return;
    context = context_acquire(dst->device, NULL, 0);
    texture = texture_from_resource(dst);
    fprintf(dump.log, "  copy %u: destination locations %s (draw binding %s), source locations %s, OpenGL error %#x\n",
            dump.copy, wined3d_debug_location(texture->sub_resources[dst_sub_resource_idx].locations),
            wined3d_debug_location(dst->draw_binding),
            wined3d_debug_location(texture_from_resource(src)->sub_resources[src_sub_resource_idx].locations),
            wined3d_context_gl(context)->gl_info->gl_ops.gl.p_glGetError());
    dump_get_target(&target, dst, dst_sub_resource_idx % texture->level_count,
            dst_sub_resource_idx / texture->level_count, dst->format);
    {
        const struct wined3d_gl_info *gl_info = wined3d_context_gl(context)->gl_info;
        struct wined3d_texture_gl *src_gl = wined3d_texture_gl(texture_from_resource(src));
        struct wined3d_texture_gl *dst_gl = wined3d_texture_gl(texture);
        GLint dst_internal = 0, src_internal = 0, dst_w = 0, src_w = 0;

        /* what OpenGL holds: the internal formats and widths of the two textures' first images */
        wined3d_context_gl_bind_texture(wined3d_context_gl(context), dst_gl->target, target.name);
        gl_info->gl_ops.gl.p_glGetTexLevelParameteriv(dst_gl->target, target.level, GL_TEXTURE_INTERNAL_FORMAT, &dst_internal);
        gl_info->gl_ops.gl.p_glGetTexLevelParameteriv(dst_gl->target, target.level, GL_TEXTURE_WIDTH, &dst_w);
        wined3d_context_gl_bind_texture(wined3d_context_gl(context), src_gl->target, src_gl->texture_rgb.name);
        gl_info->gl_ops.gl.p_glGetTexLevelParameteriv(src_gl->target, src_sub_resource_idx % src_gl->t.level_count,
                GL_TEXTURE_INTERNAL_FORMAT, &src_internal);
        gl_info->gl_ops.gl.p_glGetTexLevelParameteriv(src_gl->target, src_sub_resource_idx % src_gl->t.level_count,
                GL_TEXTURE_WIDTH, &src_w);
        fprintf(dump.log, "  copy %u: OpenGL destination %u internal %#x width %d, source %u internal %#x width %d\n",
                dump.copy, target.name, dst_internal, dst_w, src_gl->texture_rgb.name, src_internal, src_w);
        context_invalidate_state(context, STATE_GRAPHICS_SHADER_RESOURCE_BINDING);
        context_invalidate_compute_state(context, STATE_COMPUTE_SHADER_RESOURCE_BINDING);
    }
    sprintf(name, "copy%04u-dst", dump.copy);
    dump_write(wined3d_context_gl(context), &target, name);
    texture = texture_from_resource(src);
    dump_get_target(&target, src, src_sub_resource_idx % texture->level_count,
            src_sub_resource_idx / texture->level_count, src->format);
    sprintf(name, "copy%04u-src", dump.copy);
    dump_write(wined3d_context_gl(context), &target, name);
    context_release(context);
    ++dump.copy;
}

/* Prints a clear. */
void wined3d_gl_frame_dump_clear(const struct wined3d_fb_state *fb, unsigned int rt_count, uint32_t flags,
        const struct wined3d_color *colour, float depth, unsigned int stencil)
{
    unsigned int i;

    if (!dump.active || !dump.log)
        return;
    fprintf(dump.log, "clear: flags %#x", flags);
    if (flags & WINED3DCLEAR_TARGET)
    {
        for (i = 0; i < rt_count; ++i)
        {
            if (fb->render_targets[i])
                fprintf(dump.log, " %u:%u", i, dump_resource_name(fb->render_targets[i]->resource));
        }
        fprintf(dump.log, " colour {%g %g %g %g}", colour->r, colour->g, colour->b, colour->a);
    }
    if ((flags & (WINED3DCLEAR_ZBUFFER | WINED3DCLEAR_STENCIL)) && fb->depth_stencil)
        fprintf(dump.log, " depth:%u depth %g stencil %u", dump_resource_name(fb->depth_stencil->resource), depth, stencil);
    fprintf(dump.log, "\n");
}

void wined3d_gl_frame_dump_present(struct wined3d_context_gl *context_gl, const struct wined3d_swapchain *swapchain,
        const RECT *src_rect, const RECT *dst_rect)
{
    const struct wined3d_swapchain_desc *desc = &swapchain->state.desc;
    const struct wined3d_texture *back_buffer = swapchain->back_buffers[0];
    char path[MAX_PATH + 64];
    RECT client, context_client;
    FILE *f;

    gpu_times_present(context_gl);

    if (!dump_enabled())
        return;

    if (dump.active)
    {
        dump_end_pass(context_gl);
        /* What the present blits from and to, and the windows' sizes it goes by. */
        GetClientRect(swapchain->win_handle, &client);
        GetClientRect(context_gl->window, &context_client);
        fprintf(dump.log, "present src %s dst %s, swap chain window %p client %s, context window %p client %s, "
                "back buffer %ux%u, desc %ux%u, windowed %d, swap effect %#x\n",
                wine_dbgstr_rect(src_rect), wine_dbgstr_rect(dst_rect), swapchain->win_handle,
                wine_dbgstr_rect(&client), context_gl->window, wine_dbgstr_rect(&context_client),
                back_buffer->resource.width, back_buffer->resource.height, desc->backbuffer_width,
                desc->backbuffer_height, desc->windowed, desc->swap_effect);
        fprintf(dump.log, "present\n");
        if (dump.frames_left)
        {
            /* the next frame goes on in the same listing */
            --dump.frames_left;
            fflush(dump.log);
            return;
        }
        fclose(dump.log);
        dump.log = NULL;
        dump.active = wined3d_gl_frame_dump_active = false;
        return;
    }

    if (dump.armed)
    {
        if (!dump.triggered)
            return;
        dump.armed = dump.triggered = false;
    }
    else
    {
        sprintf(path, "%s\\go", dump.dir);
        if (!(f = fopen(path, "rb")))
        {
            sprintf(path, "%s\\go-indirect", dump.dir);
            if (!(f = fopen(path, "rb")))
                return;
            fclose(f);
            remove(path);
            dump.armed = wined3d_gl_frame_dump_active = true;
            return;
        }
        /* a number in "go" is how many frames to capture */
        dump.frames_left = 0;
        if (fscanf(f, "%u", &dump.frames_left) == 1 && dump.frames_left)
            --dump.frames_left;
        fclose(f);
        remove(path);
    }
    sprintf(path, "%s\\frame.txt", dump.dir);
    if (!(dump.log = fopen(path, "w")))
        return;
    dump.pass = dump.draw = dump.dispatch = dump.copy = 0;
    dump.near_counts = !!getenv("WINESKIN_D3D_FRAME_DUMP_NEAR");
    if (dump.near_counts)
        dump.near_depth = atof(getenv("WINESKIN_D3D_FRAME_DUMP_NEAR"));
    memset(dump.near, 0, sizeof(dump.near));
    dump.near_vs = NULL;
    dump.all_details = !!getenv("WINESKIN_D3D_FRAME_DUMP_DETAILS");
    dump.probe = getenv("WINESKIN_D3D_FRAME_DUMP_PROBE")
            && sscanf(getenv("WINESKIN_D3D_FRAME_DUMP_PROBE"), "%u,%u", &dump.probe_x, &dump.probe_y) == 2;
    dump.ps_textures = dump.all_details && atoi(getenv("WINESKIN_D3D_FRAME_DUMP_DETAILS")) >= 2;
    memset(&dump.target, 0, sizeof(dump.target));
    dump.active = wined3d_gl_frame_dump_active = true;
    dump.details_pass = ~0u;
}
