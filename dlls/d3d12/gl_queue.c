/*
 * Experimental D3D12 command submission over WineD3D.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */
#include "gl_private.h"
#include "wine/debug.h"
#include "wine/wined3d.h"
#include "wine/winedxgi.h"
#include <stdio.h>
#include <stdlib.h>
#include "winternl.h"

WINE_DEFAULT_DEBUG_CHANNEL(d3d12);
WINE_DECLARE_DEBUG_CHANNEL(d3d12_cmd);
WINE_DECLARE_DEBUG_CHANNEL(d3d12_perf);

struct d3d12_gl_perf d3d12_gl_perf;

LONGLONG d3d12_gl_perf_ticks(void)
{
    LARGE_INTEGER counter;
    QueryPerformanceCounter(&counter);
    return counter.QuadPart;
}

static double perf_ms(LONGLONG ticks)
{
    static LARGE_INTEGER frequency;
    if (!frequency.QuadPart) QueryPerformanceFrequency(&frequency);
    return (double)ticks * 1000.0 / (double)frequency.QuadPart;
}

/* Called for every present. About once a second it prints the interval's
 * counters on the "d3d12_perf" channel and clears them. */
void d3d12_gl_perf_present(struct d3d12_gl_device *device, LONGLONG present_ticks)
{
    static LONGLONG interval_start, first_present;
    static UINT64 total_frames;
    struct d3d12_gl_perf *p = &d3d12_gl_perf;
    LONGLONG now = d3d12_gl_perf_ticks(), frame;
    double seconds;
    if (p->last_present)
    {
        frame = now - p->last_present;
        p->frame_ticks += frame;
        p->frame_max = max(p->frame_max, frame);
        if (perf_ms(frame) > 20.0) ++p->frames_over_20ms;
        if (perf_ms(frame) > 33.4) ++p->frames_over_33ms;
    }
    else interval_start = first_present = now;
    p->last_present = now;
    ++p->frames;
    ++total_frames;
    p->present_ticks += present_ticks;
    p->present_max = max(p->present_max, present_ticks);
    if (!TRACE_ON(d3d12_perf)) { if (perf_ms(now - interval_start) >= 1000.0) goto reset; return; }
    if ((seconds = perf_ms(now - interval_start) / 1000.0) < 1.0) return;
    TRACE_(d3d12_perf)("t=%.1fs frame %I64u | %u frames in %.2fs = %.1f fps, frame avg %.2f max %.2f ms, >20ms %u, >33ms %u"
            " | present call avg %.2f max %.2f ms.\n", perf_ms(now - first_present) / 1000.0, total_frames,
            p->frames, seconds, p->frames / seconds, perf_ms(p->frame_ticks) / max(p->frames, 1), perf_ms(p->frame_max),
            p->frames_over_20ms, p->frames_over_33ms, perf_ms(p->present_ticks) / max(p->frames, 1), perf_ms(p->present_max));
    TRACE_(d3d12_perf)("  submit: %u calls %u lists %u commands, execute total %.1f avg %.2f max %.2f ms (>12ms: %u),"
            " lock wait %.1f ms, upload scan %.1f ms.\n", p->submissions, p->lists, p->commands,
            perf_ms(p->execute_ticks), perf_ms(p->execute_ticks) / max(p->submissions, 1), perf_ms(p->execute_max),
            p->slow_submissions, perf_ms(p->lock_wait_ticks), perf_ms(p->scan_ticks));
    TRACE_(d3d12_perf)("  draws: %u app -> %u native (%.1f/frame), %I64u elements; %u with selectors in %u runs;"
            " ordered multi-run draws %u (%u runs); regrouped %u; instance-run draws %u (%u runs);"
            " worst draw %u runs of %u triangles (%s, pipeline %p).\n",
            p->draws, p->native_draws, (double)p->native_draws / max(p->frames, 1), p->native_elements,
            p->selector_draws, p->runs, p->ordered_multirun_draws, p->ordered_runs, p->regrouped_draws,
            p->instance_run_draws, p->instance_runs, p->worst_runs, p->worst_triangles,
            p->worst_regrouped ? "regrouped" : "draw order", p->worst_pipeline);
    TRACE_(d3d12_perf)("  run cache: %u hits, %u misses (%u stale), %u uncacheable, build %.1f ms (max %.2f), %u entries, %u clears,"
            " %u index buffers made (%I64u bytes).\n", p->run_hits, p->run_misses, p->run_stale, p->run_uncacheable,
            perf_ms(p->run_build_ticks), perf_ms(p->run_build_max), p->run_entries, p->run_clears,
            p->regroup_buffers, p->regroup_bytes);
    TRACE_(d3d12_perf)("  buffer reads: %u (%I64u bytes), cache hits %u, staging readbacks %u (%I64u bytes, %.1f ms, max %.2f),"
            " cache resident %Iu bytes.\n", p->buffer_reads, p->buffer_read_bytes, p->buffer_cache_hits,
            p->staging_reads, p->staging_bytes, perf_ms(p->staging_ticks), perf_ms(p->staging_max),
            device ? device->buffer_cache_bytes : 0);
    TRACE_(d3d12_perf)("  state: %u resource binds, %u pixel + %u vertex texture binds, %u pipeline binds (%u first uses),"
            " constants %u updates (%I64u bytes) + %u GPU copies, %u unchanged; texture binds unchanged %u;"
            " upload buffer copies %u (%I64u bytes, %u mirrors made; %I64u bytes unchanged).\n",
            p->resource_binds, p->srv_binds, p->vertex_srv_binds, p->pipeline_binds, p->pipeline_first_uses,
            p->constant_updates, p->constant_bytes, p->constant_gpu_copies, p->constant_skips, p->texture_bind_skips,
            p->upload_copies, p->upload_copy_bytes, p->upload_mirrors_created, p->upload_unchanged_bytes);
    TRACE_(d3d12_perf)("  resources: pipelines +%u (rejected %u, %.1f ms, max %.1f), textures +%u (%I64u bytes), buffers +%u"
            " (placed in GPU heaps: %u made, %u reused), views +%u (%u reused), descriptor copies %u, texture uploads %u (%I64u bytes), readbacks %u, buffer copies %u (%I64u bytes),"
            " resource copies %u.\n", p->pipelines_created, p->pipelines_rejected, perf_ms(p->pipeline_create_ticks),
            perf_ms(p->pipeline_create_max), p->textures_created, p->texture_bytes_created, p->buffers_created,
            p->placed_buffers_made, p->placed_buffers_reused, p->views_created, p->view_reuses, p->descriptor_copies, p->texture_uploads, p->texture_upload_bytes, p->texture_readbacks,
            p->buffer_copies, p->buffer_copy_bytes, p->resource_copies);
    TRACE_(d3d12_perf)("  general: %u binds %.1f ms, %u constant-buffer updates (%s bytes; %u skipped), %u descriptor reads, %u views made.\n",
            d3d12_gl_perf.general_binds, perf_ms(d3d12_gl_perf.general_bind_ticks), d3d12_gl_perf.general_cb_updates,
            wine_dbgstr_longlong(d3d12_gl_perf.general_cb_bytes), d3d12_gl_perf.general_cb_skips,
            d3d12_gl_perf.general_descriptor_reads,
            d3d12_gl_perf.general_views_created);
    {
        UINT k;
        for (k = 0; k < ARRAY_SIZE(p->general_command_ticks); ++k)
            if (perf_ms(p->general_command_ticks[k]) >= 5.0)
                TRACE_(d3d12_perf)("  general command type %u: %u commands, %.1f ms.\n", k,
                        p->general_command_counts[k], perf_ms(p->general_command_ticks[k]));
    }
    TRACE_(d3d12_perf)("  array indices: %u draws in %u pieces (%u split, %u by instance, %u regrouped), %u slots set again, worst %u pieces of"
            " %u primitives; runs: %u cached, %u built (%u stale), %u not cacheable, %.1f ms; %u waits, %u draws and dispatches by elements.\n",
            p->index_draws, p->index_pieces, p->index_split_draws, p->index_instance_loops, p->index_regrouped, p->index_rebinds,
            p->index_worst_pieces, p->index_worst_primitives, p->index_hits, p->index_misses, p->index_stale,
            p->index_uncacheable, perf_ms(p->index_build_ticks), p->index_waits, p->index_elements_draws);
    TRACE_(d3d12_perf)("  fences: %u signals, %u completed, latency avg %.2f max %.2f ms, pending max %u, blocking waits %u.\n",
            p->signals, p->signals_completed, perf_ms(p->signal_latency_ticks) / max(p->signals_completed, 1),
            perf_ms(p->signal_latency_max), p->pending_max, p->fence_waits);
reset:
    memset(p, 0, sizeof(*p));
    p->last_present = now;
    interval_start = now;
}

/* SetEventOnMultipleFenceCompletion: one waiter on each fence, the event set when the last (or first) of them
 * is reached. */
struct gl_multi_waiter
{
    LONG refcount;
    LONG remaining;
    HANDLE event;
};
struct gl_waiter
{
    struct gl_waiter *next;
    UINT64 value;
    HANDLE event;
    struct gl_multi_waiter *multi;
};

static void multi_waiter_release(struct gl_multi_waiter *multi)
{
    if (InterlockedDecrement(&multi->refcount)) return;
    CloseHandle(multi->event);
    free(multi);
}

/* The fence reached the waiter's value. */
static BOOL waiter_fire(struct gl_waiter *waiter)
{
    BOOL ret = TRUE;
    if (!waiter->multi)
    {
        ret = SetEvent(waiter->event);
        CloseHandle(waiter->event);
    }
    else
    {
        if (!InterlockedDecrement(&waiter->multi->remaining)) ret = SetEvent(waiter->multi->event);
        multi_waiter_release(waiter->multi);
    }
    free(waiter);
    return ret;
}

static void waiter_discard(struct gl_waiter *waiter)
{
    if (!waiter->multi) CloseHandle(waiter->event);
    else multi_waiter_release(waiter->multi);
    free(waiter);
}
/* Work a queue holds back while an earlier Wait is unmet, in submission order. */
enum gl_queue_op_type { GL_QUEUE_OP_EXECUTE, GL_QUEUE_OP_SIGNAL, GL_QUEUE_OP_WAIT, GL_QUEUE_OP_PRESENT };
struct gl_queue_op
{
    struct gl_queue_op *next;
    enum gl_queue_op_type type;
    UINT list_count;
    ID3D12CommandList **lists;
    ID3D12Fence *fence;
    UINT64 value;
    HRESULT (*present)(IUnknown *swapchain, UINT interval, UINT flags);
    IUnknown *swapchain;
    UINT interval, flags;
};
struct gl_queue
{
    ID3D12CommandQueue iface;
    IWineDXGISwapChainFactory swapchain_factory_iface;
    LONG refcount;
    struct d3d12_gl_device *device;
    D3D12_COMMAND_QUEUE_DESC desc;
    struct gl_queue *next;
    struct gl_queue_op *ops, **ops_tail;
    BOOL resuming;
    /* A queue passed to D3D11On12CreateDevice(): Direct3D 11 work follows the work it holds back. */
    BOOL on12;
};
struct gl_fence
{
    ID3D12Fence iface;
    LONG refcount;
    struct d3d12_gl_device *device;
    CRITICAL_SECTION mutex;
    CONDITION_VARIABLE changed;
    UINT64 value;
    /* The highest value a queue has been asked to signal: every queue runs on the one Direct3D 11 context
     * in submission order, so work submitted after that signal already follows the work before it. */
    UINT64 issued;
    BOOL has_issued;
    struct gl_waiter *waiters;
    struct gl_fence *next;
};
struct gl_allocator
{
    ID3D12CommandAllocator iface;
    LONG refcount;
    /* The command lists recording into it; like Windows', a list holds no reference the program sees, but
     * the allocator lives on while one uses it. */
    LONG internal_refcount;
    D3D12_COMMAND_LIST_TYPE type;
    struct d3d12_gl_device *device;
    unsigned int recording;
    UINT64 generation;
};
static void allocator_internal_addref(struct gl_allocator *object);
static void allocator_internal_release(struct gl_allocator *object);
enum gl_command_type
{
    GL_COMMAND_CLEAR_RTV, GL_COMMAND_COPY_TEXTURE, GL_COMMAND_TRANSITION,
    GL_COMMAND_PIPELINE, GL_COMMAND_ROOT, GL_COMMAND_RENDER_TARGET,
    GL_COMMAND_VIEWPORT, GL_COMMAND_SCISSOR, GL_COMMAND_TOPOLOGY, GL_COMMAND_DRAW,
    GL_COMMAND_COMPUTE_ROOT, GL_COMMAND_COMPUTE_UAV, GL_COMMAND_DISPATCH,
    GL_COMMAND_COPY_BUFFER, GL_COMMAND_UAV_BARRIER, GL_COMMAND_ALIASING_BARRIER,
    GL_COMMAND_DESCRIPTOR_HEAPS, GL_COMMAND_GRAPHICS_TABLE, GL_COMMAND_COMPUTE_TABLE,
    GL_COMMAND_CLEAR_DSV, GL_COMMAND_STENCIL_REF, GL_COMMAND_DEPTH_BOUNDS,
    GL_COMMAND_GRAPHICS_CONSTANTS, GL_COMMAND_GRAPHICS_CBV,
    GL_COMMAND_VERTEX_BUFFERS, GL_COMMAND_INDEX_BUFFER, GL_COMMAND_COPY_RESOURCE,
    GL_COMMAND_RESOLVE, GL_COMMAND_WRITE_IMMEDIATE,
    /* Commands only the general executor runs. */
    GL_COMMAND_ROOT_TABLE, GL_COMMAND_ROOT_CONSTANTS, GL_COMMAND_ROOT_ADDRESS,
    GL_COMMAND_VIEWPORTS, GL_COMMAND_SCISSORS, GL_COMMAND_BLEND_FACTOR,
    GL_COMMAND_CLEAR_UAV,
    GL_COMMAND_QUERY_BEGIN, GL_COMMAND_QUERY_END, GL_COMMAND_QUERY_RESOLVE,
    GL_COMMAND_PREDICATION, GL_COMMAND_INDIRECT, GL_COMMAND_BUNDLE, GL_COMMAND_CLEAR_STATE,
    GL_COMMAND_SO_TARGETS,
};
struct gl_command
{
    struct gl_command *next;
    enum gl_command_type type;
    union
    {
        struct { struct gl_view *view; FLOAT color[4]; UINT rect_count; RECT *rects; } clear;
        struct
        {
            D3D12_TEXTURE_COPY_LOCATION dst, src;
            UINT x, y, z;
            D3D12_BOX box;
            BOOL has_box;
        } copy;
        D3D12_RESOURCE_TRANSITION_BARRIER transition;
        ID3D12PipelineState *pipeline;
        ID3D12RootSignature *root;
        struct { UINT count; struct gl_view *rtv[8], *dsv; } render_targets;
        struct
        {
            struct gl_view *view;
            D3D12_CLEAR_FLAGS flags;
            FLOAT depth;
            UINT8 stencil;
            UINT rect_count;
            RECT *rects;
        } clear_depth;
        UINT stencil_ref;
        struct { FLOAT min, max; } depth_bounds;
        D3D12_VIEWPORT viewport;
        RECT scissor;
        D3D12_PRIMITIVE_TOPOLOGY topology;
        struct { UINT vertices, instances, start_vertex, start_instance; INT base_vertex; BOOL indexed; } draw;
        struct { UINT start, count; struct gl_vertex_binding *bindings; } vertex_buffers;
        struct gl_index_binding index_buffer;
        ID3D12DescriptorHeap *heaps[2];
        struct { UINT parameter, heap_slot; D3D12_GPU_DESCRIPTOR_HANDLE handle; ID3D12DescriptorHeap *heap; } table;
        struct { UINT parameter, offset, count; UINT *values; } constants;
        struct { UINT parameter; struct d3d12_gl_buffer_reference reference; D3D12_GPU_VIRTUAL_ADDRESS address; } cbv;
        struct
        {
            struct gl_view *view;
            struct d3d12_gl_buffer_reference reference;
            D3D12_GPU_VIRTUAL_ADDRESS address;
        } compute_uav;
        ID3D12Resource *barrier_resource;
        D3D12_RESOURCE_ALIASING_BARRIER aliasing;
        struct { UINT x, y, z; } dispatch;
        struct
        {
            ID3D12Resource *dst, *src;
            UINT64 dst_offset, src_offset, size;
        } buffer_copy;
        struct
        {
            ID3D12Resource *dst, *src;
            UINT dst_sub, src_sub;
            DXGI_FORMAT format;
            /* ResolveSubresourceRegion(). */
            BOOL region;
            UINT dst_x, dst_y;
            D3D12_RECT rect;
            D3D12_RESOLVE_MODE mode;
        } resolve;
        struct { UINT count; D3D12_WRITEBUFFERIMMEDIATE_PARAMETER *parameters; } write_immediate;
        struct { BOOL compute; UINT parameter; D3D12_GPU_DESCRIPTOR_HANDLE handle; } root_table;
        struct { BOOL compute; UINT parameter, offset, count; UINT *values; } root_constants;
        struct { BOOL compute; UINT parameter; D3D12_GPU_VIRTUAL_ADDRESS address; } root_address;
        struct { UINT count; D3D12_VIEWPORT *viewports; } viewports;
        struct { UINT count; RECT *rects; } scissors;
        FLOAT blend_factor[4];
        struct { struct gl_view *view; BOOL uint; UINT values[4]; UINT rect_count; RECT *rects; } clear_uav;
        struct
        {
            ID3D12QueryHeap *heap;
            D3D12_QUERY_TYPE type;
            UINT index, count;
            ID3D12Resource *buffer;
            UINT64 offset;
        } query;
        struct { ID3D12Resource *buffer; UINT64 offset; D3D12_PREDICATION_OP op; } predication;
        ID3D12GraphicsCommandList *bundle;
        struct { UINT start, count; D3D12_STREAM_OUTPUT_BUFFER_VIEW *views; } so_targets;
        struct
        {
            ID3D12CommandSignature *signature;
            UINT max_count;
            ID3D12Resource *arguments, *count;
            UINT64 argument_offset, count_offset;
        } indirect;
    } u;
};
struct gl_graphics_bindings
{
    ID3D12DescriptorHeap *heaps[2];
    D3D12_GPU_DESCRIPTOR_HANDLE handles[D3D12_GL_MAX_ROOT_PARAMETERS];
    BOOL set[D3D12_GL_MAX_ROOT_PARAMETERS];
};
struct gl_render_pass_end
{
    D3D12_RENDER_PASS_ENDING_ACCESS access;
    D3D12_RENDER_PASS_ENDING_ACCESS_RESOLVE_SUBRESOURCE_PARAMETERS *subresources;
};
struct gl_list
{
    ID3D12GraphicsCommandList iface;
    LONG refcount;
    struct d3d12_gl_device *device;
    struct gl_allocator *allocator;
    D3D12_COMMAND_LIST_TYPE type;
    UINT64 generation;
    BOOL recording;
    HRESULT error;
    /* Something in the list needs the general executor. */
    BOOL general;
    /* Submissions of the list that a queue holds back behind a Wait. */
    UINT held;
    struct gl_command *commands, **tail;
    /* Non-owning pointers into commands; commands retain the objects. */
    ID3D12PipelineState *record_pipeline;
    ID3D12RootSignature *record_root, *record_compute_root;
    struct gl_view *record_uav;
    D3D12_PRIMITIVE_TOPOLOGY record_topology;
    BOOL record_viewport, record_scissor, record_target;
    struct gl_graphics_bindings record_bindings, record_compute_bindings;
    struct gl_view *record_dsv;
    UINT record_stencil_ref;
    struct d3d12_gl_root_argument record_arguments[D3D12_GL_MAX_ROOT_PARAMETERS];
    struct gl_vertex_binding record_vertex_buffers[32];
    struct gl_index_binding record_index_buffer;
    BOOL render_pass;
    D3D12_RENDER_PASS_FLAGS render_pass_flags;
    struct gl_render_pass_end render_pass_targets[8];
    struct gl_render_pass_end render_pass_depth, render_pass_stencil;
};
static const ID3D12CommandQueueVtbl queue_vtbl;
static const IWineDXGISwapChainFactoryVtbl swapchain_factory_vtbl;
static const ID3D12FenceVtbl fence_vtbl;
static const ID3D12CommandAllocatorVtbl allocator_vtbl;
static const struct gl_list_vtbl
{
    ID3D12GraphicsCommandListVtbl list;
    void (STDMETHODCALLTYPE *AtomicCopyBufferUINT)(ID3D12GraphicsCommandList6 *, ID3D12Resource *, UINT64,
            ID3D12Resource *, UINT64, UINT, ID3D12Resource *const *, const D3D12_SUBRESOURCE_RANGE_UINT64 *);
    void (STDMETHODCALLTYPE *AtomicCopyBufferUINT64)(ID3D12GraphicsCommandList6 *, ID3D12Resource *, UINT64,
            ID3D12Resource *, UINT64, UINT, ID3D12Resource *const *, const D3D12_SUBRESOURCE_RANGE_UINT64 *);
    void (STDMETHODCALLTYPE *OMSetDepthBounds)(ID3D12GraphicsCommandList6 *, FLOAT, FLOAT);
    void (STDMETHODCALLTYPE *SetSamplePositions)(ID3D12GraphicsCommandList6 *, UINT, UINT, D3D12_SAMPLE_POSITION *);
    void (STDMETHODCALLTYPE *ResolveSubresourceRegion)(ID3D12GraphicsCommandList6 *, ID3D12Resource *, UINT,
            UINT, UINT, ID3D12Resource *, UINT, D3D12_RECT *, DXGI_FORMAT, D3D12_RESOLVE_MODE);
    void (STDMETHODCALLTYPE *SetViewInstanceMask)(ID3D12GraphicsCommandList6 *, UINT);
    void (STDMETHODCALLTYPE *WriteBufferImmediate)(ID3D12GraphicsCommandList6 *, UINT,
            const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER *, const D3D12_WRITEBUFFERIMMEDIATE_MODE *);
    void (STDMETHODCALLTYPE *SetProtectedResourceSession)(ID3D12GraphicsCommandList6 *,
            ID3D12ProtectedResourceSession *);
    void (STDMETHODCALLTYPE *BeginRenderPass)(ID3D12GraphicsCommandList6 *, UINT,
            const D3D12_RENDER_PASS_RENDER_TARGET_DESC *, const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC *,
            D3D12_RENDER_PASS_FLAGS);
    void (STDMETHODCALLTYPE *EndRenderPass)(ID3D12GraphicsCommandList6 *);
    void (STDMETHODCALLTYPE *InitializeMetaCommand)(ID3D12GraphicsCommandList6 *, ID3D12MetaCommand *,
            const void *, SIZE_T);
    void (STDMETHODCALLTYPE *ExecuteMetaCommand)(ID3D12GraphicsCommandList6 *, ID3D12MetaCommand *,
            const void *, SIZE_T);
    void (STDMETHODCALLTYPE *BuildRaytracingAccelerationStructure)(ID3D12GraphicsCommandList6 *,
            const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC *, UINT,
            const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC *);
    void (STDMETHODCALLTYPE *EmitRaytracingAccelerationStructurePostbuildInfo)(ID3D12GraphicsCommandList6 *,
            const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC *, UINT,
            const D3D12_GPU_VIRTUAL_ADDRESS *);
    void (STDMETHODCALLTYPE *CopyRaytracingAccelerationStructure)(ID3D12GraphicsCommandList6 *,
            D3D12_GPU_VIRTUAL_ADDRESS, D3D12_GPU_VIRTUAL_ADDRESS,
            D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE);
    void (STDMETHODCALLTYPE *SetPipelineState1)(ID3D12GraphicsCommandList6 *, ID3D12StateObject *);
    void (STDMETHODCALLTYPE *DispatchRays)(ID3D12GraphicsCommandList6 *, const D3D12_DISPATCH_RAYS_DESC *);
    void (STDMETHODCALLTYPE *RSSetShadingRate)(ID3D12GraphicsCommandList6 *, D3D12_SHADING_RATE,
            const D3D12_SHADING_RATE_COMBINER *);
    void (STDMETHODCALLTYPE *RSSetShadingRateImage)(ID3D12GraphicsCommandList6 *, ID3D12Resource *);
    void (STDMETHODCALLTYPE *DispatchMesh)(ID3D12GraphicsCommandList6 *, UINT, UINT, UINT);
} list_vtbl;

/* Names the texture behind a view for command traces. */
static const char *debug_view(const struct gl_view *view)
{
    D3D11_TEXTURE2D_DESC desc;
    ID3D11Texture2D *texture;
    const char *ret;
    if (!view) return "(null)";
    if (FAILED(ID3D11Resource_QueryInterface(view->resource, &IID_ID3D11Texture2D, (void **)&texture)))
        return wine_dbg_sprintf("%p [resource %p]", view, view->resource);
    ID3D11Texture2D_GetDesc(texture, &desc);
    ret = wine_dbg_sprintf("%p [texture %p %ux%u format %u mips %u layers %u]", view, view->resource,
            desc.Width, desc.Height, desc.Format, desc.MipLevels, desc.ArraySize);
    ID3D11Texture2D_Release(texture);
    return ret;
}

/* Optional diagnostic capture of render targets. WINESKIN_D3D12_DUMP_TARGETS
 * names an existing Windows-path directory. While a file named "trigger"
 * exists there, the color target is written as a 32-bit BMP after every draw
 * and clear, and the commands of that frame are listed in "frame.txt"; the
 * swapchain removes the trigger when it presents. */
static LONG target_dump_frame, target_dump_step;
static BOOL target_dump_directory(char *directory, UINT size);

static void target_dump_note(const char *format, ...)
{
    char directory[MAX_PATH], path[MAX_PATH], line[1024];
    va_list args;
    DWORD written;
    HANDLE file;
    int length;
    if (!target_dump_frame || !target_dump_directory(directory, sizeof(directory))) return;
    va_start(args, format);
    length = vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    if (length < 0) return;
    length = min(length, (int)sizeof(line) - 1);
    snprintf(path, sizeof(path), "%s\\frame.txt", directory);
    file = CreateFileA(path, FILE_APPEND_DATA, FILE_SHARE_READ, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return;
    WriteFile(file, line, length, &written, NULL);
    CloseHandle(file);
}

/* A command goes to the "d3d12_cmd" channel and, while a frame is being
 * captured, to its command list. */
#define CMD_TRACE(...) do { TRACE_(d3d12_cmd)(__VA_ARGS__); if (target_dump_frame) target_dump_note(__VA_ARGS__); } while (0)

static BOOL target_dump_directory(char *directory, UINT size)
{
    static LONG state; /* 0 unknown, 1 disabled, 2 enabled */
    char trigger[MAX_PATH];
    DWORD length;
    if (state == 1) return FALSE;
    length = GetEnvironmentVariableA("WINESKIN_D3D12_DUMP_TARGETS", directory, size);
    if (!length || length >= size - 80) { state = 1; return FALSE; }
    state = 2;
    snprintf(trigger, sizeof(trigger), "%s\\trigger", directory);
    return GetFileAttributesA(trigger) != INVALID_FILE_ATTRIBUTES;
}

void d3d12_gl_target_dump_present(void)
{
    char directory[MAX_PATH], trigger[MAX_PATH];
    if (!target_dump_directory(directory, sizeof(directory))) return;
    if (InterlockedIncrement(&target_dump_frame) < 2) return;
    snprintf(trigger, sizeof(trigger), "%s\\trigger", directory);
    DeleteFileA(trigger);
    target_dump_frame = target_dump_step = 0;
}

static void target_dump(struct d3d12_gl_device *device, const struct gl_view *view, const char *what)
{
    char directory[MAX_PATH], path[MAX_PATH];
    D3D11_MAPPED_SUBRESOURCE mapped;
    D3D11_TEXTURE2D_DESC desc;
    BITMAPFILEHEADER file_header = {0};
    BITMAPINFOHEADER info = {0};
    ID3D11Resource *resource;
    ID3D11Texture2D *texture, *staging;
    DWORD written;
    HANDLE file;
    BYTE *row;
    UINT x, y, step;
    if (!view || !target_dump_directory(directory, sizeof(directory)) || !target_dump_frame) return;
    if ((step = InterlockedIncrement(&target_dump_step)) > 2000) return;
    resource = view->resource;
    if (FAILED(ID3D11Resource_QueryInterface(resource, &IID_ID3D11Texture2D, (void **)&texture))) return;
    ID3D11Texture2D_GetDesc(texture, &desc);
    desc.MipLevels = desc.ArraySize = 1;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = desc.MiscFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM
            && SUCCEEDED(ID3D11Device_CreateTexture2D(device->d3d11_device, &desc, NULL, &staging)))
    {
        ID3D11DeviceContext_CopySubresourceRegion(device->d3d11_context, (ID3D11Resource *)staging, 0, 0, 0, 0, resource, 0, NULL);
        if (SUCCEEDED(ID3D11DeviceContext_Map(device->d3d11_context, (ID3D11Resource *)staging, 0, D3D11_MAP_READ, 0, &mapped)))
        {
            snprintf(path, sizeof(path), "%s\\%04u-%s-%p.bmp", directory, step, what, resource);
            target_dump_note("  -> image %04u-%s-%p.bmp\n", step, what, resource);
            file = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
            if (file != INVALID_HANDLE_VALUE && (row = malloc(desc.Width * 4)))
            {
                file_header.bfType = 0x4d42;
                file_header.bfOffBits = sizeof(file_header) + sizeof(info);
                file_header.bfSize = file_header.bfOffBits + desc.Width * desc.Height * 4;
                info.biSize = sizeof(info);
                info.biWidth = desc.Width;
                info.biHeight = -(LONG)desc.Height;
                info.biPlanes = 1;
                info.biBitCount = 32;
                WriteFile(file, &file_header, sizeof(file_header), &written, NULL);
                WriteFile(file, &info, sizeof(info), &written, NULL);
                for (y = 0; y < desc.Height; ++y)
                {
                    const BYTE *source = (const BYTE *)mapped.pData + (SIZE_T)y * mapped.RowPitch;
                    for (x = 0; x < desc.Width; ++x)
                    {
                        row[x * 4] = source[x * 4 + 2];
                        row[x * 4 + 1] = source[x * 4 + 1];
                        row[x * 4 + 2] = source[x * 4];
                        row[x * 4 + 3] = source[x * 4 + 3];
                    }
                    WriteFile(file, row, desc.Width * 4, &written, NULL);
                }
                free(row);
            }
            if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
            ID3D11DeviceContext_Unmap(device->d3d11_context, (ID3D11Resource *)staging, 0);
        }
        ID3D11Texture2D_Release(staging);
    }
    ID3D11Texture2D_Release(texture);
}

static HRESULT device_removed_reason(struct d3d12_gl_device *device)
{
    return InterlockedCompareExchange(&device->removed_reason, S_OK, S_OK);
}

static void list_set_error(struct gl_list *list, HRESULT reason, const char *operation, UINT line)
{
    if (FAILED(reason) && SUCCEEDED(list->error))
    {
        if (SUCCEEDED(device_removed_reason(list->device)))
            WARN("Command list %p first recording failure at %s:%u, hr %#lx.\n", list, operation, line, reason);
        list->error = reason;
    }
}

/* The device mutex protects fence registration and destruction. Always take it
 * before a fence mutex; fence wait functions never take the device mutex. */
void d3d12_gl_device_mark_removed_at(struct d3d12_gl_device *device, HRESULT reason, const char *function, unsigned int line)
{
    struct gl_fence *fence;
    struct gl_waiter *waiter;
    if (SUCCEEDED(reason)) return;
    d3d12_gl_device_lock(device);
    if (InterlockedCompareExchange(&device->removed_reason, reason, S_OK) != S_OK)
    {
        d3d12_gl_device_unlock(device);
        return;
    }
    WARN("Device %p first removal reason %#lx, from %s:%u.\n", device, reason, function, line);
    for (fence = device->fences; fence; fence = fence->next)
    {
        EnterCriticalSection(&fence->mutex);
        while ((waiter = fence->waiters))
        {
            fence->waiters = waiter->next;
            if (!waiter_fire(waiter))
                WARN("Failed to wake removed-device fence event, error %lu.\n", GetLastError());
        }
        WakeAllConditionVariable(&fence->changed);
        LeaveCriticalSection(&fence->mutex);
    }
    d3d12_gl_device_unlock(device);
}

/* What a render pass does at its end with each render target, the depth and the stencil: the ending
 * access, with the subresources a resolve names and holds until EndRenderPass resolves them. */
static void render_pass_end_clear(struct gl_render_pass_end *end)
{
    if (end->access.Type == D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_RESOLVE)
    {
        if (end->access.Resolve.pSrcResource) d3d12_gl_resource_drop(end->access.Resolve.pSrcResource);
        if (end->access.Resolve.pDstResource) d3d12_gl_resource_drop(end->access.Resolve.pDstResource);
    }
    free(end->subresources);
    memset(end, 0, sizeof(*end));
}

static HRESULT render_pass_end_set(struct gl_render_pass_end *end,
        const D3D12_RENDER_PASS_ENDING_ACCESS *access)
{
    SIZE_T size;

    memset(end, 0, sizeof(*end));
    if (!access) return S_OK;
    if (access->Type > D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_NO_ACCESS) return E_INVALIDARG;
    end->access = *access;
    if (access->Type != D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_RESOLVE) return S_OK;
    if (!access->Resolve.pSrcResource || !access->Resolve.pDstResource
            || (access->Resolve.SubresourceCount && !access->Resolve.pSubresourceParameters))
        return E_INVALIDARG;
    if (access->Resolve.SubresourceCount
            && !(end->subresources = calloc(access->Resolve.SubresourceCount, sizeof(*end->subresources))))
        return E_OUTOFMEMORY;
    size = (SIZE_T)access->Resolve.SubresourceCount * sizeof(*end->subresources);
    if (size) memcpy(end->subresources, access->Resolve.pSubresourceParameters, size);
    end->access.Resolve.pSubresourceParameters = end->subresources;
    d3d12_gl_resource_hold(end->access.Resolve.pSrcResource);
    d3d12_gl_resource_hold(end->access.Resolve.pDstResource);
    return S_OK;
}

static void list_render_pass_clear(struct gl_list *list)
{
    UINT i;
    for (i = 0; i < ARRAY_SIZE(list->render_pass_targets); ++i)
        render_pass_end_clear(&list->render_pass_targets[i]);
    render_pass_end_clear(&list->render_pass_depth);
    render_pass_end_clear(&list->render_pass_stencil);
    list->render_pass = FALSE;
    list->render_pass_flags = 0;
}

/* Command lists own snapshots of CPU descriptors and retain their resources.
 * No immediate-context calls are made during recording. */
static void list_clear_commands(struct gl_list *list)
{
    struct gl_command *command;
    UINT i;
    list_render_pass_clear(list);
    while ((command = list->commands))
    {
        list->commands = command->next;
        switch (command->type)
        {
            case GL_COMMAND_CLEAR_RTV:
                d3d12_gl_view_release(command->u.clear.view);
                free(command->u.clear.rects);
                break;
            case GL_COMMAND_COPY_TEXTURE:
                d3d12_gl_resource_drop(command->u.copy.dst.pResource);
                d3d12_gl_resource_drop(command->u.copy.src.pResource);
                break;
            case GL_COMMAND_TRANSITION:
                d3d12_gl_resource_drop(command->u.transition.pResource);
                break;
            case GL_COMMAND_PIPELINE:
                ID3D12PipelineState_Release(command->u.pipeline);
                break;
            case GL_COMMAND_ROOT:
            case GL_COMMAND_COMPUTE_ROOT:
                ID3D12RootSignature_Release(command->u.root);
                break;
            case GL_COMMAND_RENDER_TARGET:
                for (i = 0; i < command->u.render_targets.count; ++i)
                    d3d12_gl_view_release(command->u.render_targets.rtv[i]);
                d3d12_gl_view_release(command->u.render_targets.dsv);
                break;
            case GL_COMMAND_CLEAR_DSV:
                d3d12_gl_view_release(command->u.clear_depth.view);
                free(command->u.clear_depth.rects);
                break;
            case GL_COMMAND_DESCRIPTOR_HEAPS:
                if (command->u.heaps[0]) ID3D12DescriptorHeap_Release(command->u.heaps[0]);
                if (command->u.heaps[1]) ID3D12DescriptorHeap_Release(command->u.heaps[1]);
                break;
            case GL_COMMAND_GRAPHICS_TABLE:
            case GL_COMMAND_COMPUTE_TABLE:
                ID3D12DescriptorHeap_Release(command->u.table.heap);
                break;
            case GL_COMMAND_GRAPHICS_CONSTANTS:
                free(command->u.constants.values);
                break;
            case GL_COMMAND_GRAPHICS_CBV:
                d3d12_gl_buffer_reference_release(&command->u.cbv.reference);
                break;
            case GL_COMMAND_VERTEX_BUFFERS:
                for (i = 0; i < command->u.vertex_buffers.count; ++i)
                    d3d12_gl_buffer_reference_release(&command->u.vertex_buffers.bindings[i].reference);
                free(command->u.vertex_buffers.bindings);
                break;
            case GL_COMMAND_INDEX_BUFFER:
                d3d12_gl_buffer_reference_release(&command->u.index_buffer.reference);
                break;
            case GL_COMMAND_COMPUTE_UAV:
                d3d12_gl_view_release(command->u.compute_uav.view);
                d3d12_gl_buffer_reference_release(&command->u.compute_uav.reference);
                break;
            case GL_COMMAND_COPY_BUFFER:
            case GL_COMMAND_COPY_RESOURCE:
                d3d12_gl_resource_drop(command->u.buffer_copy.dst);
                d3d12_gl_resource_drop(command->u.buffer_copy.src);
                break;
            case GL_COMMAND_RESOLVE:
                d3d12_gl_resource_drop(command->u.resolve.dst);
                d3d12_gl_resource_drop(command->u.resolve.src);
                break;
            case GL_COMMAND_UAV_BARRIER:
                if (command->u.barrier_resource) d3d12_gl_resource_drop(command->u.barrier_resource);
                break;
            case GL_COMMAND_ALIASING_BARRIER:
                if (command->u.aliasing.pResourceBefore) d3d12_gl_resource_drop(command->u.aliasing.pResourceBefore);
                if (command->u.aliasing.pResourceAfter) d3d12_gl_resource_drop(command->u.aliasing.pResourceAfter);
                break;
            case GL_COMMAND_ROOT_CONSTANTS:
                free(command->u.root_constants.values);
                break;
            case GL_COMMAND_VIEWPORTS:
                free(command->u.viewports.viewports);
                break;
            case GL_COMMAND_SCISSORS:
                free(command->u.scissors.rects);
                break;
            case GL_COMMAND_CLEAR_UAV:
                d3d12_gl_view_release(command->u.clear_uav.view);
                free(command->u.clear_uav.rects);
                break;
            case GL_COMMAND_QUERY_BEGIN:
            case GL_COMMAND_QUERY_END:
            case GL_COMMAND_QUERY_RESOLVE:
                ID3D12QueryHeap_Release(command->u.query.heap);
                if (command->u.query.buffer) d3d12_gl_resource_drop(command->u.query.buffer);
                break;
            case GL_COMMAND_PREDICATION:
                if (command->u.predication.buffer) d3d12_gl_resource_drop(command->u.predication.buffer);
                break;
            case GL_COMMAND_BUNDLE:
                ID3D12GraphicsCommandList_Release(command->u.bundle);
                break;
            case GL_COMMAND_SO_TARGETS:
                free(command->u.so_targets.views);
                break;
            case GL_COMMAND_WRITE_IMMEDIATE:
                free(command->u.write_immediate.parameters);
                break;
            case GL_COMMAND_CLEAR_STATE:
                if (command->u.pipeline) ID3D12PipelineState_Release(command->u.pipeline);
                break;
            case GL_COMMAND_INDIRECT:
                d3d12_gl_command_signature_internal_release(command->u.indirect.signature);
                d3d12_gl_resource_drop(command->u.indirect.arguments);
                if (command->u.indirect.count) d3d12_gl_resource_drop(command->u.indirect.count);
                break;
            default:
                break;
        }
        free(command);
    }
    list->tail = &list->commands;
    list->general = FALSE;
    list->record_pipeline = NULL;
    list->record_root = list->record_compute_root = NULL;
    list->record_uav = NULL;
    list->record_topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    list->record_viewport = list->record_scissor = list->record_target = FALSE;
    memset(&list->record_bindings, 0, sizeof(list->record_bindings));
    memset(&list->record_compute_bindings, 0, sizeof(list->record_compute_bindings));
    list->record_dsv = NULL;
    list->record_stencil_ref = 0;
    memset(list->record_arguments, 0, sizeof(list->record_arguments));
    memset(list->record_vertex_buffers, 0, sizeof(list->record_vertex_buffers));
    memset(&list->record_index_buffer, 0, sizeof(list->record_index_buffer));
}

static struct gl_command *list_new_command(struct gl_list *list, enum gl_command_type type)
{
    struct gl_command *command;
    if (!list->recording) { list_set_error(list, E_FAIL, __func__, __LINE__); return NULL; }
    if (FAILED(list->error)) return NULL;
    if (!(command = calloc(1, sizeof(*command))))
    {
        list_set_error(list, E_OUTOFMEMORY, __func__, __LINE__);
        return NULL;
    }
    command->type = type;
    return command;
}

static void list_append_command(struct gl_list *list, struct gl_command *command)
{
    *list->tail = command;
    list->tail = &command->next;
}

static void list_mark_general(struct gl_list *list, const char *reason)
{
    if (!list->general) TRACE("List %p uses the general executor: %s.\n", list, reason);
    list->general = TRUE;
}

/* A root parameter as the general executor sets it: an index of the bound root signature, of the given type. */
static HRESULT general_parameter_check(ID3D12RootSignature *root, UINT index, D3D12_ROOT_PARAMETER_TYPE type)
{
    const struct d3d12_gl_general_root *general = d3d12_gl_root_general(root);
    if (!general || index >= general->parameter_count) return E_INVALIDARG;
    if (general->parameters[index].type != type) return E_INVALIDARG;
    return S_OK;
}

static void list_general_table(struct gl_list *object, BOOL compute, UINT parameter, D3D12_GPU_DESCRIPTOR_HANDLE handle)
{
    struct gl_command *command;
    HRESULT hr;
    if (FAILED(hr = general_parameter_check(compute ? object->record_compute_root : object->record_root,
            parameter, D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE)))
    { list_set_error(object, hr, __func__, __LINE__); return; }
    if (!(command = list_new_command(object, GL_COMMAND_ROOT_TABLE))) return;
    command->u.root_table.compute = compute;
    command->u.root_table.parameter = parameter;
    command->u.root_table.handle = handle;
    list_mark_general(object, "root descriptor table");
    list_append_command(object, command);
}

static void list_general_constants(struct gl_list *object, BOOL compute, UINT parameter, UINT offset,
        UINT count, const void *data)
{
    ID3D12RootSignature *root = compute ? object->record_compute_root : object->record_root;
    const struct d3d12_gl_general_root *general = d3d12_gl_root_general(root);
    struct gl_command *command;
    HRESULT hr;
    if (FAILED(hr = general_parameter_check(root, parameter, D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS))
            || offset > general->parameters[parameter].constant_count
            || count > general->parameters[parameter].constant_count - offset || (count && !data))
    { list_set_error(object, FAILED(hr) ? hr : E_INVALIDARG, __func__, __LINE__); return; }
    if (!(command = list_new_command(object, GL_COMMAND_ROOT_CONSTANTS))) return;
    command->u.root_constants.compute = compute;
    command->u.root_constants.parameter = parameter;
    command->u.root_constants.offset = offset;
    command->u.root_constants.count = count;
    if (count && !(command->u.root_constants.values = malloc(count * sizeof(UINT))))
    { free(command); list_set_error(object, E_OUTOFMEMORY, __func__, __LINE__); return; }
    if (count) memcpy(command->u.root_constants.values, data, count * sizeof(UINT));
    list_mark_general(object, "root constants");
    list_append_command(object, command);
}

static void list_general_address(struct gl_list *object, BOOL compute, UINT parameter,
        D3D12_ROOT_PARAMETER_TYPE type, D3D12_GPU_VIRTUAL_ADDRESS address)
{
    struct gl_command *command;
    HRESULT hr;
    if (FAILED(hr = general_parameter_check(compute ? object->record_compute_root : object->record_root, parameter, type)))
    { list_set_error(object, hr, __func__, __LINE__); return; }
    if (!(command = list_new_command(object, GL_COMMAND_ROOT_ADDRESS))) return;
    command->u.root_address.compute = compute;
    command->u.root_address.parameter = parameter;
    command->u.root_address.address = address;
    list_mark_general(object, "root descriptor");
    list_append_command(object, command);
}

static void graphics_set_heaps(struct gl_graphics_bindings *bindings, ID3D12DescriptorHeap *const *heaps)
{
    if (bindings->heaps[0] != heaps[0] || bindings->heaps[1] != heaps[1])
        memset(bindings->set, 0, sizeof(bindings->set));
    bindings->heaps[0] = heaps[0];
    bindings->heaps[1] = heaps[1];
}

static HRESULT graphics_table_handle(struct d3d12_gl_device *device, ID3D12PipelineState *pipeline,
        ID3D12RootSignature *root, const struct gl_graphics_bindings *bindings, UINT physical_slot, UINT slot, UINT index,
        D3D12_GPU_DESCRIPTOR_HANDLE *handle)
{
    D3D12_DESCRIPTOR_HEAP_TYPE type = slot ? D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER : D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    UINT parameter, offset, stride;
    UINT64 delta;
    HRESULT hr;
    if (FAILED(hr = d3d12_gl_graphics_table_binding_slot(device, pipeline, root, physical_slot, !!slot, index, &parameter, &offset))) return hr;
    if (parameter >= D3D12_GL_MAX_ROOT_PARAMETERS || !bindings->set[parameter] || !bindings->heaps[slot]) return E_INVALIDARG;
    stride = d3d12_gl_descriptor_size(type);
    delta = (UINT64)offset * stride;
    if (bindings->handles[parameter].ptr > ~(UINT64)0 - delta) return E_INVALIDARG;
    handle->ptr = bindings->handles[parameter].ptr + delta;
    return d3d12_gl_descriptor_handle_validate(device, bindings->heaps[slot], type, *handle);
}

static HRESULT graphics_tables_validate(struct d3d12_gl_device *device, ID3D12PipelineState *pipeline,
        ID3D12RootSignature *root, const struct gl_graphics_bindings *bindings)
{
    struct d3d12_gl_shader_specialization specialization;
    D3D12_GPU_DESCRIPTOR_HANDLE handle;
    HRESULT hr;
    UINT i, slot, count;
    if (!d3d12_gl_pipeline_uses_tables(device, pipeline)) return S_OK;
    if (FAILED(hr = d3d12_gl_specialization_get(device, pipeline, &specialization))) return hr;
    count = specialization.enabled ? specialization.binding_count : 1;
    for (slot = 0; slot < count; ++slot)
        for (i = 0; i < 2; ++i)
        {
            if (i && specialization.enabled && specialization.bindings[slot].samplerless) continue;
            if (FAILED(hr = graphics_table_handle(device, pipeline, root, bindings, slot, i, 0, &handle))) return hr;
        }
    return S_OK;
}

static HRESULT graphics_tables_bind_values(struct d3d12_gl_device *device, ID3D12PipelineState *pipeline,
        ID3D12RootSignature *root, const struct gl_graphics_bindings *bindings,
        const struct d3d12_gl_root_argument *arguments, const UINT *flat)
{
    struct gl_view *srvs[D3D12_GL_MAX_SHADER_BINDINGS] = {NULL};
    struct gl_sampler *samplers[D3D12_GL_MAX_SHADER_BINDINGS] = {NULL};
    struct d3d12_gl_shader_specialization specialization;
    D3D_SRV_DIMENSION dimension;
    D3D12_GPU_DESCRIPTOR_HANDLE handles[2];
    UINT slot, count = 0, index;
    HRESULT hr;
    if (FAILED(hr = d3d12_gl_specialization_get(device, pipeline, &specialization))) return hr;
    if (d3d12_gl_pipeline_uses_tables(device, pipeline))
        count = specialization.enabled ? specialization.binding_count : 1;
    if (count > D3D12_GL_MAX_SHADER_BINDINGS) return E_INVALIDARG;
    for (slot = 0; slot < count; ++slot)
    {
        index = 0;
        dimension = specialization.srv_dimension ? specialization.srv_dimension : D3D_SRV_DIMENSION_TEXTURE2D;
        if (specialization.enabled)
        {
            hr = d3d12_gl_descriptor_index_evaluate(device, pipeline, root, arguments, slot, flat, &index);
            if (FAILED(hr)) goto done;
            dimension = specialization.bindings[slot].srv_dimension;
            /* This guarantee belongs to this exact expression/sample pair.
             * Index zero in any other binding is an ordinary descriptor. */
            if (specialization.bindings[slot].zero_is_null && !index) continue;
        }
        if (FAILED(hr = graphics_table_handle(device, pipeline, root, bindings, slot, 0, index, &handles[0]))) goto done;
        hr = d3d12_gl_srv_acquire(device, bindings->heaps[0], handles[0], &srvs[slot]);
        ++d3d12_gl_perf.srv_binds;
        CMD_TRACE("pixel slot %u: descriptor index %u, view %s, hr %#lx.\n", slot, index, debug_view(srvs[slot]), hr);
        if (FAILED(hr)) goto done;
        if (srvs[slot] && srvs[slot]->desc.srv.ViewDimension != dimension) { hr = E_INVALIDARG; goto done; }
        if (!specialization.enabled || !specialization.bindings[slot].samplerless)
        {
            if (FAILED(hr = graphics_table_handle(device, pipeline, root, bindings, slot, 1, index, &handles[1]))) goto done;
            if (FAILED(hr = d3d12_gl_sampler_acquire(device, bindings->heaps[1], handles[1], &samplers[slot]))) goto done;
            if (samplers[slot] && (TRACE_ON(d3d12_cmd) || target_dump_frame))
            {
                D3D11_SAMPLER_DESC sampler_desc = *d3d12_gl_sampler_desc(samplers[slot]);
                CMD_TRACE("pixel slot %u sampler %p: filter %#x, address %u/%u/%u, LOD %g to %g bias %g, anisotropy %u.\n",
                        slot, samplers[slot], sampler_desc.Filter, sampler_desc.AddressU, sampler_desc.AddressV,
                        sampler_desc.AddressW, sampler_desc.MinLOD, sampler_desc.MaxLOD, sampler_desc.MipLODBias,
                        sampler_desc.MaxAnisotropy);
            }
        }
    }
    /* Clear unused physical slots too, avoiding stale views across PSO changes. */
    if (device->pixel_resources_known && !memcmp(device->pixel_views, srvs, sizeof(device->pixel_views))
            && !memcmp(device->pixel_samplers, samplers, sizeof(device->pixel_samplers)))
        ++d3d12_gl_perf.texture_bind_skips;
    else
    {
        d3d12_gl_set_shader_resources(device, D3D12_GL_STAGE_PS, 0, D3D12_GL_MAX_SHADER_BINDINGS, srvs);
        d3d12_gl_set_samplers(device, D3D12_GL_STAGE_PS, 0, D3D12_GL_MAX_SHADER_BINDINGS, samplers);
        memcpy(device->pixel_views, srvs, sizeof(device->pixel_views));
        memcpy(device->pixel_samplers, samplers, sizeof(device->pixel_samplers));
        device->pixel_resources_known = TRUE;
    }
    hr = S_OK;
done:
    for (slot = 0; slot < D3D12_GL_MAX_SHADER_BINDINGS; ++slot)
    {
        d3d12_gl_sampler_release(samplers[slot]);
        d3d12_gl_view_release(srvs[slot]);
    }
    return hr;
}

static void graphics_apply_constants(struct d3d12_gl_root_argument *arguments, const struct gl_command *command)
{
    struct d3d12_gl_root_argument *argument = &arguments[command->u.constants.parameter];
    UINT i;
    for (i = 0; i < command->u.constants.count; ++i)
    {
        argument->constants[command->u.constants.offset + i] = command->u.constants.values[i];
        argument->constants_defined |= (UINT64)1 << (command->u.constants.offset + i);
    }
}

static HRESULT vertex_draw_validate(struct d3d12_gl_device *device, ID3D12PipelineState *pipeline,
        const struct gl_vertex_binding vertices[32], const struct gl_index_binding *indices,
        const struct gl_command *command, BOOL execute)
{
    struct d3d12_gl_vertex_input input;
    UINT64 max_vertex, element, end, index_bytes;
    INT64 signed_vertex;
    UINT i, value, index_size;
    UINT16 value16;
    HRESULT hr;
    if (FAILED(hr = d3d12_gl_vertex_input_get(device, pipeline, &input))) return hr;
    if (!command->u.draw.vertices || !command->u.draw.instances) return S_OK;
    if (command->u.draw.indexed)
    {
        if (!indices->reference.owner) return E_INVALIDARG;
        index_size = indices->view.Format == DXGI_FORMAT_R16_UINT ? 2 : 4;
        index_bytes = ((UINT64)command->u.draw.start_vertex + command->u.draw.vertices) * index_size;
        if (index_bytes > indices->view.SizeInBytes) return E_INVALIDARG;
        max_vertex = command->u.draw.base_vertex > 0 ? command->u.draw.base_vertex : 0;
        /* Upload contents may be filled after Close. Inspect indices only when
         * executing, and never read back GPU indices just for validation. */
        if (execute && indices->reference.cpu_data)
        {
            for (i = 0; i < command->u.draw.vertices; ++i)
            {
                const BYTE *data = indices->reference.cpu_data
                        + ((SIZE_T)command->u.draw.start_vertex + i) * index_size;
                if (index_size == 2) { memcpy(&value16, data, 2); value = value16; }
                else memcpy(&value, data, 4);
                signed_vertex = (INT64)value + command->u.draw.base_vertex;
                if (signed_vertex < 0) return E_INVALIDARG;
                if ((UINT64)signed_vertex > max_vertex) max_vertex = signed_vertex;
            }
        }
    }
    else max_vertex = (UINT64)command->u.draw.start_vertex + command->u.draw.vertices - 1;
    for (i = 0; i < 32; ++i)
    {
        if (!(input.slot_mask & (1u << i))) continue;
        if (!vertices[i].reference.owner) return E_INVALIDARG;
        if (input.per_instance[i])
            element = (UINT64)command->u.draw.start_instance
                    + (input.step[i] ? (command->u.draw.instances - 1) / input.step[i] : 0);
        else element = max_vertex;
        end = element * vertices[i].view.StrideInBytes + input.extent[i];
        if (end > vertices[i].view.SizeInBytes) return E_INVALIDARG;
    }
    return S_OK;
}

/* CPU-visible memory bound as a vertex or index buffer is mirrored in a native
 * buffer that the device keeps for that address. When a list executes, the
 * byte range its draws read from the address is uploaded to the mirror once. */
struct gl_upload_mirror
{
    const BYTE *data;
    UINT bind_flags, size;
    ID3D11Buffer *buffer;
    UINT64 last_used;
};
struct gl_upload_mirrors
{
    struct gl_upload_mirror entries[64];
    UINT64 clock;
};
struct gl_upload_copy
{
    const BYTE *data;
    UINT size, bind_flags;
    ID3D11Buffer *buffer;
};
struct gl_upload_copies
{
    struct gl_upload_copy entries[64];
    UINT count;
    /* The byte range from each bound address that the list's draws read.
     * Without a complete table a whole view is uploaded. */
    struct { const BYTE *data; UINT bind_flags; UINT64 begin, end; } extents[128];
    UINT extent_count;
    BOOL extents_complete;
};

void d3d12_gl_upload_mirrors_destroy(struct d3d12_gl_device *device)
{
    UINT i;
    if (!device->upload_mirrors) return;
    for (i = 0; i < ARRAY_SIZE(device->upload_mirrors->entries); ++i)
        if (device->upload_mirrors->entries[i].buffer) ID3D11Buffer_Release(device->upload_mirrors->entries[i].buffer);
    free(device->upload_mirrors);
    device->upload_mirrors = NULL;
}

static void upload_extent_note(struct gl_upload_copies *copies, const BYTE *data, UINT bind_flags,
        UINT64 begin, UINT64 end)
{
    UINT i;
    if (begin >= end) return;
    for (i = 0; i < copies->extent_count; ++i)
        if (copies->extents[i].data == data && copies->extents[i].bind_flags == bind_flags)
        {
            copies->extents[i].begin = min(copies->extents[i].begin, begin);
            copies->extents[i].end = max(copies->extents[i].end, end);
            return;
        }
    if (copies->extent_count == ARRAY_SIZE(copies->extents)) { copies->extents_complete = FALSE; return; }
    copies->extents[copies->extent_count].data = data;
    copies->extents[copies->extent_count].bind_flags = bind_flags;
    copies->extents[copies->extent_count].begin = begin;
    copies->extents[copies->extent_count++].end = end;
}

static HRESULT materialize_buffer(struct d3d12_gl_device *device, struct gl_upload_copies *copies,
        const struct d3d12_gl_buffer_reference *reference, UINT size, UINT bind_flags, ID3D11Buffer **out, UINT *offset)
{
    struct gl_upload_mirror *mirror = NULL, *oldest = NULL;
    D3D11_BUFFER_DESC desc = {0};
    D3D11_BOX box = {0, 0, 0, 0, 1, 1};
    struct gl_upload_copy *copy;
    UINT64 begin = 0, end = size;
    HRESULT hr;
    UINT i;
    if (!reference->cpu_data) return d3d12_gl_buffer_materialize(device, reference, size, bind_flags, out, offset);
    *out = NULL;
    *offset = 0;
    if (!reference->owner || !size || size > reference->size) return E_INVALIDARG;
    for (i = 0; i < copies->count; ++i)
    {
        copy = &copies->entries[i];
        if (copy->bind_flags != bind_flags || reference->cpu_data != copy->data) continue;
        ID3D11Buffer_AddRef(*out = copy->buffer);
        return S_OK;
    }
    if (copies->extents_complete)
    {
        begin = end = 0;
        for (i = 0; i < copies->extent_count; ++i)
            if (copies->extents[i].data == reference->cpu_data && copies->extents[i].bind_flags == bind_flags)
            {
                begin = copies->extents[i].begin;
                end = min(copies->extents[i].end, size);
            }
        if (begin > end) begin = end;
    }
    if (!device->upload_mirrors && !(device->upload_mirrors = calloc(1, sizeof(*device->upload_mirrors))))
        return E_OUTOFMEMORY;
    for (i = 0; i < ARRAY_SIZE(device->upload_mirrors->entries); ++i)
    {
        struct gl_upload_mirror *entry = &device->upload_mirrors->entries[i];
        if (entry->buffer && entry->data == reference->cpu_data && entry->bind_flags == bind_flags) { mirror = entry; break; }
        if (!oldest || entry->last_used < oldest->last_used) oldest = entry;
    }
    if (!mirror) mirror = oldest;
    if (mirror->data != reference->cpu_data || mirror->bind_flags != bind_flags || !mirror->buffer || mirror->size < end)
    {
        if (mirror->buffer) ID3D11Buffer_Release(mirror->buffer);
        memset(mirror, 0, sizeof(*mirror));
        /* Room to grow, so a stream that lengthens a little each frame keeps its buffer. */
        desc.ByteWidth = min((UINT64)size, max((end + 0xffff) & ~(UINT64)0xffff, 0x10000));
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = bind_flags;
        if (FAILED(hr = ID3D11Device_CreateBuffer(device->d3d11_device, &desc, NULL, &mirror->buffer))) return hr;
        mirror->data = reference->cpu_data;
        mirror->bind_flags = bind_flags;
        mirror->size = desc.ByteWidth;
        ++d3d12_gl_perf.upload_mirrors_created;
    }
    mirror->last_used = ++device->upload_mirrors->clock;
    if (begin < end)
    {
        box.left = begin;
        box.right = end;
        ID3D11DeviceContext_UpdateSubresource(device->d3d11_context, (ID3D11Resource *)mirror->buffer, 0, &box,
                reference->cpu_data + begin, 0, 0);
        ++d3d12_gl_perf.upload_copies;
        d3d12_gl_perf.upload_copy_bytes += end - begin;
    }
    ID3D11Buffer_AddRef(*out = mirror->buffer);
    if (copies->count < ARRAY_SIZE(copies->entries))
    {
        copy = &copies->entries[copies->count++];
        copy->data = reference->cpu_data;
        copy->size = size;
        copy->bind_flags = bind_flags;
        ID3D11Buffer_AddRef(copy->buffer = *out);
    }
    return S_OK;
}

static HRESULT execute_vertex_buffers(struct d3d12_gl_device *device, const struct gl_command *command,
        struct gl_vertex_binding state[32], struct gl_upload_copies *copies)
{
    ID3D11Buffer *buffers[32] = {NULL};
    UINT strides[32], offsets[32] = {0}, i;
    const struct gl_vertex_binding *binding;
    HRESULT hr = S_OK;
    for (i = 0; i < command->u.vertex_buffers.count; ++i)
    {
        binding = &command->u.vertex_buffers.bindings[i];
        strides[i] = binding->view.StrideInBytes;
        CMD_TRACE("vertex buffer %u: %s owner %p offset %#I64x, %u bytes, stride %u.\n",
                command->u.vertex_buffers.start + i, binding->reference.cpu_data ? "upload" : "GPU",
                binding->reference.owner, binding->reference.offset, binding->view.SizeInBytes, binding->view.StrideInBytes);
        if (binding->reference.owner && FAILED(hr = materialize_buffer(device, copies,
                &binding->reference, binding->view.SizeInBytes, D3D11_BIND_VERTEX_BUFFER, &buffers[i], &offsets[i]))) break;
    }
    if (SUCCEEDED(hr))
    {
        d3d12_gl_set_vertex_buffers(device, command->u.vertex_buffers.start,
                command->u.vertex_buffers.count, buffers, strides, offsets);
        for (i = 0; i < command->u.vertex_buffers.count; ++i)
            state[command->u.vertex_buffers.start + i] = command->u.vertex_buffers.bindings[i];
    }
    for (i = 0; i < command->u.vertex_buffers.count; ++i)
        if (buffers[i]) ID3D11Buffer_Release(buffers[i]);
    return hr;
}

static HRESULT execute_index_buffer(struct d3d12_gl_device *device, const struct gl_command *command,
        struct gl_index_binding *state, struct gl_upload_copies *copies)
{
    ID3D11Buffer *buffer = NULL;
    UINT offset = 0;
    HRESULT hr = S_OK;
    CMD_TRACE("index buffer: %s owner %p offset %#I64x, %u bytes, format %u.\n",
            command->u.index_buffer.reference.cpu_data ? "upload" : "GPU", command->u.index_buffer.reference.owner,
            command->u.index_buffer.reference.offset, command->u.index_buffer.view.SizeInBytes,
            command->u.index_buffer.view.Format);
    if (command->u.index_buffer.reference.owner)
        hr = materialize_buffer(device, copies, &command->u.index_buffer.reference,
                command->u.index_buffer.view.SizeInBytes, D3D11_BIND_INDEX_BUFFER, &buffer, &offset);
    if (SUCCEEDED(hr))
    {
        d3d12_gl_set_index_buffer(device, buffer, command->u.index_buffer.view.Format, offset);
        *state = command->u.index_buffer;
    }
    if (buffer) ID3D11Buffer_Release(buffer);
    return hr;
}

static HRESULT specialization_draw_validate(struct d3d12_gl_device *device, ID3D12PipelineState *pipeline,
        const struct gl_command *command, struct d3d12_gl_shader_specialization *specialization)
{
    HRESULT hr;
    UINT i;
    if (FAILED(hr = d3d12_gl_specialization_get(device, pipeline, specialization))) return hr;
    for (i = 0; i < specialization->flat_count; ++i)
        if (!specialization->flat_inputs[i].per_instance && command->u.draw.instances
                && command->u.draw.vertices % 3) return E_NOTIMPL;
    return S_OK;
}

static HRESULT draw_vertex(const struct gl_command *command, const BYTE *indices, UINT index_size,
        UINT ordinal, UINT64 *vertex)
{
    UINT value;
    UINT16 value16;
    INT64 signed_vertex;
    if (!command->u.draw.indexed)
    {
        *vertex = (UINT64)command->u.draw.start_vertex + ordinal;
        return S_OK;
    }
    if (index_size == 2) { memcpy(&value16, indices + (SIZE_T)ordinal * 2, 2); value = value16; }
    else memcpy(&value, indices + (SIZE_T)ordinal * 4, 4);
    signed_vertex = (INT64)value + command->u.draw.base_vertex;
    if (signed_vertex < 0) return E_INVALIDARG;
    *vertex = signed_vertex;
    return S_OK;
}

static HRESULT emit_native_draw(struct d3d12_gl_device *device, const struct gl_command *command,
        UINT first, UINT count, UINT first_instance, UINT instances)
{
    UINT64 start = (UINT64)command->u.draw.start_vertex + first;
    UINT64 start_instance = (UINT64)command->u.draw.start_instance + first_instance;
    if (start > 0xffffffffu || start_instance > 0xffffffffu) return E_INVALIDARG;
    ++d3d12_gl_perf.native_draws;
    d3d12_gl_perf.native_elements += (UINT64)count * instances;
    if (command->u.draw.indexed)
        ID3D11DeviceContext_DrawIndexedInstanced(device->d3d11_context, count, instances,
                start, command->u.draw.base_vertex, start_instance);
    else
        ID3D11DeviceContext_DrawInstanced(device->d3d11_context, count, instances, start, start_instance);
    return S_OK;
}

/* A run is a range of triangles drawn with one tuple of selector values. */
struct gl_run
{
    UINT first, count;
    UINT tuple[D3D12_GL_MAX_FLAT_SELECTORS];
};

/* The runs of a draw depend only on the bytes of its index buffer and of the
 * vertex buffers its per-vertex selectors read. For GPU buffers the key names
 * where those bytes are, and the entry remembers the byte ranges it read and
 * each backing's write serial at that time, so the runs of a mesh are computed
 * once and reused until one of those ranges is written. */
struct gl_run_key
{
    UINT64 index_id, index_offset;
    UINT index_format, start, count, selector_count;
    INT base_vertex;
    BOOL indexed, sorted;
    struct
    {
        UINT64 id, offset;
        UINT stride, input_offset, width, shift, mask;
    } selectors[D3D12_GL_MAX_FLAT_SELECTORS];
};

/* A byte range relative to its buffer reference, and the backing's serial
 * when it was read. Slot zero is the index buffer, the others the selectors'. */
struct gl_run_dependency
{
    UINT64 serial, offset, size;
};

struct gl_run_entry
{
    struct gl_run_entry *next;
    struct gl_run_key key;
    struct gl_run_dependency dependencies[1 + D3D12_GL_MAX_FLAT_SELECTORS];
    /* Triangles regrouped by selector tuple, or NULL when runs follow the
     * draw's own order. Indices keep the draw's index format; a non-indexed
     * draw gets 32-bit ones. */
    ID3D11Buffer *indices;
    DXGI_FORMAT index_format;
    UINT run_count;
    struct gl_run runs[1];
};

#define GL_RUN_CACHE_BUCKETS 1024
#define GL_RUN_CACHE_LIMIT 8192
struct gl_run_cache
{
    struct gl_run_entry *buckets[GL_RUN_CACHE_BUCKETS];
    UINT count;
};

static void run_entry_destroy(struct gl_run_entry *entry)
{
    if (entry->indices) ID3D11Buffer_Release(entry->indices);
    free(entry);
}

static void run_cache_clear(struct gl_run_cache *cache)
{
    struct gl_run_entry *entry;
    UINT i;
    for (i = 0; i < GL_RUN_CACHE_BUCKETS; ++i)
        while ((entry = cache->buckets[i]))
        {
            cache->buckets[i] = entry->next;
            run_entry_destroy(entry);
        }
    cache->count = 0;
}

void d3d12_gl_run_cache_destroy(struct d3d12_gl_device *device)
{
    if (!device->run_cache) return;
    run_cache_clear(device->run_cache);
    free(device->run_cache);
    device->run_cache = NULL;
}

static UINT run_key_bucket(const struct gl_run_key *key)
{
    const BYTE *bytes = (const BYTE *)key;
    UINT hash = 2166136261u, i;
    for (i = 0; i < sizeof(*key); ++i) hash = (hash ^ bytes[i]) * 16777619u;
    return hash % GL_RUN_CACHE_BUCKETS;
}

static struct gl_run_entry *run_cache_find(struct d3d12_gl_device *device, const struct gl_run_key *key)
{
    struct gl_run_entry *entry;
    if (!device->run_cache) return NULL;
    for (entry = device->run_cache->buckets[run_key_bucket(key)]; entry; entry = entry->next)
        if (!memcmp(&entry->key, key, sizeof(*key))) return entry;
    return NULL;
}

static void run_cache_remove(struct d3d12_gl_device *device, struct gl_run_entry *entry)
{
    struct gl_run_entry **cursor;
    for (cursor = &device->run_cache->buckets[run_key_bucket(&entry->key)]; *cursor; cursor = &(*cursor)->next)
        if (*cursor == entry)
        {
            *cursor = entry->next;
            --device->run_cache->count;
            run_entry_destroy(entry);
            return;
        }
}

/* Whether the bytes an entry was built from are unchanged. */
static BOOL run_entry_current(struct d3d12_gl_device *device, struct gl_run_entry *entry,
        const struct gl_vertex_binding vertices[32], const struct gl_index_binding *index_binding,
        const struct d3d12_gl_shader_specialization *specialization)
{
    struct gl_run_dependency *dependency = &entry->dependencies[0];
    UINT selector;
    if (entry->key.indexed && !d3d12_gl_buffer_reference_unchanged(device, &index_binding->reference,
            dependency->serial, dependency->offset, dependency->size, &dependency->serial)) return FALSE;
    for (selector = 0; selector < specialization->flat_count; ++selector)
    {
        if (specialization->flat_inputs[selector].per_instance) continue;
        dependency = &entry->dependencies[1 + selector];
        if (!d3d12_gl_buffer_reference_unchanged(device, &vertices[specialization->flat_inputs[selector].slot].reference,
                dependency->serial, dependency->offset, dependency->size, &dependency->serial)) return FALSE;
    }
    return TRUE;
}

static void run_cache_add(struct d3d12_gl_device *device, struct gl_run_entry *entry)
{
    UINT bucket;
    if (!device->run_cache && !(device->run_cache = calloc(1, sizeof(*device->run_cache)))) return;
    /* Dropping everything at the limit discards the entries of meshes that
     * are gone. */
    if (device->run_cache->count >= GL_RUN_CACHE_LIMIT)
    {
        run_cache_clear(device->run_cache);
        ++d3d12_gl_perf.run_clears;
    }
    bucket = run_key_bucket(&entry->key);
    entry->next = device->run_cache->buckets[bucket];
    device->run_cache->buckets[bucket] = entry;
    ++device->run_cache->count;
}

/* Fills the key and returns TRUE when every buffer the runs depend on is a GPU
 * buffer with a content identity. */
static BOOL run_key_init(struct d3d12_gl_device *device, struct gl_run_key *key, struct gl_run_dependency *dependencies,
        const struct gl_vertex_binding vertices[32], const struct gl_index_binding *index_binding,
        const struct gl_command *command, const struct d3d12_gl_shader_specialization *specialization, BOOL sorted)
{
    const struct d3d12_gl_flat_input *input;
    UINT selector;
    memset(key, 0, sizeof(*key));
    key->indexed = !!command->u.draw.indexed;
    key->sorted = sorted;
    key->start = command->u.draw.start_vertex;
    key->count = command->u.draw.vertices;
    key->base_vertex = command->u.draw.base_vertex;
    key->selector_count = specialization->flat_count;
    if (command->u.draw.indexed)
    {
        if (!d3d12_gl_buffer_reference_identity(device, &index_binding->reference, &key->index_id,
                &dependencies[0].serial)) return FALSE;
        key->index_offset = index_binding->reference.offset;
        key->index_format = index_binding->view.Format;
    }
    for (selector = 0; selector < specialization->flat_count; ++selector)
    {
        input = &specialization->flat_inputs[selector];
        if (input->per_instance) continue;
        if (!d3d12_gl_buffer_reference_identity(device, &vertices[input->slot].reference,
                &key->selectors[selector].id, &dependencies[1 + selector].serial)) return FALSE;
        key->selectors[selector].offset = vertices[input->slot].reference.offset;
        key->selectors[selector].stride = vertices[input->slot].view.StrideInBytes;
        key->selectors[selector].input_offset = input->offset;
        key->selectors[selector].width = input->width;
        key->selectors[selector].shift = input->shift;
        key->selectors[selector].mask = input->mask;
    }
    return TRUE;
}

struct run_sort_context
{
    const UINT *ids;
    UINT selectors;
};
static struct run_sort_context run_sort_context;

static int __cdecl run_sort_compare(const void *a, const void *b)
{
    UINT x = *(const UINT *)a, y = *(const UINT *)b;
    int order = memcmp(&run_sort_context.ids[(SIZE_T)x * run_sort_context.selectors],
            &run_sort_context.ids[(SIZE_T)y * run_sort_context.selectors],
            run_sort_context.selectors * sizeof(UINT));
    if (order) return order;
    return x < y ? -1 : x > y;
}

/* Builds the runs of a draw from its per-triangle selector tuples. With "sort"
 * the triangles are regrouped by tuple into a new index buffer; otherwise the
 * runs follow the draw's own triangle order. The sort context is protected by
 * the device mutex, which command execution holds. */
static HRESULT run_entry_create(struct d3d12_gl_device *device, const struct gl_command *command,
        const BYTE *indices, UINT index_size, const UINT *ids, UINT triangles, UINT selectors, BOOL sort,
        struct gl_run_entry **out)
{
    D3D11_SUBRESOURCE_DATA data = {0};
    D3D11_BUFFER_DESC desc = {0};
    struct gl_run_entry *entry;
    UINT *order = NULL, i, k, run_count = 1, run, sorted_size = command->u.draw.indexed ? index_size : 4;
    BYTE *sorted = NULL;
    HRESULT hr = S_OK;
    *out = NULL;
    if (!(order = malloc((SIZE_T)triangles * sizeof(*order)))) return E_OUTOFMEMORY;
    for (i = 0; i < triangles; ++i) order[i] = i;
    if (sort)
    {
        run_sort_context.ids = ids;
        run_sort_context.selectors = selectors;
        qsort(order, triangles, sizeof(*order), run_sort_compare);
    }
    for (i = 1; i < triangles; ++i)
        if (memcmp(&ids[(SIZE_T)order[i] * selectors], &ids[(SIZE_T)order[i - 1] * selectors], selectors * sizeof(*ids)))
            ++run_count;
    if (!(entry = calloc(1, offsetof(struct gl_run_entry, runs[run_count])))) { hr = E_OUTOFMEMORY; goto done; }
    entry->run_count = run_count;
    for (i = 0, run = 0; i < triangles; ++i)
    {
        if (i && memcmp(&ids[(SIZE_T)order[i] * selectors], &ids[(SIZE_T)order[i - 1] * selectors], selectors * sizeof(*ids)))
            ++run;
        if (!entry->runs[run].count)
        {
            entry->runs[run].first = i;
            memcpy(entry->runs[run].tuple, &ids[(SIZE_T)order[i] * selectors], selectors * sizeof(*ids));
        }
        ++entry->runs[run].count;
    }
    if (sort && run_count > 1)
    {
        if (!(sorted = malloc((SIZE_T)triangles * 3 * sorted_size))) { hr = E_OUTOFMEMORY; goto done; }
        for (i = 0; i < triangles; ++i)
        {
            if (command->u.draw.indexed)
                memcpy(sorted + (SIZE_T)i * 3 * index_size, indices + (SIZE_T)order[i] * 3 * index_size, 3 * index_size);
            else
                for (k = 0; k < 3; ++k)
                {
                    UINT vertex = order[i] * 3 + k;
                    memcpy(sorted + ((SIZE_T)i * 3 + k) * 4, &vertex, 4);
                }
        }
        desc.ByteWidth = triangles * 3 * sorted_size;
        desc.Usage = D3D11_USAGE_IMMUTABLE;
        desc.BindFlags = D3D11_BIND_INDEX_BUFFER;
        data.pSysMem = sorted;
        if (FAILED(hr = ID3D11Device_CreateBuffer(device->d3d11_device, &desc, &data, &entry->indices))) goto done;
        ++d3d12_gl_perf.regroup_buffers;
        d3d12_gl_perf.regroup_bytes += desc.ByteWidth;
        entry->index_format = sorted_size == 2 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT;
    }
    *out = entry;
    entry = NULL;
done:
    if (entry) run_entry_destroy(entry);
    free(sorted);
    free(order);
    return hr;
}

static UINT selector_value(const BYTE *data, const struct d3d12_gl_flat_input *input)
{
    UINT16 value16;
    UINT value;
    if (input->width == 1) value = *data;
    else if (input->width == 2) { memcpy(&value16, data, 2); value = value16; }
    else memcpy(&value, data, 4);
    return (value >> input->shift) & input->mask;
}

static HRESULT bind_draw_resources(struct d3d12_gl_device *device, ID3D12PipelineState *pipeline,
        ID3D12RootSignature *root, const struct gl_graphics_bindings *bindings,
        const struct d3d12_gl_root_argument *arguments, const UINT *flat)
{
    HRESULT hr;
    ++d3d12_gl_perf.resource_binds;
    if (FAILED(hr = graphics_tables_bind_values(device, pipeline, root, bindings, arguments, flat))) return hr;
    return d3d12_gl_graphics_bind_vertex_resources(device, pipeline, root, arguments,
            bindings->heaps[0], bindings->heaps[1], bindings->handles, bindings->set, flat);
}

/* Reads the per-vertex selector tuple of every triangle of a draw. */
static HRESULT read_triangle_selectors(struct d3d12_gl_device *device, ID3D12PipelineState *pipeline,
        const struct gl_vertex_binding vertices[32], const struct gl_index_binding *index_binding,
        const struct gl_command *command, const struct d3d12_gl_shader_specialization *specialization,
        struct gl_run_dependency *dependencies, UINT **ids_out, BYTE **indices_out, UINT *index_size_out)
{
    const struct d3d12_gl_flat_input *selector_input;
    const struct gl_vertex_binding *input;
    struct gl_index_binding checked_indices;
    struct gl_command checked_command;
    BYTE *indices = NULL, *vertex_data = NULL;
    UINT *ids = NULL, triangles = command->u.draw.vertices / 3, selectors = specialization->flat_count;
    UINT index_size = 0, i, k, selector, value;
    UINT64 vertex, min_vertex = ~(UINT64)0, max_vertex = 0, begin, size;
    BOOL whole_triangles = FALSE;
    static BOOL warned;
    HRESULT hr = S_OK;
    for (selector = 0; selector < selectors; ++selector)
        if (!specialization->flat_inputs[selector].per_instance && specialization->flat_inputs[selector].vertex_stage)
            whole_triangles = TRUE;
    if (!(ids = calloc((SIZE_T)triangles * selectors, sizeof(*ids)))) return E_OUTOFMEMORY;
    if (command->u.draw.indexed)
    {
        index_size = index_binding->view.Format == DXGI_FORMAT_R16_UINT ? 2 : 4;
        size = (UINT64)command->u.draw.vertices * index_size;
        begin = (UINT64)command->u.draw.start_vertex * index_size;
        if (begin > index_binding->view.SizeInBytes || size > index_binding->view.SizeInBytes - begin)
        { hr = E_INVALIDARG; goto done; }
        if (!(indices = malloc((SIZE_T)size))) { hr = E_OUTOFMEMORY; goto done; }
        if (FAILED(hr = d3d12_gl_buffer_reference_read(device, &index_binding->reference, begin, size, indices))) goto done;
        dependencies[0].offset = begin;
        dependencies[0].size = size;
        /* The index snapshot also permits complete VB bounds checks for GPU
         * index sources without mapping per primitive. */
        checked_indices = *index_binding;
        checked_indices.reference.cpu_data = indices;
        checked_indices.view.SizeInBytes = size;
        checked_command = *command;
        checked_command.u.draw.start_vertex = 0;
        if (FAILED(hr = vertex_draw_validate(device, pipeline, vertices, &checked_indices, &checked_command, TRUE))) goto done;
    }
    for (i = 0; i < triangles * 3; i += whole_triangles ? 1 : 3)
    {
        if (FAILED(hr = draw_vertex(command, indices, index_size, i, &vertex))) goto done;
        min_vertex = min(min_vertex, vertex);
        max_vertex = max(max_vertex, vertex);
    }
    for (selector = 0; selector < selectors; ++selector)
    {
        selector_input = &specialization->flat_inputs[selector];
        if (selector_input->per_instance) continue;
        input = &vertices[selector_input->slot];
        if (!input->reference.owner) { hr = E_INVALIDARG; goto done; }
        begin = min_vertex * input->view.StrideInBytes + selector_input->offset;
        size = (max_vertex - min_vertex) * input->view.StrideInBytes + selector_input->width;
        if (begin > input->view.SizeInBytes || size > input->view.SizeInBytes - begin)
        { hr = E_INVALIDARG; goto done; }
        if (!(vertex_data = malloc((SIZE_T)size))) { hr = E_OUTOFMEMORY; goto done; }
        if (FAILED(hr = d3d12_gl_buffer_reference_read(device, &input->reference, begin, size, vertex_data))) goto done;
        dependencies[1 + selector].offset = begin;
        dependencies[1 + selector].size = size;
        for (i = 0; i < triangles; ++i)
        {
            if (FAILED(hr = draw_vertex(command, indices, index_size, i * 3, &vertex))) goto done;
            value = selector_value(vertex_data + (SIZE_T)(vertex - min_vertex) * input->view.StrideInBytes, selector_input);
            ids[(SIZE_T)i * selectors + selector] = value;
            for (k = 1; k < 3 && selector_input->vertex_stage; ++k)
            {
                if (FAILED(hr = draw_vertex(command, indices, index_size, i * 3 + k, &vertex))) goto done;
                if (selector_value(vertex_data + (SIZE_T)(vertex - min_vertex) * input->view.StrideInBytes,
                        selector_input) != value && !warned)
                {
                    warned = TRUE;
                    WARN("A vertex-stage descriptor selector differs within one triangle; using its first vertex.\n");
                }
            }
        }
        free(vertex_data);
        vertex_data = NULL;
    }
    *ids_out = ids;
    *indices_out = indices;
    *index_size_out = index_size;
    ids = NULL;
    indices = NULL;
done:
    free(vertex_data);
    free(indices);
    free(ids);
    return hr;
}

/* Per-vertex selectors split a draw into runs of triangles and per-instance
 * selectors into runs of consecutive instances. Triangle runs use WineD3D's
 * GL_FIRST_VERTEX_CONVENTION. Where blending makes primitive order matter the
 * runs follow the draw's own triangle order; otherwise its triangles are
 * regrouped so that each selector tuple is one run. A triangle run of an
 * instanced draw draws every instance. */
static HRESULT execute_specialized_draw(struct d3d12_gl_device *device, ID3D12PipelineState *pipeline,
        ID3D12RootSignature *root, const struct gl_graphics_bindings *bindings,
        const struct d3d12_gl_root_argument *arguments, const struct gl_vertex_binding vertices[32], const struct gl_index_binding *index_binding,
        const struct gl_command *command, const struct d3d12_gl_shader_specialization *specialization)
{
    const struct d3d12_gl_flat_input *selector_input;
    const struct gl_vertex_binding *input;
    struct gl_run_entry *entry = NULL;
    struct gl_run_dependency dependencies[1 + D3D12_GL_MAX_FLAT_SELECTORS] = {{0}};
    struct gl_run_key key;
    struct wined3d_buffer *saved_indices = NULL;
    enum wined3d_format_id saved_format = WINED3DFMT_UNKNOWN;
    BYTE *indices = NULL, *vertex_data = NULL;
    UINT *triangle_ids = NULL, *instance_ids = NULL, tuple[D3D12_GL_MAX_FLAT_SELECTORS] = {0};
    UINT triangles = command->u.draw.vertices / 3, instances = command->u.draw.instances, saved_offset = 0;
    UINT selectors = specialization->flat_count, index_size = 0, i, first, next, selector, run;
    UINT64 begin, size, first_element, last_element;
    BOOL per_vertex = FALSE, per_instance = FALSE, instances_vary = FALSE, cacheable = FALSE, cached = FALSE, sort;
    HRESULT hr = S_OK;
    if (!command->u.draw.vertices || !instances) return S_OK;
    if (!selectors || selectors > D3D12_GL_MAX_FLAT_SELECTORS) return E_INVALIDARG;
    for (selector = 0; selector < selectors; ++selector)
    {
        if (specialization->flat_inputs[selector].per_instance) per_instance = TRUE;
        else per_vertex = TRUE;
    }
    if (per_vertex)
    {
        if (!triangles) return S_OK;
        sort = !d3d12_gl_pipeline_order_dependent(device, pipeline);
        cacheable = run_key_init(device, &key, dependencies, vertices, index_binding, command, specialization, sort);
        if (cacheable && (entry = run_cache_find(device, &key))
                && !run_entry_current(device, entry, vertices, index_binding, specialization))
        {
            run_cache_remove(device, entry);
            entry = NULL;
            ++d3d12_gl_perf.run_stale;
        }
        if (entry) { cached = TRUE; ++d3d12_gl_perf.run_hits; }
        else
        {
            LONGLONG build_start = d3d12_gl_perf_ticks(), build;
            if (cacheable) ++d3d12_gl_perf.run_misses;
            else ++d3d12_gl_perf.run_uncacheable;
            if (FAILED(hr = read_triangle_selectors(device, pipeline, vertices, index_binding, command,
                    specialization, dependencies, &triangle_ids, &indices, &index_size))) goto done;
            if (FAILED(hr = run_entry_create(device, command, indices, index_size, triangle_ids, triangles,
                    selectors, sort, &entry))) goto done;
            build = d3d12_gl_perf_ticks() - build_start;
            d3d12_gl_perf.run_build_ticks += build;
            d3d12_gl_perf.run_build_max = max(d3d12_gl_perf.run_build_max, build);
            if (cacheable)
            {
                entry->key = key;
                memcpy(entry->dependencies, dependencies, sizeof(entry->dependencies));
                run_cache_add(device, entry);
                cached = !!device->run_cache;
            }
        }
        memcpy(tuple, entry->runs[0].tuple, sizeof(tuple));
        ++d3d12_gl_perf.selector_draws;
        d3d12_gl_perf.runs += entry->run_count;
        if (device->run_cache) d3d12_gl_perf.run_entries = device->run_cache->count;
        if (entry->run_count > 1)
        {
            if (entry->indices) ++d3d12_gl_perf.regrouped_draws;
            else { ++d3d12_gl_perf.ordered_multirun_draws; d3d12_gl_perf.ordered_runs += entry->run_count; }
        }
        if (entry->run_count > d3d12_gl_perf.worst_runs)
        {
            d3d12_gl_perf.worst_runs = entry->run_count;
            d3d12_gl_perf.worst_triangles = triangles;
            d3d12_gl_perf.worst_regrouped = !!entry->indices;
            d3d12_gl_perf.worst_pipeline = pipeline;
        }
        CMD_TRACE("%u triangles in %u runs (%s, %s).\n", triangles, entry->run_count,
                entry->indices ? "regrouped" : "draw order", cacheable ? "cached" : "not cached");
    }
    if (per_instance)
    {
        if (!(instance_ids = calloc((SIZE_T)instances * selectors, sizeof(*instance_ids)))) { hr = E_OUTOFMEMORY; goto done; }
        for (selector = 0; selector < selectors; ++selector)
        {
            selector_input = &specialization->flat_inputs[selector];
            if (!selector_input->per_instance) continue;
            input = &vertices[selector_input->slot];
            if (!input->reference.owner) { hr = E_INVALIDARG; goto done; }
            first_element = command->u.draw.start_instance;
            last_element = first_element + (selector_input->step ? (instances - 1) / selector_input->step : 0);
            begin = first_element * input->view.StrideInBytes + selector_input->offset;
            size = (last_element - first_element) * input->view.StrideInBytes + selector_input->width;
            if (begin > input->view.SizeInBytes || size > input->view.SizeInBytes - begin)
            { hr = E_INVALIDARG; goto done; }
            if (!(vertex_data = malloc((SIZE_T)size))) { hr = E_OUTOFMEMORY; goto done; }
            if (FAILED(hr = d3d12_gl_buffer_reference_read(device, &input->reference, begin, size, vertex_data))) goto done;
            for (i = 0; i < instances; ++i)
                instance_ids[(SIZE_T)i * selectors + selector] = selector_value(vertex_data
                        + (SIZE_T)(selector_input->step ? i / selector_input->step : 0) * input->view.StrideInBytes,
                        selector_input);
            free(vertex_data);
            vertex_data = NULL;
        }
        for (i = 1; i < instances && !instances_vary; ++i)
            if (memcmp(&instance_ids[(SIZE_T)i * selectors], instance_ids, selectors * sizeof(*instance_ids)))
                instances_vary = TRUE;
        for (selector = 0; selector < selectors; ++selector)
            if (specialization->flat_inputs[selector].per_instance) tuple[selector] = instance_ids[selector];
    }
    if (instances_vary)
    {
        if (entry && entry->run_count > 1)
        {
            WARN("Draw needs both per-vertex and per-instance selector runs; rejecting without drawing.\n");
            hr = E_NOTIMPL;
            goto done;
        }
        ++d3d12_gl_perf.instance_run_draws;
        for (first = 0; first < instances; first = next)
        {
            ++d3d12_gl_perf.instance_runs;
            for (next = first + 1; next < instances && !memcmp(&instance_ids[(SIZE_T)next * selectors],
                    &instance_ids[(SIZE_T)first * selectors], selectors * sizeof(*instance_ids)); ++next) {}
            for (selector = 0; selector < selectors; ++selector)
                if (specialization->flat_inputs[selector].per_instance)
                    tuple[selector] = instance_ids[(SIZE_T)first * selectors + selector];
            if (FAILED(hr = bind_draw_resources(device, pipeline, root, bindings, arguments, tuple))) goto done;
            if (FAILED(hr = emit_native_draw(device, command, 0, command->u.draw.vertices, first, next - first))) goto done;
        }
        goto done;
    }
    if (!entry || entry->run_count == 1)
    {
        if (SUCCEEDED(hr = bind_draw_resources(device, pipeline, root, bindings, arguments, tuple)))
            hr = emit_native_draw(device, command, 0, command->u.draw.vertices, 0, instances);
        goto done;
    }
    if (entry->indices)
    {
        if ((saved_indices = wined3d_device_context_get_index_buffer(device->wined3d_context, &saved_format, &saved_offset)))
            wined3d_buffer_incref(saved_indices);
        d3d12_gl_set_index_buffer(device, entry->indices, entry->index_format, 0);
    }
    for (run = 0; run < entry->run_count; ++run)
    {
        for (selector = 0; selector < selectors; ++selector)
            if (!specialization->flat_inputs[selector].per_instance)
                tuple[selector] = entry->runs[run].tuple[selector];
        if (FAILED(hr = bind_draw_resources(device, pipeline, root, bindings, arguments, tuple))) break;
        if (!entry->indices)
        {
            if (FAILED(hr = emit_native_draw(device, command, entry->runs[run].first * 3,
                    entry->runs[run].count * 3, 0, instances))) break;
        }
        /* The regrouped buffer holds only this draw's indices. A non-indexed
         * draw's are relative to its first vertex. */
        else
        {
            ++d3d12_gl_perf.native_draws;
            d3d12_gl_perf.native_elements += (UINT64)entry->runs[run].count * 3 * instances;
            ID3D11DeviceContext_DrawIndexedInstanced(device->d3d11_context, entry->runs[run].count * 3, instances,
                entry->runs[run].first * 3, command->u.draw.indexed ? command->u.draw.base_vertex
                : (INT)command->u.draw.start_vertex, command->u.draw.start_instance);
        }
    }
    if (entry->indices)
    {
        wined3d_device_context_set_index_buffer(device->wined3d_context, saved_indices, saved_format, saved_offset);
        if (saved_indices) wined3d_buffer_decref(saved_indices);
    }
done:
    if (entry && !cached) run_entry_destroy(entry);
    free(vertex_data);
    free(indices);
    free(triangle_ids);
    free(instance_ids);
    return hr;
}

static HRESULT execute_graphics_draw(struct d3d12_gl_device *device, ID3D12PipelineState *pipeline,
        ID3D12RootSignature *root, const struct gl_graphics_bindings *bindings,
        const struct d3d12_gl_root_argument *arguments, const struct gl_vertex_binding vertices[32], const struct gl_index_binding *indices,
        const struct gl_command *command)
{
    struct d3d12_gl_shader_specialization specialization;
    HRESULT hr;
    if (FAILED(hr = specialization_draw_validate(device, pipeline, command, &specialization))) return hr;
    if (specialization.flat_count)
        return execute_specialized_draw(device, pipeline, root, bindings, arguments, vertices, indices, command, &specialization);
    if (FAILED(hr = bind_draw_resources(device, pipeline, root, bindings, arguments, NULL))) return hr;
    return emit_native_draw(device, command, 0, command->u.draw.vertices, 0, command->u.draw.instances);
}

static HRESULT list_draw_validate(struct gl_list *object, const struct gl_command *command)
{
    struct d3d12_gl_shader_specialization specialization;
    const char *stage;
    HRESULT hr;
    stage = "pipeline";
    if (FAILED(hr = specialization_draw_validate(object->device, object->record_pipeline, command, &specialization))) goto fail;
    stage = "viewport/scissor";
    if (!object->record_viewport || !object->record_scissor) { hr = E_INVALIDARG; goto fail; }
    stage = "root/topology";
    if (FAILED(hr = d3d12_gl_validate_draw(object->device, object->record_pipeline,
            object->record_root, object->record_topology))) goto fail;
    stage = "descriptor tables";
    if (FAILED(hr = graphics_tables_validate(object->device, object->record_pipeline,
            object->record_root, &object->record_bindings))) goto fail;
    stage = "root arguments";
    if (FAILED(hr = d3d12_gl_graphics_arguments_validate(object->device, object->record_pipeline,
            object->record_root, object->record_arguments))) goto fail;
    stage = "depth attachment";
    if (FAILED(hr = d3d12_gl_validate_depth_attachment(object->device,
            object->record_pipeline, object->record_dsv))) goto fail;
    stage = "vertex bounds";
    if (FAILED(hr = vertex_draw_validate(object->device, object->record_pipeline, object->record_vertex_buffers,
            &object->record_index_buffer, command, FALSE))) goto fail;
    return S_OK;
fail:
    WARN("Draw rejected at %s, hr %#lx (pipeline %p, root %p, topology %u, %u vertices, %u instances).\n",
            stage, hr, object->record_pipeline, object->record_root, object->record_topology,
            command->u.draw.vertices, command->u.draw.instances);
    return hr;
}

/* Finds how much of each CPU-visible vertex and index buffer the draws of a
 * list read, so that executing the list copies no more than that. */
static void list_scan_upload_extents(struct gl_list *list, struct gl_upload_copies *copies)
{
    struct gl_vertex_binding (*vertex_buffers)[32];
    struct gl_index_binding index_buffer = {0};
    struct d3d12_gl_vertex_input input;
    const struct gl_command *command;
    BOOL have_input = FALSE, known;
    UINT64 max_vertex, min_vertex, extent, begin;
    UINT i, slot, index_size, value;
    UINT16 value16;
    INT64 vertex;
    copies->extents_complete = FALSE;
    if (!(vertex_buffers = calloc(1, sizeof(*vertex_buffers)))) return;
    copies->extents_complete = TRUE;
    for (command = list->commands; command; command = command->next)
    {
        switch (command->type)
        {
            case GL_COMMAND_PIPELINE:
                have_input = SUCCEEDED(d3d12_gl_vertex_input_get(list->device, command->u.pipeline, &input));
                break;
            case GL_COMMAND_VERTEX_BUFFERS:
                for (i = 0; i < command->u.vertex_buffers.count && command->u.vertex_buffers.start + i < 32; ++i)
                    (*vertex_buffers)[command->u.vertex_buffers.start + i] = command->u.vertex_buffers.bindings[i];
                break;
            case GL_COMMAND_INDEX_BUFFER:
                index_buffer = command->u.index_buffer;
                break;
            case GL_COMMAND_DRAW:
                if (!command->u.draw.vertices || !command->u.draw.instances) break;
                known = TRUE;
                max_vertex = 0;
                min_vertex = ~(UINT64)0;
                if (!command->u.draw.indexed)
                {
                    min_vertex = command->u.draw.start_vertex;
                    max_vertex = (UINT64)command->u.draw.start_vertex + command->u.draw.vertices - 1;
                }
                else if (!index_buffer.reference.cpu_data) known = FALSE;
                else
                {
                    index_size = index_buffer.view.Format == DXGI_FORMAT_R16_UINT ? 2 : 4;
                    extent = ((UINT64)command->u.draw.start_vertex + command->u.draw.vertices) * index_size;
                    if (extent > index_buffer.view.SizeInBytes) { known = FALSE; extent = index_buffer.view.SizeInBytes; }
                    upload_extent_note(copies, index_buffer.reference.cpu_data, D3D11_BIND_INDEX_BUFFER,
                            known ? (UINT64)command->u.draw.start_vertex * index_size : 0, extent);
                    for (i = 0; known && i < command->u.draw.vertices; ++i)
                    {
                        const BYTE *data = index_buffer.reference.cpu_data
                                + ((SIZE_T)command->u.draw.start_vertex + i) * index_size;
                        if (index_size == 2) { memcpy(&value16, data, 2); value = value16; }
                        else memcpy(&value, data, 4);
                        vertex = (INT64)value + command->u.draw.base_vertex;
                        if (vertex < 0) known = FALSE;
                        else
                        {
                            max_vertex = max(max_vertex, (UINT64)vertex);
                            min_vertex = min(min_vertex, (UINT64)vertex);
                        }
                    }
                }
                for (slot = 0; slot < 32; ++slot)
                {
                    const struct gl_vertex_binding *binding = &(*vertex_buffers)[slot];
                    if (!binding->reference.cpu_data) continue;
                    extent = binding->view.SizeInBytes;
                    begin = 0;
                    if (have_input && binding->view.StrideInBytes)
                    {
                        if (!(input.slot_mask & (1u << slot))) continue;
                        if (input.per_instance[slot])
                        {
                            begin = (UINT64)command->u.draw.start_instance * binding->view.StrideInBytes;
                            extent = ((UINT64)command->u.draw.start_instance + (input.step[slot]
                                    ? (command->u.draw.instances - 1) / input.step[slot] : 0))
                                    * binding->view.StrideInBytes + input.extent[slot];
                        }
                        else if (known)
                        {
                            begin = min(min_vertex, max_vertex) * binding->view.StrideInBytes;
                            extent = max_vertex * binding->view.StrideInBytes + input.extent[slot];
                        }
                    }
                    upload_extent_note(copies, binding->reference.cpu_data, D3D11_BIND_VERTEX_BUFFER,
                            begin, min(extent, binding->view.SizeInBytes));
                }
                break;
            default:
                break;
        }
    }
    free(vertex_buffers);
}

/* The state of a list that the general executor is running. */
struct general_exec
{
    struct d3d12_gl_device *device;
    ID3D11DeviceContext *context;
    struct d3d12_gl_general_arguments arguments[2];
    /* The bound pipeline's general form, and the form whose shaders and states are set: that one, or the one with a register
     * for each array element (general_select()). */
    struct d3d12_gl_general_pipeline *general, *set;
    ID3D12PipelineState *pipeline;
    ID3D12RootSignature *roots[2];
    struct gl_view *rtvs[D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT], *dsv;
    UINT rtv_count;
    struct gl_upload_copies copies;
    struct gl_vertex_binding vertex_buffers[32];
    struct gl_index_binding index_buffer;
    /* The Direct3D 11 index buffer bound, the offset and format it is bound with, and its view's size. */
    ID3D11Buffer *index_d3d11;
    UINT index_d3d11_offset, index_d3d11_size;
    DXGI_FORMAT index_d3d11_format;
    /* Where an indexed draw from GPU arguments reads its indices from when the index buffer is bound at an
     * offset (general_indirect_gpu()). */
    ID3D11Buffer *index_scratch;
    UINT index_scratch_size;
    FLOAT blend_factor[4];
    UINT stencil_ref;
    FLOAT depth_min, depth_max;
    D3D12_PRIMITIVE_TOPOLOGY topology;
    D3D12_STREAM_OUTPUT_BUFFER_VIEW so_targets[D3D12_SO_BUFFER_SLOT_COUNT];
    /* Set predication skips draws, dispatches, clears and copies. */
    BOOL predicated;
    /* Queries of the list that count what draws do. */
    UINT counting_queries;
    /* OpenGL 4.1 draws nothing into a framebuffer without attachments, so a stream-output draw without
     * render targets or depth buffer draws into this 1x1 target. */
    struct gl_view *dummy_rtv;
};

/* The colour a render target clear writes for an unordered access clear: integer formats take the
 * values, other formats the low bits of each value as their own bits. */
static FLOAT uav_clear_component(DXGI_FORMAT format, BOOL uint, const UINT *values, UINT i)
{
    union { UINT u; FLOAT f; } bits;
    if (!uint) return ((const FLOAT *)values)[i];
    switch (format)
    {
        case DXGI_FORMAT_R32G32B32A32_FLOAT: case DXGI_FORMAT_R32G32B32_FLOAT: case DXGI_FORMAT_R32G32_FLOAT:
        case DXGI_FORMAT_R32_FLOAT:
            bits.u = values[i];
            return bits.f;
        case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_R8G8_UNORM:
        case DXGI_FORMAT_R8_UNORM: case DXGI_FORMAT_A8_UNORM:
            return (FLOAT)(values[i] & 0xff) / 255.0f;
        case DXGI_FORMAT_R16G16B16A16_UNORM: case DXGI_FORMAT_R16G16_UNORM: case DXGI_FORMAT_R16_UNORM:
            return (FLOAT)(values[i] & 0xffff) / 65535.0f;
        default:
            return (FLOAT)values[i];
    }
}

/* Clears rectangles of a texture's unordered access view through a render target view of the same
 * subresources. */
static void general_clear_uav_rects(struct general_exec *e, struct gl_view *uav, BOOL uint, const UINT *values,
        const RECT *rects, UINT rect_count)
{
    const D3D11_UNORDERED_ACCESS_VIEW_DESC uav_desc = uav->desc.uav;
    D3D11_RENDER_TARGET_VIEW_DESC rtv_desc;
    struct gl_view *rtv;
    FLOAT color[4];
    UINT i;

    memset(&rtv_desc, 0, sizeof(rtv_desc));
    rtv_desc.Format = uav_desc.Format;
    switch (uav_desc.ViewDimension)
    {
        case D3D11_UAV_DIMENSION_TEXTURE1D:
            rtv_desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE1D;
            rtv_desc.Texture1D.MipSlice = uav_desc.Texture1D.MipSlice;
            break;
        case D3D11_UAV_DIMENSION_TEXTURE1DARRAY:
            rtv_desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE1DARRAY;
            rtv_desc.Texture1DArray.MipSlice = uav_desc.Texture1DArray.MipSlice;
            rtv_desc.Texture1DArray.FirstArraySlice = uav_desc.Texture1DArray.FirstArraySlice;
            rtv_desc.Texture1DArray.ArraySize = uav_desc.Texture1DArray.ArraySize;
            break;
        case D3D11_UAV_DIMENSION_TEXTURE2D:
            rtv_desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
            rtv_desc.Texture2D.MipSlice = uav_desc.Texture2D.MipSlice;
            break;
        case D3D11_UAV_DIMENSION_TEXTURE2DARRAY:
            rtv_desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
            rtv_desc.Texture2DArray.MipSlice = uav_desc.Texture2DArray.MipSlice;
            rtv_desc.Texture2DArray.FirstArraySlice = uav_desc.Texture2DArray.FirstArraySlice;
            rtv_desc.Texture2DArray.ArraySize = uav_desc.Texture2DArray.ArraySize;
            break;
        case D3D11_UAV_DIMENSION_TEXTURE3D:
            rtv_desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE3D;
            rtv_desc.Texture3D.MipSlice = uav_desc.Texture3D.MipSlice;
            rtv_desc.Texture3D.FirstWSlice = uav_desc.Texture3D.FirstWSlice;
            rtv_desc.Texture3D.WSize = uav_desc.Texture3D.WSize;
            break;
        default:
            break;
    }
    if (rtv_desc.ViewDimension && SUCCEEDED(d3d12_gl_view_create(e->device, D3D12_GL_VIEW_RTV, uav->resource, &rtv_desc,
            sizeof(rtv_desc), NULL, 0.0f, &rtv)))
    {
        for (i = 0; i < 4; ++i) color[i] = uav_clear_component(uav_desc.Format, uint, values, i);
        d3d12_gl_clear_render_target(e->device, rtv, color, rects, rect_count);
        d3d12_gl_view_release(rtv);
        return;
    }
    FIXME("Clearing rectangles of unordered access view %p (dimension %u, format %#x) clears all of it.\n",
            uav, uav_desc.ViewDimension, uav_desc.Format);
    d3d12_gl_clear_uav(e->device, uav, uint, values);
}

static HRESULT general_read_address(struct general_exec *e, D3D12_GPU_VIRTUAL_ADDRESS address, UINT64 size, void *out)
{
    struct d3d12_gl_buffer_reference reference = {0};
    HRESULT hr;

    if (FAILED(hr = d3d12_gl_buffer_reference_acquire(e->device, address, &reference))) return hr;
    hr = size > reference.size ? E_INVALIDARG : d3d12_gl_buffer_read(e->device, &reference, 0, size, out);
    d3d12_gl_buffer_reference_release(&reference);
    return hr;
}

static UINT topology_vertices(D3D12_PRIMITIVE_TOPOLOGY topology)
{
    switch (topology)
    {
        case D3D_PRIMITIVE_TOPOLOGY_POINTLIST: return 1;
        case D3D_PRIMITIVE_TOPOLOGY_LINELIST:
        case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP:
        case D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ:
        case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ: return 2;
        default: return 3;
    }
}

/* Stream output: Direct3D 11 writes from the offset each buffer's filled size gives, and after the draw
 * the primitives each stream wrote move the filled sizes on, as D3D12 keeps them in GPU memory. */
struct so_draw
{
    ID3D11Query *queries[D3D11_SO_STREAM_COUNT];
    UINT64 filled[D3D12_SO_BUFFER_SLOT_COUNT];
    BOOL active;
};

static HRESULT so_begin(struct general_exec *e, struct so_draw *so)
{
    ID3D11Buffer *buffers[D3D12_SO_BUFFER_SLOT_COUNT] = {NULL};
    UINT offsets[D3D12_SO_BUFFER_SLOT_COUNT] = {0}, i;
    HRESULT hr = S_OK;

    memset(so, 0, sizeof(*so));
    if (!e->general->stream_output) return S_OK;
    for (i = 0; i < D3D12_SO_BUFFER_SLOT_COUNT && SUCCEEDED(hr); ++i)
    {
        const D3D12_STREAM_OUTPUT_BUFFER_VIEW *view = &e->so_targets[i];
        struct d3d12_gl_buffer_reference reference = {0};

        if (!view->BufferLocation) continue;
        if (view->BufferFilledSizeLocation
                && FAILED(hr = general_read_address(e, view->BufferFilledSizeLocation, sizeof(UINT64), &so->filled[i])))
            break;
        if (FAILED(hr = d3d12_gl_buffer_reference_acquire(e->device, view->BufferLocation, &reference))) break;
        if ((buffers[i] = reference.buffer))
        {
            ID3D11Buffer_AddRef(buffers[i]);
            offsets[i] = (UINT)(reference.offset + so->filled[i]);
            so->active = TRUE;
        }
        else WARN("Stream-output buffer %u has no Direct3D 11 buffer.\n", i);
        d3d12_gl_buffer_reference_release(&reference);
    }
    if (SUCCEEDED(hr) && so->active)
    {
        for (i = 0; i < D3D11_SO_STREAM_COUNT; ++i)
        {
            D3D11_QUERY_DESC desc = {D3D11_QUERY_SO_STATISTICS_STREAM0 + i * 2, 0};
            if (FAILED(hr = ID3D11Device_CreateQuery(e->device->d3d11_device, &desc, &so->queries[i]))) break;
            ID3D11DeviceContext_Begin(e->context, (ID3D11Asynchronous *)so->queries[i]);
        }
        d3d12_gl_set_stream_outputs(e->device, buffers, offsets);
    }
    for (i = 0; i < D3D12_SO_BUFFER_SLOT_COUNT; ++i) if (buffers[i]) ID3D11Buffer_Release(buffers[i]);
    return hr;
}

static HRESULT so_end(struct general_exec *e, struct so_draw *so)
{
    D3D11_QUERY_DATA_SO_STATISTICS statistics[D3D11_SO_STREAM_COUNT] = {{0}};
    UINT vertices = e->general->so_vertices ? e->general->so_vertices : topology_vertices(e->topology), i;
    HRESULT hr = S_OK;

    if (!so->active) return S_OK;
    for (i = 0; i < D3D11_SO_STREAM_COUNT; ++i)
    {
        if (!so->queries[i]) continue;
        ID3D11DeviceContext_End(e->context, (ID3D11Asynchronous *)so->queries[i]);
        while ((hr = ID3D11DeviceContext_GetData(e->context, (ID3D11Asynchronous *)so->queries[i],
                &statistics[i], sizeof(statistics[i]), 0)) == S_FALSE) SwitchToThread();
        ID3D11Query_Release(so->queries[i]);
        if (FAILED(hr)) memset(&statistics[i], 0, sizeof(statistics[i]));
    }
    d3d12_gl_set_stream_outputs(e->device, NULL, NULL);
    hr = S_OK;
    for (i = 0; i < D3D12_SO_BUFFER_SLOT_COUNT && SUCCEEDED(hr); ++i)
    {
        const D3D12_STREAM_OUTPUT_BUFFER_VIEW *view = &e->so_targets[i];
        UINT64 filled;

        if (i < D3D11_SO_STREAM_COUNT && so->queries[i])
            d3d12_gl_query_so_record(e->device, i, statistics[i].NumPrimitivesWritten,
                    statistics[i].PrimitivesStorageNeeded);
        /* The vertices the draw wrote are on the GPU. */
        if (view->BufferLocation && view->SizeInBytes)
            d3d12_gl_buffer_gpu_written(e->device, view->BufferLocation, view->SizeInBytes);

        TRACE("Stream-output buffer %u: %s primitives of %u vertices, stride %u, filled %s.\n", i,
                wine_dbgstr_longlong(statistics[min(e->general->so_streams[i], D3D11_SO_STREAM_COUNT - 1)].NumPrimitivesWritten),
                vertices, e->general->so_strides[i], wine_dbgstr_longlong(so->filled[i]));
        if (!view->BufferLocation || !view->BufferFilledSizeLocation) continue;
        filled = so->filled[i] + statistics[min(e->general->so_streams[i], D3D11_SO_STREAM_COUNT - 1)].NumPrimitivesWritten
                * vertices * e->general->so_strides[i];
        filled = min(filled, view->SizeInBytes);
        hr = d3d12_gl_buffer_write(e->device, view->BufferFilledSizeLocation, &filled, sizeof(filled));
    }
    return hr;
}

static void general_set_pipeline(struct general_exec *e, struct d3d12_gl_general_pipeline *pipeline)
{
    if (e->set == pipeline) return;
    e->set = pipeline;
    d3d12_gl_general_bind_pipeline(e->device, pipeline, e->blend_factor, e->stencil_ref);
}

/* Evaluates the descriptor array indices of a draw, or of a dispatch with "draw" NULL, and sets the form of the pipeline to use for
 * it. An index can be in memory that only the GPU knows: if so, the form with a register for each element needs no index, and
 * without one that works the GPU is waited for. */
static HRESULT general_select(struct general_exec *e, BOOL compute, struct d3d12_gl_index_draw *draw,
        struct d3d12_gl_general_pipeline **selected)
{
    const struct d3d12_gl_general_root *root = d3d12_gl_root_general(e->roots[compute]);
    struct d3d12_gl_general_pipeline *pipeline = e->general, *elements;
    HRESULT hr = S_OK;

    if (pipeline->index && (hr = d3d12_gl_index_prepare(e->device, pipeline, root, &e->arguments[compute], draw, FALSE)) == S_FALSE)
    {
        if (draw) d3d12_gl_index_draw_cleanup(draw);
        if ((elements = d3d12_gl_general_elements(e->device, pipeline)))
        {
            ++d3d12_gl_perf.index_elements_draws;
            pipeline = elements;
            hr = S_OK;
        }
        else hr = d3d12_gl_index_prepare(e->device, pipeline, root, &e->arguments[compute], draw, TRUE);
    }
    *selected = pipeline;
    if (hr == S_OK) general_set_pipeline(e, pipeline);
    return hr;
}

/* A draw with the given arguments, or with those at "indirect_offset" in "indirect" when that buffer is given. */
static HRESULT general_draw(struct general_exec *e, BOOL indexed, UINT count, UINT instances, UINT start,
        INT base_vertex, UINT start_instance, ID3D11Buffer *indirect, UINT indirect_offset)
{
    struct d3d12_gl_index_draw draw = {indexed, count, instances, start, start_instance, base_vertex, e->topology,
            e->vertex_buffers, &e->index_buffer};
    struct d3d12_gl_general_pipeline *pipeline;
    struct d3d12_gl_general_writes writes;
    struct gl_view *const *rtvs;
    UINT rtv_count;
    struct so_draw so;
    HRESULT hr;

    /* The depth bounds test reads the depth the draw itself writes. */
    draw.counted = e->counting_queries || (e->pipeline && d3d12_gl_pipeline_depth_bounds_enabled(e->pipeline));
    ++d3d12_gl_perf.draws;
    if (e->predicated) return S_OK;
    if (!e->general || e->general->compute || !e->roots[0])
    {
        WARN("Draw without a graphics pipeline and root signature.\n");
        return S_OK;
    }
    rtvs = e->rtvs;
    rtv_count = e->rtv_count;
    if (e->general->stream_output && !rtv_count && !e->dsv)
    {
        if (!e->dummy_rtv)
        {
            D3D11_TEXTURE2D_DESC desc = {1, 1, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT,
                    D3D11_BIND_RENDER_TARGET};
            D3D11_RENDER_TARGET_VIEW_DESC rtv_desc = {DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_RTV_DIMENSION_TEXTURE2D};
            ID3D11Texture2D *texture;
            if (SUCCEEDED(ID3D11Device_CreateTexture2D(e->device->d3d11_device, &desc, NULL, &texture)))
            {
                d3d12_gl_view_create(e->device, D3D12_GL_VIEW_RTV, (ID3D11Resource *)texture, &rtv_desc,
                        sizeof(rtv_desc), NULL, 0.0f, &e->dummy_rtv);
                ID3D11Texture2D_Release(texture);
            }
        }
        if (e->dummy_rtv)
        {
            rtvs = &e->dummy_rtv;
            rtv_count = 1;
        }
    }
    if (FAILED(hr = general_select(e, FALSE, indirect ? NULL : &draw, &pipeline)))
    {
        WARN("Evaluating the draw's descriptor array indices failed, hr %#lx.\n", hr);
        d3d12_gl_index_draw_cleanup(&draw);
        return hr;
    }
    if (!pipeline->drawn)
    {
        pipeline->drawn = TRUE;
        ++e->device->new_pipelines;
    }
    if (d3d12_gl_index_varies(pipeline->index) && !indirect)
    {
        hr = d3d12_gl_index_draw(e->device, pipeline, d3d12_gl_root_general(e->roots[0]), &e->arguments[0], &draw, rtvs,
                rtv_count, e->dsv);
        d3d12_gl_index_draw_cleanup(&draw);
        if (FAILED(hr)) WARN("Drawing by descriptor array indices failed, hr %#lx.\n", hr);
        return hr;
    }
    if (FAILED(hr = d3d12_gl_general_bind_resources(e->device, pipeline, d3d12_gl_root_general(e->roots[0]),
            &e->arguments[0], rtvs, rtv_count, e->dsv, &writes)))
    {
        WARN("Binding the draw's resources failed, hr %#lx.\n", hr);
        return hr;
    }
    if (FAILED(hr = so_begin(e, &so))) return hr;
    if (indirect && indexed)
        ID3D11DeviceContext_DrawIndexedInstancedIndirect(e->context, indirect, indirect_offset);
    else if (indirect)
        ID3D11DeviceContext_DrawInstancedIndirect(e->context, indirect, indirect_offset);
    else if (indexed)
        ID3D11DeviceContext_DrawIndexedInstanced(e->context, count, instances, start, base_vertex, start_instance);
    else
        ID3D11DeviceContext_DrawInstanced(e->context, count, instances, start, start_instance);
    d3d12_gl_general_writes_finish(e->device, &writes);
    if (FAILED(hr = so_end(e, &so))) return hr;
    CMD_TRACE("general draw %u x %u (indexed %u, start %u, base %d, start instance %u).\n",
            count, instances, indexed, start, base_vertex, start_instance);
    return S_OK;
}

/* A dispatch of the given thread groups, or of those at "indirect_offset" in "indirect" when that buffer is
 * given. */
static HRESULT general_dispatch(struct general_exec *e, UINT x, UINT y, UINT z, ID3D11Buffer *indirect,
        UINT indirect_offset)
{
    struct d3d12_gl_general_pipeline *pipeline;
    struct d3d12_gl_general_writes writes;
    HRESULT hr;

    if (e->predicated) return S_OK;
    if (!e->general || !e->general->compute || !e->roots[1])
    {
        WARN("Dispatch without a compute pipeline and root signature.\n");
        return S_OK;
    }
    if (FAILED(hr = general_select(e, TRUE, NULL, &pipeline))
            || FAILED(hr = d3d12_gl_general_bind_resources(e->device, pipeline, d3d12_gl_root_general(e->roots[1]),
            &e->arguments[1], NULL, 0, NULL, &writes)))
    {
        WARN("Binding the dispatch's resources failed, hr %#lx.\n", hr);
        return hr;
    }
    if (indirect) ID3D11DeviceContext_DispatchIndirect(e->context, indirect, indirect_offset);
    else ID3D11DeviceContext_Dispatch(e->context, x, y, z);
    d3d12_gl_general_writes_finish(e->device, &writes);
    return S_OK;
}

/* Reads bytes of a buffer as the GPU would see them at this point of the list. */
static HRESULT general_read(struct general_exec *e, ID3D12Resource *resource, UINT64 offset, UINT64 size, void *out)
{
    struct d3d12_gl_buffer_reference reference = {0};
    HRESULT hr;

    if (FAILED(hr = d3d12_gl_buffer_reference_acquire(e->device, ID3D12Resource_GetGPUVirtualAddress(resource) + offset,
            &reference)))
    {
        WARN("No buffer at offset %s of %p (address %s), hr %#lx.\n", wine_dbgstr_longlong(offset), resource,
                wine_dbgstr_longlong(ID3D12Resource_GetGPUVirtualAddress(resource)), hr);
        return hr;
    }
    if (size > reference.size) hr = E_INVALIDARG;
    else hr = d3d12_gl_buffer_read(e->device, &reference, 0, size, out);
    if (FAILED(hr)) WARN("Reading %s bytes at offset %s of %p failed (%s bytes there), hr %#lx.\n",
            wine_dbgstr_longlong(size), wine_dbgstr_longlong(offset), resource, wine_dbgstr_longlong(reference.size), hr);
    d3d12_gl_buffer_reference_release(&reference);
    return hr;
}

static HRESULT general_vertex_buffers(struct general_exec *e, const struct gl_command *command);
static HRESULT general_index_buffer(struct general_exec *e, const struct gl_command *command);

/* Whether a graphics pipeline's draws can take their arguments from a GPU buffer: WineD3D emulates stream
 * output and pixel shader stores to unordered access views per draw, from arguments it knows. */
static BOOL general_pipeline_draws_indirect(const struct d3d12_gl_general_pipeline *pipeline)
{
    UINT stage, i;

    /* Splitting a draw takes its arguments on the CPU too. */
    if (!pipeline || pipeline->compute || pipeline->stream_output || d3d12_gl_index_varies(pipeline->index)) return FALSE;
    for (stage = D3D12_GL_STAGE_VS; stage <= D3D12_GL_STAGE_PS; ++stage)
    {
        const struct d3d12_gl_general_stage *s = &pipeline->stages[stage];
        for (i = 0; i < s->binding_count; ++i)
            if (s->bindings[i].type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV && s->bindings[i].source != D3D12_GL_SOURCE_NONE)
                return FALSE;
    }
    return TRUE;
}

/* Binds a copy of the bound index buffer's view at offset 0: an indirect draw doesn't apply the offset an
 * index buffer is bound at. */
static HRESULT general_index_scratch_bind(struct general_exec *e)
{
    D3D11_BOX box = {e->index_d3d11_offset, 0, 0, e->index_d3d11_offset + e->index_d3d11_size, 1, 1};
    D3D11_BUFFER_DESC desc;
    HRESULT hr;

    ID3D11Buffer_GetDesc(e->index_d3d11, &desc);
    if (!e->index_d3d11_size || e->index_d3d11_offset >= desc.ByteWidth) return E_INVALIDARG;
    box.right = min(box.right, desc.ByteWidth);
    if (e->index_scratch_size < box.right - box.left)
    {
        if (e->index_scratch) ID3D11Buffer_Release(e->index_scratch);
        e->index_scratch = NULL;
        e->index_scratch_size = 0;
        memset(&desc, 0, sizeof(desc));
        desc.ByteWidth = (box.right - box.left + 255) & ~255u;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_INDEX_BUFFER;
        if (FAILED(hr = ID3D11Device_CreateBuffer(e->device->d3d11_device, &desc, NULL, &e->index_scratch))) return hr;
        e->index_scratch_size = desc.ByteWidth;
    }
    ID3D11DeviceContext_CopySubresourceRegion(e->context, (ID3D11Resource *)e->index_scratch, 0, 0, 0, 0,
            (ID3D11Resource *)e->index_d3d11, 0, &box);
    d3d12_gl_set_index_buffer(e->device, e->index_scratch, e->index_d3d11_format, 0);
    return S_OK;
}

/* An ExecuteIndirect whose signature is a single draw or dispatch, without a count buffer, and whose arguments
 * are in a GPU buffer draws or dispatches from that buffer, so the GPU reads the arguments: reading them back
 * would wait for the GPU to finish everything queued before them. Returns FALSE, having done nothing, for other
 * forms. */
static BOOL general_indirect_gpu(struct general_exec *e, const struct gl_command *command,
        const D3D12_COMMAND_SIGNATURE_DESC *signature, HRESULT *hr)
{
    const D3D12_INDIRECT_ARGUMENT_DESC *argument = &signature->pArgumentDescs[0];
    struct d3d12_gl_buffer_reference reference = {0};
    UINT count = command->u.indirect.max_count, size, i;
    BOOL scratch = FALSE;
    D3D11_BUFFER_DESC desc;
    UINT64 extent;

    if (signature->NumArgumentDescs != 1 || command->u.indirect.count) return FALSE;
    switch (argument->Type)
    {
        case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH:
            size = sizeof(D3D12_DISPATCH_ARGUMENTS);
            break;
        case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW:
            if (!general_pipeline_draws_indirect(e->general)) return FALSE;
            size = sizeof(D3D12_DRAW_ARGUMENTS);
            break;
        case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED:
            if (!general_pipeline_draws_indirect(e->general) || !e->index_d3d11) return FALSE;
            size = sizeof(D3D12_DRAW_INDEXED_ARGUMENTS);
            scratch = !!e->index_d3d11_offset;
            break;
        default:
            return FALSE;
    }
    if (FAILED(d3d12_gl_buffer_reference_acquire(e->device, ID3D12Resource_GetGPUVirtualAddress(
            command->u.indirect.arguments) + command->u.indirect.argument_offset, &reference))) return FALSE;
    extent = (UINT64)(count - 1) * signature->ByteStride + size;
    if (reference.cpu_data || !reference.buffer || extent > reference.size || reference.offset + extent > 0xffffffffu)
    {
        d3d12_gl_buffer_reference_release(&reference);
        return FALSE;
    }
    /* Direct3D 11 draws and dispatches from a buffer that allows indirect arguments. */
    ID3D11Buffer_GetDesc(reference.buffer, &desc);
    if (!(desc.MiscFlags & D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS) || (scratch && FAILED(general_index_scratch_bind(e))))
    {
        d3d12_gl_buffer_reference_release(&reference);
        return FALSE;
    }
    *hr = S_OK;
    for (i = 0; i < count && SUCCEEDED(*hr); ++i)
    {
        UINT offset = (UINT)reference.offset + i * signature->ByteStride;
        if (argument->Type == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH)
            *hr = general_dispatch(e, 0, 0, 0, reference.buffer, offset);
        else
            *hr = general_draw(e, argument->Type == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED, 0, 0, 0, 0, 0,
                    reference.buffer, offset);
    }
    if (scratch)
        d3d12_gl_set_index_buffer(e->device, e->index_d3d11, e->index_d3d11_format, e->index_d3d11_offset);
    d3d12_gl_buffer_reference_release(&reference);
    return TRUE;
}

/* ExecuteIndirect: the argument buffer is read when the command runs, and each of its commands sets the
 * arguments its signature names before drawing or dispatching. */
static HRESULT general_indirect(struct general_exec *e, const struct gl_command *command)
{
    const D3D12_COMMAND_SIGNATURE_DESC *signature = d3d12_gl_command_signature_desc(command->u.indirect.signature);
    const D3D12_INDIRECT_ARGUMENT_DESC *last = &signature->pArgumentDescs[signature->NumArgumentDescs - 1];
    BOOL compute = last->Type == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
    UINT count = command->u.indirect.max_count, i, j, offset;
    HRESULT hr = S_OK;
    BYTE *data;

    if (e->predicated || !count) return S_OK;
    if (general_indirect_gpu(e, command, signature, &hr)) return hr;
    if (command->u.indirect.count)
    {
        UINT value;
        if (FAILED(hr = general_read(e, command->u.indirect.count, command->u.indirect.count_offset, sizeof(value), &value)))
            return hr;
        count = min(count, value);
        if (!count) return S_OK;
    }
    if (!(data = malloc((SIZE_T)count * signature->ByteStride))) return E_OUTOFMEMORY;
    /* The last command needs only its own arguments, not the whole stride. */
    for (i = 0, offset = 0; i < signature->NumArgumentDescs; ++i)
        offset += d3d12_gl_indirect_argument_size(&signature->pArgumentDescs[i]);
    hr = general_read(e, command->u.indirect.arguments, command->u.indirect.argument_offset,
            (UINT64)(count - 1) * signature->ByteStride + offset, data);
    for (i = 0; i < count && SUCCEEDED(hr); ++i)
    {
        const BYTE *arguments = data + (SIZE_T)i * signature->ByteStride;
        for (j = 0, offset = 0; j < signature->NumArgumentDescs && SUCCEEDED(hr); ++j)
        {
            const D3D12_INDIRECT_ARGUMENT_DESC *argument = &signature->pArgumentDescs[j];
            const BYTE *value = arguments + offset;
            struct d3d12_gl_general_argument *root;

            switch (argument->Type)
            {
                case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW:
                {
                    D3D12_DRAW_ARGUMENTS draw;
                    memcpy(&draw, value, sizeof(draw));
                    hr = general_draw(e, FALSE, draw.VertexCountPerInstance, draw.InstanceCount,
                            draw.StartVertexLocation, 0, draw.StartInstanceLocation, NULL, 0);
                    break;
                }
                case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED:
                {
                    D3D12_DRAW_INDEXED_ARGUMENTS draw;
                    memcpy(&draw, value, sizeof(draw));
                    hr = general_draw(e, TRUE, draw.IndexCountPerInstance, draw.InstanceCount,
                            draw.StartIndexLocation, draw.BaseVertexLocation, draw.StartInstanceLocation, NULL, 0);
                    break;
                }
                case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH:
                {
                    D3D12_DISPATCH_ARGUMENTS dispatch;
                    memcpy(&dispatch, value, sizeof(dispatch));
                    hr = general_dispatch(e, dispatch.ThreadGroupCountX, dispatch.ThreadGroupCountY,
                            dispatch.ThreadGroupCountZ, NULL, 0);
                    break;
                }
                case D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW:
                {
                    struct gl_command vertex = {NULL, GL_COMMAND_VERTEX_BUFFERS};
                    struct gl_vertex_binding binding = {{0}};
                    memcpy(&binding.view, value, sizeof(binding.view));
                    vertex.u.vertex_buffers.start = argument->VertexBuffer.Slot;
                    vertex.u.vertex_buffers.count = 1;
                    vertex.u.vertex_buffers.bindings = &binding;
                    if (binding.view.BufferLocation && FAILED(hr = d3d12_gl_buffer_reference_acquire(e->device,
                            binding.view.BufferLocation, &binding.reference))) break;
                    hr = general_vertex_buffers(e, &vertex);
                    d3d12_gl_buffer_reference_release(&binding.reference);
                    break;
                }
                case D3D12_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW:
                {
                    struct gl_command index = {NULL, GL_COMMAND_INDEX_BUFFER};
                    memcpy(&index.u.index_buffer.view, value, sizeof(index.u.index_buffer.view));
                    if (index.u.index_buffer.view.BufferLocation && FAILED(hr = d3d12_gl_buffer_reference_acquire(
                            e->device, index.u.index_buffer.view.BufferLocation, &index.u.index_buffer.reference))) break;
                    hr = general_index_buffer(e, &index);
                    d3d12_gl_buffer_reference_release(&index.u.index_buffer.reference);
                    break;
                }
                case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT:
                    root = &e->arguments[compute].parameters[argument->Constant.RootParameterIndex];
                    if (argument->Constant.DestOffsetIn32BitValues < ARRAY_SIZE(root->constants))
                        memcpy(&root->constants[argument->Constant.DestOffsetIn32BitValues], value,
                                min(argument->Constant.Num32BitValuesToSet,
                                ARRAY_SIZE(root->constants) - argument->Constant.DestOffsetIn32BitValues) * sizeof(UINT));
                    break;
                case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW:
                    memcpy(&e->arguments[compute].parameters[argument->ConstantBufferView.RootParameterIndex].address,
                            value, sizeof(D3D12_GPU_VIRTUAL_ADDRESS));
                    break;
                case D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW:
                    memcpy(&e->arguments[compute].parameters[argument->ShaderResourceView.RootParameterIndex].address,
                            value, sizeof(D3D12_GPU_VIRTUAL_ADDRESS));
                    break;
                case D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW:
                    memcpy(&e->arguments[compute].parameters[argument->UnorderedAccessView.RootParameterIndex].address,
                            value, sizeof(D3D12_GPU_VIRTUAL_ADDRESS));
                    break;
                default:
                    break;
            }
            if (FAILED(hr)) WARN("Indirect command %u, argument %u of type %#x failed, hr %#lx.\n", i, j, argument->Type, hr);
            offset += d3d12_gl_indirect_argument_size(argument);
        }
    }
    free(data);
    return hr;
}

static HRESULT general_run(struct general_exec *e, const struct gl_command *commands);
static void general_release_buffers(struct general_exec *e);

/* Runs a list on the general path: every pipeline in it has a general form, and descriptors and root
 * arguments are bound before each draw or dispatch from the root signature's layout. */
static HRESULT list_resolve(struct d3d12_gl_device *device, const struct gl_command *command)
{
    if (command->u.resolve.region)
        return d3d12_gl_resolve_region(device, command->u.resolve.dst, command->u.resolve.dst_sub,
                command->u.resolve.dst_x, command->u.resolve.dst_y, command->u.resolve.src, command->u.resolve.src_sub,
                &command->u.resolve.rect, command->u.resolve.format, command->u.resolve.mode, TRUE);
    return d3d12_gl_resolve_subresource(device, command->u.resolve.dst, command->u.resolve.dst_sub,
            command->u.resolve.src, command->u.resolve.src_sub, command->u.resolve.format, TRUE);
}

static HRESULT list_execute_general(struct gl_list *list)
{
    struct d3d12_gl_device *device = list->device;
    struct general_exec *e;
    HRESULT hr = S_OK;
    UINT i;

    CMD_TRACE("executing list %p on the general path.\n", list);
    if (!(e = calloc(1, sizeof(*e)))) return E_OUTOFMEMORY;
    e->device = device;
    e->context = device->d3d11_context;
    e->blend_factor[0] = e->blend_factor[1] = e->blend_factor[2] = e->blend_factor[3] = 1.0f;
    e->depth_max = 1.0f;
    ++d3d12_gl_perf.lists;
    d3d12_gl_clear_state(device);
    device->vertex_resources_bound = device->pixel_resources_known = FALSE;
    hr = general_run(e, list->commands);
    general_release_buffers(e);
    for (i = 0; i < e->copies.count; ++i) ID3D11Buffer_Release(e->copies.entries[i].buffer);
    d3d12_gl_view_release(e->dummy_rtv);
    if (e->index_d3d11) ID3D11Buffer_Release(e->index_d3d11);
    if (e->index_scratch) ID3D11Buffer_Release(e->index_scratch);
    free(e);
    if (FAILED(hr)) return hr;
    return ID3D11Device_GetDeviceRemovedReason(device->d3d11_device);
}

/* "dst" keeps its own reference on the buffer's owner. */
static void general_reference_set(struct d3d12_gl_buffer_reference *dst, const struct d3d12_gl_buffer_reference *src)
{
    if (src->owner) IUnknown_AddRef(src->owner);
    if (dst->owner) IUnknown_Release(dst->owner);
    *dst = *src;
}

static void general_release_buffers(struct general_exec *e)
{
    UINT i;

    for (i = 0; i < ARRAY_SIZE(e->vertex_buffers); ++i) d3d12_gl_buffer_reference_release(&e->vertex_buffers[i].reference);
    d3d12_gl_buffer_reference_release(&e->index_buffer.reference);
    memset(e->vertex_buffers, 0, sizeof(e->vertex_buffers));
    memset(&e->index_buffer, 0, sizeof(e->index_buffer));
}

/* Vertex and index buffers on the general path: bound straight from the buffer that holds them. */
static HRESULT general_vertex_buffers(struct general_exec *e, const struct gl_command *command)
{
    ID3D11Buffer *buffers[32] = {NULL};
    UINT strides[32], offsets[32] = {0}, i;
    HRESULT hr = S_OK;

    for (i = 0; i < command->u.vertex_buffers.count; ++i)
    {
        const struct gl_vertex_binding *binding = &command->u.vertex_buffers.bindings[i];
        strides[i] = binding->view.StrideInBytes;
        if (binding->reference.owner
                && FAILED(hr = d3d12_gl_buffer_gpu_copy_range(e->device, &binding->reference,
                binding->view.SizeInBytes, &buffers[i], &offsets[i])))
            break;
    }
    if (SUCCEEDED(hr))
        d3d12_gl_set_vertex_buffers(e->device, command->u.vertex_buffers.start,
                command->u.vertex_buffers.count, buffers, strides, offsets);
    for (i = 0; i < command->u.vertex_buffers.count; ++i)
    {
        struct gl_vertex_binding *bound;
        if (buffers[i]) ID3D11Buffer_Release(buffers[i]);
        if (FAILED(hr) || command->u.vertex_buffers.start + i >= ARRAY_SIZE(e->vertex_buffers)) continue;
        bound = &e->vertex_buffers[command->u.vertex_buffers.start + i];
        general_reference_set(&bound->reference, &command->u.vertex_buffers.bindings[i].reference);
        bound->view = command->u.vertex_buffers.bindings[i].view;
    }
    return hr;
}

static HRESULT general_index_buffer(struct general_exec *e, const struct gl_command *command)
{
    ID3D11Buffer *buffer = NULL;
    UINT offset = 0;
    HRESULT hr = S_OK;

    if (command->u.index_buffer.reference.owner
            && FAILED(hr = d3d12_gl_buffer_gpu_copy_range(e->device, &command->u.index_buffer.reference,
            command->u.index_buffer.view.SizeInBytes, &buffer, &offset)))
        return hr;
    d3d12_gl_set_index_buffer(e->device, buffer, command->u.index_buffer.view.Format, offset);
    if (e->index_d3d11) ID3D11Buffer_Release(e->index_d3d11);
    e->index_d3d11 = buffer;
    e->index_d3d11_offset = offset;
    e->index_d3d11_size = buffer ? command->u.index_buffer.view.SizeInBytes : 0;
    e->index_d3d11_format = command->u.index_buffer.view.Format;
    general_reference_set(&e->index_buffer.reference, &command->u.index_buffer.reference);
    e->index_buffer.view = command->u.index_buffer.view;
    return S_OK;
}

static HRESULT general_run(struct general_exec *e, const struct gl_command *commands)
{
    struct d3d12_gl_device *device = e->device;
    const struct gl_command *command;
    HRESULT hr = S_OK;
    UINT i;

    for (command = commands; command && SUCCEEDED(hr); command = command->next)
    {
        LONGLONG command_start = d3d12_gl_perf_ticks();
        ++d3d12_gl_perf.commands;
        switch (command->type)
        {
            case GL_COMMAND_CLEAR_RTV:
                if (!e->predicated) d3d12_gl_clear_render_target(device, command->u.clear.view, command->u.clear.color,
                        command->u.clear.rects, command->u.clear.rect_count);
                break;
            case GL_COMMAND_CLEAR_UAV:
                if (e->predicated) break;
                if (command->u.clear_uav.rect_count)
                    general_clear_uav_rects(e, command->u.clear_uav.view, command->u.clear_uav.uint,
                            command->u.clear_uav.values, command->u.clear_uav.rects, command->u.clear_uav.rect_count);
                else d3d12_gl_clear_uav(device, command->u.clear_uav.view, command->u.clear_uav.uint,
                        command->u.clear_uav.values);
                break;
            case GL_COMMAND_CLEAR_DSV:
                if (!e->predicated) d3d12_gl_clear_depth_stencil(device, command->u.clear_depth.view,
                        command->u.clear_depth.flags, command->u.clear_depth.depth, command->u.clear_depth.stencil,
                        command->u.clear_depth.rects, command->u.clear_depth.rect_count);
                break;
            case GL_COMMAND_COPY_TEXTURE:
                if (e->predicated) break;
                hr = d3d12_gl_copy_texture(device, &command->u.copy.dst, command->u.copy.x,
                        command->u.copy.y, command->u.copy.z, &command->u.copy.src,
                        command->u.copy.has_box ? &command->u.copy.box : NULL);
                d3d12_gl_resource_gpu_written(device, command->u.copy.dst.pResource);
                break;
            case GL_COMMAND_TRANSITION:
                hr = d3d12_gl_transition_resource(device, &command->u.transition, TRUE);
                break;
            case GL_COMMAND_COPY_BUFFER:
                if (e->predicated) break;
                hr = d3d12_gl_copy_buffer(device, command->u.buffer_copy.dst,
                        command->u.buffer_copy.dst_offset, command->u.buffer_copy.src,
                        command->u.buffer_copy.src_offset, command->u.buffer_copy.size);
                d3d12_gl_resource_gpu_written(device, command->u.buffer_copy.dst);
                break;
            case GL_COMMAND_WRITE_IMMEDIATE:
                for (i = 0; i < command->u.write_immediate.count && SUCCEEDED(hr); ++i)
                {
                    const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER *parameter = &command->u.write_immediate.parameters[i];
                    hr = d3d12_gl_buffer_write(device, parameter->Dest, &parameter->Value, sizeof(parameter->Value));
                    if (SUCCEEDED(hr)) d3d12_gl_buffer_gpu_written(device, parameter->Dest, sizeof(parameter->Value));
                }
                break;
            case GL_COMMAND_COPY_RESOURCE:
                if (e->predicated) break;
                hr = d3d12_gl_copy_resource(device, command->u.buffer_copy.dst, command->u.buffer_copy.src, TRUE);
                d3d12_gl_resource_gpu_written(device, command->u.buffer_copy.dst);
                break;
            case GL_COMMAND_RESOLVE:
                if (e->predicated) break;
                hr = list_resolve(device, command);
                d3d12_gl_resource_gpu_written(device, command->u.resolve.dst);
                break;
            case GL_COMMAND_UAV_BARRIER:
                hr = d3d12_gl_uav_barrier(device, command->u.barrier_resource, TRUE);
                break;
            case GL_COMMAND_ALIASING_BARRIER:
                hr = d3d12_gl_aliasing_barrier(device, command->u.aliasing.pResourceBefore,
                        command->u.aliasing.pResourceAfter, TRUE);
                break;
            case GL_COMMAND_PIPELINE:
                e->pipeline = command->u.pipeline;
                if (!(e->general = d3d12_gl_pipeline_general(command->u.pipeline)))
                {
                    WARN("Pipeline %p has no general form.\n", command->u.pipeline);
                    hr = E_NOTIMPL;
                    break;
                }
                ++d3d12_gl_perf.pipeline_binds;
                e->set = NULL;
                general_set_pipeline(e, e->general);
                d3d12_gl_set_depth_bounds(device,
                        d3d12_gl_pipeline_depth_bounds_enabled(e->pipeline), e->depth_min, e->depth_max);
                break;
            case GL_COMMAND_ROOT:
            case GL_COMMAND_COMPUTE_ROOT:
                i = command->type == GL_COMMAND_COMPUTE_ROOT;
                /* Root arguments stay set when the root signature changes. */
                e->roots[i] = command->u.root;
                break;
            case GL_COMMAND_DESCRIPTOR_HEAPS:
                break;
            case GL_COMMAND_GRAPHICS_TABLE:
            case GL_COMMAND_COMPUTE_TABLE:
                i = command->type == GL_COMMAND_COMPUTE_TABLE;
                e->arguments[i].parameters[command->u.table.parameter].table = command->u.table.handle;
                break;
            case GL_COMMAND_ROOT_TABLE:
                e->arguments[!!command->u.root_table.compute].parameters[command->u.root_table.parameter].table
                        = command->u.root_table.handle;
                break;
            case GL_COMMAND_GRAPHICS_CONSTANTS:
                if (command->u.constants.count)
                    memcpy(&e->arguments[0].parameters[command->u.constants.parameter].constants[command->u.constants.offset],
                            command->u.constants.values, command->u.constants.count * sizeof(UINT));
                break;
            case GL_COMMAND_ROOT_CONSTANTS:
                if (command->u.root_constants.count)
                    memcpy(&e->arguments[!!command->u.root_constants.compute].parameters[command->u.root_constants.parameter]
                            .constants[command->u.root_constants.offset], command->u.root_constants.values,
                            command->u.root_constants.count * sizeof(UINT));
                break;
            case GL_COMMAND_GRAPHICS_CBV:
                e->arguments[0].parameters[command->u.cbv.parameter].address = command->u.cbv.address;
                break;
            case GL_COMMAND_COMPUTE_UAV:
                e->arguments[1].parameters[0].address = command->u.compute_uav.address;
                break;
            case GL_COMMAND_ROOT_ADDRESS:
                e->arguments[!!command->u.root_address.compute].parameters[command->u.root_address.parameter].address
                        = command->u.root_address.address;
                break;
            case GL_COMMAND_RENDER_TARGET:
                memset(e->rtvs, 0, sizeof(e->rtvs));
                e->rtv_count = command->u.render_targets.count;
                memcpy(e->rtvs, command->u.render_targets.rtv, e->rtv_count * sizeof(*e->rtvs));
                e->dsv = command->u.render_targets.dsv;
                d3d12_gl_set_render_targets(device, e->rtv_count, e->rtvs, e->dsv);
                break;
            case GL_COMMAND_STENCIL_REF:
                e->stencil_ref = command->u.stencil_ref;
                if (e->general && !e->general->compute)
                    d3d12_gl_set_depth_stencil_state(device, e->general->depth, e->stencil_ref);
                break;
            case GL_COMMAND_DEPTH_BOUNDS:
                e->depth_min = command->u.depth_bounds.min;
                e->depth_max = command->u.depth_bounds.max;
                if (e->pipeline)
                    d3d12_gl_set_depth_bounds(device,
                            d3d12_gl_pipeline_depth_bounds_enabled(e->pipeline), e->depth_min, e->depth_max);
                break;
            case GL_COMMAND_BLEND_FACTOR:
                memcpy(e->blend_factor, command->u.blend_factor, sizeof(e->blend_factor));
                if (e->general && !e->general->compute)
                    d3d12_gl_set_blend_state(device, e->general->blend, e->blend_factor,
                            e->general->sample_mask);
                break;
            case GL_COMMAND_VIEWPORT:
                d3d12_gl_set_viewports(device, 1, &command->u.viewport);
                break;
            case GL_COMMAND_VIEWPORTS:
                d3d12_gl_set_viewports(device, command->u.viewports.count, command->u.viewports.viewports);
                break;
            case GL_COMMAND_SCISSOR:
                d3d12_gl_set_scissor_rects(device, 1, &command->u.scissor);
                break;
            case GL_COMMAND_SCISSORS:
                d3d12_gl_set_scissor_rects(device, command->u.scissors.count, command->u.scissors.rects);
                break;
            case GL_COMMAND_TOPOLOGY:
                e->topology = command->u.topology;
                d3d12_gl_set_topology(device, command->u.topology);
                break;
            case GL_COMMAND_SO_TARGETS:
                for (i = 0; i < command->u.so_targets.count; ++i)
                {
                    if (command->u.so_targets.views) e->so_targets[command->u.so_targets.start + i] = command->u.so_targets.views[i];
                    else memset(&e->so_targets[command->u.so_targets.start + i], 0, sizeof(*e->so_targets));
                }
                break;
            case GL_COMMAND_VERTEX_BUFFERS:
                hr = general_vertex_buffers(e, command);
                break;
            case GL_COMMAND_INDEX_BUFFER:
                hr = general_index_buffer(e, command);
                break;
            case GL_COMMAND_DRAW:
                hr = general_draw(e, command->u.draw.indexed, command->u.draw.vertices, command->u.draw.instances,
                        command->u.draw.start_vertex, command->u.draw.base_vertex, command->u.draw.start_instance,
                        NULL, 0);
                break;
            case GL_COMMAND_DISPATCH:
                hr = general_dispatch(e, command->u.dispatch.x, command->u.dispatch.y, command->u.dispatch.z, NULL, 0);
                break;
            case GL_COMMAND_INDIRECT:
                hr = general_indirect(e, command);
                break;
            case GL_COMMAND_QUERY_BEGIN:
                ++e->counting_queries;
                hr = d3d12_gl_query_begin(device, command->u.query.heap, command->u.query.type, command->u.query.index);
                break;
            case GL_COMMAND_QUERY_END:
                if (command->u.query.type != D3D12_QUERY_TYPE_TIMESTAMP && e->counting_queries) --e->counting_queries;
                hr = d3d12_gl_query_end(device, command->u.query.heap, command->u.query.type, command->u.query.index);
                break;
            case GL_COMMAND_QUERY_RESOLVE:
                hr = d3d12_gl_query_resolve(device, command->u.query.heap, command->u.query.type, command->u.query.index,
                        command->u.query.count, command->u.query.buffer, command->u.query.offset);
                d3d12_gl_resource_gpu_written(device, command->u.query.buffer);
                break;
            case GL_COMMAND_BUNDLE:
                /* A bundle runs in the calling list's state, and its changes stay. */
                hr = general_run(e, ((struct gl_list *)command->u.bundle)->commands);
                break;
            case GL_COMMAND_CLEAR_STATE:
                d3d12_gl_clear_state(device);
                memset(e->arguments, 0, sizeof(e->arguments));
                memset(e->roots, 0, sizeof(e->roots));
                memset(e->rtvs, 0, sizeof(e->rtvs));
                general_release_buffers(e);
                if (e->index_d3d11) ID3D11Buffer_Release(e->index_d3d11);
                e->index_d3d11 = NULL;
                memset(e->so_targets, 0, sizeof(e->so_targets));
                e->topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
                e->rtv_count = 0;
                e->dsv = NULL;
                e->stencil_ref = 0;
                e->depth_min = 0.0f;
                e->depth_max = 1.0f;
                e->blend_factor[0] = e->blend_factor[1] = e->blend_factor[2] = e->blend_factor[3] = 1.0f;
                e->general = command->u.pipeline ? d3d12_gl_pipeline_general(command->u.pipeline) : NULL;
                e->pipeline = command->u.pipeline;
                e->set = NULL;
                if (e->general)
                {
                    general_set_pipeline(e, e->general);
                    d3d12_gl_set_depth_bounds(device,
                            d3d12_gl_pipeline_depth_bounds_enabled(e->pipeline), e->depth_min, e->depth_max);
                }
                break;
            case GL_COMMAND_PREDICATION:
            {
                UINT64 value;
                if (!command->u.predication.buffer) { e->predicated = FALSE; break; }
                if (FAILED(hr = general_read(e, command->u.predication.buffer, command->u.predication.offset,
                        sizeof(value), &value))) break;
                e->predicated = command->u.predication.op == D3D12_PREDICATION_OP_EQUAL_ZERO ? !value : !!value;
                break;
            }
        }
        if (command->type < ARRAY_SIZE(d3d12_gl_perf.general_command_ticks))
        {
            d3d12_gl_perf.general_command_ticks[command->type] += d3d12_gl_perf_ticks() - command_start;
            ++d3d12_gl_perf.general_command_counts[command->type];
        }
        if (FAILED(hr)) WARN("Command type %u failed during general execution, hr %#lx.\n", command->type, hr);
    }
    return hr;
}

static HRESULT list_execute(struct gl_list *list)
{
    struct gl_command *command;
    ID3D12PipelineState *pipeline = NULL;
    ID3D12RootSignature *root = NULL, *compute_root = NULL;
    struct gl_view *uav = NULL, *dsv = NULL, *rtv = NULL;
    const struct d3d12_gl_buffer_reference *uav_reference = NULL;
    struct gl_graphics_bindings bindings = {{0}}, compute_bindings = {{0}};
    struct gl_upload_copies copies = {{{0}}};
    UINT64 vs_hash, ps_hash;
    UINT stencil_ref = 0, i;
    FLOAT depth_min = 0.0f, depth_max = 1.0f;
    struct d3d12_gl_root_argument arguments[D3D12_GL_MAX_ROOT_PARAMETERS] = {{0}};
    struct gl_vertex_binding vertex_buffers[32] = {{0}};
    struct gl_index_binding index_buffer = {0};
    D3D12_PRIMITIVE_TOPOLOGY topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    HRESULT hr = S_OK;
    LONGLONG scan_start = d3d12_gl_perf_ticks();
    if (list->general || !d3d12_gl_tailored_enabled()) return list_execute_general(list);
    CMD_TRACE("executing list %p.\n", list);
    list_scan_upload_extents(list, &copies);
    d3d12_gl_perf.scan_ticks += d3d12_gl_perf_ticks() - scan_start;
    ++d3d12_gl_perf.lists;
    /* Direct command lists do not inherit graphics state from previous lists. */
    d3d12_gl_clear_state(list->device);
    list->device->vertex_resources_bound = list->device->pixel_resources_known = FALSE;
    for (command = list->commands; command; command = command->next)
    {
        ++d3d12_gl_perf.commands;
        switch (command->type)
        {
            case GL_COMMAND_CLEAR_RTV:
                CMD_TRACE("clear RTV %s to (%g, %g, %g, %g).\n", debug_view(command->u.clear.view), command->u.clear.color[0],
                        command->u.clear.color[1], command->u.clear.color[2], command->u.clear.color[3]);
                d3d12_gl_clear_render_target(list->device, command->u.clear.view, command->u.clear.color,
                        command->u.clear.rects, command->u.clear.rect_count);
                target_dump(list->device, command->u.clear.view, "clear");
                break;
            case GL_COMMAND_COPY_TEXTURE:
                CMD_TRACE("copy texture %p -> %p.\n", command->u.copy.src.pResource, command->u.copy.dst.pResource);
                hr = d3d12_gl_copy_texture(list->device, &command->u.copy.dst,
                        command->u.copy.x, command->u.copy.y, command->u.copy.z,
                        &command->u.copy.src, command->u.copy.has_box ? &command->u.copy.box : NULL);
                break;
            case GL_COMMAND_TRANSITION:
                hr = d3d12_gl_transition_resource(list->device, &command->u.transition, TRUE);
                break;
            case GL_COMMAND_PIPELINE:
                pipeline = command->u.pipeline;
                ++d3d12_gl_perf.pipeline_binds;
                d3d12_gl_pipeline_hashes(pipeline, &vs_hash, &ps_hash);
                CMD_TRACE("pipeline %p VS %s PS %s.\n", pipeline, wine_dbgstr_longlong(vs_hash),
                        wine_dbgstr_longlong(ps_hash));
                hr = d3d12_gl_pipeline_bind(list->device, pipeline);
                if (SUCCEEDED(hr)) d3d12_gl_set_depth_bounds(list->device,
                        d3d12_gl_pipeline_depth_bounds_enabled(pipeline), depth_min, depth_max);
                break;
            case GL_COMMAND_ROOT:
                /* Root arguments stay set when the root signature changes. */
                root = command->u.root;
                break;
            case GL_COMMAND_DESCRIPTOR_HEAPS:
                graphics_set_heaps(&bindings, command->u.heaps);
                graphics_set_heaps(&compute_bindings, command->u.heaps);
                break;
            case GL_COMMAND_GRAPHICS_TABLE:
            case GL_COMMAND_COMPUTE_TABLE:
            {
                struct gl_graphics_bindings *target = command->type == GL_COMMAND_COMPUTE_TABLE ? &compute_bindings : &bindings;
                if (target->heaps[command->u.table.heap_slot] != command->u.table.heap)
                    hr = E_INVALIDARG;
                else
                {
                    target->handles[command->u.table.parameter] = command->u.table.handle;
                    target->set[command->u.table.parameter] = TRUE;
                }
                break;
            }
            case GL_COMMAND_GRAPHICS_CONSTANTS:
                graphics_apply_constants(arguments, command);
                break;
            case GL_COMMAND_GRAPHICS_CBV:
                arguments[command->u.cbv.parameter].cbv = command->u.cbv.reference;
                break;
            case GL_COMMAND_COMPUTE_ROOT:
                if (compute_root != command->u.root)
                {
                    uav = NULL;
                    uav_reference = NULL;
                    memset(compute_bindings.set, 0, sizeof(compute_bindings.set));
                }
                compute_root = command->u.root;
                break;
            case GL_COMMAND_COMPUTE_UAV:
                uav = command->u.compute_uav.view;
                uav_reference = &command->u.compute_uav.reference;
                break;
            case GL_COMMAND_DISPATCH:
                hr = d3d12_gl_validate_dispatch(list->device, pipeline, compute_root, uav);
                if (SUCCEEDED(hr) && (!uav_reference || !uav_reference->owner)) hr = E_INVALIDARG;
                if (SUCCEEDED(hr)) hr = d3d12_gl_compute_bind(list->device, pipeline, uav);
                if (SUCCEEDED(hr))
                {
                    /* A root UAV has no size. Invalidate the entire retained
                     * backing suffix before issuing a possible GPU write.
                     * Binding alone is read-only and must preserve the cache. */
                    d3d12_gl_buffer_reference_invalidate(list->device, uav_reference, 0, uav_reference->size);
                    ID3D11DeviceContext_Dispatch(list->device->d3d11_context,
                            command->u.dispatch.x, command->u.dispatch.y, command->u.dispatch.z);
                }
                break;
            case GL_COMMAND_COPY_BUFFER:
                hr = d3d12_gl_copy_buffer(list->device, command->u.buffer_copy.dst,
                        command->u.buffer_copy.dst_offset, command->u.buffer_copy.src,
                        command->u.buffer_copy.src_offset, command->u.buffer_copy.size);
                break;
            case GL_COMMAND_WRITE_IMMEDIATE:
                for (i = 0; i < command->u.write_immediate.count && SUCCEEDED(hr); ++i)
                {
                    const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER *parameter = &command->u.write_immediate.parameters[i];
                    hr = d3d12_gl_buffer_write(list->device, parameter->Dest,
                            &parameter->Value, sizeof(parameter->Value));
                    if (SUCCEEDED(hr)) d3d12_gl_buffer_gpu_written(list->device,
                            parameter->Dest, sizeof(parameter->Value));
                }
                break;
            case GL_COMMAND_COPY_RESOURCE:
                CMD_TRACE("copy resource %p -> %p.\n", command->u.buffer_copy.src, command->u.buffer_copy.dst);
                hr = d3d12_gl_copy_resource(list->device, command->u.buffer_copy.dst, command->u.buffer_copy.src, TRUE);
                break;
            case GL_COMMAND_RESOLVE:
                CMD_TRACE("resolve %p/%u -> %p/%u.\n", command->u.resolve.src, command->u.resolve.src_sub,
                        command->u.resolve.dst, command->u.resolve.dst_sub);
                hr = list_resolve(list->device, command);
                break;
            case GL_COMMAND_UAV_BARRIER:
                hr = d3d12_gl_uav_barrier(list->device, command->u.barrier_resource, TRUE);
                break;
            case GL_COMMAND_ALIASING_BARRIER:
                hr = d3d12_gl_aliasing_barrier(list->device, command->u.aliasing.pResourceBefore,
                        command->u.aliasing.pResourceAfter, TRUE);
                break;
            case GL_COMMAND_RENDER_TARGET:
                dsv = command->u.render_targets.dsv;
                rtv = command->u.render_targets.count ? command->u.render_targets.rtv[0] : NULL;
                CMD_TRACE("%u render targets, first %s, depth %s.\n", command->u.render_targets.count,
                        debug_view(rtv), debug_view(dsv));
                d3d12_gl_set_render_targets(list->device, command->u.render_targets.count, command->u.render_targets.rtv,
                        dsv);
                break;
            case GL_COMMAND_CLEAR_DSV:
                CMD_TRACE("clear DSV %p flags %#x to %g/%u.\n", command->u.clear_depth.view,
                        command->u.clear_depth.flags, command->u.clear_depth.depth, command->u.clear_depth.stencil);
                d3d12_gl_clear_depth_stencil(list->device, command->u.clear_depth.view, command->u.clear_depth.flags,
                        command->u.clear_depth.depth, command->u.clear_depth.stencil, command->u.clear_depth.rects,
                        command->u.clear_depth.rect_count);
                break;
            case GL_COMMAND_STENCIL_REF:
                stencil_ref = command->u.stencil_ref;
                break;
            case GL_COMMAND_DEPTH_BOUNDS:
                depth_min = command->u.depth_bounds.min;
                depth_max = command->u.depth_bounds.max;
                if (pipeline) d3d12_gl_set_depth_bounds(list->device,
                        d3d12_gl_pipeline_depth_bounds_enabled(pipeline), depth_min, depth_max);
                break;
            case GL_COMMAND_VIEWPORT:
                CMD_TRACE("viewport (%g, %g) %gx%g depth %g-%g.\n", command->u.viewport.TopLeftX,
                        command->u.viewport.TopLeftY, command->u.viewport.Width, command->u.viewport.Height,
                        command->u.viewport.MinDepth, command->u.viewport.MaxDepth);
                d3d12_gl_set_viewports(list->device, 1, &command->u.viewport);
                break;
            case GL_COMMAND_SCISSOR:
                CMD_TRACE("scissor %s.\n", wine_dbgstr_rect(&command->u.scissor));
                d3d12_gl_set_scissor_rects(list->device, 1, &command->u.scissor);
                break;
            case GL_COMMAND_TOPOLOGY:
                topology = command->u.topology;
                d3d12_gl_set_topology(list->device, topology);
                break;
            case GL_COMMAND_VERTEX_BUFFERS:
                hr = execute_vertex_buffers(list->device, command, vertex_buffers, &copies);
                break;
            case GL_COMMAND_INDEX_BUFFER:
                hr = execute_index_buffer(list->device, command, &index_buffer, &copies);
                break;
            case GL_COMMAND_DRAW:
                ++d3d12_gl_perf.draws;
                hr = d3d12_gl_validate_draw(list->device, pipeline, root, topology);
                if (SUCCEEDED(hr)) hr = d3d12_gl_validate_depth_attachment(list->device, pipeline, dsv);
                if (SUCCEEDED(hr)) hr = d3d12_gl_pipeline_bind_depth(list->device, pipeline, stencil_ref);
                if (SUCCEEDED(hr)) hr = d3d12_gl_graphics_bind_constants(list->device, pipeline, root, arguments);
                if (SUCCEEDED(hr)) hr = vertex_draw_validate(list->device, pipeline, vertex_buffers,
                        &index_buffer, command, TRUE);
                if (SUCCEEDED(hr)) hr = execute_graphics_draw(list->device, pipeline, root,
                        &bindings, arguments, vertex_buffers, &index_buffer, command);
                CMD_TRACE("draw %u vertices (indexed %u, start %u, base %d) x %u instances, stencil ref %u, hr %#lx.\n",
                        command->u.draw.vertices, command->u.draw.indexed, command->u.draw.start_vertex,
                        command->u.draw.base_vertex, command->u.draw.instances, stencil_ref, hr);
                target_dump(list->device, rtv, "draw");
                break;
            default:
                /* The general executor runs every list that holds other commands. */
                hr = E_NOTIMPL;
                break;
        }
        if (FAILED(hr))
        {
            WARN("Command type %u failed during execution, hr %#lx.\n", command->type, hr);
            break;
        }
    }
    for (i = 0; i < copies.count; ++i) ID3D11Buffer_Release(copies.entries[i].buffer);
    if (FAILED(hr)) return hr;
    return ID3D11Device_GetDeviceRemovedReason(list->device->d3d11_device);
}

static void list_unsupported(struct gl_list *object, const char *operation)
{
    if (SUCCEEDED(device_removed_reason(object->device)))
        WARN("%s is not implemented by the experimental GL frontend.\n", operation);
    if (SUCCEEDED(object->error)) list_set_error(object, E_NOTIMPL, __func__, __LINE__);
}

static HRESULT STDMETHODCALLTYPE queue_QueryInterface(ID3D12CommandQueue *This,
        REFIID riid,
        void **ppvObject)
{
    struct gl_queue *object = (struct gl_queue *)This;
    if (!ppvObject) return E_POINTER;
    *ppvObject = NULL;
    if (IsEqualGUID(riid, &IID_IWineDXGISwapChainFactory))
    {
        *ppvObject = &object->swapchain_factory_iface;
        ID3D12CommandQueue_AddRef(This);
        return S_OK;
    }
    if (IsEqualGUID(riid, &IID_IUnknown)
            || IsEqualGUID(riid, &IID_ID3D12Object)
            || IsEqualGUID(riid, &IID_ID3D12DeviceChild)
            || IsEqualGUID(riid, &IID_ID3D12CommandQueue)
            || IsEqualGUID(riid, &IID_ID3D12Pageable))
    {
        *ppvObject = This;
        ID3D12CommandQueue_AddRef(This);
        return S_OK;
    }
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE queue_AddRef(ID3D12CommandQueue *This)
{
    struct gl_queue *object = (struct gl_queue *)This;
    return InterlockedIncrement(&object->refcount);
}

static ULONG STDMETHODCALLTYPE queue_Release(ID3D12CommandQueue *This)
{
    struct gl_queue *object = (struct gl_queue *)This;
    ULONG count = InterlockedDecrement(&object->refcount);
    struct gl_queue **cursor;
    struct gl_queue_op *op;
    UINT i;
    if (!count)
    {
        d3d12_gl_device_lock(object->device);
        for (cursor = &object->device->queues; *cursor; cursor = &(*cursor)->next)
            if (*cursor == object) { *cursor = object->next; break; }
        while ((op = object->ops))
        {
            object->ops = op->next;
            InterlockedDecrement(&object->device->held_queue_ops);
            for (i = 0; i < op->list_count; ++i)
            {
                --((struct gl_list *)op->lists[i])->held;
                ID3D12CommandList_Release(op->lists[i]);
            }
            free(op->lists);
            if (op->fence) ID3D12Fence_Release(op->fence);
            if (op->swapchain) IUnknown_Release(op->swapchain);
            free(op);
        }
        d3d12_gl_device_unlock(object->device);
        ID3D12Device9_Release(&object->device->ID3D12Device_iface);
        d3d12_gl_private_destroy(This);
        free(object);
    }
    return count;
}

static HRESULT STDMETHODCALLTYPE swapchain_factory_QueryInterface(IWineDXGISwapChainFactory *iface,
        REFIID iid, void **out)
{
    struct gl_queue *queue = CONTAINING_RECORD(iface, struct gl_queue, swapchain_factory_iface);
    return ID3D12CommandQueue_QueryInterface(&queue->iface, iid, out);
}

static ULONG STDMETHODCALLTYPE swapchain_factory_AddRef(IWineDXGISwapChainFactory *iface)
{
    struct gl_queue *queue = CONTAINING_RECORD(iface, struct gl_queue, swapchain_factory_iface);
    return ID3D12CommandQueue_AddRef(&queue->iface);
}

static ULONG STDMETHODCALLTYPE swapchain_factory_Release(IWineDXGISwapChainFactory *iface)
{
    struct gl_queue *queue = CONTAINING_RECORD(iface, struct gl_queue, swapchain_factory_iface);
    return ID3D12CommandQueue_Release(&queue->iface);
}

static HRESULT STDMETHODCALLTYPE swapchain_factory_create_swapchain(IWineDXGISwapChainFactory *iface,
        IDXGIFactory *factory, HWND window, const DXGI_SWAP_CHAIN_DESC1 *desc,
        const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *fullscreen_desc, IDXGIOutput *output, IDXGISwapChain1 **swapchain)
{
    struct gl_queue *queue = CONTAINING_RECORD(iface, struct gl_queue, swapchain_factory_iface);
    /* Keep DXGI on this frontend's presentation path, never vkd3d's casts. */
    return d3d12_gl_swapchain_create(queue->device, &queue->iface, factory, window,
            desc, fullscreen_desc, output, swapchain);
}

static const IWineDXGISwapChainFactoryVtbl swapchain_factory_vtbl =
{
    swapchain_factory_QueryInterface,
    swapchain_factory_AddRef,
    swapchain_factory_Release,
    swapchain_factory_create_swapchain,
};

static HRESULT STDMETHODCALLTYPE queue_GetPrivateData(ID3D12CommandQueue *This,
        REFGUID guid,
        UINT *data_size,
        void *data)
{
    return d3d12_gl_private_get(This, guid, data_size, data);
}

static HRESULT STDMETHODCALLTYPE queue_SetPrivateData(ID3D12CommandQueue *This,
        REFGUID guid,
        UINT data_size,
        const void *data)
{
    return d3d12_gl_private_set(This, guid, data_size, data);
}

static HRESULT STDMETHODCALLTYPE queue_SetPrivateDataInterface(ID3D12CommandQueue *This,
        REFGUID guid,
        const IUnknown *data)
{
    return d3d12_gl_private_set_interface(This, guid, data);
}

static HRESULT STDMETHODCALLTYPE queue_SetName(ID3D12CommandQueue *This,
        const WCHAR *name)
{
    return d3d12_gl_private_set_name(This, name);
}

static HRESULT STDMETHODCALLTYPE queue_GetDevice(ID3D12CommandQueue *This,
        REFIID riid,
        void **device)
{
    struct gl_queue *object = (struct gl_queue *)This;
    return ID3D12Device9_QueryInterface(&object->device->ID3D12Device_iface, riid, device);
}

static void STDMETHODCALLTYPE queue_UpdateTileMappings(ID3D12CommandQueue *This,
        ID3D12Resource *resource,
        UINT region_count,
        const D3D12_TILED_RESOURCE_COORDINATE *region_start_coordinates,
        const D3D12_TILE_REGION_SIZE *region_sizes,
        ID3D12Heap *heap,
        UINT range_count,
        const D3D12_TILE_RANGE_FLAGS *range_flags,
        const UINT *heap_range_offsets,
        const UINT *range_tile_counts,
        D3D12_TILE_MAPPING_FLAGS flags)
{
    struct gl_queue *object = (struct gl_queue *)This;
    d3d12_gl_device_lock(object->device);
    d3d12_gl_device_mark_removed(object->device, DXGI_ERROR_INVALID_CALL);
    d3d12_gl_device_unlock(object->device);
    FIXME("Unsupported queue operation UpdateTileMappings.\n");
}

static void STDMETHODCALLTYPE queue_CopyTileMappings(ID3D12CommandQueue *This,
        ID3D12Resource *dst_resource,
        const D3D12_TILED_RESOURCE_COORDINATE *dst_region_start_coordinate,
        ID3D12Resource *src_resource,
        const D3D12_TILED_RESOURCE_COORDINATE *src_region_start_coordinate,
        const D3D12_TILE_REGION_SIZE *region_size,
        D3D12_TILE_MAPPING_FLAGS flags)
{
    struct gl_queue *object = (struct gl_queue *)This;
    d3d12_gl_device_lock(object->device);
    d3d12_gl_device_mark_removed(object->device, DXGI_ERROR_INVALID_CALL);
    d3d12_gl_device_unlock(object->device);
    FIXME("Unsupported queue operation CopyTileMappings.\n");
}

/* Direct3D 12 drivers compile a pipeline when it is created. Here OpenGL generates its code at the first draw, on
 * the command stream's side, in the middle of the work a fence stands for, 20 to 50 ms for a pipeline on a first launch:
 * Unity gives up on a fence after 3 seconds, and The Gardens Between uses 283 new pipelines in one frame. So a
 * submission that brings the pipelines drawn with for the first time, and not yet known to have run, to
 * NEW_PIPELINES_WAIT or more waits until they have. The time passes in ExecuteCommandLists(), which has no limit, and
 * the fences after it are soon reached. Fewer cost no wait: the stream runs them beside the application.
 * WINESKIN_D3D12_NO_PIPELINE_WAIT=1 turns it off. */
#define NEW_PIPELINES_WAIT 32

/* Caller holds the device lock, after a submission's commands. */
static void new_pipelines_mark(struct d3d12_gl_device *device)
{
    static const D3D11_QUERY_DESC desc = {D3D11_QUERY_EVENT, 0};

    if (!device->new_pipelines) return;
    if (!device->new_query && FAILED(ID3D11Device_CreateQuery(device->d3d11_device, &desc, &device->new_query)))
        device->new_query = NULL;
    else
    {
        device->new_pending += device->new_pipelines;
        ID3D11DeviceContext_End(device->d3d11_context, (ID3D11Asynchronous *)device->new_query);
    }
    device->new_pipelines = 0;
}

/* Called without the device lock on the application's thread. */
static void new_pipelines_wait(struct d3d12_gl_device *device)
{
    static LONG state; /* 1 on, 2 off */
    DWORD start = GetTickCount();
    UINT pending, waited = 0;
    char value[8];

    if (!state)
        state = GetEnvironmentVariableA("WINESKIN_D3D12_NO_PIPELINE_WAIT", value, sizeof(value)) == 1 && *value == '1' ? 2 : 1;
    if (state == 2 || !ReadNoFence((LONG *)&device->new_pending)) return;
    for (;;)
    {
        d3d12_gl_device_lock(device);
        if (device->new_pending && ID3D11DeviceContext_GetData(device->d3d11_context,
                (ID3D11Asynchronous *)device->new_query, NULL, 0, 0) != S_FALSE) device->new_pending = 0;
        pending = device->new_pending;
        d3d12_gl_device_unlock(device);
        waited = max(waited, pending);
        if (pending < NEW_PIPELINES_WAIT || GetTickCount() - start > 60000) break;
        Sleep(1);
    }
    if (waited >= NEW_PIPELINES_WAIT)
        TRACE_(d3d12_perf)("waited %lu ms for %u new pipelines.\n", GetTickCount() - start, waited);
}

static void queue_execute_now(struct gl_queue *object, UINT command_list_count,
        ID3D12CommandList *const *command_lists)
{
    ID3DDeviceContextState *application_state = NULL;
    struct gl_list *list;
    LONGLONG wait_start = d3d12_gl_perf_ticks(), execute_start, elapsed;
    UINT i, draws_before, native_before, misses_before;
    d3d12_gl_device_lock(object->device);
    execute_start = d3d12_gl_perf_ticks();
    d3d12_gl_perf.lock_wait_ticks += execute_start - wait_start;
    draws_before = d3d12_gl_perf.draws;
    native_before = d3d12_gl_perf.native_draws;
    misses_before = d3d12_gl_perf.run_misses + d3d12_gl_perf.run_uncacheable;
    if (FAILED(device_removed_reason(object->device)))
    {
        d3d12_gl_device_unlock(object->device);
        return;
    }
    for (i = 0; i < command_list_count; ++i)
    {
        if (!command_lists || !command_lists[i]
                || (const void *)command_lists[i]->lpVtbl != &list_vtbl.list)
            break;
        list = (struct gl_list *)command_lists[i];
        /* A list CreateCommandList1() made, never reset, has no allocator and no commands. */
        if (list->device != object->device || list->recording || FAILED(list->error)
                || (list->allocator && list->generation != list->allocator->generation))
        {
            WARN("List %u (%p): other device %u, recording %u, error %#lx, generation %s, allocator generation %s.\n",
                    i, list, list->device != object->device, list->recording, list->error,
                    wine_dbgstr_longlong(list->generation),
                    list->allocator ? wine_dbgstr_longlong(list->allocator->generation) : "none");
            break;
        }
        /* Validate every list before issuing any work from this submission. */
    }
    if (i != command_list_count)
    {
        WARN("Invalid command list submission.\n");
        d3d12_gl_device_mark_removed(object->device, DXGI_ERROR_INVALID_CALL);
    }
    else if (SUCCEEDED(device_removed_reason(object->device)))
    {
        HRESULT hr;
        application_state = d3d12_gl_on12_enter(object->device);
        d3d12_gl_sync_upload_heaps(object->device);
        for (i = 0; i < command_list_count; ++i)
        {
            /* A list without commands executes as nothing. */
            if (!((struct gl_list *)command_lists[i])->commands) continue;
            hr = list_execute((struct gl_list *)command_lists[i]);
            if (FAILED(hr))
            {
                d3d12_gl_device_mark_removed(object->device, hr);
                break;
            }
        }
        new_pipelines_mark(object->device);
        d3d12_gl_on12_leave(object->device, application_state);
    }
    elapsed = d3d12_gl_perf_ticks() - execute_start;
    ++d3d12_gl_perf.submissions;
    d3d12_gl_perf.execute_ticks += elapsed;
    d3d12_gl_perf.execute_max = max(d3d12_gl_perf.execute_max, elapsed);
    if (perf_ms(elapsed) > 12.0)
    {
        ++d3d12_gl_perf.slow_submissions;
        TRACE_(d3d12_perf)("slow submission: %.2f ms for %u lists, %u draws -> %u native, %u run builds.\n",
                perf_ms(elapsed), command_list_count, d3d12_gl_perf.draws - draws_before,
                d3d12_gl_perf.native_draws - native_before,
                d3d12_gl_perf.run_misses + d3d12_gl_perf.run_uncacheable - misses_before);
    }
    d3d12_gl_device_unlock(object->device);
}

static void STDMETHODCALLTYPE queue_SetMarker(ID3D12CommandQueue *This,
        UINT metadata,
        const void *data,
        UINT size)
{
    /* Optional diagnostic annotation; no GPU work. */
    TRACE("SetMarker\n");
}

static void STDMETHODCALLTYPE queue_BeginEvent(ID3D12CommandQueue *This,
        UINT metadata,
        const void *data,
        UINT size)
{
    /* Optional diagnostic annotation; no GPU work. */
    TRACE("BeginEvent\n");
}

static void STDMETHODCALLTYPE queue_EndEvent(ID3D12CommandQueue *This)
{
    /* Optional diagnostic annotation; no GPU work. */
    TRACE("EndEvent\n");
}

/* A queue signal completes when the GPU has finished the work submitted before
 * it. Each signal issues an event query; one worker per device polls the
 * queries in submission order and signals the fences, so the application
 * thread never waits for the GPU here. The worker outlives the device object:
 * a pending signal keeps its fence, and through it the device, alive. */
struct gl_pending_signal
{
    struct gl_pending_signal *next;
    ID3D11Query *query;
    ID3D12Fence *fence;
    UINT64 value;
    DWORD start;
    LONGLONG issued;
    struct gl_readback *readbacks;
};
struct gl_signal_worker
{
    CRITICAL_SECTION lock;
    CONDITION_VARIABLE wake;
    struct gl_pending_signal *head, **tail;
    ID3D11DeviceContext *context;
    DWORD thread_id;
    UINT pending;
    BOOL stop;
};

static DWORD WINAPI signal_worker_proc(void *argument)
{
    struct gl_signal_worker *worker = argument;
    struct gl_pending_signal *signal;
    BOOL complete;
    HRESULT hr;

    worker->thread_id = GetCurrentThreadId();
    for (;;)
    {
        EnterCriticalSection(&worker->lock);
        while (!worker->head && !worker->stop) SleepConditionVariableCS(&worker->wake, &worker->lock, INFINITE);
        signal = worker->head;
        LeaveCriticalSection(&worker->lock);
        if (!signal) break;
        complete = FALSE;
        hr = ID3D11DeviceContext_GetData(worker->context, (ID3D11Asynchronous *)signal->query,
                &complete, sizeof(complete), D3D11_ASYNC_GETDATA_DONOTFLUSH);
        if (SUCCEEDED(hr) && !(hr == S_OK && complete))
        {
            /* WineD3D can spend many seconds compiling shaders before work behind them runs; only a signal that
             * waits two minutes counts as a hung device. */
            if (GetTickCount() - signal->start < 120000)
            {
                /* The next poll comes 100 microseconds later while the signal has waited less than 30 ms,
                 * which keeps a fence wait within a frame at most that long past its signal (games wait on
                 * many fences a frame), and a millisecond later after that, which keeps the wakeups of a long
                 * wait few. */
                static const LARGE_INTEGER short_interval = {.QuadPart = -1000}, long_interval = {.QuadPart = -10000};
                LARGE_INTEGER frequency;

                QueryPerformanceFrequency(&frequency);
                NtDelayExecution(FALSE, (d3d12_gl_perf_ticks() - signal->issued) * 33 < frequency.QuadPart
                        ? &short_interval : &long_interval);
                continue;
            }
            hr = DXGI_ERROR_DEVICE_HUNG;
        }
        if (SUCCEEDED(hr))
        {
            LONGLONG latency = d3d12_gl_perf_ticks() - signal->issued;
            ++d3d12_gl_perf.signals_completed;
            d3d12_gl_perf.signal_latency_ticks += latency;
            d3d12_gl_perf.signal_latency_max = max(d3d12_gl_perf.signal_latency_max, latency);
            /* What the GPU wrote to CPU-visible memory before the signal is there when the fence moves. */
            d3d12_gl_readbacks_complete(signal->readbacks);
            signal->readbacks = NULL;
            ID3D12Fence_Signal(signal->fence, signal->value);
        }
        else
        {
            d3d12_gl_readbacks_complete(signal->readbacks);
            d3d12_gl_device_mark_removed(((struct gl_fence *)signal->fence)->device, hr);
        }
        EnterCriticalSection(&worker->lock);
        if (!(worker->head = signal->next)) worker->tail = &worker->head;
        LeaveCriticalSection(&worker->lock);
        ID3D11Query_Release(signal->query);
        ID3D12Fence_Release(signal->fence);
        free(signal);
        EnterCriticalSection(&worker->lock);
        --worker->pending;
        WakeAllConditionVariable(&worker->wake);
        LeaveCriticalSection(&worker->lock);
    }
    ID3D11DeviceContext_Release(worker->context);
    DeleteCriticalSection(&worker->lock);
    free(worker);
    return 0;
}

static struct gl_signal_worker *signal_worker_get(struct d3d12_gl_device *device)
{
    struct gl_signal_worker *worker;
    HANDLE thread;
    if (device->signal_worker) return device->signal_worker;
    if (!(worker = calloc(1, sizeof(*worker)))) return NULL;
    InitializeCriticalSection(&worker->lock);
    InitializeConditionVariable(&worker->wake);
    worker->tail = &worker->head;
    worker->context = device->d3d11_context;
    ID3D11DeviceContext_AddRef(worker->context);
    if (!(thread = CreateThread(NULL, 0, signal_worker_proc, worker, 0, NULL)))
    {
        ID3D11DeviceContext_Release(worker->context);
        DeleteCriticalSection(&worker->lock);
        free(worker);
        return NULL;
    }
    CloseHandle(thread);
    return device->signal_worker = worker;
}

void d3d12_gl_signal_worker_drain(struct d3d12_gl_device *device)
{
    struct gl_signal_worker *worker = device->signal_worker;

    if (!worker || worker->thread_id == GetCurrentThreadId()) return;
    EnterCriticalSection(&worker->lock);
    while (worker->pending) SleepConditionVariableCS(&worker->wake, &worker->lock, INFINITE);
    LeaveCriticalSection(&worker->lock);
}

void d3d12_gl_signal_worker_stop(struct d3d12_gl_device *device)
{
    struct gl_signal_worker *worker = device->signal_worker;
    if (!worker) return;
    device->signal_worker = NULL;
    EnterCriticalSection(&worker->lock);
    worker->stop = TRUE;
    LeaveCriticalSection(&worker->lock);
    WakeAllConditionVariable(&worker->wake);
}

static HRESULT queue_signal_now(struct gl_queue *object, ID3D12Fence *fence, UINT64 value)
{
    struct gl_fence *target = (struct gl_fence *)fence;
    D3D11_QUERY_DESC desc = {D3D11_QUERY_EVENT, 0};
    struct gl_pending_signal *signal = NULL, *cursor;
    struct gl_signal_worker *worker;
    ID3D11Query *query = NULL;
    UINT pending;
    HRESULT hr;
    if (!fence || fence->lpVtbl != &fence_vtbl || target->device != object->device)
        return E_INVALIDARG;
    d3d12_gl_device_lock(object->device);
    if (FAILED(hr = device_removed_reason(object->device)))
    {
        d3d12_gl_device_unlock(object->device);
        return hr;
    }
    if (!(worker = signal_worker_get(object->device)) || !(signal = calloc(1, sizeof(*signal)))) hr = E_OUTOFMEMORY;
    else hr = ID3D11Device_CreateQuery(object->device->d3d11_device, &desc, &query);
    if (SUCCEEDED(hr))
    {
        /* QUERY_ISSUE deliberately does not end WineD3D's OpenCL batch.
         * Submit/release that batch before inserting the GL completion query,
         * so this fence covers preceding compute as well as graphics work. */
        ID3D11DeviceContext_Flush(object->device->d3d11_context);
        ID3D11DeviceContext_End(object->device->d3d11_context, (ID3D11Asynchronous *)query);
        ID3D11DeviceContext_Flush(object->device->d3d11_context);
        signal->query = query;
        signal->fence = fence;
        signal->value = value;
        EnterCriticalSection(&target->mutex);
        if (!target->has_issued || value > target->issued) target->issued = value;
        target->has_issued = TRUE;
        LeaveCriticalSection(&target->mutex);
        signal->start = GetTickCount();
        signal->issued = d3d12_gl_perf_ticks();
        signal->readbacks = d3d12_gl_readbacks_take(object->device);
        ID3D12Fence_AddRef(fence);
        EnterCriticalSection(&worker->lock);
        *worker->tail = signal;
        worker->tail = &signal->next;
        ++worker->pending;
        for (pending = 0, cursor = worker->head; cursor; cursor = cursor->next) ++pending;
        LeaveCriticalSection(&worker->lock);
        ++d3d12_gl_perf.signals;
        d3d12_gl_perf.pending_max = max(d3d12_gl_perf.pending_max, pending);
        WakeAllConditionVariable(&worker->wake);
    }
    else
    {
        free(signal);
        d3d12_gl_device_mark_removed(object->device, hr);
    }
    d3d12_gl_device_unlock(object->device);
    return hr;
}

/* Whether work after a Wait for the value may run: the fence has the value, or a queue signal of the value
 * is already ahead of it on the Direct3D 11 context. */
static BOOL fence_reached(struct gl_fence *fence, UINT64 value)
{
    BOOL reached;
    EnterCriticalSection(&fence->mutex);
    reached = fence->value >= value || (fence->has_issued && fence->issued >= value);
    LeaveCriticalSection(&fence->mutex);
    return reached;
}

/* Runs the work a queue held back, up to the next Wait whose fence has not reached its value. */
static void queue_resume(struct gl_queue *queue)
{
    struct gl_queue_op *op;
    UINT i;

    if (queue->resuming) return;
    queue->resuming = TRUE;
    while ((op = queue->ops))
    {
        if (op->type == GL_QUEUE_OP_WAIT && !fence_reached((struct gl_fence *)op->fence, op->value)
                && SUCCEEDED(device_removed_reason(queue->device)))
            break;
        if (!(queue->ops = op->next)) queue->ops_tail = &queue->ops;
        InterlockedDecrement(&queue->device->held_queue_ops);
        if (op->type == GL_QUEUE_OP_EXECUTE) queue_execute_now(queue, op->list_count, op->lists);
        else if (op->type == GL_QUEUE_OP_SIGNAL) queue_signal_now(queue, op->fence, op->value);
        else if (op->type == GL_QUEUE_OP_PRESENT) op->present(op->swapchain, op->interval, op->flags);
        if (op->swapchain) IUnknown_Release(op->swapchain);
        if (op->type == GL_QUEUE_OP_SIGNAL)
        {
            struct gl_queue *other;
            for (other = queue->device->queues; other; other = other->next)
                if (other != queue && other->ops) queue_resume(other);
        }
        for (i = 0; i < op->list_count; ++i)
        {
            --((struct gl_list *)op->lists[i])->held;
            ID3D12CommandList_Release(op->lists[i]);
        }
        free(op->lists);
        if (op->fence) ID3D12Fence_Release(op->fence);
        free(op);
    }
    queue->resuming = FALSE;
}

/* A fence moved: queues waiting on it may run what they held back. */
static void device_resume_queues(struct d3d12_gl_device *device)
{
    struct gl_queue *queue;

    if (!InterlockedCompareExchange(&device->held_queue_ops, 0, 0)) return;
    d3d12_gl_device_lock(device);
    for (queue = device->queues; queue; queue = queue->next)
        if (queue->ops) queue_resume(queue);
    d3d12_gl_device_unlock(device);
}

/* Marks a direct queue of the device as one D3D11On12 orders its work with. Caller holds the device lock. */
HRESULT d3d12_gl_queue_attach_on12(struct d3d12_gl_device *device, IUnknown *iface)
{
    ID3D12CommandQueue *queue_iface;
    struct gl_queue *queue;
    HRESULT hr = E_INVALIDARG;

    if (FAILED(IUnknown_QueryInterface(iface, &IID_ID3D12CommandQueue, (void **)&queue_iface))) return E_INVALIDARG;
    queue = (struct gl_queue *)queue_iface;
    if (queue_iface->lpVtbl == &queue_vtbl && queue->device == device
            && queue->desc.Type == D3D12_COMMAND_LIST_TYPE_DIRECT)
    {
        queue->on12 = TRUE;
        hr = S_OK;
    }
    ID3D12CommandQueue_Release(queue_iface);
    return hr;
}

/* Runs what the D3D11On12 queues hold back up to their unreached Waits; whether any work stays held. Caller
 * holds the device lock. */
BOOL d3d12_gl_queues_resume_on12(struct d3d12_gl_device *device)
{
    struct gl_queue *queue;
    BOOL held = FALSE;

    for (queue = device->queues; queue; queue = queue->next)
    {
        if (!queue->on12 || !queue->ops) continue;
        queue_resume(queue);
        if (queue->ops) held = TRUE;
    }
    return held;
}

static HRESULT queue_hold(struct gl_queue *queue, enum gl_queue_op_type type, UINT list_count,
        ID3D12CommandList *const *lists, ID3D12Fence *fence, UINT64 value)
{
    struct gl_queue_op *op;
    UINT i;

    if (!(op = calloc(1, sizeof(*op)))) return E_OUTOFMEMORY;
    if (list_count && !(op->lists = calloc(list_count, sizeof(*op->lists))))
    {
        free(op);
        return E_OUTOFMEMORY;
    }
    op->type = type;
    op->list_count = list_count;
    for (i = 0; i < list_count; ++i)
    {
        ID3D12CommandList_AddRef(op->lists[i] = lists[i]);
        ++((struct gl_list *)lists[i])->held;
    }
    if ((op->fence = fence)) ID3D12Fence_AddRef(fence);
    op->value = value;
    *queue->ops_tail = op;
    queue->ops_tail = &op->next;
    InterlockedIncrement(&queue->device->held_queue_ops);
    return S_OK;
}

static void STDMETHODCALLTYPE queue_ExecuteCommandLists(ID3D12CommandQueue *This,
        UINT command_list_count,
        ID3D12CommandList *const *command_lists)
{
    struct gl_queue *object = (struct gl_queue *)This;
    UINT i;

    d3d12_gl_device_lock(object->device);
    if (!object->ops) queue_execute_now(object, command_list_count, command_lists);
    else
    {
        for (i = 0; i < command_list_count; ++i)
            if (!command_lists || !command_lists[i] || (const void *)command_lists[i]->lpVtbl != &list_vtbl.list) break;
        if (i != command_list_count) d3d12_gl_device_mark_removed(object->device, DXGI_ERROR_INVALID_CALL);
        else if (FAILED(queue_hold(object, GL_QUEUE_OP_EXECUTE, command_list_count, command_lists, NULL, 0)))
            d3d12_gl_device_mark_removed(object->device, E_OUTOFMEMORY);
    }
    d3d12_gl_device_unlock(object->device);
    new_pipelines_wait(object->device);
}

static HRESULT STDMETHODCALLTYPE queue_Signal(ID3D12CommandQueue *This,
        ID3D12Fence *fence,
        UINT64 value)
{
    struct gl_queue *object = (struct gl_queue *)This;
    struct gl_fence *target = (struct gl_fence *)fence;
    HRESULT hr;

    if (!fence || fence->lpVtbl != &fence_vtbl || target->device != object->device)
        return E_INVALIDARG;
    d3d12_gl_device_lock(object->device);
    if (FAILED(hr = device_removed_reason(object->device))) ;
    else if (!object->ops) hr = queue_signal_now(object, fence, value);
    else hr = queue_hold(object, GL_QUEUE_OP_SIGNAL, 0, NULL, fence, value);
    d3d12_gl_device_unlock(object->device);
    /* Queues held back for this value may follow the signal, which is ahead of them on the context. */
    device_resume_queues(object->device);
    return hr;
}

/* The queue runs nothing submitted after the wait until the fence reaches the value, which the CPU or
 * another queue's signal provides. */
static HRESULT STDMETHODCALLTYPE queue_Wait(ID3D12CommandQueue *This,
        ID3D12Fence *fence,
        UINT64 value)
{
    struct gl_queue *object = (struct gl_queue *)This;
    struct gl_fence *target = (struct gl_fence *)fence;
    HRESULT hr = S_OK;

    if (!fence || fence->lpVtbl != &fence_vtbl || target->device != object->device)
        return E_INVALIDARG;
    if (FAILED(hr = device_removed_reason(object->device))) return hr;
    d3d12_gl_device_lock(object->device);
    if (object->ops || !fence_reached(target, value))
        hr = queue_hold(object, GL_QUEUE_OP_WAIT, 0, NULL, fence, value);
    d3d12_gl_device_unlock(object->device);
    return hr;
}

static HRESULT STDMETHODCALLTYPE queue_GetTimestampFrequency(ID3D12CommandQueue *This,
        UINT64 *frequency)
{
    return d3d12_gl_timestamp_frequency(((struct gl_queue *)This)->device, frequency);
}

static HRESULT STDMETHODCALLTYPE queue_GetClockCalibration(ID3D12CommandQueue *This,
        UINT64 *gpu_timestamp,
        UINT64 *cpu_timestamp)
{
    return d3d12_gl_clock_calibration(((struct gl_queue *)This)->device, gpu_timestamp, cpu_timestamp);
}

static D3D12_COMMAND_QUEUE_DESC * STDMETHODCALLTYPE queue_GetDesc(ID3D12CommandQueue *This,
        D3D12_COMMAND_QUEUE_DESC *__ret)
{
    *__ret = ((struct gl_queue *)This)->desc;
    return __ret;
}

static const ID3D12CommandQueueVtbl queue_vtbl =
{
    queue_QueryInterface,
    queue_AddRef,
    queue_Release,
    queue_GetPrivateData,
    queue_SetPrivateData,
    queue_SetPrivateDataInterface,
    queue_SetName,
    queue_GetDevice,
    queue_UpdateTileMappings,
    queue_CopyTileMappings,
    queue_ExecuteCommandLists,
    queue_SetMarker,
    queue_BeginEvent,
    queue_EndEvent,
    queue_Signal,
    queue_Wait,
    queue_GetTimestampFrequency,
    queue_GetClockCalibration,
    queue_GetDesc
};

static HRESULT STDMETHODCALLTYPE list_QueryInterface(ID3D12GraphicsCommandList *This,
        REFIID riid,
        void **ppvObject)
{
    if (!ppvObject) return E_POINTER;
    *ppvObject = NULL;
    if (IsEqualGUID(riid, &IID_IUnknown)
            || IsEqualGUID(riid, &IID_ID3D12Object)
            || IsEqualGUID(riid, &IID_ID3D12DeviceChild)
            || IsEqualGUID(riid, &IID_ID3D12GraphicsCommandList)
            || IsEqualGUID(riid, &IID_ID3D12GraphicsCommandList1)
            || IsEqualGUID(riid, &IID_ID3D12GraphicsCommandList2)
            || IsEqualGUID(riid, &IID_ID3D12GraphicsCommandList3)
            || IsEqualGUID(riid, &IID_ID3D12GraphicsCommandList4)
            || IsEqualGUID(riid, &IID_ID3D12GraphicsCommandList5)
            || IsEqualGUID(riid, &IID_ID3D12GraphicsCommandList6)
            || IsEqualGUID(riid, &IID_ID3D12CommandList))
    {
        *ppvObject = This;
        ID3D12GraphicsCommandList_AddRef(This);
        return S_OK;
    }
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE list_AddRef(ID3D12GraphicsCommandList *This)
{
    struct gl_list *object = (struct gl_list *)This;
    return InterlockedIncrement(&object->refcount);
}

static ULONG STDMETHODCALLTYPE list_Release(ID3D12GraphicsCommandList *This)
{
    struct gl_list *object = (struct gl_list *)This;
    ULONG count = InterlockedDecrement(&object->refcount);
    if (!count)
    {
        d3d12_gl_device_lock(object->device);
        if (object->recording && object->allocator) --object->allocator->recording;
        list_clear_commands(object);
        allocator_internal_release(object->allocator);
        d3d12_gl_device_unlock(object->device);
        ID3D12Device9_Release(&object->device->ID3D12Device_iface);
        d3d12_gl_private_destroy(This);
        free(object);
    }
    return count;
}

static HRESULT STDMETHODCALLTYPE list_GetPrivateData(ID3D12GraphicsCommandList *This,
        REFGUID guid,
        UINT *data_size,
        void *data)
{
    return d3d12_gl_private_get(This, guid, data_size, data);
}

static HRESULT STDMETHODCALLTYPE list_SetPrivateData(ID3D12GraphicsCommandList *This,
        REFGUID guid,
        UINT data_size,
        const void *data)
{
    return d3d12_gl_private_set(This, guid, data_size, data);
}

static HRESULT STDMETHODCALLTYPE list_SetPrivateDataInterface(ID3D12GraphicsCommandList *This,
        REFGUID guid,
        const IUnknown *data)
{
    return d3d12_gl_private_set_interface(This, guid, data);
}

static HRESULT STDMETHODCALLTYPE list_SetName(ID3D12GraphicsCommandList *This,
        const WCHAR *name)
{
    return d3d12_gl_private_set_name(This, name);
}

static HRESULT STDMETHODCALLTYPE list_GetDevice(ID3D12GraphicsCommandList *This,
        REFIID riid,
        void **device)
{
    struct gl_list *object = (struct gl_list *)This;
    return ID3D12Device9_QueryInterface(&object->device->ID3D12Device_iface, riid, device);
}

static D3D12_COMMAND_LIST_TYPE STDMETHODCALLTYPE list_GetType(ID3D12GraphicsCommandList *This)
{
    return ((struct gl_list *)This)->type;
}

static HRESULT STDMETHODCALLTYPE list_Close(ID3D12GraphicsCommandList *This)
{
    struct gl_list *object = (struct gl_list *)This;
    d3d12_gl_device_lock(object->device);
    if (!object->recording) list_set_error(object, E_FAIL, __func__, __LINE__);
    else if (object->render_pass) list_set_error(object, E_FAIL, __func__, __LINE__);
    else
    {
        object->recording = FALSE;
        --object->allocator->recording;
    }
    d3d12_gl_device_unlock(object->device);
    return object->error;
}

/* A list may be reset as soon as it is submitted. Submissions a queue still holds back keep the commands
 * they were given: those move to a copy of the list that the held submissions run instead. */
static void list_detach_held(struct gl_list *list)
{
    struct d3d12_gl_device *device = list->device;
    struct gl_queue_op *op;
    struct gl_queue *queue;
    struct gl_list *copy;
    UINT i;

    if (!(copy = malloc(sizeof(*copy))))
    {
        list_set_error(list, E_OUTOFMEMORY, __func__, __LINE__);
        return;
    }
    *copy = *list;
    copy->refcount = 0;
    if (!copy->commands) copy->tail = &copy->commands;
    allocator_internal_addref(copy->allocator);
    ID3D12Device9_AddRef(&device->ID3D12Device_iface);
    for (queue = device->queues; queue; queue = queue->next)
    {
        for (op = queue->ops; op; op = op->next)
        {
            for (i = 0; i < op->list_count; ++i)
            {
                if (op->lists[i] != (ID3D12CommandList *)&list->iface) continue;
                op->lists[i] = (ID3D12CommandList *)&copy->iface;
                InterlockedIncrement(&copy->refcount);
                InterlockedDecrement(&list->refcount);
            }
        }
    }
    list->commands = NULL;
    list->tail = &list->commands;
    list->held = 0;
}

static HRESULT STDMETHODCALLTYPE list_Reset(ID3D12GraphicsCommandList *This,
        ID3D12CommandAllocator *allocator,
        ID3D12PipelineState *initial_state)
{
    struct gl_list *object = (struct gl_list *)This;
    struct gl_allocator *next = (struct gl_allocator *)allocator;
    struct gl_command *initial = NULL;
    HRESULT hr = S_OK;
    d3d12_gl_device_lock(object->device);
    if (object->held && !object->recording && SUCCEEDED(object->error)) list_detach_held(object);
    if (FAILED(object->error)) hr = object->error;
    else if (object->recording) hr = E_FAIL;
    else if (!allocator || allocator->lpVtbl != &allocator_vtbl
            || next->device != object->device) hr = E_INVALIDARG;
    else if (next->recording) hr = E_INVALIDARG;
    else
    {
        if (initial_state)
        {
            hr = d3d12_gl_pipeline_validate(object->device, initial_state);
            if (FAILED(hr)) goto done;
            if (!(initial = calloc(1, sizeof(*initial)))) { hr = E_OUTOFMEMORY; goto done; }
            initial->type = GL_COMMAND_PIPELINE;
            initial->u.pipeline = initial_state;
            ID3D12PipelineState_AddRef(initial_state);
        }
        if (next->type != object->type) { hr = E_INVALIDARG; goto done; }
        list_clear_commands(object);
        allocator_internal_addref(next);
        allocator_internal_release(object->allocator);
        object->allocator = next;
        object->generation = next->generation;
        ++next->recording;
        object->recording = TRUE;
        if (initial)
        {
            list_append_command(object, initial);
            object->record_pipeline = initial_state;
        }
    }
done:
    d3d12_gl_device_unlock(object->device);
    return hr;
}

static void STDMETHODCALLTYPE list_ClearState(ID3D12GraphicsCommandList *This,
        ID3D12PipelineState *pipeline_state)
{
    struct gl_list *object = (struct gl_list *)This;
    struct gl_command *command;
    if (pipeline_state && FAILED(d3d12_gl_pipeline_validate(object->device, pipeline_state)))
    { list_set_error(object, E_INVALIDARG, __func__, __LINE__); return; }
    if (!(command = list_new_command(object, GL_COMMAND_CLEAR_STATE))) return;
    if ((command->u.pipeline = pipeline_state)) ID3D12PipelineState_AddRef(pipeline_state);
    object->record_pipeline = pipeline_state;
    object->record_root = object->record_compute_root = NULL;
    list_mark_general(object, "state clear");
    list_append_command(object, command);
}

static void STDMETHODCALLTYPE list_DrawInstanced(ID3D12GraphicsCommandList *This,
        UINT vertex_count_per_instance, UINT instance_count, UINT start_vertex_location, UINT start_instance_location)
{
    struct gl_list *object = (struct gl_list *)This;
    struct gl_command *command;
    HRESULT hr;
    if (!(command = list_new_command(object, GL_COMMAND_DRAW))) return;
    command->u.draw.vertices = vertex_count_per_instance;
    command->u.draw.instances = instance_count;
    command->u.draw.start_vertex = start_vertex_location;
    command->u.draw.start_instance = start_instance_location;
    if (!object->general && FAILED(hr = list_draw_validate(object, command)))
    {
        /* A draw without a pipeline draws nothing; one with a tailored-only pipeline must pass its checks. */
        if (object->record_pipeline && !d3d12_gl_pipeline_general(object->record_pipeline))
        { free(command); list_set_error(object, hr, __func__, __LINE__); return; }
        list_mark_general(object, "draw");
    }
    list_append_command(object, command);
}

static void STDMETHODCALLTYPE list_DrawIndexedInstanced(ID3D12GraphicsCommandList *This,
        UINT index_count_per_instance, UINT instance_count, UINT start_vertex_location,
        INT base_vertex_location, UINT start_instance_location)
{
    struct gl_list *object = (struct gl_list *)This;
    struct gl_command *command;
    HRESULT hr;
    if (!(command = list_new_command(object, GL_COMMAND_DRAW))) return;
    command->u.draw.indexed = TRUE;
    command->u.draw.vertices = index_count_per_instance;
    command->u.draw.instances = instance_count;
    command->u.draw.start_vertex = start_vertex_location;
    command->u.draw.base_vertex = base_vertex_location;
    command->u.draw.start_instance = start_instance_location;
    if (!object->general && FAILED(hr = list_draw_validate(object, command)))
    {
        /* A draw without a pipeline draws nothing; one with a tailored-only pipeline must pass its checks. */
        if (object->record_pipeline && !d3d12_gl_pipeline_general(object->record_pipeline))
        { free(command); list_set_error(object, hr, __func__, __LINE__); return; }
        list_mark_general(object, "draw");
    }
    list_append_command(object, command);
}

static void STDMETHODCALLTYPE list_Dispatch(ID3D12GraphicsCommandList *This,
        UINT x,
        UINT u,
        UINT z)
{
    struct gl_list *object = (struct gl_list *)This;
    struct gl_command *command;
    HRESULT hr;
    if (!(command = list_new_command(object, GL_COMMAND_DISPATCH))) return;
    if (x > D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION
            || u > D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION
            || z > D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION)
        hr = E_INVALIDARG;
    else if (object->general || FAILED(d3d12_gl_validate_dispatch(object->device, object->record_pipeline,
            object->record_compute_root, object->record_uav)))
    {
        hr = !object->record_pipeline || d3d12_gl_pipeline_general(object->record_pipeline) ? S_OK : E_INVALIDARG;
        if (SUCCEEDED(hr)) list_mark_general(object, "dispatch");
    }
    else hr = S_OK;
    if (FAILED(hr)) { free(command); list_set_error(object, hr, __func__, __LINE__); return; }
    command->u.dispatch.x = x;
    command->u.dispatch.y = u;
    command->u.dispatch.z = z;
    list_append_command(object, command);
}

static void STDMETHODCALLTYPE list_CopyBufferRegion(ID3D12GraphicsCommandList *This,
        ID3D12Resource *dst_buffer,
        UINT64 dst_offset,
        ID3D12Resource *src_buffer,
        UINT64 src_offset,
        UINT64 byte_count)
{
    struct gl_list *object = (struct gl_list *)This;
    struct gl_command *command;
    HRESULT hr;
    if (!(command = list_new_command(object, GL_COMMAND_COPY_BUFFER))) return;
    hr = d3d12_gl_validate_copy_buffer(object->device, dst_buffer, dst_offset, src_buffer, src_offset, byte_count);
    if (FAILED(hr)) { free(command); list_set_error(object, hr, __func__, __LINE__); return; }
    d3d12_gl_resource_hold(dst_buffer);
    d3d12_gl_resource_hold(src_buffer);
    command->u.buffer_copy.dst = dst_buffer;
    command->u.buffer_copy.src = src_buffer;
    command->u.buffer_copy.dst_offset = dst_offset;
    command->u.buffer_copy.src_offset = src_offset;
    command->u.buffer_copy.size = byte_count;
    list_append_command(object, command);
}

static void STDMETHODCALLTYPE list_CopyTextureRegion(ID3D12GraphicsCommandList *This,
        const D3D12_TEXTURE_COPY_LOCATION *dst,
        UINT dst_x,
        UINT dst_y,
        UINT dst_z,
        const D3D12_TEXTURE_COPY_LOCATION *src,
        const D3D12_BOX *src_box)
{
    struct gl_list *object = (struct gl_list *)This;
    struct gl_command *command;
    HRESULT hr;
    if (!(command = list_new_command(object, GL_COMMAND_COPY_TEXTURE))) return;
    hr = d3d12_gl_validate_copy_texture(object->device, dst, dst_x, dst_y, dst_z, src, src_box);
    if (FAILED(hr)) { free(command); list_set_error(object, hr, __func__, __LINE__); return; }
    command->u.copy.dst = *dst;
    command->u.copy.src = *src;
    command->u.copy.x = dst_x;
    command->u.copy.y = dst_y;
    command->u.copy.z = dst_z;
    if ((command->u.copy.has_box = !!src_box)) command->u.copy.box = *src_box;
    d3d12_gl_resource_hold(dst->pResource);
    d3d12_gl_resource_hold(src->pResource);
    list_append_command(object, command);
}

static void STDMETHODCALLTYPE list_CopyResource(ID3D12GraphicsCommandList *This,
        ID3D12Resource *dst_resource,
        ID3D12Resource *src_resource)
{
    struct gl_list *object = (struct gl_list *)This;
    struct gl_command *command;
    HRESULT hr;
    if (!(command = list_new_command(object, GL_COMMAND_COPY_RESOURCE))) return;
    hr = d3d12_gl_copy_resource(object->device, dst_resource, src_resource, FALSE);
    if (FAILED(hr)) { free(command); list_set_error(object, hr, __func__, __LINE__); return; }
    d3d12_gl_resource_hold(dst_resource);
    d3d12_gl_resource_hold(src_resource);
    command->u.buffer_copy.dst = dst_resource;
    command->u.buffer_copy.src = src_resource;
    list_append_command(object, command);
}

static void STDMETHODCALLTYPE list_CopyTiles(ID3D12GraphicsCommandList *This,
        ID3D12Resource *tiled_resource,
        const D3D12_TILED_RESOURCE_COORDINATE *tile_region_start_coordinate,
        const D3D12_TILE_REGION_SIZE *tile_region_size,
        ID3D12Resource *buffer,
        UINT64 buffer_offset,
        D3D12_TILE_COPY_FLAGS flags)
{
    list_unsupported((struct gl_list *)This, "CopyTiles");
}

static void STDMETHODCALLTYPE list_ResolveSubresource(ID3D12GraphicsCommandList *This,
        ID3D12Resource *dst_resource,
        UINT dst_sub_resource,
        ID3D12Resource *src_resource,
        UINT src_sub_resource,
        DXGI_FORMAT format)
{
    struct gl_list *object = (struct gl_list *)This;
    struct gl_command *command;
    HRESULT hr;
    if (!(command = list_new_command(object, GL_COMMAND_RESOLVE))) return;
    if (FAILED(hr = d3d12_gl_resolve_subresource(object->device, dst_resource, dst_sub_resource,
            src_resource, src_sub_resource, format, FALSE)))
    {
        free(command);
        list_set_error(object, hr, __func__, __LINE__);
        return;
    }
    d3d12_gl_resource_hold(dst_resource);
    d3d12_gl_resource_hold(src_resource);
    command->u.resolve.dst = dst_resource;
    command->u.resolve.src = src_resource;
    command->u.resolve.dst_sub = dst_sub_resource;
    command->u.resolve.src_sub = src_sub_resource;
    command->u.resolve.format = format;
    list_append_command(object, command);
}

static void STDMETHODCALLTYPE list_IASetPrimitiveTopology(ID3D12GraphicsCommandList *This,
        D3D12_PRIMITIVE_TOPOLOGY primitive_topology)
{
    struct gl_list *object = (struct gl_list *)This;
    struct gl_command *command;
    if (!(command = list_new_command(object, GL_COMMAND_TOPOLOGY))) return;
    if (primitive_topology != D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST
            && primitive_topology != D3D_PRIMITIVE_TOPOLOGY_LINELIST
            && primitive_topology != D3D_PRIMITIVE_TOPOLOGY_POINTLIST)
        list_mark_general(object, "primitive topology");
    command->u.topology = object->record_topology = primitive_topology;
    list_append_command(object, command);
}

static void STDMETHODCALLTYPE list_RSSetViewports(ID3D12GraphicsCommandList *This,
        UINT viewport_count,
        const D3D12_VIEWPORT *viewports)
{
    struct gl_list *object = (struct gl_list *)This;
    struct gl_command *command;
    UINT i;
    if (viewport_count > D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE || (viewport_count && !viewports))
    { list_set_error(object, E_INVALIDARG, __func__, __LINE__); return; }
    if (viewport_count != 1)
    {
        for (i = 0; i < viewport_count; ++i)
            if (!(viewports[i].Width >= 0.0f && viewports[i].Height >= 0.0f
                    && viewports[i].MinDepth >= 0.0f && viewports[i].MinDepth <= 1.0f
                    && viewports[i].MaxDepth >= 0.0f && viewports[i].MaxDepth <= 1.0f))
            { list_set_error(object, E_INVALIDARG, __func__, __LINE__); return; }
        if (!(command = list_new_command(object, GL_COMMAND_VIEWPORTS))) return;
        if (viewport_count && !(command->u.viewports.viewports = calloc(viewport_count, sizeof(D3D12_VIEWPORT))))
        { free(command); list_set_error(object, E_OUTOFMEMORY, __func__, __LINE__); return; }
        command->u.viewports.count = viewport_count;
        for (i = 0; i < viewport_count; ++i)
            memcpy(&command->u.viewports.viewports[i], &viewports[i], sizeof(D3D12_VIEWPORT));
        object->record_viewport = !!viewport_count;
        list_mark_general(object, "viewport count");
        list_append_command(object, command);
        return;
    }
    if (!viewports || !(viewports->Width >= 0.0f && viewports->Width <= D3D12_VIEWPORT_BOUNDS_MAX)
            || !(viewports->Height >= 0.0f && viewports->Height <= D3D12_VIEWPORT_BOUNDS_MAX)
            || !(viewports->TopLeftX >= D3D12_VIEWPORT_BOUNDS_MIN && viewports->TopLeftX <= D3D12_VIEWPORT_BOUNDS_MAX)
            || !(viewports->TopLeftY >= D3D12_VIEWPORT_BOUNDS_MIN && viewports->TopLeftY <= D3D12_VIEWPORT_BOUNDS_MAX)
            || !(viewports->MinDepth >= 0.0f && viewports->MinDepth <= 1.0f)
            || !(viewports->MaxDepth >= 0.0f && viewports->MaxDepth <= 1.0f))
    { list_set_error(object, E_INVALIDARG, __func__, __LINE__); return; }
    if (!(command = list_new_command(object, GL_COMMAND_VIEWPORT))) return;
    command->u.viewport.TopLeftX = viewports->TopLeftX;
    command->u.viewport.TopLeftY = viewports->TopLeftY;
    command->u.viewport.Width = viewports->Width;
    command->u.viewport.Height = viewports->Height;
    command->u.viewport.MinDepth = viewports->MinDepth;
    command->u.viewport.MaxDepth = viewports->MaxDepth;
    object->record_viewport = TRUE;
    list_append_command(object, command);
}

static void STDMETHODCALLTYPE list_RSSetScissorRects(ID3D12GraphicsCommandList *This,
        UINT rect_count,
        const D3D12_RECT *rects)
{
    struct gl_list *object = (struct gl_list *)This;
    struct gl_command *command;
    if (rect_count > D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE || (rect_count && !rects))
    { list_set_error(object, E_INVALIDARG, __func__, __LINE__); return; }
    if (rect_count != 1)
    {
        if (!(command = list_new_command(object, GL_COMMAND_SCISSORS))) return;
        if (rect_count && !(command->u.scissors.rects = calloc(rect_count, sizeof(RECT))))
        { free(command); list_set_error(object, E_OUTOFMEMORY, __func__, __LINE__); return; }
        command->u.scissors.count = rect_count;
        if (rect_count) memcpy(command->u.scissors.rects, rects, rect_count * sizeof(RECT));
        object->record_scissor = !!rect_count;
        list_mark_general(object, "scissor count");
        list_append_command(object, command);
        return;
    }
    if (!rects || rects->left > rects->right || rects->top > rects->bottom)
    { list_set_error(object, E_INVALIDARG, __func__, __LINE__); return; }
    if (!(command = list_new_command(object, GL_COMMAND_SCISSOR))) return;
    command->u.scissor = *rects;
    object->record_scissor = TRUE;
    list_append_command(object, command);
}

static void STDMETHODCALLTYPE list_OMSetBlendFactor(ID3D12GraphicsCommandList *This,
        const FLOAT blend_factor[4])
{
    struct gl_list *object = (struct gl_list *)This;
    struct gl_command *command;
    if (!(command = list_new_command(object, GL_COMMAND_BLEND_FACTOR))) return;
    if (blend_factor) memcpy(command->u.blend_factor, blend_factor, sizeof(command->u.blend_factor));
    else command->u.blend_factor[0] = command->u.blend_factor[1] = command->u.blend_factor[2]
            = command->u.blend_factor[3] = 1.0f;
    list_mark_general(object, "blend factor");
    list_append_command(object, command);
}

static void STDMETHODCALLTYPE list_OMSetStencilRef(ID3D12GraphicsCommandList *This,
        UINT stencil_ref)
{
    struct gl_list *object = (struct gl_list *)This;
    struct gl_command *command;
    if (!(command = list_new_command(object, GL_COMMAND_STENCIL_REF))) return;
    command->u.stencil_ref = object->record_stencil_ref = stencil_ref;
    list_append_command(object, command);
}

static void STDMETHODCALLTYPE list_SetPipelineState(ID3D12GraphicsCommandList *This,
        ID3D12PipelineState *pipeline_state)
{
    struct gl_list *object = (struct gl_list *)This;
    struct gl_command *command;
    HRESULT hr;
    if (!(command = list_new_command(object, GL_COMMAND_PIPELINE))) return;
    hr = d3d12_gl_pipeline_validate(object->device, pipeline_state);
    if (FAILED(hr)) { free(command); list_set_error(object, hr, __func__, __LINE__); return; }
    ID3D12PipelineState_AddRef(pipeline_state);
    command->u.pipeline = object->record_pipeline = pipeline_state;
    if (!d3d12_gl_pipeline_tailored(pipeline_state)) list_mark_general(object, "general pipeline");
    list_append_command(object, command);
}

static void STDMETHODCALLTYPE list_ResourceBarrier(ID3D12GraphicsCommandList *This,
        UINT barrier_count,
        const D3D12_RESOURCE_BARRIER *barriers)
{
    struct gl_list *object = (struct gl_list *)This;
    struct gl_command *command;
    HRESULT hr;
    UINT i;
    if (barrier_count && !barriers) { list_set_error(object, E_INVALIDARG, __func__, __LINE__); return; }
    for (i = 0; i < barrier_count; ++i)
    {
        if (barriers[i].Flags) { list_set_error(object, E_NOTIMPL, __func__, __LINE__); return; }
        if (barriers[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION)
        {
            if (!(command = list_new_command(object, GL_COMMAND_TRANSITION))) return;
            hr = d3d12_gl_transition_resource(object->device, &barriers[i].Transition, FALSE);
            if (FAILED(hr)) { free(command); list_set_error(object, hr, __func__, __LINE__); return; }
            command->u.transition = barriers[i].Transition;
            d3d12_gl_resource_hold(command->u.transition.pResource);
        }
        else if (barriers[i].Type == D3D12_RESOURCE_BARRIER_TYPE_UAV)
        {
            if (!(command = list_new_command(object, GL_COMMAND_UAV_BARRIER))) return;
            hr = d3d12_gl_uav_barrier(object->device, barriers[i].UAV.pResource, FALSE);
            if (FAILED(hr)) { free(command); list_set_error(object, hr, __func__, __LINE__); return; }
            command->u.barrier_resource = barriers[i].UAV.pResource;
            if (command->u.barrier_resource) d3d12_gl_resource_hold(command->u.barrier_resource);
        }
        else if (barriers[i].Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING)
        {
            if (!(command = list_new_command(object, GL_COMMAND_ALIASING_BARRIER))) return;
            hr = d3d12_gl_aliasing_barrier(object->device, barriers[i].Aliasing.pResourceBefore,
                    barriers[i].Aliasing.pResourceAfter, FALSE);
            if (FAILED(hr)) { free(command); list_set_error(object, hr, __func__, __LINE__); return; }
            command->u.aliasing = barriers[i].Aliasing;
            if (command->u.aliasing.pResourceBefore) d3d12_gl_resource_hold(command->u.aliasing.pResourceBefore);
            if (command->u.aliasing.pResourceAfter) d3d12_gl_resource_hold(command->u.aliasing.pResourceAfter);
        }
        else { list_set_error(object, E_NOTIMPL, __func__, __LINE__); return; }
        list_append_command(object, command);
    }
}

static void STDMETHODCALLTYPE list_ExecuteBundle(ID3D12GraphicsCommandList *This,
        ID3D12GraphicsCommandList *command_list)
{
    struct gl_list *object = (struct gl_list *)This, *bundle = (struct gl_list *)command_list;
    struct gl_command *command;
    if (!command_list || command_list->lpVtbl != &list_vtbl.list || bundle->type != D3D12_COMMAND_LIST_TYPE_BUNDLE
            || object->type != D3D12_COMMAND_LIST_TYPE_DIRECT)
    { list_set_error(object, E_INVALIDARG, __func__, __LINE__); return; }
    if (!(command = list_new_command(object, GL_COMMAND_BUNDLE))) return;
    command->u.bundle = command_list;
    ID3D12GraphicsCommandList_AddRef(command_list);
    list_mark_general(object, "bundle");
    list_append_command(object, command);
}

static void STDMETHODCALLTYPE list_SetDescriptorHeaps(ID3D12GraphicsCommandList *This,
        UINT heap_count,
        ID3D12DescriptorHeap *const *heaps)
{
    struct gl_list *object = (struct gl_list *)This;
    struct gl_command *command;
    ID3D12DescriptorHeap *selected[2] = {NULL, NULL};
    HRESULT hr;
    UINT i, slot;
    if (heap_count > 2 || (heap_count && !heaps)) { list_set_error(object, E_INVALIDARG, __func__, __LINE__); return; }
    if (!(command = list_new_command(object, GL_COMMAND_DESCRIPTOR_HEAPS))) return;
    for (i = 0; i < heap_count; ++i)
    {
        hr = d3d12_gl_descriptor_heap_validate(object->device, heaps[i], D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        slot = 0;
        if (FAILED(hr))
        {
            hr = d3d12_gl_descriptor_heap_validate(object->device, heaps[i], D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
            slot = 1;
        }
        if (FAILED(hr) || selected[slot])
        { free(command); list_set_error(object, E_INVALIDARG, __func__, __LINE__); return; }
        selected[slot] = heaps[i];
    }
    for (i = 0; i < 2; ++i)
    {
        command->u.heaps[i] = selected[i];
        if (selected[i]) ID3D12DescriptorHeap_AddRef(selected[i]);
    }
    graphics_set_heaps(&object->record_bindings, selected);
    graphics_set_heaps(&object->record_compute_bindings, selected);
    list_append_command(object, command);
}

static void STDMETHODCALLTYPE list_SetComputeRootSignature(ID3D12GraphicsCommandList *This,
        ID3D12RootSignature *root_signature)
{
    struct gl_list *object = (struct gl_list *)This;
    struct gl_command *command;
    HRESULT hr;
    if (!(command = list_new_command(object, GL_COMMAND_COMPUTE_ROOT))) return;
    /* A root can be set before (or without) a dispatch using it. Validate
     * the supported shader bindings when a compute pipeline is dispatched. */
    hr = d3d12_gl_root_validate(object->device, root_signature);
    if (FAILED(hr)) { free(command); list_set_error(object, hr, __func__, __LINE__); return; }
    ID3D12RootSignature_AddRef(root_signature);
    if (object->record_compute_root != root_signature)
    {
        object->record_uav = NULL;
        memset(object->record_compute_bindings.set, 0, sizeof(object->record_compute_bindings.set));
    }
    command->u.root = object->record_compute_root = root_signature;
    if (!d3d12_gl_root_tailored(root_signature)) list_mark_general(object, "general root signature");
    list_append_command(object, command);
}

static void STDMETHODCALLTYPE list_SetGraphicsRootSignature(ID3D12GraphicsCommandList *This,
        ID3D12RootSignature *root_signature)
{
    struct gl_list *object = (struct gl_list *)This;
    struct gl_command *command;
    HRESULT hr;
    if (!(command = list_new_command(object, GL_COMMAND_ROOT))) return;
    hr = d3d12_gl_root_validate(object->device, root_signature);
    if (FAILED(hr)) { free(command); list_set_error(object, hr, __func__, __LINE__); return; }
    ID3D12RootSignature_AddRef(root_signature);
    /* Root arguments stay set when the root signature changes. */
    command->u.root = object->record_root = root_signature;
    if (!d3d12_gl_root_tailored(root_signature)) list_mark_general(object, "general root signature");
    list_append_command(object, command);
}

static void list_set_root_descriptor_table(struct gl_list *object, UINT root_parameter_index,
        D3D12_GPU_DESCRIPTOR_HANDLE base_descriptor, BOOL compute)
{
    struct gl_graphics_bindings *bindings = compute ? &object->record_compute_bindings : &object->record_bindings;
    struct gl_command *command;
    D3D12_DESCRIPTOR_HEAP_TYPE type;
    ID3D12DescriptorHeap *heap;
    HRESULT hr;
    if (!d3d12_gl_root_tailored(compute ? object->record_compute_root : object->record_root))
    {
        list_general_table(object, compute, root_parameter_index, base_descriptor);
        return;
    }
    if (!(command = list_new_command(object, compute ? GL_COMMAND_COMPUTE_TABLE : GL_COMMAND_GRAPHICS_TABLE))) return;
    hr = d3d12_gl_graphics_table_validate(object->device,
            compute ? object->record_compute_root : object->record_root, root_parameter_index, &type);
    if (SUCCEEDED(hr))
    {
        heap = bindings->heaps[type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER ? 1 : 0];
        hr = d3d12_gl_descriptor_handle_validate(object->device, heap, type, base_descriptor);
    }
    if (FAILED(hr))
    {
        free(command);
        list_general_table(object, compute, root_parameter_index, base_descriptor);
        return;
    }
    ID3D12DescriptorHeap_AddRef(heap);
    command->u.table.heap = heap;
    command->u.table.parameter = root_parameter_index;
    command->u.table.heap_slot = type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER ? 1 : 0;
    command->u.table.handle = base_descriptor;
    bindings->handles[root_parameter_index] = base_descriptor;
    bindings->set[root_parameter_index] = TRUE;
    list_append_command(object, command);
}

static void STDMETHODCALLTYPE list_SetComputeRootDescriptorTable(ID3D12GraphicsCommandList *This,
        UINT root_parameter_index, D3D12_GPU_DESCRIPTOR_HANDLE base_descriptor)
{
    list_set_root_descriptor_table((struct gl_list *)This, root_parameter_index, base_descriptor, TRUE);
}

static void STDMETHODCALLTYPE list_SetGraphicsRootDescriptorTable(ID3D12GraphicsCommandList *This,
        UINT root_parameter_index, D3D12_GPU_DESCRIPTOR_HANDLE base_descriptor)
{
    list_set_root_descriptor_table((struct gl_list *)This, root_parameter_index, base_descriptor, FALSE);
}

static void STDMETHODCALLTYPE list_SetComputeRoot32BitConstant(ID3D12GraphicsCommandList *This,
        UINT root_parameter_index,
        UINT data,
        UINT dst_offset)
{
    list_general_constants((struct gl_list *)This, TRUE, root_parameter_index, dst_offset, 1, &data);
}

static void STDMETHODCALLTYPE list_SetGraphicsRoot32BitConstant(ID3D12GraphicsCommandList *This,
        UINT root_parameter_index,
        UINT data,
        UINT dst_offset)
{
    ID3D12GraphicsCommandList_SetGraphicsRoot32BitConstants(This, root_parameter_index, 1, &data, dst_offset);
}

static void STDMETHODCALLTYPE list_SetComputeRoot32BitConstants(ID3D12GraphicsCommandList *This,
        UINT root_parameter_index,
        UINT constant_count,
        const void *data,
        UINT dst_offset)
{
    list_general_constants((struct gl_list *)This, TRUE, root_parameter_index, dst_offset, constant_count, data);
}

static void STDMETHODCALLTYPE list_SetGraphicsRoot32BitConstants(ID3D12GraphicsCommandList *This,
        UINT root_parameter_index,
        UINT constant_count,
        const void *data,
        UINT dst_offset)
{
    struct gl_list *object = (struct gl_list *)This;
    struct gl_command *command;
    HRESULT hr;
    hr = d3d12_gl_root_tailored(object->record_root) ? d3d12_gl_root_constants_validate(object->device,
            object->record_root, root_parameter_index, dst_offset, constant_count) : E_NOTIMPL;
    if (FAILED(hr) || (constant_count && !data))
    {
        list_general_constants(object, FALSE, root_parameter_index, dst_offset, constant_count, data);
        return;
    }
    if (!(command = list_new_command(object, GL_COMMAND_GRAPHICS_CONSTANTS))) return;
    command->u.constants.parameter = root_parameter_index;
    command->u.constants.offset = dst_offset;
    command->u.constants.count = constant_count;
    if (constant_count)
    {
        if (!(command->u.constants.values = malloc(constant_count * sizeof(UINT))))
        { free(command); list_set_error(object, E_OUTOFMEMORY, __func__, __LINE__); return; }
        memcpy(command->u.constants.values, data, constant_count * sizeof(UINT));
    }
    graphics_apply_constants(object->record_arguments, command);
    list_append_command(object, command);
}

static void STDMETHODCALLTYPE list_SetComputeRootConstantBufferView(ID3D12GraphicsCommandList *This,
        UINT root_parameter_index,
        D3D12_GPU_VIRTUAL_ADDRESS address)
{
    list_general_address((struct gl_list *)This, TRUE, root_parameter_index, D3D12_ROOT_PARAMETER_TYPE_CBV, address);
}

static void STDMETHODCALLTYPE list_SetGraphicsRootConstantBufferView(ID3D12GraphicsCommandList *This,
        UINT root_parameter_index,
        D3D12_GPU_VIRTUAL_ADDRESS address)
{
    struct gl_list *object = (struct gl_list *)This;
    struct gl_command *command;
    HRESULT hr;
    if (!d3d12_gl_root_tailored(object->record_root)
            || FAILED(d3d12_gl_root_cbv_validate(object->device, object->record_root, root_parameter_index)))
    {
        list_general_address(object, FALSE, root_parameter_index, D3D12_ROOT_PARAMETER_TYPE_CBV, address);
        return;
    }
    if (!(command = list_new_command(object, GL_COMMAND_GRAPHICS_CBV))) return;
    hr = d3d12_gl_buffer_reference_acquire(object->device, address, &command->u.cbv.reference);
    if (FAILED(hr)) { free(command); list_set_error(object, hr, __func__, __LINE__); return; }
    command->u.cbv.parameter = root_parameter_index;
    command->u.cbv.address = address;
    object->record_arguments[root_parameter_index].cbv = command->u.cbv.reference;
    list_append_command(object, command);
}

static void STDMETHODCALLTYPE list_SetComputeRootShaderResourceView(ID3D12GraphicsCommandList *This,
        UINT root_parameter_index,
        D3D12_GPU_VIRTUAL_ADDRESS address)
{
    list_general_address((struct gl_list *)This, TRUE, root_parameter_index, D3D12_ROOT_PARAMETER_TYPE_SRV, address);
}

static void STDMETHODCALLTYPE list_SetGraphicsRootShaderResourceView(ID3D12GraphicsCommandList *This,
        UINT root_parameter_index,
        D3D12_GPU_VIRTUAL_ADDRESS address)
{
    list_general_address((struct gl_list *)This, FALSE, root_parameter_index, D3D12_ROOT_PARAMETER_TYPE_SRV, address);
}

static void STDMETHODCALLTYPE list_SetComputeRootUnorderedAccessView(ID3D12GraphicsCommandList *This,
        UINT root_parameter_index,
        D3D12_GPU_VIRTUAL_ADDRESS address)
{
    struct gl_list *object = (struct gl_list *)This;
    struct gl_command *command;
    HRESULT hr;
    if (!d3d12_gl_root_tailored(object->record_compute_root)
            || FAILED(d3d12_gl_compute_root_validate(object->device, object->record_compute_root, root_parameter_index)))
    {
        list_general_address(object, TRUE, root_parameter_index, D3D12_ROOT_PARAMETER_TYPE_UAV, address);
        return;
    }
    if (!(command = list_new_command(object, GL_COMMAND_COMPUTE_UAV))) return;
    command->u.compute_uav.address = address;
    hr = d3d12_gl_uav_acquire_with_reference(object->device, address,
            &command->u.compute_uav.view, &command->u.compute_uav.reference);
    if (FAILED(hr))
    {
        d3d12_gl_view_release(command->u.compute_uav.view);
        d3d12_gl_buffer_reference_release(&command->u.compute_uav.reference);
        free(command);
        list_set_error(object, hr, __func__, __LINE__);
        return;
    }
    object->record_uav = command->u.compute_uav.view;
    list_append_command(object, command);
}

static void STDMETHODCALLTYPE list_SetGraphicsRootUnorderedAccessView(ID3D12GraphicsCommandList *This,
        UINT root_parameter_index,
        D3D12_GPU_VIRTUAL_ADDRESS address)
{
    list_general_address((struct gl_list *)This, FALSE, root_parameter_index, D3D12_ROOT_PARAMETER_TYPE_UAV, address);
}

static void STDMETHODCALLTYPE list_IASetIndexBuffer(ID3D12GraphicsCommandList *This,
        const D3D12_INDEX_BUFFER_VIEW *view)
{
    struct gl_list *object = (struct gl_list *)This;
    struct gl_command *command;
    UINT alignment;
    HRESULT hr;
    if (!(command = list_new_command(object, GL_COMMAND_INDEX_BUFFER))) return;
    /* A view of address 0 unbinds the index buffer, as no view does. */
    if (view && view->BufferLocation)
    {
        if (view->Format != DXGI_FORMAT_R16_UINT && view->Format != DXGI_FORMAT_R32_UINT)
        { free(command); list_set_error(object, E_INVALIDARG, __func__, __LINE__); return; }
        alignment = view->Format == DXGI_FORMAT_R16_UINT ? 2 : 4;
        hr = d3d12_gl_buffer_reference_acquire_aligned(object->device, view->BufferLocation,
                alignment, &command->u.index_buffer.reference);
        if (FAILED(hr)) { free(command); list_set_error(object, hr, __func__, __LINE__); return; }
        if (!view->SizeInBytes || view->SizeInBytes % alignment || view->SizeInBytes > command->u.index_buffer.reference.size)
        {
            d3d12_gl_buffer_reference_release(&command->u.index_buffer.reference);
            free(command);
            list_set_error(object, E_INVALIDARG, __func__, __LINE__);
            return;
        }
        command->u.index_buffer.view = *view;
    }
    object->record_index_buffer = command->u.index_buffer;
    list_append_command(object, command);
}

static void STDMETHODCALLTYPE list_IASetVertexBuffers(ID3D12GraphicsCommandList *This,
        UINT start_slot,
        UINT view_count,
        const D3D12_VERTEX_BUFFER_VIEW *views)
{
    struct gl_list *object = (struct gl_list *)This;
    struct gl_command *command;
    struct gl_vertex_binding *binding;
    HRESULT hr = S_OK;
    UINT i;
    if (start_slot > 32 || view_count > 32 - start_slot) { list_set_error(object, E_INVALIDARG, __func__, __LINE__); return; }
    if (!(command = list_new_command(object, GL_COMMAND_VERTEX_BUFFERS))) return;
    command->u.vertex_buffers.start = start_slot;
    command->u.vertex_buffers.count = view_count;
    if (view_count && !(command->u.vertex_buffers.bindings = calloc(view_count, sizeof(*binding))))
    { free(command); list_set_error(object, E_OUTOFMEMORY, __func__, __LINE__); return; }
    for (i = 0; views && i < view_count; ++i)
    {
        binding = &command->u.vertex_buffers.bindings[i];
        if (!views[i].BufferLocation) continue;
        /* D3D12 checks no vertex buffer view: one that names no buffer binds nothing. */
        if (FAILED(d3d12_gl_buffer_reference_acquire_aligned(object->device, views[i].BufferLocation, 1, &binding->reference)))
        {
            WARN("Vertex buffer view %u names no buffer.\n", start_slot + i);
            continue;
        }
        binding->view = views[i];
        if (binding->view.SizeInBytes > binding->reference.size) binding->view.SizeInBytes = binding->reference.size;
        if (!binding->view.SizeInBytes || binding->view.StrideInBytes > 2048) list_mark_general(object, "vertex buffer view");
    }
    if (FAILED(hr))
    {
        for (i = 0; i < view_count; ++i)
            d3d12_gl_buffer_reference_release(&command->u.vertex_buffers.bindings[i].reference);
        free(command->u.vertex_buffers.bindings);
        free(command);
        list_set_error(object, hr, __func__, __LINE__);
        return;
    }
    for (i = 0; i < view_count; ++i)
        object->record_vertex_buffers[start_slot + i] = command->u.vertex_buffers.bindings[i];
    list_append_command(object, command);
}

static void STDMETHODCALLTYPE list_SOSetTargets(ID3D12GraphicsCommandList *This,
        UINT start_slot,
        UINT view_count,
        const D3D12_STREAM_OUTPUT_BUFFER_VIEW *views)
{
    struct gl_list *object = (struct gl_list *)This;
    struct gl_command *command;
    if (start_slot >= D3D12_SO_BUFFER_SLOT_COUNT || view_count > D3D12_SO_BUFFER_SLOT_COUNT - start_slot)
    { list_set_error(object, E_INVALIDARG, __func__, __LINE__); return; }
    if (!(command = list_new_command(object, GL_COMMAND_SO_TARGETS))) return;
    command->u.so_targets.start = start_slot;
    command->u.so_targets.count = view_count;
    if (view_count && !(command->u.so_targets.views = calloc(view_count, sizeof(*views))))
    { free(command); list_set_error(object, E_OUTOFMEMORY, __func__, __LINE__); return; }
    if (view_count && views) memcpy(command->u.so_targets.views, views, view_count * sizeof(*views));
    list_mark_general(object, "stream output");
    list_append_command(object, command);
}

static void STDMETHODCALLTYPE list_OMSetRenderTargets(ID3D12GraphicsCommandList *This,
        UINT render_target_descriptor_count,
        const D3D12_CPU_DESCRIPTOR_HANDLE *render_target_descriptors,
        BOOL single_descriptor_handle,
        const D3D12_CPU_DESCRIPTOR_HANDLE *depth_stencil_descriptor)
{
    struct gl_list *object = (struct gl_list *)This;
    struct gl_command *command;
    D3D12_CPU_DESCRIPTOR_HANDLE handle;
    HRESULT hr = S_OK;
    UINT i;
    if (render_target_descriptor_count > 8 || (render_target_descriptor_count && !render_target_descriptors))
    { list_set_error(object, E_INVALIDARG, __func__, __LINE__); return; }
    if (!(command = list_new_command(object, GL_COMMAND_RENDER_TARGET))) return;
    d3d12_gl_device_lock(object->device);
    for (i = 0; i < render_target_descriptor_count && SUCCEEDED(hr); ++i)
    {
        if (single_descriptor_handle)
            handle.ptr = render_target_descriptors[0].ptr + (SIZE_T)i * d3d12_gl_descriptor_size(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        else handle = render_target_descriptors[i];
        /* A descriptor that holds no view binds nothing; D3D12 doesn't check them. */
        if (FAILED(hr = d3d12_gl_rtv_acquire(object->device, handle, &command->u.render_targets.rtv[i])))
        {
            WARN("Render-target descriptor %#Ix holds no view.\n", handle.ptr);
            command->u.render_targets.rtv[i] = NULL;
            hr = S_OK;
        }
        command->u.render_targets.count = i + 1;
    }
    d3d12_gl_device_unlock(object->device);
    if (SUCCEEDED(hr) && depth_stencil_descriptor
            && FAILED(d3d12_gl_dsv_acquire(object->device, *depth_stencil_descriptor, &command->u.render_targets.dsv)))
    {
        WARN("Depth-stencil descriptor %#Ix holds no view.\n", depth_stencil_descriptor->ptr);
        command->u.render_targets.dsv = NULL;
    }
    if (FAILED(hr))
    {
        for (i = 0; i < command->u.render_targets.count; ++i)
            d3d12_gl_view_release(command->u.render_targets.rtv[i]);
        free(command);
        list_set_error(object, hr, __func__, __LINE__);
        return;
    }
    object->record_target = !!render_target_descriptor_count;
    object->record_dsv = command->u.render_targets.dsv;
    list_append_command(object, command);
}

/* The rectangles of a clear, for its command. */
static HRESULT list_copy_rects(struct gl_list *list, UINT count, const D3D12_RECT *rects, RECT **out)
{
    if (!count) return S_OK;
    if (!(*out = calloc(count, sizeof(**out)))) return E_OUTOFMEMORY;
    memcpy(*out, rects, count * sizeof(**out));
    list_mark_general(list, "clear rectangles");
    return S_OK;
}

static void STDMETHODCALLTYPE list_ClearDepthStencilView(ID3D12GraphicsCommandList *This,
        D3D12_CPU_DESCRIPTOR_HANDLE dsv,
        D3D12_CLEAR_FLAGS flags,
        FLOAT depth,
        UINT8 stencil,
        UINT rect_count,
        const D3D12_RECT *rects)
{
    struct gl_list *object = (struct gl_list *)This;
    struct gl_command *command;
    DXGI_FORMAT format;
    HRESULT hr;
    if (rect_count && !rects) { list_set_error(object, E_INVALIDARG, __func__, __LINE__); return; }
    if (!flags || (flags & ~(D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL)))
    { list_set_error(object, E_INVALIDARG, __func__, __LINE__); return; }
    if (!(command = list_new_command(object, GL_COMMAND_CLEAR_DSV))) return;
    hr = d3d12_gl_dsv_acquire(object->device, dsv, &command->u.clear_depth.view);
    if (FAILED(hr)) { free(command); list_set_error(object, hr, __func__, __LINE__); return; }
    /* Clears of a valid null DSV discard writes, without touching any bound view. */
    if (!command->u.clear_depth.view) { free(command); return; }
    format = command->u.clear_depth.view->desc.dsv.Format;
    /* A view without stencil clears its depth and ignores the stencil part. */
    if (format != DXGI_FORMAT_D24_UNORM_S8_UINT && format != DXGI_FORMAT_D32_FLOAT_S8X24_UINT)
        flags &= ~D3D12_CLEAR_FLAG_STENCIL;
    if (!flags)
    {
        d3d12_gl_view_release(command->u.clear_depth.view);
        free(command);
        return;
    }
    command->u.clear_depth.flags = flags;
    command->u.clear_depth.depth = depth;
    command->u.clear_depth.stencil = stencil;
    if (FAILED(hr = list_copy_rects(object, rect_count, rects, &command->u.clear_depth.rects)))
    {
        d3d12_gl_view_release(command->u.clear_depth.view);
        free(command);
        list_set_error(object, hr, __func__, __LINE__);
        return;
    }
    command->u.clear_depth.rect_count = rect_count;
    list_append_command(object, command);
}

static void STDMETHODCALLTYPE list_ClearRenderTargetView(ID3D12GraphicsCommandList *This,
        D3D12_CPU_DESCRIPTOR_HANDLE rtv,
        const FLOAT color[4],
        UINT rect_count,
        const D3D12_RECT *rects)
{
    struct gl_list *object = (struct gl_list *)This;
    struct gl_command *command;
    HRESULT hr;
    if (!color || (rect_count && !rects)) { list_set_error(object, E_INVALIDARG, __func__, __LINE__); return; }
    if (!(command = list_new_command(object, GL_COMMAND_CLEAR_RTV))) return;
    hr = d3d12_gl_rtv_acquire(object->device, rtv, &command->u.clear.view);
    if (SUCCEEDED(hr)) hr = list_copy_rects(object, rect_count, rects, &command->u.clear.rects);
    if (FAILED(hr))
    {
        d3d12_gl_view_release(command->u.clear.view);
        free(command);
        list_set_error(object, hr, __func__, __LINE__);
        return;
    }
    command->u.clear.rect_count = rect_count;
    memcpy(command->u.clear.color, color, sizeof(command->u.clear.color));
    list_append_command(object, command);
}

static void list_query(struct gl_list *object, enum gl_command_type type, ID3D12QueryHeap *heap,
        D3D12_QUERY_TYPE query_type, UINT index, UINT count, ID3D12Resource *buffer, UINT64 offset)
{
    struct gl_command *command;
    HRESULT hr;
    if (type == GL_COMMAND_QUERY_RESOLVE)
        hr = d3d12_gl_query_resolve_validate(object->device, heap, query_type, index, count, buffer, offset);
    else hr = d3d12_gl_query_validate(object->device, heap, query_type, index, 1, type == GL_COMMAND_QUERY_BEGIN);
    if (FAILED(hr)) { list_set_error(object, hr, __func__, __LINE__); return; }
    if (!(command = list_new_command(object, type))) return;
    command->u.query.heap = heap;
    ID3D12QueryHeap_AddRef(heap);
    command->u.query.type = query_type;
    command->u.query.index = index;
    command->u.query.count = count;
    if ((command->u.query.buffer = buffer)) d3d12_gl_resource_hold(buffer);
    command->u.query.offset = offset;
    list_mark_general(object, "queries");
    list_append_command(object, command);
}

static void list_clear_uav(struct gl_list *object, D3D12_GPU_DESCRIPTOR_HANDLE gpu_handle,
        ID3D12Resource *resource, const void *values, BOOL uint, UINT rect_count, const D3D12_RECT *rects)
{
    struct d3d12_gl_descriptor_value value = {0};
    struct gl_command *command;
    HRESULT hr;
    if (!values || (rect_count && !rects)) { list_set_error(object, E_INVALIDARG, __func__, __LINE__); return; }
    if (FAILED(hr = d3d12_gl_descriptor_read(object->device, gpu_handle, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, &value)))
    { list_set_error(object, hr, __func__, __LINE__); return; }
    if (value.type != D3D12_DESCRIPTOR_RANGE_TYPE_UAV || value.null || !value.object)
    {
        d3d12_gl_descriptor_value_cleanup(&value);
        list_set_error(object, E_INVALIDARG, __func__, __LINE__);
        return;
    }
    if (!(command = list_new_command(object, GL_COMMAND_CLEAR_UAV))) { d3d12_gl_descriptor_value_cleanup(&value); return; }
    command->u.clear_uav.view = (struct gl_view *)value.object;
    d3d12_gl_view_addref(command->u.clear_uav.view);
    d3d12_gl_descriptor_value_cleanup(&value);
    command->u.clear_uav.uint = uint;
    memcpy(command->u.clear_uav.values, values, sizeof(command->u.clear_uav.values));
    if (FAILED(hr = list_copy_rects(object, rect_count, rects, &command->u.clear_uav.rects)))
    {
        d3d12_gl_view_release(command->u.clear_uav.view);
        free(command);
        list_set_error(object, hr, __func__, __LINE__);
        return;
    }
    command->u.clear_uav.rect_count = rect_count;
    list_mark_general(object, "UAV clear");
    list_append_command(object, command);
}

static void STDMETHODCALLTYPE list_ClearUnorderedAccessViewUint(ID3D12GraphicsCommandList *This,
        D3D12_GPU_DESCRIPTOR_HANDLE gpu_handle,
        D3D12_CPU_DESCRIPTOR_HANDLE cpu_handle,
        ID3D12Resource *resource,
        const UINT values[4],
        UINT rect_count,
        const D3D12_RECT *rects)
{
    list_clear_uav((struct gl_list *)This, gpu_handle, resource, values, TRUE, rect_count, rects);
}

static void STDMETHODCALLTYPE list_ClearUnorderedAccessViewFloat(ID3D12GraphicsCommandList *This,
        D3D12_GPU_DESCRIPTOR_HANDLE gpu_handle,
        D3D12_CPU_DESCRIPTOR_HANDLE cpu_handle,
        ID3D12Resource *resource,
        const float values[4],
        UINT rect_count,
        const D3D12_RECT *rects)
{
    list_clear_uav((struct gl_list *)This, gpu_handle, resource, values, FALSE, rect_count, rects);
}

static void STDMETHODCALLTYPE list_DiscardResource(ID3D12GraphicsCommandList *This,
        ID3D12Resource *resource,
        const D3D12_DISCARD_REGION *region)
{
    struct gl_list *object = (struct gl_list *)This;
    /* Discarded contents are undefined, so keeping them is a valid discard. */
    if (!object->recording) list_set_error(object, E_FAIL, __func__, __LINE__);
}

static void STDMETHODCALLTYPE list_BeginQuery(ID3D12GraphicsCommandList *This,
        ID3D12QueryHeap *heap,
        D3D12_QUERY_TYPE type,
        UINT index)
{
    list_query((struct gl_list *)This, GL_COMMAND_QUERY_BEGIN, heap, type, index, 1, NULL, 0);
}

static void STDMETHODCALLTYPE list_EndQuery(ID3D12GraphicsCommandList *This,
        ID3D12QueryHeap *heap,
        D3D12_QUERY_TYPE type,
        UINT index)
{
    list_query((struct gl_list *)This, GL_COMMAND_QUERY_END, heap, type, index, 1, NULL, 0);
}

static void STDMETHODCALLTYPE list_ResolveQueryData(ID3D12GraphicsCommandList *This,
        ID3D12QueryHeap *heap,
        D3D12_QUERY_TYPE type,
        UINT start_index,
        UINT query_count,
        ID3D12Resource *dst_buffer,
        UINT64 aligned_dst_buffer_offset)
{
    list_query((struct gl_list *)This, GL_COMMAND_QUERY_RESOLVE, heap, type, start_index, query_count,
            dst_buffer, aligned_dst_buffer_offset);
}

static void STDMETHODCALLTYPE list_SetPredication(ID3D12GraphicsCommandList *This,
        ID3D12Resource *buffer,
        UINT64 aligned_buffer_offset,
        D3D12_PREDICATION_OP operation)
{
    struct gl_list *object = (struct gl_list *)This;
    struct gl_command *command;
    if (buffer && (aligned_buffer_offset % 8 || (operation != D3D12_PREDICATION_OP_EQUAL_ZERO
            && operation != D3D12_PREDICATION_OP_NOT_EQUAL_ZERO)))
    { list_set_error(object, E_INVALIDARG, __func__, __LINE__); return; }
    if (!(command = list_new_command(object, GL_COMMAND_PREDICATION))) return;
    if ((command->u.predication.buffer = buffer)) d3d12_gl_resource_hold(buffer);
    command->u.predication.offset = aligned_buffer_offset;
    command->u.predication.op = operation;
    list_mark_general(object, "predication");
    list_append_command(object, command);
}

static void STDMETHODCALLTYPE list_SetMarker(ID3D12GraphicsCommandList *This,
        UINT metadata,
        const void *data,
        UINT size)
{
    struct gl_list *object = (struct gl_list *)This;
    /* Optional diagnostic annotation; no GPU work. */
    if (!object->recording) list_set_error(object, E_FAIL, __func__, __LINE__);
    TRACE("SetMarker\n");
}

static void STDMETHODCALLTYPE list_BeginEvent(ID3D12GraphicsCommandList *This,
        UINT metadata,
        const void *data,
        UINT size)
{
    struct gl_list *object = (struct gl_list *)This;
    /* Optional diagnostic annotation; no GPU work. */
    if (!object->recording) list_set_error(object, E_FAIL, __func__, __LINE__);
    TRACE("BeginEvent\n");
}

static void STDMETHODCALLTYPE list_EndEvent(ID3D12GraphicsCommandList *This)
{
    struct gl_list *object = (struct gl_list *)This;
    /* Optional diagnostic annotation; no GPU work. */
    if (!object->recording) list_set_error(object, E_FAIL, __func__, __LINE__);
    TRACE("EndEvent\n");
}

static void STDMETHODCALLTYPE list_ExecuteIndirect(ID3D12GraphicsCommandList *This,
        ID3D12CommandSignature *command_signature,
        UINT max_command_count,
        ID3D12Resource *arg_buffer,
        UINT64 arg_buffer_offset,
        ID3D12Resource *count_buffer,
        UINT64 count_buffer_offset)
{
    struct gl_list *object = (struct gl_list *)This;
    struct gl_command *command;
    if (!d3d12_gl_command_signature_desc(command_signature) || !arg_buffer)
    { list_set_error(object, E_INVALIDARG, __func__, __LINE__); return; }
    if (!(command = list_new_command(object, GL_COMMAND_INDIRECT))) return;
    command->u.indirect.signature = command_signature;
    d3d12_gl_command_signature_internal_addref(command_signature);
    command->u.indirect.max_count = max_command_count;
    command->u.indirect.arguments = arg_buffer;
    d3d12_gl_resource_hold(arg_buffer);
    command->u.indirect.argument_offset = arg_buffer_offset;
    if ((command->u.indirect.count = count_buffer)) d3d12_gl_resource_hold(count_buffer);
    command->u.indirect.count_offset = count_buffer_offset;
    list_mark_general(object, "indirect execution");
    list_append_command(object, command);
}

static BOOL list_atomic_dependencies_valid(UINT count, ID3D12Resource *const *resources)
{
    UINT i;
    if (count > 31 || (count && !resources)) return FALSE;
    for (i = 0; i < count; ++i) if (!resources[i]) return FALSE;
    return TRUE;
}

static void list_atomic_copy(ID3D12GraphicsCommandList6 *iface, ID3D12Resource *dst, UINT64 dst_offset,
        ID3D12Resource *src, UINT64 src_offset, UINT dependent_count,
        ID3D12Resource *const *dependent_resources, UINT64 size)
{
    struct gl_list *list = (struct gl_list *)iface;
    if (!dst || !src || !list_atomic_dependencies_valid(dependent_count, dependent_resources))
    {
        list_set_error(list, E_INVALIDARG, __func__, __LINE__);
        return;
    }
    list_CopyBufferRegion((ID3D12GraphicsCommandList *)iface, dst, dst_offset, src, src_offset, size);
}

static void STDMETHODCALLTYPE list_AtomicCopyBufferUINT(ID3D12GraphicsCommandList6 *iface,
        ID3D12Resource *dst, UINT64 dst_offset, ID3D12Resource *src, UINT64 src_offset,
        UINT dependent_count, ID3D12Resource *const *dependent_resources,
        const D3D12_SUBRESOURCE_RANGE_UINT64 *dependent_ranges)
{
    list_atomic_copy(iface, dst, dst_offset, src, src_offset, dependent_count, dependent_resources, 4);
}

static void STDMETHODCALLTYPE list_AtomicCopyBufferUINT64(ID3D12GraphicsCommandList6 *iface,
        ID3D12Resource *dst, UINT64 dst_offset, ID3D12Resource *src, UINT64 src_offset,
        UINT dependent_count, ID3D12Resource *const *dependent_resources,
        const D3D12_SUBRESOURCE_RANGE_UINT64 *dependent_ranges)
{
    list_atomic_copy(iface, dst, dst_offset, src, src_offset, dependent_count, dependent_resources, 8);
}

static void STDMETHODCALLTYPE list_OMSetDepthBounds(ID3D12GraphicsCommandList6 *iface, FLOAT min, FLOAT max)
{
    struct gl_list *list = (struct gl_list *)iface;
    struct gl_command *command;

    if (!(command = list_new_command(list, GL_COMMAND_DEPTH_BOUNDS))) return;
    command->u.depth_bounds.min = min;
    command->u.depth_bounds.max = max;
    list_append_command(list, command);
}

static void STDMETHODCALLTYPE list_SetSamplePositions(ID3D12GraphicsCommandList6 *iface,
        UINT sample_count, UINT pixel_count, D3D12_SAMPLE_POSITION *positions)
{
    WARN("Programmable sample positions are not supported.\n");
}

/* Resolves of regions and of other modes than AVERAGE are commands of their own (d3d12_gl_resolve_region()).
 * DECOMPRESS of a resource into itself does nothing; into another of its sample count, it copies. */
static void STDMETHODCALLTYPE list_ResolveSubresourceRegion(ID3D12GraphicsCommandList6 *iface,
        ID3D12Resource *dst, UINT dst_subresource, UINT dst_x, UINT dst_y,
        ID3D12Resource *src, UINT src_subresource, D3D12_RECT *src_rect,
        DXGI_FORMAT format, D3D12_RESOLVE_MODE mode)
{
    struct gl_list *list = (struct gl_list *)iface;
    D3D12_RESOURCE_DESC src_desc, dst_desc;
    struct gl_command *command;
    HRESULT hr;

    if (!dst || !src)
    {
        list_set_error(list, E_INVALIDARG, __func__, __LINE__);
        return;
    }
    if (mode == D3D12_RESOLVE_MODE_DECOMPRESS)
    {
        D3D12_TEXTURE_COPY_LOCATION dst_location = {0}, src_location = {0};
        D3D12_BOX box;

        if (dst == src) return;
        src_desc = ID3D12Resource_GetDesc(src);
        dst_desc = ID3D12Resource_GetDesc(dst);
        if (src_desc.SampleDesc.Count != dst_desc.SampleDesc.Count)
        {
            list_set_error(list, E_INVALIDARG, __func__, __LINE__);
            return;
        }
        dst_location.pResource = dst;
        dst_location.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst_location.SubresourceIndex = dst_subresource;
        src_location.pResource = src;
        src_location.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src_location.SubresourceIndex = src_subresource;
        if (src_rect)
        {
            box.left = src_rect->left;
            box.top = src_rect->top;
            box.front = 0;
            box.right = src_rect->right;
            box.bottom = src_rect->bottom;
            box.back = 1;
        }
        list_CopyTextureRegion((ID3D12GraphicsCommandList *)iface, &dst_location, dst_x, dst_y, 0,
                &src_location, src_rect ? &box : NULL);
        return;
    }
    if (FAILED(hr = d3d12_gl_resolve_region(list->device, dst, dst_subresource, dst_x, dst_y, src, src_subresource,
            src_rect, format, mode, FALSE)))
    {
        WARN("Invalid resolve of %p/%u into %p/%u, format %u, mode %u.\n", src, src_subresource, dst,
                dst_subresource, format, mode);
        list_set_error(list, hr, __func__, __LINE__);
        return;
    }
    if (!(command = list_new_command(list, GL_COMMAND_RESOLVE))) return;
    d3d12_gl_resource_hold(dst);
    d3d12_gl_resource_hold(src);
    src_desc = ID3D12Resource_GetDesc(src);
    command->u.resolve.dst = dst;
    command->u.resolve.src = src;
    command->u.resolve.dst_sub = dst_subresource;
    command->u.resolve.src_sub = src_subresource;
    command->u.resolve.format = format;
    command->u.resolve.region = TRUE;
    command->u.resolve.dst_x = dst_x;
    command->u.resolve.dst_y = dst_y;
    if (src_rect) command->u.resolve.rect = *src_rect;
    else
    {
        command->u.resolve.rect.right = src_desc.Width;
        command->u.resolve.rect.bottom = src_desc.Height;
    }
    command->u.resolve.mode = mode;
    list_append_command(list, command);
}

static void STDMETHODCALLTYPE list_SetViewInstanceMask(ID3D12GraphicsCommandList6 *iface, UINT mask)
{
    if (mask) WARN("View instancing is not supported.\n");
}

static void STDMETHODCALLTYPE list_WriteBufferImmediate(ID3D12GraphicsCommandList6 *iface, UINT count,
        const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER *parameters, const D3D12_WRITEBUFFERIMMEDIATE_MODE *modes)
{
    struct gl_list *list = (struct gl_list *)iface;
    struct gl_command *command;
    UINT i;

    if (count && !parameters)
    {
        list_set_error(list, E_INVALIDARG, __func__, __LINE__);
        return;
    }
    for (i = 0; modes && i < count; ++i)
    {
        if (modes[i] != D3D12_WRITEBUFFERIMMEDIATE_MODE_DEFAULT
                && modes[i] != D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_IN
                && modes[i] != D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_OUT)
        {
            list_set_error(list, E_INVALIDARG, __func__, __LINE__);
            return;
        }
    }
    if (!count) return;
    if (!(command = list_new_command(list, GL_COMMAND_WRITE_IMMEDIATE))) return;
    if (!(command->u.write_immediate.parameters = calloc(count, sizeof(*parameters))))
    {
        free(command);
        list_set_error(list, E_OUTOFMEMORY, __func__, __LINE__);
        return;
    }
    command->u.write_immediate.count = count;
    memcpy(command->u.write_immediate.parameters, parameters, count * sizeof(*parameters));
    list_append_command(list, command);
}

static void STDMETHODCALLTYPE list_SetProtectedResourceSession(ID3D12GraphicsCommandList6 *iface,
        ID3D12ProtectedResourceSession *session)
{
    if (session) list_set_error((struct gl_list *)iface, E_INVALIDARG, __func__, __LINE__);
}

static void STDMETHODCALLTYPE list_BeginRenderPass(ID3D12GraphicsCommandList6 *iface, UINT target_count,
        const D3D12_RENDER_PASS_RENDER_TARGET_DESC *targets,
        const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC *depth_stencil, D3D12_RENDER_PASS_FLAGS flags)
{
    const D3D12_RENDER_PASS_FLAGS valid_flags = D3D12_RENDER_PASS_FLAG_ALLOW_UAV_WRITES
            | D3D12_RENDER_PASS_FLAG_SUSPENDING_PASS | D3D12_RENDER_PASS_FLAG_RESUMING_PASS
            | D3D12_RENDER_PASS_FLAG_BIND_READ_ONLY_DEPTH | D3D12_RENDER_PASS_FLAG_BIND_READ_ONLY_STENCIL;
    struct gl_list *list = (struct gl_list *)iface;
    D3D12_CPU_DESCRIPTOR_HANDLE descriptors[8];
    D3D12_CPU_DESCRIPTOR_HANDLE depth_descriptor;
    HRESULT hr = S_OK;
    UINT i;

    if (!list->recording || list->render_pass)
    {
        list_set_error(list, E_FAIL, __func__, __LINE__);
        return;
    }
    if (target_count > ARRAY_SIZE(descriptors) || (target_count && !targets) || (flags & ~valid_flags))
    {
        list_set_error(list, E_INVALIDARG, __func__, __LINE__);
        return;
    }
    for (i = 0; i < target_count; ++i)
    {
        if (targets[i].BeginningAccess.Type > D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_NO_ACCESS)
        {
            hr = E_INVALIDARG;
            break;
        }
        if (FAILED(hr = render_pass_end_set(&list->render_pass_targets[i], &targets[i].EndingAccess))) break;
        descriptors[i] = targets[i].cpuDescriptor;
    }
    if (SUCCEEDED(hr) && depth_stencil)
    {
        if (depth_stencil->DepthBeginningAccess.Type > D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_NO_ACCESS
                || depth_stencil->StencilBeginningAccess.Type > D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_NO_ACCESS)
            hr = E_INVALIDARG;
        else
        {
            hr = render_pass_end_set(&list->render_pass_depth, &depth_stencil->DepthEndingAccess);
            if (SUCCEEDED(hr))
                hr = render_pass_end_set(&list->render_pass_stencil, &depth_stencil->StencilEndingAccess);
        }
    }
    if (FAILED(hr))
    {
        list_render_pass_clear(list);
        list_set_error(list, hr, __func__, __LINE__);
        return;
    }

    list->render_pass = TRUE;
    list->render_pass_flags = flags;
    if (depth_stencil) depth_descriptor = depth_stencil->cpuDescriptor;
    list_OMSetRenderTargets((ID3D12GraphicsCommandList *)iface, target_count, descriptors, FALSE,
            depth_stencil ? &depth_descriptor : NULL);
    /* A pass that binds depth or stencil read-only binds a read-only view, which shader resource views of the
     * same planes stay bound beside. */
    if ((flags & (D3D12_RENDER_PASS_FLAG_BIND_READ_ONLY_DEPTH | D3D12_RENDER_PASS_FLAG_BIND_READ_ONLY_STENCIL))
            && list->tail != &list->commands && SUCCEEDED(list->error))
    {
        struct gl_command *command = CONTAINING_RECORD(list->tail, struct gl_command, next);
        struct gl_view *read_only;

        if (command->type == GL_COMMAND_RENDER_TARGET && command->u.render_targets.dsv)
        {
            if (FAILED(hr = d3d12_gl_dsv_read_only(list->device, command->u.render_targets.dsv, flags, &read_only)))
            {
                list_set_error(list, hr, __func__, __LINE__);
                return;
            }
            d3d12_gl_view_release(command->u.render_targets.dsv);
            list->record_dsv = command->u.render_targets.dsv = read_only;
        }
    }
    if (flags & D3D12_RENDER_PASS_FLAG_RESUMING_PASS) return;
    for (i = 0; i < target_count; ++i)
        if (targets[i].BeginningAccess.Type == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR)
            list_ClearRenderTargetView((ID3D12GraphicsCommandList *)iface, targets[i].cpuDescriptor,
                    targets[i].BeginningAccess.Clear.ClearValue.Color, 0, NULL);
    if (depth_stencil
            && depth_stencil->DepthBeginningAccess.Type == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR)
        list_ClearDepthStencilView((ID3D12GraphicsCommandList *)iface, depth_stencil->cpuDescriptor,
                D3D12_CLEAR_FLAG_DEPTH, depth_stencil->DepthBeginningAccess.Clear.ClearValue.DepthStencil.Depth,
                0, 0, NULL);
    if (depth_stencil
            && depth_stencil->StencilBeginningAccess.Type == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR)
        list_ClearDepthStencilView((ID3D12GraphicsCommandList *)iface, depth_stencil->cpuDescriptor,
                D3D12_CLEAR_FLAG_STENCIL, 1.0f,
                depth_stencil->StencilBeginningAccess.Clear.ClearValue.DepthStencil.Stencil, 0, NULL);
}

static void STDMETHODCALLTYPE list_EndRenderPass(ID3D12GraphicsCommandList6 *iface)
{
    struct gl_list *list = (struct gl_list *)iface;
    D3D12_RENDER_PASS_ENDING_ACCESS_RESOLVE_SUBRESOURCE_PARAMETERS *subresource;
    struct gl_render_pass_end *end;
    UINT i, j;

    if (!list->render_pass)
    {
        list_set_error(list, E_FAIL, __func__, __LINE__);
        return;
    }
    if (!(list->render_pass_flags & D3D12_RENDER_PASS_FLAG_SUSPENDING_PASS))
    {
        for (i = 0; i < ARRAY_SIZE(list->render_pass_targets) + 2; ++i)
        {
            if (i < ARRAY_SIZE(list->render_pass_targets)) end = &list->render_pass_targets[i];
            else if (i == ARRAY_SIZE(list->render_pass_targets)) end = &list->render_pass_depth;
            else end = &list->render_pass_stencil;
            if (end->access.Type != D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_RESOLVE) continue;
            for (j = 0; j < end->access.Resolve.SubresourceCount; ++j)
            {
                subresource = &end->subresources[j];
                list_ResolveSubresourceRegion(iface, end->access.Resolve.pDstResource,
                        subresource->DstSubresource, subresource->DstX, subresource->DstY,
                        end->access.Resolve.pSrcResource, subresource->SrcSubresource,
                        &subresource->SrcRect, end->access.Resolve.Format,
                        end->access.Resolve.ResolveMode);
            }
        }
    }
    list_render_pass_clear(list);
}

static void STDMETHODCALLTYPE list_InitializeMetaCommand(ID3D12GraphicsCommandList6 *iface,
        ID3D12MetaCommand *meta_command, const void *data, SIZE_T size)
{
    WARN("Meta commands are not supported.\n");
}

static void STDMETHODCALLTYPE list_ExecuteMetaCommand(ID3D12GraphicsCommandList6 *iface,
        ID3D12MetaCommand *meta_command, const void *data, SIZE_T size)
{
    WARN("Meta commands are not supported.\n");
}

static void STDMETHODCALLTYPE list_BuildRaytracingAccelerationStructure(ID3D12GraphicsCommandList6 *iface,
        const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC *desc, UINT postbuild_count,
        const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC *postbuild)
{
    WARN("Raytracing is not supported.\n");
}

static void STDMETHODCALLTYPE list_EmitRaytracingAccelerationStructurePostbuildInfo(
        ID3D12GraphicsCommandList6 *iface,
        const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC *desc,
        UINT source_count, const D3D12_GPU_VIRTUAL_ADDRESS *sources)
{
    WARN("Raytracing is not supported.\n");
}

static void STDMETHODCALLTYPE list_CopyRaytracingAccelerationStructure(ID3D12GraphicsCommandList6 *iface,
        D3D12_GPU_VIRTUAL_ADDRESS dst, D3D12_GPU_VIRTUAL_ADDRESS src,
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE mode)
{
    WARN("Raytracing is not supported.\n");
}

static void STDMETHODCALLTYPE list_SetPipelineState1(ID3D12GraphicsCommandList6 *iface,
        ID3D12StateObject *state_object)
{
    WARN("Raytracing is not supported.\n");
}

static void STDMETHODCALLTYPE list_DispatchRays(ID3D12GraphicsCommandList6 *iface,
        const D3D12_DISPATCH_RAYS_DESC *desc)
{
    WARN("Raytracing is not supported.\n");
}

static void STDMETHODCALLTYPE list_RSSetShadingRate(ID3D12GraphicsCommandList6 *iface,
        D3D12_SHADING_RATE rate, const D3D12_SHADING_RATE_COMBINER *combiners)
{
    WARN("Variable-rate shading is not supported.\n");
}

static void STDMETHODCALLTYPE list_RSSetShadingRateImage(ID3D12GraphicsCommandList6 *iface,
        ID3D12Resource *image)
{
    WARN("Variable-rate shading is not supported.\n");
}

static void STDMETHODCALLTYPE list_DispatchMesh(ID3D12GraphicsCommandList6 *iface, UINT x, UINT y, UINT z)
{
    WARN("Mesh shaders are not supported.\n");
}

static const struct gl_list_vtbl list_vtbl =
{
    {
    list_QueryInterface,
    list_AddRef,
    list_Release,
    list_GetPrivateData,
    list_SetPrivateData,
    list_SetPrivateDataInterface,
    list_SetName,
    list_GetDevice,
    list_GetType,
    list_Close,
    list_Reset,
    list_ClearState,
    list_DrawInstanced,
    list_DrawIndexedInstanced,
    list_Dispatch,
    list_CopyBufferRegion,
    list_CopyTextureRegion,
    list_CopyResource,
    list_CopyTiles,
    list_ResolveSubresource,
    list_IASetPrimitiveTopology,
    list_RSSetViewports,
    list_RSSetScissorRects,
    list_OMSetBlendFactor,
    list_OMSetStencilRef,
    list_SetPipelineState,
    list_ResourceBarrier,
    list_ExecuteBundle,
    list_SetDescriptorHeaps,
    list_SetComputeRootSignature,
    list_SetGraphicsRootSignature,
    list_SetComputeRootDescriptorTable,
    list_SetGraphicsRootDescriptorTable,
    list_SetComputeRoot32BitConstant,
    list_SetGraphicsRoot32BitConstant,
    list_SetComputeRoot32BitConstants,
    list_SetGraphicsRoot32BitConstants,
    list_SetComputeRootConstantBufferView,
    list_SetGraphicsRootConstantBufferView,
    list_SetComputeRootShaderResourceView,
    list_SetGraphicsRootShaderResourceView,
    list_SetComputeRootUnorderedAccessView,
    list_SetGraphicsRootUnorderedAccessView,
    list_IASetIndexBuffer,
    list_IASetVertexBuffers,
    list_SOSetTargets,
    list_OMSetRenderTargets,
    list_ClearDepthStencilView,
    list_ClearRenderTargetView,
    list_ClearUnorderedAccessViewUint,
    list_ClearUnorderedAccessViewFloat,
    list_DiscardResource,
    list_BeginQuery,
    list_EndQuery,
    list_ResolveQueryData,
    list_SetPredication,
    list_SetMarker,
    list_BeginEvent,
    list_EndEvent,
    list_ExecuteIndirect
    },
    list_AtomicCopyBufferUINT,
    list_AtomicCopyBufferUINT64,
    list_OMSetDepthBounds,
    list_SetSamplePositions,
    list_ResolveSubresourceRegion,
    list_SetViewInstanceMask,
    list_WriteBufferImmediate,
    list_SetProtectedResourceSession,
    list_BeginRenderPass,
    list_EndRenderPass,
    list_InitializeMetaCommand,
    list_ExecuteMetaCommand,
    list_BuildRaytracingAccelerationStructure,
    list_EmitRaytracingAccelerationStructurePostbuildInfo,
    list_CopyRaytracingAccelerationStructure,
    list_SetPipelineState1,
    list_DispatchRays,
    list_RSSetShadingRate,
    list_RSSetShadingRateImage,
    list_DispatchMesh,
};

static HRESULT STDMETHODCALLTYPE allocator_QueryInterface(ID3D12CommandAllocator *This,
        REFIID riid,
        void **ppvObject)
{
    if (!ppvObject) return E_POINTER;
    *ppvObject = NULL;
    if (IsEqualGUID(riid, &IID_IUnknown)
            || IsEqualGUID(riid, &IID_ID3D12Object)
            || IsEqualGUID(riid, &IID_ID3D12DeviceChild)
            || IsEqualGUID(riid, &IID_ID3D12CommandAllocator)
            || IsEqualGUID(riid, &IID_ID3D12Pageable))
    {
        *ppvObject = This;
        ID3D12CommandAllocator_AddRef(This);
        return S_OK;
    }
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE allocator_AddRef(ID3D12CommandAllocator *This)
{
    struct gl_allocator *object = (struct gl_allocator *)This;
    return InterlockedIncrement(&object->refcount);
}

static void allocator_destroy(struct gl_allocator *object)
{
    ID3D12Device9_Release(&object->device->ID3D12Device_iface);
    d3d12_gl_private_destroy(&object->iface);
    free(object);
}

static ULONG STDMETHODCALLTYPE allocator_Release(ID3D12CommandAllocator *This)
{
    struct gl_allocator *object = (struct gl_allocator *)This;
    ULONG count = InterlockedDecrement(&object->refcount);
    if (!count && !InterlockedCompareExchange(&object->internal_refcount, 0, 0))
        allocator_destroy(object);
    return count;
}

static void allocator_internal_addref(struct gl_allocator *object)
{
    if (!object) return;
    InterlockedIncrement(&object->internal_refcount);
}

static void allocator_internal_release(struct gl_allocator *object)
{
    if (!object) return;
    if (!InterlockedDecrement(&object->internal_refcount)
            && !InterlockedCompareExchange(&object->refcount, 0, 0))
        allocator_destroy(object);
}

static HRESULT STDMETHODCALLTYPE allocator_GetPrivateData(ID3D12CommandAllocator *This,
        REFGUID guid,
        UINT *data_size,
        void *data)
{
    return d3d12_gl_private_get(This, guid, data_size, data);
}

static HRESULT STDMETHODCALLTYPE allocator_SetPrivateData(ID3D12CommandAllocator *This,
        REFGUID guid,
        UINT data_size,
        const void *data)
{
    return d3d12_gl_private_set(This, guid, data_size, data);
}

static HRESULT STDMETHODCALLTYPE allocator_SetPrivateDataInterface(ID3D12CommandAllocator *This,
        REFGUID guid,
        const IUnknown *data)
{
    return d3d12_gl_private_set_interface(This, guid, data);
}

static HRESULT STDMETHODCALLTYPE allocator_SetName(ID3D12CommandAllocator *This,
        const WCHAR *name)
{
    return d3d12_gl_private_set_name(This, name);
}

static HRESULT STDMETHODCALLTYPE allocator_GetDevice(ID3D12CommandAllocator *This,
        REFIID riid,
        void **device)
{
    struct gl_allocator *object = (struct gl_allocator *)This;
    return ID3D12Device9_QueryInterface(&object->device->ID3D12Device_iface, riid, device);
}

static HRESULT STDMETHODCALLTYPE allocator_Reset(ID3D12CommandAllocator *This)
{
    struct gl_allocator *object = (struct gl_allocator *)This;
    HRESULT hr = S_OK;
    d3d12_gl_device_lock(object->device);
    if (object->recording) hr = E_FAIL;
    else ++object->generation;
    d3d12_gl_device_unlock(object->device);
    return hr;
}

static const ID3D12CommandAllocatorVtbl allocator_vtbl =
{
    allocator_QueryInterface,
    allocator_AddRef,
    allocator_Release,
    allocator_GetPrivateData,
    allocator_SetPrivateData,
    allocator_SetPrivateDataInterface,
    allocator_SetName,
    allocator_GetDevice,
    allocator_Reset
};

static HRESULT STDMETHODCALLTYPE fence_QueryInterface(ID3D12Fence *This,
        REFIID riid,
        void **ppvObject)
{
    if (!ppvObject) return E_POINTER;
    *ppvObject = NULL;
    if (IsEqualGUID(riid, &IID_IUnknown)
            || IsEqualGUID(riid, &IID_ID3D12Object)
            || IsEqualGUID(riid, &IID_ID3D12DeviceChild)
            || IsEqualGUID(riid, &IID_ID3D12Fence)
            || IsEqualGUID(riid, &IID_ID3D12Pageable))
    {
        *ppvObject = This;
        ID3D12Fence_AddRef(This);
        return S_OK;
    }
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE fence_AddRef(ID3D12Fence *This)
{
    struct gl_fence *object = (struct gl_fence *)This;
    return InterlockedIncrement(&object->refcount);
}

static ULONG STDMETHODCALLTYPE fence_Release(ID3D12Fence *This)
{
    struct gl_fence *object = (struct gl_fence *)This;
    ULONG count = InterlockedDecrement(&object->refcount);
    if (!count)
    {
        struct gl_waiter *waiter;
        struct gl_fence **cursor;
        d3d12_gl_device_lock(object->device);
        for (cursor = &object->device->fences; *cursor; cursor = &(*cursor)->next)
            if (*cursor == object) { *cursor = object->next; break; }
        d3d12_gl_device_unlock(object->device);
        while ((waiter = object->waiters))
        {
            object->waiters = waiter->next;
            waiter_discard(waiter);
        }
        DeleteCriticalSection(&object->mutex);
        ID3D12Device9_Release(&object->device->ID3D12Device_iface);
        d3d12_gl_private_destroy(This);
        free(object);
    }
    return count;
}

static HRESULT STDMETHODCALLTYPE fence_GetPrivateData(ID3D12Fence *This,
        REFGUID guid,
        UINT *data_size,
        void *data)
{
    return d3d12_gl_private_get(This, guid, data_size, data);
}

static HRESULT STDMETHODCALLTYPE fence_SetPrivateData(ID3D12Fence *This,
        REFGUID guid,
        UINT data_size,
        const void *data)
{
    return d3d12_gl_private_set(This, guid, data_size, data);
}

static HRESULT STDMETHODCALLTYPE fence_SetPrivateDataInterface(ID3D12Fence *This,
        REFGUID guid,
        const IUnknown *data)
{
    return d3d12_gl_private_set_interface(This, guid, data);
}

static HRESULT STDMETHODCALLTYPE fence_SetName(ID3D12Fence *This,
        const WCHAR *name)
{
    return d3d12_gl_private_set_name(This, name);
}

static HRESULT STDMETHODCALLTYPE fence_GetDevice(ID3D12Fence *This,
        REFIID riid,
        void **device)
{
    struct gl_fence *object = (struct gl_fence *)This;
    return ID3D12Device9_QueryInterface(&object->device->ID3D12Device_iface, riid, device);
}

static UINT64 STDMETHODCALLTYPE fence_GetCompletedValue(ID3D12Fence *This)
{
    struct gl_fence *object = (struct gl_fence *)This;
    UINT64 value;
    EnterCriticalSection(&object->mutex);
    value = FAILED(device_removed_reason(object->device)) ? ~(UINT64)0 : object->value;
    LeaveCriticalSection(&object->mutex);
    return value;
}

static HRESULT STDMETHODCALLTYPE fence_SetEventOnCompletion(ID3D12Fence *This,
        UINT64 value,
        HANDLE event)
{
    struct gl_fence *object = (struct gl_fence *)This;
    struct gl_waiter *waiter;
    HRESULT hr = S_OK;
    EnterCriticalSection(&object->mutex);
    hr = device_removed_reason(object->device);
    if (FAILED(hr))
    {
        LeaveCriticalSection(&object->mutex);
        return hr;
    }
    if (!event)
    {
        while (object->value < value && SUCCEEDED(hr = device_removed_reason(object->device)))
        {
            ++d3d12_gl_perf.fence_waits;
            if (!SleepConditionVariableCS(&object->changed, &object->mutex, INFINITE))
            { hr = HRESULT_FROM_WIN32(GetLastError()); break; }
        }
        if (SUCCEEDED(hr)) hr = device_removed_reason(object->device);
    }
    else if (object->value >= value)
    {
        if (!SetEvent(event)) hr = HRESULT_FROM_WIN32(GetLastError());
    }
    else if (!(waiter = malloc(sizeof(*waiter)))) hr = E_OUTOFMEMORY;
    else if (!DuplicateHandle(GetCurrentProcess(), event, GetCurrentProcess(), &waiter->event,
            0, FALSE, DUPLICATE_SAME_ACCESS))
    {
        hr = HRESULT_FROM_WIN32(GetLastError());
        free(waiter);
    }
    else
    {
        waiter->multi = NULL;
        waiter->value = value;
        waiter->next = object->waiters;
        object->waiters = waiter;
    }
    LeaveCriticalSection(&object->mutex);
    return hr;
}

static HRESULT STDMETHODCALLTYPE fence_Signal(ID3D12Fence *This,
        UINT64 value)
{
    struct gl_fence *object = (struct gl_fence *)This;
    struct gl_waiter **cursor, *waiter;
    HRESULT hr = S_OK;
    EnterCriticalSection(&object->mutex);
    hr = device_removed_reason(object->device);
    if (FAILED(hr))
    {
        LeaveCriticalSection(&object->mutex);
        return hr;
    }
    object->value = value;
    for (cursor = &object->waiters; (waiter = *cursor);)
    {
        if (value < waiter->value) { cursor = &waiter->next; continue; }
        *cursor = waiter->next;
        if (!waiter_fire(waiter)) hr = HRESULT_FROM_WIN32(GetLastError());
    }
    WakeAllConditionVariable(&object->changed);
    LeaveCriticalSection(&object->mutex);
    device_resume_queues(object->device);
    return hr;
}

static const ID3D12FenceVtbl fence_vtbl =
{
    fence_QueryInterface,
    fence_AddRef,
    fence_Release,
    fence_GetPrivateData,
    fence_SetPrivateData,
    fence_SetPrivateDataInterface,
    fence_SetName,
    fence_GetDevice,
    fence_GetCompletedValue,
    fence_SetEventOnCompletion,
    fence_Signal
};

HRESULT d3d12_gl_queue_create(struct d3d12_gl_device *device,
        const D3D12_COMMAND_QUEUE_DESC *desc, REFIID iid, void **out)
{
    struct gl_queue *object;
    HRESULT hr;
    if (!out) return E_POINTER;
    *out = NULL;
    /* Every queue runs its lists on the one Direct3D 11 context, in submission order. */
    if (!desc || (desc->Type != D3D12_COMMAND_LIST_TYPE_DIRECT && desc->Type != D3D12_COMMAND_LIST_TYPE_COMPUTE
            && desc->Type != D3D12_COMMAND_LIST_TYPE_COPY)
            || (desc->Priority != D3D12_COMMAND_QUEUE_PRIORITY_NORMAL && desc->Priority != D3D12_COMMAND_QUEUE_PRIORITY_HIGH)
            || (desc->Flags & ~D3D12_COMMAND_QUEUE_FLAG_DISABLE_GPU_TIMEOUT) || desc->NodeMask > 1) return E_INVALIDARG;
    if (!(object = calloc(1, sizeof(*object)))) return E_OUTOFMEMORY;
    object->iface.lpVtbl = &queue_vtbl;
    object->swapchain_factory_iface.lpVtbl = &swapchain_factory_vtbl;
    object->refcount = 1;
    object->device = device;
    object->desc = *desc;
    object->desc.NodeMask = 1;
    object->ops_tail = &object->ops;
    d3d12_gl_device_lock(device);
    object->next = device->queues;
    device->queues = object;
    d3d12_gl_device_unlock(device);
    ID3D12Device9_AddRef(&device->ID3D12Device_iface);
    hr = ID3D12CommandQueue_QueryInterface(&object->iface, iid, out);
    ID3D12CommandQueue_Release(&object->iface);
    return hr;
}

HRESULT d3d12_gl_fence_create(struct d3d12_gl_device *device,
        UINT64 value, D3D12_FENCE_FLAGS flags, REFIID iid, void **out)
{
    struct gl_fence *object;
    HRESULT hr;
    if (!out) return E_POINTER;
    *out = NULL;
    if (flags) return E_NOTIMPL;
    if (!(object = calloc(1, sizeof(*object)))) return E_OUTOFMEMORY;
    object->iface.lpVtbl = &fence_vtbl;
    object->refcount = 1;
    object->device = device;
    object->value = value;
    InitializeCriticalSection(&object->mutex);
    InitializeConditionVariable(&object->changed);
    ID3D12Device9_AddRef(&device->ID3D12Device_iface);
    d3d12_gl_device_lock(device);
    hr = device_removed_reason(device);
    if (SUCCEEDED(hr))
    {
        object->next = device->fences;
        device->fences = object;
    }
    d3d12_gl_device_unlock(device);
    if (SUCCEEDED(hr)) hr = ID3D12Fence_QueryInterface(&object->iface, iid, out);
    ID3D12Fence_Release(&object->iface);
    return hr;
}

HRESULT d3d12_gl_allocator_create(struct d3d12_gl_device *device,
        D3D12_COMMAND_LIST_TYPE type, REFIID iid, void **out)
{
    struct gl_allocator *object;
    HRESULT hr;
    if (!out) return E_POINTER;
    *out = NULL;
    if (type != D3D12_COMMAND_LIST_TYPE_DIRECT && type != D3D12_COMMAND_LIST_TYPE_BUNDLE
            && type != D3D12_COMMAND_LIST_TYPE_COMPUTE && type != D3D12_COMMAND_LIST_TYPE_COPY) return E_INVALIDARG;
    if (!(object = calloc(1, sizeof(*object)))) return E_OUTOFMEMORY;
    object->iface.lpVtbl = &allocator_vtbl;
    object->refcount = 1;
    object->type = type;
    object->device = device;
    ID3D12Device9_AddRef(&device->ID3D12Device_iface);
    hr = ID3D12CommandAllocator_QueryInterface(&object->iface, iid, out);
    ID3D12CommandAllocator_Release(&object->iface);
    return hr;
}

HRESULT d3d12_gl_list_create(struct d3d12_gl_device *device,
        UINT node_mask, D3D12_COMMAND_LIST_TYPE type, ID3D12CommandAllocator *allocator,
        ID3D12PipelineState *pipeline, REFIID iid, void **out)
{
    struct gl_allocator *arena = (struct gl_allocator *)allocator;
    struct gl_list *object;
    HRESULT hr;
    if (!out) return E_POINTER;
    *out = NULL;
    if (node_mask > 1 || !allocator || allocator->lpVtbl != &allocator_vtbl || arena->device != device
            || arena->type != type) return E_INVALIDARG;
    if (pipeline && FAILED(hr = d3d12_gl_pipeline_validate(device, pipeline))) return hr;
    if (!(object = calloc(1, sizeof(*object)))) return E_OUTOFMEMORY;
    d3d12_gl_device_lock(device);
    if (arena->recording)
    {
        d3d12_gl_device_unlock(device);
        free(object);
        return E_INVALIDARG;
    }
    ++arena->recording;
    object->generation = arena->generation;
    d3d12_gl_device_unlock(device);
    object->iface.lpVtbl = &list_vtbl.list;
    object->refcount = 1;
    object->device = device;
    object->allocator = arena;
    object->type = type;
    object->recording = TRUE;
    object->tail = &object->commands;
    allocator_internal_addref(arena);
    ID3D12Device9_AddRef(&device->ID3D12Device_iface);
    if (pipeline) ID3D12GraphicsCommandList_SetPipelineState(&object->iface, pipeline);
    hr = object->error;
    if (SUCCEEDED(hr)) hr = ID3D12GraphicsCommandList_QueryInterface(&object->iface, iid, out);
    ID3D12GraphicsCommandList_Release(&object->iface);
    return hr;
}

HRESULT d3d12_gl_list_create_closed(struct d3d12_gl_device *device, UINT node_mask,
        D3D12_COMMAND_LIST_TYPE type, REFIID iid, void **out)
{
    struct gl_list *object;
    HRESULT hr;

    if (!out) return E_POINTER;
    *out = NULL;
    if (node_mask > 1 || (type != D3D12_COMMAND_LIST_TYPE_DIRECT && type != D3D12_COMMAND_LIST_TYPE_BUNDLE
            && type != D3D12_COMMAND_LIST_TYPE_COMPUTE && type != D3D12_COMMAND_LIST_TYPE_COPY))
        return E_INVALIDARG;
    if (!(object = calloc(1, sizeof(*object)))) return E_OUTOFMEMORY;
    object->iface.lpVtbl = &list_vtbl.list;
    object->refcount = 1;
    object->device = device;
    object->type = type;
    object->tail = &object->commands;
    ID3D12Device9_AddRef(&device->ID3D12Device_iface);
    hr = ID3D12GraphicsCommandList_QueryInterface(&object->iface, iid, out);
    ID3D12GraphicsCommandList_Release(&object->iface);
    return hr;
}

/* A present goes through the queue: behind work the queue holds back, it waits for that work. */
HRESULT d3d12_gl_queue_present(ID3D12CommandQueue *iface, HRESULT (*present)(IUnknown *, UINT, UINT),
        IUnknown *swapchain, UINT interval, UINT flags)
{
    struct gl_queue *queue = (struct gl_queue *)iface;
    struct gl_queue_op *op;
    HRESULT hr;

    d3d12_gl_device_lock(queue->device);
    if (!queue->ops || (flags & DXGI_PRESENT_TEST))
    {
        d3d12_gl_device_unlock(queue->device);
        return present(swapchain, interval, flags);
    }
    if (FAILED(hr = queue_hold(queue, GL_QUEUE_OP_PRESENT, 0, NULL, NULL, 0)))
    {
        d3d12_gl_device_unlock(queue->device);
        return hr;
    }
    for (op = queue->ops; op->next; op = op->next) ;
    op->present = present;
    IUnknown_AddRef(op->swapchain = swapchain);
    op->interval = interval;
    op->flags = flags;
    d3d12_gl_device_unlock(queue->device);
    return S_OK;
}

/* SetEventOnMultipleFenceCompletion: the event is set from the Signal that completes the wait, or the call
 * blocks until then without one. */
HRESULT d3d12_gl_fences_set_event(struct d3d12_gl_device *device, ID3D12Fence *const *fences, const UINT64 *values,
        UINT count, D3D12_MULTIPLE_FENCE_WAIT_FLAGS flags, HANDLE event)
{
    struct gl_multi_waiter *multi;
    struct gl_waiter *waiter;
    BOOL any = flags & D3D12_MULTIPLE_FENCE_WAIT_FLAG_ANY;
    HRESULT hr = S_OK;
    UINT i;

    if ((flags & ~D3D12_MULTIPLE_FENCE_WAIT_FLAG_ANY) || !count || !fences || !values) return E_INVALIDARG;
    for (i = 0; i < count; ++i)
        if (!fences[i] || fences[i]->lpVtbl != &fence_vtbl || ((struct gl_fence *)fences[i])->device != device)
            return E_INVALIDARG;
    if (!(multi = calloc(1, sizeof(*multi)))) return E_OUTOFMEMORY;
    if (event) DuplicateHandle(GetCurrentProcess(), event, GetCurrentProcess(), &multi->event, 0, FALSE, DUPLICATE_SAME_ACCESS);
    else multi->event = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!multi->event)
    {
        free(multi);
        return HRESULT_FROM_WIN32(GetLastError());
    }
    multi->refcount = 1;
    multi->remaining = any ? 1 : count;
    for (i = 0; i < count && multi->remaining > 0; ++i)
    {
        struct gl_fence *fence = (struct gl_fence *)fences[i];
        EnterCriticalSection(&fence->mutex);
        if (fence->value >= values[i])
        {
            if (!InterlockedDecrement(&multi->remaining)) SetEvent(multi->event);
        }
        else if (!(waiter = calloc(1, sizeof(*waiter)))) hr = E_OUTOFMEMORY;
        else
        {
            waiter->value = values[i];
            waiter->multi = multi;
            InterlockedIncrement(&multi->refcount);
            waiter->next = fence->waiters;
            fence->waiters = waiter;
        }
        LeaveCriticalSection(&fence->mutex);
        if (FAILED(hr)) break;
    }
    if (SUCCEEDED(hr) && !event)
    {
        WaitForSingleObject(multi->event, INFINITE);
        hr = device_removed_reason(device);
    }
    multi_waiter_release(multi);
    return hr;
}
