/*
 * WINESKIN: small textures as layers of shared array textures.
 *
 * On macOS 10.9's NVIDIA OpenGL driver the cost of changing a texture between
 * draws grows with the number of distinct texture objects a frame cycles
 * through: two changes per draw cost 0.6 us of CPU time and 0.5 us of GPU
 * time among 16 textures, 1.5 and 4.3 among 1000, 2.9 and 5.2 among 2600
 * (~/WineskinTests/perf/tools/cbbench mode 6). The same 2600 images as layers
 * of a few GL_TEXTURE_2D_ARRAY textures cost 1.0 and 0.3 (arraybench). The
 * Witness binds some 2200 lightmaps a frame, each a texture of its own.
 *
 * A 2D texture of one level that is only ever a shader resource keeps its own
 * OpenGL texture, and gets a copy of its contents in a layer of an array
 * shared by the textures of its internal format and size class (a square of
 * the larger dimension rounded up to a power of two; the fewer arrays, the
 * fewer objects a frame binds): every upload goes to both
 * (wined3d_texture_gl_upload_data()). The copy is valid from the first upload
 * of the whole level until something else writes the texture
 * (wined3d_texture_pool_invalidate()).
 *
 * A pixel or vertex shader of version 4 or later reads the copy where a
 * sample, sample_b or sample_l instruction without texel offset is the only
 * use of a resource/sampler pair (wined3d_shader_sampler_map_entry.not_plain),
 * the view bound is of the whole texture in its format, and the sampler
 * clamps: wined3d_context_gl_find_pool_mask() gives those pairs for the
 * bindings of a draw, which select the shader variant (ps_compile_args.pool_mask,
 * vs_compile_args.pool_mask). In it the pair's sampler is a sampler2DArray,
 * and the coordinates are clamped to the texel centres of the image, scaled to
 * its part of the layer, and completed with the layer (uniforms ps_pool<n> and
 * vs_pool<n>, wined3d_texture_pool_get_params()). Changing the texture a vertex
 * shader reads costs the driver more than changing one a pixel shader reads:
 * The Witness's vertex shaders read a small texture of each object, some 410
 * changes a frame: its harbour runs at 82.8 fps with them reading copies,
 * 72.9 without.
 * A texture that keeps being uploaded whole gives its copy up: each upload
 * waits for the multithreaded OpenGL engine.
 * Reading a copy costs the GPU the clamping and scaling of each sample, and
 * saves the cost of changing textures, which grows with how many distinct
 * textures a frame binds: shaders read copies while a frame's draws bind at
 * least POOL_SAMPLING_ON distinct textures that have one, and stop below
 * POOL_SAMPLING_OFF (wined3d_texture_pool_end_frame()). The Witness binds
 * some 2100 a frame (53 fps reading copies, 20-24 without); Abzu binds 6
 * (59.5 fps not reading them, 58.4 reading them).
 * WINESKIN_NO_TEXTURE_POOL=1 turns this off.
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

#define POOL_MAX_DIMENSION 256
#define POOL_MAX_LAYERS 2048
#define POOL_MAX_UPLOADS 8
/* What an array may take at most, counting four bytes a texel. */
#define POOL_ARRAY_BYTES (64u << 20)

/* An array texture: "layers" layers of width x height texels, of which the
 * ones set in "used" hold a texture's copy. */
struct wined3d_texture_pool_array
{
    struct list entry;
    const struct wined3d_device *device;
    GLint internal;
    unsigned int width, height, layers, used_count;
    GLuint name;
    uint8_t used[POOL_MAX_LAYERS / 8];
};

/* Accessed from the command stream thread only. */
static struct list pool_arrays = LIST_INIT(pool_arrays);

#define POOL_SAMPLING_ON 256
#define POOL_SAMPLING_OFF 128
#define POOL_FRAME_SET_SIZE 4096
/* Whether shaders read copies, and the distinct textures with a copy the
 * current frame's draws have bound (command stream thread only). */
static bool pool_sampling = true;
static const struct wined3d_texture *pool_frame_set[POOL_FRAME_SET_SIZE];
static unsigned int pool_frame_count;
/* Changes whenever a texture's copy becomes valid or stops being so. */
uint32_t wined3d_texture_pool_generation;

/* WINESKIN_POOL_STATS=1: every 100000 pixel and vertex shader sampler bindings of 2D textures, how many read a copy,
 * and why the others with a valid copy don't. */
enum pool_stat
{
    POOL_STAT_POOLED, POOL_STAT_NO_COPY, POOL_STAT_NOT_PLAIN, POOL_STAT_DEFAULT_SAMPLER, POOL_STAT_COMPARISON,
    POOL_STAT_VIEW, POOL_STAT_ADDRESS, POOL_STAT_OTHER, POOL_STAT_COUNT
};
static unsigned int pool_stats[POOL_STAT_COUNT];
static int pool_stats_enabled = -1;

static void pool_stat(enum pool_stat stat)
{
    static const char *const names[] = {"pooled", "no copy", "not plain", "default sampler", "comparison",
            "view", "address mode", "other"};
    static unsigned int total;
    struct wined3d_texture_pool_array *array;
    unsigned int i, arrays = 0, layers = 0;
    char line[256];
    int len = 0;

    ++pool_stats[stat];
    if (++total < 100000)
        return;
    for (i = 0; i < POOL_STAT_COUNT; ++i)
        len += snprintf(line + len, sizeof(line) - len, " %s %u", names[i], pool_stats[i]);
    LIST_FOR_EACH_ENTRY(array, &pool_arrays, struct wined3d_texture_pool_array, entry)
    {
        ++arrays;
        layers += array->used_count;
    }
    MESSAGE("POOLSTATS%s; %u arrays hold %u textures\n", line, arrays, layers);
    memset(pool_stats, 0, sizeof(pool_stats));
    total = 0;
}

static bool pool_enabled(void)
{
    static int enabled = -1;

    if (enabled < 0)
    {
        const char *env = getenv("WINESKIN_NO_TEXTURE_POOL");

        enabled = !env || *env == '0';
    }
    return enabled;
}

static unsigned int pool_size_class(unsigned int size)
{
    unsigned int ret = 4;

    while (ret < size)
        ret <<= 1;
    return ret;
}

static bool pool_texture_eligible(const struct wined3d_texture_gl *texture_gl, const struct wined3d_gl_info *gl_info)
{
    const struct wined3d_texture *texture = &texture_gl->t;
    const struct wined3d_format *format = texture->resource.format;

    return pool_enabled()
            && gl_info->supported[ARB_TEXTURE_STORAGE] && gl_info->supported[EXT_TEXTURE_ARRAY]
            && !gl_info->supported[WINED3D_GL_LEGACY_CONTEXT]
            && texture->resource.type == WINED3D_RTYPE_TEXTURE_2D && texture_gl->target == GL_TEXTURE_2D
            && texture->layer_count == 1 && texture->level_count == 1 && !texture->swapchain
            && texture->resource.bind_flags == WINED3D_BIND_SHADER_RESOURCE
            && (texture->resource.access & WINED3D_RESOURCE_ACCESS_GPU)
            && texture->resource.multisample_type == WINED3D_MULTISAMPLE_NONE
            && texture->resource.width <= POOL_MAX_DIMENSION && texture->resource.height <= POOL_MAX_DIMENSION
            && !wined3d_format_is_typeless(format) && !format->depth_size && !format->stencil_size
            && !(texture->resource.format_attrs & WINED3D_FORMAT_ATTR_HEIGHT_SCALE)
            && is_identity_fixup(format->color_fixup);
}

static bool pool_assign(struct wined3d_texture_gl *texture_gl, struct wined3d_context_gl *context_gl)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct wined3d_texture *texture = &texture_gl->t;
    unsigned int width, height, layers, capacity = 0, i;
    struct wined3d_texture_pool_array *array;
    GLint internal;

    internal = wined3d_gl_get_internal_format(&texture->resource, wined3d_format_gl(texture->resource.format), false);
    width = height = pool_size_class(max(texture->resource.width, texture->resource.height));

    LIST_FOR_EACH_ENTRY(array, &pool_arrays, struct wined3d_texture_pool_array, entry)
    {
        if (array->device != texture->resource.device || array->internal != internal
                || array->width != width || array->height != height)
            continue;
        if (array->used_count < array->layers)
            goto found;
        capacity += array->layers;
    }

    layers = min(max(16, POOL_ARRAY_BYTES / (width * height * 4)), POOL_MAX_LAYERS);
    /* Memory is more limited in a 32-bit process: an array takes its whole size of the address space the driver and
     * the game's textures share, however few of its layers are used. So there a format and size class starts with 16
     * layers, and each further array has three times the layers of those before it. A 64-bit process has the room for
     * arrays as large as they may be, and the fewer arrays a frame binds, the faster it is. */
    if (sizeof(void *) == 4)
        layers = min(layers, max(16, capacity * 3));
    {
        static GLint max_layers;

        /* asked once: a glGet waits for the multithreaded OpenGL engine */
        if (!max_layers)
            gl_info->gl_ops.gl.p_glGetIntegerv(GL_MAX_ARRAY_TEXTURE_LAYERS, &max_layers);
        layers = min(layers, (unsigned int)max(max_layers, 16));
    }
    if (!(array = calloc(1, sizeof(*array))))
        return false;
    array->device = texture->resource.device;
    array->internal = internal;
    array->width = width;
    array->height = height;
    array->layers = layers;
    gl_info->gl_ops.gl.p_glGenTextures(1, &array->name);
    wined3d_context_gl_bind_texture(context_gl, GL_TEXTURE_2D_ARRAY, array->name);
    GL_EXTCALL(glTexStorage3D(GL_TEXTURE_2D_ARRAY, 1, internal, width, height, layers));
    gl_info->gl_ops.gl.p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAX_LEVEL, 0);
    checkGLcall("create texture pool array");
    list_add_head(&pool_arrays, &array->entry);
    TRACE("Created array %u: internal %#x, %ux%u, %u layers.\n", array->name, internal, width, height, layers);

found:
    for (i = 0; i < array->layers; ++i)
    {
        if (!(array->used[i / 8] & (1u << (i % 8))))
            break;
    }
    array->used[i / 8] |= 1u << (i % 8);
    ++array->used_count;
    texture->pool_array = array;
    texture->pool_layer = i;
    texture->pool_valid = 0;
    return true;
}

/* An upload of "width" x "height" texels at (x, y) of the texture's only level is about to be repeated for
 * the texture's copy: binds the array on the active texture unit and returns true and the layer when the copy
 * takes it. "simple" is false for an upload that can't be repeated (converted data, the sRGB texture); the
 * copy is no longer valid then. */
bool wined3d_texture_gl_pool_begin_upload(struct wined3d_texture_gl *texture_gl, struct wined3d_context_gl *context_gl,
        bool simple, unsigned int x, unsigned int y, unsigned int width, unsigned int height, unsigned int *layer)
{
    struct wined3d_texture *texture = &texture_gl->t;
    struct wined3d_texture_pool_array *array;
    bool whole;

    if (!texture->pool_array && (texture->pool_refused || !pool_texture_eligible(texture_gl, context_gl->gl_info)))
    {
        texture->pool_refused = 1;
        return false;
    }
    if (!simple)
    {
        wined3d_texture_pool_invalidate(texture);
        return false;
    }
    whole = !x && !y && width == texture->resource.width && height == texture->resource.height;
    if (whole && texture->pool_valid && ++texture->pool_uploads > POOL_MAX_UPLOADS)
    {
        wined3d_texture_gl_pool_release(texture_gl);
        texture->pool_refused = 1;
        return false;
    }
    if (!texture->pool_array)
    {
        if (!whole || !pool_assign(texture_gl, context_gl))
            return false;
    }
    else if (!whole && !texture->pool_valid)
    {
        return false;
    }
    array = texture->pool_array;
    wined3d_context_gl_bind_texture(context_gl, GL_TEXTURE_2D_ARRAY, array->name);
    *layer = texture->pool_layer;
    if (whole && !texture->pool_valid)
    {
        texture->pool_valid = 1;
        ++wined3d_texture_pool_generation;
    }
    return true;
}

/* Something other than an upload writes the texture. */
void wined3d_texture_pool_invalidate(struct wined3d_texture *texture)
{
    if (!texture->pool_valid)
        return;
    texture->pool_valid = 0;
    ++wined3d_texture_pool_generation;
}

/* The texture's OpenGL texture goes. */
void wined3d_texture_gl_pool_release(struct wined3d_texture_gl *texture_gl)
{
    struct wined3d_texture *texture = &texture_gl->t;
    struct wined3d_texture_pool_array *array;

    if (!(array = texture->pool_array))
        return;
    wined3d_texture_pool_invalidate(texture);
    array->used[texture->pool_layer / 8] &= ~(1u << (texture->pool_layer % 8));
    --array->used_count;
    texture->pool_array = NULL;
}

void wined3d_device_gl_destroy_texture_pool(struct wined3d_device_gl *device_gl, struct wined3d_context_gl *context_gl)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct wined3d_texture_pool_array *array, *next;

    LIST_FOR_EACH_ENTRY_SAFE(array, next, &pool_arrays, struct wined3d_texture_pool_array, entry)
    {
        if (array->device != &device_gl->d)
            continue;
        if (array->used_count)
            WARN("Array %u still holds %u textures.\n", array->name, array->used_count);
        gl_info->gl_ops.gl.p_glDeleteTextures(1, &array->name);
        list_remove(&array->entry);
        free(array);
    }
    checkGLcall("destroy texture pool");
}

/* The texture whose copy sampler map entry "idx" of the "type" stage's shader reads with the state's bindings, or
 * NULL. */
static struct wined3d_texture *pool_entry_texture(const struct wined3d_shader *shader, enum wined3d_shader_type type,
        const struct wined3d_state *state, unsigned int idx, bool stats)
{
    const struct wined3d_shader_sampler_map_entry *entry = &shader->reg_maps.sampler_map.entries[idx];
    const struct wined3d_shader_resource_info *info;
    struct wined3d_shader_resource_view *view;
    const struct wined3d_sampler *sampler;
    struct wined3d_texture *texture;

    if (entry->resource_idx >= ARRAY_SIZE(shader->reg_maps.resource_info)
            || !(view = state->shader_resource_view[type][entry->resource_idx])
            || view->resource->type != WINED3D_RTYPE_TEXTURE_2D)
        return NULL;
    texture = texture_from_resource(view->resource);
    if (!texture->pool_valid)
        return stats ? pool_stat(POOL_STAT_NO_COPY), NULL : NULL;
    if (entry->sampler_idx == WINED3D_SAMPLER_DEFAULT)
        return stats ? pool_stat(POOL_STAT_DEFAULT_SAMPLER), NULL : NULL;
    if (entry->not_plain)
        return stats ? pool_stat(POOL_STAT_NOT_PLAIN), NULL : NULL;
    if (entry->sampler_idx >= MAX_SAMPLER_OBJECTS
            || (shader->reg_maps.sampler_comparison_mode & (1u << entry->sampler_idx)))
        return stats ? pool_stat(POOL_STAT_COMPARISON), NULL : NULL;
    /* The shader computes a minimum or maximum filter from the texture's own texels
     * (wined3d_sampler_emulates_minmax()). */
    if (state->sampler[type][entry->sampler_idx] && wined3d_sampler_emulates_minmax(state->sampler[type][entry->sampler_idx]))
        return stats ? pool_stat(POOL_STAT_OTHER), NULL : NULL;
    info = &shader->reg_maps.resource_info[entry->resource_idx];
    if (info->type != WINED3D_SHADER_RESOURCE_TEXTURE_2D
            || (info->data_type != WINED3D_DATA_FLOAT && info->data_type != WINED3D_DATA_UNORM
            && info->data_type != WINED3D_DATA_SNORM))
        return stats ? pool_stat(POOL_STAT_OTHER), NULL : NULL;
    /* A view with a component mapping other than the identity reads through the texture's swizzle
     * (wined3d_shader_resource_view_gl_apply_view()), which the array's layer doesn't have; one with a
     * minimum level of detail through a sampler of its own (wined3d_shader_resource_view_set_min_lod()). */
    if (view->format != texture->resource.format || wined3d_shader_resource_view_gl(view)->gl_view.name
            || view->desc.u.texture.level_idx || view->desc.u.texture.layer_idx
            || (view->component_mapping_set && (view->component_mapping[0] != 0 || view->component_mapping[1] != 1
            || view->component_mapping[2] != 2 || view->component_mapping[3] != 3))
            || view->min_lod > 0.0f)
        return stats ? pool_stat(POOL_STAT_VIEW), NULL : NULL;
    if (!(sampler = state->sampler[type][entry->sampler_idx])
            || sampler->desc.address_u != WINED3D_TADDRESS_CLAMP || sampler->desc.address_v != WINED3D_TADDRESS_CLAMP
            || sampler->desc.mip_base_level)
        return stats ? pool_stat(POOL_STAT_ADDRESS), NULL : NULL;
    if (stats)
        pool_stat(POOL_STAT_POOLED);
    return texture;
}

/* Counts "texture" among the distinct textures with a copy the frame binds;
 * the count stops growing once the set is full, beyond POOL_SAMPLING_ON. */
static void pool_frame_add(const struct wined3d_texture *texture)
{
    unsigned int i = (unsigned int)(((ULONG_PTR)texture >> 4) * 2654435761u) % POOL_FRAME_SET_SIZE, n;

    for (n = 0; n < POOL_FRAME_SET_SIZE / 2; ++n, i = (i + 1) % POOL_FRAME_SET_SIZE)
    {
        if (pool_frame_set[i] == texture)
            return;
        if (!pool_frame_set[i])
        {
            pool_frame_set[i] = texture;
            ++pool_frame_count;
            return;
        }
    }
}

/* The sampler map entries of the state's pixel or vertex shader ("type") that read a texture's copy, as a mask. */
uint32_t wined3d_context_gl_find_pool_mask(const struct wined3d_context_gl *context_gl,
        const struct wined3d_state *state, enum wined3d_shader_type type)
{
    const struct wined3d_shader *shader = state->shader[type];
    unsigned int i, count;
    uint32_t mask = 0;

    if (!shader || shader->reg_maps.shader_version.major < 4 || !pool_enabled() || list_empty(&pool_arrays))
        return 0;
    if (pool_stats_enabled < 0)
        pool_stats_enabled = !!getenv("WINESKIN_POOL_STATS");
    /* a pixel shader with more samplers than units shares units (wined3d_shader_get_sampler_aliases()) */
    count = shader->reg_maps.sampler_map.count;
    if (count > context_gl->gl_info->limits.samplers[type])
        return 0;
    count = min(count, WINED3D_MAX_POOL_SAMPLERS);
    for (i = 0; i < count; ++i)
    {
        const struct wined3d_texture *texture;

        if ((texture = pool_entry_texture(shader, type, state, i, pool_stats_enabled)))
        {
            pool_frame_add(texture);
            mask |= 1u << i;
        }
    }
    return pool_sampling ? mask : 0;
}

/* The end of a frame: whether the next one's shaders read copies follows how
 * many distinct textures with a copy this one bound. */
void wined3d_texture_pool_end_frame(void)
{
    bool sampling = pool_frame_count >= POOL_SAMPLING_ON || (pool_sampling && pool_frame_count >= POOL_SAMPLING_OFF);

    if (sampling != pool_sampling)
    {
        TRACE("Shaders %s texture copies (%u textures with one bound in a frame).\n",
                sampling ? "read" : "no longer read", pool_frame_count);
        pool_sampling = sampling;
        ++wined3d_texture_pool_generation;
    }
    if (pool_frame_count)
    {
        memset(pool_frame_set, 0, sizeof(pool_frame_set));
        pool_frame_count = 0;
    }
}

/* What the "type" stage's shader variant needs for entry "idx" of its mask: the texture's size and its layer. */
bool wined3d_texture_pool_get_params(const struct wined3d_state *state, enum wined3d_shader_type type,
        unsigned int idx, float *params)
{
    const struct wined3d_shader *shader = state->shader[type];
    const struct wined3d_texture *texture;

    if (!shader || idx >= shader->reg_maps.sampler_map.count
            || !(texture = pool_entry_texture(shader, type, state, idx, false)))
        return false;
    params[0] = texture->resource.width;
    params[1] = texture->resource.height;
    params[2] = texture->pool_layer;
    params[3] = 0.0f;
    return true;
}

/* Binds the copy of the texture that entry "idx" of the "type" stage's mask reads on texture unit "unit". */
void wined3d_context_gl_bind_pool_texture(struct wined3d_context_gl *context_gl, const struct wined3d_state *state,
        enum wined3d_shader_type type, unsigned int idx, unsigned int unit, struct wined3d_sampler_gl *sampler_gl)
{
    const struct wined3d_shader *shader = state->shader[type];
    const struct wined3d_texture_pool_array *array;
    const struct wined3d_texture *texture;

    if (!(texture = pool_entry_texture(shader, type, state, idx, false)))
    {
        ERR("Entry %u reads no texture copy.\n", idx);
        return;
    }
    array = texture->pool_array;
    wined3d_context_gl_active_texture(context_gl, context_gl->gl_info, unit);
    wined3d_context_gl_bind_texture(context_gl, GL_TEXTURE_2D_ARRAY, array->name);
    wined3d_sampler_gl_bind(sampler_gl, unit, NULL, context_gl);
}
