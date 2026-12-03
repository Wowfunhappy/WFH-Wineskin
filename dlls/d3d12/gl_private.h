/* Experimental D3D12 frontend for WineD3D's OpenGL/OpenCL backend. */
#ifndef __WINE_D3D12_GL_PRIVATE_H
#define __WINE_D3D12_GL_PRIVATE_H

#define COBJMACROS
#include <stdarg.h>
#include "windows.h"
#include "d3d11_1.h"
#include "d3d12.h"
#include "dxgi1_2.h"
#include "wine/d3d12_gl.h"
#include "wine/rbtree.h"
#include "wine/wined3d.h"

struct gl_fence;
struct gl_queue;
struct gl_readback;
struct gl_buffer_storage;
struct gl_buffer_cache_entry;
struct gl_index_cache;
struct gl_run_cache;
struct gl_signal_worker;
struct gl_upload_mirrors;
struct gl_cpu_memory;
struct gl_wrapped;
struct gl_resolve;
struct gl_sampler;
struct gl_state;
struct gl_view;
struct gl_view_cache;
struct wined3d_rendertarget_view;
struct wined3d_shader_resource_view;
struct wined3d_unordered_access_view;
struct wined3d_vertex_declaration;

/* A stream-output statistics query between its Begin and End: the draws of its stream add to "data". */
struct d3d12_gl_so_query
{
    ID3D12QueryHeap *heap;
    UINT stream;
    D3D12_QUERY_DATA_SO_STATISTICS *data;
};

struct d3d12_gl_device
{
    ID3D12Device9 ID3D12Device_iface;
    LONG refcount;
    struct d3d12_gl_so_query so_queries[16];
    UINT so_query_count;
    ID3D11Device *d3d11_device;
    ID3D11DeviceContext *d3d11_context;
    /* The wined3d device and immediate context under them (IWineD3D11Frontend GetWineD3DDevice()). */
    struct wined3d_device *wined3d_device;
    struct wined3d_device_context *wined3d_context;
    struct wine_rb_tree samplers, states; /* gl_wined3d.c */
    struct gl_view_cache *view_cache; /* gl_view_cache.c */
    /* The UAV slots the Direct3D 11 device binds at the output merger and the compute shader (gl_general.c):
     * D3D11_1_UAV_SLOT_COUNT at feature level 11_1, D3D11_PS_CS_UAV_REGISTER_COUNT below it. */
    UINT uav_slot_count;
    /* The stages other than the pixel stage whose UAV stores take effect, as a mask of
     * 1u << D3D12_SHADER_VISIBILITY_* (IWineD3D11Frontend UavShaderStages()). */
    UINT uav_shader_stages;
    CRITICAL_SECTION mutex;
    HRESULT removed_reason;
    LUID adapter_luid;
    struct d3d12_gl_heap *descriptor_heaps;
    struct gl_resource *buffers;
    /* The address ranges d3d12_gl_buffer_reference_acquire_aligned() found last, and the buffer each is
     * found in, most recent first; emptied whenever "buffers" changes. */
    struct { UINT64 base, size; struct gl_resource *resource; } buffer_lookup[8];
    UINT64 next_gpu_address;
    struct gl_fence *fences;
    /* The command queues, for running the work a queue holds back behind a Wait once fences move. */
    struct gl_queue *queues;
    LONG held_queue_ops;
    /* GPU writes to CPU-visible buffers on their way to the CPU (gl_resource.c), completed when the next
     * fence signal completes or the buffer is mapped. */
    struct gl_readback *readbacks;
    UINT64 next_descriptor_address;
    struct gl_buffer_cache_entry *buffer_cache_head, *buffer_cache_tail;
    SIZE_T buffer_cache_bytes, buffer_cache_budget;
    UINT64 buffer_cache_hits, buffer_cache_reads;
    BOOL buffer_cache_initialized;
    UINT64 next_storage_id;
    struct gl_run_cache *run_cache;
    struct gl_index_cache *index_cache; /* gl_index.c */
    struct gl_signal_worker *signal_worker;
    /* Pipelines drawn with for the first time: by the submission that executes, and by earlier ones that "new_query"
     * has not seen the end of (new_pipelines_wait()). */
    UINT new_pipelines, new_pending;
    struct wined3d_query *new_query;
    struct gl_upload_mirrors *upload_mirrors;
    /* What the executing command list has bound natively, so that binding the
     * same views again is skipped. Not references: a bound view stays alive. */
    BOOL vertex_resources_bound, pixel_resources_known;
    void *pixel_views[16], *pixel_samplers[16];
    /* CPU-visible memories that have a Direct3D 11 copy (gl_resource.c). */
    struct gl_cpu_memory *cpu_memories;
    /* Counts executions: CPU-visible memory is uploaded once per execution (gl_resource.c). */
    UINT64 upload_serial, next_memory_id;
    BOOL application_shader_cache_disabled;
    /* What Direct3D 11 offers the frontend alone. */
    IWineD3D11Frontend *d3d11_frontend;
    /* What the frontend last set of depth bounds and primitive restart, which are in no wined3d state
     * block; valid while the "known" flags are set. */
    BOOL depth_bounds_supported, depth_bounds_known, depth_bounds_enable;
    FLOAT depth_bounds_min, depth_bounds_max;
    BOOL strip_cut_known, primitive_restart;
    /* D3D11On12: once a D3D11On12 device exists, "on12" is set for good, the device lock also holds the
     * wined3d lock, taken first, and the frontend replays queue work in "on12_state", its own Direct3D 11
     * context state, leaving the application's to the application. "wrapped" lists the resources
     * D3D11On12 wrapped. */
    IWineD3D12GLOn12 IWineD3D12GLOn12_iface;
    LONG on12;
    ID3DDeviceContextState *on12_state;
    struct gl_wrapped *wrapped;
    /* Shaders, states and scratch textures of ResolveSubresourceRegion() (gl_resource.c). */
    struct gl_resolve *resolve;
};

void d3d12_gl_device_lock_on12(struct d3d12_gl_device *);
void d3d12_gl_device_unlock_on12(struct d3d12_gl_device *);
/* The device lock: the device mutex, after the wined3d lock once D3D11On12 shares the context. */
static inline void d3d12_gl_device_lock(struct d3d12_gl_device *device)
{
    if (!*(volatile LONG *)&device->on12)
    {
        EnterCriticalSection(&device->mutex);
        if (!device->on12) return;
        LeaveCriticalSection(&device->mutex);
    }
    d3d12_gl_device_lock_on12(device);
}
static inline void d3d12_gl_device_unlock(struct d3d12_gl_device *device)
{
    if (device->on12) d3d12_gl_device_unlock_on12(device);
    else LeaveCriticalSection(&device->mutex);
}

void d3d12_gl_device_mark_removed_at(struct d3d12_gl_device *, HRESULT, const char *, unsigned int);
#define d3d12_gl_device_mark_removed(device, reason) d3d12_gl_device_mark_removed_at(device, reason, __func__, __LINE__)
void d3d12_gl_target_dump_present(void);
HRESULT d3d12_gl_cache_session_create(struct d3d12_gl_device *,
        const D3D12_SHADER_CACHE_SESSION_DESC *, REFIID, void **);
HRESULT d3d12_gl_cache_control(struct d3d12_gl_device *,
        D3D12_SHADER_CACHE_KIND_FLAGS, D3D12_SHADER_CACHE_CONTROL_FLAGS);

/* Counters for the "d3d12_perf" debug channel, summed over one report interval
 * and printed by d3d12_gl_perf_present(). Times are QueryPerformanceCounter
 * ticks. They are written without locking: a report is a diagnostic estimate. */
struct d3d12_gl_perf
{
    /* presentation */
    UINT frames, frames_over_20ms, frames_over_33ms;
    LONGLONG last_present, frame_ticks, frame_max, present_ticks, present_max;
    /* command submission */
    UINT submissions, lists, commands, slow_submissions;
    LONGLONG execute_ticks, execute_max, lock_wait_ticks, scan_ticks;
    /* draws */
    UINT draws, native_draws, selector_draws, runs, instance_run_draws, instance_runs;
    UINT ordered_multirun_draws, ordered_runs, regrouped_draws;
    UINT64 native_elements;
    UINT worst_runs, worst_triangles, worst_regrouped;
    void *worst_pipeline;
    /* run cache */
    UINT run_hits, run_misses, run_stale, run_uncacheable, run_clears, run_entries, regroup_buffers;
    UINT64 regroup_bytes;
    LONGLONG run_build_ticks, run_build_max;
    /* buffer reads for selectors and descriptor indices */
    UINT buffer_reads, buffer_cache_hits, staging_reads;
    UINT64 buffer_read_bytes, staging_bytes;
    LONGLONG staging_ticks, staging_max;
    /* per-draw state */
    UINT resource_binds, srv_binds, vertex_srv_binds, pipeline_binds, pipeline_first_uses;
    UINT constant_updates, constant_gpu_copies, constant_skips, texture_bind_skips;
    UINT64 constant_bytes;
    UINT upload_copies, upload_mirrors_created;
    UINT64 upload_copy_bytes;
    UINT64 upload_unchanged_bytes; /* read by the GPU and not uploaded again */
    /* resource traffic */
    UINT pipelines_created, pipelines_rejected, textures_created, buffers_created, views_created, descriptor_copies;
    UINT placed_buffers_made, placed_buffers_reused, view_reuses;
    UINT texture_uploads, texture_readbacks, buffer_copies, resource_copies;
    UINT64 texture_upload_bytes, buffer_copy_bytes, texture_bytes_created;
    LONGLONG pipeline_create_ticks, pipeline_create_max;
    /* fences */
    UINT signals, signals_completed, pending_max, fence_waits;
    /* general path */
    UINT general_cb_skips;
    /* descriptor array indices on the general path */
    UINT index_draws, index_pieces, index_split_draws, index_hits, index_misses, index_stale, index_uncacheable, index_waits;
    UINT index_elements_draws, index_rebinds, index_regrouped, index_instance_loops;
    UINT index_worst_pieces, index_worst_primitives, index_key_updates, index_partitions, index_narrow_draws;
    LONGLONG index_build_ticks;
    UINT general_binds, general_cb_updates, general_descriptor_reads, general_views_created;
    UINT64 general_cb_bytes;
    LONGLONG general_bind_ticks;
    LONGLONG general_command_ticks[64];
    UINT general_command_counts[64];
    LONGLONG signal_latency_ticks, signal_latency_max;
};
extern struct d3d12_gl_perf d3d12_gl_perf;
LONGLONG d3d12_gl_perf_ticks(void);
void d3d12_gl_perf_present(struct d3d12_gl_device *, LONGLONG present_ticks);

/* Borrowed storage remains valid while owner is retained. cpu_data points at
 * the requested address; offset is that address within buffer. size is the
 * remaining logical backing range, independent of a placed alias's width. */
struct d3d12_gl_buffer_reference
{
    IUnknown *owner;
    const BYTE *cpu_data;
    ID3D11Buffer *buffer;
    UINT64 offset;
    UINT64 size;
    struct gl_buffer_storage *storage;
};
HRESULT d3d12_gl_buffer_reference_acquire(struct d3d12_gl_device *, D3D12_GPU_VIRTUAL_ADDRESS,
        struct d3d12_gl_buffer_reference *);
HRESULT d3d12_gl_buffer_reference_acquire_aligned(struct d3d12_gl_device *, D3D12_GPU_VIRTUAL_ADDRESS,
        UINT, struct d3d12_gl_buffer_reference *);
HRESULT d3d12_gl_buffer_materialize(struct d3d12_gl_device *, const struct d3d12_gl_buffer_reference *,
        UINT, UINT, ID3D11Buffer **, UINT *);
HRESULT d3d12_gl_buffer_reference_read(struct d3d12_gl_device *, const struct d3d12_gl_buffer_reference *,
        UINT64, UINT64, void *);
HRESULT d3d12_gl_buffer_read(struct d3d12_gl_device *, const struct d3d12_gl_buffer_reference *, UINT64, UINT64, void *);
/* Reads bytes that the CPU has, and returns S_FALSE for bytes that only the GPU has (a read waits for it). */
HRESULT d3d12_gl_buffer_read_known(struct d3d12_gl_device *, const struct d3d12_gl_buffer_reference *, UINT64, UINT64, void *);
void d3d12_gl_buffer_reference_release(struct d3d12_gl_buffer_reference *);
BOOL d3d12_gl_buffer_reference_identity(struct d3d12_gl_device *, const struct d3d12_gl_buffer_reference *,
        UINT64 *, UINT64 *);
BOOL d3d12_gl_buffer_reference_unchanged(struct d3d12_gl_device *, const struct d3d12_gl_buffer_reference *,
        UINT64, UINT64, UINT64, UINT64 *);
/* A vertex or index buffer that a list binds. */
struct gl_vertex_binding
{
    D3D12_VERTEX_BUFFER_VIEW view;
    struct d3d12_gl_buffer_reference reference;
};
struct gl_index_binding
{
    D3D12_INDEX_BUFFER_VIEW view;
    struct d3d12_gl_buffer_reference reference;
};
void d3d12_gl_run_cache_destroy(struct d3d12_gl_device *);
void d3d12_gl_signal_worker_drain(struct d3d12_gl_device *);
void d3d12_gl_signal_worker_stop(struct d3d12_gl_device *);
void d3d12_gl_upload_mirrors_destroy(struct d3d12_gl_device *);
BOOL d3d12_gl_pipeline_order_dependent(struct d3d12_gl_device *, ID3D12PipelineState *);
void d3d12_gl_pipeline_hashes(ID3D12PipelineState *, UINT64 *, UINT64 *);
BOOL d3d12_gl_vertex_format_supported(DXGI_FORMAT);
BOOL d3d12_gl_texture_format_info(DXGI_FORMAT, BOOL *, BOOL *, BOOL *);
UINT d3d12_gl_wined3d_format(DXGI_FORMAT);
HRESULT d3d12_gl_uav_acquire_with_reference(struct d3d12_gl_device *, D3D12_GPU_VIRTUAL_ADDRESS,
        struct gl_view **, struct d3d12_gl_buffer_reference *);
void d3d12_gl_buffer_reference_invalidate(struct d3d12_gl_device *, const struct d3d12_gl_buffer_reference *, UINT64, UINT64);

#define D3D12_GL_MAX_ROOT_PARAMETERS 64
struct d3d12_gl_root_argument
{
    UINT constants[64];
    UINT64 constants_defined;
    struct d3d12_gl_buffer_reference cbv;
};

struct d3d12_gl_vertex_input
{
    UINT slot_mask;
    UINT extent[32];
    UINT step[32];
    BOOL per_instance[32];
};
HRESULT d3d12_gl_vertex_input_get(struct d3d12_gl_device *, ID3D12PipelineState *, struct d3d12_gl_vertex_input *);

#define D3D12_GL_MAX_SHADER_BINDINGS 16
#define D3D12_GL_MAX_FLAT_SELECTORS 4
enum d3d12_gl_descriptor_index_kind
{
    D3D12_GL_INDEX_FLAT,
    D3D12_GL_INDEX_CBV,
    D3D12_GL_INDEX_LITERAL,
};
struct d3d12_gl_shader_binding
{
    enum d3d12_gl_descriptor_index_kind index_kind;
    UINT cb_register, cb_space, cb_vec, cb_component;
    UINT literal;
    UINT flat_selector;
    INT addend;
    UINT srv_register_space, sampler_register_space, srv_base_register, sampler_base_register;
    UINT descriptor_count;
    D3D_SRV_DIMENSION srv_dimension;
    BOOL zero_is_null;
    BOOL samplerless;
};

/* One integer vertex attribute component that selects descriptors. A selector
 * the vertex stage consumes has the same value at every vertex of a primitive. */
struct d3d12_gl_flat_input
{
    UINT slot, offset, width, shift, mask;
    BOOL per_instance, vertex_stage;
    UINT step;
};

struct d3d12_gl_shader_specialization
{
    BOOL enabled;
    UINT input_slot, input_offset, input_width;
    UINT srv_register_space, sampler_register_space, srv_base_register, sampler_base_register;
    UINT descriptor_count;
    D3D_SRV_DIMENSION srv_dimension;
    BOOL zero_is_null;
    BOOL has_flat;
    /* Each flat selector is one integer vertex attribute component, shifted
     * right and masked as the vertex shader does; a binding of kind
     * D3D12_GL_INDEX_FLAT names its selector. input_slot, input_offset and
     * input_width describe selector zero. */
    UINT flat_count;
    struct d3d12_gl_flat_input flat_inputs[D3D12_GL_MAX_FLAT_SELECTORS];
    UINT binding_count;
    struct d3d12_gl_shader_binding bindings[D3D12_GL_MAX_SHADER_BINDINGS];
};
struct d3d12_gl_shader_guard
{
    UINT cb_register, cb_space, cb_vec, cb_component, mask;
};
struct d3d12_gl_vertex_shader_binding
{
    struct d3d12_gl_shader_binding resource;
    UINT guard_count;
    struct d3d12_gl_shader_guard guards[4];
};
struct d3d12_gl_vertex_specialization
{
    BOOL enabled;
    UINT binding_count;
    struct d3d12_gl_vertex_shader_binding bindings[D3D12_GL_MAX_SHADER_BINDINGS];
    UINT flat_count;
    struct d3d12_gl_flat_input flat_inputs[D3D12_GL_MAX_FLAT_SELECTORS];
};
struct vkd3d_shader_code;
HRESULT d3d12_gl_shader_specialize_vertex_fetch(const D3D12_SHADER_BYTECODE *, const D3D12_INPUT_LAYOUT_DESC *,
        struct d3d12_gl_vertex_specialization *, struct vkd3d_shader_code *);
HRESULT d3d12_gl_shader_specialize_flat_texture(const D3D12_SHADER_BYTECODE *, const D3D12_SHADER_BYTECODE *,
        const D3D12_INPUT_LAYOUT_DESC *, struct d3d12_gl_shader_specialization *, struct vkd3d_shader_code *);
HRESULT d3d12_gl_specialization_get(struct d3d12_gl_device *, ID3D12PipelineState *, struct d3d12_gl_shader_specialization *);
HRESULT d3d12_gl_graphics_table_binding_index(struct d3d12_gl_device *, ID3D12PipelineState *,
        ID3D12RootSignature *, BOOL, UINT, UINT *, UINT *);
HRESULT d3d12_gl_graphics_table_binding_slot(struct d3d12_gl_device *, ID3D12PipelineState *,
        ID3D12RootSignature *, UINT, BOOL, UINT, UINT *, UINT *);
HRESULT d3d12_gl_descriptor_index_evaluate(struct d3d12_gl_device *, ID3D12PipelineState *,
        ID3D12RootSignature *, const struct d3d12_gl_root_argument *, UINT, const UINT *, UINT *);

/* General root signatures, pipelines and binding (gl_general.c). */
enum d3d12_gl_stage
{
    D3D12_GL_STAGE_VS, D3D12_GL_STAGE_HS, D3D12_GL_STAGE_DS, D3D12_GL_STAGE_GS, D3D12_GL_STAGE_PS, D3D12_GL_STAGE_CS,
    D3D12_GL_STAGE_COUNT,
};
enum d3d12_gl_source
{
    D3D12_GL_SOURCE_NONE,
    D3D12_GL_SOURCE_TABLE,
    D3D12_GL_SOURCE_ROOT_CBV,
    D3D12_GL_SOURCE_ROOT_SRV,
    D3D12_GL_SOURCE_ROOT_UAV,
    D3D12_GL_SOURCE_ROOT_CONSTANTS,
    D3D12_GL_SOURCE_STATIC_SAMPLER,
};
struct d3d12_gl_general_range
{
    D3D12_DESCRIPTOR_RANGE_TYPE type;
    UINT space, base, count, offset;
};
struct d3d12_gl_general_parameter
{
    D3D12_ROOT_PARAMETER_TYPE type;
    D3D12_SHADER_VISIBILITY visibility;
    UINT space, reg, constant_count;
    UINT range_count;
    struct d3d12_gl_general_range *ranges;
};
struct d3d12_gl_general_root
{
    D3D12_ROOT_SIGNATURE_FLAGS flags;
    UINT parameter_count;
    struct d3d12_gl_general_parameter *parameters;
    UINT static_sampler_count;
    struct
    {
        UINT space, reg;
        D3D12_SHADER_VISIBILITY visibility;
        struct gl_sampler *state;
    } *static_samplers;
};
/* Elements "first" to "first + count - 1" of a descriptor array and where the first one's descriptor comes from;
 * those after it follow in the same table. */
struct d3d12_gl_general_segment
{
    UINT first, count;
    enum d3d12_gl_source source;
    UINT parameter, offset;
};
/* One Direct3D 11 slot of a stage and where its descriptor comes from. "parameter" is the root parameter
 * (or static sampler) index, "offset" the descriptor's index in a table, "size" a constant buffer's size and
 * "stride" a structured buffer's stride (0 for raw).
 * With "segments" the slot holds an element of a descriptor array instead, the one the value of node "node" of the
 * pipeline's index plan selects: register "base" is element 0 of "count". A descriptor of another dimension than
 * "resource_type" (enum vkd3d_shader_resource_type) counts as null, as elements outside the array and the segments do.
 * "window" slots from "slot" on hold elements then, one for an ordinary slot. With more, the shader uses the one whose
 * key, from word "key" of the stage's offset buffer on, is the value of the index. */
#define D3D12_GL_INDEX_WINDOW 8
struct d3d12_gl_general_binding
{
    D3D12_DESCRIPTOR_RANGE_TYPE type;
    UINT slot;
    enum d3d12_gl_source source;
    UINT parameter, offset, size, stride;
    BOOL counter;
    struct d3d12_gl_general_segment *segments;
    UINT segment_count, node, base, count, resource_type;
    UINT window, key;
    /* The elements to bind, ~0u for none. The device lock guards them. */
    UINT elements[D3D12_GL_INDEX_WINDOW];
};
#define D3D12_GL_OFFSET_WORDS 132
struct d3d12_gl_general_stage
{
    struct wined3d_shader *shader;
    UINT binding_count;
    struct d3d12_gl_general_binding *bindings;
    UINT cb_size[D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT];
    UINT constant_size[D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT];
    /* The Direct3D 11 buffers, which are filled, and their wined3d buffers, which are bound. */
    ID3D11Buffer *constant_buffers[D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT];
    struct wined3d_buffer *wined3d_constant_buffers[D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT];
    /* What each constant buffer holds, so that filling it with the same bytes is skipped: its constant_size
     * bytes, zero from constant_used on. NULL while the contents are not known (filled on the GPU). */
    BYTE *constant_shadow[D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT];
    UINT constant_used[D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT];
    /* The GPU bytes a constant buffer was last copied from ("bytes" is 0 for none), so that copying the same bytes again
     * is skipped. */
    struct { UINT64 id, serial, offset; UINT bytes; } constant_gpu[D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT];
    /* The constant buffer of what a draw's pieces change, in slot "offset_slot": word 0 is added to SV_InstanceID in a vertex
     * shader and word 1 to SV_PrimitiveID in a pixel shader (struct vkd3d_shader_system_value_offset_info), and the keys of
     * the windows are from word 4 on. NULL when the shader uses none of them. "offsets_system_value": it reads the
     * stage's system value. */
    ID3D11Buffer *offset_buffer;
    struct wined3d_buffer *wined3d_offset_buffer;
    UINT offset_slot, offset_values[D3D12_GL_OFFSET_WORDS];
    BOOL offsets_system_value, offsets_changed;
    /* How many slots of each kind the last binding set. */
    UINT srv_bound, sampler_bound, cb_bound;
};
struct d3d12_gl_general_pipeline
{
    BOOL compute;
    struct d3d12_gl_general_stage stages[D3D12_GL_STAGE_COUNT];
    struct wined3d_shader *stream_output;
    struct wined3d_vertex_declaration *input_layout;
    struct gl_state *rasterizer, *blend, *depth;
    UINT sample_mask, rt_count, rasterized_stream;
    /* Stream output: each buffer's stride and stream, and the vertices of each primitive written (0 when
     * the draw's topology decides). */
    UINT so_strides[D3D12_SO_BUFFER_SLOT_COUNT], so_streams[D3D12_SO_BUFFER_SLOT_COUNT], so_vertices;
    DXGI_FORMAT dsv_format;
    D3D12_PRIMITIVE_TOPOLOGY_TYPE topology_type;
    D3D12_INDEX_BUFFER_STRIP_CUT_VALUE strip_cut;
    /* The descriptor array indices that the CPU evaluates, or NULL. */
    struct d3d12_gl_index_plan *index;
    /* The same pipeline with one register for each slot where this one has windows, or NULL. Draws whose indices have one value
     * use it: it binds fewer textures and has no keys. */
    struct d3d12_gl_general_pipeline *narrow;
    /* The order of a draw's primitives changes nothing it writes: it only writes depth, which is the nearest (or farthest)
     * of them whatever their order. "unblended": the pipeline has no blending or logic operation. */
    BOOL order_free, unblended;
    /* The vertex shader reads SV_VertexID. */
    BOOL vertex_id;
    /* The pipeline with a register for each array element, made when a draw's index is in constant buffer memory that
     * only the GPU knows (d3d12_gl_general_elements()); "source" is the description it is made from. */
    struct gl_general_source *source;
    struct d3d12_gl_general_pipeline *elements;
    BOOL elements_tried;
    /* A draw has used it (d3d12_gl_device.new_pipelines). */
    BOOL drawn;
};
struct d3d12_gl_general_argument
{
    D3D12_GPU_DESCRIPTOR_HANDLE table;
    D3D12_GPU_VIRTUAL_ADDRESS address;
    UINT constants[64];
};
struct d3d12_gl_general_arguments
{
    struct d3d12_gl_general_argument parameters[D3D12_GL_MAX_ROOT_PARAMETERS];
};
HRESULT d3d12_gl_general_root_create(struct d3d12_gl_device *, const D3D12_ROOT_SIGNATURE_DESC *,
        struct d3d12_gl_general_root **);
void d3d12_gl_general_root_destroy(struct d3d12_gl_general_root *);
HRESULT d3d12_gl_general_graphics_create(struct d3d12_gl_device *, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *,
        const struct d3d12_gl_general_root *, struct d3d12_gl_general_pipeline **);
HRESULT d3d12_gl_general_compute_create(struct d3d12_gl_device *, const D3D12_COMPUTE_PIPELINE_STATE_DESC *,
        const struct d3d12_gl_general_root *, struct d3d12_gl_general_pipeline **);
void d3d12_gl_general_pipeline_destroy(struct d3d12_gl_general_pipeline *);
void d3d12_gl_general_bind_pipeline(struct d3d12_gl_device *, const struct d3d12_gl_general_pipeline *,
        const float blend_factor[4], UINT stencil_ref);
/* What a draw or dispatch writes through UAVs, for d3d12_gl_general_writes_finish() after it. */
struct d3d12_gl_general_writes
{
    UINT resource_count;
    ID3D12Resource *resources[D3D11_1_UAV_SLOT_COUNT];
    UINT address_count;
    D3D12_GPU_VIRTUAL_ADDRESS addresses[D3D11_1_UAV_SLOT_COUNT];
    UINT counter_count;
    struct gl_view *counter_views[D3D11_1_UAV_SLOT_COUNT];
    ID3D12Resource *counters[D3D11_1_UAV_SLOT_COUNT];
    UINT64 counter_offsets[D3D11_1_UAV_SLOT_COUNT];
};
/* A binding with segments binds its "elements". */
HRESULT d3d12_gl_general_bind_resources(struct d3d12_gl_device *, struct d3d12_gl_general_pipeline *,
        const struct d3d12_gl_general_root *, const struct d3d12_gl_general_arguments *,
        struct gl_view *const *rtvs, UINT, struct gl_view *dsv, struct d3d12_gl_general_writes *);
/* The element of its array that a binding with segments has for a value of its index, ~0u for none. */
UINT d3d12_gl_general_element(const struct d3d12_gl_general_binding *, UINT value);
/* Binds its element "window" to the slot of a texture, buffer, sampler or constant buffer binding with segments. */
HRESULT d3d12_gl_general_bind_element(struct d3d12_gl_device *, const struct d3d12_gl_general_root *,
        const struct d3d12_gl_general_arguments *, struct d3d12_gl_general_pipeline *, enum d3d12_gl_stage,
        const struct d3d12_gl_general_binding *, UINT window);
/* The key of a window's register; d3d12_gl_general_set_offsets() passes it on. */
void d3d12_gl_general_set_key(struct d3d12_gl_general_pipeline *, enum d3d12_gl_stage, UINT word, UINT value);
/* What the stages add to SV_InstanceID and SV_PrimitiveID. */
void d3d12_gl_general_set_offsets(struct d3d12_gl_device *, struct d3d12_gl_general_pipeline *, UINT instance,
        UINT primitive);
HRESULT d3d12_gl_general_find_source(const struct d3d12_gl_general_root *, enum d3d12_gl_stage,
        D3D12_DESCRIPTOR_RANGE_TYPE, UINT space, UINT reg, struct d3d12_gl_general_binding *);
/* NULL when there is none that works. */
struct d3d12_gl_general_pipeline *d3d12_gl_general_elements(struct d3d12_gl_device *, struct d3d12_gl_general_pipeline *);
void d3d12_gl_general_writes_finish(struct d3d12_gl_device *, struct d3d12_gl_general_writes *);
struct d3d12_gl_general_pipeline *d3d12_gl_pipeline_general(ID3D12PipelineState *);
struct d3d12_gl_general_root *d3d12_gl_root_general(ID3D12RootSignature *);
/* Descriptor arrays indexed by what the CPU can evaluate (gl_index.c). */
struct vkd3d_shader_descriptor_index_info;
struct vkd3d_shader_scan_signature_info;
struct vkd3d_shader_signature;
struct d3d12_gl_index_stage
{
    const struct vkd3d_shader_descriptor_index_info *info;
    const struct vkd3d_shader_scan_signature_info *signatures;
};
/* Makes the plan from the stages' scans (NULL "info" for none) and gives the bindings with segments, whose nodes are the
 * scans', the plan's. */
HRESULT d3d12_gl_index_plan_create(const struct d3d12_gl_general_root *, const D3D12_INPUT_LAYOUT_DESC *,
        const struct d3d12_gl_index_stage stages[D3D12_GL_STAGE_COUNT], struct d3d12_gl_general_pipeline *);
void d3d12_gl_index_plan_destroy(struct d3d12_gl_index_plan *);
/* The components of the input registers that d3d12_gl_index_plan_create() can give values. */
void d3d12_gl_index_input_masks(const struct vkd3d_shader_signature *, const D3D12_INPUT_LAYOUT_DESC *, UINT8 masks[32]);
/* The operands of an enum vkd3d_shader_index_op. */
UINT d3d12_gl_index_operand_count(UINT op);
BOOL d3d12_gl_index_varies(const struct d3d12_gl_index_plan *);
BOOL d3d12_gl_index_reads_constants(const struct d3d12_gl_index_plan *);
BOOL d3d12_gl_index_has_windows(const struct d3d12_gl_index_plan *);
struct gl_index_runs;
struct d3d12_gl_index_draw
{
    BOOL indexed;
    UINT count, instances, start, start_instance;
    INT base_vertex;
    D3D12_PRIMITIVE_TOPOLOGY topology;
    const struct gl_vertex_binding *vertex_buffers; /* 32 */
    const struct gl_index_binding *index_buffer;
    /* An occlusion or statistics query counts what the draw does. */
    BOOL counted;
    /* Filled by d3d12_gl_index_prepare(). */
    struct gl_index_runs *vertex_runs, *instance_runs;
    BOOL vertex_runs_cached;
    /* Every group of the pipeline's plan has one value: d3d12_gl_index_draw_narrow() draws it. */
    BOOL narrow;
};
/* Evaluates what a draw's (or with "draw" NULL a dispatch's) indices depend on. S_FALSE: something is in memory that only
 * the GPU knows, and "wait" is not set. */
HRESULT d3d12_gl_index_prepare(struct d3d12_gl_device *, struct d3d12_gl_general_pipeline *,
        const struct d3d12_gl_general_root *, const struct d3d12_gl_general_arguments *, struct d3d12_gl_index_draw *,
        BOOL wait);
/* Draws a prepared draw of a pipeline whose indices vary, in as many parts as they need, and binds its resources. */
HRESULT d3d12_gl_index_draw(struct d3d12_gl_device *, struct d3d12_gl_general_pipeline *,
        const struct d3d12_gl_general_root *, const struct d3d12_gl_general_arguments *, struct d3d12_gl_index_draw *,
        struct gl_view *const *rtvs, UINT rtv_count, struct gl_view *dsv);
/* As d3d12_gl_index_draw(), for a draw that is "narrow", with the pipeline's "narrow" form set. */
HRESULT d3d12_gl_index_draw_narrow(struct d3d12_gl_device *, struct d3d12_gl_general_pipeline *,
        const struct d3d12_gl_general_root *, const struct d3d12_gl_general_arguments *, struct d3d12_gl_index_draw *,
        struct gl_view *const *rtvs, UINT rtv_count, struct gl_view *dsv);
void d3d12_gl_index_draw_cleanup(struct d3d12_gl_index_draw *);
void d3d12_gl_index_cache_destroy(struct d3d12_gl_device *);
BOOL d3d12_gl_vertex_format_size(DXGI_FORMAT, UINT *size, UINT *alignment);

BOOL d3d12_gl_pipeline_tailored(ID3D12PipelineState *);
/* WINESKIN_D3D12_TAILORED=0 sends every command list to the general path. */
BOOL d3d12_gl_tailored_enabled(void);
BOOL d3d12_gl_root_tailored(ID3D12RootSignature *);

/* What the frontend creates and binds through wined3d directly (gl_wined3d.c). */
void d3d12_gl_device_objects_init(struct d3d12_gl_device *);
HRESULT d3d12_gl_sampler_create(struct d3d12_gl_device *, const D3D11_SAMPLER_DESC *, struct gl_sampler **);
const D3D11_SAMPLER_DESC *d3d12_gl_sampler_desc(const struct gl_sampler *);
void d3d12_gl_set_samplers(struct d3d12_gl_device *, enum d3d12_gl_stage, UINT, UINT, struct gl_sampler *const *);
static inline void d3d12_gl_sampler_release(struct gl_sampler *sampler) { if (sampler) IUnknown_Release((IUnknown *)sampler); }

/* Pipeline states: a pipeline has one reference on each of its own, and equal states are one object. A blend state is
 * for "rt_count" render targets, with or without a pixel shader. "code" is the vertex shader wined3d gets. Invalid
 * descriptions give E_INVALIDARG, those wined3d has no state for E_NOTIMPL. */
HRESULT d3d12_gl_blend_state_create(struct d3d12_gl_device *, const D3D12_BLEND_DESC *, UINT rt_count,
        BOOL pixel_shader, struct gl_state **);
HRESULT d3d12_gl_depth_stencil_state_create(struct d3d12_gl_device *, const D3D12_DEPTH_STENCIL_DESC *,
        struct gl_state **);
HRESULT d3d12_gl_rasterizer_state_create(struct d3d12_gl_device *, const D3D12_RASTERIZER_DESC *, struct gl_state **);
void d3d12_gl_state_release(struct gl_state *);
HRESULT d3d12_gl_input_layout_create(struct d3d12_gl_device *, const D3D12_INPUT_ELEMENT_DESC *, UINT count,
        const void *code, SIZE_T size, struct wined3d_vertex_declaration **);
void d3d12_gl_input_layout_release(struct wined3d_vertex_declaration *);
void d3d12_gl_set_blend_state(struct d3d12_gl_device *, struct gl_state *, const FLOAT factor[4], UINT sample_mask);
void d3d12_gl_set_depth_stencil_state(struct d3d12_gl_device *, struct gl_state *, UINT stencil_ref);
void d3d12_gl_set_rasterizer_state(struct d3d12_gl_device *, struct gl_state *);
void d3d12_gl_set_input_layout(struct d3d12_gl_device *, struct wined3d_vertex_declaration *);
void d3d12_gl_set_topology(struct d3d12_gl_device *, D3D12_PRIMITIVE_TOPOLOGY);
void d3d12_gl_set_viewports(struct d3d12_gl_device *, UINT, const D3D12_VIEWPORT *);
void d3d12_gl_set_scissor_rects(struct d3d12_gl_device *, UINT, const RECT *);
void d3d12_gl_set_strip_cut(struct d3d12_gl_device *, D3D12_INDEX_BUFFER_STRIP_CUT_VALUE);
void d3d12_gl_set_depth_bounds(struct d3d12_gl_device *, BOOL, FLOAT, FLOAT);
void d3d12_gl_clear_state(struct d3d12_gl_device *);
void d3d12_gl_reset_hidden_state(struct d3d12_gl_device *);

/* Buffer bindings. The wined3d buffer of a Direct3D 11 buffer is not referenced; it is NULL for NULL, and null
 * buffers unbind their slots. Constant buffers are bound whole, index buffers by their R16_UINT or R32_UINT
 * indices. Stream outputs set all D3D12_SO_BUFFER_SLOT_COUNT slots, "buffers" NULL unbinding them. */
struct wined3d_buffer *d3d12_gl_wined3d_buffer(struct d3d12_gl_device *, ID3D11Buffer *);
/* "bytes" for the whole buffer. */
#define D3D12_GL_WHOLE_BUFFER (~0u)
void d3d12_gl_buffer_update(struct d3d12_gl_device *, ID3D11Buffer *, UINT, UINT, const void *);
void d3d12_gl_buffer_copy(struct d3d12_gl_device *, ID3D11Buffer *, UINT, ID3D11Buffer *, UINT, UINT);
void d3d12_gl_copy_region(struct d3d12_gl_device *, ID3D11Resource *, UINT, UINT, UINT, UINT, ID3D11Resource *, UINT,
        const D3D11_BOX *);
void d3d12_gl_copy_whole(struct d3d12_gl_device *, ID3D11Resource *, ID3D11Resource *);
void d3d12_gl_resolve(struct d3d12_gl_device *, ID3D11Resource *, UINT, ID3D11Resource *, UINT, DXGI_FORMAT);
void d3d12_gl_update_texture(struct d3d12_gl_device *, ID3D11Resource *, UINT, const D3D11_BOX *, const void *, UINT64, UINT64);
HRESULT d3d12_gl_map_read(struct d3d12_gl_device *, ID3D11Resource *, UINT, D3D11_MAPPED_SUBRESOURCE *);
void d3d12_gl_unmap(struct d3d12_gl_device *, ID3D11Resource *, UINT);
void d3d12_gl_flush(struct d3d12_gl_device *);
HRESULT d3d12_gl_shader_create(struct d3d12_gl_device *, enum d3d12_gl_stage, const void *, SIZE_T,
        const D3D12_STREAM_OUTPUT_DESC *, struct wined3d_shader **);
void d3d12_gl_set_shader(struct d3d12_gl_device *, enum d3d12_gl_stage, struct wined3d_shader *);
HRESULT d3d12_gl_wined3d_query_create(struct d3d12_gl_device *, enum wined3d_query_type, struct wined3d_query **);
void d3d12_gl_wined3d_query_issue(struct d3d12_gl_device *, struct wined3d_query *, UINT);
HRESULT d3d12_gl_wined3d_query_get_data(struct wined3d_query *, void *, UINT, BOOL);
void d3d12_gl_draw(struct d3d12_gl_device *, UINT, UINT, UINT, UINT);
void d3d12_gl_draw_indexed(struct d3d12_gl_device *, UINT, UINT, UINT, INT, UINT);
void d3d12_gl_draw_indirect(struct d3d12_gl_device *, ID3D11Buffer *, UINT, BOOL);
void d3d12_gl_dispatch(struct d3d12_gl_device *, UINT, UINT, UINT);
void d3d12_gl_dispatch_indirect(struct d3d12_gl_device *, ID3D11Buffer *, UINT);
void d3d12_gl_set_constant_buffers(struct d3d12_gl_device *, enum d3d12_gl_stage, UINT, UINT,
        struct wined3d_buffer *const *);
void d3d12_gl_set_vertex_buffers(struct d3d12_gl_device *, UINT, UINT, ID3D11Buffer *const *, const UINT *strides,
        const UINT *offsets);
void d3d12_gl_set_index_buffer(struct d3d12_gl_device *, ID3D11Buffer *, DXGI_FORMAT, UINT offset);
void d3d12_gl_set_stream_outputs(struct d3d12_gl_device *, ID3D11Buffer *const *buffers, const UINT *offsets);

/* A view: a wined3d view and the Direct3D 11 description it is made from. Descriptors, command lists and the view
 * cache hold references to it. It stays in memory, and "resource" with it, as long as wined3d refers to the
 * wined3d view; "resource" itself is not referenced. */
enum d3d12_gl_view_kind { D3D12_GL_VIEW_SRV, D3D12_GL_VIEW_UAV, D3D12_GL_VIEW_RTV, D3D12_GL_VIEW_DSV };
struct gl_view
{
    IUnknown IUnknown_iface; /* First: a descriptor's object is cast to the view. */
    LONG refcount;
    enum d3d12_gl_view_kind kind;
    ID3D11Resource *resource;
    union
    {
        D3D11_SHADER_RESOURCE_VIEW_DESC srv;
        D3D11_UNORDERED_ACCESS_VIEW_DESC uav;
        D3D11_RENDER_TARGET_VIEW_DESC rtv;
        D3D11_DEPTH_STENCIL_VIEW_DESC dsv;
    } desc;
    union
    {
        struct wined3d_shader_resource_view *srv;
        struct wined3d_unordered_access_view *uav;
        struct wined3d_rendertarget_view *rtv; /* Render target and depth-stencil views. */
    } wined3d;
};
/* "desc" is the Direct3D 11 description of the kind. A shader resource view may have a component mapping (four
 * bytes) and a minimum level of detail. */
HRESULT d3d12_gl_view_create(struct d3d12_gl_device *, enum d3d12_gl_view_kind, ID3D11Resource *, const void *desc,
        SIZE_T size, const BYTE *mapping, FLOAT min_lod, struct gl_view **);
static inline void d3d12_gl_view_addref(struct gl_view *view) { if (view) IUnknown_AddRef(&view->IUnknown_iface); }
static inline void d3d12_gl_view_release(struct gl_view *view) { if (view) IUnknown_Release(&view->IUnknown_iface); }
/* Null views unbind their slots, and clears of null views do nothing. Render targets past "rtv_count" are unbound;
 * without rectangles a clear is of the whole view. */
void d3d12_gl_set_render_targets(struct d3d12_gl_device *, UINT rtv_count, struct gl_view *const *rtvs,
        struct gl_view *dsv);
void d3d12_gl_set_shader_resources(struct d3d12_gl_device *, enum d3d12_gl_stage, UINT, UINT, struct gl_view *const *);
/* "counters" holds a value for the hidden counter of each view, ~0 to keep the one it has; NULL keeps all. */
void d3d12_gl_set_compute_uavs(struct d3d12_gl_device *, UINT, UINT, struct gl_view *const *, const UINT *counters);
void d3d12_gl_set_render_targets_and_uavs(struct d3d12_gl_device *, UINT rtv_count, struct gl_view *const *rtvs,
        struct gl_view *dsv, UINT uav_start, UINT uav_count, struct gl_view *const *uavs, const UINT *counters);
void d3d12_gl_clear_render_target(struct d3d12_gl_device *, struct gl_view *, const FLOAT color[4], const RECT *rects,
        UINT rect_count);
void d3d12_gl_clear_depth_stencil(struct d3d12_gl_device *, struct gl_view *, D3D12_CLEAR_FLAGS, FLOAT depth,
        UINT8 stencil, const RECT *rects, UINT rect_count);
/* "values" are four integers, or the bits of four floats. */
void d3d12_gl_clear_uav(struct d3d12_gl_device *, struct gl_view *, BOOL uint, const UINT values[4]);
/* The hidden counter of an unordered access view: any value, and its copy into a buffer. */
void d3d12_gl_set_uav_counter(struct d3d12_gl_device *, struct gl_view *, UINT value);
void d3d12_gl_copy_uav_counter(struct d3d12_gl_device *, ID3D11Buffer *, UINT offset, struct gl_view *);

/* Reused views (gl_view_cache.c). A view has a component mapping and a minimum level of detail of its own; "desc" is its
 * Direct3D 11 description, every byte of which counts. */
struct gl_view *d3d12_gl_view_cache_get(struct d3d12_gl_device *, enum d3d12_gl_view_kind, ID3D11Resource *, const void *,
        SIZE_T, const BYTE *, FLOAT);
void d3d12_gl_view_cache_put(struct d3d12_gl_device *, enum d3d12_gl_view_kind, ID3D11Resource *, const void *,
        SIZE_T, const BYTE *, FLOAT, struct gl_view *);
void d3d12_gl_view_cache_purge(struct d3d12_gl_device *, ID3D11Resource *);
void d3d12_gl_view_cache_destroy(struct d3d12_gl_device *);

/* Queries and command signatures (gl_query.c). */
HRESULT d3d12_gl_query_heap_create(struct d3d12_gl_device *, const D3D12_QUERY_HEAP_DESC *, REFIID, void **);
HRESULT d3d12_gl_query_validate(struct d3d12_gl_device *, ID3D12QueryHeap *, D3D12_QUERY_TYPE, UINT, UINT, BOOL);
HRESULT d3d12_gl_query_begin(struct d3d12_gl_device *, ID3D12QueryHeap *, D3D12_QUERY_TYPE, UINT);
HRESULT d3d12_gl_query_end(struct d3d12_gl_device *, ID3D12QueryHeap *, D3D12_QUERY_TYPE, UINT);
void d3d12_gl_query_so_record(struct d3d12_gl_device *, UINT stream, UINT64 written, UINT64 needed);
HRESULT d3d12_gl_query_resolve_validate(struct d3d12_gl_device *, ID3D12QueryHeap *, D3D12_QUERY_TYPE, UINT, UINT,
        ID3D12Resource *, UINT64);
HRESULT d3d12_gl_query_resolve(struct d3d12_gl_device *, ID3D12QueryHeap *, D3D12_QUERY_TYPE, UINT, UINT,
        ID3D12Resource *, UINT64);
HRESULT d3d12_gl_timestamp_frequency(struct d3d12_gl_device *, UINT64 *);
HRESULT d3d12_gl_clock_calibration(struct d3d12_gl_device *, UINT64 *, UINT64 *);
HRESULT d3d12_gl_command_signature_create(struct d3d12_gl_device *, const D3D12_COMMAND_SIGNATURE_DESC *,
        ID3D12RootSignature *, REFIID, void **);
const D3D12_COMMAND_SIGNATURE_DESC *d3d12_gl_command_signature_desc(ID3D12CommandSignature *);
void d3d12_gl_command_signature_internal_addref(ID3D12CommandSignature *);
void d3d12_gl_command_signature_internal_release(ID3D12CommandSignature *);
UINT d3d12_gl_indirect_argument_size(const D3D12_INDIRECT_ARGUMENT_DESC *);
HRESULT d3d12_gl_buffer_write(struct d3d12_gl_device *, D3D12_GPU_VIRTUAL_ADDRESS, const void *, UINT64);

HRESULT d3d12_gl_device_create(IUnknown *adapter, D3D_FEATURE_LEVEL level, REFIID iid, void **out);
HRESULT d3d12_gl_queue_create(struct d3d12_gl_device *device,
        const D3D12_COMMAND_QUEUE_DESC *desc, REFIID iid, void **out);
HRESULT d3d12_gl_fence_create(struct d3d12_gl_device *device,
        UINT64 value, D3D12_FENCE_FLAGS flags, REFIID iid, void **out);
HRESULT d3d12_gl_allocator_create(struct d3d12_gl_device *device,
        D3D12_COMMAND_LIST_TYPE type, REFIID iid, void **out);
HRESULT d3d12_gl_list_create(struct d3d12_gl_device *device,
        UINT node_mask, D3D12_COMMAND_LIST_TYPE type, ID3D12CommandAllocator *allocator,
        ID3D12PipelineState *pipeline, REFIID iid, void **out);
HRESULT d3d12_gl_list_create_closed(struct d3d12_gl_device *, UINT,
        D3D12_COMMAND_LIST_TYPE, REFIID, void **);

HRESULT d3d12_gl_resource_create(struct d3d12_gl_device *, const D3D12_HEAP_PROPERTIES *, D3D12_HEAP_FLAGS,
        const D3D12_RESOURCE_DESC *, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE *, REFIID, void **);
HRESULT d3d12_gl_heap_create(struct d3d12_gl_device *, const D3D12_DESCRIPTOR_HEAP_DESC *, REFIID, void **);
UINT d3d12_gl_descriptor_size(D3D12_DESCRIPTOR_HEAP_TYPE);
HRESULT d3d12_gl_create_rtv(struct d3d12_gl_device *, ID3D12Resource *, const D3D12_RENDER_TARGET_VIEW_DESC *,
        D3D12_CPU_DESCRIPTOR_HANDLE);
HRESULT d3d12_gl_rtv_acquire(struct d3d12_gl_device *, D3D12_CPU_DESCRIPTOR_HANDLE, struct gl_view **);
HRESULT d3d12_gl_dsv_acquire(struct d3d12_gl_device *, D3D12_CPU_DESCRIPTOR_HANDLE, struct gl_view **);
HRESULT d3d12_gl_create_dsv(struct d3d12_gl_device *, ID3D12Resource *, const D3D12_DEPTH_STENCIL_VIEW_DESC *,
        D3D12_CPU_DESCRIPTOR_HANDLE);
HRESULT d3d12_gl_validate_depth_attachment(struct d3d12_gl_device *, ID3D12PipelineState *, const struct gl_view *);
HRESULT d3d12_gl_pipeline_bind_depth(struct d3d12_gl_device *, ID3D12PipelineState *, UINT);
HRESULT d3d12_gl_validate_copy_texture(struct d3d12_gl_device *, const D3D12_TEXTURE_COPY_LOCATION *,
        UINT, UINT, UINT, const D3D12_TEXTURE_COPY_LOCATION *, const D3D12_BOX *);
HRESULT d3d12_gl_copy_texture(struct d3d12_gl_device *, const D3D12_TEXTURE_COPY_LOCATION *,
        UINT, UINT, UINT, const D3D12_TEXTURE_COPY_LOCATION *, const D3D12_BOX *);
HRESULT d3d12_gl_transition_resource(struct d3d12_gl_device *, const D3D12_RESOURCE_TRANSITION_BARRIER *, BOOL);
void d3d12_gl_footprints(const D3D12_RESOURCE_DESC *, UINT, UINT, UINT64,
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT *, UINT *, UINT64 *, UINT64 *);
HRESULT d3d12_gl_root_create(struct d3d12_gl_device *, UINT, const void *, SIZE_T, REFIID, void **);
HRESULT d3d12_gl_pipeline_create(struct d3d12_gl_device *, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *, REFIID, void **);
HRESULT d3d12_gl_root_validate(struct d3d12_gl_device *, ID3D12RootSignature *);
HRESULT d3d12_gl_pipeline_validate(struct d3d12_gl_device *, ID3D12PipelineState *);
HRESULT d3d12_gl_pipeline_bind(struct d3d12_gl_device *, ID3D12PipelineState *);
BOOL d3d12_gl_pipeline_depth_bounds_enabled(ID3D12PipelineState *);
HRESULT d3d12_gl_validate_draw(struct d3d12_gl_device *, ID3D12PipelineState *, ID3D12RootSignature *,
        D3D12_PRIMITIVE_TOPOLOGY);
HRESULT d3d12_gl_pipeline_stream_create(struct d3d12_gl_device *, const D3D12_PIPELINE_STATE_STREAM_DESC *, REFIID, void **);
HRESULT d3d12_gl_pipeline_library_create(struct d3d12_gl_device *, const void *, SIZE_T, REFIID, void **);
HRESULT d3d12_gl_compute_pipeline_create(struct d3d12_gl_device *, const D3D12_COMPUTE_PIPELINE_STATE_DESC *, REFIID, void **);
HRESULT d3d12_gl_compute_root_validate(struct d3d12_gl_device *, ID3D12RootSignature *, UINT);
HRESULT d3d12_gl_validate_dispatch(struct d3d12_gl_device *, ID3D12PipelineState *, ID3D12RootSignature *,
        const struct gl_view *);
HRESULT d3d12_gl_compute_bind(struct d3d12_gl_device *, ID3D12PipelineState *, struct gl_view *);
HRESULT d3d12_gl_uav_acquire(struct d3d12_gl_device *, D3D12_GPU_VIRTUAL_ADDRESS, struct gl_view **);
HRESULT d3d12_gl_validate_copy_buffer(struct d3d12_gl_device *, ID3D12Resource *, UINT64,
        ID3D12Resource *, UINT64, UINT64);
HRESULT d3d12_gl_copy_buffer(struct d3d12_gl_device *, ID3D12Resource *, UINT64,
        ID3D12Resource *, UINT64, UINT64);
HRESULT d3d12_gl_copy_resource(struct d3d12_gl_device *, ID3D12Resource *, ID3D12Resource *, BOOL);
HRESULT d3d12_gl_uav_barrier(struct d3d12_gl_device *, ID3D12Resource *, BOOL);
HRESULT d3d12_gl_private_get(const void *owner, REFGUID guid, UINT *size, void *data);
HRESULT d3d12_gl_private_set(const void *owner, REFGUID guid, UINT size, const void *data);
HRESULT d3d12_gl_private_set_interface(const void *owner, REFGUID guid, const IUnknown *object);
HRESULT d3d12_gl_private_set_name(const void *owner, const WCHAR *name);
void d3d12_gl_private_destroy(const void *owner);
HRESULT d3d12_gl_resolve_subresource(struct d3d12_gl_device *, ID3D12Resource *, UINT, ID3D12Resource *, UINT,
        DXGI_FORMAT, BOOL);
HRESULT d3d12_gl_resolve_region(struct d3d12_gl_device *, ID3D12Resource *, UINT, UINT, UINT, ID3D12Resource *, UINT,
        const D3D12_RECT *, DXGI_FORMAT, D3D12_RESOLVE_MODE, BOOL);
void d3d12_gl_resolve_destroy(struct d3d12_gl_device *);
HRESULT d3d12_gl_dsv_read_only(struct d3d12_gl_device *, const struct gl_view *, D3D12_RENDER_PASS_FLAGS,
        struct gl_view **);
/* D3D11On12 (gl_device.c, gl_queue.c, gl_resource.c). */
ID3DDeviceContextState *d3d12_gl_on12_enter(struct d3d12_gl_device *);
void d3d12_gl_on12_leave(struct d3d12_gl_device *, ID3DDeviceContextState *);
HRESULT d3d12_gl_queue_attach_on12(struct d3d12_gl_device *, IUnknown *);
BOOL d3d12_gl_queues_resume_on12(struct d3d12_gl_device *);
HRESULT d3d12_gl_resource_wrap(struct d3d12_gl_device *, IUnknown *, const D3D11_RESOURCE_FLAGS *, REFIID, void **);
void d3d12_gl_wrapped_written(struct d3d12_gl_device *, ID3D11Resource *const *, UINT);
void d3d12_gl_wrapped_destroy(struct d3d12_gl_device *);
HRESULT d3d12_gl_aliasing_barrier(struct d3d12_gl_device *, ID3D12Resource *, ID3D12Resource *, BOOL);
HRESULT d3d12_gl_memory_heap_create(struct d3d12_gl_device *, const D3D12_HEAP_DESC *, REFIID, void **);
HRESULT d3d12_gl_existing_heap_create(struct d3d12_gl_device *, void *, SIZE_T, BOOL, REFIID, void **);
HRESULT d3d12_gl_placed_resource_create(struct d3d12_gl_device *, ID3D12Heap *, UINT64,
        const D3D12_RESOURCE_DESC *, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE *, REFIID, void **);
void d3d12_gl_allocation_info(UINT, UINT, const D3D12_RESOURCE_DESC *,
        D3D12_RESOURCE_ALLOCATION_INFO *, D3D12_RESOURCE_ALLOCATION_INFO1 *);
HRESULT d3d12_gl_texture_acquire(struct d3d12_gl_device *, ID3D12Resource *, ID3D11Texture2D **);
HRESULT d3d12_gl_descriptor_heap_validate(struct d3d12_gl_device *, ID3D12DescriptorHeap *, D3D12_DESCRIPTOR_HEAP_TYPE);
HRESULT d3d12_gl_descriptor_handle_validate(struct d3d12_gl_device *, ID3D12DescriptorHeap *,
        D3D12_DESCRIPTOR_HEAP_TYPE, D3D12_GPU_DESCRIPTOR_HANDLE);
HRESULT d3d12_gl_srv_acquire(struct d3d12_gl_device *, ID3D12DescriptorHeap *, D3D12_GPU_DESCRIPTOR_HANDLE,
        struct gl_view **);
HRESULT d3d12_gl_sampler_acquire(struct d3d12_gl_device *, ID3D12DescriptorHeap *, D3D12_GPU_DESCRIPTOR_HANDLE,
        struct gl_sampler **);
HRESULT d3d12_gl_create_srv(struct d3d12_gl_device *, ID3D12Resource *, const D3D12_SHADER_RESOURCE_VIEW_DESC *,
        D3D12_CPU_DESCRIPTOR_HANDLE);
HRESULT d3d12_gl_create_uav(struct d3d12_gl_device *, ID3D12Resource *, ID3D12Resource *,
        const D3D12_UNORDERED_ACCESS_VIEW_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE);
HRESULT d3d12_gl_create_cbv(struct d3d12_gl_device *, const D3D12_CONSTANT_BUFFER_VIEW_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE);
HRESULT d3d12_gl_create_sampler(struct d3d12_gl_device *, const D3D12_SAMPLER_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE);
HRESULT d3d12_gl_copy_descriptors(struct d3d12_gl_device *, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE *, const UINT *,
        UINT, const D3D12_CPU_DESCRIPTOR_HANDLE *, const UINT *, D3D12_DESCRIPTOR_HEAP_TYPE);
/* What a descriptor in a shader-visible heap holds. "object" is a referenced
 * struct gl_view or struct gl_sampler, NULL for a constant buffer view or a null descriptor. "counter" is a UAV's
 * counter resource (not referenced) or NULL. */
struct d3d12_gl_descriptor_value
{
    D3D12_DESCRIPTOR_RANGE_TYPE type;
    BOOL null;
    IUnknown *object;
    D3D12_GPU_VIRTUAL_ADDRESS cbv_address;
    UINT cbv_size;
    ID3D12Resource *counter;
    UINT64 counter_offset;
    /* The viewed resource of a SRV or UAV (not referenced; it may be released
     * while the descriptor stays), NULL otherwise. */
    ID3D12Resource *resource;
};
HRESULT d3d12_gl_descriptor_read(struct d3d12_gl_device *, D3D12_GPU_DESCRIPTOR_HANDLE, D3D12_DESCRIPTOR_HEAP_TYPE,
        struct d3d12_gl_descriptor_value *);
void d3d12_gl_descriptor_value_cleanup(struct d3d12_gl_descriptor_value *);
/* Called before each ExecuteCommandLists() executes: the bytes of CPU-visible memory
 * its lists read through Direct3D 11 copies are uploaded once each for the submission,
 * when the commands bind them. The program may not write memory the GPU may still
 * read, so it holds still from the call on. */
void d3d12_gl_sync_upload_heaps(struct d3d12_gl_device *);
BOOL d3d12_gl_buffer_alive(struct d3d12_gl_device *, ID3D12Resource *);
void d3d12_gl_resource_attach_swapchain(ID3D12Resource *, IUnknown *);
void d3d12_gl_resource_detach_swapchain(ID3D12Resource *);
void d3d12_gl_resource_hold(ID3D12Resource *);
void d3d12_gl_resource_drop(ID3D12Resource *);
HRESULT d3d12_gl_buffer_gpu_copy(struct d3d12_gl_device *, const struct d3d12_gl_buffer_reference *, ID3D11Buffer **, UINT *);
HRESULT d3d12_gl_buffer_gpu_copy_range(struct d3d12_gl_device *, const struct d3d12_gl_buffer_reference *, UINT64,
        ID3D11Buffer **, UINT *);
/* Called after a GPU command wrote "resource" through its Direct3D 11 objects:
 * CPU-visible memory receives the GPU copy's contents and cached GPU buffer
 * contents are dropped. */
void d3d12_gl_resource_gpu_written(struct d3d12_gl_device *, ID3D12Resource *);
struct gl_readback *d3d12_gl_readbacks_take(struct d3d12_gl_device *);
void d3d12_gl_readbacks_complete(struct gl_readback *);
BOOL d3d12_gl_readback_callback(struct d3d12_gl_device *, ID3D12Resource *, UINT64, void (*)(void *, BYTE *), void *);
/* The same for "size" bytes of buffer memory at a GPU virtual address. */
void d3d12_gl_buffer_gpu_written(struct d3d12_gl_device *, D3D12_GPU_VIRTUAL_ADDRESS, UINT64);
HRESULT d3d12_gl_reserved_resource_create(struct d3d12_gl_device *, const D3D12_RESOURCE_DESC *,
        D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE *, REFIID, void **);
void d3d12_gl_resource_tiling(struct d3d12_gl_device *, ID3D12Resource *, UINT *, D3D12_PACKED_MIP_INFO *,
        D3D12_TILE_SHAPE *, UINT *, UINT, D3D12_SUBRESOURCE_TILING *);
void d3d12_gl_custom_heap_properties(struct d3d12_gl_device *, D3D12_HEAP_TYPE, D3D12_HEAP_PROPERTIES *);
HRESULT d3d12_gl_graphics_table_validate(struct d3d12_gl_device *, ID3D12RootSignature *, UINT, D3D12_DESCRIPTOR_HEAP_TYPE *);
BOOL d3d12_gl_graphics_uses_tables(struct d3d12_gl_device *, ID3D12RootSignature *);
HRESULT d3d12_gl_root_constants_validate(struct d3d12_gl_device *, ID3D12RootSignature *, UINT, UINT, UINT);
HRESULT d3d12_gl_root_cbv_validate(struct d3d12_gl_device *, ID3D12RootSignature *, UINT);
HRESULT d3d12_gl_graphics_arguments_validate(struct d3d12_gl_device *, ID3D12PipelineState *, ID3D12RootSignature *,
        const struct d3d12_gl_root_argument *);
HRESULT d3d12_gl_graphics_bind_constants(struct d3d12_gl_device *, ID3D12PipelineState *, ID3D12RootSignature *,
        const struct d3d12_gl_root_argument *);
HRESULT d3d12_gl_graphics_bind_vertex_resources(struct d3d12_gl_device *, ID3D12PipelineState *, ID3D12RootSignature *,
        const struct d3d12_gl_root_argument *, ID3D12DescriptorHeap *, ID3D12DescriptorHeap *,
        const D3D12_GPU_DESCRIPTOR_HANDLE *, const BOOL *, const UINT *);
BOOL d3d12_gl_pipeline_uses_tables(struct d3d12_gl_device *, ID3D12PipelineState *);
HRESULT d3d12_gl_graphics_table_binding(struct d3d12_gl_device *, ID3D12PipelineState *, ID3D12RootSignature *, BOOL, UINT *, UINT *);
HRESULT d3d12_gl_fences_set_event(struct d3d12_gl_device *, ID3D12Fence *const *, const UINT64 *, UINT,
        D3D12_MULTIPLE_FENCE_WAIT_FLAGS, HANDLE);
HRESULT d3d12_gl_queue_present(ID3D12CommandQueue *, HRESULT (*)(IUnknown *, UINT, UINT), IUnknown *, UINT, UINT);
HRESULT d3d12_gl_swapchain_create(struct d3d12_gl_device *, ID3D12CommandQueue *, IDXGIFactory *, HWND,
        const DXGI_SWAP_CHAIN_DESC1 *, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *, IDXGIOutput *, IDXGISwapChain1 **);

#endif
