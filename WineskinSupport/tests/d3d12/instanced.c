/* Actual Penny instanced shader: preserve SV_InstanceID and per-instance matrices.
 * Shader bytes are loaded from the user executable, never embedded here. */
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

struct vertex { FLOAT position[3]; BYTE padding[44]; USHORT id[4]; };

static void identity(FLOAT *matrix)
{
    UINT i;
    memset(matrix, 0, 16 * sizeof(*matrix));
    for (i = 0; i < 4; ++i) matrix[i * 4 + i] = 1.0f;
}

static int run_test(const char *dll, const char *game, BOOL gpu)
{
    HRESULT (WINAPI *create_device)(IUnknown *, D3D_FEATURE_LEVEL, REFIID, void **);
    HRESULT (WINAPI *serialize_root)(const D3D12_ROOT_SIGNATURE_DESC *, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob **, ID3DBlob **);
    create_blob_fn create_blob;
    HMODULE module = NULL, compiler = NULL;
    ID3D12Device *device = NULL;
    ID3D12RootSignature *root = NULL;
    ID3D12PipelineState *pipeline = NULL;
    ID3D12CommandQueue *queue = NULL;
    ID3D12CommandAllocator *allocator = NULL;
    ID3D12GraphicsCommandList *list = NULL;
    ID3D12CommandList *submitted;
    ID3D12Fence *fence = NULL;
    ID3D12Resource *target = NULL, *readback = NULL, *geometry = NULL, *gpu_geometry = NULL, *constants = NULL;
    ID3D12DescriptorHeap *rtv_heap = NULL, *heaps[2] = {NULL, NULL};
    ID3DBlob *vs = NULL, *ps = NULL, *root_blob = NULL, *errors = NULL;
    D3D12_ROOT_PARAMETER params[8] = {{0}};
    D3D12_DESCRIPTOR_RANGE srv[4] = {{0}}, sampler[2] = {{0}};
    D3D12_ROOT_SIGNATURE_DESC root_desc = {0};
    D3D12_INPUT_ELEMENT_DESC elements[8] =
    {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"NORMAL", 0, DXGI_FORMAT_R16G16B16A16_SNORM, 0, 32, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"JOINT_WEIGHT", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 48, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"JOINT_INDEX", 0, DXGI_FORMAT_R8G8B8A8_UINT, 0, 52, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"ID_VALUE", 0, DXGI_FORMAT_R16G16B16A16_UINT, 0, 56, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"SV_InstanceID", 0, DXGI_FORMAT_R32_UINT, 0, D3D12_APPEND_ALIGNED_ELEMENT, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    };
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pso = {0};
    D3D12_COMMAND_QUEUE_DESC queue_desc = {0};
    D3D12_RESOURCE_DESC texture = {0}, buffer = {0};
    D3D12_HEAP_PROPERTIES properties = {0};
    D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {0};
    D3D12_CPU_DESCRIPTOR_HANDLE rtv;
    D3D12_GPU_DESCRIPTOR_HANDLE tables[2];
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
    D3D12_TEXTURE_COPY_LOCATION dst = {0}, src = {0};
    D3D12_RESOURCE_BARRIER barrier = {0};
    D3D12_VERTEX_BUFFER_VIEW vb;
    D3D12_INDEX_BUFFER_VIEW ib;
    D3D12_VIEWPORT viewport = {0, 0, 8, 4, 0, 1};
    D3D12_RECT scissor = {0, 0, 8, 4};
    D3D12_RANGE no_read = {0, 0}, read_range;
    const FLOAT red[] = {1, 0, 0, 1};
    const FLOAT positions[4][3] = {{-1,-1,.5f}, {0,-1,.5f}, {0,1,.5f}, {-1,1,.5f}};
    USHORT indices[7] = {65535, 0, 1, 2, 0, 2, 3};
    struct vertex vertices[5] = {{0}};
    BYTE *geometry_map = NULL, *constants_map = NULL, *pixels = NULL;
    UINT constants32[8] = {0}, i, x, y;
    UINT64 total;
    HANDLE event = NULL;
    HRESULT hr;
    int result = 1;
#define CHECK(call) do { hr = (call); printf("%s: %#lx\n", #call, (unsigned long)hr); fflush(stdout); if (FAILED(hr)) goto done; } while (0)
#define EXPECT(test) do { if (!(test)) { printf("FAIL: %s\n", #test); goto done; } } while (0)
    printf("Instanced fixture: %s geometry\n", gpu ? "GPU" : "CPU");
    if (!(module = LoadLibraryA(dll)) || !(compiler = LoadLibraryA("d3dcompiler_47.dll"))) goto done;
    create_device = (void *)GetProcAddress(module, "D3D12CreateDevice");
    serialize_root = (void *)GetProcAddress(module, "D3D12SerializeRootSignature");
    create_blob = (void *)GetProcAddress(compiler, "D3DCreateBlob");
    EXPECT(create_device && serialize_root && create_blob);
    CHECK(load_shader(game, 0xd164d586676b996aull, create_blob, &vs));
    CHECK(load_shader(game, 0xe429f726714e96faull, create_blob, &ps));
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.Num32BitValues = 8;
    for (i = 1; i < 6; ++i) { params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; params[i].Descriptor.ShaderRegister = i; }
    params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    for (i = 0; i < 4; ++i) { srv[i].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; srv[i].NumDescriptors = 256; srv[i].RegisterSpace = i; }
    for (i = 0; i < 2; ++i) { sampler[i].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER; sampler[i].NumDescriptors = 256; sampler[i].RegisterSpace = i; }
    params[6].ParameterType = params[7].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[6].DescriptorTable.NumDescriptorRanges = 4; params[6].DescriptorTable.pDescriptorRanges = srv;
    params[7].DescriptorTable.NumDescriptorRanges = 2; params[7].DescriptorTable.pDescriptorRanges = sampler;
    root_desc.NumParameters = 8; root_desc.pParameters = params; root_desc.Flags = 0xd;
    CHECK(serialize_root(&root_desc, D3D_ROOT_SIGNATURE_VERSION_1, &root_blob, &errors));
    CHECK(create_device(NULL, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&device));
    CHECK(ID3D12Device_CreateRootSignature(device, 0, ID3D10Blob_GetBufferPointer(root_blob), ID3D10Blob_GetBufferSize(root_blob), &IID_ID3D12RootSignature, (void **)&root));
    pso.pRootSignature = root;
    pso.VS.pShaderBytecode = ID3D10Blob_GetBufferPointer(vs); pso.VS.BytecodeLength = ID3D10Blob_GetBufferSize(vs);
    pso.PS.pShaderBytecode = ID3D10Blob_GetBufferPointer(ps); pso.PS.BytecodeLength = ID3D10Blob_GetBufferSize(ps);
    pso.InputLayout.NumElements = 8; pso.InputLayout.pInputElementDescs = elements;
    pso.BlendState.RenderTarget[0].RenderTargetWriteMask = 15;
    pso.SampleMask = ~0u; pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE; pso.RasterizerState.DepthClipEnable = TRUE;
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFF;
    pso.NumRenderTargets = 1; pso.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    pso.DSVFormat = DXGI_FORMAT_D32_FLOAT_S8X24_UINT; pso.SampleDesc.Count = 1;
    CHECK(ID3D12Device_CreateGraphicsPipelineState(device, &pso, &IID_ID3D12PipelineState, (void **)&pipeline));
    CHECK(ID3D12Device_CreateCommandQueue(device, &queue_desc, &IID_ID3D12CommandQueue, (void **)&queue));
    CHECK(ID3D12Device_CreateCommandAllocator(device, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void **)&allocator));
    CHECK(ID3D12Device_CreateCommandList(device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, NULL, &IID_ID3D12GraphicsCommandList, (void **)&list));
    CHECK(ID3D12Device_CreateFence(device, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&fence));
    event = CreateEventW(NULL, FALSE, FALSE, NULL); EXPECT(event);
    properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    texture.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; texture.Width = 8; texture.Height = 4;
    texture.DepthOrArraySize = 1; texture.MipLevels = 1; texture.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    texture.SampleDesc.Count = 1; texture.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    CHECK(ID3D12Device_CreateCommittedResource(device, &properties, 0, &texture, D3D12_RESOURCE_STATE_RENDER_TARGET, NULL, &IID_ID3D12Resource, (void **)&target));
    heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; heap_desc.NumDescriptors = 1;
    CHECK(ID3D12Device_CreateDescriptorHeap(device, &heap_desc, &IID_ID3D12DescriptorHeap, (void **)&rtv_heap));
    rtv = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(rtv_heap);
    ID3D12Device_CreateRenderTargetView(device, target, NULL, rtv);
    for (i = 0; i < 2; ++i)
    {
        heap_desc.Type = i ? D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER : D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        heap_desc.NumDescriptors = 256; heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        CHECK(ID3D12Device_CreateDescriptorHeap(device, &heap_desc, &IID_ID3D12DescriptorHeap, (void **)&heaps[i]));
        tables[i] = ID3D12DescriptorHeap_GetGPUDescriptorHandleForHeapStart(heaps[i]);
    }
    ID3D12Device_GetCopyableFootprints(device, &texture, 0, 1, 0, &footprint, NULL, NULL, &total);
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; buffer.Width = total;
    buffer.Height = 1; buffer.DepthOrArraySize = 1; buffer.MipLevels = 1;
    buffer.SampleDesc.Count = 1; buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    properties.Type = D3D12_HEAP_TYPE_READBACK;
    CHECK(ID3D12Device_CreateCommittedResource(device, &properties, 0, &buffer, D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&readback));
    properties.Type = D3D12_HEAP_TYPE_UPLOAD; buffer.Width = 2048;
    CHECK(ID3D12Device_CreateCommittedResource(device, &properties, 0, &buffer, D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void **)&geometry));
    CHECK(ID3D12Resource_Map(geometry, 0, &no_read, (void **)&geometry_map)); memset(geometry_map, 0, 2048);
    buffer.Width = 131072;
    CHECK(ID3D12Device_CreateCommittedResource(device, &properties, 0, &buffer, D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void **)&constants));
    CHECK(ID3D12Resource_Map(constants, 0, &no_read, (void **)&constants_map)); memset(constants_map, 0, 131072);
    if (gpu)
    {
        buffer.Width = 2048; properties.Type = D3D12_HEAP_TYPE_DEFAULT;
        CHECK(ID3D12Device_CreateCommittedResource(device, &properties, 0, &buffer, D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&gpu_geometry));
        ID3D12GraphicsCommandList_CopyBufferRegion(list, gpu_geometry, 0, geometry, 0, 2048);
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; barrier.Transition.pResource = gpu_geometry;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_INDEX_BUFFER;
        ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
    }
    vb.BufferLocation = ID3D12Resource_GetGPUVirtualAddress(gpu_geometry ? gpu_geometry : geometry) + 256;
    vb.SizeInBytes = sizeof(vertices); vb.StrideInBytes = sizeof(vertices[0]);
    ib.BufferLocation = ID3D12Resource_GetGPUVirtualAddress(gpu_geometry ? gpu_geometry : geometry) + 1152;
    ib.SizeInBytes = sizeof(indices); ib.Format = DXGI_FORMAT_R16_UINT;
    ID3D12GraphicsCommandList_ClearRenderTargetView(list, rtv, red, 0, NULL);
    ID3D12GraphicsCommandList_SetGraphicsRootSignature(list, root);
    ID3D12GraphicsCommandList_SetPipelineState(list, pipeline);
    ID3D12GraphicsCommandList_SetDescriptorHeaps(list, 2, heaps);
    ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(list, 6, tables[0]);
    ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(list, 7, tables[1]);
    ID3D12GraphicsCommandList_SetGraphicsRoot32BitConstants(list, 0, 8, constants32, 0);
    ID3D12GraphicsCommandList_SetGraphicsRootConstantBufferView(list, 1, ID3D12Resource_GetGPUVirtualAddress(constants));
    ID3D12GraphicsCommandList_SetGraphicsRootConstantBufferView(list, 2, ID3D12Resource_GetGPUVirtualAddress(constants) + 256);
    ID3D12GraphicsCommandList_SetGraphicsRootConstantBufferView(list, 3, ID3D12Resource_GetGPUVirtualAddress(constants) + 512);
    ID3D12GraphicsCommandList_SetGraphicsRootConstantBufferView(list, 4, ID3D12Resource_GetGPUVirtualAddress(constants) + 32768);
    ID3D12GraphicsCommandList_OMSetRenderTargets(list, 1, &rtv, TRUE, NULL);
    ID3D12GraphicsCommandList_RSSetViewports(list, 1, &viewport);
    ID3D12GraphicsCommandList_RSSetScissorRects(list, 1, &scissor);
    ID3D12GraphicsCommandList_IASetPrimitiveTopology(list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D12GraphicsCommandList_IASetVertexBuffers(list, 0, 1, &vb);
    ID3D12GraphicsCommandList_IASetIndexBuffer(list, &ib);
    /* Start instance must NOT become SV_InstanceID: the shader reads matrices0/1. */
    ID3D12GraphicsCommandList_DrawIndexedInstanced(list, 6, 2, 1, 1, 3);
    barrier.Transition.pResource = target; barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
    dst.pResource = readback; dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; dst.PlacedFootprint = footprint;
    src.pResource = target; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    ID3D12GraphicsCommandList_CopyTextureRegion(list, &dst, 0, 0, 0, &src, NULL);
    CHECK(ID3D12GraphicsCommandList_Close(list));
    /* Mutable data is populated only after recording, including both instance matrices. */
    for (i = 0; i < 4; ++i)
    {
        memcpy(vertices[i + 1].position, positions[i], sizeof(positions[i]));
        vertices[i + 1].padding[1] = vertices[i + 1].padding[3] = 255;
    }
    memcpy(geometry_map + 256, vertices, sizeof(vertices)); memcpy(geometry_map + 1152, indices, sizeof(indices));
    identity((FLOAT *)(constants_map + 64));
    identity((FLOAT *)(constants_map + 256)); identity((FLOAT *)(constants_map + 256 + 128));
    identity((FLOAT *)(constants_map + 32768)); identity((FLOAT *)(constants_map + 32768 + 64));
    ((FLOAT *)(constants_map + 32768 + 64))[3] = 1.0f;
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, 1, event));
    submitted = (ID3D12CommandList *)list; ID3D12CommandQueue_ExecuteCommandLists(queue, 1, &submitted);
    {
        CHECK(ID3D12CommandQueue_Signal(queue, fence, 1));
        EXPECT(WaitForSingleObject(event, 1000) == WAIT_OBJECT_0);
        read_range.Begin = 0; read_range.End = (SIZE_T)total;
        CHECK(ID3D12Resource_Map(readback, 0, &read_range, (void **)&pixels));
        for (y = 0; y < 4; ++y) for (x = 0; x < 8; ++x)
        {
            BYTE *pixel = pixels + footprint.Offset + y * footprint.Footprint.RowPitch + x * 4;
            if (pixel[0] || pixel[1] != 255 || pixel[2] || pixel[3] != 255)
            { printf("FAIL: pixel(%u,%u)={%u,%u,%u,%u}\n", x, y, pixel[0],pixel[1],pixel[2],pixel[3]); goto done; }
        }
        puts("PASS: two actual Penny instance matrices fill both halves; original start-index/base/start-instance preserved");
    }
    result = 0;
done:
    if (errors) { printf("Diagnostics: %s\n", (char *)ID3D10Blob_GetBufferPointer(errors)); ID3D10Blob_Release(errors); }
    if (pixels) ID3D12Resource_Unmap(readback, 0, NULL);
    if (geometry_map) ID3D12Resource_Unmap(geometry, 0, NULL);
    if (constants_map) ID3D12Resource_Unmap(constants, 0, NULL);
    if (event) CloseHandle(event);
    if (list) ID3D12GraphicsCommandList_Release(list);
    if (allocator) ID3D12CommandAllocator_Release(allocator);
    if (fence) ID3D12Fence_Release(fence);
    if (pipeline) ID3D12PipelineState_Release(pipeline);
    if (root) ID3D12RootSignature_Release(root);
    if (rtv_heap) ID3D12DescriptorHeap_Release(rtv_heap);
    for (i = 0; i < 2; ++i) if (heaps[i]) ID3D12DescriptorHeap_Release(heaps[i]);
    if (target) ID3D12Resource_Release(target);
    if (readback) ID3D12Resource_Release(readback);
    if (geometry) ID3D12Resource_Release(geometry);
    if (gpu_geometry) ID3D12Resource_Release(gpu_geometry);
    if (constants) ID3D12Resource_Release(constants);
    if (queue) ID3D12CommandQueue_Release(queue);
    if (device) ID3D12Device_Release(device);
    if (vs) ID3D10Blob_Release(vs);
    if (ps) ID3D10Blob_Release(ps);
    if (root_blob) ID3D10Blob_Release(root_blob);
    if (compiler) FreeLibrary(compiler);
    if (module) FreeLibrary(module);
    return result;
}

int main(int argc, char **argv)
{
    const char *dll = argc > 1 ? argv[1] : "d3d12.dll";
    const char *game = argc > 2 ? argv[2] : "Z:/Users/Jonathan/WineskinTests/games/PennysBigBreakaway/Penny's Big Breakaway/PennysBigBreakaway.exe";
    return run_test(dll, game, FALSE) || run_test(dll, game, TRUE);
}
