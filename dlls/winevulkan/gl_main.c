/* The module's own Vulkan implementation: instances, the physical device and its answers, devices, and the log.
 * Licensed under the GNU LGPL version 2.1 or (at your option) any later version.
 *
 * WINESKIN_VK=1 offers the implementation to programs when the host has no Vulkan driver.
 * WINESKIN_VK_LOG=<directory> writes what a program asks for to <directory>\vk-<process id>.log. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include "vulkan_loader.h"
#include "winreg.h"

WINE_DEFAULT_DEBUG_CHANNEL(vulkan);

BOOL gl_vk_active, gl_vk_logging;
static HANDLE log_file = INVALID_HANDLE_VALUE;
static CRITICAL_SECTION log_cs = {NULL, -1, 0, 0, 0, 0};

/* Whether the implementation is offered: when Vulkan is on (see wined3d_api_enabled()). WINESKIN_VK decides instead
 * when it is set, for tests: 1 offers it, 0 does not. */
BOOL gl_vk_init(void)
{
    char value[MAX_PATH], path[MAX_PATH + 32];
    DWORD len;

    if (GetEnvironmentVariableA("WINESKIN_VK", value, sizeof(value)) == 1 && (value[0] == '0' || value[0] == '1'))
    {
        if (value[0] == '0') return FALSE;
    }
    else if (!wined3d_api_enabled(WINED3D_API_VULKAN)) return FALSE;
    if ((len = GetEnvironmentVariableA("WINESKIN_VK_LOG", value, sizeof(value))) && len < sizeof(value))
    {
        snprintf(path, sizeof(path), "%s\\vk-%04lx.log", value, GetCurrentProcessId());
        log_file = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (log_file == INVALID_HANDLE_VALUE) ERR("Cannot write %s, error %lu.\n", debugstr_a(path), GetLastError());
        else gl_vk_logging = TRUE;
    }
    gl_vk_active = TRUE;
    return TRUE;
}

void gl_vk_log(const char *format, ...)
{
    char buffer[4096];
    va_list args;
    DWORD written;
    int len;

    if (!gl_vk_logging) return;
    va_start(args, format);
    len = vsnprintf(buffer, sizeof(buffer) - 1, format, args);
    va_end(args);
    if (len < 0 || len > sizeof(buffer) - 2) len = sizeof(buffer) - 2;
    buffer[len++] = '\n';
    EnterCriticalSection(&log_cs);
    WriteFile(log_file, buffer, len, &written, NULL);
    LeaveCriticalSection(&log_cs);
}

BOOL gl_vk_log_once(LONG *reported)
{
    return gl_vk_logging && !InterlockedExchange(reported, 1);
}

void gl_vk_stub(const char *name, LONG *reported)
{
    if (InterlockedExchange(reported, 1)) return;
    FIXME("%s is not implemented.\n", name);
    gl_vk_log("unimplemented call: %s", name);
}

const void *gl_vk_find_struct(const void *chain, VkStructureType type)
{
    const VkBaseInStructure *header;

    for (header = chain; header; header = header->pNext)
        if (header->sType == type) return header;
    return NULL;
}

static const struct gl_vk_chain_struct *chain_struct(const struct gl_vk_chain_struct *table, VkStructureType type)
{
    for (; table->name; ++table)
        if (table->type == type) return table;
    return NULL;
}

/* The members of a feature structure after its header are all VkBool32. */
static VkBool32 *feature_words(const void *header, const struct gl_vk_chain_struct *info, unsigned int *count)
{
    *count = (info->size - sizeof(VkBaseOutStructure)) / sizeof(VkBool32);
    return (VkBool32 *)((char *)header + sizeof(VkBaseOutStructure));
}

void gl_vk_log_chain(const char *what, const void *chain)
{
    const struct gl_vk_chain_struct *info;
    const VkBaseInStructure *header;
    unsigned int i, count;
    char line[1024];
    int pos;

    if (!gl_vk_logging) return;
    for (header = chain; header; header = header->pNext)
    {
        if ((info = chain_struct(gl_vk_feature_structs, header->sType)))
        {
            const VkBool32 *words = feature_words(header, info, &count);
            pos = snprintf(line, sizeof(line), "%s: %s:", what, info->name);
            for (i = 0; i < count && pos < sizeof(line) - 4; ++i)
                pos += snprintf(line + pos, sizeof(line) - pos, " %u", words[i]);
            gl_vk_log("%s", line);
        }
        else if ((info = chain_struct(gl_vk_property_structs, header->sType)))
            gl_vk_log("%s: %s", what, info->name);
        else
            gl_vk_log("%s: structure type %u", what, header->sType);
    }
}

/* Instance level. */

static const VkExtensionProperties instance_extensions[] =
{
    {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_SURFACE_SPEC_VERSION},
    {VK_KHR_WIN32_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_SPEC_VERSION},
    {VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME, VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_SPEC_VERSION},
};

static const VkExtensionProperties device_extensions[] =
{
    {VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_KHR_SWAPCHAIN_SPEC_VERSION},
    {VK_KHR_MAINTENANCE_1_EXTENSION_NAME, VK_KHR_MAINTENANCE_1_SPEC_VERSION},
};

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

VkResult WINAPI gl_vkEnumerateInstanceVersion(uint32_t *version)
{
    *version = GL_VK_API_VERSION;
    return VK_SUCCESS;
}

VkResult WINAPI gl_vkEnumerateInstanceExtensionProperties(const char *layer, uint32_t *count, VkExtensionProperties *properties)
{
    if (layer) return VK_ERROR_LAYER_NOT_PRESENT;
    return enumerate(count, properties, instance_extensions, ARRAY_SIZE(instance_extensions), sizeof(*properties));
}

VkResult WINAPI gl_vkEnumerateInstanceLayerProperties(uint32_t *count, VkLayerProperties *properties)
{
    *count = 0;
    return VK_SUCCESS;
}

VkResult WINAPI gl_vkEnumerateDeviceLayerProperties(VkPhysicalDevice device, uint32_t *count, VkLayerProperties *properties)
{
    *count = 0;
    return VK_SUCCESS;
}

static BOOL physical_device_init(struct gl_vk_physical_device *device, struct gl_vk_instance *instance)
{
    struct wined3d_adapter *adapter;
    struct wined3d *wined3d;
    HRESULT hr = E_FAIL;

    device->loader_magic = VULKAN_ICD_MAGIC_VALUE;
    device->instance = instance;
    device->identifier.description = device->description;
    device->identifier.description_size = sizeof(device->description);
    if (!(wined3d = wined3d_create(0))) return FALSE;
    if ((adapter = wined3d_get_adapter(wined3d, 0)))
        hr = wined3d_adapter_get_identifier(adapter, 0, &device->identifier);
    if (FAILED(hr))
    {
        wined3d_decref(wined3d);
        return FALSE;
    }
    device->wined3d = wined3d;
    device->adapter = adapter;
    return TRUE;
}

VkResult WINAPI gl_vkCreateInstance(const VkInstanceCreateInfo *info, const VkAllocationCallbacks *allocator, VkInstance *ret)
{
    const VkApplicationInfo *app = info->pApplicationInfo;
    struct gl_vk_instance *instance;
    uint32_t i, j;

    gl_vk_log("vkCreateInstance: application %s %#x, engine %s %#x, api %#x, flags %#x",
            app && app->pApplicationName ? app->pApplicationName : "", app ? app->applicationVersion : 0,
            app && app->pEngineName ? app->pEngineName : "", app ? app->engineVersion : 0, app ? app->apiVersion : 0, info->flags);
    for (i = 0; i < info->enabledLayerCount; ++i) gl_vk_log("vkCreateInstance: layer %s", info->ppEnabledLayerNames[i]);
    for (i = 0; i < info->enabledExtensionCount; ++i) gl_vk_log("vkCreateInstance: extension %s", info->ppEnabledExtensionNames[i]);
    gl_vk_log_chain("vkCreateInstance", info->pNext);

    if (info->enabledLayerCount) return VK_ERROR_LAYER_NOT_PRESENT;
    if (!(instance = calloc(1, sizeof(*instance)))) return VK_ERROR_OUT_OF_HOST_MEMORY;
    instance->loader_magic = VULKAN_ICD_MAGIC_VALUE;
    instance->api_version = app && app->apiVersion ? app->apiVersion : VK_API_VERSION_1_0;
    for (i = 0; i < info->enabledExtensionCount; ++i)
    {
        const char *name = info->ppEnabledExtensionNames[i];
        for (j = 0; j < ARRAY_SIZE(instance_extensions); ++j)
            if (!strcmp(name, instance_extensions[j].extensionName)) break;
        if (j == ARRAY_SIZE(instance_extensions))
        {
            gl_vk_log("vkCreateInstance: refused, extension %s", name);
            free(instance);
            return VK_ERROR_EXTENSION_NOT_PRESENT;
        }
        if (!strcmp(name, VK_KHR_SURFACE_EXTENSION_NAME)) instance->surface = TRUE;
        else if (!strcmp(name, VK_KHR_WIN32_SURFACE_EXTENSION_NAME)) instance->win32_surface = TRUE;
        else if (!strcmp(name, VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME)) instance->properties2 = TRUE;
    }
    if (!physical_device_init(&instance->physical_device, instance))
    {
        ERR("No wined3d adapter.\n");
        free(instance);
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    *ret = (VkInstance)instance;
    return VK_SUCCESS;
}

void WINAPI gl_vkDestroyInstance(VkInstance handle, const VkAllocationCallbacks *allocator)
{
    struct gl_vk_instance *instance = gl_vk_instance(handle);

    if (!instance) return;
    wined3d_decref(instance->physical_device.wined3d);
    free(instance);
}

VkResult WINAPI gl_vkEnumeratePhysicalDevices(VkInstance handle, uint32_t *count, VkPhysicalDevice *devices)
{
    VkPhysicalDevice device = (VkPhysicalDevice)&gl_vk_instance(handle)->physical_device;
    return enumerate(count, devices, &device, 1, sizeof(device));
}

VkResult WINAPI gl_vkEnumeratePhysicalDeviceGroups(VkInstance handle, uint32_t *count, VkPhysicalDeviceGroupProperties *groups)
{
    if (!groups)
    {
        *count = 1;
        return VK_SUCCESS;
    }
    if (!*count) return VK_INCOMPLETE;
    *count = 1;
    groups->physicalDeviceCount = 1;
    groups->physicalDevices[0] = (VkPhysicalDevice)&gl_vk_instance(handle)->physical_device;
    groups->subsetAllocation = VK_FALSE;
    return VK_SUCCESS;
}

VkResult WINAPI gl_vkEnumerateDeviceExtensionProperties(VkPhysicalDevice device, const char *layer, uint32_t *count,
        VkExtensionProperties *properties)
{
    if (layer) return VK_ERROR_LAYER_NOT_PRESENT;
    return enumerate(count, properties, device_extensions, ARRAY_SIZE(device_extensions), sizeof(*properties));
}

/* Functions by name. A function of an extension that is not implemented is not found, as for an extension the
 * implementation does not have. */
static void *find_proc(const char *name, BOOL device_only)
{
    const struct gl_vk_func *func = gl_vk_find_func(name);
    BOOL found = func && (func->flags & (GL_VK_FUNC_STUB | GL_VK_FUNC_EXTENSION)) != (GL_VK_FUNC_STUB | GL_VK_FUNC_EXTENSION)
            && (!device_only || (func->flags & GL_VK_FUNC_DEVICE));

    gl_vk_log("%s: %s%s", device_only ? "vkGetDeviceProcAddr" : "vkGetInstanceProcAddr", name,
            found ? (func->flags & GL_VK_FUNC_STUB ? " (not implemented)" : "") : " (not found)");
    return found ? func->func : NULL;
}

PFN_vkVoidFunction WINAPI gl_vkGetInstanceProcAddr(VkInstance instance, const char *name)
{
    return name ? find_proc(name, FALSE) : NULL;
}

PFN_vkVoidFunction WINAPI gl_vkGetDeviceProcAddr(VkDevice device, const char *name)
{
    return name ? find_proc(name, TRUE) : NULL;
}

/* The physical device's answers. */

static void fill_core_features(VkPhysicalDeviceFeatures *f)
{
    memset(f, 0, sizeof(*f));
    f->robustBufferAccess = VK_TRUE;
    f->fullDrawIndexUint32 = VK_TRUE;
    f->imageCubeArray = VK_TRUE;
    f->independentBlend = VK_TRUE;
    f->geometryShader = VK_TRUE;
    f->tessellationShader = VK_TRUE;
    f->sampleRateShading = VK_TRUE;
    f->dualSrcBlend = VK_TRUE;
    f->drawIndirectFirstInstance = VK_TRUE;
    f->depthClamp = VK_TRUE;
    f->depthBiasClamp = VK_TRUE;
    f->fillModeNonSolid = VK_TRUE;
    f->multiViewport = VK_TRUE;
    f->samplerAnisotropy = VK_TRUE;
    f->textureCompressionBC = VK_TRUE;
    f->occlusionQueryPrecise = VK_TRUE;
    f->fragmentStoresAndAtomics = VK_TRUE;
    f->shaderImageGatherExtended = VK_TRUE;
    f->shaderClipDistance = VK_TRUE;
}

void gl_vk_fill_features(struct gl_vk_physical_device *device, VkPhysicalDeviceFeatures *features, void *chain)
{
    const struct gl_vk_chain_struct *info;
    VkBaseOutStructure *header;
    unsigned int count;

    fill_core_features(features);
    for (header = chain; header; header = header->pNext)
    {
        if (!(info = chain_struct(gl_vk_feature_structs, header->sType))) continue;
        memset(feature_words(header, info, &count), 0, info->size - sizeof(*header));
    }
}

const char *gl_vk_missing_feature(struct gl_vk_physical_device *device, const VkPhysicalDeviceFeatures *features, const void *chain)
{
    const VkBool32 *asked = (const VkBool32 *)features, *has;
    const struct gl_vk_chain_struct *info;
    const VkBaseInStructure *header;
    VkPhysicalDeviceFeatures core;
    unsigned int i, count;

    fill_core_features(&core);
    has = (const VkBool32 *)&core;
    if (features)
        for (i = 0; i < sizeof(core) / sizeof(VkBool32); ++i)
            if (asked[i] && !has[i]) return "VkPhysicalDeviceFeatures";
    for (header = chain; header; header = header->pNext)
    {
        if (header->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2)
        {
            const char *missing = gl_vk_missing_feature(device, &((const VkPhysicalDeviceFeatures2 *)header)->features, NULL);
            if (missing) return missing;
            continue;
        }
        if (!(info = chain_struct(gl_vk_feature_structs, header->sType))) continue;
        asked = feature_words(header, info, &count);
        for (i = 0; i < count; ++i)
            if (asked[i]) return info->name;
    }
    return NULL;
}

void WINAPI gl_vkGetPhysicalDeviceFeatures(VkPhysicalDevice handle, VkPhysicalDeviceFeatures *features)
{
    static LONG logged;
    if (gl_vk_log_once(&logged)) gl_vk_log("query: vkGetPhysicalDeviceFeatures");
    gl_vk_fill_features(gl_vk_physical_device(handle), features, NULL);
}

void WINAPI gl_vkGetPhysicalDeviceFeatures2(VkPhysicalDevice handle, VkPhysicalDeviceFeatures2 *features)
{
    gl_vk_fill_features(gl_vk_physical_device(handle), &features->features, features->pNext);
    gl_vk_log_chain("query: vkGetPhysicalDeviceFeatures2", features->pNext);
}

void WINAPI gl_vkGetPhysicalDeviceFeatures2KHR(VkPhysicalDevice handle, VkPhysicalDeviceFeatures2 *features)
{
    gl_vkGetPhysicalDeviceFeatures2(handle, features);
}

static void fill_limits(VkPhysicalDeviceLimits *l)
{
    static const VkSampleCountFlags samples = VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_2_BIT | VK_SAMPLE_COUNT_4_BIT | VK_SAMPLE_COUNT_8_BIT;

    memset(l, 0, sizeof(*l));
    l->maxImageDimension1D = l->maxImageDimension2D = l->maxImageDimensionCube = 16384;
    l->maxImageDimension3D = 2048;
    l->maxImageArrayLayers = 2048;
    l->maxTexelBufferElements = 1u << 27;
    l->maxUniformBufferRange = 65536;
    l->maxStorageBufferRange = 1u << 27;
    l->maxPushConstantsSize = 256;
    l->maxMemoryAllocationCount = 4096;
    l->maxSamplerAllocationCount = 4000;
    l->bufferImageGranularity = 1;
    l->maxBoundDescriptorSets = 8;
    l->maxPerStageDescriptorSamplers = 16;
    l->maxPerStageDescriptorUniformBuffers = 14;
    l->maxPerStageDescriptorStorageBuffers = 8;
    l->maxPerStageDescriptorSampledImages = 16;
    l->maxPerStageDescriptorStorageImages = 8;
    l->maxPerStageDescriptorInputAttachments = 4;
    l->maxPerStageResources = 128;
    l->maxDescriptorSetSamplers = 96;
    l->maxDescriptorSetUniformBuffers = 84;
    l->maxDescriptorSetUniformBuffersDynamic = 84;
    l->maxDescriptorSetStorageBuffers = 24;
    l->maxDescriptorSetStorageBuffersDynamic = 12;
    l->maxDescriptorSetSampledImages = 96;
    l->maxDescriptorSetStorageImages = 24;
    l->maxDescriptorSetInputAttachments = 4;
    l->maxVertexInputAttributes = 16;
    l->maxVertexInputBindings = 16;
    l->maxVertexInputAttributeOffset = 2047;
    l->maxVertexInputBindingStride = 2048;
    l->maxVertexOutputComponents = 64;
    l->maxTessellationGenerationLevel = 64;
    l->maxTessellationPatchSize = 32;
    l->maxTessellationControlPerVertexInputComponents = 64;
    l->maxTessellationControlPerVertexOutputComponents = 64;
    l->maxTessellationControlPerPatchOutputComponents = 120;
    l->maxTessellationControlTotalOutputComponents = 2048;
    l->maxTessellationEvaluationInputComponents = 64;
    l->maxTessellationEvaluationOutputComponents = 64;
    l->maxGeometryShaderInvocations = 32;
    l->maxGeometryInputComponents = 64;
    l->maxGeometryOutputComponents = 64;
    l->maxGeometryOutputVertices = 256;
    l->maxGeometryTotalOutputComponents = 1024;
    l->maxFragmentInputComponents = 64;
    l->maxFragmentOutputAttachments = 8;
    l->maxFragmentDualSrcAttachments = 1;
    l->maxFragmentCombinedOutputResources = 16;
    l->maxComputeSharedMemorySize = 32768;
    l->maxComputeWorkGroupCount[0] = l->maxComputeWorkGroupCount[1] = l->maxComputeWorkGroupCount[2] = 65535;
    l->maxComputeWorkGroupInvocations = 1024;
    l->maxComputeWorkGroupSize[0] = l->maxComputeWorkGroupSize[1] = 1024;
    l->maxComputeWorkGroupSize[2] = 64;
    l->subPixelPrecisionBits = 8;
    l->subTexelPrecisionBits = 8;
    l->mipmapPrecisionBits = 8;
    l->maxDrawIndexedIndexValue = ~0u;
    l->maxDrawIndirectCount = 1;
    l->maxSamplerLodBias = 15.99f;
    l->maxSamplerAnisotropy = 16.0f;
    l->maxViewports = 16;
    l->maxViewportDimensions[0] = l->maxViewportDimensions[1] = 16384;
    l->viewportBoundsRange[0] = -32768.0f;
    l->viewportBoundsRange[1] = 32767.0f;
    l->viewportSubPixelBits = 8;
    l->minMemoryMapAlignment = 64;
    l->minTexelBufferOffsetAlignment = 16;
    l->minUniformBufferOffsetAlignment = 256;
    l->minStorageBufferOffsetAlignment = 16;
    l->minTexelOffset = -8;
    l->maxTexelOffset = 7;
    l->minTexelGatherOffset = -32;
    l->maxTexelGatherOffset = 31;
    l->minInterpolationOffset = -0.5f;
    l->maxInterpolationOffset = 0.4375f;
    l->subPixelInterpolationOffsetBits = 4;
    l->maxFramebufferWidth = l->maxFramebufferHeight = 16384;
    l->maxFramebufferLayers = 2048;
    l->framebufferColorSampleCounts = l->framebufferDepthSampleCounts = l->framebufferStencilSampleCounts = samples;
    l->framebufferNoAttachmentsSampleCounts = samples;
    l->maxColorAttachments = 8;
    l->sampledImageColorSampleCounts = l->sampledImageDepthSampleCounts = l->sampledImageStencilSampleCounts = samples;
    l->sampledImageIntegerSampleCounts = samples;
    l->storageImageSampleCounts = VK_SAMPLE_COUNT_1_BIT;
    l->maxSampleMaskWords = 1;
    l->timestampComputeAndGraphics = VK_TRUE;
    l->timestampPeriod = 1.0f;
    l->maxClipDistances = 8;
    l->maxCullDistances = 0;
    l->maxCombinedClipAndCullDistances = 8;
    l->discreteQueuePriorities = 2;
    l->pointSizeRange[0] = l->pointSizeRange[1] = 1.0f;
    l->lineWidthRange[0] = l->lineWidthRange[1] = 1.0f;
    l->strictLines = VK_FALSE;
    l->standardSampleLocations = VK_TRUE;
    l->optimalBufferCopyOffsetAlignment = 1;
    l->optimalBufferCopyRowPitchAlignment = 1;
    l->nonCoherentAtomSize = 64;
}

void gl_vk_fill_properties(struct gl_vk_physical_device *device, VkPhysicalDeviceProperties *p, void *chain)
{
    const struct gl_vk_chain_struct *info;
    VkBaseOutStructure *header;

    memset(p, 0, sizeof(*p));
    p->apiVersion = GL_VK_API_VERSION;
    p->driverVersion = VK_MAKE_VERSION(1, 0, 0);
    p->vendorID = device->identifier.vendor_id;
    p->deviceID = device->identifier.device_id;
    p->deviceType = VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
    lstrcpynA(p->deviceName, device->description, sizeof(p->deviceName));
    memcpy(p->pipelineCacheUUID, &device->identifier.device_uuid, min(sizeof(p->pipelineCacheUUID), sizeof(GUID)));
    fill_limits(&p->limits);

    for (header = chain; header; header = header->pNext)
    {
        if (!(info = chain_struct(gl_vk_property_structs, header->sType))) continue;
        memset(header + 1, 0, info->size - sizeof(*header));
        switch (header->sType)
        {
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES:
            {
                VkPhysicalDeviceIDProperties *id = (VkPhysicalDeviceIDProperties *)header;
                memcpy(id->deviceUUID, &device->identifier.device_uuid, sizeof(GUID));
                memcpy(id->driverUUID, &device->identifier.driver_uuid, sizeof(GUID));
                memcpy(id->deviceLUID, &device->identifier.adapter_luid, sizeof(LUID));
                id->deviceNodeMask = 1;
                id->deviceLUIDValid = VK_TRUE;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_3_PROPERTIES:
            {
                VkPhysicalDeviceMaintenance3Properties *m = (VkPhysicalDeviceMaintenance3Properties *)header;
                m->maxPerSetDescriptors = 1024;
                m->maxMemoryAllocationSize = 1u << 30;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_POINT_CLIPPING_PROPERTIES:
                ((VkPhysicalDevicePointClippingProperties *)header)->pointClippingBehavior = VK_POINT_CLIPPING_BEHAVIOR_ALL_CLIP_PLANES;
                break;
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES:
            {
                VkPhysicalDeviceSubgroupProperties *s = (VkPhysicalDeviceSubgroupProperties *)header;
                s->subgroupSize = 1;
                s->supportedStages = VK_SHADER_STAGE_COMPUTE_BIT;
                s->supportedOperations = VK_SUBGROUP_FEATURE_BASIC_BIT;
                break;
            }
            default:
                break;
        }
    }
}

void WINAPI gl_vkGetPhysicalDeviceProperties(VkPhysicalDevice handle, VkPhysicalDeviceProperties *properties)
{
    static LONG logged;
    if (gl_vk_log_once(&logged)) gl_vk_log("query: vkGetPhysicalDeviceProperties");
    gl_vk_fill_properties(gl_vk_physical_device(handle), properties, NULL);
}

void WINAPI gl_vkGetPhysicalDeviceProperties2(VkPhysicalDevice handle, VkPhysicalDeviceProperties2 *properties)
{
    gl_vk_log_chain("query: vkGetPhysicalDeviceProperties2", properties->pNext);
    gl_vk_fill_properties(gl_vk_physical_device(handle), &properties->properties, properties->pNext);
}

void WINAPI gl_vkGetPhysicalDeviceProperties2KHR(VkPhysicalDevice handle, VkPhysicalDeviceProperties2 *properties)
{
    gl_vkGetPhysicalDeviceProperties2(handle, properties);
}

static const VkQueueFamilyProperties queue_family =
{
    VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT, 1, 64, {1, 1, 1}
};

void WINAPI gl_vkGetPhysicalDeviceQueueFamilyProperties(VkPhysicalDevice handle, uint32_t *count, VkQueueFamilyProperties *properties)
{
    enumerate(count, properties, &queue_family, 1, sizeof(*properties));
}

void WINAPI gl_vkGetPhysicalDeviceQueueFamilyProperties2(VkPhysicalDevice handle, uint32_t *count, VkQueueFamilyProperties2 *properties)
{
    if (properties && *count) properties->queueFamilyProperties = queue_family;
    else if (properties) return;
    *count = 1;
}

void WINAPI gl_vkGetPhysicalDeviceQueueFamilyProperties2KHR(VkPhysicalDevice handle, uint32_t *count, VkQueueFamilyProperties2 *properties)
{
    gl_vkGetPhysicalDeviceQueueFamilyProperties2(handle, count, properties);
}

/* One heap of the graphics card's memory; a type the program can map and one it cannot. */
static void fill_memory(struct gl_vk_physical_device *device, VkPhysicalDeviceMemoryProperties *m)
{
    memset(m, 0, sizeof(*m));
    m->memoryHeapCount = 1;
    m->memoryHeaps[0].size = device->identifier.video_memory;
    m->memoryHeaps[0].flags = VK_MEMORY_HEAP_DEVICE_LOCAL_BIT;
    m->memoryTypeCount = 2;
    m->memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    m->memoryTypes[1].propertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT
            | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
}

void WINAPI gl_vkGetPhysicalDeviceMemoryProperties(VkPhysicalDevice handle, VkPhysicalDeviceMemoryProperties *properties)
{
    fill_memory(gl_vk_physical_device(handle), properties);
}

void WINAPI gl_vkGetPhysicalDeviceMemoryProperties2(VkPhysicalDevice handle, VkPhysicalDeviceMemoryProperties2 *properties)
{
    gl_vk_log_chain("query: vkGetPhysicalDeviceMemoryProperties2", properties->pNext);
    fill_memory(gl_vk_physical_device(handle), &properties->memoryProperties);
}

void WINAPI gl_vkGetPhysicalDeviceMemoryProperties2KHR(VkPhysicalDevice handle, VkPhysicalDeviceMemoryProperties2 *properties)
{
    gl_vkGetPhysicalDeviceMemoryProperties2(handle, properties);
}

void WINAPI gl_vkGetPhysicalDeviceFormatProperties(VkPhysicalDevice handle, VkFormat format, VkFormatProperties *properties)
{
    gl_vk_format_properties(gl_vk_physical_device(handle), format, properties);
    gl_vk_log("query: format %u: linear %#x, optimal %#x, buffer %#x", format, properties->linearTilingFeatures,
            properties->optimalTilingFeatures, properties->bufferFeatures);
}

void WINAPI gl_vkGetPhysicalDeviceFormatProperties2(VkPhysicalDevice handle, VkFormat format, VkFormatProperties2 *properties)
{
    gl_vkGetPhysicalDeviceFormatProperties(handle, format, &properties->formatProperties);
}

void WINAPI gl_vkGetPhysicalDeviceFormatProperties2KHR(VkPhysicalDevice handle, VkFormat format, VkFormatProperties2 *properties)
{
    gl_vkGetPhysicalDeviceFormatProperties(handle, format, &properties->formatProperties);
}

/* Devices. */

VkResult WINAPI gl_vkCreateDevice(VkPhysicalDevice handle, const VkDeviceCreateInfo *info, const VkAllocationCallbacks *allocator, VkDevice *ret)
{
    struct gl_vk_physical_device *physical_device = gl_vk_physical_device(handle);
    struct gl_vk_device *device;
    const char *missing;
    uint32_t i, j;

    for (i = 0; i < info->queueCreateInfoCount; ++i)
        gl_vk_log("vkCreateDevice: %u queues of family %u, flags %#x", info->pQueueCreateInfos[i].queueCount,
                info->pQueueCreateInfos[i].queueFamilyIndex, info->pQueueCreateInfos[i].flags);
    for (i = 0; i < info->enabledExtensionCount; ++i) gl_vk_log("vkCreateDevice: extension %s", info->ppEnabledExtensionNames[i]);
    if (info->pEnabledFeatures)
    {
        const VkBool32 *words = (const VkBool32 *)info->pEnabledFeatures;
        char line[512];
        int pos = 0;
        for (i = 0; i < sizeof(VkPhysicalDeviceFeatures) / sizeof(VkBool32); ++i)
            pos += snprintf(line + pos, sizeof(line) - pos, " %u", words[i]);
        gl_vk_log("vkCreateDevice: VkPhysicalDeviceFeatures:%s", line);
    }
    gl_vk_log_chain("vkCreateDevice", info->pNext);

    if (!(device = calloc(1, sizeof(*device)))) return VK_ERROR_OUT_OF_HOST_MEMORY;
    device->loader_magic = VULKAN_ICD_MAGIC_VALUE;
    device->physical_device = physical_device;
    device->queue.loader_magic = VULKAN_ICD_MAGIC_VALUE;
    device->queue.device = device;
    for (i = 0; i < info->enabledExtensionCount; ++i)
    {
        const char *name = info->ppEnabledExtensionNames[i];
        for (j = 0; j < ARRAY_SIZE(device_extensions); ++j)
            if (!strcmp(name, device_extensions[j].extensionName)) break;
        if (j == ARRAY_SIZE(device_extensions))
        {
            gl_vk_log("vkCreateDevice: refused, extension %s", name);
            free(device);
            return VK_ERROR_EXTENSION_NOT_PRESENT;
        }
        if (!strcmp(name, VK_KHR_SWAPCHAIN_EXTENSION_NAME)) device->swapchain = TRUE;
        else if (!strcmp(name, VK_KHR_MAINTENANCE_1_EXTENSION_NAME)) device->maintenance1 = TRUE;
    }
    if ((missing = gl_vk_missing_feature(physical_device, info->pEnabledFeatures, info->pNext)))
    {
        gl_vk_log("vkCreateDevice: refused, a feature of %s", missing);
        free(device);
        return VK_ERROR_FEATURE_NOT_PRESENT;
    }
    for (i = 0; i < info->queueCreateInfoCount; ++i)
    {
        if (info->pQueueCreateInfos[i].queueFamilyIndex || info->pQueueCreateInfos[i].queueCount != 1)
        {
            free(device);
            return VK_ERROR_INITIALIZATION_FAILED;
        }
    }
    if (info->pEnabledFeatures) device->features = *info->pEnabledFeatures;
    if (FAILED(gl_vk_device_init(device)))
    {
        free(device);
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    *ret = (VkDevice)device;
    return VK_SUCCESS;
}

void WINAPI gl_vkDestroyDevice(VkDevice handle, const VkAllocationCallbacks *allocator)
{
    struct gl_vk_device *device = gl_vk_device(handle);

    if (!device) return;
    gl_vk_device_cleanup(device);
    free(device);
}

void WINAPI gl_vkGetDeviceQueue(VkDevice handle, uint32_t family, uint32_t index, VkQueue *queue)
{
    *queue = family || index ? NULL : (VkQueue)&gl_vk_device(handle)->queue;
}

void WINAPI gl_vkGetDeviceQueue2(VkDevice handle, const VkDeviceQueueInfo2 *info, VkQueue *queue)
{
    *queue = info->flags ? NULL : (VkQueue)&gl_vk_device(handle)->queue;
    if (*queue) gl_vkGetDeviceQueue(handle, info->queueFamilyIndex, info->queueIndex, queue);
}

VkResult WINAPI gl_vkDeviceWaitIdle(VkDevice handle)
{
    gl_vk_device_wait_idle(gl_vk_device(handle));
    return VK_SUCCESS;
}
