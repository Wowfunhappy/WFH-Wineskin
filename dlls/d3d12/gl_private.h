/* Experimental D3D12 frontend for WineD3D's OpenGL/OpenCL backend. */
#ifndef __WINE_D3D12_GL_PRIVATE_H
#define __WINE_D3D12_GL_PRIVATE_H

#define COBJMACROS
#include <stdarg.h>
#include "windows.h"
#include "d3d11.h"
#include "d3d12.h"
#include "dxgi1_2.h"

struct gl_fence;
struct gl_buffer_storage;
struct gl_buffer_cache_entry;
struct gl_run_cache;
struct gl_signal_worker;
struct gl_upload_mirrors;

struct d3d12_gl_device
{
    ID3D12Device2 ID3D12Device_iface;
    LONG refcount;
    ID3D11Device *d3d11_device;
    ID3D11DeviceContext *d3d11_context;
    CRITICAL_SECTION mutex;
    HRESULT removed_reason;
    LUID adapter_luid;
    struct d3d12_gl_heap *descriptor_heaps;
    struct gl_resource *buffers;
    UINT64 next_gpu_address;
    struct gl_fence *fences;
    UINT64 next_descriptor_address;
    struct gl_buffer_cache_entry *buffer_cache_head, *buffer_cache_tail;
    SIZE_T buffer_cache_bytes, buffer_cache_budget;
    UINT64 buffer_cache_hits, buffer_cache_reads;
    BOOL buffer_cache_initialized;
    UINT64 next_storage_id;
    struct gl_run_cache *run_cache;
    struct gl_signal_worker *signal_worker;
    struct gl_upload_mirrors *upload_mirrors;
    /* What the executing command list has bound natively, so that binding the
     * same views again is skipped. Not references: a bound view stays alive. */
    BOOL vertex_resources_bound, pixel_resources_known;
    void *pixel_views[16], *pixel_samplers[16];
};

void d3d12_gl_device_mark_removed_at(struct d3d12_gl_device *, HRESULT, const char *, unsigned int);
#define d3d12_gl_device_mark_removed(device, reason) d3d12_gl_device_mark_removed_at(device, reason, __func__, __LINE__)
void d3d12_gl_target_dump_present(void);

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
    /* resource traffic */
    UINT pipelines_created, pipelines_rejected, textures_created, buffers_created, views_created, descriptor_copies;
    UINT texture_uploads, texture_readbacks, buffer_copies, resource_copies;
    UINT64 texture_upload_bytes, buffer_copy_bytes, texture_bytes_created;
    LONGLONG pipeline_create_ticks, pipeline_create_max;
    /* fences */
    UINT signals, signals_completed, pending_max, fence_waits;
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
void d3d12_gl_buffer_reference_release(struct d3d12_gl_buffer_reference *);
BOOL d3d12_gl_buffer_reference_identity(struct d3d12_gl_device *, const struct d3d12_gl_buffer_reference *,
        UINT64 *, UINT64 *);
BOOL d3d12_gl_buffer_reference_unchanged(struct d3d12_gl_device *, const struct d3d12_gl_buffer_reference *,
        UINT64, UINT64, UINT64, UINT64 *);
void d3d12_gl_run_cache_destroy(struct d3d12_gl_device *);
void d3d12_gl_signal_worker_stop(struct d3d12_gl_device *);
void d3d12_gl_upload_mirrors_destroy(struct d3d12_gl_device *);
BOOL d3d12_gl_pipeline_order_dependent(struct d3d12_gl_device *, ID3D12PipelineState *);
void d3d12_gl_pipeline_hashes(ID3D12PipelineState *, UINT64 *, UINT64 *);
BOOL d3d12_gl_vertex_format_supported(DXGI_FORMAT);
BOOL d3d12_gl_texture_format_info(DXGI_FORMAT, BOOL *, BOOL *, BOOL *);
HRESULT d3d12_gl_uav_acquire_with_reference(struct d3d12_gl_device *, D3D12_GPU_VIRTUAL_ADDRESS,
        ID3D11UnorderedAccessView **, struct d3d12_gl_buffer_reference *);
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

HRESULT d3d12_gl_resource_create(struct d3d12_gl_device *, const D3D12_HEAP_PROPERTIES *, D3D12_HEAP_FLAGS,
        const D3D12_RESOURCE_DESC *, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE *, REFIID, void **);
HRESULT d3d12_gl_heap_create(struct d3d12_gl_device *, const D3D12_DESCRIPTOR_HEAP_DESC *, REFIID, void **);
UINT d3d12_gl_descriptor_size(D3D12_DESCRIPTOR_HEAP_TYPE);
HRESULT d3d12_gl_create_rtv(struct d3d12_gl_device *, ID3D12Resource *, const D3D12_RENDER_TARGET_VIEW_DESC *,
        D3D12_CPU_DESCRIPTOR_HANDLE);
HRESULT d3d12_gl_rtv_acquire(struct d3d12_gl_device *, D3D12_CPU_DESCRIPTOR_HANDLE, ID3D11RenderTargetView **);
HRESULT d3d12_gl_dsv_acquire(struct d3d12_gl_device *, D3D12_CPU_DESCRIPTOR_HANDLE, ID3D11DepthStencilView **);
HRESULT d3d12_gl_create_dsv(struct d3d12_gl_device *, ID3D12Resource *, const D3D12_DEPTH_STENCIL_VIEW_DESC *,
        D3D12_CPU_DESCRIPTOR_HANDLE);
HRESULT d3d12_gl_validate_depth_attachment(struct d3d12_gl_device *, ID3D12PipelineState *, ID3D11DepthStencilView *);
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
HRESULT d3d12_gl_validate_draw(struct d3d12_gl_device *, ID3D12PipelineState *, ID3D12RootSignature *,
        D3D12_PRIMITIVE_TOPOLOGY);
HRESULT d3d12_gl_compute_pipeline_create(struct d3d12_gl_device *, const D3D12_COMPUTE_PIPELINE_STATE_DESC *, REFIID, void **);
HRESULT d3d12_gl_compute_root_validate(struct d3d12_gl_device *, ID3D12RootSignature *, UINT);
HRESULT d3d12_gl_validate_dispatch(struct d3d12_gl_device *, ID3D12PipelineState *, ID3D12RootSignature *,
        ID3D11UnorderedAccessView *);
HRESULT d3d12_gl_compute_bind(struct d3d12_gl_device *, ID3D12PipelineState *, ID3D11UnorderedAccessView *);
HRESULT d3d12_gl_uav_acquire(struct d3d12_gl_device *, D3D12_GPU_VIRTUAL_ADDRESS, ID3D11UnorderedAccessView **);
HRESULT d3d12_gl_validate_copy_buffer(struct d3d12_gl_device *, ID3D12Resource *, UINT64,
        ID3D12Resource *, UINT64, UINT64);
HRESULT d3d12_gl_copy_buffer(struct d3d12_gl_device *, ID3D12Resource *, UINT64,
        ID3D12Resource *, UINT64, UINT64);
HRESULT d3d12_gl_copy_resource(struct d3d12_gl_device *, ID3D12Resource *, ID3D12Resource *, BOOL);
HRESULT d3d12_gl_uav_barrier(struct d3d12_gl_device *, ID3D12Resource *, BOOL);
HRESULT d3d12_gl_aliasing_barrier(struct d3d12_gl_device *, ID3D12Resource *, ID3D12Resource *, BOOL);
HRESULT d3d12_gl_memory_heap_create(struct d3d12_gl_device *, const D3D12_HEAP_DESC *, REFIID, void **);
HRESULT d3d12_gl_placed_resource_create(struct d3d12_gl_device *, ID3D12Heap *, UINT64,
        const D3D12_RESOURCE_DESC *, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE *, REFIID, void **);
void d3d12_gl_allocation_info(UINT, UINT, const D3D12_RESOURCE_DESC *, D3D12_RESOURCE_ALLOCATION_INFO *);
HRESULT d3d12_gl_texture_acquire(struct d3d12_gl_device *, ID3D12Resource *, ID3D11Texture2D **);
HRESULT d3d12_gl_descriptor_heap_validate(struct d3d12_gl_device *, ID3D12DescriptorHeap *, D3D12_DESCRIPTOR_HEAP_TYPE);
HRESULT d3d12_gl_descriptor_handle_validate(struct d3d12_gl_device *, ID3D12DescriptorHeap *,
        D3D12_DESCRIPTOR_HEAP_TYPE, D3D12_GPU_DESCRIPTOR_HANDLE);
HRESULT d3d12_gl_srv_acquire(struct d3d12_gl_device *, ID3D12DescriptorHeap *, D3D12_GPU_DESCRIPTOR_HANDLE,
        ID3D11ShaderResourceView **);
HRESULT d3d12_gl_sampler_acquire(struct d3d12_gl_device *, ID3D12DescriptorHeap *, D3D12_GPU_DESCRIPTOR_HANDLE,
        ID3D11SamplerState **);
HRESULT d3d12_gl_create_srv(struct d3d12_gl_device *, ID3D12Resource *, const D3D12_SHADER_RESOURCE_VIEW_DESC *,
        D3D12_CPU_DESCRIPTOR_HANDLE);
HRESULT d3d12_gl_create_uav(struct d3d12_gl_device *, ID3D12Resource *, ID3D12Resource *,
        const D3D12_UNORDERED_ACCESS_VIEW_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE);
HRESULT d3d12_gl_create_cbv(struct d3d12_gl_device *, const D3D12_CONSTANT_BUFFER_VIEW_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE);
HRESULT d3d12_gl_create_sampler(struct d3d12_gl_device *, const D3D12_SAMPLER_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE);
HRESULT d3d12_gl_copy_descriptors(struct d3d12_gl_device *, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE *, const UINT *,
        UINT, const D3D12_CPU_DESCRIPTOR_HANDLE *, const UINT *, D3D12_DESCRIPTOR_HEAP_TYPE);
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
HRESULT d3d12_gl_swapchain_create(struct d3d12_gl_device *, ID3D12CommandQueue *, IDXGIFactory *, HWND,
        const DXGI_SWAP_CHAIN_DESC1 *, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *, IDXGIOutput *, IDXGISwapChain1 **);

#endif
