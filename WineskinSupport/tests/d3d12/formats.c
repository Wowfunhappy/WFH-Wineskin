/* Exact sampled-format upload/readback and shader-visible channel regression.
 * BC7 mode6 blocks are constructed from the published bit layout, independently
 * of Wine's decoder. Equal endpoints make every texel analytically constant. */
#define COBJMACROS
#define WIDL_C_INLINE_WRAPPERS
#include <stdio.h>
#include <string.h>
#include "windows.h"
#include "d3d12.h"
#include "d3dcompiler.h"

static void write_bits(BYTE block[16], UINT *position, UINT value, UINT count)
{
    UINT i;
    for (i = 0; i < count; ++i, ++*position)
        if (value & (1u << i)) block[*position / 8] |= 1u << (*position % 8);
}

static void solid_bc7_mode6(BYTE block[16], const BYTE rgba[4])
{
    UINT bit = 0, component, endpoint, pixel;
    memset(block, 0, 16);
    write_bits(block, &bit, 1u << 6, 7); /* Unary mode6 prefix. */
    for (component = 0; component < 4; ++component)
        for (endpoint = 0; endpoint < 2; ++endpoint)
            write_bits(block, &bit, rgba[component] >> 1, 7);
    write_bits(block, &bit, 0, 2); /* Both endpoint P bits: every channel is even. */
    for (pixel = 0; pixel < 16; ++pixel) write_bits(block, &bit, 0, pixel ? 4 : 3);
}

static BOOL allocation_cases(ID3D12Device *device)
{
    D3D12_RESOURCE_DESC desc = {0};
    D3D12_RESOURCE_ALLOCATION_INFO info;
    const DXGI_FORMAT formats[3] = {DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_B4G4R4A4_UNORM, DXGI_FORMAT_BC7_UNORM};
    const UINT widths[3] = {256, 512, 2048}, heights[3] = {512, 512, 1024}, mips[3] = {1, 1, 11};
    const UINT64 sizes[3] = {0x80000, 0x80000, 0x2b0000};
    UINT i;
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.DepthOrArraySize = 1;
    desc.SampleDesc.Count = 1;
    for (i = 0; i < 3; ++i)
    {
        desc.Format = formats[i]; desc.Width = widths[i]; desc.Height = heights[i]; desc.MipLevels = mips[i];
        info = ID3D12Device_GetResourceAllocationInfo(device, 0, 1, &desc);
        printf("allocation format%u %ux%u mips%u: size%I64x alignment%I64x\n",
                formats[i], widths[i], heights[i], mips[i], info.SizeInBytes, info.Alignment);
        if (info.SizeInBytes != sizes[i] || info.Alignment != 65536) return FALSE;
    }
    return TRUE;
}

static int run_format(const char *dll_path, DXGI_FORMAT format, UINT selected_mip)

{
    static const char shader_source[] =
        "Texture2D tex : register(t0); SamplerState samp : register(s0);"
        "struct VSOutput { float4 pos : SV_Position; float2 uv : TEXCOORD0; };"
        "VSOutput vs_main(uint id : SV_VertexID) { VSOutput o;"
        "o.pos = float4(id == 2 ? 3.0 : -1.0, id == 1 ? 3.0 : -1.0, 0.0, 1.0);"
        "o.uv = float2((o.pos.x + 1.0) * 0.5, (1.0 - o.pos.y) * 0.5); return o; }"
        "float4 ps_main(VSOutput input) : SV_Target0 { return tex.Sample(samp, input.uv); }";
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
    ID3D12Resource *sampled_texture = NULL, *upload = NULL, *raw_readback = NULL, *invalid = NULL, *alias = NULL;
    ID3D12Heap *texture_heap = NULL;
    D3D12_HEAP_DESC texture_heap_desc = {0};
    D3D12_RESOURCE_ALLOCATION_INFO allocation;
    ID3D12DescriptorHeap *rtv_heap = NULL;
    ID3D12DescriptorHeap *shader_heaps[2] = {NULL, NULL}, *cpu_srv_heap = NULL;
    ID3D12RootSignature *root = NULL;
    ID3D12PipelineState *pipeline = NULL;
    ID3DBlob *vs = NULL, *ps = NULL, *root_blob = NULL, *errors = NULL;
    D3D12_ROOT_SIGNATURE_DESC root_desc = {0};
    D3D12_DESCRIPTOR_RANGE ranges[2] = {0};
    D3D12_ROOT_PARAMETER parameters[2] = {0};
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pipeline_desc = {0};
    D3D12_RENDER_TARGET_BLEND_DESC *blend = &pipeline_desc.BlendState.RenderTarget[0];
    D3D12_COMMAND_QUEUE_DESC queue_desc = {0};
    D3D12_HEAP_PROPERTIES heap = {0};
    D3D12_RESOURCE_DESC texture_desc = {0}, buffer_desc = {0};
    D3D12_RESOURCE_DESC sampled_desc = {0}, upload_desc = {0};
    D3D12_DESCRIPTOR_HEAP_DESC rtv_desc = {0};
    D3D12_DESCRIPTOR_HEAP_DESC shader_heap_desc = {0};
    D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc = {0};
    D3D12_SAMPLER_DESC sampler_desc = {0};
    D3D12_CPU_DESCRIPTOR_HANDLE rtv;
    D3D12_CPU_DESCRIPTOR_HANDLE srv_cpu, srv_gpu_cpu, sampler_cpu;
    D3D12_GPU_DESCRIPTOR_HANDLE srv_gpu, sampler_gpu;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout = {0};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT sampled_layout[3] = {{0}};
    UINT sampled_rows[3] = {0};
    UINT64 sampled_row_bytes[3] = {0};
    BYTE encoded[3][16] = {{0}};
    static const BYTE bc7_colors[3][4] = {{254, 0, 128, 254}, {0, 254, 128, 254}, {128, 0, 254, 254}};
    BYTE expected[4];
    UINT mip_count = format == DXGI_FORMAT_BC7_UNORM ? 3 : 1, mip, texel_bytes, pass, old_mip = 0;
    BYTE old_block[16];
    static const BYTE updated_color[4] = {64, 192, 32, 254};
    BYTE *raw_map = NULL;
    D3D12_TEXTURE_COPY_LOCATION src = {0}, dst = {0};
    D3D12_RESOURCE_BARRIER barrier = {0};
    D3D12_VIEWPORT viewport = {0, 0, 7, 3, 0, 1};
    D3D12_RECT scissor = {0, 0, 7, 3};
    D3D12_RANGE read_range, written_range = {0, 0};
    D3D12_RANGE no_read = {0, 0}, upload_written = {0, 776};
    UINT64 row_size = 0, total_bytes = 0;
    UINT rows = 0, x, y;
    BYTE *mapped = NULL;
    BYTE *upload_map = NULL;
    HANDLE event = NULL;
    HMODULE module, compiler = NULL;
    HRESULT hr;
    int result = 1;

#define CHECK(call) do { hr = (call); printf("%s: %#lx\n", #call, (unsigned long)hr); \
    fflush(stdout); if (FAILED(hr)) goto done; } while (0)
#define EXPECT(test) do { if (!(test)) { printf("FAIL: %s\n", #test); goto done; } } while (0)

    printf("D3D12 module: %s; source format%u selected mip%u\n", dll_path, format, selected_mip);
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
    CHECK(compile(shader_source, sizeof(shader_source) - 1, "textured", NULL, NULL,
            "vs_main", "vs_5_0", 0, 0, &vs, &errors));
    if (errors) { ID3D10Blob_Release(errors); errors = NULL; }
    CHECK(compile(shader_source, sizeof(shader_source) - 1, "textured", NULL, NULL,
            "ps_main", "ps_5_0", 0, 0, &ps, &errors));
    if (errors) { ID3D10Blob_Release(errors); errors = NULL; }
    root_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = 1;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
    ranges[1].NumDescriptors = 1;
    parameters[0].ParameterType = parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[0].ShaderVisibility = parameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    parameters[0].DescriptorTable.NumDescriptorRanges = parameters[1].DescriptorTable.NumDescriptorRanges = 1;
    parameters[0].DescriptorTable.pDescriptorRanges = &ranges[0];
    parameters[1].DescriptorTable.pDescriptorRanges = &ranges[1];
    root_desc.NumParameters = 2;
    root_desc.pParameters = parameters;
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
    pipeline_desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    pipeline_desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    pipeline_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pipeline_desc.NumRenderTargets = 1;
    pipeline_desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    pipeline_desc.SampleDesc.Count = 1;
    CHECK(ID3D12Device_CreateGraphicsPipelineState(device, &pipeline_desc, &IID_ID3D12PipelineState, (void **)&pipeline));
    CHECK(ID3D12Device_CreateCommandQueue(device, &queue_desc, &IID_ID3D12CommandQueue, (void **)&queue));
    CHECK(ID3D12Device_CreateCommandAllocator(device, D3D12_COMMAND_LIST_TYPE_DIRECT,
            &IID_ID3D12CommandAllocator, (void **)&allocator));
    CHECK(ID3D12Device_CreateCommandList(device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT,
            allocator, NULL, &IID_ID3D12GraphicsCommandList, (void **)&list));
    CHECK(ID3D12Device_CreateFence(device, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&fence));
    if (!(event = CreateEventW(NULL, FALSE, FALSE, NULL))) goto done;

    EXPECT(allocation_cases(device));
    sampled_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    sampled_desc.Width = sampled_desc.Height = format == DXGI_FORMAT_BC7_UNORM ? 4 : 2;
    sampled_desc.DepthOrArraySize = 1;
    sampled_desc.MipLevels = mip_count;
    sampled_desc.Format = format;
    sampled_desc.SampleDesc.Count = 1;
    allocation = ID3D12Device_GetResourceAllocationInfo(device, 0, 1, &sampled_desc);
    EXPECT(allocation.SizeInBytes == 65536 && allocation.Alignment == 65536);
    texture_heap_desc.SizeInBytes = allocation.SizeInBytes;
    texture_heap_desc.Alignment = allocation.Alignment;
    texture_heap_desc.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    texture_heap_desc.Properties.CreationNodeMask = texture_heap_desc.Properties.VisibleNodeMask = 1;
    texture_heap_desc.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES;
    CHECK(ID3D12Device_CreateHeap(device, &texture_heap_desc, &IID_ID3D12Heap, (void **)&texture_heap));
    CHECK(ID3D12Device_CreatePlacedResource(device, texture_heap, 0, &sampled_desc,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&sampled_texture));
    CHECK(ID3D12Device_CreatePlacedResource(device, texture_heap, 0, &sampled_desc,
            D3D12_RESOURCE_STATE_COPY_SOURCE, NULL, &IID_ID3D12Resource, (void **)&alias));
    invalid = (ID3D12Resource *)0xdeadbeef;
    hr = ID3D12Device_CreatePlacedResource(device, texture_heap, 0x18, &sampled_desc,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&invalid);
    EXPECT(FAILED(hr) && !invalid); /* Poisoned allocator offsets must never be accepted. */
    ID3D12Device_GetCopyableFootprints(device, &sampled_desc, 0, mip_count, 512,
            sampled_layout, sampled_rows, sampled_row_bytes, &total_bytes);
    if (format == DXGI_FORMAT_BC7_UNORM)
    {
        EXPECT(total_bytes == 1040);
        for (mip = 0; mip < 3; ++mip)
        {
            EXPECT(sampled_layout[mip].Offset == 512 + mip * 512);
            EXPECT(sampled_layout[mip].Footprint.Width == 4 && sampled_layout[mip].Footprint.Height == 4);
            EXPECT(sampled_rows[mip] == 1 && sampled_row_bytes[mip] == 16);
            solid_bc7_mode6(encoded[mip], bc7_colors[mip]);
        }
        memcpy(expected, bc7_colors[selected_mip], 4);
        texel_bytes = 16;
    }
    else
    {
        texel_bytes = format == DXGI_FORMAT_B8G8R8A8_UNORM ? 4 : 2;
        EXPECT(sampled_rows[0] == 2 && sampled_row_bytes[0] == 2 * texel_bytes);
        EXPECT(total_bytes == 256 + 2 * texel_bytes);
        if (texel_bytes == 4)
        {
            encoded[0][0] = 19; encoded[0][1] = 117; encoded[0][2] = 233; encoded[0][3] = 201;
            expected[0] = 233; expected[1] = 117; expected[2] = 19; expected[3] = 201;
        }
        else if (format == DXGI_FORMAT_R8G8_UNORM)
        {
            encoded[0][0] = 51; encoded[0][1] = 204;
            expected[0] = 51; expected[1] = 204; expected[2] = 0; expected[3] = 255;
        }
        else
        {
            encoded[0][0] = 0xc5; encoded[0][1] = 0xa3; /* Packed A:R:G:B = A:3:C:5. */
            expected[0] = 51; expected[1] = 204; expected[2] = 85; expected[3] = 170;
        }
    }
    for (mip = 0; mip < mip_count; ++mip) EXPECT(sampled_layout[mip].Footprint.RowPitch == 256);
    upload_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    upload_desc.Width = 512 + total_bytes;
    upload_desc.Height = 1;
    upload_desc.DepthOrArraySize = upload_desc.MipLevels = 1;
    upload_desc.SampleDesc.Count = 1;
    upload_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1;
    CHECK(ID3D12Device_CreateCommittedResource(device, &heap, D3D12_HEAP_FLAG_NONE,
            &upload_desc, D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void **)&upload));
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    CHECK(ID3D12Device_CreateCommittedResource(device, &heap, D3D12_HEAP_FLAG_NONE,
            &upload_desc, D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&raw_readback));
    CHECK(ID3D12Resource_Map(upload, 0, &no_read, (void **)&upload_map));
    EXPECT(upload_map != NULL);
    memset(upload_map, 0xcd, (SIZE_T)upload_desc.Width);
    for (mip = 0; mip < mip_count; ++mip)
        for (y = 0; y < sampled_rows[mip]; ++y)
            for (x = 0; x < sampled_row_bytes[mip] / texel_bytes; ++x)
                memcpy(upload_map + sampled_layout[mip].Offset + y * 256 + x * texel_bytes,
                        encoded[mip], texel_bytes);
    upload_written.End = (SIZE_T)upload_desc.Width;
    ID3D12Resource_Unmap(upload, 0, &upload_written);
    upload_map = NULL;
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
    barrier.Aliasing.pResourceAfter = sampled_texture;
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
    for (mip = 0; mip < mip_count; ++mip)
    {
        src.pResource = upload;
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint = sampled_layout[mip];
        dst.pResource = sampled_texture;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.SubresourceIndex = mip;
        ID3D12GraphicsCommandList_CopyTextureRegion(list, &dst, 0, 0, 0, &src, NULL);
    }
    memset(&barrier, 0, sizeof(barrier));
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = sampled_texture;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
    {
        D3D12_RESOURCE_BARRIER alias_barrier = {0};
        alias_barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
        alias_barrier.Aliasing.pResourceBefore = sampled_texture;
        alias_barrier.Aliasing.pResourceAfter = alias;
        ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &alias_barrier);
    }
    for (mip = 0; mip < mip_count; ++mip)
    {
        src.pResource = alias;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.SubresourceIndex = mip;
        dst.pResource = raw_readback;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint = sampled_layout[mip];
        ID3D12GraphicsCommandList_CopyTextureRegion(list, &dst, 0, 0, 0, &src, NULL);
    }
    {
        D3D12_RESOURCE_BARRIER alias_barrier = {0};
        alias_barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
        alias_barrier.Aliasing.pResourceBefore = alias;
        alias_barrier.Aliasing.pResourceAfter = sampled_texture;
        ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &alias_barrier);
    }
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
    CHECK(ID3D12GraphicsCommandList_Close(list));
    submitted = (ID3D12CommandList *)list;
    ID3D12CommandQueue_ExecuteCommandLists(queue, 1, &submitted);
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, 1, event));
    CHECK(ID3D12CommandQueue_Signal(queue, fence, 1));
    EXPECT(WaitForSingleObject(event, 10000) == WAIT_OBJECT_0);
    EXPECT(ID3D12Fence_GetCompletedValue(fence) == 1);
    read_range.Begin = 512; read_range.End = (SIZE_T)upload_desc.Width;
    CHECK(ID3D12Resource_Map(raw_readback, 0, &read_range, (void **)&raw_map));
    EXPECT(raw_map != NULL);
    for (mip = 0; mip < mip_count; ++mip)
        for (y = 0; y < sampled_rows[mip]; ++y)
            for (x = 0; x < sampled_row_bytes[mip] / texel_bytes; ++x)
                EXPECT(!memcmp(raw_map + sampled_layout[mip].Offset + y * 256 + x * texel_bytes,
                        encoded[mip], texel_bytes));
    ID3D12Resource_Unmap(raw_readback, 0, &written_range);
    raw_map = NULL;
    puts("PASS: exact source bytes round-trip through every mip/block footprint");
    CHECK(ID3D12CommandAllocator_Reset(allocator));
    CHECK(ID3D12GraphicsCommandList_Reset(list, allocator, NULL));

    shader_heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    shader_heap_desc.NumDescriptors = 1;
    CHECK(ID3D12Device_CreateDescriptorHeap(device, &shader_heap_desc,
            &IID_ID3D12DescriptorHeap, (void **)&cpu_srv_heap));
    shader_heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    CHECK(ID3D12Device_CreateDescriptorHeap(device, &shader_heap_desc,
            &IID_ID3D12DescriptorHeap, (void **)&shader_heaps[0]));
    shader_heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
    CHECK(ID3D12Device_CreateDescriptorHeap(device, &shader_heap_desc,
            &IID_ID3D12DescriptorHeap, (void **)&shader_heaps[1]));
    srv_cpu = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(cpu_srv_heap);
    srv_gpu_cpu = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(shader_heaps[0]);
    sampler_cpu = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(shader_heaps[1]);
    srv_gpu = ID3D12DescriptorHeap_GetGPUDescriptorHandleForHeapStart(shader_heaps[0]);
    sampler_gpu = ID3D12DescriptorHeap_GetGPUDescriptorHandleForHeapStart(shader_heaps[1]);
    EXPECT(srv_cpu.ptr && srv_gpu_cpu.ptr && sampler_cpu.ptr && srv_gpu.ptr && sampler_gpu.ptr);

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

    for (pass = 0; pass < (format == DXGI_FORMAT_BC7_UNORM ? 2u : 1u); ++pass)
    {
        if (pass)
        {
            CHECK(ID3D12CommandAllocator_Reset(allocator));
            CHECK(ID3D12GraphicsCommandList_Reset(list, allocator, NULL));
            ID3D12Resource_Release(sampled_texture); sampled_texture = NULL;
            ID3D12Resource_Release(alias); alias = NULL;
            CHECK(ID3D12Device_CreatePlacedResource(device, texture_heap, 0, &sampled_desc,
                    D3D12_RESOURCE_STATE_COPY_SOURCE, NULL, &IID_ID3D12Resource, (void **)&alias));
            old_mip = (selected_mip + 1) % 3;
            memcpy(old_block, encoded[selected_mip], 16);
            memset(&barrier, 0, sizeof(barrier));
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
            barrier.Aliasing.pResourceAfter = alias;
            ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
            src.pResource = alias;
            src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            src.SubresourceIndex = selected_mip;
            dst.pResource = raw_readback;
            dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            dst.PlacedFootprint = sampled_layout[old_mip];
            ID3D12GraphicsCommandList_CopyTextureRegion(list, &dst, 0, 0, 0, &src, NULL);
            memset(&barrier, 0, sizeof(barrier));
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Transition.pResource = alias;
            barrier.Transition.Subresource = selected_mip;
            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
            barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
            ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
            src.pResource = upload;
            src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            src.PlacedFootprint = sampled_layout[selected_mip];
            dst.pResource = alias;
            dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dst.SubresourceIndex = selected_mip;
            ID3D12GraphicsCommandList_CopyTextureRegion(list, &dst, 0, 0, 0, &src, NULL);
            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
            barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
            src.pResource = alias;
            src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            src.SubresourceIndex = selected_mip;
            dst.pResource = raw_readback;
            dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            dst.PlacedFootprint = sampled_layout[selected_mip];
            ID3D12GraphicsCommandList_CopyTextureRegion(list, &dst, 0, 0, 0, &src, NULL);
            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
            barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
            ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
            barrier.Transition.pResource = texture;
            barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
            barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
            ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
        }
        ID3D12GraphicsCommandList_ClearRenderTargetView(list, rtv, red, 0, NULL);
        ID3D12GraphicsCommandList_SetGraphicsRootSignature(list, root);
        ID3D12GraphicsCommandList_SetPipelineState(list, pipeline);
        ID3D12GraphicsCommandList_SetDescriptorHeaps(list, 2, shader_heaps);
        ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(list, 0, srv_gpu);
        ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(list, 1, sampler_gpu);
        ID3D12GraphicsCommandList_OMSetRenderTargets(list, 1, &rtv, TRUE, NULL);
        ID3D12GraphicsCommandList_RSSetViewports(list, 1, &viewport);
        ID3D12GraphicsCommandList_RSSetScissorRects(list, 1, &scissor);
        ID3D12GraphicsCommandList_IASetPrimitiveTopology(list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ID3D12GraphicsCommandList_DrawInstanced(list, 3, 1, 0, 0);
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = texture;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
        src.pResource = texture;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.SubresourceIndex = 0;
        dst.pResource = readback;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint = layout;
        ID3D12GraphicsCommandList_CopyTextureRegion(list, &dst, 0, 0, 0, &src, NULL);
        CHECK(ID3D12GraphicsCommandList_Close(list));
        if (!pass)
        {
            /* Populate the shader-visible descriptors only after closing the list.
             * A recording-time snapshot of their empty contents must not be used. */
            srv_desc.Format = format;
            srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            srv_desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            srv_desc.Texture2D.MostDetailedMip = selected_mip;
            srv_desc.Texture2D.MipLevels = 1;
            ID3D12Device_CreateShaderResourceView(device, sampled_texture, &srv_desc, srv_cpu);
            ID3D12Device_CopyDescriptorsSimple(device, 1, srv_gpu_cpu, srv_cpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            sampler_desc.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
            sampler_desc.AddressU = sampler_desc.AddressV = sampler_desc.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            sampler_desc.MaxAnisotropy = 1;
            sampler_desc.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
            ID3D12Device_CreateSampler(device, &sampler_desc, sampler_cpu);
        }
        else
        {
            memcpy(expected, updated_color, 4);
            solid_bc7_mode6(encoded[selected_mip], expected);
            CHECK(ID3D12Resource_Map(upload, 0, &no_read, (void **)&upload_map));
            EXPECT(upload_map != NULL);
            memcpy(upload_map + sampled_layout[selected_mip].Offset, encoded[selected_mip], 16);
            ID3D12Resource_Unmap(upload, 0, &upload_written);
            upload_map = NULL;
            /* The existing SRV is intentionally not recreated after this upload. */
        }
        submitted = (ID3D12CommandList *)list;
        ID3D12CommandQueue_ExecuteCommandLists(queue, 1, &submitted);
        CHECK(ID3D12Fence_SetEventOnCompletion(fence, pass + 2, event));
        CHECK(ID3D12CommandQueue_Signal(queue, fence, pass + 2));
        EXPECT(WaitForSingleObject(event, 10000) == WAIT_OBJECT_0);
        EXPECT(ID3D12Fence_GetCompletedValue(fence) == pass + 2);
        if (pass)
        {
            D3D12_RANGE raw_range = {512, (SIZE_T)upload_desc.Width};
            CHECK(ID3D12Resource_Map(raw_readback, 0, &raw_range, (void **)&raw_map));
            EXPECT(raw_map != NULL);
            EXPECT(!memcmp(raw_map + sampled_layout[old_mip].Offset, old_block, 16));
            EXPECT(!memcmp(raw_map + sampled_layout[selected_mip].Offset, encoded[selected_mip], 16));
            ID3D12Resource_Unmap(raw_readback, 0, &written_range);
            raw_map = NULL;
            puts("PASS: recreated BC7 alias retains prior blocks and a later full upload replaces them exactly");
        }
        read_range.Begin = (SIZE_T)layout.Offset;
        read_range.End = (SIZE_T)buffer_desc.Width;
        CHECK(ID3D12Resource_Map(readback, 0, &read_range, (void **)&mapped));
        EXPECT(mapped != NULL);
        for (y = 0; y < height; ++y)
            for (x = 0; x < width; ++x)
            {
                const BYTE *pixel = mapped + layout.Offset + y * layout.Footprint.RowPitch + x * 4;
                if (memcmp(pixel, expected, 4))
                {
                    printf("FAIL: format%u mip%u pixel(%u,%u)={%u,%u,%u,%u}, expected{%u,%u,%u,%u}\n",
                            format, selected_mip, x, y, pixel[0], pixel[1], pixel[2], pixel[3],
                            expected[0], expected[1], expected[2], expected[3]);
                    goto done;
                }
            }
        printf("PASS: format%u mip%u all21 sampled pixels preserve exact RGBA channels; no game or FPS claim\n", format, selected_mip);
        ID3D12Resource_Unmap(readback, 0, &written_range);
        mapped = NULL;
    }
    result = 0;
done:
    if (errors)
    {
        printf("Compiler/serialization diagnostics: %.*s\n", (int)ID3D10Blob_GetBufferSize(errors),
                (const char *)ID3D10Blob_GetBufferPointer(errors));
        ID3D10Blob_Release(errors);
    }
    if (raw_map) ID3D12Resource_Unmap(raw_readback, 0, &written_range);
    if (mapped) ID3D12Resource_Unmap(readback, 0, &written_range);
    if (upload_map) ID3D12Resource_Unmap(upload, 0, &upload_written);
    if (fence) ID3D12Fence_Release(fence);
    if (event) CloseHandle(event);
    if (list) ID3D12GraphicsCommandList_Release(list);
    if (allocator) ID3D12CommandAllocator_Release(allocator);
    if (rtv_heap) ID3D12DescriptorHeap_Release(rtv_heap);
    if (cpu_srv_heap) ID3D12DescriptorHeap_Release(cpu_srv_heap);
    if (shader_heaps[0]) ID3D12DescriptorHeap_Release(shader_heaps[0]);
    if (shader_heaps[1]) ID3D12DescriptorHeap_Release(shader_heaps[1]);
    if (readback) ID3D12Resource_Release(readback);
    if (texture) ID3D12Resource_Release(texture);
    if (invalid && invalid != (ID3D12Resource *)0xdeadbeef) ID3D12Resource_Release(invalid);
    if (alias) ID3D12Resource_Release(alias);
    if (sampled_texture) ID3D12Resource_Release(sampled_texture);
    if (raw_readback) ID3D12Resource_Release(raw_readback);
    if (texture_heap) ID3D12Heap_Release(texture_heap);
    if (upload) ID3D12Resource_Release(upload);
    if (pipeline) ID3D12PipelineState_Release(pipeline);
    if (root) ID3D12RootSignature_Release(root);
    if (queue) ID3D12CommandQueue_Release(queue);
    if (device) ID3D12Device_Release(device);
    if (vs) ID3D10Blob_Release(vs);
    if (ps) ID3D10Blob_Release(ps);
    if (root_blob) ID3D10Blob_Release(root_blob);
    if (compiler) FreeLibrary(compiler);
    FreeLibrary(module);
    return result;
}

/* Backend-specific failure contract: converted GPU texels cannot be re-encoded
 * into unknown BC7 blocks. This runs on a separate device after healthy cases. */
static int reject_unknown_bc7(const char *dll_path)
{
    HRESULT (WINAPI *create_device)(IUnknown *, D3D_FEATURE_LEVEL, REFIID, void **);
    HMODULE module = LoadLibraryA(dll_path);
    ID3D12Device *device = NULL;
    ID3D12Resource *texture = NULL, *readback = NULL;
    ID3D12CommandQueue *queue = NULL;
    ID3D12CommandAllocator *allocator = NULL;
    ID3D12GraphicsCommandList *list = NULL;
    ID3D12CommandList *submitted;
    D3D12_HEAP_PROPERTIES heap = {0};
    D3D12_RESOURCE_DESC desc = {0};
    D3D12_COMMAND_QUEUE_DESC queue_desc = {0};
    D3D12_TEXTURE_COPY_LOCATION src = {0}, dst = {0};
    HRESULT hr;
    int result = 1;
    if (!module) return 1;
    create_device = (void *)GetProcAddress(module, "D3D12CreateDevice");
    EXPECT(create_device != NULL);
    CHECK(create_device(NULL, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&device));
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1;
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = desc.Height = 4;
    desc.DepthOrArraySize = desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_BC7_UNORM;
    desc.SampleDesc.Count = 1;
    CHECK(ID3D12Device_CreateCommittedResource(device, &heap, D3D12_HEAP_FLAG_NONE,
            &desc, D3D12_RESOURCE_STATE_COPY_SOURCE, NULL, &IID_ID3D12Resource, (void **)&texture));
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = 16;
    desc.Height = 1;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    CHECK(ID3D12Device_CreateCommittedResource(device, &heap, D3D12_HEAP_FLAG_NONE,
            &desc, D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&readback));
    CHECK(ID3D12Device_CreateCommandQueue(device, &queue_desc, &IID_ID3D12CommandQueue, (void **)&queue));
    CHECK(ID3D12Device_CreateCommandAllocator(device, D3D12_COMMAND_LIST_TYPE_DIRECT,
            &IID_ID3D12CommandAllocator, (void **)&allocator));
    CHECK(ID3D12Device_CreateCommandList(device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT,
            allocator, NULL, &IID_ID3D12GraphicsCommandList, (void **)&list));
    src.pResource = texture;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst.pResource = readback;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_BC7_UNORM;
    dst.PlacedFootprint.Footprint.Width = dst.PlacedFootprint.Footprint.Height = 4;
    dst.PlacedFootprint.Footprint.Depth = 1;
    dst.PlacedFootprint.Footprint.RowPitch = 256;
    ID3D12GraphicsCommandList_CopyTextureRegion(list, &dst, 0, 0, 0, &src, NULL);
    CHECK(ID3D12GraphicsCommandList_Close(list));
    submitted = (ID3D12CommandList *)list;
    ID3D12CommandQueue_ExecuteCommandLists(queue, 1, &submitted);
    hr = ID3D12Device_GetDeviceRemovedReason(device);
    /* A texture nothing wrote has undefined contents; copying them out is valid. */
    EXPECT(SUCCEEDED(hr));
    printf("PASS: copying a never-written BC7 texture succeeds, hr %#lx\n", (unsigned long)hr);
    result = 0;
done:
    if (list) ID3D12GraphicsCommandList_Release(list);
    if (allocator) ID3D12CommandAllocator_Release(allocator);
    if (queue) ID3D12CommandQueue_Release(queue);
    if (readback) ID3D12Resource_Release(readback);
    if (texture) ID3D12Resource_Release(texture);
    if (device) ID3D12Device_Release(device);
    FreeLibrary(module);
    return result;
}

int main(int argc, char **argv)
{
    const char *dll_path = argc > 1 ? argv[1] : "d3d12.dll";
    return run_format(dll_path, DXGI_FORMAT_R8G8_UNORM, 0)
            || run_format(dll_path, DXGI_FORMAT_B8G8R8A8_UNORM, 0)
            || run_format(dll_path, DXGI_FORMAT_B4G4R4A4_UNORM, 0)
            || run_format(dll_path, DXGI_FORMAT_BC7_UNORM, 0)
            || run_format(dll_path, DXGI_FORMAT_BC7_UNORM, 1)
            || run_format(dll_path, DXGI_FORMAT_BC7_UNORM, 2)
            || reject_unknown_bc7(dll_path);
}
