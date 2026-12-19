/*
 * WINESKIN: Direct3D constant buffers as plain uniform arrays.
 *
 * macOS 10.9's NVIDIA OpenGL driver makes a program switch cost far more when
 * the programs read uniform blocks: switching between two of Ori and the Will
 * of the Wisps' programs costs 5.4 microseconds of CPU time and stalls the GPU
 * for 9.7 per draw, against 3.3 and 1.0 when the same programs read their
 * constants from plain uniform arrays (~/WineskinTests/perf/tools/drawcost2.c).
 * The size and number of the blocks, the buffers' usage and binding ranges,
 * and program pipelines make no difference; any block does it.
 *
 * So a shader model 4 or 5 vertex or pixel shader declares its constant
 * buffers as "uniform uvec4 <stage>_cb<n>[size]" while they fit the stage's
 * share of a program's uniform storage (wined3d_shader_cb_is_uniform,
 * cb_uniform_limit), and reads them through
 * uintBitsToFloat(): unsigned uniforms keep every bit, where float ones may
 * lose NaN payloads and denormals, which integer constants are as floats. A
 * constant buffer the shader indexes dynamically is one too where what is left
 * fits the range bound: Direct3D reads such a buffer past its declared size as
 * far as the bound range goes, so its array has the longer of the two lengths,
 * which select the shader variant, and a read past the array gives zero
 * (wined3d_shader_cb_dynamic_lengths()). The Witness reads one buffer of 37 to
 * 40 vectors at a computed index in the pixel shaders of half its program
 * switches: its harbour ran at 82.8 fps with it a block, 87.7 with it an array.
 * Buffers that don't fit stay blocks. A geometry, hull or domain shader with
 * unordered access views declares its constant buffers the same way where the
 * NVIDIA fast path's translator (nvfp_shader.c) may carry its stores and
 * atomics, as the translation reads constant buffers only as uniform arrays;
 * the stages' other shaders keep their blocks.
 *
 * Before each draw, a program loads (glProgramUniform4uiv()) the contents of
 * each such constant buffer that changed since it last loaded it: another
 * buffer, a write to the buffer, another range (wined3d_cb_uniforms_load).
 * The contents come from the buffer object's copy in system memory (struct
 * wined3d_bo's cl_mirror). A buffer object bound as a constant buffer gets one
 * when it is created (wined3d_bo_gl_mirror_create), and every write that
 * reaches it from the CPU keeps it current: updates from system memory
 * (wined3d_cl_update_mirror), maps, whose written ranges are copied from the
 * mapping when it is unmapped, copies from a buffer object whose own copy is
 * current, and the new buffer object that takes a busy one's place on a
 * DISCARD map. Only after a write by the GPU (stream output, unordered access,
 * a copy from a buffer without a current copy) and before the next whole write
 * is the buffer read back. A bound range shorter than the declared array is
 * padded with zeros, as Direct3D reads past the end of a constant buffer.
 * An update of a constant buffer from system memory that keeps the copy current
 * reaches only the copy (wined3d_bo_gl_mirror_write): The Witness updates ~7000
 * constant buffers a frame, and each glBufferSubData() into a buffer that draws
 * still use is work for the driver. The OpenGL buffer is marked stale
 * (struct wined3d_bo_gl's gl_stale) and loaded from the copy, whole, before
 * anything reads it (wined3d_bo_gl_update_stale): a program that reads the
 * constant buffer as a block (wined3d_cb_uniforms_update_blocks), a copy from
 * or into the buffer object on the GPU, a read-back and a map. A write that
 * can't keep the copy current loads a stale OpenGL buffer first.
 *
 * It is on unless HKCU\Software\Wine\Direct3D\ConstantBufferUniforms is
 * "n" (or WINE_D3D_CONFIG has "ConstantBufferUniforms=n").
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

/* Uniform vectors left to the stage's other uniforms (positions fixups,
 * level counts, the immediate constant buffer is counted besides). */
#define CB_UNIFORM_RESERVE 64
/* Of those, the vectors of a graphics shader's view and counter bases for the
 * NVIDIA fast path (glsl_shader.c, nvfp_base[] and nvfp_ctr[]); a shader
 * with more of them reserves the rest besides. */
#define CB_UNIFORM_NVFP_BASES 16
/* Buffer objects up to this size get a copy in system memory to load from;
 * a larger one is read back for each change. */
#define CB_MIRROR_MAX_SIZE (4u << 20)

/* A program whose vertex and fragment shaders' plain uniforms come to more
 * than 512 vectors together runs its vertex processing on the CPU on 10.9
 * (~/WineskinTests/perf/tools/vpfallback.c: a 64-vector fragment shader array
 * with a 448-vector vertex one stays on the GPU, with 480 it does not; each
 * stage alone may use 1024). Each stage takes half. */
#define CB_UNIFORM_STAGE_MAX 256

static unsigned int cb_uniform_limit(const struct wined3d_gl_info *gl_info, enum wined3d_shader_type type)
{
    if (type == WINED3D_SHADER_TYPE_VERTEX)
        return min(gl_info->limits.glsl_vs_float_constants, CB_UNIFORM_STAGE_MAX);
    if (type == WINED3D_SHADER_TYPE_PIXEL)
        return min(gl_info->limits.glsl_ps_float_constants, CB_UNIFORM_STAGE_MAX);
    if (type == WINED3D_SHADER_TYPE_GEOMETRY)
        return min(gl_info->limits.glsl_gs_float_constants, CB_UNIFORM_STAGE_MAX);
    if (type == WINED3D_SHADER_TYPE_HULL)
        return min(gl_info->limits.glsl_hs_float_constants, CB_UNIFORM_STAGE_MAX);
    if (type == WINED3D_SHADER_TYPE_DOMAIN)
        return min(gl_info->limits.glsl_ds_float_constants, CB_UNIFORM_STAGE_MAX);
    return 0;
}

/* The uniform vectors of a shader's stage that its constant buffers may take, 0 when none are uniform arrays. */
static unsigned int cb_uniform_budget(const struct wined3d_gl_info *gl_info, const struct wined3d_shader_reg_maps *reg_maps)
{
    unsigned int limit, reserve;

    if (!wined3d_settings.cb_uniforms || reg_maps->shader_version.major < 4
            || !gl_info->gl_ops.ext.p_glProgramUniform4uiv)
        return 0;
    if ((reg_maps->shader_version.type == WINED3D_SHADER_TYPE_GEOMETRY
            || reg_maps->shader_version.type == WINED3D_SHADER_TYPE_HULL
            || reg_maps->shader_version.type == WINED3D_SHADER_TYPE_DOMAIN)
            && (!reg_maps->uav_mask || !gl_info->nv_fastpath || !wined3d_glsl_nvfp_translate_enabled()))
        return 0;
    limit = cb_uniform_limit(gl_info, reg_maps->shader_version.type);
    reserve = CB_UNIFORM_RESERVE + (reg_maps->icb ? reg_maps->icb->vec4_count : 0) + reg_maps->sum_constant_count;
    if (gl_info->nv_fastpath && reg_maps->shader_version.type != WINED3D_SHADER_TYPE_COMPUTE)
    {
        unsigned int bases = wined3d_bit_span64(reg_maps->uav_mask) + wined3d_bit_span64(reg_maps->uav_counter_mask);

        if (bases > CB_UNIFORM_NVFP_BASES)
            reserve += bases - CB_UNIFORM_NVFP_BASES;
    }
    return limit > reserve ? limit - reserve : 0;
}

/* Whether constant buffer "idx" of a shader is a uniform array: buffers the
 * shader doesn't index dynamically are taken in order while their declared
 * sizes fit what is left of the stage's uniform vectors. */
bool wined3d_shader_cb_is_uniform(const struct wined3d_gl_info *gl_info,
        const struct wined3d_shader_reg_maps *reg_maps, unsigned int idx)
{
    unsigned int budget, i;

    if (idx >= WINED3D_MAX_CBS || !reg_maps->cb_sizes[idx] || (reg_maps->cb_dynamic_map & (1u << idx))
            || !(budget = cb_uniform_budget(gl_info, reg_maps)))
        return false;
    for (i = 0; i <= idx; ++i)
    {
        if (!reg_maps->cb_sizes[i] || (reg_maps->cb_dynamic_map & (1u << i)))
            continue;
        if (reg_maps->cb_sizes[i] > budget)
        {
            if (i == idx)
                return false;
            continue;
        }
        if (i == idx)
            return true;
        budget -= reg_maps->cb_sizes[i];
    }
    return false;
}

/* The lengths, by slot, of the uniform arrays that the dynamically indexed constant buffers of a vertex or pixel
 * shader ("type") are read from with the state's bindings: what is left of the stage's uniform vectors after the
 * buffers wined3d_shader_cb_is_uniform() takes goes to them in order, each the longer of its declared size and
 * the range bound, as Direct3D reads such a buffer past its declared size as far as the bound range goes (games
 * rely on it: Dark Souls 3, Sekiro, Dishonored 2). A buffer that doesn't fit gets 0 and stays a block. The
 * lengths select the shader variant (ps_compile_args.cb_dynamic, vs_compile_args.cb_dynamic). */
void wined3d_shader_cb_dynamic_lengths(const struct wined3d_gl_info *gl_info, const struct wined3d_shader *shader,
        const struct wined3d_state *state, enum wined3d_shader_type type, uint16_t *lengths)
{
    const struct wined3d_shader_reg_maps *reg_maps;
    unsigned int budget, i;
    uint32_t map;

    memset(lengths, 0, (WINED3D_MAX_CBS + 1) * sizeof(*lengths));
    if (!shader || (type != WINED3D_SHADER_TYPE_VERTEX && type != WINED3D_SHADER_TYPE_PIXEL))
        return;
    reg_maps = &shader->reg_maps;
    if (!(map = reg_maps->cb_dynamic_map & ((1u << WINED3D_MAX_CBS) - 1))
            || !(budget = cb_uniform_budget(gl_info, reg_maps)))
        return;
    /* what wined3d_shader_cb_is_uniform() takes */
    for (i = 0; i < WINED3D_MAX_CBS; ++i)
    {
        if (reg_maps->cb_sizes[i] && !(reg_maps->cb_dynamic_map & (1u << i)) && reg_maps->cb_sizes[i] <= budget)
            budget -= reg_maps->cb_sizes[i];
    }
    while (map)
    {
        const struct wined3d_constant_buffer_state *cb;
        unsigned int length, bound = 0;

        i = wined3d_bit_scan(&map);
        if (!(length = reg_maps->cb_sizes[i]))
            continue;
        cb = &state->cb[type][i];
        if (cb->buffer && cb->offset < cb->buffer->resource.size)
            bound = (min(cb->size, cb->buffer->resource.size - cb->offset) + 15) / 16;
        length = max(length, bound);
        if (length > budget)
            continue;
        lengths[i] = length;
        budget -= length;
    }
}

/* Find the uniform arrays of a linked program's shaders, "shaders" by shader
 * type (WINED3D_SHADER_TYPE_GRAPHICS_COUNT of them), "dynamic" the lengths of
 * the variants' arrays of dynamically indexed buffers by shader type (or NULL). */
void wined3d_cb_uniforms_init(struct wined3d_cb_uniforms *u, const struct wined3d_gl_info *gl_info,
        GLuint program, const struct wined3d_shader * const *shaders, const uint16_t (*dynamic)[WINED3D_MAX_CBS + 1])
{
    static const char *const prefixes[WINED3D_SHADER_TYPE_GRAPHICS_COUNT] =
    {
        [WINED3D_SHADER_TYPE_PIXEL] = "ps",
        [WINED3D_SHADER_TYPE_VERTEX] = "vs",
        [WINED3D_SHADER_TYPE_GEOMETRY] = "gs",
        [WINED3D_SHADER_TYPE_HULL] = "hs",
        [WINED3D_SHADER_TYPE_DOMAIN] = "ds",
    };
    struct wined3d_cb_uniform list[WINED3D_SHADER_TYPE_GRAPHICS_COUNT * WINED3D_MAX_CBS];
    unsigned int s, i, count = 0;
    char name[16];
    GLint location;

    u->count = 0;
    u->uniforms = NULL;
    for (s = 0; s < WINED3D_SHADER_TYPE_GRAPHICS_COUNT; ++s)
    {
        const struct wined3d_shader_reg_maps *reg_maps;

        if (!shaders[s])
            continue;
        reg_maps = &shaders[s]->reg_maps;
        for (i = 0; i < WINED3D_MAX_CBS; ++i)
        {
            unsigned int length = wined3d_shader_cb_is_uniform(gl_info, reg_maps, i) ? reg_maps->cb_sizes[i]
                    : dynamic ? dynamic[s][i] : 0;

            if (!length)
                continue;
            snprintf(name, sizeof(name), "%s_cb%u", prefixes[s], i);
            if ((location = GL_EXTCALL(glGetUniformLocation(program, name))) == -1)
                continue;
            memset(&list[count], 0, sizeof(list[count]));
            list[count].location = location;
            list[count].shader_type = s;
            list[count].idx = i;
            list[count].count = length;
            ++count;
        }
    }
    checkGLcall("constant buffer uniform locations");
    if (count && (u->uniforms = malloc(count * sizeof(*u->uniforms))))
    {
        memcpy(u->uniforms, list, count * sizeof(*u->uniforms));
        u->count = count;
    }
}

void wined3d_cb_uniforms_cleanup(struct wined3d_cb_uniforms *u)
{
    unsigned int i;

    for (i = 0; i < u->count; ++i)
        free(u->uniforms[i].values);
    free(u->uniforms);
    u->uniforms = NULL;
    u->count = 0;
}

/* The current contents of a buffer object in system memory. */
static const BYTE *cb_bo_contents(struct wined3d_context_gl *context_gl, struct wined3d_bo_gl *bo_gl)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct wined3d_bo *bo = &bo_gl->b;
    static unsigned int once;

    if (!bo->cl_mirror && (bo_gl->size > CB_MIRROR_MAX_SIZE || !(bo->cl_mirror = malloc(bo_gl->size))))
        return NULL;
    if (bo->cl_mirror_serial == bo->cl_serial)
        return bo->cl_mirror;

    if (!once++)
        FIXME_(d3d_perf)("Reading constant buffer contents back from the GPU.\n");
    else
        WARN_(d3d_perf)("Reading buffer object %u back (%u bytes).\n", bo_gl->id, (unsigned int)bo_gl->size);
    wined3d_context_gl_bind_bo(context_gl, bo_gl->binding, bo_gl->id);
    GL_EXTCALL(glGetBufferSubData(bo_gl->binding, bo->buffer_offset, bo_gl->size, bo->cl_mirror));
    checkGLcall("constant buffer read back");
    bo->cl_mirror_serial = bo->cl_serial;
    return bo->cl_mirror;
}

/* Loads "count" vectors into the uniform array, unless the program holds those values already: a buffer
 * written again with the same contents, or the same contents at another offset (Direct3D 12 programs put
 * each draw's constants in a new part of an upload buffer). The NVIDIA driver of OS X 10.9 spends as long
 * on the same values as on new ones (~1 us at the next draw, perf/tools/drawcost modes 41-46). Returns
 * whether it loaded them: a draw that loads nothing counts towards shader_glsl_count_program_draw(). The
 * copy starts as zeroes, as a program's uniforms do. */
static bool cb_uniform_upload(const struct wined3d_gl_info *gl_info, struct wined3d_cb_uniform *uniform,
        GLuint program, const void *data, unsigned int count)
{
    size_t size = count * sizeof(struct wined3d_vec4);

    if (uniform->values && !memcmp(uniform->values, data, size))
        return false;
    GL_EXTCALL(glProgramUniform4uiv(program, uniform->location, count, data));
    if (uniform->values || (uniform->values = calloc(uniform->count, sizeof(struct wined3d_vec4))))
        memcpy(uniform->values, data, size);
    return true;
}

/* Load the constant buffers bound for a draw into the uniform arrays of
 * "program" that hold other contents. Returns whether any were loaded. */
bool wined3d_cb_uniforms_load(struct wined3d_cb_uniforms *u, struct wined3d_context_gl *context_gl,
        GLuint program, const struct wined3d_state *state)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    static struct wined3d_vec4 padded[1024];
    struct wined3d_cb_uniform *uniform;
    struct wined3d_bo_gl *bo_gl;
    struct wined3d_buffer *buffer;
    unsigned int i, offset, size;
    bool loaded = false;
    const BYTE *data;

    for (i = 0; i < u->count; ++i)
    {
        const struct wined3d_constant_buffer_state *cb;

        uniform = &u->uniforms[i];
        cb = &state->cb[uniform->shader_type][uniform->idx];
        if (!(buffer = cb->buffer) || !buffer->buffer_object || cb->offset >= buffer->resource.size)
        {
            if (uniform->loaded && !uniform->bo)
                continue;
            memset(padded, 0, min(uniform->count, ARRAY_SIZE(padded)) * sizeof(*padded));
            if (cb_uniform_upload(gl_info, uniform, program, padded, min(uniform->count, ARRAY_SIZE(padded))))
                loaded = true;
            uniform->bo = NULL;
            uniform->loaded = true;
            continue;
        }

        bo_gl = wined3d_bo_gl(buffer->buffer_object);
        offset = cb->offset;
        size = min(cb->size, buffer->resource.size - offset);
        if (uniform->loaded && uniform->bo == &bo_gl->b && uniform->cl_serial == bo_gl->b.cl_serial
                && uniform->content_serial == bo_gl->b.content_serial && uniform->mirror_serial == bo_gl->b.cl_mirror_serial
                && uniform->offset == offset && uniform->size == size)
            continue;

        if (!(data = cb_bo_contents(context_gl, bo_gl)))
        {
            static unsigned int once;

            if (!once++)
                FIXME("Buffer object of %u bytes is too large to load into uniforms.\n", (unsigned int)bo_gl->size);
            continue;
        }
        data += offset;

        if (size >= uniform->count * sizeof(struct wined3d_vec4))
        {
            if (cb_uniform_upload(gl_info, uniform, program, data, uniform->count))
                loaded = true;
        }
        else
        {
            unsigned int count = min(uniform->count, ARRAY_SIZE(padded));

            memcpy(padded, data, min(size, count * sizeof(*padded)));
            memset((BYTE *)padded + size, 0, count * sizeof(*padded) - min(size, count * sizeof(*padded)));
            if (cb_uniform_upload(gl_info, uniform, program, padded, count))
                loaded = true;
        }

        uniform->bo = &bo_gl->b;
        uniform->cl_serial = bo_gl->b.cl_serial;
        uniform->content_serial = bo_gl->b.content_serial;
        uniform->mirror_serial = bo_gl->b.cl_mirror_serial;
        uniform->offset = offset;
        uniform->size = size;
        uniform->loaded = true;
    }
    checkGLcall("load constant buffer uniforms");
    return loaded;
}

/* A new buffer object: one for a constant buffer gets a copy of its contents in
 * system memory, current from the first write of the whole of it on. */
void wined3d_bo_gl_mirror_create(struct wined3d_bo_gl *bo_gl)
{
    if (wined3d_settings.cb_uniforms && bo_gl->binding == GL_UNIFORM_BUFFER && bo_gl->size <= CB_MIRROR_MAX_SIZE)
        bo_gl->b.cl_mirror = malloc(bo_gl->size);
}

/* While a buffer object is mapped for writing, a copy that was current before
 * the map has the complement of the new cl_serial as its serial: it is current
 * again once the written ranges are copied at the unmap. Until then readers
 * take it as stale. */
void wined3d_bo_mirror_map(struct wined3d_bo *bo, uint32_t old_serial)
{
    if (bo->cl_mirror && old_serial && bo->cl_mirror_serial == old_serial)
        bo->cl_mirror_serial = ~bo->cl_serial;
}

/* The ranges of a map that reach the buffer object at its unmap reach the copy too. */
void wined3d_bo_gl_mirror_unmap(struct wined3d_bo_gl *bo_gl, const struct wined3d_bo_address *data,
        unsigned int range_count, const struct wined3d_range *ranges)
{
    struct wined3d_bo *bo = &bo_gl->b;
    size_t offset = (uintptr_t)data->addr;
    const BYTE *src;
    unsigned int i;
    bool whole;

    if (!bo->cl_mirror || !bo->map_ptr || !range_count || offset > bo_gl->size)
        return;
    whole = range_count == 1 && !offset && !ranges[0].offset && ranges[0].size >= bo_gl->size;
    if (!whole && bo->cl_mirror_serial != ~bo->cl_serial)
        return;
    src = (const BYTE *)bo->map_ptr + bo->buffer_offset + offset;
    for (i = 0; i < range_count; ++i)
    {
        if (ranges[i].offset > bo_gl->size - offset || ranges[i].size > bo_gl->size - offset - ranges[i].offset)
        {
            bo->cl_mirror_serial = 0;
            return;
        }
        memcpy((BYTE *)bo->cl_mirror + offset + ranges[i].offset, src + ranges[i].offset, ranges[i].size);
    }
    bo->cl_mirror_serial = bo->cl_serial;
}

/* An update of "bo_gl" from system memory: when it keeps the copy current, only the copy takes it and
 * the OpenGL buffer is stale, and this returns true. Otherwise the OpenGL buffer is loaded if it was
 * stale, and the caller writes it. "old_serial" is cl_serial before the write. */
bool wined3d_bo_gl_mirror_write(struct wined3d_bo_gl *bo_gl, uint32_t old_serial, size_t offset, const void *data,
        unsigned int range_count, const struct wined3d_range *ranges)
{
    struct wined3d_bo *bo = &bo_gl->b;
    unsigned int i;
    bool whole;

    if (!bo->cl_mirror || bo_gl->binding != GL_UNIFORM_BUFFER || offset > bo_gl->size || !range_count)
        return false;
    whole = range_count == 1 && !offset && !ranges[0].offset && ranges[0].size >= bo_gl->size;
    if (!whole && (!old_serial || bo->cl_mirror_serial != old_serial))
        return false;
    for (i = 0; i < range_count; ++i)
    {
        if (ranges[i].offset > bo_gl->size - offset || ranges[i].size > bo_gl->size - offset - ranges[i].offset)
            return false;
    }
    if (whole)
        memcpy(bo->cl_mirror, data, bo_gl->size);
    else
        for (i = 0; i < range_count; ++i)
            memcpy((BYTE *)bo->cl_mirror + offset + ranges[i].offset, (const BYTE *)data + ranges[i].offset,
                    ranges[i].size);
    bo->cl_mirror_serial = bo->cl_serial;
    bo_gl->gl_stale = true;
    return true;
}

/* Loads a stale OpenGL buffer from the copy, which is current while the buffer is stale.
 *
 * The whole buffer is replaced. A buffer larger than one constant buffer binding (Direct3D 11.1
 * binds ranges of it) that has an OpenGL buffer of its own and isn't mapped gets new storage with
 * glBufferData() instead of being written over with glBufferSubData(): written over, Heavy Rain's
 * 1 MB constant buffer makes macOS 10.9's NVIDIA driver fault the GPU at the next submission
 * ("Graphics Engine Error"). Smaller buffers are written over, which costs less than new storage
 * (Sable). OpenCL memory objects follow new storage (see get_gl_entry() in cl.c). */
void wined3d_bo_gl_update_stale(struct wined3d_context_gl *context_gl, struct wined3d_bo_gl *bo_gl)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;

    if (!bo_gl->gl_stale)
        return;
    bo_gl->gl_stale = false;
    wined3d_context_gl_bind_bo(context_gl, bo_gl->binding, bo_gl->id);
    if (bo_gl->size > WINED3D_MAX_CONSTANT_BUFFER_SIZE * sizeof(struct wined3d_vec4)
            && !bo_gl->memory && !bo_gl->b.buffer_offset && !bo_gl->b.map_ptr)
    {
        GL_EXTCALL(glBufferData(bo_gl->binding, bo_gl->size, bo_gl->b.cl_mirror, bo_gl->usage));
        bo_gl->nvfp_resident = false; /* WINESKIN: new storage, see wined3d_bo_gl.nvfp_resident */
    }
    else
        wined3d_context_gl_buffer_sub_data(context_gl, bo_gl->binding, bo_gl->b.buffer_offset, bo_gl->size, bo_gl->b.cl_mirror);
    checkGLcall("stale constant buffer load");
    wined3d_context_gl_reference_bo(context_gl, bo_gl);
}

/* Before a draw: the constant buffers bound for the stages that read them as blocks, all but the
 * uniform arrays of the program "u" belongs to. */
void wined3d_cb_uniforms_update_blocks(const struct wined3d_cb_uniforms *u, struct wined3d_context_gl *context_gl,
        const struct wined3d_state *state)
{
    const struct wined3d_constant_buffer_state *cb;
    struct wined3d_bo_gl *bo_gl;
    unsigned int type, i, j;

    for (type = 0; type < WINED3D_SHADER_TYPE_GRAPHICS_COUNT; ++type)
    {
        if (!state->shader[type])
            continue;
        for (i = 0; i < MAX_CONSTANT_BUFFERS; ++i)
        {
            cb = &state->cb[type][i];
            if (!cb->buffer || !cb->buffer->buffer_object)
                continue;
            bo_gl = wined3d_bo_gl(cb->buffer->buffer_object);
            if (!bo_gl->gl_stale)
                continue;
            for (j = 0; u && j < u->count; ++j)
            {
                if (u->uniforms[j].shader_type == type && u->uniforms[j].idx == i)
                    break;
            }
            if (!u || j == u->count)
                wined3d_bo_gl_update_stale(context_gl, bo_gl);
        }
    }
}

/* "dst", a new buffer object, takes the place of "src" on a DISCARD map: with
 * its copy, the copy's serials and the contents' serial. */
void wined3d_bo_mirror_move(struct wined3d_bo *dst, struct wined3d_bo *src)
{
    if (wined3d_bo_gl(src)->gl_stale)
        ERR("A stale buffer object is replaced.\n");
    free(dst->cl_mirror);
    dst->cl_mirror = src->cl_mirror;
    src->cl_mirror = NULL;
    dst->cl_serial = src->cl_serial;
    dst->cl_mirror_serial = src->cl_mirror_serial;
    dst->content_serial = src->content_serial;
}

/* A copy on the GPU between buffer objects: their copies follow while the
 * source's is current and the destination's was current before (its serial is
 * now a new one) or the copy writes the whole of it. */
void wined3d_bo_gl_mirror_copy(struct wined3d_bo_gl *dst, uint32_t old_serial, size_t dst_offset,
        const struct wined3d_bo_gl *src, size_t src_offset, unsigned int range_count, const struct wined3d_range *ranges)
{
    unsigned int i;
    bool whole;

    if (!dst->b.cl_mirror)
        return;
    if (!src->b.cl_mirror || src->b.cl_mirror_serial != src->b.cl_serial || src == dst)
        return;
    whole = range_count == 1 && !dst_offset && !ranges[0].offset && ranges[0].size >= dst->size;
    if (!whole && (!old_serial || dst->b.cl_mirror_serial != old_serial))
        return;
    if (dst_offset > dst->size || src_offset > src->size)
        return;
    for (i = 0; i < range_count; ++i)
    {
        if (ranges[i].offset > dst->size - dst_offset || ranges[i].size > dst->size - dst_offset - ranges[i].offset
                || ranges[i].offset > src->size - src_offset
                || ranges[i].size > src->size - src_offset - ranges[i].offset)
            return;
    }
    for (i = 0; i < range_count; ++i)
        memcpy((BYTE *)dst->b.cl_mirror + dst_offset + ranges[i].offset,
                (const BYTE *)src->b.cl_mirror + src_offset + ranges[i].offset, ranges[i].size);
    dst->b.cl_mirror_serial = dst->b.cl_serial;
}
