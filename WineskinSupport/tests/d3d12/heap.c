/* CPU-visible placed-buffer aliasing/lifetime gate; no rendering tested. */
#define COBJMACROS
#define WIDL_C_INLINE_WRAPPERS
#include <stdio.h>
#include "windows.h"
#include "d3d12.h"

static BOOL reject_placement(ID3D12Device *device, ID3D12Heap *heap, UINT64 offset,
        const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_STATES state, const char *label)
{
    ID3D12Resource *resource = (ID3D12Resource *)0xdeadbeef;
    HRESULT hr = ID3D12Device_CreatePlacedResource(device, heap, offset, desc,
            state, NULL, &IID_ID3D12Resource, (void **)&resource);
    BOOL ok = FAILED(hr) && !resource;
    printf("%s rejected and output cleared: %s (hr %#lx)\n", label,
            ok ? "PASS" : "FAIL", (unsigned long)hr);
    if (SUCCEEDED(hr) && resource && resource != (ID3D12Resource *)0xdeadbeef)
        ID3D12Resource_Release(resource);
    return ok;
}

static BOOL check_gpu_alias(ID3D12Device *device, ID3D12Resource *upload)
{
    ID3D12Heap *heap = NULL;
    ID3D12Resource *a = NULL, *b = NULL, *c = NULL, *readback = NULL;
    ID3D12CommandQueue *queue = NULL;
    ID3D12CommandAllocator *allocator = NULL;
    ID3D12GraphicsCommandList *list = NULL;
    ID3D12CommandList *submitted;
    ID3D12Fence *fence = NULL;
    D3D12_HEAP_DESC heap_desc = {0};
    D3D12_RESOURCE_DESC desc = {0};
    D3D12_HEAP_PROPERTIES readback_heap = {0};
    D3D12_COMMAND_QUEUE_DESC queue_desc = {0};
    D3D12_RESOURCE_BARRIER barrier = {0};
    D3D12_RANGE range = {8, 152}, written_range = {0, 0};
    BYTE *mapped = NULL;
    HANDLE event = NULL;
    HRESULT hr;
    UINT i;
    BOOL ok = FALSE;

#define GPU_CHECK(call) do { hr = (call); printf("%s: %#lx\n", #call, (unsigned long)hr); \
    fflush(stdout); if (FAILED(hr)) goto done; } while (0)
#define GPU_EXPECT(test) do { if (!(test)) { printf("FAIL: %s\n", #test); goto done; } } while (0)

    heap_desc.SizeInBytes = 128 * 1024;
    heap_desc.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    heap_desc.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap_desc.Properties.CreationNodeMask = heap_desc.Properties.VisibleNodeMask = 1;
    heap_desc.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
    GPU_CHECK(ID3D12Device_CreateHeap(device, &heap_desc, &IID_ID3D12Heap, (void **)&heap));
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    desc.Width = 64 * 1024;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    GPU_CHECK(ID3D12Device_CreatePlacedResource(device, heap, 64 * 1024, &desc,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&a));
    GPU_CHECK(ID3D12Device_CreatePlacedResource(device, heap, 64 * 1024, &desc,
            D3D12_RESOURCE_STATE_COPY_SOURCE, NULL, &IID_ID3D12Resource, (void **)&b));
    GPU_CHECK(ID3D12Device_CreatePlacedResource(device, heap, 0, &desc,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&c));
    readback_heap.Type = D3D12_HEAP_TYPE_READBACK;
    readback_heap.CreationNodeMask = readback_heap.VisibleNodeMask = 1;
    desc.Width = 160;
    GPU_CHECK(ID3D12Device_CreateCommittedResource(device, &readback_heap, D3D12_HEAP_FLAG_NONE,
            &desc, D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&readback));
    GPU_CHECK(ID3D12Device_CreateCommandQueue(device, &queue_desc, &IID_ID3D12CommandQueue, (void **)&queue));
    GPU_CHECK(ID3D12Device_CreateCommandAllocator(device, D3D12_COMMAND_LIST_TYPE_DIRECT,
            &IID_ID3D12CommandAllocator, (void **)&allocator));
    GPU_CHECK(ID3D12Device_CreateCommandList(device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT,
            allocator, NULL, &IID_ID3D12GraphicsCommandList, (void **)&list));
    GPU_CHECK(ID3D12Device_CreateFence(device, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&fence));
    if (!(event = CreateEventW(NULL, FALSE, FALSE, NULL))) goto done;

    /* Activate A, then transfer its fully defined buffer data to overlapping B
     * using the aliasing barrier required by D3D12 data-inheritance semantics. */
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
    barrier.Aliasing.pResourceAfter = a;
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
    barrier.Aliasing.pResourceAfter = c;
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
    ID3D12GraphicsCommandList_CopyBufferRegion(list, a, 16, upload, 32, 64);
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = a;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
    /* A and C occupy disjoint regions of one heap and are both active. Their
     * D3D11 backing object is shared, which must not turn this copy into a no-op. */
    ID3D12GraphicsCommandList_CopyBufferRegion(list, c, 128, a, 16, 64);
    barrier.Transition.pResource = c;
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
    barrier.Aliasing.pResourceBefore = a;
    barrier.Aliasing.pResourceAfter = b;
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
    ID3D12GraphicsCommandList_CopyBufferRegion(list, readback, 8, b, 16, 64);
    ID3D12GraphicsCommandList_CopyBufferRegion(list, readback, 88, c, 128, 64);
    GPU_CHECK(ID3D12GraphicsCommandList_Close(list));
    submitted = (ID3D12CommandList *)list;
    ID3D12CommandQueue_ExecuteCommandLists(queue, 1, &submitted);
    GPU_CHECK(ID3D12Fence_SetEventOnCompletion(fence, 1, event));
    GPU_CHECK(ID3D12CommandQueue_Signal(queue, fence, 1));
    GPU_EXPECT(WaitForSingleObject(event, 10000) == WAIT_OBJECT_0);
    GPU_EXPECT(ID3D12Fence_GetCompletedValue(fence) == 1);
    GPU_CHECK(ID3D12Resource_Map(readback, 0, &range, (void **)&mapped));
    GPU_EXPECT(mapped != NULL);
    for (i = 0; i < 16; ++i)
    {
        UINT value = ((const UINT *)(mapped + 8))[i], expected = (i + 8) ^ 0x2468ace0;
        if (value != expected)
        {
            printf("FAIL: GPU alias copy element %u = %#x, expected %#x\n", i, value, expected);
            goto done;
        }
        value = ((const UINT *)(mapped + 88))[i];
        if (value != expected)
        {
            printf("FAIL: same-heap GPU-to-GPU copy element %u = %#x, expected %#x\n", i, value, expected);
            goto done;
        }
    }
    puts("PASS: upload -> GPU alias A -> alias B -> readback preserves all 16 integers with nonzero offsets");
    puts("PASS: GPU-to-GPU copy between disjoint resources in one heap preserves all 16 integers");
    ok = TRUE;
done:
    if (mapped) ID3D12Resource_Unmap(readback, 0, &written_range);
    if (fence) ID3D12Fence_Release(fence);
    if (event) CloseHandle(event);
    if (list) ID3D12GraphicsCommandList_Release(list);
    if (allocator) ID3D12CommandAllocator_Release(allocator);
    if (queue) ID3D12CommandQueue_Release(queue);
    if (a) ID3D12Resource_Release(a);
    if (b) ID3D12Resource_Release(b);
    if (c) ID3D12Resource_Release(c);
    if (readback) ID3D12Resource_Release(readback);
    if (heap) ID3D12Heap_Release(heap);
    return ok;
#undef GPU_CHECK
#undef GPU_EXPECT
}

int main(int argc, char **argv)
{
    const char *dll_path = argc > 1 ? argv[1] : "d3d12.dll";
    const UINT resource_size = 64 * 1024, element_count = resource_size / sizeof(UINT);
    const UINT64 offsets[3] = {0, 0, 64 * 1024};
    HRESULT (WINAPI *create_device)(IUnknown *, D3D_FEATURE_LEVEL, REFIID, void **);
    ID3D12Device *device = NULL;
    ID3D12Heap *heap = NULL, *unaligned_heap = NULL;
    ID3D12Resource *unaligned_resource = NULL;
    ID3D12Resource *resources[3] = {NULL, NULL, NULL};
    UINT *mapped[3] = {NULL, NULL, NULL};
    D3D12_HEAP_DESC heap_desc = {0}, actual_heap, unaligned_desc;
    D3D12_RESOURCE_DESC desc = {0}, actual_desc, invalid_desc;
    D3D12_HEAP_PROPERTIES properties;
    D3D12_HEAP_FLAGS flags;
    D3D12_RANGE range = {0, 64 * 1024};
    HMODULE module;
    HRESULT hr;
    UINT i, j;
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
    EXPECT(create_device != NULL);
    CHECK(create_device(NULL, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&device));
    heap_desc.SizeInBytes = 128 * 1024;
    heap_desc.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    heap_desc.Properties.Type = D3D12_HEAP_TYPE_UPLOAD;
    heap_desc.Properties.CreationNodeMask = heap_desc.Properties.VisibleNodeMask = 1;
    heap_desc.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
    CHECK(ID3D12Device_CreateHeap(device, &heap_desc, &IID_ID3D12Heap, (void **)&heap));
    actual_heap = ID3D12Heap_GetDesc(heap);
    EXPECT(actual_heap.SizeInBytes == heap_desc.SizeInBytes);
    EXPECT(actual_heap.Alignment == heap_desc.Alignment);
    EXPECT(actual_heap.Properties.Type == D3D12_HEAP_TYPE_UPLOAD);
    EXPECT(actual_heap.Properties.CreationNodeMask == 1 && actual_heap.Properties.VisibleNodeMask == 1);
    EXPECT(actual_heap.Flags == heap_desc.Flags);

    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    desc.Width = resource_size;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    for (j = 0; j < 3; ++j)
    {
        CHECK(ID3D12Device_CreatePlacedResource(device, heap, offsets[j], &desc,
                D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void **)&resources[j]));
        actual_desc = ID3D12Resource_GetDesc(resources[j]);
        EXPECT(actual_desc.Dimension == desc.Dimension && actual_desc.Width == desc.Width);
        EXPECT(actual_desc.Alignment == desc.Alignment && actual_desc.Layout == desc.Layout);
        EXPECT(actual_desc.Height == 1 && actual_desc.DepthOrArraySize == 1 && actual_desc.MipLevels == 1);
        EXPECT(actual_desc.Format == DXGI_FORMAT_UNKNOWN && actual_desc.SampleDesc.Count == 1);
        CHECK(ID3D12Resource_GetHeapProperties(resources[j], &properties, &flags));
        EXPECT(properties.Type == D3D12_HEAP_TYPE_UPLOAD);
        EXPECT(properties.CreationNodeMask == 1 && properties.VisibleNodeMask == 1);
        EXPECT(flags == heap_desc.Flags);
        EXPECT(ID3D12Resource_GetGPUVirtualAddress(resources[j]) != 0);
        CHECK(ID3D12Resource_Map(resources[j], 0, &range, (void **)&mapped[j]));
        EXPECT(mapped[j] != NULL);
    }
    for (i = 0; i < element_count; ++i) mapped[0][i] = i ^ 0x13579bdf;
    for (i = 0; i < element_count; ++i) EXPECT(mapped[1][i] == (i ^ 0x13579bdf));
    for (i = 0; i < element_count; ++i) mapped[1][i] = i ^ 0x2468ace0;
    for (i = 0; i < element_count; ++i) EXPECT(mapped[0][i] == (i ^ 0x2468ace0));
    for (i = 0; i < element_count; ++i) mapped[2][i] = i ^ 0xabcdef01;
    for (i = 0; i < element_count; ++i) EXPECT(mapped[0][i] == (i ^ 0x2468ace0));
    puts("PASS: both alias write directions share 64 KiB; adjacent resource is independent");

    EXPECT(reject_placement(device, heap, 1, &desc, D3D12_RESOURCE_STATE_GENERIC_READ, "unaligned placement"));
    EXPECT(reject_placement(device, heap, heap_desc.SizeInBytes, &desc,
            D3D12_RESOURCE_STATE_GENERIC_READ, "out-of-bounds placement"));
    invalid_desc = desc;
    invalid_desc.Width = heap_desc.SizeInBytes + 1;
    EXPECT(reject_placement(device, heap, 0, &invalid_desc,
            D3D12_RESOURCE_STATE_GENERIC_READ, "oversized resource"));
    EXPECT(reject_placement(device, heap, 0, &desc,
            D3D12_RESOURCE_STATE_COPY_DEST, "invalid upload state"));
    invalid_desc = desc;
    invalid_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    invalid_desc.Width = invalid_desc.Height = 4;
    invalid_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    invalid_desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    EXPECT(reject_placement(device, heap, 0, &invalid_desc,
            D3D12_RESOURCE_STATE_GENERIC_READ, "texture on buffer-only upload heap"));

    /* Non-aligned heap sizes are supported; GetDesc preserves the logical size
     * even when backing allocation rounds up to the heap alignment. */
    unaligned_desc = heap_desc;
    unaligned_desc.SizeInBytes = 65537;
    CHECK(ID3D12Device_CreateHeap(device, &unaligned_desc, &IID_ID3D12Heap, (void **)&unaligned_heap));
    actual_heap = ID3D12Heap_GetDesc(unaligned_heap);
    EXPECT(actual_heap.SizeInBytes == 65537);
    CHECK(ID3D12Device_CreatePlacedResource(device, unaligned_heap, 0, &desc,
            D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void **)&unaligned_resource));
    EXPECT(reject_placement(device, unaligned_heap, 65536, &desc,
            D3D12_RESOURCE_STATE_GENERIC_READ, "placement exceeds unaligned heap logical size"));
    ID3D12Resource_Release(unaligned_resource);
    unaligned_resource = NULL;
    ID3D12Heap_Release(unaligned_heap);
    unaligned_heap = NULL;
    puts("PASS: unaligned heap size is accepted and logical bounds are preserved");

    /* Heap allocation is separate from placed-resource validation. Penny
     * creates CPU-visible texture-class heaps during arena initialization. */
    unaligned_desc = heap_desc;
    unaligned_desc.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES;
    CHECK(ID3D12Device_CreateHeap(device, &unaligned_desc, &IID_ID3D12Heap, (void **)&unaligned_heap));
    actual_heap = ID3D12Heap_GetDesc(unaligned_heap);
    EXPECT(actual_heap.Flags == unaligned_desc.Flags);
    EXPECT(actual_heap.Properties.Type == D3D12_HEAP_TYPE_UPLOAD);
    EXPECT(reject_placement(device, unaligned_heap, 0, &desc,
            D3D12_RESOURCE_STATE_GENERIC_READ, "buffer on DENY_BUFFERS heap"));
    EXPECT(reject_placement(device, unaligned_heap, 0, &invalid_desc,
            D3D12_RESOURCE_STATE_GENERIC_READ, "texture on CPU-visible heap"));
    ID3D12Heap_Release(unaligned_heap);
    unaligned_heap = NULL;

    for (j = 0; j < 3; ++j)
    {
        ID3D12Resource_Unmap(resources[j], 0, &range);
        mapped[j] = NULL;
    }
    ID3D12Heap_Release(heap);
    heap = NULL;
    for (j = 0; j < 3; ++j)
    {
        CHECK(ID3D12Resource_Map(resources[j], 0, &range, (void **)&mapped[j]));
        EXPECT(mapped[j] != NULL);
    }
    for (i = 0; i < element_count; ++i)
    {
        EXPECT(mapped[0][i] == (i ^ 0x2468ace0));
        EXPECT(mapped[1][i] == (i ^ 0x2468ace0));
        EXPECT(mapped[2][i] == (i ^ 0xabcdef01));
    }
    puts("PASS: placed resources retain shared storage after caller releases heap (no rendering tested)");
    for (j = 0; j < 3; ++j)
    {
        ID3D12Resource_Unmap(resources[j], 0, &range);
        mapped[j] = NULL;
    }
    EXPECT(check_gpu_alias(device, resources[0]));
    result = 0;
done:
    for (j = 0; j < 3; ++j)
    {
        if (mapped[j]) ID3D12Resource_Unmap(resources[j], 0, &range);
        if (resources[j]) ID3D12Resource_Release(resources[j]);
    }
    if (heap) ID3D12Heap_Release(heap);
    if (unaligned_resource) ID3D12Resource_Release(unaligned_resource);
    if (unaligned_heap) ID3D12Heap_Release(unaligned_heap);
    if (device) ID3D12Device_Release(device);
    FreeLibrary(module);
    return result;
}
