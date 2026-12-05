/*
 * WINESKIN: redundant OpenGL state call filter.
 *
 * Every OpenGL call wined3d makes crosses from Windows code to the Unix
 * library, 0.15 to 0.2 microseconds a call in a 64-bit process before OpenGL
 * does anything (0.5 where the %gs base is switched, see
 * wineskin_init_teb_slots in ntdll's unix/signal_x86_64.c). wined3d applies Direct3D
 * state an object at a time, so a game that sets the same state for every draw
 * makes it reissue the same OpenGL calls: binding the uniform buffers,
 * textures and samplers that are bound already, disabling what is disabled.
 *
 * The functions here replace a few state setting entries of the OpenGL
 * function table (wined3d_gl_filter_install). Each remembers, per OpenGL
 * context, the value it last passed on, and returns without calling OpenGL
 * when the new value is the same. Calls that change the remembered state
 * behind its setter forget it: deleting an object forgets the bindings that
 * name it, an indexed enable forgets the capability, binding a vertex array
 * forgets the attribute divisors.
 *
 * In a core profile context the active texture unit is set lazily: glActiveTexture()
 * records the unit, and the call reaches OpenGL just before one that acts on the active
 * unit and isn't filtered away. wined3d makes a unit active before each texture it binds,
 * so with the bindings filtered, most unit changes had nothing to act on: The Witness made
 * 15000 glActiveTexture() calls a frame for 3600 texture binds.
 * HKCU\Software\Wine\Direct3D\GLStateFilter = "n" (or WINE_D3D_CONFIG
 * "GLStateFilter=n") turns the filter off.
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

#define FILTER_CAPS 32
#define FILTER_UNITS 256
#define FILTER_TEXTURE_TARGETS 11
#define FILTER_UBO_BINDINGS 128
#define FILTER_ATTRIBS 32
#define FILTER_CONTEXTS 16

/* What one OpenGL context was last told. A zero field is "not known": names are
 * kept plus one, enumerants are never zero, and booleans as 1 and 2. */
struct gl_filter
{
    HGLRC rc;
    struct { GLenum cap; unsigned int state; } caps[FILTER_CAPS];
    unsigned int active_unit; /* index, or ~0u when not known */
    unsigned int gl_unit; /* the unit OpenGL has active, or ~0u when not known; see sync_unit() */
    GLuint textures[FILTER_UNITS][FILTER_TEXTURE_TARGETS];
    GLuint samplers[FILTER_UNITS];
    /* a value of unit_serials, taken whenever the unit's textures or sampler may have changed; 0 when not known */
    unsigned int unit_serial[FILTER_UNITS];
    struct { GLuint buffer; GLintptr offset; GLsizeiptr size; } ubos[FILTER_UBO_BINDINGS];
    GLuint divisors[FILTER_ATTRIBS];
    GLenum front_face, cull_face, depth_func, polygon_mode_face, polygon_mode;
    unsigned int depth_mask, color_mask;
};

static struct
{
    void (WINAPI *glEnable)(GLenum);
    void (WINAPI *glDisable)(GLenum);
    void (WINAPI *glEnablei)(GLenum, GLuint);
    void (WINAPI *glDisablei)(GLenum, GLuint);
    void (WINAPI *glActiveTexture)(GLenum);
    void (WINAPI *glBindTexture)(GLenum, GLuint);
    void (WINAPI *glDeleteTextures)(GLsizei, const GLuint *);
    void (WINAPI *glBindSampler)(GLuint, GLuint);
    void (WINAPI *glDeleteSamplers)(GLsizei, const GLuint *);
    void (WINAPI *glBindBufferBase)(GLenum, GLuint, GLuint);
    void (WINAPI *glBindBufferRange)(GLenum, GLuint, GLuint, GLintptr, GLsizeiptr);
    void (WINAPI *glDeleteBuffers)(GLsizei, const GLuint *);
    void (WINAPI *glVertexAttribDivisor)(GLuint, GLuint);
    void (WINAPI *glBindVertexArray)(GLuint);
    void (WINAPI *glFrontFace)(GLenum);
    void (WINAPI *glCullFace)(GLenum);
    void (WINAPI *glDepthFunc)(GLenum);
    void (WINAPI *glDepthMask)(GLboolean);
    void (WINAPI *glPolygonMode)(GLenum, GLenum);
    void (WINAPI *glColorMask)(GLboolean, GLboolean, GLboolean, GLboolean);
    void (WINAPI *glColorMaski)(GLuint, GLboolean, GLboolean, GLboolean, GLboolean);
    void (WINAPI *glCompileShader)(GLuint);
    void (WINAPI *glLinkProgram)(GLuint);
    void (WINAPI *glTexParameteri)(GLenum, GLenum, GLint);
    void (WINAPI *glTexParameterf)(GLenum, GLenum, GLfloat);
    void (WINAPI *glTexParameteriv)(GLenum, GLenum, const GLint *);
    void (WINAPI *glTexParameterfv)(GLenum, GLenum, const GLfloat *);
    void (WINAPI *glTexImage1D)(GLenum, GLint, GLint, GLsizei, GLint, GLenum, GLenum, const void *);
    void (WINAPI *glTexImage2D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *);
    void (WINAPI *glTexImage3D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *);
    void (WINAPI *glTexSubImage1D)(GLenum, GLint, GLint, GLsizei, GLenum, GLenum, const void *);
    void (WINAPI *glTexSubImage2D)(GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const void *);
    void (WINAPI *glTexSubImage3D)(GLenum, GLint, GLint, GLint, GLint, GLsizei, GLsizei, GLsizei, GLenum, GLenum, const void *);
    void (WINAPI *glCompressedTexImage1D)(GLenum, GLint, GLenum, GLsizei, GLint, GLsizei, const void *);
    void (WINAPI *glCompressedTexImage2D)(GLenum, GLint, GLenum, GLsizei, GLsizei, GLint, GLsizei, const void *);
    void (WINAPI *glCompressedTexImage3D)(GLenum, GLint, GLenum, GLsizei, GLsizei, GLsizei, GLint, GLsizei, const void *);
    void (WINAPI *glCompressedTexSubImage1D)(GLenum, GLint, GLint, GLsizei, GLenum, GLsizei, const void *);
    void (WINAPI *glCompressedTexSubImage2D)(GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLsizei, const void *);
    void (WINAPI *glCompressedTexSubImage3D)(GLenum, GLint, GLint, GLint, GLint, GLsizei, GLsizei, GLsizei, GLenum, GLsizei, const void *);
    void (WINAPI *glCopyTexImage2D)(GLenum, GLint, GLenum, GLint, GLint, GLsizei, GLsizei, GLint);
    void (WINAPI *glCopyTexSubImage2D)(GLenum, GLint, GLint, GLint, GLint, GLint, GLsizei, GLsizei);
    void (WINAPI *glCopyTexSubImage3D)(GLenum, GLint, GLint, GLint, GLint, GLint, GLint, GLsizei, GLsizei);
    void (WINAPI *glGenerateMipmap)(GLenum);
    void (WINAPI *glGetTexImage)(GLenum, GLint, GLenum, GLenum, void *);
    void (WINAPI *glGetCompressedTexImage)(GLenum, GLint, void *);
    void (WINAPI *glGetTexLevelParameteriv)(GLenum, GLint, GLenum, GLint *);
    void (WINAPI *glGetTexLevelParameterfv)(GLenum, GLint, GLenum, GLfloat *);
    void (WINAPI *glGetTexParameteriv)(GLenum, GLenum, GLint *);
    void (WINAPI *glGetTexParameterfv)(GLenum, GLenum, GLfloat *);
    void (WINAPI *glGetIntegerv)(GLenum, GLint *);
    void (WINAPI *glTexBuffer)(GLenum, GLenum, GLuint);
    void (WINAPI *glTexImage2DMultisample)(GLenum, GLsizei, GLenum, GLsizei, GLsizei, GLboolean);
    void (WINAPI *glTexImage3DMultisample)(GLenum, GLsizei, GLenum, GLsizei, GLsizei, GLsizei, GLboolean);
    void (WINAPI *glTexStorage2D)(GLenum, GLsizei, GLenum, GLsizei, GLsizei);
    void (WINAPI *glTexStorage3D)(GLenum, GLsizei, GLenum, GLsizei, GLsizei, GLsizei);
} gl;

/* Whether glActiveTexture() is lazy (see the top of the file): in core profile contexts only, where
 * no fixed function state (texture matrices, environments, enables) depends on the active unit. */
static bool lazy_unit;

/* A slot's filter is allocated once and never freed, and is in use while its rc is set:
 * get_filter(), which runs for every filtered OpenGL call, reads the table without a lock. */
static struct gl_filter *filters[FILTER_CONTEXTS];
static SRWLOCK filters_lock = SRWLOCK_INIT;

/* The current OpenGL context's filter state; NULL when the context is not one
 * wined3d_gl_filter_add_context() was told of, and the caller then passes its call on. */
static struct gl_filter *get_filter(void)
{
    struct gl_filter *filter;
    unsigned int i;
    HGLRC rc;

    if (!(rc = wglGetCurrentContext()))
        return NULL;

    for (i = 0; i < FILTER_CONTEXTS; ++i)
    {
        if ((filter = ReadPointerAcquire((void **)&filters[i])) && filter->rc == rc)
            return filter;
    }
    return NULL;
}

/* A context wined3d draws with was destroyed. */
void wined3d_gl_filter_remove_context(HGLRC rc)
{
    unsigned int i;

    AcquireSRWLockExclusive(&filters_lock);
    for (i = 0; i < FILTER_CONTEXTS; ++i)
    {
        if (filters[i] && filters[i]->rc == rc)
        {
            filters[i]->rc = NULL;
            break;
        }
    }
    ReleaseSRWLockExclusive(&filters_lock);
}

/* A context wined3d draws with was created: nothing is known of its state. Contexts beyond
 * FILTER_CONTEXTS are not filtered. */
void wined3d_gl_filter_add_context(HGLRC rc)
{
    struct gl_filter *filter;
    unsigned int i;

    wined3d_gl_filter_remove_context(rc);
    if (!gl.glEnable)
        return;
    AcquireSRWLockExclusive(&filters_lock);
    for (i = 0; i < FILTER_CONTEXTS; ++i)
    {
        if ((filter = filters[i]) && filter->rc)
            continue;
        if (filter)
            memset(filter, 0, sizeof(*filter));
        else if (!(filter = calloc(1, sizeof(*filter))))
            break;
        filter->active_unit = ~0u;
        filter->gl_unit = ~0u;
        WritePointerRelease((void **)&filters[i], filter);
        filter->rc = rc;
        break;
    }
    ReleaseSRWLockExclusive(&filters_lock);
}

/* Whether a capability's state is one switch for the whole context, which glEnablei() and
 * glDisablei() alone change besides glEnable() and glDisable(). */
static bool cap_is_filtered(GLenum cap)
{
    switch (cap)
    {
        case GL_BLEND:
        case GL_CULL_FACE:
        case GL_DEPTH_TEST:
        case GL_DEPTH_CLAMP:
        case GL_DITHER:
        case GL_FRAMEBUFFER_SRGB:
        case GL_MULTISAMPLE:
        case GL_POLYGON_OFFSET_FILL:
        case GL_POLYGON_OFFSET_LINE:
        case GL_POLYGON_OFFSET_POINT:
        case GL_PRIMITIVE_RESTART:
        case GL_PRIMITIVE_RESTART_FIXED_INDEX:
        case GL_PROGRAM_POINT_SIZE:
        case GL_RASTERIZER_DISCARD:
        case GL_SAMPLE_ALPHA_TO_COVERAGE:
        case GL_SAMPLE_MASK:
        case GL_SCISSOR_TEST:
        case GL_STENCIL_TEST:
        case GL_TEXTURE_CUBE_MAP_SEAMLESS:
            return true;
        default:
            return false;
    }
}

/* Capabilities */

static unsigned int *filter_cap(struct gl_filter *filter, GLenum cap)
{
    unsigned int i;

    if (!cap_is_filtered(cap))
        return NULL;
    for (i = 0; i < FILTER_CAPS; ++i)
    {
        if (filter->caps[i].cap == cap)
            return &filter->caps[i].state;
        if (!filter->caps[i].cap)
        {
            filter->caps[i].cap = cap;
            return &filter->caps[i].state;
        }
    }
    return NULL;
}

static void WINAPI filter_glEnable(GLenum cap)
{
    struct gl_filter *filter = get_filter();
    unsigned int *state;

    if (filter && (state = filter_cap(filter, cap)))
    {
        if (*state == 2)
            return;
        *state = 2;
    }
    gl.glEnable(cap);
}

static void WINAPI filter_glDisable(GLenum cap)
{
    struct gl_filter *filter = get_filter();
    unsigned int *state;

    if (filter && (state = filter_cap(filter, cap)))
    {
        if (*state == 1)
            return;
        *state = 1;
    }
    gl.glDisable(cap);
}

static void WINAPI filter_glEnablei(GLenum cap, GLuint index)
{
    struct gl_filter *filter = get_filter();
    unsigned int *state;

    if (filter && (state = filter_cap(filter, cap)))
        *state = 0;
    gl.glEnablei(cap, index);
}

static void WINAPI filter_glDisablei(GLenum cap, GLuint index)
{
    struct gl_filter *filter = get_filter();
    unsigned int *state;

    if (filter && (state = filter_cap(filter, cap)))
        *state = 0;
    gl.glDisablei(cap, index);
}

/* Textures and samplers */

/* WINESKIN: what lets wined3d_context_gl_bind_shader_resources() leave a unit as it is
 * (wined3d_gl_filter_unit_serial()): every change of a unit's bindings takes the next unit serial, one count
 * for all contexts, and every texture parameter set (the levels, swizzle and sRGB decoding that views and
 * samplers set on their textures) the next parameter serial. */
static LONG unit_serials, texture_param_serial;

static void unit_changed(struct gl_filter *filter, unsigned int unit)
{
    if (unit < FILTER_UNITS)
        filter->unit_serial[unit] = InterlockedIncrement(&unit_serials);
}

const struct gl_filter *wined3d_gl_filter_current(void)
{
    return get_filter();
}

/* The serial of the unit's bindings in the filter's context, 0 when not known. */
unsigned int wined3d_gl_filter_unit_serial(const struct gl_filter *filter, unsigned int unit)
{
    return filter && unit < FILTER_UNITS ? filter->unit_serial[unit] : 0;
}

unsigned int wined3d_gl_filter_texture_param_serial(void)
{
    return ReadNoFence(&texture_param_serial);
}

static unsigned int texture_target_index(GLenum target)
{
    switch (target)
    {
        case GL_TEXTURE_1D: return 0;
        case GL_TEXTURE_2D: return 1;
        case GL_TEXTURE_3D: return 2;
        case GL_TEXTURE_CUBE_MAP: return 3;
        case GL_TEXTURE_RECTANGLE: return 4;
        case GL_TEXTURE_1D_ARRAY: return 5;
        case GL_TEXTURE_2D_ARRAY: return 6;
        case GL_TEXTURE_CUBE_MAP_ARRAY: return 7;
        case GL_TEXTURE_BUFFER: return 8;
        case GL_TEXTURE_2D_MULTISAMPLE: return 9;
        case GL_TEXTURE_2D_MULTISAMPLE_ARRAY: return 10;
        default: return FILTER_TEXTURE_TARGETS;
    }
}

/* Makes the unit wined3d last made active the one OpenGL has active, before a call that acts on it. */
static void sync_unit(struct gl_filter *filter)
{
    if (filter->gl_unit == filter->active_unit || filter->active_unit == ~0u)
        return;
    gl.glActiveTexture(GL_TEXTURE0 + filter->active_unit);
    filter->gl_unit = filter->active_unit;
}

static void WINAPI filter_glActiveTexture(GLenum texture)
{
    struct gl_filter *filter = get_filter();

    if (filter)
    {
        filter->active_unit = texture - GL_TEXTURE0;
        if (lazy_unit || filter->gl_unit == filter->active_unit)
            return;
        filter->gl_unit = filter->active_unit;
    }
    gl.glActiveTexture(texture);
}

static void WINAPI filter_glBindTexture(GLenum target, GLuint texture)
{
    unsigned int idx = texture_target_index(target);
    struct gl_filter *filter = get_filter();

    if (filter && filter->active_unit < FILTER_UNITS && idx < FILTER_TEXTURE_TARGETS)
    {
        if (filter->textures[filter->active_unit][idx] == texture + 1)
            return;
        filter->textures[filter->active_unit][idx] = texture + 1;
    }
    if (filter)
    {
        unit_changed(filter, filter->active_unit);
        sync_unit(filter);
    }
    gl.glBindTexture(target, texture);
}

/* Calls that act on the active texture unit (or read it): see sync_unit(). */
#define UNIT_CALL(name, params, args) \
static void WINAPI filter_##name params \
{ \
    struct gl_filter *filter = get_filter(); \
    if (filter) \
        sync_unit(filter); \
    gl.name args; \
}
UNIT_CALL(glTexImage1D, (GLenum t, GLint l, GLint i, GLsizei w, GLint b, GLenum f, GLenum ty, const void *d), (t, l, i, w, b, f, ty, d))
UNIT_CALL(glTexImage2D, (GLenum t, GLint l, GLint i, GLsizei w, GLsizei h, GLint b, GLenum f, GLenum ty, const void *d),
        (t, l, i, w, h, b, f, ty, d))
UNIT_CALL(glTexImage3D, (GLenum t, GLint l, GLint i, GLsizei w, GLsizei h, GLsizei dp, GLint b, GLenum f, GLenum ty, const void *d),
        (t, l, i, w, h, dp, b, f, ty, d))
UNIT_CALL(glTexSubImage1D, (GLenum t, GLint l, GLint x, GLsizei w, GLenum f, GLenum ty, const void *d), (t, l, x, w, f, ty, d))
UNIT_CALL(glTexSubImage2D, (GLenum t, GLint l, GLint x, GLint y, GLsizei w, GLsizei h, GLenum f, GLenum ty, const void *d),
        (t, l, x, y, w, h, f, ty, d))
UNIT_CALL(glTexSubImage3D, (GLenum t, GLint l, GLint x, GLint y, GLint z, GLsizei w, GLsizei h, GLsizei dp, GLenum f, GLenum ty,
        const void *d), (t, l, x, y, z, w, h, dp, f, ty, d))
UNIT_CALL(glCompressedTexImage1D, (GLenum t, GLint l, GLenum i, GLsizei w, GLint b, GLsizei s, const void *d), (t, l, i, w, b, s, d))
UNIT_CALL(glCompressedTexImage2D, (GLenum t, GLint l, GLenum i, GLsizei w, GLsizei h, GLint b, GLsizei s, const void *d),
        (t, l, i, w, h, b, s, d))
UNIT_CALL(glCompressedTexImage3D, (GLenum t, GLint l, GLenum i, GLsizei w, GLsizei h, GLsizei dp, GLint b, GLsizei s, const void *d),
        (t, l, i, w, h, dp, b, s, d))
UNIT_CALL(glCompressedTexSubImage1D, (GLenum t, GLint l, GLint x, GLsizei w, GLenum f, GLsizei s, const void *d), (t, l, x, w, f, s, d))
UNIT_CALL(glCompressedTexSubImage2D, (GLenum t, GLint l, GLint x, GLint y, GLsizei w, GLsizei h, GLenum f, GLsizei s, const void *d),
        (t, l, x, y, w, h, f, s, d))
UNIT_CALL(glCompressedTexSubImage3D, (GLenum t, GLint l, GLint x, GLint y, GLint z, GLsizei w, GLsizei h, GLsizei dp, GLenum f,
        GLsizei s, const void *d), (t, l, x, y, z, w, h, dp, f, s, d))
UNIT_CALL(glCopyTexImage2D, (GLenum t, GLint l, GLenum i, GLint x, GLint y, GLsizei w, GLsizei h, GLint b), (t, l, i, x, y, w, h, b))
UNIT_CALL(glCopyTexSubImage2D, (GLenum t, GLint l, GLint xo, GLint yo, GLint x, GLint y, GLsizei w, GLsizei h),
        (t, l, xo, yo, x, y, w, h))
UNIT_CALL(glCopyTexSubImage3D, (GLenum t, GLint l, GLint xo, GLint yo, GLint zo, GLint x, GLint y, GLsizei w, GLsizei h),
        (t, l, xo, yo, zo, x, y, w, h))
UNIT_CALL(glGenerateMipmap, (GLenum t), (t))
UNIT_CALL(glGetTexImage, (GLenum t, GLint l, GLenum f, GLenum ty, void *d), (t, l, f, ty, d))
UNIT_CALL(glGetCompressedTexImage, (GLenum t, GLint l, void *d), (t, l, d))
UNIT_CALL(glGetTexLevelParameteriv, (GLenum t, GLint l, GLenum p, GLint *v), (t, l, p, v))
UNIT_CALL(glGetTexLevelParameterfv, (GLenum t, GLint l, GLenum p, GLfloat *v), (t, l, p, v))
UNIT_CALL(glGetTexParameteriv, (GLenum t, GLenum p, GLint *v), (t, p, v))
UNIT_CALL(glGetTexParameterfv, (GLenum t, GLenum p, GLfloat *v), (t, p, v))
UNIT_CALL(glGetIntegerv, (GLenum p, GLint *v), (p, v))
UNIT_CALL(glTexBuffer, (GLenum t, GLenum f, GLuint b), (t, f, b))
UNIT_CALL(glTexImage2DMultisample, (GLenum t, GLsizei s, GLenum i, GLsizei w, GLsizei h, GLboolean fl), (t, s, i, w, h, fl))
UNIT_CALL(glTexImage3DMultisample, (GLenum t, GLsizei s, GLenum i, GLsizei w, GLsizei h, GLsizei d, GLboolean fl),
        (t, s, i, w, h, d, fl))
UNIT_CALL(glTexStorage2D, (GLenum t, GLsizei l, GLenum i, GLsizei w, GLsizei h), (t, l, i, w, h))
UNIT_CALL(glTexStorage3D, (GLenum t, GLsizei l, GLenum i, GLsizei w, GLsizei h, GLsizei d), (t, l, i, w, h, d))
#undef UNIT_CALL

/* Parameters of the texture bound to the active unit. */
#define PARAM_CALL(name, params, args) \
static void WINAPI filter_##name params \
{ \
    struct gl_filter *filter = get_filter(); \
    InterlockedIncrement(&texture_param_serial); \
    if (filter) \
        sync_unit(filter); \
    gl.name args; \
}
PARAM_CALL(glTexParameteri, (GLenum t, GLenum p, GLint v), (t, p, v))
PARAM_CALL(glTexParameterf, (GLenum t, GLenum p, GLfloat v), (t, p, v))
PARAM_CALL(glTexParameteriv, (GLenum t, GLenum p, const GLint *v), (t, p, v))
PARAM_CALL(glTexParameterfv, (GLenum t, GLenum p, const GLfloat *v), (t, p, v))
#undef PARAM_CALL

/* A deleted object's name can be given to a new object, and a context that shares the objects keeps
 * the deleted one bound: every context forgets its bindings of the name. */
static void WINAPI filter_glDeleteTextures(GLsizei count, const GLuint *textures)
{
    unsigned int c, unit, idx;
    struct gl_filter *filter;
    GLsizei i;

    AcquireSRWLockShared(&filters_lock);
    for (c = 0; c < FILTER_CONTEXTS; ++c)
    {
        if (!(filter = filters[c]))
            continue;
        for (unit = 0; unit < FILTER_UNITS; ++unit)
        {
            for (idx = 0; idx < FILTER_TEXTURE_TARGETS; ++idx)
            {
                if (!filter->textures[unit][idx])
                    continue;
                for (i = 0; i < count; ++i)
                {
                    if (filter->textures[unit][idx] == textures[i] + 1)
                    {
                        filter->textures[unit][idx] = 0;
                        unit_changed(filter, unit);
                    }
                }
            }
        }
    }
    ReleaseSRWLockShared(&filters_lock);
    gl.glDeleteTextures(count, textures);
}

static void WINAPI filter_glBindSampler(GLuint unit, GLuint sampler)
{
    struct gl_filter *filter = get_filter();

    if (filter && unit < FILTER_UNITS)
    {
        if (filter->samplers[unit] == sampler + 1)
            return;
        filter->samplers[unit] = sampler + 1;
        unit_changed(filter, unit);
    }
    gl.glBindSampler(unit, sampler);
}

static void WINAPI filter_glDeleteSamplers(GLsizei count, const GLuint *samplers)
{
    struct gl_filter *filter;
    unsigned int c, unit;
    GLsizei i;

    AcquireSRWLockShared(&filters_lock);
    for (c = 0; c < FILTER_CONTEXTS; ++c)
    {
        if (!(filter = filters[c]))
            continue;
        for (unit = 0; unit < FILTER_UNITS; ++unit)
        {
            for (i = 0; i < count; ++i)
            {
                if (filter->samplers[unit] == samplers[i] + 1)
                {
                    filter->samplers[unit] = 0;
                    unit_changed(filter, unit);
                }
            }
        }
    }
    ReleaseSRWLockShared(&filters_lock);
    gl.glDeleteSamplers(count, samplers);
}

/* Uniform buffer bindings */

static void WINAPI filter_glBindBufferBase(GLenum target, GLuint index, GLuint buffer)
{
    struct gl_filter *filter = get_filter();

    if (filter && target == GL_UNIFORM_BUFFER && index < FILTER_UBO_BINDINGS)
    {
        if (filter->ubos[index].buffer == buffer + 1 && filter->ubos[index].size == -1)
            return;
        filter->ubos[index].buffer = buffer + 1;
        filter->ubos[index].offset = 0;
        filter->ubos[index].size = -1;
    }
    gl.glBindBufferBase(target, index, buffer);
}

static void WINAPI filter_glBindBufferRange(GLenum target, GLuint index, GLuint buffer,
        GLintptr offset, GLsizeiptr size)
{
    struct gl_filter *filter = get_filter();

    if (filter && target == GL_UNIFORM_BUFFER && index < FILTER_UBO_BINDINGS)
    {
        if (filter->ubos[index].buffer == buffer + 1 && filter->ubos[index].offset == offset
                && filter->ubos[index].size == size)
            return;
        filter->ubos[index].buffer = buffer + 1;
        filter->ubos[index].offset = offset;
        filter->ubos[index].size = size;
    }
    gl.glBindBufferRange(target, index, buffer, offset, size);
}

static void WINAPI filter_glDeleteBuffers(GLsizei count, const GLuint *buffers)
{
    struct gl_filter *filter;
    unsigned int c, index;
    GLsizei i;

    AcquireSRWLockShared(&filters_lock);
    for (c = 0; c < FILTER_CONTEXTS; ++c)
    {
        if (!(filter = filters[c]))
            continue;
        for (index = 0; index < FILTER_UBO_BINDINGS; ++index)
        {
            for (i = 0; i < count; ++i)
            {
                if (filter->ubos[index].buffer == buffers[i] + 1)
                    filter->ubos[index].buffer = 0;
            }
        }
    }
    ReleaseSRWLockShared(&filters_lock);
    gl.glDeleteBuffers(count, buffers);
}

/* Vertex attribute divisors belong to the vertex array object. */

static void WINAPI filter_glVertexAttribDivisor(GLuint index, GLuint divisor)
{
    struct gl_filter *filter = get_filter();

    /* A divisor is kept plus one, 0 meaning not known; ~0u (an instance step rate of 0, all instances
     * reading the first element) has no such value and is always passed on. */
    if (filter && index < FILTER_ATTRIBS)
    {
        if (divisor != ~0u && filter->divisors[index] == divisor + 1)
            return;
        filter->divisors[index] = divisor + 1;
    }
    gl.glVertexAttribDivisor(index, divisor);
}

static void WINAPI filter_glBindVertexArray(GLuint array)
{
    struct gl_filter *filter = get_filter();

    if (filter)
        memset(filter->divisors, 0, sizeof(filter->divisors));
    gl.glBindVertexArray(array);
}

/* Rasterizer, depth and colour write state */

static void WINAPI filter_glFrontFace(GLenum mode)
{
    struct gl_filter *filter = get_filter();

    if (filter)
    {
        if (filter->front_face == mode)
            return;
        filter->front_face = mode;
    }
    gl.glFrontFace(mode);
}

static void WINAPI filter_glCullFace(GLenum mode)
{
    struct gl_filter *filter = get_filter();

    if (filter)
    {
        if (filter->cull_face == mode)
            return;
        filter->cull_face = mode;
    }
    gl.glCullFace(mode);
}

static void WINAPI filter_glDepthFunc(GLenum func)
{
    struct gl_filter *filter = get_filter();

    if (filter)
    {
        if (filter->depth_func == func)
            return;
        filter->depth_func = func;
    }
    gl.glDepthFunc(func);
}

static void WINAPI filter_glDepthMask(GLboolean flag)
{
    struct gl_filter *filter = get_filter();

    if (filter)
    {
        if (filter->depth_mask == 1u + !!flag)
            return;
        filter->depth_mask = 1u + !!flag;
    }
    gl.glDepthMask(flag);
}

static void WINAPI filter_glPolygonMode(GLenum face, GLenum mode)
{
    struct gl_filter *filter = get_filter();

    if (filter)
    {
        if (filter->polygon_mode_face == face && filter->polygon_mode == mode)
            return;
        filter->polygon_mode_face = face;
        filter->polygon_mode = mode;
    }
    gl.glPolygonMode(face, mode);
}

static void WINAPI filter_glColorMask(GLboolean r, GLboolean g, GLboolean b, GLboolean a)
{
    unsigned int mask = 0x10 | !!r | !!g << 1 | !!b << 2 | !!a << 3;
    struct gl_filter *filter = get_filter();

    if (filter)
    {
        if (filter->color_mask == mask)
            return;
        filter->color_mask = mask;
    }
    gl.glColorMask(r, g, b, a);
}

static void WINAPI filter_glColorMaski(GLuint index, GLboolean r, GLboolean g, GLboolean b, GLboolean a)
{
    struct gl_filter *filter = get_filter();

    if (filter)
        filter->color_mask = 0;
    gl.glColorMaski(index, r, g, b, a);
}

/* With the d3d_perf channel on, shader compiles and program links are timed: they are what makes a
 * frame late the first time a game draws something. */

static unsigned int elapsed_us(const LARGE_INTEGER *start)
{
    LARGE_INTEGER now, freq;

    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    return (now.QuadPart - start->QuadPart) * 1000000 / freq.QuadPart;
}

static void WINAPI timed_glCompileShader(GLuint shader)
{
    LARGE_INTEGER start;

    QueryPerformanceCounter(&start);
    gl.glCompileShader(shader);
    TRACE_(d3d_perf)("Compiled shader %u in %u us.\n", shader, elapsed_us(&start));
}

static void WINAPI timed_glLinkProgram(GLuint program)
{
    LARGE_INTEGER start;

    QueryPerformanceCounter(&start);
    gl.glLinkProgram(program);
    TRACE_(d3d_perf)("Linked program %u in %u us.\n", program, elapsed_us(&start));
}

/* Replaces the entries of an adapter's OpenGL function table. A setter is
 * replaced only together with every function that changes its state. */
void wined3d_gl_filter_install(struct wined3d_gl_info *gl_info)
{
    struct wined3d_gl_funcs *ops = &gl_info->gl_ops;

#define SAVE(table, name) do { if (!gl.name) gl.name = (void *)ops->table.p_##name; } while (0)
#define REPLACE(table, name) do { SAVE(table, name); ops->table.p_##name = (void *)filter_##name; } while (0)

    if (TRACE_ON(d3d_perf) && ops->ext.p_glCompileShader && ops->ext.p_glLinkProgram)
    {
        SAVE(ext, glCompileShader);
        SAVE(ext, glLinkProgram);
        ops->ext.p_glCompileShader = (void *)timed_glCompileShader;
        ops->ext.p_glLinkProgram = (void *)timed_glLinkProgram;
    }

    if (!wined3d_settings.gl_state_filter)
        return;

    if (ops->gl.p_glEnable && ops->gl.p_glDisable)
    {
        REPLACE(gl, glEnable);
        REPLACE(gl, glDisable);
        if (ops->ext.p_glEnablei) REPLACE(ext, glEnablei);
        if (ops->ext.p_glDisablei) REPLACE(ext, glDisablei);
    }
    if (ops->ext.p_glActiveTexture && ops->gl.p_glBindTexture && ops->gl.p_glDeleteTextures)
    {
        REPLACE(ext, glActiveTexture);
        REPLACE(gl, glBindTexture);
        REPLACE(gl, glDeleteTextures);
        /* every call acting on the active unit goes through sync_unit() before the unit is lazy */
#define REPLACE_IF(table, name) do { if (ops->table.p_##name) REPLACE(table, name); } while (0)
        REPLACE_IF(gl, glTexParameteri);
        REPLACE_IF(gl, glTexParameterf);
        REPLACE_IF(gl, glTexParameteriv);
        REPLACE_IF(gl, glTexParameterfv);
        REPLACE_IF(gl, glTexImage1D);
        REPLACE_IF(gl, glTexImage2D);
        REPLACE_IF(ext, glTexImage3D);
        REPLACE_IF(gl, glTexSubImage1D);
        REPLACE_IF(gl, glTexSubImage2D);
        REPLACE_IF(ext, glTexSubImage3D);
        REPLACE_IF(ext, glCompressedTexImage1D);
        REPLACE_IF(ext, glCompressedTexImage2D);
        REPLACE_IF(ext, glCompressedTexImage3D);
        REPLACE_IF(ext, glCompressedTexSubImage1D);
        REPLACE_IF(ext, glCompressedTexSubImage2D);
        REPLACE_IF(ext, glCompressedTexSubImage3D);
        REPLACE_IF(gl, glCopyTexImage2D);
        REPLACE_IF(gl, glCopyTexSubImage2D);
        REPLACE_IF(ext, glCopyTexSubImage3D);
        REPLACE_IF(ext, glGenerateMipmap);
        REPLACE_IF(gl, glGetTexImage);
        REPLACE_IF(ext, glGetCompressedTexImage);
        REPLACE_IF(gl, glGetTexLevelParameteriv);
        REPLACE_IF(gl, glGetTexLevelParameterfv);
        REPLACE_IF(gl, glGetTexParameteriv);
        REPLACE_IF(gl, glGetTexParameterfv);
        REPLACE_IF(gl, glGetIntegerv);
        REPLACE_IF(ext, glTexBuffer);
        REPLACE_IF(ext, glTexImage2DMultisample);
        REPLACE_IF(ext, glTexImage3DMultisample);
        REPLACE_IF(ext, glTexStorage2D);
        REPLACE_IF(ext, glTexStorage3D);
#undef REPLACE_IF
        lazy_unit = !gl_info->supported[WINED3D_GL_LEGACY_CONTEXT];
    }
    if (ops->ext.p_glBindSampler && ops->ext.p_glDeleteSamplers)
    {
        REPLACE(ext, glBindSampler);
        REPLACE(ext, glDeleteSamplers);
    }
    if (ops->ext.p_glBindBufferBase && ops->ext.p_glBindBufferRange && ops->ext.p_glDeleteBuffers)
    {
        REPLACE(ext, glBindBufferBase);
        REPLACE(ext, glBindBufferRange);
        REPLACE(ext, glDeleteBuffers);
    }
    if (ops->ext.p_glVertexAttribDivisor && ops->ext.p_glBindVertexArray)
    {
        REPLACE(ext, glVertexAttribDivisor);
        REPLACE(ext, glBindVertexArray);
    }
    if (ops->gl.p_glFrontFace) REPLACE(gl, glFrontFace);
    if (ops->gl.p_glCullFace) REPLACE(gl, glCullFace);
    if (ops->gl.p_glDepthFunc) REPLACE(gl, glDepthFunc);
    if (ops->gl.p_glDepthMask) REPLACE(gl, glDepthMask);
    if (ops->gl.p_glPolygonMode) REPLACE(gl, glPolygonMode);
    if (ops->gl.p_glColorMask)
    {
        REPLACE(gl, glColorMask);
        if (ops->ext.p_glColorMaski) REPLACE(ext, glColorMaski);
    }

#undef REPLACE
#undef SAVE

    TRACE("Installed the OpenGL state filter.\n");
}
