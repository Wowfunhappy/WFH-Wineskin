/* The module's own Vulkan implementation: surfaces, memory, buffers, images, shader modules, layouts,
 * descriptor sets, render passes, pipelines, command pools and synchronisation objects.
 * Licensed under the GNU LGPL version 2.1 or (at your option) any later version.
 *
 * Devices, images' textures, swapchains and submission are in gl_device.c, recorded commands in gl_cmd.c. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include "vulkan_loader.h"
#include "winuser.h"

WINE_DEFAULT_DEBUG_CHANNEL(vulkan);

#define HANDLE_OF GL_VK_HANDLE
#define OBJECT_OF GL_VK_OBJECT

/* An object that has no state of its own yet: a distinct handle. */
static UINT64 plain_object(void)
{
    return (UINT_PTR)calloc(1, 8);
}

static VkResult enumerate(uint32_t *count, void *out, const void *items, uint32_t item_count, size_t size)
{
    uint32_t copy;

    if (!out)
    {
        *count = item_count;
        return VK_SUCCESS;
    }
    copy = min(*count, item_count);
    memcpy(out, items, copy * size);
    *count = copy;
    return copy < item_count ? VK_INCOMPLETE : VK_SUCCESS;
}

/* Surfaces and swapchains. */

VkResult WINAPI gl_vkCreateWin32SurfaceKHR(VkInstance instance, const VkWin32SurfaceCreateInfoKHR *info,
        const VkAllocationCallbacks *allocator, VkSurfaceKHR *ret)
{
    struct gl_vk_surface *surface;

    if (!(surface = calloc(1, sizeof(*surface)))) return VK_ERROR_OUT_OF_HOST_MEMORY;
    surface->window = info->hwnd;
    gl_vk_log("vkCreateWin32SurfaceKHR: window %p", info->hwnd);
    *ret = HANDLE_OF(VkSurfaceKHR, surface);
    return VK_SUCCESS;
}

void WINAPI gl_vkDestroySurfaceKHR(VkInstance instance, VkSurfaceKHR surface, const VkAllocationCallbacks *allocator)
{
    free(OBJECT_OF(gl_vk_surface, surface));
}

VkBool32 WINAPI gl_vkGetPhysicalDeviceWin32PresentationSupportKHR(VkPhysicalDevice device, uint32_t family)
{
    return !family;
}

VkResult WINAPI gl_vkGetPhysicalDeviceSurfaceSupportKHR(VkPhysicalDevice device, uint32_t family, VkSurfaceKHR surface, VkBool32 *supported)
{
    *supported = !family;
    return VK_SUCCESS;
}

VkResult WINAPI gl_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(VkPhysicalDevice device, VkSurfaceKHR handle, VkSurfaceCapabilitiesKHR *caps)
{
    struct gl_vk_surface *surface = OBJECT_OF(gl_vk_surface, handle);
    RECT rect;

    if (!GetClientRect(surface->window, &rect)) return VK_ERROR_SURFACE_LOST_KHR;
    memset(caps, 0, sizeof(*caps));
    caps->minImageCount = 2;
    caps->maxImageCount = 8;
    caps->currentExtent.width = rect.right - rect.left;
    caps->currentExtent.height = rect.bottom - rect.top;
    caps->minImageExtent = caps->maxImageExtent = caps->currentExtent;
    caps->maxImageArrayLayers = 1;
    caps->supportedTransforms = caps->currentTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    caps->supportedCompositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    caps->supportedUsageFlags = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT
            | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    return VK_SUCCESS;
}

VkResult WINAPI gl_vkGetPhysicalDeviceSurfaceFormatsKHR(VkPhysicalDevice device, VkSurfaceKHR surface, uint32_t *count, VkSurfaceFormatKHR *formats)
{
    static const VkSurfaceFormatKHR surface_formats[] =
    {
        {VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
        {VK_FORMAT_B8G8R8A8_SRGB, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
        {VK_FORMAT_R8G8B8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
        {VK_FORMAT_R8G8B8A8_SRGB, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
    };
    return enumerate(count, formats, surface_formats, ARRAY_SIZE(surface_formats), sizeof(*formats));
}

VkResult WINAPI gl_vkGetPhysicalDeviceSurfacePresentModesKHR(VkPhysicalDevice device, VkSurfaceKHR surface, uint32_t *count, VkPresentModeKHR *modes)
{
    static const VkPresentModeKHR present_modes[] = {VK_PRESENT_MODE_FIFO_KHR, VK_PRESENT_MODE_IMMEDIATE_KHR};
    return enumerate(count, modes, present_modes, ARRAY_SIZE(present_modes), sizeof(*modes));
}

/* Memory. */

VkResult WINAPI gl_vkAllocateMemory(VkDevice device, const VkMemoryAllocateInfo *info, const VkAllocationCallbacks *allocator, VkDeviceMemory *ret)
{
    struct gl_vk_memory *memory;

    if (!(memory = calloc(1, sizeof(*memory)))) return VK_ERROR_OUT_OF_HOST_MEMORY;
    memory->size = info->allocationSize;
    memory->type = info->memoryTypeIndex;
    memory->page_count = (info->allocationSize + 0xfff) >> 12;
    if (!(memory->stamps = calloc(memory->page_count, sizeof(*memory->stamps))))
    {
        free(memory);
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    if (!(memory->data = VirtualAlloc(NULL, info->allocationSize, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE)))
    {
        free(memory->stamps);
        free(memory);
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    *ret = HANDLE_OF(VkDeviceMemory, memory);
    return VK_SUCCESS;
}

void WINAPI gl_vkFreeMemory(VkDevice device, VkDeviceMemory handle, const VkAllocationCallbacks *allocator)
{
    struct gl_vk_memory *memory = OBJECT_OF(gl_vk_memory, handle);

    if (!memory) return;
    VirtualFree(memory->data, 0, MEM_RELEASE);
    free(memory->stamps);
    free(memory);
}

VkResult WINAPI gl_vkMapMemory(VkDevice device, VkDeviceMemory handle, VkDeviceSize offset, VkDeviceSize size, VkMemoryMapFlags flags, void **data)
{
    struct gl_vk_memory *memory = OBJECT_OF(gl_vk_memory, handle);

    if (!memory->type) return VK_ERROR_MEMORY_MAP_FAILED;
    *data = (char *)memory->data + offset;
    return VK_SUCCESS;
}

void WINAPI gl_vkUnmapMemory(VkDevice device, VkDeviceMemory memory)
{
}

VkResult WINAPI gl_vkFlushMappedMemoryRanges(VkDevice device, uint32_t count, const VkMappedMemoryRange *ranges)
{
    return VK_SUCCESS;
}

VkResult WINAPI gl_vkInvalidateMappedMemoryRanges(VkDevice device, uint32_t count, const VkMappedMemoryRange *ranges)
{
    return VK_SUCCESS;
}

void WINAPI gl_vkGetDeviceMemoryCommitment(VkDevice device, VkDeviceMemory handle, VkDeviceSize *committed)
{
    *committed = OBJECT_OF(gl_vk_memory, handle)->size;
}

/* Buffers. */

VkResult WINAPI gl_vkCreateBuffer(VkDevice device, const VkBufferCreateInfo *info, const VkAllocationCallbacks *allocator, VkBuffer *ret)
{
    struct gl_vk_buffer *buffer;

    if (!(buffer = calloc(1, sizeof(*buffer)))) return VK_ERROR_OUT_OF_HOST_MEMORY;
    buffer->size = info->size;
    buffer->usage = info->usage;
    *ret = HANDLE_OF(VkBuffer, buffer);
    return VK_SUCCESS;
}

void WINAPI gl_vkDestroyBuffer(VkDevice device, VkBuffer handle, const VkAllocationCallbacks *allocator)
{
    struct gl_vk_buffer *buffer = OBJECT_OF(gl_vk_buffer, handle);

    if (!buffer) return;
    gl_vk_buffer_forget(buffer);
    wined3d_mutex_lock();
    gl_vk_buffer_release_views(buffer);
    if (buffer->wined3d_buffer) wined3d_buffer_decref(buffer->wined3d_buffer);
    wined3d_mutex_unlock();
    free(buffer);
}

void WINAPI gl_vkGetBufferMemoryRequirements(VkDevice device, VkBuffer handle, VkMemoryRequirements *requirements)
{
    struct gl_vk_buffer *buffer = OBJECT_OF(gl_vk_buffer, handle);

    requirements->alignment = 256;
    requirements->size = (buffer->size + 255) & ~(VkDeviceSize)255;
    requirements->memoryTypeBits = 3;
}

void WINAPI gl_vkGetBufferMemoryRequirements2(VkDevice device, const VkBufferMemoryRequirementsInfo2 *info, VkMemoryRequirements2 *requirements)
{
    VkMemoryDedicatedRequirements *dedicated;

    gl_vkGetBufferMemoryRequirements(device, info->buffer, &requirements->memoryRequirements);
    if ((dedicated = (void *)gl_vk_find_struct(requirements->pNext, VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS)))
        dedicated->prefersDedicatedAllocation = dedicated->requiresDedicatedAllocation = VK_FALSE;
}

VkResult WINAPI gl_vkBindBufferMemory(VkDevice device, VkBuffer handle, VkDeviceMemory memory, VkDeviceSize offset)
{
    struct gl_vk_buffer *buffer = OBJECT_OF(gl_vk_buffer, handle);

    buffer->memory = OBJECT_OF(gl_vk_memory, memory);
    buffer->offset = offset;
    return VK_SUCCESS;
}

VkResult WINAPI gl_vkBindBufferMemory2(VkDevice device, uint32_t count, const VkBindBufferMemoryInfo *infos)
{
    uint32_t i;

    for (i = 0; i < count; ++i) gl_vkBindBufferMemory(device, infos[i].buffer, infos[i].memory, infos[i].memoryOffset);
    return VK_SUCCESS;
}

/* Images. */

VkResult WINAPI gl_vkGetPhysicalDeviceImageFormatProperties(VkPhysicalDevice handle, VkFormat format, VkImageType type,
        VkImageTiling tiling, VkImageUsageFlags usage, VkImageCreateFlags flags, VkImageFormatProperties *properties)
{
    struct gl_vk_physical_device *device = gl_vk_physical_device(handle);
    VkFormatFeatureFlags features, needed = 0;
    VkFormatProperties format_properties;
    uint32_t size;

    memset(properties, 0, sizeof(*properties));
    gl_vk_format_properties(device, format, &format_properties);
    features = tiling == VK_IMAGE_TILING_LINEAR ? format_properties.linearTilingFeatures : format_properties.optimalTilingFeatures;
    if (usage & VK_IMAGE_USAGE_SAMPLED_BIT) needed |= VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
    if (usage & VK_IMAGE_USAGE_STORAGE_BIT) needed |= VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT;
    if (usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) needed |= VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT;
    if (usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) needed |= VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT;
    if (usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) needed |= VK_FORMAT_FEATURE_TRANSFER_SRC_BIT;
    if (usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT) needed |= VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    if (!features || (features & needed) != needed
            || (flags & (VK_IMAGE_CREATE_SPARSE_BINDING_BIT | VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT | VK_IMAGE_CREATE_SPARSE_ALIASED_BIT))
            || (tiling == VK_IMAGE_TILING_LINEAR && type != VK_IMAGE_TYPE_2D))
    {
        gl_vk_log("query: image format %u type %u tiling %u usage %#x flags %#x: not supported", format, type, tiling, usage, flags);
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }

    size = type == VK_IMAGE_TYPE_3D ? 2048 : 16384;
    properties->maxExtent.width = size;
    properties->maxExtent.height = type == VK_IMAGE_TYPE_1D ? 1 : size;
    properties->maxExtent.depth = type == VK_IMAGE_TYPE_3D ? size : 1;
    properties->maxMipLevels = tiling == VK_IMAGE_TILING_LINEAR ? 1 : (type == VK_IMAGE_TYPE_3D ? 12 : 15);
    properties->maxArrayLayers = type == VK_IMAGE_TYPE_3D || tiling == VK_IMAGE_TILING_LINEAR ? 1 : 2048;
    properties->sampleCounts = VK_SAMPLE_COUNT_1_BIT;
    if (type == VK_IMAGE_TYPE_2D && tiling == VK_IMAGE_TILING_OPTIMAL && !(flags & VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT)
            && (features & (VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT))
            && !(usage & VK_IMAGE_USAGE_STORAGE_BIT))
        properties->sampleCounts |= VK_SAMPLE_COUNT_2_BIT | VK_SAMPLE_COUNT_4_BIT | VK_SAMPLE_COUNT_8_BIT;
    properties->maxResourceSize = (VkDeviceSize)1 << 31;
    return VK_SUCCESS;
}

VkResult WINAPI gl_vkGetPhysicalDeviceImageFormatProperties2(VkPhysicalDevice device, const VkPhysicalDeviceImageFormatInfo2 *info,
        VkImageFormatProperties2 *properties)
{
    gl_vk_log_chain("query: vkGetPhysicalDeviceImageFormatProperties2 (in)", info->pNext);
    return gl_vkGetPhysicalDeviceImageFormatProperties(device, info->format, info->type, info->tiling, info->usage, info->flags,
            &properties->imageFormatProperties);
}

VkResult WINAPI gl_vkGetPhysicalDeviceImageFormatProperties2KHR(VkPhysicalDevice device, const VkPhysicalDeviceImageFormatInfo2 *info,
        VkImageFormatProperties2 *properties)
{
    return gl_vkGetPhysicalDeviceImageFormatProperties2(device, info, properties);
}

void WINAPI gl_vkGetPhysicalDeviceSparseImageFormatProperties(VkPhysicalDevice device, VkFormat format, VkImageType type,
        VkSampleCountFlagBits samples, VkImageUsageFlags usage, VkImageTiling tiling, uint32_t *count, VkSparseImageFormatProperties *properties)
{
    *count = 0;
}

void WINAPI gl_vkGetPhysicalDeviceSparseImageFormatProperties2(VkPhysicalDevice device, const VkPhysicalDeviceSparseImageFormatInfo2 *info,
        uint32_t *count, VkSparseImageFormatProperties2 *properties)
{
    *count = 0;
}

void WINAPI gl_vkGetImageSparseMemoryRequirements2(VkDevice device, const VkImageSparseMemoryRequirementsInfo2 *info, uint32_t *count,
        VkSparseImageMemoryRequirements2 *requirements)
{
    *count = 0;
}

/* No buffer, fence or semaphore can be exported or imported: no handle type has a feature. */
void WINAPI gl_vkGetPhysicalDeviceExternalBufferProperties(VkPhysicalDevice device, const VkPhysicalDeviceExternalBufferInfo *info,
        VkExternalBufferProperties *properties)
{
    memset(&properties->externalMemoryProperties, 0, sizeof(properties->externalMemoryProperties));
}

void WINAPI gl_vkGetPhysicalDeviceExternalFenceProperties(VkPhysicalDevice device, const VkPhysicalDeviceExternalFenceInfo *info,
        VkExternalFenceProperties *properties)
{
    properties->exportFromImportedHandleTypes = 0;
    properties->compatibleHandleTypes = 0;
    properties->externalFenceFeatures = 0;
}

void WINAPI gl_vkGetPhysicalDeviceExternalSemaphoreProperties(VkPhysicalDevice device, const VkPhysicalDeviceExternalSemaphoreInfo *info,
        VkExternalSemaphoreProperties *properties)
{
    properties->exportFromImportedHandleTypes = 0;
    properties->compatibleHandleTypes = 0;
    properties->externalSemaphoreFeatures = 0;
}

/* One device in its group: memory is its own for every use. */
void WINAPI gl_vkGetDeviceGroupPeerMemoryFeatures(VkDevice device, uint32_t heap, uint32_t local, uint32_t remote,
        VkPeerMemoryFeatureFlags *features)
{
    *features = VK_PEER_MEMORY_FEATURE_COPY_SRC_BIT | VK_PEER_MEMORY_FEATURE_COPY_DST_BIT | VK_PEER_MEMORY_FEATURE_GENERIC_SRC_BIT
            | VK_PEER_MEMORY_FEATURE_GENERIC_DST_BIT;
}

/* Command pools keep no memory of their own to give back. */
void WINAPI gl_vkTrimCommandPool(VkDevice device, VkCommandPool pool, VkCommandPoolTrimFlags flags)
{
}

/* The bytes of one level of one layer, and of a row, as wined3d lays the format out. */
static VkDeviceSize image_level_size(struct gl_vk_device *device, const struct gl_vk_image *image, uint32_t level, unsigned int *row_pitch)
{
    unsigned int width = max(image->extent.width >> level, 1), height = max(image->extent.height >> level, 1);
    unsigned int depth = max(image->extent.depth >> level, 1), pitch, rows = height;
    enum wined3d_format_id format = gl_vk_image_format(image, image->format);

    pitch = wined3d_calculate_format_pitch(device->physical_device->adapter, format, width);
    if (image->format >= VK_FORMAT_BC1_RGB_UNORM_BLOCK && image->format <= VK_FORMAT_BC7_SRGB_BLOCK) rows = (height + 3) / 4;
    if (row_pitch) *row_pitch = pitch;
    return (VkDeviceSize)pitch * rows * depth;
}

void WINAPI gl_vkGetImageMemoryRequirements(VkDevice handle, VkImage image_handle, VkMemoryRequirements *requirements)
{
    struct gl_vk_image *image = OBJECT_OF(gl_vk_image, image_handle);
    struct gl_vk_device *device = gl_vk_device(handle);
    VkDeviceSize size = 0;
    uint32_t level;

    for (level = 0; level < image->levels; ++level) size += image_level_size(device, image, level, NULL);
    size *= image->layers * image->samples;
    requirements->alignment = 4096;
    requirements->size = (size + 4095) & ~(VkDeviceSize)4095;
    /* A linear image is laid out in memory the program maps; others are the device's own. */
    requirements->memoryTypeBits = image->tiling == VK_IMAGE_TILING_LINEAR ? 2 : 3;
}

void WINAPI gl_vkGetImageMemoryRequirements2(VkDevice device, const VkImageMemoryRequirementsInfo2 *info, VkMemoryRequirements2 *requirements)
{
    VkMemoryDedicatedRequirements *dedicated;

    gl_vkGetImageMemoryRequirements(device, info->image, &requirements->memoryRequirements);
    if ((dedicated = (void *)gl_vk_find_struct(requirements->pNext, VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS)))
        dedicated->prefersDedicatedAllocation = dedicated->requiresDedicatedAllocation = VK_FALSE;
}

void WINAPI gl_vkGetImageSparseMemoryRequirements(VkDevice device, VkImage image, uint32_t *count, VkSparseImageMemoryRequirements *requirements)
{
    *count = 0;
}

void WINAPI gl_vkGetImageSubresourceLayout(VkDevice handle, VkImage image_handle, const VkImageSubresource *subresource, VkSubresourceLayout *layout)
{
    struct gl_vk_image *image = OBJECT_OF(gl_vk_image, image_handle);
    struct gl_vk_device *device = gl_vk_device(handle);
    unsigned int row_pitch;
    VkDeviceSize size, layer_size = 0;
    uint32_t level;

    for (level = 0; level < image->levels; ++level) layer_size += image_level_size(device, image, level, NULL);
    layout->offset = layer_size * subresource->arrayLayer;
    for (level = 0; level < subresource->mipLevel; ++level) layout->offset += image_level_size(device, image, level, NULL);
    size = image_level_size(device, image, subresource->mipLevel, &row_pitch);
    layout->size = size;
    layout->rowPitch = row_pitch;
    layout->arrayPitch = layer_size;
    layout->depthPitch = size / max(image->extent.depth >> subresource->mipLevel, 1);
}

VkResult WINAPI gl_vkBindImageMemory(VkDevice device, VkImage handle, VkDeviceMemory memory, VkDeviceSize offset)
{
    struct gl_vk_image *image = OBJECT_OF(gl_vk_image, handle);

    image->memory = OBJECT_OF(gl_vk_memory, memory);
    image->offset = offset;
    return VK_SUCCESS;
}

VkResult WINAPI gl_vkBindImageMemory2(VkDevice device, uint32_t count, const VkBindImageMemoryInfo *infos)
{
    uint32_t i;

    for (i = 0; i < count; ++i) gl_vkBindImageMemory(device, infos[i].image, infos[i].memory, infos[i].memoryOffset);
    return VK_SUCCESS;
}

/* Objects that are a handle until rendering reads them. */
#define PLAIN_OBJECT(name, type, info_type) \
VkResult WINAPI gl_vkCreate##name(VkDevice device, const info_type *info, const VkAllocationCallbacks *allocator, type *ret) \
{ \
    return (*ret = HANDLE_OF(type, plain_object())) ? VK_SUCCESS : VK_ERROR_OUT_OF_HOST_MEMORY; \
} \
void WINAPI gl_vkDestroy##name(VkDevice device, type object, const VkAllocationCallbacks *allocator) \
{ \
    free((void *)(UINT_PTR)object); \
}

PLAIN_OBJECT(Semaphore, VkSemaphore, VkSemaphoreCreateInfo)

/* Layouts, descriptor sets, render passes and pipelines. */

VkResult WINAPI gl_vkCreatePipelineLayout(VkDevice device, const VkPipelineLayoutCreateInfo *info,
        const VkAllocationCallbacks *allocator, VkPipelineLayout *ret)
{
    uint32_t i;

    if (!(*ret = HANDLE_OF(VkPipelineLayout, plain_object()))) return VK_ERROR_OUT_OF_HOST_MEMORY;
    if (gl_vk_logging)
    {
        gl_vk_log("pipeline layout %p: %u sets, %u push constant ranges", (void *)(UINT_PTR)*ret, info->setLayoutCount, info->pushConstantRangeCount);
        for (i = 0; i < info->setLayoutCount; ++i) gl_vk_log("  set %u: layout %p", i, (void *)(UINT_PTR)info->pSetLayouts[i]);
        for (i = 0; i < info->pushConstantRangeCount; ++i)
            gl_vk_log("  push constants: stages %#x, offset %u, size %u", info->pPushConstantRanges[i].stageFlags,
                    info->pPushConstantRanges[i].offset, info->pPushConstantRanges[i].size);
    }
    return VK_SUCCESS;
}

void WINAPI gl_vkDestroyPipelineLayout(VkDevice device, VkPipelineLayout layout, const VkAllocationCallbacks *allocator)
{
    free((void *)(UINT_PTR)layout);
}

/* Pipeline caches hold nothing: their data is the header alone. */

VkResult WINAPI gl_vkCreatePipelineCache(VkDevice device, const VkPipelineCacheCreateInfo *info, const VkAllocationCallbacks *allocator, VkPipelineCache *ret)
{
    return (*ret = HANDLE_OF(VkPipelineCache, plain_object())) ? VK_SUCCESS : VK_ERROR_OUT_OF_HOST_MEMORY;
}

void WINAPI gl_vkDestroyPipelineCache(VkDevice device, VkPipelineCache cache, const VkAllocationCallbacks *allocator)
{
    free((void *)(UINT_PTR)cache);
}

VkResult WINAPI gl_vkGetPipelineCacheData(VkDevice handle, VkPipelineCache cache, size_t *size, void *data)
{
    struct gl_vk_physical_device *physical_device = gl_vk_device(handle)->physical_device;
    VkPipelineCacheHeaderVersionOne header;

    if (!data)
    {
        *size = sizeof(header);
        return VK_SUCCESS;
    }
    if (*size < sizeof(header))
    {
        *size = 0;
        return VK_INCOMPLETE;
    }
    memset(&header, 0, sizeof(header));
    header.headerSize = sizeof(header);
    header.headerVersion = VK_PIPELINE_CACHE_HEADER_VERSION_ONE;
    header.vendorID = physical_device->identifier.vendor_id;
    header.deviceID = physical_device->identifier.device_id;
    memcpy(header.pipelineCacheUUID, &physical_device->identifier.device_uuid, min(sizeof(header.pipelineCacheUUID), sizeof(GUID)));
    memcpy(data, &header, sizeof(header));
    *size = sizeof(header);
    return VK_SUCCESS;
}

VkResult WINAPI gl_vkMergePipelineCaches(VkDevice device, VkPipelineCache dst, uint32_t count, const VkPipelineCache *src)
{
    return VK_SUCCESS;
}

/* Command pools and buffers. */

VkResult WINAPI gl_vkCreateCommandPool(VkDevice device, const VkCommandPoolCreateInfo *info, const VkAllocationCallbacks *allocator, VkCommandPool *ret)
{
    struct gl_vk_command_pool *pool;

    if (!(pool = calloc(1, sizeof(*pool)))) return VK_ERROR_OUT_OF_HOST_MEMORY;
    list_init(&pool->buffers);
    *ret = HANDLE_OF(VkCommandPool, pool);
    return VK_SUCCESS;
}

/* Fences and events; queues. */

VkResult WINAPI gl_vkCreateFence(VkDevice device, const VkFenceCreateInfo *info, const VkAllocationCallbacks *allocator, VkFence *ret)
{
    struct gl_vk_sync *fence;

    if (!(fence = calloc(1, sizeof(*fence)))) return VK_ERROR_OUT_OF_HOST_MEMORY;
    fence->signaled = !!(info->flags & VK_FENCE_CREATE_SIGNALED_BIT);
    *ret = HANDLE_OF(VkFence, fence);
    return VK_SUCCESS;
}

void gl_vk_sync_settle(struct gl_vk_sync *sync)
{
    if (!sync || !InterlockedCompareExchange(&sync->pending, 0, 0)) return;
    while (!InterlockedCompareExchange(&sync->signaled, 1, 1)) Sleep(0);
    InterlockedExchange(&sync->pending, 0);
}

void gl_vk_device_wait_idle(struct gl_vk_device *device)
{
    LONG done = 0;

    wined3d_device_signal_async(device->wined3d_device, &done);
    while (!InterlockedCompareExchange(&done, 1, 1)) Sleep(0);
}

void WINAPI gl_vkDestroyFence(VkDevice device, VkFence fence, const VkAllocationCallbacks *allocator)
{
    gl_vk_sync_settle(OBJECT_OF(gl_vk_sync, fence));
    free(OBJECT_OF(gl_vk_sync, fence));
}

VkResult WINAPI gl_vkGetFenceStatus(VkDevice device, VkFence fence)
{
    return OBJECT_OF(gl_vk_sync, fence)->signaled ? VK_SUCCESS : VK_NOT_READY;
}

VkResult WINAPI gl_vkResetFences(VkDevice device, uint32_t count, const VkFence *fences)
{
    uint32_t i;

    for (i = 0; i < count; ++i)
    {
        gl_vk_sync_settle(OBJECT_OF(gl_vk_sync, fences[i]));
        InterlockedExchange(&OBJECT_OF(gl_vk_sync, fences[i])->signaled, 0);
    }
    return VK_SUCCESS;
}

VkResult WINAPI gl_vkWaitForFences(VkDevice device, uint32_t count, const VkFence *fences, VkBool32 wait_all, uint64_t timeout)
{
    LARGE_INTEGER start, now, frequency;
    uint32_t i, signaled;

    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&start);
    for (;;)
    {
        for (i = 0, signaled = 0; i < count; ++i)
            signaled += !!InterlockedCompareExchange(&OBJECT_OF(gl_vk_sync, fences[i])->signaled, 1, 1);
        if (signaled == count || (signaled && !wait_all)) return VK_SUCCESS;
        QueryPerformanceCounter(&now);
        if ((double)(now.QuadPart - start.QuadPart) * 1e9 / frequency.QuadPart >= (double)timeout) return VK_TIMEOUT;
        /* The command thread is seldom more than a few milliseconds behind: the wait gives up the processor and
         * looks again at once. */
        Sleep(0);
    }
}

VkResult WINAPI gl_vkCreateEvent(VkDevice device, const VkEventCreateInfo *info, const VkAllocationCallbacks *allocator, VkEvent *ret)
{
    struct gl_vk_sync *event;

    if (!(event = calloc(1, sizeof(*event)))) return VK_ERROR_OUT_OF_HOST_MEMORY;
    *ret = HANDLE_OF(VkEvent, event);
    return VK_SUCCESS;
}

void WINAPI gl_vkDestroyEvent(VkDevice device, VkEvent event, const VkAllocationCallbacks *allocator)
{
    free(OBJECT_OF(gl_vk_sync, event));
}

VkResult WINAPI gl_vkGetEventStatus(VkDevice device, VkEvent event)
{
    return OBJECT_OF(gl_vk_sync, event)->signaled ? VK_EVENT_SET : VK_EVENT_RESET;
}

VkResult WINAPI gl_vkSetEvent(VkDevice device, VkEvent event)
{
    InterlockedExchange(&OBJECT_OF(gl_vk_sync, event)->signaled, 1);
    return VK_SUCCESS;
}

VkResult WINAPI gl_vkResetEvent(VkDevice device, VkEvent event)
{
    InterlockedExchange(&OBJECT_OF(gl_vk_sync, event)->signaled, 0);
    return VK_SUCCESS;
}

VkResult WINAPI gl_vkQueueWaitIdle(VkQueue queue)
{
    gl_vk_device_wait_idle(((struct gl_vk_queue *)queue)->device);
    return VK_SUCCESS;
}

/* Query pools. */

VkResult WINAPI gl_vkCreateQueryPool(VkDevice device, const VkQueryPoolCreateInfo *info, const VkAllocationCallbacks *allocator, VkQueryPool *ret)
{
    struct gl_vk_query_pool *pool;

    if (!(pool = calloc(1, sizeof(*pool)))) return VK_ERROR_OUT_OF_HOST_MEMORY;
    pool->type = info->queryType;
    pool->count = info->queryCount;
    pool->values = calloc(max(info->queryCount, 1), sizeof(*pool->values));
    pool->available = calloc(max(info->queryCount, 1), sizeof(*pool->available));
    if (!pool->values || !pool->available)
    {
        free(pool->values);
        free(pool->available);
        free(pool);
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    pool->queries = calloc(max(info->queryCount, 1), sizeof(*pool->queries));
    pool->issued = calloc(max(info->queryCount, 1), sizeof(*pool->issued));
    pool->device = gl_vk_device(device);
    if (info->queryType != VK_QUERY_TYPE_TIMESTAMP && info->queryType != VK_QUERY_TYPE_OCCLUSION)
    {
        static LONG reported;
        if (!InterlockedExchange(&reported, 1)) FIXME("Queries of type %u are not implemented; they stay unavailable.\n", info->queryType);
    }
    *ret = HANDLE_OF(VkQueryPool, pool);
    return VK_SUCCESS;
}

void WINAPI gl_vkDestroyQueryPool(VkDevice device, VkQueryPool handle, const VkAllocationCallbacks *allocator)
{
    struct gl_vk_query_pool *pool = OBJECT_OF(gl_vk_query_pool, handle);

    uint32_t i;

    if (!pool) return;
    if (pool->queries)
    {
        wined3d_mutex_lock();
        for (i = 0; i < pool->count; ++i)
            if (pool->queries[i]) wined3d_query_decref(pool->queries[i]);
        wined3d_mutex_unlock();
    }
    free(pool->queries);
    free(pool->issued);
    free(pool->values);
    free(pool->available);
    free(pool);
}

/* Writes the results of queries as vkGetQueryPoolResults() and vkCmdCopyQueryPoolResults() lay them out. */
VkResult gl_vk_query_results(struct gl_vk_query_pool *pool, uint32_t first, uint32_t count, SIZE_T size, void *data,
        VkDeviceSize stride, VkQueryResultFlags flags)
{
    SIZE_T word = flags & VK_QUERY_RESULT_64_BIT ? 8 : 4, need = word * (flags & VK_QUERY_RESULT_WITH_AVAILABILITY_BIT ? 2 : 1);
    VkResult result = VK_SUCCESS;
    char *out = data;
    uint32_t i;

    for (i = 0; i < count && first + i < pool->count; ++i, out += stride)
    {
        BOOL available;

        /* An occlusion query that was ended has its result when wined3d has it; a caller that waits gets it. */
        if (pool->issued && pool->issued[first + i] && !pool->available[first + i] && pool->queries[first + i])
        {
            LARGE_INTEGER start, stop;
            UINT64 samples = 0;
            HRESULT hr;

            QueryPerformanceCounter(&start);
            wined3d_mutex_lock();
            while ((hr = wined3d_query_get_data(pool->queries[first + i], &samples, sizeof(samples), WINED3DGETDATA_FLUSH)) == S_FALSE
                    && (flags & VK_QUERY_RESULT_WAIT_BIT))
            {
                wined3d_mutex_unlock();
                Sleep(0);
                wined3d_mutex_lock();
            }
            wined3d_mutex_unlock();
            QueryPerformanceCounter(&stop);
            if (pool->device) pool->device->perf.query_ticks += stop.QuadPart - start.QuadPart;
            if (hr == S_OK)
            {
                pool->values[first + i] = samples;
                pool->available[first + i] = TRUE;
            }
        }
        available = pool->available[first + i];

        if ((SIZE_T)(out - (char *)data) + need > size) break;
        if (available || (flags & VK_QUERY_RESULT_PARTIAL_BIT))
        {
            if (word == 8) *(UINT64 *)out = pool->values[first + i];
            else *(UINT32 *)out = pool->values[first + i];
        }
        if (flags & VK_QUERY_RESULT_WITH_AVAILABILITY_BIT)
        {
            if (word == 8) ((UINT64 *)out)[1] = available;
            else ((UINT32 *)out)[1] = available;
        }
        else if (!available) result = VK_NOT_READY;
    }
    return result;
}

VkResult WINAPI gl_vkGetQueryPoolResults(VkDevice device, VkQueryPool pool, uint32_t first, uint32_t count, size_t size, void *data,
        VkDeviceSize stride, VkQueryResultFlags flags)
{
    return gl_vk_query_results(OBJECT_OF(gl_vk_query_pool, pool), first, count, size, data, stride, flags);
}
