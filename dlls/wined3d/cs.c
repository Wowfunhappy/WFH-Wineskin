/*
 * Copyright 2013 Henri Verbeet for CodeWeavers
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
WINE_DECLARE_DEBUG_CHANNEL(d3d_sync);
WINE_DECLARE_DEBUG_CHANNEL(fps);
WINE_DECLARE_DEBUG_CHANNEL(frametime);

static NTSTATUS (WINAPI *pNtAlertThreadByThreadId)(HANDLE tid);
static NTSTATUS (WINAPI *pNtWaitForAlertByThreadId)(void *addr, const LARGE_INTEGER *timeout);

#define WINED3D_INITIAL_CS_SIZE 4096

struct wined3d_deferred_upload
{
    struct wined3d_resource *resource;
    unsigned int sub_resource_idx;
    struct wined3d_bo *bo;
    uint8_t *sysmem, *map_ptr;
    struct wined3d_box box;
    uint32_t upload_flags;
};

struct wined3d_deferred_query_issue
{
    struct wined3d_query *query;
    unsigned int flags;
};

struct wined3d_command_list
{
    LONG refcount;

    struct wined3d_device *device;

    SIZE_T data_size;
    void *data;

    SIZE_T resource_count;
    struct wined3d_resource **resources;

    SIZE_T upload_count;
    struct wined3d_deferred_upload *uploads;

    HANDLE upload_heap;
    LONG *upload_heap_refcount;

    /* List of command lists queued for execution on this command list. We might
     * be the only thing holding a pointer to another command list, so we need
     * to hold a reference here (and in wined3d_deferred_context) as well. */
    SIZE_T command_list_count;
    struct wined3d_command_list **command_lists;

    SIZE_T query_count;
    struct wined3d_deferred_query_issue *queries;
};

static void discard_client_address(struct wined3d_resource *resource)
{
    struct wined3d_client_resource *client = &resource->client;

    client->addr.buffer_object = CLIENT_BO_DISCARDED;
    client->addr.addr = NULL;
    wined3d_client_drop_map_shadow(resource); /* WINESKIN */
}

static void invalidate_client_address(struct wined3d_resource *resource)
{
    struct wined3d_client_resource *client = &resource->client;

    memset(&client->addr, 0, sizeof(client->addr));
    wined3d_client_drop_map_shadow(resource); /* WINESKIN */
}

enum wined3d_cs_op
{
    WINED3D_CS_OP_NOP,
    WINED3D_CS_OP_PRESENT,
    WINED3D_CS_OP_CLEAR,
    WINED3D_CS_OP_DISCARD_RESOURCE,
    WINED3D_CS_OP_DISPATCH,
    WINED3D_CS_OP_DRAW,
    WINED3D_CS_OP_FLUSH,
    WINED3D_CS_OP_SET_PREDICATION,
    WINED3D_CS_OP_SET_VIEWPORTS,
    WINED3D_CS_OP_SET_SCISSOR_RECTS,
    WINED3D_CS_OP_SET_RENDERTARGET_VIEWS,
    WINED3D_CS_OP_SET_DEPTH_STENCIL_VIEW,
    WINED3D_CS_OP_SET_VERTEX_DECLARATION,
    WINED3D_CS_OP_SET_STREAM_SOURCES,
    WINED3D_CS_OP_SET_STREAM_OUTPUTS,
    WINED3D_CS_OP_SET_INDEX_BUFFER,
    WINED3D_CS_OP_SET_CONSTANT_BUFFERS,
    WINED3D_CS_OP_SET_TEXTURE,
    WINED3D_CS_OP_SET_SHADER_RESOURCE_VIEWS,
    WINED3D_CS_OP_SET_UNORDERED_ACCESS_VIEWS,
    WINED3D_CS_OP_SET_SAMPLERS,
    WINED3D_CS_OP_SET_SHADER,
    WINED3D_CS_OP_SET_BLEND_STATE,
    WINED3D_CS_OP_SET_DEPTH_STENCIL_STATE,
    WINED3D_CS_OP_SET_RASTERIZER_STATE,
    WINED3D_CS_OP_SET_DEPTH_BOUNDS,
    WINED3D_CS_OP_SET_RENDER_STATE,
    WINED3D_CS_OP_SET_TEXTURE_STATE,
    WINED3D_CS_OP_SET_COLOR_KEY,
    WINED3D_CS_OP_SET_LIGHT,
    WINED3D_CS_OP_SET_LIGHT_ENABLE,
    WINED3D_CS_OP_SET_EXTRA_VS_ARGS,
    WINED3D_CS_OP_SET_EXTRA_PS_ARGS,
    WINED3D_CS_OP_SET_FEATURE_LEVEL,
    WINED3D_CS_OP_PUSH_CONSTANTS,
    WINED3D_CS_OP_RESET_STATE,
    WINED3D_CS_OP_CALLBACK,
    WINED3D_CS_OP_QUERY_ISSUE,
    WINED3D_CS_OP_PRELOAD_RESOURCE,
    WINED3D_CS_OP_UNLOAD_RESOURCE,
    WINED3D_CS_OP_MAP,
    WINED3D_CS_OP_UNMAP,
    WINED3D_CS_OP_MAP_BO_ADDRESS,
    WINED3D_CS_OP_BLT_SUB_RESOURCE,
    WINED3D_CS_OP_UPDATE_SUB_RESOURCE,
    WINED3D_CS_OP_ADD_DIRTY_TEXTURE_REGION,
    WINED3D_CS_OP_CLEAR_SYSMEM_TEXTURE,
    WINED3D_CS_OP_CLEAR_UNORDERED_ACCESS_VIEW,
    WINED3D_CS_OP_COPY_UAV_COUNTER,
    WINED3D_CS_OP_SET_UAV_COUNTER,
    WINED3D_CS_OP_GENERATE_MIPMAPS,
    WINED3D_CS_OP_DECODE,
    WINED3D_CS_OP_EXECUTE_COMMAND_LIST,
    WINED3D_CS_OP_STOP,
};

struct wined3d_cs_packet
{
    size_t size;
    BYTE data[1];
};

struct wined3d_cs_nop
{
    enum wined3d_cs_op opcode;
};

struct wined3d_cs_present
{
    enum wined3d_cs_op opcode;
    HWND dst_window_override;
    struct wined3d_swapchain *swapchain;
    RECT src_rect;
    RECT dst_rect;
    unsigned int swap_interval;
    uint32_t flags;
};

struct wined3d_cs_clear
{
    enum wined3d_cs_op opcode;
    uint32_t flags;
    unsigned int rt_count;
    struct wined3d_fb_state fb;
    RECT draw_rect;
    struct wined3d_color color;
    float depth;
    DWORD stencil;
    unsigned int rect_count;
    RECT rects[1];
};

struct wined3d_cs_clear_sysmem_texture
{
    enum wined3d_cs_op opcode;
    struct wined3d_texture *texture;
    unsigned int sub_resource_idx;
    struct wined3d_color color;
    RECT rect;
};

struct wined3d_cs_discard_resource
{
    enum wined3d_cs_op opcode;
    struct wined3d_resource *resource;
    struct wined3d_view_desc desc;
};

struct wined3d_cs_dispatch
{
    enum wined3d_cs_op opcode;
    struct wined3d_dispatch_parameters parameters;
};

struct wined3d_cs_draw
{
    enum wined3d_cs_op opcode;
    enum wined3d_primitive_type primitive_type;
    unsigned int patch_vertex_count;
    struct wined3d_draw_parameters parameters;
};

struct wined3d_cs_flush
{
    enum wined3d_cs_op opcode;
};

struct wined3d_cs_set_predication
{
    enum wined3d_cs_op opcode;
    struct wined3d_query *predicate;
    BOOL value;
};

struct wined3d_cs_set_viewports
{
    enum wined3d_cs_op opcode;
    unsigned int viewport_count;
    struct wined3d_viewport viewports[1];
};

struct wined3d_cs_set_scissor_rects
{
    enum wined3d_cs_op opcode;
    unsigned int rect_count;
    RECT rects[1];
};

struct wined3d_cs_set_rendertarget_views
{
    enum wined3d_cs_op opcode;
    unsigned int start_idx;
    unsigned int count;
    struct wined3d_rendertarget_view *views[1];
};

struct wined3d_cs_set_depth_stencil_view
{
    enum wined3d_cs_op opcode;
    struct wined3d_rendertarget_view *view;
};

struct wined3d_cs_set_vertex_declaration
{
    enum wined3d_cs_op opcode;
    struct wined3d_vertex_declaration *declaration;
};

struct wined3d_cs_set_stream_sources
{
    enum wined3d_cs_op opcode;
    unsigned int start_idx;
    unsigned int count;
    struct wined3d_stream_state streams[1];
};

struct wined3d_cs_set_stream_outputs
{
    enum wined3d_cs_op opcode;
    struct wined3d_stream_output outputs[WINED3D_MAX_STREAM_OUTPUT_BUFFERS];
};

struct wined3d_cs_set_index_buffer
{
    enum wined3d_cs_op opcode;
    struct wined3d_buffer *buffer;
    enum wined3d_format_id format_id;
    unsigned int offset;
};

struct wined3d_cs_set_constant_buffers
{
    enum wined3d_cs_op opcode;
    enum wined3d_shader_type type;
    unsigned int start_idx;
    unsigned int count;
    struct wined3d_constant_buffer_state buffers[1];
};

struct wined3d_cs_set_texture
{
    enum wined3d_cs_op opcode;
    enum wined3d_shader_type shader_type;
    unsigned int bind_index;
    struct wined3d_shader_resource_view *view;
};

struct wined3d_cs_set_color_key
{
    enum wined3d_cs_op opcode;
    struct wined3d_texture *texture;
    WORD flags;
    WORD set;
    struct wined3d_color_key color_key;
};

struct wined3d_cs_set_shader_resource_views
{
    enum wined3d_cs_op opcode;
    enum wined3d_shader_type type;
    unsigned int start_idx;
    unsigned int count;
    struct wined3d_shader_resource_view *views[1];
};

struct wined3d_cs_set_unordered_access_views
{
    enum wined3d_cs_op opcode;
    enum wined3d_pipeline pipeline;
    unsigned int start_idx;
    unsigned int count;
    struct
    {
        struct wined3d_unordered_access_view *view;
        unsigned int initial_count;
    } uavs[1];
};

struct wined3d_cs_set_samplers
{
    enum wined3d_cs_op opcode;
    enum wined3d_shader_type type;
    unsigned int start_idx;
    unsigned int count;
    struct wined3d_sampler *samplers[1];
};

struct wined3d_cs_set_shader
{
    enum wined3d_cs_op opcode;
    enum wined3d_shader_type type;
    struct wined3d_shader *shader;
};

struct wined3d_cs_set_blend_state
{
    enum wined3d_cs_op opcode;
    struct wined3d_blend_state *state;
    struct wined3d_color factor;
    unsigned int sample_mask;
};

struct wined3d_cs_set_depth_stencil_state
{
    enum wined3d_cs_op opcode;
    struct wined3d_depth_stencil_state *state;
    unsigned int stencil_ref;
};

struct wined3d_cs_set_rasterizer_state
{
    enum wined3d_cs_op opcode;
    struct wined3d_rasterizer_state *state;
};

struct wined3d_cs_set_depth_bounds
{
    enum wined3d_cs_op opcode;
    bool enable;
    float min_depth, max_depth;
};

struct wined3d_cs_set_render_state
{
    enum wined3d_cs_op opcode;
    enum wined3d_render_state state;
    DWORD value;
};

struct wined3d_cs_set_texture_state
{
    enum wined3d_cs_op opcode;
    UINT stage;
    enum wined3d_texture_stage_state state;
    DWORD value;
};

struct wined3d_cs_set_light
{
    enum wined3d_cs_op opcode;
    struct wined3d_light_info light;
};

struct wined3d_cs_set_light_enable
{
    enum wined3d_cs_op opcode;
    unsigned int idx;
    BOOL enable;
};

struct wined3d_cs_set_extra_vs_args
{
    enum wined3d_cs_op opcode;
    struct wined3d_extra_vs_args args;
};

struct wined3d_cs_set_extra_ps_args
{
    enum wined3d_cs_op opcode;
    struct wined3d_extra_ps_args args;
};

struct wined3d_cs_set_feature_level
{
    enum wined3d_cs_op opcode;
    enum wined3d_feature_level level;
};

struct wined3d_cs_push_constants
{
    enum wined3d_cs_op opcode;
    enum wined3d_push_constants type;
    unsigned int start_idx;
    unsigned int count;
    uint32_t update_mask;
};

struct wined3d_cs_reset_state
{
    enum wined3d_cs_op opcode;
    bool invalidate;
};

struct wined3d_cs_callback
{
    enum wined3d_cs_op opcode;
    void (*callback)(void *object);
    void *object;
};

struct wined3d_cs_query_issue
{
    enum wined3d_cs_op opcode;
    struct wined3d_query *query;
    uint32_t flags;
};

struct wined3d_cs_preload_resource
{
    enum wined3d_cs_op opcode;
    struct wined3d_resource *resource;
};

struct wined3d_cs_unload_resource
{
    enum wined3d_cs_op opcode;
    struct wined3d_resource *resource;
};

struct wined3d_cs_map
{
    enum wined3d_cs_op opcode;
    struct wined3d_resource *resource;
    unsigned int sub_resource_idx;
    void **map_ptr;
    const struct wined3d_box *box;
    uint32_t flags;
    HRESULT *hr;
};

struct wined3d_cs_unmap
{
    enum wined3d_cs_op opcode;
    struct wined3d_resource *resource;
    unsigned int sub_resource_idx;
    HRESULT *hr;
};

struct wined3d_cs_map_bo_address
{
    enum wined3d_cs_op opcode;
    struct wined3d_bo_address addr;
    size_t size;
    uint32_t flags;
};

struct wined3d_cs_blt_sub_resource
{
    enum wined3d_cs_op opcode;
    struct wined3d_resource *dst_resource;
    unsigned int dst_sub_resource_idx;
    struct wined3d_box dst_box;
    struct wined3d_resource *src_resource;
    unsigned int src_sub_resource_idx;
    struct wined3d_box src_box;
    uint32_t flags;
    struct wined3d_blt_fx fx;
    enum wined3d_texture_filter_type filter;
};

struct wined3d_cs_update_sub_resource
{
    enum wined3d_cs_op opcode;
    struct wined3d_resource *resource;
    unsigned int sub_resource_idx;
    struct wined3d_box box;
    struct upload_bo bo;
    unsigned int row_pitch, slice_pitch;
};

struct wined3d_cs_add_dirty_texture_region
{
    enum wined3d_cs_op opcode;
    struct wined3d_texture *texture;
    unsigned int layer;
};

struct wined3d_cs_clear_unordered_access_view
{
    enum wined3d_cs_op opcode;
    struct wined3d_unordered_access_view *view;
    struct wined3d_uvec4 clear_value;
    bool fp;
};

struct wined3d_cs_copy_uav_counter
{
    enum wined3d_cs_op opcode;
    struct wined3d_buffer *buffer;
    unsigned int offset;
    struct wined3d_unordered_access_view *view;
};

struct wined3d_cs_set_uav_counter
{
    enum wined3d_cs_op opcode;
    struct wined3d_unordered_access_view *view;
    unsigned int value;
};

struct wined3d_cs_generate_mipmaps
{
    enum wined3d_cs_op opcode;
    struct wined3d_shader_resource_view *view;
};

struct wined3d_cs_decode
{
    enum wined3d_cs_op opcode;
    struct wined3d_decoder *decoder;
    struct wined3d_decoder_output_view *output_view;
    unsigned int bitstream_size, slice_control_size;
};

struct wined3d_cs_execute_command_list
{
    enum wined3d_cs_op opcode;
    struct wined3d_command_list *list;
};

struct wined3d_cs_stop
{
    enum wined3d_cs_op opcode;
};

static inline void *wined3d_device_context_require_space(struct wined3d_device_context *context,
        size_t size, enum wined3d_cs_queue_id queue_id)
{
    return context->ops->require_space(context, size, queue_id);
}

static inline void wined3d_device_context_submit(struct wined3d_device_context *context,
        enum wined3d_cs_queue_id queue_id)
{
    context->ops->submit(context, queue_id);
}

static inline void wined3d_device_context_finish(struct wined3d_device_context *context,
        enum wined3d_cs_queue_id queue_id)
{
    context->ops->finish(context, queue_id);
}

static inline void wined3d_device_context_reference_resource(struct wined3d_device_context *context,
        struct wined3d_resource *resource)
{
    context->ops->reference_resource(context, resource);
}

static struct wined3d_cs *wined3d_cs_from_context(struct wined3d_device_context *context)
{
    return CONTAINING_RECORD(context, struct wined3d_cs, c);
}

static const char *debug_cs_op(enum wined3d_cs_op op)
{
    switch (op)
    {
#define WINED3D_TO_STR(type) case type: return #type
        WINED3D_TO_STR(WINED3D_CS_OP_NOP);
        WINED3D_TO_STR(WINED3D_CS_OP_PRESENT);
        WINED3D_TO_STR(WINED3D_CS_OP_CLEAR);
        WINED3D_TO_STR(WINED3D_CS_OP_DISCARD_RESOURCE);
        WINED3D_TO_STR(WINED3D_CS_OP_DISPATCH);
        WINED3D_TO_STR(WINED3D_CS_OP_DRAW);
        WINED3D_TO_STR(WINED3D_CS_OP_FLUSH);
        WINED3D_TO_STR(WINED3D_CS_OP_SET_PREDICATION);
        WINED3D_TO_STR(WINED3D_CS_OP_SET_VIEWPORTS);
        WINED3D_TO_STR(WINED3D_CS_OP_SET_SCISSOR_RECTS);
        WINED3D_TO_STR(WINED3D_CS_OP_SET_RENDERTARGET_VIEWS);
        WINED3D_TO_STR(WINED3D_CS_OP_SET_DEPTH_STENCIL_VIEW);
        WINED3D_TO_STR(WINED3D_CS_OP_SET_VERTEX_DECLARATION);
        WINED3D_TO_STR(WINED3D_CS_OP_SET_STREAM_SOURCES);
        WINED3D_TO_STR(WINED3D_CS_OP_SET_STREAM_OUTPUTS);
        WINED3D_TO_STR(WINED3D_CS_OP_SET_INDEX_BUFFER);
        WINED3D_TO_STR(WINED3D_CS_OP_SET_CONSTANT_BUFFERS);
        WINED3D_TO_STR(WINED3D_CS_OP_SET_TEXTURE);
        WINED3D_TO_STR(WINED3D_CS_OP_SET_SHADER_RESOURCE_VIEWS);
        WINED3D_TO_STR(WINED3D_CS_OP_SET_UNORDERED_ACCESS_VIEWS);
        WINED3D_TO_STR(WINED3D_CS_OP_SET_SAMPLERS);
        WINED3D_TO_STR(WINED3D_CS_OP_SET_SHADER);
        WINED3D_TO_STR(WINED3D_CS_OP_SET_BLEND_STATE);
        WINED3D_TO_STR(WINED3D_CS_OP_SET_DEPTH_STENCIL_STATE);
        WINED3D_TO_STR(WINED3D_CS_OP_SET_RASTERIZER_STATE);
        WINED3D_TO_STR(WINED3D_CS_OP_SET_DEPTH_BOUNDS);
        WINED3D_TO_STR(WINED3D_CS_OP_SET_RENDER_STATE);
        WINED3D_TO_STR(WINED3D_CS_OP_SET_TEXTURE_STATE);
        WINED3D_TO_STR(WINED3D_CS_OP_SET_COLOR_KEY);
        WINED3D_TO_STR(WINED3D_CS_OP_SET_LIGHT);
        WINED3D_TO_STR(WINED3D_CS_OP_SET_LIGHT_ENABLE);
        WINED3D_TO_STR(WINED3D_CS_OP_SET_EXTRA_PS_ARGS);
        WINED3D_TO_STR(WINED3D_CS_OP_SET_EXTRA_VS_ARGS);
        WINED3D_TO_STR(WINED3D_CS_OP_SET_FEATURE_LEVEL);
        WINED3D_TO_STR(WINED3D_CS_OP_PUSH_CONSTANTS);
        WINED3D_TO_STR(WINED3D_CS_OP_RESET_STATE);
        WINED3D_TO_STR(WINED3D_CS_OP_CALLBACK);
        WINED3D_TO_STR(WINED3D_CS_OP_QUERY_ISSUE);
        WINED3D_TO_STR(WINED3D_CS_OP_PRELOAD_RESOURCE);
        WINED3D_TO_STR(WINED3D_CS_OP_UNLOAD_RESOURCE);
        WINED3D_TO_STR(WINED3D_CS_OP_MAP);
        WINED3D_TO_STR(WINED3D_CS_OP_UNMAP);
        WINED3D_TO_STR(WINED3D_CS_OP_MAP_BO_ADDRESS);
        WINED3D_TO_STR(WINED3D_CS_OP_BLT_SUB_RESOURCE);
        WINED3D_TO_STR(WINED3D_CS_OP_UPDATE_SUB_RESOURCE);
        WINED3D_TO_STR(WINED3D_CS_OP_ADD_DIRTY_TEXTURE_REGION);
        WINED3D_TO_STR(WINED3D_CS_OP_CLEAR_SYSMEM_TEXTURE);
        WINED3D_TO_STR(WINED3D_CS_OP_CLEAR_UNORDERED_ACCESS_VIEW);
        WINED3D_TO_STR(WINED3D_CS_OP_COPY_UAV_COUNTER);
        WINED3D_TO_STR(WINED3D_CS_OP_SET_UAV_COUNTER);
        WINED3D_TO_STR(WINED3D_CS_OP_GENERATE_MIPMAPS);
        WINED3D_TO_STR(WINED3D_CS_OP_DECODE);
        WINED3D_TO_STR(WINED3D_CS_OP_EXECUTE_COMMAND_LIST);
        WINED3D_TO_STR(WINED3D_CS_OP_STOP);
#undef WINED3D_TO_STR
    }
    return wine_dbg_sprintf("UNKNOWN_OP(%#x)", op);
}

static const char *debug_cs_packet(const struct wined3d_cs_packet *packet)
{
    if (!packet->size)
        return wine_dbg_sprintf("padding at %p", packet);
    return wine_dbg_sprintf("op %s at %p", debug_cs_op(*(const enum wined3d_cs_op *)packet->data), packet);
}

static struct wined3d_cs_packet *wined3d_next_cs_packet(const uint8_t *data, SIZE_T *offset, SIZE_T mask)
{
    struct wined3d_cs_packet *packet = (struct wined3d_cs_packet *)&data[*offset & mask];

    *offset += offsetof(struct wined3d_cs_packet, data[packet->size]);

    return packet;
}

static void wined3d_cs_exec_nop(struct wined3d_cs *cs, const void *data)
{
}

static void wined3d_cs_exec_present(struct wined3d_cs *cs, const void *data)
{
    static LARGE_INTEGER freq;

    struct wined3d_texture *logo_texture, *cursor_texture, *back_buffer;
    struct wined3d_rendertarget_view *dsv = cs->state.fb.depth_stencil;
    const struct wined3d_cs_present *op = data;
    const struct wined3d_swapchain_desc *desc;
    struct wined3d_swapchain *swapchain;
    LONGLONG elapsed_time;
    LARGE_INTEGER time;

    if (!freq.QuadPart)
        QueryPerformanceFrequency(&freq);

    wined3d_hitch_frame(); /* WINESKIN: see hitch_log.c */

    swapchain = op->swapchain;
    desc = &swapchain->state.desc;
    back_buffer = swapchain->back_buffers[0];
    wined3d_swapchain_set_window(swapchain, op->dst_window_override);
    cs->flush_deferred = FALSE; /* WINESKIN: the buffer swap flushes, see wined3d_cs_flush_deferred() */

    if ((logo_texture = swapchain->device->logo_texture))
    {
        RECT rect = {0, 0, logo_texture->resource.width, logo_texture->resource.height};

        /* Blit the logo into the upper left corner of the back-buffer. */
        wined3d_device_context_blt(&cs->c, back_buffer, 0, &rect, logo_texture, 0,
                &rect, WINED3D_BLT_SRC_CKEY, NULL, WINED3D_TEXF_POINT);
    }

    if ((cursor_texture = swapchain->device->cursor_texture)
            && swapchain->device->bCursorVisible && !swapchain->device->hardwareCursor)
    {
        RECT dst_rect =
        {
            swapchain->device->xScreenSpace - swapchain->device->xHotSpot,
            swapchain->device->yScreenSpace - swapchain->device->yHotSpot,
            swapchain->device->xScreenSpace + swapchain->device->cursorWidth - swapchain->device->xHotSpot,
            swapchain->device->yScreenSpace + swapchain->device->cursorHeight - swapchain->device->yHotSpot,
        };
        RECT src_rect =
        {
            0, 0, cursor_texture->resource.width, cursor_texture->resource.height
        };
        const RECT clip_rect = {0, 0, back_buffer->resource.width, back_buffer->resource.height};

        TRACE("Rendering the software cursor.\n");

        if (desc->windowed)
            MapWindowPoints(NULL, swapchain->win_handle, (POINT *)&dst_rect, 2);
        if (wined3d_clip_blit(&clip_rect, &dst_rect, &src_rect))
            wined3d_device_context_blt(&cs->c, back_buffer, 0, &dst_rect, cursor_texture, 0,
                    &src_rect, WINED3D_BLT_ALPHA_TEST, NULL, WINED3D_TEXF_POINT);
    }

    if (wined3d_hitch_log_on) /* WINESKIN: see hitch_log.c */
    {
        LONGLONG start = wined3d_hitch_begin();

        swapchain->swapchain_ops->swapchain_present(swapchain, &op->src_rect, &op->dst_rect, op->swap_interval, op->flags);
        wined3d_hitch_end(WINED3D_HITCH_SWAP, start, 0);
    }
    else
        swapchain->swapchain_ops->swapchain_present(swapchain, &op->src_rect, &op->dst_rect, op->swap_interval, op->flags);

    /* Discard buffers if the swap effect allows it. */
    back_buffer = swapchain->back_buffers[desc->backbuffer_count - 1];
    if (desc->swap_effect == WINED3D_SWAP_EFFECT_DISCARD || desc->swap_effect == WINED3D_SWAP_EFFECT_FLIP_DISCARD)
        wined3d_texture_validate_location(back_buffer, 0, WINED3D_LOCATION_DISCARDED);

    if (dsv && dsv->resource->type != WINED3D_RTYPE_BUFFER)
    {
        struct wined3d_texture *ds = texture_from_resource(dsv->resource);

        if ((desc->flags & WINED3D_SWAPCHAIN_DISCARD_DEPTHSTENCIL || ds->flags & WINED3D_TEXTURE_DISCARD))
            wined3d_rendertarget_view_validate_location(dsv, WINED3D_LOCATION_DISCARDED);
    }

    if (TRACE_ON(frametime))
    {
        QueryPerformanceCounter(&time);
        if (swapchain->last_present_time.QuadPart)
        {
            elapsed_time = time.QuadPart - swapchain->last_present_time.QuadPart;
            TRACE_(frametime)("Frame duration %u μs.\n", (unsigned int)(elapsed_time * 1000000 / freq.QuadPart));
        }
        swapchain->last_present_time = time;
    }
    if (TRACE_ON(fps))
    {
        DWORD time = GetTickCount();
        ++swapchain->frames;

        /* every 1.5 seconds */
        if (time - swapchain->prev_time > 1500)
        {
            TRACE_(fps)("%p @ approx %.2ffps\n",
                    swapchain, 1000.0 * swapchain->frames / (time - swapchain->prev_time));
            swapchain->prev_time = time;
            swapchain->frames = 0;
        }
    }

    ReleaseSemaphore(swapchain->frame_latency_semaphore, 1, NULL);
}

void wined3d_cs_emit_present(struct wined3d_cs *cs, struct wined3d_swapchain *swapchain,
        const RECT *src_rect, const RECT *dst_rect, HWND dst_window_override,
        unsigned int swap_interval, uint32_t flags)
{
    struct wined3d_cs_present *op;
    unsigned int i;

    wined3d_not_from_cs(cs);

    op = wined3d_device_context_require_space(&cs->c, sizeof(*op), WINED3D_CS_QUEUE_DEFAULT);
    op->opcode = WINED3D_CS_OP_PRESENT;
    op->dst_window_override = dst_window_override;
    op->swapchain = swapchain;
    op->src_rect = *src_rect;
    op->dst_rect = *dst_rect;
    op->swap_interval = swap_interval;
    op->flags = flags;

    wined3d_resource_reference(&swapchain->front_buffer->resource);
    for (i = 0; i < swapchain->state.desc.backbuffer_count; ++i)
    {
        wined3d_resource_reference(&swapchain->back_buffers[i]->resource);
    }

    wined3d_device_context_submit(&cs->c, WINED3D_CS_QUEUE_DEFAULT);
}

static void wined3d_cs_exec_clear(struct wined3d_cs *cs, const void *data)
{
    struct wined3d_device *device = cs->c.device;
    const struct wined3d_cs_clear *op = data;

    if (wined3d_gl_frame_dump_active) /* WINESKIN: frame_dump_gl.c */
        wined3d_gl_frame_dump_clear(&op->fb, op->rt_count, op->flags, &op->color, op->depth, op->stencil);
    device->blitter->ops->blitter_clear(device->blitter, device, op->rt_count, &op->fb,
            op->rect_count, op->rects, &op->draw_rect, op->flags, &op->color, op->depth, op->stencil);
}

void wined3d_cs_emit_clear(struct wined3d_cs *cs, DWORD rect_count, const RECT *rects,
        uint32_t flags, const struct wined3d_color *color, float depth, DWORD stencil)
{
    const struct wined3d_state *state = cs->c.state;
    const struct wined3d_viewport *vp = &state->viewports[0];
    struct wined3d_rendertarget_view *view;
    struct wined3d_cs_clear *op;
    unsigned int rt_count, i;

    rt_count = flags & WINED3DCLEAR_TARGET ? cs->c.device->adapter->d3d_info.limits.max_rt_count : 0;

    op = wined3d_device_context_require_space(&cs->c, FIELD_OFFSET(struct wined3d_cs_clear, rects[rect_count]),
            WINED3D_CS_QUEUE_DEFAULT);
    op->opcode = WINED3D_CS_OP_CLEAR;
    op->flags = flags & (WINED3DCLEAR_TARGET | WINED3DCLEAR_ZBUFFER | WINED3DCLEAR_STENCIL);
    op->rt_count = rt_count;
    op->fb = state->fb;
    SetRect(&op->draw_rect, vp->x, vp->y, vp->x + vp->width, vp->y + vp->height);
    if (state->rasterizer_state && state->rasterizer_state->desc.scissor)
        IntersectRect(&op->draw_rect, &op->draw_rect, &state->scissor_rects[0]);
    op->color = *color;
    op->depth = depth;
    op->stencil = stencil;
    op->rect_count = rect_count;
    memcpy(op->rects, rects, sizeof(*rects) * rect_count);

    for (i = 0; i < rt_count; ++i)
    {
        if ((view = state->fb.render_targets[i]))
            wined3d_resource_reference(view->resource);
    }
    if (flags & (WINED3DCLEAR_ZBUFFER | WINED3DCLEAR_STENCIL))
    {
        view = state->fb.depth_stencil;
        wined3d_resource_reference(view->resource);
    }

    wined3d_device_context_submit(&cs->c, WINED3D_CS_QUEUE_DEFAULT);
}

void wined3d_device_context_emit_clear_rendertarget_view(struct wined3d_device_context *context,
        struct wined3d_rendertarget_view *view, const RECT *rect, unsigned int flags,
        const struct wined3d_color *color, float depth, unsigned int stencil)
{
    struct wined3d_cs_clear *op;
    size_t size;

    size = FIELD_OFFSET(struct wined3d_cs_clear, rects[1]);
    op = wined3d_device_context_require_space(context, size, WINED3D_CS_QUEUE_DEFAULT);

    op->opcode = WINED3D_CS_OP_CLEAR;
    op->flags = flags & (WINED3DCLEAR_TARGET | WINED3DCLEAR_ZBUFFER | WINED3DCLEAR_STENCIL);
    if (flags & WINED3DCLEAR_TARGET)
    {
        op->rt_count = 1;
        op->fb.render_targets[0] = view;
        op->fb.depth_stencil = NULL;
        op->color = *color;
    }
    else
    {
        op->rt_count = 0;
        op->fb.render_targets[0] = NULL;
        op->fb.depth_stencil = view;
        op->depth = depth;
        op->stencil = stencil;
    }
    SetRect(&op->draw_rect, 0, 0, view->width, view->height);
    op->rect_count = 1;
    op->rects[0] = *rect;

    wined3d_device_context_reference_resource(context, view->resource);

    wined3d_device_context_submit(context, WINED3D_CS_QUEUE_DEFAULT);
    if (flags & WINED3DCLEAR_SYNCHRONOUS)
        wined3d_device_context_finish(context, WINED3D_CS_QUEUE_DEFAULT);
}

static void wined3d_cs_exec_clear_sysmem_texture(struct wined3d_cs *cs, const void *data)
{
    const struct wined3d_cs_clear_sysmem_texture *op = data;
    struct wined3d_box box;

    box.left = op->rect.left;
    box.right = op->rect.right;
    box.top = op->rect.top;
    box.bottom = op->rect.bottom;
    box.front = 0;
    box.back = 1;
    cpu_blitter_clear_texture(op->texture, op->sub_resource_idx, &box, &op->color);
}

HRESULT CDECL wined3d_device_context_clear_sysmem_texture(struct wined3d_device_context *context,
        struct wined3d_texture *texture, unsigned int sub_resource_idx, const RECT *rect,
        unsigned int flags, const struct wined3d_color *color)
{
    struct wined3d_cs_clear_sysmem_texture *op;

    TRACE("context %p, texture %p, sub_resource_idx %u, rect %s, flags %#x, color %s.\n",
            context, texture, sub_resource_idx, wine_dbgstr_rect(rect), flags, debug_color(color));

    if (rect)
    {
        struct wined3d_box b = {rect->left, rect->top, rect->right, rect->bottom, 0, 1};
        HRESULT hr;

        if (FAILED(hr = wined3d_resource_check_box_dimensions(&texture->resource, sub_resource_idx, &b)))
            return hr;
    }

    wined3d_device_context_lock(context);

    op = wined3d_device_context_require_space(context, sizeof(*op), WINED3D_CS_QUEUE_DEFAULT);
    op->opcode = WINED3D_CS_OP_CLEAR_SYSMEM_TEXTURE;
    op->texture = texture;
    op->sub_resource_idx = sub_resource_idx;
    op->color = *color;

    if (rect)
    {
        op->rect = *rect;
    }
    else
    {
        unsigned int level_idx = sub_resource_idx % texture->level_count;

        op->rect.left = 0;
        op->rect.top = 0;
        op->rect.right = wined3d_texture_get_level_width(texture, level_idx);
        op->rect.bottom = wined3d_texture_get_level_height(texture, level_idx);
    }

    wined3d_device_context_reference_resource(context, &texture->resource);

    wined3d_device_context_submit(context, WINED3D_CS_QUEUE_DEFAULT);
    if (flags & WINED3DCLEAR_SYNCHRONOUS)
        wined3d_device_context_finish(context, WINED3D_CS_QUEUE_DEFAULT);

    wined3d_device_context_unlock(context);
    return S_OK;
}

static void wined3d_cs_exec_discard_resource(struct wined3d_cs *cs, const void *data)
{
    const struct wined3d_cs_discard_resource *op = data;
    struct wined3d_resource *resource = op->resource;

    if (resource->type == WINED3D_RTYPE_BUFFER)
    {
        struct wined3d_buffer *buffer = buffer_from_resource(resource);
        unsigned int byte_size;

        if (op->desc.format_id == WINED3DFMT_UNKNOWN)
            byte_size = op->desc.u.buffer.count * max(buffer->structure_byte_stride, 1);
        else
            byte_size = op->desc.u.buffer.count
                    * wined3d_get_format(cs->c.device->adapter, op->desc.format_id, 0)->byte_count;

        if (!op->desc.u.buffer.start_idx && byte_size == buffer->resource.size)
            wined3d_buffer_validate_location(buffer, WINED3D_LOCATION_DISCARDED);
    }
    else
    {
        struct wined3d_texture *texture = texture_from_resource(resource);

        for (unsigned int i = 0; i < op->desc.u.texture.layer_count; ++i)
        {
            unsigned int layer = op->desc.u.texture.layer_idx + i;

            for (unsigned int j = 0; j < op->desc.u.texture.level_count; ++j)
            {
                unsigned int level = op->desc.u.texture.level_idx + j;

                wined3d_texture_validate_location(texture,
                        layer * texture->level_count + level, WINED3D_LOCATION_DISCARDED);
            }
        }
    }
}

void CDECL wined3d_device_context_discard_resource(struct wined3d_device_context *context,
        struct wined3d_resource *resource, const struct wined3d_view_desc *desc)
{
    struct wined3d_cs_discard_resource *op;

    wined3d_device_context_lock(context);
    op = wined3d_device_context_require_space(context, sizeof(*op), WINED3D_CS_QUEUE_DEFAULT);
    op->opcode = WINED3D_CS_OP_DISCARD_RESOURCE;
    op->resource = resource;
    if (desc)
    {
        op->desc = *desc;
    }
    else
    {
        op->desc.format_id = WINED3DFMT_UNKNOWN;
        op->desc.flags = 0;
        if (resource->type == WINED3D_RTYPE_BUFFER)
        {
            unsigned int stride = buffer_from_resource(resource)->structure_byte_stride;

            op->desc.u.buffer.start_idx = 0;
            op->desc.u.buffer.count = stride ? resource->size / stride : resource->size;
        }
        else
        {
            op->desc.u.texture.level_idx = 0;
            op->desc.u.texture.level_count = texture_from_resource(resource)->level_count;
            op->desc.u.texture.layer_idx = 0;
            op->desc.u.texture.layer_count = texture_from_resource(resource)->layer_count;
        }
    }

    wined3d_device_context_reference_resource(context, resource);
    wined3d_device_context_submit(context, WINED3D_CS_QUEUE_DEFAULT);
    wined3d_device_context_unlock(context);
}

static void reference_shader_resources(struct wined3d_device_context *context, unsigned int shader_mask)
{
    const struct wined3d_state *state = context->state;
    struct wined3d_shader_sampler_map_entry *entry;
    struct wined3d_shader_resource_view *view;
    struct wined3d_shader *shader;
    unsigned int i, j;

    for (i = 0; i < WINED3D_SHADER_TYPE_COUNT; ++i)
    {
        if (!(shader_mask & (1u << i)))
            continue;

        if (!(shader = state->shader[i]))
        {
            if (i == WINED3D_SHADER_TYPE_PIXEL)
            {
                for (j = 0; j < WINED3D_MAX_FFP_TEXTURES; ++j)
                {
                    if ((view = state->shader_resource_view[WINED3D_SHADER_TYPE_PIXEL][j]))
                        wined3d_device_context_reference_resource(context, view->resource);
                }
            }
            continue;
        }

        for (j = 0; j < WINED3D_MAX_CBS; ++j)
        {
            if (state->cb[i][j].buffer)
                wined3d_device_context_reference_resource(context, &state->cb[i][j].buffer->resource);
        }

        for (j = 0; j < shader->reg_maps.sampler_map.count; ++j)
        {
            entry = &shader->reg_maps.sampler_map.entries[j];

            if (!(view = state->shader_resource_view[i][entry->resource_idx]))
                continue;

            wined3d_device_context_reference_resource(context, view->resource);
        }
    }
}

static void reference_unordered_access_resources(struct wined3d_device_context *context,
        const struct wined3d_shader *shader, struct wined3d_unordered_access_view * const *views)
{
    unsigned int i;
    uint64_t mask;

    if (!shader)
        return;

    mask = shader->reg_maps.uav_mask; /* WINESKIN: the views the shader declares */
    while (mask)
    {
        i = wined3d_bit_scan64(&mask);
        if (!views[i])
            continue;

        wined3d_device_context_reference_resource(context, views[i]->resource);
    }
}

static void wined3d_cs_exec_dispatch(struct wined3d_cs *cs, const void *data)
{
    const struct wined3d_cs_dispatch *op = data;
    struct wined3d_state *state = &cs->state;

    if (!state->shader[WINED3D_SHADER_TYPE_COMPUTE])
        WARN("No compute shader bound, skipping dispatch.\n");
    else
        cs->c.device->adapter->adapter_ops->adapter_dispatch_compute(cs->c.device, state, &op->parameters);
}

static void reference_compute_pipeline_resources(struct wined3d_device_context *context)
{
    const struct wined3d_state *state = context->state;

    reference_shader_resources(context, 1u << WINED3D_SHADER_TYPE_COMPUTE);
    reference_unordered_access_resources(context, state->shader[WINED3D_SHADER_TYPE_COMPUTE],
            state->unordered_access_view[WINED3D_PIPELINE_COMPUTE]);
}

void CDECL wined3d_device_context_dispatch(struct wined3d_device_context *context,
        unsigned int group_count_x, unsigned int group_count_y, unsigned int group_count_z)
{
    struct wined3d_cs_dispatch *op;

    wined3d_device_context_lock(context);
    op = wined3d_device_context_require_space(context, sizeof(*op), WINED3D_CS_QUEUE_DEFAULT);
    op->opcode = WINED3D_CS_OP_DISPATCH;
    op->parameters.indirect = FALSE;
    op->parameters.u.direct.group_count_x = group_count_x;
    op->parameters.u.direct.group_count_y = group_count_y;
    op->parameters.u.direct.group_count_z = group_count_z;

    reference_compute_pipeline_resources(context);

    wined3d_device_context_submit(context, WINED3D_CS_QUEUE_DEFAULT);
    wined3d_device_context_unlock(context);
}

void CDECL wined3d_device_context_dispatch_indirect(struct wined3d_device_context *context,
        struct wined3d_buffer *buffer, unsigned int offset)
{
    struct wined3d_cs_dispatch *op;

    wined3d_device_context_lock(context);
    op = wined3d_device_context_require_space(context, sizeof(*op), WINED3D_CS_QUEUE_DEFAULT);
    op->opcode = WINED3D_CS_OP_DISPATCH;
    op->parameters.indirect = TRUE;
    op->parameters.u.indirect.buffer = buffer;
    op->parameters.u.indirect.offset = offset;

    reference_compute_pipeline_resources(context);
    wined3d_device_context_reference_resource(context, &buffer->resource);

    wined3d_device_context_submit(context, WINED3D_CS_QUEUE_DEFAULT);
    wined3d_device_context_unlock(context);
}

static void wined3d_cs_select_geometry_shader(struct wined3d_cs *cs); /* WINESKIN */

static void wined3d_cs_exec_draw(struct wined3d_cs *cs, const void *data)
{
    const struct wined3d_d3d_info *d3d_info = &cs->c.device->adapter->d3d_info;
    const struct wined3d_shader *geometry_shader;
    struct wined3d_device *device = cs->c.device;
    int base_vertex_idx, load_base_vertex_idx;
    struct wined3d_state *state = &cs->state;
    const struct wined3d_cs_draw *op = data;
    unsigned int i;

    base_vertex_idx = 0;
    if (!op->parameters.indirect)
    {
        const struct wined3d_direct_draw_parameters *direct = &op->parameters.u.direct;

        /* WINESKIN: a vertex ID without the base vertex is Direct3D's already */
        /* if (op->parameters.indexed && d3d_info->draw_base_vertex_offset) */
        if (op->parameters.indexed && d3d_info->draw_base_vertex_offset && d3d_info->vertex_id_base_vertex)
            base_vertex_idx = direct->base_vertex_idx;
        else if (!op->parameters.indexed)
            base_vertex_idx = direct->start_idx;
    }

    /* ARB_draw_indirect always supports a base vertex offset. */
    if (!op->parameters.indirect && !d3d_info->draw_base_vertex_offset)
        load_base_vertex_idx = op->parameters.u.direct.base_vertex_idx;
    else
        load_base_vertex_idx = 0;

    if (state->base_vertex_index != base_vertex_idx)
    {
        state->base_vertex_index = base_vertex_idx;
        for (i = 0; i < device->context_count; ++i)
            device->contexts[i]->constant_update_mask |= WINED3D_SHADER_CONST_BASE_VERTEX_ID;
    }

    if (state->load_base_vertex_index != load_base_vertex_idx)
    {
        state->load_base_vertex_index = load_base_vertex_idx;
        device_invalidate_state(cs->c.device, STATE_BASEVERTEXINDEX);
    }

    if (state->primitive_type != op->primitive_type)
    {
        if ((geometry_shader = state->shader[WINED3D_SHADER_TYPE_GEOMETRY]) && !geometry_shader->function)
            device_invalidate_state(cs->c.device, STATE_SHADER(WINED3D_SHADER_TYPE_GEOMETRY));
        if (state->primitive_type == WINED3D_PT_POINTLIST || op->primitive_type == WINED3D_PT_POINTLIST)
        {
            device_invalidate_state(cs->c.device, STATE_SHADER(WINED3D_SHADER_TYPE_VERTEX));
            device_invalidate_state(cs->c.device, STATE_SHADER(WINED3D_SHADER_TYPE_PIXEL));
        }
        state->primitive_type = op->primitive_type;
        for (i = 0; i < device->context_count; ++i)
            device->contexts[i]->update_primitive_type = 1;
        wined3d_cs_select_geometry_shader(cs); /* WINESKIN: see wined3d_state_clamps_depth_bias(). */
    }
    if (state->patch_vertex_count != op->patch_vertex_count)
    {
        for (i = 0; i < device->context_count; ++i)
            device->contexts[i]->update_patch_vertex_count = 1;
    }
    state->patch_vertex_count = op->patch_vertex_count;

    cs->c.device->adapter->adapter_ops->adapter_draw_primitive(cs->c.device, state, &op->parameters);
}

static void reference_graphics_pipeline_resources(struct wined3d_device_context *context,
        bool indexed, const struct wined3d_d3d_info *d3d_info)
{
    const struct wined3d_state *state = context->state;
    unsigned int i;

    if (indexed)
        wined3d_device_context_reference_resource(context, &state->index_buffer->resource);
    for (i = 0; i < ARRAY_SIZE(state->streams); ++i)
    {
        if (state->streams[i].buffer)
            wined3d_device_context_reference_resource(context, &state->streams[i].buffer->resource);
    }
    for (i = 0; i < ARRAY_SIZE(state->stream_output); ++i)
    {
        if (state->stream_output[i].buffer)
            wined3d_device_context_reference_resource(context, &state->stream_output[i].buffer->resource);
    }
    for (i = 0; i < d3d_info->limits.max_rt_count; ++i)
    {
        if (state->fb.render_targets[i])
            wined3d_device_context_reference_resource(context, state->fb.render_targets[i]->resource);
    }
    for (i = 0; i < WINED3D_PUSH_CONSTANTS_COUNT; ++i)
    {
        if (context->device->push_constants[i])
            wined3d_device_context_reference_resource(context, &context->device->push_constants[i]->resource);
    }
    if (state->fb.depth_stencil)
        wined3d_device_context_reference_resource(context, state->fb.depth_stencil->resource);
    reference_shader_resources(context, ~(1u << WINED3D_SHADER_TYPE_COMPUTE));
    reference_unordered_access_resources(context, state->shader[WINED3D_SHADER_TYPE_PIXEL],
            state->unordered_access_view[WINED3D_PIPELINE_GRAPHICS]);
}

void wined3d_device_context_emit_draw(struct wined3d_device_context *context,
        enum wined3d_primitive_type primitive_type, unsigned int patch_vertex_count, int base_vertex_idx,
        unsigned int start_idx, unsigned int index_count, unsigned int start_instance, unsigned int instance_count,
        bool indexed)
{
    const struct wined3d_d3d_info *d3d_info = &context->device->adapter->d3d_info;
    struct wined3d_cs_draw *op;

    op = wined3d_device_context_require_space(context, sizeof(*op), WINED3D_CS_QUEUE_DEFAULT);
    op->opcode = WINED3D_CS_OP_DRAW;
    op->primitive_type = primitive_type;
    op->patch_vertex_count = patch_vertex_count;
    op->parameters.indirect = FALSE;
    op->parameters.u.direct.base_vertex_idx = base_vertex_idx;
    op->parameters.u.direct.start_idx = start_idx;
    op->parameters.u.direct.index_count = index_count;
    op->parameters.u.direct.start_instance = start_instance;
    op->parameters.u.direct.instance_count = instance_count;
    op->parameters.indexed = indexed;

    reference_graphics_pipeline_resources(context, indexed, d3d_info);

    wined3d_device_context_submit(context, WINED3D_CS_QUEUE_DEFAULT);
}

void CDECL wined3d_device_context_draw_indirect(struct wined3d_device_context *context,
        struct wined3d_buffer *buffer, unsigned int offset, bool indexed)
{
    const struct wined3d_d3d_info *d3d_info = &context->device->adapter->d3d_info;
    const struct wined3d_state *state = context->state;
    struct wined3d_cs_draw *op;

    wined3d_device_context_lock(context);

    if (indexed && !state->index_buffer)
    {
        wined3d_device_context_unlock(context);
        return;
    }

    op = wined3d_device_context_require_space(context, sizeof(*op), WINED3D_CS_QUEUE_DEFAULT);
    op->opcode = WINED3D_CS_OP_DRAW;
    op->primitive_type = state->primitive_type;
    op->patch_vertex_count = state->patch_vertex_count;
    op->parameters.indirect = TRUE;
    op->parameters.u.indirect.buffer = buffer;
    op->parameters.u.indirect.offset = offset;
    op->parameters.indexed = indexed;

    reference_graphics_pipeline_resources(context, indexed, d3d_info);
    wined3d_device_context_reference_resource(context, &buffer->resource);

    wined3d_device_context_submit(context, WINED3D_CS_QUEUE_DEFAULT);
    wined3d_device_context_unlock(context);
}

/* WINESKIN: with the multithreaded OpenGL engine of macOS (winemac.drv's MultithreadedOpenGL, on by
 * default) glFlush() waits until the engine has run every command queued before it and submitted
 * them, and with vsync a submission waits while the previous frame's buffer swap is pending. The
 * Witness flushes and then waits for its occlusion queries (GetData() without
 * D3D11_ASYNC_GETDATA_DONOTFLUSH flushes) every frame: 12.5 ms a frame in the flush with vsync on,
 * 30 fps, against 33.7 fps without it. Query results don't need the flush: the engine submits at
 * every buffer swap and whenever its command buffer fills, and polling a query doesn't wait for a
 * submission, and a flush while the command stream thread has nothing to do still keeps it from the
 * next commands until the submission is done. So the flush waits: a buffer swap flushes everything
 * before it, waits for a mapped resource or a fence flush themselves, and the command stream thread
 * flushes when queries have been pending for WINED3D_CS_FLUSH_DELAY_MS with none completing
 * while it had no commands, as a query that can't complete before a submission would (and see
 * WINED3D_CS_SHORT_FLUSH_LIMIT_US). Without a
 * command stream thread the flush is immediate. */
#define WINED3D_CS_FLUSH_DELAY_MS 50
/* WINESKIN: an application whose queries complete only after a flush (Rez Infinite's Area X: every
 * frame waited the 50 ms, 18 fps) is found out: once WINED3D_CS_FLUSHES_HELPED idle flushes in a row
 * were followed by a query completing, the command stream flushes after
 * WINED3D_CS_SHORT_FLUSH_DELAY_US of idleness; an idle flush that no query completes after brings
 * the long delay back. */
#define WINED3D_CS_SHORT_FLUSH_DELAY_US 500
#define WINED3D_CS_FLUSHES_HELPED 3
/* WINESKIN: commands of other threads (objects they create and release, small uploads) can keep the
 * command stream from being idle that long for as long as they come, and a fence the application
 * waits for would never complete. So the idleness needed is bounded by the age of the flush: one asked
 * for WINED3D_CS_FLUSH_DELAY_MS ago happens whether or not there are commands, and once flushes are
 * known to help, one asked for WINED3D_CS_SHORT_FLUSH_LIMIT_US ago happens as soon as the queues are
 * empty. Both need pending queries of which none has completed meanwhile. */
#define WINED3D_CS_SHORT_FLUSH_LIMIT_US 2000

static LONGLONG wineskin_qpc(void)
{
    LARGE_INTEGER t;

    QueryPerformanceCounter(&t);
    return t.QuadPart;
}
static void wined3d_cs_flush_deferred(struct wined3d_cs *cs)
{
    struct wined3d_context *context;

    if (!cs->flush_deferred) /* WINESKIN */
        return;
    cs->flush_deferred = FALSE;
    context = context_acquire(cs->c.device, NULL, 0);
    cs->c.device->adapter->adapter_ops->adapter_flush_context(context);
    context_release(context);
}

static void wined3d_cs_exec_flush(struct wined3d_cs *cs, const void *data)
{
    // struct wined3d_context *context;

    TRACE_(d3d_perf)("Flushing adapter.\n");
    /* WINESKIN: see wined3d_cs_flush_deferred() */
    if (!cs->flush_deferred)
        cs->flush_deferred_time = wineskin_qpc();
    cs->flush_deferred = TRUE;
    if (!cs->thread)
        wined3d_cs_flush_deferred(cs);
    // context = context_acquire(cs->c.device, NULL, 0);
    // cs->c.device->adapter->adapter_ops->adapter_flush_context(context);
    // context_release(context);
}

static void wined3d_cs_flush(struct wined3d_device_context *context)
{
    struct wined3d_cs *cs = wined3d_cs_from_context(context);
    struct wined3d_cs_flush *op;

    op = wined3d_device_context_require_space(context, sizeof(*op), WINED3D_CS_QUEUE_DEFAULT);
    op->opcode = WINED3D_CS_OP_FLUSH;

    wined3d_device_context_submit(context, WINED3D_CS_QUEUE_DEFAULT);
    cs->queries_flushed = TRUE;
}

static void wined3d_cs_exec_set_predication(struct wined3d_cs *cs, const void *data)
{
    const struct wined3d_cs_set_predication *op = data;

    cs->state.predicate = op->predicate;
    cs->state.predicate_value = op->value;
}

void wined3d_device_context_emit_set_predication(struct wined3d_device_context *context,
        struct wined3d_query *predicate, BOOL value)
{
    struct wined3d_cs_set_predication *op;

    op = wined3d_device_context_require_space(context, sizeof(*op), WINED3D_CS_QUEUE_DEFAULT);
    op->opcode = WINED3D_CS_OP_SET_PREDICATION;
    op->predicate = predicate;
    op->value = value;

    wined3d_device_context_submit(context, WINED3D_CS_QUEUE_DEFAULT);
}

static void wined3d_cs_exec_set_viewports(struct wined3d_cs *cs, const void *data)
{
    const struct wined3d_cs_set_viewports *op = data;

    if (op->viewport_count)
        memcpy(cs->state.viewports, op->viewports, op->viewport_count * sizeof(*op->viewports));
    else
        memset(cs->state.viewports, 0, sizeof(*cs->state.viewports));
    cs->state.viewport_count = op->viewport_count;
    device_invalidate_state(cs->c.device, STATE_VIEWPORT);
}

void wined3d_device_context_emit_set_viewports(struct wined3d_device_context *context, unsigned int viewport_count,
        const struct wined3d_viewport *viewports)
{
    struct wined3d_cs_set_viewports *op;

    op = wined3d_device_context_require_space(context,
            FIELD_OFFSET(struct wined3d_cs_set_viewports,viewports[viewport_count]), WINED3D_CS_QUEUE_DEFAULT);
    op->opcode = WINED3D_CS_OP_SET_VIEWPORTS;
    memcpy(op->viewports, viewports, viewport_count * sizeof(*viewports));
    op->viewport_count = viewport_count;

    wined3d_device_context_submit(context, WINED3D_CS_QUEUE_DEFAULT);
}

static void wined3d_cs_exec_set_scissor_rects(struct wined3d_cs *cs, const void *data)
{
    const struct wined3d_cs_set_scissor_rects *op = data;

    if (op->rect_count)
        memcpy(cs->state.scissor_rects, op->rects, op->rect_count * sizeof(*op->rects));
    else
        SetRectEmpty(cs->state.scissor_rects);
    cs->state.scissor_rect_count = op->rect_count;
    device_invalidate_state(cs->c.device, STATE_SCISSORRECT);
}

void wined3d_device_context_emit_set_scissor_rects(struct wined3d_device_context *context,
        unsigned int rect_count, const RECT *rects)
{
    struct wined3d_cs_set_scissor_rects *op;

    op = wined3d_device_context_require_space(context, FIELD_OFFSET(struct wined3d_cs_set_scissor_rects, rects[rect_count]),
            WINED3D_CS_QUEUE_DEFAULT);
    op->opcode = WINED3D_CS_OP_SET_SCISSOR_RECTS;
    memcpy(op->rects, rects, rect_count * sizeof(*rects));
    op->rect_count = rect_count;

    wined3d_device_context_submit(context, WINED3D_CS_QUEUE_DEFAULT);
}

static void wined3d_cs_exec_set_rendertarget_views(struct wined3d_cs *cs, const void *data)
{
    const struct wined3d_cs_set_rendertarget_views *op = data;
    struct wined3d_device *device = cs->c.device;
    unsigned int i;

    for (i = 0; i < op->count; ++i)
    {
        struct wined3d_rendertarget_view *prev = cs->state.fb.render_targets[op->start_idx + i];
        struct wined3d_rendertarget_view *view = op->views[i];
        bool prev_alpha_swizzle, curr_alpha_swizzle;
        bool prev_srgb_write, curr_srgb_write;

        cs->state.fb.render_targets[op->start_idx + i] = view;

        prev_alpha_swizzle = prev && prev->format->id == WINED3DFMT_A8_UNORM;
        curr_alpha_swizzle = view && view->format->id == WINED3DFMT_A8_UNORM;
        if (prev_alpha_swizzle != curr_alpha_swizzle)
        {
            device_invalidate_state(device, STATE_SHADER(WINED3D_SHADER_TYPE_PIXEL));
            /* WINESKIN: see wined3d_rendertarget_view_alpha_swizzle(). */
            device_invalidate_state(device, STATE_BLEND);
        }
        /* WINESKIN: see wined3d_rendertarget_view.uint_unorm */
        if ((prev ? prev->uint_unorm : 0) != (view ? view->uint_unorm : 0))
            device_invalidate_state(device, STATE_SHADER(WINED3D_SHADER_TYPE_PIXEL));

        if (!(device->adapter->d3d_info.wined3d_creation_flags & WINED3D_SRGB_READ_WRITE_CONTROL)
                || cs->state.extra_ps_args.srgb_write)
        {
            prev_srgb_write = prev && prev->format_caps & WINED3D_FORMAT_CAP_SRGB_WRITE;
            curr_srgb_write = view && view->format_caps & WINED3D_FORMAT_CAP_SRGB_WRITE;
            if (prev_srgb_write != curr_srgb_write)
                device_invalidate_state(device, STATE_SHADER(WINED3D_SHADER_TYPE_PIXEL));
        }
    }

    device_invalidate_state(device, STATE_FRAMEBUFFER);
    wined3d_cs_select_geometry_shader(cs); /* WINESKIN: see wined3d_state_forced_samples(). */
}

void wined3d_device_context_emit_set_rendertarget_views(struct wined3d_device_context *context,
        unsigned int start_idx, unsigned int count, struct wined3d_rendertarget_view *const *views)
{
    struct wined3d_cs_set_rendertarget_views *op;

    op = wined3d_device_context_require_space(context,
            offsetof(struct wined3d_cs_set_rendertarget_views, views[count]), WINED3D_CS_QUEUE_DEFAULT);
    op->opcode = WINED3D_CS_OP_SET_RENDERTARGET_VIEWS;
    op->start_idx = start_idx;
    op->count = count;
    memcpy(op->views, views, count * sizeof(*views));

    wined3d_device_context_submit(context, WINED3D_CS_QUEUE_DEFAULT);
}

static void wined3d_cs_exec_set_depth_stencil_view(struct wined3d_cs *cs, const void *data)
{
    const struct wined3d_cs_set_depth_stencil_view *op = data;
    struct wined3d_device *device = cs->c.device;
    struct wined3d_rendertarget_view *prev;

    if ((prev = cs->state.fb.depth_stencil) && prev->resource->type != WINED3D_RTYPE_BUFFER)
    {
        struct wined3d_texture *prev_texture = texture_from_resource(prev->resource);

        if (device->swapchains[0]->state.desc.flags & WINED3D_SWAPCHAIN_DISCARD_DEPTHSTENCIL
                || prev_texture->flags & WINED3D_TEXTURE_DISCARD)
            wined3d_texture_validate_location(prev_texture,
                    prev->sub_resource_idx, WINED3D_LOCATION_DISCARDED);
    }

    cs->state.fb.depth_stencil = op->view;
    wined3d_cs_select_geometry_shader(cs); /* WINESKIN: see wined3d_state_forced_samples(). */

    if (!prev != !op->view)
    {
        /* Swapping NULL / non NULL depth stencil affects the depth and tests */
        device_invalidate_state(device, STATE_DEPTH_STENCIL);
        device_invalidate_state(device, STATE_STENCIL_REF);
        device_invalidate_state(device, STATE_RASTERIZER);
    }
    else if (prev)
    {
        /* WINESKIN: the geometry shader's depth bias follows the depth
         * format's kind and size too (wined3d_state_clamps_depth_bias()). */
        if (prev->format->depth_bias_scale != op->view->format->depth_bias_scale
                || prev->format->depth_size != op->view->format->depth_size
                || ((prev->format->attrs ^ op->view->format->attrs) & WINED3D_FORMAT_ATTR_FLOAT))
            device_invalidate_state(device, STATE_RASTERIZER);
        if (prev->format->stencil_size != op->view->format->stencil_size)
            device_invalidate_state(device, STATE_STENCIL_REF);
    }

    device_invalidate_state(device, STATE_FRAMEBUFFER);
}

void wined3d_device_context_emit_set_depth_stencil_view(struct wined3d_device_context *context,
        struct wined3d_rendertarget_view *view)
{
    struct wined3d_cs_set_depth_stencil_view *op;

    op = wined3d_device_context_require_space(context, sizeof(*op), WINED3D_CS_QUEUE_DEFAULT);
    op->opcode = WINED3D_CS_OP_SET_DEPTH_STENCIL_VIEW;
    op->view = view;

    wined3d_device_context_submit(context, WINED3D_CS_QUEUE_DEFAULT);
}

static void wined3d_cs_exec_set_vertex_declaration(struct wined3d_cs *cs, const void *data)
{
    const struct wined3d_cs_set_vertex_declaration *op = data;

    cs->state.vertex_declaration = op->declaration;
    device_invalidate_state(cs->c.device, STATE_VDECL);
}

void wined3d_device_context_emit_set_vertex_declaration(struct wined3d_device_context *context,
        struct wined3d_vertex_declaration *declaration)
{
    struct wined3d_cs_set_vertex_declaration *op;

    op = wined3d_device_context_require_space(context, sizeof(*op), WINED3D_CS_QUEUE_DEFAULT);
    op->opcode = WINED3D_CS_OP_SET_VERTEX_DECLARATION;
    op->declaration = declaration;

    wined3d_device_context_submit(context, WINED3D_CS_QUEUE_DEFAULT);
}

static void wined3d_cs_exec_set_stream_sources(struct wined3d_cs *cs, const void *data)
{
    const struct wined3d_cs_set_stream_sources *op = data;
    unsigned int i;

    for (i = 0; i < op->count; ++i)
    {
        struct wined3d_buffer *prev = cs->state.streams[op->start_idx + i].buffer;
        struct wined3d_buffer *buffer = op->streams[i].buffer;

        if (buffer)
            ++buffer->resource.bind_count;
        if (prev)
            --prev->resource.bind_count;
    }

    memcpy(&cs->state.streams[op->start_idx], op->streams, op->count * sizeof(*op->streams));
    device_invalidate_state(cs->c.device, STATE_STREAMSRC);
}

void wined3d_device_context_emit_set_stream_sources(struct wined3d_device_context *context,
        unsigned int start_idx, unsigned int count, const struct wined3d_stream_state *streams)
{
    struct wined3d_cs_set_stream_sources *op;

    op = wined3d_device_context_require_space(context,
            offsetof(struct wined3d_cs_set_stream_sources, streams[count]), WINED3D_CS_QUEUE_DEFAULT);
    op->opcode = WINED3D_CS_OP_SET_STREAM_SOURCES;
    op->start_idx = start_idx;
    op->count = count;
    memcpy(op->streams, streams, count * sizeof(*streams));

    wined3d_device_context_submit(context, WINED3D_CS_QUEUE_DEFAULT);
}

static void wined3d_cs_exec_set_stream_outputs(struct wined3d_cs *cs, const void *data)
{
    const struct wined3d_cs_set_stream_outputs *op = data;
    unsigned int i;

    for (i = 0; i < WINED3D_MAX_STREAM_OUTPUT_BUFFERS; ++i)
    {
        struct wined3d_buffer *prev = cs->state.stream_output[i].buffer;
        struct wined3d_buffer *buffer = op->outputs[i].buffer;

        if (buffer)
            ++buffer->resource.bind_count;
        if (prev)
            --prev->resource.bind_count;
    }

    memcpy(cs->state.stream_output, op->outputs, sizeof(op->outputs));
    device_invalidate_state(cs->c.device, STATE_STREAM_OUTPUT);
}

void wined3d_device_context_emit_set_stream_outputs(struct wined3d_device_context *context,
        const struct wined3d_stream_output outputs[WINED3D_MAX_STREAM_OUTPUT_BUFFERS])
{
    struct wined3d_cs_set_stream_outputs *op;

    op = wined3d_device_context_require_space(context, sizeof(*op), WINED3D_CS_QUEUE_DEFAULT);
    op->opcode = WINED3D_CS_OP_SET_STREAM_OUTPUTS;
    memcpy(op->outputs, outputs, sizeof(op->outputs));

    wined3d_device_context_submit(context, WINED3D_CS_QUEUE_DEFAULT);
}

static void wined3d_cs_exec_set_index_buffer(struct wined3d_cs *cs, const void *data)
{
    const struct wined3d_cs_set_index_buffer *op = data;
    struct wined3d_buffer *prev;

    prev = cs->state.index_buffer;
    cs->state.index_buffer = op->buffer;
    cs->state.index_format = op->format_id;
    cs->state.index_offset = op->offset;

    if (op->buffer)
        ++op->buffer->resource.bind_count;
    if (prev)
        --prev->resource.bind_count;

    device_invalidate_state(cs->c.device, STATE_INDEXBUFFER);
}

void wined3d_device_context_emit_set_index_buffer(struct wined3d_device_context *context, struct wined3d_buffer *buffer,
        enum wined3d_format_id format_id, unsigned int offset)
{
    struct wined3d_cs_set_index_buffer *op;

    op = wined3d_device_context_require_space(context, sizeof(*op), WINED3D_CS_QUEUE_DEFAULT);
    op->opcode = WINED3D_CS_OP_SET_INDEX_BUFFER;
    op->buffer = buffer;
    op->format_id = format_id;
    op->offset = offset;

    wined3d_device_context_submit(context, WINED3D_CS_QUEUE_DEFAULT);
}

static void wined3d_cs_exec_set_constant_buffers(struct wined3d_cs *cs, const void *data)
{
    const struct wined3d_cs_set_constant_buffers *op = data;
    unsigned int i;

    for (i = 0; i < op->count; ++i)
    {
        struct wined3d_buffer *prev = cs->state.cb[op->type][op->start_idx + i].buffer;
        struct wined3d_buffer *buffer = op->buffers[i].buffer;

        cs->state.cb[op->type][op->start_idx + i] = op->buffers[i];

        if (buffer)
            ++buffer->resource.bind_count;
        if (prev)
            --prev->resource.bind_count;
    }

    device_invalidate_state(cs->c.device, STATE_CONSTANT_BUFFER(op->type));
}

void wined3d_device_context_emit_set_constant_buffers(struct wined3d_device_context *context,
        enum wined3d_shader_type type, unsigned int start_idx, unsigned int count,
        const struct wined3d_constant_buffer_state *buffers)
{
    struct wined3d_cs_set_constant_buffers *op;

    op = wined3d_device_context_require_space(context, offsetof(struct wined3d_cs_set_constant_buffers, buffers[count]),
            WINED3D_CS_QUEUE_DEFAULT);
    op->opcode = WINED3D_CS_OP_SET_CONSTANT_BUFFERS;
    op->type = type;
    op->start_idx = start_idx;
    op->count = count;
    memcpy(op->buffers, buffers, count * sizeof(*buffers));

    wined3d_device_context_submit(context, WINED3D_CS_QUEUE_DEFAULT);
}

static bool texture_binding_might_invalidate_ps(struct wined3d_shader_resource_view *view,
        struct wined3d_shader_resource_view *prev, const struct wined3d_d3d_info *d3d_info)
{
    unsigned int old_usage, new_usage;
    const struct wined3d_format *old_format, *new_format;

    if (!prev)
        return true;

    /* 1.x pixel shaders need to be recompiled based on the resource type. */
    old_usage = prev->resource->usage;
    new_usage = view->resource->usage;
    if (view->resource->type != prev->resource->type
            || ((old_usage & WINED3DUSAGE_LEGACY_CUBEMAP) != (new_usage & WINED3DUSAGE_LEGACY_CUBEMAP)))
        return true;

    old_format = prev->resource->format;
    new_format = view->resource->format;
    if ((old_format->attrs & WINED3D_FORMAT_ATTR_SHADOW) != (new_format->attrs & WINED3D_FORMAT_ATTR_SHADOW))
        return true;

    if (is_same_fixup(old_format->color_fixup, new_format->color_fixup))
        return false;

    if (can_use_texture_swizzle(d3d_info, new_format) && can_use_texture_swizzle(d3d_info, old_format))
        return false;

    return true;
}

static void wined3d_cs_exec_set_texture(struct wined3d_cs *cs, const void *data)
{
    const struct wined3d_d3d_info *d3d_info = &cs->c.device->adapter->d3d_info;
    const struct wined3d_cs_set_texture *op = data;
    struct wined3d_shader_resource_view *prev;

    prev = cs->state.shader_resource_view[op->shader_type][op->bind_index];
    cs->state.shader_resource_view[op->shader_type][op->bind_index] = op->view;

    if (op->view)
    {
        ++op->view->resource->bind_count;

        if (op->shader_type == WINED3D_SHADER_TYPE_PIXEL)
        {
            if (texture_binding_might_invalidate_ps(op->view, prev, d3d_info))
                device_invalidate_state(cs->c.device, STATE_SHADER(WINED3D_SHADER_TYPE_PIXEL));
        }
    }

    if (prev)
        --prev->resource->bind_count;

    device_invalidate_state(cs->c.device, STATE_GRAPHICS_SHADER_RESOURCE_BINDING);
}

void wined3d_device_context_emit_set_texture(struct wined3d_device_context *context,
        enum wined3d_shader_type shader_type, unsigned int bind_index, struct wined3d_shader_resource_view *view)
{
    struct wined3d_cs_set_texture *op;

    op = wined3d_device_context_require_space(context, sizeof(*op), WINED3D_CS_QUEUE_DEFAULT);
    op->opcode = WINED3D_CS_OP_SET_TEXTURE;
    op->shader_type = shader_type;
    op->bind_index = bind_index;
    op->view = view;

    wined3d_device_context_submit(context, WINED3D_CS_QUEUE_DEFAULT);
}

static void wined3d_cs_exec_set_shader_resource_views(struct wined3d_cs *cs, const void *data)
{
    const struct wined3d_cs_set_shader_resource_views *op = data;
    unsigned int i;

    for (i = 0; i < op->count; ++i)
    {
        struct wined3d_shader_resource_view *prev = cs->state.shader_resource_view[op->type][op->start_idx + i];
        struct wined3d_shader_resource_view *view = op->views[i];

        cs->state.shader_resource_view[op->type][op->start_idx + i] = view;

        if (view)
            ++view->resource->bind_count;
        if (prev)
            --prev->resource->bind_count;
    }

    if (op->type != WINED3D_SHADER_TYPE_COMPUTE)
        device_invalidate_state(cs->c.device, STATE_GRAPHICS_SHADER_RESOURCE_BINDING);
    else
        device_invalidate_state(cs->c.device, STATE_COMPUTE_SHADER_RESOURCE_BINDING);
}

void wined3d_device_context_emit_set_shader_resource_views(struct wined3d_device_context *context,
        enum wined3d_shader_type type, unsigned int start_idx, unsigned int count,
        struct wined3d_shader_resource_view *const *views)
{
    struct wined3d_cs_set_shader_resource_views *op;

    op = wined3d_device_context_require_space(context,
            offsetof(struct wined3d_cs_set_shader_resource_views, views[count]), WINED3D_CS_QUEUE_DEFAULT);
    op->opcode = WINED3D_CS_OP_SET_SHADER_RESOURCE_VIEWS;
    op->type = type;
    op->start_idx = start_idx;
    op->count = count;
    memcpy(op->views, views, count * sizeof(*views));

    wined3d_device_context_submit(context, WINED3D_CS_QUEUE_DEFAULT);
}

static void wined3d_cs_exec_set_unordered_access_views(struct wined3d_cs *cs, const void *data)
{
    const struct wined3d_cs_set_unordered_access_views *op = data;
    unsigned int i;

    for (i = 0; i < op->count; ++i)
    {
        struct wined3d_unordered_access_view *prev = cs->state.unordered_access_view[op->pipeline][op->start_idx + i];
        struct wined3d_unordered_access_view *view = op->uavs[i].view;
        unsigned int initial_count = op->uavs[i].initial_count;

        cs->state.unordered_access_view[op->pipeline][op->start_idx + i] = view;

        if (view)
            ++view->resource->bind_count;
        if (prev)
            --prev->resource->bind_count;

        if (view && initial_count != ~0u)
        {
            struct wined3d_context *context;

            /* WINESKIN: in the open OpenCL batch if there is one, see wined3d_cl_set_uav_counter() */
            context = context_acquire(cs->c.device, NULL, 0);
            if (!wined3d_cl_set_uav_counter(wined3d_context_gl(context), view, initial_count))
            {
                if (wined3d_cl_batch_uses_resource(cs->c.device, view->resource))
                    wined3d_cl_flush_batch_for_op(cs->c.device, WINED3D_CS_OP_SET_UNORDERED_ACCESS_VIEWS,
                            wined3d_cl_words_dirty(cs->c.device, view->resource));
                wined3d_unordered_access_view_set_counter(view, initial_count);
            }
            context_release(context);
        }
    }

    device_invalidate_state(cs->c.device, STATE_UNORDERED_ACCESS_VIEW_BINDING(op->pipeline));
    if (op->pipeline == WINED3D_PIPELINE_GRAPHICS) /* WINESKIN: see wined3d_state_forced_samples(). */
        wined3d_cs_select_geometry_shader(cs);
}

void wined3d_device_context_emit_set_unordered_access_views(struct wined3d_device_context *context,
        enum wined3d_pipeline pipeline, unsigned int start_idx, unsigned int count,
        struct wined3d_unordered_access_view *const *views, const unsigned int *initial_counts)
{
    struct wined3d_cs_set_unordered_access_views *op;
    unsigned int i;

    op = wined3d_device_context_require_space(context,
            offsetof(struct wined3d_cs_set_unordered_access_views, uavs[count]), WINED3D_CS_QUEUE_DEFAULT);
    op->opcode = WINED3D_CS_OP_SET_UNORDERED_ACCESS_VIEWS;
    op->pipeline = pipeline;
    op->start_idx = start_idx;
    op->count = count;
    for (i = 0; i < count; ++i)
    {
        op->uavs[i].view = views[i];
        op->uavs[i].initial_count = initial_counts ? initial_counts[i] : ~0u;
    }

    wined3d_device_context_submit(context, WINED3D_CS_QUEUE_DEFAULT);
}

static void wined3d_cs_exec_set_samplers(struct wined3d_cs *cs, const void *data)
{
    const struct wined3d_cs_set_samplers *op = data;
    unsigned int i;

    for (i = 0; i < op->count; ++i)
        cs->state.sampler[op->type][op->start_idx + i] = op->samplers[i];

    if (op->type != WINED3D_SHADER_TYPE_COMPUTE)
        device_invalidate_state(cs->c.device, STATE_GRAPHICS_SHADER_RESOURCE_BINDING);
    else
        device_invalidate_state(cs->c.device, STATE_COMPUTE_SHADER_RESOURCE_BINDING);
}

void wined3d_device_context_emit_set_samplers(struct wined3d_device_context *context, enum wined3d_shader_type type,
        unsigned int start_idx, unsigned int count, struct wined3d_sampler *const *samplers)
{
    struct wined3d_cs_set_samplers *op;

    op = wined3d_device_context_require_space(context, offsetof(struct wined3d_cs_set_samplers, samplers[count]),
            WINED3D_CS_QUEUE_DEFAULT);
    op->opcode = WINED3D_CS_OP_SET_SAMPLERS;
    op->type = type;
    op->start_idx = start_idx;
    op->count = count;
    memcpy(op->samplers, samplers, count * sizeof(*samplers));

    wined3d_device_context_submit(context, WINED3D_CS_QUEUE_DEFAULT);
}

/* WINESKIN: without a geometry shader of the application's, the geometry
 * shader is the layer_gs of the last shader before it, if it has one
 * (wined3d_shader.layer_gs), or its tir_gs while the draw rasterizes at a
 * forced sample count (wined3d_state_forced_samples()) or clamps its depth
 * bias (wined3d_state_clamps_depth_bias()). */
static void wined3d_cs_select_geometry_shader(struct wined3d_cs *cs)
{
    const struct wined3d_d3d_info *d3d_info = &cs->c.device->adapter->d3d_info;
    struct wined3d_shader *last = cs->state.shader[WINED3D_SHADER_TYPE_DOMAIN], *gs;

    if (!last || !cs->state.shader[WINED3D_SHADER_TYPE_HULL])
        last = cs->state.shader[WINED3D_SHADER_TYPE_VERTEX];
    if (!(gs = cs->state.app_geometry_shader))
    {
        gs = last ? last->layer_gs : NULL;
        if (last && (wined3d_state_forced_samples(&cs->state, d3d_info)
                || wined3d_state_clamps_depth_bias(&cs->state, d3d_info)))
            gs = wined3d_shader_get_tir_gs(last);
    }
    if (cs->state.shader[WINED3D_SHADER_TYPE_GEOMETRY] != gs)
    {
        cs->state.shader[WINED3D_SHADER_TYPE_GEOMETRY] = gs;
        device_invalidate_state(cs->c.device, STATE_SHADER(WINED3D_SHADER_TYPE_GEOMETRY));
    }
}

static void wined3d_cs_exec_set_shader(struct wined3d_cs *cs, const void *data)
{
    const struct wined3d_cs_set_shader *op = data;

    /* CB binding may have been skipped earlier if the shader wasn't set, so make it happen. */
    if (!cs->state.shader[op->type] && op->shader)
        device_invalidate_state(cs->c.device, STATE_CONSTANT_BUFFER(op->type));
    cs->state.shader[op->type] = op->shader;
    device_invalidate_state(cs->c.device, STATE_SHADER(op->type));
    if (op->type != WINED3D_SHADER_TYPE_COMPUTE)
        device_invalidate_state(cs->c.device, STATE_GRAPHICS_SHADER_RESOURCE_BINDING);
    else
        device_invalidate_state(cs->c.device, STATE_COMPUTE_SHADER_RESOURCE_BINDING);

    if (op->type == WINED3D_SHADER_TYPE_GEOMETRY)
        cs->state.app_geometry_shader = op->shader;
    if (op->type != WINED3D_SHADER_TYPE_PIXEL && op->type != WINED3D_SHADER_TYPE_COMPUTE)
        wined3d_cs_select_geometry_shader(cs);
}

void wined3d_device_context_emit_set_shader(struct wined3d_device_context *context,
        enum wined3d_shader_type type, struct wined3d_shader *shader)
{
    struct wined3d_cs_set_shader *op;

    op = wined3d_device_context_require_space(context, sizeof(*op), WINED3D_CS_QUEUE_DEFAULT);
    op->opcode = WINED3D_CS_OP_SET_SHADER;
    op->type = type;
    op->shader = shader;

    wined3d_device_context_submit(context, WINED3D_CS_QUEUE_DEFAULT);
}

static void wined3d_cs_exec_set_blend_state(struct wined3d_cs *cs, const void *data)
{
    const struct wined3d_cs_set_blend_state *op = data;
    struct wined3d_device *device = cs->c.device;
    struct wined3d_state *state = &cs->state;

    if (state->blend_state != op->state)
    {
        state->blend_state = op->state;
        device_invalidate_state(device, STATE_BLEND);
    }
    state->blend_factor = op->factor;
    device_invalidate_state(device, STATE_BLEND_FACTOR);
    state->sample_mask = op->sample_mask;
    device_invalidate_state(device, STATE_SAMPLE_MASK);
    for (unsigned int i = 0; i < device->context_count; ++i)
        device->contexts[i]->update_multisample_state = 1;
}

void wined3d_device_context_emit_set_blend_state(struct wined3d_device_context *context,
        struct wined3d_blend_state *state, const struct wined3d_color *blend_factor, unsigned int sample_mask)
{
    struct wined3d_cs_set_blend_state *op;

    op = wined3d_device_context_require_space(context, sizeof(*op), WINED3D_CS_QUEUE_DEFAULT);
    op->opcode = WINED3D_CS_OP_SET_BLEND_STATE;
    op->state = state;
    op->factor = *blend_factor;
    op->sample_mask = sample_mask;

    wined3d_device_context_submit(context, WINED3D_CS_QUEUE_DEFAULT);
}

static void wined3d_cs_exec_set_depth_stencil_state(struct wined3d_cs *cs, const void *data)
{
    const struct wined3d_cs_set_depth_stencil_state *op = data;
    struct wined3d_state *state = &cs->state;

    if (state->depth_stencil_state != op->state)
    {
        state->depth_stencil_state = op->state;
        device_invalidate_state(cs->c.device, STATE_DEPTH_STENCIL);
    }
    state->stencil_ref = op->stencil_ref;
    device_invalidate_state(cs->c.device, STATE_STENCIL_REF);
}

void wined3d_device_context_emit_set_depth_stencil_state(struct wined3d_device_context *context,
        struct wined3d_depth_stencil_state *state, unsigned int stencil_ref)
{
    struct wined3d_cs_set_depth_stencil_state *op;

    op = wined3d_device_context_require_space(context, sizeof(*op), WINED3D_CS_QUEUE_DEFAULT);
    op->opcode = WINED3D_CS_OP_SET_DEPTH_STENCIL_STATE;
    op->state = state;
    op->stencil_ref = stencil_ref;

    wined3d_device_context_submit(context, WINED3D_CS_QUEUE_DEFAULT);
}

static void wined3d_cs_exec_set_rasterizer_state(struct wined3d_cs *cs, const void *data)
{
    const struct wined3d_cs_set_rasterizer_state *op = data;

    cs->state.rasterizer_state = op->state;
    device_invalidate_state(cs->c.device, STATE_RASTERIZER);
    wined3d_cs_select_geometry_shader(cs); /* WINESKIN */
}

void wined3d_device_context_emit_set_rasterizer_state(struct wined3d_device_context *context,
        struct wined3d_rasterizer_state *rasterizer_state)
{
    struct wined3d_cs_set_rasterizer_state *op;

    op = wined3d_device_context_require_space(context, sizeof(*op), WINED3D_CS_QUEUE_DEFAULT);
    op->opcode = WINED3D_CS_OP_SET_RASTERIZER_STATE;
    op->state = rasterizer_state;

    wined3d_device_context_submit(context, WINED3D_CS_QUEUE_DEFAULT);
}

static void wined3d_cs_exec_set_depth_bounds(struct wined3d_cs *cs, const void *data)
{
    const struct wined3d_cs_set_depth_bounds *op = data;

    cs->state.depth_bounds_enable = op->enable;
    cs->state.depth_bounds_min = op->min_depth;
    cs->state.depth_bounds_max = op->max_depth;
    device_invalidate_state(cs->c.device, STATE_DEPTH_BOUNDS);
}

void wined3d_device_context_set_depth_bounds(struct wined3d_device_context *context,
        bool enable, float min_depth, float max_depth)
{
    struct wined3d_cs_set_depth_bounds *op;

    op = wined3d_device_context_require_space(context, sizeof(*op), WINED3D_CS_QUEUE_DEFAULT);
    op->opcode = WINED3D_CS_OP_SET_DEPTH_BOUNDS;
    op->enable = enable;
    op->min_depth = min_depth;
    op->max_depth = max_depth;

    wined3d_device_context_submit(context, WINED3D_CS_QUEUE_DEFAULT);
}

static void wined3d_cs_exec_set_render_state(struct wined3d_cs *cs, const void *data)
{
    const struct wined3d_cs_set_render_state *op = data;

    cs->state.render_states[op->state] = op->value;
    device_invalidate_state(cs->c.device, STATE_RENDER(op->state));
}

void wined3d_device_context_emit_set_render_state(struct wined3d_device_context *context,
        enum wined3d_render_state state, unsigned int value)
{
    struct wined3d_cs_set_render_state *op;

    op = wined3d_device_context_require_space(context, sizeof(*op), WINED3D_CS_QUEUE_DEFAULT);
    op->opcode = WINED3D_CS_OP_SET_RENDER_STATE;
    op->state = state;
    op->value = value;

    wined3d_device_context_submit(context, WINED3D_CS_QUEUE_DEFAULT);
}

static void wined3d_cs_exec_set_texture_state(struct wined3d_cs *cs, const void *data)
{
    const struct wined3d_cs_set_texture_state *op = data;

    cs->state.texture_states[op->stage][op->state] = op->value;
    device_invalidate_state(cs->c.device, STATE_TEXTURESTAGE(op->stage, op->state));
}

void wined3d_device_context_emit_set_texture_state(struct wined3d_device_context *context, unsigned int stage,
        enum wined3d_texture_stage_state state, unsigned int value)
{
    struct wined3d_cs_set_texture_state *op;

    op = wined3d_device_context_require_space(context, sizeof(*op), WINED3D_CS_QUEUE_DEFAULT);
    op->opcode = WINED3D_CS_OP_SET_TEXTURE_STATE;
    op->stage = stage;
    op->state = state;
    op->value = value;

    wined3d_device_context_submit(context, WINED3D_CS_QUEUE_DEFAULT);
}

static void wined3d_cs_exec_set_color_key(struct wined3d_cs *cs, const void *data)
{
    const struct wined3d_cs_set_color_key *op = data;
    struct wined3d_texture *texture = op->texture;

    if (op->set)
    {
        switch (op->flags)
        {
            case WINED3D_CKEY_DST_BLT:
                texture->async.dst_blt_color_key = op->color_key;
                texture->async.color_key_flags |= WINED3D_CKEY_DST_BLT;
                break;

            case WINED3D_CKEY_DST_OVERLAY:
                texture->async.dst_overlay_color_key = op->color_key;
                texture->async.color_key_flags |= WINED3D_CKEY_DST_OVERLAY;
                break;

            case WINED3D_CKEY_SRC_BLT:
                if (texture == wined3d_state_get_ffp_texture(&cs->state, 0))
                {
                    if (!(texture->async.color_key_flags & WINED3D_CKEY_SRC_BLT))
                        device_invalidate_state(cs->c.device, STATE_SHADER(WINED3D_SHADER_TYPE_PIXEL));
                }

                texture->async.src_blt_color_key = op->color_key;
                texture->async.color_key_flags |= WINED3D_CKEY_SRC_BLT;
                break;

            case WINED3D_CKEY_SRC_OVERLAY:
                texture->async.src_overlay_color_key = op->color_key;
                texture->async.color_key_flags |= WINED3D_CKEY_SRC_OVERLAY;
                break;
        }
    }
    else
    {
        switch (op->flags)
        {
            case WINED3D_CKEY_DST_BLT:
                texture->async.color_key_flags &= ~WINED3D_CKEY_DST_BLT;
                break;

            case WINED3D_CKEY_DST_OVERLAY:
                texture->async.color_key_flags &= ~WINED3D_CKEY_DST_OVERLAY;
                break;

            case WINED3D_CKEY_SRC_BLT:
                if (texture == wined3d_state_get_ffp_texture(&cs->state, 0)
                        && texture->async.color_key_flags & WINED3D_CKEY_SRC_BLT)
                    device_invalidate_state(cs->c.device, STATE_SHADER(WINED3D_SHADER_TYPE_PIXEL));

                texture->async.color_key_flags &= ~WINED3D_CKEY_SRC_BLT;
                break;

            case WINED3D_CKEY_SRC_OVERLAY:
                texture->async.color_key_flags &= ~WINED3D_CKEY_SRC_OVERLAY;
                break;
        }
    }
}

void wined3d_cs_emit_set_color_key(struct wined3d_cs *cs, struct wined3d_texture *texture,
        WORD flags, const struct wined3d_color_key *color_key)
{
    struct wined3d_cs_set_color_key *op;

    op = wined3d_device_context_require_space(&cs->c, sizeof(*op), WINED3D_CS_QUEUE_DEFAULT);
    op->opcode = WINED3D_CS_OP_SET_COLOR_KEY;
    op->texture = texture;
    op->flags = flags;
    if (color_key)
    {
        op->color_key = *color_key;
        op->set = 1;
    }
    else
        op->set = 0;

    wined3d_device_context_submit(&cs->c, WINED3D_CS_QUEUE_DEFAULT);
}

static void wined3d_cs_exec_set_light(struct wined3d_cs *cs, const void *data)
{
    const struct wined3d_cs_set_light *op = data;
    struct wined3d_light_info *light_info;
    unsigned int light_idx;

    light_idx = op->light.OriginalIndex;

    if (!(light_info = wined3d_light_state_get_light(&cs->state.light_state, light_idx)))
    {
        TRACE("Adding new light.\n");
        if (!(light_info = calloc(1, sizeof(*light_info))))
        {
            ERR("Failed to allocate light info.\n");
            return;
        }

        light_info->glIndex = -1;
        light_info->OriginalIndex = light_idx;
        rb_put(&cs->state.light_state.lights_tree, (void *)(ULONG_PTR)light_idx, &light_info->entry);
    }

    light_info->OriginalParms = op->light.OriginalParms;
    light_info->constants = op->light.constants;
}

void wined3d_device_context_emit_set_light(struct wined3d_device_context *context,
        const struct wined3d_light_info *light)
{
    struct wined3d_cs_set_light *op;

    op = wined3d_device_context_require_space(context, sizeof(*op), WINED3D_CS_QUEUE_DEFAULT);
    op->opcode = WINED3D_CS_OP_SET_LIGHT;
    op->light = *light;

    wined3d_device_context_submit(context, WINED3D_CS_QUEUE_DEFAULT);
}

static void wined3d_cs_exec_set_light_enable(struct wined3d_cs *cs, const void *data)
{
    const struct wined3d_cs_set_light_enable *op = data;
    struct wined3d_device *device = cs->c.device;
    struct wined3d_light_info *light_info;

    if (!(light_info = wined3d_light_state_get_light(&cs->state.light_state, op->idx)))
    {
        ERR("Light doesn't exist.\n");
        return;
    }

    wined3d_light_state_enable_light(&cs->state.light_state, &device->adapter->d3d_info, light_info, op->enable);
}

void wined3d_device_context_emit_set_light_enable(struct wined3d_device_context *context, unsigned int idx, BOOL enable)
{
    struct wined3d_cs_set_light_enable *op;

    op = wined3d_device_context_require_space(context, sizeof(*op), WINED3D_CS_QUEUE_DEFAULT);
    op->opcode = WINED3D_CS_OP_SET_LIGHT_ENABLE;
    op->idx = idx;
    op->enable = enable;

    wined3d_device_context_submit(context, WINED3D_CS_QUEUE_DEFAULT);
}

static void wined3d_cs_exec_set_extra_vs_args(struct wined3d_cs *cs, const void *data)
{
    const struct wined3d_cs_set_extra_vs_args *op = data;

    cs->state.extra_vs_args = op->args;
    device_invalidate_state(cs->c.device, STATE_SHADER(WINED3D_SHADER_TYPE_VERTEX));
}

void wined3d_device_context_emit_set_extra_vs_args(struct wined3d_device_context *context,
        const struct wined3d_extra_vs_args *args)
{
    struct wined3d_cs_set_extra_vs_args *op;

    op = wined3d_device_context_require_space(context, sizeof(*op), WINED3D_CS_QUEUE_DEFAULT);
    op->opcode = WINED3D_CS_OP_SET_EXTRA_VS_ARGS;
    op->args = *args;

    wined3d_device_context_submit(context, WINED3D_CS_QUEUE_DEFAULT);
}

static void wined3d_cs_exec_set_extra_ps_args(struct wined3d_cs *cs, const void *data)
{
    const struct wined3d_cs_set_extra_ps_args *op = data;

    cs->state.extra_ps_args = op->args;
    device_invalidate_state(cs->c.device, STATE_SHADER(WINED3D_SHADER_TYPE_PIXEL));
}

void wined3d_device_context_emit_set_extra_ps_args(struct wined3d_device_context *context,
        const struct wined3d_extra_ps_args *args)
{
    struct wined3d_cs_set_extra_ps_args *op;

    op = wined3d_device_context_require_space(context, sizeof(*op), WINED3D_CS_QUEUE_DEFAULT);
    op->opcode = WINED3D_CS_OP_SET_EXTRA_PS_ARGS;
    op->args = *args;

    wined3d_device_context_submit(context, WINED3D_CS_QUEUE_DEFAULT);
}

static void wined3d_cs_exec_set_feature_level(struct wined3d_cs *cs, const void *data)
{
    const struct wined3d_cs_set_feature_level *op = data;

    cs->state.feature_level = op->level;
}

void wined3d_device_context_emit_set_feature_level(struct wined3d_device_context *context,
        enum wined3d_feature_level level)
{
    struct wined3d_cs_set_feature_level *op;

    op = wined3d_device_context_require_space(context, sizeof(*op), WINED3D_CS_QUEUE_DEFAULT);
    op->opcode = WINED3D_CS_OP_SET_FEATURE_LEVEL;
    op->level = level;

    wined3d_device_context_submit(context, WINED3D_CS_QUEUE_DEFAULT);
}

static const struct push_constant_info
{
    size_t size;
    unsigned int max_count;
    enum wined3d_shader_type shader_type;
}
wined3d_cs_push_constant_info[] =
{
    [WINED3D_PUSH_CONSTANTS_VS_F]       = {sizeof(struct wined3d_vec4),  WINED3D_MAX_VS_CONSTS_F, WINED3D_SHADER_TYPE_VERTEX},
    [WINED3D_PUSH_CONSTANTS_PS_F]       = {sizeof(struct wined3d_vec4),  WINED3D_MAX_PS_CONSTS_F, WINED3D_SHADER_TYPE_PIXEL},
    [WINED3D_PUSH_CONSTANTS_VS_I]       = {sizeof(struct wined3d_ivec4), WINED3D_MAX_CONSTS_I,    WINED3D_SHADER_TYPE_VERTEX},
    [WINED3D_PUSH_CONSTANTS_PS_I]       = {sizeof(struct wined3d_ivec4), WINED3D_MAX_CONSTS_I,    WINED3D_SHADER_TYPE_PIXEL},
    [WINED3D_PUSH_CONSTANTS_VS_B]       = {sizeof(BOOL),                 WINED3D_MAX_CONSTS_B,    WINED3D_SHADER_TYPE_VERTEX},
    [WINED3D_PUSH_CONSTANTS_PS_B]       = {sizeof(BOOL),                 WINED3D_MAX_CONSTS_B,    WINED3D_SHADER_TYPE_PIXEL},
    [WINED3D_PUSH_CONSTANTS_VS_FFP]     = {1, sizeof(struct wined3d_ffp_vs_constants),            WINED3D_SHADER_TYPE_VERTEX},
    [WINED3D_PUSH_CONSTANTS_PS_FFP]     = {1, sizeof(struct wined3d_ffp_ps_constants),            WINED3D_SHADER_TYPE_PIXEL},
};

static bool prepare_push_constant_buffer(struct wined3d_device_context *context, enum wined3d_push_constants type)
{
    const struct push_constant_info *info = &wined3d_cs_push_constant_info[type];
    struct wined3d_device *device = context->device;
    bool gpu = device->adapter->d3d_info.gpu_push_constants;
    HRESULT hr;

    struct wined3d_buffer_desc desc =
    {
        .byte_width = info->max_count * info->size,
        .bind_flags = 0,
        .access = WINED3D_RESOURCE_ACCESS_CPU | WINED3D_RESOURCE_ACCESS_MAP_R | WINED3D_RESOURCE_ACCESS_MAP_W,
    };

    if (gpu)
    {
        desc.bind_flags = WINED3D_BIND_CONSTANT_BUFFER;
        desc.access = WINED3D_RESOURCE_ACCESS_GPU;
    }

    if (!device->push_constants[type] && FAILED(hr = wined3d_buffer_create(device,
            &desc, NULL, NULL, &wined3d_null_parent_ops, &device->push_constants[type])))
    {
        ERR("Failed to create push constant buffer, hr %#lx.\n", hr);
        return false;
    }

    return true;
}

static void wined3d_cs_exec_push_constants(struct wined3d_cs *cs, const void *data)
{
    const struct wined3d_cs_push_constants *op = data;
    struct wined3d_device *device = cs->c.device;
    unsigned int ffp_start_idx, ffp_end_idx;
    unsigned int context_count, i;

    /* The constant buffers were already updated; this op is just to mark the
     * constants as invalid in the device state. */

    ffp_start_idx = op->start_idx / sizeof(struct wined3d_vec4);
    ffp_end_idx = (op->start_idx + op->count + sizeof(struct wined3d_vec4)) / sizeof(struct wined3d_vec4);

    if (op->type == WINED3D_PUSH_CONSTANTS_VS_F)
        device->shader_backend->shader_update_float_vertex_constants(device, op->start_idx, op->count);
    else if (op->type == WINED3D_PUSH_CONSTANTS_PS_F)
        device->shader_backend->shader_update_float_pixel_constants(device, op->start_idx, op->count);
    else if (op->type == WINED3D_PUSH_CONSTANTS_VS_FFP)
        device->shader_backend->shader_update_float_vertex_constants(device, ffp_start_idx, ffp_end_idx - ffp_start_idx);
    else if (op->type == WINED3D_PUSH_CONSTANTS_PS_FFP)
        device->shader_backend->shader_update_float_pixel_constants(device, ffp_start_idx, ffp_end_idx - ffp_start_idx);

    for (i = 0, context_count = device->context_count; i < context_count; ++i)
        device->contexts[i]->constant_update_mask |= op->update_mask;
}

static void wined3d_device_context_emit_push_constants(struct wined3d_device_context *context,
        enum wined3d_push_constants type, uint32_t update_mask, unsigned int start_idx, unsigned int count)
{
    struct wined3d_cs *cs = wined3d_cs_from_context(context);
    struct wined3d_cs_push_constants *op;

    op = wined3d_device_context_require_space(&cs->c, sizeof(*op), WINED3D_CS_QUEUE_DEFAULT);
    op->opcode = WINED3D_CS_OP_PUSH_CONSTANTS;
    op->type = type;
    op->update_mask = update_mask;
    op->start_idx = start_idx;
    op->count = count;

    wined3d_device_context_submit(&cs->c, WINED3D_CS_QUEUE_DEFAULT);
}

void wined3d_device_context_push_constants(struct wined3d_device_context *context,
        enum wined3d_push_constants type, uint32_t update_mask, unsigned int start_idx,
        unsigned int count, const void *constants)
{
    const struct push_constant_info *info = &wined3d_cs_push_constant_info[type];
    unsigned int byte_offset = start_idx * info->size;
    unsigned int byte_size = count * info->size;
    struct wined3d_box box;

    if (!prepare_push_constant_buffer(context, type))
        return;

    wined3d_box_set(&box, byte_offset, 0, byte_offset + byte_size, 1, 0, 1);
    wined3d_device_context_emit_update_sub_resource(context,
            &context->device->push_constants[type]->resource, 0, &box, constants, byte_size, byte_size);
    wined3d_device_context_emit_push_constants(context, type, update_mask, start_idx, count);
}

static void wined3d_cs_exec_reset_state(struct wined3d_cs *cs, const void *data)
{
    const struct wined3d_device *device = cs->c.device;
    const struct wined3d_cs_reset_state *op = data;
    const struct wined3d_state_entry *state_table;
    unsigned int state, i;

    state_cleanup(&cs->state);
    wined3d_state_reset(&cs->state, &device->adapter->d3d_info);
    /* WINESKIN: the base vertex ID is zero again, and the current program's uniform has that of the last draw. */
    for (i = 0; i < device->context_count; ++i)
        device->contexts[i]->constant_update_mask |= WINED3D_SHADER_CONST_BASE_VERTEX_ID;
    if (op->invalidate)
    {
        state_table = device->state_table;
        for (state = 0; state <= STATE_HIGHEST; ++state)
        {
            if (state_table[state].representative)
                device_invalidate_state(device, state);
        }
    }
}

void wined3d_device_context_emit_reset_state(struct wined3d_device_context *context, bool invalidate)
{
    struct wined3d_cs_reset_state *op;

    op = wined3d_device_context_require_space(context, sizeof(*op), WINED3D_CS_QUEUE_DEFAULT);
    op->opcode = WINED3D_CS_OP_RESET_STATE;
    op->invalidate = invalidate;

    wined3d_device_context_submit(context, WINED3D_CS_QUEUE_DEFAULT);
}

/* WINESKIN */
static int cs_stats;
static void cs_stat_callback(void (*callback)(void *object), LONGLONG time);

static void wined3d_cs_exec_callback(struct wined3d_cs *cs, const void *data)
{
    const struct wined3d_cs_callback *op = data;

    if (cs_stats > 0) /* WINESKIN */
    {
        LARGE_INTEGER start, end;

        QueryPerformanceCounter(&start);
        op->callback(op->object);
        QueryPerformanceCounter(&end);
        cs_stat_callback(op->callback, end.QuadPart - start.QuadPart);
        return;
    }
    op->callback(op->object);
}

static void wined3d_cs_emit_callback(struct wined3d_cs *cs, void (*callback)(void *object), void *object)
{
    struct wined3d_cs_callback *op;

    op = wined3d_device_context_require_space(&cs->c, sizeof(*op), WINED3D_CS_QUEUE_DEFAULT);
    op->opcode = WINED3D_CS_OP_CALLBACK;
    op->callback = callback;
    op->object = object;

    wined3d_device_context_submit(&cs->c, WINED3D_CS_QUEUE_DEFAULT);
}

void wined3d_cs_destroy_object(struct wined3d_cs *cs, void (*callback)(void *object), void *object)
{
    wined3d_cs_emit_callback(cs, callback, object);
}

void wined3d_cs_init_object(struct wined3d_cs *cs, void (*callback)(void *object), void *object)
{
    wined3d_cs_emit_callback(cs, callback, object);
}

/* WINESKIN: the waiters of the device's queries look at their results again, see wined3d_query_wait(). */
static void wined3d_cs_wake_query_waiters(struct wined3d_cs *cs)
{
    InterlockedIncrement(&cs->query_retrievals);
    RtlWakeAddressAll(&cs->query_retrievals);
}

/* WINESKIN: the result of the query's last issue is there (or the query begins again before its result was
 * retrieved, which drops that result). */
static void wined3d_cs_query_retrieved(struct wined3d_cs *cs, struct wined3d_query *query)
{
    InterlockedIncrement(&query->counter_retrieved);
    if (ReadNoFence(&query->waiters))
        wined3d_cs_wake_query_waiters(cs);
}

static void wined3d_cs_exec_query_issue(struct wined3d_cs *cs, const void *data)
{
    const struct wined3d_cs_query_issue *op = data;
    struct wined3d_query *query = op->query;
    BOOL poll;

    poll = query->query_ops->query_issue(query, op->flags);

    if (!query->poll_in_cs)
    {
        if (op->flags & WINED3DISSUE_END)
            wined3d_cs_query_retrieved(cs, query);
        return;
    }

    if (poll && list_empty(&query->poll_list_entry))
    {
        if (query->buffer_object)
            wined3d_cs_query_retrieved(cs, query);
        else
            list_add_tail(&cs->query_poll_list, &query->poll_list_entry);
        /* WINESKIN: an event query completes once the GPU has run the commands before it, which
         * have to be flushed first: its first poll, which flushes, comes at once. Applications end a
         * frame with one and wait for it; see cs_query_poll_due(). */
        if (query->type == WINED3D_QUERY_TYPE_EVENT)
            cs->query_awaited = TRUE;
        return;
    }

    /* WINESKIN: an event query issued again while it was pending has a new fence: it goes behind the others,
     * see poll_queries(). */
    if (poll && query->type == WINED3D_QUERY_TYPE_EVENT)
    {
        list_remove(&query->poll_list_entry);
        list_add_tail(&cs->query_poll_list, &query->poll_list_entry);
    }

    /* This can happen if occlusion queries are restarted. This discards the
     * old result, since polling it could result in a GL error. */
    if ((op->flags & WINED3DISSUE_BEGIN) && !poll && !list_empty(&query->poll_list_entry))
    {
        list_remove(&query->poll_list_entry);
        list_init(&query->poll_list_entry);
        wined3d_cs_query_retrieved(cs, query);
        return;
    }

    /* This can happen when an occlusion query is ended without being started,
     * in which case we don't want to poll, but still have to counter-balance
     * the increment of the main counter.
     *
     * This can also happen if an event query is re-issued before the first
     * fence was reached. In this case the query is already in the list and
     * the poll function will check the new fence. We have to counter-balance
     * the discarded increment. */
    if (op->flags & WINED3DISSUE_END)
        wined3d_cs_query_retrieved(cs, query);
}

static void wined3d_cs_issue_query(struct wined3d_device_context *context,
        struct wined3d_query *query, unsigned int flags)
{
    struct wined3d_cs *cs = wined3d_cs_from_context(context);
    struct wined3d_cs_query_issue *op;

    if (flags & WINED3DISSUE_END)
        ++query->counter_main;

    op = wined3d_device_context_require_space(context, sizeof(*op), WINED3D_CS_QUEUE_DEFAULT);
    op->opcode = WINED3D_CS_OP_QUERY_ISSUE;
    op->query = query;
    op->flags = flags;

    wined3d_device_context_submit(context, WINED3D_CS_QUEUE_DEFAULT);
    cs->queries_flushed = FALSE;

    if (flags & WINED3DISSUE_BEGIN)
        query->state = QUERY_BUILDING;
    else
        query->state = QUERY_SIGNALLED;
}

static void wined3d_cs_reference_command_list(struct wined3d_device_context *context, struct wined3d_command_list *list)
{
    struct wined3d_cs *cs = wined3d_cs_from_context(context);
    SIZE_T i;

    if (list->query_count)
    {
        cs->queries_flushed = FALSE;

        for (i = 0; i < list->query_count; ++i)
        {
            if (list->queries[i].flags & WINED3DISSUE_END)
            {
                list->queries[i].query->counter_main++;
                list->queries[i].query->state = QUERY_SIGNALLED;
            }
            else
            {
                list->queries[i].query->state = QUERY_BUILDING;
            }
        }
    }

    for (i = 0; i < list->resource_count; ++i)
        wined3d_resource_reference(list->resources[i]);

    for (i = 0; i < list->command_list_count; ++i)
        wined3d_cs_reference_command_list(context, list->command_lists[i]);

    for (i = 0; i < list->upload_count; ++i)
        invalidate_client_address(list->uploads[i].resource);
}

static void wined3d_cs_exec_preload_resource(struct wined3d_cs *cs, const void *data)
{
    const struct wined3d_cs_preload_resource *op = data;
    struct wined3d_resource *resource = op->resource;

    resource->resource_ops->resource_preload(resource);
}

void wined3d_cs_emit_preload_resource(struct wined3d_cs *cs, struct wined3d_resource *resource)
{
    struct wined3d_cs_preload_resource *op;

    op = wined3d_device_context_require_space(&cs->c, sizeof(*op), WINED3D_CS_QUEUE_DEFAULT);
    op->opcode = WINED3D_CS_OP_PRELOAD_RESOURCE;
    op->resource = resource;

    wined3d_resource_reference(resource);

    wined3d_device_context_submit(&cs->c, WINED3D_CS_QUEUE_DEFAULT);
}

static void wined3d_cs_exec_unload_resource(struct wined3d_cs *cs, const void *data)
{
    const struct wined3d_cs_unload_resource *op = data;
    struct wined3d_resource *resource = op->resource;

    resource->resource_ops->resource_unload(resource);
}

void wined3d_cs_emit_unload_resource(struct wined3d_cs *cs, struct wined3d_resource *resource)
{
    struct wined3d_cs_unload_resource *op;

    discard_client_address(resource);

    op = wined3d_device_context_require_space(&cs->c, sizeof(*op), WINED3D_CS_QUEUE_DEFAULT);
    op->opcode = WINED3D_CS_OP_UNLOAD_RESOURCE;
    op->resource = resource;

    wined3d_resource_reference(resource);

    wined3d_device_context_submit(&cs->c, WINED3D_CS_QUEUE_DEFAULT);
}

static void wined3d_device_context_upload_bo(struct wined3d_device_context *context,
        struct wined3d_resource *resource, unsigned int sub_resource_idx, const struct wined3d_box *box,
        const struct upload_bo *bo, unsigned int row_pitch, unsigned int slice_pitch)
{
    struct wined3d_cs_update_sub_resource *op;

    TRACE("context %p, resource %p, sub_resource_idx %u, box %s, bo %s, flags %#x, row_pitch %u, slice_pitch %u.\n",
            context, resource, sub_resource_idx, debug_box(box),
            debug_const_bo_address(&bo->addr), bo->flags, row_pitch, slice_pitch);

    op = wined3d_device_context_require_space(context, sizeof(*op), WINED3D_CS_QUEUE_DEFAULT);
    op->opcode = WINED3D_CS_OP_UPDATE_SUB_RESOURCE;
    op->resource = resource;
    op->sub_resource_idx = sub_resource_idx;
    op->box = *box;
    op->bo = *bo;
    op->row_pitch = row_pitch;
    op->slice_pitch = slice_pitch;

    wined3d_device_context_reference_resource(context, resource);

    wined3d_device_context_submit(context, WINED3D_CS_QUEUE_DEFAULT);
}

/* WINESKIN: queues the ranges of a buffer whose pages were written in its
 * write-watched shadow (map_shadow.c). The first upload discards, if the map
 * did. */
static void wined3d_device_context_upload_watched_shadow(struct wined3d_device_context *context,
        struct wined3d_resource *resource, struct upload_bo *bo)
{
    struct wined3d_range ranges[16];
    unsigned int count, i;
    struct wined3d_box box;
    bool more;

    do
    {
        count = wined3d_client_shadow_dirty_ranges(resource, bo, ranges, ARRAY_SIZE(ranges), &more);
        for (i = 0; i < count; ++i)
        {
            wined3d_box_set(&box, ranges[i].offset, 0, ranges[i].offset + ranges[i].size, 1, 0, 1);
            wined3d_device_context_upload_bo(context, resource, 0, &box, bo, resource->size, resource->size);
            bo->flags &= ~UPLOAD_BO_SHADOW_DISCARD;
        }
    } while (more);
}

static void wined3d_cs_exec_map(struct wined3d_cs *cs, const void *data)
{
    const struct wined3d_cs_map *op = data;
    struct wined3d_resource *resource = op->resource;

    *op->hr = resource->resource_ops->resource_sub_resource_map(resource,
            op->sub_resource_idx, op->map_ptr, op->box, op->flags);
}

HRESULT wined3d_device_context_emit_map(struct wined3d_device_context *context,
        struct wined3d_resource *resource, unsigned int sub_resource_idx,
        struct wined3d_map_desc *map_desc, const struct wined3d_box *box, unsigned int flags)
{
    bool texture_shadow; /* WINESKIN */
    struct wined3d_cs_map *op;
    HRESULT hr;

    /* Mapping resources from the worker thread isn't an issue by itself, but
     * increasing the map count would be visible to applications. */
    wined3d_not_from_cs(context->device->cs);

    if ((flags & (WINED3D_MAP_DISCARD | WINED3D_MAP_NOOVERWRITE))
            && context->ops->map_upload_bo(context, resource, sub_resource_idx, map_desc, box, flags))
    {
        TRACE("Returning map pointer %p, row pitch %u, slice pitch %u.\n",
                map_desc->data, map_desc->row_pitch, map_desc->slice_pitch);
        return WINED3D_OK;
    }

    /* WINESKIN: see map_shadow.c. A texture's first map through the command stream fills its first shadow. */
    texture_shadow = wined3d_device_context_is_immediate(context) && wined3d_texture_uses_map_shadow(resource, sub_resource_idx);
    if (texture_shadow && wined3d_client_map_texture_shadow(resource, sub_resource_idx, map_desc, box, flags, NULL))
        return WINED3D_OK;

    TRACE_(d3d_perf)("Mapping resource %p (type %u), flags %#x through the CS.\n", resource, resource->type, flags);

    wined3d_resource_wait_idle(resource);

    /* We might end up invalidating the resource on the CS thread. */
    invalidate_client_address(resource);

    if (!(op = wined3d_device_context_require_space(context, sizeof(*op), WINED3D_CS_QUEUE_MAP)))
        return E_OUTOFMEMORY;
    op->opcode = WINED3D_CS_OP_MAP;
    op->resource = resource;
    op->sub_resource_idx = sub_resource_idx;
    op->map_ptr = &map_desc->data;
    op->box = box;
    op->flags = flags;
    op->hr = &hr;

    wined3d_device_context_submit(context, WINED3D_CS_QUEUE_MAP);
    wined3d_device_context_finish(context, WINED3D_CS_QUEUE_MAP);

    if (SUCCEEDED(hr))
        wined3d_resource_get_sub_resource_map_pitch(resource, sub_resource_idx,
                &map_desc->row_pitch, &map_desc->slice_pitch);

    /* WINESKIN: the map (of the whole texture: its pointer is the start) gives the first shadow its contents. */
    if (SUCCEEDED(hr) && texture_shadow && !box->left && !box->top)
    {
        const void *contents = map_desc->data;
        struct wined3d_cs_unmap *unmap_op;
        HRESULT unmap_hr;

        if (wined3d_client_map_texture_shadow(resource, sub_resource_idx, map_desc, box, flags, contents))
        {
            unmap_op = wined3d_device_context_require_space(context, sizeof(*unmap_op), WINED3D_CS_QUEUE_MAP);
            unmap_op->opcode = WINED3D_CS_OP_UNMAP;
            unmap_op->resource = resource;
            unmap_op->sub_resource_idx = sub_resource_idx;
            unmap_op->hr = &unmap_hr;
            wined3d_device_context_submit(context, WINED3D_CS_QUEUE_MAP);
            wined3d_device_context_finish(context, WINED3D_CS_QUEUE_MAP);
        }
    }
    return hr;
}

static void wined3d_cs_exec_unmap(struct wined3d_cs *cs, const void *data)
{
    const struct wined3d_cs_unmap *op = data;
    struct wined3d_resource *resource = op->resource;

    *op->hr = resource->resource_ops->resource_sub_resource_unmap(resource, op->sub_resource_idx);
}

HRESULT wined3d_device_context_emit_unmap(struct wined3d_device_context *context,
        struct wined3d_resource *resource, unsigned int sub_resource_idx)
{
    struct wined3d_cs_unmap *op;
    struct wined3d_box box;
    struct upload_bo bo;
    HRESULT hr;

    if (context->ops->unmap_upload_bo(context, resource, sub_resource_idx, &box, &bo))
    {
        unsigned int row_pitch, slice_pitch;

        /* WINESKIN: see map_shadow.c. */
        if ((bo.flags & UPLOAD_BO_SHADOW) && wined3d_upload_bo_shadow_is_watched(&bo))
        {
            wined3d_device_context_upload_watched_shadow(context, resource, &bo);
            wined3d_client_end_watched_map(&bo);
            return WINED3D_OK;
        }

        wined3d_resource_get_sub_resource_map_pitch(resource, sub_resource_idx, &row_pitch, &slice_pitch);
        if (bo.flags & UPLOAD_BO_UPLOAD_ON_UNMAP)
            wined3d_device_context_upload_bo(context, resource, sub_resource_idx, &box, &bo, row_pitch, slice_pitch);
        return WINED3D_OK;
    }

    wined3d_not_from_cs(context->device->cs);

    TRACE_(d3d_perf)("Unmapping resource %p (type %u) through the CS.\n", resource, resource->type);

    if (!(op = wined3d_device_context_require_space(context, sizeof(*op), WINED3D_CS_QUEUE_MAP)))
        return E_OUTOFMEMORY;
    op->opcode = WINED3D_CS_OP_UNMAP;
    op->resource = resource;
    op->sub_resource_idx = sub_resource_idx;
    op->hr = &hr;

    wined3d_device_context_submit(context, WINED3D_CS_QUEUE_MAP);
    wined3d_device_context_finish(context, WINED3D_CS_QUEUE_MAP);

    return hr;
}

static void wined3d_cs_exec_map_bo_address(struct wined3d_cs *cs, const void *data)
{
    const struct wined3d_cs_map_bo_address *op = data;
    struct wined3d_context *context;

    context = context_acquire(cs->c.device, NULL, 0);
    wined3d_context_map_bo_address(context, &op->addr, op->size, op->flags);
    context_release(context);
}

void wined3d_cs_map_bo_address(struct wined3d_cs *cs,
        struct wined3d_bo_address *addr, size_t size, unsigned int flags)
{
    struct wined3d_device_context *context = &cs->c;
    struct wined3d_cs_map_bo_address *op;

    op = wined3d_device_context_require_space(context, sizeof(*op), WINED3D_CS_QUEUE_MAP);
    op->opcode = WINED3D_CS_OP_MAP_BO_ADDRESS;
    op->addr = *addr;
    op->size = size;
    op->flags = flags;
    wined3d_device_context_submit(context, WINED3D_CS_QUEUE_MAP);
    wined3d_device_context_finish(context, WINED3D_CS_QUEUE_MAP);
}

static void wined3d_cs_exec_blt_sub_resource(struct wined3d_cs *cs, const void *data)
{
    const struct wined3d_cs_blt_sub_resource *op = data;

    if (wined3d_gl_frame_dump_active) /* WINESKIN: frame_dump_gl.c */
        wined3d_gl_frame_dump_copy(op->dst_resource, op->dst_sub_resource_idx,
                op->src_resource, op->src_sub_resource_idx, op->flags);
    if (op->dst_resource->type == WINED3D_RTYPE_BUFFER)
    {
        wined3d_buffer_copy(buffer_from_resource(op->dst_resource), op->dst_box.left,
                buffer_from_resource(op->src_resource), op->src_box.left,
                op->src_box.right - op->src_box.left);
    }
    else if (op->dst_resource->type == WINED3D_RTYPE_TEXTURE_3D)
    {
        struct wined3d_texture *src_texture, *dst_texture;
        unsigned int level, update_w, update_h, update_d;
        unsigned int row_pitch, slice_pitch;
        struct wined3d_context *context;
        struct wined3d_bo_address addr;
        unsigned int location;

        if (op->flags & ~WINED3D_BLT_RAW)
        {
            FIXME("Flags %#x not implemented for %s resources.\n",
                    op->flags, debug_d3dresourcetype(op->dst_resource->type));
            return;
        }

        if (!(op->flags & WINED3D_BLT_RAW) && op->src_resource->format != op->dst_resource->format)
        {
            FIXME("Format conversion not implemented for %s resources.\n",
                    debug_d3dresourcetype(op->dst_resource->type));
            return;
        }

        update_w = op->dst_box.right - op->dst_box.left;
        update_h = op->dst_box.bottom - op->dst_box.top;
        update_d = op->dst_box.back - op->dst_box.front;
        if (op->src_box.right - op->src_box.left != update_w
                || op->src_box.bottom - op->src_box.top != update_h
                || op->src_box.back - op->src_box.front != update_d)
        {
            FIXME("Stretching not implemented for %s resources.\n",
                    debug_d3dresourcetype(op->dst_resource->type));
            return;
        }

        dst_texture = texture_from_resource(op->dst_resource);
        src_texture = texture_from_resource(op->src_resource);

        context = context_acquire(cs->c.device, NULL, 0);

        location = src_texture->resource.map_binding;
        if (location == WINED3D_LOCATION_SYSMEM
                && wined3d_texture_can_use_pbo(src_texture, &context->device->adapter->d3d_info))
            location = WINED3D_LOCATION_BUFFER;

        if (!wined3d_texture_load_location(src_texture, op->src_sub_resource_idx,
                context, location))
        {
            ERR("Failed to load source sub-resource into %s.\n",
                    wined3d_debug_location(location));
            context_release(context);
            return;
        }

        level = op->dst_sub_resource_idx % dst_texture->level_count;
        if (update_w == wined3d_texture_get_level_width(dst_texture, level)
                && update_h == wined3d_texture_get_level_height(dst_texture, level)
                && update_d == wined3d_texture_get_level_depth(dst_texture, level))
        {
            wined3d_texture_prepare_location(dst_texture, op->dst_sub_resource_idx,
                    context, WINED3D_LOCATION_TEXTURE_RGB);
        }
        else if (!wined3d_texture_load_location(dst_texture, op->dst_sub_resource_idx,
                context, WINED3D_LOCATION_TEXTURE_RGB))
        {
            ERR("Failed to load destination sub-resource.\n");
            context_release(context);
            return;
        }

        wined3d_texture_get_bo_address(src_texture, op->src_sub_resource_idx, &addr, location);
        wined3d_texture_get_pitch(src_texture, op->src_sub_resource_idx % src_texture->level_count,
                &row_pitch, &slice_pitch);

        dst_texture->texture_ops->texture_upload_data(context, wined3d_const_bo_address(&addr),
                dst_texture->resource.format, &op->src_box, row_pitch, slice_pitch, dst_texture,
                op->dst_sub_resource_idx, WINED3D_LOCATION_TEXTURE_RGB,
                op->dst_box.left, op->dst_box.top, op->dst_box.front);
        wined3d_texture_validate_location(dst_texture, op->dst_sub_resource_idx, WINED3D_LOCATION_TEXTURE_RGB);
        wined3d_texture_invalidate_location(dst_texture, op->dst_sub_resource_idx, ~WINED3D_LOCATION_TEXTURE_RGB);

        context_release(context);
    }
    else
    {
        if (FAILED(texture2d_blt(texture_from_resource(op->dst_resource), op->dst_sub_resource_idx,
                &op->dst_box, texture_from_resource(op->src_resource), op->src_sub_resource_idx,
                &op->src_box, op->flags, &op->fx, op->filter)))
            FIXME("Blit failed.\n");
        if (wined3d_gl_frame_dump_active) /* WINESKIN: frame_dump_gl.c */
            wined3d_gl_frame_dump_copied(op->dst_resource, op->dst_sub_resource_idx,
                    op->src_resource, op->src_sub_resource_idx);
    }
}

void wined3d_device_context_emit_blt_sub_resource(struct wined3d_device_context *context,
        struct wined3d_resource *dst_resource, unsigned int dst_sub_resource_idx, const struct wined3d_box *dst_box,
        struct wined3d_resource *src_resource, unsigned int src_sub_resource_idx, const struct wined3d_box *src_box,
        unsigned int flags, const struct wined3d_blt_fx *fx, enum wined3d_texture_filter_type filter)
{
    struct wined3d_cs_blt_sub_resource *op;

    /* If we are replacing the whole resource, the CS thread might discard and
     * rename the buffer object, in which case ours is no longer valid. */
    if (dst_resource->type == WINED3D_RTYPE_BUFFER && dst_box->right - dst_box->left == dst_resource->size)
        invalidate_client_address(dst_resource);
    wined3d_client_drop_map_shadow(dst_resource); /* WINESKIN */

    op = wined3d_device_context_require_space(context, sizeof(*op), WINED3D_CS_QUEUE_DEFAULT);
    op->opcode = WINED3D_CS_OP_BLT_SUB_RESOURCE;
    op->dst_resource = dst_resource;
    op->dst_sub_resource_idx = dst_sub_resource_idx;
    op->dst_box = *dst_box;
    op->src_resource = src_resource;
    op->src_sub_resource_idx = src_sub_resource_idx;
    op->src_box = *src_box;
    op->flags = flags;
    if (fx)
        op->fx = *fx;
    else
        memset(&op->fx, 0, sizeof(op->fx));
    op->filter = filter;

    wined3d_device_context_reference_resource(context, dst_resource);
    if (src_resource)
        wined3d_device_context_reference_resource(context, src_resource);

    wined3d_device_context_submit(context, WINED3D_CS_QUEUE_DEFAULT);
    if (flags & WINED3D_BLT_SYNCHRONOUS)
        wined3d_device_context_finish(context, WINED3D_CS_QUEUE_DEFAULT);
}

/* WINESKIN: WINESKIN_CS_STATS (see cs_stat()); UPDATE_SUB_RESOURCE ops on buffers and on textures, and
 * their bytes. */
static int cs_stats;
static unsigned int cs_stat_usr_count[2];
static LONGLONG cs_stat_usr_bytes[2];

static void wined3d_cs_exec_update_sub_resource(struct wined3d_cs *cs, const void *data)
{
    const struct wined3d_cs_update_sub_resource *op = data;
    struct wined3d_resource *resource = op->resource;
    const struct wined3d_box *box = &op->box;
    struct wined3d_context *context;

    /* WINESKIN: see map_shadow.c. */
    if ((op->bo.flags & UPLOAD_BO_SHADOW) && resource->type != WINED3D_RTYPE_BUFFER)
    {
        struct upload_bo bo = op->bo;

        bo.flags &= ~UPLOAD_BO_SHADOW;
        context = context_acquire(cs->c.device, NULL, 0);
        wined3d_texture_update_sub_resource(texture_from_resource(resource),
                op->sub_resource_idx, context, &bo, box, op->row_pitch, op->slice_pitch);
        context_release(context);
        wined3d_client_end_watched_map(&op->bo);
        return;
    }
    if (op->bo.flags & UPLOAD_BO_SHADOW)
    {
        if (wined3d_buffer_upload_map_shadow_cl(buffer_from_resource(resource), box, &op->bo))
            return;
        if (wined3d_cl_batch_uses_resource(cs->c.device, resource))
            wined3d_cl_flush_batch_for_op(cs->c.device, WINED3D_CS_OP_UPDATE_SUB_RESOURCE, false);
        wined3d_buffer_upload_map_shadow(buffer_from_resource(resource), box, &op->bo);
        return;
    }

    if (cs_stats > 0) /* WINESKIN */
    {
        unsigned int t = resource->type != WINED3D_RTYPE_BUFFER;

        ++cs_stat_usr_count[t];
        cs_stat_usr_bytes[t] += t ? (LONGLONG)op->slice_pitch * (box->back - box->front) : box->right - box->left;
    }

    context = context_acquire(cs->c.device, NULL, 0);

    /* WINESKIN: an update of a buffer the open OpenCL batch uses, see wined3d_cl_update_buffer() */
    if (resource->type == WINED3D_RTYPE_BUFFER && wined3d_cl_batch_uses_resource(cs->c.device, resource))
    {
        if (!op->bo.addr.buffer_object && wined3d_cl_update_buffer(wined3d_context_gl(context),
                buffer_from_resource(resource), box->left, box->right - box->left, op->bo.addr.addr))
        {
            context_release(context);
            if (op->bo.flags & UPLOAD_BO_FREE_ON_UNMAP)
                free((void *)op->bo.addr.addr);
            return;
        }
        wined3d_cl_flush_batch_for_op(cs->c.device, WINED3D_CS_OP_UPDATE_SUB_RESOURCE, false);
    }

    if (resource->type == WINED3D_RTYPE_BUFFER)
        wined3d_buffer_update_sub_resource(buffer_from_resource(resource),
                context, &op->bo, box->left, box->right - box->left);
    else
        wined3d_texture_update_sub_resource(texture_from_resource(resource),
                op->sub_resource_idx, context, &op->bo, box, op->row_pitch, op->slice_pitch);

    context_release(context);

    if (op->bo.flags & UPLOAD_BO_FREE_ON_UNMAP)
    {
        if (op->bo.addr.buffer_object)
            FIXME("Free BO address %s.\n", debug_const_bo_address(&op->bo.addr));
        else
            free((void *)op->bo.addr.addr);
    }
}

void wined3d_device_context_emit_update_sub_resource(struct wined3d_device_context *context,
        struct wined3d_resource *resource, unsigned int sub_resource_idx, const struct wined3d_box *box,
        const void *data, unsigned int row_pitch, unsigned int slice_pitch)
{
    struct wined3d_cs_update_sub_resource *op;
    struct wined3d_map_desc map_desc;
    struct wined3d_box dummy_box;
    struct upload_bo bo;

    /* If we are replacing the whole resource, the CS thread might discard and
     * rename the buffer object, in which case ours is no longer valid. */
    if (resource->type == WINED3D_RTYPE_BUFFER && box->right - box->left == resource->size)
        invalidate_client_address(resource);
    wined3d_client_drop_map_shadow(resource); /* WINESKIN */

    if (context->ops->map_upload_bo(context, resource, sub_resource_idx, &map_desc, box, WINED3D_MAP_WRITE))
    {
        const struct wined3d_format *format = resource->format;

        if (format->attrs & WINED3D_FORMAT_ATTR_PLANAR)
        {
            unsigned int uv_height = format->uv_height;
            unsigned int uv_width = format->uv_width;

            wined3d_format_copy_data(format->plane_formats[0], data, row_pitch, slice_pitch,
                    map_desc.data, map_desc.row_pitch, map_desc.slice_pitch,
                    box->right - box->left, box->bottom - box->top, box->back - box->front);
            wined3d_format_copy_data(format->plane_formats[1],
                    (const uint8_t *)data + (row_pitch * (box->bottom - box->top)),
                    row_pitch * 2 / uv_width, slice_pitch * 2 / uv_width / uv_height,
                    (uint8_t *)map_desc.data + map_desc.slice_pitch,
                    map_desc.row_pitch * 2 / uv_width, map_desc.slice_pitch * 2 / uv_width / uv_height,
                    (box->right - box->left) / uv_width, (box->bottom - box->top) / uv_height, box->back - box->front);
        }
        else
        {
            wined3d_format_copy_data(format, data, row_pitch, slice_pitch, map_desc.data, map_desc.row_pitch,
                    map_desc.slice_pitch, box->right - box->left, box->bottom - box->top, box->back - box->front);
        }
        context->ops->unmap_upload_bo(context, resource, sub_resource_idx, &dummy_box, &bo);
        wined3d_device_context_upload_bo(context, resource, sub_resource_idx,
                box, &bo, map_desc.row_pitch, map_desc.slice_pitch);
        return;
    }

    wined3d_resource_wait_idle(resource);

    op = wined3d_device_context_require_space(context, sizeof(*op), WINED3D_CS_QUEUE_MAP);
    op->opcode = WINED3D_CS_OP_UPDATE_SUB_RESOURCE;
    op->resource = resource;
    op->sub_resource_idx = sub_resource_idx;
    op->box = *box;
    op->bo.addr.buffer_object = 0;
    op->bo.addr.addr = data;
    op->bo.flags = 0;
    op->row_pitch = row_pitch;
    op->slice_pitch = slice_pitch;

    wined3d_device_context_submit(context, WINED3D_CS_QUEUE_MAP);
    /* The data pointer may go away, so we need to wait until it is read.
     * Copying the data may be faster if it's small. */
    wined3d_device_context_finish(context, WINED3D_CS_QUEUE_MAP);
}

static void wined3d_cs_exec_add_dirty_texture_region(struct wined3d_cs *cs, const void *data)
{
    const struct wined3d_cs_add_dirty_texture_region *op = data;
    struct wined3d_texture *texture = op->texture;
    unsigned int sub_resource_idx, i;
    struct wined3d_context *context;

    context = context_acquire(cs->c.device, NULL, 0);
    sub_resource_idx = op->layer * texture->level_count;
    for (i = 0; i < texture->level_count; ++i, ++sub_resource_idx)
    {
        if (wined3d_texture_load_location(texture, sub_resource_idx, context, texture->resource.map_binding))
            wined3d_texture_invalidate_location(texture, sub_resource_idx, ~texture->resource.map_binding);
        else
            ERR("Failed to load location %s.\n", wined3d_debug_location(texture->resource.map_binding));
    }
    context_release(context);
}

void wined3d_cs_emit_add_dirty_texture_region(struct wined3d_cs *cs,
        struct wined3d_texture *texture, unsigned int layer)
{
    struct wined3d_cs_add_dirty_texture_region *op;

    op = wined3d_device_context_require_space(&cs->c, sizeof(*op), WINED3D_CS_QUEUE_DEFAULT);
    op->opcode = WINED3D_CS_OP_ADD_DIRTY_TEXTURE_REGION;
    op->texture = texture;
    op->layer = layer;

    wined3d_resource_reference(&texture->resource);

    wined3d_device_context_submit(&cs->c, WINED3D_CS_QUEUE_DEFAULT);
}

static void wined3d_cs_exec_clear_unordered_access_view(struct wined3d_cs *cs, const void *data)
{
    const struct wined3d_cs_clear_unordered_access_view *op = data;
    struct wined3d_unordered_access_view *view = op->view;
    struct wined3d_context *context;

    context = context_acquire(cs->c.device, NULL, 0);
    cs->c.device->adapter->adapter_ops->adapter_clear_uav(context, view, &op->clear_value, op->fp);
    context_release(context);
}

void wined3d_device_context_emit_clear_uav(struct wined3d_device_context *context,
        struct wined3d_unordered_access_view *view, const struct wined3d_uvec4 *clear_value, bool fp)
{
    struct wined3d_cs_clear_unordered_access_view *op;

    op = wined3d_device_context_require_space(context, sizeof(*op), WINED3D_CS_QUEUE_DEFAULT);
    op->opcode = WINED3D_CS_OP_CLEAR_UNORDERED_ACCESS_VIEW;
    op->view = view;
    op->clear_value = *clear_value;
    op->fp = fp;

    wined3d_device_context_reference_resource(context, view->resource);

    wined3d_device_context_submit(context, WINED3D_CS_QUEUE_DEFAULT);
}

static void wined3d_cs_exec_copy_uav_counter(struct wined3d_cs *cs, const void *data)
{
    const struct wined3d_cs_copy_uav_counter *op = data;
    struct wined3d_unordered_access_view *view = op->view;
    struct wined3d_context *context;

    context = context_acquire(cs->c.device, NULL, 0);
    /* WINESKIN: in the open OpenCL batch if there is one, see wined3d_cl_copy_uav_counter() */
    if (wined3d_cl_copy_uav_counter(wined3d_context_gl(context), view, op->buffer, op->offset))
    {
        context_release(context);
        return;
    }
    wined3d_cl_flush_batch(cs->c.device); /* WINESKIN */
    wined3d_unordered_access_view_copy_counter(view, op->buffer, op->offset, context);
    context_release(context);
}

void wined3d_device_context_emit_copy_uav_counter(struct wined3d_device_context *context,
        struct wined3d_buffer *dst_buffer, unsigned int offset, struct wined3d_unordered_access_view *uav)
{
    struct wined3d_cs_copy_uav_counter *op;

    op = wined3d_device_context_require_space(context, sizeof(*op), WINED3D_CS_QUEUE_DEFAULT);
    op->opcode = WINED3D_CS_OP_COPY_UAV_COUNTER;
    op->buffer = dst_buffer;
    wined3d_client_drop_map_shadow(&dst_buffer->resource); /* WINESKIN */
    op->offset = offset;
    op->view = uav;

    wined3d_device_context_reference_resource(context, &dst_buffer->resource);

    wined3d_device_context_submit(context, WINED3D_CS_QUEUE_DEFAULT);
}

static void wined3d_cs_exec_set_uav_counter(struct wined3d_cs *cs, const void *data)
{
    const struct wined3d_cs_set_uav_counter *op = data;
    struct wined3d_context *context;

    context = context_acquire(cs->c.device, NULL, 0);
    if (!wined3d_cl_set_uav_counter(wined3d_context_gl(context), op->view, op->value))
    {
        if (wined3d_cl_batch_uses_resource(cs->c.device, op->view->resource))
            wined3d_cl_flush_batch_for_op(cs->c.device, WINED3D_CS_OP_SET_UAV_COUNTER,
                    wined3d_cl_words_dirty(cs->c.device, op->view->resource));
        wined3d_unordered_access_view_set_counter(op->view, op->value);
    }
    context_release(context);
}

void wined3d_device_context_emit_set_uav_counter(struct wined3d_device_context *context,
        struct wined3d_unordered_access_view *uav, unsigned int value)
{
    struct wined3d_cs_set_uav_counter *op;

    op = wined3d_device_context_require_space(context, sizeof(*op), WINED3D_CS_QUEUE_DEFAULT);
    op->opcode = WINED3D_CS_OP_SET_UAV_COUNTER;
    op->view = uav;
    op->value = value;

    wined3d_device_context_reference_resource(context, uav->resource);

    wined3d_device_context_submit(context, WINED3D_CS_QUEUE_DEFAULT);
}

static void wined3d_cs_exec_generate_mipmaps(struct wined3d_cs *cs, const void *data)
{
    const struct wined3d_cs_generate_mipmaps *op = data;
    struct wined3d_shader_resource_view *view = op->view;
    struct wined3d_context *context;

    context = context_acquire(cs->c.device, NULL, 0);
    cs->c.device->adapter->adapter_ops->adapter_generate_mipmap(context, view);
    context_release(context);
}

void wined3d_device_context_emit_generate_mipmaps(struct wined3d_device_context *context,
        struct wined3d_shader_resource_view *view)
{
    struct wined3d_cs_generate_mipmaps *op;

    op = wined3d_device_context_require_space(context, sizeof(*op), WINED3D_CS_QUEUE_DEFAULT);
    op->opcode = WINED3D_CS_OP_GENERATE_MIPMAPS;
    op->view = view;

    wined3d_device_context_reference_resource(context, view->resource);

    wined3d_device_context_submit(context, WINED3D_CS_QUEUE_DEFAULT);
}

static void wined3d_cs_exec_decode(struct wined3d_cs *cs, const void *data)
{
    const struct wined3d_cs_decode *op = data;
    struct wined3d_context *context;

    context = context_acquire(cs->c.device, NULL, 0);
    cs->c.device->adapter->decoder_ops->decode(context, op->decoder,
            op->output_view, op->bitstream_size, op->slice_control_size);
    context_release(context);
}

void wined3d_cs_emit_decode(struct wined3d_decoder *decoder, struct wined3d_decoder_output_view *output_view,
        unsigned int bitstream_size, unsigned int slice_control_size)
{
    struct wined3d_device_context *context = &output_view->texture->resource.device->cs->c;
    struct wined3d_cs_decode *op;

    op = wined3d_device_context_require_space(context, sizeof(*op), WINED3D_CS_QUEUE_DEFAULT);
    op->opcode = WINED3D_CS_OP_DECODE;
    op->decoder = decoder;
    op->output_view = output_view;
    op->bitstream_size = bitstream_size;
    op->slice_control_size = slice_control_size;

    wined3d_device_context_reference_resource(context, &output_view->texture->resource);
    wined3d_device_context_reference_resource(context,
            wined3d_decoder_get_buffer(decoder, WINED3D_DECODER_BUFFER_BITSTREAM));
    wined3d_device_context_reference_resource(context,
            wined3d_decoder_get_buffer(decoder, WINED3D_DECODER_BUFFER_INVERSE_QUANTIZATION_MATRIX));
    wined3d_device_context_reference_resource(context,
            wined3d_decoder_get_buffer(decoder, WINED3D_DECODER_BUFFER_PICTURE_PARAMETERS));
    wined3d_device_context_reference_resource(context,
            wined3d_decoder_get_buffer(decoder, WINED3D_DECODER_BUFFER_SLICE_CONTROL));

    wined3d_device_context_submit(context, WINED3D_CS_QUEUE_DEFAULT);
}

static void wined3d_cs_emit_stop(struct wined3d_cs *cs)
{
    struct wined3d_cs_stop *op;

    op = wined3d_device_context_require_space(&cs->c, sizeof(*op), WINED3D_CS_QUEUE_DEFAULT);
    op->opcode = WINED3D_CS_OP_STOP;

    wined3d_device_context_submit(&cs->c, WINED3D_CS_QUEUE_DEFAULT);
    wined3d_cs_finish(cs, WINED3D_CS_QUEUE_DEFAULT);
}

static void wined3d_cs_reference_resource(struct wined3d_device_context *context, struct wined3d_resource *resource)
{
    wined3d_resource_reference(resource);
}

static void wined3d_cs_exec_execute_command_list(struct wined3d_cs *cs, const void *data);

/* WINESKIN: OpenGL must not touch the objects of an open batch of OpenCL
 * dispatches (struct wined3d_device.cl_batch). Operations that set state,
 * dispatch, issue a query, or draw with, clear, copy, write or map resources
 * the batch does not use leave the batch open; the others enqueue it first,
 * and put the words of textures they touch back into their images (all words
 * when the operation's objects aren't known; wined3d_cl_words_dirty()). */
static void wined3d_cs_cl_before_op(struct wined3d_cs *cs, const void *data)
{
    enum wined3d_cs_op opcode = *(const enum wined3d_cs_op *)data;
    struct wined3d_device *device = cs->c.device;
    bool words = true;

    switch (opcode)
    {
        case WINED3D_CS_OP_NOP:
        case WINED3D_CS_OP_DISPATCH:
        case WINED3D_CS_OP_CLEAR_UNORDERED_ACCESS_VIEW:
        case WINED3D_CS_OP_SET_PREDICATION:
        case WINED3D_CS_OP_SET_VIEWPORTS:
        case WINED3D_CS_OP_SET_SCISSOR_RECTS:
        case WINED3D_CS_OP_SET_RENDERTARGET_VIEWS:
        case WINED3D_CS_OP_SET_DEPTH_STENCIL_VIEW:
        case WINED3D_CS_OP_SET_VERTEX_DECLARATION:
        case WINED3D_CS_OP_SET_STREAM_SOURCES:
        case WINED3D_CS_OP_SET_STREAM_OUTPUTS:
        case WINED3D_CS_OP_SET_INDEX_BUFFER:
        case WINED3D_CS_OP_SET_CONSTANT_BUFFERS:
        case WINED3D_CS_OP_SET_TEXTURE:
        case WINED3D_CS_OP_SET_SHADER_RESOURCE_VIEWS:
        case WINED3D_CS_OP_SET_SAMPLERS:
        case WINED3D_CS_OP_SET_SHADER:
        case WINED3D_CS_OP_SET_BLEND_STATE:
        case WINED3D_CS_OP_SET_DEPTH_STENCIL_STATE:
        case WINED3D_CS_OP_SET_RASTERIZER_STATE:
        case WINED3D_CS_OP_SET_DEPTH_BOUNDS:
        case WINED3D_CS_OP_SET_RENDER_STATE:
        case WINED3D_CS_OP_SET_TEXTURE_STATE:
            return;

        /* An event query waits for the batch, see struct wined3d_device. */
        case WINED3D_CS_OP_QUERY_ISSUE:
            return;

        /* Resetting the state touches no texture's contents. */
        case WINED3D_CS_OP_RESET_STATE:
            words = false;
            break;

        /* wined3d_cs_exec_copy_uav_counter() copies in the batch, or enqueues it. */
        case WINED3D_CS_OP_COPY_UAV_COUNTER:
            return;

        /* wined3d_cs_exec_set_uav_counter() updates in the batch, or enqueues it. */
        case WINED3D_CS_OP_SET_UAV_COUNTER:
            return;

        case WINED3D_CS_OP_DRAW:
        {
            const struct wined3d_cs_draw *op = data;

            if (!wined3d_cl_batch_uses_draw_resources(device, &cs->state,
                    op->parameters.indirect ? op->parameters.u.indirect.buffer : NULL))
                return;
            words = wined3d_cl_draw_touches_words(device, &cs->state);
            break;
        }

        /* wined3d_cs_exec_set_unordered_access_views() sets counters in the batch, or enqueues it. */
        case WINED3D_CS_OP_SET_UNORDERED_ACCESS_VIEWS:
            return;

        case WINED3D_CS_OP_UPDATE_SUB_RESOURCE:
        {
            const struct wined3d_cs_update_sub_resource *op = data;

            /* wined3d_cs_exec_update_sub_resource() updates buffers in the batch, or enqueues it. */
            if (!wined3d_cl_batch_uses_resource(device, op->resource) || op->resource->type == WINED3D_RTYPE_BUFFER)
                return;
            words = wined3d_cl_words_dirty(device, op->resource);
            break;
        }

        case WINED3D_CS_OP_MAP:
        {
            const struct wined3d_cs_map *op = data;

            if (!wined3d_cl_batch_uses_resource(device, op->resource))
                return;
            words = wined3d_cl_words_dirty(device, op->resource);
            break;
        }

        case WINED3D_CS_OP_UNMAP:
        {
            const struct wined3d_cs_unmap *op = data;

            if (!wined3d_cl_batch_uses_resource(device, op->resource))
                return;
            words = wined3d_cl_words_dirty(device, op->resource);
            break;
        }

        case WINED3D_CS_OP_BLT_SUB_RESOURCE:
        {
            const struct wined3d_cs_blt_sub_resource *op = data;

            if (!wined3d_cl_batch_uses_resource(device, op->dst_resource)
                    && (!op->src_resource || !wined3d_cl_batch_uses_resource(device, op->src_resource)))
                return;
            words = wined3d_cl_words_dirty(device, op->dst_resource)
                    || (op->src_resource && wined3d_cl_words_dirty(device, op->src_resource));
            break;
        }

        case WINED3D_CS_OP_CLEAR:
        {
            const struct wined3d_cs_clear *op = data;
            unsigned int i;

            for (i = 0; i < op->rt_count; ++i)
            {
                if (op->fb.render_targets[i] && wined3d_cl_batch_uses_resource(device, op->fb.render_targets[i]->resource))
                    break;
            }
            if (i == op->rt_count && (!op->fb.depth_stencil
                    || !wined3d_cl_batch_uses_resource(device, op->fb.depth_stencil->resource)))
                return;
            words = op->fb.depth_stencil && wined3d_cl_words_dirty(device, op->fb.depth_stencil->resource);
            for (i = 0; i < op->rt_count && !words; ++i)
                words = op->fb.render_targets[i] && wined3d_cl_words_dirty(device, op->fb.render_targets[i]->resource);
            break;
        }

        default:
            break;
    }
    wined3d_cl_flush_batch_for_op(device, opcode, words);
}

static void (* const wined3d_cs_op_handlers[])(struct wined3d_cs *cs, const void *data) =
{
    /* WINED3D_CS_OP_NOP                         */ wined3d_cs_exec_nop,
    /* WINED3D_CS_OP_PRESENT                     */ wined3d_cs_exec_present,
    /* WINED3D_CS_OP_CLEAR                       */ wined3d_cs_exec_clear,
    /* WINED3D_CS_OP_DISCARD_RESOURCE            */ wined3d_cs_exec_discard_resource,
    /* WINED3D_CS_OP_DISPATCH                    */ wined3d_cs_exec_dispatch,
    /* WINED3D_CS_OP_DRAW                        */ wined3d_cs_exec_draw,
    /* WINED3D_CS_OP_FLUSH                       */ wined3d_cs_exec_flush,
    /* WINED3D_CS_OP_SET_PREDICATION             */ wined3d_cs_exec_set_predication,
    /* WINED3D_CS_OP_SET_VIEWPORTS               */ wined3d_cs_exec_set_viewports,
    /* WINED3D_CS_OP_SET_SCISSOR_RECTS           */ wined3d_cs_exec_set_scissor_rects,
    /* WINED3D_CS_OP_SET_RENDERTARGET_VIEWS      */ wined3d_cs_exec_set_rendertarget_views,
    /* WINED3D_CS_OP_SET_DEPTH_STENCIL_VIEW      */ wined3d_cs_exec_set_depth_stencil_view,
    /* WINED3D_CS_OP_SET_VERTEX_DECLARATION      */ wined3d_cs_exec_set_vertex_declaration,
    /* WINED3D_CS_OP_SET_STREAM_SOURCES          */ wined3d_cs_exec_set_stream_sources,
    /* WINED3D_CS_OP_SET_STREAM_OUTPUTS          */ wined3d_cs_exec_set_stream_outputs,
    /* WINED3D_CS_OP_SET_INDEX_BUFFER            */ wined3d_cs_exec_set_index_buffer,
    /* WINED3D_CS_OP_SET_CONSTANT_BUFFERS        */ wined3d_cs_exec_set_constant_buffers,
    /* WINED3D_CS_OP_SET_TEXTURE                 */ wined3d_cs_exec_set_texture,
    /* WINED3D_CS_OP_SET_SHADER_RESOURCE_VIEWS   */ wined3d_cs_exec_set_shader_resource_views,
    /* WINED3D_CS_OP_SET_UNORDERED_ACCESS_VIEWS  */ wined3d_cs_exec_set_unordered_access_views,
    /* WINED3D_CS_OP_SET_SAMPLERS                */ wined3d_cs_exec_set_samplers,
    /* WINED3D_CS_OP_SET_SHADER                  */ wined3d_cs_exec_set_shader,
    /* WINED3D_CS_OP_SET_BLEND_STATE             */ wined3d_cs_exec_set_blend_state,
    /* WINED3D_CS_OP_SET_DEPTH_STENCIL_STATE     */ wined3d_cs_exec_set_depth_stencil_state,
    /* WINED3D_CS_OP_SET_RASTERIZER_STATE        */ wined3d_cs_exec_set_rasterizer_state,
    /* WINED3D_CS_OP_SET_DEPTH_BOUNDS            */ wined3d_cs_exec_set_depth_bounds,
    /* WINED3D_CS_OP_SET_RENDER_STATE            */ wined3d_cs_exec_set_render_state,
    /* WINED3D_CS_OP_SET_TEXTURE_STATE           */ wined3d_cs_exec_set_texture_state,
    /* WINED3D_CS_OP_SET_COLOR_KEY               */ wined3d_cs_exec_set_color_key,
    /* WINED3D_CS_OP_SET_LIGHT                   */ wined3d_cs_exec_set_light,
    /* WINED3D_CS_OP_SET_LIGHT_ENABLE            */ wined3d_cs_exec_set_light_enable,
    /* WINED3D_CS_OP_SET_EXTRA_VS_ARGS           */ wined3d_cs_exec_set_extra_vs_args,
    /* WINED3D_CS_OP_SET_EXTRA_PS_ARGS           */ wined3d_cs_exec_set_extra_ps_args,
    /* WINED3D_CS_OP_SET_FEATURE_LEVEL           */ wined3d_cs_exec_set_feature_level,
    /* WINED3D_CS_OP_PUSH_CONSTANTS              */ wined3d_cs_exec_push_constants,
    /* WINED3D_CS_OP_RESET_STATE                 */ wined3d_cs_exec_reset_state,
    /* WINED3D_CS_OP_CALLBACK                    */ wined3d_cs_exec_callback,
    /* WINED3D_CS_OP_QUERY_ISSUE                 */ wined3d_cs_exec_query_issue,
    /* WINED3D_CS_OP_PRELOAD_RESOURCE            */ wined3d_cs_exec_preload_resource,
    /* WINED3D_CS_OP_UNLOAD_RESOURCE             */ wined3d_cs_exec_unload_resource,
    /* WINED3D_CS_OP_MAP                         */ wined3d_cs_exec_map,
    /* WINED3D_CS_OP_UNMAP                       */ wined3d_cs_exec_unmap,
    /* WINED3D_CS_OP_MAP_BO_ADDRESS              */ wined3d_cs_exec_map_bo_address,
    /* WINED3D_CS_OP_BLT_SUB_RESOURCE            */ wined3d_cs_exec_blt_sub_resource,
    /* WINED3D_CS_OP_UPDATE_SUB_RESOURCE         */ wined3d_cs_exec_update_sub_resource,
    /* WINED3D_CS_OP_ADD_DIRTY_TEXTURE_REGION    */ wined3d_cs_exec_add_dirty_texture_region,
    /* WINED3D_CS_OP_CLEAR_SYSMEM_TEXTURE        */ wined3d_cs_exec_clear_sysmem_texture,
    /* WINED3D_CS_OP_CLEAR_UNORDERED_ACCESS_VIEW */ wined3d_cs_exec_clear_unordered_access_view,
    /* WINED3D_CS_OP_COPY_UAV_COUNTER            */ wined3d_cs_exec_copy_uav_counter,
    /* WINED3D_CS_OP_SET_UAV_COUNTER             */ wined3d_cs_exec_set_uav_counter,
    /* WINED3D_CS_OP_GENERATE_MIPMAPS            */ wined3d_cs_exec_generate_mipmaps,
    /* WINED3D_CS_OP_DECODE                      */ wined3d_cs_exec_decode,
    /* WINED3D_CS_OP_EXECUTE_COMMAND_LIST        */ wined3d_cs_exec_execute_command_list,
};

void wined3d_device_context_emit_execute_command_list(struct wined3d_device_context *context,
        struct wined3d_command_list *list, bool restore_state)
{
    struct wined3d_cs_execute_command_list *op;

    op = wined3d_device_context_require_space(context, sizeof(*op), WINED3D_CS_QUEUE_DEFAULT);
    op->opcode = WINED3D_CS_OP_EXECUTE_COMMAND_LIST;
    op->list = list;

    context->ops->reference_command_list(context, list);

    wined3d_device_context_submit(context, WINED3D_CS_QUEUE_DEFAULT);

    if (restore_state)
        wined3d_device_context_set_state(context, context->state);
    else
        wined3d_device_context_reset_state(context);
}

static void *wined3d_cs_st_require_space(struct wined3d_device_context *context,
        size_t size, enum wined3d_cs_queue_id queue_id)
{
    struct wined3d_cs *cs = wined3d_cs_from_context(context);

    if (size > (cs->data_size - cs->end))
    {
        size_t new_size;
        void *new_data;

        new_size = max(size, cs->data_size * 2);
        if (!cs->end)
            new_data = realloc(cs->data, new_size);
        else
            new_data = malloc(new_size);
        if (!new_data)
            return NULL;

        cs->data_size = new_size;
        cs->start = cs->end = 0;
        cs->data = new_data;
    }

    cs->end += size;

    return (BYTE *)cs->data + cs->start;
}

/* WINESKIN: macOS's OpenGL deadlocks when two threads make calls in contexts of one share group at the
 * same time (the command stream thread in glClientWaitSync() and the shader precompile thread in
 * glGetShaderiv(), each waiting for a lock of GLEngine the other holds; with or without the multithreaded
 * engine), and the other thread's calls can also wait forever on what the command stream's context has
 * queued and not flushed. While such another thread exists (wined3d_gl_workers, shader_precompile.h), the
 * command stream thread holds wined3d_command_cs while it runs an operation, polls queries or flushes; the other
 * thread makes its calls holding the lock, between those, and only while the command stream's context has nothing
 * queued that isn't flushed (wined3d_gl_worker_cs->gl_unflushed).
 *
 * When the other thread wants the lock (wined3d_gl_worker_waiting), the command stream thread flushes after the
 * operation it is in, or at once when it has none, and hands the lock over: it sets wined3d_gl_worker_handover and the
 * event the other thread waits on, and takes the lock again only after that thread has had it. So each turn of the
 * other thread costs one flush. The command stream thread flushes before it goes to sleep, and the lock is free then.
 *
 * The other thread decides by two things how much of the time it takes (shader_precompile.h
 * precompile_gl_lock()): since when the command stream has had nothing to do (idle_since), and how long in all the
 * command stream thread has waited for the lock (wined3d_gl_worker_waited). Times are the performance counter's. */
LONG wined3d_gl_workers;
LONG wined3d_gl_worker_waiting;
LONG wined3d_gl_worker_handover;
HANDLE wined3d_gl_worker_event;
LONGLONG wined3d_gl_worker_waited;
struct wined3d_cs *wined3d_gl_worker_cs;

/* Only the command stream thread writes it. A 32-bit process has no 64-bit store but this one. */
static void wined3d_cs_set_idle_since(struct wined3d_cs *cs, LONGLONG time)
{
    LONGLONG old = cs->idle_since, seen;

    while ((seen = InterlockedCompareExchange64(&cs->idle_since, time, old)) != old)
        old = seen;
}

static void wined3d_cs_command_lock(struct wined3d_cs *cs)
{
    if ((cs->serialize_commands || ReadNoFence(&wined3d_gl_workers)) && !cs->command_lock_depth++)
    {
        BOOL handover = cs == wined3d_gl_worker_cs && ReadNoFence(&wined3d_gl_worker_handover);

        if (handover || !TryEnterCriticalSection(&wined3d_command_cs))
        {
            LONGLONG start = wineskin_qpc();

            while (handover && ReadNoFence(&wined3d_gl_worker_handover))
                SwitchToThread();
            EnterCriticalSection(&wined3d_command_cs);
            InterlockedExchangeAdd64(&wined3d_gl_worker_waited, wineskin_qpc() - start);
        }
        WriteNoFence(&cs->gl_unflushed, 1);
    }
}

static void wined3d_cs_gl_worker_flush(struct wined3d_cs *cs)
{
    struct wined3d_context_gl *context_gl;

    if ((context_gl = wined3d_context_gl_get_current()))
        context_gl->gl_info->gl_ops.gl.p_glFlush();
    WriteNoFence(&cs->gl_unflushed, 0);
}

static void wined3d_cs_command_unlock(struct wined3d_cs *cs)
{
    if (cs->command_lock_depth && !--cs->command_lock_depth)
    {
        if (cs == wined3d_gl_worker_cs && ReadNoFence(&wined3d_gl_worker_waiting))
        {
            if (ReadNoFence(&cs->gl_unflushed))
                wined3d_cs_gl_worker_flush(cs);
            InterlockedExchange(&wined3d_gl_worker_handover, 1);
            SetEvent(wined3d_gl_worker_event);
        }
        LeaveCriticalSection(&wined3d_command_cs);
    }
}

/* WINESKIN: called on the command stream's thread, in an operation, before another thread of the share group
 * makes its first OpenGL call: the rest of the operation holds wined3d_command_cs, and the operation's
 * wined3d_cs_command_unlock() lets it go. An operation that holds it already keeps its depth, so that its unlock
 * still lets it go: in a process with several devices an operation can begin while another worker exists (its
 * thread waits for the lock while the device that stops the last worker holds it) and then start the next one. */
void wined3d_cs_begin_gl_worker(struct wined3d_cs *cs)
{
    wined3d_gl_worker_cs = cs;
    WriteNoFence(&cs->gl_unflushed, 1);
    InterlockedIncrement(&wined3d_gl_workers);
    if (!cs->command_lock_depth)
    {
        cs->command_lock_depth = 1;
        EnterCriticalSection(&wined3d_command_cs);
    }
}

/* WINESKIN: while the command stream has nothing to do: flushes for the other thread, and hands it the lock if it wants
 * it (wined3d_cs_command_lock()). */
static void wined3d_cs_idle_flush(struct wined3d_cs *cs)
{
    if (!ReadNoFence(&wined3d_gl_workers) || !ReadNoFence(&cs->gl_unflushed))
        return;
    wined3d_cs_command_lock(cs);
    wined3d_cs_gl_worker_flush(cs);
    wined3d_cs_command_unlock(cs);
}

static void wined3d_cs_st_submit(struct wined3d_device_context *context, enum wined3d_cs_queue_id queue_id)
{
    struct wined3d_cs *cs = wined3d_cs_from_context(context);
    enum wined3d_cs_op opcode;
    size_t start;
    BYTE *data;

    data = cs->data;
    start = cs->start;
    cs->start = cs->end;

    opcode = *(const enum wined3d_cs_op *)&data[start];
    if (opcode >= WINED3D_CS_OP_STOP)
        ERR("Invalid opcode %#x.\n", opcode);
    else
    {
        if (cs->idle_since) /* WINESKIN: see wined3d_cs_command_lock() */
            wined3d_cs_set_idle_since(cs, 0);
        wined3d_cs_command_lock(cs); /* WINESKIN */
        if (wined3d_cl_pending(cs->c.device)) /* WINESKIN */
            wined3d_cs_cl_before_op(cs, &data[start]);
        wined3d_cs_op_handlers[opcode](cs, &data[start]);
        wined3d_cs_command_unlock(cs); /* WINESKIN */
        if (ReadNoFence(&wined3d_gl_workers)) /* WINESKIN */
            wined3d_cs_set_idle_since(cs, wineskin_qpc());
    }

    if (cs->data == data)
        cs->start = cs->end = start;
    else if (!start)
        free(data);
}

static void wined3d_cs_st_finish(struct wined3d_device_context *context, enum wined3d_cs_queue_id queue_id)
{
}

static void get_map_pitch(const struct wined3d_format *format, const struct wined3d_box *box,
        struct wined3d_map_desc *map_desc, size_t *size)
{
    unsigned int height = box->bottom - box->top;
    unsigned int width = box->right - box->left;
    unsigned int depth = box->back - box->front;

    wined3d_format_calculate_pitch(format, 1, width, height, &map_desc->row_pitch, &map_desc->slice_pitch);

    if (format->attrs & WINED3D_FORMAT_ATTR_PLANAR)
    {
        *size = wined3d_format_calculate_size(format, 1, width, height, 1);
    }
    else
    {
        *size = (depth - 1) * map_desc->slice_pitch
                + ((height - 1) / format->block_height) * map_desc->row_pitch
                + ((width + format->block_width - 1) / format->block_width) * format->block_byte_count;
    }
}

static bool wined3d_cs_map_upload_bo(struct wined3d_device_context *context, struct wined3d_resource *resource,
        unsigned int sub_resource_idx, struct wined3d_map_desc *map_desc, const struct wined3d_box *box, uint32_t flags)
{
    struct wined3d_client_resource *client = &resource->client;
    const struct wined3d_format *format = resource->format;
    size_t size;

    if (flags & (WINED3D_MAP_DISCARD | WINED3D_MAP_NOOVERWRITE))
    {
        struct wined3d_device *device = context->device;
        struct wined3d_bo_address addr;
        struct wined3d_bo *bo;
        uint8_t *map_ptr;

        if (resource->pin_sysmem)
        {
            TRACE("Not allocating an upload buffer because system memory is pinned for this resource.\n");
            return false;
        }

        if ((flags & WINED3D_MAP_NOOVERWRITE) && client->addr.buffer_object == CLIENT_BO_DISCARDED)
            flags = (flags & ~WINED3D_MAP_NOOVERWRITE) | WINED3D_MAP_DISCARD;

        /* WINESKIN: see map_shadow.c. */
        if (wined3d_resource_uses_map_shadow(resource))
            return wined3d_client_map_shadow(resource, map_desc, box, flags);

        if (flags & WINED3D_MAP_DISCARD)
        {
            if (!device->adapter->adapter_ops->adapter_alloc_bo(device, resource, sub_resource_idx, &addr))
                return false;

            /* Limit NOOVERWRITE maps to buffers for now; there are too many
             * ways that a texture can be invalidated to even count. */
            if (resource->type == WINED3D_RTYPE_BUFFER)
                client->addr = addr;
        }
        else
        {
            addr = client->addr;
        }

        map_ptr = NULL;
        if ((bo = addr.buffer_object))
        {
            wined3d_device_bo_map_lock(device);
            if ((map_ptr = bo->map_ptr))
                ++bo->client_map_count;
            wined3d_device_bo_map_unlock(device);

            if (!map_ptr)
            {
                /* adapter_alloc_bo() should have given us a mapped BO if we are
                 * discarding. */
                assert(flags & WINED3D_MAP_NOOVERWRITE);
                WARN_(d3d_perf)("Not accelerating a NOOVERWRITE map because the BO is not mapped.\n");
                return false;
            }
        }
        map_ptr += (uintptr_t)addr.addr;

        if (!map_ptr)
        {
            assert(flags & WINED3D_MAP_NOOVERWRITE);
            WARN_(d3d_perf)("Not accelerating a NOOVERWRITE map because the sub-resource has no valid address.\n");
            return false;
        }

        wined3d_resource_get_sub_resource_map_pitch(resource, sub_resource_idx,
                &map_desc->row_pitch, &map_desc->slice_pitch);

        client->mapped_upload.addr = *wined3d_const_bo_address(&addr);
        client->mapped_upload.flags = 0;
        if (bo)
        {
            map_ptr += bo->memory_offset;
            /* If we are not mapping all buffers persistently, use
             * UPDATE_SUB_RESOURCE as a means of telling the CS thread to try
             * to unmap the resource, so that we can free VA space. */
            if (!bo->coherent || !wined3d_map_persistent())
                client->mapped_upload.flags |= UPLOAD_BO_UPLOAD_ON_UNMAP;
        }
        map_desc->data = resource_offset_map_pointer(resource, sub_resource_idx, map_ptr, box);

        if (flags & WINED3D_MAP_DISCARD)
            client->mapped_upload.flags |= UPLOAD_BO_UPLOAD_ON_UNMAP | UPLOAD_BO_RENAME_ON_UNMAP;

        client->mapped_box = *box;

        TRACE("Returning bo %s, flags %#x.\n", debug_const_bo_address(&client->mapped_upload.addr),
                client->mapped_upload.flags);
        return true;
    }

    get_map_pitch(format, box, map_desc, &size);

    if (!(map_desc->data = malloc(size)))
    {
        WARN_(d3d_perf)("Failed to allocate a heap memory buffer.\n");
        return false;
    }
    client->mapped_upload.addr.buffer_object = 0;
    client->mapped_upload.addr.addr = map_desc->data;
    client->mapped_upload.flags = UPLOAD_BO_UPLOAD_ON_UNMAP | UPLOAD_BO_FREE_ON_UNMAP;
    client->mapped_box = *box;
    return true;
}

static bool wined3d_bo_address_is_null(struct wined3d_const_bo_address *addr)
{
    return !addr->buffer_object && !addr->addr;
}

static bool wined3d_cs_unmap_upload_bo(struct wined3d_device_context *context, struct wined3d_resource *resource,
        unsigned int sub_resource_idx, struct wined3d_box *box, struct upload_bo *upload_bo)
{
    struct wined3d_client_resource *client = &resource->client;
    struct wined3d_device *device = context->device;
    struct wined3d_bo *bo;

    if (wined3d_bo_address_is_null(&client->mapped_upload.addr))
        return false;

    if ((bo = client->mapped_upload.addr.buffer_object))
    {
        wined3d_device_bo_map_lock(device);
        --bo->client_map_count;
        wined3d_device_bo_map_unlock(device);
    }

    *upload_bo = client->mapped_upload;
    *box = client->mapped_box;
    memset(&client->mapped_upload, 0, sizeof(client->mapped_upload));
    memset(&client->mapped_box, 0, sizeof(client->mapped_box));
    return true;
}

static const struct wined3d_device_context_ops wined3d_cs_st_ops =
{
    wined3d_cs_st_require_space,
    wined3d_cs_st_submit,
    wined3d_cs_st_finish,
    wined3d_cs_map_upload_bo,
    wined3d_cs_unmap_upload_bo,
    wined3d_cs_issue_query,
    wined3d_cs_flush,
    wined3d_cs_reference_resource,
    wined3d_cs_reference_command_list,
};

static BOOL wined3d_cs_queue_is_empty(const struct wined3d_cs *cs, const struct wined3d_cs_queue *queue)
{
    wined3d_from_cs(cs);
    return *(volatile ULONG *)&queue->head == queue->tail;
}

static void wined3d_cs_queue_submit(struct wined3d_cs_queue *queue, struct wined3d_cs *cs)
{
    struct wined3d_cs_packet *packet;
    size_t packet_size;

    packet = (struct wined3d_cs_packet *)&queue->data[queue->head & WINED3D_CS_QUEUE_MASK];
    TRACE("Queuing %s.\n", debug_cs_packet(packet));
    packet_size = FIELD_OFFSET(struct wined3d_cs_packet, data[packet->size]);
    WriteRelease((LONG *)&queue->head, queue->head + packet_size);

    /* WINESKIN: the command stream thread sets "waiting_for_event" before it looks at the queues one last
     * time (wined3d_cs_wait_event()). A locked instruction on a variable of this thread's own orders the
     * store of the head before the read of the flag, so either the read sees the flag set or that last
     * look sees the command; only a set flag makes this thread take the cache line the command stream
     * thread writes. */
    {
        LONG fence = 0;

        InterlockedOr(&fence, 0);
    }
    if (ReadNoFence(&cs->waiting_for_event) && InterlockedCompareExchange(&cs->waiting_for_event, FALSE, TRUE))
    {
        if (pNtAlertThreadByThreadId)
            pNtAlertThreadByThreadId((HANDLE)(ULONG_PTR)cs->thread_id);
        else
            SetEvent(cs->event);
    }
}

static void wined3d_cs_mt_submit(struct wined3d_device_context *context, enum wined3d_cs_queue_id queue_id)
{
    struct wined3d_cs *cs = wined3d_cs_from_context(context);

    if (cs->thread_id == GetCurrentThreadId())
        return wined3d_cs_st_submit(context, queue_id);

    wined3d_cs_queue_submit(&cs->queue[queue_id], cs);
}

static void *wined3d_cs_queue_require_space(struct wined3d_cs_queue *queue, size_t size, struct wined3d_cs *cs)
{
    size_t queue_size = ARRAY_SIZE(queue->data);
    size_t header_size, packet_size, remaining;
    struct wined3d_cs_packet *packet;
    ULONG head = queue->head & WINED3D_CS_QUEUE_MASK;

    header_size = FIELD_OFFSET(struct wined3d_cs_packet, data[0]);
    packet_size = FIELD_OFFSET(struct wined3d_cs_packet, data[size]);
    packet_size = (packet_size + header_size - 1) & ~(header_size - 1);
    size = packet_size - header_size;
    if (packet_size >= WINED3D_CS_QUEUE_SIZE)
    {
        ERR("Packet size %Iu >= queue size %u.\n", packet_size, WINED3D_CS_QUEUE_SIZE);
        return NULL;
    }

    remaining = queue_size - head;
    if (remaining < packet_size)
    {
        size_t nop_size = remaining - header_size;
        struct wined3d_cs_nop *nop;

        TRACE("Inserting a nop for %Iu + %Iu bytes.\n", header_size, nop_size);

        nop = wined3d_cs_queue_require_space(queue, nop_size, cs);
        if (nop_size)
            nop->opcode = WINED3D_CS_OP_NOP;

        wined3d_cs_queue_submit(queue, cs);
        head = queue->head & WINED3D_CS_QUEUE_MASK;
        assert(!head);
    }

    for (;;)
    {
        ULONG tail = (*(volatile ULONG *)&queue->tail) & WINED3D_CS_QUEUE_MASK;
        ULONG new_pos;

        /* Empty. */
        if (head == tail)
            break;
        new_pos = (head + packet_size) & WINED3D_CS_QUEUE_MASK;
        /* Head ahead of tail. We checked the remaining size above, so we only
         * need to make sure we don't make head equal to tail. */
        if (head > tail && (new_pos != tail))
            break;
        /* Tail ahead of head. Make sure the new head is before the tail as
         * well. Note that new_pos is 0 when it's at the end of the queue. */
        if (new_pos < tail && new_pos)
            break;

        TRACE_(d3d_perf)("Waiting for free space. Head %lu, tail %lu, packet size %Iu.\n",
                head, tail, packet_size);
    }

    packet = (struct wined3d_cs_packet *)&queue->data[head];
    packet->size = size;
    return packet->data;
}

static void *wined3d_cs_mt_require_space(struct wined3d_device_context *context,
        size_t size, enum wined3d_cs_queue_id queue_id)
{
    struct wined3d_cs *cs = wined3d_cs_from_context(context);

    if (cs->thread_id == GetCurrentThreadId())
        return wined3d_cs_st_require_space(context, size, queue_id);

    return wined3d_cs_queue_require_space(&cs->queue[queue_id], size, cs);
}

static void wined3d_cs_mt_finish(struct wined3d_device_context *context, enum wined3d_cs_queue_id queue_id)
{
    struct wined3d_cs *cs = wined3d_cs_from_context(context);
    unsigned int spin_count = 0;

    if (cs->thread_id == GetCurrentThreadId())
        return wined3d_cs_st_finish(context, queue_id);

    TRACE_(d3d_perf)("Waiting for queue %u to be empty.\n", queue_id);
    while (cs->queue[queue_id].head != *(volatile ULONG *)&cs->queue[queue_id].tail)
        wined3d_pause(&spin_count);
    TRACE_(d3d_perf)("Queue is now empty.\n");
}

static const struct wined3d_device_context_ops wined3d_cs_mt_ops =
{
    wined3d_cs_mt_require_space,
    wined3d_cs_mt_submit,
    wined3d_cs_mt_finish,
    wined3d_cs_map_upload_bo,
    wined3d_cs_unmap_upload_bo,
    wined3d_cs_issue_query,
    wined3d_cs_flush,
    wined3d_cs_reference_resource,
    wined3d_cs_reference_command_list,
};

/* WINESKIN: shared contexts. A shared context is an immediate context with a state of its own: its operations are the
 * immediate context's, and the command stream follows its state before it takes them (wined3d_device_context_lock()).
 * D3D11On12 gives each Direct3D 11 device one, beside the Direct3D 12 frontend on the same wined3d device. */

static struct wined3d_device_context *shared_context_target(struct wined3d_device_context *context)
{
    return &context->device->cs->c;
}

static void *wined3d_shared_context_require_space(struct wined3d_device_context *context,
        size_t size, enum wined3d_cs_queue_id queue_id)
{
    struct wined3d_device_context *target = shared_context_target(context);

    return target->ops->require_space(target, size, queue_id);
}

static void wined3d_shared_context_submit(struct wined3d_device_context *context, enum wined3d_cs_queue_id queue_id)
{
    struct wined3d_device_context *target = shared_context_target(context);

    target->ops->submit(target, queue_id);
}

static void wined3d_shared_context_finish(struct wined3d_device_context *context, enum wined3d_cs_queue_id queue_id)
{
    struct wined3d_device_context *target = shared_context_target(context);

    target->ops->finish(target, queue_id);
}

static bool wined3d_shared_context_map_upload_bo(struct wined3d_device_context *context,
        struct wined3d_resource *resource, unsigned int sub_resource_idx, struct wined3d_map_desc *map_desc,
        const struct wined3d_box *box, uint32_t flags)
{
    struct wined3d_device_context *target = shared_context_target(context);

    return target->ops->map_upload_bo(target, resource, sub_resource_idx, map_desc, box, flags);
}

static bool wined3d_shared_context_unmap_upload_bo(struct wined3d_device_context *context,
        struct wined3d_resource *resource, unsigned int sub_resource_idx, struct wined3d_box *box,
        struct upload_bo *upload_bo)
{
    struct wined3d_device_context *target = shared_context_target(context);

    return target->ops->unmap_upload_bo(target, resource, sub_resource_idx, box, upload_bo);
}

static void wined3d_shared_context_issue_query(struct wined3d_device_context *context,
        struct wined3d_query *query, unsigned int flags)
{
    struct wined3d_device_context *target = shared_context_target(context);

    target->ops->issue_query(target, query, flags);
}

static void wined3d_shared_context_flush(struct wined3d_device_context *context)
{
    struct wined3d_device_context *target = shared_context_target(context);

    target->ops->flush(target);
}

static void wined3d_shared_context_reference_resource(struct wined3d_device_context *context,
        struct wined3d_resource *resource)
{
    struct wined3d_device_context *target = shared_context_target(context);

    target->ops->reference_resource(target, resource);
}

static void wined3d_shared_context_reference_command_list(struct wined3d_device_context *context,
        struct wined3d_command_list *list)
{
    struct wined3d_device_context *target = shared_context_target(context);

    target->ops->reference_command_list(target, list);
}

const struct wined3d_device_context_ops wined3d_shared_context_ops =
{
    wined3d_shared_context_require_space,
    wined3d_shared_context_submit,
    wined3d_shared_context_finish,
    wined3d_shared_context_map_upload_bo,
    wined3d_shared_context_unmap_upload_bo,
    wined3d_shared_context_issue_query,
    wined3d_shared_context_flush,
    wined3d_shared_context_reference_resource,
    wined3d_shared_context_reference_command_list,
};

/* A shared context of "state", which stays the caller's: it is destroyed after the context, or after
 * wined3d_device_context_set_state() gives the context another. */
HRESULT CDECL wined3d_shared_context_create(struct wined3d_device *device, struct wined3d_state *state,
        struct wined3d_device_context **context)
{
    struct wined3d_device_context *object;

    TRACE("device %p, state %p, context %p.\n", device, state, context);

    if (!(object = calloc(1, sizeof(*object))))
        return E_OUTOFMEMORY;
    object->ops = &wined3d_shared_context_ops;
    object->device = device;
    object->state = state;

    TRACE("Created shared context %p.\n", object);
    *context = object;
    return S_OK;
}

/* The command stream stops following the context's state, which the caller can then destroy: it follows the immediate
 * context's again. */
void CDECL wined3d_shared_context_destroy(struct wined3d_device_context *context)
{
    struct wined3d_cs *cs = context->device->cs;

    TRACE("context %p.\n", context);

    wined3d_mutex_lock();
    if (cs->mirrored_state == context->state)
        wined3d_device_context_set_state(&cs->c, cs->c.state);
    wined3d_mutex_unlock();
    free(context);
}

/* WINESKIN: see poll_queries() */
#define WINED3D_CS_QUERY_WAKE_BATCH 64

/* WINESKIN: returns whether a query completed, see wined3d_cs_flush_deferred() */
static BOOL poll_queries(struct wined3d_cs *cs)
// static void poll_queries(struct wined3d_cs *cs)
{
    struct wined3d_query *query, *cursor;
    BOOL completed = FALSE; /* WINESKIN */
    BOOL occlusion_pending = FALSE, event_pending = FALSE; /* WINESKIN */
    BOOL wake = FALSE; /* WINESKIN: see wined3d_query_wait() */
    unsigned int unwoken = 0; /* WINESKIN: results retrieved since the waiters last woke */

    BOOL event_completed = FALSE, sweep = FALSE; /* WINESKIN: see below */

    cs->query_awaited = FALSE; /* WINESKIN: see cs_query_poll_due() */
    ++cs->query_poll_pass; /* WINESKIN: see wined3d_gl_timeline_update() in query.c */
again: /* WINESKIN */
    LIST_FOR_EACH_ENTRY_SAFE(query, cursor, &cs->query_poll_list, struct wined3d_query, poll_list_entry)
    {
        /* WINESKIN: the second sweep, see below, polls timestamps only. */
        if (sweep && query->type != WINED3D_QUERY_TYPE_TIMESTAMP)
            continue;
        /* WINESKIN: occlusion queries are taken off the list when they begin and put at its end when they
         * end, so they are in the list in the order the GPU completes them: after one that isn't complete,
         * the others aren't polled. With the multithreaded OpenGL engine of macOS each poll is a round
         * trip to the engine's thread; The Witness has ~170 occlusion queries pending in a frame and polled
         * them all, 5000 glGetQueryObjectuiv() calls a frame. Event queries are in the list in the order of
         * their fences too (wined3d_cs_exec_query_issue()): BIT.TRIP Rerunner signals ~33 Direct3D 12 fences
         * a frame, with up to 30 pending. Other queries can be re-issued in place, and are all polled. */
        if (query->type == WINED3D_QUERY_TYPE_OCCLUSION)
        {
            if (occlusion_pending)
                continue;
            if (!query->query_ops->query_poll(query, 0))
            {
                occlusion_pending = TRUE;
                continue;
            }
        }
        else if (query->type == WINED3D_QUERY_TYPE_EVENT)
        {
            if (event_pending)
                continue;
            /* WINESKIN: the waiters of the results retrieved so far wake before a poll that can wait for the
             * OpenGL engine. */
            if (wake)
            {
                wined3d_cs_wake_query_waiters(cs);
                wake = FALSE;
                unwoken = 0;
            }
            if (!query->query_ops->query_poll(query, 0))
            {
                event_pending = TRUE;
                continue;
            }
        }
        else
        if (!query->query_ops->query_poll(query, 0))
            continue;

        list_remove(&query->poll_list_entry);
        list_init(&query->poll_list_entry);
        InterlockedIncrement(&query->counter_retrieved);
        completed = TRUE; /* WINESKIN */
        if (query->type == WINED3D_QUERY_TYPE_EVENT) /* WINESKIN */
            event_completed = TRUE;
        /* WINESKIN: a waiter for an event query, which is how fences are waited for, wakes at once. The
         * waiters of other results wake WINED3D_CS_QUERY_WAKE_BATCH results later at the latest, before
         * the next event query poll, or at the end: one who waits for many results one after the other
         * reads them while the poll goes on, and wakes once for many. */
        ++unwoken;
        if (ReadNoFence(&query->waiters))
            wake = TRUE;
        if (wake && (query->type == WINED3D_QUERY_TYPE_EVENT || unwoken >= WINED3D_CS_QUERY_WAKE_BATCH))
        {
            wined3d_cs_wake_query_waiters(cs);
            wake = FALSE;
            unwoken = 0;
        }
    }
    /* WINESKIN: timestamps are points on a timeline of GPU time queries (wined3d_gl_timeline_issue() in
     * query.c), and the timestamps issued before a fence that completed in this pass are finished too, but
     * those polled before the fence in the list may have been found unfinished just before it. One more
     * sweep over the timestamps reads them now, while the OpenGL engine has nothing new queued, rather
     * than a pass later: a program that resolves timestamps into a readback waits for them with the fence. */
    if (event_completed && !sweep)
    {
        sweep = TRUE;
        ++cs->query_poll_pass;
        goto again;
    }
    if (wake) /* WINESKIN */
        wined3d_cs_wake_query_waiters(cs);
    return completed; /* WINESKIN */
}

/* WINESKIN: with the multithreaded OpenGL engine of macOS (winemac.drv's MultithreadedOpenGL, on by
 * default) a query poll (glGetQueryObject*, glGetSynciv) waits until the engine has run every command
 * queued before it, so polling every WINED3D_CS_QUERY_POLL_INTERVAL commands drains the engine's queue
 * again and again while queries are pending, and the command stream never gets ahead of the engine.
 * The command stream polls when it has run out of commands (idle), at most every
 * WINESKIN_QUERY_IDLE_POLL_US microseconds (100 by default): the application is then usually waiting
 * for a result, and the command stream has nothing else to do while the engine catches up. With
 * commands queued, it polls at most every WINESKIN_QUERY_POLL_US microseconds (4000 by default), so
 * that results still come while the application never lets it go idle. 0 polls as often as upstream.
 * While the application waits for an event query's result (wined3d_query_get_data(),
 * wined3d_cs_await_query()), and when one has just been issued, the next poll comes as soon as the
 * idle interval allows, commands queued or not. */
static BOOL cs_query_poll_due(struct wined3d_cs *cs, LONGLONG *last, BOOL idle)
{
    static LONGLONG interval = -1, idle_interval;
    LARGE_INTEGER now;

    if (list_empty(&cs->query_poll_list))
        return TRUE;
    if (interval < 0)
    {
        const char *env = getenv("WINESKIN_QUERY_POLL_US"), *idle_env = getenv("WINESKIN_QUERY_IDLE_POLL_US");
        LARGE_INTEGER freq;

        QueryPerformanceFrequency(&freq);
        idle_interval = (idle_env ? atoi(idle_env) : 100) * freq.QuadPart / 1000000;
        interval = (env ? atoi(env) : 4000) * freq.QuadPart / 1000000;
    }
    QueryPerformanceCounter(&now);
    if (now.QuadPart - *last < (idle || cs->query_awaited ? idle_interval : interval)) /* WINESKIN */
        return FALSE;
    *last = now.QuadPart;
    return TRUE;
}

/* WINESKIN: the application waits for a query's result: the command stream polls at its next
 * iteration (see cs_query_poll_due()), woken if it sleeps. */
void wined3d_cs_await_query(struct wined3d_cs *cs)
{
    cs->query_awaited = TRUE;
    if (InterlockedCompareExchange(&cs->waiting_for_event, FALSE, TRUE))
    {
        if (pNtAlertThreadByThreadId)
            pNtAlertThreadByThreadId((HANDLE)(ULONG_PTR)cs->thread_id);
        else
            NtSetEvent(cs->event, NULL);
    }
}

static void wined3d_cs_wait_event(struct wined3d_cs *cs)
{
    static const LARGE_INTEGER query_timeout = {.QuadPart = WINED3D_CS_COMMAND_WAIT_WITH_QUERIES_TIMEOUT * -10};
    const LARGE_INTEGER *timeout = NULL;

    if (!list_empty(&cs->query_poll_list))
        timeout = &query_timeout;

    InterlockedExchange(&cs->waiting_for_event, TRUE);

    /* The main thread might have enqueued a command and blocked on it after
     * the CS thread decided to enter wined3d_cs_wait_event(), but before
     * "waiting_for_event" was set.
     *
     * Likewise, we can race with the main thread when resetting
     * "waiting_for_event", in which case we would need to call
     * WaitForSingleObject() because the main thread called SetEvent(). */
    if (!(wined3d_cs_queue_is_empty(cs, &cs->queue[WINED3D_CS_QUEUE_DEFAULT])
            && wined3d_cs_queue_is_empty(cs, &cs->queue[WINED3D_CS_QUEUE_MAP]))
            && InterlockedCompareExchange(&cs->waiting_for_event, FALSE, TRUE))
        return;

    if (pNtWaitForAlertByThreadId)
        pNtWaitForAlertByThreadId(NULL, timeout);
    else
        NtWaitForSingleObject(cs->event, FALSE, timeout);
}

/* WINESKIN: WINESKIN_CS_STATS=1 prints, every 300 presents, how many
 * milliseconds a frame the command stream thread spends in each operation,
 * in enqueuing OpenCL batches before operations, in polling queries, and
 * waiting for work. */
enum
{
    CS_STAT_BATCH = WINED3D_CS_OP_STOP + 1,
    CS_STAT_POLL,
    CS_STAT_IDLE,
    CS_STAT_COUNT
};

static int cs_stats = -1;
LONGLONG wined3d_cs_stat_upload_bytes;
LONGLONG wined3d_cs_stat_copy_texels; /* texels wined3d_context_gl_copy_texels() drew */
unsigned int wined3d_cs_stat_copy_count;
static LONGLONG cs_stat_time[CS_STAT_COUNT], cs_stat_last, cs_stat_freq;
static unsigned int cs_stat_ops[CS_STAT_COUNT], cs_stat_frames, cs_stat_slow;
static const void *cs_stat_slow_op; /* the operation being timed; the first 60 copies taking over half a millisecond are named */

/* The time and the number of the calls of each callback since the last report; callbacks beyond the table are
 * left out. */
#define CS_STAT_CALLBACKS 64
static struct
{
    void (*callback)(void *object);
    LONGLONG time;
    unsigned int count;
} cs_stat_callbacks[CS_STAT_CALLBACKS];

static void cs_stat_callback(void (*callback)(void *object), LONGLONG time)
{
    unsigned int i;

    for (i = 0; i < CS_STAT_CALLBACKS; ++i)
    {
        if (cs_stat_callbacks[i].callback && cs_stat_callbacks[i].callback != callback)
            continue;
        cs_stat_callbacks[i].callback = callback;
        cs_stat_callbacks[i].time += time;
        ++cs_stat_callbacks[i].count;
        return;
    }
}

/* The callbacks that took the most time, as offsets in wined3d.dll. */
static void cs_stat_print_callbacks(LONGLONG freq)
{
    const char *module = (const char *)GetModuleHandleW(L"wined3d.dll");
    unsigned int i, j, best;

    for (i = 0; i < 8; ++i)
    {
        best = CS_STAT_CALLBACKS;
        for (j = 0; j < CS_STAT_CALLBACKS; ++j)
        {
            if (cs_stat_callbacks[j].time && (best == CS_STAT_CALLBACKS
                    || cs_stat_callbacks[j].time > cs_stat_callbacks[best].time))
                best = j;
        }
        if (best == CS_STAT_CALLBACKS)
            break;
        MESSAGE("CSSTATS callback +%#Ix: %.1f per frame, %.2f ms per frame\n",
                (const char *)cs_stat_callbacks[best].callback - module, (double)cs_stat_callbacks[best].count / cs_stat_frames,
                cs_stat_callbacks[best].time * 1000.0 / freq / cs_stat_frames);
        cs_stat_callbacks[best].time = 0;
    }
    memset(cs_stat_callbacks, 0, sizeof(cs_stat_callbacks));
}

static void cs_stat(unsigned int bucket)
{
    LARGE_INTEGER now, freq;
    unsigned int i, j, order[CS_STAT_COUNT];
    LONGLONG total = 0;
    char line[1024];
    int len;

    QueryPerformanceCounter(&now);
    if (cs_stat_slow_op && bucket == WINED3D_CS_OP_BLT_SUB_RESOURCE && cs_stat_slow < 60
            && (now.QuadPart - cs_stat_last) * 2000 > cs_stat_freq)
    {
        const struct wined3d_cs_blt_sub_resource *blt = cs_stat_slow_op;

        ++cs_stat_slow;
        if (bucket == WINED3D_CS_OP_BLT_SUB_RESOURCE)
            MESSAGE("CSSTATS slow %s %.2f ms: %s %s %u -> %s %s %u, box %s, flags %#x\n", debug_cs_op(bucket),
                    (now.QuadPart - cs_stat_last) * 1000.0 / cs_stat_freq,
                    debug_d3dresourcetype(blt->src_resource->type), debug_d3dformat(blt->src_resource->format->id),
                    blt->src_sub_resource_idx, debug_d3dresourcetype(blt->dst_resource->type),
                    debug_d3dformat(blt->dst_resource->format->id), blt->dst_sub_resource_idx,
                    debug_box(&blt->src_box), blt->flags);
        else
            MESSAGE("CSSTATS slow %s %.2f ms\n", debug_cs_op(bucket), (now.QuadPart - cs_stat_last) * 1000.0 / cs_stat_freq);
    }
    cs_stat_time[bucket] += now.QuadPart - cs_stat_last;
    cs_stat_last = now.QuadPart;
    ++cs_stat_ops[bucket];
    if (bucket != WINED3D_CS_OP_PRESENT || ++cs_stat_frames < 300)
        return;
    QueryPerformanceFrequency(&freq);
    for (i = 0; i < CS_STAT_COUNT; ++i)
    {
        total += cs_stat_time[i];
        for (j = i; j && cs_stat_time[order[j - 1]] < cs_stat_time[i]; --j)
            order[j] = order[j - 1];
        order[j] = i;
    }
    len = snprintf(line, sizeof(line), "CSSTATS ms/frame %.2f:", total * 1000.0 / freq.QuadPart / cs_stat_frames);
    for (i = 0; i < 12 && len < sizeof(line) - 80; ++i)
    {
        unsigned int b = order[i];

        len += snprintf(line + len, sizeof(line) - len, " %s %.2f (%.1f)",
                b == CS_STAT_BATCH ? "cl_batch" : b == CS_STAT_POLL ? "poll" : b == CS_STAT_IDLE ? "idle"
                : debug_cs_op(b) + 14, cs_stat_time[b] * 1000.0 / freq.QuadPart / cs_stat_frames,
                (double)cs_stat_ops[b] / cs_stat_frames);
    }
    MESSAGE("%s; map shadow uploads %.0f KiB/frame; update_sub_resource per frame: buffers %.1f (%.1f KiB), "
            "textures %.1f (%.1f KiB); texel copies per frame: %.1f (%.2f Mtexels)\n",
            line, wined3d_cs_stat_upload_bytes / 1024.0 / cs_stat_frames,
            (double)cs_stat_usr_count[0] / cs_stat_frames, cs_stat_usr_bytes[0] / 1024.0 / cs_stat_frames,
            (double)cs_stat_usr_count[1] / cs_stat_frames, cs_stat_usr_bytes[1] / 1024.0 / cs_stat_frames,
            (double)wined3d_cs_stat_copy_count / cs_stat_frames, wined3d_cs_stat_copy_texels / 1e6 / cs_stat_frames);
    cs_stat_print_callbacks(freq.QuadPart);
    wined3d_cs_stat_upload_bytes = 0;
    wined3d_cs_stat_copy_texels = 0;
    wined3d_cs_stat_copy_count = 0;
    memset(cs_stat_usr_count, 0, sizeof(cs_stat_usr_count));
    memset(cs_stat_usr_bytes, 0, sizeof(cs_stat_usr_bytes));
    memset(cs_stat_time, 0, sizeof(cs_stat_time));
    memset(cs_stat_ops, 0, sizeof(cs_stat_ops));
    cs_stat_frames = 0;
}

/* WINESKIN: the name of an operation for hitch_log.c, "DRAW". */
const char *wined3d_cs_op_name(unsigned int op)
{
    return debug_cs_op(op) + strlen("WINED3D_CS_OP_");
}

/* WINESKIN: the longest operation of a frame, for hitch_log.c; "ticks" is what it took, "lock_ticks" the
 * wait for the OpenGL commands of another thread before it. */
static void wined3d_cs_hitch_op(enum wined3d_cs_op opcode, const void *data, ULONGLONG ticks, ULONGLONG lock_ticks)
{
    C_ASSERT(WINED3D_CS_OP_STOP < WINED3D_HITCH_OPS);

    wined3d_hitch_op_ticks[opcode] += ticks;
    ++wined3d_hitch_op_count[opcode];
    if (lock_ticks > wined3d_hitch_longest_op && lock_ticks > ticks)
    {
        wined3d_hitch_op(lock_ticks, "waiting for another thread's OpenGL commands before %s", debug_cs_op(opcode));
        return;
    }
    if (ticks <= wined3d_hitch_longest_op)
        return;

    if (opcode == WINED3D_CS_OP_UPDATE_SUB_RESOURCE)
    {
        const struct wined3d_cs_update_sub_resource *op = data;

        wined3d_hitch_op(ticks, "%s, %s %s %ux%ux%u sub-resource %u", debug_cs_op(opcode),
                debug_d3dresourcetype(op->resource->type), debug_d3dformat(op->resource->format->id), op->resource->width,
                op->resource->height, op->resource->depth, op->sub_resource_idx);
    }
    else if (opcode == WINED3D_CS_OP_CALLBACK)
    {
        const struct wined3d_cs_callback *op = data;

        wined3d_hitch_op(ticks, "%s, wined3d.dll+%#Ix", debug_cs_op(opcode),
                (const char *)op->callback - (const char *)GetModuleHandleW(L"wined3d.dll"));
    }
    else
    {
        wined3d_hitch_op(ticks, "%s", debug_cs_op(opcode));
    }
}

/* WINESKIN: see op_ring.c. A draw's record holds its count, instances, start instance and flags. */
static void wined3d_cs_ring_op(enum wined3d_cs_op opcode, const void *data)
{
    const struct wined3d_cs_draw *draw = data;

    if (opcode != WINED3D_CS_OP_DRAW)
        wined3d_op_ring_write(opcode, 0, 0, 0, 0);
    else if (draw->parameters.indirect)
        wined3d_op_ring_write(opcode, 0, 0, 0, 2 | (draw->parameters.indexed ? 1 : 0));
    else
        wined3d_op_ring_write(opcode, draw->parameters.u.direct.index_count,
                draw->parameters.u.direct.instance_count, draw->parameters.u.direct.start_instance,
                draw->parameters.indexed ? 1 : 0);
}

static inline bool wined3d_cs_execute_next(struct wined3d_cs *cs, struct wined3d_cs_queue *queue)
{
    ULONGLONG hitch_start = 0, hitch_locked = 0; /* WINESKIN */
    struct wined3d_cs_packet *packet;
    enum wined3d_cs_op opcode;
    SIZE_T tail;

    tail = queue->tail;
    packet = wined3d_next_cs_packet(queue->data, &tail, WINED3D_CS_QUEUE_MASK);

    if (packet->size)
    {
        opcode = *(const enum wined3d_cs_op *)packet->data;

        TRACE("Executing %s.\n", debug_cs_packet(packet));
        if (opcode >= WINED3D_CS_OP_STOP)
        {
            if (opcode > WINED3D_CS_OP_STOP)
                ERR("Invalid opcode %#x.\n", opcode);
            return false;
        }

        if (wined3d_hitch_log_on) /* WINESKIN */
            hitch_start = wined3d_hitch_ticks();
        wined3d_cs_command_lock(cs);
        if (hitch_start) /* WINESKIN: the lock is taken in some programs only */
            hitch_locked = cs->command_lock_depth ? wined3d_hitch_ticks() : hitch_start;
        if (cs_stats > 0) /* WINESKIN */
            cs_stat(CS_STAT_IDLE);
        if (wined3d_cl_pending(cs->c.device)) /* WINESKIN */
        {
            wined3d_cs_cl_before_op(cs, packet->data);
            if (cs_stats > 0)
                cs_stat(CS_STAT_BATCH);
        }
        if (cs_stats > 0) /* WINESKIN */
            cs_stat_slow_op = packet->data;
        if (wined3d_op_ring) /* WINESKIN */
            wined3d_cs_ring_op(opcode, packet->data);
        wined3d_cs_op_handlers[opcode](cs, packet->data);
        if (cs_stats > 0) /* WINESKIN */
        {
            cs_stat(opcode);
            cs_stat_slow_op = NULL;
        }
        if (hitch_start) /* WINESKIN */
            wined3d_cs_hitch_op(opcode, packet->data, wined3d_hitch_ticks() - hitch_locked, hitch_locked - hitch_start);
        wined3d_cs_command_unlock(cs);
        TRACE("%s executed.\n", debug_cs_packet(packet));
    }

    WriteRelease((LONG *)&queue->tail, tail);
    return true;
}

static void wined3d_cs_exec_execute_command_list(struct wined3d_cs *cs, const void *data)
{
    const struct wined3d_cs_execute_command_list *op = data;
    SIZE_T start = 0, end = op->list->data_size;
    const BYTE *cs_data = op->list->data;
    struct wined3d_cs_queue *queue;

    TRACE("Executing command list %p.\n", op->list);
    wined3d_op_ring_note(WINED3D_OP_RING_COMMAND_LIST, end, 0, 0, 0); /* WINESKIN: see op_ring.c */

    queue = &cs->queue[WINED3D_CS_QUEUE_MAP];
    while (start < end)
    {
        const struct wined3d_cs_packet *packet;
        enum wined3d_cs_op opcode;

        while (!wined3d_cs_queue_is_empty(cs, queue))
        {
            cs->map_defer = FALSE; /* WINESKIN: maps aren't put off here, see wined3d_cs_map_defers() */
            wined3d_cs_execute_next(cs, queue);
        }

        packet = wined3d_next_cs_packet(cs_data, &start, WINED3D_CS_QUEUE_MASK);
        opcode = *(const enum wined3d_cs_op *)packet->data;

        if (opcode >= WINED3D_CS_OP_STOP)
            ERR("Invalid opcode %#x.\n", opcode);
        else
        {
            if (wined3d_cl_pending(cs->c.device)) /* WINESKIN */
                wined3d_cs_cl_before_op(cs, packet->data);
            if (wined3d_op_ring) /* WINESKIN */
                wined3d_cs_ring_op(opcode, packet->data);
            wined3d_cs_op_handlers[opcode](cs, packet->data);
        }
        TRACE("%s executed.\n", debug_cs_op(opcode));
    }
}

/* WINESKIN: see wined3d_cs_flush_deferred(). The flush counts as one that may help: "idle_flush" is its
 * time, until a query completes or the next flush. */
static void wined3d_cs_flush_for_queries(struct wined3d_cs *cs, LONGLONG *idle_flush,
        unsigned int *flushes_helped, LONGLONG *flush_delay, LONGLONG long_flush_delay)
{
    /* an earlier flush that no query completed after: back to the long delay */
    if (*idle_flush)
    {
        *flushes_helped = 0;
        *flush_delay = long_flush_delay;
    }
    /* event queries may be waiting for the open OpenCL batch; OpenGL touches no texture */
    if (cs->c.device->cl_batch)
        wined3d_cl_flush_batch_for_op(cs->c.device, WINED3D_CS_OP_FLUSH, false);
    wined3d_cs_flush_deferred(cs);
    *idle_flush = wineskin_qpc();
    if (cs_stats > 0)
        cs_stat(WINED3D_CS_OP_FLUSH);
}

/* WINESKIN: a map that waits for the GPU (a game reading compute results back from a buffer a copy has just written)
 * waits for everything the command stream has issued, and the operations queued before it in the default queue wait
 * with it: the GPU runs out of work, and gets none until the map returns (Nex Machina: such maps every frame, the GPU
 * idle ~15 % of the time). Such a map waits for a fence issued at once instead (wined3d_buffer_gl_map_waits_for_gpu()),
 * and the command stream first issues the default queue's operations queued before the map, so that the GPU has work
 * while the map waits and after: it starts no more of them once WINED3D_CS_MAP_DEFER_US have passed (one that began
 * before runs to its end; ends of OpenCL batches among them take ~2 ms in Nex Machina, and feed the GPU too), none
 * after the last one queued before the map, and no present (it waits for the display). None of them uses the mapped
 * resource (wined3d_resource_wait_idle() in wined3d_device_context_emit_map()). Returns whether the map queue's next
 * operation waits; the map queue must not be empty. WINESKIN_NO_MAP_DEFER=1: maps don't wait for other operations. */
#define WINED3D_CS_MAP_DEFER_US 1000

static LONGLONG cs_map_defer_ticks; /* 0: off */

static bool wined3d_cs_map_defers(struct wined3d_cs *cs)
{
    const struct wined3d_cs_queue *map_queue = &cs->queue[WINED3D_CS_QUEUE_MAP];
    const struct wined3d_cs_queue *queue = &cs->queue[WINED3D_CS_QUEUE_DEFAULT];
    const struct wined3d_cs_packet *packet;
    const struct wined3d_cs_map *op;
    SIZE_T tail = map_queue->tail;
    enum wined3d_cs_op opcode;
    bool waits;

    if (!cs->map_defer)
    {
        if (!cs_map_defer_ticks || wined3d_cs_queue_is_empty(cs, queue))
            return false;
        packet = wined3d_next_cs_packet(map_queue->data, &tail, WINED3D_CS_QUEUE_MASK);
        if (!packet->size)
            return false;
        op = (const struct wined3d_cs_map *)packet->data;
        if (op->opcode != WINED3D_CS_OP_MAP || op->resource->type != WINED3D_RTYPE_BUFFER
                || wined3d_cl_batch_uses_resource(cs->c.device, op->resource))
            return false;
        wined3d_cs_command_lock(cs);
        waits = wined3d_buffer_gl_map_waits_for_gpu(buffer_from_resource(op->resource), op->flags);
        wined3d_cs_command_unlock(cs);
        if (!waits)
            return false;
        cs->map_defer = TRUE;
        cs->map_defer_head = ReadAcquire((LONG *)&queue->head);
        cs->map_defer_end = wineskin_qpc() + cs_map_defer_ticks;
    }

    /* a present waits for the display */
    tail = queue->tail;
    if (tail != cs->map_defer_head && wineskin_qpc() < cs->map_defer_end)
    {
        packet = wined3d_next_cs_packet(queue->data, &tail, WINED3D_CS_QUEUE_MASK);
        opcode = packet->size ? *(const enum wined3d_cs_op *)packet->data : WINED3D_CS_OP_NOP;
        if (opcode != WINED3D_CS_OP_PRESENT)
            return true;
    }
    cs->map_defer = FALSE;
    return false;
}

static DWORD WINAPI wined3d_cs_run(void *ctx)
{
    struct wined3d_cs_queue *queue;
    LONGLONG hitch_idle = 0; /* WINESKIN: see hitch_log.c */
    unsigned int spin_count = 0;
    struct wined3d_cs *cs = ctx;
    HMODULE wined3d_module;
    unsigned int poll = 0;
    LONGLONG last_poll = 0; /* WINESKIN */
    LONGLONG idle_start = 0, query_progress = 0, flush_delay; /* WINESKIN: see wined3d_cs_flush_deferred() */
    LONGLONG long_flush_delay = 0, short_flush_delay = 0, idle_flush = 0; /* WINESKIN */
    LONGLONG short_flush_limit = 0; /* WINESKIN */
    unsigned int flushes_helped = 0; /* WINESKIN */
    BOOL idle_poll = FALSE; /* WINESKIN */
    bool run = true;

    TRACE("Started.\n");
    SetThreadDescription(GetCurrentThread(), L"wined3d_cs");

    /* Copy the module handle to a local variable to avoid racing with the
     * thread freeing "cs" before the FreeLibraryAndExitThread() call. */
    wined3d_module = cs->wined3d_module;

    list_init(&cs->query_poll_list);
    cs->thread_id = GetCurrentThreadId();
    {
        LARGE_INTEGER freq; /* WINESKIN: see wined3d_cs_flush_deferred() */
        const char *env;

        QueryPerformanceFrequency(&freq);
        flush_delay = freq.QuadPart * WINED3D_CS_FLUSH_DELAY_MS / 1000;
        long_flush_delay = flush_delay; /* WINESKIN */
        short_flush_delay = freq.QuadPart * WINED3D_CS_SHORT_FLUSH_DELAY_US / 1000000;
        short_flush_limit = freq.QuadPart * WINED3D_CS_SHORT_FLUSH_LIMIT_US / 1000000;
        if (!(env = getenv("WINESKIN_NO_MAP_DEFER")) || !*env || *env == '0')
            cs_map_defer_ticks = freq.QuadPart * WINED3D_CS_MAP_DEFER_US / 1000000;
    }
    if (cs_stats < 0) /* WINESKIN */
    {
        LARGE_INTEGER freq;

        cs_stats = !!getenv("WINESKIN_CS_STATS");
        QueryPerformanceFrequency(&freq);
        cs_stat_freq = freq.QuadPart;
    }
    while (run)
    {
        /* WINESKIN: see cs_query_poll_due() */
        /* if (++poll == WINED3D_CS_QUERY_POLL_INTERVAL) */
        if ((++poll == WINED3D_CS_QUERY_POLL_INTERVAL || cs->query_awaited) && cs_query_poll_due(cs, &last_poll, idle_poll))
        {
            wined3d_cs_command_lock(cs);
            if (cs_stats > 0) /* WINESKIN */
                cs_stat(CS_STAT_IDLE);
            if (poll_queries(cs)) /* WINESKIN: see wined3d_cs_flush_deferred() */
            {
                query_progress = wineskin_qpc();
                /* the idle flush let a query complete: this application's queries wait for flushes */
                if (idle_flush && query_progress - idle_flush < long_flush_delay / 5
                        && ++flushes_helped == WINED3D_CS_FLUSHES_HELPED)
                {
                    TRACE_(d3d_perf)("Queries complete after flushes: flushing after %u us.\n",
                            WINED3D_CS_SHORT_FLUSH_DELAY_US);
                    flush_delay = short_flush_delay;
                }
                idle_flush = 0;
            }
            // poll_queries(cs);
            if (cs_stats > 0) /* WINESKIN */
                cs_stat(CS_STAT_POLL);
            if (cs->flush_deferred && !list_empty(&cs->query_poll_list)) /* WINESKIN: see WINED3D_CS_SHORT_FLUSH_LIMIT_US */
            {
                LONGLONG now = wineskin_qpc();

                if (now - cs->flush_deferred_time >= long_flush_delay && now - query_progress >= long_flush_delay)
                    wined3d_cs_flush_for_queries(cs, &idle_flush, &flushes_helped, &flush_delay, long_flush_delay);
            }
            wined3d_cs_command_unlock(cs);
            poll = 0;
            idle_poll = FALSE; /* WINESKIN */
        }
        else if (poll >= WINED3D_CS_QUERY_POLL_INTERVAL) /* WINESKIN */
            poll = 0; /* WINESKIN */

        queue = &cs->queue[WINED3D_CS_QUEUE_MAP];
        if (wined3d_cs_queue_is_empty(cs, queue) || wined3d_cs_map_defers(cs)) /* WINESKIN */
        {
            queue = &cs->queue[WINED3D_CS_QUEUE_DEFAULT];
            if (wined3d_cs_queue_is_empty(cs, queue))
            {
                /* WINESKIN: nothing more to add to the batch for now; the words stay where they are until
                 * an operation touches their textures */
                if (cs->c.device->cl_batch)
                {
                    wined3d_cs_command_lock(cs);
                    if (cs_stats > 0)
                        cs_stat(CS_STAT_IDLE);
                    wined3d_cl_flush_batch_for_op(cs->c.device, WINED3D_CS_OP_STOP, false);
                    if (cs_stats > 0)
                        cs_stat(CS_STAT_BATCH);
                    wined3d_cs_command_unlock(cs);
                }
                /* WINESKIN: see wined3d_cs_command_lock() */
                if (ReadNoFence(&wined3d_gl_workers))
                {
                    if (!spin_count)
                        wined3d_cs_set_idle_since(cs, wineskin_qpc());
                    if (ReadNoFence(&wined3d_gl_worker_waiting))
                        wined3d_cs_idle_flush(cs);
                }
                if (!spin_count && wined3d_hitch_log_on) /* WINESKIN: see hitch_log.c */
                    hitch_idle = wined3d_hitch_begin();
                YieldProcessor();
                if (++spin_count >= WINED3D_CS_SPIN_COUNT)
                {
                    if (cs->flush_deferred) /* WINESKIN: see wined3d_cs_flush_deferred() */
                    {
                        LONGLONG now = wineskin_qpc();

                        if (!idle_start)
                            idle_start = now;
                        if (list_empty(&cs->query_poll_list) || now - query_progress < flush_delay)
                            goto no_flush;
                        if (now - idle_start < flush_delay && (flush_delay == long_flush_delay
                                || now - cs->flush_deferred_time < short_flush_limit))
                            goto no_flush;
                        wined3d_cs_command_lock(cs);
                        if (cs_stats > 0)
                            cs_stat(CS_STAT_IDLE);
                        wined3d_cs_flush_for_queries(cs, &idle_flush, &flushes_helped, &flush_delay, long_flush_delay);
                        wined3d_cs_command_unlock(cs);
                    }
no_flush: /* WINESKIN */
                    idle_poll = TRUE; /* WINESKIN: see cs_query_poll_due() */
                    if (poll)
                    {
                        poll = WINED3D_CS_QUERY_POLL_INTERVAL - 1;
                    }
                    else
                    {
                        wined3d_cs_idle_flush(cs); /* WINESKIN */
                        wined3d_cs_wait_event(cs);
                    }
                }
                continue;
            }
        }
        if (hitch_idle) /* WINESKIN */
        {
            wined3d_hitch_end(WINED3D_HITCH_IDLE, hitch_idle, 0);
            hitch_idle = 0;
        }
        spin_count = 0;
        idle_poll = FALSE; /* WINESKIN */
        idle_start = 0; /* WINESKIN */
        if (cs->idle_since) /* WINESKIN: see wined3d_cs_command_lock() */
            wined3d_cs_set_idle_since(cs, 0);

        run = wined3d_cs_execute_next(cs, queue);
    }

    cs->queue[WINED3D_CS_QUEUE_MAP].tail = cs->queue[WINED3D_CS_QUEUE_MAP].head;
    cs->queue[WINED3D_CS_QUEUE_DEFAULT].tail = cs->queue[WINED3D_CS_QUEUE_DEFAULT].head;
    TRACE("Stopped.\n");
    FreeLibraryAndExitThread(wined3d_module, 0);
}

void CDECL wined3d_device_context_flush_mapped_buffer(struct wined3d_device_context *context,
        struct wined3d_buffer *buffer)
{
    struct wined3d_client_resource *client = &buffer->resource.client;

    /* d3d9 applications can draw from a mapped dynamic buffer.
     * Castlevania 2 depends on this behaviour.
     * This means that we need to upload a pending discard bo, without actually
     * unmapping it. */

    assert(context == &context->device->cs->c);

    if (wined3d_bo_address_is_null(&client->mapped_upload.addr))
        return;

    /* WINESKIN: see map_shadow.c. */
    if (client->mapped_upload.flags & UPLOAD_BO_SHADOW)
    {
        if (wined3d_upload_bo_shadow_is_watched(&client->mapped_upload))
        {
            wined3d_device_context_upload_watched_shadow(context, &buffer->resource, &client->mapped_upload);
            return;
        }
        wined3d_client_flush_map_shadow(&client->mapped_upload);
        wined3d_device_context_upload_bo(context, &buffer->resource, 0,
                &client->mapped_box, &client->mapped_upload, buffer->resource.size, buffer->resource.size);
        client->mapped_upload.flags &= ~UPLOAD_BO_SHADOW_DISCARD;
        return;
    }

    if (client->mapped_upload.flags & UPLOAD_BO_UPLOAD_ON_UNMAP)
        wined3d_device_context_upload_bo(context, &buffer->resource, 0,
                &client->mapped_box, &client->mapped_upload, buffer->resource.size, buffer->resource.size);

    if (client->mapped_upload.flags & UPLOAD_BO_RENAME_ON_UNMAP)
    {
        client->mapped_upload.flags &= ~UPLOAD_BO_RENAME_ON_UNMAP;
        /* This logic matches wined3d_cs_map_upload_bo(). */
        if (client->mapped_upload.addr.buffer_object->coherent && wined3d_map_persistent())
            client->mapped_upload.flags &= ~UPLOAD_BO_UPLOAD_ON_UNMAP;
    }
}

struct wined3d_cs *wined3d_cs_create(struct wined3d_device *device,
        const enum wined3d_feature_level *levels, unsigned int level_count)
{
    const struct wined3d_d3d_info *d3d_info = &device->adapter->d3d_info;
    struct wined3d_cs *cs;

    if (!(cs = calloc(1, sizeof(*cs))))
        return NULL;
    wined3d_op_ring_init(); /* WINESKIN: see op_ring.c */

    if (FAILED(wined3d_state_create(device, levels, level_count, &cs->c.state)))
    {
        free(cs);
        return NULL;
    }

    cs->c.ops = &wined3d_cs_st_ops;
    cs->c.device = device;
    cs->mirrored_state = cs->c.state;
    cs->serialize_commands = TRACE_ON(d3d_sync) || wined3d_settings.cs_multithreaded & WINED3D_CSMT_SERIALIZE;

    if (cs->serialize_commands)
        ERR_(d3d_sync)("Forcing serialization of all command streams.\n");

    state_init(&cs->state, d3d_info, WINED3D_STATE_NO_REF | WINED3D_STATE_INIT_DEFAULT, cs->c.state->feature_level);

    cs->data_size = WINED3D_INITIAL_CS_SIZE;
    if (!(cs->data = malloc(cs->data_size)))
        goto fail;

    if (wined3d_settings.cs_multithreaded & WINED3D_CSMT_ENABLE)
    {
        if (!d3d_info->fences)
        {
            WARN("Disabling CSMT, adapter doesn't support fences.\n");
            wined3d_settings.cs_multithreaded &= ~WINED3D_CSMT_ENABLE;
        }
    }

    if (wined3d_settings.cs_multithreaded & WINED3D_CSMT_ENABLE
            && !RtlIsCriticalSectionLockedByThread(NtCurrentTeb()->Peb->LoaderLock))
    {
        cs->c.ops = &wined3d_cs_mt_ops;

        if (!pNtAlertThreadByThreadId)
        {
            HANDLE ntdll = GetModuleHandleW(L"ntdll.dll");

            pNtAlertThreadByThreadId = (void *)GetProcAddress(ntdll, "NtAlertThreadByThreadId");
            pNtWaitForAlertByThreadId = (void *)GetProcAddress(ntdll, "NtWaitForAlertByThreadId");
        }

        if (!pNtAlertThreadByThreadId && !(cs->event = CreateEventW(NULL, FALSE, FALSE, NULL)))
        {
            ERR("Failed to create command stream event.\n");
            free(cs->data);
            goto fail;
        }

        if (!(GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                (const WCHAR *)wined3d_cs_run, &cs->wined3d_module)))
        {
            ERR("Failed to get wined3d module handle.\n");
            if (cs->event)
                CloseHandle(cs->event);
            free(cs->data);
            goto fail;
        }

        if (!(cs->thread = CreateThread(NULL, 0, wined3d_cs_run, cs, 0, NULL)))
        {
            ERR("Failed to create wined3d command stream thread.\n");
            FreeLibrary(cs->wined3d_module);
            if (cs->event)
                CloseHandle(cs->event);
            free(cs->data);
            goto fail;
        }
    }

    TRACE("Created command stream %p.\n", cs);
    return cs;

fail:
    wined3d_state_destroy(cs->c.state);
    state_cleanup(&cs->state);
    free(cs);
    return NULL;
}

void wined3d_cs_destroy(struct wined3d_cs *cs)
{
    if (cs->thread)
    {
        wined3d_cs_emit_stop(cs);
        CloseHandle(cs->thread);
        if (cs->event && !CloseHandle(cs->event))
            ERR("Closing event failed.\n");
    }

    wined3d_state_destroy(cs->c.state);
    state_cleanup(&cs->state);
    free(cs->data);
    free(cs);
}

static void wined3d_cs_packet_decref_objects(const struct wined3d_cs_packet *packet)
{
    enum wined3d_cs_op opcode = *(const enum wined3d_cs_op *)packet->data;
    unsigned int i;

    switch (opcode)
    {
        case WINED3D_CS_OP_SET_SAMPLERS:
        {
            struct wined3d_cs_set_samplers *op = (struct wined3d_cs_set_samplers *)packet->data;

            for (i = 0; i < op->count; ++i)
            {
                if (op->samplers[i])
                    wined3d_sampler_decref(op->samplers[i]);
            }
            break;
        }

        case WINED3D_CS_OP_SET_SHADER:
        {
            struct wined3d_cs_set_shader *op = (struct wined3d_cs_set_shader *)packet->data;

            if (op->shader)
                wined3d_shader_decref(op->shader);
            break;
        }

        case WINED3D_CS_OP_SET_DEPTH_STENCIL_STATE:
        {
            struct wined3d_cs_set_depth_stencil_state *op;

            op = (struct wined3d_cs_set_depth_stencil_state *)packet->data;
            if (op->state)
                wined3d_depth_stencil_state_decref(op->state);
            break;
        }

        case WINED3D_CS_OP_SET_RASTERIZER_STATE:
        {
            struct wined3d_cs_set_rasterizer_state *op;

            op = (struct wined3d_cs_set_rasterizer_state *)packet->data;
            if (op->state)
                wined3d_rasterizer_state_decref(op->state);
            break;
        }

        case WINED3D_CS_OP_SET_BLEND_STATE:
        {
            struct wined3d_cs_set_blend_state *op;

            op = (struct wined3d_cs_set_blend_state *)packet->data;
            if (op->state)
                wined3d_blend_state_decref(op->state);
            break;
        }

        case WINED3D_CS_OP_SET_RENDERTARGET_VIEWS:
        {
            struct wined3d_cs_set_rendertarget_views *op;

            op = (struct wined3d_cs_set_rendertarget_views *)packet->data;
            for (i = 0; i < op->count; ++i)
            {
                if (op->views[i])
                    wined3d_rendertarget_view_decref(op->views[i]);
            }
            break;
        }

        case WINED3D_CS_OP_SET_SHADER_RESOURCE_VIEWS:
        {
            struct wined3d_cs_set_shader_resource_views *op;

            op = (struct wined3d_cs_set_shader_resource_views *)packet->data;
            for (i = 0; i < op->count; ++i)
            {
                if (op->views[i])
                    wined3d_shader_resource_view_decref(op->views[i]);
            }
            break;
        }

        case WINED3D_CS_OP_SET_UNORDERED_ACCESS_VIEWS:
        {
            struct wined3d_cs_set_unordered_access_views *op;

            op = (struct wined3d_cs_set_unordered_access_views *)packet->data;
            for (i = 0; i < op->count; ++i)
            {
                if (op->uavs[i].view)
                    wined3d_unordered_access_view_decref(op->uavs[i].view);
            }
            break;
        }

        case WINED3D_CS_OP_SET_DEPTH_STENCIL_VIEW:
        {
            struct wined3d_cs_set_depth_stencil_view *op;

            op = (struct wined3d_cs_set_depth_stencil_view *)packet->data;
            if (op->view)
                wined3d_rendertarget_view_decref(op->view);
            break;
        }

        case WINED3D_CS_OP_SET_CONSTANT_BUFFERS:
        {
            struct wined3d_cs_set_constant_buffers *op;

            op = (struct wined3d_cs_set_constant_buffers *)packet->data;
            for (i = 0; i < op->count; ++i)
            {
                if (op->buffers[i].buffer)
                    wined3d_buffer_decref(op->buffers[i].buffer);
            }
            break;
        }

        case WINED3D_CS_OP_CLEAR_UNORDERED_ACCESS_VIEW:
        {
            struct wined3d_cs_clear_unordered_access_view *op;

            op = (struct wined3d_cs_clear_unordered_access_view *)packet->data;
            wined3d_unordered_access_view_decref(op->view);
            break;
        }

        case WINED3D_CS_OP_CLEAR:
        {
            struct wined3d_cs_clear *op = (struct wined3d_cs_clear *)packet->data;

            for (i = 0; i < op->rt_count; ++i)
            {
                if (op->fb.render_targets[i])
                    wined3d_rendertarget_view_decref(op->fb.render_targets[i]);
            }
            if (op->fb.depth_stencil)
                wined3d_rendertarget_view_decref(op->fb.depth_stencil);
            break;
        }

        case WINED3D_CS_OP_CLEAR_SYSMEM_TEXTURE:
        {
            struct wined3d_cs_clear_sysmem_texture *op = (struct wined3d_cs_clear_sysmem_texture *)packet->data;

            wined3d_texture_decref(op->texture);
            break;
        }

        case WINED3D_CS_OP_DISPATCH:
        {
            struct wined3d_cs_dispatch *op = (struct wined3d_cs_dispatch *)packet->data;

            if (op->parameters.indirect)
                wined3d_buffer_decref(op->parameters.u.indirect.buffer);
            break;
        }

        case WINED3D_CS_OP_DRAW:
        {
            struct wined3d_cs_draw *op = (struct wined3d_cs_draw *)packet->data;

            if (op->parameters.indirect)
                wined3d_buffer_decref(op->parameters.u.indirect.buffer);
            break;
        }

        case WINED3D_CS_OP_SET_INDEX_BUFFER:
        {
            struct wined3d_cs_set_index_buffer *op;

            op = (struct wined3d_cs_set_index_buffer *)packet->data;
            if (op->buffer)
                wined3d_buffer_decref(op->buffer);
            break;
        }

        case WINED3D_CS_OP_SET_STREAM_OUTPUTS:
        {
            struct wined3d_cs_set_stream_outputs *op;

            op = (struct wined3d_cs_set_stream_outputs *)packet->data;
            for (i = 0; i < ARRAY_SIZE(op->outputs); ++i)
            {
                if (op->outputs[i].buffer)
                    wined3d_buffer_decref(op->outputs[i].buffer);
            }
            break;
        }

        case WINED3D_CS_OP_SET_STREAM_SOURCES:
        {
            struct wined3d_cs_set_stream_sources *op;

            op = (struct wined3d_cs_set_stream_sources *)packet->data;
            for (i = 0; i < op->count; ++i)
            {
                if (op->streams[i].buffer)
                    wined3d_buffer_decref(op->streams[i].buffer);
            }
            break;
        }

        case WINED3D_CS_OP_UPDATE_SUB_RESOURCE:
        {
            struct wined3d_cs_update_sub_resource *op;

            op = (struct wined3d_cs_update_sub_resource *)packet->data;
            wined3d_resource_decref(op->resource);
            break;
        }

        case WINED3D_CS_OP_BLT_SUB_RESOURCE:
        {
            struct wined3d_cs_blt_sub_resource *op;

            op = (struct wined3d_cs_blt_sub_resource *)packet->data;
            if (op->src_resource)
                wined3d_resource_decref(op->src_resource);
            wined3d_resource_decref(op->dst_resource);
            break;
        }

        case WINED3D_CS_OP_COPY_UAV_COUNTER:
        {
            struct wined3d_cs_copy_uav_counter *op;

            op = (struct wined3d_cs_copy_uav_counter *)packet->data;
            wined3d_buffer_decref(op->buffer);
            wined3d_unordered_access_view_decref(op->view);
            break;
        }

        case WINED3D_CS_OP_SET_UAV_COUNTER:
        {
            struct wined3d_cs_set_uav_counter *op;

            op = (struct wined3d_cs_set_uav_counter *)packet->data;
            wined3d_unordered_access_view_decref(op->view);
            break;
        }

        case WINED3D_CS_OP_GENERATE_MIPMAPS:
        {
            struct wined3d_cs_generate_mipmaps *op;

            op = (struct wined3d_cs_generate_mipmaps *)packet->data;
            wined3d_shader_resource_view_decref(op->view);
            break;
        }

        default:
            break;
    }
}

static void wined3d_cs_packet_incref_objects(struct wined3d_cs_packet *packet)
{
    enum wined3d_cs_op opcode = *(const enum wined3d_cs_op *)packet->data;
    unsigned int i;

    switch (opcode)
    {
        case WINED3D_CS_OP_SET_SAMPLERS:
        {
            struct wined3d_cs_set_samplers *op = (struct wined3d_cs_set_samplers *)packet->data;

            for (i = 0; i < op->count; ++i)
            {
                if (op->samplers[i])
                    wined3d_sampler_incref(op->samplers[i]);
            }
            break;
        }

        case WINED3D_CS_OP_SET_SHADER:
        {
            struct wined3d_cs_set_shader *op = (struct wined3d_cs_set_shader *)packet->data;

            if (op->shader)
                wined3d_shader_incref(op->shader);
            break;
        }

        case WINED3D_CS_OP_SET_DEPTH_STENCIL_STATE:
        {
            struct wined3d_cs_set_depth_stencil_state *op;

            op = (struct wined3d_cs_set_depth_stencil_state *)packet->data;
            if (op->state)
                wined3d_depth_stencil_state_incref(op->state);
            break;
        }

        case WINED3D_CS_OP_SET_RASTERIZER_STATE:
        {
            struct wined3d_cs_set_rasterizer_state *op;

            op = (struct wined3d_cs_set_rasterizer_state *)packet->data;
            if (op->state)
                wined3d_rasterizer_state_incref(op->state);
            break;
        }

        case WINED3D_CS_OP_SET_BLEND_STATE:
        {
            struct wined3d_cs_set_blend_state *op;

            op = (struct wined3d_cs_set_blend_state *)packet->data;
            if (op->state)
                wined3d_blend_state_incref(op->state);
            break;
        }

        case WINED3D_CS_OP_SET_RENDERTARGET_VIEWS:
        {
            struct wined3d_cs_set_rendertarget_views *op;

            op = (struct wined3d_cs_set_rendertarget_views *)packet->data;
            for (i = 0; i < op->count; ++i)
            {
                if (op->views[i])
                    wined3d_rendertarget_view_incref(op->views[i]);
            }
            break;
        }

        case WINED3D_CS_OP_SET_SHADER_RESOURCE_VIEWS:
        {
            struct wined3d_cs_set_shader_resource_views *op;

            op = (struct wined3d_cs_set_shader_resource_views *)packet->data;
            for (i = 0; i < op->count; ++i)
            {
                if (op->views[i])
                    wined3d_shader_resource_view_incref(op->views[i]);
            }
            break;
        }

        case WINED3D_CS_OP_SET_UNORDERED_ACCESS_VIEWS:
        {
            struct wined3d_cs_set_unordered_access_views *op;

            op = (struct wined3d_cs_set_unordered_access_views *)packet->data;
            for (i = 0; i < op->count; ++i)
            {
                if (op->uavs[i].view)
                    wined3d_unordered_access_view_incref(op->uavs[i].view);
            }
            break;
        }

        case WINED3D_CS_OP_SET_DEPTH_STENCIL_VIEW:
        {
            struct wined3d_cs_set_depth_stencil_view *op;

            op = (struct wined3d_cs_set_depth_stencil_view *)packet->data;
            if (op->view)
                wined3d_rendertarget_view_incref(op->view);
            break;
        }

        case WINED3D_CS_OP_SET_CONSTANT_BUFFERS:
        {
            struct wined3d_cs_set_constant_buffers *op;

            op = (struct wined3d_cs_set_constant_buffers *)packet->data;
            for (i = 0; i < op->count; ++i)
            {
                if (op->buffers[i].buffer)
                    wined3d_buffer_incref(op->buffers[i].buffer);
            }
            break;
        }

        case WINED3D_CS_OP_CLEAR_UNORDERED_ACCESS_VIEW:
        {
            struct wined3d_cs_clear_unordered_access_view *op;

            op = (struct wined3d_cs_clear_unordered_access_view *)packet->data;
            wined3d_unordered_access_view_incref(op->view);
            break;
        }

        case WINED3D_CS_OP_CLEAR:
        {
            struct wined3d_cs_clear *op = (struct wined3d_cs_clear *)packet->data;

            for (i = 0; i < op->rt_count; ++i)
            {
                if (op->fb.render_targets[i])
                    wined3d_rendertarget_view_incref(op->fb.render_targets[i]);
            }
            if (op->fb.depth_stencil)
                wined3d_rendertarget_view_incref(op->fb.depth_stencil);
            break;
        }

        case WINED3D_CS_OP_CLEAR_SYSMEM_TEXTURE:
        {
            struct wined3d_cs_clear_sysmem_texture *op = (struct wined3d_cs_clear_sysmem_texture *)packet->data;

            wined3d_texture_incref(op->texture);
            break;
        }

        case WINED3D_CS_OP_DISPATCH:
        {
            struct wined3d_cs_dispatch *op = (struct wined3d_cs_dispatch *)packet->data;

            if (op->parameters.indirect)
                wined3d_buffer_incref(op->parameters.u.indirect.buffer);
            break;
        }

        case WINED3D_CS_OP_DRAW:
        {
            struct wined3d_cs_draw *op = (struct wined3d_cs_draw *)packet->data;

            if (op->parameters.indirect)
                wined3d_buffer_incref(op->parameters.u.indirect.buffer);
            break;
        }

        case WINED3D_CS_OP_SET_INDEX_BUFFER:
        {
            struct wined3d_cs_set_index_buffer *op;

            op = (struct wined3d_cs_set_index_buffer *)packet->data;
            if (op->buffer)
                wined3d_buffer_incref(op->buffer);
            break;
        }

        case WINED3D_CS_OP_SET_STREAM_OUTPUTS:
        {
            struct wined3d_cs_set_stream_outputs *op;

            op = (struct wined3d_cs_set_stream_outputs *)packet->data;
            for (i = 0; i < ARRAY_SIZE(op->outputs); ++i)
            {
                if (op->outputs[i].buffer)
                    wined3d_buffer_incref(op->outputs[i].buffer);
            }
            break;
        }

        case WINED3D_CS_OP_SET_STREAM_SOURCES:
        {
            struct wined3d_cs_set_stream_sources *op;

            op  = (struct wined3d_cs_set_stream_sources *)packet->data;
            for (i = 0; i < op->count; ++i)
            {
                if (op->streams[i].buffer)
                    wined3d_buffer_incref(op->streams[i].buffer);
            }
            break;
        }

        case WINED3D_CS_OP_UPDATE_SUB_RESOURCE:
        {
            struct wined3d_cs_update_sub_resource *op;

            op = (struct wined3d_cs_update_sub_resource *)packet->data;
            wined3d_resource_incref(op->resource);
            break;
        }

        case WINED3D_CS_OP_BLT_SUB_RESOURCE:
        {
            struct wined3d_cs_blt_sub_resource *op;

            op = (struct wined3d_cs_blt_sub_resource *)packet->data;
            if (op->src_resource)
                wined3d_resource_incref(op->src_resource);
            wined3d_resource_incref(op->dst_resource);
            break;
        }

        case WINED3D_CS_OP_COPY_UAV_COUNTER:
        {
            struct wined3d_cs_copy_uav_counter *op;

            op = (struct wined3d_cs_copy_uav_counter *)packet->data;
            wined3d_buffer_incref(op->buffer);
            wined3d_unordered_access_view_incref(op->view);
            break;
        }

        case WINED3D_CS_OP_SET_UAV_COUNTER:
        {
            struct wined3d_cs_set_uav_counter *op;

            op = (struct wined3d_cs_set_uav_counter *)packet->data;
            wined3d_unordered_access_view_incref(op->view);
            break;
        }

        case WINED3D_CS_OP_GENERATE_MIPMAPS:
        {
            struct wined3d_cs_generate_mipmaps *op;

            op = (struct wined3d_cs_generate_mipmaps *)packet->data;
            wined3d_shader_resource_view_incref(op->view);
            break;
        }

        default:
            break;
    }
}

struct wined3d_deferred_context
{
    struct wined3d_device_context c;

    SIZE_T data_size, data_capacity;
    void *data;

    SIZE_T resource_count, resources_capacity;
    struct wined3d_resource **resources;

    SIZE_T upload_count, uploads_capacity;
    struct wined3d_deferred_upload *uploads;

    HANDLE upload_heap;
    LONG *upload_heap_refcount;

    /* List of command lists queued for execution on this context. A command
     * list can be the only thing holding a pointer to another command list, so
     * we need to hold a reference here and in wined3d_command_list as well. */
    SIZE_T command_list_count, command_lists_capacity;
    struct wined3d_command_list **command_lists;

    SIZE_T query_count, queries_capacity;
    struct wined3d_deferred_query_issue *queries;
};

static struct wined3d_deferred_context *wined3d_deferred_context_from_context(struct wined3d_device_context *context)
{
    return CONTAINING_RECORD(context, struct wined3d_deferred_context, c);
}

static void *wined3d_deferred_context_require_space(struct wined3d_device_context *context,
        size_t size, enum wined3d_cs_queue_id queue_id)
{
    struct wined3d_deferred_context *deferred = wined3d_deferred_context_from_context(context);
    struct wined3d_cs_packet *packet;
    size_t header_size, packet_size;

    if (queue_id != WINED3D_CS_QUEUE_DEFAULT)
        return NULL;

    header_size = offsetof(struct wined3d_cs_packet, data[0]);
    packet_size = offsetof(struct wined3d_cs_packet, data[size]);
    packet_size = (packet_size + header_size - 1) & ~(header_size - 1);

    if (!wined3d_array_reserve(&deferred->data, &deferred->data_capacity, deferred->data_size + packet_size, 1))
        return NULL;

    packet = (struct wined3d_cs_packet *)((BYTE *)deferred->data + deferred->data_size);
    TRACE("size was %Iu, adding %Iu\n", (size_t)deferred->data_size, packet_size);
    packet->size = packet_size - header_size;
    return &packet->data;
}

static void wined3d_deferred_context_submit(struct wined3d_device_context *context, enum wined3d_cs_queue_id queue_id)
{
    struct wined3d_deferred_context *deferred = wined3d_deferred_context_from_context(context);
    struct wined3d_cs_packet *packet;

    assert(queue_id == WINED3D_CS_QUEUE_DEFAULT);
    packet = wined3d_next_cs_packet(deferred->data, &deferred->data_size, ~(SIZE_T)0);
    wined3d_cs_packet_incref_objects(packet);
}

static void wined3d_deferred_context_finish(struct wined3d_device_context *context, enum wined3d_cs_queue_id queue_id)
{
    /* This should not happen; we cannot meaningfully finish a deferred context. */
    ERR("Ignoring finish() on a deferred context.\n");
}

static struct wined3d_deferred_upload *deferred_context_get_upload(struct wined3d_deferred_context *deferred,
        struct wined3d_resource *resource, unsigned int sub_resource_idx)
{
    SIZE_T i = deferred->upload_count;

    while (i--)
    {
        struct wined3d_deferred_upload *upload = &deferred->uploads[i];

        if (upload->resource == resource && upload->sub_resource_idx == sub_resource_idx)
            return upload;
    }

    return NULL;
}

static bool wined3d_deferred_context_map_upload_bo(struct wined3d_device_context *context,
        struct wined3d_resource *resource, unsigned int sub_resource_idx,
        struct wined3d_map_desc *map_desc, const struct wined3d_box *box, uint32_t flags)
{
    struct wined3d_deferred_context *deferred = wined3d_deferred_context_from_context(context);
    const struct wined3d_format *format = resource->format;
    struct wined3d_device *device = context->device;
    struct wined3d_deferred_upload *upload;
    struct wined3d_bo_address addr;
    uint8_t *sysmem;
    size_t size;

    get_map_pitch(format, box, map_desc, &size);

    if (!(flags & WINED3D_MAP_WRITE))
    {
        WARN("Flags %#x are not valid on a deferred context.\n", flags);
        return false;
    }

    if (flags & ~(WINED3D_MAP_WRITE | WINED3D_MAP_DISCARD | WINED3D_MAP_NOOVERWRITE))
    {
        FIXME("Unhandled flags %#x.\n", flags);
        return false;
    }

    if (flags & WINED3D_MAP_NOOVERWRITE)
    {
        if (!(upload = deferred_context_get_upload(deferred, resource, sub_resource_idx)))
            return false;

        upload->upload_flags = 0;
        map_desc->data = upload->map_ptr;
        return true;
    }

    if (!wined3d_array_reserve((void **)&deferred->uploads, &deferred->uploads_capacity,
            deferred->upload_count + 1, sizeof(*deferred->uploads)))
        return false;

    upload = &deferred->uploads[deferred->upload_count++];

    if ((flags & WINED3D_MAP_DISCARD)
            && device->adapter->adapter_ops->adapter_alloc_bo(device, resource, sub_resource_idx, &addr))
    {
        upload->bo = addr.buffer_object;
        upload->sysmem = NULL;

        TRACE("Allocated BO %s.\n", debug_bo_address(&addr));

        wined3d_device_bo_map_lock(device);
        upload->map_ptr = addr.buffer_object->map_ptr;
        wined3d_device_bo_map_unlock(device);
        upload->map_ptr += addr.buffer_object->memory_offset;
        assert(upload->map_ptr);
    }
    else
    {
        if (!deferred->upload_heap)
        {
            if (!(deferred->upload_heap = HeapCreate(0, 0, 0)))
            {
                ERR("Failed to create upload heap.\n");
                return false;
            }

            if (!(deferred->upload_heap_refcount = malloc(sizeof(*deferred->upload_heap_refcount))))
            {
                HeapDestroy(deferred->upload_heap);
                deferred->upload_heap = 0;
                return false;
            }

            *deferred->upload_heap_refcount = 1;
        }

        if (!(sysmem = HeapAlloc(deferred->upload_heap, 0, size + RESOURCE_ALIGNMENT - 1)))
            return false;

        upload->bo = NULL;
        upload->sysmem = sysmem;
        upload->map_ptr = (void *)align((size_t)upload->sysmem, RESOURCE_ALIGNMENT);
    }

    upload->upload_flags = UPLOAD_BO_UPLOAD_ON_UNMAP;
    upload->resource = resource;
    wined3d_resource_incref(resource);
    upload->sub_resource_idx = sub_resource_idx;
    upload->box = *box;

    map_desc->data = upload->map_ptr;
    return true;
}

static bool wined3d_deferred_context_unmap_upload_bo(struct wined3d_device_context *context,
        struct wined3d_resource *resource, unsigned int sub_resource_idx, struct wined3d_box *box, struct upload_bo *bo)
{
    struct wined3d_deferred_context *deferred = wined3d_deferred_context_from_context(context);
    struct wined3d_deferred_upload *upload;

    if ((upload = deferred_context_get_upload(deferred, resource, sub_resource_idx)))
    {
        *box = upload->box;
        if ((bo->addr.buffer_object = upload->bo))
            bo->addr.addr = NULL;
        else
            bo->addr.addr = upload->map_ptr;
        bo->flags = upload->upload_flags;
        upload->upload_flags = 0;
        return true;
    }

    return false;
}

static void wined3d_deferred_context_issue_query(struct wined3d_device_context *context,
        struct wined3d_query *query, unsigned int flags)
{
    struct wined3d_deferred_context *deferred = wined3d_deferred_context_from_context(context);
    struct wined3d_cs_query_issue *op;

    op = wined3d_device_context_require_space(context, sizeof(*op), WINED3D_CS_QUEUE_DEFAULT);
    op->opcode = WINED3D_CS_OP_QUERY_ISSUE;
    op->query = query;
    op->flags = flags;

    wined3d_device_context_submit(context, WINED3D_CS_QUEUE_DEFAULT);

    if (!wined3d_array_reserve((void **)&deferred->queries, &deferred->queries_capacity,
            deferred->query_count + 1, sizeof(*deferred->queries)))
    {
        ERR("Failed to reserve memory.\n");
        return;
    }

    deferred->queries[deferred->query_count].flags = flags;
    wined3d_query_incref(deferred->queries[deferred->query_count++].query = query);
}

static void wined3d_deferred_context_flush(struct wined3d_device_context *context)
{
    FIXME("context %p, stub!\n", context);
}

static void wined3d_deferred_context_reference_resource(struct wined3d_device_context *context,
        struct wined3d_resource *resource)
{
    struct wined3d_deferred_context *deferred = wined3d_deferred_context_from_context(context);

    if (!wined3d_array_reserve((void **)&deferred->resources, &deferred->resources_capacity,
            deferred->resource_count + 1, sizeof(*deferred->resources)))
        return;

    deferred->resources[deferred->resource_count++] = resource;
    wined3d_resource_incref(resource);
}

static void wined3d_deferred_context_reference_command_list(struct wined3d_device_context *context,
        struct wined3d_command_list *list)
{
    struct wined3d_deferred_context *deferred = wined3d_deferred_context_from_context(context);

    /* Grab a reference to the command list. Note that this implicitly prevents
     * any dependent command lists or resources from being freed as well. */
    if (!wined3d_array_reserve((void **)&deferred->command_lists, &deferred->command_lists_capacity,
            deferred->command_list_count + 1, sizeof(*deferred->command_lists)))
        return;

    wined3d_command_list_incref(deferred->command_lists[deferred->command_list_count++] = list);
}

static const struct wined3d_device_context_ops wined3d_deferred_context_ops =
{
    wined3d_deferred_context_require_space,
    wined3d_deferred_context_submit,
    wined3d_deferred_context_finish,
    wined3d_deferred_context_map_upload_bo,
    wined3d_deferred_context_unmap_upload_bo,
    wined3d_deferred_context_issue_query,
    wined3d_deferred_context_flush,
    wined3d_deferred_context_reference_resource,
    wined3d_deferred_context_reference_command_list,
};

HRESULT CDECL wined3d_deferred_context_create(struct wined3d_device *device, struct wined3d_device_context **context)
{
    struct wined3d_deferred_context *object;
    HRESULT hr;

    TRACE("device %p, context %p.\n", device, context);

    if (!(object = calloc(1, sizeof(*object))))
        return E_OUTOFMEMORY;

    if (FAILED(hr = wined3d_state_create(device, &device->cs->c.state->feature_level, 1, &object->c.state)))
    {
        free(object);
        return hr;
    }

    object->c.ops = &wined3d_deferred_context_ops;
    object->c.device = device;

    /* Make sure the first command list gets the state reset when executed.
     * Resets for subsequent command lists are encoded in wined3d_deferred_context_record_command_list(). */
    wined3d_device_context_emit_reset_state(&object->c, true);

    TRACE("Created deferred context %p.\n", object);
    *context = &object->c;

    return S_OK;
}

void CDECL wined3d_deferred_context_destroy(struct wined3d_device_context *context)
{
    struct wined3d_deferred_context *deferred = wined3d_deferred_context_from_context(context);
    const struct wined3d_cs_packet *packet;
    SIZE_T i, offset = 0;

    TRACE("context %p.\n", context);

    for (i = 0; i < deferred->resource_count; ++i)
        wined3d_resource_decref(deferred->resources[i]);
    free(deferred->resources);

    for (i = 0; i < deferred->upload_count; ++i)
    {
        wined3d_resource_decref(deferred->uploads[i].resource);
        HeapFree(deferred->upload_heap, 0, deferred->uploads[i].resource);
    }

    if (deferred->upload_heap)
    {
        if (!InterlockedDecrement(deferred->upload_heap_refcount))
        {
            HeapDestroy(deferred->upload_heap);
            free(deferred->upload_heap_refcount);
        }
    }

    free(deferred->uploads);

    for (i = 0; i < deferred->command_list_count; ++i)
        wined3d_command_list_decref(deferred->command_lists[i]);
    free(deferred->command_lists);

    for (i = 0; i < deferred->query_count; ++i)
        wined3d_query_decref(deferred->queries[i].query);
    free(deferred->queries);

    while (offset < deferred->data_size)
    {
        packet = wined3d_next_cs_packet(deferred->data, &offset, ~(SIZE_T)0);
        wined3d_cs_packet_decref_objects(packet);
    }

    wined3d_state_destroy(deferred->c.state);
    free(deferred->data);
    free(deferred);
}

HRESULT CDECL wined3d_deferred_context_record_command_list(struct wined3d_device_context *context,
        bool restore, struct wined3d_command_list **list)
{
    struct wined3d_deferred_context *deferred = wined3d_deferred_context_from_context(context);
    struct wined3d_command_list *object;
    void *memory;

    TRACE("context %p, list %p.\n", context, list);

    wined3d_device_context_lock(context);
    memory = malloc(sizeof(*object) + deferred->resource_count * sizeof(*object->resources)
            + deferred->upload_count * sizeof(*object->uploads)
            + deferred->command_list_count * sizeof(*object->command_lists)
            + deferred->query_count * sizeof(*object->queries)
            + deferred->data_size);

    if (!memory)
    {
        wined3d_device_context_unlock(context);
        return E_OUTOFMEMORY;
    }

    object = memory;
    memory = &object[1];
    memset(object, 0, sizeof(*object));
    object->refcount = 1;
    object->device = deferred->c.device;

    object->resources = memory;
    memory = &object->resources[deferred->resource_count];
    object->resource_count = deferred->resource_count;
    memcpy(object->resources, deferred->resources, deferred->resource_count * sizeof(*object->resources));
    /* Transfer our references to the resources to the command list. */

    object->uploads = memory;
    memory = &object->uploads[deferred->upload_count];
    object->upload_count = deferred->upload_count;
    memcpy(object->uploads, deferred->uploads, deferred->upload_count * sizeof(*object->uploads));
    /* Transfer our references to the resources to the command list. */

    object->command_lists = memory;
    memory = &object->command_lists[deferred->command_list_count];
    object->command_list_count = deferred->command_list_count;
    memcpy(object->command_lists, deferred->command_lists,
            deferred->command_list_count * sizeof(*object->command_lists));
    /* Transfer our references to the command lists to the command list. */

    object->queries = memory;
    memory = &object->queries[deferred->query_count];
    object->query_count = deferred->query_count;
    memcpy(object->queries, deferred->queries, deferred->query_count * sizeof(*object->queries));
    /* Transfer our references to the queries to the command list. */

    object->data = memory;
    object->data_size = deferred->data_size;
    memcpy(object->data, deferred->data, deferred->data_size);

    deferred->data_size = 0;
    deferred->resource_count = 0;
    deferred->upload_count = 0;
    deferred->command_list_count = 0;
    deferred->query_count = 0;

    object->upload_heap = deferred->upload_heap;
    if ((object->upload_heap_refcount = deferred->upload_heap_refcount))
        InterlockedIncrement(object->upload_heap_refcount);

    /* This is in fact recorded into a subsequent command list. */
    if (restore)
        wined3d_device_context_set_state(&deferred->c, deferred->c.state);
    else
        wined3d_device_context_reset_state(&deferred->c);

    TRACE("Created command list %p.\n", object);
    *list = object;
    wined3d_device_context_unlock(context);

    return S_OK;
}

static void wined3d_command_list_destroy_object(void *object)
{
    struct wined3d_command_list *list = object;
    struct wined3d_context *context;
    unsigned int i;

    TRACE("list %p.\n", list);

    context = context_acquire(list->device, NULL, 0);

    for (i = 0; i < list->upload_count; ++i)
    {
        struct wined3d_bo *bo;

        if ((bo = list->uploads[i].bo))
        {
            if (!--bo->refcount)
            {
                wined3d_context_destroy_bo(context, bo);
                free(bo);
            }
        }
        else
        {
            HeapFree(list->upload_heap, 0, list->uploads[i].sysmem);
        }
    }

    context_release(context);

    if (list->upload_heap)
    {
        if (!InterlockedDecrement(list->upload_heap_refcount))
        {
            HeapDestroy(list->upload_heap);
            free(list->upload_heap_refcount);
        }
    }

    free(list);
}

ULONG CDECL wined3d_command_list_incref(struct wined3d_command_list *list)
{
    unsigned int refcount = InterlockedIncrement(&list->refcount);

    TRACE("%p increasing refcount to %u.\n", list, refcount);

    return refcount;
}

ULONG CDECL wined3d_command_list_decref(struct wined3d_command_list *list)
{
    unsigned int refcount = InterlockedDecrement(&list->refcount);
    struct wined3d_device *device = list->device;
    const struct wined3d_cs_packet *packet;
    SIZE_T i, offset;

    TRACE("%p decreasing refcount to %u.\n", list, refcount);

    if (!refcount)
    {
        for (i = 0; i < list->command_list_count; ++i)
            wined3d_command_list_decref(list->command_lists[i]);
        for (i = 0; i < list->resource_count; ++i)
            wined3d_resource_decref(list->resources[i]);
        for (i = 0; i < list->upload_count; ++i)
            wined3d_resource_decref(list->uploads[i].resource);
        for (i = 0; i < list->query_count; ++i)
            wined3d_query_decref(list->queries[i].query);

        offset = 0;
        while (offset < list->data_size)
        {
            packet = wined3d_next_cs_packet(list->data, &offset, ~(SIZE_T)0);
            wined3d_cs_packet_decref_objects(packet);
        }

        wined3d_mutex_lock();
        wined3d_cs_destroy_object(device->cs, wined3d_command_list_destroy_object, list);
        wined3d_mutex_unlock();
    }

    return refcount;
}
