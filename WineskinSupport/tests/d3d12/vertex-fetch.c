/* Actual Penny VS38: uniform array-load descriptors with vertex-varying coordinates.
 * User-provided shader bytes are loaded by fingerprint, never embedded here. */
#define COBJMACROS
#define WIDL_C_INLINE_WRAPPERS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "windows.h"
#include "d3d12.h"
#include "d3dcompiler.h"


typedef HRESULT (WINAPI *create_blob_fn)(SIZE_T, ID3DBlob **);

static HRESULT load_shader(const char *path, UINT64 wanted, create_blob_fn create_blob, ID3DBlob **out)
{
    FILE *file = fopen(path, "rb");
    BYTE *data;
    SIZE_T offset, i;
    long size;
    UINT length;
    UINT64 hash;
    HRESULT hr = E_FAIL;
    *out = NULL;
    if (!file) { printf("Cannot open shader fixture executable: %s\n", path); return E_FAIL; }
    if (fseek(file, 0, SEEK_END) || (size = ftell(file)) < 32 || size > 128 * 1024 * 1024)
    { fclose(file); return E_INVALIDARG; }
    rewind(file);
    if (!(data = malloc(size))) { fclose(file); return E_OUTOFMEMORY; }
    if (fread(data, 1, size, file) != (SIZE_T)size) { free(data); fclose(file); return E_FAIL; }
    fclose(file);
    for (offset = 0; offset + 32 <= (SIZE_T)size; ++offset)
    {
        if (memcmp(data + offset, "DXBC", 4)) continue;
        memcpy(&length, data + offset + 24, sizeof(length));
        if (length < 32 || length > (SIZE_T)size - offset) continue;
        hash = 14695981039346656037ull;
        for (i = 0; i < length; ++i) hash = (hash ^ data[offset + i]) * 1099511628211ull;
        if (hash != wanted) continue;
        if (SUCCEEDED(hr = create_blob(length, out)))
            memcpy(ID3D10Blob_GetBufferPointer(*out), data + offset, length);
        break;
    }
    free(data);
    if (FAILED(hr)) printf("Missing shader fingerprint %llx in %s\n", (unsigned long long)wanted, path);
    return hr;
}

struct vertex
{
    FLOAT position[3];
    UINT bgra;
    FLOAT uv[4];
    SHORT normal[4];
    BYTE padding[8], joint_weight[4], joint_index[4];
    USHORT id[4];
};

static void identity_blocks(FLOAT *data, UINT blocks)
{
    UINT block, row;
    memset(data, 0, blocks * 16 * sizeof(*data));
    for (block = 0; block < blocks; ++block)
        for (row = 0; row < 4; ++row) data[block * 16 + row * 4 + row] = 1.0f;
}

static int run_test(const char *dll_path, const char *game, BOOL gpu_geometry)
{
    static const char *pass_names[3] =
    {
        "morph disabled with invalid descriptors",
        "morph count zero with invalid descriptors",
        "two uniform VS array loads after late CB rewrite",
    };
    const FLOAT clear_color[4] = {0, 0, 0, 1};
    const UINT width = 8, height = 4;
    HRESULT (WINAPI *create_device)(IUnknown *, D3D_FEATURE_LEVEL, REFIID, void **);
    HRESULT (WINAPI *serialize_root)(const D3D12_ROOT_SIGNATURE_DESC *, D3D_ROOT_SIGNATURE_VERSION,
            ID3DBlob **, ID3DBlob **);
    create_blob_fn create_blob;
    ID3D12Device *device = NULL;
    ID3D12CommandQueue *queue = NULL;
    ID3D12CommandAllocator *allocator = NULL;
    ID3D12GraphicsCommandList *list = NULL;
    ID3D12CommandList *submitted;
    ID3D12Fence *fence = NULL;
    ID3D12Resource *texture = NULL, *readback = NULL;
    ID3D12Resource *sampled_texture[2] = {NULL}, *upload = NULL, *geometry = NULL, *gpu_buffer = NULL;
    ID3D12Resource *constants = NULL;
    BYTE *constants_map = NULL;
    BYTE *geometry_map = NULL;
    struct vertex *vertices;
    USHORT *indices;
    UINT i, j, pass, srv_stride, sampler_stride;
    UINT *cb3;
    FLOAT weight = 1.0f;
    UINT root_values[8] = {0};
    const USHORT pattern[6] = {0, 1, 2, 2, 1, 3};
    D3D12_VERTEX_BUFFER_VIEW vb;
    D3D12_INDEX_BUFFER_VIEW ib;
    D3D12_RESOURCE_DESC geometry_desc, constants_desc;
    D3D12_INPUT_ELEMENT_DESC elements[8] =
    {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"NORMAL", 0, DXGI_FORMAT_R16G16B16A16_SNORM, 0, 32, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"JOINT_WEIGHT", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 48, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"JOINT_INDEX", 0, DXGI_FORMAT_R8G8B8A8_UINT, 0, 52, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"ID_VALUE", 0, DXGI_FORMAT_R16G16B16A16_UINT, 0, 56, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"SV_VertexID", 0, DXGI_FORMAT_R32_UINT, 0, D3D12_APPEND_ALIGNED_ELEMENT,
                D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    };
    ID3D12DescriptorHeap *rtv_heap = NULL;
    ID3D12DescriptorHeap *shader_heaps[2] = {NULL, NULL};
    ID3D12RootSignature *root = NULL;
    ID3D12PipelineState *pipeline = NULL;
    ID3DBlob *vs = NULL, *ps = NULL, *root_blob = NULL, *errors = NULL;
    D3D12_ROOT_SIGNATURE_DESC root_desc = {0};
    D3D12_DESCRIPTOR_RANGE srv_ranges[4] = {{0}}, sampler_ranges[2] = {{0}};
    D3D12_ROOT_PARAMETER parameters[8] = {{0}};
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
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT sampled_layout[2] = {{0}};
    D3D12_TEXTURE_COPY_LOCATION src = {0}, dst = {0};
    D3D12_RESOURCE_BARRIER barrier = {0};
    D3D12_VIEWPORT viewport = {0, 0, 8, 4, 0, 1};
    D3D12_RECT scissor = {0, 0, 8, 4};
    D3D12_RANGE read_range, written_range = {0, 0};
    D3D12_RANGE no_read = {0, 0}, upload_written = {0, 776};
    UINT64 row_size = 0, total_bytes = 0;
    UINT rows = 0, x, y;
    BYTE *mapped = NULL;
    BYTE *upload_map = NULL;
    HANDLE event = NULL;
    HMODULE module = NULL, compiler = NULL;
    HRESULT hr;
    int result = 1;

#define CHECK(call) do { hr = (call); printf("%s: %#lx\n", #call, (unsigned long)hr); \
    fflush(stdout); if (FAILED(hr)) goto done; } while (0)
#define EXPECT(test) do { if (!(test)) { printf("FAIL: %s\n", #test); goto done; } } while (0)

    printf("D3D12 module: %s; VS38 geometry storage: %s\n", dll_path, gpu_geometry ? "GPU" : "upload");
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
    create_blob = (void *)GetProcAddress(compiler, "D3DCreateBlob");
    EXPECT(create_blob != NULL);
    CHECK(load_shader(game, 0x086b4557e3164fceull, create_blob, &vs));
    CHECK(load_shader(game, 0xe429f726714e96faull, create_blob, &ps));
    parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameters[0].Constants.Num32BitValues = 8;
    for (i = 1; i < 6; ++i)
    {
        parameters[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        parameters[i].Descriptor.ShaderRegister = i;
    }
    parameters[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    for (i = 0; i < 4; ++i)
    {
        srv_ranges[i].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srv_ranges[i].NumDescriptors = 256;
        srv_ranges[i].RegisterSpace = i;
    }
    for (i = 0; i < 2; ++i)
    {
        sampler_ranges[i].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
        sampler_ranges[i].NumDescriptors = 256;
        sampler_ranges[i].RegisterSpace = i;
    }
    parameters[6].ParameterType = parameters[7].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[6].DescriptorTable.NumDescriptorRanges = 4;
    parameters[6].DescriptorTable.pDescriptorRanges = srv_ranges;
    parameters[7].DescriptorTable.NumDescriptorRanges = 2;
    parameters[7].DescriptorTable.pDescriptorRanges = sampler_ranges;
    root_desc.NumParameters = 8;
    root_desc.pParameters = parameters;
    root_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT
            | D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS
            | D3D12_ROOT_SIGNATURE_FLAG_DENY_DOMAIN_SHADER_ROOT_ACCESS;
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
    pipeline_desc.DSVFormat = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    pipeline_desc.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFF;
    pipeline_desc.InputLayout.NumElements = 8;
    pipeline_desc.InputLayout.pInputElementDescs = elements;
    /* These fields are inactive for a one-target PSO with no stream output. */
    pipeline_desc.BlendState.RenderTarget[1].LogicOpEnable = TRUE;
    pipeline_desc.BlendState.RenderTarget[1].SrcBlend = (D3D12_BLEND)~0u;
    pipeline_desc.StreamOutput.RasterizedStream = D3D12_SO_NO_RASTERIZED_STREAM;
    CHECK(ID3D12Device_CreateGraphicsPipelineState(device, &pipeline_desc, &IID_ID3D12PipelineState, (void **)&pipeline));
    CHECK(ID3D12Device_CreateCommandQueue(device, &queue_desc, &IID_ID3D12CommandQueue, (void **)&queue));
    CHECK(ID3D12Device_CreateCommandAllocator(device, D3D12_COMMAND_LIST_TYPE_DIRECT,
            &IID_ID3D12CommandAllocator, (void **)&allocator));
    CHECK(ID3D12Device_CreateCommandList(device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT,
            allocator, NULL, &IID_ID3D12GraphicsCommandList, (void **)&list));
    CHECK(ID3D12Device_CreateFence(device, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&fence));
    if (!(event = CreateEventW(NULL, FALSE, FALSE, NULL))) goto done;

    /* Fixture-only RGBA8 deltas: these do not infer the game's morph format.
     * Only layer1,row1,columns1..4 are nonzero, exercising SV_VertexID coords. */
    sampled_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    sampled_desc.Width = 256;
    sampled_desc.Height = 2;
    sampled_desc.DepthOrArraySize = 2;
    sampled_desc.MipLevels = 1;
    sampled_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sampled_desc.SampleDesc.Count = 1;
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1;
    for (i = 0; i < 2; ++i)
        CHECK(ID3D12Device_CreateCommittedResource(device, &heap, D3D12_HEAP_FLAG_NONE,
                &sampled_desc, D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&sampled_texture[i]));
    ID3D12Device_GetCopyableFootprints(device, &sampled_desc, 0, 2, 0, sampled_layout, NULL, NULL, &total_bytes);
    EXPECT(sampled_layout[0].Offset == 0 && sampled_layout[1].Offset == 2048);
    EXPECT(sampled_layout[0].Footprint.RowPitch == 1024 && total_bytes == 4096);
    upload_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    upload_desc.Width = 8192;
    upload_written.End = 8192;
    upload_desc.Height = 1;
    upload_desc.DepthOrArraySize = upload_desc.MipLevels = 1;
    upload_desc.SampleDesc.Count = 1;
    upload_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    CHECK(ID3D12Device_CreateCommittedResource(device, &heap, D3D12_HEAP_FLAG_NONE,
            &upload_desc, D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void **)&upload));
    CHECK(ID3D12Resource_Map(upload, 0, &no_read, (void **)&upload_map));
    EXPECT(upload_map != NULL);
    memset(upload_map, 0, 8192);
    for (i = 0; i < 2; ++i)
    {
        for (x = 1; x <= 4; ++x)
        {
            BYTE *pixel = upload_map + i * 4096 + sampled_layout[1].Offset + 1024 + x * 4;
            pixel[0] = 255; /* Position +X, normal +X. */
            pixel[1] = i ? 255 : 0; /* Only normal additionally gets +Y. */
            pixel[3] = 255;
        }
        for (j = 0; j < 2; ++j)
        {
            src.pResource = upload;
            src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            src.PlacedFootprint = sampled_layout[j];
            src.PlacedFootprint.Offset += i * 4096;
            dst.pResource = sampled_texture[i];
            dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dst.SubresourceIndex = j;
            ID3D12GraphicsCommandList_CopyTextureRegion(list, &dst, 0, 0, 0, &src, NULL);
        }
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = sampled_texture[i];
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
    }
    ID3D12Resource_Unmap(upload, 0, &upload_written);
    upload_map = NULL;
    CHECK(ID3D12GraphicsCommandList_Close(list));
    submitted = (ID3D12CommandList *)list;
    ID3D12CommandQueue_ExecuteCommandLists(queue, 1, &submitted);
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, 1, event));
    CHECK(ID3D12CommandQueue_Signal(queue, fence, 1));
    EXPECT(WaitForSingleObject(event, 10000) == WAIT_OBJECT_0);
    EXPECT(ID3D12Fence_GetCompletedValue(fence) == 1);
    CHECK(ID3D12CommandAllocator_Reset(allocator));
    CHECK(ID3D12GraphicsCommandList_Reset(list, allocator, NULL));

    shader_heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    shader_heap_desc.NumDescriptors = 256;
    shader_heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    CHECK(ID3D12Device_CreateDescriptorHeap(device, &shader_heap_desc,
            &IID_ID3D12DescriptorHeap, (void **)&shader_heaps[0]));
    shader_heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
    CHECK(ID3D12Device_CreateDescriptorHeap(device, &shader_heap_desc,
            &IID_ID3D12DescriptorHeap, (void **)&shader_heaps[1]));
    srv_gpu_cpu = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(shader_heaps[0]);
    sampler_cpu = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(shader_heaps[1]);
    srv_gpu = ID3D12DescriptorHeap_GetGPUDescriptorHandleForHeapStart(shader_heaps[0]);
    sampler_gpu = ID3D12DescriptorHeap_GetGPUDescriptorHandleForHeapStart(shader_heaps[1]);
    EXPECT(srv_gpu_cpu.ptr && sampler_cpu.ptr && srv_gpu.ptr && sampler_gpu.ptr);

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
    EXPECT(rows == height && row_size == width * 4 && total_bytes == 800);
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

    EXPECT(sizeof(struct vertex) == 64);
    EXPECT(FIELD_OFFSET(struct vertex, normal) == 32 && FIELD_OFFSET(struct vertex, joint_weight) == 48);
    EXPECT(FIELD_OFFSET(struct vertex, joint_index) == 52 && FIELD_OFFSET(struct vertex, id) == 56);
    geometry_desc = buffer_desc;
    geometry_desc.Width = 32768;
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    CHECK(ID3D12Device_CreateCommittedResource(device, &heap, D3D12_HEAP_FLAG_NONE, &geometry_desc,
            D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void **)&geometry));
    CHECK(ID3D12Resource_Map(geometry, 0, &no_read, (void **)&geometry_map));
    EXPECT(geometry_map != NULL);
    memset(geometry_map, 0, 32768);
    constants_desc = geometry_desc;
    constants_desc.Width = 512 + 16384;
    CHECK(ID3D12Device_CreateCommittedResource(device, &heap, D3D12_HEAP_FLAG_NONE, &constants_desc,
            D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void **)&constants));
    CHECK(ID3D12Resource_Map(constants, 0, &no_read, (void **)&constants_map));
    EXPECT(constants_map != NULL);
    memset(constants_map, 0, (SIZE_T)constants_desc.Width);
    if (gpu_geometry)
    {
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        CHECK(ID3D12Device_CreateCommittedResource(device, &heap, D3D12_HEAP_FLAG_NONE, &geometry_desc,
                D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&gpu_buffer));
    }
    for (pass = 0; pass < 3; ++pass)
    {
        printf("Recording VS38 pass %u: %s\n", pass + 1, pass_names[pass]);
        if (pass)
        {
            CHECK(ID3D12CommandAllocator_Reset(allocator));
            CHECK(ID3D12GraphicsCommandList_Reset(list, allocator, NULL));
            memset(&barrier, 0, sizeof(barrier));
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Transition.pResource = texture;
            barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
            barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
            ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
        }
        if (gpu_geometry)
        {
            memset(&barrier, 0, sizeof(barrier));
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Transition.pResource = gpu_buffer;
            barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            if (pass)
            {
                barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_INDEX_BUFFER;
                barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
                ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
            }
            ID3D12GraphicsCommandList_CopyBufferRegion(list, gpu_buffer, 0, geometry, 0, 32768);
            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
            barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_INDEX_BUFFER;
            ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
        }
        vb.BufferLocation = ID3D12Resource_GetGPUVirtualAddress(gpu_buffer ? gpu_buffer : geometry);
        vb.SizeInBytes = 261 * sizeof(struct vertex);
        vb.StrideInBytes = sizeof(struct vertex);
        ib.BufferLocation = ID3D12Resource_GetGPUVirtualAddress(gpu_buffer ? gpu_buffer : geometry) + 16896;
        ib.SizeInBytes = 6 * sizeof(USHORT);
        ib.Format = DXGI_FORMAT_R16_UINT;
        ID3D12GraphicsCommandList_ClearRenderTargetView(list, rtv, clear_color, 0, NULL);
        ID3D12GraphicsCommandList_SetGraphicsRootSignature(list, root);
        ID3D12GraphicsCommandList_SetPipelineState(list, pipeline);
        ID3D12GraphicsCommandList_SetDescriptorHeaps(list, 2, shader_heaps);
        ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(list, 6, srv_gpu);
        ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(list, 7, sampler_gpu);
        ID3D12GraphicsCommandList_OMSetRenderTargets(list, 1, &rtv, TRUE, NULL);
        ID3D12GraphicsCommandList_RSSetViewports(list, 1, &viewport);
        ID3D12GraphicsCommandList_RSSetScissorRects(list, 1, &scissor);
        ID3D12GraphicsCommandList_IASetPrimitiveTopology(list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        root_values[0] = pass ? 0x21 : 0x20; /* Morph bit0; PS lighting bit5; PS sampling bit4 remains clear. */
        ID3D12GraphicsCommandList_SetGraphicsRoot32BitConstants(list, 0, 8, root_values, 0);
        ID3D12GraphicsCommandList_SetGraphicsRootConstantBufferView(list, 1,
                ID3D12Resource_GetGPUVirtualAddress(constants));
        ID3D12GraphicsCommandList_SetGraphicsRootConstantBufferView(list, 2,
                ID3D12Resource_GetGPUVirtualAddress(constants) + 256);
        ID3D12GraphicsCommandList_SetGraphicsRootConstantBufferView(list, 3,
                ID3D12Resource_GetGPUVirtualAddress(constants) + 512);
        ID3D12GraphicsCommandList_IASetVertexBuffers(list, 0, 1, &vb);
        ID3D12GraphicsCommandList_IASetIndexBuffer(list, &ib);
        ID3D12GraphicsCommandList_DrawIndexedInstanced(list, 6, 1, 0, 0, 0);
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
        /* The prior pass's CB data is deliberately still present while Close
         * runs. Rewrite descriptors/count/layer/weights only after recording. */
        vertices = (struct vertex *)geometry_map;
        indices = (USHORT *)(geometry_map + 16896);
        for (j = 0; j < 4; ++j)
        {
            struct vertex *v = &vertices[257 + j];
            memset(v, 0, sizeof(*v));
            v->position[0] = j >= 2 ? 0.0f : -1.0f;
            v->position[1] = (j & 1) ? 1.0f : -1.0f;
            v->bgra = 0xff00ff00u;
            v->uv[0] = v->uv[1] = 0.5f;
            v->normal[0] = -32767; /* -X; morph normal delta(+1,+1,0) makes +Y. */
        }
        for (j = 0; j < 6; ++j) indices[j] = 257 + pattern[j];
        identity_blocks((FLOAT *)constants_map, 2);
        ((FLOAT *)constants_map)[32] = 1.0f; /* b1[8].xyz light +X, paired PS needs144 bytes. */
        ((FLOAT *)constants_map)[33] = ((FLOAT *)constants_map)[34] = 0.0f;
        identity_blocks((FLOAT *)(constants_map + 256), 3);
        cb3 = (UINT *)(constants_map + 512);
        memset(cb3, 0, 16384);
        cb3[0] = pass == 1 ? 0 : 1;
        cb3[1] = pass == 2 ? 1 : ~0u;
        cb3[5] = pass == 2 ? 2 : ~0u;
        cb3[2] = 1; /* Array layer1; layer0 has only zero deltas. */
        memcpy(&cb3[3], &weight, sizeof(weight));
        if (pass == 2)
        {
            srv_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
            srv_desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            srv_desc.Texture2DArray.MipLevels = 1;
            srv_desc.Texture2DArray.ArraySize = 2;
            srv_stride = ID3D12Device_GetDescriptorHandleIncrementSize(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            for (i = 0; i < 2; ++i)
            {
                srv_cpu.ptr = srv_gpu_cpu.ptr + (i + 1) * srv_stride;
                ID3D12Device_CreateShaderResourceView(device, sampled_texture[i], &srv_desc, srv_cpu);
            }
        }
        /* VS texture loads have no sampler; PS sampling is disabled and flat
         * ID0. Keep VS descriptor entries1/2 uninitialized in both guard tests. */
        sampler_desc.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
        sampler_desc.AddressU = sampler_desc.AddressV = sampler_desc.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler_desc.MaxAnisotropy = 1;
        sampler_desc.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        sampler_stride = ID3D12Device_GetDescriptorHandleIncrementSize(device, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
        for (i = 0; i < 256; ++i)
        {
            D3D12_CPU_DESCRIPTOR_HANDLE sh = {sampler_cpu.ptr + i * sampler_stride};
            ID3D12Device_CreateSampler(device, &sampler_desc, sh);
        }
        submitted = (ID3D12CommandList *)list;
        ID3D12CommandQueue_ExecuteCommandLists(queue, 1, &submitted);
        CHECK(ID3D12Fence_SetEventOnCompletion(fence, pass + 2, event));
        CHECK(ID3D12CommandQueue_Signal(queue, fence, pass + 2));
        EXPECT(WaitForSingleObject(event, 10000) == WAIT_OBJECT_0);
        EXPECT(ID3D12Fence_GetCompletedValue(fence) == pass + 2);
        read_range.Begin = (SIZE_T)layout.Offset;
        read_range.End = (SIZE_T)buffer_desc.Width;
        CHECK(ID3D12Resource_Map(readback, 0, &read_range, (void **)&mapped));
        EXPECT(mapped != NULL);
        for (y = 0; y < height; ++y)
            for (x = 0; x < width; ++x)
            {
                const BYTE *pixel = mapped + layout.Offset + y * layout.Footprint.RowPitch + x * 4;
                BOOL covered = pass == 2 ? x >= 4 : x < 4;
                BYTE expected_green = covered ? (pass == 2 ? 128 : 255) : 0;
                UINT tolerance = covered && pass == 2 ? 1 : 0;
                if (pixel[0] || pixel[2] || pixel[3] != 255
                        || abs((int)pixel[1] - expected_green) > (int)tolerance)
                {
                    printf("FAIL: VS38 pass %u pixel (%u,%u)={%u,%u,%u,%u}, expected {0,%u,0,255} tolerance%u\n",
                            pass + 1, x, y, pixel[0], pixel[1], pixel[2], pixel[3], expected_green, tolerance);
                    goto done;
                }
            }
        ID3D12Resource_Unmap(readback, 0, &written_range);
        mapped = NULL;
        printf("PASS: VS38 pass %u %s (all32 pixels; %s geometry)\n", pass + 1, pass_names[pass],
                gpu_geometry ? "GPU" : "upload");
    }
    puts("PASS: actual Penny VS38 uniform array loads, coordinates and guards; no game frame-rate claim");
    result = 0;
done:
    if (errors)
    {
        printf("Compiler/serialization diagnostics: %.*s\n", (int)ID3D10Blob_GetBufferSize(errors),
                (const char *)ID3D10Blob_GetBufferPointer(errors));
        ID3D10Blob_Release(errors);
    }
    if (mapped) ID3D12Resource_Unmap(readback, 0, &written_range);
    if (upload_map) ID3D12Resource_Unmap(upload, 0, &upload_written);
    if (fence) ID3D12Fence_Release(fence);
    if (event) CloseHandle(event);
    if (list) ID3D12GraphicsCommandList_Release(list);
    if (allocator) ID3D12CommandAllocator_Release(allocator);
    if (rtv_heap) ID3D12DescriptorHeap_Release(rtv_heap);
    if (shader_heaps[0]) ID3D12DescriptorHeap_Release(shader_heaps[0]);
    if (shader_heaps[1]) ID3D12DescriptorHeap_Release(shader_heaps[1]);
    if (readback) ID3D12Resource_Release(readback);
    if (texture) ID3D12Resource_Release(texture);
    for (i = 0; i < 2; ++i) if (sampled_texture[i]) ID3D12Resource_Release(sampled_texture[i]);
    if (constants_map) ID3D12Resource_Unmap(constants, 0, NULL);
    if (constants) ID3D12Resource_Release(constants);
    if (geometry_map) ID3D12Resource_Unmap(geometry, 0, NULL);
    if (geometry) ID3D12Resource_Release(geometry);
    if (gpu_buffer) ID3D12Resource_Release(gpu_buffer);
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

int main(int argc, char **argv)
{
    const char *dll = argc > 1 ? argv[1] : "d3d12.dll";
    const char *game = argc > 2 ? argv[2] : "Z:/Users/Jonathan/WineskinTests/games/PennysBigBreakaway/Penny's Big Breakaway/PennysBigBreakaway.exe";
    return run_test(dll, game, FALSE) || run_test(dll, game, TRUE);
}
