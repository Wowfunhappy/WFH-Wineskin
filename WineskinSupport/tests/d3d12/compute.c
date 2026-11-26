/* SM5.0 root-UAV compute/readback gate; not a game or performance test. */
#define COBJMACROS
#define WIDL_C_INLINE_WRAPPERS
#include <stdio.h>
#include "windows.h"
#include "d3d12.h"
#include "d3dcompiler.h"

int main(int argc, char **argv)
{
    static const char shader_source[] =
        "RWByteAddressBuffer output : register(u0);"
        "[numthreads(8, 1, 1)] void main(uint3 id : SV_DispatchThreadID) {"
        "output.Store(id.x * 4, id.x * 3 + 7); }";
    const char *dll_path = argc > 1 ? argv[1] : "d3d12.dll";
    const UINT element_count = 64, buffer_size = 64 * sizeof(UINT);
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
    ID3D12Resource *buffer = NULL, *readback = NULL;
    ID3D12Resource *narrow_alias = NULL;
    ID3D12Heap *buffer_heap = NULL;
    ID3D12RootSignature *root = NULL;
    ID3D12PipelineState *pipeline = NULL;
    ID3DBlob *cs = NULL, *root_blob = NULL, *errors = NULL;
    D3D12_ROOT_PARAMETER root_parameter = {0};
    D3D12_ROOT_SIGNATURE_DESC root_desc = {0};
    D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline_desc = {0};
    D3D12_COMMAND_QUEUE_DESC queue_desc = {0};
    D3D12_HEAP_PROPERTIES heap = {0};
    D3D12_HEAP_DESC buffer_heap_desc = {0};
    D3D12_RESOURCE_DESC buffer_desc = {0};
    D3D12_RESOURCE_BARRIER barrier = {0};
    D3D12_RANGE read_range, written_range = {0, 0};
    D3D12_GPU_VIRTUAL_ADDRESS gpu_address;
    UINT *mapped = NULL, i;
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
    CHECK(compile(shader_source, sizeof(shader_source) - 1, "compute", NULL, NULL,
            "main", "cs_5_0", 0, 0, &cs, &errors));
    if (errors) { ID3D10Blob_Release(errors); errors = NULL; }
    root_parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    root_parameter.Descriptor.ShaderRegister = 0;
    root_parameter.Descriptor.RegisterSpace = 0;
    root_parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    root_desc.NumParameters = 1;
    root_desc.pParameters = &root_parameter;
    CHECK(serialize_root(&root_desc, D3D_ROOT_SIGNATURE_VERSION_1, &root_blob, &errors));
    if (errors) { ID3D10Blob_Release(errors); errors = NULL; }
    CHECK(create_device(NULL, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&device));
    CHECK(ID3D12Device_CreateRootSignature(device, 0, ID3D10Blob_GetBufferPointer(root_blob),
            ID3D10Blob_GetBufferSize(root_blob), &IID_ID3D12RootSignature, (void **)&root));
    pipeline_desc.pRootSignature = root;
    pipeline_desc.CS.pShaderBytecode = ID3D10Blob_GetBufferPointer(cs);
    pipeline_desc.CS.BytecodeLength = ID3D10Blob_GetBufferSize(cs);
    CHECK(ID3D12Device_CreateComputePipelineState(device, &pipeline_desc, &IID_ID3D12PipelineState, (void **)&pipeline));
    CHECK(ID3D12Device_CreateCommandQueue(device, &queue_desc, &IID_ID3D12CommandQueue, (void **)&queue));
    CHECK(ID3D12Device_CreateCommandAllocator(device, D3D12_COMMAND_LIST_TYPE_DIRECT,
            &IID_ID3D12CommandAllocator, (void **)&allocator));
    CHECK(ID3D12Device_CreateCommandList(device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT,
            allocator, NULL, &IID_ID3D12GraphicsCommandList, (void **)&list));
    CHECK(ID3D12Device_CreateFence(device, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&fence));
    if (!(event = CreateEventW(NULL, FALSE, FALSE, NULL))) goto done;

    buffer_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer_desc.Width = buffer_size;
    buffer_desc.Height = 1;
    buffer_desc.DepthOrArraySize = 1;
    buffer_desc.MipLevels = 1;
    buffer_desc.SampleDesc.Count = 1;
    buffer_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    buffer_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1;
    buffer_heap_desc.SizeInBytes = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    buffer_heap_desc.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    buffer_heap_desc.Properties = heap;
    buffer_heap_desc.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
    CHECK(ID3D12Device_CreateHeap(device, &buffer_heap_desc, &IID_ID3D12Heap, (void **)&buffer_heap));
    CHECK(ID3D12Device_CreatePlacedResource(device, buffer_heap, 0, &buffer_desc,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, NULL, &IID_ID3D12Resource, (void **)&buffer));
    /* This backend assigns aliases at the same heap offset the same GPU VA.
     * Creating a narrower alias later must not shrink the root-UAV binding. */
    buffer_desc.Width = 64;
    CHECK(ID3D12Device_CreatePlacedResource(device, buffer_heap, 0, &buffer_desc,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, NULL, &IID_ID3D12Resource, (void **)&narrow_alias));
    gpu_address = ID3D12Resource_GetGPUVirtualAddress(buffer);
    EXPECT(gpu_address != 0);
    EXPECT(ID3D12Resource_GetGPUVirtualAddress(narrow_alias) == gpu_address);
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    buffer_desc.Width = buffer_size;
    buffer_desc.Flags = D3D12_RESOURCE_FLAG_NONE;
    CHECK(ID3D12Device_CreateCommittedResource(device, &heap, D3D12_HEAP_FLAG_NONE,
            &buffer_desc, D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&readback));

    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
    barrier.Aliasing.pResourceAfter = buffer;
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
    ID3D12GraphicsCommandList_SetComputeRootSignature(list, root);
    ID3D12GraphicsCommandList_SetPipelineState(list, pipeline);
    ID3D12GraphicsCommandList_SetComputeRootUnorderedAccessView(list, 0, gpu_address);
    ID3D12GraphicsCommandList_Dispatch(list, 8, 1, 1);
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = buffer;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
    CHECK(ID3D12GraphicsCommandList_Close(list));
    submitted = (ID3D12CommandList *)list;
    ID3D12CommandQueue_ExecuteCommandLists(queue, 1, &submitted);
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, 1, event));
    CHECK(ID3D12CommandQueue_Signal(queue, fence, 1));
    EXPECT(WaitForSingleObject(event, 10000) == WAIT_OBJECT_0);
    EXPECT(ID3D12Fence_GetCompletedValue(fence) == 1);
    puts("PASS: dispatch-only submission fence signaled before readback submission");
    /* A readback copy can itself flush compute work. Keep it out of the first
     * submission so that its fence exercises the compute-only flush path.
     * Final data alone cannot independently prove the first fence's timing. */
    CHECK(ID3D12CommandAllocator_Reset(allocator));
    CHECK(ID3D12GraphicsCommandList_Reset(list, allocator, NULL));
    ID3D12GraphicsCommandList_CopyBufferRegion(list, readback, 0, buffer, 0, buffer_size);
    CHECK(ID3D12GraphicsCommandList_Close(list));
    ID3D12CommandQueue_ExecuteCommandLists(queue, 1, &submitted);
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, 2, event));
    CHECK(ID3D12CommandQueue_Signal(queue, fence, 2));
    EXPECT(WaitForSingleObject(event, 10000) == WAIT_OBJECT_0);
    EXPECT(ID3D12Fence_GetCompletedValue(fence) == 2);
    read_range.Begin = 0;
    read_range.End = buffer_size;
    CHECK(ID3D12Resource_Map(readback, 0, &read_range, (void **)&mapped));
    EXPECT(mapped != NULL);
    for (i = 0; i < element_count; ++i)
        if (mapped[i] != i * 3 + 7)
        {
            printf("FAIL: element %u = %u, expected %u\n", i, mapped[i], i * 3 + 7);
            goto done;
        }
    puts("PASS: SM5.0 root-UAV compute produced all 64 integers despite a later narrow alias, with separate dispatch/readback fences (no game or performance tested)");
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
    if (readback) ID3D12Resource_Release(readback);
    if (buffer) ID3D12Resource_Release(buffer);
    if (narrow_alias) ID3D12Resource_Release(narrow_alias);
    if (buffer_heap) ID3D12Heap_Release(buffer_heap);
    if (pipeline) ID3D12PipelineState_Release(pipeline);
    if (root) ID3D12RootSignature_Release(root);
    if (queue) ID3D12CommandQueue_Release(queue);
    if (device) ID3D12Device_Release(device);
    if (cs) ID3D10Blob_Release(cs);
    if (root_blob) ID3D10Blob_Release(root_blob);
    if (compiler) FreeLibrary(compiler);
    FreeLibrary(module);
    return result;
}
