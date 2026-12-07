/* The D3D12 frontend's wined3d objects: what it creates and binds through wined3d directly. */
#include "gl_private.h"
#include "vkd3d_shader.h"
#include "wine/wined3d.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(d3d12);

static void STDMETHODCALLTYPE gl_wined3d_object_destroyed(void *parent)
{
}

static const struct wined3d_parent_ops gl_wined3d_parent_ops = {gl_wined3d_object_destroyed};

/* A sampler. Descriptors and root signatures hold it as an IUnknown. The device has one for each description
 * (device->samplers), so that equal samplers bind as one; the last reference goes under the device lock. */
struct gl_sampler
{
    IUnknown IUnknown_iface;
    LONG refcount;
    struct wine_rb_entry entry;
    struct d3d12_gl_device *device;
    struct wined3d_sampler *wined3d_sampler;
    D3D11_SAMPLER_DESC desc;
};

static int gl_sampler_compare(const void *key, const struct wine_rb_entry *entry)
{
    const struct gl_sampler *sampler = WINE_RB_ENTRY_VALUE(entry, struct gl_sampler, entry);
    return memcmp(key, &sampler->desc, sizeof(sampler->desc));
}

static inline struct gl_sampler *sampler_from_IUnknown(IUnknown *iface)
{
    return CONTAINING_RECORD(iface, struct gl_sampler, IUnknown_iface);
}

static HRESULT STDMETHODCALLTYPE gl_sampler_QueryInterface(IUnknown *iface, REFIID iid, void **out)
{
    if (IsEqualGUID(iid, &IID_IUnknown))
    {
        IUnknown_AddRef(iface);
        *out = iface;
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE gl_sampler_AddRef(IUnknown *iface)
{
    return InterlockedIncrement(&sampler_from_IUnknown(iface)->refcount);
}

static ULONG STDMETHODCALLTYPE gl_sampler_Release(IUnknown *iface)
{
    struct gl_sampler *sampler = sampler_from_IUnknown(iface);
    LONG ref = sampler->refcount, prev;

    while (ref > 1)
    {
        if ((prev = InterlockedCompareExchange(&sampler->refcount, ref - 1, ref)) == ref) return ref - 1;
        ref = prev;
    }
    d3d12_gl_device_lock(sampler->device);
    if ((ref = InterlockedDecrement(&sampler->refcount)))
    {
        d3d12_gl_device_unlock(sampler->device);
        return ref;
    }
    wine_rb_remove(&sampler->device->samplers, &sampler->entry);
    d3d12_gl_device_unlock(sampler->device);
    wined3d_sampler_decref(sampler->wined3d_sampler);
    free(sampler);
    return 0;
}

static const IUnknownVtbl gl_sampler_vtbl =
{
    gl_sampler_QueryInterface,
    gl_sampler_AddRef,
    gl_sampler_Release,
};

static enum wined3d_texture_filter_type wined3d_filter_type(D3D11_FILTER_TYPE type)
{
    return type == D3D11_FILTER_TYPE_LINEAR ? WINED3D_TEXF_LINEAR : WINED3D_TEXF_POINT;
}

static HRESULT gl_sampler_init(struct gl_sampler *sampler)
{
    const D3D11_SAMPLER_DESC *desc = &sampler->desc;
    struct wined3d_sampler_desc wined3d_desc;
    HRESULT hr;

    memset(&wined3d_desc, 0, sizeof(wined3d_desc));
    wined3d_desc.address_u = (enum wined3d_texture_address)desc->AddressU;
    wined3d_desc.address_v = (enum wined3d_texture_address)desc->AddressV;
    wined3d_desc.address_w = (enum wined3d_texture_address)desc->AddressW;
    memcpy(wined3d_desc.border_color, desc->BorderColor, sizeof(wined3d_desc.border_color));
    wined3d_desc.mag_filter = wined3d_filter_type(D3D11_DECODE_MAG_FILTER(desc->Filter));
    wined3d_desc.min_filter = wined3d_filter_type(D3D11_DECODE_MIN_FILTER(desc->Filter));
    wined3d_desc.mip_filter = wined3d_filter_type(D3D11_DECODE_MIP_FILTER(desc->Filter));
    wined3d_desc.lod_bias = desc->MipLODBias;
    wined3d_desc.min_lod = desc->MinLOD;
    wined3d_desc.max_lod = max(desc->MinLOD, desc->MaxLOD);
    wined3d_desc.max_anisotropy = D3D11_DECODE_IS_ANISOTROPIC_FILTER(desc->Filter) && desc->MaxAnisotropy
            ? desc->MaxAnisotropy : 1;
    wined3d_desc.reduction_mode = (enum wined3d_filter_reduction_mode)D3D11_DECODE_FILTER_REDUCTION(desc->Filter);
    wined3d_desc.comparison_func = (enum wined3d_cmp_func)desc->ComparisonFunc;
    wined3d_desc.srgb_decode = TRUE;
    /* The creation queues a command stream operation, which the wined3d lock guards. */
    wined3d_mutex_lock();
    hr = wined3d_sampler_create(sampler->device->wined3d_device, &wined3d_desc, sampler, &gl_wined3d_parent_ops,
            &sampler->wined3d_sampler);
    wined3d_mutex_unlock();
    return hr;
}

/* The sampler of "desc", with the fields that have no effect on sampling cleared, so that equal samplers are found. */
HRESULT d3d12_gl_sampler_create(struct d3d12_gl_device *device, const D3D11_SAMPLER_DESC *desc,
        struct gl_sampler **out)
{
    D3D11_SAMPLER_DESC key = *desc;
    struct wine_rb_entry *entry;
    struct gl_sampler *sampler;
    HRESULT hr;

    *out = NULL;
    if (!D3D11_DECODE_IS_ANISOTROPIC_FILTER(key.Filter)) key.MaxAnisotropy = 0;
    if (!D3D11_DECODE_IS_COMPARISON_FILTER(key.Filter)) key.ComparisonFunc = D3D11_COMPARISON_NEVER;
    if (key.AddressU != D3D11_TEXTURE_ADDRESS_BORDER && key.AddressV != D3D11_TEXTURE_ADDRESS_BORDER
            && key.AddressW != D3D11_TEXTURE_ADDRESS_BORDER) memset(key.BorderColor, 0, sizeof(key.BorderColor));
    d3d12_gl_device_lock(device);
    if ((entry = wine_rb_get(&device->samplers, &key)))
    {
        sampler = WINE_RB_ENTRY_VALUE(entry, struct gl_sampler, entry);
        IUnknown_AddRef(&sampler->IUnknown_iface);
        d3d12_gl_device_unlock(device);
        *out = sampler;
        return S_OK;
    }
    if (!(sampler = calloc(1, sizeof(*sampler)))) hr = E_OUTOFMEMORY;
    else
    {
        sampler->IUnknown_iface.lpVtbl = &gl_sampler_vtbl;
        sampler->refcount = 1;
        sampler->device = device;
        sampler->desc = key;
        if (SUCCEEDED(hr = gl_sampler_init(sampler)))
        {
            wine_rb_put(&device->samplers, &sampler->desc, &sampler->entry);
            *out = sampler;
        }
        else
        {
            WARN("Failed to create a sampler, hr %#lx.\n", hr);
            free(sampler);
        }
    }
    d3d12_gl_device_unlock(device);
    return hr;
}

static enum wined3d_shader_type wined3d_stage_type(enum d3d12_gl_stage stage)
{
    static const enum wined3d_shader_type types[] =
    {
        WINED3D_SHADER_TYPE_VERTEX, WINED3D_SHADER_TYPE_HULL, WINED3D_SHADER_TYPE_DOMAIN,
        WINED3D_SHADER_TYPE_GEOMETRY, WINED3D_SHADER_TYPE_PIXEL, WINED3D_SHADER_TYPE_COMPUTE,
    };

    return types[stage];
}

void d3d12_gl_set_samplers(struct d3d12_gl_device *device, enum d3d12_gl_stage stage, UINT start, UINT count,
        struct gl_sampler *const *samplers)
{
    struct wined3d_sampler *wined3d_samplers[D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT];
    UINT i;

    if (count > ARRAY_SIZE(wined3d_samplers)) return;
    for (i = 0; i < count; ++i) wined3d_samplers[i] = samplers[i] ? samplers[i]->wined3d_sampler : NULL;
    wined3d_device_context_set_samplers(device->wined3d_context, wined3d_stage_type(stage), start, count,
            wined3d_samplers);
}

/* Blend, depth-stencil and rasterizer states. Equal descriptions are one object, so that binding the state of
 * another pipeline changes nothing in wined3d when the states are equal. The wined3d lock guards the tree and the
 * reference counts: a pipeline made on another thread doesn't wait for the lists being executed. */

enum gl_state_kind { GL_STATE_BLEND, GL_STATE_DEPTH_STENCIL, GL_STATE_RASTERIZER };

struct gl_state_key
{
    enum gl_state_kind kind;
    union
    {
        struct wined3d_blend_state_desc blend;
        struct wined3d_depth_stencil_state_desc depth_stencil;
        struct wined3d_rasterizer_state_desc rasterizer;
    } desc;
};

struct gl_state
{
    UINT refcount;
    struct wine_rb_entry entry;
    struct d3d12_gl_device *device;
    struct gl_state_key key;
    union
    {
        struct wined3d_blend_state *blend;
        struct wined3d_depth_stencil_state *depth_stencil;
        struct wined3d_rasterizer_state *rasterizer;
    } wined3d;
};

static int gl_state_compare(const void *key, const struct wine_rb_entry *entry)
{
    return memcmp(key, &WINE_RB_ENTRY_VALUE(entry, struct gl_state, entry)->key, sizeof(struct gl_state_key));
}

/* The state of a key, every byte of which is set. */
static HRESULT gl_state_create(struct d3d12_gl_device *device, const struct gl_state_key *key, struct gl_state **out)
{
    struct wine_rb_entry *entry;
    struct gl_state *state;
    HRESULT hr = S_OK;

    *out = NULL;
    wined3d_mutex_lock();
    if ((entry = wine_rb_get(&device->states, key)))
    {
        *out = WINE_RB_ENTRY_VALUE(entry, struct gl_state, entry);
        ++(*out)->refcount;
        wined3d_mutex_unlock();
        return S_OK;
    }
    if (!(state = calloc(1, sizeof(*state))))
    {
        wined3d_mutex_unlock();
        return E_OUTOFMEMORY;
    }
    state->refcount = 1;
    state->device = device;
    state->key = *key;
    switch (key->kind)
    {
        case GL_STATE_BLEND:
            hr = wined3d_blend_state_create(device->wined3d_device, &key->desc.blend, state, &gl_wined3d_parent_ops,
                    &state->wined3d.blend);
            break;
        case GL_STATE_DEPTH_STENCIL:
            hr = wined3d_depth_stencil_state_create(device->wined3d_device, &key->desc.depth_stencil, state,
                    &gl_wined3d_parent_ops, &state->wined3d.depth_stencil);
            break;
        case GL_STATE_RASTERIZER:
            hr = wined3d_rasterizer_state_create(device->wined3d_device, &key->desc.rasterizer, state,
                    &gl_wined3d_parent_ops, &state->wined3d.rasterizer);
            break;
    }
    if (SUCCEEDED(hr))
    {
        wine_rb_put(&device->states, &state->key, &state->entry);
        *out = state;
    }
    else
    {
        WARN("Failed to create a state of kind %u, hr %#lx.\n", key->kind, hr);
        free(state);
    }
    wined3d_mutex_unlock();
    return hr;
}

void d3d12_gl_state_release(struct gl_state *state)
{
    if (!state) return;
    wined3d_mutex_lock();
    if (!--state->refcount)
    {
        wine_rb_remove(&state->device->states, &state->entry);
        switch (state->key.kind)
        {
            case GL_STATE_BLEND: wined3d_blend_state_decref(state->wined3d.blend); break;
            case GL_STATE_DEPTH_STENCIL: wined3d_depth_stencil_state_decref(state->wined3d.depth_stencil); break;
            case GL_STATE_RASTERIZER: wined3d_rasterizer_state_decref(state->wined3d.rasterizer); break;
        }
        free(state);
    }
    wined3d_mutex_unlock();
}

/* Fields without effect have one value, so that states that differ in them alone are one. */
HRESULT d3d12_gl_blend_state_create(struct d3d12_gl_device *device, const D3D12_BLEND_DESC *desc, UINT rt_count,
        BOOL pixel_shader, struct gl_state **out)
{
    struct wined3d_blend_state_desc *blend;
    struct gl_state_key key;
    UINT i;

    memset(&key, 0, sizeof(key));
    key.kind = GL_STATE_BLEND;
    blend = &key.desc.blend;
    blend->alpha_to_coverage = !!desc->AlphaToCoverageEnable;
    blend->independent = !!desc->IndependentBlendEnable;
    blend->logic_op = WINED3D_LOGIC_OP_COPY;
    for (i = 0; i < ARRAY_SIZE(blend->rt); ++i)
    {
        const D3D12_RENDER_TARGET_BLEND_DESC *rt = &desc->RenderTarget[blend->independent ? i : 0];

        blend->rt[i].src = blend->rt[i].src_alpha = WINED3D_BLEND_ONE;
        blend->rt[i].dst = blend->rt[i].dst_alpha = WINED3D_BLEND_ZERO;
        blend->rt[i].op = blend->rt[i].op_alpha = WINED3D_BLEND_OP_ADD;
        /* The descriptions of targets the pipeline doesn't have may hold anything. */
        if (blend->independent && i >= rt_count) continue;
        /* A logic operation applies to every target and replaces blending. */
        if (rt->LogicOpEnable && (blend->independent || rt->BlendEnable || rt->LogicOp > D3D12_LOGIC_OP_OR_INVERTED))
            return E_INVALIDARG;
        if (rt->BlendEnable)
        {
            if (rt->SrcBlend > D3D12_BLEND_INV_SRC1_ALPHA || rt->DestBlend > D3D12_BLEND_INV_SRC1_ALPHA
                    || rt->SrcBlendAlpha > D3D12_BLEND_INV_SRC1_ALPHA || rt->DestBlendAlpha > D3D12_BLEND_INV_SRC1_ALPHA)
                return E_NOTIMPL;
            blend->rt[i].enable = TRUE;
            blend->rt[i].src = (enum wined3d_blend)rt->SrcBlend;
            blend->rt[i].dst = (enum wined3d_blend)rt->DestBlend;
            blend->rt[i].op = (enum wined3d_blend_op)rt->BlendOp;
            blend->rt[i].src_alpha = (enum wined3d_blend)rt->SrcBlendAlpha;
            blend->rt[i].dst_alpha = (enum wined3d_blend)rt->DestBlendAlpha;
            blend->rt[i].op_alpha = (enum wined3d_blend_op)rt->BlendOpAlpha;
        }
        if (rt->LogicOpEnable)
        {
            blend->logic_op_enable = TRUE;
            blend->logic_op = (enum wined3d_logic_op)rt->LogicOp;
        }
        /* Without a pixel shader nothing writes the render targets. */
        blend->rt[i].writemask = pixel_shader ? rt->RenderTargetWriteMask : 0;
    }
    return gl_state_create(device, &key, out);
}

static void stencil_op_desc(struct wined3d_stencil_op_desc *out, const D3D12_DEPTH_STENCILOP_DESC *desc)
{
    out->fail_op = (enum wined3d_stencil_op)desc->StencilFailOp;
    out->depth_fail_op = (enum wined3d_stencil_op)desc->StencilDepthFailOp;
    out->pass_op = (enum wined3d_stencil_op)desc->StencilPassOp;
    out->func = (enum wined3d_cmp_func)desc->StencilFunc;
}

/* The depth buffer bound at draw time decides; a pipeline whose DSV format is unknown still tests it. */
HRESULT d3d12_gl_depth_stencil_state_create(struct d3d12_gl_device *device, const D3D12_DEPTH_STENCIL_DESC *desc,
        struct gl_state **out)
{
    static const D3D12_DEPTH_STENCILOP_DESC keep = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
            D3D12_COMPARISON_FUNC_ALWAYS};
    struct wined3d_depth_stencil_state_desc *ds;
    struct gl_state_key key;

    memset(&key, 0, sizeof(key));
    key.kind = GL_STATE_DEPTH_STENCIL;
    ds = &key.desc.depth_stencil;
    ds->depth = !!desc->DepthEnable;
    ds->depth_write = ds->depth && desc->DepthWriteMask;
    ds->depth_func = ds->depth ? (enum wined3d_cmp_func)desc->DepthFunc : WINED3D_CMP_LESS;
    ds->stencil = !!desc->StencilEnable;
    ds->stencil_read_mask = ds->stencil ? desc->StencilReadMask : D3D12_DEFAULT_STENCIL_READ_MASK;
    ds->stencil_write_mask = ds->stencil ? desc->StencilWriteMask : D3D12_DEFAULT_STENCIL_WRITE_MASK;
    stencil_op_desc(&ds->front, ds->stencil ? &desc->FrontFace : &keep);
    stencil_op_desc(&ds->back, ds->stencil ? &desc->BackFace : &keep);
    return gl_state_create(device, &key, out);
}

HRESULT d3d12_gl_rasterizer_state_create(struct d3d12_gl_device *device, const D3D12_RASTERIZER_DESC *desc,
        struct gl_state **out)
{
    struct wined3d_rasterizer_state_desc *rasterizer;
    struct gl_state_key key;

    memset(&key, 0, sizeof(key));
    key.kind = GL_STATE_RASTERIZER;
    rasterizer = &key.desc.rasterizer;
    rasterizer->fill_mode = (enum wined3d_fill_mode)desc->FillMode;
    rasterizer->cull_mode = (enum wined3d_cull)desc->CullMode;
    rasterizer->front_ccw = !!desc->FrontCounterClockwise;
    rasterizer->depth_bias = desc->DepthBias;
    rasterizer->depth_bias_clamp = desc->DepthBiasClamp;
    rasterizer->scale_bias = desc->SlopeScaledDepthBias;
    rasterizer->depth_clip = !!desc->DepthClipEnable;
    rasterizer->scissor = TRUE; /* D3D12 rasterization always applies scissors. */
    rasterizer->line_antialias = !!desc->AntialiasedLineEnable;
    rasterizer->forced_sample_count = desc->ForcedSampleCount;
    return gl_state_create(device, &key, out);
}

/* The input layout of elements for a vertex shader, the DXBC code wined3d gets: each input of the shader is an
 * element of the same semantic. */
HRESULT d3d12_gl_input_layout_create(struct d3d12_gl_device *device, const D3D12_INPUT_ELEMENT_DESC *elements,
        UINT count, const void *code, SIZE_T size, struct wined3d_vertex_declaration **out)
{
    struct wined3d_vertex_element wined3d_elements[D3D12_IA_VERTEX_INPUT_STRUCTURE_ELEMENT_COUNT];
    const struct vkd3d_shader_code dxbc = {code, size};
    struct vkd3d_shader_signature signature;
    HRESULT hr = S_OK;
    UINT i, j;

    *out = NULL;
    if (count > ARRAY_SIZE(wined3d_elements) || vkd3d_shader_parse_input_signature(&dxbc, &signature, NULL) < 0)
        return E_INVALIDARG;
    memset(wined3d_elements, 0, sizeof(wined3d_elements));
    for (i = 0; i < count; ++i)
    {
        wined3d_elements[i].format = d3d12_gl_wined3d_format(elements[i].Format);
        wined3d_elements[i].input_slot = elements[i].InputSlot;
        wined3d_elements[i].offset = elements[i].AlignedByteOffset;
        wined3d_elements[i].output_slot = WINED3D_OUTPUT_SLOT_UNUSED;
        wined3d_elements[i].input_slot_class = (enum wined3d_input_classification)elements[i].InputSlotClass;
        wined3d_elements[i].instance_data_step_rate = elements[i].InstanceDataStepRate;
        wined3d_elements[i].method = WINED3D_DECL_METHOD_DEFAULT;
    }
    for (i = 0; i < signature.element_count; ++i)
    {
        const struct vkd3d_shader_signature_element *input = &signature.elements[i];

        for (j = 0; j < count; ++j)
            if (!input->stream_index && input->semantic_index == elements[j].SemanticIndex
                    && !stricmp(input->semantic_name, elements[j].SemanticName)) break;
        if (j < count) wined3d_elements[j].output_slot = input->register_index;
        else if (stricmp(input->semantic_name, "sv_vertexid") && stricmp(input->semantic_name, "sv_instanceid"))
        {
            WARN("The input layout has no element %s%u of the vertex shader.\n", debugstr_a(input->semantic_name),
                    input->semantic_index);
            hr = E_INVALIDARG;
        }
    }
    vkd3d_shader_free_shader_signature(&signature);
    if (FAILED(hr)) return hr;
    wined3d_mutex_lock();
    hr = wined3d_vertex_declaration_create(device->wined3d_device, wined3d_elements, count, NULL, &gl_wined3d_parent_ops,
            out);
    wined3d_mutex_unlock();
    if (FAILED(hr)) WARN("Failed to create a vertex declaration, hr %#lx.\n", hr);
    return hr;
}

void d3d12_gl_input_layout_release(struct wined3d_vertex_declaration *layout)
{
    if (layout) wined3d_vertex_declaration_decref(layout);
}

void d3d12_gl_set_input_layout(struct d3d12_gl_device *device, struct wined3d_vertex_declaration *layout)
{
    wined3d_device_context_set_vertex_declaration(device->wined3d_context, layout);
}

void d3d12_gl_set_blend_state(struct d3d12_gl_device *device, struct gl_state *state, const FLOAT factor[4],
        UINT sample_mask)
{
    const struct wined3d_color color = {factor[0], factor[1], factor[2], factor[3]};

    wined3d_device_context_set_blend_state(device->wined3d_context, state->wined3d.blend, &color, sample_mask);
}

void d3d12_gl_set_depth_stencil_state(struct d3d12_gl_device *device, struct gl_state *state, UINT stencil_ref)
{
    wined3d_device_context_set_depth_stencil_state(device->wined3d_context, state->wined3d.depth_stencil, stencil_ref);
}

void d3d12_gl_set_rasterizer_state(struct d3d12_gl_device *device, struct gl_state *state)
{
    wined3d_device_context_set_rasterizer_state(device->wined3d_context, state->wined3d.rasterizer);
}

void d3d12_gl_set_topology(struct d3d12_gl_device *device, D3D12_PRIMITIVE_TOPOLOGY topology)
{
    enum wined3d_primitive_type type = WINED3D_PT_UNDEFINED;
    UINT patch_vertices = 0;

    if (topology <= D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ) type = (enum wined3d_primitive_type)topology;
    else if (topology >= D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST
            && topology <= D3D_PRIMITIVE_TOPOLOGY_32_CONTROL_POINT_PATCHLIST)
    {
        type = WINED3D_PT_PATCH;
        patch_vertices = topology - D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST + 1;
    }
    else WARN("Invalid primitive topology %#x.\n", topology);
    wined3d_device_context_set_primitive_type(device->wined3d_context, type, patch_vertices);
}

void d3d12_gl_set_viewports(struct d3d12_gl_device *device, UINT count, const D3D12_VIEWPORT *viewports)
{
    struct wined3d_viewport wined3d_viewports[WINED3D_MAX_VIEWPORTS];
    UINT i;

    if (count > ARRAY_SIZE(wined3d_viewports)) return;
    for (i = 0; i < count; ++i)
    {
        wined3d_viewports[i].x = viewports[i].TopLeftX;
        wined3d_viewports[i].y = viewports[i].TopLeftY;
        wined3d_viewports[i].width = viewports[i].Width;
        wined3d_viewports[i].height = viewports[i].Height;
        wined3d_viewports[i].min_z = viewports[i].MinDepth;
        wined3d_viewports[i].max_z = viewports[i].MaxDepth;
    }
    wined3d_device_context_set_viewports(device->wined3d_context, count, wined3d_viewports);
}

void d3d12_gl_set_scissor_rects(struct d3d12_gl_device *device, UINT count, const RECT *rects)
{
    if (count <= WINED3D_MAX_VIEWPORTS) wined3d_device_context_set_scissor_rects(device->wined3d_context, count, rects);
}

/* Indexed strip draws restart at the all-ones index unless the pipeline's IBStripCutValue is DISABLED. No wined3d
 * state block holds primitive restart or depth bounds: the frontend sets them when they differ from what it set
 * last. */
void d3d12_gl_set_strip_cut(struct d3d12_gl_device *device, D3D12_INDEX_BUFFER_STRIP_CUT_VALUE strip_cut)
{
    BOOL enable = strip_cut != D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;

    if (device->strip_cut_known && device->primitive_restart == enable) return;
    wined3d_device_context_set_primitive_restart(device->wined3d_context, enable);
    device->primitive_restart = enable;
    device->strip_cut_known = TRUE;
}

/* Bounds are tested only where wined3d can (OPTIONS2.DepthBoundsTestSupported); disabled bounds are
 * equal whatever their values. */
void d3d12_gl_set_depth_bounds(struct d3d12_gl_device *device, BOOL enable, FLOAT min, FLOAT max)
{
    enable = !!enable;
    if (!device->depth_bounds_supported) return;
    if (device->depth_bounds_known && device->depth_bounds_enable == enable
            && (!enable || (device->depth_bounds_min == min && device->depth_bounds_max == max)))
        return;
    wined3d_device_context_apply_depth_bounds(device->wined3d_context, enable, min, max);
    device->depth_bounds_enable = enable;
    device->depth_bounds_min = min;
    device->depth_bounds_max = max;
    device->depth_bounds_known = TRUE;
}

/* Everything bound and set goes back to the defaults; what the frontend set of primitive restart and depth bounds
 * is unknown after it. */
void d3d12_gl_clear_state(struct d3d12_gl_device *device)
{
    wined3d_device_context_reset_state(device->wined3d_context);
    device->strip_cut_known = device->depth_bounds_known = FALSE;
}

/* Primitive restart on and depth bounds off, as Direct3D 11 has them. */
void d3d12_gl_reset_hidden_state(struct d3d12_gl_device *device)
{
    d3d12_gl_set_strip_cut(device, D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFF);
    d3d12_gl_set_depth_bounds(device, FALSE, 0.0f, 1.0f);
}

/* Context states. Whatever the immediate context has bound and set but primitive restart and depth bounds is in the
 * wined3d state that is current. wined3d destroys the one that is current as the wined3d device goes. */

HRESULT d3d12_gl_context_state_create(struct d3d12_gl_device *device, struct wined3d_state **state)
{
    enum wined3d_feature_level level = (enum wined3d_feature_level)device->feature_level;
    HRESULT hr;

    wined3d_mutex_lock();
    hr = wined3d_state_create(device->wined3d_device, &level, 1, state);
    wined3d_mutex_unlock();
    if (FAILED(hr))
    {
        WARN("Failed to create a context state, hr %#lx.\n", hr);
        *state = NULL;
    }
    return hr;
}

void d3d12_gl_context_state_destroy(struct wined3d_state *state)
{
    if (!state) return;
    wined3d_mutex_lock();
    wined3d_state_destroy(state);
    wined3d_mutex_unlock();
}

/* Returns the state that was current. */
struct wined3d_state *d3d12_gl_context_state_swap(struct d3d12_gl_device *device, struct wined3d_state *state)
{
    struct wined3d_state *previous;

    wined3d_mutex_lock();
    previous = wined3d_device_get_state(device->wined3d_device);
    wined3d_device_context_set_state(device->wined3d_context, state);
    wined3d_mutex_unlock();
    return previous;
}

/* Buffers and textures. wined3d refers to those it has bound. They have no parent until D3D11On12 wraps them, which gives them
 * their Direct3D 11 object as their parent (IWineD3D11Frontend WrapBuffer() and WrapTexture()). */

static HRESULT buffer_create(struct d3d12_gl_device *device, UINT size, UINT bind_flags, UINT access, const void *data,
        struct wined3d_buffer **buffer)
{
    const struct wined3d_sub_resource_data initial = {data};
    struct wined3d_buffer_desc desc = {0};
    HRESULT hr;

    desc.byte_width = size;
    desc.bind_flags = bind_flags;
    desc.access = access;
    wined3d_mutex_lock();
    hr = wined3d_buffer_create(device->wined3d_device, &desc, data ? &initial : NULL, NULL, &gl_wined3d_parent_ops, buffer);
    wined3d_mutex_unlock();
    if (FAILED(hr))
    {
        WARN("Failed to create a buffer of %#x bytes, bind flags %#x, access %#x, hr %#lx.\n", size, bind_flags, access, hr);
        *buffer = NULL;
    }
    return hr;
}

HRESULT d3d12_gl_buffer_create(struct d3d12_gl_device *device, UINT size, UINT bind_flags, const void *data,
        struct wined3d_buffer **buffer)
{
    return buffer_create(device, size, bind_flags, WINED3D_RESOURCE_ACCESS_GPU, data, buffer);
}

HRESULT d3d12_gl_staging_buffer_create(struct d3d12_gl_device *device, UINT size, struct wined3d_buffer **buffer)
{
    return buffer_create(device, size, 0, WINED3D_RESOURCE_ACCESS_CPU | WINED3D_RESOURCE_ACCESS_MAP_R, NULL, buffer);
}

/* A BC6H or BC7 texture's parent: the bytes its decoded texels hold (see d3d12_gl_decoded_texture_bytes). */
struct gl_decoded_texture
{
    UINT64 bytes;
};

LONG64 d3d12_gl_decoded_texture_bytes;

static void STDMETHODCALLTYPE gl_decoded_texture_destroyed(void *parent)
{
    struct gl_decoded_texture *decoded = parent;

    InterlockedAdd64(&d3d12_gl_decoded_texture_bytes, -(LONG64)decoded->bytes);
    free(decoded);
}

static const struct wined3d_parent_ops gl_decoded_texture_parent_ops = {gl_decoded_texture_destroyed};

/* The bytes of the texels wined3d decodes a texture of "desc" to (bptc_decompress.c: BC6H to RGBA16F, BC7 to
 * BGRA8), or 0 for a format it keeps. */
static UINT64 decoded_texture_bytes(const struct wined3d_resource_desc *desc, UINT layers, UINT levels)
{
    UINT64 texel, bytes = 0;
    UINT level;

    switch (desc->format)
    {
        case WINED3DFMT_BC6H_UF16:
        case WINED3DFMT_BC6H_SF16:
            texel = 8;
            break;
        case WINED3DFMT_BC7_UNORM:
        case WINED3DFMT_BC7_UNORM_SRGB:
            texel = 4;
            break;
        default:
            return 0;
    }
    for (level = 0; level < levels; ++level)
        bytes += (UINT64)max(desc->width >> level, 1) * max(desc->height >> level, 1)
                * (desc->resource_type == WINED3D_RTYPE_TEXTURE_3D ? max(desc->depth >> level, 1) : 1);
    return bytes * layers * texel;
}

HRESULT d3d12_gl_texture_create(struct d3d12_gl_device *device, const struct wined3d_resource_desc *desc, UINT layers,
        UINT levels, UINT flags, struct wined3d_texture **texture)
{
    struct gl_decoded_texture *decoded = NULL;
    UINT64 bytes;
    HRESULT hr;

    if ((bytes = decoded_texture_bytes(desc, layers, levels)) && (decoded = malloc(sizeof(*decoded))))
        decoded->bytes = bytes;
    wined3d_mutex_lock();
    hr = wined3d_texture_create(device->wined3d_device, desc, layers, levels, flags, NULL, decoded,
            decoded ? &gl_decoded_texture_parent_ops : &gl_wined3d_parent_ops, texture);
    wined3d_mutex_unlock();
    if (decoded)
    {
        if (SUCCEEDED(hr))
            InterlockedAdd64(&d3d12_gl_decoded_texture_bytes, decoded->bytes);
        else
            free(decoded);
    }
    if (FAILED(hr))
    {
        WARN("Failed to create a texture of type %u, format %u, %ux%ux%u, %u layers, %u levels, usage %#x, bind flags %#x, "
                "access %#x, flags %#x, hr %#lx.\n", desc->resource_type, desc->format, desc->width, desc->height,
                desc->depth, layers, levels, desc->usage, desc->bind_flags, desc->access, flags, hr);
        *texture = NULL;
    }
    return hr == WINED3DERR_NOTAVAILABLE || hr == WINED3DERR_INVALIDCALL ? E_INVALIDARG : hr;
}

HRESULT d3d12_gl_texture_create_2d(struct d3d12_gl_device *device, DXGI_FORMAT format, UINT width, UINT height,
        UINT bind_flags, struct wined3d_texture **texture)
{
    struct wined3d_resource_desc desc = {WINED3D_RTYPE_TEXTURE_2D, d3d12_gl_wined3d_format(format)};

    desc.bind_flags = bind_flags;
    desc.access = WINED3D_RESOURCE_ACCESS_GPU;
    desc.width = width;
    desc.height = height;
    desc.depth = 1;
    return d3d12_gl_texture_create(device, &desc, 1, 1, 0, texture);
}

void d3d12_gl_set_constant_buffers(struct d3d12_gl_device *device, enum d3d12_gl_stage stage, UINT start, UINT count,
        struct wined3d_buffer *const *buffers)
{
    struct wined3d_constant_buffer_state states[D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT];
    UINT i;

    if (count > ARRAY_SIZE(states)) return;
    for (i = 0; i < count; ++i)
    {
        states[i].buffer = buffers[i];
        states[i].offset = 0;
        states[i].size = WINED3D_MAX_CONSTANT_BUFFER_SIZE * sizeof(struct wined3d_vec4);
    }
    wined3d_device_context_set_constant_buffers(device->wined3d_context, wined3d_stage_type(stage), start, count, states);
}

void d3d12_gl_set_vertex_buffers(struct d3d12_gl_device *device, UINT start, UINT count,
        struct wined3d_buffer *const *buffers, const UINT *strides, const UINT *offsets)
{
    struct wined3d_stream_state streams[D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT];
    HRESULT hr;
    UINT i;

    if (count > ARRAY_SIZE(streams)) return;
    for (i = 0; i < count; ++i)
    {
        streams[i].buffer = buffers[i];
        streams[i].offset = offsets[i];
        streams[i].stride = strides[i];
        streams[i].frequency = 1;
        streams[i].flags = 0;
    }
    if (FAILED(hr = wined3d_device_context_set_stream_sources(device->wined3d_context, start, count, streams)))
        WARN("Failed to set vertex buffers %u to %u, hr %#lx.\n", start, start + count, hr);
}

void d3d12_gl_set_index_buffer(struct d3d12_gl_device *device, struct wined3d_buffer *buffer, DXGI_FORMAT format, UINT offset)
{
    enum wined3d_format_id format_id = format == DXGI_FORMAT_R16_UINT ? WINED3DFMT_R16_UINT
            : format == DXGI_FORMAT_R32_UINT ? WINED3DFMT_R32_UINT : WINED3DFMT_UNKNOWN;

    if (buffer && format_id == WINED3DFMT_UNKNOWN) WARN("Index format %u is neither R16_UINT nor R32_UINT.\n", format);
    wined3d_device_context_set_index_buffer(device->wined3d_context, buffer, format_id, offset);
}

void d3d12_gl_set_stream_outputs(struct d3d12_gl_device *device, struct wined3d_buffer *const *buffers, const UINT *offsets)
{
    struct wined3d_stream_output outputs[WINED3D_MAX_STREAM_OUTPUT_BUFFERS] = {{0}};
    UINT i;

    for (i = 0; buffers && i < ARRAY_SIZE(outputs); ++i)
    {
        outputs[i].buffer = buffers[i];
        outputs[i].offset = offsets[i];
    }
    wined3d_device_context_set_stream_outputs(device->wined3d_context, outputs);
}

/* Writes "bytes" bytes at "offset", or the whole buffer (D3D12_GL_WHOLE_BUFFER). */
void d3d12_gl_buffer_update(struct d3d12_gl_device *device, struct wined3d_buffer *buffer, UINT offset, UINT bytes,
        const void *data)
{
    struct wined3d_box box;

    if (!bytes) return;
    if (bytes != D3D12_GL_WHOLE_BUFFER) wined3d_box_set(&box, offset, 0, offset + bytes, 1, 0, 1);
    wined3d_device_context_update_sub_resource(device->wined3d_context, wined3d_buffer_get_resource(buffer), 0,
            bytes == D3D12_GL_WHOLE_BUFFER ? NULL : &box, data, 0, 0, 0);
}

void d3d12_gl_buffer_copy(struct d3d12_gl_device *device, struct wined3d_buffer *dst, UINT dst_offset,
        struct wined3d_buffer *src, UINT src_offset, UINT bytes)
{
    struct wined3d_box box;

    wined3d_box_set(&box, src_offset, 0, src_offset + bytes, 1, 0, 1);
    wined3d_device_context_copy_sub_resource_region(device->wined3d_context, wined3d_buffer_get_resource(dst), 0,
            dst_offset, 0, 0, wined3d_buffer_get_resource(src), 0, &box, 0);
}

/* Shaders. wined3d counts their references itself. */

static HRESULT validate_stream_output_entries(const D3D12_SO_DECLARATION_ENTRY *entries, unsigned int entry_count,
        const unsigned int *buffer_strides, unsigned int buffer_stride_count)
{
    unsigned int i, j;

    for (i = 0; i < entry_count; ++i)
    {
        const D3D12_SO_DECLARATION_ENTRY *e = &entries[i];

        TRACE("Stream: %u, semantic: %s, semantic idx: %u, start component: %u, "
                "component count %u, output slot %u.\n",
                e->Stream, debugstr_a(e->SemanticName), e->SemanticIndex,
                e->StartComponent, e->ComponentCount, e->OutputSlot);

        if (e->Stream >= D3D12_SO_STREAM_COUNT)
        {
            WARN("Invalid stream %u.\n", e->Stream);
            return E_INVALIDARG;
        }
        /* Each output slot takes the elements of one stream. */
        for (j = 0; j < i; ++j)
        {
            if (entries[j].OutputSlot == e->OutputSlot && entries[j].Stream != e->Stream)
            {
                WARN("Output slot %u takes streams %u and %u.\n", e->OutputSlot, entries[j].Stream, e->Stream);
                return E_INVALIDARG;
            }
        }
        if (e->OutputSlot >= D3D12_SO_BUFFER_SLOT_COUNT)
        {
            WARN("Invalid output slot %u.\n", e->OutputSlot);
            return E_INVALIDARG;
        }

        if (!e->SemanticName)
        {
            if (e->SemanticIndex)
            {
                WARN("Invalid semantic idx %u for stream output gap.\n", e->SemanticIndex);
                return E_INVALIDARG;
            }
            if (e->StartComponent || !e->ComponentCount)
            {
                WARN("Invalid stream output gap %u-%u.\n", e->StartComponent, e->ComponentCount);
                return E_INVALIDARG;
            }
        }
        else
        {
            if (e->StartComponent > 3 || e->ComponentCount > 4 || !e->ComponentCount
                    || e->StartComponent + e->ComponentCount > 4)
            {
                WARN("Invalid component range %u-%u.\n", e->StartComponent, e->ComponentCount);
                return E_INVALIDARG;
            }
        }
    }

    for (i = 0; i < entry_count; ++i)
    {
        const D3D12_SO_DECLARATION_ENTRY *e1 = &entries[i];
        if (!e1->SemanticName) /* gap */
            continue;

        for (j = i + 1; j < entry_count; ++j)
        {
            const D3D12_SO_DECLARATION_ENTRY *e2 = &entries[j];
            if (!e2->SemanticName) /* gap */
                continue;

            if (e1->Stream == e2->Stream
                    && !stricmp(e1->SemanticName, e2->SemanticName)
                    && e1->SemanticIndex == e2->SemanticIndex
                    && e1->StartComponent < e2->StartComponent + e2->ComponentCount
                    && e1->StartComponent + e1->ComponentCount > e2->StartComponent)
            {
                WARN("Stream output elements %u and %u overlap.\n", i, j);
                return E_INVALIDARG;
            }
        }
    }

    for (i = 0; i < D3D12_SO_STREAM_COUNT; ++i)
    {
        unsigned int current_stride[D3D12_SO_BUFFER_SLOT_COUNT] = {0};
        unsigned int element_count[D3D12_SO_BUFFER_SLOT_COUNT] = {0};
        unsigned int gap_count[D3D12_SO_BUFFER_SLOT_COUNT] = {0};

        for (j = 0; j < entry_count; ++j)
        {
            const D3D12_SO_DECLARATION_ENTRY *e = &entries[j];

            if (e->Stream != i)
                continue;
            current_stride[e->OutputSlot] += 4 * e->ComponentCount;
            ++element_count[e->OutputSlot];
            if (!e->SemanticName)
                ++gap_count[e->OutputSlot];
        }

        for (j = 0; j < D3D12_SO_BUFFER_SLOT_COUNT; ++j)
        {
            if (!element_count[j])
                continue;
            if (element_count[j] == gap_count[j])
            {
                WARN("Stream %u, output slot %u contains only gaps.\n", i, j);
                return E_INVALIDARG;
            }
            if (buffer_stride_count)
            {
                if (buffer_stride_count <= j)
                {
                    WARN("Buffer strides are required for all buffer slots.\n");
                    return E_INVALIDARG;
                }
                if (buffer_strides[j] < current_stride[j] || buffer_strides[j] % 4)
                {
                    WARN("Invalid stride %u for buffer slot %u.\n", buffer_strides[j], j);
                    return E_INVALIDARG;
                }
            }
        }
    }

    return S_OK;
}

/* "so" for a geometry shader that streams out. The bytecode of a vertex or domain shader makes a geometry shader that passes
 * its outputs through. */
HRESULT d3d12_gl_shader_create(struct d3d12_gl_device *device, enum d3d12_gl_stage stage, const void *code, SIZE_T size,
        const D3D12_STREAM_OUTPUT_DESC *so, struct wined3d_shader **shader)
{
    struct wined3d_stream_output_desc so_desc = {0};
    struct wined3d_shader_desc desc = {code, size};
    HRESULT hr;
    UINT i;

    if (so)
    {
        if (!so->NumEntries || so->NumEntries > D3D12_SO_STREAM_COUNT * D3D12_SO_OUTPUT_COMPONENT_COUNT
                || (so->RasterizedStream != D3D12_SO_NO_RASTERIZED_STREAM && so->RasterizedStream >= D3D12_SO_STREAM_COUNT))
        {
            WARN("Invalid stream output of %u entries, rasterized stream %u.\n", so->NumEntries, so->RasterizedStream);
            return E_INVALIDARG;
        }
        if (FAILED(hr = validate_stream_output_entries(so->pSODeclaration, so->NumEntries, so->pBufferStrides, so->NumStrides)))
            return hr;
        so_desc.elements = (const struct wined3d_stream_output_element *)so->pSODeclaration;
        so_desc.element_count = so->NumEntries;
        for (i = 0; i < min(so->NumStrides, ARRAY_SIZE(so_desc.buffer_strides)); ++i)
            so_desc.buffer_strides[i] = so->pBufferStrides[i];
        so_desc.buffer_stride_count = so->NumStrides;
        so_desc.rasterizer_stream_idx = so->RasterizedStream;
    }
    wined3d_mutex_lock();
    switch (stage)
    {
        case D3D12_GL_STAGE_VS:
            hr = wined3d_shader_create_vs(device->wined3d_device, &desc, NULL, &gl_wined3d_parent_ops, shader);
            break;
        case D3D12_GL_STAGE_HS:
            hr = wined3d_shader_create_hs(device->wined3d_device, &desc, NULL, &gl_wined3d_parent_ops, shader);
            break;
        case D3D12_GL_STAGE_DS:
            hr = wined3d_shader_create_ds(device->wined3d_device, &desc, NULL, &gl_wined3d_parent_ops, shader);
            break;
        case D3D12_GL_STAGE_GS:
            hr = wined3d_shader_create_gs(device->wined3d_device, &desc, so ? &so_desc : NULL, NULL, &gl_wined3d_parent_ops, shader);
            break;
        case D3D12_GL_STAGE_PS:
            hr = wined3d_shader_create_ps(device->wined3d_device, &desc, NULL, &gl_wined3d_parent_ops, shader);
            break;
        case D3D12_GL_STAGE_CS:
            hr = wined3d_shader_create_cs(device->wined3d_device, &desc, NULL, &gl_wined3d_parent_ops, shader);
            break;
        default:
            hr = E_INVALIDARG;
            break;
    }
    wined3d_mutex_unlock();
    if (FAILED(hr)) WARN("Failed to create a shader of stage %u, hr %#lx.\n", stage, hr);
    return FAILED(hr) ? E_INVALIDARG : S_OK;
}

void d3d12_gl_set_shader(struct d3d12_gl_device *device, enum d3d12_gl_stage stage, struct wined3d_shader *shader)
{
    wined3d_device_context_set_shader(device->wined3d_context, wined3d_stage_type(stage), shader);
}

/* Formats. The frontend's devices have feature level 11_0 at least. */

static struct wined3d_adapter *device_adapter(struct d3d12_gl_device *device, struct wined3d_device_creation_parameters *params)
{
    wined3d_device_get_creation_parameters(device->wined3d_device, params);
    return wined3d_get_adapter(wined3d_device_get_wined3d(device->wined3d_device), params->adapter_idx);
}

static BOOL multisample_supported(struct wined3d_adapter *adapter, enum wined3d_device_type type,
        enum wined3d_format_id format, UINT samples, UINT *levels)
{
    return wined3d_check_device_multisample_type(adapter, type, format, TRUE, samples, levels) == WINED3D_OK;
}

UINT d3d12_gl_format_support(struct d3d12_gl_device *device, DXGI_FORMAT format)
{
    static const struct
    {
        enum wined3d_resource_type type;
        UINT bind_flags, usage, support;
    }
    uses[] =
    {
        {WINED3D_RTYPE_BUFFER, WINED3D_BIND_SHADER_RESOURCE, 0, D3D12_FORMAT_SUPPORT1_BUFFER},
        {WINED3D_RTYPE_BUFFER, WINED3D_BIND_VERTEX_BUFFER, 0, D3D12_FORMAT_SUPPORT1_IA_VERTEX_BUFFER},
        {WINED3D_RTYPE_BUFFER, WINED3D_BIND_INDEX_BUFFER, 0, D3D12_FORMAT_SUPPORT1_IA_INDEX_BUFFER},
        {WINED3D_RTYPE_TEXTURE_1D, WINED3D_BIND_SHADER_RESOURCE, 0, D3D12_FORMAT_SUPPORT1_TEXTURE1D},
        {WINED3D_RTYPE_TEXTURE_2D, WINED3D_BIND_SHADER_RESOURCE, 0, D3D12_FORMAT_SUPPORT1_TEXTURE2D},
        {WINED3D_RTYPE_TEXTURE_3D, WINED3D_BIND_SHADER_RESOURCE, 0, D3D12_FORMAT_SUPPORT1_TEXTURE3D},
        {WINED3D_RTYPE_NONE, WINED3D_BIND_RENDER_TARGET, 0, D3D12_FORMAT_SUPPORT1_RENDER_TARGET},
        {WINED3D_RTYPE_NONE, WINED3D_BIND_DEPTH_STENCIL, 0, D3D12_FORMAT_SUPPORT1_DEPTH_STENCIL},
        {WINED3D_RTYPE_NONE, WINED3D_BIND_UNORDERED_ACCESS, 0, D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW},
        {WINED3D_RTYPE_TEXTURE_2D, WINED3D_BIND_SHADER_RESOURCE, WINED3DUSAGE_QUERY_WRAPANDMIP, D3D12_FORMAT_SUPPORT1_MIP},
        {WINED3D_RTYPE_TEXTURE_2D, WINED3D_BIND_RENDER_TARGET, WINED3DUSAGE_QUERY_POSTPIXELSHADER_BLENDING,
                D3D12_FORMAT_SUPPORT1_BLENDABLE},
    };
    enum wined3d_format_id wined3d_format = d3d12_gl_wined3d_format(format);
    struct wined3d_device_creation_parameters params;
    struct wined3d_adapter *adapter;
    UINT support = 0, i;
    HRESULT hr = S_OK;

    if (wined3d_format == WINED3DFMT_UNKNOWN) return 0;
    wined3d_mutex_lock();
    adapter = device_adapter(device, &params);
    for (i = 0; i < ARRAY_SIZE(uses) && SUCCEEDED(hr); ++i)
    {
        hr = wined3d_check_device_format(wined3d_device_get_wined3d(device->wined3d_device), adapter, params.device_type,
                WINED3DFMT_UNKNOWN, uses[i].usage, uses[i].bind_flags, uses[i].type, wined3d_format);
        if (hr == WINED3D_OK) support |= uses[i].support;
        else if (hr == WINED3DERR_NOTAVAILABLE) hr = S_OK;
    }
    /* Formats of multisample textures have 4 and 8 samples. */
    if (SUCCEEDED(hr) && multisample_supported(adapter, params.device_type, wined3d_format, 4, NULL)
            && multisample_supported(adapter, params.device_type, wined3d_format, 8, NULL))
        support |= D3D12_FORMAT_SUPPORT1_MULTISAMPLE_RESOLVE | D3D12_FORMAT_SUPPORT1_MULTISAMPLE_RENDERTARGET
                | D3D12_FORMAT_SUPPORT1_MULTISAMPLE_LOAD;
    wined3d_mutex_unlock();
    if (FAILED(hr))
    {
        WARN("Failed to check format %u, hr %#lx.\n", format, hr);
        return 0;
    }
    if (support & (D3D12_FORMAT_SUPPORT1_TEXTURE1D | D3D12_FORMAT_SUPPORT1_TEXTURE2D | D3D12_FORMAT_SUPPORT1_TEXTURE3D))
        support |= D3D12_FORMAT_SUPPORT1_SHADER_LOAD | D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE | D3D12_FORMAT_SUPPORT1_TEXTURECUBE
                | D3D12_FORMAT_SUPPORT1_SHADER_GATHER;
    return support;
}

UINT d3d12_gl_multisample_quality_levels(struct d3d12_gl_device *device, DXGI_FORMAT format, UINT samples)
{
    enum wined3d_format_id wined3d_format = d3d12_gl_wined3d_format(format);
    struct wined3d_device_creation_parameters params;
    UINT levels = 0;
    BOOL supported;

    if (wined3d_format == WINED3DFMT_UNKNOWN || samples < 2) return 0;
    wined3d_mutex_lock();
    supported = multisample_supported(device_adapter(device, &params), params.device_type, wined3d_format, samples, &levels);
    wined3d_mutex_unlock();
    return supported ? levels : 0;
}

BOOL d3d12_gl_logic_op_supported(struct d3d12_gl_device *device)
{
    struct wined3d_caps caps;
    HRESULT hr;

    wined3d_mutex_lock();
    hr = wined3d_device_get_device_caps(device->wined3d_device, &caps);
    wined3d_mutex_unlock();
    return SUCCEEDED(hr) && caps.logic_op;
}

/* wined3d tests depth bounds where it reports the NVDB format, as Direct3D 9 drivers do. */
static BOOL depth_bounds_supported(struct d3d12_gl_device *device)
{
    struct wined3d_device_creation_parameters params;
    struct wined3d_adapter *adapter;
    HRESULT hr;

    wined3d_mutex_lock();
    adapter = device_adapter(device, &params);
    hr = wined3d_check_device_format(wined3d_device_get_wined3d(device->wined3d_device), adapter, params.device_type,
            WINED3DFMT_B8G8R8X8_UNORM, 0, 0, WINED3D_RTYPE_TEXTURE_2D, WINED3DFMT_NVDB);
    wined3d_mutex_unlock();
    return hr == WINED3D_OK;
}

static UINT uav_shader_stages(struct d3d12_gl_device *device)
{
    static const struct
    {
        enum wined3d_shader_type type;
        D3D12_SHADER_VISIBILITY visibility;
    }
    stages[] =
    {
        {WINED3D_SHADER_TYPE_VERTEX, D3D12_SHADER_VISIBILITY_VERTEX},
        {WINED3D_SHADER_TYPE_HULL, D3D12_SHADER_VISIBILITY_HULL},
        {WINED3D_SHADER_TYPE_DOMAIN, D3D12_SHADER_VISIBILITY_DOMAIN},
        {WINED3D_SHADER_TYPE_GEOMETRY, D3D12_SHADER_VISIBILITY_GEOMETRY},
    };
    UINT mask, ret = 0, i;

    wined3d_mutex_lock();
    mask = wined3d_device_get_uav_shader_stages(device->wined3d_device);
    wined3d_mutex_unlock();
    for (i = 0; i < ARRAY_SIZE(stages); ++i)
        if (mask & (1u << stages[i].type)) ret |= 1u << stages[i].visibility;
    return ret;
}

void d3d12_gl_device_objects_init(struct d3d12_gl_device *device)
{
    device->depth_bounds_supported = depth_bounds_supported(device);
    device->uav_shader_stages = uav_shader_stages(device);
    device->cpu_timestamps = wined3d_device_has_cpu_timestamps(device->wined3d_device);
    wine_rb_init(&device->samplers, gl_sampler_compare);
    wine_rb_init(&device->states, gl_state_compare);
}

/* Copies, uploads and maps of any resource. */

static const struct wined3d_box *wined3d_box_of(const D3D12_BOX *box, struct wined3d_box *out)
{
    if (!box) return NULL;
    wined3d_box_set(out, box->left, box->top, box->right, box->bottom, box->front, box->back);
    return out;
}

void d3d12_gl_copy_region(struct d3d12_gl_device *device, struct wined3d_resource *dst, UINT dst_sub, UINT x, UINT y, UINT z,
        struct wined3d_resource *src, UINT src_sub, const D3D12_BOX *box)
{
    struct wined3d_box wined3d_box;

    wined3d_device_context_copy_sub_resource_region(device->wined3d_context, dst, dst_sub, x, y, z, src, src_sub,
            wined3d_box_of(box, &wined3d_box), 0);
}

void d3d12_gl_copy_whole(struct d3d12_gl_device *device, struct wined3d_resource *dst, struct wined3d_resource *src)
{
    wined3d_device_context_copy_resource(device->wined3d_context, dst, src);
}

void d3d12_gl_resolve(struct d3d12_gl_device *device, struct wined3d_resource *dst, UINT dst_sub, struct wined3d_resource *src,
        UINT src_sub, DXGI_FORMAT format)
{
    wined3d_device_context_resolve_sub_resource(device->wined3d_context, dst, dst_sub, src, src_sub, WINED3D_BLT_RAW,
            d3d12_gl_wined3d_format(format));
}

void d3d12_gl_update_texture(struct d3d12_gl_device *device, struct wined3d_resource *resource, UINT sub, const D3D12_BOX *box,
        const void *data, UINT64 row_pitch, UINT64 slice_pitch)
{
    struct wined3d_box wined3d_box;

    wined3d_device_context_update_sub_resource(device->wined3d_context, resource, sub, wined3d_box_of(box, &wined3d_box), data,
            row_pitch, slice_pitch, 0);
}

HRESULT d3d12_gl_map_read(struct d3d12_gl_device *device, struct wined3d_resource *resource, UINT sub,
        struct wined3d_map_desc *mapped)
{
    memset(mapped, 0, sizeof(*mapped));
    return wined3d_device_context_map(device->wined3d_context, resource, sub, mapped, NULL, WINED3D_MAP_READ);
}

void d3d12_gl_unmap(struct d3d12_gl_device *device, struct wined3d_resource *resource, UINT sub)
{
    wined3d_device_context_unmap(device->wined3d_context, resource, sub);
}

void d3d12_gl_flush(struct d3d12_gl_device *device)
{
    wined3d_device_context_flush(device->wined3d_context);
}

/* Queries. wined3d counts their references itself. */

HRESULT d3d12_gl_wined3d_query_create(struct d3d12_gl_device *device, enum wined3d_query_type type, struct wined3d_query **query)
{
    HRESULT hr;

    wined3d_mutex_lock();
    hr = wined3d_query_create(device->wined3d_device, type, NULL, &gl_wined3d_parent_ops, query);
    wined3d_mutex_unlock();
    return hr;
}

void d3d12_gl_wined3d_query_issue(struct d3d12_gl_device *device, struct wined3d_query *query, UINT flags)
{
    wined3d_device_context_issue_query(device->wined3d_context, query, flags);
}

/* S_FALSE while the query isn't complete. "data_size" is the size of the query's data, or 0 to only ask whether it is. */
HRESULT d3d12_gl_wined3d_query_get_data(struct wined3d_query *query, void *data, UINT data_size, BOOL flush)
{
    HRESULT hr;

    wined3d_mutex_lock();
    hr = wined3d_query_get_data(query, data, data_size, flush ? WINED3DGETDATA_FLUSH : 0);
    wined3d_mutex_unlock();
    return hr == WINED3DERR_INVALIDCALL ? DXGI_ERROR_INVALID_CALL : hr;
}

/* Waits without the wined3d lock until wined3d's command stream has the query's result, at most "timeout"
 * milliseconds; FALSE when the time ran out. WINESKIN_D3D12_QUERY_POLL=1 turns the wait off: TRUE at once, and the
 * callers poll the result. */
BOOL d3d12_gl_wined3d_query_wait(struct wined3d_query *query, DWORD timeout)
{
    static LONG state; /* 1 wait, 2 poll */
    char value[8];

    if (!state)
        state = GetEnvironmentVariableA("WINESKIN_D3D12_QUERY_POLL", value, sizeof(value)) == 1 && *value == '1' ? 2 : 1;
    return state == 2 || wined3d_query_wait(query, timeout) == S_OK;
}

/* The query's result, waited for: the command stream wakes the wait when it has it. A result that is still not
 * there after that (wined3d without a command stream thread, which leaves the polls to wined3d_query_get_data())
 * is polled. */
HRESULT d3d12_gl_wined3d_query_get_data_wait(struct wined3d_query *query, void *data, UINT data_size)
{
    BOOL retrieved = FALSE;
    HRESULT hr;

    while ((hr = d3d12_gl_wined3d_query_get_data(query, data, data_size, TRUE)) == S_FALSE)
    {
        if (!retrieved) retrieved = d3d12_gl_wined3d_query_wait(query, INFINITE);
        else SwitchToThread();
    }
    return hr;
}

/* Draws and dispatches. */

void d3d12_gl_draw(struct d3d12_gl_device *device, UINT count, UINT instances, UINT start, UINT start_instance)
{
    if (instances) wined3d_device_context_draw(device->wined3d_context, start, count, start_instance, instances);
}

void d3d12_gl_draw_indexed(struct d3d12_gl_device *device, UINT count, UINT instances, UINT start, INT base_vertex,
        UINT start_instance)
{
    if (instances) wined3d_device_context_draw_indexed(device->wined3d_context, base_vertex, start, count, start_instance, instances);
}

void d3d12_gl_draw_indirect(struct d3d12_gl_device *device, struct wined3d_buffer *buffer, UINT offset, BOOL indexed)
{
    wined3d_device_context_draw_indirect(device->wined3d_context, buffer, offset, indexed);
}

void d3d12_gl_dispatch(struct d3d12_gl_device *device, UINT x, UINT y, UINT z)
{
    wined3d_device_context_dispatch(device->wined3d_context, x, y, z);
}

void d3d12_gl_dispatch_indirect(struct d3d12_gl_device *device, struct wined3d_buffer *buffer, UINT offset)
{
    wined3d_device_context_dispatch_indirect(device->wined3d_context, buffer, offset);
}

/* Views. The wined3d view is the one reference a view has on its resource. */

static void STDMETHODCALLTYPE gl_view_wined3d_object_destroyed(void *parent)
{
    free(parent);
}

static const struct wined3d_parent_ops gl_view_wined3d_parent_ops = {gl_view_wined3d_object_destroyed};

static inline struct gl_view *view_from_IUnknown(IUnknown *iface)
{
    return CONTAINING_RECORD(iface, struct gl_view, IUnknown_iface);
}

static HRESULT STDMETHODCALLTYPE gl_view_QueryInterface(IUnknown *iface, REFIID iid, void **out)
{
    if (IsEqualGUID(iid, &IID_IUnknown))
    {
        IUnknown_AddRef(iface);
        *out = iface;
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE gl_view_AddRef(IUnknown *iface)
{
    return InterlockedIncrement(&view_from_IUnknown(iface)->refcount);
}

static ULONG STDMETHODCALLTYPE gl_view_Release(IUnknown *iface)
{
    struct gl_view *view = view_from_IUnknown(iface);
    ULONG ref = InterlockedDecrement(&view->refcount);

    if (ref) return ref;
    /* These take the wined3d lock when the last reference goes. */
    switch (view->kind)
    {
        case D3D12_GL_VIEW_SRV:
            wined3d_shader_resource_view_decref(view->wined3d.srv);
            break;
        case D3D12_GL_VIEW_UAV:
            wined3d_unordered_access_view_decref(view->wined3d.uav);
            break;
        case D3D12_GL_VIEW_RTV:
        case D3D12_GL_VIEW_DSV:
            wined3d_rendertarget_view_decref(view->wined3d.rtv);
            break;
    }
    return 0;
}

static const IUnknownVtbl gl_view_vtbl =
{
    gl_view_QueryInterface,
    gl_view_AddRef,
    gl_view_Release,
};

static void view_desc_texture(struct wined3d_view_desc *out, UINT level, UINT level_count, UINT layer,
        UINT layer_count)
{
    out->u.texture.level_idx = level;
    out->u.texture.level_count = level_count;
    out->u.texture.layer_idx = layer;
    out->u.texture.layer_count = layer_count;
}

static void view_desc_texture_array(struct wined3d_view_desc *out, UINT level, UINT level_count, UINT layer,
        UINT layer_count)
{
    out->flags |= WINED3D_VIEW_TEXTURE_ARRAY;
    view_desc_texture(out, level, level_count, layer, layer_count);
}

/* These give the type of the resources a view of the description is of, WINED3D_RTYPE_NONE for an invalid one. */

static enum wined3d_resource_type view_desc_rtv(const D3D11_RENDER_TARGET_VIEW_DESC *desc,
        struct wined3d_view_desc *out)
{
    out->format_id = d3d12_gl_wined3d_format(desc->Format);
    switch (desc->ViewDimension)
    {
        case D3D11_RTV_DIMENSION_BUFFER:
            out->u.buffer.start_idx = desc->Buffer.FirstElement;
            out->u.buffer.count = desc->Buffer.NumElements;
            return WINED3D_RTYPE_BUFFER;
        case D3D11_RTV_DIMENSION_TEXTURE1D:
            view_desc_texture(out, desc->Texture1D.MipSlice, 1, 0, 1);
            return WINED3D_RTYPE_TEXTURE_1D;
        case D3D11_RTV_DIMENSION_TEXTURE1DARRAY:
            view_desc_texture_array(out, desc->Texture1DArray.MipSlice, 1, desc->Texture1DArray.FirstArraySlice,
                    desc->Texture1DArray.ArraySize);
            return WINED3D_RTYPE_TEXTURE_1D;
        case D3D11_RTV_DIMENSION_TEXTURE2D:
            view_desc_texture(out, desc->Texture2D.MipSlice, 1, 0, 1);
            return WINED3D_RTYPE_TEXTURE_2D;
        case D3D11_RTV_DIMENSION_TEXTURE2DARRAY:
            view_desc_texture_array(out, desc->Texture2DArray.MipSlice, 1, desc->Texture2DArray.FirstArraySlice,
                    desc->Texture2DArray.ArraySize);
            return WINED3D_RTYPE_TEXTURE_2D;
        case D3D11_RTV_DIMENSION_TEXTURE2DMS:
            view_desc_texture(out, 0, 1, 0, 1);
            return WINED3D_RTYPE_TEXTURE_2D;
        case D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY:
            view_desc_texture_array(out, 0, 1, desc->Texture2DMSArray.FirstArraySlice, desc->Texture2DMSArray.ArraySize);
            return WINED3D_RTYPE_TEXTURE_2D;
        case D3D11_RTV_DIMENSION_TEXTURE3D:
            view_desc_texture(out, desc->Texture3D.MipSlice, 1, desc->Texture3D.FirstWSlice, desc->Texture3D.WSize);
            return WINED3D_RTYPE_TEXTURE_3D;
        default:
            return WINED3D_RTYPE_NONE;
    }
}

static enum wined3d_resource_type view_desc_dsv(const D3D11_DEPTH_STENCIL_VIEW_DESC *desc,
        struct wined3d_view_desc *out)
{
    out->format_id = d3d12_gl_wined3d_format(desc->Format);
    if (desc->Flags & D3D11_DSV_READ_ONLY_DEPTH) out->flags |= WINED3D_VIEW_READ_ONLY_DEPTH;
    if (desc->Flags & D3D11_DSV_READ_ONLY_STENCIL) out->flags |= WINED3D_VIEW_READ_ONLY_STENCIL;
    switch (desc->ViewDimension)
    {
        case D3D11_DSV_DIMENSION_TEXTURE1D:
            view_desc_texture(out, desc->Texture1D.MipSlice, 1, 0, 1);
            return WINED3D_RTYPE_TEXTURE_1D;
        case D3D11_DSV_DIMENSION_TEXTURE1DARRAY:
            view_desc_texture_array(out, desc->Texture1DArray.MipSlice, 1, desc->Texture1DArray.FirstArraySlice,
                    desc->Texture1DArray.ArraySize);
            return WINED3D_RTYPE_TEXTURE_1D;
        case D3D11_DSV_DIMENSION_TEXTURE2D:
            view_desc_texture(out, desc->Texture2D.MipSlice, 1, 0, 1);
            return WINED3D_RTYPE_TEXTURE_2D;
        case D3D11_DSV_DIMENSION_TEXTURE2DARRAY:
            view_desc_texture_array(out, desc->Texture2DArray.MipSlice, 1, desc->Texture2DArray.FirstArraySlice,
                    desc->Texture2DArray.ArraySize);
            return WINED3D_RTYPE_TEXTURE_2D;
        case D3D11_DSV_DIMENSION_TEXTURE2DMS:
            view_desc_texture(out, 0, 1, 0, 1);
            return WINED3D_RTYPE_TEXTURE_2D;
        case D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY:
            view_desc_texture_array(out, 0, 1, desc->Texture2DMSArray.FirstArraySlice, desc->Texture2DMSArray.ArraySize);
            return WINED3D_RTYPE_TEXTURE_2D;
        default:
            return WINED3D_RTYPE_NONE;
    }
}

static enum wined3d_resource_type view_desc_srv(const D3D11_SHADER_RESOURCE_VIEW_DESC *desc,
        struct wined3d_view_desc *out)
{
    out->format_id = d3d12_gl_wined3d_format(desc->Format);
    switch (desc->ViewDimension)
    {
        case D3D11_SRV_DIMENSION_BUFFER:
            out->u.buffer.start_idx = desc->Buffer.FirstElement;
            out->u.buffer.count = desc->Buffer.NumElements;
            return WINED3D_RTYPE_BUFFER;
        case D3D11_SRV_DIMENSION_BUFFEREX:
            if (desc->BufferEx.Flags & D3D11_BUFFEREX_SRV_FLAG_RAW) out->flags |= WINED3D_VIEW_BUFFER_RAW;
            out->u.buffer.start_idx = desc->BufferEx.FirstElement;
            out->u.buffer.count = desc->BufferEx.NumElements;
            return WINED3D_RTYPE_BUFFER;
        case D3D11_SRV_DIMENSION_TEXTURE1D:
            view_desc_texture(out, desc->Texture1D.MostDetailedMip, desc->Texture1D.MipLevels, 0, 1);
            return WINED3D_RTYPE_TEXTURE_1D;
        case D3D11_SRV_DIMENSION_TEXTURE1DARRAY:
            view_desc_texture_array(out, desc->Texture1DArray.MostDetailedMip, desc->Texture1DArray.MipLevels,
                    desc->Texture1DArray.FirstArraySlice, desc->Texture1DArray.ArraySize);
            return WINED3D_RTYPE_TEXTURE_1D;
        case D3D11_SRV_DIMENSION_TEXTURE2D:
            view_desc_texture(out, desc->Texture2D.MostDetailedMip, desc->Texture2D.MipLevels, 0, 1);
            return WINED3D_RTYPE_TEXTURE_2D;
        case D3D11_SRV_DIMENSION_TEXTURE2DARRAY:
            view_desc_texture_array(out, desc->Texture2DArray.MostDetailedMip, desc->Texture2DArray.MipLevels,
                    desc->Texture2DArray.FirstArraySlice, desc->Texture2DArray.ArraySize);
            return WINED3D_RTYPE_TEXTURE_2D;
        case D3D11_SRV_DIMENSION_TEXTURE2DMS:
            view_desc_texture(out, 0, 1, 0, 1);
            return WINED3D_RTYPE_TEXTURE_2D;
        case D3D11_SRV_DIMENSION_TEXTURE2DMSARRAY:
            view_desc_texture_array(out, 0, 1, desc->Texture2DMSArray.FirstArraySlice, desc->Texture2DMSArray.ArraySize);
            return WINED3D_RTYPE_TEXTURE_2D;
        case D3D11_SRV_DIMENSION_TEXTURE3D:
            view_desc_texture(out, desc->Texture3D.MostDetailedMip, desc->Texture3D.MipLevels, 0, 1);
            return WINED3D_RTYPE_TEXTURE_3D;
        case D3D11_SRV_DIMENSION_TEXTURECUBE:
            out->flags |= WINED3D_VIEW_TEXTURE_CUBE;
            view_desc_texture(out, desc->TextureCube.MostDetailedMip, desc->TextureCube.MipLevels, 0, 6);
            return WINED3D_RTYPE_TEXTURE_2D;
        case D3D11_SRV_DIMENSION_TEXTURECUBEARRAY:
            out->flags |= WINED3D_VIEW_TEXTURE_CUBE;
            view_desc_texture_array(out, desc->TextureCubeArray.MostDetailedMip, desc->TextureCubeArray.MipLevels,
                    desc->TextureCubeArray.First2DArrayFace, 6 * desc->TextureCubeArray.NumCubes);
            return WINED3D_RTYPE_TEXTURE_2D;
        default:
            return WINED3D_RTYPE_NONE;
    }
}

static enum wined3d_resource_type view_desc_uav(const D3D11_UNORDERED_ACCESS_VIEW_DESC *desc,
        struct wined3d_view_desc *out)
{
    out->format_id = d3d12_gl_wined3d_format(desc->Format);
    switch (desc->ViewDimension)
    {
        case D3D11_UAV_DIMENSION_BUFFER:
            if (desc->Buffer.Flags & D3D11_BUFFER_UAV_FLAG_RAW) out->flags |= WINED3D_VIEW_BUFFER_RAW;
            if (desc->Buffer.Flags & D3D11_BUFFER_UAV_FLAG_COUNTER) out->flags |= WINED3D_VIEW_BUFFER_COUNTER;
            out->u.buffer.start_idx = desc->Buffer.FirstElement;
            out->u.buffer.count = desc->Buffer.NumElements;
            return WINED3D_RTYPE_BUFFER;
        case D3D11_UAV_DIMENSION_TEXTURE1D:
            view_desc_texture(out, desc->Texture1D.MipSlice, 1, 0, 1);
            return WINED3D_RTYPE_TEXTURE_1D;
        case D3D11_UAV_DIMENSION_TEXTURE1DARRAY:
            view_desc_texture_array(out, desc->Texture1DArray.MipSlice, 1, desc->Texture1DArray.FirstArraySlice,
                    desc->Texture1DArray.ArraySize);
            return WINED3D_RTYPE_TEXTURE_1D;
        case D3D11_UAV_DIMENSION_TEXTURE2D:
            view_desc_texture(out, desc->Texture2D.MipSlice, 1, 0, 1);
            return WINED3D_RTYPE_TEXTURE_2D;
        case D3D11_UAV_DIMENSION_TEXTURE2DARRAY:
            view_desc_texture_array(out, desc->Texture2DArray.MipSlice, 1, desc->Texture2DArray.FirstArraySlice,
                    desc->Texture2DArray.ArraySize);
            return WINED3D_RTYPE_TEXTURE_2D;
        case D3D11_UAV_DIMENSION_TEXTURE3D:
            view_desc_texture(out, desc->Texture3D.MipSlice, 1, desc->Texture3D.FirstWSlice, desc->Texture3D.WSize);
            return WINED3D_RTYPE_TEXTURE_3D;
        default:
            return WINED3D_RTYPE_NONE;
    }
}

HRESULT d3d12_gl_view_create(struct d3d12_gl_device *device, enum d3d12_gl_view_kind kind, struct wined3d_resource *resource,
        const void *desc, SIZE_T size, const BYTE *mapping, FLOAT min_lod, struct gl_view **out)
{
    enum wined3d_resource_type type = WINED3D_RTYPE_NONE;
    struct wined3d_resource_desc resource_desc;
    struct wined3d_view_desc view_desc;
    struct gl_view *view;
    HRESULT hr = S_OK;

    *out = NULL;
    if (!(view = calloc(1, sizeof(*view)))) return E_OUTOFMEMORY;
    view->IUnknown_iface.lpVtbl = &gl_view_vtbl;
    view->refcount = 1;
    view->kind = kind;
    view->resource = resource;
    memcpy(&view->desc, desc, min(size, sizeof(view->desc)));
    memset(&view_desc, 0, sizeof(view_desc));
    switch (kind)
    {
        case D3D12_GL_VIEW_SRV: type = view_desc_srv(&view->desc.srv, &view_desc); break;
        case D3D12_GL_VIEW_UAV: type = view_desc_uav(&view->desc.uav, &view_desc); break;
        case D3D12_GL_VIEW_RTV: type = view_desc_rtv(&view->desc.rtv, &view_desc); break;
        case D3D12_GL_VIEW_DSV: type = view_desc_dsv(&view->desc.dsv, &view_desc); break;
    }
    wined3d_resource_get_desc(resource, &resource_desc);
    if (type == WINED3D_RTYPE_NONE || type != resource_desc.resource_type)
    {
        WARN("A view of kind %u and resource type %u is not of resource type %u.\n", kind, type,
                resource_desc.resource_type);
        free(view);
        return E_INVALIDARG;
    }
    /* A typed texture has views of its format's sRGB counterpart too. */
    if (type != WINED3D_RTYPE_BUFFER && (kind == D3D12_GL_VIEW_SRV || kind == D3D12_GL_VIEW_RTV))
        view_desc.flags |= WINED3D_VIEW_ALLOW_SRGB_TOGGLE;
    /* The creation queues a command stream operation, which the wined3d lock guards. */
    wined3d_mutex_lock();
    switch (kind)
    {
        case D3D12_GL_VIEW_SRV:
            hr = wined3d_shader_resource_view_create(&view_desc, resource, view, &gl_view_wined3d_parent_ops,
                    &view->wined3d.srv);
            if (SUCCEEDED(hr) && mapping) wined3d_shader_resource_view_set_component_mapping(view->wined3d.srv, mapping);
            if (SUCCEEDED(hr) && min_lod > 0.0f) wined3d_shader_resource_view_set_min_lod(view->wined3d.srv, min_lod);
            break;
        case D3D12_GL_VIEW_UAV:
            hr = wined3d_unordered_access_view_create(&view_desc, resource, view, &gl_view_wined3d_parent_ops,
                    &view->wined3d.uav);
            break;
        case D3D12_GL_VIEW_RTV:
        case D3D12_GL_VIEW_DSV:
            hr = wined3d_rendertarget_view_create(&view_desc, resource, view, &gl_view_wined3d_parent_ops,
                    &view->wined3d.rtv);
            break;
    }
    wined3d_mutex_unlock();
    if (FAILED(hr))
    {
        WARN("Failed to create a view of kind %u, hr %#lx.\n", kind, hr);
        free(view);
        return hr;
    }
    *out = view;
    return S_OK;
}

void d3d12_gl_set_shader_resources(struct d3d12_gl_device *device, enum d3d12_gl_stage stage, UINT start, UINT count,
        struct gl_view *const *views)
{
    struct wined3d_shader_resource_view *wined3d_views[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT];
    UINT i;

    if (count > ARRAY_SIZE(wined3d_views)) return;
    for (i = 0; i < count; ++i) wined3d_views[i] = views[i] ? views[i]->wined3d.srv : NULL;
    wined3d_device_context_set_shader_resource_views(device->wined3d_context, wined3d_stage_type(stage), start, count,
            wined3d_views);
}

void d3d12_gl_set_compute_uavs(struct d3d12_gl_device *device, UINT start, UINT count, struct gl_view *const *uavs,
        const UINT *counters)
{
    struct wined3d_unordered_access_view *wined3d_uavs[D3D11_1_UAV_SLOT_COUNT];
    UINT i;

    if (count > ARRAY_SIZE(wined3d_uavs)) return;
    for (i = 0; i < count; ++i) wined3d_uavs[i] = uavs[i] ? uavs[i]->wined3d.uav : NULL;
    wined3d_device_context_set_unordered_access_views(device->wined3d_context, WINED3D_PIPELINE_COMPUTE, start, count,
            wined3d_uavs, counters);
}

static void render_targets_wined3d(UINT count, struct gl_view *const *views,
        struct wined3d_rendertarget_view *rtvs[D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT])
{
    UINT i;

    for (i = 0; i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
        rtvs[i] = i < count && views[i] ? views[i]->wined3d.rtv : NULL;
}

void d3d12_gl_set_render_targets(struct d3d12_gl_device *device, UINT rtv_count, struct gl_view *const *rtvs,
        struct gl_view *dsv)
{
    struct wined3d_rendertarget_view *wined3d_rtvs[D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT];

    render_targets_wined3d(rtv_count, rtvs, wined3d_rtvs);
    wined3d_device_context_set_render_targets_and_unordered_access_views(device->wined3d_context,
            ARRAY_SIZE(wined3d_rtvs), wined3d_rtvs, dsv ? dsv->wined3d.rtv : NULL, ~0u, NULL, NULL);
}

void d3d12_gl_set_render_targets_and_uavs(struct d3d12_gl_device *device, UINT rtv_count, struct gl_view *const *rtvs,
        struct gl_view *dsv, UINT uav_start, UINT uav_count, struct gl_view *const *uavs, const UINT *counters)
{
    struct wined3d_rendertarget_view *wined3d_rtvs[D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT];
    struct wined3d_unordered_access_view *wined3d_uavs[D3D11_1_UAV_SLOT_COUNT] = {NULL};
    UINT wined3d_counters[D3D11_1_UAV_SLOT_COUNT], i;

    if (uav_start > device->uav_slot_count || uav_count > device->uav_slot_count - uav_start) return;
    render_targets_wined3d(rtv_count, rtvs, wined3d_rtvs);
    memset(wined3d_counters, 0xff, sizeof(wined3d_counters));
    for (i = 0; i < uav_count; ++i)
    {
        if (uavs[i]) wined3d_uavs[uav_start + i] = uavs[i]->wined3d.uav;
        wined3d_counters[uav_start + i] = counters[i];
    }
    wined3d_device_context_set_render_targets_and_unordered_access_views(device->wined3d_context,
            ARRAY_SIZE(wined3d_rtvs), wined3d_rtvs, dsv ? dsv->wined3d.rtv : NULL, device->uav_slot_count, wined3d_uavs,
            wined3d_counters);
}

static void clear_view(struct d3d12_gl_device *device, struct gl_view *view, const RECT *rects, UINT rect_count,
        UINT flags, const struct wined3d_color *color, FLOAT depth, UINT stencil)
{
    HRESULT hr;
    UINT i;

    if (!view) return;
    for (i = 0; i < max(rect_count, 1); ++i)
        if (FAILED(hr = wined3d_device_context_clear_rendertarget_view(device->wined3d_context, view->wined3d.rtv,
                rect_count ? &rects[i] : NULL, flags, color, depth, stencil)))
            WARN("Failed to clear view %p, hr %#lx.\n", view, hr);
}

void d3d12_gl_clear_render_target(struct d3d12_gl_device *device, struct gl_view *view, const FLOAT color[4],
        const RECT *rects, UINT rect_count)
{
    const struct wined3d_color wined3d_color = {color[0], color[1], color[2], color[3]};

    clear_view(device, view, rects, rect_count, WINED3DCLEAR_TARGET, &wined3d_color, 0.0f, 0);
}

void d3d12_gl_clear_depth_stencil(struct d3d12_gl_device *device, struct gl_view *view, D3D12_CLEAR_FLAGS flags,
        FLOAT depth, UINT8 stencil, const RECT *rects, UINT rect_count)
{
    clear_view(device, view, rects, rect_count, ((flags & D3D12_CLEAR_FLAG_DEPTH) ? WINED3DCLEAR_ZBUFFER : 0)
            | ((flags & D3D12_CLEAR_FLAG_STENCIL) ? WINED3DCLEAR_STENCIL : 0), NULL, depth, stencil);
}

void d3d12_gl_clear_uav(struct d3d12_gl_device *device, struct gl_view *view, BOOL uint, const UINT values[4])
{
    if (uint)
        wined3d_device_context_clear_uav_uint(device->wined3d_context, view->wined3d.uav,
                (const struct wined3d_uvec4 *)values);
    else
        wined3d_device_context_clear_uav_float(device->wined3d_context, view->wined3d.uav,
                (const struct wined3d_vec4 *)values);
}

void d3d12_gl_set_uav_counter(struct d3d12_gl_device *device, struct gl_view *view, UINT value)
{
    wined3d_device_context_set_uav_counter(device->wined3d_context, view->wined3d.uav, value);
}

void d3d12_gl_copy_uav_counter(struct d3d12_gl_device *device, struct wined3d_buffer *buffer, UINT offset,
        struct gl_view *view)
{
    wined3d_device_context_copy_uav_counter(device->wined3d_context, buffer, offset, view->wined3d.uav);
}
