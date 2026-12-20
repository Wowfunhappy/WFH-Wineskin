/* The module's own Vulkan implementation: shader modules and pipelines.
 * Licensed under the GNU LGPL version 2.1 or (at your option) any later version.
 *
 * Each stage's SPIR-V is translated by vkd3d-shader (its SPIR-V source) into shader model 5 bytecode for a wined3d
 * shader. Every descriptor the stage uses gets wined3d slots of its type in that stage, and the pipeline records
 * which descriptors of which set fill them (struct gl_vk_slot_binding); push constants are a constant buffer. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include "vulkan_loader.h"
#include "vkd3d_shader.h"

WINE_DEFAULT_DEBUG_CHANNEL(vulkan);

/* wined3d's slots of a stage, by enum vkd3d_shader_descriptor_type: resource views, unordered access views, constant
 * buffers, samplers. A stage of an OpenGL program reads 16 textures and buffers. */
static const uint32_t slot_limits[4] = {16, 8, 14, 16};
/* The register space the push constant block is given, which no descriptor set has. */
#define PUSH_CONSTANT_SPACE 0x7fffffff

static void STDMETHODCALLTYPE null_object_destroyed(void *parent)
{
}

static const struct wined3d_parent_ops null_parent_ops = {null_object_destroyed};

static UINT64 hash_bytes(const void *data, SIZE_T size)
{
    const unsigned char *bytes = data;
    UINT64 hash = 0xcbf29ce484222325ull;
    SIZE_T i;

    for (i = 0; i < size; ++i) hash = (hash ^ bytes[i]) * 0x100000001b3ull;
    return hash;
}

/* Shader modules: with a log, each module is written to <log directory>\<hash>.spv. */
VkResult WINAPI gl_vkCreateShaderModule(VkDevice device, const VkShaderModuleCreateInfo *info, const VkAllocationCallbacks *allocator, VkShaderModule *ret)
{
    struct gl_vk_shader_module *module;
    char directory[MAX_PATH], path[MAX_PATH + 32];
    HANDLE file;
    DWORD written;

    if (!(module = malloc(offsetof(struct gl_vk_shader_module, code) + info->codeSize))) return VK_ERROR_OUT_OF_HOST_MEMORY;
    module->size = info->codeSize;
    module->hash = hash_bytes(info->pCode, info->codeSize);
    memcpy(module->code, info->pCode, info->codeSize);
    if (gl_vk_logging && GetEnvironmentVariableA("WINESKIN_VK_LOG", directory, sizeof(directory)))
    {
        snprintf(path, sizeof(path), "%s\\%016I64x.spv", directory, module->hash);
        file = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
        if (file != INVALID_HANDLE_VALUE)
        {
            WriteFile(file, info->pCode, info->codeSize, &written, NULL);
            CloseHandle(file);
        }
    }
    *ret = GL_VK_HANDLE(VkShaderModule, module);
    return VK_SUCCESS;
}

void WINAPI gl_vkDestroyShaderModule(VkDevice device, VkShaderModule module, const VkAllocationCallbacks *allocator)
{
    free(GL_VK_OBJECT(gl_vk_shader_module, module));
}

/* The size each constant buffer register has in shader model 4/5 bytecode (dcl_constantbuffer). */
static void scan_constant_buffers(const struct vkd3d_shader_code *dxbc, uint32_t sizes[14])
{
    const uint32_t *words = dxbc->code, *end, *chunk;
    uint32_t i, chunk_count, length, opcode;

    if (dxbc->size < 32 || words[0] != 0x43425844) return;
    chunk_count = words[7];
    for (i = 0; i < chunk_count; ++i)
    {
        if (words[8 + i] + 16 > dxbc->size) return;
        chunk = (const uint32_t *)((const char *)dxbc->code + words[8 + i]);
        if (chunk[0] != 0x58454853 && chunk[0] != 0x52444853) continue; /* SHEX, SHDR */
        end = chunk + 2 + chunk[1] / 4;
        for (words = chunk + 4; words < end; words += length)
        {
            opcode = words[0] & 0x7ff;
            length = opcode == 0x35 ? words[1] : (words[0] >> 24) & 0x7f; /* custom data has its length in the next word */
            if (!length) return;
            if (opcode == 0x59)
            {
                const uint32_t *operand = words + 1;
                if (*operand++ & 0x80000000) ++operand;
                if (operand + 1 < words + length && operand[0] < 14) sizes[operand[0]] = operand[1] * 16;
            }
        }
        return;
    }
}

static BOOL stage_of(VkShaderStageFlagBits flag, enum gl_vk_stage *stage, enum vkd3d_shader_visibility *visibility)
{
    switch (flag)
    {
        case VK_SHADER_STAGE_VERTEX_BIT: *stage = GL_VK_STAGE_VS; *visibility = VKD3D_SHADER_VISIBILITY_VERTEX; return TRUE;
        case VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT: *stage = GL_VK_STAGE_HS; *visibility = VKD3D_SHADER_VISIBILITY_HULL; return TRUE;
        case VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT: *stage = GL_VK_STAGE_DS; *visibility = VKD3D_SHADER_VISIBILITY_DOMAIN; return TRUE;
        case VK_SHADER_STAGE_GEOMETRY_BIT: *stage = GL_VK_STAGE_GS; *visibility = VKD3D_SHADER_VISIBILITY_GEOMETRY; return TRUE;
        case VK_SHADER_STAGE_FRAGMENT_BIT: *stage = GL_VK_STAGE_PS; *visibility = VKD3D_SHADER_VISIBILITY_PIXEL; return TRUE;
        case VK_SHADER_STAGE_COMPUTE_BIT: *stage = GL_VK_STAGE_CS; *visibility = VKD3D_SHADER_VISIBILITY_COMPUTE; return TRUE;
        default: return FALSE;
    }
}

/* Translates a stage and makes its wined3d shader. "flip_y": the stage is the last before rasterization. */
/* What the tessellation stages of a pipeline need of each other: Vulkan has the domain, the spacing and the order in
 * the evaluation shader, Direct3D in the hull shader; a hull shader's input patch has the pipeline's number of control
 * points, a domain shader's the number the control shader puts out. */
struct gl_vk_tessellation
{
    unsigned int domain, input_points, output_points;
    BOOL clockwise, points;
    enum vkd3d_shader_tessellator_partitioning partitioning;
    enum vkd3d_shader_tessellator_output_primitive output_primitive;
};

/* The execution modes of a stage's entry point: "mode" is called for each with its operands. */
static void module_execution_modes(const VkPipelineShaderStageCreateInfo *info, uint32_t model,
        void (*mode)(struct gl_vk_tessellation *tessellation, uint32_t mode, const uint32_t *operands, uint32_t count),
        struct gl_vk_tessellation *tessellation)
{
    const struct gl_vk_shader_module *module = GL_VK_OBJECT(gl_vk_shader_module, info->module);
    const uint32_t *words = module->code;
    SIZE_T count = module->size / sizeof(*words), i, length;
    uint32_t entry = 0;

    for (i = 5; i < count && (length = words[i] >> 16) && i + length <= count; i += length)
    {
        uint32_t op = words[i] & 0xffff;

        /* OpEntryPoint: the model, the id, the name. */
        if (op == 15 && length > 3 && words[i + 1] == model && !entry
                && !strncmp((const char *)&words[i + 3], info->pName, (length - 3) * sizeof(*words)))
            entry = words[i + 2];
        /* OpExecutionMode: the entry point, the mode, its operands. */
        if (op == 16 && length > 2 && entry && words[i + 1] == entry) mode(tessellation, words[i + 2], &words[i + 3], length - 3);
    }
}

static void evaluation_mode(struct gl_vk_tessellation *t, uint32_t mode, const uint32_t *operands, uint32_t count)
{
    switch (mode)
    {
        case 1: t->partitioning = VKD3D_SHADER_TESSELLATOR_PARTITIONING_INTEGER; break; /* SpacingEqual */
        case 2: t->partitioning = VKD3D_SHADER_TESSELLATOR_PARTITIONING_FRACTIONAL_EVEN; break;
        case 3: t->partitioning = VKD3D_SHADER_TESSELLATOR_PARTITIONING_FRACTIONAL_ODD; break;
        case 4: t->clockwise = TRUE; break; /* VertexOrderCw */
        case 5: t->clockwise = FALSE; break; /* VertexOrderCcw */
        case 10: t->points = TRUE; break; /* PointMode */
        case 22: t->domain = 2; break; /* Triangles */
        case 24: t->domain = 3; break; /* Quads */
        case 25: t->domain = 1; break; /* Isolines */
    }
}

static void control_mode(struct gl_vk_tessellation *t, uint32_t mode, const uint32_t *operands, uint32_t count)
{
    if (mode == 26 && count) t->output_points = operands[0]; /* OutputVertices */
}

static VkResult stage_create(struct gl_vk_device *device, void *pipeline, const VkPipelineShaderStageCreateInfo *info, BOOL flip_y,
        enum gl_vk_stage stage, enum vkd3d_shader_visibility visibility, struct gl_vk_pipeline_stage *out,
        struct vkd3d_shader_code *translated, const struct gl_vk_tessellation *tessellation)
{
    const struct gl_vk_shader_module *module = GL_VK_OBJECT(gl_vk_shader_module, info->module);
    struct vkd3d_shader_scan_descriptor_info descriptors = {VKD3D_SHADER_STRUCTURE_TYPE_SCAN_DESCRIPTOR_INFO};
    struct vkd3d_shader_spirv_source_info source = {VKD3D_SHADER_STRUCTURE_TYPE_SPIRV_SOURCE_INFO};
    struct vkd3d_shader_interface_info interface_info = {VKD3D_SHADER_STRUCTURE_TYPE_INTERFACE_INFO};
    struct vkd3d_shader_compile_info compile = {VKD3D_SHADER_STRUCTURE_TYPE_COMPILE_INFO};
    struct vkd3d_shader_spirv_specialization_constant *constants = NULL;
    const VkSpecializationInfo *spec = info->pSpecializationInfo;
    struct vkd3d_shader_resource_binding *bindings = NULL;
    uint32_t next_slot[4] = {0}, i, binding_count = 0;
    struct vkd3d_shader_code code = {0};
    VkResult result = VK_ERROR_INVALID_SHADER_NV;
    struct wined3d_shader_desc desc;
    char *messages = NULL;
    HRESULT hr;
    int ret;

    out->push_constant_slot = out->draw_parameter_slot = out->draw_argument_slot = ~0u;
    if (spec && spec->mapEntryCount)
    {
        if (!(constants = calloc(spec->mapEntryCount, sizeof(*constants)))) return VK_ERROR_OUT_OF_HOST_MEMORY;
        for (i = 0; i < spec->mapEntryCount; ++i)
        {
            constants[i].id = spec->pMapEntries[i].constantID;
            memcpy(&constants[i].value, (const char *)spec->pData + spec->pMapEntries[i].offset, min(spec->pMapEntries[i].size, 4));
        }
    }
    source.entry_point = info->pName;
    source.stage = visibility;
    source.specialization_constants = constants;
    source.specialization_constant_count = spec ? spec->mapEntryCount : 0;
    source.flags = (flip_y ? VKD3D_SHADER_SPIRV_SOURCE_FLIP_Y : 0) | VKD3D_SHADER_SPIRV_SOURCE_DRAW_PARAMETERS;
    if (stage != GL_VK_STAGE_CS) source.flags |= VKD3D_SHADER_SPIRV_SOURCE_DRAW_ARGUMENTS;
    source.draw_argument_register = 2;
    if (stage == GL_VK_STAGE_HS)
    {
        source.tessellator_domain = tessellation->domain;
        source.tessellator_partitioning = tessellation->partitioning;
        source.tessellator_output_primitive = tessellation->output_primitive;
        source.patch_control_points = tessellation->input_points;
    }
    else if (stage == GL_VK_STAGE_DS) source.patch_control_points = tessellation->output_points;
    source.push_constant_space = PUSH_CONSTANT_SPACE;
    source.push_constant_register = 0;
    source.draw_parameter_space = PUSH_CONSTANT_SPACE;
    source.draw_parameter_register = 1;

    compile.source.code = module->code;
    compile.source.size = module->size;
    compile.source_type = VKD3D_SHADER_SOURCE_SPIRV;
    compile.target_type = VKD3D_SHADER_TARGET_DXBC_TPF;
    compile.log_level = VKD3D_SHADER_LOG_WARNING;
    compile.next = &descriptors;
    descriptors.next = &source;
    if ((ret = vkd3d_shader_scan(&compile, &messages)) < 0)
    {
        WARN("Module %016I64x: scan failed, %d: %s\n", module->hash, ret, debugstr_a(messages));
        gl_vk_log("  pipeline %p stage %#x: module %016I64x does not scan (%d): %.300s", pipeline, info->stage, module->hash, ret,
                messages ? messages : "");
        goto done;
    }
    vkd3d_shader_free_messages(messages);
    messages = NULL;

    if (!(bindings = calloc(descriptors.descriptor_count + 1, sizeof(*bindings)))
            || !(out->bindings = calloc(descriptors.descriptor_count + 1, sizeof(*out->bindings))))
    {
        result = VK_ERROR_OUT_OF_HOST_MEMORY;
        goto done;
    }
    for (i = 0; i < descriptors.descriptor_count; ++i)
    {
        const struct vkd3d_shader_descriptor_info *d = &descriptors.descriptors[i];
        struct gl_vk_slot_binding *slot = &out->bindings[out->binding_count];

        if (d->type > VKD3D_SHADER_DESCRIPTOR_TYPE_SAMPLER || d->count == ~0u || next_slot[d->type] + d->count > slot_limits[d->type])
        {
            WARN("Module %016I64x: descriptor type %u, set %u, binding %u, count %u does not fit the %u slots.\n", module->hash,
                    d->type, d->register_space, d->register_index, d->count, d->type < 4 ? slot_limits[d->type] : 0);
            gl_vk_log("  pipeline %p stage %#x: module %016I64x needs more slots of type %u than the %u a stage has", pipeline,
                    info->stage, module->hash, d->type, d->type < 4 ? slot_limits[d->type] : 0);
            result = VK_ERROR_TOO_MANY_OBJECTS;
            goto done;
        }
        bindings[binding_count].type = d->type;
        bindings[binding_count].register_space = d->register_space;
        bindings[binding_count].register_index = d->register_index;
        bindings[binding_count].shader_visibility = VKD3D_SHADER_VISIBILITY_ALL;
        bindings[binding_count].flags = d->resource_type == VKD3D_SHADER_RESOURCE_BUFFER ? VKD3D_SHADER_BINDING_FLAG_BUFFER
                : VKD3D_SHADER_BINDING_FLAG_IMAGE;
        bindings[binding_count].binding.binding = next_slot[d->type];
        bindings[binding_count].binding.count = d->count;
        ++binding_count;
        if (d->register_space == PUSH_CONSTANT_SPACE && d->register_index == 2) out->draw_argument_slot = next_slot[d->type];
        else if (d->register_space == PUSH_CONSTANT_SPACE && d->register_index == 1) out->draw_parameter_slot = next_slot[d->type];
        else if (d->register_space == PUSH_CONSTANT_SPACE) out->push_constant_slot = next_slot[d->type];
        else
        {
            slot->type = d->type;
            slot->set = d->register_space;
            slot->binding = d->register_index;
            slot->count = d->count;
            slot->slot = next_slot[d->type];
            ++out->binding_count;
        }
        next_slot[d->type] += d->count;
    }
    interface_info.bindings = bindings;
    interface_info.binding_count = binding_count;
    interface_info.next = &source;
    compile.next = &interface_info;
    if ((ret = vkd3d_shader_compile(&compile, &code, &messages)) < 0)
    {
        WARN("Module %016I64x: translation failed, %d: %s\n", module->hash, ret, debugstr_a(messages));
        gl_vk_log("  pipeline %p stage %#x: module %016I64x does not translate (%d): %.300s", pipeline, info->stage, module->hash, ret,
                messages ? messages : "");
        goto done;
    }

    scan_constant_buffers(&code, out->cb_size);
    out->module_hash = module->hash;
    desc.byte_code = code.code;
    desc.byte_code_size = code.size;
    wined3d_mutex_lock();
    switch (stage)
    {
        case GL_VK_STAGE_VS: hr = wined3d_shader_create_vs(device->wined3d_device, &desc, NULL, &null_parent_ops, &out->shader); break;
        case GL_VK_STAGE_HS: hr = wined3d_shader_create_hs(device->wined3d_device, &desc, NULL, &null_parent_ops, &out->shader); break;
        case GL_VK_STAGE_DS: hr = wined3d_shader_create_ds(device->wined3d_device, &desc, NULL, &null_parent_ops, &out->shader); break;
        case GL_VK_STAGE_GS: hr = wined3d_shader_create_gs(device->wined3d_device, &desc, NULL, NULL, &null_parent_ops, &out->shader); break;
        case GL_VK_STAGE_PS: hr = wined3d_shader_create_ps(device->wined3d_device, &desc, NULL, &null_parent_ops, &out->shader); break;
        default: hr = wined3d_shader_create_cs(device->wined3d_device, &desc, NULL, &null_parent_ops, &out->shader); break;
    }
    wined3d_mutex_unlock();
    if (FAILED(hr))
    {
        WARN("Module %016I64x: wined3d refuses the translation, hr %#lx.\n", module->hash, hr);
        gl_vk_log("  pipeline %p stage %#x: wined3d refuses the translation of module %016I64x (%#lx)", pipeline, info->stage,
                module->hash, hr);
        goto done;
    }
    gl_vk_log("  pipeline %p stage %#x: module %016I64x translated, %u bytes, slots: %u views, %u unordered, %u constant buffers, %u samplers",
            pipeline, info->stage, module->hash, (unsigned int)code.size, next_slot[0], next_slot[1], next_slot[2], next_slot[3]);
    result = VK_SUCCESS;

done:
    vkd3d_shader_free_messages(messages);
    if (translated && !result) *translated = code;
    else vkd3d_shader_free_shader_code(&code);
    vkd3d_shader_free_scan_descriptor_info(&descriptors);
    free(bindings);
    free(constants);
    return result;
}

static void pipeline_destroy(struct gl_vk_pipeline *pipeline)
{
    unsigned int i;

    wined3d_mutex_lock();
    for (i = 0; i < GL_VK_STAGE_COUNT; ++i)
    {
        if (pipeline->stages[i].shader) wined3d_shader_decref(pipeline->stages[i].shader);
        free(pipeline->stages[i].bindings);
    }
    if (pipeline->unflipped) wined3d_shader_decref(pipeline->unflipped);
    gl_vk_pipeline_cleanup_state(pipeline);
    wined3d_mutex_unlock();
    free(pipeline);
}

static VkResult pipeline_create(struct gl_vk_device *device, VkPipelineBindPoint bind_point, const VkPipelineShaderStageCreateInfo *stages,
        uint32_t stage_count, const VkGraphicsPipelineCreateInfo *graphics, struct gl_vk_pipeline **ret)
{
    enum vkd3d_shader_visibility visibility;
    struct gl_vk_pipeline *pipeline;
    VkShaderStageFlags present = 0;
    struct vkd3d_shader_code vs_code = {0};
    struct gl_vk_tessellation tessellation = {0};
    VkResult result = VK_SUCCESS, r;
    enum gl_vk_stage stage;
    uint32_t i;

    *ret = NULL;
    if (!(pipeline = calloc(1, sizeof(*pipeline)))) return VK_ERROR_OUT_OF_HOST_MEMORY;
    pipeline->bind_point = bind_point;
    for (i = 0; i < stage_count; ++i) present |= stages[i].stage;
    tessellation.partitioning = VKD3D_SHADER_TESSELLATOR_PARTITIONING_INTEGER;
    tessellation.input_points = graphics && graphics->pTessellationState ? graphics->pTessellationState->patchControlPoints : 0;
    for (i = 0; i < stage_count; ++i)
    {
        if (stages[i].stage == VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT)
            module_execution_modes(&stages[i], 2 /* TessellationEvaluation */, evaluation_mode, &tessellation);
        else if (stages[i].stage == VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT)
            module_execution_modes(&stages[i], 1 /* TessellationControl */, control_mode, &tessellation);
    }
    /* Points in point mode; else lines from an isoline domain, and triangles in the order the evaluation shader says. */
    tessellation.output_primitive = tessellation.points ? VKD3D_SHADER_TESSELLATOR_OUTPUT_POINT
            : tessellation.domain == 1 ? VKD3D_SHADER_TESSELLATOR_OUTPUT_LINE
            : tessellation.clockwise ? VKD3D_SHADER_TESSELLATOR_OUTPUT_TRIANGLE_CW : VKD3D_SHADER_TESSELLATOR_OUTPUT_TRIANGLE_CCW;
    for (i = 0; i < stage_count; ++i)
    {
        /* The last of the vertex, tessellation evaluation and geometry stages writes the rasterizer's position. */
        BOOL last = stages[i].stage == VK_SHADER_STAGE_GEOMETRY_BIT
                || (stages[i].stage == VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT && !(present & VK_SHADER_STAGE_GEOMETRY_BIT))
                || (stages[i].stage == VK_SHADER_STAGE_VERTEX_BIT
                && !(present & (VK_SHADER_STAGE_GEOMETRY_BIT | VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT)));

        if (!stage_of(stages[i].stage, &stage, &visibility)) r = VK_ERROR_INVALID_SHADER_NV;
        else r = stage_create(device, pipeline, &stages[i], last, stage, visibility, &pipeline->stages[stage],
                stage == GL_VK_STAGE_VS ? &vs_code : NULL, &tessellation);
        if (!r && last && graphics)
        {
            struct gl_vk_pipeline_stage other = {0};

            pipeline->last_stage = stage;
            r = stage_create(device, pipeline, &stages[i], FALSE, stage, visibility, &other, NULL, &tessellation);
            pipeline->unflipped = other.shader;
            free(other.bindings);
        }
        if (r && !result) result = r;
    }
    if (!result && graphics && (!vs_code.code || FAILED(gl_vk_pipeline_init_state(device, pipeline, graphics, vs_code.code, vs_code.size))))
        result = VK_ERROR_INITIALIZATION_FAILED;
    vkd3d_shader_free_shader_code(&vs_code);
    pipeline->complete = !result;
    *ret = pipeline;
    return result;
}

/* A pipeline whose shaders do not translate is still made, and its draws do nothing: the program goes on, and the
 * log and a FIXME say which. */
static void untranslated(void)
{
    static LONG reported;
    if (!InterlockedExchange(&reported, 1)) FIXME("A pipeline's shaders do not translate; its draws do nothing.\n");
}

VkResult WINAPI gl_vkCreateGraphicsPipelines(VkDevice handle, VkPipelineCache cache, uint32_t count,
        const VkGraphicsPipelineCreateInfo *infos, const VkAllocationCallbacks *allocator, VkPipeline *pipelines)
{
    struct gl_vk_device *device = gl_vk_device(handle);
    struct gl_vk_pipeline *pipeline;
    uint32_t i;

    for (i = 0; i < count; ++i)
    {
        const VkGraphicsPipelineCreateInfo *info = &infos[i];

        gl_vk_log("graphics pipeline: flags %#x, layout %p, render pass %p subpass %u, topology %u, %u vertex bindings, %u attributes, "
                "%u dynamic states", info->flags, (void *)(UINT_PTR)info->layout, (void *)(UINT_PTR)info->renderPass, info->subpass,
                info->pInputAssemblyState ? info->pInputAssemblyState->topology : ~0u,
                info->pVertexInputState ? info->pVertexInputState->vertexBindingDescriptionCount : 0,
                info->pVertexInputState ? info->pVertexInputState->vertexAttributeDescriptionCount : 0,
                info->pDynamicState ? info->pDynamicState->dynamicStateCount : 0);
        if (pipeline_create(device, VK_PIPELINE_BIND_POINT_GRAPHICS, info->pStages, info->stageCount, info, &pipeline))
        {
            if (!pipeline) return VK_ERROR_OUT_OF_HOST_MEMORY;
            untranslated();
        }
        pipelines[i] = GL_VK_HANDLE(VkPipeline, pipeline);
    }
    return VK_SUCCESS;
}

VkResult WINAPI gl_vkCreateComputePipelines(VkDevice handle, VkPipelineCache cache, uint32_t count,
        const VkComputePipelineCreateInfo *infos, const VkAllocationCallbacks *allocator, VkPipeline *pipelines)
{
    struct gl_vk_device *device = gl_vk_device(handle);
    struct gl_vk_pipeline *pipeline;
    uint32_t i;

    for (i = 0; i < count; ++i)
    {
        gl_vk_log("compute pipeline: flags %#x, layout %p", infos[i].flags, (void *)(UINT_PTR)infos[i].layout);
        if (pipeline_create(device, VK_PIPELINE_BIND_POINT_COMPUTE, &infos[i].stage, 1, NULL, &pipeline))
        {
            if (!pipeline) return VK_ERROR_OUT_OF_HOST_MEMORY;
            untranslated();
        }
        pipelines[i] = GL_VK_HANDLE(VkPipeline, pipeline);
    }
    return VK_SUCCESS;
}

void WINAPI gl_vkDestroyPipeline(VkDevice device, VkPipeline pipeline, const VkAllocationCallbacks *allocator)
{
    if (pipeline) pipeline_destroy(GL_VK_OBJECT(gl_vk_pipeline, pipeline));
}
