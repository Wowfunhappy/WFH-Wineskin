/* Full mip-chain and array-subresource upload/readback regression. */
#define COBJMACROS
#define WIDL_C_INLINE_WRAPPERS
#include <stdio.h>
#include <string.h>
#include "windows.h"
#include "d3d12.h"

int main(int argc, char **argv)
{
    const char *dll_path = argc > 1 ? argv[1] : "d3d12.dll";
    static const UINT64 expected_offsets[6] = {0, 1024, 1536, 2048, 3072, 3584};
    static const UINT expected_dimensions[6] = {4, 2, 1, 4, 2, 1};
    static const BYTE pixels[4][4] = {{17, 33, 65, 255}, {80, 16, 192, 128},
            {12, 240, 5, 63}, {250, 132, 99, 0}};
    HRESULT (WINAPI *create_device)(IUnknown *, D3D_FEATURE_LEVEL, REFIID, void **);
    ID3D12Device *device = NULL;
    ID3D12Heap *heap = NULL;
    ID3D12Resource *texture = NULL, *upload = NULL, *readback = NULL;
    ID3D12CommandQueue *queue = NULL;
    ID3D12CommandAllocator *allocator = NULL;
    ID3D12GraphicsCommandList *list = NULL;
    ID3D12CommandList *submitted;
    ID3D12Fence *fence = NULL;
    D3D12_RESOURCE_DESC texture_desc = {0}, actual_desc, buffer_desc = {0};
    D3D12_RESOURCE_ALLOCATION_INFO allocation;
    D3D12_HEAP_DESC heap_desc = {0};
    D3D12_HEAP_PROPERTIES cpu_heap = {0};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT layouts[6] = {{0}};
    D3D12_TEXTURE_COPY_LOCATION src = {0}, dst = {0};
    D3D12_RESOURCE_BARRIER barrier = {0};
    D3D12_COMMAND_QUEUE_DESC queue_desc = {0};
    D3D12_RANGE no_access = {0, 0}, data_range = {0, 0};
    UINT64 row_sizes[6] = {0}, total_bytes = 0;
    UINT rows[6] = {0}, x, y, i;
    BYTE *upload_map = NULL, *readback_map = NULL;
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
    texture_desc.Width = texture_desc.Height = 4;
    texture_desc.DepthOrArraySize = 2;
    texture_desc.MipLevels = 0;
    texture_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    texture_desc.SampleDesc.Count = 1;
    allocation = ID3D12Device_GetResourceAllocationInfo(device, 0, 1, &texture_desc);
    EXPECT(allocation.SizeInBytes == 65536 && allocation.Alignment == 65536);
    heap_desc.SizeInBytes = allocation.SizeInBytes;
    heap_desc.Alignment = allocation.Alignment;
    heap_desc.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap_desc.Properties.CreationNodeMask = heap_desc.Properties.VisibleNodeMask = 1;
    heap_desc.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES;
    CHECK(ID3D12Device_CreateHeap(device, &heap_desc, &IID_ID3D12Heap, (void **)&heap));
    CHECK(ID3D12Device_CreatePlacedResource(device, heap, 0, &texture_desc,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&texture));
    actual_desc = ID3D12Resource_GetDesc(texture);
    EXPECT(actual_desc.MipLevels == 3 && actual_desc.DepthOrArraySize == 2);
    EXPECT(actual_desc.Width == 4 && actual_desc.Height == 4);
    puts("PASS: MipLevels=0 normalizes to three levels for each array layer");

    ID3D12Device_GetCopyableFootprints(device, &texture_desc, 0, 6, 0,
            layouts, rows, row_sizes, &total_bytes);
    EXPECT(total_bytes == 3588);
    for (i = 0; i < 6; ++i)
    {
        printf("subresource %u: offset %I64u, %ux%u, pitch %u, rows %u, row bytes %I64u\n",
                i, layouts[i].Offset, layouts[i].Footprint.Width, layouts[i].Footprint.Height,
                layouts[i].Footprint.RowPitch, rows[i], row_sizes[i]);
        EXPECT(layouts[i].Offset == expected_offsets[i]);
        EXPECT(layouts[i].Footprint.Format == DXGI_FORMAT_R8G8B8A8_UNORM);
        EXPECT(layouts[i].Footprint.Width == expected_dimensions[i]);
        EXPECT(layouts[i].Footprint.Height == expected_dimensions[i]);
        EXPECT(layouts[i].Footprint.Depth == 1 && layouts[i].Footprint.RowPitch == 256);
        EXPECT(rows[i] == expected_dimensions[i] && row_sizes[i] == expected_dimensions[i] * 4);
    }
    puts("PASS: all six mip/layer footprints and total size match");

    buffer_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer_desc.Width = total_bytes;
    buffer_desc.Height = 1;
    buffer_desc.DepthOrArraySize = buffer_desc.MipLevels = 1;
    buffer_desc.SampleDesc.Count = 1;
    buffer_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    cpu_heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    cpu_heap.CreationNodeMask = cpu_heap.VisibleNodeMask = 1;
    CHECK(ID3D12Device_CreateCommittedResource(device, &cpu_heap, D3D12_HEAP_FLAG_NONE,
            &buffer_desc, D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void **)&upload));
    CHECK(ID3D12Resource_Map(upload, 0, &no_access, (void **)&upload_map));
    EXPECT(upload_map != NULL);
    memset(upload_map, 0xcd, (SIZE_T)total_bytes);
    for (y = 0; y < 2; ++y)
        for (x = 0; x < 2; ++x)
            memcpy(upload_map + layouts[4].Offset + y * layouts[4].Footprint.RowPitch + x * 4,
                    pixels[y * 2 + x], 4);
    data_range.End = (SIZE_T)total_bytes;
    ID3D12Resource_Unmap(upload, 0, &data_range);
    upload_map = NULL;
    cpu_heap.Type = D3D12_HEAP_TYPE_READBACK;
    CHECK(ID3D12Device_CreateCommittedResource(device, &cpu_heap, D3D12_HEAP_FLAG_NONE,
            &buffer_desc, D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&readback));

    CHECK(ID3D12Device_CreateCommandQueue(device, &queue_desc, &IID_ID3D12CommandQueue, (void **)&queue));
    CHECK(ID3D12Device_CreateCommandAllocator(device, D3D12_COMMAND_LIST_TYPE_DIRECT,
            &IID_ID3D12CommandAllocator, (void **)&allocator));
    CHECK(ID3D12Device_CreateCommandList(device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT,
            allocator, NULL, &IID_ID3D12GraphicsCommandList, (void **)&list));
    CHECK(ID3D12Device_CreateFence(device, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&fence));
    if (!(event = CreateEventW(NULL, FALSE, FALSE, NULL))) goto done;
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
    barrier.Aliasing.pResourceAfter = texture;
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
    src.pResource = upload;
    src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint = layouts[4];
    dst.pResource = texture;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst.SubresourceIndex = 4; /* mip 1 + array layer 1 * three mips. */
    ID3D12GraphicsCommandList_CopyTextureRegion(list, &dst, 0, 0, 0, &src, NULL);
    memset(&barrier, 0, sizeof(barrier));
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = texture;
    barrier.Transition.Subresource = 4;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
    src.pResource = texture;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 4;
    dst.pResource = readback;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = layouts[4];
    ID3D12GraphicsCommandList_CopyTextureRegion(list, &dst, 0, 0, 0, &src, NULL);
    CHECK(ID3D12GraphicsCommandList_Close(list));
    submitted = (ID3D12CommandList *)list;
    ID3D12CommandQueue_ExecuteCommandLists(queue, 1, &submitted);
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, 1, event));
    CHECK(ID3D12CommandQueue_Signal(queue, fence, 1));
    EXPECT(WaitForSingleObject(event, 10000) == WAIT_OBJECT_0);
    EXPECT(ID3D12Fence_GetCompletedValue(fence) == 1);

    data_range.Begin = (SIZE_T)layouts[4].Offset;
    data_range.End = data_range.Begin + layouts[4].Footprint.RowPitch + 8;
    CHECK(ID3D12Resource_Map(readback, 0, &data_range, (void **)&readback_map));
    EXPECT(readback_map != NULL);
    for (y = 0; y < 2; ++y)
        for (x = 0; x < 2; ++x)
        {
            const BYTE *pixel = readback_map + layouts[4].Offset + y * layouts[4].Footprint.RowPitch + x * 4;
            const BYTE *expected = pixels[y * 2 + x];
            if (memcmp(pixel, expected, 4))
            {
                printf("FAIL: layer1 mip1 (%u,%u)={%u,%u,%u,%u}, expected {%u,%u,%u,%u}\n",
                        x, y, pixel[0], pixel[1], pixel[2], pixel[3],
                        expected[0], expected[1], expected[2], expected[3]);
                goto done;
            }
        }
    ID3D12Resource_Unmap(readback, 0, &no_access);
    readback_map = NULL;
    puts("PASS: layer1 mip1 upload/readback preserves all four distinct pixels");
    puts("PASS: full mip-chain and array subresource regression (no game or performance tested)");
    result = 0;
done:
    if (upload_map) ID3D12Resource_Unmap(upload, 0, &no_access);
    if (readback_map) ID3D12Resource_Unmap(readback, 0, &no_access);
    if (event) CloseHandle(event);
    if (fence) ID3D12Fence_Release(fence);
    if (list) ID3D12GraphicsCommandList_Release(list);
    if (allocator) ID3D12CommandAllocator_Release(allocator);
    if (queue) ID3D12CommandQueue_Release(queue);
    if (readback) ID3D12Resource_Release(readback);
    if (upload) ID3D12Resource_Release(upload);
    if (texture) ID3D12Resource_Release(texture);
    if (heap) ID3D12Heap_Release(heap);
    if (device) ID3D12Device_Release(device);
    FreeLibrary(module);
    return result;
}
