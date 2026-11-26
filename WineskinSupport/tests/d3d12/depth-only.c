/* Vertex-only depth/stencil writes, verified by later color draws. */
#define COBJMACROS
#define WIDL_C_INLINE_WRAPPERS
#include <stdio.h>
#include "windows.h"
#include "d3d12.h"
#include "d3dcompiler.h"

static int run_test(const char *dll_path, DXGI_FORMAT depth_format)
{
    static const char shader_source[] =
        "float4 vs_near(uint id : SV_VertexID) : SV_Position {"
        "return float4(id == 2 ? 3.0 : -1.0, id == 1 ? 3.0 : -1.0, 0.25, 1.0); }"
        "float4 vs_far(uint id : SV_VertexID) : SV_Position {"
        "return float4(id == 2 ? 3.0 : -1.0, id == 1 ? 3.0 : -1.0, 0.75, 1.0); }"
        "float4 ps_near() : SV_Target0 { return float4(0.0, 1.0, 0.0, 1.0); }"
        "float4 ps_far() : SV_Target0 { return float4(0.0, 0.0, 1.0, 1.0); }"
        "Texture2D depth_tex : register(t0); SamplerState point_sampler : register(s0);"
        "float4 ps_depth() : SV_Target0 { return depth_tex.Sample(point_sampler, float2(0.5,0.5)); }";
    BOOL typeless = depth_format == DXGI_FORMAT_R32G8X24_TYPELESS;
    DXGI_FORMAT view_format = typeless ? DXGI_FORMAT_D32_FLOAT_S8X24_UINT : depth_format;
    BOOL stencil = view_format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    const FLOAT red[4] = {1, 0, 0, 1};
    const UINT width = 7, height = 3;
    HRESULT (WINAPI *create_device)(IUnknown *, D3D_FEATURE_LEVEL, REFIID, void **);
    HRESULT (WINAPI *serialize_root)(const D3D12_ROOT_SIGNATURE_DESC *, D3D_ROOT_SIGNATURE_VERSION,
            ID3DBlob **, ID3DBlob **);
    pD3DCompile compile;
    ID3D12Device *device = NULL;
    ID3D12CommandQueue *queue = NULL;
    ID3D12CommandAllocator *allocator = NULL;
    ID3D12GraphicsCommandList *list = NULL;
    ID3D12CommandList *submitted;
    ID3D12Fence *fence = NULL;
    ID3D12Resource *texture = NULL, *readback = NULL;
    ID3D12Resource *depth_texture = NULL;
    ID3D12DescriptorHeap *rtv_heap = NULL;
    ID3D12DescriptorHeap *dsv_heap = NULL;
    ID3D12RootSignature *root = NULL;
    ID3D12PipelineState *pipeline = NULL;
    ID3D12PipelineState *far_pipeline = NULL, *writer = NULL;
    ID3D12PipelineState *reader = NULL;
    ID3DBlob *vs = NULL, *ps = NULL, *root_blob = NULL, *errors = NULL;
    ID3DBlob *far_vs = NULL, *far_ps = NULL;
    ID3DBlob *depth_ps = NULL;
    D3D12_ROOT_SIGNATURE_DESC root_desc = {0};
    D3D12_ROOT_PARAMETER read_parameters[2] = {{0}};
    D3D12_DESCRIPTOR_RANGE read_ranges[2] = {{0}};
    ID3D12DescriptorHeap *read_heaps[2] = {NULL, NULL};
    D3D12_DESCRIPTOR_HEAP_DESC read_heap_desc = {0};
    D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc = {0};
    D3D12_SAMPLER_DESC sampler_desc = {0};
    D3D12_CLEAR_VALUE optimized_clear = {0};
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pipeline_desc = {0};
    D3D12_RENDER_TARGET_BLEND_DESC *blend = &pipeline_desc.BlendState.RenderTarget[0];
    D3D12_COMMAND_QUEUE_DESC queue_desc = {0};
    D3D12_HEAP_PROPERTIES heap = {0};
    D3D12_RESOURCE_DESC texture_desc = {0}, buffer_desc = {0};
    D3D12_RESOURCE_DESC depth_desc;
    D3D12_DESCRIPTOR_HEAP_DESC rtv_desc = {0};
    D3D12_DESCRIPTOR_HEAP_DESC dsv_heap_desc = {0};
    D3D12_DEPTH_STENCIL_VIEW_DESC dsv_desc = {0};
    D3D12_CPU_DESCRIPTOR_HANDLE rtv, dsv;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout = {0};
    D3D12_TEXTURE_COPY_LOCATION src = {0}, dst = {0};
    D3D12_RESOURCE_BARRIER barrier = {0};
    D3D12_VIEWPORT viewport = {0, 0, 7, 3, 0, 1};
    D3D12_RECT scissor = {0, 0, 7, 3};
    D3D12_RANGE read_range, written_range = {0, 0};
    UINT64 row_size = 0, total_bytes = 0;
    UINT rows = 0, x, y, pass;
    BYTE *mapped = NULL;
    HANDLE event = NULL;
    HMODULE module, compiler = NULL;
    HRESULT hr;
    int result = 1;

#define CHECK(call) do { hr = (call); printf("%s: %#lx\n", #call, (unsigned long)hr); \
    fflush(stdout); if (FAILED(hr)) goto done; } while (0)
#define EXPECT(test) do { if (!(test)) { printf("FAIL: %s\n", #test); goto done; } } while (0)

    printf("D3D12 module: %s\n", dll_path);
    if (!(module = LoadLibraryA(dll_path)))
    {
        printf("LoadLibrary(%s): error %lu\n", dll_path, GetLastError());
        return 1;
    }
    create_device = (void *)GetProcAddress(module, "D3D12CreateDevice");
    serialize_root = (void *)GetProcAddress(module, "D3D12SerializeRootSignature");
    EXPECT(create_device && serialize_root);
    compiler = LoadLibraryA("d3dcompiler_47.dll");
    EXPECT(compiler != NULL);
    compile = (void *)GetProcAddress(compiler, "D3DCompile");
    EXPECT(compile != NULL);
    CHECK(compile(shader_source, sizeof(shader_source) - 1, "depth", NULL, NULL,
            "vs_near", "vs_5_0", 0, 0, &vs, &errors));
    if (errors) { ID3D10Blob_Release(errors); errors = NULL; }
    CHECK(compile(shader_source, sizeof(shader_source) - 1, "depth", NULL, NULL,
            "ps_near", "ps_5_0", 0, 0, &ps, &errors));
    if (errors) { ID3D10Blob_Release(errors); errors = NULL; }
    CHECK(compile(shader_source, sizeof(shader_source) - 1, "depth", NULL, NULL,
            "vs_far", "vs_5_0", 0, 0, &far_vs, &errors));
    if (errors) { ID3D10Blob_Release(errors); errors = NULL; }
    CHECK(compile(shader_source, sizeof(shader_source) - 1, "depth", NULL, NULL,
            "ps_far", "ps_5_0", 0, 0, &far_ps, &errors));
    if (errors) { ID3D10Blob_Release(errors); errors = NULL; }
    root_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    if (typeless)
    {
        read_ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        read_ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
        for (x = 0; x < 2; ++x)
        {
            read_ranges[x].NumDescriptors = 1;
            read_parameters[x].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            read_parameters[x].DescriptorTable.NumDescriptorRanges = 1;
            read_parameters[x].DescriptorTable.pDescriptorRanges = &read_ranges[x];
        }
        root_desc.NumParameters = 2;
        root_desc.pParameters = read_parameters;
        CHECK(compile(shader_source, sizeof(shader_source) - 1, "depth", NULL, NULL,
                "ps_depth", "ps_5_0", 0, 0, &depth_ps, &errors));
        if (errors) { ID3D10Blob_Release(errors); errors = NULL; }
    }
    CHECK(serialize_root(&root_desc, D3D_ROOT_SIGNATURE_VERSION_1, &root_blob, &errors));
    if (errors) { ID3D10Blob_Release(errors); errors = NULL; }
    CHECK(create_device(NULL, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&device));
    CHECK(ID3D12Device_CreateRootSignature(device, 0, ID3D10Blob_GetBufferPointer(root_blob),
            ID3D10Blob_GetBufferSize(root_blob), &IID_ID3D12RootSignature, (void **)&root));

    pipeline_desc.pRootSignature = root;
    pipeline_desc.VS.pShaderBytecode = ID3D10Blob_GetBufferPointer(vs);
    pipeline_desc.VS.BytecodeLength = ID3D10Blob_GetBufferSize(vs);
    pipeline_desc.PS.pShaderBytecode = ID3D10Blob_GetBufferPointer(ps);
    pipeline_desc.PS.BytecodeLength = ID3D10Blob_GetBufferSize(ps);
    blend->SrcBlend = blend->SrcBlendAlpha = D3D12_BLEND_ONE;
    blend->DestBlend = blend->DestBlendAlpha = D3D12_BLEND_ZERO;
    blend->BlendOp = blend->BlendOpAlpha = D3D12_BLEND_OP_ADD;
    blend->LogicOp = D3D12_LOGIC_OP_NOOP;
    blend->RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pipeline_desc.SampleMask = ~0u;
    pipeline_desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pipeline_desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pipeline_desc.RasterizerState.DepthBias = D3D12_DEFAULT_DEPTH_BIAS;
    pipeline_desc.RasterizerState.DepthBiasClamp = D3D12_DEFAULT_DEPTH_BIAS_CLAMP;
    pipeline_desc.RasterizerState.SlopeScaledDepthBias = D3D12_DEFAULT_SLOPE_SCALED_DEPTH_BIAS;
    pipeline_desc.RasterizerState.DepthClipEnable = TRUE;
    pipeline_desc.DepthStencilState.DepthEnable = TRUE;
    pipeline_desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    pipeline_desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
    pipeline_desc.DSVFormat = view_format;
    pipeline_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pipeline_desc.NumRenderTargets = 1;
    pipeline_desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    pipeline_desc.SampleDesc.Count = 1;
    pipeline_desc.PS.pShaderBytecode = NULL;
    pipeline_desc.PS.BytecodeLength = 0;
    pipeline_desc.NumRenderTargets = 0;
    pipeline_desc.RTVFormats[0] = DXGI_FORMAT_UNKNOWN;
    pipeline_desc.DepthStencilState.StencilEnable = stencil;
    pipeline_desc.DepthStencilState.StencilReadMask = pipeline_desc.DepthStencilState.StencilWriteMask = 255;
    pipeline_desc.DepthStencilState.FrontFace.StencilFailOp = D3D12_STENCIL_OP_KEEP;
    pipeline_desc.DepthStencilState.FrontFace.StencilDepthFailOp = D3D12_STENCIL_OP_KEEP;
    pipeline_desc.DepthStencilState.FrontFace.StencilPassOp = D3D12_STENCIL_OP_REPLACE;
    pipeline_desc.DepthStencilState.FrontFace.StencilFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    pipeline_desc.DepthStencilState.BackFace = pipeline_desc.DepthStencilState.FrontFace;
    CHECK(ID3D12Device_CreateGraphicsPipelineState(device, &pipeline_desc, &IID_ID3D12PipelineState, (void **)&writer));
    pipeline_desc.PS.pShaderBytecode = ID3D10Blob_GetBufferPointer(ps);
    pipeline_desc.PS.BytecodeLength = ID3D10Blob_GetBufferSize(ps);
    pipeline_desc.NumRenderTargets = 1;
    pipeline_desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    pipeline_desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    pipeline_desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
    pipeline_desc.DepthStencilState.FrontFace.StencilPassOp = D3D12_STENCIL_OP_KEEP;
    pipeline_desc.DepthStencilState.FrontFace.StencilFunc = D3D12_COMPARISON_FUNC_EQUAL;
    pipeline_desc.DepthStencilState.BackFace = pipeline_desc.DepthStencilState.FrontFace;
    CHECK(ID3D12Device_CreateGraphicsPipelineState(device, &pipeline_desc, &IID_ID3D12PipelineState, (void **)&pipeline));
    pipeline_desc.VS.pShaderBytecode = ID3D10Blob_GetBufferPointer(far_vs);
    pipeline_desc.VS.BytecodeLength = ID3D10Blob_GetBufferSize(far_vs);
    pipeline_desc.PS.pShaderBytecode = ID3D10Blob_GetBufferPointer(far_ps);
    pipeline_desc.PS.BytecodeLength = ID3D10Blob_GetBufferSize(far_ps);
    CHECK(ID3D12Device_CreateGraphicsPipelineState(device, &pipeline_desc, &IID_ID3D12PipelineState, (void **)&far_pipeline));
    if (typeless)
    {
        pipeline_desc.VS.pShaderBytecode = ID3D10Blob_GetBufferPointer(vs);
        pipeline_desc.VS.BytecodeLength = ID3D10Blob_GetBufferSize(vs);
        pipeline_desc.PS.pShaderBytecode = ID3D10Blob_GetBufferPointer(depth_ps);
        pipeline_desc.PS.BytecodeLength = ID3D10Blob_GetBufferSize(depth_ps);
        pipeline_desc.DepthStencilState.DepthEnable = FALSE;
        pipeline_desc.DepthStencilState.StencilEnable = FALSE;
        pipeline_desc.DSVFormat = DXGI_FORMAT_UNKNOWN;
        CHECK(ID3D12Device_CreateGraphicsPipelineState(device, &pipeline_desc, &IID_ID3D12PipelineState, (void **)&reader));
    }
    CHECK(ID3D12Device_CreateCommandQueue(device, &queue_desc, &IID_ID3D12CommandQueue, (void **)&queue));
    CHECK(ID3D12Device_CreateCommandAllocator(device, D3D12_COMMAND_LIST_TYPE_DIRECT,
            &IID_ID3D12CommandAllocator, (void **)&allocator));
    CHECK(ID3D12Device_CreateCommandList(device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT,
            allocator, NULL, &IID_ID3D12GraphicsCommandList, (void **)&list));
    CHECK(ID3D12Device_CreateFence(device, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&fence));
    if (!(event = CreateEventW(NULL, FALSE, FALSE, NULL))) goto done;

    texture_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    texture_desc.Width = width;
    texture_desc.Height = height;
    texture_desc.DepthOrArraySize = 1;
    texture_desc.MipLevels = 1;
    texture_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    texture_desc.SampleDesc.Count = 1;
    texture_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1;
    CHECK(ID3D12Device_CreateCommittedResource(device, &heap, D3D12_HEAP_FLAG_NONE,
            &texture_desc, D3D12_RESOURCE_STATE_RENDER_TARGET, NULL, &IID_ID3D12Resource, (void **)&texture));
    depth_desc = texture_desc;
    depth_desc.Format = depth_format;
    depth_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    optimized_clear.Format = view_format;
    optimized_clear.DepthStencil.Depth = 1.0f;
    CHECK(ID3D12Device_CreateCommittedResource(device, &heap, D3D12_HEAP_FLAG_NONE,
            &depth_desc, D3D12_RESOURCE_STATE_DEPTH_WRITE, typeless ? &optimized_clear : NULL,
            &IID_ID3D12Resource, (void **)&depth_texture));
    dsv_heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    dsv_heap_desc.NumDescriptors = 1;
    CHECK(ID3D12Device_CreateDescriptorHeap(device, &dsv_heap_desc, &IID_ID3D12DescriptorHeap, (void **)&dsv_heap));
    dsv = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(dsv_heap);
    EXPECT(dsv.ptr != 0);
    dsv_desc.Format = view_format;
    dsv_desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    ID3D12Device_CreateDepthStencilView(device, depth_texture, &dsv_desc, dsv);
    if (typeless)
    {
        D3D12_CPU_DESCRIPTOR_HANDLE handle;
        read_heap_desc.NumDescriptors = 2;
        read_heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        read_heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        CHECK(ID3D12Device_CreateDescriptorHeap(device, &read_heap_desc, &IID_ID3D12DescriptorHeap, (void **)&read_heaps[0]));
        read_heap_desc.NumDescriptors = 1;
        read_heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
        CHECK(ID3D12Device_CreateDescriptorHeap(device, &read_heap_desc, &IID_ID3D12DescriptorHeap, (void **)&read_heaps[1]));
        srv_desc.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv_desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv_desc.Texture2D.MipLevels = 1;
        handle = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(read_heaps[0]);
        ID3D12Device_CreateShaderResourceView(device, depth_texture, &srv_desc, handle);
        handle.ptr += ID3D12Device_GetDescriptorHandleIncrementSize(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        srv_desc.Shader4ComponentMapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(
                D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_0, D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_0,
                D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_0, D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1);
        ID3D12Device_CreateShaderResourceView(device, depth_texture, &srv_desc, handle);
        sampler_desc.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
        sampler_desc.AddressU = sampler_desc.AddressV = sampler_desc.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler_desc.MaxAnisotropy = 1;
        sampler_desc.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        handle = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(read_heaps[1]);
        ID3D12Device_CreateSampler(device, &sampler_desc, handle);
        EXPECT(ID3D12Device_GetDeviceRemovedReason(device) == S_OK);
    }
    rtv_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rtv_desc.NumDescriptors = 1;
    CHECK(ID3D12Device_CreateDescriptorHeap(device, &rtv_desc, &IID_ID3D12DescriptorHeap, (void **)&rtv_heap));
    rtv = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(rtv_heap);
    EXPECT(rtv.ptr != 0);
    ID3D12Device_CreateRenderTargetView(device, texture, NULL, rtv);
    ID3D12Device_GetCopyableFootprints(device, &texture_desc, 0, 1, 512,
            &layout, &rows, &row_size, &total_bytes);
    EXPECT(layout.Offset == 512 && layout.Footprint.RowPitch == 256);
    EXPECT(rows == height && row_size == width * 4 && total_bytes == 540);
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    buffer_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer_desc.Width = layout.Offset + total_bytes;
    buffer_desc.Height = 1;
    buffer_desc.DepthOrArraySize = 1;
    buffer_desc.MipLevels = 1;
    buffer_desc.SampleDesc.Count = 1;
    buffer_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    CHECK(ID3D12Device_CreateCommittedResource(device, &heap, D3D12_HEAP_FLAG_NONE,
            &buffer_desc, D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&readback));

    for (pass = 0; pass < (typeless ? 7u : stencil ? 3u : 2u); ++pass)
    {
        if (pass)
        {
            CHECK(ID3D12CommandAllocator_Reset(allocator));
            CHECK(ID3D12GraphicsCommandList_Reset(list, allocator, NULL));
            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
            barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
            ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
        }
        ID3D12GraphicsCommandList_ClearRenderTargetView(list, rtv, red, 0, NULL);
        if (!pass) ID3D12GraphicsCommandList_ClearDepthStencilView(list, dsv,
                D3D12_CLEAR_FLAG_DEPTH | (stencil ? D3D12_CLEAR_FLAG_STENCIL : 0), 1.0f, 0, 0, NULL);
        ID3D12GraphicsCommandList_SetGraphicsRootSignature(list, root);
        ID3D12GraphicsCommandList_RSSetViewports(list, 1, &viewport);
        ID3D12GraphicsCommandList_RSSetScissorRects(list, 1, &scissor);
        ID3D12GraphicsCommandList_IASetPrimitiveTopology(list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ID3D12GraphicsCommandList_OMSetStencilRef(list, pass == 2 ? 3 : 7);
        if (!pass)
        {
            ID3D12GraphicsCommandList_OMSetRenderTargets(list, 0, NULL, TRUE, &dsv);
            ID3D12GraphicsCommandList_SetPipelineState(list, writer);
            ID3D12GraphicsCommandList_DrawInstanced(list, 3, 1, 0, 0);
        }
        if (pass >= 3)
        {
            D3D12_RESOURCE_BARRIER depth_barrier = {0};
            depth_barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            depth_barrier.Transition.pResource = depth_texture;
            depth_barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            if (pass == 4 || pass == 6)
            {
                depth_barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                depth_barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_DEPTH_WRITE;
                ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &depth_barrier);
                ID3D12GraphicsCommandList_ClearDepthStencilView(list, dsv, D3D12_CLEAR_FLAG_DEPTH,
                        pass == 4 ? 0.75f : 0.5f, 0, 0, NULL);
            }
            depth_barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_DEPTH_WRITE;
            depth_barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
            if (pass != 5) ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &depth_barrier);
            ID3D12GraphicsCommandList_OMSetRenderTargets(list, 1, &rtv, TRUE, NULL);
            ID3D12GraphicsCommandList_SetDescriptorHeaps(list, 2, read_heaps);
            for (x = 0; x < 2; ++x)
            {
                D3D12_GPU_DESCRIPTOR_HANDLE handle = ID3D12DescriptorHeap_GetGPUDescriptorHandleForHeapStart(read_heaps[x]);
                if (!x && (pass == 4 || pass == 6))
                    handle.ptr += ID3D12Device_GetDescriptorHandleIncrementSize(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(list, x, handle);
            }
        }
        else ID3D12GraphicsCommandList_OMSetRenderTargets(list, 1, &rtv, TRUE, &dsv);
        ID3D12GraphicsCommandList_SetPipelineState(list, pass >= 3 ? reader : pass ? pipeline : far_pipeline);
        ID3D12GraphicsCommandList_DrawInstanced(list, 3, 1, 0, 0);
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = texture;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
        src.pResource = texture;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.pResource = readback;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint = layout;
        ID3D12GraphicsCommandList_CopyTextureRegion(list, &dst, 0, 0, 0, &src, NULL);
        CHECK(ID3D12GraphicsCommandList_Close(list));
        submitted = (ID3D12CommandList *)list;
        ID3D12CommandQueue_ExecuteCommandLists(queue, 1, &submitted);
        CHECK(ID3D12Fence_SetEventOnCompletion(fence, pass + 1, event));
        CHECK(ID3D12CommandQueue_Signal(queue, fence, pass + 1));
        EXPECT(WaitForSingleObject(event, 10000) == WAIT_OBJECT_0);
        EXPECT(ID3D12Fence_GetCompletedValue(fence) == pass + 1);
        read_range.Begin = (SIZE_T)layout.Offset;
        read_range.End = (SIZE_T)buffer_desc.Width;
        CHECK(ID3D12Resource_Map(readback, 0, &read_range, (void **)&mapped));
        EXPECT(mapped != NULL);
        for (y = 0; y < height; ++y)
            for (x = 0; x < width; ++x)
            {
                const BYTE *pixel = mapped + layout.Offset + y * layout.Footprint.RowPitch + x * 4;
                UINT expected_red = pass == 1 ? 0 : 255, expected_green = pass == 1 ? 255 : 0;
                UINT expected_blue = 0;
                UINT tolerance = pass >= 3 ? 1 : 0; /* UNORM conversion can round either way at half steps. */
                if (pass >= 3)
                {
                    expected_red = pass == 3 ? 64 : pass == 6 ? 128 : 191;
                    expected_green = expected_blue = pass == 4 || pass == 6 ? expected_red : 0;
                }
                if (pixel[0] + tolerance < expected_red || pixel[0] > expected_red + tolerance
                        || pixel[1] + tolerance < expected_green || pixel[1] > expected_green + tolerance
                        || pixel[2] + tolerance < expected_blue || pixel[2] > expected_blue + tolerance || pixel[3] != 255)
                {
                    printf("FAIL: pass %u pixel (%u,%u)={%u,%u,%u,%u}, expected {%u,%u,%u,255}\n",
                            pass, x, y, pixel[0], pixel[1], pixel[2], pixel[3], expected_red, expected_green, expected_blue);
                    goto done;
                }
            }
        ID3D12Resource_Unmap(readback, 0, &written_range);
        mapped = NULL;
        printf("PASS: vertex-only depth format%u pass%u: %s (all21 pixels)\n", depth_format, pass,
                !pass ? "depth write blocks later far draw" : pass == 1 ? "matching depth/stencil allows color"
                : pass == 2 ? "changed stencil reference blocks color" : pass == 3 ? "default SRV reads rendered depth"
                : pass == 4 ? "RRR1 view reads later depth clear" : pass == 5 ? "default view remains independent"
                : "cached RRR1 shader and existing SRV observe another clear");
    }
    puts("PASS: real depth-only/stencil pipeline without a pixel shader or color attachment");
    result = 0;
done:
    if (errors)
    {
        printf("Compiler/serialization diagnostics: %.*s\n", (int)ID3D10Blob_GetBufferSize(errors),
                (const char *)ID3D10Blob_GetBufferPointer(errors));
        ID3D10Blob_Release(errors);
    }
    if (mapped) ID3D12Resource_Unmap(readback, 0, &written_range);
    if (fence) ID3D12Fence_Release(fence);
    if (event) CloseHandle(event);
    if (list) ID3D12GraphicsCommandList_Release(list);
    if (allocator) ID3D12CommandAllocator_Release(allocator);
    if (rtv_heap) ID3D12DescriptorHeap_Release(rtv_heap);
    if (dsv_heap) ID3D12DescriptorHeap_Release(dsv_heap);
    if (readback) ID3D12Resource_Release(readback);
    if (texture) ID3D12Resource_Release(texture);
    if (depth_texture) ID3D12Resource_Release(depth_texture);
    if (pipeline) ID3D12PipelineState_Release(pipeline);
    if (far_pipeline) ID3D12PipelineState_Release(far_pipeline);
    if (writer) ID3D12PipelineState_Release(writer);
    if (reader) ID3D12PipelineState_Release(reader);
    for (x = 0; x < 2; ++x) if (read_heaps[x]) ID3D12DescriptorHeap_Release(read_heaps[x]);
    if (root) ID3D12RootSignature_Release(root);
    if (queue) ID3D12CommandQueue_Release(queue);
    if (device) ID3D12Device_Release(device);
    if (vs) ID3D10Blob_Release(vs);
    if (ps) ID3D10Blob_Release(ps);
    if (far_vs) ID3D10Blob_Release(far_vs);
    if (far_ps) ID3D10Blob_Release(far_ps);
    if (depth_ps) ID3D10Blob_Release(depth_ps);
    if (root_blob) ID3D10Blob_Release(root_blob);
    if (compiler) FreeLibrary(compiler);
    FreeLibrary(module);
    return result;
}

int main(int argc, char **argv)
{
    const char *dll = argc > 1 ? argv[1] : "d3d12.dll";
    return run_test(dll, DXGI_FORMAT_D32_FLOAT_S8X24_UINT) || run_test(dll, DXGI_FORMAT_D16_UNORM)
            || run_test(dll, DXGI_FORMAT_R32G8X24_TYPELESS);
}
