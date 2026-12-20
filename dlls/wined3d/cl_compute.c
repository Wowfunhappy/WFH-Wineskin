/*
 * WINESKIN: compute shader dispatches on OpenCL (macOS).
 *
 * macOS's OpenGL 4.1 has no compute shaders. Where the OpenGL implementation
 * lacks ARB_compute_shader, a dispatch runs the compute shader as an OpenCL
 * kernel (glsl_cl.h translates it) on the OpenCL context that shares the
 * OpenGL context's objects (cl.c, the Unix side). This file loads the bound
 * resources into their OpenGL locations, describes each kernel argument for
 * the Unix side, and runs the dispatch.
 *
 * HKCU\Software\Wine\Direct3D\OpenCLCompute = "n" (or WINE_D3D_CONFIG
 * "OpenCLCompute=n") turns it off; dispatches then do nothing.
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

WINE_DEFAULT_DEBUG_CHANNEL(d3d_cl);
WINE_DECLARE_DEBUG_CHANNEL(d3d);
WINE_DECLARE_DEBUG_CHANNEL(winediag);

static LONG cl_state; /* 0: not initialised, 1: available, -1: unavailable */
static struct wined3d_cl_init_params cl_caps;
static bool cl_used;

/* The formats OpenCL may make images of, as cl.c tries them
 * (test_shareable_formats): those a kernel reads and writes in place. A level
 * of any other format, or of one of these the driver doesn't share, reaches
 * kernels through a shadow of one of the last five. */
static const struct wined3d_cl_format cl_share_formats[] =
{
    {GL_R8, GL_RED, GL_UNSIGNED_BYTE}, {GL_RG8, GL_RG, GL_UNSIGNED_BYTE},
    {GL_RGB8, GL_RGB, GL_UNSIGNED_BYTE}, {GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE},
    {GL_R16, GL_RED, GL_UNSIGNED_SHORT}, {GL_RG16, GL_RG, GL_UNSIGNED_SHORT}, {GL_RGBA16, GL_RGBA, GL_UNSIGNED_SHORT},
    {GL_R16F, GL_RED, GL_HALF_FLOAT}, {GL_RG16F, GL_RG, GL_HALF_FLOAT}, {GL_RGB16F, GL_RGB, GL_HALF_FLOAT},
    {GL_RG32F, GL_RG, GL_FLOAT}, {GL_RGB32F, GL_RGB, GL_FLOAT},
    {GL_R8UI, GL_RED_INTEGER, GL_UNSIGNED_BYTE}, {GL_RG8UI, GL_RG_INTEGER, GL_UNSIGNED_BYTE},
    {GL_RGBA8UI, GL_RGBA_INTEGER, GL_UNSIGNED_BYTE}, {GL_R8I, GL_RED_INTEGER, GL_BYTE},
    {GL_RG8I, GL_RG_INTEGER, GL_BYTE}, {GL_RGBA8I, GL_RGBA_INTEGER, GL_BYTE},
    {GL_R16UI, GL_RED_INTEGER, GL_UNSIGNED_SHORT}, {GL_RG16UI, GL_RG_INTEGER, GL_UNSIGNED_SHORT},
    {GL_RGBA16UI, GL_RGBA_INTEGER, GL_UNSIGNED_SHORT}, {GL_R16I, GL_RED_INTEGER, GL_SHORT},
    {GL_RG16I, GL_RG_INTEGER, GL_SHORT}, {GL_RGBA16I, GL_RGBA_INTEGER, GL_SHORT},
    {GL_R32UI, GL_RED_INTEGER, GL_UNSIGNED_INT}, {GL_RG32UI, GL_RG_INTEGER, GL_UNSIGNED_INT},
    {GL_R32I, GL_RED_INTEGER, GL_INT}, {GL_RG32I, GL_RG_INTEGER, GL_INT},
    {GL_DEPTH_COMPONENT16, GL_DEPTH_COMPONENT, GL_UNSIGNED_SHORT, 1},
    {GL_DEPTH_COMPONENT32F, GL_DEPTH_COMPONENT, GL_FLOAT, 1},
    {GL_DEPTH24_STENCIL8, GL_DEPTH_STENCIL, GL_UNSIGNED_INT_24_8, 1},
    {GL_DEPTH32F_STENCIL8, GL_DEPTH_STENCIL, GL_FLOAT_32_UNSIGNED_INT_24_8_REV, 1},
    /* The shadows' formats (cl_get_shadow). */
    {GL_R32F, GL_RED, GL_FLOAT}, {GL_RGBA16F, GL_RGBA, GL_HALF_FLOAT}, {GL_RGBA32F, GL_RGBA, GL_FLOAT},
    {GL_RGBA32UI, GL_RGBA_INTEGER, GL_UNSIGNED_INT}, {GL_RGBA32I, GL_RGBA_INTEGER, GL_INT},
};
#define CL_SHADOW_FORMATS 5
C_ASSERT(ARRAY_SIZE(cl_share_formats) <= WINED3D_CL_MAX_FORMATS);

bool wined3d_cl_available(struct wined3d_context_gl *context_gl)
{
    UINT64 shadow_mask;
    NTSTATUS status;

    if (cl_state)
        return cl_state > 0;

    if (!wined3d_settings.opencl_compute)
    {
        TRACE("OpenCL compute is disabled.\n");
        cl_state = -1;
        return false;
    }

    cl_caps.format_count = ARRAY_SIZE(cl_share_formats);
    memcpy(cl_caps.formats, cl_share_formats, sizeof(cl_share_formats));
    if ((status = __wine_init_unix_call()) || (status = WINE_UNIX_CALL(unix_cl_init, &cl_caps)))
    {
        ERR_(winediag)("Compute shaders need OpenCL with OpenGL sharing (status %#lx); dispatches do nothing.\n",
                status);
        cl_state = -1;
        return false;
    }
    shadow_mask = (((UINT64)1 << CL_SHADOW_FORMATS) - 1) << (ARRAY_SIZE(cl_share_formats) - CL_SHADOW_FORMATS);
    if ((cl_caps.shareable & shadow_mask) != shadow_mask)
    {
        ERR_(winediag)("OpenCL shares too few OpenGL formats (%#llx); compute shader dispatches do nothing.\n",
                (unsigned long long)cl_caps.shareable);
        cl_state = -1;
        return false;
    }
    TRACE("OpenCL compute: work group size %u, local memory %u, caps %#x, shareable formats %#llx.\n",
            cl_caps.max_work_group_size, cl_caps.local_mem_size, cl_caps.caps, (unsigned long long)cl_caps.shareable);
    cl_state = 1;
    return true;
}

/* WINESKIN: install the NVIDIA pixel-shader unordered-access-view fast path
 * once and report whether it works (nv_fastpath.c). Off for a non-NVIDIA or
 * pre-Fermi GPU, or when WINESKIN_NO_NV_FASTPATH is set. */
bool wined3d_nv_fastpath_available(void)
{
    static LONG state; /* 0 unknown, 1 available, -1 unavailable */
    struct wined3d_nv_fastpath_init_params params = {0};

    if (state)
        return state > 0;
    if (__wine_init_unix_call() || WINE_UNIX_CALL(unix_nv_fastpath_init, &params) || !params.enabled)
    {
        state = -1;
        return false;
    }
    state = 1;
    TRACE("NVIDIA pixel-shader UAV fast path available.\n");
    return true;
}

/* WINESKIN: the GPU address and size of the OpenGL buffer the caller has bound
 * to GL_COPY_READ_BUFFER (nv_fastpath.c). */
bool wined3d_nv_fastpath_buffer_va(UINT64 *va, UINT64 *size)
{
    struct wined3d_nv_fastpath_va_params params = {0};

    if (WINE_UNIX_CALL(unix_nv_fastpath_buffer_va, &params) || !params.ok)
        return false;
    *va = params.va;
    *size = params.size;
    return true;
}

/* WINESKIN: registers a translated NV_gpu_program5 body for the assembler hook
 * to substitute for the driver's program of the same id, or with body NULL
 * removes it (nv_fastpath.c). Returns false when the body is not registered. */
bool wined3d_nv_fastpath_register_program(unsigned int id, const char *body)
{
    struct wined3d_nv_fastpath_register_params params = {0};

    params.id = id;
    params.body = (UINT64)(ULONG_PTR)body;
    return !WINE_UNIX_CALL(unix_nv_fastpath_register_program, &params) && params.ok;
}

/* WINESKIN: whether the assembler hook used the body registered for id the
 * last time the driver assembled its program: 1 it did, -1 the driver's own
 * program runs, 0 not known yet (nv_fastpath.c). */
int wined3d_nv_fastpath_program_state(unsigned int id)
{
    struct wined3d_nv_fastpath_state_params params = {0};

    params.id = id;
    if (WINE_UNIX_CALL(unix_nv_fastpath_program_state, &params))
        return 0;
    return params.state;
}

/* The WINED3D_CL_CAP_* of the device; 0 before wined3d_cl_available() has
 * found OpenCL. */
uint32_t wined3d_cl_get_caps(void)
{
    return cl_state > 0 ? cl_caps.caps : 0;
}

/* WINESKIN: the write-only image arguments a kernel can take
 * (CL_DEVICE_MAX_WRITE_IMAGE_ARGS); 0 before wined3d_cl_available() has found
 * OpenCL. */
unsigned int wined3d_cl_get_max_write_images(void)
{
    return cl_state > 0 ? cl_caps.max_write_images : 0;
}

/* The group the names of the current context's OpenGL objects belong to: its
 * device. See struct wined3d_cl_register_params. */
static uint64_t cl_current_group(void)
{
    const struct wined3d_context_gl *context_gl = wined3d_context_gl_get_current();

    return context_gl ? (ULONG_PTR)context_gl->c.device : 0;
}

#include "cl_precompile.h"

/* The hitch log's line for a kernel build (hitch_log.c). */
static void cl_hitch_kernel(LONGLONG start, const char *source, const struct wined3d_cl_build_params *params)
{
    size_t size = strlen(source);
    char how[256];
    int len;

    switch (params->ahead)
    {
        case WINED3D_CL_AHEAD_RECORDED:
            len = snprintf(how, sizeof(how), "made from the record's binary");
            break;
        case WINED3D_CL_AHEAD_BUILT:
            len = snprintf(how, sizeof(how), "built ahead in %.1f ms", params->ahead_us / 1000.0);
            break;
        case WINED3D_CL_AHEAD_WAITED:
            if (params->ahead_us)
                len = snprintf(how, sizeof(how), "waited for while built ahead in %.1f ms", params->ahead_us / 1000.0);
            else
                len = snprintf(how, sizeof(how), "waited for while built ahead, then built at once");
            break;
        case WINED3D_CL_AHEAD_FAILED:
            len = snprintf(how, sizeof(how), "built at once: its build ahead failed in %.1f ms",
                    params->ahead_us / 1000.0);
            break;
        case WINED3D_CL_AHEAD_FIRST:
            len = snprintf(how, sizeof(how), "built at once before it was built ahead");
            break;
        default:
            len = snprintf(how, sizeof(how), "built at once, %s", params->thread_count
                    ? "not among those built ahead" : "nothing being built ahead");
            break;
    }
    if (params->thread_count && len < sizeof(how))
        len += snprintf(how + len, sizeof(how) - len, "; ahead %u of %u gone through", params->thread_done,
                params->thread_count);
    if (params->thread_busy_us && len < sizeof(how))
        snprintf(how + len, sizeof(how) - len, ", %.1f ms into building another", params->thread_busy_us / 1000.0);
    wined3d_hitch_end_kernel(start, cl_record_hash(CL_RECORD_HASH_INIT, source, size), size, how);
}

bool wined3d_cl_build_kernel(const char *source, const unsigned int *group_size, uint64_t *handle)
{
    struct wined3d_cl_build_params params;
    LONGLONG hitch_start = wined3d_hitch_log_on ? wined3d_hitch_begin() : 0; /* see hitch_log.c */
    LARGE_INTEGER start, end;
    unsigned char *binary;
    DWORD binary_size;
    NTSTATUS status;
    bool ret = false;

    memset(&params, 0, sizeof(params));
    params.group = cl_current_group();
    params.source = (ULONG_PTR)source;
    params.group_size[0] = group_size[0];
    params.group_size[1] = group_size[1];
    params.group_size[2] = group_size[2];
    QueryPerformanceCounter(&start);
    binary = cl_record_binary(source, &binary_size);
    params.binary = (ULONG_PTR)binary;
    params.binary_size = binary_size;
    status = WINE_UNIX_CALL(unix_cl_build, &params);
    QueryPerformanceCounter(&end);
    if (status)
    {
        ERR("Failed to build an OpenCL kernel, status %#lx.\n", status);
    }
    else if (params.work_group_size < group_size[0] * group_size[1] * group_size[2])
    {
        FIXME("Thread group %ux%ux%u exceeds the kernel's work group size %u.\n",
                group_size[0], group_size[1], group_size[2], params.work_group_size);
        wined3d_cl_release_kernel(params.kernel);
    }
    else
    {
        *handle = params.kernel;
        if (TRACE_ON(d3d_perf))
        {
            LARGE_INTEGER frequency;

            QueryPerformanceFrequency(&frequency);
            TRACE_(d3d_perf)("Built an OpenCL kernel of %u bytes in %.2f ms (built ahead: %u).\n",
                    (unsigned int)strlen(source), (end.QuadPart - start.QuadPart) * 1000.0 / frequency.QuadPart,
                    params.ahead);
        }
        cl_record_built(source, params.ahead, end.QuadPart - start.QuadPart, params.kernel,
                binary && params.ahead != WINED3D_CL_AHEAD_RECORDED);
        ret = true;
    }
    free(binary);
    /* with the record's reads and writes */
    if (hitch_start)
        cl_hitch_kernel(hitch_start, source, &params);
    return ret;
}

void wined3d_cl_release_kernel(uint64_t handle)
{
    struct wined3d_cl_release_kernel_params params = {.kernel = handle};

    if (!handle)
        return;
    cl_record_release(handle);
    WINE_UNIX_CALL(unix_cl_release_kernel, &params);
}

void wined3d_cl_finish(void)
{
    struct wined3d_cl_flush_params params = {.group = cl_current_group()};

    if (cl_used)
        WINE_UNIX_CALL(unix_cl_finish, &params);
}

/* Dispatches go to the Unix side as a batch (wined3d_cl_dispatch_params.batch),
 * enqueued when the command stream next has OpenGL touch an object the
 * batch uses, or nothing to do: before any operation but setting state, a
 * dispatch, or a draw or other operation on resources the batch does not
 * use (cs.c), before a
 * dispatch's own OpenGL work (copies of resources), and when the command
 * stream waits. The resources the batch uses through OpenGL objects
 * (constant buffers it copies are not among them) carry the device's
 * cl_batch_serial, which changes when the batch is enqueued: a draw asks
 * about each of its resources, thousands of times a frame while a batch is
 * open. WINESKIN_CL_NOBATCH=1 enqueues each dispatch at once. */
static int cl_batching = -1;
static LONG cl_copy_backs;

static void cl_copy_back_shadows(struct wined3d_context_gl *context_gl);
static void cl_emit_counter_ops(struct wined3d_context_gl *context_gl);

/* WINESKIN: "store_words" also puts the words that dispatches left newer than their images back into the
 * images (WINED3D_CL_ARG_GL_TEXTURE_WORDS): OpenGL may touch them next. */
static void cl_flush_batch(struct wined3d_device *device, bool store_words)
{
    struct wined3d_context *context;
    bool batch = device->cl_batch;

    store_words = (store_words || (batch && device->cl_words_shadow)) && device->cl_words_dirty;
    if (!batch && !store_words)
        return;
    context = context_acquire(device, NULL, 0);
    if (batch)
    {
        cl_emit_counter_ops(wined3d_context_gl(context));
        device->cl_batch = false;
        if (!++device->cl_batch_serial)
            device->cl_batch_serial = 1;
    }
    if (wined3d_gl_gpu_times_active) /* see frame_dump_gl.c */
        wined3d_gl_gpu_times_batch(wined3d_context_gl(context), true);
    {
        struct wined3d_cl_flush_params params = {.group = (ULONG_PTR)device, .store_words = store_words}; /* WINESKIN */

        wined3d_op_ring_note(WINED3D_OP_RING_CL_BATCH, 0, 0, 0, 0); /* WINESKIN: see op_ring.c */
        WINE_UNIX_CALL(unix_cl_flush, &params);
    }
    if (store_words)
    {
        device->cl_words_dirty = false;
        device->cl_words_shadow = false;
        if (!++device->cl_words_epoch)
            device->cl_words_epoch = 1;
    }
    if (wined3d_gl_gpu_times_active)
        wined3d_gl_gpu_times_batch(wined3d_context_gl(context), false);
    if (batch)
        cl_copy_back_shadows(wined3d_context_gl(context));
    context_release(context);
    if (batch)
        wined3d_cl_batch_queries_issue(device);
}

void wined3d_cl_flush_batch(struct wined3d_device *device)
{
    cl_flush_batch(device, true);
}

/* An operation of the command stream (enum wined3d_cs_op in cs.c, or the
 * stop operation when the stream waits), or a dispatch's own work
 * (CL_FLUSH_FOR_*), is about to touch OpenGL objects; "words": a texture whose
 * words are newer than its image among them (wined3d_cl_words_dirty()), or
 * objects not known. With WINESKIN_CL_STATS=1 the reasons that end batches are
 * counted. */
#define CL_FLUSH_FOR_SHADOW 60
#define CL_FLUSH_FOR_BUFFER 61
#define CL_FLUSH_FOR_TEXTURE 62
#define CL_FLUSH_FOR_INDIRECT 63

void wined3d_cl_flush_batch_for_op(struct wined3d_device *device, unsigned int opcode, bool words)
{
    static unsigned int counts[64], total;
    static int stats = -1;

    if (stats < 0)
        stats = !!getenv("WINESKIN_CL_STATS");
    if (stats && device->cl_batch)
    {
        ++counts[min(opcode, ARRAY_SIZE(counts) - 1)];
        if (++total == 2000)
        {
            char line[512];
            unsigned int i, len = 0;

            for (i = 0; i < ARRAY_SIZE(counts); ++i)
            {
                if (counts[i] && len < sizeof(line) - 16)
                    len += snprintf(line + len, sizeof(line) - len, " op%u:%u", i, counts[i]);
            }
            MESSAGE("CLSTATS batches ended by operation (of 2000):%s\n", line);
            memset(counts, 0, sizeof(counts));
            total = 0;
        }
    }
    /* WINESKIN: the words stay in their buffers while OpenGL touches none of their textures. */
    cl_flush_batch(device, words);
}

/* WINESKIN: whether a texture's words are newer than its image (WINED3D_CL_ARG_GL_TEXTURE_WORDS). */
bool wined3d_cl_words_dirty(const struct wined3d_device *device, const struct wined3d_resource *resource)
{
    return device->cl_words_dirty && resource->cl_words_epoch == device->cl_words_epoch;
}

/* WINESKIN: a texture whose words are newer than its image counts as used: OpenGL must not touch it
 * before they are stored (cl_flush_batch()). */
bool wined3d_cl_batch_uses_resource(const struct wined3d_device *device, const struct wined3d_resource *resource)
{
    return resource->cl_batch_serial == device->cl_batch_serial || wined3d_cl_words_dirty(device, resource);
}

static bool cl_batch_uses_buffer(const struct wined3d_device *device, const struct wined3d_buffer *buffer)
{
    return buffer && wined3d_cl_batch_uses_resource(device, &buffer->resource);
}

/* Whether a draw touches a resource the open batch uses: its render targets
 * and depth buffer, vertex, index and stream output buffers, the constant
 * buffers and resource views its shaders declare, the graphics unordered
 * access views, and the buffer of an indirect draw. A draw that touches none
 * leaves the batch open: its kernels then run after the draw, which neither
 * reads what they write nor writes what they read. */
/* WINESKIN_CL_STATS=1: what draws that end a batch share with it. */
enum cl_draw_conflict
{
    CL_DRAW_INDEX, CL_DRAW_RT, CL_DRAW_DS, CL_DRAW_VB, CL_DRAW_SO, CL_DRAW_UAV, CL_DRAW_CB,
    CL_DRAW_SRV_BUFFER, CL_DRAW_SRV, CL_DRAW_COUNT
};

static bool cl_draw_conflict(enum cl_draw_conflict reason)
{
    static const char *names[CL_DRAW_COUNT] = {"index/indirect", "rt", "ds", "vb", "so", "uav", "cb",
            "srv-buffer", "srv-texture"};
    static unsigned int counts[CL_DRAW_COUNT], total;
    static int stats = -1;

    if (stats < 0)
        stats = !!getenv("WINESKIN_CL_STATS");
    if (stats)
    {
        ++counts[reason];
        if (++total == 1000)
        {
            char line[256];
            unsigned int i, len = 0;

            for (i = 0; i < CL_DRAW_COUNT; ++i)
                len += snprintf(line + len, sizeof(line) - len, " %s %u", names[i], counts[i]);
            MESSAGE("CLSTATS draws ending batches share (of 1000):%s\n", line);
            memset(counts, 0, sizeof(counts));
            total = 0;
        }
    }
    return true;
}

bool wined3d_cl_batch_uses_draw_resources(const struct wined3d_device *device, const struct wined3d_state *state,
        const struct wined3d_buffer *indirect_buffer)
{
    static const enum wined3d_shader_type stages[] =
    {
        WINED3D_SHADER_TYPE_VERTEX, WINED3D_SHADER_TYPE_HULL, WINED3D_SHADER_TYPE_DOMAIN,
        WINED3D_SHADER_TYPE_GEOMETRY, WINED3D_SHADER_TYPE_PIXEL,
    };
    unsigned int i, j;

    if (cl_batch_uses_buffer(device, indirect_buffer) || cl_batch_uses_buffer(device, state->index_buffer))
        return cl_draw_conflict(CL_DRAW_INDEX);
    for (i = 0; i < ARRAY_SIZE(state->fb.render_targets); ++i)
    {
        if (state->fb.render_targets[i]
                && wined3d_cl_batch_uses_resource(device, state->fb.render_targets[i]->resource))
            return cl_draw_conflict(CL_DRAW_RT);
    }
    if (state->fb.depth_stencil && wined3d_cl_batch_uses_resource(device, state->fb.depth_stencil->resource))
        return cl_draw_conflict(CL_DRAW_DS);
    for (i = 0; i < ARRAY_SIZE(state->streams); ++i)
    {
        if (cl_batch_uses_buffer(device, state->streams[i].buffer))
            return cl_draw_conflict(CL_DRAW_VB);
    }
    for (i = 0; i < ARRAY_SIZE(state->stream_output); ++i)
    {
        if (cl_batch_uses_buffer(device, state->stream_output[i].buffer))
            return cl_draw_conflict(CL_DRAW_SO);
    }
    for (i = 0; i < MAX_UNORDERED_ACCESS_VIEWS; ++i)
    {
        const struct wined3d_unordered_access_view *view = state->unordered_access_view[WINED3D_PIPELINE_GRAPHICS][i];

        if (view && wined3d_cl_batch_uses_resource(device, view->resource))
            return cl_draw_conflict(CL_DRAW_UAV);
    }
    for (i = 0; i < ARRAY_SIZE(stages); ++i)
    {
        const struct wined3d_shader *shader = state->shader[stages[i]];
        const struct wined3d_shader_reg_maps *reg_maps;

        if (!shader)
            continue;
        reg_maps = &shader->reg_maps;
        for (j = 0; j < WINED3D_MAX_CBS; ++j)
        {
            if (reg_maps->cb_sizes[j] && cl_batch_uses_buffer(device, state->cb[stages[i]][j].buffer))
                return cl_draw_conflict(CL_DRAW_CB);
        }
        /* WINESKIN: the declared views alone (resource_map) */
        for (j = 0; j < ARRAY_SIZE(reg_maps->resource_map); ++j)
        {
            unsigned int map = reg_maps->resource_map[j];

            while (map)
            {
                const struct wined3d_shader_resource_view *view
                        = state->shader_resource_view[stages[i]][j * 32 + wined3d_bit_scan(&map)];

                if (view && wined3d_cl_batch_uses_resource(device, view->resource))
                    return cl_draw_conflict(view->resource->type == WINED3D_RTYPE_BUFFER
                            ? CL_DRAW_SRV_BUFFER : CL_DRAW_SRV);
            }
        }
    }
    return false;
}

/* WINESKIN: whether a draw touches a texture whose words are newer than its image: its render targets
 * and depth buffer, the graphics unordered access views, and the views its shaders declare. */
bool wined3d_cl_draw_touches_words(const struct wined3d_device *device, const struct wined3d_state *state)
{
    unsigned int i, j;

    if (!device->cl_words_dirty)
        return false;
    for (i = 0; i < ARRAY_SIZE(state->fb.render_targets); ++i)
    {
        if (state->fb.render_targets[i] && wined3d_cl_words_dirty(device, state->fb.render_targets[i]->resource))
            return true;
    }
    if (state->fb.depth_stencil && wined3d_cl_words_dirty(device, state->fb.depth_stencil->resource))
        return true;
    for (i = 0; i < MAX_UNORDERED_ACCESS_VIEWS; ++i)
    {
        const struct wined3d_unordered_access_view *view = state->unordered_access_view[WINED3D_PIPELINE_GRAPHICS][i];

        if (view && wined3d_cl_words_dirty(device, view->resource))
            return true;
    }
    for (i = 0; i < WINED3D_SHADER_TYPE_GRAPHICS_COUNT; ++i)
    {
        const struct wined3d_shader *shader = state->shader[i];

        if (!shader)
            continue;
        for (j = 0; j < ARRAY_SIZE(shader->reg_maps.resource_map); ++j)
        {
            unsigned int map = shader->reg_maps.resource_map[j];

            while (map)
            {
                const struct wined3d_shader_resource_view *view = state->shader_resource_view[i][j * 32 + wined3d_bit_scan(&map)];

                if (view && wined3d_cl_words_dirty(device, view->resource))
                    return true;
            }
        }
    }
    return false;
}

static void cl_batch_add_resource(struct wined3d_device *device, struct wined3d_resource *resource)
{
    if (resource)
        resource->cl_batch_serial = device->cl_batch_serial;
}

static bool cl_batch_enabled(void)
{
    if (cl_batching < 0)
        cl_batching = !getenv("WINESKIN_CL_NOBATCH");
    return cl_batching && !wined3d_gl_frame_dump_active;
}

/* The element format of a typed buffer view (WINED3D_CL_FORMAT_*). */
static uint32_t cl_buffer_format(const struct wined3d_format *format)
{
    uint32_t code;

    if (format->red_size == 10 && format->green_size == 10 && format->blue_size == 10 && format->alpha_size == 2)
        return WINED3D_CL_FORMAT_PACKED | 0
                | ((format->attrs & WINED3D_FORMAT_ATTR_INTEGER) ? WINED3D_CL_FORMAT_UINT : WINED3D_CL_FORMAT_UNORM);
    if (format->red_size == 11 && format->green_size == 11 && format->blue_size == 10)
        return WINED3D_CL_FORMAT_PACKED | 1 | WINED3D_CL_FORMAT_FLOAT;

    code = format->component_count ? format->component_count - 1 : 0;
    switch (format->byte_count / max(format->component_count, 1))
    {
        case 1: code |= WINED3D_CL_FORMAT_8; break;
        case 2: code |= WINED3D_CL_FORMAT_16; break;
        case 4: code |= WINED3D_CL_FORMAT_32; break;
        default:
            FIXME("Unhandled typed buffer format %s.\n", debug_d3dformat(format->id));
            code |= WINED3D_CL_FORMAT_32;
            break;
    }
    if (format->attrs & WINED3D_FORMAT_ATTR_FLOAT)
        code |= WINED3D_CL_FORMAT_FLOAT;
    else if (format->attrs & WINED3D_FORMAT_ATTR_INTEGER)
        code |= (format->attrs & WINED3D_FORMAT_ATTR_UNSIGNED) ? WINED3D_CL_FORMAT_UINT : WINED3D_CL_FORMAT_SINT;
    else if (format->attrs & WINED3D_FORMAT_ATTR_NORMALISED)
        code |= (format->attrs & WINED3D_FORMAT_ATTR_UNSIGNED) ? WINED3D_CL_FORMAT_UNORM : WINED3D_CL_FORMAT_SNORM;
    else
        code |= WINED3D_CL_FORMAT_UINT;
    if (format->component_count >= 3 && format->blue_offset < format->red_offset)
        code |= WINED3D_CL_FORMAT_BGRA;
    return code;
}

/* The kernel key of a typed buffer view; see struct wined3d_cl_kernel_key. */
static uint8_t cl_buffer_key(const struct wined3d_shader_resource_info *info, const struct wined3d_view_desc *desc,
        const struct wined3d_format *format)
{
    uint32_t code;

    if (info->type != WINED3D_SHADER_RESOURCE_BUFFER || info->stride || (info->flags & WINED3D_VIEW_BUFFER_RAW)
            || desc->format_id == WINED3DFMT_UNKNOWN)
        return 0;
    code = cl_buffer_format(format);
    if ((code & (3u << 2)) != WINED3D_CL_FORMAT_32 || (code & WINED3D_CL_FORMAT_BGRA))
        return 0;
    switch (code & (7u << 4))
    {
        case WINED3D_CL_FORMAT_FLOAT:
            return WINED3D_CL_BUFFER_KEY_32 | WINED3D_CL_BUFFER_KEY_FLOAT | (code & 3u);
        case WINED3D_CL_FORMAT_UINT:
        case WINED3D_CL_FORMAT_SINT:
            return WINED3D_CL_BUFFER_KEY_32 | (code & 3u);
        default:
            return 0;
    }
}

/* The information argument of a buffer view (glsl_cl.h). */
static void cl_buffer_view_info(const struct wined3d_buffer *buffer, const struct wined3d_view_desc *desc,
        const struct wined3d_format *format, uint32_t *data)
{
    unsigned int stride, offset;

    stride = desc->format_id == WINED3DFMT_UNKNOWN ? buffer->structure_byte_stride : format->byte_count;
    offset = min(desc->u.buffer.start_idx * stride, buffer->resource.size);
    data[0] = buffer->buffer_object->buffer_offset + offset;
    data[1] = min(desc->u.buffer.count * stride, buffer->resource.size - offset);
    data[2] = stride ? data[1] / stride : 0;
    data[3] = cl_buffer_format(format);
}

static enum wined3d_cl_channel cl_texture_channel(const struct wined3d_texture *texture)
{
    const struct wined3d_format_gl *format_gl = wined3d_format_gl(texture->resource.format);

    if (texture->resource.format->depth_size)
        return WINED3D_CL_CHANNEL_DEPTH;
    /* WINESKIN: see wined3d_texture_gl_alpha_one() */
    if (wined3d_texture_gl_alpha_one((struct wined3d_texture *)texture))
        return WINED3D_CL_CHANNEL_FLOAT_RGB;
    switch (format_gl->format)
    {
        case GL_RED_INTEGER:
        case GL_RG_INTEGER:
        case GL_RGB_INTEGER:
        case GL_RGBA_INTEGER:
        case GL_BGRA_INTEGER:
            if (format_gl->type == GL_BYTE || format_gl->type == GL_SHORT || format_gl->type == GL_INT)
                return WINED3D_CL_CHANNEL_INT;
            return WINED3D_CL_CHANNEL_UINT;
        default:
            return WINED3D_CL_CHANNEL_FLOAT;
    }
}

/* Whether OpenCL makes images of OpenGL textures of an internal format. */
static bool cl_gl_format_shareable(GLenum internal)
{
    unsigned int i;

    for (i = 0; i < ARRAY_SIZE(cl_share_formats); ++i)
    {
        if (cl_share_formats[i].internal == internal)
            return !!(cl_caps.shareable & ((UINT64)1 << i));
    }
    return false;
}

/* A texture level of a format OpenCL can't share has a shadow texture of one
 * it can. A dispatch that finds the level written since the shadow was last
 * in step with it (wined3d_texture.content_serial) copies the level to the
 * shadow first, and a dispatch that writes the shadow copies it back. The
 * copies are draws (texture_copy_gl.c); a level OpenGL can't draw to gets
 * the shadow back through a pixel buffer, which waits for the GPU.
 * WINESKIN_CL_SHADOW_PBO=1 fills every shadow through a pixel buffer. */
struct cl_shadow
{
    struct list entry;
    GLuint source, name, pbo;
    GLenum source_target, image_target, target;
    unsigned int level, width, height, depth;
    /* The samples of a multisample texture: its shadow is a 2D array with a
     * layer for each sample of each of its layers, which kernels read
     * (OpenCL here compiles for a target without multisample images). */
    unsigned int samples;
    GLenum internal, format, type, upload_format;
    unsigned int texel_size;
    struct wined3d_gl_texel_format texel, source_texel;
    bool no_draw[2]; /* copies from and to the shadow that can't be draws */
    bool srgb; /* for views of an sRGB format: the shadow has the decoded values, which filtering needs */
    uint32_t serial; /* the texture's content_serial the shadow is in step with */
    bool loaded;
    struct wined3d_device *device; /* whose names "source" and "name" are */
    /* The texture a kernel of the open batch wrote the shadow for: the copy
     * back is made when the batch is enqueued (cl_copy_back_shadows). */
    struct wined3d_texture_gl *copy_back;
};

/* Each device's CS thread reaches its own shadows only; the lock keeps the
 * list whole. It is recursive: destroying a shadow forgets its texture. */
static struct list cl_shadows = LIST_INIT(cl_shadows);
static CRITICAL_SECTION cl_shadows_cs;
static CRITICAL_SECTION_DEBUG cl_shadows_cs_debug =
{
    0, 0, &cl_shadows_cs,
    {&cl_shadows_cs_debug.ProcessLocksList, &cl_shadows_cs_debug.ProcessLocksList},
    0, 0, {(DWORD_PTR)(__FILE__ ": cl_shadows_cs")}
};
static CRITICAL_SECTION cl_shadows_cs = {&cl_shadows_cs_debug, -1, 0, 0, 0, 0};

/* A device's kernels that clear unordered access views, by image kind. A
 * kernel belongs to the OpenCL context of the device that built it. */
#define CL_COUNTER_MAX_OPS 32
#define CL_COUNTER_MAX_BUFFERS 8
#define CL_COUNTER_OP_COPY 1

struct cl_clear_kernels
{
    struct list entry;
    struct wined3d_device *device;
    uint64_t kernels[256];
    bool failed[256];
    /* WINESKIN: see cl_get_store_kernel() */
    uint64_t stores[256];
    bool stores_failed[256];
    /* see wined3d_cl_copy_uav_counter(), wined3d_cl_set_uav_counter() and wined3d_cl_update_buffer() */
    uint64_t counter_ops, update;
    bool counter_ops_failed, update_failed;
    /* Counter operations waiting for one kernel to make them all: each is
     * {CL_COUNTER_OP_* | source slot << 8 | destination slot << 16, source
     * index, destination index, value}, the slots index buffers. */
    uint32_t ops[CL_COUNTER_MAX_OPS][4];
    unsigned int op_count;
    GLuint op_buffers[CL_COUNTER_MAX_BUFFERS];
    unsigned int op_buffer_count;
};

static struct list cl_clear_kernel_list = LIST_INIT(cl_clear_kernel_list);

static struct cl_clear_kernels *cl_get_clear_kernels(struct wined3d_device *device, bool create)
{
    struct cl_clear_kernels *entry;

    EnterCriticalSection(&cl_shadows_cs);
    LIST_FOR_EACH_ENTRY(entry, &cl_clear_kernel_list, struct cl_clear_kernels, entry)
    {
        if (entry->device == device)
        {
            LeaveCriticalSection(&cl_shadows_cs);
            return entry;
        }
    }
    if (create && (entry = calloc(1, sizeof(*entry))))
    {
        entry->device = device;
        list_add_head(&cl_clear_kernel_list, &entry->entry);
    }
    else
    {
        entry = NULL;
    }
    LeaveCriticalSection(&cl_shadows_cs);
    return entry;
}

static void cl_shadow_destroy(struct wined3d_context_gl *context_gl, struct cl_shadow *shadow)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;

    if (shadow->copy_back)
        wined3d_cl_flush_batch(shadow->device);

    /* gl_info->gl_ops.gl.p_glDeleteTextures(1, &shadow->name); */
    if (!wined3d_cl_forget_gl_object(true, shadow->name)) /* WINESKIN */
        gl_info->gl_ops.gl.p_glDeleteTextures(1, &shadow->name);
    if (shadow->pbo)
        GL_EXTCALL(glDeleteBuffers(1, &shadow->pbo));
    EnterCriticalSection(&cl_shadows_cs);
    list_remove(&shadow->entry);
    LeaveCriticalSection(&cl_shadows_cs);
    free(shadow);
}


/* The shadow of a level of "texture_gl"; "image_target" is a cube face's target. */
static struct cl_shadow *cl_get_shadow(struct wined3d_context_gl *context_gl, struct wined3d_texture_gl *texture_gl,
        GLuint source, GLenum image_target, unsigned int level, GLenum target, bool srgb)
{
    const struct wined3d_format *format = texture_gl->t.resource.format;
    const struct wined3d_format_gl *format_gl = wined3d_format_gl(format);
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    unsigned int width, height, depth;
    struct cl_shadow *shadow;

    if (!target)
        target = texture_gl->target == GL_TEXTURE_CUBE_MAP ? GL_TEXTURE_2D : texture_gl->target;
    width = wined3d_texture_get_level_width(&texture_gl->t, level);
    height = wined3d_texture_get_level_height(&texture_gl->t, level);
    if (texture_gl->target == GL_TEXTURE_3D)
        depth = wined3d_texture_get_level_depth(&texture_gl->t, level);
    else if (texture_gl->target == GL_TEXTURE_CUBE_MAP)
        depth = 1;
    else if (texture_gl->target == GL_TEXTURE_2D_MULTISAMPLE || texture_gl->target == GL_TEXTURE_2D_MULTISAMPLE_ARRAY)
        depth = texture_gl->t.layer_count * max(texture_gl->t.resource.multisample_type, 1);
    else
        depth = texture_gl->t.layer_count;

    EnterCriticalSection(&cl_shadows_cs);
    LIST_FOR_EACH_ENTRY(shadow, &cl_shadows, struct cl_shadow, entry)
    {
        if (shadow->device == context_gl->c.device && shadow->source == source
                && shadow->image_target == image_target && shadow->level == level && shadow->target == target
                && shadow->srgb == srgb)
        {
            if (shadow->width == width && shadow->height == height && shadow->depth == depth)
            {
                LeaveCriticalSection(&cl_shadows_cs);
                return shadow;
            }
            cl_shadow_destroy(context_gl, shadow);
            break;
        }
    }
    LeaveCriticalSection(&cl_shadows_cs);

    if (!(shadow = calloc(1, sizeof(*shadow))))
        return NULL;
    shadow->device = context_gl->c.device;
    /* A pixel buffer has the stored values, not the decoded ones. */
    shadow->no_draw[1] = !srgb && getenv("WINESKIN_CL_SHADOW_PBO");
    shadow->source = source;
    shadow->source_target = texture_gl->target;
    shadow->image_target = image_target;
    shadow->level = level;
    shadow->width = width;
    shadow->height = height;
    shadow->depth = depth;
    shadow->target = target;
    shadow->srgb = srgb;
    shadow->samples = 1;
    if (texture_gl->target == GL_TEXTURE_2D_MULTISAMPLE || texture_gl->target == GL_TEXTURE_2D_MULTISAMPLE_ARRAY)
    {
        shadow->samples = max(texture_gl->t.resource.multisample_type, 1);
        /* Its texels can't be read into a pixel buffer. */
        shadow->no_draw[1] = false;
    }

    if (!srgb && cl_gl_format_shareable(wined3d_gl_get_internal_format(&texture_gl->t.resource, format_gl, false)))
    {
        /* A shadow of another target than the texture's keeps its format. */
        shadow->internal = wined3d_gl_get_internal_format(&texture_gl->t.resource, format_gl, false);
        shadow->format = shadow->upload_format = format_gl->format;
        shadow->type = format_gl->type;
        shadow->texel_size = format->byte_count;
    }
    else if (format->depth_size)
    {
        shadow->internal = GL_R32F;
        shadow->format = GL_DEPTH_COMPONENT;
        shadow->upload_format = GL_RED;
        shadow->type = GL_FLOAT;
        shadow->texel_size = 4;
    }
    else if (format->attrs & WINED3D_FORMAT_ATTR_INTEGER)
    {
        bool sint = !(format->attrs & WINED3D_FORMAT_ATTR_UNSIGNED);

        shadow->internal = sint ? GL_RGBA32I : GL_RGBA32UI;
        shadow->format = shadow->upload_format = GL_RGBA_INTEGER;
        shadow->type = sint ? GL_INT : GL_UNSIGNED_INT;
        shadow->texel_size = 16;
    }
    else if (format->red_size > 16 || format->green_size > 16 || format->blue_size > 16 || format->alpha_size > 16)
    {
        shadow->internal = GL_RGBA32F;
        shadow->format = shadow->upload_format = GL_RGBA;
        shadow->type = GL_FLOAT;
        shadow->texel_size = 16;
    }
    else
    {
        shadow->internal = GL_RGBA16F;
        shadow->format = shadow->upload_format = GL_RGBA;
        shadow->type = GL_HALF_FLOAT;
        shadow->texel_size = 8;
    }

    wined3d_gl_texel_format_from_format(&shadow->source_texel, format);
    shadow->source_texel.srgb = srgb;
    if (!srgb && shadow->internal == wined3d_gl_get_internal_format(&texture_gl->t.resource, format_gl, false))
        shadow->texel = shadow->source_texel;
    else
        wined3d_gl_texel_format_from_internal(&shadow->texel, shadow->internal);

    TRACE("Creating a %ux%ux%u shadow (internal format %#x) of level %u of texture %u (%s).\n",
            width, height, depth, shadow->internal, level, source, debug_d3dformat(format->id));

    /* A pixel unpack buffer left bound (a mapped texture's) would be read as the image. */
    wined3d_context_gl_bind_bo(context_gl, GL_PIXEL_UNPACK_BUFFER, 0);
    /* gl_info->gl_ops.gl.p_glGenTextures(1, &shadow->name); */
    shadow->name = wined3d_context_gl_gen_texture(context_gl); /* WINESKIN: without the engine's wait */
    wined3d_context_gl_bind_texture(context_gl, target, shadow->name);
    gl_info->gl_ops.gl.p_glTexParameteri(target, GL_TEXTURE_MAX_LEVEL, 0);
    gl_info->gl_ops.gl.p_glTexParameteri(target, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    gl_info->gl_ops.gl.p_glTexParameteri(target, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    switch (target)
    {
        case GL_TEXTURE_1D:
            gl_info->gl_ops.gl.p_glTexImage1D(target, 0, shadow->internal, width, 0,
                    shadow->upload_format, shadow->type, NULL);
            break;
        case GL_TEXTURE_2D_ARRAY:
        case GL_TEXTURE_3D:
            GL_EXTCALL(glTexImage3D(target, 0, shadow->internal, width, height, depth, 0,
                    shadow->upload_format, shadow->type, NULL));
            break;
        case GL_TEXTURE_1D_ARRAY:
            gl_info->gl_ops.gl.p_glTexImage2D(target, 0, shadow->internal, width, depth, 0,
                    shadow->upload_format, shadow->type, NULL);
            break;
        default:
            gl_info->gl_ops.gl.p_glTexImage2D(target, 0, shadow->internal, width, height, 0,
                    shadow->upload_format, shadow->type, NULL);
            break;
    }
    context_invalidate_compute_state(&context_gl->c, STATE_COMPUTE_SHADER_RESOURCE_BINDING);
    context_invalidate_state(&context_gl->c, STATE_GRAPHICS_SHADER_RESOURCE_BINDING);
    checkGLcall("create shadow texture");

    EnterCriticalSection(&cl_shadows_cs);
    list_add_head(&cl_shadows, &shadow->entry);
    LeaveCriticalSection(&cl_shadows_cs);
    return shadow;
}

/* The shadow texture of a texture level, or 0, for the frame capture (frame_dump_gl.c). */
GLuint wined3d_cl_get_shadow_name(const struct wined3d_device *device, GLuint source, unsigned int level,
        GLenum *target)
{
    struct cl_shadow *shadow;
    GLuint name = 0;

    EnterCriticalSection(&cl_shadows_cs);
    LIST_FOR_EACH_ENTRY(shadow, &cl_shadows, struct cl_shadow, entry)
    {
        if (shadow->device == device && shadow->source == source && shadow->level == level)
        {
            name = shadow->name;
            *target = shadow->target;
            break;
        }
    }
    LeaveCriticalSection(&cl_shadows_cs);
    return name;
}

/* Copies one layer by drawing; see wined3d_context_gl_copy_texels(). */
static bool cl_shadow_draw_layer(struct wined3d_context_gl *context_gl, struct cl_shadow *shadow,
        struct wined3d_texture_gl *texture_gl, unsigned int layer, bool to_shadow)
{
    struct wined3d_gl_copy_image source, copy;

    source.name = shadow->source;
    source.target = shadow->source_target;
    source.level = shadow->level;
    source.layer = shadow->source_target == GL_TEXTURE_CUBE_MAP
            ? shadow->image_target - GL_TEXTURE_CUBE_MAP_POSITIVE_X : layer;
    source.texture_gl = texture_gl;
    if (shadow->samples > 1)
    {
        /* Layer "layer" of the shadow is sample layer % samples of layer layer / samples. */
        source.level = layer % shadow->samples;
        source.layer = layer / shadow->samples;
    }
    copy.name = shadow->name;
    copy.target = shadow->target;
    copy.level = 0;
    copy.layer = layer;
    copy.texture_gl = NULL;

    if (to_shadow)
        return wined3d_context_gl_copy_texels(context_gl, &source, &shadow->source_texel, &copy, &shadow->texel,
                shadow->width, shadow->height, false);
    return wined3d_context_gl_copy_texels(context_gl, &copy, &shadow->texel, &source, &shadow->source_texel,
            shadow->width, shadow->height, false);
}

static void cl_shadow_copy_gl(struct wined3d_context_gl *context_gl, struct cl_shadow *shadow,
        struct wined3d_texture_gl *texture_gl, bool to_shadow);

/* Brings the shadow in step with the level of "texture_gl" it shadows
 * ("to_shadow"), or copies the shadow, which a kernel has written, back. The
 * copy back of a dispatch in the open batch waits for the batch. */
static void cl_shadow_copy(struct wined3d_context_gl *context_gl, struct cl_shadow *shadow,
        struct wined3d_texture_gl *texture_gl, bool to_shadow)
{
    struct wined3d_device *device = context_gl->c.device;

    if (to_shadow)
    {
        if (shadow->loaded && shadow->serial == texture_gl->t.content_serial)
            return;
        /* The copy draws to the shadow, which the open batch may use. */
        if (wined3d_cl_batch_uses_resource(device, &texture_gl->t.resource))
            wined3d_cl_flush_batch_for_op(device, CL_FLUSH_FOR_SHADOW,
                    wined3d_cl_words_dirty(device, &texture_gl->t.resource));
    }
    else if (device->cl_batch)
    {
        /* The dispatch's writes have changed the texture's serial. */
        shadow->serial = texture_gl->t.content_serial;
        if (!shadow->copy_back)
            InterlockedIncrement(&cl_copy_backs);
        shadow->copy_back = texture_gl;
        return;
    }
    cl_shadow_copy_gl(context_gl, shadow, texture_gl, to_shadow);
}

/* The copies back that waited for the batch just enqueued. */
static void cl_copy_back_shadows(struct wined3d_context_gl *context_gl)
{
    struct cl_shadow *shadow;
    bool copied = false;

    if (!cl_copy_backs)
        return;
    EnterCriticalSection(&cl_shadows_cs);
    LIST_FOR_EACH_ENTRY(shadow, &cl_shadows, struct cl_shadow, entry)
    {
        struct wined3d_texture_gl *texture_gl = shadow->copy_back;

        if (shadow->device != context_gl->c.device || !texture_gl)
            continue;
        shadow->copy_back = NULL;
        InterlockedDecrement(&cl_copy_backs);
        cl_shadow_copy_gl(context_gl, shadow, texture_gl, false);
        copied = true;
    }
    LeaveCriticalSection(&cl_shadows_cs);
    if (copied)
    {
        context_invalidate_state(&context_gl->c, STATE_FRAMEBUFFER);
        context_gl->c.last_was_blit = FALSE;
        context_gl->c.last_was_ffp_blit = FALSE;
    }
}

/* +d3d_cl: what OpenGL reads back from a 2D depth level and from its shadow after a fill. */
static void cl_shadow_trace_fill(struct wined3d_context_gl *context_gl, const struct cl_shadow *shadow, bool drawn)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    unsigned int count = shadow->width * shadow->height, i, pass, nonzero[2] = {0, 0};
    float *texels[2], sample[2][3] = {{0.0f}};

    if (shadow->format != GL_DEPTH_COMPONENT || shadow->target != GL_TEXTURE_2D
            || shadow->source_target != GL_TEXTURE_2D || !count)
        return;
    if (!(texels[0] = calloc(count, 2 * sizeof(float))))
        return;
    texels[1] = texels[0] + count;

    wined3d_context_gl_bind_bo(context_gl, GL_PIXEL_PACK_BUFFER, 0);
    wined3d_context_gl_bind_texture(context_gl, GL_TEXTURE_2D, shadow->source);
    gl_info->gl_ops.gl.p_glGetTexImage(GL_TEXTURE_2D, shadow->level, GL_DEPTH_COMPONENT, GL_FLOAT, texels[0]);
    wined3d_context_gl_bind_texture(context_gl, GL_TEXTURE_2D, shadow->name);
    gl_info->gl_ops.gl.p_glGetTexImage(GL_TEXTURE_2D, 0, GL_RED, GL_FLOAT, texels[1]);
    for (pass = 0; pass < 2; ++pass)
    {
        for (i = 0; i < count; ++i)
            nonzero[pass] += texels[pass][i] != 0.0f;
        sample[pass][0] = texels[pass][0];
        sample[pass][1] = texels[pass][count / 2 + shadow->width / 2];
        sample[pass][2] = texels[pass][count - 1];
    }
    TRACE("Shadow %u of level %u of texture %u filled by a %s, OpenGL error %#x: the level reads "
            "%.4f %.4f %.4f (%u of %u texels not zero), the shadow %.4f %.4f %.4f (%u not zero).\n",
            shadow->name, shadow->level, shadow->source, drawn ? "draw" : "pixel buffer",
            gl_info->gl_ops.gl.p_glGetError(), sample[0][0], sample[0][1], sample[0][2], nonzero[0], count,
            sample[1][0], sample[1][1], sample[1][2], nonzero[1]);
    free(texels[0]);
    context_invalidate_compute_state(&context_gl->c, STATE_COMPUTE_SHADER_RESOURCE_BINDING);
    context_invalidate_state(&context_gl->c, STATE_GRAPHICS_SHADER_RESOURCE_BINDING);
}

static void cl_shadow_copy_gl(struct wined3d_context_gl *context_gl, struct cl_shadow *shadow,
        struct wined3d_texture_gl *texture_gl, bool to_shadow)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    GLenum dst_target, dst_image_target, src_target, src_image_target, dst_format, src_format;
    GLuint src, dst;
    unsigned int dst_level, src_level, layer, layers;

    if (to_shadow)
    {
        if (shadow->loaded && shadow->serial == texture_gl->t.content_serial)
            return;
        shadow->serial = texture_gl->t.content_serial;
        shadow->loaded = true;

        src = shadow->source;
        src_target = shadow->source_target;
        src_image_target = shadow->image_target;
        src_level = shadow->level;
        src_format = shadow->format;
        dst = shadow->name;
        dst_target = dst_image_target = shadow->target;
        dst_level = 0;
        dst_format = shadow->upload_format;
    }
    else
    {
        if (!shadow->copy_back)
            shadow->serial = texture_gl->t.content_serial;

        src = shadow->name;
        src_target = src_image_target = shadow->target;
        src_level = 0;
        src_format = shadow->upload_format;
        dst = shadow->source;
        dst_target = shadow->source_target;
        dst_image_target = shadow->image_target;
        dst_level = shadow->level;
        dst_format = shadow->format;
        /* Kernels only read multisample textures. */
        if (dst_format == GL_DEPTH_COMPONENT || shadow->samples > 1)
            return;
    }

    if (!shadow->no_draw[to_shadow])
    {
        layers = shadow->target == GL_TEXTURE_2D || shadow->target == GL_TEXTURE_1D ? 1 : shadow->depth;
        for (layer = 0; layer < layers; ++layer)
        {
            if (!cl_shadow_draw_layer(context_gl, shadow, texture_gl, layer, to_shadow))
                break;
        }
        if (layer == layers)
        {
            if (to_shadow && TRACE_ON(d3d_cl))
                cl_shadow_trace_fill(context_gl, shadow, true);
            return;
        }
        if (shadow->samples > 1)
        {
            WARN("The samples of texture %u (%s) can't be drawn to its shadow.\n", shadow->source,
                    debug_d3dformat(texture_gl->t.resource.format->id));
            return;
        }
        shadow->no_draw[to_shadow] = true;
        WARN("The shadow of level %u of texture %u (%s) is copied %s through a pixel buffer, "
                "which waits for the GPU.\n", shadow->level, shadow->source,
                debug_d3dformat(texture_gl->t.resource.format->id), to_shadow ? "to" : "back");
    }

    if (!shadow->pbo)
    {
        GL_EXTCALL(glGenBuffers(1, &shadow->pbo));
        wined3d_context_gl_bind_bo(context_gl, GL_PIXEL_PACK_BUFFER, shadow->pbo);
        GL_EXTCALL(glBufferData(GL_PIXEL_PACK_BUFFER,
                (GLsizeiptr)shadow->width * shadow->height * shadow->depth * shadow->texel_size,
                NULL, GL_STREAM_COPY));
        wined3d_context_gl_bind_bo(context_gl, GL_PIXEL_PACK_BUFFER, 0);
    }

    wined3d_context_gl_bind_texture(context_gl, src_target, src);
    wined3d_context_gl_bind_bo(context_gl, GL_PIXEL_PACK_BUFFER, shadow->pbo);
    gl_info->gl_ops.gl.p_glGetTexImage(src_image_target, src_level, src_format, shadow->type, NULL);
    wined3d_context_gl_bind_bo(context_gl, GL_PIXEL_PACK_BUFFER, 0);

    wined3d_context_gl_bind_texture(context_gl, dst_target, dst);
    wined3d_context_gl_bind_bo(context_gl, GL_PIXEL_UNPACK_BUFFER, shadow->pbo);
    switch (dst_target)
    {
        case GL_TEXTURE_1D:
            gl_info->gl_ops.gl.p_glTexSubImage1D(dst_image_target, dst_level, 0, shadow->width,
                    dst_format, shadow->type, NULL);
            break;
        case GL_TEXTURE_2D_ARRAY:
        case GL_TEXTURE_3D:
            GL_EXTCALL(glTexSubImage3D(dst_image_target, dst_level, 0, 0, 0, shadow->width, shadow->height,
                    shadow->depth, dst_format, shadow->type, NULL));
            break;
        case GL_TEXTURE_1D_ARRAY:
            gl_info->gl_ops.gl.p_glTexSubImage2D(dst_image_target, dst_level, 0, 0, shadow->width, shadow->depth,
                    dst_format, shadow->type, NULL);
            break;
        default:
            gl_info->gl_ops.gl.p_glTexSubImage2D(dst_image_target, dst_level, 0, 0, shadow->width, shadow->height,
                    dst_format, shadow->type, NULL);
            break;
    }
    wined3d_context_gl_bind_bo(context_gl, GL_PIXEL_UNPACK_BUFFER, 0);
    context_invalidate_compute_state(&context_gl->c, STATE_COMPUTE_SHADER_RESOURCE_BINDING);
    context_invalidate_state(&context_gl->c, STATE_GRAPHICS_SHADER_RESOURCE_BINDING);
    checkGLcall("shadow texture copy");
    if (to_shadow && TRACE_ON(d3d_cl))
        cl_shadow_trace_fill(context_gl, shadow, false);
}

/* WINESKIN: OpenGL objects whose deletion waits for OpenCL work (unix_cl_forget's "deferred"):
 * deleted, with a context of their device current, once unix_cl_collect has reported them. */
struct cl_deferred_delete
{
    struct list entry;
    struct wined3d_device *device;
    UINT32 id;
    GLuint name;
    bool texture, collected;
};
static struct list cl_deferred_deletes = LIST_INIT(cl_deferred_deletes);

static void cl_collect_deferred(struct wined3d_context_gl *context_gl, bool wait)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct cl_deferred_delete *deferred, *next;
    struct wined3d_cl_collect_params params;
    unsigned int i;

    EnterCriticalSection(&cl_shadows_cs);
    if (list_empty(&cl_deferred_deletes))
    {
        LeaveCriticalSection(&cl_shadows_cs);
        return;
    }
    do
    {
        params.wait = wait;
        params.count = 0;
        WINE_UNIX_CALL(unix_cl_collect, &params);
        for (i = 0; i < params.count; ++i)
        {
            LIST_FOR_EACH_ENTRY(deferred, &cl_deferred_deletes, struct cl_deferred_delete, entry)
            {
                if (deferred->id == params.ids[i])
                    deferred->collected = true;
            }
        }
    } while (params.count == ARRAY_SIZE(params.ids));
    LIST_FOR_EACH_ENTRY_SAFE(deferred, next, &cl_deferred_deletes, struct cl_deferred_delete, entry)
    {
        if (!deferred->collected || deferred->device != context_gl->c.device)
            continue;
        if (deferred->texture)
            gl_info->gl_ops.gl.p_glDeleteTextures(1, &deferred->name);
        else
            GL_EXTCALL(glDeleteBuffers(1, &deferred->name));
        list_remove(&deferred->entry);
        free(deferred);
    }
    checkGLcall("delete deferred objects");
    LeaveCriticalSection(&cl_shadows_cs);
}

/* Returns whether the object's deletion has been taken over (see struct cl_deferred_delete): the
 * caller then leaves the object alone. */
bool wined3d_cl_forget_gl_object(bool texture, GLuint name)
{
    struct wined3d_context_gl *current_gl;
    struct wined3d_cl_forget_params params;

    if (!cl_used || !name)
        return false;
    if ((current_gl = wined3d_context_gl_get_current()))
        cl_collect_deferred(current_gl, false);
    /* The caller's context is current; "name" is its device's. */
    if (texture)
    {
        struct wined3d_context_gl *context_gl;
        struct cl_shadow *shadow, *next;

        if ((context_gl = wined3d_context_gl_get_current()))
        {
            EnterCriticalSection(&cl_shadows_cs);
            LIST_FOR_EACH_ENTRY_SAFE(shadow, next, &cl_shadows, struct cl_shadow, entry)
            {
                if (shadow->device == context_gl->c.device && shadow->source == name)
                    cl_shadow_destroy(context_gl, shadow);
            }
            LeaveCriticalSection(&cl_shadows_cs);
        }
    }
    /* Waiting counter operations may write the buffer. */
    if (!texture)
    {
        struct wined3d_context_gl *context_gl;

        if ((context_gl = wined3d_context_gl_get_current()))
            cl_emit_counter_ops(context_gl);
    }
    params.group = cl_current_group();
    params.type = texture ? WINED3D_CL_OBJECT_TEXTURE : WINED3D_CL_OBJECT_BUFFER;
    params.name = name;
    params.deferred = 0;
    WINE_UNIX_CALL(unix_cl_forget, &params);
    if (params.deferred)
    {
        struct cl_deferred_delete *deferred;

        if (current_gl && (deferred = calloc(1, sizeof(*deferred))))
        {
            deferred->device = current_gl->c.device;
            deferred->id = params.deferred;
            deferred->name = name;
            deferred->texture = texture;
            EnterCriticalSection(&cl_shadows_cs);
            list_add_tail(&cl_deferred_deletes, &deferred->entry);
            LeaveCriticalSection(&cl_shadows_cs);
            return true;
        }
        /* Nothing to keep the object with: wait for the work now. */
        {
            struct wined3d_cl_collect_params collect = {.wait = 1};

            do WINE_UNIX_CALL(unix_cl_collect, &collect);
            while (collect.count == ARRAY_SIZE(collect.ids));
        }
    }
    return false;
}

/* Releases the shadows, kernels and OpenCL memory objects of the device whose
 * context is current, before its OpenGL contexts are destroyed. */
void wined3d_cl_release_device(struct wined3d_context_gl *context_gl)
{
    struct wined3d_cl_release_context_params params = {.group = (ULONG_PTR)context_gl->c.device};
    struct cl_shadow *shadow, *next;
    struct cl_clear_kernels *clear;
    unsigned int i;

    cl_record_stop(context_gl->c.device);
    if (!cl_used)
        return;
    EnterCriticalSection(&cl_shadows_cs);
    LIST_FOR_EACH_ENTRY_SAFE(shadow, next, &cl_shadows, struct cl_shadow, entry)
    {
        if (shadow->device == context_gl->c.device)
            cl_shadow_destroy(context_gl, shadow);
    }
    cl_collect_deferred(context_gl, true); /* WINESKIN: the device's objects go before its contexts */
    if ((clear = cl_get_clear_kernels(context_gl->c.device, false)))
    {
        for (i = 0; i < ARRAY_SIZE(clear->kernels); ++i)
        {
            wined3d_cl_release_kernel(clear->kernels[i]);
            wined3d_cl_release_kernel(clear->stores[i]); /* WINESKIN */
        }
        list_remove(&clear->entry);
        free(clear);
    }
    LeaveCriticalSection(&cl_shadows_cs);
    WINE_UNIX_CALL(unix_cl_release_context, &params);
}


/* The OpenCL image of a texture view: the OpenGL target and level it is made
 * from (a shadow's, for a format OpenCL can't share), its kind, and its
 * information argument. */
struct cl_texture_view
{
    GLuint name;
    GLenum target;
    unsigned int level;
    uint8_t kind;
    uint32_t info[8];
    struct cl_shadow *shadow;
    struct wined3d_texture_gl *texture_gl;
};

static bool cl_get_texture_view(struct wined3d_context_gl *context_gl, struct wined3d_resource *resource,
        const struct wined3d_view_desc *desc, bool uav, struct cl_texture_view *view)
{
    struct wined3d_texture_gl *texture_gl = wined3d_texture_gl(texture_from_resource(resource));
    struct wined3d_texture *texture = &texture_gl->t;
    unsigned int level = desc->u.texture.level_idx, layers;
    enum wined3d_cl_image_dim dim;
    bool volume, layered, multisample, shareable, srgb;

    memset(view, 0, sizeof(*view));
    view->texture_gl = texture_gl;
    view->name = wined3d_texture_gl_get_texture_name(texture_gl, &context_gl->c, FALSE);
    view->target = texture_gl->target;
    view->level = level;
    layers = desc->u.texture.layer_count;

    switch (texture_gl->target)
    {
        case GL_TEXTURE_1D: dim = WINED3D_CL_IMAGE_1D; break;
        case GL_TEXTURE_1D_ARRAY: dim = WINED3D_CL_IMAGE_1D_ARRAY; break;
        case GL_TEXTURE_2D:
        case GL_TEXTURE_RECTANGLE_ARB: dim = WINED3D_CL_IMAGE_2D; break;
        case GL_TEXTURE_2D_ARRAY: dim = WINED3D_CL_IMAGE_2D_ARRAY; break;
        case GL_TEXTURE_3D: dim = WINED3D_CL_IMAGE_3D; break;
        case GL_TEXTURE_2D_MULTISAMPLE: dim = WINED3D_CL_IMAGE_2D_MSAA; break;
        case GL_TEXTURE_2D_MULTISAMPLE_ARRAY: dim = WINED3D_CL_IMAGE_2D_ARRAY_MSAA; break;
        case GL_TEXTURE_CUBE_MAP:
            /* OpenCL images of cube textures are single faces. */
            if (layers > 1)
                FIXME("Using face %u of a %u-face cube view.\n", desc->u.texture.layer_idx, layers);
            view->target = GL_TEXTURE_CUBE_MAP_POSITIVE_X + desc->u.texture.layer_idx % 6;
            dim = WINED3D_CL_IMAGE_2D;
            layers = 1;
            break;
        default:
            FIXME("Unhandled texture target %#x.\n", texture_gl->target);
            return false;
    }

    /* Kernels write a 3D texture where OpenCL lacks cl_khr_3d_image_writes
     * (Intel's for HD Graphics 5000) through a 2D array shadow, a layer for
     * each slice of the level. */
    volume = dim == WINED3D_CL_IMAGE_3D;
    layered = volume && uav && !(cl_caps.caps & WINED3D_CL_CAP_3D_WRITES);
    if (layered)
        dim = WINED3D_CL_IMAGE_2D_ARRAY;

    /* Apple's OpenCL compiles kernels for a target without multisample images: a multisample texture is read
     * through a shadow with a layer for each sample (struct cl_shadow), a 2D array. */
    multisample = dim == WINED3D_CL_IMAGE_2D_MSAA || dim == WINED3D_CL_IMAGE_2D_ARRAY_MSAA;
    if (multisample)
        dim = WINED3D_CL_IMAGE_2D_ARRAY;
    view->kind = WINED3D_CL_IMAGE_KIND(dim, cl_texture_channel(texture));
    shareable = cl_gl_format_shareable(wined3d_gl_get_internal_format(&texture->resource,
            wined3d_format_gl(texture->resource.format), false));
    srgb = !uav && wined3d_format_id_is_srgb(desc->format_id);
    if (srgb && multisample)
    {
        /* A multisample texture's texel fetches decode sRGB as its storage does: its decode setting
         * can't be changed, and the shadow gets what they read. */
        FIXME("A kernel reads an sRGB view of a multisample texture as its storage decodes.\n");
        srgb = false;
    }
    if (srgb)
        shareable = false;
    if (layered || multisample || !shareable)
    {
        if (!(view->shadow = cl_get_shadow(context_gl, texture_gl, view->name, view->target, level,
                layered || multisample ? GL_TEXTURE_2D_ARRAY : 0, srgb)))
            return false;
        view->name = view->shadow->name;
        view->target = view->shadow->target;
        view->level = 0;
        if (shareable)
            ;
        else if (view->shadow->internal == GL_RGBA32UI)
            view->kind = WINED3D_CL_IMAGE_KIND(dim, WINED3D_CL_CHANNEL_UINT);
        else if (view->shadow->internal == GL_RGBA32I)
            view->kind = WINED3D_CL_IMAGE_KIND(dim, WINED3D_CL_CHANNEL_INT);
        else
            view->kind = WINED3D_CL_IMAGE_KIND(dim, WINED3D_CL_CHANNEL_FLOAT);
    }
    view->info[0] = wined3d_texture_get_level_width(texture, level);
    view->info[1] = wined3d_texture_get_level_height(texture, level);
    if (volume)
    {
        unsigned int depth = wined3d_texture_get_level_depth(texture, level);

        if (uav)
        {
            view->info[4] = min(desc->u.texture.layer_idx, depth);
            view->info[2] = min(layers, depth - view->info[4]);
        }
        else
        {
            view->info[2] = depth;
        }
    }
    else
    {
        view->info[2] = layers;
        /* A view of a multisample texture that isn't an array has layer 0. */
        if (dim == WINED3D_CL_IMAGE_1D_ARRAY || (dim == WINED3D_CL_IMAGE_2D_ARRAY
                && (!multisample || texture_gl->target == GL_TEXTURE_2D_MULTISAMPLE_ARRAY)))
            view->info[4] = desc->u.texture.layer_idx;
    }
    view->info[3] = uav ? 1 : desc->u.texture.level_count;
    view->info[5] = max(texture->resource.multisample_type, 1);
    return true;
}

/* Runs a kernel. OpenGL objects the Unix side has not seen yet are bound and
 * registered with it first; see struct wined3d_cl_register_params. */
static uint64_t cl_counter_ops_kernel(struct wined3d_device *device)
{
    struct cl_clear_kernels *kernels = cl_get_clear_kernels(device, false);

    return kernels ? kernels->counter_ops : 0;
}

static NTSTATUS cl_run_kernel(struct wined3d_context_gl *context_gl, struct wined3d_cl_dispatch_params *params)
{
    struct wined3d_cl_arg *args = (struct wined3d_cl_arg *)(ULONG_PTR)params->args;
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct wined3d_cl_register_params reg;
    NTSTATUS status, reg_status;
    bool textures = false;
    unsigned int i;
    GLenum target;

    params->group = (ULONG_PTR)context_gl->c.device;
    cl_record_poll();
    if (cl_used && params->kernel != cl_counter_ops_kernel(context_gl->c.device))
        cl_emit_counter_ops(context_gl);
    if ((status = WINE_UNIX_CALL(unix_cl_dispatch, params)) != STATUS_OBJECT_NAME_NOT_FOUND)
        return status;

    for (i = 0; i < params->arg_count; ++i)
    {
        if (args[i].status != WINED3D_CL_UNREGISTERED)
            continue;

        reg.group = params->group;
        reg.name = args[i].gl_name;
        reg.target = args[i].gl_target;
        reg.level = args[i].level;
        if (args[i].type == WINED3D_CL_ARG_GL_BUFFER)
        {
            reg.type = WINED3D_CL_OBJECT_BUFFER;
            wined3d_context_gl_bind_bo(context_gl, GL_COPY_READ_BUFFER, reg.name);
            reg_status = WINE_UNIX_CALL(unix_cl_register, &reg);
            wined3d_context_gl_bind_bo(context_gl, GL_COPY_READ_BUFFER, 0);
        }
        else
        {
            reg.type = WINED3D_CL_OBJECT_TEXTURE;
            target = reg.target >= GL_TEXTURE_CUBE_MAP_POSITIVE_X && reg.target <= GL_TEXTURE_CUBE_MAP_NEGATIVE_Z
                    ? GL_TEXTURE_CUBE_MAP : reg.target;
            wined3d_context_gl_bind_texture(context_gl, target, reg.name);
            reg_status = WINE_UNIX_CALL(unix_cl_register, &reg);
            textures = true;
        }
        if (reg_status)
            FIXME("OpenGL object %u (argument %u, target %#x, level %u) can't be shared with OpenCL, status %#lx.\n",
                    reg.name, i, reg.target, reg.level, reg_status);
    }
    if (textures)
    {
        wined3d_context_gl_bind_texture(context_gl, GL_NONE, 0);
        context_invalidate_compute_state(&context_gl->c, STATE_COMPUTE_SHADER_RESOURCE_BINDING);
        context_invalidate_state(&context_gl->c, STATE_GRAPHICS_SHADER_RESOURCE_BINDING);
    }
    checkGLcall("register OpenGL objects with OpenCL");

    return WINE_UNIX_CALL(unix_cl_dispatch, params);
}

static void cl_arg_gl_buffer(struct wined3d_cl_arg *arg, struct wined3d_bo_gl *bo_gl)
{
    arg->type = WINED3D_CL_ARG_GL_BUFFER;
    arg->gl_name = bo_gl->id;
}

static LONG cl_serial;

uint32_t wined3d_cl_new_serial(void)
{
    uint32_t serial;

    /* 0 is no buffer object's serial: see cl_cb_host_data(). */
    while (!(serial = InterlockedIncrement(&cl_serial)));
    return serial;
}

/* Constant buffers reach kernels as copies of their contents in system
 * memory (WINED3D_CL_ARG_HOST_DATA) rather than as OpenGL buffers: games
 * write a constant buffer before nearly every dispatch, each write may move
 * the OpenGL buffer to a new data store, and an OpenCL memory object for the
 * new store costs a search through all of the share group's buffers
 * (Bit.Trip Rerunner has some 30000). A buffer object of at most this size
 * gets a mirror of its contents (struct wined3d_bo) when a dispatch first
 * uses it as a constant buffer; the mirror is current from the next write of
 * the whole buffer from system memory on, and partial writes keep it so.
 * Until then the dispatch uses the OpenGL buffer. */
#define CL_MIRROR_MAX_SIZE 0x10000

void wined3d_cl_update_mirror(struct wined3d_bo *bo, size_t bo_size, uint32_t old_serial, size_t offset,
        const void *data, unsigned int range_count, const struct wined3d_range *ranges, bool whole)
{
    unsigned int i;

    if (!bo->cl_mirror || offset > bo_size)
        return;
    if (!whole && range_count == 1 && !offset && !ranges[0].offset && ranges[0].size >= bo_size)
        whole = true;
    if (whole)
    {
        memcpy(bo->cl_mirror, (const BYTE *)data, bo_size - offset);
        bo->cl_mirror_serial = offset ? 0 : bo->cl_serial;
        return;
    }
    if (bo->cl_mirror_serial != old_serial || !old_serial)
        return;
    for (i = 0; i < range_count; ++i)
    {
        if (ranges[i].offset + ranges[i].size > bo_size - offset)
        {
            bo->cl_mirror_serial = 0;
            return;
        }
        memcpy((BYTE *)bo->cl_mirror + offset + ranges[i].offset, (const BYTE *)data + ranges[i].offset,
                ranges[i].size);
    }
    bo->cl_mirror_serial = bo->cl_serial;
}

/* The current contents of a buffer's buffer object in system memory, or NULL
 * when the OpenGL buffer must serve. */
static const BYTE *cl_buffer_mirror(const struct wined3d_buffer *buffer)
{
    struct wined3d_bo_gl *bo_gl;
    struct wined3d_bo *bo;

    if (!(bo = buffer->buffer_object))
        return NULL;
    bo_gl = wined3d_bo_gl(bo);
    if (bo_gl->size > CL_MIRROR_MAX_SIZE)
        return NULL;
    if (!bo->cl_mirror)
    {
        if ((bo->cl_mirror = malloc(bo_gl->size)))
            bo->cl_mirror_serial = 0;
        return NULL;
    }
    if (bo->cl_mirror_serial != bo->cl_serial)
        return NULL;
    return bo->cl_mirror;
}

/* The current contents of constant buffer "slot" in system memory, and how
 * many bytes of it a dispatch passes; NULL when the OpenGL buffer must serve. */
static const void *cl_cb_host_data(const struct wined3d_state *state, const struct wined3d_shader_reg_maps *reg_maps,
        unsigned int slot, uint32_t *size)
{
    const struct wined3d_constant_buffer_state *cb = &state->cb[WINED3D_SHADER_TYPE_COMPUTE][slot];
    const BYTE *mirror;
    size_t bo_size;

    if (!cb->buffer || !(mirror = cl_buffer_mirror(cb->buffer)))
        return NULL;
    bo_size = wined3d_bo_gl(cb->buffer->buffer_object)->size;
    if (cb->offset >= bo_size)
        return NULL;
    *size = min(bo_size - cb->offset, reg_maps->cb_sizes[slot] * 16);
    if (cb->size)
        *size = min(*size, cb->size);
    return mirror + cb->offset;
}

/* WINESKIN: for glsl_cs_ps.h, which reads offsets of addresses from constant buffers. */
const void *wined3d_cl_cb_host_data(const struct wined3d_state *state, const struct wined3d_shader_reg_maps *reg_maps,
        unsigned int slot, uint32_t *size)
{
    return cl_cb_host_data(state, reg_maps, slot, size);
}

static void cl_arg_value(struct wined3d_cl_arg *arg, const void *data, unsigned int size)
{
    arg->type = WINED3D_CL_ARG_VALUE;
    arg->size = size;
    memcpy(arg->data, data, size);
}

static bool cl_read_indirect_args(struct wined3d_context_gl *context_gl, const struct wined3d_state *state,
        const struct wined3d_indirect_dispatch_parameters *indirect, uint32_t *counts)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct wined3d_buffer *buffer = indirect->buffer;
    struct wined3d_bo_gl *bo_gl;

    wined3d_cl_flush_batch_for_op(context_gl->c.device, CL_FLUSH_FOR_INDIRECT, false);
    wined3d_cl_finish();
    wined3d_buffer_load_location(buffer, &context_gl->c, WINED3D_LOCATION_BUFFER);
    if (!buffer->buffer_object)
    {
        ERR("Indirect argument buffer %p has no buffer object.\n", buffer);
        return false;
    }
    bo_gl = wined3d_bo_gl(buffer->buffer_object);
    wined3d_context_gl_bind_bo(context_gl, bo_gl->binding, bo_gl->id);
    GL_EXTCALL(glGetBufferSubData(bo_gl->binding, bo_gl->b.buffer_offset + indirect->offset,
            3 * sizeof(*counts), counts));
    wined3d_context_gl_bind_bo(context_gl, bo_gl->binding, 0);
    checkGLcall("read indirect dispatch arguments");
    return true;
}

/* The open batch is enqueued before OpenGL loads a buffer or texture for a
 * dispatch: the batch may use it. */
static void cl_flush_for_buffer(struct wined3d_context_gl *context_gl, const struct wined3d_buffer *buffer, bool write)
{
    if (!(buffer->locations & WINED3D_LOCATION_BUFFER)
            || (write && buffer->buffer_object && buffer->buffer_object->refcount > 1))
        wined3d_cl_flush_batch_for_op(context_gl->c.device, CL_FLUSH_FOR_BUFFER, false);
}

static void cl_flush_for_texture(struct wined3d_context_gl *context_gl, const struct wined3d_texture *texture)
{
    unsigned int i, count = texture->level_count * texture->layer_count;

    if (texture->flags & WINED3D_TEXTURE_RGB_VALID)
        return;
    for (i = 0; i < count; ++i)
    {
        if (!(texture->sub_resources[i].locations & WINED3D_LOCATION_TEXTURE_RGB))
        {
            wined3d_cl_flush_batch_for_op(context_gl->c.device, CL_FLUSH_FOR_TEXTURE,
                    wined3d_cl_words_dirty(context_gl->c.device, &texture->resource));
            return;
        }
    }
}

/* WINESKIN: indirect dispatches without reading the group counts back. Reading them waits for
 * the GPU to finish everything queued (Stray's command stream spent 38% of its time there, CPU and
 * GPU taking turns). A kernel built for it (wined3d_cl_kernel_key.indirect) reads the counts
 * itself and runs every thread group in however many work groups it is launched with, so the
 * number launched only sets how parallel the dispatch is: twice the total a read-back last saw
 * for the shader, and enough for 16384 threads, between 16 and 4096. A shader's dispatch reads
 * the counts back, as a direct dispatch, the first time and every CL_INDIRECT_REFRESH dispatches
 * after that, and whenever the kernel is not there to run. A thread group split into several work groups (shader_cl_split_groups())
 * is that many units to the kernel, and its launch is a row of work groups too. A shader keeps its
 * entry until 256 other shaders have been dispatched indirectly since its last dispatch: Nex Machina
 * dispatches 31 shaders indirectly a frame, and with 16 entries nearly every dispatch read back. */
#define CL_INDIRECT_REFRESH 64
static struct
{
    const struct wined3d_shader *shader;
    unsigned int total, age;
    uint64_t last; /* cl_indirect_clock at its last dispatch; 0 for an unused entry */
}
cl_indirect_seen[256];
static uint64_t cl_indirect_clock;

static unsigned int cl_indirect_slot(const struct wined3d_shader *shader)
{
    unsigned int i, oldest = 0;

    ++cl_indirect_clock;
    for (i = 0; i < ARRAY_SIZE(cl_indirect_seen); ++i)
    {
        if (cl_indirect_seen[i].shader == shader)
        {
            cl_indirect_seen[i].last = cl_indirect_clock;
            return i;
        }
        if (cl_indirect_seen[i].last < cl_indirect_seen[oldest].last)
            oldest = i;
    }
    cl_indirect_seen[oldest].shader = shader;
    cl_indirect_seen[oldest].total = 0;
    cl_indirect_seen[oldest].age = CL_INDIRECT_REFRESH;
    cl_indirect_seen[oldest].last = cl_indirect_clock;
    return oldest;
}

static bool cl_dispatch_compute(struct wined3d_context_gl *context_gl, const struct wined3d_state *state,
        const struct wined3d_dispatch_parameters *parameters, bool read_back);

bool wined3d_cl_dispatch_compute(struct wined3d_context_gl *context_gl, const struct wined3d_state *state,
        const struct wined3d_dispatch_parameters *parameters)
{
    return cl_dispatch_compute(context_gl, state, parameters, false);
}

/* WINESKIN: the kernel that copies the written tiles of a buffer of the texels of an image of "kind" back to it
 * (wined3d_cl_texture_words.store_kernel, WINED3D_CL_TILE_*); 0 if there is none: the whole buffer goes back. */
static uint64_t cl_get_store_kernel(struct wined3d_device *device, uint8_t kind)
{
    struct cl_clear_kernels *kernels;

    if (!(kernels = cl_get_clear_kernels(device, true)))
        return 0;
    if (!kernels->stores[kind] && !kernels->stores_failed[kind]
            && !wined3d_glsl_build_cl_store_kernel(kind, &kernels->stores[kind]))
        kernels->stores_failed[kind] = true;
    return kernels->stores[kind];
}

/* WINESKIN: whether the buffer of an OpenCL image's texels (WINED3D_CL_ARG_GL_TEXTURE_WORDS) holds them as
 * texture "texture" is at content serial "serial": the image is the one a dispatch last left them in, and
 * nothing has written the texture since. */
static bool cl_texels_current(const struct wined3d_texture *texture, const struct cl_texture_view *image,
        uint32_t serial)
{
    return image->name && image->name == texture->cl_words_name && image->target == texture->cl_words_target
            && image->level == texture->cl_words_level && texture->cl_words_serial == serial;
}

/* WINESKIN: whether a kernel loads texture shader resource view "idx" from the buffer of its texels
 * (wined3d_cl_kernel_key.srv_texels): the view has one level, the shader only loads from it (no sampler
 * reaches it, "sampled"), and the buffer holds the texels of the view's image as they are. */
static bool cl_srv_reaches_texels(const struct wined3d_shader_reg_maps *reg_maps, unsigned int idx,
        const uint32_t *sampled, const struct wined3d_shader_resource_view *view, const struct cl_texture_view *image)
{
    const struct wined3d_texture *texture = texture_from_resource(view->resource);

    switch (reg_maps->resource_info[idx].type)
    {
        case WINED3D_SHADER_RESOURCE_TEXTURE_1D:
        case WINED3D_SHADER_RESOURCE_TEXTURE_1DARRAY:
        case WINED3D_SHADER_RESOURCE_TEXTURE_2D:
        case WINED3D_SHADER_RESOURCE_TEXTURE_2DARRAY:
        case WINED3D_SHADER_RESOURCE_TEXTURE_3D:
            break;
        default:
            return false;
    }
    return !(sampled[idx / 32] & (1u << (idx % 32))) && view->desc.u.texture.level_count == 1
            && cl_texels_current(texture, image, texture->content_serial);
}

/* WINESKIN: for comparisons, WINESKIN_CL_NO_FIRST_LEVEL=1 has kernels select levels at run time wherever
 * they read a texture view at a level of detail (wined3d_cl_kernel_key.srv_one_level). */
#define CL_KEY_NO_FIRST_LEVEL 0x1
static int cl_key_options = -1;

static bool cl_dispatch_compute(struct wined3d_context_gl *context_gl, const struct wined3d_state *state,
        const struct wined3d_dispatch_parameters *parameters, bool read_back)
{
    struct wined3d_shader *shader = state->shader[WINED3D_SHADER_TYPE_COMPUTE];
    struct wined3d_unordered_access_view * const *uavs = state->unordered_access_view[WINED3D_PIPELINE_COMPUTE];
    struct cl_texture_view srv_images[MAX_SHADER_RESOURCE_VIEWS], uav_images[MAX_UNORDERED_ACCESS_VIEWS];
    struct wined3d_cl_texture_words words[MAX_UNORDERED_ACCESS_VIEWS]; /* WINESKIN */
    uint32_t srv_serial[MAX_SHADER_RESOURCE_VIEWS], sampled[MAX_SHADER_RESOURCE_VIEWS / 32]; /* WINESKIN */
    const struct wined3d_shader_thread_group_size *group_size;
    const struct wined3d_shader_reg_maps *reg_maps;
    struct wined3d_cl_dispatch_params params;
    const struct wined3d_cl_kernel *kernel;
    struct wined3d_cl_kernel_key key;
    struct wined3d_cl_arg *args;
    struct wined3d_buffer *buffer;
    uint32_t counts[3];
    unsigned int i;
    NTSTATUS status;
    bool gpu_counts = false; /* WINESKIN: see cl_indirect_seen */
    unsigned int seen = 0;

    if (!wined3d_cl_available(context_gl))
        return false;
    cl_used = true;
    cl_collect_deferred(context_gl, false); /* WINESKIN */
    if (wined3d_gl_frame_dump_active)
        wined3d_cl_flush_batch(context_gl->c.device);

    reg_maps = &shader->reg_maps;
    group_size = &shader->u.cs.thread_group_size;

    if (parameters->indirect)
    {
        seen = cl_indirect_slot(shader);
        if (!read_back && cl_batch_enabled() && cl_indirect_seen[seen].age < CL_INDIRECT_REFRESH)
        {
            unsigned int launch = 16, threads = group_size->x * group_size->y * group_size->z;

            ++cl_indirect_seen[seen].age;
            /* At least enough work groups to fill the GPU, 16384 threads: the counts grow between read-backs
             * (a launch of 1,024 threads for a Nex Machina shader of 64-thread groups takes 3.7 ms), and a work
             * group past the last thread group ends at once. */
            while (launch < 4096 && (launch < 2 * cl_indirect_seen[seen].total || launch * threads < 16384))
                launch *= 2;
            counts[0] = launch;
            counts[1] = counts[2] = 1;
            gpu_counts = true;
        }
        else
        {
            if (!cl_read_indirect_args(context_gl, state, &parameters->u.indirect, counts))
                return true;
            if (!read_back)
            {
                UINT64 total = (UINT64)counts[0] * counts[1] * counts[2];

                cl_indirect_seen[seen].total = min(total, 0x7fffffff);
                cl_indirect_seen[seen].age = 0;
            }
        }
    }
    else
    {
        counts[0] = parameters->u.direct.group_count_x;
        counts[1] = parameters->u.direct.group_count_y;
        counts[2] = parameters->u.direct.group_count_z;
    }
    TRACE("Dispatching %ux%ux%u groups of %ux%ux%u threads of compute shader %p.\n",
            counts[0], counts[1], counts[2], group_size->x, group_size->y, group_size->z, shader);
    if (!counts[0] || !counts[1] || !counts[2])
        return true;

    /* Load the resources into their OpenGL locations, and choose the kernel
     * for the image kinds bound. */
    memset(&key, 0, sizeof(key));
    key.indirect = gpu_counts; /* WINESKIN */
    if (cl_key_options < 0)
        cl_key_options = getenv("WINESKIN_CL_NO_FIRST_LEVEL") ? CL_KEY_NO_FIRST_LEVEL : 0;
    /* WINESKIN: see wined3d_cl_kernel_key.srv_one_level. */
    for (i = 0; i < ARRAY_SIZE(reg_maps->resource_info) && !(cl_key_options & CL_KEY_NO_FIRST_LEVEL); ++i)
    {
        const struct wined3d_shader_resource_view *view = state->shader_resource_view[WINED3D_SHADER_TYPE_COMPUTE][i];

        if (reg_maps->resource_info[i].type > WINED3D_SHADER_RESOURCE_BUFFER && (!view
                || view->resource->type == WINED3D_RTYPE_BUFFER || view->desc.u.texture.level_count <= 1))
            key.srv_one_level[i / 32] |= 1u << (i % 32);
    }
    for (i = 0; i < reg_maps->sampler_map.count && !(cl_key_options & CL_KEY_NO_FIRST_LEVEL); ++i)
    {
        unsigned int idx = reg_maps->sampler_map.entries[i].sampler_idx;
        const struct wined3d_sampler *sampler;

        if (idx >= MAX_SAMPLER_OBJECTS)
            continue;
        sampler = state->sampler[WINED3D_SHADER_TYPE_COMPUTE][idx];
        if (!sampler || (sampler->desc.lod_bias == 0.0f && sampler->desc.min_lod <= 0.0f))
            key.lod_zero_samplers |= 1u << idx;
    }
    if (gpu_counts)
    {
        buffer = parameters->u.indirect.buffer;
        cl_flush_for_buffer(context_gl, buffer, false);
        wined3d_buffer_load_location(buffer, &context_gl->c, WINED3D_LOCATION_BUFFER);
        if (!buffer->buffer_object)
            return cl_dispatch_compute(context_gl, state, parameters, true);
        wined3d_context_gl_reference_buffer(context_gl, buffer);
    }
    memset(srv_images, 0, sizeof(srv_images));
    memset(uav_images, 0, sizeof(uav_images));
    memset(words, 0, sizeof(words)); /* WINESKIN */
    for (i = 0; i < WINED3D_MAX_CBS; ++i)
    {
        if (reg_maps->cb_sizes[i] && (buffer = state->cb[WINED3D_SHADER_TYPE_COMPUTE][i].buffer))
        {
            cl_flush_for_buffer(context_gl, buffer, false);
            wined3d_buffer_load_location(buffer, &context_gl->c, WINED3D_LOCATION_BUFFER);
            wined3d_context_gl_reference_buffer(context_gl, buffer);
        }
    }
    /* WINESKIN: the views a sampler reaches (loads and size queries record the default sampler) */
    memset(sampled, 0, sizeof(sampled));
    for (i = 0; i < reg_maps->sampler_map.count; ++i)
    {
        const struct wined3d_shader_sampler_map_entry *entry = &reg_maps->sampler_map.entries[i];

        if (entry->sampler_idx != WINED3D_SAMPLER_DEFAULT && entry->resource_idx < MAX_SHADER_RESOURCE_VIEWS)
            sampled[entry->resource_idx / 32] |= 1u << (entry->resource_idx % 32);
    }
    for (i = 0; i < ARRAY_SIZE(reg_maps->resource_info); ++i)
    {
        struct wined3d_shader_resource_view *view;

        if (!reg_maps->resource_info[i].type || !(view = state->shader_resource_view[WINED3D_SHADER_TYPE_COMPUTE][i]))
            continue;
        if (view->resource->type == WINED3D_RTYPE_BUFFER)
        {
            buffer = buffer_from_resource(view->resource);
            cl_flush_for_buffer(context_gl, buffer, false);
            wined3d_buffer_load_location(buffer, &context_gl->c, WINED3D_LOCATION_BUFFER);
            wined3d_context_gl_reference_buffer(context_gl, buffer);
            key.srv[i] = cl_buffer_key(&reg_maps->resource_info[i], &view->desc, view->format);
        }
        else
        {
            cl_flush_for_texture(context_gl, texture_from_resource(view->resource));
            wined3d_texture_load(texture_from_resource(view->resource), &context_gl->c, FALSE);
            if (cl_get_texture_view(context_gl, view->resource, &view->desc, false, &srv_images[i]))
            {
                struct wined3d_gl_view *gl_view = &wined3d_shader_resource_view_gl(view)->gl_view; /* WINESKIN */

                /* WINESKIN: a view of a depth/stencil texture's stencil reads the view's own texture, RGBA8UI
                 * laid out by the view's component mapping (view_copy_gl.c); it holds the view's levels and
                 * layers from 0. */
                if (wined3d_gl_view_copy_holds_stencil(gl_view)
                        && gl_view->target == wined3d_texture_gl(texture_from_resource(view->resource))->target)
                {
                    if (view->component_mapping_set)
                        wined3d_gl_view_copy_set_mapping(gl_view, view->component_mapping);
                    wined3d_gl_view_load_copy(gl_view, context_gl);
                    srv_images[i].shadow = NULL;
                    srv_images[i].name = gl_view->name;
                    srv_images[i].target = gl_view->target;
                    srv_images[i].level = 0;
                    srv_images[i].info[4] = 0;
                    srv_images[i].kind = WINED3D_CL_IMAGE_KIND(WINED3D_CL_IMAGE_KIND_DIM(srv_images[i].kind),
                            WINED3D_CL_CHANNEL_UINT);
                }
                /* WINESKIN: a view of a plane of a planar texture reads the plane's texture, or its own for a
                 * plane viewed as integers (struct wined3d_texture_gl, view_copy_gl.c). */
                if ((view->resource->format->attrs & WINED3D_FORMAT_ATTR_PLANAR) && gl_view->name)
                {
                    const struct wined3d_format *format = view->resource->format;
                    bool uv = view->format->typeless_id == format->plane_formats[1]->typeless_id;
                    bool integer = !!(view->format->attrs & WINED3D_FORMAT_ATTR_INTEGER);

                    if (gl_view->copy)
                        wined3d_gl_view_load_copy(gl_view, context_gl);
                    if (srv_images[i].shadow || !cl_gl_format_shareable(wined3d_format_gl(view->format)->internal))
                        FIXME("OpenCL does not share the texture of a %s plane.\n", debug_d3dformat(view->format->id));
                    srv_images[i].shadow = NULL;
                    srv_images[i].name = gl_view->name;
                    srv_images[i].target = gl_view->target;
                    srv_images[i].level = 0;
                    srv_images[i].info[0] = view->resource->width / (uv ? format->uv_width : 1);
                    srv_images[i].info[1] = view->resource->height / (uv ? format->uv_height : 1);
                    srv_images[i].kind = WINED3D_CL_IMAGE_KIND(WINED3D_CL_IMAGE_2D,
                            integer ? WINED3D_CL_CHANNEL_UINT : WINED3D_CL_CHANNEL_FLOAT);
                }
                key.srv[i] = srv_images[i].kind;
                if (cl_srv_reaches_texels(reg_maps, i, sampled, view, &srv_images[i])) /* WINESKIN */
                {
                    key.srv_texels[i / 32] |= 1u << (i % 32);
                    srv_serial[i] = texture_from_resource(view->resource)->content_serial;
                }
                if (srv_images[i].shadow)
                    cl_shadow_copy(context_gl, srv_images[i].shadow, srv_images[i].texture_gl, true);
            }
        }
    }
    for (i = 0; i < MAX_UNORDERED_ACCESS_VIEWS; ++i)
    {
        struct wined3d_unordered_access_view *view;

        if (!reg_maps->uav_resource_info[i].type || !(view = uavs[i]))
            continue;
        if (view->resource->type == WINED3D_RTYPE_BUFFER)
        {
            buffer = buffer_from_resource(view->resource);
            cl_flush_for_buffer(context_gl, buffer, true);
            wined3d_buffer_acquire_bo_for_write(buffer, &context_gl->c);
            wined3d_buffer_load_location(buffer, &context_gl->c, WINED3D_LOCATION_BUFFER);
            wined3d_unordered_access_view_invalidate_location(view, ~WINED3D_LOCATION_BUFFER);
            wined3d_context_gl_reference_buffer(context_gl, buffer);
            key.uav[i] = cl_buffer_key(&reg_maps->uav_resource_info[i], &view->desc, view->format);
        }
        else
        {
            struct wined3d_texture *texture = texture_from_resource(view->resource);

            words[i].serial_before = texture->content_serial; /* WINESKIN */
            cl_flush_for_texture(context_gl, texture_from_resource(view->resource));
            wined3d_texture_load(texture_from_resource(view->resource), &context_gl->c, FALSE);
            if (cl_get_texture_view(context_gl, view->resource, &view->desc, true, &uav_images[i]))
            {
                key.uav[i] = uav_images[i].kind;
                /* WINESKIN: a view of an image whose texels the buffer holds as they are is reached there
                 * too: through the image, the texels would go back to it first, and the next dispatch through
                 * the buffer would copy them out again (Nex Machina's 512x512x512 voxel texture, 7-20 ms of
                 * the GPU each way, every frame). */
                if (!wined3d_cl_uav_texel_buffer(reg_maps, i)
                        && cl_texels_current(texture, &uav_images[i], words[i].serial_before))
                    key.uav_texels[i / 32] |= 1u << (i % 32);
                if (uav_images[i].shadow)
                    cl_shadow_copy(context_gl, uav_images[i].shadow, uav_images[i].texture_gl, true);
            }
            /* After the shadow has taken what the texture held. */
            wined3d_unordered_access_view_invalidate_location(view, ~WINED3D_LOCATION_TEXTURE_RGB);
            /* WINESKIN */
            words[i].serial_after = texture->content_serial;
            words[i].atomic = !!(reg_maps->uav_atomic_mask & ((uint64_t)1 << i));
            words[i].read_only = 0;
            words[i].store_kernel = 0;
            if (wined3d_cl_uav_reaches_texels(reg_maps, &key, i))
            {
                words[i].store_kernel = cl_get_store_kernel(context_gl->c.device, uav_images[i].kind);
                texture->cl_words_serial = texture->content_serial;
                texture->cl_words_name = uav_images[i].name;
                texture->cl_words_target = uav_images[i].target;
                texture->cl_words_level = uav_images[i].level;
            }
        }
    }
    /* Unbound texture slots take a null image of the kind the shader declares. */
    for (i = 0; i < ARRAY_SIZE(reg_maps->resource_info); ++i)
    {
        if (reg_maps->resource_info[i].type > WINED3D_SHADER_RESOURCE_BUFFER && !key.srv[i])
            key.srv[i] = WINED3D_CL_IMAGE_KIND(WINED3D_CL_IMAGE_2D, WINED3D_CL_CHANNEL_FLOAT);
    }
    for (i = 0; i < MAX_UNORDERED_ACCESS_VIEWS; ++i)
    {
        if (reg_maps->uav_resource_info[i].type > WINED3D_SHADER_RESOURCE_BUFFER && !key.uav[i])
            key.uav[i] = WINED3D_CL_IMAGE_KIND(WINED3D_CL_IMAGE_2D, WINED3D_CL_CHANNEL_FLOAT);
    }

    if (!(kernel = wined3d_glsl_get_cl_kernel(context_gl, shader, &key)))
    {
        /* WINESKIN: without the kernel that reads its counts, they are read back */
        if (gpu_counts)
            return cl_dispatch_compute(context_gl, state, parameters, true);
        return true;
    }

    if (!(args = calloc(kernel->binding_count, sizeof(*args))))
        return true;

    for (i = 0; i < kernel->binding_count; ++i)
    {
        const struct wined3d_cl_binding *binding = &kernel->bindings[i];
        struct wined3d_cl_arg *arg = &args[i];
        unsigned int slot = binding->slot;

        switch (binding->type)
        {
            case WINED3D_CL_BINDING_CB:
            {
                const struct wined3d_constant_buffer_state *cb = &state->cb[WINED3D_SHADER_TYPE_COMPUTE][slot];
                const void *data;
                UINT64 ptr;

                if ((data = cl_cb_host_data(state, reg_maps, slot, &arg->size)))
                {
                    arg->type = WINED3D_CL_ARG_HOST_DATA;
                    ptr = (ULONG_PTR)data;
                    memcpy(arg->data, &ptr, sizeof(ptr));
                }
                else if (cb->buffer && cb->buffer->buffer_object)
                    cl_arg_gl_buffer(arg, wined3d_bo_gl(cb->buffer->buffer_object));
                else
                    arg->type = WINED3D_CL_ARG_NULL_BUFFER;
                break;
            }

            case WINED3D_CL_BINDING_CB_OFFSET:
            {
                const struct wined3d_constant_buffer_state *cb = &state->cb[WINED3D_SHADER_TYPE_COMPUTE][slot];
                uint32_t offset = 0;

                /* The constant buffer is the argument before; see WINED3D_CL_ARG_HOST_DATA. */
                if (i && args[i - 1].type == WINED3D_CL_ARG_HOST_DATA)
                    offset = 0;
                else if (cb->buffer && cb->buffer->buffer_object)
                    offset = cb->buffer->buffer_object->buffer_offset + cb->offset;
                cl_arg_value(arg, &offset, sizeof(offset));
                break;
            }

            case WINED3D_CL_BINDING_SRV:
            case WINED3D_CL_BINDING_SRV_INFO:
            {
                struct wined3d_shader_resource_view *view = state->shader_resource_view[WINED3D_SHADER_TYPE_COMPUTE][slot];
                bool info = binding->type == WINED3D_CL_BINDING_SRV_INFO;
                uint32_t data[8] = {0};

                if (reg_maps->resource_info[slot].type == WINED3D_SHADER_RESOURCE_BUFFER)
                {
                    if (view && view->resource->type == WINED3D_RTYPE_BUFFER
                            && (buffer = buffer_from_resource(view->resource))->buffer_object)
                    {
                        const BYTE *mirror = cl_buffer_mirror(buffer);
                        UINT64 ptr;

                        cl_buffer_view_info(buffer, &view->desc, view->format, data);
                        /* A buffer of at most 64 KiB written from the CPU goes as a
                         * copy of the view's range, like a constant buffer. */
                        if (info && i && args[i - 1].type == WINED3D_CL_ARG_HOST_DATA)
                        {
                            data[0] = 0;
                            cl_arg_value(arg, data, sizeof(data));
                        }
                        else if (info)
                        {
                            cl_arg_value(arg, data, sizeof(data));
                        }
                        else if (mirror && data[1])
                        {
                            arg->type = WINED3D_CL_ARG_HOST_DATA;
                            arg->size = data[1];
                            ptr = (ULONG_PTR)(mirror + data[0] - buffer->buffer_object->buffer_offset);
                            memcpy(arg->data, &ptr, sizeof(ptr));
                        }
                        else
                        {
                            cl_arg_gl_buffer(arg, wined3d_bo_gl(buffer->buffer_object));
                        }
                    }
                    else if (info)
                        cl_arg_value(arg, data, sizeof(data));
                    else
                        arg->type = WINED3D_CL_ARG_NULL_BUFFER;
                }
                else if (view && srv_images[slot].name && srv_images[slot].kind == key.srv[slot])
                {
                    if (info)
                    {
                        cl_arg_value(arg, srv_images[slot].info, sizeof(srv_images[slot].info));
                    }
                    else
                    {
                        arg->type = WINED3D_CL_ARG_GL_TEXTURE;
                        /* WINESKIN: see wined3d_cl_kernel_key.srv_texels */
                        if (key.srv_texels[slot / 32] & (1u << (slot % 32)))
                        {
                            struct wined3d_cl_texture_words srv_words = {srv_serial[slot], srv_serial[slot], 0, 1, 0};

                            arg->type = WINED3D_CL_ARG_GL_TEXTURE_WORDS;
                            memcpy(arg->data, &srv_words, sizeof(srv_words));
                        }
                        arg->gl_name = srv_images[slot].name;
                        arg->gl_target = srv_images[slot].target;
                        arg->level = srv_images[slot].level;
                    }
                }
                else if (info)
                {
                    cl_arg_value(arg, data, sizeof(data));
                }
                else if (key.srv_texels[slot / 32] & (1u << (slot % 32))) /* WINESKIN */
                {
                    arg->type = WINED3D_CL_ARG_NULL_BUFFER;
                }
                else
                {
                    arg->type = WINED3D_CL_ARG_NULL_IMAGE;
                    arg->image_type = WINED3D_CL_IMAGE_KIND_DIM(key.srv[slot]);
                    arg->channel = WINED3D_CL_IMAGE_KIND_CHANNEL(key.srv[slot]);
                }
                break;
            }

            case WINED3D_CL_BINDING_SAMPLER:
            {
                const struct wined3d_sampler *sampler = state->sampler[WINED3D_SHADER_TYPE_COMPUTE][slot];
                struct wined3d_cl_sampler_desc desc = {WINED3D_TADDRESS_CLAMP, 0};

                if (sampler)
                {
                    desc.address_mode = sampler->desc.address_u;
                    desc.linear = sampler->desc.min_filter == WINED3D_TEXF_LINEAR
                            || sampler->desc.mag_filter == WINED3D_TEXF_LINEAR
                            || sampler->desc.min_filter == WINED3D_TEXF_ANISOTROPIC;
                }
                arg->type = WINED3D_CL_ARG_SAMPLER;
                memcpy(arg->data, &desc, sizeof(desc));
                break;
            }

            case WINED3D_CL_BINDING_SRV_LEVEL:
            {
                struct wined3d_shader_resource_view *view = state->shader_resource_view[WINED3D_SHADER_TYPE_COMPUTE][slot];
                struct cl_texture_view level_image;
                struct wined3d_view_desc desc;

                /* A further level of the view, as an image of its own; a
                 * level the view lacks is a null image the kernel never reads. */
                if (view && srv_images[slot].name && srv_images[slot].kind == key.srv[slot]
                        && binding->level < view->desc.u.texture.level_count)
                {
                    desc = view->desc;
                    desc.u.texture.level_idx += binding->level;
                    desc.u.texture.level_count = 1;
                    if (cl_get_texture_view(context_gl, view->resource, &desc, false, &level_image)
                            && level_image.kind == key.srv[slot])
                    {
                        if (level_image.shadow)
                            cl_shadow_copy(context_gl, level_image.shadow, level_image.texture_gl, true);
                        arg->type = WINED3D_CL_ARG_GL_TEXTURE;
                        arg->gl_name = level_image.name;
                        arg->gl_target = level_image.target;
                        arg->level = level_image.level;
                        break;
                    }
                }
                arg->type = WINED3D_CL_ARG_NULL_IMAGE;
                arg->image_type = WINED3D_CL_IMAGE_KIND_DIM(key.srv[slot]);
                arg->channel = WINED3D_CL_IMAGE_KIND_CHANNEL(key.srv[slot]);
                break;
            }

            case WINED3D_CL_BINDING_SAMPLER_LOD:
            {
                const struct wined3d_sampler *sampler = state->sampler[WINED3D_SHADER_TYPE_COMPUTE][slot];
                float lod[4] = {0.0f, 0.0f, FLT_MAX, 0.0f};

                if (sampler)
                {
                    lod[0] = sampler->desc.mip_filter == WINED3D_TEXF_LINEAR ? 1.0f : 0.0f;
                    lod[1] = sampler->desc.min_lod;
                    lod[2] = sampler->desc.max_lod;
                    lod[3] = sampler->desc.lod_bias;
                }
                cl_arg_value(arg, lod, sizeof(lod));
                break;
            }

            case WINED3D_CL_BINDING_SAMPLER_CMP:
            {
                const struct wined3d_sampler *sampler = state->sampler[WINED3D_SHADER_TYPE_COMPUTE][slot];
                uint32_t func = sampler ? sampler->desc.comparison_func : WINED3D_CMP_NEVER;

                cl_arg_value(arg, &func, sizeof(func));
                break;
            }

            case WINED3D_CL_BINDING_UAV:
            case WINED3D_CL_BINDING_UAV_READ:
            case WINED3D_CL_BINDING_UAV_INFO:
            case WINED3D_CL_BINDING_UAV_COUNTER:
            {
                struct wined3d_unordered_access_view *view = uavs[slot];
                struct wined3d_unordered_access_view_gl *view_gl = view ? wined3d_unordered_access_view_gl(view) : NULL;
                bool info = binding->type == WINED3D_CL_BINDING_UAV_INFO;
                uint32_t data[8] = {0};

                if (binding->type == WINED3D_CL_BINDING_UAV_COUNTER)
                {
                    if (view_gl && view_gl->counter_bo.id)
                        cl_arg_gl_buffer(arg, &view_gl->counter_bo);
                    else
                        arg->type = WINED3D_CL_ARG_NULL_BUFFER;
                    break;
                }

                if (reg_maps->uav_resource_info[slot].type == WINED3D_SHADER_RESOURCE_BUFFER)
                {
                    if (view && view->resource->type == WINED3D_RTYPE_BUFFER
                            && (buffer = buffer_from_resource(view->resource))->buffer_object)
                    {
                        cl_buffer_view_info(buffer, &view->desc, view->format, data);
                        if (view_gl->counter_bo.id)
                            data[5] = view_gl->counter_bo.b.buffer_offset;
                        if (info)
                            cl_arg_value(arg, data, sizeof(data));
                        else
                            cl_arg_gl_buffer(arg, wined3d_bo_gl(buffer->buffer_object));
                    }
                    else if (info)
                        cl_arg_value(arg, data, sizeof(data));
                    else
                        arg->type = WINED3D_CL_ARG_NULL_BUFFER;
                }
                else if (view && uav_images[slot].name && uav_images[slot].kind == key.uav[slot])
                {
                    if (info)
                    {
                        cl_arg_value(arg, uav_images[slot].info, sizeof(uav_images[slot].info));
                    }
                    else
                    {
                        arg->type = WINED3D_CL_ARG_GL_TEXTURE;
                        /* WINESKIN: see WINED3D_CL_ARG_GL_TEXTURE_WORDS */
                        if (wined3d_cl_uav_reaches_texels(reg_maps, &key, slot))
                        {
                            arg->type = WINED3D_CL_ARG_GL_TEXTURE_WORDS;
                            memcpy(arg->data, &words[slot], sizeof(words[slot]));
                            view->resource->cl_words_epoch = context_gl->c.device->cl_words_epoch;
                            context_gl->c.device->cl_words_dirty = true;
                            if (uav_images[slot].shadow)
                                context_gl->c.device->cl_words_shadow = true;
                        }
                        arg->gl_name = uav_images[slot].name;
                        arg->gl_target = uav_images[slot].target;
                        arg->level = uav_images[slot].level;
                    }
                }
                else if (info)
                {
                    cl_arg_value(arg, data, sizeof(data));
                }
                else if (wined3d_cl_uav_reaches_texels(reg_maps, &key, slot)) /* WINESKIN */
                {
                    arg->type = WINED3D_CL_ARG_NULL_BUFFER;
                }
                else
                {
                    arg->type = WINED3D_CL_ARG_NULL_IMAGE;
                    arg->image_type = WINED3D_CL_IMAGE_KIND_DIM(key.uav[slot]);
                    arg->channel = WINED3D_CL_IMAGE_KIND_CHANNEL(key.uav[slot]);
                }
                break;
            }

            /* WINESKIN: see cl_indirect_seen */
            case WINED3D_CL_BINDING_INDIRECT:
                cl_arg_gl_buffer(arg, wined3d_bo_gl(parameters->u.indirect.buffer->buffer_object));
                break;

            case WINED3D_CL_BINDING_INDIRECT_OFFSET:
            {
                uint32_t offset = parameters->u.indirect.buffer->buffer_object->buffer_offset
                        + parameters->u.indirect.offset;

                cl_arg_value(arg, &offset, sizeof(offset));
                break;
            }

            default:
                ERR("Unhandled binding type %u.\n", binding->type);
                break;
        }
    }

    memset(&params, 0, sizeof(params));
    params.kernel = kernel->handle;
    params.args = (ULONG_PTR)args;
    params.arg_count = kernel->binding_count;
    /* A thread group is kernel->split work groups (shader_cl_split_groups()). WINESKIN: a kernel that reads
     * its group counts runs a row of work groups (see cl_indirect_seen). */
    if (gpu_counts)
    {
        params.group_count[0] = counts[0] * kernel->split[0] * kernel->split[1] * kernel->split[2];
        params.group_count[1] = params.group_count[2] = 1;
    }
    else
    {
        params.group_count[0] = counts[0] * kernel->split[0];
        params.group_count[1] = counts[1] * kernel->split[1];
        params.group_count[2] = counts[2] * kernel->split[2];
    }
    params.group_size[0] = group_size->x / kernel->split[0];
    params.group_size[1] = group_size->y / kernel->split[1];
    params.group_size[2] = group_size->z / kernel->split[2];
    params.sync = 0;
    params.batch = cl_batch_enabled();
    if ((status = cl_run_kernel(context_gl, &params)) == STATUS_PENDING)
    {
        /* The kernel's build is still running in the background, or failed. */
        TRACE("Compute shader %p: no kernel to run yet.\n", shader);
        /* WINESKIN: the kernel of a direct dispatch may be there */
        if (gpu_counts)
        {
            free(args);
            return cl_dispatch_compute(context_gl, state, parameters, true);
        }
    }
    else if (status)
    {
        for (i = 0; i < kernel->binding_count; ++i)
        {
            if (args[i].status)
                FIXME("Compute shader %p: argument %u (binding %u, slot %u, OpenGL object %u, target %#x)"
                        " failed with OpenCL error %d.\n", shader, i, kernel->bindings[i].type,
                        kernel->bindings[i].slot, args[i].gl_name, args[i].gl_target, (int)args[i].status);
        }
        ERR("Compute shader %p: dispatch failed, status %#lx.\n", shader, status);
    }
    else if (params.batch)
    {
        struct wined3d_device *device = context_gl->c.device;

        device->cl_batch = true;
        /* The resources it uses through OpenGL objects; copies are not among them. */
        for (i = 0; i < kernel->binding_count; ++i)
        {
            const struct wined3d_cl_binding *binding = &kernel->bindings[i];

            if (args[i].type != WINED3D_CL_ARG_GL_BUFFER && args[i].type != WINED3D_CL_ARG_GL_TEXTURE
                    && args[i].type != WINED3D_CL_ARG_GL_TEXTURE_WORDS) /* WINESKIN */
                continue;
            switch (binding->type)
            {
                case WINED3D_CL_BINDING_CB:
                    cl_batch_add_resource(device, &state->cb[WINED3D_SHADER_TYPE_COMPUTE][binding->slot].buffer->resource);
                    break;
                case WINED3D_CL_BINDING_SRV:
                case WINED3D_CL_BINDING_SRV_LEVEL:
                    cl_batch_add_resource(device,
                            state->shader_resource_view[WINED3D_SHADER_TYPE_COMPUTE][binding->slot]->resource);
                    break;
                case WINED3D_CL_BINDING_INDIRECT: /* WINESKIN */
                    cl_batch_add_resource(device, &parameters->u.indirect.buffer->resource);
                    break;
                default:
                    cl_batch_add_resource(device, uavs[binding->slot]->resource);
                    break;
            }
        }
    }
    free(args);

    for (i = 0; i < MAX_UNORDERED_ACCESS_VIEWS; ++i)
    {
        if (uavs[i] && reg_maps->uav_resource_info[i].type > WINED3D_SHADER_RESOURCE_BUFFER
                && uav_images[i].shadow && uav_images[i].kind == key.uav[i])
            cl_shadow_copy(context_gl, uav_images[i].shadow, uav_images[i].texture_gl, false);
    }

    /* OpenGL state the dispatch's resource loads changed. */
    context_invalidate_state(&context_gl->c, STATE_FRAMEBUFFER);
    context_gl->c.last_was_blit = FALSE;
    context_gl->c.last_was_ffp_blit = FALSE;
    return true;
}

/* The float a channel of "bits" holds for the raw bits "v" (a uint clear writes
 * a view's channels' bits). */
static uint32_t cl_channel_bits_to_float(uint32_t v, unsigned int bits, unsigned int attrs)
{
    uint32_t mask = bits >= 32 ? ~0u : (1u << bits) - 1;
    union {float f; uint32_t u;} r;

    v &= mask;
    if ((attrs & WINED3D_FORMAT_ATTR_INTEGER) || bits >= 32)
        return v;
    if (attrs & WINED3D_FORMAT_ATTR_FLOAT)
    {
        /* 16-bit floats have a sign, 11 and 10-bit ones none; all have 5 exponent bits. */
        unsigned int mantissa_bits = bits == 16 ? 10 : bits - 5, e, m;
        bool negative = bits == 16 && (v & 0x8000);

        if (bits != 16 && bits != 11 && bits != 10)
            return v;
        e = (v >> mantissa_bits) & 0x1f;
        m = v & ((1u << mantissa_bits) - 1);
        if (e == 0x1f)
            r.u = 0x7f800000 | (m << (23 - mantissa_bits));
        else if (!e)
            r.f = ldexpf((float)m, -14 - (int)mantissa_bits);
        else
            r.u = ((e + 112) << 23) | (m << (23 - mantissa_bits));
        if (negative)
            r.u |= 0x80000000;
        return r.u;
    }
    if (attrs & WINED3D_FORMAT_ATTR_UNSIGNED)
    {
        r.f = (float)v / (float)mask;
    }
    else
    {
        int s = (int)(v << (32 - bits)) >> (32 - bits);

        r.f = max((float)s / (float)(mask >> 1), -1.0f);
    }
    return r.u;
}

/* The float bits "v" rounded to the nearest value a normalised channel of
 * "bits" holds, so that the image write rounds no further. */
static uint32_t cl_round_normalised(uint32_t v, unsigned int bits, unsigned int attrs)
{
    union {float f; uint32_t u;} r;
    float max_value;

    r.u = v;
    if (attrs & WINED3D_FORMAT_ATTR_UNSIGNED)
    {
        max_value = (float)((1u << bits) - 1);
        r.f = floorf(min(max(r.f, 0.0f), 1.0f) * max_value + 0.5f) / max_value;
    }
    else
    {
        max_value = (float)((1u << (bits - 1)) - 1);
        r.f = min(max(r.f, -1.0f), 1.0f) * max_value;
        r.f = (r.f < 0.0f ? -floorf(-r.f + 0.5f) : floorf(r.f + 0.5f)) / max_value;
    }
    return r.u;
}

static bool cl_clear_uav(struct wined3d_unordered_access_view_gl *view_gl, const struct wined3d_uvec4 *clear_value,
        struct wined3d_context_gl *context_gl, bool fp)
{
    struct cl_clear_kernels *clear;
    struct wined3d_unordered_access_view *view = &view_gl->v;
    struct wined3d_resource *resource = view->resource;
    unsigned int group_size[3] = {64, 1, 1}, extent[3] = {1, 1, 1}, i;
    uint32_t info[8] = {0}, value[4];
    struct wined3d_cl_dispatch_params params;
    struct cl_shadow *shadow = NULL;
    struct wined3d_cl_arg args[3];
    NTSTATUS status;
    uint8_t kind = 0;

    if (!wined3d_cl_available(context_gl))
        return false;
    cl_used = true;

    TRACE("view %p, value %#x %#x %#x %#x, fp %d.\n", view, clear_value->x, clear_value->y,
            clear_value->z, clear_value->w, fp);
    memset(args, 0, sizeof(args));
    value[0] = clear_value->x;
    value[1] = clear_value->y;
    value[2] = clear_value->z;
    value[3] = clear_value->w;

    if (resource->type == WINED3D_RTYPE_BUFFER)
    {
        struct wined3d_buffer *buffer = buffer_from_resource(resource);

        cl_flush_for_buffer(context_gl, buffer, true);
        wined3d_buffer_acquire_bo_for_write(buffer, &context_gl->c);
        wined3d_buffer_load_location(buffer, &context_gl->c, WINED3D_LOCATION_BUFFER);
        wined3d_unordered_access_view_invalidate_location(view, ~WINED3D_LOCATION_BUFFER);
        if (!buffer->buffer_object)
            return false;
        wined3d_context_gl_reference_buffer(context_gl, buffer);
        cl_buffer_view_info(buffer, &view->desc, view->format, info);
        if ((view->desc.flags & WINED3D_VIEW_BUFFER_RAW) || view->desc.format_id == WINED3DFMT_UNKNOWN)
        {
            info[3] = ~0u;
            extent[0] = info[1] / 4;
        }
        else
        {
            /* A uint clear writes each channel's bits. */
            if (!fp)
                info[3] = (info[3] & ~(7u << 4)) | WINED3D_CL_FORMAT_UINT;
            extent[0] = info[2];
        }
        cl_arg_gl_buffer(&args[0], wined3d_bo_gl(buffer->buffer_object));
    }
    else
    {
        const struct wined3d_format *format = view->format;
        struct cl_texture_view image;
        unsigned int dim;

        cl_flush_for_texture(context_gl, texture_from_resource(resource));
        wined3d_texture_load(texture_from_resource(resource), &context_gl->c, FALSE);
        if (!cl_get_texture_view(context_gl, resource, &view->desc, true, &image))
            return false;
        if ((shadow = image.shadow))
            cl_shadow_copy(context_gl, shadow, image.texture_gl, true);
        /* After the shadow has taken what the texture held. */
        wined3d_unordered_access_view_invalidate_location(view, ~WINED3D_LOCATION_TEXTURE_RGB);
        kind = image.kind;
        dim = WINED3D_CL_IMAGE_KIND_DIM(kind);
        memcpy(info, image.info, sizeof(info));
        extent[0] = info[0];
        if (dim == WINED3D_CL_IMAGE_1D_ARRAY)
            extent[1] = info[2];
        else if (dim != WINED3D_CL_IMAGE_1D)
            extent[1] = info[1];
        if (dim == WINED3D_CL_IMAGE_2D_ARRAY || dim == WINED3D_CL_IMAGE_3D)
            extent[2] = info[2];
        if (dim != WINED3D_CL_IMAGE_1D && dim != WINED3D_CL_IMAGE_1D_ARRAY)
        {
            group_size[0] = 8;
            group_size[1] = 8;
        }
        if (WINED3D_CL_IMAGE_KIND_CHANNEL(kind) == WINED3D_CL_CHANNEL_FLOAT
                || WINED3D_CL_IMAGE_KIND_CHANNEL(kind) == WINED3D_CL_CHANNEL_FLOAT_RGB)
        {
            const unsigned int sizes[4] = {format->red_size, format->green_size, format->blue_size, format->alpha_size};

            for (i = 0; i < 4; ++i)
            {
                if (!fp)
                    value[i] = sizes[i] ? cl_channel_bits_to_float(value[i], sizes[i], format->attrs) : 0;
                else if (sizes[i] && sizes[i] < 32 && (format->attrs & WINED3D_FORMAT_ATTR_NORMALISED))
                    value[i] = cl_round_normalised(value[i], sizes[i], format->attrs);
            }
        }
        else if (!fp)
        {
            const unsigned int sizes[4] = {format->red_size, format->green_size, format->blue_size, format->alpha_size};

            /* Each channel takes the low bits of its value. */
            for (i = 0; i < 4; ++i)
            {
                if (sizes[i] && sizes[i] < 32)
                    value[i] &= (1u << sizes[i]) - 1;
            }
        }
        args[0].type = WINED3D_CL_ARG_GL_TEXTURE;
        args[0].gl_name = image.name;
        args[0].gl_target = image.target;
        args[0].level = image.level;
    }
    cl_arg_value(&args[1], info, sizeof(info));
    cl_arg_value(&args[2], value, sizeof(value));

    if (!(clear = cl_get_clear_kernels(context_gl->c.device, true)))
        return false;
    if (!clear->kernels[kind] && !clear->failed[kind]
            && !wined3d_glsl_build_cl_clear_kernel(kind, group_size, &clear->kernels[kind]))
        clear->failed[kind] = true;
    if (!clear->kernels[kind])
        return false;

    memset(&params, 0, sizeof(params));
    params.kernel = clear->kernels[kind];
    params.args = (ULONG_PTR)args;
    params.arg_count = ARRAY_SIZE(args);
    for (i = 0; i < 3; ++i)
    {
        params.group_size[i] = group_size[i];
        params.group_count[i] = (extent[i] + group_size[i] - 1) / group_size[i];
        if (!params.group_count[i])
            return true;
    }
    params.sync = 0;
    params.batch = cl_batch_enabled();
    if ((status = cl_run_kernel(context_gl, &params)) && status != STATUS_PENDING)
        ERR("Failed to clear unordered access view %p, status %#lx.\n", view, status);
    else if (params.batch)
    {
        context_gl->c.device->cl_batch = true;
        cl_batch_add_resource(context_gl->c.device, resource);
    }
    if (shadow)
        cl_shadow_copy(context_gl, shadow, wined3d_texture_gl(texture_from_resource(resource)), false);
    return true;
}

#define CL_UPDATE_GROUP_SIZE 64
#define CL_UPDATE_MAX_SIZE 0x10000

/* Counters of unordered access views while a batch is open or once dispatches have run through OpenCL:
 * copies of a counter (CopyStructureCount()) and settings of it (an initial count when the view is bound)
 * go into the batch instead of to OpenGL after the batch is enqueued. Sable copies a counter after nearly
 * every dispatch and sets it before the next (~200 times a frame each); enqueueing a batch costs a
 * glFlush() and the release of its OpenGL objects (~110 us), and OpenGL writing a buffer OpenCL wrote
 * waits for the GPU to read it back. The operations between two kernels are made by one kernel of one
 * thread (cl_emit_counter_ops()) when the next kernel runs or the batch is enqueued: each kernel's launch
 * costs some 12 us of the thread OpenGL's commands run on. The view and the buffer written join the
 * batch's resources, so OpenGL work that touches them later enqueues the batch first. These return
 * false when OpenGL must do the work. */
enum cl_small_kernel
{
    CL_KERNEL_COUNTER_OPS,
    CL_KERNEL_UPDATE,
};

static uint64_t cl_small_kernel(struct wined3d_context_gl *context_gl, enum cl_small_kernel which)
{
    static const char counter_ops_source[] =
        "#define SLOT(s) ((s) == 0 ? b0 : (s) == 1 ? b1 : (s) == 2 ? b2 : (s) == 3 ? b3 \\\n"
        "        : (s) == 4 ? b4 : (s) == 5 ? b5 : (s) == 6 ? b6 : b7)\n"
        "__kernel void wined3d_cs(__global uint *b0, __global uint *b1, __global uint *b2, __global uint *b3,\n"
        "        __global uint *b4, __global uint *b5, __global uint *b6, __global uint *b7,\n"
        "        __global const uchar *ops, uint ops_offset, uint count)\n"
        "{\n"
        "    __global const uint4 *o = (__global const uint4 *)(ops + ops_offset);\n"
        "    uint i, v;\n"
        "\n"
        "    for (i = 0; i < count; ++i)\n"
        "    {\n"
        "        uint4 op = o[i];\n"
        "\n"
        "        v = op.w;\n"
        "        if (op.x & 1)\n"
        "            v = SLOT((op.x >> 8) & 7)[op.y];\n"
        "        SLOT((op.x >> 16) & 7)[op.z] = v;\n"
        "        mem_fence(CLK_GLOBAL_MEM_FENCE);\n"
        "    }\n"
        "}\n";
    static const char update_source[] =
        "__kernel void wined3d_cs(__global const uint *src, uint src_offset, __global uint *dst, uint dst_index,\n"
        "        uint count)\n"
        "{\n"
        "    uint i = get_global_id(0);\n"
        "\n"
        "    if (i < count)\n"
        "        dst[dst_index + i] = src[src_offset / 4 + i];\n"
        "}\n";
    static const char *const sources[] = {counter_ops_source, update_source};
    static const unsigned int group_sizes[][3] = {{1, 1, 1}, {CL_UPDATE_GROUP_SIZE, 1, 1}};
    struct wined3d_device *device = context_gl->c.device;
    struct cl_clear_kernels *kernels;
    uint64_t *kernel;
    bool *failed;

    if (!(device->cl_batch || cl_used) || !cl_batch_enabled() || !wined3d_cl_available(context_gl))
        return 0;
    if (!(kernels = cl_get_clear_kernels(device, true)))
        return 0;
    kernel = which == CL_KERNEL_COUNTER_OPS ? &kernels->counter_ops : &kernels->update;
    failed = which == CL_KERNEL_COUNTER_OPS ? &kernels->counter_ops_failed : &kernels->update_failed;
    if (!*kernel && !*failed && !wined3d_cl_build_kernel(sources[which], group_sizes[which], kernel))
        *failed = true;
    return *kernel;
}

static bool cl_run_small_kernel(struct wined3d_context_gl *context_gl, uint64_t kernel,
        struct wined3d_cl_arg *args, unsigned int arg_count, unsigned int group_size, unsigned int group_count)
{
    struct wined3d_cl_dispatch_params params;
    NTSTATUS status;

    memset(&params, 0, sizeof(params));
    params.kernel = kernel;
    params.args = (ULONG_PTR)args;
    params.arg_count = arg_count;
    params.group_size[0] = group_size;
    params.group_size[1] = params.group_size[2] = 1;
    params.group_count[0] = group_count;
    params.group_count[1] = params.group_count[2] = 1;
    params.batch = 1;
    if ((status = cl_run_kernel(context_gl, &params)) && status != STATUS_PENDING)
    {
        WARN("Failed to run a kernel, status %#lx.\n", status);
        return false;
    }
    cl_used = true;
    context_gl->c.device->cl_batch = true;
    return true;
}

/* Runs the waiting counter operations of the device whose context "context_gl" is. */
static void cl_emit_counter_ops(struct wined3d_context_gl *context_gl)
{
    struct wined3d_cl_arg args[CL_COUNTER_MAX_BUFFERS + 3];
    struct cl_clear_kernels *kernels;
    uint32_t value;
    unsigned int i;
    UINT64 ptr;

    if (!(kernels = cl_get_clear_kernels(context_gl->c.device, false)) || !kernels->op_count)
        return;
    memset(args, 0, sizeof(args));
    for (i = 0; i < CL_COUNTER_MAX_BUFFERS; ++i)
    {
        if (i < kernels->op_buffer_count)
        {
            args[i].type = WINED3D_CL_ARG_GL_BUFFER;
            args[i].gl_name = kernels->op_buffers[i];
        }
        else
        {
            args[i].type = WINED3D_CL_ARG_NULL_BUFFER;
        }
    }
    args[i].type = WINED3D_CL_ARG_HOST_DATA;
    args[i].size = kernels->op_count * sizeof(kernels->ops[0]);
    ptr = (ULONG_PTR)kernels->ops;
    memcpy(args[i].data, &ptr, sizeof(ptr));
    value = 0;
    cl_arg_value(&args[i + 1], &value, sizeof(value));
    value = kernels->op_count;
    cl_arg_value(&args[i + 2], &value, sizeof(value));
    kernels->op_count = 0;
    kernels->op_buffer_count = 0;
    if (!cl_run_small_kernel(context_gl, kernels->counter_ops, args, ARRAY_SIZE(args), 1, 1))
        ERR("Failed to run %u counter operations.\n", value);
}

static unsigned int cl_counter_op_slot(struct cl_clear_kernels *kernels, GLuint name)
{
    unsigned int i;

    for (i = 0; i < kernels->op_buffer_count; ++i)
    {
        if (kernels->op_buffers[i] == name)
            return i;
    }
    kernels->op_buffers[i] = name;
    ++kernels->op_buffer_count;
    return i;
}

/* Adds an operation, writing destination index "dst_index" of buffer "dst" with "value" or, with a
 * source buffer "src", with its source index "src_index". */
static bool cl_add_counter_op(struct wined3d_context_gl *context_gl, GLuint src, uint32_t src_index,
        GLuint dst, uint32_t dst_index, uint32_t value)
{
    struct cl_clear_kernels *kernels;
    unsigned int src_slot = 0;
    uint32_t *op;

    if (!cl_small_kernel(context_gl, CL_KERNEL_COUNTER_OPS)
            || !(kernels = cl_get_clear_kernels(context_gl->c.device, false)))
        return false;
    if (kernels->op_count == CL_COUNTER_MAX_OPS || kernels->op_buffer_count + 2 > CL_COUNTER_MAX_BUFFERS)
        cl_emit_counter_ops(context_gl);
    if (src)
        src_slot = cl_counter_op_slot(kernels, src);
    op = kernels->ops[kernels->op_count++];
    op[0] = (src ? CL_COUNTER_OP_COPY : 0) | src_slot << 8 | cl_counter_op_slot(kernels, dst) << 16;
    op[1] = src_index;
    op[2] = dst_index;
    op[3] = value;
    cl_used = true;
    context_gl->c.device->cl_batch = true;
    return true;
}

/* A write by the GPU: see struct wined3d_bo. */
static void cl_bo_written(struct wined3d_bo *bo)
{
    ++bo->content_serial;
    bo->cl_serial = wined3d_cl_new_serial();
    bo->cl_mirror_serial = 0;
}

bool wined3d_cl_copy_uav_counter(struct wined3d_context_gl *context_gl, struct wined3d_unordered_access_view *view,
        struct wined3d_buffer *buffer, unsigned int offset)
{
    struct wined3d_unordered_access_view_gl *view_gl = wined3d_unordered_access_view_gl(view);
    struct wined3d_device *device = context_gl->c.device;
    struct wined3d_bo_gl *dst_bo;

    if (!view_gl->counter_bo.id)
        return !!device->cl_batch;
    if ((offset & 3) || (view_gl->counter_bo.b.buffer_offset & 3) || !cl_small_kernel(context_gl, CL_KERNEL_COUNTER_OPS))
        return false;

    /* Loading or refreshing the buffer through OpenGL must wait for a batch that uses it. */
    if (wined3d_cl_batch_uses_resource(device, &buffer->resource)
            && (!(buffer->locations & WINED3D_LOCATION_BUFFER) || !buffer->buffer_object
            || wined3d_bo_gl(buffer->buffer_object)->gl_stale))
        return false;
    wined3d_buffer_load_location(buffer, &context_gl->c, WINED3D_LOCATION_BUFFER);
    if (!buffer->buffer_object)
        return false;
    dst_bo = wined3d_bo_gl(buffer->buffer_object);
    if ((dst_bo->b.buffer_offset & 3) || offset + sizeof(uint32_t) > buffer->resource.size)
        return false;
    wined3d_bo_gl_update_stale(context_gl, dst_bo);

    if (!cl_add_counter_op(context_gl, view_gl->counter_bo.id, view_gl->counter_bo.b.buffer_offset / sizeof(uint32_t),
            dst_bo->id, (dst_bo->b.buffer_offset + offset) / sizeof(uint32_t), 0))
        return false;
    cl_batch_add_resource(device, view->resource);
    cl_batch_add_resource(device, &buffer->resource);
    cl_bo_written(&dst_bo->b);
    wined3d_buffer_invalidate_location(buffer, ~WINED3D_LOCATION_BUFFER);
    return true;
}

bool wined3d_cl_set_uav_counter(struct wined3d_context_gl *context_gl, struct wined3d_unordered_access_view *view,
        unsigned int value)
{
    struct wined3d_unordered_access_view_gl *view_gl = wined3d_unordered_access_view_gl(view);

    if (!view_gl->counter_bo.id || (view_gl->counter_bo.b.buffer_offset & 3))
        return false;
    if (!cl_add_counter_op(context_gl, 0, 0, view_gl->counter_bo.id,
            view_gl->counter_bo.b.buffer_offset / sizeof(uint32_t), value))
        return false;
    cl_batch_add_resource(context_gl->c.device, view->resource);
    cl_bo_written(&view_gl->counter_bo.b);
    return true;
}

/* UpdateSubresource() of a buffer the open batch uses, from system memory. A constant buffer whose copy in
 * system memory the update keeps current takes it there only (wined3d_bo_gl_mirror_write()); otherwise a
 * kernel writes the buffer, in the batch. Sable rewrites, between dispatches, a constant buffer a counter
 * is copied to; OpenGL writing it after the batch is enqueued waits for the GPU to read the buffer back
 * (gleSynchronizeBufferOnCurrentDevices()). Returns false when OpenGL must write after the batch is
 * enqueued. */
bool wined3d_cl_update_buffer(struct wined3d_context_gl *context_gl, struct wined3d_buffer *buffer,
        unsigned int offset, unsigned int size, const void *data)
{
    struct wined3d_device *device = context_gl->c.device;
    struct wined3d_range range = {0, size};
    struct wined3d_cl_arg args[5];
    struct wined3d_bo_gl *bo_gl;
    uint32_t old_serial, value;
    uint64_t kernel, ptr;
    struct wined3d_bo *bo;

    if (!device->cl_batch || !wined3d_cl_batch_uses_resource(device, &buffer->resource))
        return false;
    if (!(buffer->locations & WINED3D_LOCATION_BUFFER) || !(bo = buffer->buffer_object) || bo->refcount != 1
            || !size || offset + size > buffer->resource.size)
        return false;
    bo_gl = wined3d_bo_gl(bo);

    old_serial = bo->cl_serial;
    if (bo_gl->binding == GL_UNIFORM_BUFFER && !bo_gl->b.buffer_offset)
    {
        ++bo->content_serial;
        bo->cl_serial = wined3d_cl_new_serial();
        if (wined3d_bo_gl_mirror_write(bo_gl, old_serial, offset, data, 1, &range))
        {
            wined3d_buffer_invalidate_location(buffer, ~WINED3D_LOCATION_BUFFER);
            return true;
        }
        bo->cl_mirror_serial = 0;
    }

    if ((offset & 3) || (size & 3) || (bo->buffer_offset & 3) || size > CL_UPDATE_MAX_SIZE || bo_gl->gl_stale
            || !(kernel = cl_small_kernel(context_gl, CL_KERNEL_UPDATE)))
        return false;

    memset(args, 0, sizeof(args));
    args[0].type = WINED3D_CL_ARG_HOST_DATA;
    args[0].size = size;
    ptr = (ULONG_PTR)data;
    memcpy(args[0].data, &ptr, sizeof(ptr));
    value = 0;
    cl_arg_value(&args[1], &value, sizeof(value));
    cl_arg_gl_buffer(&args[2], bo_gl);
    value = (bo->buffer_offset + offset) / sizeof(uint32_t);
    cl_arg_value(&args[3], &value, sizeof(value));
    value = size / sizeof(uint32_t);
    cl_arg_value(&args[4], &value, sizeof(value));
    if (!cl_run_small_kernel(context_gl, kernel, args, ARRAY_SIZE(args), CL_UPDATE_GROUP_SIZE,
            (value + CL_UPDATE_GROUP_SIZE - 1) / CL_UPDATE_GROUP_SIZE))
        return false;
    if (bo->cl_serial == old_serial)
    {
        ++bo->content_serial;
        bo->cl_serial = wined3d_cl_new_serial();
    }
    wined3d_cl_update_mirror(bo, bo_gl->size, old_serial, offset, data, 1, &range, false);
    wined3d_buffer_invalidate_location(buffer, ~WINED3D_LOCATION_BUFFER);
    return true;
}

bool wined3d_cl_clear_uav(struct wined3d_unordered_access_view_gl *view_gl, const struct wined3d_uvec4 *clear_value,
        struct wined3d_context_gl *context_gl, bool fp)
{
    if (cl_clear_uav(view_gl, clear_value, context_gl, fp))
        return true;
    /* OpenGL clears the view instead. */
    wined3d_cl_flush_batch(context_gl->c.device);
    return false;
}
