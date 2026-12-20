/* The module's own Vulkan implementation: samplers, descriptor sets, graphics state and draws.
 * Licensed under the GNU LGPL version 2.1 or (at your option) any later version.
 *
 * A draw sets on the wined3d context what changed since the draw before it: the pipeline's shaders and state
 * objects, the vertex and index buffers, and, for each slot of each stage, the descriptor that fills it. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include "vulkan_loader.h"
#include "vkd3d_shader.h"

WINE_DEFAULT_DEBUG_CHANNEL(vulkan);
WINE_DECLARE_DEBUG_CHANNEL(vulkan_perf);

static void STDMETHODCALLTYPE null_object_destroyed(void *parent)
{
}

static const struct wined3d_parent_ops null_parent_ops = {null_object_destroyed};

static const enum wined3d_shader_type shader_types[GL_VK_STAGE_COUNT] =
{
    WINED3D_SHADER_TYPE_VERTEX, WINED3D_SHADER_TYPE_HULL, WINED3D_SHADER_TYPE_DOMAIN, WINED3D_SHADER_TYPE_GEOMETRY,
    WINED3D_SHADER_TYPE_PIXEL, WINED3D_SHADER_TYPE_COMPUTE,
};

static void unimplemented(LONG *reported, const char *what)
{
    if (InterlockedExchange(reported, 1)) return;
    FIXME("%s.\n", what);
    gl_vk_log("not implemented: %s", what);
}

/* Samplers. */

static enum wined3d_texture_address address_mode(VkSamplerAddressMode mode)
{
    switch (mode)
    {
        case VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT: return WINED3D_TADDRESS_MIRROR;
        case VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE: return WINED3D_TADDRESS_CLAMP;
        case VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER: return WINED3D_TADDRESS_BORDER;
        case VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE: return WINED3D_TADDRESS_MIRROR_ONCE;
        default: return WINED3D_TADDRESS_WRAP;
    }
}

static enum wined3d_cmp_func compare_op(VkCompareOp op)
{
    return (enum wined3d_cmp_func)(op + 1); /* both run from "never" to "always" in the same order */
}

VkResult WINAPI gl_vkCreateSampler(VkDevice handle, const VkSamplerCreateInfo *info, const VkAllocationCallbacks *allocator, VkSampler *ret)
{
    struct gl_vk_device *device = gl_vk_device(handle);
    struct wined3d_sampler_desc desc;
    struct gl_vk_sampler *sampler;
    HRESULT hr;

    if (!(sampler = calloc(1, sizeof(*sampler)))) return VK_ERROR_OUT_OF_HOST_MEMORY;
    memset(&desc, 0, sizeof(desc));
    desc.address_u = address_mode(info->addressModeU);
    desc.address_v = address_mode(info->addressModeV);
    desc.address_w = address_mode(info->addressModeW);
    if (info->borderColor == VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK || info->borderColor == VK_BORDER_COLOR_INT_OPAQUE_BLACK)
        desc.border_color[3] = 1.0f;
    else if (info->borderColor == VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE || info->borderColor == VK_BORDER_COLOR_INT_OPAQUE_WHITE)
        desc.border_color[0] = desc.border_color[1] = desc.border_color[2] = desc.border_color[3] = 1.0f;
    desc.mag_filter = info->magFilter == VK_FILTER_NEAREST ? WINED3D_TEXF_POINT : WINED3D_TEXF_LINEAR;
    desc.min_filter = info->minFilter == VK_FILTER_NEAREST ? WINED3D_TEXF_POINT : WINED3D_TEXF_LINEAR;
    desc.mip_filter = info->mipmapMode == VK_SAMPLER_MIPMAP_MODE_NEAREST ? WINED3D_TEXF_POINT : WINED3D_TEXF_LINEAR;
    desc.lod_bias = info->mipLodBias;
    desc.min_lod = info->minLod;
    desc.max_lod = info->maxLod;
    desc.max_anisotropy = info->anisotropyEnable ? (unsigned int)info->maxAnisotropy : 1;
    desc.max_anisotropy = max(min(desc.max_anisotropy, 16), 1);
    desc.reduction_mode = info->compareEnable ? WINED3D_FILTER_REDUCTION_COMPARISON : WINED3D_FILTER_REDUCTION_WEIGHTED_AVERAGE;
    desc.comparison_func = info->compareEnable ? compare_op(info->compareOp) : WINED3D_CMP_NEVER;
    desc.srgb_decode = TRUE;
    wined3d_mutex_lock();
    hr = wined3d_sampler_create(device->wined3d_device, &desc, NULL, &null_parent_ops, &sampler->sampler);
    wined3d_mutex_unlock();
    if (FAILED(hr))
    {
        free(sampler);
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    *ret = GL_VK_HANDLE(VkSampler, sampler);
    return VK_SUCCESS;
}

void WINAPI gl_vkDestroySampler(VkDevice device, VkSampler handle, const VkAllocationCallbacks *allocator)
{
    struct gl_vk_sampler *sampler = GL_VK_OBJECT(gl_vk_sampler, handle);

    if (!sampler) return;
    wined3d_mutex_lock();
    wined3d_sampler_decref(sampler->sampler);
    wined3d_mutex_unlock();
    free(sampler);
}

/* Buffer views. */

VkResult WINAPI gl_vkCreateBufferView(VkDevice device, const VkBufferViewCreateInfo *info, const VkAllocationCallbacks *allocator, VkBufferView *ret)
{
    struct gl_vk_buffer_view *view;

    if (!(view = calloc(1, sizeof(*view)))) return VK_ERROR_OUT_OF_HOST_MEMORY;
    view->buffer = GL_VK_OBJECT(gl_vk_buffer, info->buffer);
    view->format = info->format;
    view->offset = info->offset;
    view->range = info->range;
    *ret = GL_VK_HANDLE(VkBufferView, view);
    return VK_SUCCESS;
}

void WINAPI gl_vkDestroyBufferView(VkDevice device, VkBufferView handle, const VkAllocationCallbacks *allocator)
{
    struct gl_vk_buffer_view *view = GL_VK_OBJECT(gl_vk_buffer_view, handle);

    if (!view) return;
    if (view->resource)
    {
        wined3d_mutex_lock();
        wined3d_shader_resource_view_decref(view->resource);
        wined3d_mutex_unlock();
    }
    free(view);
}

/* Descriptor set layouts and sets. */

static BOOL type_is_dynamic(VkDescriptorType type)
{
    return type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC || type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
}

VkResult WINAPI gl_vkCreateDescriptorSetLayout(VkDevice device, const VkDescriptorSetLayoutCreateInfo *info,
        const VkAllocationCallbacks *allocator, VkDescriptorSetLayout *ret)
{
    struct gl_vk_set_layout *layout;
    uint32_t i, count = 0;

    for (i = 0; i < info->bindingCount; ++i) count = max(count, info->pBindings[i].binding + 1);
    if (!(layout = calloc(1, offsetof(struct gl_vk_set_layout, bindings[max(count, 1)])))) return VK_ERROR_OUT_OF_HOST_MEMORY;
    layout->binding_count = count;
    for (i = 0; i < info->bindingCount; ++i)
    {
        struct gl_vk_layout_binding *binding = &layout->bindings[info->pBindings[i].binding];
        binding->type = info->pBindings[i].descriptorType;
        binding->count = info->pBindings[i].descriptorCount;
        if (info->pBindings[i].pImmutableSamplers && binding->count
                && (binding->type == VK_DESCRIPTOR_TYPE_SAMPLER || binding->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER)
                && (binding->immutable_samplers = calloc(binding->count, sizeof(*binding->immutable_samplers))))
        {
            uint32_t j;

            for (j = 0; j < binding->count; ++j)
                binding->immutable_samplers[j] = GL_VK_OBJECT(gl_vk_sampler, info->pBindings[i].pImmutableSamplers[j]);
        }
    }
    for (i = 0; i < count; ++i)
    {
        layout->bindings[i].first = layout->descriptor_count;
        layout->descriptor_count += layout->bindings[i].count;
        layout->bindings[i].first_dynamic = layout->dynamic_count;
        if (type_is_dynamic(layout->bindings[i].type)) layout->dynamic_count += layout->bindings[i].count;
    }
    if (gl_vk_logging)
    {
        gl_vk_log("descriptor set layout %p: flags %#x, %u bindings", layout, info->flags, info->bindingCount);
        for (i = 0; i < info->bindingCount; ++i)
            gl_vk_log("  binding %u: type %u, count %u, stages %#x", info->pBindings[i].binding, info->pBindings[i].descriptorType,
                    info->pBindings[i].descriptorCount, info->pBindings[i].stageFlags);
    }
    *ret = GL_VK_HANDLE(VkDescriptorSetLayout, layout);
    return VK_SUCCESS;
}

void WINAPI gl_vkDestroyDescriptorSetLayout(VkDevice device, VkDescriptorSetLayout layout, const VkAllocationCallbacks *allocator)
{
    /* Sets refer to their layout, and a layout may be destroyed before them: it stays in memory. */
}

VkResult WINAPI gl_vkCreateDescriptorPool(VkDevice device, const VkDescriptorPoolCreateInfo *info, const VkAllocationCallbacks *allocator,
        VkDescriptorPool *ret)
{
    struct gl_vk_descriptor_pool *pool;

    if (!(pool = calloc(1, sizeof(*pool)))) return VK_ERROR_OUT_OF_HOST_MEMORY;
    list_init(&pool->sets);
    *ret = GL_VK_HANDLE(VkDescriptorPool, pool);
    return VK_SUCCESS;
}

VkResult WINAPI gl_vkResetDescriptorPool(VkDevice device, VkDescriptorPool handle, VkDescriptorPoolResetFlags flags)
{
    struct gl_vk_descriptor_pool *pool = GL_VK_OBJECT(gl_vk_descriptor_pool, handle);
    struct gl_vk_descriptor_set *set, *next;

    LIST_FOR_EACH_ENTRY_SAFE(set, next, &pool->sets, struct gl_vk_descriptor_set, entry) free(set);
    list_init(&pool->sets);
    return VK_SUCCESS;
}

void WINAPI gl_vkDestroyDescriptorPool(VkDevice device, VkDescriptorPool handle, const VkAllocationCallbacks *allocator)
{
    if (!handle) return;
    gl_vkResetDescriptorPool(device, handle, 0);
    free(GL_VK_OBJECT(gl_vk_descriptor_pool, handle));
}

VkResult WINAPI gl_vkAllocateDescriptorSets(VkDevice device, const VkDescriptorSetAllocateInfo *info, VkDescriptorSet *sets)
{
    struct gl_vk_descriptor_pool *pool = GL_VK_OBJECT(gl_vk_descriptor_pool, info->descriptorPool);
    struct gl_vk_descriptor_set *set;
    uint32_t i, j, k;

    for (i = 0; i < info->descriptorSetCount; ++i)
    {
        struct gl_vk_set_layout *layout = GL_VK_OBJECT(gl_vk_set_layout, info->pSetLayouts[i]);

        if (!(set = calloc(1, offsetof(struct gl_vk_descriptor_set, descriptors[max(layout->descriptor_count, 1)]))))
        {
            gl_vkFreeDescriptorSets(device, info->descriptorPool, i, sets);
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        list_add_tail(&pool->sets, &set->entry);
        set->layout = layout;
        for (j = 0; j < layout->binding_count; ++j)
        {
            const struct gl_vk_layout_binding *binding = &layout->bindings[j];

            for (k = 0; binding->immutable_samplers && k < binding->count; ++k)
            {
                set->descriptors[binding->first + k].sampler = binding->immutable_samplers[k];
                set->descriptors[binding->first + k].immutable_sampler = TRUE;
            }
        }
        sets[i] = GL_VK_HANDLE(VkDescriptorSet, set);
    }
    return VK_SUCCESS;
}

VkResult WINAPI gl_vkFreeDescriptorSets(VkDevice device, VkDescriptorPool pool, uint32_t count, const VkDescriptorSet *sets)
{
    uint32_t i;

    for (i = 0; i < count; ++i)
    {
        struct gl_vk_descriptor_set *set = GL_VK_OBJECT(gl_vk_descriptor_set, sets[i]);

        if (!set) continue;
        list_remove(&set->entry);
        free(set);
    }
    return VK_SUCCESS;
}

/* Every layout this implementation can make a set for is supported. */
void WINAPI gl_vkGetDescriptorSetLayoutSupport(VkDevice device, const VkDescriptorSetLayoutCreateInfo *info, VkDescriptorSetLayoutSupport *support)
{
    support->supported = VK_TRUE;
}

/* A descriptor update template: its entries, kept. */
struct gl_vk_update_template
{
    uint32_t count;
    VkDescriptorUpdateTemplateEntry entries[1];
};

VkResult WINAPI gl_vkCreateDescriptorUpdateTemplate(VkDevice device, const VkDescriptorUpdateTemplateCreateInfo *info,
        const VkAllocationCallbacks *allocator, VkDescriptorUpdateTemplate *ret)
{
    struct gl_vk_update_template *template;

    if (!(template = calloc(1, offsetof(struct gl_vk_update_template, entries[max(info->descriptorUpdateEntryCount, 1)]))))
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    template->count = info->descriptorUpdateEntryCount;
    memcpy(template->entries, info->pDescriptorUpdateEntries, template->count * sizeof(*template->entries));
    *ret = GL_VK_HANDLE(VkDescriptorUpdateTemplate, template);
    return VK_SUCCESS;
}

void WINAPI gl_vkDestroyDescriptorUpdateTemplate(VkDevice device, VkDescriptorUpdateTemplate template, const VkAllocationCallbacks *allocator)
{
    free(GL_VK_OBJECT(gl_vk_update_template, template));
}

void WINAPI gl_vkUpdateDescriptorSetWithTemplate(VkDevice device, VkDescriptorSet set, VkDescriptorUpdateTemplate handle, const void *data)
{
    const struct gl_vk_update_template *template = GL_VK_OBJECT(gl_vk_update_template, handle);
    uint32_t i, j;

    for (i = 0; i < template->count; ++i)
    {
        const VkDescriptorUpdateTemplateEntry *entry = &template->entries[i];

        /* One descriptor at a time: they lie "stride" bytes apart, each in the structure of its type. */
        for (j = 0; j < entry->descriptorCount; ++j)
        {
            const void *item = (const char *)data + entry->offset + j * entry->stride;
            VkWriteDescriptorSet write = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, entry->dstBinding, entry->dstArrayElement + j, 1,
                    entry->descriptorType, item, item, item};

            gl_vkUpdateDescriptorSets(device, 1, &write, 0, NULL);
        }
    }
}

/* The descriptor "index" places after the first of "binding", which may run on into the bindings after it. */
static struct gl_vk_descriptor *set_descriptor(struct gl_vk_descriptor_set *set, uint32_t binding, uint32_t index)
{
    uint32_t position = set->layout->bindings[binding].first + index;
    return position < set->layout->descriptor_count ? &set->descriptors[position] : NULL;
}

void WINAPI gl_vkUpdateDescriptorSets(VkDevice device, uint32_t write_count, const VkWriteDescriptorSet *writes,
        uint32_t copy_count, const VkCopyDescriptorSet *copies)
{
    struct gl_vk_descriptor *d, *src;
    uint32_t i, j;

    for (i = 0; i < write_count; ++i)
    {
        const VkWriteDescriptorSet *write = &writes[i];
        struct gl_vk_descriptor_set *set = GL_VK_OBJECT(gl_vk_descriptor_set, write->dstSet);

        for (j = 0; j < write->descriptorCount; ++j)
        {
            if (!(d = set_descriptor(set, write->dstBinding, write->dstArrayElement + j))) break;
            switch (write->descriptorType)
            {
                case VK_DESCRIPTOR_TYPE_SAMPLER:
                    if (!d->immutable_sampler) d->sampler = GL_VK_OBJECT(gl_vk_sampler, write->pImageInfo[j].sampler);
                    break;
                case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
                    if (!d->immutable_sampler) d->sampler = GL_VK_OBJECT(gl_vk_sampler, write->pImageInfo[j].sampler);
                    d->view = GL_VK_OBJECT(gl_vk_image_view, write->pImageInfo[j].imageView);
                    break;
                case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
                case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
                case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT:
                    d->view = GL_VK_OBJECT(gl_vk_image_view, write->pImageInfo[j].imageView);
                    break;
                case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
                case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
                case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
                case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC:
                    d->buffer = GL_VK_OBJECT(gl_vk_buffer, write->pBufferInfo[j].buffer);
                    d->offset = write->pBufferInfo[j].offset;
                    d->range = write->pBufferInfo[j].range;
                    break;
                case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
                case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
                    d->buffer_view = GL_VK_OBJECT(gl_vk_buffer_view, write->pTexelBufferView[j]);
                    break;
                default:
                    break;
            }
        }
    }
    for (i = 0; i < copy_count; ++i)
    {
        struct gl_vk_descriptor_set *from = GL_VK_OBJECT(gl_vk_descriptor_set, copies[i].srcSet);
        struct gl_vk_descriptor_set *to = GL_VK_OBJECT(gl_vk_descriptor_set, copies[i].dstSet);

        for (j = 0; j < copies[i].descriptorCount; ++j)
        {
            src = set_descriptor(from, copies[i].srcBinding, copies[i].srcArrayElement + j);
            d = set_descriptor(to, copies[i].dstBinding, copies[i].dstArrayElement + j);
            if (!src || !d) break;
            if (d->immutable_sampler)
            {
                struct gl_vk_sampler *sampler = d->sampler;

                *d = *src;
                d->sampler = sampler;
                d->immutable_sampler = TRUE;
            }
            else
            {
                *d = *src;
                d->immutable_sampler = FALSE;
            }
        }
    }
}

/* Graphics state of a pipeline. */

static enum wined3d_blend blend_factor(VkBlendFactor factor)
{
    switch (factor)
    {
        case VK_BLEND_FACTOR_ZERO: return WINED3D_BLEND_ZERO;
        case VK_BLEND_FACTOR_ONE: return WINED3D_BLEND_ONE;
        case VK_BLEND_FACTOR_SRC_COLOR: return WINED3D_BLEND_SRCCOLOR;
        case VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR: return WINED3D_BLEND_INVSRCCOLOR;
        case VK_BLEND_FACTOR_DST_COLOR: return WINED3D_BLEND_DESTCOLOR;
        case VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR: return WINED3D_BLEND_INVDESTCOLOR;
        case VK_BLEND_FACTOR_SRC_ALPHA: return WINED3D_BLEND_SRCALPHA;
        case VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA: return WINED3D_BLEND_INVSRCALPHA;
        case VK_BLEND_FACTOR_DST_ALPHA: return WINED3D_BLEND_DESTALPHA;
        case VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA: return WINED3D_BLEND_INVDESTALPHA;
        case VK_BLEND_FACTOR_CONSTANT_COLOR: case VK_BLEND_FACTOR_CONSTANT_ALPHA: return WINED3D_BLEND_BLENDFACTOR;
        case VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR: case VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA: return WINED3D_BLEND_INVBLENDFACTOR;
        case VK_BLEND_FACTOR_SRC_ALPHA_SATURATE: return WINED3D_BLEND_SRCALPHASAT;
        case VK_BLEND_FACTOR_SRC1_COLOR: return WINED3D_BLEND_SRC1COLOR;
        case VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR: return WINED3D_BLEND_INVSRC1COLOR;
        case VK_BLEND_FACTOR_SRC1_ALPHA: return WINED3D_BLEND_SRC1ALPHA;
        case VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA: return WINED3D_BLEND_INVSRC1ALPHA;
        default: return WINED3D_BLEND_ONE;
    }
}

static enum wined3d_blend_op blend_op(VkBlendOp op)
{
    switch (op)
    {
        case VK_BLEND_OP_SUBTRACT: return WINED3D_BLEND_OP_SUBTRACT;
        case VK_BLEND_OP_REVERSE_SUBTRACT: return WINED3D_BLEND_OP_REVSUBTRACT;
        case VK_BLEND_OP_MIN: return WINED3D_BLEND_OP_MIN;
        case VK_BLEND_OP_MAX: return WINED3D_BLEND_OP_MAX;
        default: return WINED3D_BLEND_OP_ADD;
    }
}

static enum wined3d_stencil_op stencil_op(VkStencilOp op)
{
    switch (op)
    {
        case VK_STENCIL_OP_ZERO: return WINED3D_STENCIL_OP_ZERO;
        case VK_STENCIL_OP_REPLACE: return WINED3D_STENCIL_OP_REPLACE;
        case VK_STENCIL_OP_INCREMENT_AND_CLAMP: return WINED3D_STENCIL_OP_INCR_SAT;
        case VK_STENCIL_OP_DECREMENT_AND_CLAMP: return WINED3D_STENCIL_OP_DECR_SAT;
        case VK_STENCIL_OP_INVERT: return WINED3D_STENCIL_OP_INVERT;
        case VK_STENCIL_OP_INCREMENT_AND_WRAP: return WINED3D_STENCIL_OP_INCR;
        case VK_STENCIL_OP_DECREMENT_AND_WRAP: return WINED3D_STENCIL_OP_DECR;
        default: return WINED3D_STENCIL_OP_KEEP;
    }
}

static enum wined3d_primitive_type topology(VkPrimitiveTopology topology)
{
    switch (topology)
    {
        case VK_PRIMITIVE_TOPOLOGY_POINT_LIST: return WINED3D_PT_POINTLIST;
        case VK_PRIMITIVE_TOPOLOGY_LINE_LIST: return WINED3D_PT_LINELIST;
        case VK_PRIMITIVE_TOPOLOGY_LINE_STRIP: return WINED3D_PT_LINESTRIP;
        case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP: return WINED3D_PT_TRIANGLESTRIP;
        case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN: return WINED3D_PT_TRIANGLEFAN;
        case VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY: return WINED3D_PT_LINELIST_ADJ;
        case VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY: return WINED3D_PT_LINESTRIP_ADJ;
        case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY: return WINED3D_PT_TRIANGLELIST_ADJ;
        case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP_WITH_ADJACENCY: return WINED3D_PT_TRIANGLESTRIP_ADJ;
        case VK_PRIMITIVE_TOPOLOGY_PATCH_LIST: return WINED3D_PT_PATCH;
        default: return WINED3D_PT_TRIANGLELIST;
    }
}

static BOOL is_dynamic(const VkGraphicsPipelineCreateInfo *info, VkDynamicState state)
{
    uint32_t i;

    for (i = 0; info->pDynamicState && i < info->pDynamicState->dynamicStateCount; ++i)
        if (info->pDynamicState->pDynamicStates[i] == state) return TRUE;
    return FALSE;
}

/* The pipeline's wined3d state objects. "vs_code" is the translated vertex shader: its input signature says which
 * register each Location is ("LOCATION" with the location as its index). */
HRESULT gl_vk_pipeline_init_state(struct gl_vk_device *device, struct gl_vk_pipeline *pipeline, const VkGraphicsPipelineCreateInfo *info,
        const void *vs_code, SIZE_T vs_size)
{
    const VkPipelineRasterizationStateCreateInfo *raster = info->pRasterizationState;
    const VkPipelineVertexInputStateCreateInfo *input = info->pVertexInputState;
    const VkPipelineDepthStencilStateCreateInfo *ds = info->pDepthStencilState;
    const VkPipelineColorBlendStateCreateInfo *blend = info->pColorBlendState;
    const struct vkd3d_shader_code dxbc = {vs_code, vs_size};
    struct wined3d_depth_stencil_state_desc ds_desc;
    struct wined3d_rasterizer_state_desc raster_desc;
    struct wined3d_vertex_element elements[16];
    struct wined3d_blend_state_desc blend_desc;
    struct vkd3d_shader_signature signature;
    uint32_t i, j, element_count = 0;
    HRESULT hr;

    pipeline->dynamic_stencil_reference = is_dynamic(info, VK_DYNAMIC_STATE_STENCIL_REFERENCE);
    pipeline->dynamic_stencil_compare_mask = is_dynamic(info, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK);
    pipeline->dynamic_stencil_write_mask = is_dynamic(info, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK);

    /* Vertex input. */
    if (vkd3d_shader_parse_input_signature(&dxbc, &signature, NULL) < 0) return E_FAIL;
    for (i = 0; input && i < input->vertexAttributeDescriptionCount && element_count < ARRAY_SIZE(elements); ++i)
    {
        const VkVertexInputAttributeDescription *attribute = &input->pVertexAttributeDescriptions[i];
        struct wined3d_vertex_element *e = &elements[element_count];
        struct vkd3d_shader_signature_element *s;

        /* An attribute the shader does not read has no register. */
        if (!(s = vkd3d_shader_find_signature_element(&signature, "LOCATION", attribute->location, 0))) continue;
        memset(e, 0, sizeof(*e));
        e->format = gl_vk_wined3d_format(attribute->format);
        e->input_slot = attribute->binding;
        e->offset = attribute->offset;
        e->output_slot = s->register_index;
        e->method = WINED3D_DECL_METHOD_DEFAULT;
        for (j = 0; j < input->vertexBindingDescriptionCount; ++j)
        {
            if (input->pVertexBindingDescriptions[j].binding != attribute->binding) continue;
            if (input->pVertexBindingDescriptions[j].inputRate == VK_VERTEX_INPUT_RATE_INSTANCE)
            {
                e->input_slot_class = WINED3D_INPUT_PER_INSTANCE_DATA;
                e->instance_data_step_rate = 1;
            }
        }
        ++element_count;
    }
    vkd3d_shader_free_shader_signature(&signature);
    for (j = 0; input && j < input->vertexBindingDescriptionCount; ++j)
        if (input->pVertexBindingDescriptions[j].binding < ARRAY_SIZE(pipeline->strides))
            pipeline->strides[input->pVertexBindingDescriptions[j].binding] = input->pVertexBindingDescriptions[j].stride;

    pipeline->topology = topology(info->pInputAssemblyState ? info->pInputAssemblyState->topology : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
    pipeline->primitive_restart = info->pInputAssemblyState && info->pInputAssemblyState->primitiveRestartEnable;
    pipeline->patch_points = info->pTessellationState ? info->pTessellationState->patchControlPoints : 0;

    /* Rasterizer. */
    memset(&raster_desc, 0, sizeof(raster_desc));
    raster_desc.fill_mode = raster->polygonMode == VK_POLYGON_MODE_LINE ? WINED3D_FILL_WIREFRAME
            : raster->polygonMode == VK_POLYGON_MODE_POINT ? WINED3D_FILL_POINT : WINED3D_FILL_SOLID;
    raster_desc.cull_mode = raster->cullMode == VK_CULL_MODE_FRONT_BIT ? WINED3D_CULL_FRONT
            : raster->cullMode == VK_CULL_MODE_BACK_BIT ? WINED3D_CULL_BACK : WINED3D_CULL_NONE;
    raster_desc.front_ccw = raster->frontFace == VK_FRONT_FACE_COUNTER_CLOCKWISE;
    if (raster->depthBiasEnable)
    {
        raster_desc.depth_bias = raster->depthBiasConstantFactor;
        raster_desc.depth_bias_clamp = raster->depthBiasClamp;
        raster_desc.scale_bias = raster->depthBiasSlopeFactor;
    }
    raster_desc.depth_clip = !raster->depthClampEnable;
    raster_desc.scissor = TRUE;
    /* No face of a triangle is drawn; points and lines are (gl_vk_draw()). */
    pipeline->cull_all = raster->cullMode == VK_CULL_MODE_FRONT_AND_BACK;

    /* Depth and stencil. */
    memset(&ds_desc, 0, sizeof(ds_desc));
    ds_desc.depth_func = WINED3D_CMP_ALWAYS;
    ds_desc.front.fail_op = ds_desc.front.depth_fail_op = ds_desc.front.pass_op = WINED3D_STENCIL_OP_KEEP;
    ds_desc.front.func = WINED3D_CMP_ALWAYS;
    ds_desc.back = ds_desc.front;
    if (ds && !raster->rasterizerDiscardEnable)
    {
        ds_desc.depth = ds->depthTestEnable;
        ds_desc.depth_write = ds->depthTestEnable && ds->depthWriteEnable;
        ds_desc.depth_func = compare_op(ds->depthCompareOp);
        ds_desc.stencil = ds->stencilTestEnable;
        ds_desc.stencil_read_mask = ds->front.compareMask & 0xff;
        ds_desc.stencil_write_mask = ds->front.writeMask & 0xff;
        ds_desc.front.fail_op = stencil_op(ds->front.failOp);
        ds_desc.front.depth_fail_op = stencil_op(ds->front.depthFailOp);
        ds_desc.front.pass_op = stencil_op(ds->front.passOp);
        ds_desc.front.func = compare_op(ds->front.compareOp);
        ds_desc.back.fail_op = stencil_op(ds->back.failOp);
        ds_desc.back.depth_fail_op = stencil_op(ds->back.depthFailOp);
        ds_desc.back.pass_op = stencil_op(ds->back.passOp);
        ds_desc.back.func = compare_op(ds->back.compareOp);
        pipeline->stencil_reference = ds->front.reference;
        if (ds->stencilTestEnable && (ds->front.compareMask != ds->back.compareMask || ds->front.writeMask != ds->back.writeMask
                || ds->front.reference != ds->back.reference))
        {
            static LONG reported;
            unimplemented(&reported, "Stencil masks and references that differ between the faces");
        }
        pipeline->depth_bounds = ds->depthBoundsTestEnable;
        pipeline->min_depth_bounds = ds->minDepthBounds;
        pipeline->max_depth_bounds = ds->maxDepthBounds;
    }

    /* Blending. */
    memset(&blend_desc, 0, sizeof(blend_desc));
    blend_desc.alpha_to_coverage = info->pMultisampleState && info->pMultisampleState->alphaToCoverageEnable;
    blend_desc.independent = TRUE;
    for (i = 0; i < WINED3D_MAX_RENDER_TARGETS; ++i)
    {
        const VkPipelineColorBlendAttachmentState *a = blend && i < blend->attachmentCount ? &blend->pAttachments[i] : NULL;

        blend_desc.rt[i].src = blend_desc.rt[i].src_alpha = WINED3D_BLEND_ONE;
        blend_desc.rt[i].dst = blend_desc.rt[i].dst_alpha = WINED3D_BLEND_ZERO;
        blend_desc.rt[i].op = blend_desc.rt[i].op_alpha = WINED3D_BLEND_OP_ADD;
        blend_desc.rt[i].writemask = a ? a->colorWriteMask : 0xf;
        if (!a || !a->blendEnable) continue;
        blend_desc.rt[i].enable = TRUE;
        blend_desc.rt[i].src = blend_factor(a->srcColorBlendFactor);
        blend_desc.rt[i].dst = blend_factor(a->dstColorBlendFactor);
        blend_desc.rt[i].op = blend_op(a->colorBlendOp);
        blend_desc.rt[i].src_alpha = blend_factor(a->srcAlphaBlendFactor);
        blend_desc.rt[i].dst_alpha = blend_factor(a->dstAlphaBlendFactor);
        blend_desc.rt[i].op_alpha = blend_op(a->alphaBlendOp);
    }
    if (blend) memcpy(pipeline->blend_constants, blend->blendConstants, sizeof(pipeline->blend_constants));
    pipeline->sample_mask = info->pMultisampleState && info->pMultisampleState->pSampleMask ? info->pMultisampleState->pSampleMask[0] : ~0u;

    if (info->pViewportState && info->pViewportState->pViewports && !is_dynamic(info, VK_DYNAMIC_STATE_VIEWPORT))
    {
        pipeline->has_viewport = TRUE;
        memcpy(pipeline->viewports, info->pViewportState->pViewports,
                min(info->pViewportState->viewportCount, GL_VK_MAX_VIEWPORTS) * sizeof(*pipeline->viewports));
    }
    if (info->pViewportState && info->pViewportState->pScissors && !is_dynamic(info, VK_DYNAMIC_STATE_SCISSOR))
    {
        pipeline->has_scissor = TRUE;
        memcpy(pipeline->scissors, info->pViewportState->pScissors,
                min(info->pViewportState->scissorCount, GL_VK_MAX_VIEWPORTS) * sizeof(*pipeline->scissors));
    }
    pipeline->viewport_count = info->pViewportState ? min(max(info->pViewportState->viewportCount, 1), GL_VK_MAX_VIEWPORTS) : 1;

    pipeline->rasterizer_desc = raster_desc;
    pipeline->rasterizer_discard = raster->rasterizerDiscardEnable;
    for (i = 0; i < WINED3D_MAX_RENDER_TARGETS; ++i)
    {
        pipeline->write_masks |= (blend_desc.rt[i].writemask & 0xf) << (4 * i);
        pipeline->blend_enable |= blend_desc.rt[i].enable;
    }
    pipeline->depth_stencil_desc = ds_desc;
    pipeline->depth_bias_enable = raster->depthBiasEnable;
    pipeline->dynamic_depth_bias = raster->depthBiasEnable && is_dynamic(info, VK_DYNAMIC_STATE_DEPTH_BIAS);

    wined3d_mutex_lock();
    hr = wined3d_vertex_declaration_create(device->wined3d_device, elements, element_count, NULL, &null_parent_ops, &pipeline->declaration);
    if (SUCCEEDED(hr)) hr = wined3d_rasterizer_state_create(device->wined3d_device, &raster_desc, NULL, &null_parent_ops, &pipeline->rasterizer);
    if (SUCCEEDED(hr)) hr = wined3d_depth_stencil_state_create(device->wined3d_device, &ds_desc, NULL, &null_parent_ops, &pipeline->depth_stencil);
    if (SUCCEEDED(hr)) hr = wined3d_blend_state_create(device->wined3d_device, &blend_desc, NULL, &null_parent_ops, &pipeline->blend);
    wined3d_mutex_unlock();
    if (FAILED(hr)) WARN("A state object was refused, hr %#lx.\n", hr);
    return hr;
}

/* Called with the wined3d lock held. */
void gl_vk_pipeline_cleanup_state(struct gl_vk_pipeline *pipeline)
{
    unsigned int i;

    if (pipeline->declaration) wined3d_vertex_declaration_decref(pipeline->declaration);
    if (pipeline->rasterizer) wined3d_rasterizer_state_decref(pipeline->rasterizer);
    for (i = 0; i < ARRAY_SIZE(pipeline->bias_states); ++i)
        if (pipeline->bias_states[i].state) wined3d_rasterizer_state_decref(pipeline->bias_states[i].state);
    for (i = 0; i < ARRAY_SIZE(pipeline->mask_states); ++i)
        if (pipeline->mask_states[i].state) wined3d_depth_stencil_state_decref(pipeline->mask_states[i].state);
    if (pipeline->depth_stencil) wined3d_depth_stencil_state_decref(pipeline->depth_stencil);
    if (pipeline->blend) wined3d_blend_state_decref(pipeline->blend);
}

/* Draws; the wined3d lock is held. */

#define PAGE_SHIFT 12
#define PAGE_MASK ((VkDeviceSize)0xfff)

/* The buffers whose memory the program can map and that wait for bytes the wined3d buffer has, of every device, and
 * the handler that reads those back when the program touches their pages. Under "pending_cs", which is taken with
 * the wined3d lock held or first. */
static struct list pending_buffers = LIST_INIT(pending_buffers);
static CRITICAL_SECTION pending_cs = {NULL, -1, 0, 0, 0, 0};

static void buffer_read_back(struct gl_vk_device *device, struct gl_vk_buffer *buffer, VkDeviceSize begin, VkDeviceSize end);
/* What the next read of a buffer from the GPU is for (the performance report counts them by it). */
static enum gl_vk_read_reason read_reason = GL_VK_READ_OTHER;

/* Ranges of a buffer that the wined3d buffer has newer. */

static BOOL ranges_overlap(const struct gl_vk_buffer *buffer, VkDeviceSize begin, VkDeviceSize end)
{
    uint32_t i;

    for (i = 0; i < buffer->range_count && buffer->ranges[i].begin < end; ++i)
        if (buffer->ranges[i].end > begin) return TRUE;
    return FALSE;
}

static void ranges_remove(struct gl_vk_buffer *buffer, VkDeviceSize begin, VkDeviceSize end)
{
    uint32_t i, j = 0;

    for (i = 0; i < buffer->range_count; ++i)
    {
        struct gl_vk_range r = buffer->ranges[i];

        if (r.end <= begin || r.begin >= end) buffer->ranges[j++] = r;
        else if (r.begin < begin && r.end > end)
        {
            /* Split in two: one more range. */
            if (buffer->range_count == buffer->range_capacity)
            {
                uint32_t capacity = max(buffer->range_capacity * 2, 8);
                struct gl_vk_range *ranges = realloc(buffer->ranges, capacity * sizeof(*ranges));
                if (!ranges) return;
                buffer->ranges = ranges;
                buffer->range_capacity = capacity;
            }
            memmove(&buffer->ranges[i + 2], &buffer->ranges[i + 1], (buffer->range_count - i - 1) * sizeof(*buffer->ranges));
            ++buffer->range_count;
            buffer->ranges[j].begin = r.begin; buffer->ranges[j++].end = begin;
            buffer->ranges[j].begin = end; buffer->ranges[j++].end = r.end;
            ++i;
        }
        else if (r.begin < begin) { buffer->ranges[j].begin = r.begin; buffer->ranges[j++].end = begin; }
        else if (r.end > end) { buffer->ranges[j].begin = end; buffer->ranges[j++].end = r.end; }
    }
    buffer->range_count = j;
}

static void ranges_add(struct gl_vk_buffer *buffer, VkDeviceSize begin, VkDeviceSize end)
{
    uint32_t i, first, last;

    for (first = 0; first < buffer->range_count && buffer->ranges[first].end < begin; ++first) ;
    for (last = first; last < buffer->range_count && buffer->ranges[last].begin <= end; ++last)
    {
        begin = min(begin, buffer->ranges[last].begin);
        end = max(end, buffer->ranges[last].end);
    }
    if (last == first)
    {
        if (buffer->range_count == buffer->range_capacity)
        {
            uint32_t capacity = max(buffer->range_capacity * 2, 8);
            struct gl_vk_range *ranges = realloc(buffer->ranges, capacity * sizeof(*ranges));
            if (!ranges) return;
            buffer->ranges = ranges;
            buffer->range_capacity = capacity;
        }
        memmove(&buffer->ranges[first + 1], &buffer->ranges[first], (buffer->range_count - first) * sizeof(*buffer->ranges));
        ++buffer->range_count;
    }
    else if (last - first > 1)
    {
        memmove(&buffer->ranges[first + 1], &buffer->ranges[last], (buffer->range_count - last) * sizeof(*buffer->ranges));
        buffer->range_count -= last - first - 1;
    }
    i = first;
    buffer->ranges[i].begin = begin;
    buffer->ranges[i].end = end;
    ++buffer->generation;
    ++buffer->content_version;
}

/* Pages of mapped memory that wait. */

static void protect_ranges(const struct gl_vk_buffer *buffer, DWORD protection)
{
    VkDeviceSize limit = (VkDeviceSize)buffer->memory->page_count << PAGE_SHIFT, begin, end;
    uint32_t i;
    DWORD old;

    for (i = 0; i < buffer->range_count; ++i)
    {
        begin = (buffer->offset + buffer->ranges[i].begin) & ~PAGE_MASK;
        end = min((buffer->offset + buffer->ranges[i].end + PAGE_MASK) & ~PAGE_MASK, limit);
        VirtualProtect((char *)buffer->memory->data + begin, end - begin, protection, &old);
    }
}

/* Opens every page of the buffer's ranges and closes again what other buffers wait for; then closes the buffer's own
 * if "close". Called with "pending_cs" held. */
static void pending_update(struct gl_vk_buffer *buffer, BOOL close)
{
    struct gl_vk_buffer *other;

    protect_ranges(buffer, PAGE_READWRITE);
    LIST_FOR_EACH_ENTRY(other, &pending_buffers, struct gl_vk_buffer, pending_entry)
        if (other != buffer && other->memory == buffer->memory) protect_ranges(other, PAGE_NOACCESS);
    if (close) protect_ranges(buffer, PAGE_NOACCESS);
}

static LONG CALLBACK pending_handler(EXCEPTION_POINTERS *pointers)
{
    const EXCEPTION_RECORD *record = pointers->ExceptionRecord;
    struct gl_vk_buffer *buffer, *next, *found = NULL;
    VkDeviceSize page = 0;
    char *address;

    if (record->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || record->NumberParameters < 2) return EXCEPTION_CONTINUE_SEARCH;
    address = (char *)record->ExceptionInformation[1];
    wined3d_mutex_lock();
    EnterCriticalSection(&pending_cs);
    LIST_FOR_EACH_ENTRY_SAFE(buffer, next, &pending_buffers, struct gl_vk_buffer, pending_entry)
    {
        if (address < (char *)buffer->memory->data || address >= (char *)buffer->memory->data + buffer->memory->size) continue;
        /* The page touched, in the buffer's offsets (it may begin before the buffer). */
        page = (VkDeviceSize)(address - (char *)buffer->memory->data) & ~PAGE_MASK;
        if (ranges_overlap(buffer, page > buffer->offset ? page - buffer->offset : 0,
                page + PAGE_MASK + 1 > buffer->offset ? page + PAGE_MASK + 1 - buffer->offset : 0))
        {
            TRACE_(vulkan_perf)("A %s at %p touches a page that buffer %p (usage %#x) waits for.\n",
                    record->ExceptionInformation[0] ? "write" : "read", address, buffer, buffer->usage);
            /* The whole buffer: a program that reads one page reads on. */
            read_reason = GL_VK_READ_PROGRAM;
            buffer_read_back(buffer->device, buffer, 0, buffer->size);
            read_reason = GL_VK_READ_OTHER;
            found = buffer;
        }
    }
    LeaveCriticalSection(&pending_cs);
    wined3d_mutex_unlock();
    /* Without a buffer the page may be one that another thread has just read back. */
    return found || !IsBadReadPtr(address, 1) ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
}

/* After the buffer's ranges changed. */
static void pending_changed(struct gl_vk_device *device, struct gl_vk_buffer *buffer, BOOL was_empty)
{
    static LONG installed;

    if (!buffer->memory->type) return;
    if (!InterlockedExchange(&installed, 1)) AddVectoredExceptionHandler(1, pending_handler);
    EnterCriticalSection(&pending_cs);
    if (buffer->range_count && !buffer->pending)
    {
        buffer->device = device;
        buffer->pending = TRUE;
        list_add_tail(&pending_buffers, &buffer->pending_entry);
    }
    else if (!buffer->range_count && buffer->pending)
    {
        buffer->pending = FALSE;
        list_remove(&buffer->pending_entry);
    }
    if (buffer->range_count) protect_ranges(buffer, PAGE_NOACCESS);
    LeaveCriticalSection(&pending_cs);
}

void gl_vk_buffer_release_views(struct gl_vk_buffer *buffer)
{
    uint32_t i;

    for (i = 0; i < buffer->view_count; ++i)
    {
        if (buffer->views[i].resource) wined3d_shader_resource_view_decref(buffer->views[i].resource);
        if (buffer->views[i].unordered) wined3d_unordered_access_view_decref(buffer->views[i].unordered);
    }
    free(buffer->views);
    buffer->views = NULL;
    buffer->view_count = buffer->view_capacity = 0;
    for (i = 0; i < ARRAY_SIZE(buffer->index_tails); ++i)
    {
        if (buffer->index_tails[i].buffer) wined3d_buffer_decref(buffer->index_tails[i].buffer);
        buffer->index_tails[i].buffer = NULL;
    }
}

/* The buffer's entry for views of a range; NULL without memory. It holds until the next call for the buffer. */
static struct gl_vk_range_view *buffer_range_view(struct gl_vk_buffer *buffer, VkDeviceSize offset, VkDeviceSize range, VkFormat format)
{
    struct gl_vk_range_view *view;
    uint32_t i;

    for (i = 0; i < buffer->view_count; ++i)
    {
        view = &buffer->views[i];
        if (view->offset == offset && view->range == range && view->format == format) return view;
    }
    if (buffer->view_count == 256)
    {
        /* The oldest goes; a view that is bound lives on in wined3d until it is unbound. */
        if (buffer->views[0].resource) wined3d_shader_resource_view_decref(buffer->views[0].resource);
        if (buffer->views[0].unordered) wined3d_unordered_access_view_decref(buffer->views[0].unordered);
        memmove(buffer->views, buffer->views + 1, --buffer->view_count * sizeof(*buffer->views));
    }
    if (buffer->view_count == buffer->view_capacity)
    {
        uint32_t capacity = max(4, buffer->view_capacity * 2);

        if (!(view = realloc(buffer->views, capacity * sizeof(*view)))) return NULL;
        buffer->views = view;
        buffer->view_capacity = capacity;
    }
    view = &buffer->views[buffer->view_count++];
    memset(view, 0, sizeof(*view));
    view->offset = offset;
    view->range = range;
    view->format = format;
    return view;
}

/* The largest stretch of a buffer that is read ahead. */
#define GL_VK_ASYNC_READ_LIMIT 0x400000

void gl_vk_buffers_read_ahead(struct gl_vk_device *device)
{
    struct gl_vk_buffer *buffer, *next;
    struct gl_vk_async_read *async;

    EnterCriticalSection(&pending_cs);
    LIST_FOR_EACH_ENTRY_SAFE(buffer, next, &pending_buffers, struct gl_vk_buffer, pending_entry)
    {
        if (buffer->device != device || !buffer->wined3d_buffer || !buffer->range_count) continue;
        if ((async = buffer->async))
        {
            if (!InterlockedCompareExchange(&async->done, 1, 1)) continue;
            if (async->generation == buffer->generation)
            {
                /* Takes the buffer off the list when nothing of it is left to read. */
                buffer_read_back(device, buffer, async->begin, async->end);
                continue;
            }
            buffer->async = NULL;
            wined3d_query_decref(async->query);
            free(async);
        }
        {
            VkDeviceSize begin = buffer->ranges[0].begin, end = buffer->ranges[buffer->range_count - 1].end;

            if (end - begin > GL_VK_ASYNC_READ_LIMIT || !(async = malloc(offsetof(struct gl_vk_async_read, data[end - begin])))) continue;
            async->begin = begin;
            async->end = end;
            async->generation = buffer->generation;
            async->done = 0;
            if (FAILED(wined3d_buffer_read_async(buffer->wined3d_buffer, begin, end - begin, async->data, &async->done, &async->query)))
                free(async);
            else buffer->async = async;
        }
    }
    LeaveCriticalSection(&pending_cs);
}

void gl_vk_buffer_forget(struct gl_vk_buffer *buffer)
{
    if (buffer->async)
    {
        /* The command thread writes to it until it is done. */
        while (!InterlockedCompareExchange(&buffer->async->done, 1, 1)) Sleep(0);
        wined3d_mutex_lock();
        wined3d_query_decref(buffer->async->query);
        wined3d_mutex_unlock();
        free(buffer->async);
        buffer->async = NULL;
    }
    EnterCriticalSection(&pending_cs);
    if (buffer->pending)
    {
        pending_update(buffer, FALSE);
        buffer->pending = FALSE;
        list_remove(&buffer->pending_entry);
    }
    LeaveCriticalSection(&pending_cs);
    free(buffer->ranges);
    buffer->ranges = NULL;
    buffer->range_count = buffer->range_capacity = 0;
}

/* Notices the pages of the memory written since it was last asked, once in a submission. */
static void memory_poll(struct gl_vk_device *device, struct gl_vk_memory *memory)
{
    void *addresses[1024];
    ULONG_PTR count, i;
    ULONG granularity;
    UINT64 stamp = 0;

    if (memory->polled_submit == device->submit_serial) return;
    memory->polled_submit = device->submit_serial;
    do
    {
        count = ARRAY_SIZE(addresses);
        if (GetWriteWatch(WRITE_WATCH_FLAG_RESET, memory->data, memory->size, addresses, &count, &granularity)) break;
        if (count && !stamp) stamp = ++device->write_stamp;
        for (i = 0; i < count; ++i) memory->stamps[((char *)addresses[i] - (char *)memory->data) >> PAGE_SHIFT] = stamp;
    } while (count == ARRAY_SIZE(addresses));
}

/* A command wrote the bytes itself. */
static void memory_mark(struct gl_vk_device *device, struct gl_vk_memory *memory, VkDeviceSize offset, VkDeviceSize size)
{
    SIZE_T page, last;
    UINT64 stamp;

    if (!size) return;
    stamp = ++device->write_stamp;
    last = min((offset + size - 1) >> PAGE_SHIFT, memory->page_count - 1);
    for (page = offset >> PAGE_SHIFT; page <= last; ++page) memory->stamps[page] = stamp;
}

static void upload_range(struct gl_vk_device *device, struct gl_vk_buffer *buffer, VkDeviceSize begin, VkDeviceSize end)
{
    struct wined3d_box box = {begin, 0, end, 1, 0, 1};

    if (end <= begin) return;
    ++device->perf.buffer_uploads;
    device->perf.buffer_upload_bytes += end - begin;
    wined3d_device_context_update_sub_resource(device->context, wined3d_buffer_get_resource(buffer->wined3d_buffer), 0, &box,
            (const char *)buffer->memory->data + buffer->offset + begin, end - begin, end - begin, 0);
}

/* The buffer as wined3d reads it, with what its memory has: the pages written since the buffer was last brought up
 * to date are uploaded, but for the bytes the wined3d buffer has newer. */
static struct wined3d_buffer *buffer_for_draw(struct gl_vk_device *device, struct gl_vk_buffer *buffer)
{
    struct gl_vk_memory *memory;
    struct wined3d_buffer_desc desc;
    SIZE_T page, first, last, run;
    VkDeviceSize begin, end;
    uint32_t i;
    HRESULT hr;

    if (!buffer || !(memory = buffer->memory)) return NULL;
    if (!buffer->wined3d_buffer)
    {
        memset(&desc, 0, sizeof(desc));
        desc.byte_width = (buffer->size + 15) & ~(VkDeviceSize)15;
        desc.access = WINED3D_RESOURCE_ACCESS_GPU;
        if (buffer->usage & VK_BUFFER_USAGE_VERTEX_BUFFER_BIT) desc.bind_flags |= WINED3D_BIND_VERTEX_BUFFER;
        if (buffer->usage & VK_BUFFER_USAGE_INDEX_BUFFER_BIT) desc.bind_flags |= WINED3D_BIND_INDEX_BUFFER;
        /* A shader reads the arguments of an indirect draw that the GPU wrote (gl_vk_draw_indirect()). */
        if (buffer->usage & VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT) desc.bind_flags |= WINED3D_BIND_INDIRECT_BUFFER | WINED3D_BIND_SHADER_RESOURCE;
        if (buffer->usage & (VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT
                | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT)) desc.bind_flags |= WINED3D_BIND_SHADER_RESOURCE;
        if (buffer->usage & (VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT))
            desc.bind_flags |= WINED3D_BIND_UNORDERED_ACCESS;
        if (FAILED(hr = wined3d_buffer_create(device->wined3d_device, &desc, NULL, NULL, &null_parent_ops, &buffer->wined3d_buffer)))
        {
            ERR("No wined3d buffer of %u bytes with bind flags %#x, hr %#lx.\n", desc.byte_width, desc.bind_flags, hr);
            return NULL;
        }
        buffer->upload_stamp = 0;
    }
    memory_poll(device, memory);
    if (buffer->upload_stamp == device->write_stamp) return buffer->wined3d_buffer;
    first = buffer->offset >> PAGE_SHIFT;
    last = min((buffer->offset + buffer->size - 1) >> PAGE_SHIFT, memory->page_count - 1);
    for (page = first; page <= last; page += run)
    {
        run = 1;
        if (memory->stamps[page] <= buffer->upload_stamp) continue;
        while (page + run <= last && memory->stamps[page + run] > buffer->upload_stamp) ++run;
        begin = max((VkDeviceSize)page << PAGE_SHIFT, buffer->offset) - buffer->offset;
        end = min((VkDeviceSize)(page + run) << PAGE_SHIFT, buffer->offset + buffer->size) - buffer->offset;
        /* The run without the ranges the wined3d buffer has newer. Where the program can map the memory those
         * ranges' pages are closed, and nothing of them is read here. */
        for (i = 0; i < buffer->range_count && begin < end; ++i)
        {
            VkDeviceSize range_begin = buffer->ranges[i].begin, range_end = buffer->ranges[i].end;

            if (memory->type)
            {
                range_begin = (buffer->offset + range_begin) & ~PAGE_MASK;
                range_begin = range_begin > buffer->offset ? range_begin - buffer->offset : 0;
                range_end = ((buffer->offset + range_end + PAGE_MASK) & ~PAGE_MASK) - buffer->offset;
            }
            if (range_end <= begin) continue;
            if (range_begin >= end) break;
            upload_range(device, buffer, begin, min(range_begin, end));
            begin = range_end;
        }
        if (begin < end) upload_range(device, buffer, begin, end);
        ++buffer->content_version;
    }
    buffer->upload_stamp = device->write_stamp;
    return buffer->wined3d_buffer;
}

/* Brings the memory up to date with what the wined3d buffer has newer between "begin" and "end", through a buffer
 * the CPU can map. */
static void buffer_read_back(struct gl_vk_device *device, struct gl_vk_buffer *buffer, VkDeviceSize begin, VkDeviceSize end)
{
    struct gl_vk_async_read *async;
    struct wined3d_buffer *staging;
    struct wined3d_map_desc map;
    LARGE_INTEGER start, stop;
    VkDeviceSize first = ~(VkDeviceSize)0, last = 0, size;
    struct wined3d_box box = {0, 0, 0, 1, 0, 1};
    uint32_t i;
    HRESULT hr;

    /* A read waits for the GPU whatever its size, and what is read next is often beside it (the arguments of the
     * indirect draws of a pass): the neighbourhood comes along. */
    begin = begin > GL_VK_READ_AHEAD ? begin - GL_VK_READ_AHEAD : 0;
    end = min(buffer->size, end + GL_VK_READ_AHEAD);
    for (i = 0; i < buffer->range_count; ++i)
    {
        if (buffer->ranges[i].end <= begin || buffer->ranges[i].begin >= end) continue;
        first = min(first, max(buffer->ranges[i].begin, begin));
        last = max(last, min(buffer->ranges[i].end, end));
    }
    if (last <= first) return;
    size = last - first;
    /* The pages stay open until the bytes are in them; then those that buffers still wait for are closed again. */
    EnterCriticalSection(&pending_cs);
    if (buffer->pending) protect_ranges(buffer, PAGE_READWRITE);

    QueryPerformanceCounter(&start);
    if ((async = buffer->async) && async->generation == buffer->generation && async->begin <= first && last <= async->end)
    {
        /* The command thread has the bytes, or will have them when it gets there. */
        while (!InterlockedCompareExchange(&async->done, 1, 1)) Sleep(0);
        first = async->begin;
        last = async->end;
        for (i = 0; i < buffer->range_count; ++i)
        {
            VkDeviceSize b = max(buffer->ranges[i].begin, first), e = min(buffer->ranges[i].end, last);
            if (b < e) memcpy((char *)buffer->memory->data + buffer->offset + b, async->data + (b - first), e - b);
        }
        buffer->async = NULL;
        wined3d_query_decref(async->query);
        free(async);
        ++device->perf.async_reads;
        staging = NULL;
    }
    else
    {
    ++device->perf.buffer_readbacks;
    ++device->perf.readback_reasons[read_reason];
    device->perf.readback_bytes += size;
    if (device->read_buffer_size < size)
    {
        struct wined3d_buffer_desc desc;

        if (device->read_buffer) wined3d_buffer_decref(device->read_buffer);
        device->read_buffer = NULL;
        memset(&desc, 0, sizeof(desc));
        desc.byte_width = (max(size, 2 * GL_VK_READ_AHEAD) + 0xffff) & ~(VkDeviceSize)0xffff;
        desc.access = WINED3D_RESOURCE_ACCESS_CPU | WINED3D_RESOURCE_ACCESS_MAP_R | WINED3D_RESOURCE_ACCESS_MAP_W;
        if (FAILED(hr = wined3d_buffer_create(device->wined3d_device, &desc, NULL, NULL, &null_parent_ops, &device->read_buffer)))
            ERR("No buffer to read through, hr %#lx.\n", hr);
        device->read_buffer_size = device->read_buffer ? desc.byte_width : 0;
    }
    if ((staging = device->read_buffer))
    {
        box.left = first;
        box.right = last;
        wined3d_device_context_copy_sub_resource_region(device->context, wined3d_buffer_get_resource(staging), 0, 0, 0, 0,
                wined3d_buffer_get_resource(buffer->wined3d_buffer), 0, &box, 0);
        if (SUCCEEDED(hr = wined3d_device_context_map(device->context, wined3d_buffer_get_resource(staging), 0, &map, NULL, WINED3D_MAP_READ)))
        {
            /* Only the bytes of the ranges: between them the memory may be newer. */
            for (i = 0; i < buffer->range_count; ++i)
            {
                VkDeviceSize b = max(buffer->ranges[i].begin, first), e = min(buffer->ranges[i].end, last);
                if (b < e) memcpy((char *)buffer->memory->data + buffer->offset + b, (const char *)map.data + (b - first), e - b);
            }
            wined3d_device_context_unmap(device->context, wined3d_buffer_get_resource(staging), 0);
        }
        else ERR("Cannot map what was read, hr %#lx.\n", hr);
    }
    }
    QueryPerformanceCounter(&stop);
    device->perf.readback_ticks += stop.QuadPart - start.QuadPart;
    ranges_remove(buffer, first, last);
    if (buffer->pending)
    {
        struct gl_vk_buffer *other;

        if (!buffer->range_count)
        {
            buffer->pending = FALSE;
            list_remove(&buffer->pending_entry);
        }
        LIST_FOR_EACH_ENTRY(other, &pending_buffers, struct gl_vk_buffer, pending_entry)
            if (other->memory == buffer->memory) protect_ranges(other, PAGE_NOACCESS);
    }
    LeaveCriticalSection(&pending_cs);
}

char *gl_vk_buffer_memory(struct gl_vk_device *device, struct gl_vk_buffer *buffer, VkDeviceSize offset, VkDeviceSize size,
        enum gl_vk_memory_access write)
{
    VkDeviceSize begin = offset, end = offset + size;

    /* Bytes that are all written need not be fetched; in memory the program can map their pages are closed and
     * hold other bytes too, so there they are. */
    if (write == GL_VK_MEMORY_OVERWRITE && !buffer->memory->type) ranges_remove(buffer, begin, end);

    /* Where the program can map the memory whole pages are closed. */
    if (buffer->memory->type && buffer->range_count)
    {
        begin = (buffer->offset + offset) & ~PAGE_MASK;
        begin = begin > buffer->offset ? begin - buffer->offset : 0;
        end = ((buffer->offset + offset + size + PAGE_MASK) & ~PAGE_MASK) - buffer->offset;
    }
    if (ranges_overlap(buffer, begin, end))
    {
        TRACE_(vulkan_perf)("A command reads back buffer %p usage %#x (offset %#I64x, size %#I64x, write %d).\n", buffer, buffer->usage,
                offset, size, write);
        buffer_read_back(device, buffer, begin, end);
    }
    if (write) memory_mark(device, buffer->memory, buffer->offset + offset, size);
    return (char *)buffer->memory->data + buffer->offset + offset;
}

/* The wined3d buffer got "size" bytes from "offset" that the memory has not: a shader wrote them, or a copy. */
static void buffer_written(struct gl_vk_device *device, struct gl_vk_buffer *buffer, VkDeviceSize offset, VkDeviceSize size)
{
    BOOL was_empty = !buffer->range_count;

    if (offset >= buffer->size) return;
    if (size == VK_WHOLE_SIZE || offset + size > buffer->size) size = buffer->size - offset;
    ranges_add(buffer, offset, offset + size);
    pending_changed(device, buffer, was_empty);
}

/* A copy between buffers: in memory, or between the wined3d buffers when the source has bytes the memory has not
 * (no result of a shader is fetched for a copy). */
void gl_vk_buffer_copy(struct gl_vk_device *device, struct gl_vk_buffer *dst, VkDeviceSize dst_offset, struct gl_vk_buffer *src,
        VkDeviceSize src_offset, VkDeviceSize size)
{
    struct wined3d_box box = {src_offset, 0, src_offset + size, 1, 0, 1};
    struct wined3d_buffer *src_buffer, *dst_buffer;

    if (ranges_overlap(src, src_offset, src_offset + size) && (src_buffer = buffer_for_draw(device, src))
            && (dst_buffer = buffer_for_draw(device, dst)))
    {
        TRACE_(vulkan_perf)("GPU copy of %#I64x bytes: from buffer %p (usage %#x, memory type %u, %u ranges) at %#I64x to %p (usage %#x, "
                "memory type %u) at %#I64x.\n", size, src, src->usage, src->memory->type, src->range_count, src_offset, dst, dst->usage,
                dst->memory->type, dst_offset);
        wined3d_device_context_copy_sub_resource_region(device->context, wined3d_buffer_get_resource(dst_buffer), 0, dst_offset, 0, 0,
                wined3d_buffer_get_resource(src_buffer), 0, &box, 0);
        buffer_written(device, dst, dst_offset, size);
        return;
    }
    memmove(gl_vk_buffer_memory(device, dst, dst_offset, size, GL_VK_MEMORY_OVERWRITE),
            gl_vk_buffer_memory(device, src, src_offset, size, GL_VK_MEMORY_READ), size);
}

static struct wined3d_unordered_access_view *unordered_view(struct gl_vk_device *device, struct gl_vk_descriptor *d)
{
    struct wined3d_unordered_access_view **view;
    struct wined3d_resource *resource;
    struct wined3d_view_desc desc;
    HRESULT hr;

    memset(&desc, 0, sizeof(desc));
    if (d->view)
    {
        view = &d->view->unordered;
        if (*view) return *view;
        resource = wined3d_texture_get_resource(d->view->image->texture);
        desc.format_id = gl_vk_image_format(d->view->image, d->view->format);
        desc.u.texture.level_idx = d->view->range.baseMipLevel;
        desc.u.texture.level_count = 1;
        if (d->view->image->type == VK_IMAGE_TYPE_3D)
            desc.u.texture.layer_count = max(d->view->image->extent.depth >> d->view->range.baseMipLevel, 1);
        else
        {
            desc.u.texture.layer_idx = d->view->range.baseArrayLayer;
            desc.u.texture.layer_count = d->view->range.layerCount;
            if (d->view->type == VK_IMAGE_VIEW_TYPE_1D_ARRAY || d->view->type == VK_IMAGE_VIEW_TYPE_2D_ARRAY
                    || d->view->type == VK_IMAGE_VIEW_TYPE_CUBE || d->view->type == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY)
                desc.flags |= WINED3D_VIEW_TEXTURE_ARRAY;
        }
    }
    else
    {
        struct gl_vk_buffer *buffer = d->buffer_view ? d->buffer_view->buffer : d->buffer;
        VkDeviceSize offset = d->buffer_view ? d->buffer_view->offset : d->offset;
        VkDeviceSize range = d->buffer_view ? d->buffer_view->range : d->range;
        struct wined3d_buffer *wined3d_buffer;
        struct gl_vk_range_view *range_view;
        unsigned int texel = 4;

        if (!(wined3d_buffer = buffer_for_draw(device, buffer))) return NULL;
        if (!(range_view = buffer_range_view(buffer, offset, range, d->buffer_view ? d->buffer_view->format : 0))) return NULL;
        view = &range_view->unordered;
        if (*view) return *view;
        resource = wined3d_buffer_get_resource(wined3d_buffer);
        if (d->buffer_view)
        {
            desc.format_id = gl_vk_wined3d_format(d->buffer_view->format);
            texel = max(wined3d_calculate_format_pitch(device->physical_device->adapter, desc.format_id, 1), 1);
        }
        else
        {
            desc.format_id = WINED3DFMT_R32_TYPELESS;
            desc.flags = WINED3D_VIEW_BUFFER_RAW;
        }
        if (range == VK_WHOLE_SIZE) range = buffer->size - offset;
        desc.u.buffer.start_idx = offset / texel;
        desc.u.buffer.count = range / texel;
    }
    if (d->view)
        TRACE_(vulkan_perf)("First unordered access through view %p: format %u, image %p %ux%ux%u, type %u, level %u, layers %u+%u.\n",
                d->view, d->view->format, d->view->image, d->view->image->extent.width, d->view->image->extent.height,
                d->view->image->extent.depth, d->view->type, desc.u.texture.level_idx, desc.u.texture.layer_idx, desc.u.texture.layer_count);
    if (FAILED(hr = wined3d_unordered_access_view_create(&desc, resource, NULL, &null_parent_ops, view)))
        ERR("No unordered access view, format %#x, hr %#lx.\n", desc.format_id, hr);
    return *view;
}

static struct wined3d_shader_resource_view *view_for_draw(struct gl_vk_image_view *view)
{
    struct wined3d_view_desc desc;
    HRESULT hr;

    if (!view) return NULL;
    if (view->resource) return view->resource;
    memset(&desc, 0, sizeof(desc));
    desc.format_id = gl_vk_image_format(view->image, view->format);
    /* A view of the stencil aspect alone reads the stencil values, as unsigned integers; another view of a depth and
     * stencil image reads the depth. */
    if (view->image->format == VK_FORMAT_D24_UNORM_S8_UINT)
        desc.format_id = view->range.aspectMask == VK_IMAGE_ASPECT_STENCIL_BIT ? WINED3DFMT_X24_TYPELESS_G8_UINT
                : WINED3DFMT_R24_UNORM_X8_TYPELESS;
    else if (view->image->format == VK_FORMAT_D32_SFLOAT_S8_UINT)
        desc.format_id = view->range.aspectMask == VK_IMAGE_ASPECT_STENCIL_BIT ? WINED3DFMT_X32_TYPELESS_G8X24_UINT
                : WINED3DFMT_R32_FLOAT_X8X24_TYPELESS;
    desc.u.texture.level_idx = view->range.baseMipLevel;
    desc.u.texture.level_count = view->range.levelCount;
    desc.u.texture.layer_idx = view->range.baseArrayLayer;
    desc.u.texture.layer_count = view->range.layerCount;
    if (view->type == VK_IMAGE_VIEW_TYPE_CUBE || view->type == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY) desc.flags |= WINED3D_VIEW_TEXTURE_CUBE;
    if (view->type == VK_IMAGE_VIEW_TYPE_1D_ARRAY || view->type == VK_IMAGE_VIEW_TYPE_2D_ARRAY || view->type == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY)
        desc.flags |= WINED3D_VIEW_TEXTURE_ARRAY;
    if (FAILED(hr = wined3d_shader_resource_view_create(&desc, wined3d_texture_get_resource(view->image->texture), NULL,
            &null_parent_ops, &view->resource)))
        ERR("No resource view of format %u, type %u, hr %#lx.\n", view->format, view->type, hr);
    else if (view->image->texture_format != WINED3DFMT_A8_UNORM)
    {
        /* Where the view's components are in what wined3d's view reads: in their places, but for the stencil, which a
         * Vulkan view has in red (then 0, 0, 1) and wined3d's format in green. The view's own mapping goes on top. */
        const uint8_t stencil[4] = {1, 4, 4, 5}, plain[4] = {0, 1, 2, 3};
        const uint8_t *base = desc.format_id == WINED3DFMT_X24_TYPELESS_G8_UINT || desc.format_id == WINED3DFMT_X32_TYPELESS_G8X24_UINT
                ? stencil : plain;
        const VkComponentSwizzle swizzles[4] = {view->components.r, view->components.g, view->components.b, view->components.a};
        uint8_t mapping[4];
        unsigned int i;

        for (i = 0; i < 4; ++i)
        {
            if (swizzles[i] == VK_COMPONENT_SWIZZLE_ZERO) mapping[i] = 4;
            else if (swizzles[i] == VK_COMPONENT_SWIZZLE_ONE) mapping[i] = 5;
            else if (swizzles[i] >= VK_COMPONENT_SWIZZLE_R && swizzles[i] <= VK_COMPONENT_SWIZZLE_A)
                mapping[i] = base[swizzles[i] - VK_COMPONENT_SWIZZLE_R];
            else mapping[i] = base[i];
        }
        if (memcmp(mapping, plain, sizeof(mapping))) wined3d_shader_resource_view_set_component_mapping(view->resource, mapping);
    }
    return view->resource;
}

/* A texel buffer view, or a storage buffer's range as 32-bit words, for a shader to read. */
static struct wined3d_shader_resource_view *buffer_view_for_draw(struct gl_vk_device *device, struct gl_vk_descriptor *d)
{
    struct wined3d_shader_resource_view **view;
    struct wined3d_buffer *wined3d_buffer;
    struct wined3d_view_desc desc;
    struct gl_vk_buffer *buffer;
    VkDeviceSize offset, range;
    unsigned int texel;
    HRESULT hr;

    memset(&desc, 0, sizeof(desc));
    if (d->buffer_view)
    {
        buffer = d->buffer_view->buffer;
        offset = d->buffer_view->offset;
        range = d->buffer_view->range;
        view = &d->buffer_view->resource;
        desc.format_id = gl_vk_wined3d_format(d->buffer_view->format);
        texel = wined3d_calculate_format_pitch(device->physical_device->adapter, desc.format_id, 1);
    }
    else
    {
        struct gl_vk_range_view *range_view;

        buffer = d->buffer;
        offset = d->offset;
        range = d->range;
        if (!(range_view = buffer_range_view(buffer, offset, range, 0))) return NULL;
        view = &range_view->resource;
        desc.format_id = WINED3DFMT_R32_TYPELESS;
        desc.flags = WINED3D_VIEW_BUFFER_RAW;
        texel = 4;
    }
    if (!(wined3d_buffer = buffer_for_draw(device, buffer)) || !texel) return NULL;
    if (*view) return *view;
    if (range == VK_WHOLE_SIZE) range = buffer->size - offset;
    desc.u.buffer.start_idx = offset / texel;
    desc.u.buffer.count = range / texel;
    if (FAILED(hr = wined3d_shader_resource_view_create(&desc, wined3d_buffer_get_resource(wined3d_buffer), NULL, &null_parent_ops, view)))
        ERR("No view of a buffer, format %#x, %u texels from %u, hr %#lx.\n", desc.format_id, desc.u.buffer.count,
                desc.u.buffer.start_idx, hr);
    return *view;
}

/* In a captured frame: "size" bytes of a buffer a draw reads, from "offset", as the wined3d buffer has them, in
 * <dump directory>\cap\buf-<buffer>-<offset>-<size>.bin, once for each range in a frame; the trace says how they
 * differ from the memory outside the ranges the wined3d buffer has newer. */
static void capture_buffer(struct gl_vk_device *device, struct gl_vk_buffer *buffer, VkDeviceSize offset, VkDeviceSize size,
        const char *what)
{
    static struct { const struct gl_vk_buffer *buffer; VkDeviceSize offset, size; } seen[512];
    static unsigned int seen_count, seen_draw;
    struct wined3d_box box = {offset, 0, offset + size, 1, 0, 1};
    VkDeviceSize i, different = 0, first = 0, newer = 0;
    struct wined3d_buffer_desc desc;
    struct wined3d_buffer *staging;
    struct wined3d_map_desc map;
    const unsigned char *memory;
    unsigned int n;
    char name[96];

    if (!buffer || !buffer->memory || !buffer->wined3d_buffer || offset >= buffer->size) return;
    size = min(size, buffer->size - offset);
    box.right = offset + size;
    if (!size || size > 4 * 1024 * 1024) return;
    if (device->dump_draw < seen_draw) seen_count = 0;
    seen_draw = device->dump_draw;
    for (n = 0; n < seen_count; ++n)
        if (seen[n].buffer == buffer && seen[n].offset == offset && seen[n].size == size) return;
    if (seen_count < ARRAY_SIZE(seen))
    {
        seen[seen_count].buffer = buffer; seen[seen_count].offset = offset; seen[seen_count++].size = size;
    }
    memset(&desc, 0, sizeof(desc));
    desc.byte_width = (size + 15) & ~(VkDeviceSize)15;
    desc.access = WINED3D_RESOURCE_ACCESS_CPU | WINED3D_RESOURCE_ACCESS_MAP_R | WINED3D_RESOURCE_ACCESS_MAP_W;
    if (FAILED(wined3d_buffer_create(device->wined3d_device, &desc, NULL, NULL, &null_parent_ops, &staging))) return;
    wined3d_device_context_copy_sub_resource_region(device->context, wined3d_buffer_get_resource(staging), 0, 0, 0, 0,
            wined3d_buffer_get_resource(buffer->wined3d_buffer), 0, &box, 0);
    if (SUCCEEDED(wined3d_device_context_map(device->context, wined3d_buffer_get_resource(staging), 0, &map, NULL, WINED3D_MAP_READ)))
    {
        snprintf(name, sizeof(name), "buf-%p-%I64x-%I64x.bin", buffer, offset, size);
        gl_vk_dump_file(name, map.data, size);
        memory = (const unsigned char *)buffer->memory->data + buffer->offset + offset;
        for (i = 0; i < size; ++i)
        {
            if (ranges_overlap(buffer, offset + i, offset + i + 1)) { ++newer; continue; }
            if (memory[i] == ((const unsigned char *)map.data)[i]) continue;
            if (!different++) first = i;
        }
        TRACE_(vulkan_perf)("    draw %u, %s: buffer %p +%#I64x/%#I64x in cap\\%s; %I64u bytes differ from the memory (the first at +%#I64x), "
                "%I64u bytes are newer in the wined3d buffer.\n", device->dump_draw, what, buffer, offset, size, name, different, first, newer);
        wined3d_device_context_unmap(device->context, wined3d_buffer_get_resource(staging), 0);
    }
    wined3d_buffer_decref(staging);
}

/* The slot's constant buffer with "size" bytes of "buffer" from "offset" in it. */
static struct wined3d_buffer *uniform_buffer(struct gl_vk_device *device, unsigned int stage, unsigned int slot,
        struct gl_vk_buffer *buffer, VkDeviceSize offset, VkDeviceSize size, unsigned int declared, unsigned int *bound_size)
{
    struct wined3d_box box = {0, 0, 0, 1, 0, 1};
    struct wined3d_buffer_desc desc;
    unsigned int capacity;

    if (slot >= ARRAY_SIZE(device->uniform_buffers[stage]) || !size) return NULL;
    size = min(size, declared ? declared : 65536);
    if (device->uniform_buffers[stage][slot].size < size)
    {
        for (capacity = 256; capacity < size; capacity *= 2) ;
        if (device->uniform_buffers[stage][slot].buffer) wined3d_buffer_decref(device->uniform_buffers[stage][slot].buffer);
        device->uniform_buffers[stage][slot].buffer = NULL;
        device->uniform_buffers[stage][slot].size = 0;
        memset(&desc, 0, sizeof(desc));
        desc.byte_width = capacity;
        desc.bind_flags = WINED3D_BIND_CONSTANT_BUFFER;
        desc.access = WINED3D_RESOURCE_ACCESS_GPU;
        if (FAILED(wined3d_buffer_create(device->wined3d_device, &desc, NULL, NULL, &null_parent_ops,
                &device->uniform_buffers[stage][slot].buffer))) return NULL;
        device->uniform_buffers[stage][slot].size = capacity;
        device->uniform_buffers[stage][slot].source = NULL;
    }
    /* The same bytes as the last time, unwritten since (by their pages' write stamps), are there already: programs
     * bind the same range, their view's constants for one, for draw after draw. */
    memory_poll(device, buffer->memory);
    if (device->uniform_buffers[stage][slot].source == buffer && device->uniform_buffers[stage][slot].source_offset == offset
            && device->uniform_buffers[stage][slot].source_size == size && !buffer->range_count)
    {
        const struct gl_vk_memory *memory = buffer->memory;
        SIZE_T page = (buffer->offset + offset) >> PAGE_SHIFT, last = (buffer->offset + offset + size - 1) >> PAGE_SHIFT;

        while (page <= last && page < memory->page_count && memory->stamps[page] <= device->uniform_buffers[stage][slot].stamp) ++page;
        if (page > last)
        {
            ++device->perf.uniform_kept;
            *bound_size = device->uniform_buffers[stage][slot].size;
            return device->uniform_buffers[stage][slot].buffer;
        }
    }
    device->uniform_buffers[stage][slot].source = buffer;
    device->uniform_buffers[stage][slot].source_offset = offset;
    device->uniform_buffers[stage][slot].source_size = size;
    device->uniform_buffers[stage][slot].stamp = device->write_stamp;
    box.right = size;
    ++device->perf.uniform_uploads;
    device->perf.uniform_upload_bytes += size;
    read_reason = GL_VK_READ_UNIFORM;
    wined3d_device_context_update_sub_resource(device->context, wined3d_buffer_get_resource(device->uniform_buffers[stage][slot].buffer),
            0, &box, gl_vk_buffer_memory(device, buffer, offset, size, GL_VK_MEMORY_READ), size, size, 0);
    read_reason = GL_VK_READ_OTHER;
    *bound_size = device->uniform_buffers[stage][slot].size;
    return device->uniform_buffers[stage][slot].buffer;
}

/* "written", for a compute stage: the buffers its unordered access views write, up to "written_max". */
static void bind_stage_slots(struct gl_vk_device *device, struct gl_vk_bind_state *state, unsigned int point,
        const struct gl_vk_pipeline_stage *stage, unsigned int stage_index, struct gl_vk_descriptor **written, uint32_t *written_count,
        uint32_t written_max)
{
    enum wined3d_shader_type type = shader_types[stage_index];
    uint32_t i, j;

    for (i = 0; i < stage->binding_count; ++i)
    {
        const struct gl_vk_slot_binding *b = &stage->bindings[i];
        struct gl_vk_descriptor_set *set = b->set < ARRAY_SIZE(state->sets[point]) ? state->sets[point][b->set] : NULL;
        const struct gl_vk_layout_binding *layout_binding;

        if (!set || b->binding >= set->layout->binding_count)
        {
            if (device->dump_frame) TRACE_(vulkan_perf)("  stage %u slot type %u #%u: set %u binding %u has no set bound.\n", stage_index,
                    b->type, b->slot, b->set, b->binding);
            continue;
        }
        layout_binding = &set->layout->bindings[b->binding];
        for (j = 0; j < b->count; ++j)
        {
            struct gl_vk_descriptor *d = set_descriptor(set, b->binding, j);

            if (!d) break;
            if (device->dump_frame)
                TRACE_(vulkan_perf)("  stage %u slot type %u #%u: set %u binding %u[%u] (layout type %u): buffer %p +%#I64x/%#I64x, view %p "
                        "(format %u, image %p %ux%u), sampler %p, buffer view %p.\n", stage_index, b->type, b->slot + j, b->set, b->binding, j,
                        layout_binding->type, d->buffer, d->offset, d->range, d->view, d->view ? d->view->format : 0,
                        d->view ? d->view->image : NULL, d->view ? d->view->image->extent.width : 0,
                        d->view ? d->view->image->extent.height : 0, d->sampler, d->buffer_view);
            /* In a captured frame: small textures a draw reads (their first level, layer or slice). */
            if (device->dump_frame && !device->dump_start_frame && d->view && b->type == VKD3D_SHADER_DESCRIPTOR_TYPE_SRV
                    && d->view->image->extent.width <= 64
                    && d->view->image->samples == VK_SAMPLE_COUNT_1_BIT && !gl_vk_format_is_depth(d->view->format))
            {
                char name[80];

                snprintf(name, sizeof(name), "tex-before-pass-%03u-s%u-b%u-fmt%u-%ux%ux%u", device->dump_frame, b->set, b->binding,
                        d->view->format, d->view->image->extent.width, d->view->image->extent.height, d->view->image->extent.depth);
                if (d->view->image->type == VK_IMAGE_TYPE_3D) gl_vk_dump_slice(device, d->view->image, d->view->range.baseMipLevel, name);
                else
                gl_vk_dump_texture(device, d->view->image->texture, d->view->range.baseArrayLayer * d->view->image->levels
                        + d->view->range.baseMipLevel, max(d->view->image->extent.width >> d->view->range.baseMipLevel, 1),
                        max(d->view->image->extent.height >> d->view->range.baseMipLevel, 1), name);
            }
            /* In a captured frame: the first words of a storage buffer range, as the wined3d buffer has them. */
            if (device->dump_frame && d->buffer && !type_is_dynamic(layout_binding->type) && b->type != VKD3D_SHADER_DESCRIPTOR_TYPE_CBV
                    && d->offset + 16 <= d->buffer->size && buffer_for_draw(device, d->buffer))
            {
                struct gl_vk_range saved = {d->offset, d->offset + 16};
                const uint32_t *w;

                /* Fetch what a shader wrote there, without marking the memory as written by a command. */
                w = (const uint32_t *)gl_vk_buffer_memory(device, d->buffer, saved.begin, 16, GL_VK_MEMORY_READ);
                TRACE_(vulkan_perf)("    storage range of set %u binding %u: words %08x %08x %08x %08x (floats %g %g %g %g).\n", b->set,
                        b->binding, w[0], w[1], w[2], w[3], *(const float *)&w[0], *(const float *)&w[1], *(const float *)&w[2],
                        *(const float *)&w[3]);
                if (!point && b->type == VKD3D_SHADER_DESCRIPTOR_TYPE_SRV && !d->buffer_view)
                {
                    char what[48];

                    snprintf(what, sizeof(what), "stage %u set %u binding %u", stage_index, b->set, b->binding);
                    capture_buffer(device, d->buffer, d->offset, d->range == VK_WHOLE_SIZE ? d->buffer->size - d->offset : d->range, what);
                }
            }
            switch (b->type)
            {
                case VKD3D_SHADER_DESCRIPTOR_TYPE_CBV:
                {
                    struct wined3d_constant_buffer_state cb = {0};
                    VkDeviceSize offset = d->offset;

                    if (type_is_dynamic(layout_binding->type) && layout_binding->first_dynamic + j < ARRAY_SIZE(state->dynamic_offsets[point][b->set]))
                        offset += state->dynamic_offsets[point][b->set][layout_binding->first_dynamic + j];
                    if (device->dump_frame && d->buffer && d->buffer->memory && offset + 32 <= d->buffer->size)
                    {
                        const float *f = (const float *)((const char *)d->buffer->memory->data + d->buffer->offset + offset);
                        const uint32_t *w = (const uint32_t *)f;
                        if (device->dump_start_frame && b->slot + j < ARRAY_SIZE(stage->cb_size) && stage->cb_size[b->slot + j]
                                && offset + stage->cb_size[b->slot + j] <= d->buffer->size)
                            gl_vk_dump_uniform(stage->module_hash, b->set, b->binding, f, stage->cb_size[b->slot + j]);
                        if (!point && !device->dump_start_frame && b->slot + j < ARRAY_SIZE(stage->cb_size) && stage->cb_size[b->slot + j]
                                && offset + stage->cb_size[b->slot + j] <= d->buffer->size)
                        {
                            char name[64];

                            snprintf(name, sizeof(name), "draw-%04u-stage%u-s%u-b%u.bin", device->dump_draw, stage_index, b->set, b->binding);
                            gl_vk_dump_file(name, f, stage->cb_size[b->slot + j]);
                        }
                        TRACE_(vulkan_perf)("    uniform range of set %u binding %u at %#I64x (declared %u bytes): %g %g %g %g | %g %g %g %g "
                                "(words %08x %08x %08x %08x).\n", b->set, b->binding, offset,
                                b->slot + j < ARRAY_SIZE(stage->cb_size) ? stage->cb_size[b->slot + j] : 0, f[0], f[1], f[2], f[3], f[4],
                                f[5], f[6], f[7], w[0], w[1], w[2], w[3]);
                    }
                    if (d->buffer && d->buffer->memory && offset < d->buffer->size)
                        cb.buffer = uniform_buffer(device, stage_index, b->slot + j, d->buffer, offset,
                                d->range == VK_WHOLE_SIZE ? d->buffer->size - offset : min(d->range, d->buffer->size - offset),
                                b->slot + j < ARRAY_SIZE(stage->cb_size) ? stage->cb_size[b->slot + j] : 0, &cb.size);
                    wined3d_device_context_set_constant_buffers(device->context, type, b->slot + j, 1, &cb);
                    break;
                }
                case VKD3D_SHADER_DESCRIPTOR_TYPE_SRV:
                {
                    struct wined3d_shader_resource_view *view = d->view ? view_for_draw(d->view) : buffer_view_for_draw(device, d);
                    wined3d_device_context_set_shader_resource_views(device->context, type, b->slot + j, 1, &view);
                    break;
                }
                case VKD3D_SHADER_DESCRIPTOR_TYPE_SAMPLER:
                {
                    struct wined3d_sampler *sampler = d->sampler ? d->sampler->sampler : NULL;
                    wined3d_device_context_set_samplers(device->context, type, b->slot + j, 1, &sampler);
                    break;
                }
                default:
                {
                    struct wined3d_unordered_access_view *view = unordered_view(device, d);
                    struct gl_vk_buffer *buffer = d->view ? NULL : d->buffer_view ? d->buffer_view->buffer : d->buffer;

                    if (type != WINED3D_SHADER_TYPE_COMPUTE && type != WINED3D_SHADER_TYPE_PIXEL)
                    {
                        static LONG reported;
                        unimplemented(&reported, "Storage images and buffers written by stages before the fragment stage");
                        break;
                    }
                    wined3d_device_context_set_unordered_access_views(device->context,
                            type == WINED3D_SHADER_TYPE_COMPUTE ? WINED3D_PIPELINE_COMPUTE : WINED3D_PIPELINE_GRAPHICS, b->slot + j, 1, &view, NULL);
                    if (buffer && written && *written_count < written_max) written[(*written_count)++] = d;
                    break;
                }
            }
        }
    }
}

static void dispatch(struct gl_vk_device *device, struct gl_vk_bind_state *state, uint32_t x, uint32_t y, uint32_t z,
        struct gl_vk_buffer *indirect, VkDeviceSize indirect_offset);
static void bind_draw_parameters(struct gl_vk_device *device, const struct gl_vk_pipeline *pipeline, unsigned int first_stage,
        unsigned int last_stage, const uint32_t parameters[8], struct wined3d_shader_resource_view *arguments);

void gl_vk_dispatch(struct gl_vk_device *device, struct gl_vk_bind_state *state, uint32_t x, uint32_t y, uint32_t z)
{
    dispatch(device, state, x, y, z, NULL, 0);
}

void gl_vk_dispatch_indirect(struct gl_vk_device *device, struct gl_vk_bind_state *state, struct gl_vk_buffer *buffer, VkDeviceSize offset)
{
    dispatch(device, state, 0, 0, 0, buffer, offset);
}

static void dispatch(struct gl_vk_device *device, struct gl_vk_bind_state *state, uint32_t x, uint32_t y, uint32_t z,
        struct gl_vk_buffer *indirect, VkDeviceSize indirect_offset)
{
    struct wined3d_buffer *arguments = indirect ? buffer_for_draw(device, indirect) : NULL;
    struct gl_vk_pipeline *pipeline = state->pipelines[1];
    struct wined3d_unordered_access_view *none[8] = {NULL};
    struct wined3d_constant_buffer_state cb = {0};
    struct wined3d_box box = {0, 0, sizeof(state->push_constants), 1, 0, 1};
    struct gl_vk_pipeline_stage *stage;
    struct gl_vk_descriptor *written[16];
    struct wined3d_buffer_desc desc;
    uint32_t written_count = 0, i;

    if (device->dump_frame)
        TRACE_(vulkan_perf)("dispatch: pipeline %p%s, %u x %u x %u.\n", pipeline, pipeline && pipeline->complete ? "" : " (incomplete)", x, y, z);
    if (!pipeline || !pipeline->complete) return;
    stage = &pipeline->stages[GL_VK_STAGE_CS];
    wined3d_device_context_set_shader(device->context, WINED3D_SHADER_TYPE_COMPUTE, stage->shader);
    bind_stage_slots(device, state, 1, stage, GL_VK_STAGE_CS, written, &written_count, ARRAY_SIZE(written));
    if (stage->push_constant_slot != ~0u)
    {
        if (!device->push_constant_buffers[GL_VK_STAGE_CS])
        {
            memset(&desc, 0, sizeof(desc));
            desc.byte_width = sizeof(state->push_constants);
            desc.bind_flags = WINED3D_BIND_CONSTANT_BUFFER;
            desc.access = WINED3D_RESOURCE_ACCESS_GPU;
            wined3d_buffer_create(device->wined3d_device, &desc, NULL, NULL, &null_parent_ops, &device->push_constant_buffers[GL_VK_STAGE_CS]);
        }
        if ((cb.buffer = device->push_constant_buffers[GL_VK_STAGE_CS]))
        {
            wined3d_device_context_update_sub_resource(device->context, wined3d_buffer_get_resource(cb.buffer), 0, &box,
                    state->push_constants, sizeof(state->push_constants), sizeof(state->push_constants), 0);
            cb.size = sizeof(state->push_constants);
            wined3d_device_context_set_constant_buffers(device->context, WINED3D_SHADER_TYPE_COMPUTE, stage->push_constant_slot, 1, &cb);
        }
    }
    {
        uint32_t parameters[8] = {0, 0, 0, 0, x, y, z};

        if (indirect && stage->draw_parameter_slot != ~0u)
        {
            read_reason = GL_VK_READ_ARGUMENTS;
            memcpy(&parameters[4], gl_vk_buffer_memory(device, indirect, indirect_offset, 3 * sizeof(uint32_t), GL_VK_MEMORY_READ),
                    3 * sizeof(uint32_t));
            read_reason = GL_VK_READ_OTHER;
        }
        bind_draw_parameters(device, pipeline, GL_VK_STAGE_CS, GL_VK_STAGE_CS, parameters, NULL);
    }
    ++device->perf.dispatches;
    if (!indirect) wined3d_device_context_dispatch(device->context, x, y, z);
    else if (arguments) wined3d_device_context_dispatch_indirect(device->context, arguments, indirect_offset);
    /* What a later stage reads must not stay bound as a target of this one. */
    wined3d_device_context_set_unordered_access_views(device->context, WINED3D_PIPELINE_COMPUTE, 0, ARRAY_SIZE(none), none, NULL);
    for (i = 0; i < written_count; ++i)
    {
        struct gl_vk_buffer *b = written[i]->buffer_view ? written[i]->buffer_view->buffer : written[i]->buffer;
        TRACE_(vulkan_perf)("A dispatch writes buffer %p (usage %#x, memory type %u, size %#I64x), descriptor offset %#I64x range %#I64x.\n",
                b, b->usage, b->memory->type, b->size, written[i]->buffer_view ? written[i]->buffer_view->offset : written[i]->offset,
                written[i]->buffer_view ? written[i]->buffer_view->range : written[i]->range);
        if (written[i]->buffer_view)
            buffer_written(device, written[i]->buffer_view->buffer, written[i]->buffer_view->offset, written[i]->buffer_view->range);
        else buffer_written(device, written[i]->buffer, written[i]->offset, written[i]->range);
    }
}

static void bind_push_constants(struct gl_vk_device *device, struct gl_vk_bind_state *state, const struct gl_vk_pipeline *pipeline,
        BOOL update)
{
    struct wined3d_box box = {0, 0, sizeof(state->push_constants), 1, 0, 1};
    struct wined3d_buffer_desc desc;
    unsigned int i;

    for (i = 0; i < GL_VK_STAGE_COUNT; ++i)
    {
        struct wined3d_constant_buffer_state cb = {0};

        if (!pipeline->stages[i].shader || pipeline->stages[i].push_constant_slot == ~0u) continue;
        if (!device->push_constant_buffers[i])
        {
            memset(&desc, 0, sizeof(desc));
            desc.byte_width = sizeof(state->push_constants);
            desc.bind_flags = WINED3D_BIND_CONSTANT_BUFFER;
            desc.access = WINED3D_RESOURCE_ACCESS_GPU;
            if (FAILED(wined3d_buffer_create(device->wined3d_device, &desc, NULL, NULL, &null_parent_ops, &device->push_constant_buffers[i])))
                continue;
            update = TRUE;
        }
        if (update)
            wined3d_device_context_update_sub_resource(device->context, wined3d_buffer_get_resource(device->push_constant_buffers[i]),
                    0, &box, state->push_constants, sizeof(state->push_constants), sizeof(state->push_constants), 0);
        cb.buffer = device->push_constant_buffers[i];
        cb.size = sizeof(state->push_constants);
        wined3d_device_context_set_constant_buffers(device->context, shader_types[i], pipeline->stages[i].push_constant_slot, 1, &cb);
    }
}

/* Gives the stages that read them the parameters of the draw or dispatch that follows. */
/* The parameters of a draw or dispatch for the stages that read them. "arguments" is the buffer of an indirect draw's
 * arguments that only the GPU has, with their byte offset in parameters[3] (the shader adds the two words there to the
 * first vertex and instance); NULL with the parameters whole. */
static void bind_draw_parameters(struct gl_vk_device *device, const struct gl_vk_pipeline *pipeline, unsigned int first_stage,
        unsigned int last_stage, const uint32_t parameters[8], struct wined3d_shader_resource_view *arguments)
{
    struct wined3d_box box = {0, 0, 8 * sizeof(uint32_t), 1, 0, 1};
    struct wined3d_buffer_desc desc;
    unsigned int i;

    for (i = first_stage; i <= last_stage; ++i)
    {
        struct wined3d_constant_buffer_state cb = {0};

        if (!pipeline->stages[i].shader || pipeline->stages[i].draw_parameter_slot == ~0u) continue;
        if (!device->draw_parameter_buffers[i])
        {
            memset(&desc, 0, sizeof(desc));
            desc.byte_width = 256;
            desc.bind_flags = WINED3D_BIND_CONSTANT_BUFFER;
            desc.access = WINED3D_RESOURCE_ACCESS_GPU;
            if (FAILED(wined3d_buffer_create(device->wined3d_device, &desc, NULL, NULL, &null_parent_ops, &device->draw_parameter_buffers[i])))
                continue;
            memset(device->draw_parameters[i], 0xff, sizeof(device->draw_parameters[i])); /* differs from any parameters */
        }
        if (memcmp(device->draw_parameters[i], parameters, sizeof(device->draw_parameters[i])))
        {
            memcpy(device->draw_parameters[i], parameters, sizeof(device->draw_parameters[i]));
            wined3d_device_context_update_sub_resource(device->context, wined3d_buffer_get_resource(device->draw_parameter_buffers[i]),
                    0, &box, parameters, 8 * sizeof(uint32_t), 8 * sizeof(uint32_t), 0);
        }
        cb.buffer = device->draw_parameter_buffers[i];
        cb.size = 256;
        wined3d_device_context_set_constant_buffers(device->context, shader_types[i], pipeline->stages[i].draw_parameter_slot, 1, &cb);
        if (pipeline->stages[i].draw_argument_slot != ~0u)
        {
            struct wined3d_shader_resource_view *view = arguments;

            if (!view)
            {
                if (!device->zero_arguments_view)
                {
                    static const uint32_t zeroes[4];
                    struct wined3d_sub_resource_data data = {zeroes};
                    struct wined3d_view_desc view_desc = {0};

                    memset(&desc, 0, sizeof(desc));
                    desc.byte_width = sizeof(zeroes);
                    desc.bind_flags = WINED3D_BIND_SHADER_RESOURCE;
                    desc.access = WINED3D_RESOURCE_ACCESS_GPU;
                    view_desc.format_id = WINED3DFMT_R32_TYPELESS;
                    view_desc.flags = WINED3D_VIEW_BUFFER_RAW;
                    view_desc.u.buffer.count = ARRAY_SIZE(zeroes);
                    if (SUCCEEDED(wined3d_buffer_create(device->wined3d_device, &desc, &data, NULL, &null_parent_ops, &device->zero_arguments)))
                        wined3d_shader_resource_view_create(&view_desc, wined3d_buffer_get_resource(device->zero_arguments), NULL,
                                &null_parent_ops, &device->zero_arguments_view);
                }
                view = device->zero_arguments_view;
            }
            wined3d_device_context_set_shader_resource_views(device->context, shader_types[i], pipeline->stages[i].draw_argument_slot,
                    1, &view);
        }
    }
}

/* TRUE if the pipeline draws nothing because both faces of its triangles are culled. With a geometry or tessellation
 * stage the primitives that reach the rasterizer are not known here: those draws are made, with no face culled. */
static BOOL culls_everything(const struct gl_vk_pipeline *pipeline)
{
    static LONG reported;

    if (!pipeline || !pipeline->cull_all) return FALSE;
    if (pipeline->stages[GL_VK_STAGE_GS].shader || pipeline->stages[GL_VK_STAGE_HS].shader || pipeline->stages[GL_VK_STAGE_DS].shader)
    {
        unimplemented(&reported, "Culling of both faces with a geometry or tessellation shader");
        return FALSE;
    }
    switch (pipeline->topology)
    {
        case WINED3D_PT_TRIANGLELIST:
        case WINED3D_PT_TRIANGLESTRIP:
        case WINED3D_PT_TRIANGLEFAN:
        case WINED3D_PT_TRIANGLELIST_ADJ:
        case WINED3D_PT_TRIANGLESTRIP_ADJ:
            return TRUE;
        default:
            return FALSE;
    }
}

/* The pipeline's depth and stencil state with the stencil masks commands set. */
static struct wined3d_depth_stencil_state *masked_depth_stencil(struct gl_vk_device *device, struct gl_vk_pipeline *pipeline,
        uint32_t compare_mask, uint32_t write_mask)
{
    struct wined3d_depth_stencil_state_desc desc = pipeline->depth_stencil_desc;
    struct wined3d_depth_stencil_state *depth_stencil;
    unsigned int i;

    compare_mask &= 0xff;
    write_mask &= 0xff;
    if (compare_mask == desc.stencil_read_mask && write_mask == desc.stencil_write_mask) return pipeline->depth_stencil;
    for (i = 0; i < ARRAY_SIZE(pipeline->mask_states); ++i)
        if (pipeline->mask_states[i].state && pipeline->mask_states[i].compare_mask == compare_mask
                && pipeline->mask_states[i].write_mask == write_mask)
            return pipeline->mask_states[i].state;
    desc.stencil_read_mask = compare_mask;
    desc.stencil_write_mask = write_mask;
    if (FAILED(wined3d_depth_stencil_state_create(device->wined3d_device, &desc, NULL, &null_parent_ops, &depth_stencil)))
        return pipeline->depth_stencil;
    i = pipeline->mask_next++ % ARRAY_SIZE(pipeline->mask_states);
    if (pipeline->mask_states[i].state) wined3d_depth_stencil_state_decref(pipeline->mask_states[i].state);
    pipeline->mask_states[i].compare_mask = compare_mask;
    pipeline->mask_states[i].write_mask = write_mask;
    pipeline->mask_states[i].state = depth_stencil;
    return depth_stencil;
}

/* The pipeline's rasterizer state with the depth bias a command set. */
static struct wined3d_rasterizer_state *biased_rasterizer(struct gl_vk_device *device, struct gl_vk_pipeline *pipeline, const float bias[3])
{
    struct wined3d_rasterizer_state_desc desc = pipeline->rasterizer_desc;
    struct wined3d_rasterizer_state *rasterizer;
    unsigned int i;

    for (i = 0; i < ARRAY_SIZE(pipeline->bias_states); ++i)
        if (pipeline->bias_states[i].state && !memcmp(pipeline->bias_states[i].bias, bias, sizeof(pipeline->bias_states[i].bias)))
            return pipeline->bias_states[i].state;
    desc.depth_bias = bias[0];
    desc.depth_bias_clamp = bias[1];
    desc.scale_bias = bias[2];
    if (FAILED(wined3d_rasterizer_state_create(device->wined3d_device, &desc, NULL, &null_parent_ops, &rasterizer)))
        return pipeline->rasterizer;
    i = pipeline->bias_next++ % ARRAY_SIZE(pipeline->bias_states);
    if (pipeline->bias_states[i].state) wined3d_rasterizer_state_decref(pipeline->bias_states[i].state);
    memcpy(pipeline->bias_states[i].bias, bias, sizeof(pipeline->bias_states[i].bias));
    pipeline->bias_states[i].state = rasterizer;
    return rasterizer;
}

/* Sets what changed since the last draw. FALSE: the pipeline cannot draw. */
static BOOL draw_prepare(struct gl_vk_device *device, struct gl_vk_bind_state *state, BOOL indexed)
{
    struct gl_vk_pipeline *pipeline = state->pipelines[0];
    struct wined3d_color blend_color;
    unsigned int i;

    if (!pipeline || !pipeline->complete) return FALSE;

    if (state->pipeline_dirty)
    {
        for (i = 0; i < GL_VK_STAGE_CS; ++i)
            wined3d_device_context_set_shader(device->context, shader_types[i], pipeline->stages[i].shader);
        state->viewport_dirty = state->depth_bounds_dirty = TRUE;
        wined3d_device_context_set_vertex_declaration(device->context, pipeline->declaration);
        wined3d_device_context_set_primitive_type(device->context, pipeline->topology, pipeline->patch_points);
        wined3d_device_context_set_primitive_restart(device->context, pipeline->primitive_restart);
        wined3d_device_context_set_rasterizer_state(device->context, pipeline->rasterizer);
        state->depth_bias_dirty = TRUE;
        /* The number of viewports is the pipeline's, whoever sets them. */
        state->viewport_dirty = state->scissor_dirty = TRUE;
        if (pipeline->has_viewport) memcpy(state->viewports, pipeline->viewports, sizeof(state->viewports));
        if (pipeline->has_scissor) memcpy(state->scissors, pipeline->scissors, sizeof(state->scissors));
        state->blend_dirty = state->stencil_dirty = state->bindings_dirty = state->vertex_dirty = state->push_dirty = TRUE;
    }
    if (state->depth_bias_dirty && pipeline->dynamic_depth_bias && state->has_depth_bias)
        wined3d_device_context_set_rasterizer_state(device->context, biased_rasterizer(device, pipeline, state->depth_bias));
    state->depth_bias_dirty = FALSE;
    if (state->blend_dirty)
    {
        const float *c = pipeline->blend_constants[0] || pipeline->blend_constants[1] || pipeline->blend_constants[2]
                || pipeline->blend_constants[3] ? pipeline->blend_constants : state->blend_constants;
        blend_color.r = c[0]; blend_color.g = c[1]; blend_color.b = c[2]; blend_color.a = c[3];
        wined3d_device_context_set_blend_state(device->context, pipeline->blend, &blend_color, pipeline->sample_mask);
    }
    if (state->stencil_dirty)
        wined3d_device_context_set_depth_stencil_state(device->context, masked_depth_stencil(device, pipeline,
                pipeline->dynamic_stencil_compare_mask ? state->stencil_compare_mask : pipeline->depth_stencil_desc.stencil_read_mask,
                pipeline->dynamic_stencil_write_mask ? state->stencil_write_mask : pipeline->depth_stencil_desc.stencil_write_mask),
                pipeline->dynamic_stencil_reference ? state->stencil_reference : pipeline->stencil_reference);
    if (state->viewport_dirty)
    {
        struct wined3d_viewport viewports[GL_VK_MAX_VIEWPORTS];
        BOOL negative = state->viewports[0].height < 0.0f;

        for (i = 0; i < pipeline->viewport_count; ++i)
        {
            const VkViewport *v = &state->viewports[i];
            struct wined3d_viewport viewport = {v->x, v->y, v->width, v->height, v->minDepth, v->maxDepth};

            if (viewport.height < 0.0f)
            {
                viewport.y += viewport.height;
                viewport.height = -viewport.height;
            }
            if ((v->height < 0.0f) != negative)
            {
                /* One shader variant draws to all of them: with the first one's direction. */
                static LONG reported;
                unimplemented(&reported, "Viewports of negative and of positive height in one draw");
            }
            viewports[i] = viewport;
        }
        wined3d_device_context_set_viewports(device->context, pipeline->viewport_count, viewports);
        wined3d_device_context_set_shader(device->context, shader_types[pipeline->last_stage],
                negative ? pipeline->unflipped : pipeline->stages[pipeline->last_stage].shader);
    }
    if (state->depth_bounds_dirty)
    {
        if (!pipeline->depth_bounds) wined3d_device_context_apply_depth_bounds(device->context, FALSE, 0.0f, 1.0f);
        else if (state->has_depth_bounds)
            wined3d_device_context_apply_depth_bounds(device->context, TRUE, state->depth_bounds[0], state->depth_bounds[1]);
        else wined3d_device_context_apply_depth_bounds(device->context, TRUE, pipeline->min_depth_bounds, pipeline->max_depth_bounds);
    }
    if (state->scissor_dirty)
    {
        RECT rects[GL_VK_MAX_VIEWPORTS];

        for (i = 0; i < pipeline->viewport_count; ++i)
        {
            const VkRect2D *r = &state->scissors[i];
            SetRect(&rects[i], r->offset.x, r->offset.y, r->offset.x + r->extent.width, r->offset.y + r->extent.height);
        }
        wined3d_device_context_set_scissor_rects(device->context, pipeline->viewport_count, rects);
    }
    if (state->vertex_dirty)
    {
        for (i = 0; i < ARRAY_SIZE(state->vertex_buffers); ++i)
        {
            struct wined3d_stream_state stream = {buffer_for_draw(device, state->vertex_buffers[i].buffer),
                    state->vertex_buffers[i].offset, pipeline->strides[i]};
            if (stream.buffer || state->pipeline_dirty) wined3d_device_context_set_stream_sources(device->context, i, 1, &stream);
        }
    }
    else
    {
        for (i = 0; i < ARRAY_SIZE(state->vertex_buffers); ++i) buffer_for_draw(device, state->vertex_buffers[i].buffer);
    }
    if (indexed)
    {
        struct wined3d_buffer *buffer = buffer_for_draw(device, state->index_buffer);
        if (state->index_dirty)
            wined3d_device_context_set_index_buffer(device->context, buffer,
                    state->index_type == VK_INDEX_TYPE_UINT16 ? WINED3DFMT_R16_UINT : WINED3DFMT_R32_UINT, state->index_offset);
        state->index_dirty = FALSE;
    }
    /* A command that wrote a buffer's memory since the descriptors were bound: the buffers they refer to are brought
     * up to date as they are bound. */
    if (state->bound_stamp != device->write_stamp) state->bindings_dirty = TRUE;
    if (state->bindings_dirty)
        for (i = 0; i < GL_VK_STAGE_CS; ++i)
            if (pipeline->stages[i].shader) bind_stage_slots(device, state, 0, &pipeline->stages[i], i, NULL, NULL, 0);
    if (state->push_dirty || state->pipeline_dirty) bind_push_constants(device, state, pipeline, state->push_dirty);
    state->pipeline_dirty = state->blend_dirty = state->stencil_dirty = state->viewport_dirty = state->scissor_dirty = FALSE;
    state->depth_bounds_dirty = FALSE;
    state->vertex_dirty = state->bindings_dirty = state->push_dirty = FALSE;
    state->bound_stamp = device->write_stamp;
    return TRUE;
}

/* In a captured frame: the vertex streams and the indices a draw reads, traced and written out (capture_buffer());
 * "index_bytes" of the index buffer from the offset it is bound at. */
static void capture_draw_inputs(struct gl_vk_device *device, const struct gl_vk_bind_state *state, const struct gl_vk_pipeline *pipeline,
        BOOL indexed, VkDeviceSize index_bytes)
{
    unsigned int b;

    if (indexed && state->index_buffer)
        capture_buffer(device, state->index_buffer, state->index_offset, max(index_bytes, 256), "indices");
    for (b = 0; b < 6; ++b)
    {
        struct gl_vk_buffer *vb = state->vertex_buffers[b].buffer;
        const uint32_t *w;
        char what[24];

        if (!vb || !vb->memory || state->vertex_buffers[b].offset + 16 > vb->size) continue;
        w = (const uint32_t *)((const char *)vb->memory->data + vb->offset + state->vertex_buffers[b].offset);
        TRACE_(vulkan_perf)("    stream %u: buffer %p (size %#I64x, usage %#x, %u ranges newer on the GPU) at %#I64x, stride %u: "
                "%08x %08x %08x %08x (%g %g %g %g).\n", b, vb, vb->size, vb->usage, vb->range_count,
                state->vertex_buffers[b].offset, pipeline->strides[b], w[0], w[1], w[2], w[3], ((const float *)w)[0],
                ((const float *)w)[1], ((const float *)w)[2], ((const float *)w)[3]);
        snprintf(what, sizeof(what), "stream %u", b);
        capture_buffer(device, vb, state->vertex_buffers[b].offset, 0x10000, what);
    }
}

void gl_vk_draw(struct gl_vk_device *device, struct gl_vk_bind_state *state, BOOL indexed, uint32_t count, uint32_t instance_count,
        uint32_t first, int32_t vertex_offset, uint32_t first_instance)
{
    if (device->dump_frame)
    {
        const struct gl_vk_pipeline *p = state->pipelines[0];

        state->bindings_dirty = TRUE;
        ++device->dump_draw;
        if (p) TRACE_(vulkan_perf)("draw %u: modules vertex %016I64x, hull %016I64x, domain %016I64x, geometry %016I64x, fragment %016I64x.\n",
                device->dump_draw, p->stages[GL_VK_STAGE_VS].module_hash, p->stages[GL_VK_STAGE_HS].module_hash,
                p->stages[GL_VK_STAGE_DS].module_hash, p->stages[GL_VK_STAGE_GS].module_hash, p->stages[GL_VK_STAGE_PS].module_hash);
        TRACE_(vulkan_perf)("draw: pipeline %p%s, %u %s, %u instances, viewport %g,%g %gx%g depth %g..%g; depth test %d write %d func %u, "
                "stencil %d ref %u, cull %u front_ccw %d, bias %g, topology %u, vertex offset %d, first %u; scissor %d,%d %ux%u%s, "
                "write masks %#x, blend %d, discard %d, sample mask %#x, pipeline viewport %d scissor %d.\n", p,
                p && p->complete ? "" : " (incomplete)", count, indexed ? "indices" : "vertices", instance_count, state->viewports[0].x,
                state->viewports[0].y, state->viewports[0].width, state->viewports[0].height, state->viewports[0].minDepth, state->viewports[0].maxDepth,
                p ? p->depth_stencil_desc.depth : 0, p ? p->depth_stencil_desc.depth_write : 0, p ? p->depth_stencil_desc.depth_func : 0,
                p ? p->depth_stencil_desc.stencil : 0, state->stencil_reference, p ? p->rasterizer_desc.cull_mode : 0,
                p ? p->rasterizer_desc.front_ccw : 0, p ? p->rasterizer_desc.depth_bias : 0.0f, p ? p->topology : 0, vertex_offset, first,
                state->scissors[0].offset.x, state->scissors[0].offset.y, state->scissors[0].extent.width, state->scissors[0].extent.height,
                state->scissor_dirty ? " (new)" : "", p ? p->write_masks : 0, p ? p->blend_enable : 0, p ? p->rasterizer_discard : 0,
                p ? p->sample_mask : 0, p ? p->has_viewport : 0, p ? p->has_scissor : 0);
    }
    if (device->dump_frame && state->vertex_buffers[0].buffer && state->vertex_buffers[0].buffer->memory
            && state->vertex_buffers[0].offset + 64 <= state->vertex_buffers[0].buffer->size)
    {
        const struct gl_vk_buffer *vb = state->vertex_buffers[0].buffer;
        const float *f = (const float *)((const char *)vb->memory->data + vb->offset + state->vertex_buffers[0].offset);

        TRACE_(vulkan_perf)("    vertex buffer 0: %p (usage %#x, size %#I64x, memory type %u, %u ranges the wined3d buffer has newer) at %#I64x, "
                "stride %u: %g %g %g %g | %g %g %g %g | %g %g %g %g | %g %g %g %g.\n", vb, vb->usage, vb->size, vb->memory->type,
                vb->range_count, state->vertex_buffers[0].offset, state->pipelines[0] ? state->pipelines[0]->strides[0] : 0, f[0], f[1],
                f[2], f[3], f[4], f[5], f[6], f[7], f[8], f[9], f[10], f[11], f[12], f[13], f[14], f[15]);
    }
    if (culls_everything(state->pipelines[0]) || !draw_prepare(device, state, indexed)) return;
    if (device->dump_frame)
    {
        TRACE_(vulkan_perf)("    draw %u: first instance %u, index buffer %p offset %#I64x type %u.\n", device->dump_draw, first_instance,
                indexed ? state->index_buffer : NULL, state->index_offset, state->index_type);
        capture_draw_inputs(device, state, state->pipelines[0], indexed, (VkDeviceSize)(first + count) * 4);
    }
    {
        const uint32_t base = indexed ? (uint32_t)vertex_offset : first;
        const uint32_t parameters[8] = {base, first_instance, 0, 0, 0, 0, 0, base};
        bind_draw_parameters(device, state->pipelines[0], GL_VK_STAGE_VS, GL_VK_STAGE_PS, parameters, NULL);
    }
    ++device->perf.draws;
    if (indexed) wined3d_device_context_draw_indexed(device->context, vertex_offset, first, count, first_instance, instance_count);
    else wined3d_device_context_draw(device->context, first, count, first_instance, instance_count);
}

/* A wined3d buffer with the index buffer's bytes from "offset" on, as they are; see struct gl_vk_index_tail. */
static struct wined3d_buffer *index_tail(struct gl_vk_device *device, struct gl_vk_buffer *buffer, VkDeviceSize offset)
{
    struct wined3d_box box = {offset, 0, buffer->size, 1, 0, 1};
    struct gl_vk_index_tail *tail = NULL;
    struct wined3d_buffer_desc desc;
    struct wined3d_buffer *source;
    unsigned int i;

    if (offset >= buffer->size || !(source = buffer_for_draw(device, buffer))) return NULL;
    for (i = 0; i < ARRAY_SIZE(buffer->index_tails); ++i)
        if (buffer->index_tails[i].buffer && buffer->index_tails[i].offset == offset) tail = &buffer->index_tails[i];
    if (!tail)
    {
        tail = &buffer->index_tails[buffer->index_tail_next++ % ARRAY_SIZE(buffer->index_tails)];
        if (tail->buffer) wined3d_buffer_decref(tail->buffer);
        tail->buffer = NULL;
        memset(&desc, 0, sizeof(desc));
        desc.byte_width = (buffer->size - offset + 15) & ~(VkDeviceSize)15;
        desc.bind_flags = WINED3D_BIND_INDEX_BUFFER;
        desc.access = WINED3D_RESOURCE_ACCESS_GPU;
        if (FAILED(wined3d_buffer_create(device->wined3d_device, &desc, NULL, NULL, &null_parent_ops, &tail->buffer))) return NULL;
        tail->offset = offset;
        tail->content_version = buffer->content_version - 1;
    }
    if (tail->content_version != buffer->content_version)
    {
        wined3d_device_context_copy_sub_resource_region(device->context, wined3d_buffer_get_resource(tail->buffer), 0, 0, 0, 0,
                wined3d_buffer_get_resource(source), 0, &box, 0);
        tail->content_version = buffer->content_version;
    }
    return tail->buffer;
}

void gl_vk_draw_indirect(struct gl_vk_device *device, struct gl_vk_bind_state *state, BOOL indexed, struct gl_vk_buffer *buffer,
        VkDeviceSize offset, uint32_t count, uint32_t stride)
{
    const struct gl_vk_pipeline *pipeline = state->pipelines[0];
    const VkDeviceSize size = (indexed ? 5 : 4) * sizeof(uint32_t);
    struct wined3d_buffer *arguments = NULL;
    uint32_t i;

    if (device->dump_frame)
    {
        state->bindings_dirty = TRUE;
        ++device->dump_draw;
        if (pipeline) TRACE_(vulkan_perf)("draw %u (indirect): pipeline %p, modules vertex %016I64x, hull %016I64x, domain %016I64x, "
                "geometry %016I64x, fragment %016I64x; depth test %d write %d func %u, cull %u front_ccw %d, bias %g, topology %u, "
                "viewport %g,%g %gx%g depth %g..%g.\n", device->dump_draw, pipeline, pipeline->stages[GL_VK_STAGE_VS].module_hash,
                pipeline->stages[GL_VK_STAGE_HS].module_hash, pipeline->stages[GL_VK_STAGE_DS].module_hash,
                pipeline->stages[GL_VK_STAGE_GS].module_hash, pipeline->stages[GL_VK_STAGE_PS].module_hash,
                pipeline->depth_stencil_desc.depth, pipeline->depth_stencil_desc.depth_write, pipeline->depth_stencil_desc.depth_func,
                pipeline->rasterizer_desc.cull_mode, pipeline->rasterizer_desc.front_ccw, pipeline->rasterizer_desc.depth_bias,
                pipeline->topology, state->viewports[0].x, state->viewports[0].y, state->viewports[0].width, state->viewports[0].height,
                state->viewports[0].minDepth, state->viewports[0].maxDepth);
    }
    if (!count || culls_everything(pipeline) || !draw_prepare(device, state, indexed) || !buffer || !buffer->memory) return;
    for (i = 0; i < count; ++i)
    {
        VkDeviceSize at = offset + (VkDeviceSize)i * stride, words_at = at + (indexed ? 3 : 2) * sizeof(uint32_t);
        BOOL on_gpu = ranges_overlap(buffer, at, at + size);

        struct wined3d_buffer *tail = NULL;

        /* wined3d's indirect draws take their indices from the start of the index buffer, whatever offset it is bound
         * with: with arguments that only the GPU has the draw takes them from a buffer that begins there; without
         * one the arguments are fetched, which waits for the GPU. */
        if (on_gpu && indexed && state->index_offset && !(tail = index_tail(device, state->index_buffer, state->index_offset)))
            on_gpu = FALSE;
        if (!on_gpu)
        {
            /* The memory has the arguments: the draw they describe is made, as a draw that is not indirect. */
            const uint32_t *words;

            read_reason = GL_VK_READ_ARGUMENTS;
            words = (const uint32_t *)gl_vk_buffer_memory(device, buffer, at, size, GL_VK_MEMORY_READ);
            read_reason = GL_VK_READ_OTHER;
            if (device->dump_frame)
            {
                const struct gl_vk_buffer *ib = indexed ? state->index_buffer : NULL;
                const uint16_t *idx = ib && ib->memory && state->index_offset + 12 <= ib->size
                        ? (const uint16_t *)((const char *)ib->memory->data + ib->offset + state->index_offset) : NULL;

                TRACE_(vulkan_perf)("indirect draw %u of %u at %#I64x (stride %u): %u %u %u %u %u; index buffer %p (size %#I64x, memory type %u, "
                        "%u ranges newer on the GPU) offset %#I64x, type %u; first indices there %u %u %u %u %u %u.\n", i, count, at, stride,
                        words[0], words[1], words[2], words[3], indexed ? words[4] : 0, ib, ib ? ib->size : 0, ib && ib->memory ? ib->memory->type : 0,
                        ib ? ib->range_count : 0, state->index_offset, state->index_type, idx ? idx[0] : 0, idx ? idx[1] : 0, idx ? idx[2] : 0,
                        idx ? idx[3] : 0, idx ? idx[4] : 0, idx ? idx[5] : 0);
                capture_draw_inputs(device, state, pipeline, indexed, (VkDeviceSize)(words[2] + words[0]) * 4);
            }
            if (words[0] && words[1])
            {
                const uint32_t base = indexed ? words[3] : words[2], first_instance = indexed ? words[4] : words[3];
                const uint32_t parameters[8] = {base, first_instance, i, 0, 0, 0, 0, base};

                bind_draw_parameters(device, pipeline, GL_VK_STAGE_VS, GL_VK_STAGE_PS, parameters, NULL);
                ++device->perf.draws;
                if (indexed) wined3d_device_context_draw_indexed(device->context, (int32_t)words[3], words[2], words[0], first_instance, words[1]);
                else wined3d_device_context_draw(device->context, words[2], words[0], first_instance, words[1]);
            }
            continue;
        }
        if (!arguments && !(arguments = buffer_for_draw(device, buffer))) return;
        {
            /* The GPU wrote the arguments, and nothing waits for it: a shader that reads the first vertex or instance
             * reads them where they are. wined3d's vertex number counts from the first vertex in an indirect draw:
             * nothing is added to it. */
            uint32_t parameters[8] = {0, 0, i, words_at};
            struct gl_vk_descriptor whole = {0};

            whole.buffer = buffer;
            whole.range = buffer->size & ~(VkDeviceSize)3;
            bind_draw_parameters(device, pipeline, GL_VK_STAGE_VS, GL_VK_STAGE_PS, parameters, buffer_view_for_draw(device, &whole));
        }
        ++device->perf.draws;
        if (tail)
        {
            const enum wined3d_format_id format = state->index_type == VK_INDEX_TYPE_UINT16 ? WINED3DFMT_R16_UINT : WINED3DFMT_R32_UINT;

            wined3d_device_context_set_index_buffer(device->context, tail, format, 0);
            wined3d_device_context_draw_indirect(device->context, arguments, at, indexed);
            wined3d_device_context_set_index_buffer(device->context, buffer_for_draw(device, state->index_buffer), format,
                    state->index_offset);
            continue;
        }
        wined3d_device_context_draw_indirect(device->context, arguments, at, indexed);
    }
}
