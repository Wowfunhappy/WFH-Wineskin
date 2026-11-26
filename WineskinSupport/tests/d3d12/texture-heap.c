/* Experimental texture-heap slot persistence and upload/readback gate.
 * The non-shared heap's alias data retention is this backend's stronger slot
 * contract, not a portable D3D12 guarantee for undefined-layout textures. */
#define COBJMACROS
#define WIDL_C_INLINE_WRAPPERS
#include <stdio.h>
#include <string.h>
#include "windows.h"
#include "d3d12.h"

static void pixel_pattern(UINT x, UINT y, BYTE pixel[4])
{
    pixel[0] = x * 13 + 17;
    pixel[1] = y * 19 + 29;
    pixel[2] = (x + y) * 7 + 43;
    pixel[3] = 255;
}

static BOOL verify_pixels(ID3D12Resource *resource, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT *layout,
        const char *label)
{
    UINT x, y;
    BYTE *mapped = NULL, expected[4];
    D3D12_RANGE range = {(SIZE_T)layout->Offset,
            (SIZE_T)(layout->Offset + (layout->Footprint.Height - 1) * layout->Footprint.RowPitch
            + layout->Footprint.Width * 4)};
    D3D12_RANGE no_write = {0, 0};
    HRESULT hr = ID3D12Resource_Map(resource, 0, &range, (void **)&mapped);
    BOOL ok = TRUE;

    if (FAILED(hr) || !mapped)
    {
        printf("FAIL: %s Map hr %#lx\n", label, (unsigned long)hr);
        return FALSE;
    }
    for (y = 0; y < layout->Footprint.Height && ok; ++y)
        for (x = 0; x < layout->Footprint.Width; ++x)
        {
            BYTE *pixel = mapped + layout->Offset + y * layout->Footprint.RowPitch + x * 4;
            pixel_pattern(x, y, expected);
            if (memcmp(pixel, expected, 4))
            {
                printf("FAIL: %s (%u,%u)={%u,%u,%u,%u}, expected {%u,%u,%u,%u}\n",
                        label, x, y, pixel[0], pixel[1], pixel[2], pixel[3],
                        expected[0], expected[1], expected[2], expected[3]);
                ok = FALSE;
                break;
            }
        }
    ID3D12Resource_Unmap(resource, 0, &no_write);
    if (ok) printf("PASS: %s preserves all 21 patterned pixels\n", label);
    return ok;
}

static BOOL reject_texture(ID3D12Device *device, ID3D12Heap *heap, UINT64 offset,
        const D3D12_RESOURCE_DESC *desc, const char *label)
{
    ID3D12Resource *resource = (ID3D12Resource *)0xdeadbeef;
    HRESULT hr = ID3D12Device_CreatePlacedResource(device, heap, offset, desc,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&resource);
    BOOL ok = FAILED(hr) && !resource;
    printf("%s rejected with output cleared: %s (hr %#lx)\n", label,
            ok ? "PASS" : "FAIL", (unsigned long)hr);
    if (SUCCEEDED(hr) && resource && resource != (ID3D12Resource *)0xdeadbeef)
        ID3D12Resource_Release(resource);
    return ok;
}

/* A different description placed over an occupied range is a second resource
 * aliasing it; the resources already there keep their contents. */
static BOOL accept_alias(ID3D12Device *device, ID3D12Heap *heap, UINT64 offset,
        const D3D12_RESOURCE_DESC *desc, const char *label)
{
    ID3D12Resource *resource = NULL;
    HRESULT hr = ID3D12Device_CreatePlacedResource(device, heap, offset, desc,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&resource);
    BOOL ok = SUCCEEDED(hr) && resource;
    printf("%s accepted: %s (hr %#lx)\n", label, ok ? "PASS" : "FAIL", (unsigned long)hr);
    if (resource) ID3D12Resource_Release(resource);
    return ok;
}

int main(int argc, char **argv)
{
    const char *dll_path = argc > 1 ? argv[1] : "d3d12.dll";
    HRESULT (WINAPI *create_device)(IUnknown *, D3D_FEATURE_LEVEL, REFIID, void **);
    ID3D12Device *device = NULL;
    ID3D12Heap *heap = NULL;
    ID3D12Resource *a = NULL, *b = NULL, *recreated = NULL, *upload = NULL;
    ID3D12Resource *readback[2] = {NULL, NULL};
    ID3D12CommandQueue *queue = NULL;
    ID3D12CommandAllocator *allocator = NULL;
    ID3D12GraphicsCommandList *list = NULL;
    ID3D12CommandList *submitted;
    ID3D12Fence *fence = NULL;
    D3D12_RESOURCE_DESC texture_desc = {0}, buffer_desc = {0}, invalid_desc;
    D3D12_RESOURCE_ALLOCATION_INFO allocation;
    D3D12_HEAP_DESC heap_desc = {0};
    D3D12_HEAP_PROPERTIES cpu_heap = {0};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout = {0};
    D3D12_TEXTURE_COPY_LOCATION src = {0}, dst = {0};
    D3D12_RESOURCE_BARRIER barrier = {0};
    D3D12_COMMAND_QUEUE_DESC queue_desc = {0};
    D3D12_RANGE no_read = {0, 0}, upload_range = {0, 1052};
    UINT64 row_size = 0, total_bytes = 0;
    UINT rows = 0, x, y, i;
    BYTE *mapped = NULL;
    HANDLE event = NULL;
    HMODULE module;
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
    EXPECT(create_device != NULL);
    CHECK(create_device(NULL, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&device));
    texture_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    texture_desc.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    texture_desc.Width = 7;
    texture_desc.Height = 3;
    texture_desc.DepthOrArraySize = texture_desc.MipLevels = 1;
    texture_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    texture_desc.SampleDesc.Count = 1;
    allocation = ID3D12Device_GetResourceAllocationInfo(device, 0, 1, &texture_desc);
    EXPECT(allocation.SizeInBytes == 65536 && allocation.Alignment == 65536);
    heap_desc.SizeInBytes = 2 * allocation.SizeInBytes;
    heap_desc.Alignment = allocation.Alignment;
    heap_desc.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap_desc.Properties.CreationNodeMask = heap_desc.Properties.VisibleNodeMask = 1;
    heap_desc.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES;
    CHECK(ID3D12Device_CreateHeap(device, &heap_desc, &IID_ID3D12Heap, (void **)&heap));
    CHECK(ID3D12Device_CreatePlacedResource(device, heap, 0, &texture_desc,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&a));
    CHECK(ID3D12Device_CreatePlacedResource(device, heap, 0, &texture_desc,
            D3D12_RESOURCE_STATE_COPY_SOURCE, NULL, &IID_ID3D12Resource, (void **)&b));
    EXPECT(reject_texture(device, heap, 1, &texture_desc, "misaligned texture placement"));
    EXPECT(reject_texture(device, heap, heap_desc.SizeInBytes, &texture_desc, "out-of-bounds texture placement"));
    invalid_desc = texture_desc;
    invalid_desc.Width = 8;
    EXPECT(accept_alias(device, heap, 0, &invalid_desc, "different description aliasing an occupied slot"));

    ID3D12Device_GetCopyableFootprints(device, &texture_desc, 0, 1, 512,
            &layout, &rows, &row_size, &total_bytes);
    EXPECT(layout.Offset == 512 && layout.Footprint.RowPitch == 256);
    EXPECT(rows == 3 && row_size == 28 && total_bytes == 540);
    buffer_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer_desc.Width = layout.Offset + total_bytes;
    buffer_desc.Height = 1;
    buffer_desc.DepthOrArraySize = buffer_desc.MipLevels = 1;
    buffer_desc.SampleDesc.Count = 1;
    buffer_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    cpu_heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    cpu_heap.CreationNodeMask = cpu_heap.VisibleNodeMask = 1;
    CHECK(ID3D12Device_CreateCommittedResource(device, &cpu_heap, D3D12_HEAP_FLAG_NONE,
            &buffer_desc, D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void **)&upload));
    CHECK(ID3D12Resource_Map(upload, 0, &no_read, (void **)&mapped));
    EXPECT(mapped != NULL);
    memset(mapped, 0xcd, (SIZE_T)buffer_desc.Width);
    for (y = 0; y < 3; ++y)
        for (x = 0; x < 7; ++x)
            pixel_pattern(x, y, mapped + layout.Offset + y * layout.Footprint.RowPitch + x * 4);
    ID3D12Resource_Unmap(upload, 0, &upload_range);
    mapped = NULL;
    cpu_heap.Type = D3D12_HEAP_TYPE_READBACK;
    for (i = 0; i < 2; ++i)
        CHECK(ID3D12Device_CreateCommittedResource(device, &cpu_heap, D3D12_HEAP_FLAG_NONE,
                &buffer_desc, D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&readback[i]));
    CHECK(ID3D12Device_CreateCommandQueue(device, &queue_desc, &IID_ID3D12CommandQueue, (void **)&queue));
    CHECK(ID3D12Device_CreateCommandAllocator(device, D3D12_COMMAND_LIST_TYPE_DIRECT,
            &IID_ID3D12CommandAllocator, (void **)&allocator));
    CHECK(ID3D12Device_CreateCommandList(device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT,
            allocator, NULL, &IID_ID3D12GraphicsCommandList, (void **)&list));
    CHECK(ID3D12Device_CreateFence(device, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&fence));
    if (!(event = CreateEventW(NULL, FALSE, FALSE, NULL))) goto done;
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
    barrier.Aliasing.pResourceAfter = a;
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
    src.pResource = upload;
    src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint = layout;
    dst.pResource = a;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    ID3D12GraphicsCommandList_CopyTextureRegion(list, &dst, 0, 0, 0, &src, NULL);
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = a;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
    barrier.Aliasing.pResourceBefore = a;
    barrier.Aliasing.pResourceAfter = b;
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
    src.pResource = b;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 0;
    dst.pResource = readback[0];
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = layout;
    ID3D12GraphicsCommandList_CopyTextureRegion(list, &dst, 0, 0, 0, &src, NULL);
    CHECK(ID3D12GraphicsCommandList_Close(list));
    submitted = (ID3D12CommandList *)list;
    ID3D12CommandQueue_ExecuteCommandLists(queue, 1, &submitted);
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, 1, event));
    CHECK(ID3D12CommandQueue_Signal(queue, fence, 1));
    EXPECT(WaitForSingleObject(event, 10000) == WAIT_OBJECT_0);
    EXPECT(ID3D12Fence_GetCompletedValue(fence) == 1);
    EXPECT(verify_pixels(readback[0], &layout, "texture alias upload/readback"));

    CHECK(ID3D12CommandAllocator_Reset(allocator));
    CHECK(ID3D12GraphicsCommandList_Reset(list, allocator, NULL));
    ID3D12Resource_Release(a);
    a = NULL;
    ID3D12Resource_Release(b);
    b = NULL;
    CHECK(ID3D12Device_CreatePlacedResource(device, heap, 0, &texture_desc,
            D3D12_RESOURCE_STATE_COPY_SOURCE, NULL, &IID_ID3D12Resource, (void **)&recreated));
    barrier.Aliasing.pResourceBefore = NULL;
    barrier.Aliasing.pResourceAfter = recreated;
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
    src.pResource = recreated;
    dst.pResource = readback[1];
    ID3D12GraphicsCommandList_CopyTextureRegion(list, &dst, 0, 0, 0, &src, NULL);
    CHECK(ID3D12GraphicsCommandList_Close(list));
    ID3D12CommandQueue_ExecuteCommandLists(queue, 1, &submitted);
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, 2, event));
    CHECK(ID3D12CommandQueue_Signal(queue, fence, 2));
    EXPECT(WaitForSingleObject(event, 10000) == WAIT_OBJECT_0);
    EXPECT(ID3D12Fence_GetCompletedValue(fence) == 2);
    EXPECT(verify_pixels(readback[1], &layout, "recreated texture preserves heap slot storage"));
    puts("PASS: experimental texture heap slot persistence, upload and readback (no game or performance tested)");
    result = 0;
done:
    if (mapped) ID3D12Resource_Unmap(upload, 0, &upload_range);
    if (fence) ID3D12Fence_Release(fence);
    if (event) CloseHandle(event);
    if (list) ID3D12GraphicsCommandList_Release(list);
    if (allocator) ID3D12CommandAllocator_Release(allocator);
    if (queue) ID3D12CommandQueue_Release(queue);
    if (upload) ID3D12Resource_Release(upload);
    for (i = 0; i < 2; ++i)
        if (readback[i]) ID3D12Resource_Release(readback[i]);
    if (a) ID3D12Resource_Release(a);
    if (b) ID3D12Resource_Release(b);
    if (recreated) ID3D12Resource_Release(recreated);
    if (heap) ID3D12Heap_Release(heap);
    if (device) ID3D12Device_Release(device);
    FreeLibrary(module);
    return result;
}
