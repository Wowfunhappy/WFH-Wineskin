/* The module's own Vulkan implementation, on wined3d's OpenGL/OpenCL device: used when the host has no Vulkan driver.
 * Licensed under the GNU LGPL version 2.1 or (at your option) any later version. */
#ifndef __WINE_VULKAN_GL_PRIVATE_H
#define __WINE_VULKAN_GL_PRIVATE_H

#define COBJMACROS
#include "objbase.h"
#include "wine/wined3d.h"
#include "wine/list.h"

/* The Vulkan version the implementation offers. */
#define GL_VK_API_VERSION VK_MAKE_API_VERSION(0, 1, 1, VK_HEADER_VERSION)

#define GL_VK_FUNC_STUB      0x1 /* not implemented: reports its first call */
#define GL_VK_FUNC_EXTENSION 0x2 /* not in a core version */
#define GL_VK_FUNC_DEVICE    0x4 /* takes a device or one of its objects */

struct gl_vk_func
{
    const char *name;
    void *func;
    unsigned int flags;
};

/* A structure of a feature or property chain, from vk.xml. */
struct gl_vk_chain_struct
{
    VkStructureType type;
    unsigned int size;
    const char *name;
};

extern const struct gl_vk_chain_struct gl_vk_feature_structs[], gl_vk_property_structs[];
const struct gl_vk_func *gl_vk_find_func(const char *name);

enum wined3d_format_id gl_vk_wined3d_format(VkFormat format);
struct gl_vk_instance;

struct gl_vk_physical_device
{
    UINT64 loader_magic;
    struct gl_vk_instance *instance;
    struct wined3d *wined3d;
    struct wined3d_adapter *adapter;
    struct wined3d_adapter_identifier identifier;
    char description[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE];
};

struct gl_vk_instance
{
    UINT64 loader_magic;
    uint32_t api_version;
    BOOL surface, win32_surface, properties2;
    struct gl_vk_physical_device physical_device;
};

/* The stages of a pipeline in wined3d's order. */
enum gl_vk_stage
{
    GL_VK_STAGE_VS,
    GL_VK_STAGE_HS,
    GL_VK_STAGE_DS,
    GL_VK_STAGE_GS,
    GL_VK_STAGE_PS,
    GL_VK_STAGE_CS,
    GL_VK_STAGE_COUNT
};

struct gl_vk_device;

struct gl_vk_queue
{
    UINT64 loader_magic;
    struct gl_vk_device *device;
};

/* What a read of a buffer from the GPU is for. */
enum gl_vk_read_reason { GL_VK_READ_PROGRAM, GL_VK_READ_ARGUMENTS, GL_VK_READ_UNIFORM, GL_VK_READ_OTHER, GL_VK_READ_REASONS };

#define GL_VK_MAX_VIEWPORTS 16

struct gl_vk_device
{
    UINT64 loader_magic;
    struct gl_vk_physical_device *physical_device;
    VkPhysicalDeviceFeatures features;
    BOOL swapchain, maintenance1;
    struct gl_vk_queue queue;
    /* The wined3d device, its immediate context and the swapchain it needs to exist, on a window nobody sees (gl_device.c). */
    struct wined3d_device_parent device_parent;
    struct wined3d_device *wined3d_device;
    struct wined3d_device_context *context;
    struct wined3d_swapchain *implicit_swapchain;
    HWND hidden_window;
    UINT64 submit_serial; /* counts vkQueueSubmit() calls: memory is asked for its written pages once in each */
    UINT64 write_stamp; /* counts the times writes to memory were noticed */
    unsigned int dump_frame; /* not 0 while a frame's render passes are written out: the number of the next (gl_device.c) */
    /* Not 0 while every frame is written out from the device's start (trigger-start): the frame's number. Then only
     * targets up to 64 texels wide are written, and their names begin with the frame's number. */
    unsigned int dump_start_frame;
    unsigned int dump_draw; /* the number of the draw in the frame that is written out */
    /* Counters for the "vulkan_perf" debug channel, printed and cleared once a second at a present (gl_device.c). */
    struct
    {
        /* Reads of buffers from the GPU by what asked: the program's own access to its memory, the arguments of an
         * indirect draw or dispatch, a uniform range, the rest (copies, query results). */
        unsigned int readback_reasons[GL_VK_READ_REASONS];
        unsigned int async_reads; /* reads whose bytes the command thread had fetched on its way */
        unsigned int uniform_kept; /* uniform ranges that were in their slot's buffer already */
        /* Time spent waiting for the GPU: in reads of buffers and for query results. */
        LONGLONG readback_ticks, query_ticks;
        unsigned int presents, submits, draws, dispatches, buffer_uploads, uniform_uploads, buffer_readbacks, image_readbacks,
                image_uploads, passes;
        UINT64 buffer_upload_bytes, uniform_upload_bytes, readback_bytes, image_upload_bytes;
        LONGLONG submit_ticks, present_ticks, last_report;
    } perf;
    struct wined3d_buffer *push_constant_buffers[GL_VK_STAGE_COUNT]; /* gl_draw.c */
    /* For each stage: (first vertex, first instance, draw index, 0), (group counts of a dispatch, 0), which Vulkan's
     * VertexIndex, InstanceIndex, DrawIndex and NumWorkgroups are made from, and what the buffer holds. */
    struct wined3d_buffer *draw_parameter_buffers[GL_VK_STAGE_COUNT];
    /* What is read of a buffer from the GPU comes through this one. */
    /* What a shader reads for the arguments of a draw whose parameters the constant buffer has whole: zeroes. */
    struct wined3d_buffer *zero_arguments;
    struct wined3d_shader_resource_view *zero_arguments_view;
    struct wined3d_buffer *read_buffer;
    VkDeviceSize read_buffer_size;
    uint32_t draw_parameters[GL_VK_STAGE_COUNT][8];
    /* A constant buffer for each constant buffer slot of each stage: a uniform buffer descriptor's range is copied
     * into it when it is bound (wined3d reads a constant buffer whole). */
    struct
    {
        struct wined3d_buffer *buffer;
        unsigned int size;
        /* What the buffer holds: these bytes of this Vulkan buffer as its memory had them at this write stamp. */
        const struct gl_vk_buffer *source;
        VkDeviceSize source_offset, source_size;
        UINT64 stamp;
    } uniform_buffers[GL_VK_STAGE_COUNT][14];
};

struct gl_vk_surface
{
    HWND window;
};

/* Memory is CPU memory with a write watch. "stamps" has, for each page, the device's write stamp at the time a write
 * to the page was last noticed (gl_draw.c). */
struct gl_vk_memory
{
    VkDeviceSize size;
    uint32_t type;
    void *data;
    UINT64 *stamps;
    SIZE_T page_count;
    UINT64 polled_submit;
};

struct gl_vk_buffer
{
    VkDeviceSize size;
    VkBufferUsageFlags usage;
    struct gl_vk_memory *memory;
    VkDeviceSize offset;
    /* The buffer as wined3d reads it, made at its first use by a draw, and the submission that last brought it up to
     * date with the memory (gl_draw.c). */
    struct wined3d_buffer *wined3d_buffer;
    /* The wined3d buffer has what was written to the memory's pages up to this write stamp. */
    UINT64 upload_stamp;
    /* The bytes the wined3d buffer has and the memory has not yet (shaders wrote them, or a copy on the GPU): sorted
     * ranges that do not touch. While there are some and the program can map the memory, their pages cannot be
     * accessed and the buffer is in the list of such buffers: the first access reads them back (gl_draw.c). */
    struct gl_vk_range { VkDeviceSize begin, end; } *ranges;
    uint32_t range_count, range_capacity;
    struct gl_vk_device *device;
    struct list pending_entry;
    BOOL pending;
    /* A read of those ranges that wined3d's command thread makes on its way, started at the end of the submission
     * that wrote them: its bytes are put into the memory at a later submission, or when the program gets to them
     * first, without a wait for the GPU. It holds while the generation, which every write by the GPU changes, is its
     * own. */
    struct gl_vk_async_read
    {
        VkDeviceSize begin, end;
        unsigned int generation;
        LONG done;
        struct wined3d_query *query; /* wined3d's side of the read, released once it is done */
        char data[1];
    } *async;
    unsigned int generation;
    /* Views of ranges of the wined3d buffer for the descriptors that name the buffer (format 0: raw words), kept with
     * the buffer: programs write the same ranges to new descriptor sets all the time. */
    struct gl_vk_range_view
    {
        VkDeviceSize offset, range;
        VkFormat format;
        struct wined3d_shader_resource_view *resource;
        struct wined3d_unordered_access_view *unordered;
    } *views;
    uint32_t view_count, view_capacity;
    /* Changes whenever the wined3d buffer's contents do: an upload from the memory, a write by the GPU. */
    unsigned int content_version;
    /* The buffer's bytes from an offset on in wined3d buffers of their own: wined3d's indirect draws take indices
     * from the start of the index buffer, so an indirect draw with an index buffer bound at an offset, and arguments
     * that only the GPU has, draws from one of these (gl_vk_draw_indirect()). */
    struct gl_vk_index_tail
    {
        VkDeviceSize offset;
        unsigned int content_version;
        struct wined3d_buffer *buffer;
    } index_tails[4];
    unsigned int index_tail_next;
};

struct gl_vk_image
{
    VkImageType type;
    VkFormat format;
    VkExtent3D extent;
    uint32_t levels, layers;
    VkSampleCountFlagBits samples;
    VkImageUsageFlags usage;
    VkImageCreateFlags flags;
    VkImageTiling tiling;
    struct gl_vk_memory *memory;
    VkDeviceSize offset;
    struct wined3d_texture *texture; /* gl_device.c */
    /* The texture's wined3d format where it is not the image format's own: an image whose views read it through a
     * component mapping that a wined3d format has (alpha alone from an R8 image: A8). 0: none. */
    enum wined3d_format_id texture_format;
    BOOL used; /* a command or a view has referred to the image */
};

/* The wined3d format of the image's texture, and of a view of the image in the image's format. */
static inline enum wined3d_format_id gl_vk_image_format(const struct gl_vk_image *image, VkFormat view_format);

struct gl_vk_swapchain
{
    struct gl_vk_device *device;
    struct gl_vk_surface *surface;
    struct wined3d_swapchain_state_parent state_parent;
    struct wined3d_swapchain *wined3d_swapchain;
    VkPresentModeKHR present_mode;
    uint32_t image_count, next;
    struct gl_vk_image images[1];
};

struct gl_vk_image_view
{
    struct gl_vk_image *image;
    VkImageViewType type;
    VkFormat format;
    VkImageSubresourceRange range; /* with the counts resolved */
    VkComponentMapping components;
    struct wined3d_rendertarget_view *target; /* made when the view is first an attachment (gl_pass.c) */
    struct wined3d_shader_resource_view *resource; /* made when the view is first read by a draw (gl_draw.c) */
    struct wined3d_unordered_access_view *unordered; /* made when a shader first writes through the view */
};

struct gl_vk_sampler
{
    struct wined3d_sampler *sampler;
};

/* A binding of a descriptor set layout: its descriptors are "first" to "first" + "count" - 1 of a set's, and its
 * dynamic offsets "first_dynamic" onwards of the set's. */
struct gl_vk_layout_binding
{
    VkDescriptorType type;
    uint32_t count, first, first_dynamic;
    struct gl_vk_sampler **immutable_samplers; /* one for each descriptor, or NULL */
};

struct gl_vk_set_layout
{
    uint32_t binding_count, descriptor_count, dynamic_count;
    struct gl_vk_layout_binding bindings[1]; /* by binding number */
};

struct gl_vk_buffer_view
{
    struct gl_vk_buffer *buffer;
    VkFormat format;
    VkDeviceSize offset, range;
    struct wined3d_shader_resource_view *resource;
};

struct gl_vk_descriptor
{
    struct gl_vk_buffer *buffer;
    VkDeviceSize offset, range;
    struct gl_vk_buffer_view *buffer_view;
    struct gl_vk_image_view *view;
    struct gl_vk_sampler *sampler;
    BOOL immutable_sampler; /* the sampler is the layout's: writes and copies leave it */
};

struct gl_vk_descriptor_pool
{
    struct list sets;
};

struct gl_vk_descriptor_set
{
    struct list entry; /* in its pool */
    struct gl_vk_set_layout *layout;
    struct gl_vk_descriptor descriptors[1];
};

struct gl_vk_subpass
{
    uint32_t color_count;
    uint32_t colors[8], resolves[8]; /* attachment numbers, or VK_ATTACHMENT_UNUSED */
    uint32_t depth;
};

struct gl_vk_render_pass
{
    uint32_t attachment_count, subpass_count;
    VkAttachmentDescription *attachments;
    struct gl_vk_subpass subpasses[1];
};

struct gl_vk_framebuffer
{
    uint32_t width, height, layers, attachment_count;
    struct gl_vk_image_view *attachments[1];
};

struct gl_vk_shader_module
{
    UINT64 hash;
    SIZE_T size;
    uint32_t code[1];
};

/* Where a wined3d slot of a stage gets its value: the descriptors "binding" to "binding" + "count" - 1 of set "set"
 * fill the slots from "slot" on. */
struct gl_vk_slot_binding
{
    uint32_t type; /* enum vkd3d_shader_descriptor_type */
    uint32_t set, binding, count, slot;
};

struct gl_vk_pipeline_stage
{
    struct wined3d_shader *shader;
    struct gl_vk_slot_binding *bindings;
    uint32_t binding_count;
    uint32_t push_constant_slot; /* a constant buffer slot, or ~0u */
    uint32_t draw_parameter_slot; /* the constant buffer slot of the draw's or dispatch's parameters, or ~0u */
    uint32_t draw_argument_slot; /* the view slot of the buffer that holds an indirect draw's arguments, or ~0u */
    uint32_t cb_size[14]; /* the bytes the shader declares for each constant buffer slot */
    UINT64 module_hash; /* of the SPIR-V module, for traces and captures */
};

struct gl_vk_pipeline
{
    VkPipelineBindPoint bind_point;
    struct gl_vk_pipeline_stage stages[GL_VK_STAGE_COUNT];
    BOOL complete; /* every stage translated and every state object was made */
    /* The last stage before rasterization, and its shader for viewports of negative height, which leaves the
     * position's y as the program wrote it: such a viewport turns the picture over as Direct3D's clip space does. */
    enum gl_vk_stage last_stage;
    struct wined3d_shader *unflipped;
    /* Graphics state (gl_draw.c). */
    struct wined3d_vertex_declaration *declaration;
    struct wined3d_blend_state *blend;
    struct wined3d_depth_stencil_state *depth_stencil;
    struct wined3d_rasterizer_state *rasterizer;
    /* The rasterizer state with other depth bias values, for a dynamic depth bias: the last few asked for. */
    struct wined3d_rasterizer_state_desc rasterizer_desc;
    struct wined3d_depth_stencil_state_desc depth_stencil_desc;
    unsigned int write_masks; /* 4 bits for each of the 8 colour attachments, for traces */
    BOOL blend_enable, rasterizer_discard;
    BOOL depth_bias_enable, dynamic_depth_bias;
    struct { float bias[3]; struct wined3d_rasterizer_state *state; } bias_states[4];
    /* The depth and stencil state with stencil masks that commands set, for pipelines that leave them to commands. */
    struct { uint32_t compare_mask, write_mask; struct wined3d_depth_stencil_state *state; } mask_states[4];
    unsigned int mask_next;
    BOOL dynamic_stencil_reference, dynamic_stencil_compare_mask, dynamic_stencil_write_mask, cull_all;
    unsigned int bias_next;
    enum wined3d_primitive_type topology;
    uint32_t patch_points, sample_mask, stencil_reference;
    uint32_t strides[16];
    BOOL primitive_restart, has_viewport, has_scissor, depth_bounds;
    uint32_t viewport_count; /* how many viewports and scissor rectangles its draws have */
    float min_depth_bounds, max_depth_bounds;
    VkViewport viewports[GL_VK_MAX_VIEWPORTS];
    VkRect2D scissors[GL_VK_MAX_VIEWPORTS];
    float blend_constants[4];
};

/* The dynamic uniform and storage buffers a descriptor set layout can have (maxDescriptorSetUniformBuffersDynamic and
 * maxDescriptorSetStorageBuffersDynamic). */
#define GL_VK_MAX_DYNAMIC_BUFFERS 96

/* What recorded commands have bound when a draw is carried out (gl_draw.c). */
struct gl_vk_bind_state
{
    struct gl_vk_pipeline *pipelines[2]; /* graphics, compute */
    struct gl_vk_descriptor_set *sets[2][8];
    uint32_t dynamic_offsets[2][8][GL_VK_MAX_DYNAMIC_BUFFERS];
    struct { struct gl_vk_buffer *buffer; VkDeviceSize offset; } vertex_buffers[16];
    struct gl_vk_buffer *index_buffer;
    VkDeviceSize index_offset;
    VkIndexType index_type;
    VkViewport viewports[GL_VK_MAX_VIEWPORTS];
    VkRect2D scissors[GL_VK_MAX_VIEWPORTS];
    uint32_t stencil_reference, stencil_compare_mask, stencil_write_mask;
    float blend_constants[4], depth_bounds[2];
    BOOL has_depth_bounds, depth_bounds_dirty;
    float depth_bias[3]; /* constant, clamp, slope */
    BOOL has_depth_bias, depth_bias_dirty;
    UINT64 bound_stamp; /* the device's write stamp when the descriptors were last bound */
    unsigned char push_constants[256];
    BOOL pipeline_dirty, bindings_dirty, vertex_dirty, index_dirty, viewport_dirty, scissor_dirty, blend_dirty, stencil_dirty, push_dirty;
};

HRESULT gl_vk_pipeline_init_state(struct gl_vk_device *device, struct gl_vk_pipeline *pipeline, const VkGraphicsPipelineCreateInfo *info,
        const void *vs_code, SIZE_T vs_size);
void gl_vk_pipeline_cleanup_state(struct gl_vk_pipeline *pipeline);
void gl_vk_draw_indirect(struct gl_vk_device *device, struct gl_vk_bind_state *state, BOOL indexed, struct gl_vk_buffer *buffer,
        VkDeviceSize offset, uint32_t count, uint32_t stride);
void gl_vk_dispatch_indirect(struct gl_vk_device *device, struct gl_vk_bind_state *state, struct gl_vk_buffer *buffer, VkDeviceSize offset);
void gl_vk_dispatch(struct gl_vk_device *device, struct gl_vk_bind_state *state, uint32_t x, uint32_t y, uint32_t z);
/* The buffer's bytes in memory for a command: to read them (GL_VK_MEMORY_READ), to write some of them
 * (GL_VK_MEMORY_MODIFY), or to write every one of them (GL_VK_MEMORY_OVERWRITE: what they were is not fetched). */
enum gl_vk_memory_access { GL_VK_MEMORY_READ, GL_VK_MEMORY_OVERWRITE, GL_VK_MEMORY_MODIFY };
char *gl_vk_buffer_memory(struct gl_vk_device *device, struct gl_vk_buffer *buffer, VkDeviceSize offset, VkDeviceSize size,
        enum gl_vk_memory_access access);
void gl_vk_buffer_copy(struct gl_vk_device *device, struct gl_vk_buffer *dst, VkDeviceSize dst_offset, struct gl_vk_buffer *src,
        VkDeviceSize src_offset, VkDeviceSize size);
/* Before a buffer is destroyed or its memory freed: nothing waits for it any more. */
/* How far around the bytes asked for a read of a buffer from the GPU reaches. */
#define GL_VK_READ_AHEAD 0x10000

void gl_vk_buffer_forget(struct gl_vk_buffer *buffer);
/* At the end of a submission, with the wined3d mutex held: takes in the reads the command thread has finished and
 * starts reads of what the submission's commands made the GPU write to memory the program can map. */
void gl_vk_buffers_read_ahead(struct gl_vk_device *device);
/* Releases the views kept with the buffer; with the wined3d mutex held. */
void gl_vk_buffer_release_views(struct gl_vk_buffer *buffer);
void gl_vk_draw(struct gl_vk_device *device, struct gl_vk_bind_state *state, BOOL indexed, uint32_t count, uint32_t instance_count,
        uint32_t first, int32_t vertex_offset, uint32_t first_instance);

/* Timestamps are the CPU's clock in nanoseconds when the command is carried out. */
struct gl_vk_query_pool
{
    VkQueryType type;
    uint32_t count;
    UINT64 *values;
    BOOL *available;
    struct wined3d_query **queries; /* occlusion queries: made at their first vkCmdBeginQuery() */
    BOOL *issued; /* begun and ended since the last reset: the result is wined3d's when it has it */
    struct gl_vk_device *device;
};

/* A fence or an event. */
struct gl_vk_sync
{
    LONG signaled;
    /* A fence that a submission will signal: wined3d's command thread sets "signaled" when it has executed the
     * submission's commands, and the fence stays in memory, and unsignaled by nothing else, until then. */
    LONG pending;
};

/* Waits until the command thread has signaled a fence that waits for it. */
void gl_vk_sync_settle(struct gl_vk_sync *sync);
/* Waits until wined3d's command thread has executed every command issued. */
void gl_vk_device_wait_idle(struct gl_vk_device *device);

struct gl_vk_command_pool
{
    struct list buffers;
};

/* Commands are recorded as records of a header and the command's own structure (gl_cmd.c) and carried out at
 * vkQueueSubmit(). */
struct gl_vk_command_buffer
{
    UINT64 loader_magic;
    struct list entry;
    struct gl_vk_command_pool *pool;
    char *data;
    SIZE_T size, capacity;
    BOOL failed; /* out of memory while recording */
};

HRESULT gl_vk_device_init(struct gl_vk_device *device);
void gl_vk_device_cleanup(struct gl_vk_device *device);
HRESULT gl_vk_image_create_texture(struct gl_vk_device *device, struct gl_vk_image *image);
struct wined3d_rendertarget_view *gl_vk_image_view_target(struct gl_vk_image_view *view);
void gl_vk_pass_begin(struct gl_vk_device *device, const struct gl_vk_render_pass *pass, const struct gl_vk_framebuffer *framebuffer,
        const VkRect2D *area, const VkClearValue *clear_values, uint32_t clear_count);
void gl_vk_pass_subpass(struct gl_vk_device *device, const struct gl_vk_render_pass *pass, const struct gl_vk_framebuffer *framebuffer,
        uint32_t subpass);
void gl_vk_pass_end(struct gl_vk_device *device, const struct gl_vk_render_pass *pass, const struct gl_vk_framebuffer *framebuffer,
        uint32_t subpass);
/* After the last subpass: nothing stays bound as a target, so what was drawn to can be read (wined3d binds no texture
 * for reading that is a target). */
void gl_vk_pass_unbind(struct gl_vk_device *device);
BOOL gl_vk_format_is_depth(VkFormat format);
/* In a capture from the device's start: writes a draw's uniform range to uniform-<module>-s<set>-b<binding>.bin, once. */
void gl_vk_dump_uniform(UINT64 module_hash, unsigned int set, unsigned int binding, const void *data, unsigned int size);
void gl_vk_dump_texture(struct gl_vk_device *device, struct wined3d_texture *texture, unsigned int sub_resource, unsigned int width,
        unsigned int height, const char *name);
/* The same for the first slice of a level of a 3D image (a blit does not read those); formats of 10 bits and of 16-bit
 * floats a channel and two 32-bit floats. */
void gl_vk_dump_slice(struct gl_vk_device *device, const struct gl_vk_image *image, unsigned int level, const char *name);
void gl_vk_dump_file(const char *name, const void *data, SIZE_T size);
void gl_vk_dump_depth(struct gl_vk_device *device, const struct gl_vk_image *image, const char *name);
VkResult gl_vk_query_results(struct gl_vk_query_pool *pool, uint32_t first, uint32_t count, SIZE_T size, void *data,
        VkDeviceSize stride, VkQueryResultFlags flags);
void gl_vk_command_buffer_reset(struct gl_vk_command_buffer *buffer);
void gl_vk_command_buffer_execute(struct gl_vk_device *device, struct gl_vk_command_buffer *buffer);

/* The format an image's texture is made with. Depth and stencil images are typeless there, as a Direct3D program makes
 * them: a view names the depth-stencil format to draw, and one of the two aspects' formats to read. */
static inline enum wined3d_format_id gl_vk_texture_format(const struct gl_vk_image *image)
{
    if (image->format == VK_FORMAT_D24_UNORM_S8_UINT) return WINED3DFMT_R24G8_TYPELESS;
    if (image->format == VK_FORMAT_D32_SFLOAT_S8_UINT) return WINED3DFMT_R32G8X24_TYPELESS;
    return image->texture_format ? image->texture_format : gl_vk_wined3d_format(image->format);
}

static inline enum wined3d_format_id gl_vk_image_format(const struct gl_vk_image *image, VkFormat view_format)
{
    return image->texture_format && view_format == image->format ? image->texture_format : gl_vk_wined3d_format(view_format);
}

#define GL_VK_HANDLE(type, object) ((type)(UINT_PTR)(object))
#define GL_VK_OBJECT(type, handle) ((struct type *)(UINT_PTR)(handle))

static inline struct gl_vk_instance *gl_vk_instance(VkInstance handle) { return (struct gl_vk_instance *)handle; }
static inline struct gl_vk_physical_device *gl_vk_physical_device(VkPhysicalDevice handle) { return (struct gl_vk_physical_device *)handle; }
static inline struct gl_vk_device *gl_vk_device(VkDevice handle) { return (struct gl_vk_device *)handle; }

/* The log WINESKIN_VK_LOG asks for (gl_main.c). */
extern BOOL gl_vk_logging;
void gl_vk_log(const char *format, ...) __WINE_PRINTF_ATTR(1, 2);
/* Once for each "key" (a pointer that identifies the caller's subject). */
BOOL gl_vk_log_once(LONG *reported);
void gl_vk_log_chain(const char *what, const void *chain);
void gl_vk_stub(const char *name, LONG *reported);

const void *gl_vk_find_struct(const void *chain, VkStructureType type);
/* What the device has of the features and properties of a chain's structures; unknown structures are left as they are. */
void gl_vk_fill_features(struct gl_vk_physical_device *device, VkPhysicalDeviceFeatures *features, void *chain);
void gl_vk_fill_properties(struct gl_vk_physical_device *device, VkPhysicalDeviceProperties *properties, void *chain);
/* The first feature a chain asks for that the device has not, or NULL. */
const char *gl_vk_missing_feature(struct gl_vk_physical_device *device, const VkPhysicalDeviceFeatures *features, const void *chain);
void gl_vk_format_properties(struct gl_vk_physical_device *device, VkFormat format, VkFormatProperties *properties);

extern BOOL gl_vk_active;
BOOL gl_vk_init(void);

#endif
