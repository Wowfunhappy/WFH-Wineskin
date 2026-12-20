/* The module's own Vulkan implementation: command buffers.
 * Licensed under the GNU LGPL version 2.1 or (at your option) any later version.
 *
 * A command is recorded as a struct gl_vk_cmd followed by its own structure, with handles resolved to objects, and
 * carried out on the wined3d context when its buffer is submitted. */
#include <stdarg.h>
#include <stdlib.h>
#include "vulkan_loader.h"

WINE_DEFAULT_DEBUG_CHANNEL(vulkan);
WINE_DECLARE_DEBUG_CHANNEL(vulkan_perf);

enum gl_vk_cmd_op
{
    GL_VK_CMD_CLEAR_COLOR_IMAGE,
    GL_VK_CMD_CLEAR_DEPTH_STENCIL_IMAGE,
    GL_VK_CMD_COPY_BUFFER,
    GL_VK_CMD_COPY_BUFFER_TO_IMAGE,
    GL_VK_CMD_COPY_IMAGE_TO_BUFFER,
    GL_VK_CMD_COPY_IMAGE,
    GL_VK_CMD_BLIT_IMAGE,
    GL_VK_CMD_FILL_BUFFER,
    GL_VK_CMD_UPDATE_BUFFER,
    GL_VK_CMD_BEGIN_RENDER_PASS,
    GL_VK_CMD_NEXT_SUBPASS,
    GL_VK_CMD_END_RENDER_PASS,
    GL_VK_CMD_BIND_PIPELINE,
    GL_VK_CMD_BIND_DESCRIPTOR_SETS,
    GL_VK_CMD_BIND_VERTEX_BUFFERS,
    GL_VK_CMD_BIND_INDEX_BUFFER,
    GL_VK_CMD_SET_VIEWPORT,
    GL_VK_CMD_SET_SCISSOR,
    GL_VK_CMD_SET_STENCIL_REFERENCE,
    GL_VK_CMD_SET_STENCIL_COMPARE_MASK,
    GL_VK_CMD_SET_STENCIL_WRITE_MASK,
    GL_VK_CMD_SET_BLEND_CONSTANTS,
    GL_VK_CMD_PUSH_CONSTANTS,
    GL_VK_CMD_DRAW,
    GL_VK_CMD_DRAW_INDEXED,
    GL_VK_CMD_RESET_QUERY_POOL,
    GL_VK_CMD_WRITE_TIMESTAMP,
    GL_VK_CMD_COPY_QUERY_POOL_RESULTS,
    GL_VK_CMD_SET_DEPTH_BOUNDS,
    GL_VK_CMD_DISPATCH,
    GL_VK_CMD_DISPATCH_INDIRECT,
    GL_VK_CMD_DRAW_INDIRECT,
    GL_VK_CMD_DRAW_INDEXED_INDIRECT,
    GL_VK_CMD_SET_DEPTH_BIAS,
    GL_VK_CMD_CLEAR_ATTACHMENTS,
    GL_VK_CMD_RESOLVE_IMAGE,
    GL_VK_CMD_EXECUTE_COMMANDS,
    GL_VK_CMD_BEGIN_QUERY,
    GL_VK_CMD_END_QUERY,
    GL_VK_CMD_SET_EVENT,
    GL_VK_CMD_RESET_EVENT,
};

struct gl_vk_cmd
{
    uint32_t op;
    uint32_t size; /* of the header and what follows it, a multiple of 8 */
};

struct cmd_clear_color_image
{
    struct gl_vk_image *image;
    VkClearColorValue color;
    uint32_t range_count;
    VkImageSubresourceRange ranges[1];
};

struct cmd_clear_depth_stencil_image
{
    struct gl_vk_image *image;
    VkClearDepthStencilValue value;
    uint32_t range_count;
    VkImageSubresourceRange ranges[1];
};

struct cmd_copy_buffer
{
    struct gl_vk_buffer *src, *dst;
    uint32_t region_count;
    VkBufferCopy regions[1];
};

/* Both directions between a buffer and an image. */
struct cmd_copy_buffer_image
{
    struct gl_vk_buffer *buffer;
    struct gl_vk_image *image;
    uint32_t region_count;
    VkBufferImageCopy regions[1];
};

struct cmd_copy_image
{
    struct gl_vk_image *src, *dst;
    uint32_t region_count;
    VkImageCopy regions[1];
};

struct cmd_blit_image
{
    struct gl_vk_image *src, *dst;
    VkFilter filter;
    uint32_t region_count;
    VkImageBlit regions[1];
};

struct cmd_fill_buffer
{
    struct gl_vk_buffer *buffer;
    VkDeviceSize offset, size;
    uint32_t value;
};

struct cmd_update_buffer
{
    struct gl_vk_buffer *buffer;
    VkDeviceSize offset, size;
    char data[1];
};

struct cmd_begin_render_pass
{
    struct gl_vk_render_pass *pass;
    struct gl_vk_framebuffer *framebuffer;
    VkRect2D area;
    uint32_t clear_count;
    VkClearValue clear_values[1];
};

struct cmd_bind_pipeline
{
    uint32_t point;
    struct gl_vk_pipeline *pipeline;
};

struct cmd_bind_descriptor_sets
{
    uint32_t point, first, count, dynamic_count;
    UINT_PTR data[1]; /* "count" sets, then "dynamic_count" offsets */
};

struct cmd_bind_vertex_buffers
{
    uint32_t first, count;
    struct { struct gl_vk_buffer *buffer; VkDeviceSize offset; } buffers[1];
};

struct cmd_bind_index_buffer
{
    struct gl_vk_buffer *buffer;
    VkDeviceSize offset;
    VkIndexType type;
};

struct cmd_push_constants
{
    uint32_t offset, size;
    unsigned char data[1];
};

/* Viewports or scissor rectangles from "first". */
struct cmd_set_rectangles
{
    uint32_t first, count;
    union
    {
        VkViewport viewports[1];
        VkRect2D scissors[1];
    } u;
};

struct cmd_query
{
    struct gl_vk_query_pool *pool;
    uint32_t first, count;
    /* For a copy of results. */
    struct gl_vk_buffer *buffer;
    VkDeviceSize offset, stride;
    VkQueryResultFlags flags;
};

struct cmd_indirect
{
    struct gl_vk_buffer *buffer;
    VkDeviceSize offset;
    uint32_t count, stride;
};

struct cmd_clear_attachments
{
    uint32_t attachment_count, rect_count;
    VkClearAttachment attachments[9];
    VkClearRect rects[1];
};

struct cmd_resolve_image
{
    struct gl_vk_image *src, *dst;
    uint32_t region_count;
    VkImageResolve regions[1];
};

struct cmd_execute_commands
{
    uint32_t count;
    struct gl_vk_command_buffer *buffers[1];
};

struct cmd_draw
{
    uint32_t count, instance_count, first, first_instance;
    int32_t vertex_offset;
};

static void STDMETHODCALLTYPE null_object_destroyed(void *parent)
{
}

static const struct wined3d_parent_ops null_parent_ops = {null_object_destroyed};

static void *record(VkCommandBuffer handle, enum gl_vk_cmd_op op, SIZE_T size)
{
    struct gl_vk_command_buffer *buffer = (struct gl_vk_command_buffer *)handle;
    SIZE_T total = (sizeof(struct gl_vk_cmd) + size + 7) & ~(SIZE_T)7;
    struct gl_vk_cmd *cmd;

    if (buffer->size + total > buffer->capacity)
    {
        SIZE_T capacity = max(buffer->capacity * 2, max(buffer->size + total, 4096));
        char *data = realloc(buffer->data, capacity);
        if (!data)
        {
            buffer->failed = TRUE;
            return NULL;
        }
        buffer->data = data;
        buffer->capacity = capacity;
    }
    cmd = (struct gl_vk_cmd *)(buffer->data + buffer->size);
    cmd->op = op;
    cmd->size = total;
    buffer->size += total;
    return cmd + 1;
}

void gl_vk_command_buffer_reset(struct gl_vk_command_buffer *buffer)
{
    buffer->size = 0;
    buffer->failed = FALSE;
}

/* Recording. */

void WINAPI gl_vkCmdClearColorImage(VkCommandBuffer buffer, VkImage image, VkImageLayout layout, const VkClearColorValue *color,
        uint32_t range_count, const VkImageSubresourceRange *ranges)
{
    struct cmd_clear_color_image *cmd;

    if (!range_count || !(cmd = record(buffer, GL_VK_CMD_CLEAR_COLOR_IMAGE,
            offsetof(struct cmd_clear_color_image, ranges[range_count])))) return;
    cmd->image = GL_VK_OBJECT(gl_vk_image, image);
    cmd->image->used = TRUE;
    cmd->color = *color;
    cmd->range_count = range_count;
    memcpy(cmd->ranges, ranges, range_count * sizeof(*ranges));
}

void WINAPI gl_vkCmdClearDepthStencilImage(VkCommandBuffer buffer, VkImage image, VkImageLayout layout,
        const VkClearDepthStencilValue *value, uint32_t range_count, const VkImageSubresourceRange *ranges)
{
    struct cmd_clear_depth_stencil_image *cmd;

    if (!range_count || !(cmd = record(buffer, GL_VK_CMD_CLEAR_DEPTH_STENCIL_IMAGE,
            offsetof(struct cmd_clear_depth_stencil_image, ranges[range_count])))) return;
    cmd->image = GL_VK_OBJECT(gl_vk_image, image);
    cmd->image->used = TRUE;
    cmd->value = *value;
    cmd->range_count = range_count;
    memcpy(cmd->ranges, ranges, range_count * sizeof(*ranges));
}

void WINAPI gl_vkCmdCopyBuffer(VkCommandBuffer buffer, VkBuffer src, VkBuffer dst, uint32_t region_count, const VkBufferCopy *regions)
{
    struct cmd_copy_buffer *cmd;

    if (!region_count || !(cmd = record(buffer, GL_VK_CMD_COPY_BUFFER, offsetof(struct cmd_copy_buffer, regions[region_count])))) return;
    cmd->src = GL_VK_OBJECT(gl_vk_buffer, src);
    cmd->dst = GL_VK_OBJECT(gl_vk_buffer, dst);
    cmd->region_count = region_count;
    memcpy(cmd->regions, regions, region_count * sizeof(*regions));
}

static void record_buffer_image(VkCommandBuffer buffer, enum gl_vk_cmd_op op, VkBuffer vk_buffer, VkImage image,
        uint32_t region_count, const VkBufferImageCopy *regions)
{
    struct cmd_copy_buffer_image *cmd;

    if (!region_count || !(cmd = record(buffer, op, offsetof(struct cmd_copy_buffer_image, regions[region_count])))) return;
    cmd->buffer = GL_VK_OBJECT(gl_vk_buffer, vk_buffer);
    cmd->image = GL_VK_OBJECT(gl_vk_image, image);
    cmd->image->used = TRUE;
    cmd->region_count = region_count;
    memcpy(cmd->regions, regions, region_count * sizeof(*regions));
}

void WINAPI gl_vkCmdCopyBufferToImage(VkCommandBuffer buffer, VkBuffer src, VkImage dst, VkImageLayout layout,
        uint32_t region_count, const VkBufferImageCopy *regions)
{
    record_buffer_image(buffer, GL_VK_CMD_COPY_BUFFER_TO_IMAGE, src, dst, region_count, regions);
}

void WINAPI gl_vkCmdCopyImageToBuffer(VkCommandBuffer buffer, VkImage src, VkImageLayout layout, VkBuffer dst,
        uint32_t region_count, const VkBufferImageCopy *regions)
{
    record_buffer_image(buffer, GL_VK_CMD_COPY_IMAGE_TO_BUFFER, dst, src, region_count, regions);
}

void WINAPI gl_vkCmdCopyImage(VkCommandBuffer buffer, VkImage src, VkImageLayout src_layout, VkImage dst, VkImageLayout dst_layout,
        uint32_t region_count, const VkImageCopy *regions)
{
    struct cmd_copy_image *cmd;

    if (!region_count || !(cmd = record(buffer, GL_VK_CMD_COPY_IMAGE, offsetof(struct cmd_copy_image, regions[region_count])))) return;
    cmd->src = GL_VK_OBJECT(gl_vk_image, src);
    cmd->dst = GL_VK_OBJECT(gl_vk_image, dst);
    cmd->src->used = cmd->dst->used = TRUE;
    cmd->region_count = region_count;
    memcpy(cmd->regions, regions, region_count * sizeof(*regions));
}

void WINAPI gl_vkCmdBlitImage(VkCommandBuffer buffer, VkImage src, VkImageLayout src_layout, VkImage dst, VkImageLayout dst_layout,
        uint32_t region_count, const VkImageBlit *regions, VkFilter filter)
{
    struct cmd_blit_image *cmd;

    if (!region_count || !(cmd = record(buffer, GL_VK_CMD_BLIT_IMAGE, offsetof(struct cmd_blit_image, regions[region_count])))) return;
    cmd->src = GL_VK_OBJECT(gl_vk_image, src);
    cmd->dst = GL_VK_OBJECT(gl_vk_image, dst);
    cmd->src->used = cmd->dst->used = TRUE;
    cmd->filter = filter;
    cmd->region_count = region_count;
    memcpy(cmd->regions, regions, region_count * sizeof(*regions));
}

void WINAPI gl_vkCmdFillBuffer(VkCommandBuffer buffer, VkBuffer dst, VkDeviceSize offset, VkDeviceSize size, uint32_t value)
{
    struct cmd_fill_buffer *cmd;

    if (!(cmd = record(buffer, GL_VK_CMD_FILL_BUFFER, sizeof(*cmd)))) return;
    cmd->buffer = GL_VK_OBJECT(gl_vk_buffer, dst);
    cmd->offset = offset;
    cmd->size = size;
    cmd->value = value;
}

void WINAPI gl_vkCmdUpdateBuffer(VkCommandBuffer buffer, VkBuffer dst, VkDeviceSize offset, VkDeviceSize size, const void *data)
{
    struct cmd_update_buffer *cmd;

    if (!(cmd = record(buffer, GL_VK_CMD_UPDATE_BUFFER, offsetof(struct cmd_update_buffer, data[size])))) return;
    cmd->buffer = GL_VK_OBJECT(gl_vk_buffer, dst);
    cmd->offset = offset;
    cmd->size = size;
    memcpy(cmd->data, data, size);
}

void WINAPI gl_vkCmdBeginRenderPass(VkCommandBuffer buffer, const VkRenderPassBeginInfo *info, VkSubpassContents contents)
{
    struct cmd_begin_render_pass *cmd;

    if (!(cmd = record(buffer, GL_VK_CMD_BEGIN_RENDER_PASS, offsetof(struct cmd_begin_render_pass, clear_values[info->clearValueCount])))) return;
    cmd->pass = GL_VK_OBJECT(gl_vk_render_pass, info->renderPass);
    cmd->framebuffer = GL_VK_OBJECT(gl_vk_framebuffer, info->framebuffer);
    cmd->area = info->renderArea;
    cmd->clear_count = info->clearValueCount;
    if (info->clearValueCount) memcpy(cmd->clear_values, info->pClearValues, info->clearValueCount * sizeof(*cmd->clear_values));
}

void WINAPI gl_vkCmdNextSubpass(VkCommandBuffer buffer, VkSubpassContents contents)
{
    record(buffer, GL_VK_CMD_NEXT_SUBPASS, 0);
}

void WINAPI gl_vkCmdEndRenderPass(VkCommandBuffer buffer)
{
    record(buffer, GL_VK_CMD_END_RENDER_PASS, 0);
}

void WINAPI gl_vkCmdBindPipeline(VkCommandBuffer buffer, VkPipelineBindPoint point, VkPipeline pipeline)
{
    struct cmd_bind_pipeline *cmd;

    if (point > VK_PIPELINE_BIND_POINT_COMPUTE || !(cmd = record(buffer, GL_VK_CMD_BIND_PIPELINE, sizeof(*cmd)))) return;
    cmd->point = point;
    cmd->pipeline = GL_VK_OBJECT(gl_vk_pipeline, pipeline);
}

void WINAPI gl_vkCmdBindDescriptorSets(VkCommandBuffer buffer, VkPipelineBindPoint point, VkPipelineLayout layout, uint32_t first,
        uint32_t count, const VkDescriptorSet *sets, uint32_t dynamic_count, const uint32_t *dynamic_offsets)
{
    struct cmd_bind_descriptor_sets *cmd;
    uint32_t i;

    if (point > VK_PIPELINE_BIND_POINT_COMPUTE || !(cmd = record(buffer, GL_VK_CMD_BIND_DESCRIPTOR_SETS,
            offsetof(struct cmd_bind_descriptor_sets, data[count + dynamic_count])))) return;
    cmd->point = point;
    cmd->first = first;
    cmd->count = count;
    cmd->dynamic_count = dynamic_count;
    for (i = 0; i < count; ++i) cmd->data[i] = (UINT_PTR)sets[i];
    for (i = 0; i < dynamic_count; ++i) cmd->data[count + i] = dynamic_offsets[i];
}

void WINAPI gl_vkCmdBindVertexBuffers(VkCommandBuffer buffer, uint32_t first, uint32_t count, const VkBuffer *buffers, const VkDeviceSize *offsets)
{
    struct cmd_bind_vertex_buffers *cmd;
    uint32_t i;

    if (!count || !(cmd = record(buffer, GL_VK_CMD_BIND_VERTEX_BUFFERS, offsetof(struct cmd_bind_vertex_buffers, buffers[count])))) return;
    cmd->first = first;
    cmd->count = count;
    for (i = 0; i < count; ++i)
    {
        cmd->buffers[i].buffer = GL_VK_OBJECT(gl_vk_buffer, buffers[i]);
        cmd->buffers[i].offset = offsets[i];
    }
}

void WINAPI gl_vkCmdBindIndexBuffer(VkCommandBuffer buffer, VkBuffer index_buffer, VkDeviceSize offset, VkIndexType type)
{
    struct cmd_bind_index_buffer *cmd;

    if (!(cmd = record(buffer, GL_VK_CMD_BIND_INDEX_BUFFER, sizeof(*cmd)))) return;
    cmd->buffer = GL_VK_OBJECT(gl_vk_buffer, index_buffer);
    cmd->offset = offset;
    cmd->type = type;
}

void WINAPI gl_vkCmdSetViewport(VkCommandBuffer buffer, uint32_t first, uint32_t count, const VkViewport *viewports)
{
    struct cmd_set_rectangles *cmd;

    if (first >= GL_VK_MAX_VIEWPORTS || !count) return;
    count = min(count, GL_VK_MAX_VIEWPORTS - first);
    if (!(cmd = record(buffer, GL_VK_CMD_SET_VIEWPORT, offsetof(struct cmd_set_rectangles, u.viewports[count])))) return;
    cmd->first = first;
    cmd->count = count;
    memcpy(cmd->u.viewports, viewports, count * sizeof(*viewports));
}

void WINAPI gl_vkCmdSetScissor(VkCommandBuffer buffer, uint32_t first, uint32_t count, const VkRect2D *scissors)
{
    struct cmd_set_rectangles *cmd;

    if (first >= GL_VK_MAX_VIEWPORTS || !count) return;
    count = min(count, GL_VK_MAX_VIEWPORTS - first);
    if (!(cmd = record(buffer, GL_VK_CMD_SET_SCISSOR, offsetof(struct cmd_set_rectangles, u.scissors[count])))) return;
    cmd->first = first;
    cmd->count = count;
    memcpy(cmd->u.scissors, scissors, count * sizeof(*scissors));
}

void WINAPI gl_vkCmdSetStencilReference(VkCommandBuffer buffer, VkStencilFaceFlags faces, uint32_t reference)
{
    uint32_t *cmd;

    /* One value for both faces, as wined3d has: the front face's. */
    if ((faces & VK_STENCIL_FACE_FRONT_BIT) && (cmd = record(buffer, GL_VK_CMD_SET_STENCIL_REFERENCE, sizeof(*cmd)))) *cmd = reference;
}

void WINAPI gl_vkCmdSetStencilCompareMask(VkCommandBuffer buffer, VkStencilFaceFlags faces, uint32_t mask)
{
    uint32_t *cmd;

    if ((faces & VK_STENCIL_FACE_FRONT_BIT) && (cmd = record(buffer, GL_VK_CMD_SET_STENCIL_COMPARE_MASK, sizeof(*cmd)))) *cmd = mask;
}

void WINAPI gl_vkCmdSetStencilWriteMask(VkCommandBuffer buffer, VkStencilFaceFlags faces, uint32_t mask)
{
    uint32_t *cmd;

    if ((faces & VK_STENCIL_FACE_FRONT_BIT) && (cmd = record(buffer, GL_VK_CMD_SET_STENCIL_WRITE_MASK, sizeof(*cmd)))) *cmd = mask;
}

void WINAPI gl_vkCmdSetDepthBounds(VkCommandBuffer buffer, float min_bounds, float max_bounds)
{
    float *cmd;

    if (!(cmd = record(buffer, GL_VK_CMD_SET_DEPTH_BOUNDS, 2 * sizeof(float)))) return;
    cmd[0] = min_bounds;
    cmd[1] = max_bounds;
}

void WINAPI gl_vkCmdSetBlendConstants(VkCommandBuffer buffer, const float constants[4])
{
    float *cmd;

    if ((cmd = record(buffer, GL_VK_CMD_SET_BLEND_CONSTANTS, 4 * sizeof(float)))) memcpy(cmd, constants, 4 * sizeof(float));
}

void WINAPI gl_vkCmdPushConstants(VkCommandBuffer buffer, VkPipelineLayout layout, VkShaderStageFlags stages, uint32_t offset,
        uint32_t size, const void *values)
{
    struct cmd_push_constants *cmd;

    if (offset + size > sizeof(((struct gl_vk_bind_state *)0)->push_constants)
            || !(cmd = record(buffer, GL_VK_CMD_PUSH_CONSTANTS, offsetof(struct cmd_push_constants, data[size])))) return;
    cmd->offset = offset;
    cmd->size = size;
    memcpy(cmd->data, values, size);
}

void WINAPI gl_vkCmdDraw(VkCommandBuffer buffer, uint32_t vertex_count, uint32_t instance_count, uint32_t first_vertex, uint32_t first_instance)
{
    struct cmd_draw *cmd;

    if (!(cmd = record(buffer, GL_VK_CMD_DRAW, sizeof(*cmd)))) return;
    cmd->count = vertex_count;
    cmd->instance_count = instance_count;
    cmd->first = first_vertex;
    cmd->first_instance = first_instance;
    cmd->vertex_offset = 0;
}

void WINAPI gl_vkCmdDispatchIndirect(VkCommandBuffer buffer, VkBuffer arguments, VkDeviceSize offset)
{
    struct cmd_indirect *cmd;

    if (!(cmd = record(buffer, GL_VK_CMD_DISPATCH_INDIRECT, sizeof(*cmd)))) return;
    cmd->buffer = GL_VK_OBJECT(gl_vk_buffer, arguments);
    cmd->offset = offset;
}

static void record_draw_indirect(VkCommandBuffer buffer, enum gl_vk_cmd_op op, VkBuffer arguments, VkDeviceSize offset, uint32_t count,
        uint32_t stride)
{
    struct cmd_indirect *cmd;

    if (!(cmd = record(buffer, op, sizeof(*cmd)))) return;
    cmd->buffer = GL_VK_OBJECT(gl_vk_buffer, arguments);
    cmd->offset = offset;
    cmd->count = count;
    cmd->stride = stride;
}

void WINAPI gl_vkCmdDrawIndirect(VkCommandBuffer buffer, VkBuffer arguments, VkDeviceSize offset, uint32_t count, uint32_t stride)
{
    record_draw_indirect(buffer, GL_VK_CMD_DRAW_INDIRECT, arguments, offset, count, stride);
}

void WINAPI gl_vkCmdDrawIndexedIndirect(VkCommandBuffer buffer, VkBuffer arguments, VkDeviceSize offset, uint32_t count, uint32_t stride)
{
    record_draw_indirect(buffer, GL_VK_CMD_DRAW_INDEXED_INDIRECT, arguments, offset, count, stride);
}

void WINAPI gl_vkCmdSetDepthBias(VkCommandBuffer buffer, float constant, float clamp, float slope)
{
    float *cmd;

    if (!(cmd = record(buffer, GL_VK_CMD_SET_DEPTH_BIAS, 3 * sizeof(float)))) return;
    cmd[0] = constant;
    cmd[1] = clamp;
    cmd[2] = slope;
}

void WINAPI gl_vkCmdClearAttachments(VkCommandBuffer buffer, uint32_t attachment_count, const VkClearAttachment *attachments,
        uint32_t rect_count, const VkClearRect *rects)
{
    struct cmd_clear_attachments *cmd;

    if (!attachment_count || !rect_count || attachment_count > ARRAY_SIZE(cmd->attachments)
            || !(cmd = record(buffer, GL_VK_CMD_CLEAR_ATTACHMENTS, offsetof(struct cmd_clear_attachments, rects[rect_count])))) return;
    cmd->attachment_count = attachment_count;
    cmd->rect_count = rect_count;
    memcpy(cmd->attachments, attachments, attachment_count * sizeof(*attachments));
    memcpy(cmd->rects, rects, rect_count * sizeof(*rects));
}

void WINAPI gl_vkCmdResolveImage(VkCommandBuffer buffer, VkImage src, VkImageLayout src_layout, VkImage dst, VkImageLayout dst_layout,
        uint32_t region_count, const VkImageResolve *regions)
{
    struct cmd_resolve_image *cmd;

    if (!region_count || !(cmd = record(buffer, GL_VK_CMD_RESOLVE_IMAGE, offsetof(struct cmd_resolve_image, regions[region_count])))) return;
    cmd->src = GL_VK_OBJECT(gl_vk_image, src);
    cmd->dst = GL_VK_OBJECT(gl_vk_image, dst);
    cmd->src->used = cmd->dst->used = TRUE;
    cmd->region_count = region_count;
    memcpy(cmd->regions, regions, region_count * sizeof(*regions));
}

void WINAPI gl_vkCmdExecuteCommands(VkCommandBuffer buffer, uint32_t count, const VkCommandBuffer *buffers)
{
    struct cmd_execute_commands *cmd;
    uint32_t i;

    if (!count || !(cmd = record(buffer, GL_VK_CMD_EXECUTE_COMMANDS, offsetof(struct cmd_execute_commands, buffers[count])))) return;
    cmd->count = count;
    for (i = 0; i < count; ++i) cmd->buffers[i] = (struct gl_vk_command_buffer *)buffers[i];
}

static void record_query(VkCommandBuffer buffer, enum gl_vk_cmd_op op, VkQueryPool pool, uint32_t query)
{
    struct cmd_query *cmd;

    if (!(cmd = record(buffer, op, sizeof(*cmd)))) return;
    cmd->pool = GL_VK_OBJECT(gl_vk_query_pool, pool);
    cmd->first = query;
    cmd->count = 1;
}

void WINAPI gl_vkCmdBeginQuery(VkCommandBuffer buffer, VkQueryPool pool, uint32_t query, VkQueryControlFlags flags)
{
    record_query(buffer, GL_VK_CMD_BEGIN_QUERY, pool, query);
}

void WINAPI gl_vkCmdEndQuery(VkCommandBuffer buffer, VkQueryPool pool, uint32_t query)
{
    record_query(buffer, GL_VK_CMD_END_QUERY, pool, query);
}

void WINAPI gl_vkCmdSetEvent(VkCommandBuffer buffer, VkEvent event, VkPipelineStageFlags stages)
{
    struct gl_vk_sync **cmd;

    if ((cmd = record(buffer, GL_VK_CMD_SET_EVENT, sizeof(*cmd)))) *cmd = GL_VK_OBJECT(gl_vk_sync, event);
}

void WINAPI gl_vkCmdResetEvent(VkCommandBuffer buffer, VkEvent event, VkPipelineStageFlags stages)
{
    struct gl_vk_sync **cmd;

    if ((cmd = record(buffer, GL_VK_CMD_RESET_EVENT, sizeof(*cmd)))) *cmd = GL_VK_OBJECT(gl_vk_sync, event);
}

/* Commands are carried out in order, so an event a command buffer waits for was set by then. */
void WINAPI gl_vkCmdWaitEvents(VkCommandBuffer buffer, uint32_t event_count, const VkEvent *events, VkPipelineStageFlags src_stages,
        VkPipelineStageFlags dst_stages, uint32_t memory_count, const VkMemoryBarrier *memory_barriers, uint32_t buffer_count,
        const VkBufferMemoryBarrier *buffer_barriers, uint32_t image_count, const VkImageMemoryBarrier *image_barriers)
{
}

/* The device mask of a group of one device selects that device. */
void WINAPI gl_vkCmdSetDeviceMask(VkCommandBuffer buffer, uint32_t mask)
{
}

void WINAPI gl_vkCmdDispatchBase(VkCommandBuffer buffer, uint32_t base_x, uint32_t base_y, uint32_t base_z, uint32_t x, uint32_t y, uint32_t z)
{
    if (base_x || base_y || base_z)
    {
        /* The shader's workgroup numbers would begin at the base. */
        static LONG reported;
        if (!InterlockedExchange(&reported, 1)) FIXME("vkCmdDispatchBase() with a base other than 0: the groups are numbered from 0.\n");
    }
    gl_vkCmdDispatch(buffer, x, y, z);
}

void WINAPI gl_vkCmdDispatch(VkCommandBuffer buffer, uint32_t x, uint32_t y, uint32_t z)
{
    uint32_t *cmd;

    if (!(cmd = record(buffer, GL_VK_CMD_DISPATCH, 3 * sizeof(*cmd)))) return;
    cmd[0] = x;
    cmd[1] = y;
    cmd[2] = z;
}

void WINAPI gl_vkCmdDrawIndexed(VkCommandBuffer buffer, uint32_t index_count, uint32_t instance_count, uint32_t first_index,
        int32_t vertex_offset, uint32_t first_instance)
{
    struct cmd_draw *cmd;

    if (!(cmd = record(buffer, GL_VK_CMD_DRAW_INDEXED, sizeof(*cmd)))) return;
    cmd->count = index_count;
    cmd->instance_count = instance_count;
    cmd->first = first_index;
    cmd->first_instance = first_instance;
    cmd->vertex_offset = vertex_offset;
}

void WINAPI gl_vkCmdResetQueryPool(VkCommandBuffer buffer, VkQueryPool pool, uint32_t first, uint32_t count)
{
    struct cmd_query *cmd;

    if (!(cmd = record(buffer, GL_VK_CMD_RESET_QUERY_POOL, sizeof(*cmd)))) return;
    cmd->pool = GL_VK_OBJECT(gl_vk_query_pool, pool);
    cmd->first = first;
    cmd->count = count;
}

void WINAPI gl_vkCmdWriteTimestamp(VkCommandBuffer buffer, VkPipelineStageFlagBits stage, VkQueryPool pool, uint32_t query)
{
    struct cmd_query *cmd;

    if (!(cmd = record(buffer, GL_VK_CMD_WRITE_TIMESTAMP, sizeof(*cmd)))) return;
    cmd->pool = GL_VK_OBJECT(gl_vk_query_pool, pool);
    cmd->first = query;
    cmd->count = 1;
}

void WINAPI gl_vkCmdCopyQueryPoolResults(VkCommandBuffer buffer, VkQueryPool pool, uint32_t first, uint32_t count, VkBuffer dst,
        VkDeviceSize offset, VkDeviceSize stride, VkQueryResultFlags flags)
{
    struct cmd_query *cmd;

    if (!(cmd = record(buffer, GL_VK_CMD_COPY_QUERY_POOL_RESULTS, sizeof(*cmd)))) return;
    cmd->pool = GL_VK_OBJECT(gl_vk_query_pool, pool);
    cmd->first = first;
    cmd->count = count;
    cmd->buffer = GL_VK_OBJECT(gl_vk_buffer, dst);
    cmd->offset = offset;
    cmd->stride = stride;
    cmd->flags = flags;
}

/* Layout transitions and access ordering have no counterpart: wined3d orders its own work. */
void WINAPI gl_vkCmdPipelineBarrier(VkCommandBuffer buffer, VkPipelineStageFlags src_stages, VkPipelineStageFlags dst_stages,
        VkDependencyFlags flags, uint32_t memory_count, const VkMemoryBarrier *memory_barriers, uint32_t buffer_count,
        const VkBufferMemoryBarrier *buffer_barriers, uint32_t image_count, const VkImageMemoryBarrier *image_barriers)
{
}

/* Execution. */

static BOOL format_is_integer(VkFormat format)
{
    switch (format)
    {
        case VK_FORMAT_R8_UINT: case VK_FORMAT_R8_SINT: case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R8G8_SINT:
        case VK_FORMAT_R8G8B8A8_UINT: case VK_FORMAT_R8G8B8A8_SINT: case VK_FORMAT_A8B8G8R8_UINT_PACK32:
        case VK_FORMAT_A8B8G8R8_SINT_PACK32: case VK_FORMAT_A2B10G10R10_UINT_PACK32: case VK_FORMAT_R16_UINT:
        case VK_FORMAT_R16_SINT: case VK_FORMAT_R16G16_UINT: case VK_FORMAT_R16G16_SINT: case VK_FORMAT_R16G16B16A16_UINT:
        case VK_FORMAT_R16G16B16A16_SINT: case VK_FORMAT_R32_UINT: case VK_FORMAT_R32_SINT: case VK_FORMAT_R32G32_UINT:
        case VK_FORMAT_R32G32_SINT: case VK_FORMAT_R32G32B32_UINT: case VK_FORMAT_R32G32B32_SINT:
        case VK_FORMAT_R32G32B32A32_UINT: case VK_FORMAT_R32G32B32A32_SINT:
            return TRUE;
        default:
            return FALSE;
    }
}

static void execute_clear_color_image(struct gl_vk_device *device, const struct cmd_clear_color_image *cmd)
{
    struct gl_vk_image *image = cmd->image;
    struct wined3d_rendertarget_view *view;
    struct wined3d_view_desc desc;
    struct wined3d_color color;
    uint32_t i, level, levels, layers;
    HRESULT hr;

    if (format_is_integer(image->format))
    {
        static LONG reported;
        if (!InterlockedExchange(&reported, 1)) FIXME("Clears of integer formats take the values as numbers, not bits.\n");
        color.r = cmd->color.int32[0]; color.g = cmd->color.int32[1]; color.b = cmd->color.int32[2]; color.a = cmd->color.int32[3];
    }
    else
    {
        color.r = cmd->color.float32[0]; color.g = cmd->color.float32[1]; color.b = cmd->color.float32[2]; color.a = cmd->color.float32[3];
    }
    for (i = 0; i < cmd->range_count; ++i)
    {
        const VkImageSubresourceRange *range = &cmd->ranges[i];
        levels = range->levelCount == VK_REMAINING_MIP_LEVELS ? image->levels - range->baseMipLevel : range->levelCount;
        layers = range->layerCount == VK_REMAINING_ARRAY_LAYERS ? image->layers - range->baseArrayLayer : range->layerCount;
        for (level = 0; level < levels; ++level)
        {
            memset(&desc, 0, sizeof(desc));
            desc.format_id = gl_vk_image_format(image, image->format);
            desc.u.texture.level_idx = range->baseMipLevel + level;
            desc.u.texture.level_count = 1;
            desc.u.texture.layer_idx = image->type == VK_IMAGE_TYPE_3D ? 0 : range->baseArrayLayer;
            desc.u.texture.layer_count = image->type == VK_IMAGE_TYPE_3D ? max(image->extent.depth >> desc.u.texture.level_idx, 1) : layers;
            if (FAILED(hr = wined3d_rendertarget_view_create(&desc, wined3d_texture_get_resource(image->texture), NULL,
                    &null_parent_ops, &view)))
            {
                ERR("No view to clear format %u through, hr %#lx.\n", image->format, hr);
                continue;
            }
            wined3d_device_context_clear_rendertarget_view(device->context, view, NULL, WINED3DCLEAR_TARGET, &color, 0.0f, 0);
            wined3d_rendertarget_view_decref(view);
        }
    }
}

static void execute_clear_depth_stencil_image(struct gl_vk_device *device, const struct cmd_clear_depth_stencil_image *cmd)
{
    struct gl_vk_image *image = cmd->image;
    struct wined3d_rendertarget_view *view;
    struct wined3d_view_desc desc;
    uint32_t i, level, levels, layers, flags;
    HRESULT hr;

    for (i = 0; i < cmd->range_count; ++i)
    {
        const VkImageSubresourceRange *range = &cmd->ranges[i];
        levels = range->levelCount == VK_REMAINING_MIP_LEVELS ? image->levels - range->baseMipLevel : range->levelCount;
        layers = range->layerCount == VK_REMAINING_ARRAY_LAYERS ? image->layers - range->baseArrayLayer : range->layerCount;
        flags = (range->aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT ? WINED3DCLEAR_ZBUFFER : 0)
                | (range->aspectMask & VK_IMAGE_ASPECT_STENCIL_BIT ? WINED3DCLEAR_STENCIL : 0);
        for (level = 0; level < levels; ++level)
        {
            memset(&desc, 0, sizeof(desc));
            desc.format_id = gl_vk_image_format(image, image->format);
            desc.u.texture.level_idx = range->baseMipLevel + level;
            desc.u.texture.level_count = 1;
            desc.u.texture.layer_idx = range->baseArrayLayer;
            desc.u.texture.layer_count = layers;
            if (FAILED(hr = wined3d_rendertarget_view_create(&desc, wined3d_texture_get_resource(image->texture), NULL,
                    &null_parent_ops, &view)))
            {
                ERR("No view to clear format %u through, hr %#lx.\n", image->format, hr);
                continue;
            }
            wined3d_device_context_clear_rendertarget_view(device->context, view, NULL, flags, NULL, cmd->value.depth, cmd->value.stencil);
            wined3d_rendertarget_view_decref(view);
        }
    }
}

static void execute_copy_buffer(struct gl_vk_device *device, const struct cmd_copy_buffer *cmd)
{
    uint32_t i;

    for (i = 0; i < cmd->region_count; ++i)
        gl_vk_buffer_copy(device, cmd->dst, cmd->regions[i].dstOffset, cmd->src, cmd->regions[i].srcOffset, cmd->regions[i].size);
}

static BOOL format_is_block(VkFormat format)
{
    return format >= VK_FORMAT_BC1_RGB_UNORM_BLOCK && format <= VK_FORMAT_BC7_SRGB_BLOCK;
}

/* How the texels of a region lie in a buffer: the bytes of a row and of a layer or slice, and the box in the image's level. */
static void region_layout(struct gl_vk_device *device, const struct gl_vk_image *image, const VkBufferImageCopy *region,
        unsigned int *row_pitch, unsigned int *slice_pitch, struct wined3d_box *box)
{
    unsigned int row_length = region->bufferRowLength ? region->bufferRowLength : region->imageExtent.width;
    unsigned int rows = region->bufferImageHeight ? region->bufferImageHeight : region->imageExtent.height;

    *row_pitch = wined3d_calculate_format_pitch(device->physical_device->adapter, gl_vk_image_format(image, image->format), row_length);
    if (format_is_block(image->format)) rows = (rows + 3) / 4;
    *slice_pitch = *row_pitch * rows;
    box->left = region->imageOffset.x;
    box->top = region->imageOffset.y;
    box->front = region->imageOffset.z;
    box->right = box->left + region->imageExtent.width;
    box->bottom = box->top + region->imageExtent.height;
    box->back = box->front + region->imageExtent.depth;
}

static void execute_copy_buffer_to_image(struct gl_vk_device *device, const struct cmd_copy_buffer_image *cmd)
{
    struct wined3d_resource *resource = wined3d_texture_get_resource(cmd->image->texture);
    unsigned int row_pitch, slice_pitch;
    struct wined3d_box box;
    uint32_t i, layer;

    for (i = 0; i < cmd->region_count; ++i)
    {
        const VkBufferImageCopy *region = &cmd->regions[i];
        const char *data;

        region_layout(device, cmd->image, region, &row_pitch, &slice_pitch, &box);
        data = gl_vk_buffer_memory(device, cmd->buffer, region->bufferOffset, min(cmd->buffer->size - region->bufferOffset,
                (VkDeviceSize)slice_pitch * region->imageExtent.depth * region->imageSubresource.layerCount), GL_VK_MEMORY_READ);
        TRACE_(vulkan_perf)("Upload to image %p format %u %ux%u: region %ux%u at %d,%d level %u, row length %u, pitch %u, bytes %02x %02x %02x %02x.\n",
                cmd->image, cmd->image->format, cmd->image->extent.width, cmd->image->extent.height, region->imageExtent.width,
                region->imageExtent.height, region->imageOffset.x, region->imageOffset.y, region->imageSubresource.mipLevel,
                region->bufferRowLength, row_pitch, (unsigned char)data[0], (unsigned char)data[1], (unsigned char)data[row_pitch],
                (unsigned char)data[row_pitch + 1]);
        ++device->perf.image_uploads;
        device->perf.image_upload_bytes += (UINT64)slice_pitch * region->imageExtent.depth * region->imageSubresource.layerCount;
        for (layer = 0; layer < region->imageSubresource.layerCount; ++layer, data += slice_pitch * region->imageExtent.depth)
            wined3d_device_context_update_sub_resource(device->context, resource,
                    (region->imageSubresource.baseArrayLayer + layer) * cmd->image->levels + region->imageSubresource.mipLevel,
                    &box, data, row_pitch, slice_pitch, 0);
    }
}

/* Reads go through a texture the CPU can map, made for the region. */
static void execute_copy_image_to_buffer(struct gl_vk_device *device, const struct cmd_copy_buffer_image *cmd)
{
    struct wined3d_resource *resource = wined3d_texture_get_resource(cmd->image->texture);
    unsigned int row_pitch, slice_pitch, y, z, rows, bytes;
    struct wined3d_resource_desc desc;
    struct wined3d_texture *staging;
    struct wined3d_map_desc map;
    struct wined3d_box box;
    uint32_t i, layer;
    HRESULT hr;

    for (i = 0; i < cmd->region_count; ++i)
    {
        const VkBufferImageCopy *region = &cmd->regions[i];
        char *data;

        region_layout(device, cmd->image, region, &row_pitch, &slice_pitch, &box);
        data = gl_vk_buffer_memory(device, cmd->buffer, region->bufferOffset, min(cmd->buffer->size - region->bufferOffset,
                (VkDeviceSize)slice_pitch * region->imageExtent.depth * region->imageSubresource.layerCount), GL_VK_MEMORY_MODIFY);
        ++device->perf.image_readbacks;
        memset(&desc, 0, sizeof(desc));
        desc.resource_type = cmd->image->type == VK_IMAGE_TYPE_1D ? WINED3D_RTYPE_TEXTURE_1D
                : cmd->image->type == VK_IMAGE_TYPE_3D ? WINED3D_RTYPE_TEXTURE_3D : WINED3D_RTYPE_TEXTURE_2D;
        desc.format = gl_vk_image_format(cmd->image, cmd->image->format);
        desc.access = WINED3D_RESOURCE_ACCESS_CPU | WINED3D_RESOURCE_ACCESS_MAP_R | WINED3D_RESOURCE_ACCESS_MAP_W;
        desc.width = region->imageExtent.width;
        desc.height = region->imageExtent.height;
        desc.depth = region->imageExtent.depth;
        if (FAILED(hr = wined3d_texture_create(device->wined3d_device, &desc, 1, 1, 0, NULL, NULL, &null_parent_ops, &staging)))
        {
            ERR("No texture to read format %u through, hr %#lx.\n", cmd->image->format, hr);
            continue;
        }
        rows = format_is_block(cmd->image->format) ? (region->imageExtent.height + 3) / 4 : region->imageExtent.height;
        bytes = wined3d_calculate_format_pitch(device->physical_device->adapter, desc.format, region->imageExtent.width);
        for (layer = 0; layer < region->imageSubresource.layerCount; ++layer)
        {
            wined3d_device_context_copy_sub_resource_region(device->context, wined3d_texture_get_resource(staging), 0, 0, 0, 0, resource,
                    (region->imageSubresource.baseArrayLayer + layer) * cmd->image->levels + region->imageSubresource.mipLevel, &box, 0);
            if (FAILED(hr = wined3d_device_context_map(device->context, wined3d_texture_get_resource(staging), 0, &map, NULL, WINED3D_MAP_READ)))
            {
                ERR("Cannot map what was read, hr %#lx.\n", hr);
                break;
            }
            for (z = 0; z < region->imageExtent.depth; ++z, data += slice_pitch)
                for (y = 0; y < rows; ++y)
                    memcpy(data + y * row_pitch, (const char *)map.data + z * map.slice_pitch + y * map.row_pitch, bytes);
            wined3d_device_context_unmap(device->context, wined3d_texture_get_resource(staging), 0);
        }
        wined3d_texture_decref(staging);
    }
}

static void execute_copy_image(struct gl_vk_device *device, const struct cmd_copy_image *cmd)
{
    struct wined3d_box box;
    uint32_t i, layer;

    for (i = 0; i < cmd->region_count; ++i)
    {
        const VkImageCopy *region = &cmd->regions[i];

        box.left = region->srcOffset.x;
        box.top = region->srcOffset.y;
        box.front = region->srcOffset.z;
        box.right = box.left + region->extent.width;
        box.bottom = box.top + region->extent.height;
        box.back = box.front + region->extent.depth;
        for (layer = 0; layer < region->srcSubresource.layerCount; ++layer)
            wined3d_device_context_copy_sub_resource_region(device->context, wined3d_texture_get_resource(cmd->dst->texture),
                    (region->dstSubresource.baseArrayLayer + layer) * cmd->dst->levels + region->dstSubresource.mipLevel,
                    region->dstOffset.x, region->dstOffset.y, region->dstOffset.z, wined3d_texture_get_resource(cmd->src->texture),
                    (region->srcSubresource.baseArrayLayer + layer) * cmd->src->levels + region->srcSubresource.mipLevel, &box, 0);
    }
}

static void execute_blit_image(struct gl_vk_device *device, const struct cmd_blit_image *cmd)
{
    uint32_t i, layer;

    for (i = 0; i < cmd->region_count; ++i)
    {
        const VkImageBlit *region = &cmd->regions[i];
        RECT src = {region->srcOffsets[0].x, region->srcOffsets[0].y, region->srcOffsets[1].x, region->srcOffsets[1].y};
        RECT dst = {region->dstOffsets[0].x, region->dstOffsets[0].y, region->dstOffsets[1].x, region->dstOffsets[1].y};

        if (cmd->src->type == VK_IMAGE_TYPE_3D || cmd->dst->type == VK_IMAGE_TYPE_3D)
        {
            static LONG reported;
            if (!InterlockedExchange(&reported, 1)) FIXME("Blits of 3D images are not implemented.\n");
            continue;
        }
        for (layer = 0; layer < region->srcSubresource.layerCount; ++layer)
            wined3d_device_context_blt(device->context, cmd->dst->texture,
                    (region->dstSubresource.baseArrayLayer + layer) * cmd->dst->levels + region->dstSubresource.mipLevel, &dst,
                    cmd->src->texture, (region->srcSubresource.baseArrayLayer + layer) * cmd->src->levels + region->srcSubresource.mipLevel,
                    &src, 0, NULL, cmd->filter == VK_FILTER_NEAREST ? WINED3D_TEXF_POINT : WINED3D_TEXF_LINEAR);
    }
}

static void execute_fill_buffer(struct gl_vk_device *device, const struct cmd_fill_buffer *cmd)
{
    VkDeviceSize size = cmd->size == VK_WHOLE_SIZE ? (cmd->buffer->size - cmd->offset) & ~(VkDeviceSize)3 : cmd->size, i;
    uint32_t *words = (uint32_t *)gl_vk_buffer_memory(device, cmd->buffer, cmd->offset, size, GL_VK_MEMORY_OVERWRITE);

    for (i = 0; i < size / 4; ++i) words[i] = cmd->value;
}

static void execute_clear_attachments(struct gl_vk_device *device, const struct gl_vk_render_pass *pass,
        const struct gl_vk_framebuffer *framebuffer, uint32_t subpass_index, const struct cmd_clear_attachments *cmd)
{
    const struct gl_vk_subpass *subpass = &pass->subpasses[subpass_index];
    uint32_t i, j;

    for (i = 0; i < cmd->attachment_count; ++i)
    {
        const VkClearAttachment *a = &cmd->attachments[i];
        struct wined3d_rendertarget_view *view;
        uint32_t attachment, flags = 0;

        if (a->aspectMask & VK_IMAGE_ASPECT_COLOR_BIT)
        {
            if (a->colorAttachment >= subpass->color_count) continue;
            attachment = subpass->colors[a->colorAttachment];
            flags = WINED3DCLEAR_TARGET;
        }
        else
        {
            attachment = subpass->depth;
            if (a->aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT) flags |= WINED3DCLEAR_ZBUFFER;
            if (a->aspectMask & VK_IMAGE_ASPECT_STENCIL_BIT) flags |= WINED3DCLEAR_STENCIL;
        }
        if (attachment == VK_ATTACHMENT_UNUSED || !(view = gl_vk_image_view_target(framebuffer->attachments[attachment]))) continue;
        for (j = 0; j < cmd->rect_count; ++j)
        {
            const VkRect2D *r = &cmd->rects[j].rect;
            const RECT rect = {r->offset.x, r->offset.y, r->offset.x + r->extent.width, r->offset.y + r->extent.height};
            const struct wined3d_color color = {a->clearValue.color.float32[0], a->clearValue.color.float32[1],
                    a->clearValue.color.float32[2], a->clearValue.color.float32[3]};

            if (cmd->rects[j].baseArrayLayer || cmd->rects[j].layerCount != framebuffer->attachments[attachment]->range.layerCount)
            {
                static LONG reported;
                if (!InterlockedExchange(&reported, 1)) FIXME("Clears of some of an attachment's layers clear all of them.\n");
            }
            wined3d_device_context_clear_rendertarget_view(device->context, view, &rect, flags, &color,
                    a->clearValue.depthStencil.depth, a->clearValue.depthStencil.stencil);
        }
    }
}

static void execute_resolve_image(struct gl_vk_device *device, const struct cmd_resolve_image *cmd)
{
    uint32_t i, layer;

    for (i = 0; i < cmd->region_count; ++i)
    {
        const VkImageResolve *region = &cmd->regions[i];

        if (region->srcOffset.x || region->srcOffset.y || region->dstOffset.x || region->dstOffset.y
                || region->extent.width != max(cmd->src->extent.width >> region->srcSubresource.mipLevel, 1)
                || region->extent.height != max(cmd->src->extent.height >> region->srcSubresource.mipLevel, 1))
        {
            static LONG reported;
            if (!InterlockedExchange(&reported, 1)) FIXME("Resolves of a part of an image resolve all of it.\n");
        }
        for (layer = 0; layer < region->srcSubresource.layerCount; ++layer)
            wined3d_device_context_resolve_sub_resource(device->context, wined3d_texture_get_resource(cmd->dst->texture),
                    (region->dstSubresource.baseArrayLayer + layer) * cmd->dst->levels + region->dstSubresource.mipLevel,
                    wined3d_texture_get_resource(cmd->src->texture),
                    (region->srcSubresource.baseArrayLayer + layer) * cmd->src->levels + region->srcSubresource.mipLevel, 0,
                    gl_vk_image_format(cmd->dst, cmd->dst->format));
    }
}

/* What carries over from a command buffer into the secondary ones it executes. */
struct execution
{
    const struct gl_vk_render_pass *pass;
    const struct gl_vk_framebuffer *framebuffer;
    uint32_t subpass;
    struct gl_vk_bind_state *state;
};

static void execute_commands(struct gl_vk_device *device, struct gl_vk_command_buffer *buffer, struct execution *e);

void gl_vk_command_buffer_execute(struct gl_vk_device *device, struct gl_vk_command_buffer *buffer)
{
    struct execution e = {0};

    if (!(e.state = calloc(1, sizeof(*e.state)))) return;
    e.state->pipeline_dirty = e.state->index_dirty = TRUE;
    execute_commands(device, buffer, &e);
    free(e.state);
}

static void execute_commands(struct gl_vk_device *device, struct gl_vk_command_buffer *buffer, struct execution *e)
{
    struct gl_vk_bind_state *state = e->state;
    const struct gl_vk_cmd *cmd;
    SIZE_T offset;
    uint32_t i;

    for (offset = 0; offset < buffer->size; offset += cmd->size)
    {
        cmd = (const struct gl_vk_cmd *)(buffer->data + offset);
        switch (cmd->op)
        {
            case GL_VK_CMD_CLEAR_COLOR_IMAGE:
                execute_clear_color_image(device, (const void *)(cmd + 1));
                break;
            case GL_VK_CMD_CLEAR_DEPTH_STENCIL_IMAGE:
                execute_clear_depth_stencil_image(device, (const void *)(cmd + 1));
                break;
            case GL_VK_CMD_COPY_BUFFER:
                execute_copy_buffer(device, (const void *)(cmd + 1));
                break;
            case GL_VK_CMD_COPY_BUFFER_TO_IMAGE:
                execute_copy_buffer_to_image(device, (const void *)(cmd + 1));
                break;
            case GL_VK_CMD_COPY_IMAGE_TO_BUFFER:
                execute_copy_image_to_buffer(device, (const void *)(cmd + 1));
                break;
            case GL_VK_CMD_COPY_IMAGE:
                execute_copy_image(device, (const void *)(cmd + 1));
                break;
            case GL_VK_CMD_BLIT_IMAGE:
                execute_blit_image(device, (const void *)(cmd + 1));
                break;
            case GL_VK_CMD_FILL_BUFFER:
                execute_fill_buffer(device, (const void *)(cmd + 1));
                break;
            case GL_VK_CMD_BEGIN_RENDER_PASS:
            {
                const struct cmd_begin_render_pass *begin = (const void *)(cmd + 1);
                e->pass = begin->pass;
                e->framebuffer = begin->framebuffer;
                e->subpass = 0;
                ++device->perf.passes;
                gl_vk_pass_begin(device, e->pass, e->framebuffer, &begin->area, begin->clear_values, begin->clear_count);
                /* wined3d takes a texture that becomes a target out of the slots it is read through: the draws of the pass
                 * bind their descriptors anew. */
                state->bindings_dirty = TRUE;
                break;
            }
            case GL_VK_CMD_NEXT_SUBPASS:
                gl_vk_pass_end(device, e->pass, e->framebuffer, e->subpass);
                gl_vk_pass_subpass(device, e->pass, e->framebuffer, ++e->subpass);
                state->bindings_dirty = TRUE;
                break;
            case GL_VK_CMD_END_RENDER_PASS:
                gl_vk_pass_end(device, e->pass, e->framebuffer, e->subpass);
                gl_vk_pass_unbind(device);
                e->pass = NULL;
                break;
            case GL_VK_CMD_BIND_PIPELINE:
            {
                const struct cmd_bind_pipeline *bind = (const void *)(cmd + 1);
                state->pipelines[bind->point] = bind->pipeline;
                if (!bind->point) state->pipeline_dirty = TRUE;
                break;
            }
            case GL_VK_CMD_BIND_DESCRIPTOR_SETS:
            {
                const struct cmd_bind_descriptor_sets *bind = (const void *)(cmd + 1);
                uint32_t dynamic = 0, j;
                for (i = 0; i < bind->count && bind->first + i < ARRAY_SIZE(state->sets[0]); ++i)
                {
                    struct gl_vk_descriptor_set *set = (struct gl_vk_descriptor_set *)bind->data[i];
                    state->sets[bind->point][bind->first + i] = set;
                    for (j = 0; set && j < set->layout->dynamic_count && dynamic < bind->dynamic_count; ++j, ++dynamic)
                        if (j < ARRAY_SIZE(state->dynamic_offsets[0][0]))
                            state->dynamic_offsets[bind->point][bind->first + i][j] = bind->data[bind->count + dynamic];
                }
                state->bindings_dirty = TRUE;
                break;
            }
            case GL_VK_CMD_BIND_VERTEX_BUFFERS:
            {
                const struct cmd_bind_vertex_buffers *bind = (const void *)(cmd + 1);
                for (i = 0; i < bind->count && bind->first + i < ARRAY_SIZE(state->vertex_buffers); ++i)
                {
                    state->vertex_buffers[bind->first + i].buffer = bind->buffers[i].buffer;
                    state->vertex_buffers[bind->first + i].offset = bind->buffers[i].offset;
                }
                state->vertex_dirty = TRUE;
                break;
            }
            case GL_VK_CMD_BIND_INDEX_BUFFER:
            {
                const struct cmd_bind_index_buffer *bind = (const void *)(cmd + 1);
                state->index_buffer = bind->buffer;
                state->index_offset = bind->offset;
                state->index_type = bind->type;
                state->index_dirty = TRUE;
                break;
            }
            case GL_VK_CMD_SET_VIEWPORT:
            {
                const struct cmd_set_rectangles *set = (const void *)(cmd + 1);
                memcpy(&state->viewports[set->first], set->u.viewports, set->count * sizeof(*set->u.viewports));
                state->viewport_dirty = TRUE;
                break;
            }
            case GL_VK_CMD_SET_SCISSOR:
            {
                const struct cmd_set_rectangles *set = (const void *)(cmd + 1);
                memcpy(&state->scissors[set->first], set->u.scissors, set->count * sizeof(*set->u.scissors));
                state->scissor_dirty = TRUE;
                break;
            }
            case GL_VK_CMD_SET_STENCIL_REFERENCE:
                state->stencil_reference = *(const uint32_t *)(cmd + 1);
                state->stencil_dirty = TRUE;
                break;
            case GL_VK_CMD_SET_STENCIL_COMPARE_MASK:
                state->stencil_compare_mask = *(const uint32_t *)(cmd + 1);
                state->stencil_dirty = TRUE;
                break;
            case GL_VK_CMD_SET_STENCIL_WRITE_MASK:
                state->stencil_write_mask = *(const uint32_t *)(cmd + 1);
                state->stencil_dirty = TRUE;
                break;
            case GL_VK_CMD_SET_BLEND_CONSTANTS:
                memcpy(state->blend_constants, cmd + 1, sizeof(state->blend_constants));
                state->blend_dirty = TRUE;
                break;
            case GL_VK_CMD_SET_DEPTH_BOUNDS:
                memcpy(state->depth_bounds, cmd + 1, sizeof(state->depth_bounds));
                state->has_depth_bounds = state->depth_bounds_dirty = TRUE;
                break;
            case GL_VK_CMD_PUSH_CONSTANTS:
            {
                const struct cmd_push_constants *push = (const void *)(cmd + 1);
                memcpy(state->push_constants + push->offset, push->data, push->size);
                state->push_dirty = TRUE;
                break;
            }
            case GL_VK_CMD_DRAW:
            case GL_VK_CMD_DRAW_INDEXED:
            {
                const struct cmd_draw *draw = (const void *)(cmd + 1);
                gl_vk_draw(device, state, cmd->op == GL_VK_CMD_DRAW_INDEXED, draw->count, draw->instance_count, draw->first,
                        draw->vertex_offset, draw->first_instance);
                break;
            }
            case GL_VK_CMD_DISPATCH_INDIRECT:
            case GL_VK_CMD_DRAW_INDIRECT:
            case GL_VK_CMD_DRAW_INDEXED_INDIRECT:
            {
                const struct cmd_indirect *indirect = (const void *)(cmd + 1);
                if (cmd->op == GL_VK_CMD_DISPATCH_INDIRECT) gl_vk_dispatch_indirect(device, state, indirect->buffer, indirect->offset);
                else gl_vk_draw_indirect(device, state, cmd->op == GL_VK_CMD_DRAW_INDEXED_INDIRECT, indirect->buffer, indirect->offset,
                        indirect->count, indirect->stride);
                break;
            }
            case GL_VK_CMD_SET_DEPTH_BIAS:
                memcpy(state->depth_bias, cmd + 1, sizeof(state->depth_bias));
                state->has_depth_bias = state->depth_bias_dirty = TRUE;
                break;
            case GL_VK_CMD_CLEAR_ATTACHMENTS:
                if (e->pass) execute_clear_attachments(device, e->pass, e->framebuffer, e->subpass, (const void *)(cmd + 1));
                break;
            case GL_VK_CMD_RESOLVE_IMAGE:
                execute_resolve_image(device, (const void *)(cmd + 1));
                break;
            case GL_VK_CMD_EXECUTE_COMMANDS:
            {
                const struct cmd_execute_commands *execute = (const void *)(cmd + 1);
                for (i = 0; i < execute->count; ++i) execute_commands(device, execute->buffers[i], e);
                /* A secondary command buffer's bindings do not carry back, nor the primary's into it: all is set again. */
                state->pipeline_dirty = state->index_dirty = state->bindings_dirty = state->vertex_dirty = TRUE;
                break;
            }
            case GL_VK_CMD_BEGIN_QUERY:
            case GL_VK_CMD_END_QUERY:
            {
                const struct cmd_query *query = (const void *)(cmd + 1);
                struct gl_vk_query_pool *pool = query->pool;

                if (pool->type != VK_QUERY_TYPE_OCCLUSION || query->first >= pool->count) break;
                if (!pool->queries[query->first] && FAILED(wined3d_query_create(device->wined3d_device, WINED3D_QUERY_TYPE_OCCLUSION,
                        NULL, &null_parent_ops, &pool->queries[query->first]))) break;
                wined3d_query_issue(pool->queries[query->first], cmd->op == GL_VK_CMD_BEGIN_QUERY ? WINED3DISSUE_BEGIN : WINED3DISSUE_END);
                if (cmd->op == GL_VK_CMD_END_QUERY) pool->issued[query->first] = TRUE;
                break;
            }
            case GL_VK_CMD_SET_EVENT:
            case GL_VK_CMD_RESET_EVENT:
                InterlockedExchange(&(*(struct gl_vk_sync *const *)(cmd + 1))->signaled, cmd->op == GL_VK_CMD_SET_EVENT);
                break;
            case GL_VK_CMD_DISPATCH:
            {
                const uint32_t *groups = (const uint32_t *)(cmd + 1);
                gl_vk_dispatch(device, state, groups[0], groups[1], groups[2]);
                break;
            }
            case GL_VK_CMD_RESET_QUERY_POOL:
            case GL_VK_CMD_WRITE_TIMESTAMP:
            case GL_VK_CMD_COPY_QUERY_POOL_RESULTS:
            {
                const struct cmd_query *query = (const void *)(cmd + 1);
                if (cmd->op == GL_VK_CMD_COPY_QUERY_POOL_RESULTS)
                    gl_vk_query_results(query->pool, query->first, query->count, query->buffer->size - query->offset,
                            gl_vk_buffer_memory(device, query->buffer, query->offset, min(query->buffer->size - query->offset,
                                    query->stride * query->count), GL_VK_MEMORY_MODIFY),
                            query->stride, query->flags);
                else for (i = 0; i < query->count && query->first + i < query->pool->count; ++i)
                {
                    LARGE_INTEGER counter, frequency;
                    query->pool->available[query->first + i] = cmd->op == GL_VK_CMD_WRITE_TIMESTAMP;
                    if (query->pool->issued) query->pool->issued[query->first + i] = FALSE;
                    if (cmd->op != GL_VK_CMD_WRITE_TIMESTAMP) continue;
                    QueryPerformanceCounter(&counter);
                    QueryPerformanceFrequency(&frequency);
                    query->pool->values[query->first + i] = counter.QuadPart / frequency.QuadPart * 1000000000
                            + counter.QuadPart % frequency.QuadPart * 1000000000 / frequency.QuadPart;
                }
                break;
            }
            case GL_VK_CMD_UPDATE_BUFFER:
            {
                const struct cmd_update_buffer *update = (const void *)(cmd + 1);
                memcpy(gl_vk_buffer_memory(device, update->buffer, update->offset, update->size, GL_VK_MEMORY_OVERWRITE), update->data, update->size);
                break;
            }
        }
    }
}

/* Command pools and buffers. */

static void command_buffer_destroy(struct gl_vk_command_buffer *buffer)
{
    list_remove(&buffer->entry);
    free(buffer->data);
    free(buffer);
}

void WINAPI gl_vkDestroyCommandPool(VkDevice device, VkCommandPool handle, const VkAllocationCallbacks *allocator)
{
    struct gl_vk_command_pool *pool = GL_VK_OBJECT(gl_vk_command_pool, handle);
    struct gl_vk_command_buffer *buffer, *next;

    if (!pool) return;
    LIST_FOR_EACH_ENTRY_SAFE(buffer, next, &pool->buffers, struct gl_vk_command_buffer, entry) command_buffer_destroy(buffer);
    free(pool);
}

VkResult WINAPI gl_vkResetCommandPool(VkDevice device, VkCommandPool handle, VkCommandPoolResetFlags flags)
{
    struct gl_vk_command_pool *pool = GL_VK_OBJECT(gl_vk_command_pool, handle);
    struct gl_vk_command_buffer *buffer;

    LIST_FOR_EACH_ENTRY(buffer, &pool->buffers, struct gl_vk_command_buffer, entry) gl_vk_command_buffer_reset(buffer);
    return VK_SUCCESS;
}

VkResult WINAPI gl_vkAllocateCommandBuffers(VkDevice device, const VkCommandBufferAllocateInfo *info, VkCommandBuffer *buffers)
{
    struct gl_vk_command_pool *pool = GL_VK_OBJECT(gl_vk_command_pool, info->commandPool);
    struct gl_vk_command_buffer *buffer;
    uint32_t i;

    for (i = 0; i < info->commandBufferCount; ++i)
    {
        if (!(buffer = calloc(1, sizeof(*buffer))))
        {
            while (i--) command_buffer_destroy((struct gl_vk_command_buffer *)buffers[i]);
            memset(buffers, 0, info->commandBufferCount * sizeof(*buffers));
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        buffer->loader_magic = VULKAN_ICD_MAGIC_VALUE;
        buffer->pool = pool;
        list_add_tail(&pool->buffers, &buffer->entry);
        buffers[i] = (VkCommandBuffer)buffer;
    }
    return VK_SUCCESS;
}

void WINAPI gl_vkFreeCommandBuffers(VkDevice device, VkCommandPool pool, uint32_t count, const VkCommandBuffer *buffers)
{
    uint32_t i;

    for (i = 0; i < count; ++i)
        if (buffers[i]) command_buffer_destroy((struct gl_vk_command_buffer *)buffers[i]);
}

VkResult WINAPI gl_vkBeginCommandBuffer(VkCommandBuffer buffer, const VkCommandBufferBeginInfo *info)
{
    gl_vk_command_buffer_reset((struct gl_vk_command_buffer *)buffer);
    return VK_SUCCESS;
}

VkResult WINAPI gl_vkEndCommandBuffer(VkCommandBuffer buffer)
{
    return ((struct gl_vk_command_buffer *)buffer)->failed ? VK_ERROR_OUT_OF_HOST_MEMORY : VK_SUCCESS;
}

VkResult WINAPI gl_vkResetCommandBuffer(VkCommandBuffer buffer, VkCommandBufferResetFlags flags)
{
    gl_vk_command_buffer_reset((struct gl_vk_command_buffer *)buffer);
    return VK_SUCCESS;
}
