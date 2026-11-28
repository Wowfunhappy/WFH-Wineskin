/*
 * WINESKIN: buffer views of formats that are not buffer texture formats.
 *
 * OpenGL 4.1 attaches a buffer to a buffer texture with a short list of
 * internal formats: no SNORM formats, no BGRA, no 10/10/10/2. Direct3D 11
 * has buffer views of any format (Unreal Engine fetches vertex tangents from
 * R8G8B8A8_SNORM buffer views). Such a view reads a buffer of its own that
 * holds the viewed elements as RGBA32F. The conversion runs on the GPU: the
 * source buffer is fetched as a vertex attribute of the view's format, which
 * OpenGL converts to floats, each element is drawn as a point to a pixel of
 * an RGBA32F renderbuffer CONVERT_WIDTH pixels wide, in element order, and
 * glReadPixels() copies the rows into the view's buffer bound as the pixel
 * pack buffer, CONVERT_WIDTH * CONVERT_MAX_ROWS elements at a time. Both are
 * queued like any other command, so a conversion never waits for the GPU. It
 * is done again when the view is used after the source buffer has been
 * written (struct wined3d_bo.content_serial).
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

#define CONVERT_WIDTH 4096
#define CONVERT_MAX_ROWS 64

struct wined3d_gl_buffer_convert_state
{
    GLuint program;
    GLint scale_location;
    /* The framebuffer object is kept: creating and deleting one each wait for macOS's multithreaded
     * OpenGL engine to run every queued command. Framebuffer objects belong to one context. The
     * renderbuffer has "height" rows. */
    GLuint renderbuffer, fbo;
    unsigned int height;
    const struct wined3d_context_gl *fbo_context;
};

/* Whether views of a format can be converted: OpenGL has a float or
 * normalised vertex attribute type for it. */
bool wined3d_gl_buffer_view_format_convertible(const struct wined3d_gl_info *gl_info,
        const struct wined3d_format_gl *format_gl)
{
    return gl_info->glsl_version >= MAKEDWORD_VERSION(3, 30)
            && !gl_info->supported[WINED3D_GL_LEGACY_CONTEXT]
            && (format_gl->f.caps[WINED3D_GL_RES_TYPE_BUFFER] & WINED3D_FORMAT_CAP_VERTEX_ATTRIBUTE)
            && format_gl->vtx_type && !(format_gl->f.attrs & WINED3D_FORMAT_ATTR_INTEGER);
}

static GLuint convert_compile_shader(const struct wined3d_gl_info *gl_info, GLenum type, const char *source)
{
    GLuint id = GL_EXTCALL(glCreateShader(type));

    GL_EXTCALL(glShaderSource(id, 1, &source, NULL));
    GL_EXTCALL(glCompileShader(id));
    return id;
}

static struct wined3d_gl_buffer_convert_state *convert_get_state(struct wined3d_context_gl *context_gl)
{
    /* Element i goes to pixel (i % CONVERT_WIDTH, i / CONVERT_WIDTH). */
    static const char vs_source[] =
        "#version 330\n"
        "in vec4 element;\n"
        "uniform vec2 scale;\n"
        "flat out vec4 converted;\n"
        "void main()\n"
        "{\n"
        "    converted = element;\n"
        "    gl_Position = vec4((vec2(gl_VertexID % 4096, gl_VertexID / 4096) + 0.5) * scale - 1.0, 0.0, 1.0);\n"
        "    gl_PointSize = 1.0;\n"
        "}\n";
    static const char fs_source[] =
        "#version 330\n"
        "flat in vec4 converted;\n"
        "out vec4 color;\n"
        "void main()\n"
        "{\n"
        "    color = converted;\n"
        "}\n";
    struct wined3d_device_gl *device_gl = wined3d_device_gl(context_gl->c.device);
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct wined3d_gl_buffer_convert_state *state;
    GLint status = 0;
    GLuint vs, fs;

    if (device_gl->buffer_convert_state)
        return device_gl->buffer_convert_state;
    if (!(state = calloc(1, sizeof(*state))))
        return NULL;

    vs = convert_compile_shader(gl_info, GL_VERTEX_SHADER, vs_source);
    fs = convert_compile_shader(gl_info, GL_FRAGMENT_SHADER, fs_source);
    state->program = GL_EXTCALL(glCreateProgram());
    GL_EXTCALL(glAttachShader(state->program, vs));
    GL_EXTCALL(glAttachShader(state->program, fs));
    GL_EXTCALL(glBindAttribLocation(state->program, 0, "element"));
    GL_EXTCALL(glBindFragDataLocation(state->program, 0, "color"));
    GL_EXTCALL(glLinkProgram(state->program));
    GL_EXTCALL(glDeleteShader(vs));
    GL_EXTCALL(glDeleteShader(fs));
    GL_EXTCALL(glGetProgramiv(state->program, GL_LINK_STATUS, &status));
    if (!status)
    {
        ERR("Failed to link the buffer conversion program.\n");
        print_glsl_info_log(gl_info, state->program, TRUE);
        GL_EXTCALL(glDeleteProgram(state->program));
        free(state);
        return NULL;
    }
    state->scale_location = GL_EXTCALL(glGetUniformLocation(state->program, "scale"));
    gl_info->fbo_ops.glGenRenderbuffers(1, &state->renderbuffer);
    checkGLcall("create buffer conversion state");

    device_gl->buffer_convert_state = state;
    return state;
}

void wined3d_device_gl_destroy_buffer_convert_state(struct wined3d_device_gl *device_gl,
        struct wined3d_context_gl *context_gl)
{
    struct wined3d_gl_buffer_convert_state *state = device_gl->buffer_convert_state;
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;

    if (!state)
        return;
    GL_EXTCALL(glDeleteProgram(state->program));
    if (state->fbo && state->fbo_context == context_gl)
        gl_info->fbo_ops.glDeleteFramebuffers(1, &state->fbo);
    gl_info->fbo_ops.glDeleteRenderbuffers(1, &state->renderbuffer);
    checkGLcall("destroy buffer conversion state");
    free(state);
    device_gl->buffer_convert_state = NULL;
}

/* Writes the "count" elements of "format_gl" at "offset" of buffer "src" to
 * buffer "dst" as RGBA32F. This draws: it runs where wined3d loads
 * resources, never while a draw's state is being applied. Context
 * activation is done by the caller. */
void wined3d_context_gl_convert_buffer_elements(struct wined3d_context_gl *context_gl,
        const struct wined3d_format_gl *format_gl, GLuint src, unsigned int offset, unsigned int count, GLuint dst)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    unsigned int rows = min((count + CONVERT_WIDTH - 1) / CONVERT_WIDTH, CONVERT_MAX_ROWS);
    struct wined3d_gl_buffer_convert_state *state;
    unsigned int first, n;

    if (!count || !(state = convert_get_state(context_gl)))
        return;

    /* A transform feedback of the application's is paused. */
    wined3d_context_gl_prepare_generated_draw(context_gl);
    gl_info->gl_ops.gl.p_glDisable(GL_RASTERIZER_DISCARD);

    if (rows > state->height)
    {
        gl_info->fbo_ops.glBindRenderbuffer(GL_RENDERBUFFER, state->renderbuffer);
        gl_info->fbo_ops.glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA32F, CONVERT_WIDTH, rows);
        gl_info->fbo_ops.glBindRenderbuffer(GL_RENDERBUFFER, 0);
        state->height = rows;
    }
    if (!state->fbo || state->fbo_context != context_gl)
    {
        gl_info->fbo_ops.glGenFramebuffers(1, &state->fbo);
        state->fbo_context = context_gl;
        gl_info->fbo_ops.glBindFramebuffer(GL_FRAMEBUFFER, state->fbo);
        gl_info->fbo_ops.glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                GL_RENDERBUFFER, state->renderbuffer);
        gl_info->gl_ops.gl.p_glReadBuffer(GL_COLOR_ATTACHMENT0);
    }
    else
    {
        gl_info->fbo_ops.glBindFramebuffer(GL_FRAMEBUFFER, state->fbo);
    }

    GL_EXTCALL(glUseProgram(state->program));
    GL_EXTCALL(glBindBuffer(GL_ARRAY_BUFFER, src));
    GL_EXTCALL(glEnableVertexAttribArray(0));
    GL_EXTCALL(glBindBuffer(GL_PIXEL_PACK_BUFFER, dst));
    gl_info->gl_ops.gl.p_glPixelStorei(GL_PACK_ROW_LENGTH, 0);
    for (first = 0; first < count; first += n)
    {
        unsigned int chunk_rows;
        BYTE *out = (BYTE *)(ULONG_PTR)(first * 4 * sizeof(float));

        n = min(count - first, CONVERT_WIDTH * CONVERT_MAX_ROWS);
        chunk_rows = (n + CONVERT_WIDTH - 1) / CONVERT_WIDTH;
        gl_info->gl_ops.gl.p_glViewport(0, 0, CONVERT_WIDTH, chunk_rows);
        GL_EXTCALL(glUniform2f(state->scale_location, 2.0f / CONVERT_WIDTH, 2.0f / chunk_rows));
        GL_EXTCALL(glVertexAttribPointer(0, format_gl->vtx_format, format_gl->vtx_type,
                !!(format_gl->f.attrs & WINED3D_FORMAT_ATTR_NORMALISED), format_gl->f.byte_count,
                (const void *)(ULONG_PTR)(offset + first * format_gl->f.byte_count)));
        gl_info->gl_ops.gl.p_glDrawArrays(GL_POINTS, 0, n);
        if (n / CONVERT_WIDTH)
            gl_info->gl_ops.gl.p_glReadPixels(0, 0, CONVERT_WIDTH, n / CONVERT_WIDTH, GL_RGBA, GL_FLOAT, out);
        if (n % CONVERT_WIDTH)
            gl_info->gl_ops.gl.p_glReadPixels(0, n / CONVERT_WIDTH, n % CONVERT_WIDTH, 1, GL_RGBA, GL_FLOAT,
                    out + (n / CONVERT_WIDTH) * CONVERT_WIDTH * 4 * sizeof(float));
    }
    GL_EXTCALL(glBindBuffer(GL_PIXEL_PACK_BUFFER, 0));
    GL_EXTCALL(glDisableVertexAttribArray(0));
    GL_EXTCALL(glBindBuffer(GL_ARRAY_BUFFER, 0));
    GL_EXTCALL(glUseProgram(0));

    gl_info->fbo_ops.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, context_gl->fbo_draw_binding);
    gl_info->fbo_ops.glBindFramebuffer(GL_READ_FRAMEBUFFER, context_gl->fbo_read_binding);
    checkGLcall("convert buffer elements");
}
