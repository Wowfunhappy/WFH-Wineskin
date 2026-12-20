/* The module's own Vulkan implementation: the wined3d device, images' textures, swapchains, submission and presentation.
 * Licensed under the GNU LGPL version 2.1 or (at your option) any later version.
 *
 * A Vulkan device is a wined3d device of its own. Submitted command buffers are carried out on its immediate
 * context in submission order (gl_cmd.c); a present copies the swapchain image to the window's wined3d swapchain
 * and presents that. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include "vulkan_loader.h"
#include "winuser.h"
#include "wingdi.h"

WINE_DEFAULT_DEBUG_CHANNEL(vulkan);
WINE_DECLARE_DEBUG_CHANNEL(vulkan_perf);

static void perf_report(struct gl_vk_device *device)
{
    LARGE_INTEGER now, frequency;

    if (!TRACE_ON(vulkan_perf)) return;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);
    if (now.QuadPart - device->perf.last_report < frequency.QuadPart) return;
    TRACE_(vulkan_perf)("%u presents (%u ms), %u submits (%u ms), %u passes, %u draws, %u dispatches; uploads: %u buffers %u KiB, "
            "%u uniform ranges %u KiB (%u more kept), %u image regions %u KiB; read back: %u buffers %u KiB (%u for the program, %u for arguments, "
            "%u for uniforms, %u other; %u read on the way; %u ms), %u image regions; %u ms waiting for query results.\n",
            device->perf.presents, (unsigned int)(device->perf.present_ticks * 1000 / frequency.QuadPart), device->perf.submits,
            (unsigned int)(device->perf.submit_ticks * 1000 / frequency.QuadPart), device->perf.passes, device->perf.draws,
            device->perf.dispatches, device->perf.buffer_uploads, (unsigned int)(device->perf.buffer_upload_bytes >> 10),
            device->perf.uniform_uploads, (unsigned int)(device->perf.uniform_upload_bytes >> 10), device->perf.uniform_kept,
            device->perf.image_uploads,
            (unsigned int)(device->perf.image_upload_bytes >> 10), device->perf.buffer_readbacks,
            (unsigned int)(device->perf.readback_bytes >> 10), device->perf.readback_reasons[GL_VK_READ_PROGRAM],
            device->perf.readback_reasons[GL_VK_READ_ARGUMENTS], device->perf.readback_reasons[GL_VK_READ_UNIFORM],
            device->perf.readback_reasons[GL_VK_READ_OTHER], device->perf.async_reads,
            (unsigned int)(device->perf.readback_ticks * 1000 / frequency.QuadPart),
            device->perf.image_readbacks, (unsigned int)(device->perf.query_ticks * 1000 / frequency.QuadPart));
    memset(&device->perf, 0, sizeof(device->perf));
    device->perf.last_report = now.QuadPart;
}

static void STDMETHODCALLTYPE null_object_destroyed(void *parent)
{
}

static const struct wined3d_parent_ops null_parent_ops = {null_object_destroyed};

static void CDECL parent_wined3d_device_created(struct wined3d_device_parent *parent, struct wined3d_device *device)
{
}

static void CDECL parent_mode_changed(struct wined3d_device_parent *parent)
{
}

static void CDECL parent_activate(struct wined3d_device_parent *parent, BOOL activate)
{
}

static HRESULT CDECL parent_texture_sub_resource_created(struct wined3d_device_parent *device_parent, enum wined3d_resource_type type,
        struct wined3d_texture *texture, unsigned int sub_resource_idx, void **parent, const struct wined3d_parent_ops **parent_ops)
{
    *parent = NULL;
    *parent_ops = &null_parent_ops;
    return S_OK;
}

static const struct wined3d_device_parent_ops device_parent_ops =
{
    parent_wined3d_device_created,
    parent_mode_changed,
    parent_activate,
    parent_texture_sub_resource_created,
};

static void CDECL swapchain_windowed_state_changed(struct wined3d_swapchain_state_parent *parent, BOOL windowed)
{
}

static const struct wined3d_swapchain_state_parent_ops swapchain_state_parent_ops = {swapchain_windowed_state_changed};

static BOOL dump_trigger(const char *name, BOOL remove);

HRESULT gl_vk_device_init(struct gl_vk_device *device)
{
    static const enum wined3d_feature_level feature_levels[] = {WINED3D_FEATURE_LEVEL_11_1, WINED3D_FEATURE_LEVEL_11};
    struct gl_vk_physical_device *physical_device = device->physical_device;
    struct wined3d_swapchain_desc desc;
    HRESULT hr;

    device->device_parent.ops = &device_parent_ops;
    if (!(device->hidden_window = CreateWindowA("static", "Vulkan device", WS_DISABLED, 0, 0, 1, 1, NULL, NULL, NULL, NULL)))
        return E_FAIL;

    wined3d_mutex_lock();
    if (FAILED(hr = wined3d_device_create(physical_device->wined3d, physical_device->adapter, WINED3D_DEVICE_TYPE_HAL, NULL, 0, 4,
            feature_levels, ARRAY_SIZE(feature_levels), &device->device_parent, &device->wined3d_device)))
    {
        wined3d_mutex_unlock();
        ERR("No wined3d device, hr %#lx.\n", hr);
        DestroyWindow(device->hidden_window);
        return hr;
    }
    memset(&desc, 0, sizeof(desc));
    desc.swap_effect = WINED3D_SWAP_EFFECT_DISCARD;
    desc.device_window = device->hidden_window;
    desc.windowed = TRUE;
    desc.flags = WINED3D_SWAPCHAIN_IMPLICIT;
    desc.output = wined3d_adapter_get_output(physical_device->adapter, 0);
    if (FAILED(hr = wined3d_swapchain_create(device->wined3d_device, &desc, NULL, NULL, &null_parent_ops, &device->implicit_swapchain)))
    {
        ERR("No implicit swapchain, hr %#lx.\n", hr);
        wined3d_device_decref(device->wined3d_device);
        wined3d_mutex_unlock();
        DestroyWindow(device->hidden_window);
        return hr;
    }
    device->context = wined3d_device_get_immediate_context(device->wined3d_device);
    wined3d_mutex_unlock();
    /* <dump directory>\\trigger-start: the work before the first present is written out as a frame is. */
    if (dump_trigger("trigger-start", FALSE)) device->dump_frame = device->dump_start_frame = 1;
    return S_OK;
}

void gl_vk_device_cleanup(struct gl_vk_device *device)
{
    unsigned int i;

    wined3d_mutex_lock();
    for (i = 0; i < GL_VK_STAGE_COUNT; ++i)
    {
        unsigned int j;
        if (device->push_constant_buffers[i]) wined3d_buffer_decref(device->push_constant_buffers[i]);
        if (device->draw_parameter_buffers[i]) wined3d_buffer_decref(device->draw_parameter_buffers[i]);
        if (i == 0 && device->read_buffer) wined3d_buffer_decref(device->read_buffer);
        if (i == 0 && device->zero_arguments_view) wined3d_shader_resource_view_decref(device->zero_arguments_view);
        if (i == 0 && device->zero_arguments) wined3d_buffer_decref(device->zero_arguments);
        for (j = 0; j < ARRAY_SIZE(device->uniform_buffers[i]); ++j)
            if (device->uniform_buffers[i][j].buffer) wined3d_buffer_decref(device->uniform_buffers[i][j].buffer);
    }
    wined3d_swapchain_decref(device->implicit_swapchain);
    wined3d_device_decref(device->wined3d_device);
    wined3d_mutex_unlock();
    DestroyWindow(device->hidden_window);
}

/* Images. */

HRESULT gl_vk_image_create_texture(struct gl_vk_device *device, struct gl_vk_image *image)
{
    struct wined3d_resource_desc desc;
    VkFormatProperties properties;
    HRESULT hr;

    memset(&desc, 0, sizeof(desc));
    desc.resource_type = image->type == VK_IMAGE_TYPE_1D ? WINED3D_RTYPE_TEXTURE_1D
            : image->type == VK_IMAGE_TYPE_3D ? WINED3D_RTYPE_TEXTURE_3D : WINED3D_RTYPE_TEXTURE_2D;
    if ((desc.format = gl_vk_texture_format(image)) == WINED3DFMT_UNKNOWN) return E_INVALIDARG;
    desc.multisample_type = image->samples > 1 ? (enum wined3d_multisample_type)image->samples : WINED3D_MULTISAMPLE_NONE;
    desc.access = WINED3D_RESOURCE_ACCESS_GPU;
    desc.width = image->extent.width;
    desc.height = image->extent.height;
    desc.depth = image->extent.depth;
    if (image->flags & VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT) desc.usage |= WINED3DUSAGE_LEGACY_CUBEMAP;

    gl_vk_format_properties(device->physical_device, image->format, &properties);
    if (image->usage & (VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT))
        desc.bind_flags |= WINED3D_BIND_SHADER_RESOURCE;
    if (image->usage & VK_IMAGE_USAGE_STORAGE_BIT) desc.bind_flags |= WINED3D_BIND_UNORDERED_ACCESS;
    if (gl_vk_format_is_depth(image->format))
    {
        /* Clears and copies into a depth image are draws to it. */
        if (image->usage & (VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT))
            desc.bind_flags |= WINED3D_BIND_DEPTH_STENCIL;
    }
    else if ((image->usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT))
            && (properties.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT))
        desc.bind_flags |= WINED3D_BIND_RENDER_TARGET;

    wined3d_mutex_lock();
    hr = wined3d_texture_create(device->wined3d_device, &desc, image->layers, image->levels, 0, NULL, NULL, &null_parent_ops,
            &image->texture);
    wined3d_mutex_unlock();
    if (FAILED(hr))
        WARN("No texture for format %u, %ux%ux%u, %u levels, %u layers, %u samples, bind flags %#x: hr %#lx.\n", image->format,
                image->extent.width, image->extent.height, image->extent.depth, image->levels, image->layers, image->samples,
                desc.bind_flags, hr);
    return hr;
}

VkResult WINAPI gl_vkCreateImage(VkDevice handle, const VkImageCreateInfo *info, const VkAllocationCallbacks *allocator, VkImage *ret)
{
    struct gl_vk_image *image;

    if (!(image = calloc(1, sizeof(*image)))) return VK_ERROR_OUT_OF_HOST_MEMORY;
    image->type = info->imageType;
    image->format = info->format;
    image->extent = info->extent;
    image->levels = info->mipLevels;
    image->layers = info->arrayLayers;
    image->samples = info->samples;
    image->usage = info->usage;
    image->flags = info->flags;
    image->tiling = info->tiling;
    if (FAILED(gl_vk_image_create_texture(gl_vk_device(handle), image)))
    {
        gl_vk_log("vkCreateImage: no texture for format %u, type %u, %ux%ux%u, %u levels, %u layers, %u samples, usage %#x, flags %#x",
                info->format, info->imageType, info->extent.width, info->extent.height, info->extent.depth, info->mipLevels,
                info->arrayLayers, info->samples, info->usage, info->flags);
        free(image);
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    *ret = GL_VK_HANDLE(VkImage, image);
    return VK_SUCCESS;
}

void WINAPI gl_vkDestroyImage(VkDevice device, VkImage handle, const VkAllocationCallbacks *allocator)
{
    struct gl_vk_image *image = GL_VK_OBJECT(gl_vk_image, handle);

    if (!image) return;
    wined3d_mutex_lock();
    wined3d_texture_decref(image->texture);
    wined3d_mutex_unlock();
    free(image);
}

/* Swapchains. */

static void swapchain_destroy(struct gl_vk_swapchain *swapchain)
{
    uint32_t i;

    wined3d_mutex_lock();
    for (i = 0; i < swapchain->image_count; ++i)
        if (swapchain->images[i].texture) wined3d_texture_decref(swapchain->images[i].texture);
    if (swapchain->wined3d_swapchain) wined3d_swapchain_decref(swapchain->wined3d_swapchain);
    wined3d_mutex_unlock();
    free(swapchain);
}

VkResult WINAPI gl_vkCreateSwapchainKHR(VkDevice handle, const VkSwapchainCreateInfoKHR *info, const VkAllocationCallbacks *allocator, VkSwapchainKHR *ret)
{
    struct gl_vk_swapchain *swapchain, *old = GL_VK_OBJECT(gl_vk_swapchain, info->oldSwapchain);
    struct gl_vk_device *device = gl_vk_device(handle);
    struct wined3d_swapchain_desc desc;
    HRESULT hr;
    uint32_t i;

    gl_vk_log("vkCreateSwapchainKHR: %u images of %ux%u, format %u, colour space %u, usage %#x, present mode %u, flags %#x",
            info->minImageCount, info->imageExtent.width, info->imageExtent.height, info->imageFormat, info->imageColorSpace,
            info->imageUsage, info->presentMode, info->flags);
    if (!(swapchain = calloc(1, offsetof(struct gl_vk_swapchain, images[info->minImageCount])))) return VK_ERROR_OUT_OF_HOST_MEMORY;
    swapchain->device = device;
    swapchain->surface = GL_VK_OBJECT(gl_vk_surface, info->surface);
    swapchain->present_mode = info->presentMode;
    swapchain->image_count = info->minImageCount;
    swapchain->state_parent.ops = &swapchain_state_parent_ops;

    /* A window has one wined3d swapchain: the one the new swapchain replaces lets go of the window first. */
    if (old && old->wined3d_swapchain)
    {
        wined3d_mutex_lock();
        wined3d_swapchain_decref(old->wined3d_swapchain);
        old->wined3d_swapchain = NULL;
        wined3d_mutex_unlock();
    }

    memset(&desc, 0, sizeof(desc));
    desc.output = wined3d_adapter_get_output(device->physical_device->adapter, 0);
    desc.backbuffer_width = info->imageExtent.width;
    desc.backbuffer_height = info->imageExtent.height;
    desc.backbuffer_format = gl_vk_wined3d_format(info->imageFormat);
    desc.backbuffer_count = 1;
    desc.backbuffer_bind_flags = WINED3D_BIND_RENDER_TARGET;
    desc.swap_effect = WINED3D_SWAP_EFFECT_DISCARD;
    desc.device_window = swapchain->surface->window;
    desc.windowed = TRUE;
    wined3d_mutex_lock();
    hr = wined3d_swapchain_create(device->wined3d_device, &desc, &swapchain->state_parent, NULL, &null_parent_ops,
            &swapchain->wined3d_swapchain);
    wined3d_mutex_unlock();
    if (FAILED(hr))
    {
        ERR("No wined3d swapchain, hr %#lx.\n", hr);
        free(swapchain);
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    for (i = 0; i < swapchain->image_count; ++i)
    {
        struct gl_vk_image *image = &swapchain->images[i];
        image->type = VK_IMAGE_TYPE_2D;
        image->format = info->imageFormat;
        image->extent.width = info->imageExtent.width;
        image->extent.height = info->imageExtent.height;
        image->extent.depth = 1;
        image->levels = 1;
        image->layers = info->imageArrayLayers;
        image->samples = VK_SAMPLE_COUNT_1_BIT;
        /* The present reads the image. */
        image->usage = info->imageUsage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        if (FAILED(gl_vk_image_create_texture(device, image)))
        {
            swapchain_destroy(swapchain);
            return VK_ERROR_OUT_OF_DEVICE_MEMORY;
        }
    }
    *ret = GL_VK_HANDLE(VkSwapchainKHR, swapchain);
    return VK_SUCCESS;
}

void WINAPI gl_vkDestroySwapchainKHR(VkDevice device, VkSwapchainKHR handle, const VkAllocationCallbacks *allocator)
{
    if (handle) swapchain_destroy(GL_VK_OBJECT(gl_vk_swapchain, handle));
}

VkResult WINAPI gl_vkGetSwapchainImagesKHR(VkDevice device, VkSwapchainKHR handle, uint32_t *count, VkImage *images)
{
    struct gl_vk_swapchain *swapchain = GL_VK_OBJECT(gl_vk_swapchain, handle);
    uint32_t i, copy;

    if (!images)
    {
        *count = swapchain->image_count;
        return VK_SUCCESS;
    }
    copy = min(*count, swapchain->image_count);
    for (i = 0; i < copy; ++i) images[i] = GL_VK_HANDLE(VkImage, &swapchain->images[i]);
    *count = copy;
    return copy < swapchain->image_count ? VK_INCOMPLETE : VK_SUCCESS;
}

VkResult WINAPI gl_vkAcquireNextImageKHR(VkDevice device, VkSwapchainKHR handle, uint64_t timeout, VkSemaphore semaphore,
        VkFence fence, uint32_t *index)
{
    struct gl_vk_swapchain *swapchain = GL_VK_OBJECT(gl_vk_swapchain, handle);

    if (!swapchain->wined3d_swapchain) return VK_ERROR_OUT_OF_DATE_KHR;
    *index = swapchain->next;
    swapchain->next = (swapchain->next + 1) % swapchain->image_count;
    if (fence) InterlockedExchange(&GL_VK_OBJECT(gl_vk_sync, fence)->signaled, 1);
    return VK_SUCCESS;
}

/* WINESKIN_VK_DUMP=<directory>: when <directory>\trigger exists at a present, the trigger is deleted, that image is
 * written to <directory>\present.bmp, and during the frame that follows the first colour attachment of every render
 * pass is written to <directory>\pass-<number>.bmp when the pass ends. Pictures are 8 bits a channel, converted by a
 * blit; the wined3d lock is held. With <directory>\trigger-start there when a device is made, every frame is
 * written out from then on, until the file is removed: targets up to 64 texels wide only, named f<frame>-pass-... */
static char dump_directory[MAX_PATH];

void gl_vk_dump_texture(struct gl_vk_device *device, struct wined3d_texture *texture, unsigned int sub_resource, unsigned int width,
        unsigned int height, const char *name)
{
    RECT rect = {0, 0, width, height};
    struct wined3d_texture *converted, *staging;
    struct wined3d_resource_desc desc;
    struct wined3d_map_desc map;
    BITMAPFILEHEADER file_header;
    BITMAPINFOHEADER header;
    float low[4] = {1e30f, 1e30f, 1e30f, 1e30f}, high[4] = {-1e30f, -1e30f, -1e30f, -1e30f};
    double sum[4] = {0};
    char path[MAX_PATH + 64];
    unsigned char *row;
    DWORD written, x, y, c;
    HANDLE file;

    /* Through 32-bit floats, so that values above 1 and small ones show in the numbers. */
    memset(&desc, 0, sizeof(desc));
    desc.resource_type = WINED3D_RTYPE_TEXTURE_2D;
    desc.format = WINED3DFMT_R32G32B32A32_FLOAT;
    desc.access = WINED3D_RESOURCE_ACCESS_GPU;
    desc.bind_flags = WINED3D_BIND_RENDER_TARGET;
    desc.width = width;
    desc.height = height;
    desc.depth = 1;
    if (FAILED(wined3d_texture_create(device->wined3d_device, &desc, 1, 1, 0, NULL, NULL, &null_parent_ops, &converted))) return;
    desc.access = WINED3D_RESOURCE_ACCESS_CPU | WINED3D_RESOURCE_ACCESS_MAP_R | WINED3D_RESOURCE_ACCESS_MAP_W;
    desc.bind_flags = 0;
    if (FAILED(wined3d_texture_create(device->wined3d_device, &desc, 1, 1, 0, NULL, NULL, &null_parent_ops, &staging)))
    {
        wined3d_texture_decref(converted);
        return;
    }
    wined3d_device_context_blt(device->context, converted, 0, &rect, texture, sub_resource, &rect, 0, NULL, WINED3D_TEXF_POINT);
    wined3d_device_context_copy_sub_resource_region(device->context, wined3d_texture_get_resource(staging), 0, 0, 0, 0,
            wined3d_texture_get_resource(converted), 0, NULL, 0);
    if (SUCCEEDED(wined3d_device_context_map(device->context, wined3d_texture_get_resource(staging), 0, &map, NULL, WINED3D_MAP_READ))
            && (row = malloc(width * 4)))
    {
        snprintf(path, sizeof(path), "%s\\%s.bmp", dump_directory, name);
        file = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        memset(&file_header, 0, sizeof(file_header));
        memset(&header, 0, sizeof(header));
        file_header.bfType = 0x4d42;
        file_header.bfOffBits = sizeof(file_header) + sizeof(header);
        file_header.bfSize = file_header.bfOffBits + width * height * 4;
        header.biSize = sizeof(header);
        header.biWidth = width;
        header.biHeight = -(LONG)height;
        header.biPlanes = 1;
        header.biBitCount = 32;
        if (file != INVALID_HANDLE_VALUE)
        {
            WriteFile(file, &file_header, sizeof(file_header), &written, NULL);
            WriteFile(file, &header, sizeof(header), &written, NULL);
        }
        for (y = 0; y < height; ++y)
        {
            const float *texels = (const float *)((const char *)map.data + y * map.row_pitch);
            for (x = 0; x < width; ++x)
            {
                for (c = 0; c < 4; ++c)
                {
                    float v = texels[x * 4 + c];
                    if (v < low[c]) low[c] = v;
                    if (v > high[c]) high[c] = v;
                    sum[c] += v;
                    /* Blue, green, red in a .bmp; values above 1 are cut off. */
                    if (c < 3) row[x * 4 + 2 - c] = v <= 0.0f ? 0 : v >= 1.0f ? 255 : (unsigned char)(v * 255.0f + 0.5f);
                }
                row[x * 4 + 3] = 255;
            }
            if (file != INVALID_HANDLE_VALUE) WriteFile(file, row, width * 4, &written, NULL);
        }
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
        free(row);
        TRACE_(vulkan_perf)("%s: red %g..%g mean %g, green %g..%g mean %g, blue %g..%g mean %g, alpha %g..%g mean %g.\n", name,
                low[0], high[0], sum[0] / (width * height), low[1], high[1], sum[1] / (width * height), low[2], high[2],
                sum[2] / (width * height), low[3], high[3], sum[3] / (width * height));
        wined3d_device_context_unmap(device->context, wined3d_texture_get_resource(staging), 0);
    }
    wined3d_texture_decref(staging);
    wined3d_texture_decref(converted);
}

static float half_to_float(unsigned short h)
{
    unsigned int sign = h >> 15, exponent = (h >> 10) & 0x1f, mantissa = h & 0x3ff;
    float value;

    if (!exponent) value = mantissa / 1024.0f / 16384.0f;
    else if (exponent == 31) value = mantissa ? 0.0f : 65504.0f;
    else
    {
        int e = (int)exponent - 15;
        value = 1.0f + mantissa / 1024.0f;
        while (e > 0) { value *= 2.0f; --e; }
        while (e < 0) { value *= 0.5f; ++e; }
    }
    return sign ? -value : value;
}

void gl_vk_dump_slice(struct gl_vk_device *device, const struct gl_vk_image *image, unsigned int level, const char *name)
{
    unsigned int width = max(image->extent.width >> level, 1), height = max(image->extent.height >> level, 1), x, y, c;
    float low[4] = {1e30f, 1e30f, 1e30f, 1e30f}, high[4] = {-1e30f, -1e30f, -1e30f, -1e30f};
    struct wined3d_box box = {0, 0, width, height, 0, 1};
    struct wined3d_resource_desc desc;
    struct wined3d_texture *staging;
    struct wined3d_map_desc map;
    double sum[4] = {0};

    memset(&desc, 0, sizeof(desc));
    desc.resource_type = image->type == VK_IMAGE_TYPE_3D ? WINED3D_RTYPE_TEXTURE_3D : WINED3D_RTYPE_TEXTURE_2D;
    desc.format = gl_vk_image_format(image, image->format);
    desc.access = WINED3D_RESOURCE_ACCESS_CPU | WINED3D_RESOURCE_ACCESS_MAP_R | WINED3D_RESOURCE_ACCESS_MAP_W;
    desc.width = width;
    desc.height = height;
    desc.depth = 1;
    if (FAILED(wined3d_texture_create(device->wined3d_device, &desc, 1, 1, 0, NULL, NULL, &null_parent_ops, &staging))) return;
    wined3d_device_context_copy_sub_resource_region(device->context, wined3d_texture_get_resource(staging), 0, 0, 0, 0,
            wined3d_texture_get_resource(image->texture), level, &box, 0);
    if (SUCCEEDED(wined3d_device_context_map(device->context, wined3d_texture_get_resource(staging), 0, &map, NULL, WINED3D_MAP_READ)))
    {
        for (y = 0; y < height; ++y)
        {
            const unsigned char *row = (const unsigned char *)map.data + y * map.row_pitch;
            for (x = 0; x < width; ++x)
            {
                float v[4] = {0, 0, 0, 0};
                if (image->format == VK_FORMAT_A2B10G10R10_UNORM_PACK32)
                {
                    unsigned int p = ((const unsigned int *)row)[x];
                    v[0] = (p & 0x3ff) / 1023.0f; v[1] = ((p >> 10) & 0x3ff) / 1023.0f; v[2] = ((p >> 20) & 0x3ff) / 1023.0f; v[3] = (p >> 30) / 3.0f;
                }
                else if (image->format == VK_FORMAT_R16G16B16A16_SFLOAT)
                    for (c = 0; c < 4; ++c) v[c] = half_to_float(((const unsigned short *)row)[x * 4 + c]);
                else if (image->format == VK_FORMAT_R8_UINT) v[0] = row[x];
                else if (image->format == VK_FORMAT_R32G32_SFLOAT)
                    for (c = 0; c < 2; ++c) v[c] = ((const float *)row)[x * 2 + c];
                else for (c = 0; c < 4; ++c) v[c] = row[x * 4 + c] / 255.0f;
                for (c = 0; c < 4; ++c)
                {
                    if (v[c] < low[c]) low[c] = v[c];
                    if (v[c] > high[c]) high[c] = v[c];
                    sum[c] += v[c];
                }
            }
        }
        TRACE_(vulkan_perf)("%s (slice 0, format %u): red %g..%g mean %g, green %g..%g mean %g, blue %g..%g mean %g, alpha %g..%g mean %g.\n",
                name, image->format, low[0], high[0], sum[0] / (width * height), low[1], high[1], sum[1] / (width * height), low[2],
                high[2], sum[2] / (width * height), low[3], high[3], sum[3] / (width * height));
        wined3d_device_context_unmap(device->context, wined3d_texture_get_resource(staging), 0);
    }
    wined3d_texture_decref(staging);
}

/* A depth attachment's level 0: the depths as 32-bit floats, row after row, in <directory>\<name>.f32. */
void gl_vk_dump_depth(struct gl_vk_device *device, const struct gl_vk_image *image, const char *name)
{
    unsigned int width = image->extent.width, height = image->extent.height, x, y, covered = 0;
    struct wined3d_box box = {0, 0, width, height, 0, 1};
    struct wined3d_resource_desc desc;
    struct wined3d_texture *staging;
    struct wined3d_map_desc map;
    float low = 1e30f, high = -1e30f, *row;
    char path[MAX_PATH + 64];
    double sum = 0;
    DWORD written;
    HANDLE file;

    memset(&desc, 0, sizeof(desc));
    desc.resource_type = WINED3D_RTYPE_TEXTURE_2D;
    desc.format = gl_vk_image_format(image, image->format);
    desc.access = WINED3D_RESOURCE_ACCESS_CPU | WINED3D_RESOURCE_ACCESS_MAP_R | WINED3D_RESOURCE_ACCESS_MAP_W;
    desc.width = width;
    desc.height = height;
    desc.depth = 1;
    if (FAILED(wined3d_texture_create(device->wined3d_device, &desc, 1, 1, 0, NULL, NULL, &null_parent_ops, &staging))) return;
    wined3d_device_context_copy_sub_resource_region(device->context, wined3d_texture_get_resource(staging), 0, 0, 0, 0,
            wined3d_texture_get_resource(image->texture), 0, &box, 0);
    if (SUCCEEDED(wined3d_device_context_map(device->context, wined3d_texture_get_resource(staging), 0, &map, NULL, WINED3D_MAP_READ))
            && (row = malloc(width * sizeof(*row))))
    {
        snprintf(path, sizeof(path), "%s\\%s.f32", dump_directory, name);
        file = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        for (y = 0; y < height; ++y)
        {
            const unsigned char *texels = (const unsigned char *)map.data + y * map.row_pitch;
            for (x = 0; x < width; ++x)
            {
                float v;
                if (image->format == VK_FORMAT_D32_SFLOAT_S8_UINT) v = ((const float *)texels)[x * 2];
                else if (image->format == VK_FORMAT_D32_SFLOAT) v = ((const float *)texels)[x];
                else if (image->format == VK_FORMAT_D16_UNORM) v = ((const unsigned short *)texels)[x] / 65535.0f;
                else v = (((const unsigned int *)texels)[x] >> 8) / 16777215.0f;
                if (v < low) low = v;
                if (v > high) high = v;
                if (v != 0.0f && v != 1.0f) ++covered;
                sum += v;
                row[x] = v;
            }
            if (file != INVALID_HANDLE_VALUE) WriteFile(file, row, width * sizeof(*row), &written, NULL);
        }
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
        free(row);
        TRACE_(vulkan_perf)("%s (format %u, row pitch %u): depth %g..%g mean %g, %u of %u texels neither 0 nor 1.\n", name, image->format,
                map.row_pitch, low, high, sum / (width * height), covered, width * height);
        wined3d_device_context_unmap(device->context, wined3d_texture_get_resource(staging), 0);
    }
    wined3d_texture_decref(staging);
}

/* TRUE if "name" exists in the dump directory; "remove" deletes it. */
static BOOL dump_trigger(const char *name, BOOL remove)
{
    static LONG checked;
    char path[MAX_PATH + 32];

    if (!InterlockedExchange(&checked, 1) && !GetEnvironmentVariableA("WINESKIN_VK_DUMP", dump_directory, sizeof(dump_directory)))
        dump_directory[0] = 0;
    if (!dump_directory[0]) return FALSE;
    snprintf(path, sizeof(path), "%s\\%s", dump_directory, name);
    if (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES) return FALSE;
    if (remove) DeleteFileA(path);
    return TRUE;
}

void gl_vk_dump_uniform(UINT64 module_hash, unsigned int set, unsigned int binding, const void *data, unsigned int size)
{
    char path[MAX_PATH + 80];
    DWORD written;
    HANDLE file;

    snprintf(path, sizeof(path), "%s\\uniform-%016I64x-s%u-b%u.bin", dump_directory, module_hash, set, binding);
    if ((file = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL)) == INVALID_HANDLE_VALUE) return;
    WriteFile(file, data, size, &written, NULL);
    CloseHandle(file);
}

/* Writes <dump directory>\cap\<name>, unless it is there. */
void gl_vk_dump_file(const char *name, const void *data, SIZE_T size)
{
    char path[MAX_PATH + 160];
    DWORD written;
    HANDLE file;

    if (!dump_directory[0]) return;
    snprintf(path, sizeof(path), "%s\\cap", dump_directory);
    CreateDirectoryA(path, NULL);
    snprintf(path, sizeof(path), "%s\\cap\\%s", dump_directory, name);
    if ((file = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL)) == INVALID_HANDLE_VALUE) return;
    WriteFile(file, data, size, &written, NULL);
    CloseHandle(file);
}

static void dump_present(struct gl_vk_device *device, struct gl_vk_image *image)
{
    /* The capture from the device's start goes on, frame after frame, while trigger-start is there. */
    if (device->dump_start_frame && dump_trigger("trigger-start", FALSE))
    {
        ++device->dump_start_frame;
        device->dump_frame = 1;
        return;
    }
    device->dump_frame = device->dump_start_frame = 0;
    if (!dump_trigger("trigger", TRUE)) return;
    gl_vk_dump_texture(device, image->texture, 0, image->extent.width, image->extent.height, "present");
    device->dump_frame = 1;
    device->dump_draw = 0;
}

VkResult WINAPI gl_vkQueuePresentKHR(VkQueue handle, const VkPresentInfoKHR *info)
{
    struct gl_vk_device *device = ((struct gl_vk_queue *)handle)->device;
    VkResult result = VK_SUCCESS, r;
    LARGE_INTEGER start, end;
    uint32_t i;

    QueryPerformanceCounter(&start);
    for (i = 0; i < info->swapchainCount; ++i)
    {
        struct gl_vk_swapchain *swapchain = GL_VK_OBJECT(gl_vk_swapchain, info->pSwapchains[i]);
        struct gl_vk_image *image = &swapchain->images[info->pImageIndices[i]];
        RECT rect = {0, 0, image->extent.width, image->extent.height};

        image->used = TRUE;
        if (!swapchain->wined3d_swapchain) r = VK_ERROR_OUT_OF_DATE_KHR;
        else
        {
            wined3d_mutex_lock();
            dump_present(device, image);
            wined3d_device_context_blt(device->context, wined3d_swapchain_get_back_buffer(swapchain->wined3d_swapchain, 0), 0, &rect,
                    image->texture, 0, &rect, 0, NULL, WINED3D_TEXF_POINT);
            r = SUCCEEDED(wined3d_swapchain_present(swapchain->wined3d_swapchain, NULL, NULL, NULL,
                    swapchain->present_mode == VK_PRESENT_MODE_IMMEDIATE_KHR ? 0 : 1, 0)) ? VK_SUCCESS : VK_ERROR_DEVICE_LOST;
            wined3d_mutex_unlock();
        }
        if (info->pResults) info->pResults[i] = r;
        if (r) result = r;
    }
    QueryPerformanceCounter(&end);
    device->perf.present_ticks += end.QuadPart - start.QuadPart;
    ++device->perf.presents;
    perf_report(device);
    return result;
}

/* Submission. */

VkResult WINAPI gl_vkQueueSubmit(VkQueue handle, uint32_t count, const VkSubmitInfo *submits, VkFence fence)
{
    struct gl_vk_device *device = ((struct gl_vk_queue *)handle)->device;
    LARGE_INTEGER start, end;
    uint32_t i, j;

    QueryPerformanceCounter(&start);
    wined3d_mutex_lock();
    ++device->submit_serial;
    for (i = 0; i < count; ++i)
        for (j = 0; j < submits[i].commandBufferCount; ++j)
            gl_vk_command_buffer_execute(device, (struct gl_vk_command_buffer *)submits[i].pCommandBuffers[j]);
    gl_vk_buffers_read_ahead(device);
    wined3d_mutex_unlock();
    QueryPerformanceCounter(&end);
    device->perf.submit_ticks += end.QuadPart - start.QuadPart;
    ++device->perf.submits;
    if (fence)
    {
        /* A program that polls the fence before it reads what the GPU wrote finds the bytes fetched by then
         * (gl_vk_buffers_read_ahead()), and goes on with its frame meanwhile. */
        struct gl_vk_sync *sync = GL_VK_OBJECT(gl_vk_sync, fence);

        gl_vk_sync_settle(sync);
        InterlockedExchange(&sync->signaled, 0);
        InterlockedExchange(&sync->pending, 1);
        wined3d_device_signal_async(device->wined3d_device, &sync->signaled);
    }
    return VK_SUCCESS;
}
