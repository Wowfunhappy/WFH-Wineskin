/*
 * WINESKIN: copies between texture images of different formats, on the GPU.
 *
 * Without ARB_texture_view, ARB_copy_image and image load/store (macOS's
 * OpenGL 4.1), wined3d keeps second textures in step with a texture: the
 * shadows OpenCL kernels read and write for formats OpenCL can't share
 * (cl_compute.c), and the textures of views their texture can't stand for
 * (view_copy_gl.c). wined3d_context_gl_copy_texels() copies one image (a
 * level of a layer, cube face or 3D slice) to another by drawing over the
 * destination with a fragment shader that fetches the source texel. It copies
 * values (an R11G11B10F texel into an RGBA16F one) or reinterprets the texel's
 * bits (an R32F texel as R32UI), and never waits for the GPU.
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
WINE_DECLARE_DEBUG_CHANNEL(d3d_srgb);

struct wined3d_gl_copy_program
{
    struct list entry;
    GLenum src_target;
    struct wined3d_gl_texel_format src_format, dst_format;
    bool reinterpret;
    /* A framebuffer with a destination of this program has been found complete: glCheckFramebufferStatus()
     * waits for the multithreaded OpenGL engine. */
    bool checked;
    GLuint id;
    GLint location;
};

struct wined3d_gl_copy_state
{
    struct list programs;
    GLuint vs, sampler;
    /* The program of wined3d_context_gl_copy_stencil(), and the locations of its "bit", "sel" and "cst". */
    GLuint stencil_program;
    GLint stencil_bit, stencil_sel, stencil_cst;
    bool stencil_checked, stencil_failed;
    /* See wined3d_context_gl_get_exchange_texture(). */
    GLuint exchange_texture;
};

void wined3d_gl_texel_format_from_format(struct wined3d_gl_texel_format *texel, const struct wined3d_format *format)
{
    const unsigned int sizes[4] = {format->red_size, format->green_size, format->blue_size, format->alpha_size};
    unsigned int i;

    memset(texel, 0, sizeof(*texel));
    for (i = 0; i < 4; ++i)
        texel->bits[i] = sizes[i];

    if (format->depth_size || format->stencil_size)
        texel->type = WINED3D_GL_TEXEL_DEPTH;
    else if (format->attrs & WINED3D_FORMAT_ATTR_INTEGER)
        texel->type = (format->attrs & WINED3D_FORMAT_ATTR_UNSIGNED) ? WINED3D_GL_TEXEL_UINT : WINED3D_GL_TEXEL_SINT;
    else if (format->attrs & WINED3D_FORMAT_ATTR_FLOAT)
        texel->type = format->red_size == 32 ? WINED3D_GL_TEXEL_FLOAT32
                : format->red_size == 16 ? WINED3D_GL_TEXEL_FLOAT16 : WINED3D_GL_TEXEL_FLOAT;
    else if ((format->attrs & WINED3D_FORMAT_ATTR_NORMALISED) && !(format->attrs & WINED3D_FORMAT_ATTR_UNSIGNED))
        texel->type = WINED3D_GL_TEXEL_SNORM;
    else
        texel->type = WINED3D_GL_TEXEL_UNORM;
}

void wined3d_gl_texel_format_from_internal(struct wined3d_gl_texel_format *texel, GLenum internal)
{
    memset(texel, 0, sizeof(*texel));
    switch (internal)
    {
        case GL_RGBA32UI:
        case GL_RGBA32I:
            texel->type = internal == GL_RGBA32UI ? WINED3D_GL_TEXEL_UINT : WINED3D_GL_TEXEL_SINT;
            memset(texel->bits, 32, sizeof(texel->bits));
            break;
        case GL_R32F:
            texel->type = WINED3D_GL_TEXEL_FLOAT32;
            texel->bits[0] = 32;
            break;
        case GL_RGBA32F:
            texel->type = WINED3D_GL_TEXEL_FLOAT32;
            memset(texel->bits, 32, sizeof(texel->bits));
            break;
        case GL_RGBA16F:
            texel->type = WINED3D_GL_TEXEL_FLOAT16;
            memset(texel->bits, 16, sizeof(texel->bits));
            break;
        default:
            ERR("Unhandled internal format %#x.\n", internal);
            texel->type = WINED3D_GL_TEXEL_FLOAT;
            break;
    }
}

static const char *copy_sampler_prefix(enum wined3d_gl_texel_type type)
{
    switch (type)
    {
        case WINED3D_GL_TEXEL_UINT: return "u";
        case WINED3D_GL_TEXEL_SINT: return "i";
        default: return "";
    }
}

static void copy_shader_add_fetch(struct wined3d_string_buffer *buffer, GLenum target, const char *prefix)
{
    const char *sampler, *fetch;

    switch (target)
    {
        case GL_TEXTURE_1D:
            sampler = "sampler1D";
            fetch = "texelFetch(src, c.x, loc.x)";
            break;
        case GL_TEXTURE_1D_ARRAY:
            sampler = "sampler1DArray";
            fetch = "texelFetch(src, ivec2(c.x, loc.y), loc.x)";
            break;
        case GL_TEXTURE_2D_ARRAY:
            sampler = "sampler2DArray";
            fetch = "texelFetch(src, ivec3(c, loc.y), loc.x)";
            break;
        case GL_TEXTURE_3D:
            sampler = "sampler3D";
            fetch = "texelFetch(src, ivec3(c, loc.y), loc.x)";
            break;
        case GL_TEXTURE_CUBE_MAP:
            sampler = "samplerCube";
            fetch = "textureLod(src, cube_dir(c, loc.y, textureSize(src, loc.x).x), float(loc.x))";
            break;
        /* The "level" of a multisample image is the sample (struct wined3d_gl_copy_image). */
        case GL_TEXTURE_2D_MULTISAMPLE:
            sampler = "sampler2DMS";
            fetch = "texelFetch(src, c, loc.x)";
            break;
        case GL_TEXTURE_2D_MULTISAMPLE_ARRAY:
            sampler = "sampler2DMSArray";
            fetch = "texelFetch(src, ivec3(c, loc.y), loc.x)";
            break;
        case GL_TEXTURE_CUBE_MAP_ARRAY:
            sampler = "samplerCubeArray";
            fetch = "textureLod(src, vec4(cube_dir(c, loc.y % 6, textureSize(src, loc.x).x), float(loc.y / 6)),"
                    " float(loc.x))";
            break;
        default:
            sampler = "sampler2D";
            fetch = "texelFetch(src, c, loc.x)";
            break;
    }

    shader_addline(buffer, "uniform %s%s src;\n", prefix, sampler);
    if (target == GL_TEXTURE_CUBE_MAP || target == GL_TEXTURE_CUBE_MAP_ARRAY)
    {
        /* The direction of the centre of texel "c" of a face. */
        shader_addline(buffer, "vec3 cube_dir(ivec2 c, int face, int size)\n{\n");
        shader_addline(buffer, "    vec2 p = (vec2(c) + 0.5) / float(size) * 2.0 - 1.0;\n");
        shader_addline(buffer, "    if (face == 0) return vec3(1.0, -p.y, -p.x);\n");
        shader_addline(buffer, "    if (face == 1) return vec3(-1.0, -p.y, p.x);\n");
        shader_addline(buffer, "    if (face == 2) return vec3(p.x, 1.0, p.y);\n");
        shader_addline(buffer, "    if (face == 3) return vec3(p.x, -1.0, -p.y);\n");
        shader_addline(buffer, "    if (face == 4) return vec3(p.x, -p.y, 1.0);\n");
        shader_addline(buffer, "    return vec3(-p.x, -p.y, -1.0);\n}\n");
    }
    shader_addline(buffer, "%svec4 fetch(ivec2 c)\n{\n    return %s;\n}\n", prefix, fetch);
}

/* Per channel constants of a texel format: the largest unsigned and signed
 * values, the bit mask, and the shift that sign-extends. */
static void copy_shader_add_channel_constants(struct wined3d_string_buffer *buffer,
        const struct wined3d_gl_texel_format *format)
{
    unsigned int i, bits;

    shader_addline(buffer, "const vec4 umax = vec4(");
    for (i = 0; i < 4; ++i)
    {
        bits = format->bits[i];
        shader_addline(buffer, "%s%u.0", i ? ", " : "", bits && bits < 32 ? (1u << bits) - 1 : bits ? ~0u : 1u);
    }
    shader_addline(buffer, ");\nconst vec4 smax = vec4(");
    for (i = 0; i < 4; ++i)
    {
        bits = format->bits[i];
        shader_addline(buffer, "%s%u.0", i ? ", " : "", bits > 1 ? (1u << (bits - 1)) - 1 : 1u);
    }
    shader_addline(buffer, ");\nconst uvec4 mask = uvec4(");
    for (i = 0; i < 4; ++i)
    {
        bits = format->bits[i];
        shader_addline(buffer, "%s%#xu", i ? ", " : "", bits && bits < 32 ? (1u << bits) - 1 : bits ? ~0u : 0u);
    }
    shader_addline(buffer, ");\nconst ivec4 sext = ivec4(");
    for (i = 0; i < 4; ++i)
    {
        bits = format->bits[i];
        shader_addline(buffer, "%s%u", i ? ", " : "", bits && bits < 32 ? 32 - bits : 0u);
    }
    shader_addline(buffer, ");\n");
}

static const char copy_shader_half_functions[] =
    /* The bits of the 16-bit float with the value of "f", which has one. */
    "uint pack_half(float f)\n"
    "{\n"
    "    uint u = floatBitsToUint(f);\n"
    "    uint s = (u >> 16) & 0x8000u, e = (u >> 23) & 0xffu, m = u & 0x7fffffu;\n"
    "    if (e == 0xffu) return s | 0x7c00u | (m >> 13);\n"
    "    if (e > 142u) return s | 0x7c00u;\n"
    "    if (e >= 113u) return s | ((e - 112u) << 10) | (m >> 13);\n"
    "    if (e >= 103u) return s | ((m | 0x800000u) >> (126u - e));\n"
    "    return s;\n"
    "}\n"
    "float unpack_half(uint h)\n"
    "{\n"
    "    uint s = (h & 0x8000u) << 16, e = (h >> 10) & 0x1fu, m = h & 0x3ffu;\n"
    "    if (e == 0x1fu) return uintBitsToFloat(s | 0x7f800000u | (m << 13));\n"
    "    if (e == 0u) return uintBitsToFloat(s | floatBitsToUint(float(m) * 5.9604644775390625e-8));\n"
    "    return uintBitsToFloat(s | ((e + 112u) << 23) | (m << 13));\n"
    "}\n";

static const char *copy_output_type(enum wined3d_gl_texel_type type)
{
    switch (type)
    {
        case WINED3D_GL_TEXEL_UINT: return "uvec4";
        case WINED3D_GL_TEXEL_SINT: return "ivec4";
        default: return "vec4";
    }
}

static bool copy_shader_add_main(struct wined3d_string_buffer *buffer, const struct wined3d_gl_copy_program *program)
{
    enum wined3d_gl_texel_type src = program->src_format.type, dst = program->dst_format.type;
    const char *prefix = copy_sampler_prefix(src);

    shader_addline(buffer, "void main()\n{\n");
    shader_addline(buffer, "    %svec4 t = fetch(ivec2(gl_FragCoord.xy));\n", prefix);

    if (dst == WINED3D_GL_TEXEL_DEPTH)
    {
        shader_addline(buffer, "    gl_FragDepth = t.x;\n}\n");
        return true;
    }
    if (!program->reinterpret)
    {
        if (program->src_format.srgb && !program->dst_format.srgb)
            shader_addline(buffer, "    t.rgb = mix(pow(max(t.rgb + 0.055, 0.0) / 1.055, vec3(2.4)), t.rgb / 12.92,"
                    " lessThanEqual(t.rgb, vec3(0.04045)));\n");
        shader_addline(buffer, "    dst = %s(t);\n}\n", copy_output_type(dst));
        return true;
    }

    switch (src)
    {
        case WINED3D_GL_TEXEL_FLOAT32:
            shader_addline(buffer, "    uvec4 b = floatBitsToUint(t);\n");
            break;
        case WINED3D_GL_TEXEL_FLOAT16:
            shader_addline(buffer, "    uvec4 b = uvec4(pack_half(t.x), pack_half(t.y), pack_half(t.z), pack_half(t.w));\n");
            break;
        case WINED3D_GL_TEXEL_UNORM:
            shader_addline(buffer, "    uvec4 b = uvec4(t * umax + 0.5);\n");
            break;
        case WINED3D_GL_TEXEL_SNORM:
            shader_addline(buffer, "    uvec4 b = uvec4(ivec4(round(clamp(t, -1.0, 1.0) * smax))) & mask;\n");
            break;
        case WINED3D_GL_TEXEL_UINT:
            shader_addline(buffer, "    uvec4 b = t;\n");
            break;
        case WINED3D_GL_TEXEL_SINT:
            shader_addline(buffer, "    uvec4 b = uvec4(t) & mask;\n");
            break;
        default:
            return false;
    }

    switch (dst)
    {
        case WINED3D_GL_TEXEL_FLOAT32:
            shader_addline(buffer, "    dst = uintBitsToFloat(b);\n");
            break;
        case WINED3D_GL_TEXEL_FLOAT16:
            shader_addline(buffer, "    dst = vec4(unpack_half(b.x), unpack_half(b.y), unpack_half(b.z), unpack_half(b.w));\n");
            break;
        case WINED3D_GL_TEXEL_UNORM:
            shader_addline(buffer, "    dst = vec4(b) / umax;\n");
            break;
        case WINED3D_GL_TEXEL_SNORM:
            shader_addline(buffer, "    dst = max(vec4((ivec4(b) << sext) >> sext) / smax, -1.0);\n");
            break;
        case WINED3D_GL_TEXEL_UINT:
            shader_addline(buffer, "    dst = b;\n");
            break;
        case WINED3D_GL_TEXEL_SINT:
            shader_addline(buffer, "    dst = (ivec4(b) << sext) >> sext;\n");
            break;
        default:
            return false;
    }
    shader_addline(buffer, "}\n");
    return true;
}

static GLuint copy_compile_shader(const struct wined3d_gl_info *gl_info, GLenum type, const char *source)
{
    GLint status = 0;
    GLuint id;

    id = GL_EXTCALL(glCreateShader(type));
    GL_EXTCALL(glShaderSource(id, 1, &source, NULL));
    GL_EXTCALL(glCompileShader(id));
    GL_EXTCALL(glGetShaderiv(id, GL_COMPILE_STATUS, &status));
    if (!status)
    {
        ERR("Failed to compile a copy shader:\n%s\n", debugstr_a(source));
        print_glsl_info_log(gl_info, id, FALSE);
        GL_EXTCALL(glDeleteShader(id));
        return 0;
    }
    return id;
}

static struct wined3d_gl_copy_state *copy_get_state(struct wined3d_context_gl *context_gl)
{
    static const char vs_source[] =
        "#version 330\n"
        "void main()\n"
        "{\n"
        "    gl_Position = vec4(vec2((gl_VertexID << 1) & 2, gl_VertexID & 2) * 2.0 - 1.0, 0.0, 1.0);\n"
        "}\n";
    struct wined3d_device_gl *device_gl = wined3d_device_gl(context_gl->c.device);
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct wined3d_gl_copy_state *state;

    if (device_gl->copy_state)
        return device_gl->copy_state;

    if (gl_info->glsl_version < MAKEDWORD_VERSION(3, 30) || !gl_info->supported[ARB_SAMPLER_OBJECTS]
            || !(state = calloc(1, sizeof(*state))))
        return NULL;
    list_init(&state->programs);
    if (!(state->vs = copy_compile_shader(gl_info, GL_VERTEX_SHADER, vs_source)))
    {
        free(state);
        return NULL;
    }

    /* Texels as they are stored: no filtering, comparison or sRGB decoding. */
    GL_EXTCALL(glGenSamplers(1, &state->sampler));
    GL_EXTCALL(glSamplerParameteri(state->sampler, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST));
    GL_EXTCALL(glSamplerParameteri(state->sampler, GL_TEXTURE_MAG_FILTER, GL_NEAREST));
    GL_EXTCALL(glSamplerParameteri(state->sampler, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE));
    GL_EXTCALL(glSamplerParameteri(state->sampler, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE));
    GL_EXTCALL(glSamplerParameteri(state->sampler, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE));
    GL_EXTCALL(glSamplerParameteri(state->sampler, GL_TEXTURE_COMPARE_MODE, GL_NONE));
    if (gl_info->supported[EXT_TEXTURE_SRGB_DECODE])
        GL_EXTCALL(glSamplerParameteri(state->sampler, GL_TEXTURE_SRGB_DECODE_EXT, GL_SKIP_DECODE_EXT));
    checkGLcall("create copy state");

    device_gl->copy_state = state;
    return state;
}

static struct wined3d_gl_copy_program *copy_get_program(struct wined3d_context_gl *context_gl,
        struct wined3d_gl_copy_state *state, GLenum src_target, const struct wined3d_gl_texel_format *src_format,
        const struct wined3d_gl_texel_format *dst_format, bool reinterpret)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct wined3d_gl_copy_program *program;
    struct wined3d_string_buffer buffer;
    GLint status = 0;
    GLuint fs;

    LIST_FOR_EACH_ENTRY(program, &state->programs, struct wined3d_gl_copy_program, entry)
    {
        if (program->src_target == src_target && program->reinterpret == reinterpret
                && program->src_format.type == src_format->type && program->dst_format.type == dst_format->type
                && program->src_format.srgb == src_format->srgb && program->dst_format.srgb == dst_format->srgb
                && (!reinterpret || !memcmp(program->src_format.bits, src_format->bits, sizeof(src_format->bits))))
            return program->id ? program : NULL;
    }

    if (!(program = calloc(1, sizeof(*program))))
        return NULL;
    program->src_target = src_target;
    program->src_format = *src_format;
    program->dst_format = *dst_format;
    program->reinterpret = reinterpret;
    list_add_head(&state->programs, &program->entry);

    if (!string_buffer_init(&buffer))
        return NULL;
    shader_addline(&buffer, "#version %s\n", src_target == GL_TEXTURE_CUBE_MAP_ARRAY ? "400" : "330");
    shader_addline(&buffer, "uniform ivec2 loc;\n");
    if (dst_format->type != WINED3D_GL_TEXEL_DEPTH)
        shader_addline(&buffer, "layout(location = 0) out %s dst;\n", copy_output_type(dst_format->type));
    copy_shader_add_fetch(&buffer, src_target, copy_sampler_prefix(src_format->type));
    if (reinterpret)
    {
        copy_shader_add_channel_constants(&buffer, src_format);
        shader_addline(&buffer, "%s", copy_shader_half_functions);
    }
    if (!copy_shader_add_main(&buffer, program))
    {
        FIXME("No conversion from texel type %u to %u.\n", src_format->type, dst_format->type);
        string_buffer_free(&buffer);
        return NULL;
    }

    fs = copy_compile_shader(gl_info, GL_FRAGMENT_SHADER, buffer.buffer);
    string_buffer_free(&buffer);
    if (!fs)
        return NULL;

    program->id = GL_EXTCALL(glCreateProgram());
    GL_EXTCALL(glAttachShader(program->id, state->vs));
    GL_EXTCALL(glAttachShader(program->id, fs));
    GL_EXTCALL(glLinkProgram(program->id));
    GL_EXTCALL(glDeleteShader(fs));
    GL_EXTCALL(glGetProgramiv(program->id, GL_LINK_STATUS, &status));
    if (!status)
    {
        ERR("Failed to link a copy program.\n");
        print_glsl_info_log(gl_info, program->id, TRUE);
        GL_EXTCALL(glDeleteProgram(program->id));
        program->id = 0;
        return NULL;
    }
    GL_EXTCALL(glUseProgram(program->id));
    program->location = GL_EXTCALL(glGetUniformLocation(program->id, "src"));
    GL_EXTCALL(glUniform1i(program->location, 0));
    program->location = GL_EXTCALL(glGetUniformLocation(program->id, "loc"));
    checkGLcall("create copy program");
    TRACE("Created copy program %u: target %#x, texel type %u to %u, reinterpret %d.\n",
            program->id, src_target, src_format->type, dst_format->type, reinterpret);
    return program;
}

void wined3d_device_gl_destroy_copy_state(struct wined3d_device_gl *device_gl, struct wined3d_context_gl *context_gl)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct wined3d_gl_copy_state *state = device_gl->copy_state;
    struct wined3d_gl_copy_program *program, *next;

    if (!state)
        return;
    LIST_FOR_EACH_ENTRY_SAFE(program, next, &state->programs, struct wined3d_gl_copy_program, entry)
    {
        if (program->id)
            GL_EXTCALL(glDeleteProgram(program->id));
        free(program);
    }
    if (state->stencil_program)
        GL_EXTCALL(glDeleteProgram(state->stencil_program));
    if (state->exchange_texture)
        gl_info->gl_ops.gl.p_glDeleteTextures(1, &state->exchange_texture);
    GL_EXTCALL(glDeleteShader(state->vs));
    GL_EXTCALL(glDeleteSamplers(1, &state->sampler));
    checkGLcall("destroy copy state");
    free(state);
    device_gl->copy_state = NULL;
}

/* Makes every level of a wined3d texture reachable (a view may have narrowed
 * its level range, see wined3d_shader_resource_view_gl_apply_view()), and
 * leaves it bound to the active unit. Returns the texture's gl_texture. */
static struct gl_texture *copy_prepare_texture(struct wined3d_context_gl *context_gl,
        struct wined3d_texture_gl *texture_gl)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct gl_texture *gl_tex = wined3d_texture_gl_get_gl_texture(texture_gl, FALSE);

    wined3d_context_gl_bind_texture(context_gl, texture_gl->target, gl_tex->name);
    if (texture_gl->target == GL_TEXTURE_2D_MULTISAMPLE || texture_gl->target == GL_TEXTURE_2D_MULTISAMPLE_ARRAY)
        return gl_tex;
    if (gl_tex->view_levels || gl_tex->sampler_desc.mip_base_level)
    {
        gl_info->gl_ops.gl.p_glTexParameteri(texture_gl->target, GL_TEXTURE_BASE_LEVEL, 0);
        gl_info->gl_ops.gl.p_glTexParameteri(texture_gl->target, GL_TEXTURE_MAX_LEVEL, texture_gl->t.level_count - 1);
        gl_tex->sampler_desc.mip_base_level = 0;
        gl_tex->view_levels = false;
    }
    return gl_tex;
}

static void copy_attach_to(const struct wined3d_gl_info *gl_info, GLenum fbo_target, GLenum attachment,
        const struct wined3d_gl_copy_image *image)
{
    switch (image->target)
    {
        case GL_TEXTURE_1D:
            gl_info->fbo_ops.glFramebufferTexture1D(fbo_target, attachment,
                    GL_TEXTURE_1D, image->name, image->level);
            break;
        case GL_TEXTURE_1D_ARRAY:
        case GL_TEXTURE_2D_ARRAY:
        case GL_TEXTURE_3D:
        case GL_TEXTURE_CUBE_MAP_ARRAY:
            gl_info->fbo_ops.glFramebufferTextureLayer(fbo_target, attachment,
                    image->name, image->level, image->layer);
            break;
        case GL_TEXTURE_CUBE_MAP:
            gl_info->fbo_ops.glFramebufferTexture2D(fbo_target, attachment,
                    GL_TEXTURE_CUBE_MAP_POSITIVE_X + image->layer, image->name, image->level);
            break;
        default:
            gl_info->fbo_ops.glFramebufferTexture2D(fbo_target, attachment,
                    image->target, image->name, image->level);
            break;
    }
}

static void copy_attach(const struct wined3d_gl_info *gl_info, GLenum attachment,
        const struct wined3d_gl_copy_image *image)
{
    copy_attach_to(gl_info, GL_DRAW_FRAMEBUFFER, attachment, image);
}

/* One of the context's two framebuffer objects for copies, which are left without attachments:
 * glGenFramebuffers() returns names, so with macOS's multithreaded OpenGL engine each call waits for
 * every command issued before it. */
static GLuint copy_get_fbo(struct wined3d_context_gl *context_gl, unsigned int idx)
{
    if (!context_gl->copy_fbos[idx])
        context_gl->gl_info->fbo_ops.glGenFramebuffers(1, &context_gl->copy_fbos[idx]);
    return context_gl->copy_fbos[idx];
}

/* Copies the "width" x "height" image "src" to "dst". With "reinterpret" the
 * destination texel gets the source texel's bits (the two formats have the
 * same channel sizes), otherwise its value. sRGB textures are read and
 * written as they are stored. Returns false when the destination can't be
 * drawn to or the conversion has no shader; nothing is copied then.
 *
 * This draws: it runs where wined3d loads resources, never while a draw's
 * state is being applied. Context activation is done by the caller. */
bool wined3d_context_gl_copy_texels(struct wined3d_context_gl *context_gl,
        const struct wined3d_gl_copy_image *src, const struct wined3d_gl_texel_format *src_format,
        const struct wined3d_gl_copy_image *dst, const struct wined3d_gl_texel_format *dst_format,
        unsigned int width, unsigned int height, bool reinterpret)
{
    bool depth = dst_format->type == WINED3D_GL_TEXEL_DEPTH;
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct wined3d_gl_copy_program *program;
    struct wined3d_gl_copy_state *state;
    bool texture_decodes = false;
    GLenum status;
    GLuint fbo;

    wined3d_cs_stat_copy_texels += (LONGLONG)width * height; /* see cs_stat() in cs.c */
    ++wined3d_cs_stat_copy_count;

    if (!(state = copy_get_state(context_gl)))
        return false;

    wined3d_context_gl_prepare_generated_draw(context_gl);

    if (!(program = copy_get_program(context_gl, state, src->target, src_format, dst_format, reinterpret)))
        return false;

    if (dst->texture_gl)
        copy_prepare_texture(context_gl, dst->texture_gl);
    if (src->texture_gl)
    {
        /* The sampler's sRGB decode setting governs sampling; texel
         * fetches take the texture's. */
        texture_decodes = copy_prepare_texture(context_gl, src->texture_gl)->sampler_desc.srgb_decode
                && gl_info->supported[EXT_TEXTURE_SRGB_DECODE] && src->target != GL_TEXTURE_2D_MULTISAMPLE
                && src->target != GL_TEXTURE_2D_MULTISAMPLE_ARRAY;
        if (texture_decodes)
            gl_info->gl_ops.gl.p_glTexParameteri(src->target, GL_TEXTURE_SRGB_DECODE_EXT, GL_SKIP_DECODE_EXT);
    }
    else
    {
        wined3d_context_gl_bind_texture(context_gl, src->target, src->name);
    }
    GL_EXTCALL(glBindSampler(0, state->sampler));

    fbo = copy_get_fbo(context_gl, 1);
    gl_info->fbo_ops.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo);
    copy_attach(gl_info, depth ? GL_DEPTH_ATTACHMENT : GL_COLOR_ATTACHMENT0, dst);
    gl_info->gl_ops.gl.p_glDrawBuffer(depth ? GL_NONE : GL_COLOR_ATTACHMENT0);
    status = GL_FRAMEBUFFER_COMPLETE;
    if (!program->checked && (status = gl_info->fbo_ops.glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER))
            == GL_FRAMEBUFFER_COMPLETE)
        program->checked = true;
    if (status == GL_FRAMEBUFFER_COMPLETE)
    {
        if (depth)
        {
            gl_info->gl_ops.gl.p_glEnable(GL_DEPTH_TEST);
            gl_info->gl_ops.gl.p_glDepthFunc(GL_ALWAYS);
            gl_info->gl_ops.gl.p_glDepthMask(GL_TRUE);
            if (gl_info->supported[ARB_DEPTH_CLAMP])
                gl_info->gl_ops.gl.p_glDisable(GL_DEPTH_CLAMP);
            gl_info->gl_ops.gl.p_glDepthRange(0.0, 1.0);
            gl_info->gl_ops.gl.p_glDisable(GL_POLYGON_OFFSET_FILL);
        }
        gl_info->gl_ops.gl.p_glViewport(0, 0, width, height);
        GL_EXTCALL(glUseProgram(program->id));
        GL_EXTCALL(glUniform2i(program->location, src->level, src->layer));
        gl_info->gl_ops.gl.p_glDrawArrays(GL_TRIANGLES, 0, 3);
        if (depth)
            gl_info->gl_ops.gl.p_glDisable(GL_DEPTH_TEST);
    }
    else
    {
        WARN("Texture %u (target %#x, level %u, layer %u) can't be drawn to, status %#x.\n",
                dst->name, dst->target, dst->level, dst->layer, status);
    }

    GL_EXTCALL(glUseProgram(0));
    GL_EXTCALL(glBindSampler(0, 0));
    if (texture_decodes)
        gl_info->gl_ops.gl.p_glTexParameteri(src->target, GL_TEXTURE_SRGB_DECODE_EXT, GL_DECODE_EXT);
    wined3d_context_gl_bind_texture(context_gl, GL_NONE, 0);
    gl_info->fbo_ops.glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, depth ? GL_DEPTH_ATTACHMENT : GL_COLOR_ATTACHMENT0,
            GL_TEXTURE_2D, 0, 0);
    gl_info->fbo_ops.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, context_gl->fbo_draw_binding);
    checkGLcall("copy texels");

    return status == GL_FRAMEBUFFER_COMPLETE;
}

/* The name of the device's exchange texture: a 2D texture its user gives a size and format for one upload
 * or download, through which texel data passes between the application's layout and a texture stored in
 * another internal format than its format's own (wined3d_texture_gl_stored_as_cl_uav()). One name is kept:
 * glGenTextures() waits for the multithreaded OpenGL engine. Returns 0 when there is none. */
GLuint wined3d_context_gl_get_exchange_texture(struct wined3d_context_gl *context_gl)
{
    struct wined3d_gl_copy_state *state;

    if (!(state = copy_get_state(context_gl)))
        return 0;
    if (!state->exchange_texture)
        context_gl->gl_info->gl_ops.gl.p_glGenTextures(1, &state->exchange_texture);
    return state->exchange_texture;
}

/* Copies the "width" x "height" texels at ("src_x", "src_y") of image "src" to ("dst_x", "dst_y") of image
 * "dst" with glBlitFramebuffer(): the GPU converts the values between the two internal formats as it does
 * for a draw. Context activation is done by the caller. */
void wined3d_context_gl_blit_texels(struct wined3d_context_gl *context_gl,
        const struct wined3d_gl_copy_image *src, unsigned int src_x, unsigned int src_y,
        const struct wined3d_gl_copy_image *dst, unsigned int dst_x, unsigned int dst_y,
        unsigned int width, unsigned int height)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;

    if (src->texture_gl)
        copy_prepare_texture(context_gl, src->texture_gl);
    if (dst->texture_gl)
        copy_prepare_texture(context_gl, dst->texture_gl);
    if (src->texture_gl || dst->texture_gl)
        wined3d_context_gl_bind_texture(context_gl, GL_NONE, 0);

    gl_info->fbo_ops.glBindFramebuffer(GL_READ_FRAMEBUFFER, copy_get_fbo(context_gl, 0));
    copy_attach_to(gl_info, GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, src);
    gl_info->gl_ops.gl.p_glReadBuffer(GL_COLOR_ATTACHMENT0);
    gl_info->fbo_ops.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, copy_get_fbo(context_gl, 1));
    copy_attach_to(gl_info, GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, dst);
    gl_info->gl_ops.gl.p_glDrawBuffer(GL_COLOR_ATTACHMENT0);

    gl_info->gl_ops.gl.p_glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    context_invalidate_state(&context_gl->c, STATE_BLEND);
    gl_info->gl_ops.gl.p_glDisable(GL_SCISSOR_TEST);
    context_invalidate_state(&context_gl->c, STATE_RASTERIZER);

    gl_info->fbo_ops.glBlitFramebuffer(src_x, src_y, src_x + width, src_y + height,
            dst_x, dst_y, dst_x + width, dst_y + height, GL_COLOR_BUFFER_BIT, GL_NEAREST);

    gl_info->fbo_ops.glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
    gl_info->fbo_ops.glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
    gl_info->fbo_ops.glBindFramebuffer(GL_READ_FRAMEBUFFER, context_gl->fbo_read_binding);
    gl_info->fbo_ops.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, context_gl->fbo_draw_binding);
    checkGLcall("blit texels");
}

/* Reads the "width" x "height" texels at (0, 0) of image "src" with glReadPixels(), which returns at once
 * when a pixel pack buffer is bound; the caller sets the pack state. Context activation is done by the
 * caller. */
void wined3d_context_gl_read_texels(struct wined3d_context_gl *context_gl, const struct wined3d_gl_copy_image *src,
        unsigned int width, unsigned int height, GLenum format, GLenum type, void *data)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;

    gl_info->fbo_ops.glBindFramebuffer(GL_READ_FRAMEBUFFER, copy_get_fbo(context_gl, 0));
    copy_attach_to(gl_info, GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, src);
    gl_info->gl_ops.gl.p_glReadBuffer(GL_COLOR_ATTACHMENT0);
    gl_info->gl_ops.gl.p_glReadPixels(0, 0, width, height, format, type, data);
    gl_info->fbo_ops.glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
    gl_info->fbo_ops.glBindFramebuffer(GL_READ_FRAMEBUFFER, context_gl->fbo_read_binding);
    checkGLcall("read texels");
}

static GLuint copy_get_stencil_program(struct wined3d_context_gl *context_gl, struct wined3d_gl_copy_state *state)
{
    static const char fs_source[] =
        "#version 330\n"
        "uniform int bit;\n"
        "uniform ivec4 sel, cst;\n"
        "layout(location = 0) out uvec4 dst;\n"
        "void main()\n"
        "{\n"
        "    dst = uvec4(sel * bit + cst);\n"
        "}\n";
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    GLint status = 0;
    GLuint fs;

    if (state->stencil_program || state->stencil_failed)
        return state->stencil_program;
    state->stencil_failed = true;
    if (!(fs = copy_compile_shader(gl_info, GL_FRAGMENT_SHADER, fs_source)))
        return 0;
    state->stencil_program = GL_EXTCALL(glCreateProgram());
    GL_EXTCALL(glAttachShader(state->stencil_program, state->vs));
    GL_EXTCALL(glAttachShader(state->stencil_program, fs));
    GL_EXTCALL(glLinkProgram(state->stencil_program));
    GL_EXTCALL(glDeleteShader(fs));
    GL_EXTCALL(glGetProgramiv(state->stencil_program, GL_LINK_STATUS, &status));
    if (!status)
    {
        ERR("Failed to link the stencil copy program.\n");
        print_glsl_info_log(gl_info, state->stencil_program, TRUE);
        GL_EXTCALL(glDeleteProgram(state->stencil_program));
        state->stencil_program = 0;
        return 0;
    }
    state->stencil_bit = GL_EXTCALL(glGetUniformLocation(state->stencil_program, "bit"));
    state->stencil_sel = GL_EXTCALL(glGetUniformLocation(state->stencil_program, "sel"));
    state->stencil_cst = GL_EXTCALL(glGetUniformLocation(state->stencil_program, "cst"));
    state->stencil_failed = false;
    checkGLcall("create stencil copy program");
    return state->stencil_program;
}

/* Copies the stencil of the "width" x "height" depth/stencil image "src" to
 * the RGBA8UI image "dst", for a shader resource view of
 * the stencil without ARB_stencil_texturing: a shader can't read stencil
 * there, but the stencil test can. "dst" is cleared, then each of eight
 * draws ORs one bit into the texels whose stencil has it (the stencil test
 * EQUAL with that bit as the mask, and the OR logic operation, which works on
 * integer colour buffers). Each channel of "dst" holds what the view's
 * component mapping "mapping" reads in it: the stencil for component 1 (where
 * the stencil of X24_TYPELESS_G8_UINT is), one for component 3 and forced
 * ones, zero otherwise. Context activation is done by the caller. */
bool wined3d_context_gl_copy_stencil(struct wined3d_context_gl *context_gl, const struct wined3d_gl_copy_image *src,
        const struct wined3d_gl_copy_image *dst, unsigned int width, unsigned int height, const uint8_t *mapping)
{
    GLint sel[4], cst[4];
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    static const GLuint zero[4] = {0};
    struct wined3d_gl_copy_state *state;
    GLenum status;
    GLuint program, fbo;
    unsigned int i;

    if (!(state = copy_get_state(context_gl)))
        return false;
    wined3d_context_gl_prepare_generated_draw(context_gl);
    if (!(program = copy_get_stencil_program(context_gl, state)))
        return false;
    if (src->texture_gl)
        copy_prepare_texture(context_gl, src->texture_gl);

    fbo = copy_get_fbo(context_gl, 1);
    gl_info->fbo_ops.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo);
    copy_attach(gl_info, GL_COLOR_ATTACHMENT0, dst);
    copy_attach(gl_info, GL_DEPTH_STENCIL_ATTACHMENT, src);
    gl_info->gl_ops.gl.p_glDrawBuffer(GL_COLOR_ATTACHMENT0);
    status = GL_FRAMEBUFFER_COMPLETE;
    if (!state->stencil_checked && (status = gl_info->fbo_ops.glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER))
            == GL_FRAMEBUFFER_COMPLETE)
        state->stencil_checked = true;
    if (status == GL_FRAMEBUFFER_COMPLETE)
    {
        GL_EXTCALL(glClearBufferuiv(GL_COLOR, 0, zero));
        gl_info->gl_ops.gl.p_glEnable(GL_STENCIL_TEST);
        gl_info->gl_ops.gl.p_glStencilMask(0);
        gl_info->gl_ops.gl.p_glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
        gl_info->gl_ops.gl.p_glEnable(GL_COLOR_LOGIC_OP);
        gl_info->gl_ops.gl.p_glLogicOp(GL_OR);
        gl_info->gl_ops.gl.p_glViewport(0, 0, width, height);
        GL_EXTCALL(glUseProgram(program));
        for (i = 0; i < 4; ++i)
        {
            sel[i] = mapping[i] == 1;
            cst[i] = mapping[i] == 3 || mapping[i] == 5;
        }
        GL_EXTCALL(glUniform4iv(state->stencil_sel, 1, sel));
        GL_EXTCALL(glUniform4iv(state->stencil_cst, 1, cst));
        for (i = 0; i < 8; ++i)
        {
            gl_info->gl_ops.gl.p_glStencilFunc(GL_EQUAL, 1u << i, 1u << i);
            GL_EXTCALL(glUniform1i(state->stencil_bit, 1 << i));
            gl_info->gl_ops.gl.p_glDrawArrays(GL_TRIANGLES, 0, 3);
        }
        gl_info->gl_ops.gl.p_glDisable(GL_COLOR_LOGIC_OP);
        gl_info->gl_ops.gl.p_glDisable(GL_STENCIL_TEST);
        gl_info->gl_ops.gl.p_glStencilMask(~0u);
    }
    else
    {
        WARN("Stencil copy from texture %u to %u: framebuffer status %#x.\n", src->name, dst->name, status);
    }

    GL_EXTCALL(glUseProgram(0));
    wined3d_context_gl_bind_texture(context_gl, GL_NONE, 0);
    gl_info->fbo_ops.glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
    gl_info->fbo_ops.glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
    gl_info->fbo_ops.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, context_gl->fbo_draw_binding);
    checkGLcall("copy stencil");

    return status == GL_FRAMEBUFFER_COMPLETE;
}

/* The OpenGL state a driver check at initialisation may touch. Checks compare
 * it before and after; wined3d's own state must come out as it went in. */
static const GLenum gl_check_state[] =
{
    GL_VERTEX_ARRAY_BINDING, GL_CURRENT_PROGRAM, GL_DRAW_FRAMEBUFFER_BINDING, GL_READ_FRAMEBUFFER_BINDING,
    GL_ACTIVE_TEXTURE, GL_TEXTURE_BINDING_2D, GL_SAMPLER_BINDING, GL_ARRAY_BUFFER_BINDING,
    GL_PIXEL_UNPACK_BUFFER_BINDING, GL_PIXEL_PACK_BUFFER_BINDING, GL_RENDERBUFFER_BINDING, GL_VIEWPORT,
    GL_SCISSOR_BOX, GL_SCISSOR_TEST, GL_DEPTH_WRITEMASK, GL_RASTERIZER_DISCARD, GL_FRAMEBUFFER_SRGB, GL_BLEND,
};

static void gl_check_state_get(const struct wined3d_gl_info *gl_info, GLint values[ARRAY_SIZE(gl_check_state)][4])
{
    unsigned int i;

    memset(values, 0, sizeof(GLint) * 4 * ARRAY_SIZE(gl_check_state));
    for (i = 0; i < ARRAY_SIZE(gl_check_state); ++i)
        gl_info->gl_ops.gl.p_glGetIntegerv(gl_check_state[i], values[i]);
}

static void gl_check_state_compare(const struct wined3d_gl_info *gl_info,
        GLint before[ARRAY_SIZE(gl_check_state)][4], const char *check)
{
    GLint after[ARRAY_SIZE(gl_check_state)][4];
    unsigned int i;

    gl_check_state_get(gl_info, after);
    for (i = 0; i < ARRAY_SIZE(gl_check_state); ++i)
    {
        if (memcmp(before[i], after[i], sizeof(after[i])))
            ERR("The %s check changed OpenGL state %#x (%d %d %d %d -> %d %d %d %d).\n", check, gl_check_state[i],
                    before[i][0], before[i][1], before[i][2], before[i][3],
                    after[i][0], after[i][1], after[i][2], after[i][3]);
    }
}

/* Whether the GL_TEXTURE_SRGB_DECODE_EXT of the sampler object bound for a
 * draw governs its sampling, as EXT_texture_sRGB_decode says. Intel's OpenGL
 * on 10.9 (HD Graphics 5000) keeps decoding as the sampler object of the
 * texture's first draw said when another sampler object is bound, until a
 * parameter of the texture changes (~/WineskinTests/probe-air); there the
 * texture's own parameter is set to match. Draws a texel of 0x80 in an
 * SRGB8_ALPHA8 texture through a sampler object that decodes, then through
 * one that skips decoding, into an RGBA8 target: 0x80 from the second draw
 * when its sampler object governs, 0x37 when it doesn't. Runs on the
 * adapter's capability context (fixup_extensions()), whose bindings, viewport
 * and sRGB write state it restores: the format checks that follow draw with
 * its vertex array. WINESKIN_NO_DRIVER_CHECKS=1 skips it. */
bool wined3d_gl_sampler_srgb_decode_works(const struct wined3d_gl_info *gl_info)
{
    static const char vs_source[] =
        "#version 150\n"
        "void main()\n"
        "{\n"
        "    gl_Position = vec4(gl_VertexID == 1 ? 3.0 : -1.0, gl_VertexID == 2 ? 3.0 : -1.0, 0.0, 1.0);\n"
        "}\n";
    static const char fs_source[] =
        "#version 150\n"
        "uniform sampler2D t;\n"
        "out vec4 colour;\n"
        "void main()\n"
        "{\n"
        "    colour = texture(t, vec2(0.5));\n"
        "}\n";
    static const DWORD texel = 0x80808080;
    GLint old_vao = 0, old_program = 0, old_fbo = 0, old_texture = 0, old_sampler = 0, old_viewport[4];
    GLint old_active = GL_TEXTURE0;
    GLint state[ARRAY_SIZE(gl_check_state)][4];
    GLuint textures[2], fbo, sampler, decoding_sampler, vao, program, vs, fs;
    GLboolean old_srgb;
    BYTE first[4] = {0}, result[4] = {0};
    GLint status = 0;
    bool works;

    if (!gl_info->supported[EXT_TEXTURE_SRGB_DECODE] || !gl_info->supported[ARB_SAMPLER_OBJECTS]
            || gl_info->supported[WINED3D_GL_LEGACY_CONTEXT] || gl_info->glsl_version < MAKEDWORD_VERSION(1, 50)
            || !gl_info->fbo_ops.glGenFramebuffers)
        return true;
    if (getenv("WINESKIN_NO_DRIVER_CHECKS"))
        return true;

    gl_check_state_get(gl_info, state);
    gl_info->gl_ops.gl.p_glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &old_vao);
    gl_info->gl_ops.gl.p_glGetIntegerv(GL_CURRENT_PROGRAM, &old_program);
    gl_info->gl_ops.gl.p_glGetIntegerv(GL_FRAMEBUFFER_BINDING, &old_fbo);
    gl_info->gl_ops.gl.p_glGetIntegerv(GL_VIEWPORT, old_viewport);
    gl_info->gl_ops.gl.p_glGetIntegerv(GL_ACTIVE_TEXTURE, &old_active);
    GL_EXTCALL(glActiveTexture(GL_TEXTURE0));
    gl_info->gl_ops.gl.p_glGetIntegerv(GL_TEXTURE_BINDING_2D, &old_texture);
    gl_info->gl_ops.gl.p_glGetIntegerv(GL_SAMPLER_BINDING, &old_sampler);
    old_srgb = gl_info->gl_ops.gl.p_glIsEnabled(GL_FRAMEBUFFER_SRGB);

    gl_info->gl_ops.gl.p_glGenTextures(2, textures);
    gl_info->gl_ops.gl.p_glBindTexture(GL_TEXTURE_2D, textures[0]);
    gl_info->gl_ops.gl.p_glTexImage2D(GL_TEXTURE_2D, 0, GL_SRGB8_ALPHA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, &texel);
    gl_info->gl_ops.gl.p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    gl_info->gl_ops.gl.p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SRGB_DECODE_EXT, GL_DECODE_EXT);
    gl_info->gl_ops.gl.p_glBindTexture(GL_TEXTURE_2D, textures[1]);
    gl_info->gl_ops.gl.p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    gl_info->gl_ops.gl.p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    gl_info->fbo_ops.glGenFramebuffers(1, &fbo);
    gl_info->fbo_ops.glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    gl_info->fbo_ops.glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, textures[1], 0);
    gl_info->gl_ops.gl.p_glBindTexture(GL_TEXTURE_2D, textures[0]);

    GL_EXTCALL(glGenSamplers(1, &sampler));
    GL_EXTCALL(glSamplerParameteri(sampler, GL_TEXTURE_MIN_FILTER, GL_NEAREST));
    GL_EXTCALL(glSamplerParameteri(sampler, GL_TEXTURE_MAG_FILTER, GL_NEAREST));
    GL_EXTCALL(glSamplerParameteri(sampler, GL_TEXTURE_SRGB_DECODE_EXT, GL_SKIP_DECODE_EXT));
    GL_EXTCALL(glGenSamplers(1, &decoding_sampler));
    GL_EXTCALL(glSamplerParameteri(decoding_sampler, GL_TEXTURE_MIN_FILTER, GL_NEAREST));
    GL_EXTCALL(glSamplerParameteri(decoding_sampler, GL_TEXTURE_MAG_FILTER, GL_NEAREST));
    GL_EXTCALL(glSamplerParameteri(decoding_sampler, GL_TEXTURE_SRGB_DECODE_EXT, GL_DECODE_EXT));
    GL_EXTCALL(glBindSampler(0, decoding_sampler));
    GL_EXTCALL(glGenVertexArrays(1, &vao));
    GL_EXTCALL(glBindVertexArray(vao));

    program = GL_EXTCALL(glCreateProgram());
    if ((vs = copy_compile_shader(gl_info, GL_VERTEX_SHADER, vs_source)))
        GL_EXTCALL(glAttachShader(program, vs));
    if ((fs = copy_compile_shader(gl_info, GL_FRAGMENT_SHADER, fs_source)))
        GL_EXTCALL(glAttachShader(program, fs));
    GL_EXTCALL(glLinkProgram(program));
    GL_EXTCALL(glGetProgramiv(program, GL_LINK_STATUS, &status));
    if (vs && fs && status)
    {
        GLint location;

        GL_EXTCALL(glUseProgram(program));
        location = GL_EXTCALL(glGetUniformLocation(program, "t"));
        GL_EXTCALL(glUniform1i(location, 0));
        gl_info->gl_ops.gl.p_glViewport(0, 0, 1, 1);
        gl_info->gl_ops.gl.p_glDisable(GL_FRAMEBUFFER_SRGB);
        gl_info->gl_ops.gl.p_glDrawArrays(GL_TRIANGLES, 0, 3);
        gl_info->gl_ops.gl.p_glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, first);
        GL_EXTCALL(glBindSampler(0, sampler));
        gl_info->gl_ops.gl.p_glDrawArrays(GL_TRIANGLES, 0, 3);
        gl_info->gl_ops.gl.p_glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, result);
    }
    works = !(vs && fs && status) || result[0] >= 0x7f;
    TRACE_(d3d_srgb)("Sampling 0x80 through a sampler object that decodes sRGB gives %#x, "
            "then through one that skips decoding %#x.\n", first[0], result[0]);
    TRACE("Sampling 0x80 through a sampler object that decodes sRGB gives %#x, "
            "then through one that skips decoding %#x.\n", first[0], result[0]);

    GL_EXTCALL(glUseProgram(old_program));
    GL_EXTCALL(glDeleteProgram(program));
    if (vs)
        GL_EXTCALL(glDeleteShader(vs));
    if (fs)
        GL_EXTCALL(glDeleteShader(fs));
    GL_EXTCALL(glBindVertexArray(old_vao));
    GL_EXTCALL(glDeleteVertexArrays(1, &vao));
    GL_EXTCALL(glBindSampler(0, old_sampler));
    GL_EXTCALL(glDeleteSamplers(1, &sampler));
    GL_EXTCALL(glDeleteSamplers(1, &decoding_sampler));
    gl_info->fbo_ops.glBindFramebuffer(GL_FRAMEBUFFER, old_fbo);
    gl_info->fbo_ops.glDeleteFramebuffers(1, &fbo);
    gl_info->gl_ops.gl.p_glBindTexture(GL_TEXTURE_2D, old_texture);
    gl_info->gl_ops.gl.p_glDeleteTextures(2, textures);
    gl_info->gl_ops.gl.p_glViewport(old_viewport[0], old_viewport[1], old_viewport[2], old_viewport[3]);
    if (old_srgb)
        gl_info->gl_ops.gl.p_glEnable(GL_FRAMEBUFFER_SRGB);
    GL_EXTCALL(glActiveTexture(old_active));
    while (gl_info->gl_ops.gl.p_glGetError() != GL_NO_ERROR);
    gl_check_state_compare(gl_info, state, "sRGB decode");
    return works;
}

/* Whether gl_VertexID counts the base vertex of glDrawElementsBaseVertex(), as OpenGL 4.5 has it.
 * OS X 10.9's NVIDIA driver gives the element's index alone (5, 6, 7 for indices 5, 6, 7 and base
 * vertex 9, and 3, 4, 5 for glDrawArrays() from 3, as specified; with a vertex shader that reads no
 * attribute it counts from 0 in both: ~/WineskinTests/d3d11tools/probe/vertexid/vertexid.c), which
 * is Direct3D's SV_VertexID for an indexed draw. Transform feedback captures the vertex shader's
 * gl_VertexID for index 0 drawn with base vertex 1. */
bool wined3d_gl_vertex_id_has_base_vertex(const struct wined3d_gl_info *gl_info)
{
    static const char vs_source[] =
        "#version 150\n"
        "in float a;\n"
        "flat out int id;\n"
        "void main()\n"
        "{\n"
        "    id = gl_VertexID;\n"
        "    gl_Position = vec4(a);\n"
        "}\n";
    static const char *varyings[] = {"id"};
    static const float attributes[4];
    static const unsigned int index;
    GLint old_vao = 0, old_program = 0, old_fbo = 0, old_texture = 0, old_array = 0, old_element = 0, old_tf = 0;
    GLint state[ARRAY_SIZE(gl_check_state)][4];
    GLuint texture, fbo, vao, program, vs, buffers[3];
    GLboolean old_discard;
    GLint status = 0, id = -1;
    bool has;

    if (gl_info->supported[WINED3D_GL_LEGACY_CONTEXT] || gl_info->glsl_version < MAKEDWORD_VERSION(1, 50)
            || !gl_info->supported[ARB_DRAW_ELEMENTS_BASE_VERTEX] || !gl_info->gl_ops.ext.p_glBeginTransformFeedback
            || !gl_info->fbo_ops.glGenFramebuffers)
        return true;
    if (getenv("WINESKIN_NO_DRIVER_CHECKS"))
        return true;

    gl_check_state_get(gl_info, state);
    gl_info->gl_ops.gl.p_glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &old_vao);
    gl_info->gl_ops.gl.p_glGetIntegerv(GL_CURRENT_PROGRAM, &old_program);
    gl_info->gl_ops.gl.p_glGetIntegerv(GL_FRAMEBUFFER_BINDING, &old_fbo);
    gl_info->gl_ops.gl.p_glGetIntegerv(GL_TEXTURE_BINDING_2D, &old_texture);
    gl_info->gl_ops.gl.p_glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &old_array);
    gl_info->gl_ops.gl.p_glGetIntegerv(GL_TRANSFORM_FEEDBACK_BUFFER_BINDING, &old_tf);
    old_discard = gl_info->gl_ops.gl.p_glIsEnabled(GL_RASTERIZER_DISCARD);

    /* An offscreen context's default framebuffer draws nothing, not even transform feedback. */
    gl_info->gl_ops.gl.p_glGenTextures(1, &texture);
    gl_info->gl_ops.gl.p_glBindTexture(GL_TEXTURE_2D, texture);
    gl_info->gl_ops.gl.p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    gl_info->fbo_ops.glGenFramebuffers(1, &fbo);
    gl_info->fbo_ops.glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    gl_info->fbo_ops.glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);

    GL_EXTCALL(glGenVertexArrays(1, &vao));
    GL_EXTCALL(glBindVertexArray(vao));
    gl_info->gl_ops.gl.p_glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &old_element);
    GL_EXTCALL(glGenBuffers(3, buffers));
    GL_EXTCALL(glBindBuffer(GL_ARRAY_BUFFER, buffers[0]));
    GL_EXTCALL(glBufferData(GL_ARRAY_BUFFER, sizeof(attributes), attributes, GL_STATIC_DRAW));
    GL_EXTCALL(glEnableVertexAttribArray(0));
    GL_EXTCALL(glVertexAttribPointer(0, 1, GL_FLOAT, GL_FALSE, 0, NULL));
    GL_EXTCALL(glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, buffers[1]));
    GL_EXTCALL(glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(index), &index, GL_STATIC_DRAW));
    GL_EXTCALL(glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, 0, buffers[2]));
    GL_EXTCALL(glBufferData(GL_TRANSFORM_FEEDBACK_BUFFER, sizeof(id), &id, GL_STATIC_READ));

    program = GL_EXTCALL(glCreateProgram());
    if ((vs = copy_compile_shader(gl_info, GL_VERTEX_SHADER, vs_source)))
        GL_EXTCALL(glAttachShader(program, vs));
    GL_EXTCALL(glBindAttribLocation(program, 0, "a"));
    GL_EXTCALL(glTransformFeedbackVaryings(program, 1, varyings, GL_INTERLEAVED_ATTRIBS));
    GL_EXTCALL(glLinkProgram(program));
    GL_EXTCALL(glGetProgramiv(program, GL_LINK_STATUS, &status));
    if (vs && status)
    {
        GL_EXTCALL(glUseProgram(program));
        gl_info->gl_ops.gl.p_glEnable(GL_RASTERIZER_DISCARD);
        GL_EXTCALL(glBeginTransformFeedback(GL_POINTS));
        GL_EXTCALL(glDrawElementsBaseVertex(GL_POINTS, 1, GL_UNSIGNED_INT, NULL, 1));
        GL_EXTCALL(glEndTransformFeedback());
        GL_EXTCALL(glGetBufferSubData(GL_TRANSFORM_FEEDBACK_BUFFER, 0, sizeof(id), &id));
    }
    has = !(vs && status) || id != 0;
    TRACE("gl_VertexID of index 0 with base vertex 1 is %d.\n", id);

    if (!old_discard)
        gl_info->gl_ops.gl.p_glDisable(GL_RASTERIZER_DISCARD);
    GL_EXTCALL(glUseProgram(old_program));
    GL_EXTCALL(glDeleteProgram(program));
    if (vs)
        GL_EXTCALL(glDeleteShader(vs));
    GL_EXTCALL(glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, 0, 0));
    GL_EXTCALL(glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER, old_tf));
    GL_EXTCALL(glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, old_element));
    GL_EXTCALL(glBindVertexArray(old_vao));
    GL_EXTCALL(glDeleteVertexArrays(1, &vao));
    GL_EXTCALL(glBindBuffer(GL_ARRAY_BUFFER, old_array));
    GL_EXTCALL(glDeleteBuffers(3, buffers));
    gl_info->fbo_ops.glBindFramebuffer(GL_FRAMEBUFFER, old_fbo);
    gl_info->fbo_ops.glDeleteFramebuffers(1, &fbo);
    gl_info->gl_ops.gl.p_glBindTexture(GL_TEXTURE_2D, old_texture);
    gl_info->gl_ops.gl.p_glDeleteTextures(1, &texture);
    while (gl_info->gl_ops.gl.p_glGetError() != GL_NO_ERROR);
    gl_check_state_compare(gl_info, state, "vertex ID");
    return has;
}

/* A raw copy between two 2D textures of one depth/stencil format that wined3d's framebuffer blit doesn't
 * take (a typeless format such as R24G8_TYPELESS lacks the capability it asks for) and that would go
 * through system memory: both are OpenGL depth textures of one internal format, and glBlitFramebuffer()
 * copies between them. The Witness copies its depth buffer this way every frame at the quality settings
 * without multisampling. Returns the locations of the destination that hold the copy, or 0 when this
 * isn't such a copy. */
DWORD wined3d_texture_gl_blit_depth(struct wined3d_context_gl *context_gl,
        struct wined3d_texture *src_texture, unsigned int src_sub_resource_idx, const RECT *src_rect,
        struct wined3d_texture *dst_texture, unsigned int dst_sub_resource_idx, DWORD dst_location,
        const RECT *dst_rect)
{
    const struct wined3d_format *src_format = src_texture->resource.format;
    const struct wined3d_format *dst_format = dst_texture->resource.format;
    struct wined3d_texture_gl *src_texture_gl = wined3d_texture_gl(src_texture);
    struct wined3d_texture_gl *dst_texture_gl = wined3d_texture_gl(dst_texture);
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    unsigned int src_level, dst_level, i;
    GLenum attachment, status;
    GLbitfield mask;
    GLint internal;

    if (src_format->id != dst_format->id)
        return 0;
    internal = wined3d_format_gl(src_format)->internal;
    if (internal != wined3d_format_gl(dst_format)->internal)
        return 0;
    if (internal == GL_DEPTH24_STENCIL8 || internal == GL_DEPTH32F_STENCIL8)
    {
        attachment = GL_DEPTH_STENCIL_ATTACHMENT;
        mask = GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT;
    }
    else if (internal == GL_DEPTH_COMPONENT16 || internal == GL_DEPTH_COMPONENT24 || internal == GL_DEPTH_COMPONENT32F)
    {
        attachment = GL_DEPTH_ATTACHMENT;
        mask = GL_DEPTH_BUFFER_BIT;
    }
    else
    {
        return 0;
    }
    if (src_texture->resource.type != WINED3D_RTYPE_TEXTURE_2D || dst_texture->resource.type != WINED3D_RTYPE_TEXTURE_2D
            || src_texture_gl->target != GL_TEXTURE_2D || dst_texture_gl->target != GL_TEXTURE_2D
            || src_texture->layer_count != 1 || dst_texture->layer_count != 1
            || !(src_texture->resource.access & dst_texture->resource.access & WINED3D_RESOURCE_ACCESS_GPU)
            || src_rect->right - src_rect->left != dst_rect->right - dst_rect->left
            || src_rect->bottom - src_rect->top != dst_rect->bottom - dst_rect->top)
        return 0;

    src_level = src_sub_resource_idx % src_texture->level_count;
    dst_level = dst_sub_resource_idx % dst_texture->level_count;
    if (!wined3d_texture_load_location(src_texture, src_sub_resource_idx, &context_gl->c, WINED3D_LOCATION_TEXTURE_RGB))
        return 0;
    if (wined3d_texture_is_full_rect(dst_texture, dst_level, dst_rect))
        wined3d_texture_prepare_location(dst_texture, dst_sub_resource_idx, &context_gl->c, WINED3D_LOCATION_TEXTURE_RGB);
    else if (!wined3d_texture_load_location(dst_texture, dst_sub_resource_idx, &context_gl->c, WINED3D_LOCATION_TEXTURE_RGB))
        return 0;

    gl_info->fbo_ops.glBindFramebuffer(GL_READ_FRAMEBUFFER, copy_get_fbo(context_gl, 0));
    gl_info->fbo_ops.glFramebufferTexture2D(GL_READ_FRAMEBUFFER, attachment, GL_TEXTURE_2D,
            wined3d_texture_gl_get_texture_name(src_texture_gl, &context_gl->c, false), src_level);
    gl_info->gl_ops.gl.p_glReadBuffer(GL_NONE);
    gl_info->fbo_ops.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, copy_get_fbo(context_gl, 1));
    gl_info->fbo_ops.glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, attachment, GL_TEXTURE_2D,
            wined3d_texture_gl_get_texture_name(dst_texture_gl, &context_gl->c, false), dst_level);
    gl_info->gl_ops.gl.p_glDrawBuffer(GL_NONE);
    /* glCheckFramebufferStatus() waits for the multithreaded engine, as glGenFramebuffers() does: the
     * first copy of each internal format checks. */
    status = GL_FRAMEBUFFER_COMPLETE;
    for (i = 0; i < ARRAY_SIZE(context_gl->copy_blit_checked) && context_gl->copy_blit_checked[i] != internal; ++i)
    {
        if (context_gl->copy_blit_checked[i])
            continue;
        if ((status = gl_info->fbo_ops.glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER)) == GL_FRAMEBUFFER_COMPLETE)
            status = gl_info->fbo_ops.glCheckFramebufferStatus(GL_READ_FRAMEBUFFER);
        if (status == GL_FRAMEBUFFER_COMPLETE)
            context_gl->copy_blit_checked[i] = internal;
        break;
    }
    if (status == GL_FRAMEBUFFER_COMPLETE)
    {
        gl_info->gl_ops.gl.p_glDepthMask(GL_TRUE);
        gl_info->gl_ops.gl.p_glStencilMask(~0u);
        context_invalidate_state(&context_gl->c, STATE_DEPTH_STENCIL);
        gl_info->gl_ops.gl.p_glDisable(GL_SCISSOR_TEST);
        context_invalidate_state(&context_gl->c, STATE_RASTERIZER);
        /* with GL_FRAMEBUFFER_SRGB enabled the blit copies nothing (texture2d_depth_blt_fbo()) */
        if (gl_info->supported[ARB_FRAMEBUFFER_SRGB])
        {
            gl_info->gl_ops.gl.p_glDisable(GL_FRAMEBUFFER_SRGB);
            context_invalidate_state(&context_gl->c, STATE_SHADER(WINED3D_SHADER_TYPE_PIXEL));
        }
        gl_info->fbo_ops.glBlitFramebuffer(src_rect->left, src_rect->top, src_rect->right, src_rect->bottom,
                dst_rect->left, dst_rect->top, dst_rect->right, dst_rect->bottom, mask, GL_NEAREST);
    }
    else
    {
        WARN("Framebuffers for a depth copy are incomplete, status %#x.\n", status);
    }
    gl_info->fbo_ops.glFramebufferTexture2D(GL_READ_FRAMEBUFFER, attachment, GL_TEXTURE_2D, 0, 0);
    gl_info->fbo_ops.glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, attachment, GL_TEXTURE_2D, 0, 0);
    gl_info->fbo_ops.glBindFramebuffer(GL_READ_FRAMEBUFFER, context_gl->fbo_read_binding);
    gl_info->fbo_ops.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, context_gl->fbo_draw_binding);
    checkGLcall("depth copy");
    if (status != GL_FRAMEBUFFER_COMPLETE)
        return 0;

    wined3d_texture_validate_location(dst_texture, dst_sub_resource_idx, WINED3D_LOCATION_TEXTURE_RGB);
    wined3d_texture_invalidate_location(dst_texture, dst_sub_resource_idx, ~WINED3D_LOCATION_TEXTURE_RGB);
    if (!wined3d_texture_load_location(dst_texture, dst_sub_resource_idx, &context_gl->c, dst_location))
        ERR("Failed to load the destination sub-resource into %s.\n", wined3d_debug_location(dst_location));
    return dst_location | WINED3D_LOCATION_TEXTURE_RGB;
}

