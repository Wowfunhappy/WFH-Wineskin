/* The module's own Vulkan implementation: image views, render passes and framebuffers.
 * Licensed under the GNU LGPL version 2.1 or (at your option) any later version.
 *
 * A subpass binds its attachments' views as wined3d's render targets. Attachments that a pass clears on load are
 * cleared when the pass begins, within the render area; a subpass's resolve attachments are resolved when it ends. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include "vulkan_loader.h"

WINE_DEFAULT_DEBUG_CHANNEL(vulkan);
WINE_DECLARE_DEBUG_CHANNEL(vulkan_perf);

static void STDMETHODCALLTYPE null_object_destroyed(void *parent)
{
}

static const struct wined3d_parent_ops null_parent_ops = {null_object_destroyed};

BOOL gl_vk_format_is_depth(VkFormat format)
{
    return format == VK_FORMAT_D16_UNORM || format == VK_FORMAT_D32_SFLOAT || format == VK_FORMAT_D24_UNORM_S8_UINT
            || format == VK_FORMAT_D32_SFLOAT_S8_UINT;
}

/* Image views. */

VkResult WINAPI gl_vkCreateImageView(VkDevice device, const VkImageViewCreateInfo *info, const VkAllocationCallbacks *allocator, VkImageView *ret)
{
    struct gl_vk_image *image = GL_VK_OBJECT(gl_vk_image, info->image);
    struct gl_vk_image_view *view;

    if (!(view = calloc(1, sizeof(*view)))) return VK_ERROR_OUT_OF_HOST_MEMORY;
    view->image = image;
    view->type = info->viewType;
    view->format = info->format;
    view->range = info->subresourceRange;
    view->components = info->components;
    if (view->range.levelCount == VK_REMAINING_MIP_LEVELS) view->range.levelCount = image->levels - view->range.baseMipLevel;
    if (view->range.layerCount == VK_REMAINING_ARRAY_LAYERS) view->range.layerCount = image->layers - view->range.baseArrayLayer;
    /* Alpha alone from an R8 image: its texture is wined3d's A8, if nothing has read or written the image yet. */
    if (image->format == VK_FORMAT_R8_UNORM && info->format == VK_FORMAT_R8_UNORM && info->components.r == VK_COMPONENT_SWIZZLE_ZERO
            && info->components.g == VK_COMPONENT_SWIZZLE_ZERO && info->components.b == VK_COMPONENT_SWIZZLE_ZERO
            && info->components.a == VK_COMPONENT_SWIZZLE_R && image->texture_format != WINED3DFMT_A8_UNORM)
    {
        struct wined3d_texture *previous = image->texture;

        if (image->used) FIXME("An R8 image that is in use gets a view of its red as alpha: the view reads red.\n");
        else
        {
            image->texture_format = WINED3DFMT_A8_UNORM;
            if (SUCCEEDED(gl_vk_image_create_texture(gl_vk_device(device), image)))
            {
                wined3d_mutex_lock();
                wined3d_texture_decref(previous);
                wined3d_mutex_unlock();
            }
            else
            {
                image->texture_format = 0;
                image->texture = previous;
            }
        }
    }
    else if (image->texture_format == WINED3DFMT_A8_UNORM && info->components.a != VK_COMPONENT_SWIZZLE_R)
        FIXME("An image read as alpha alone gets a view with another component mapping: the view reads alpha.\n");
    image->used = TRUE;
    if (gl_vk_logging && (info->components.r > VK_COMPONENT_SWIZZLE_IDENTITY || info->components.g > VK_COMPONENT_SWIZZLE_IDENTITY
            || info->components.b > VK_COMPONENT_SWIZZLE_IDENTITY || info->components.a > VK_COMPONENT_SWIZZLE_IDENTITY))
        gl_vk_log("image view: format %u of an image of format %u, usage %#x, components %u %u %u %u", info->format, image->format,
                image->usage, info->components.r, info->components.g, info->components.b, info->components.a);
    *ret = GL_VK_HANDLE(VkImageView, view);
    return VK_SUCCESS;
}

void WINAPI gl_vkDestroyImageView(VkDevice device, VkImageView handle, const VkAllocationCallbacks *allocator)
{
    struct gl_vk_image_view *view = GL_VK_OBJECT(gl_vk_image_view, handle);

    if (!view) return;
    wined3d_mutex_lock();
    if (view->target) wined3d_rendertarget_view_decref(view->target);
    if (view->resource) wined3d_shader_resource_view_decref(view->resource);
    if (view->unordered) wined3d_unordered_access_view_decref(view->unordered);
    wined3d_mutex_unlock();
    free(view);
}

/* The view as a render target or depth-stencil target: its first level. Called with the wined3d lock held. */
struct wined3d_rendertarget_view *gl_vk_image_view_target(struct gl_vk_image_view *view)
{
    struct wined3d_view_desc desc;
    HRESULT hr;

    if (view->target) return view->target;
    memset(&desc, 0, sizeof(desc));
    desc.format_id = gl_vk_image_format(view->image, view->format);
    desc.u.texture.level_idx = view->range.baseMipLevel;
    desc.u.texture.level_count = 1;
    if (view->image->type == VK_IMAGE_TYPE_3D)
    {
        desc.u.texture.layer_idx = 0;
        desc.u.texture.layer_count = max(view->image->extent.depth >> view->range.baseMipLevel, 1);
    }
    else
    {
        desc.u.texture.layer_idx = view->range.baseArrayLayer;
        desc.u.texture.layer_count = view->range.layerCount;
    }
    if (view->image->type == VK_IMAGE_TYPE_3D)
        TRACE_(vulkan_perf)("First use as a target of view %p: format %u, 3D image %p %ux%ux%u, level %u.\n", view, view->format,
                view->image, view->image->extent.width, view->image->extent.height, view->image->extent.depth, desc.u.texture.level_idx);
    if (FAILED(hr = wined3d_rendertarget_view_create(&desc, wined3d_texture_get_resource(view->image->texture), NULL,
            &null_parent_ops, &view->target)))
        ERR("No target view of format %u, hr %#lx.\n", view->format, hr);
    return view->target;
}

/* Render passes. */

static uint32_t reference(const VkAttachmentReference *references, uint32_t index)
{
    return references ? references[index].attachment : VK_ATTACHMENT_UNUSED;
}

VkResult WINAPI gl_vkCreateRenderPass(VkDevice device, const VkRenderPassCreateInfo *info, const VkAllocationCallbacks *allocator, VkRenderPass *ret)
{
    struct gl_vk_render_pass *pass;
    uint32_t i, j;

    if (!(pass = calloc(1, offsetof(struct gl_vk_render_pass, subpasses[info->subpassCount])))) return VK_ERROR_OUT_OF_HOST_MEMORY;
    if (info->attachmentCount && !(pass->attachments = calloc(info->attachmentCount, sizeof(*pass->attachments))))
    {
        free(pass);
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    pass->attachment_count = info->attachmentCount;
    pass->subpass_count = info->subpassCount;
    if (info->attachmentCount) memcpy(pass->attachments, info->pAttachments, info->attachmentCount * sizeof(*pass->attachments));
    for (i = 0; i < info->subpassCount; ++i)
    {
        const VkSubpassDescription *src = &info->pSubpasses[i];
        struct gl_vk_subpass *subpass = &pass->subpasses[i];

        subpass->color_count = min(src->colorAttachmentCount, ARRAY_SIZE(subpass->colors));
        for (j = 0; j < subpass->color_count; ++j)
        {
            subpass->colors[j] = reference(src->pColorAttachments, j);
            subpass->resolves[j] = reference(src->pResolveAttachments, j);
        }
        subpass->depth = reference(src->pDepthStencilAttachment, 0);
        if (src->inputAttachmentCount)
        {
            static LONG reported;
            if (!InterlockedExchange(&reported, 1)) FIXME("Input attachments are not implemented.\n");
        }
    }
    if (gl_vk_logging)
    {
        gl_vk_log("render pass %p: %u attachments, %u subpasses, %u dependencies", pass, info->attachmentCount,
                info->subpassCount, info->dependencyCount);
        for (i = 0; i < info->attachmentCount; ++i)
            gl_vk_log("  attachment %u: format %u, samples %u, load %u, store %u", i, info->pAttachments[i].format,
                    info->pAttachments[i].samples, info->pAttachments[i].loadOp, info->pAttachments[i].storeOp);
        for (i = 0; i < info->subpassCount; ++i)
            gl_vk_log("  subpass %u: %u inputs, %u colours%s%s", i, info->pSubpasses[i].inputAttachmentCount,
                    info->pSubpasses[i].colorAttachmentCount, info->pSubpasses[i].pResolveAttachments ? ", resolves" : "",
                    info->pSubpasses[i].pDepthStencilAttachment ? ", depth" : "");
        gl_vk_log_chain("render pass", info->pNext);
    }
    *ret = GL_VK_HANDLE(VkRenderPass, pass);
    return VK_SUCCESS;
}

void WINAPI gl_vkDestroyRenderPass(VkDevice device, VkRenderPass handle, const VkAllocationCallbacks *allocator)
{
    struct gl_vk_render_pass *pass = GL_VK_OBJECT(gl_vk_render_pass, handle);

    if (!pass) return;
    free(pass->attachments);
    free(pass);
}

void WINAPI gl_vkGetRenderAreaGranularity(VkDevice device, VkRenderPass pass, VkExtent2D *granularity)
{
    granularity->width = granularity->height = 1;
}

VkResult WINAPI gl_vkCreateFramebuffer(VkDevice device, const VkFramebufferCreateInfo *info, const VkAllocationCallbacks *allocator, VkFramebuffer *ret)
{
    struct gl_vk_framebuffer *framebuffer;
    uint32_t i;

    if (!(framebuffer = calloc(1, offsetof(struct gl_vk_framebuffer, attachments[info->attachmentCount])))) return VK_ERROR_OUT_OF_HOST_MEMORY;
    framebuffer->width = info->width;
    framebuffer->height = info->height;
    framebuffer->layers = info->layers;
    framebuffer->attachment_count = info->attachmentCount;
    for (i = 0; i < info->attachmentCount; ++i) framebuffer->attachments[i] = GL_VK_OBJECT(gl_vk_image_view, info->pAttachments[i]);
    *ret = GL_VK_HANDLE(VkFramebuffer, framebuffer);
    return VK_SUCCESS;
}

void WINAPI gl_vkDestroyFramebuffer(VkDevice device, VkFramebuffer framebuffer, const VkAllocationCallbacks *allocator)
{
    free(GL_VK_OBJECT(gl_vk_framebuffer, framebuffer));
}

/* Carrying a pass out; the wined3d lock is held. */

void gl_vk_pass_subpass(struct gl_vk_device *device, const struct gl_vk_render_pass *pass, const struct gl_vk_framebuffer *framebuffer,
        uint32_t index)
{
    const struct gl_vk_subpass *subpass = &pass->subpasses[index];
    struct wined3d_rendertarget_view *views[8] = {NULL};
    uint32_t i;

    for (i = 0; i < subpass->color_count; ++i)
        if (subpass->colors[i] != VK_ATTACHMENT_UNUSED) views[i] = gl_vk_image_view_target(framebuffer->attachments[subpass->colors[i]]);
    wined3d_device_context_set_rendertarget_views(device->context, 0, ARRAY_SIZE(views), views, FALSE);
    wined3d_device_context_set_depth_stencil_view(device->context, subpass->depth == VK_ATTACHMENT_UNUSED ? NULL
            : gl_vk_image_view_target(framebuffer->attachments[subpass->depth]));
}

void gl_vk_pass_begin(struct gl_vk_device *device, const struct gl_vk_render_pass *pass, const struct gl_vk_framebuffer *framebuffer,
        const VkRect2D *area, const VkClearValue *clear_values, uint32_t clear_count)
{
    RECT rect = {area->offset.x, area->offset.y, area->offset.x + area->extent.width, area->offset.y + area->extent.height};
    uint32_t i;

    for (i = 0; i < pass->attachment_count && i < clear_count; ++i)
    {
        const VkAttachmentDescription *attachment = &pass->attachments[i];
        struct wined3d_rendertarget_view *view;

        if (gl_vk_format_is_depth(attachment->format))
        {
            uint32_t flags = (attachment->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR ? WINED3DCLEAR_ZBUFFER : 0)
                    | (attachment->stencilLoadOp == VK_ATTACHMENT_LOAD_OP_CLEAR && (attachment->format == VK_FORMAT_D24_UNORM_S8_UINT
                    || attachment->format == VK_FORMAT_D32_SFLOAT_S8_UINT) ? WINED3DCLEAR_STENCIL : 0);
            if (flags && (view = gl_vk_image_view_target(framebuffer->attachments[i])))
                wined3d_device_context_clear_rendertarget_view(device->context, view, &rect, flags, NULL,
                        clear_values[i].depthStencil.depth, clear_values[i].depthStencil.stencil);
        }
        else if (attachment->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR && (view = gl_vk_image_view_target(framebuffer->attachments[i])))
        {
            const struct wined3d_color color = {clear_values[i].color.float32[0], clear_values[i].color.float32[1],
                    clear_values[i].color.float32[2], clear_values[i].color.float32[3]};
            wined3d_device_context_clear_rendertarget_view(device->context, view, &rect, WINED3DCLEAR_TARGET, &color, 0.0f, 0);
        }
    }
    gl_vk_pass_subpass(device, pass, framebuffer, 0);
}

void gl_vk_pass_end(struct gl_vk_device *device, const struct gl_vk_render_pass *pass, const struct gl_vk_framebuffer *framebuffer,
        uint32_t index)
{
    const struct gl_vk_subpass *subpass = &pass->subpasses[index];
    uint32_t i, layer;

    if (device->dump_frame)
    {
        unsigned int number = device->dump_frame++;
        char name[64];

        TRACE_(vulkan_perf)("end of pass %03u.\n", number);
        if (subpass->depth != VK_ATTACHMENT_UNUSED && !device->dump_start_frame
                && framebuffer->attachments[subpass->depth]->image->samples == VK_SAMPLE_COUNT_1_BIT)
        {
            const struct gl_vk_image_view *view = framebuffer->attachments[subpass->depth];

            snprintf(name, sizeof(name), "pass-%03u-depth-fmt%u-%ux%u", number, view->image->format, view->image->extent.width,
                    view->image->extent.height);
            gl_vk_dump_depth(device, view->image, name);
        }
        for (i = 0; i < subpass->color_count; ++i)
        {
            const struct gl_vk_image_view *view;

            if (subpass->colors[i] == VK_ATTACHMENT_UNUSED) continue;
            view = framebuffer->attachments[subpass->colors[i]];
            if (view->image->samples != VK_SAMPLE_COUNT_1_BIT) continue;
            if (device->dump_start_frame && framebuffer->width > 64) continue;
            if (device->dump_start_frame)
                snprintf(name, sizeof(name), "f%04u-pass-%03u-a%u-fmt%u-%ux%ux%u", device->dump_start_frame, number, i, view->format,
                        framebuffer->width, framebuffer->height, view->image->extent.depth);
            else
            snprintf(name, sizeof(name), "pass-%03u-a%u-fmt%u-%ux%u", number, i, view->format, framebuffer->width, framebuffer->height);
            /* Images a blit does not read: 3D ones, and unsigned integers (their values are the "red"). */
            if (view->image->type == VK_IMAGE_TYPE_3D || view->format == VK_FORMAT_R8_UINT)
            {
                gl_vk_dump_slice(device, view->image, view->range.baseMipLevel, name);
                continue;
            }
            gl_vk_dump_texture(device, view->image->texture, view->range.baseArrayLayer * view->image->levels + view->range.baseMipLevel,
                    max(view->image->extent.width >> view->range.baseMipLevel, 1), max(view->image->extent.height >> view->range.baseMipLevel, 1), name);
        }
    }

    for (i = 0; i < subpass->color_count; ++i)
    {
        struct gl_vk_image_view *src, *dst;

        if (subpass->colors[i] == VK_ATTACHMENT_UNUSED || subpass->resolves[i] == VK_ATTACHMENT_UNUSED) continue;
        src = framebuffer->attachments[subpass->colors[i]];
        dst = framebuffer->attachments[subpass->resolves[i]];
        for (layer = 0; layer < src->range.layerCount; ++layer)
            wined3d_device_context_resolve_sub_resource(device->context, wined3d_texture_get_resource(dst->image->texture),
                    (dst->range.baseArrayLayer + layer) * dst->image->levels + dst->range.baseMipLevel,
                    wined3d_texture_get_resource(src->image->texture),
                    (src->range.baseArrayLayer + layer) * src->image->levels + src->range.baseMipLevel, 0,
                    gl_vk_wined3d_format(dst->format));
    }
}

void gl_vk_pass_unbind(struct gl_vk_device *device)
{
    struct wined3d_rendertarget_view *none[8] = {NULL};

    wined3d_device_context_set_rendertarget_views(device->context, 0, ARRAY_SIZE(none), none, FALSE);
    wined3d_device_context_set_depth_stencil_view(device->context, NULL);
}
