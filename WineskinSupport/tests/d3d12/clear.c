/* Offscreen D3D12 clear/readback gate. This is not a game or frame-rate test. */
#define COBJMACROS
#define WIDL_C_INLINE_WRAPPERS
#include <stdio.h>
#include <string.h>
#include "windows.h"
#include "d3d12.h"

static void transition(ID3D12GraphicsCommandList *list, ID3D12Resource *texture,
        D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER barrier = {0};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = texture;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
}

static void copy_texture(ID3D12GraphicsCommandList *list, ID3D12Resource *texture,
        ID3D12Resource *readback, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT *layout)
{
    D3D12_TEXTURE_COPY_LOCATION src = {0}, dst = {0};
    src.pResource = texture;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst.pResource = readback;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = *layout;
    ID3D12GraphicsCommandList_CopyTextureRegion(list, &dst, 0, 0, 0, &src, NULL);
}

static BOOL check_pixels(ID3D12Resource *readback, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT *layout,
        const BYTE expected[4], const char *label)
{
    D3D12_RANGE read_range, written_range = {0, 0};
    UINT x, y, width = layout->Footprint.Width, height = layout->Footprint.Height;
    BYTE *mapped = NULL;
    HRESULT hr;
    BOOL ok = TRUE;

    read_range.Begin = (SIZE_T)layout->Offset;
    read_range.End = (SIZE_T)(layout->Offset + (height - 1) * layout->Footprint.RowPitch + width * 4);
    hr = ID3D12Resource_Map(readback, 0, &read_range, (void **)&mapped);
    if (FAILED(hr) || !mapped)
    {
        printf("FAIL: %s Map hr %#lx\n", label, (unsigned long)hr);
        return FALSE;
    }
    for (y = 0; y < height && ok; ++y)
        for (x = 0; x < width; ++x)
        {
            const BYTE *pixel = mapped + layout->Offset + y * layout->Footprint.RowPitch + x * 4;
            if (memcmp(pixel, expected, 4))
            {
                printf("FAIL: %s pixel (%u,%u) = {%u,%u,%u,%u}, expected {%u,%u,%u,%u}\n",
                        label, x, y, pixel[0], pixel[1], pixel[2], pixel[3],
                        expected[0], expected[1], expected[2], expected[3]);
                ok = FALSE;
                break;
            }
        }
    ID3D12Resource_Unmap(readback, 0, &written_range);
    if (ok) printf("PASS: %s (%u pixels)\n", label, width * height);
    return ok;
}

int main(int argc, char **argv)
{
    HRESULT (WINAPI *create_device)(IUnknown *, D3D_FEATURE_LEVEL, REFIID, void **);
    const char *dll_path = argc > 1 ? argv[1] : "d3d12.dll";
    const FLOAT red[4] = {1.0f, 0.0f, 0.0f, 1.0f};
    const FLOAT blue[4] = {0.0f, 0.0f, 1.0f, 1.0f}, green[4] = {0.0f, 1.0f, 0.0f, 1.0f};
    const BYTE red_bytes[4] = {255, 0, 0, 255}, blue_bytes[4] = {0, 0, 255, 255};
    const BYTE green_bytes[4] = {0, 255, 0, 255};
    const UINT width = 7, height = 3;
    const UINT64 base_offset = 512;
    ID3D12Device *device = NULL;
    ID3D12CommandQueue *queue = NULL;
    ID3D12CommandAllocator *allocator = NULL;
    ID3D12CommandAllocator *second_allocator = NULL;
    ID3D12GraphicsCommandList *list = NULL;
    ID3D12GraphicsCommandList *second_list = NULL;
    ID3D12CommandList *submitted[2];
    ID3D12Fence *fence = NULL;
    ID3D12Resource *texture = NULL, *readback = NULL;
    ID3D12Resource *texture_b = NULL, *readback_b = NULL;
    ID3D12DescriptorHeap *rtv_heap = NULL;
    D3D12_COMMAND_QUEUE_DESC queue_desc = {0};
    D3D12_HEAP_PROPERTIES heap = {0};
    D3D12_RESOURCE_DESC texture_desc = {0}, buffer_desc = {0};
    D3D12_DESCRIPTOR_HEAP_DESC rtv_desc = {0};
    D3D12_CPU_DESCRIPTOR_HANDLE rtv;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout = {0};
    UINT64 row_size = 0, total_bytes = 0;
    UINT rows = 0;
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
    if (!create_device)
    {
        printf("GetProcAddress(D3D12CreateDevice): error %lu\n", GetLastError());
        goto done;
    }
    CHECK(create_device(NULL, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&device));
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
    texture_desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    texture_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1;
    CHECK(ID3D12Device_CreateCommittedResource(device, &heap, D3D12_HEAP_FLAG_NONE,
            &texture_desc, D3D12_RESOURCE_STATE_RENDER_TARGET, NULL, &IID_ID3D12Resource, (void **)&texture));
    CHECK(ID3D12Device_CreateCommittedResource(device, &heap, D3D12_HEAP_FLAG_NONE,
            &texture_desc, D3D12_RESOURCE_STATE_RENDER_TARGET, NULL, &IID_ID3D12Resource, (void **)&texture_b));

    rtv_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rtv_desc.NumDescriptors = 1;
    CHECK(ID3D12Device_CreateDescriptorHeap(device, &rtv_desc, &IID_ID3D12DescriptorHeap, (void **)&rtv_heap));
    rtv = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(rtv_heap);
    EXPECT(rtv.ptr != 0);
    ID3D12Device_CreateRenderTargetView(device, texture, NULL, rtv);

    ID3D12Device_GetCopyableFootprints(device, &texture_desc, 0, 1, base_offset,
            &layout, &rows, &row_size, &total_bytes);
    printf("Footprint: offset=%llu pitch=%u rows=%u row-size=%llu total=%llu\n",
            (unsigned long long)layout.Offset, layout.Footprint.RowPitch, rows,
            (unsigned long long)row_size, (unsigned long long)total_bytes);
    EXPECT(layout.Offset == base_offset);
    EXPECT(layout.Footprint.Format == DXGI_FORMAT_R8G8B8A8_UNORM);
    EXPECT(layout.Footprint.Width == width && layout.Footprint.Height == height && layout.Footprint.Depth == 1);
    EXPECT(layout.Footprint.RowPitch == D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
    EXPECT(rows == height && row_size == width * 4);
    /* Total bytes excludes BaseOffset and trailing padding of the last row. */
    EXPECT(total_bytes == (height - 1) * layout.Footprint.RowPitch + row_size);

    heap.Type = D3D12_HEAP_TYPE_READBACK;
    buffer_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer_desc.Width = base_offset + total_bytes;
    buffer_desc.Height = 1;
    buffer_desc.DepthOrArraySize = 1;
    buffer_desc.MipLevels = 1;
    buffer_desc.SampleDesc.Count = 1;
    buffer_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    CHECK(ID3D12Device_CreateCommittedResource(device, &heap, D3D12_HEAP_FLAG_NONE,
            &buffer_desc, D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&readback));
    CHECK(ID3D12Device_CreateCommittedResource(device, &heap, D3D12_HEAP_FLAG_NONE,
            &buffer_desc, D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&readback_b));

    ID3D12GraphicsCommandList_ClearRenderTargetView(list, rtv, red, 0, NULL);
    /* Non-shader-visible RTV descriptors are consumed while recording. */
    ID3D12Device_CreateRenderTargetView(device, texture_b, NULL, rtv);
    ID3D12GraphicsCommandList_ClearRenderTargetView(list, rtv, blue, 0, NULL);
    transition(list, texture, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    transition(list, texture_b, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    copy_texture(list, texture, readback, &layout);
    copy_texture(list, texture_b, readback_b, &layout);
    CHECK(ID3D12GraphicsCommandList_Close(list));
    submitted[0] = (ID3D12CommandList *)list;
    ID3D12CommandQueue_ExecuteCommandLists(queue, 1, submitted);
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, 1, event));
    CHECK(ID3D12CommandQueue_Signal(queue, fence, 1));
    EXPECT(WaitForSingleObject(event, 10000) == WAIT_OBJECT_0);
    EXPECT(ID3D12Fence_GetCompletedValue(fence) == 1);
    EXPECT(check_pixels(readback, &layout, red_bytes, "original RTV descriptor clears texture A red"));
    EXPECT(check_pixels(readback_b, &layout, blue_bytes, "rewritten RTV descriptor clears texture B blue"));

    /* Record green then blue; execute blue then green. Record-time work fails
     * the final fresh readback because it would leave the texture blue. */
    ID3D12Device_CreateRenderTargetView(device, texture, NULL, rtv);
    CHECK(ID3D12CommandAllocator_Reset(allocator));
    CHECK(ID3D12GraphicsCommandList_Reset(list, allocator, NULL));
    transition(list, texture, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    ID3D12GraphicsCommandList_ClearRenderTargetView(list, rtv, green, 0, NULL);
    transition(list, texture, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    CHECK(ID3D12GraphicsCommandList_Close(list));
    CHECK(ID3D12Device_CreateCommandAllocator(device, D3D12_COMMAND_LIST_TYPE_DIRECT,
            &IID_ID3D12CommandAllocator, (void **)&second_allocator));
    CHECK(ID3D12Device_CreateCommandList(device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT,
            second_allocator, NULL, &IID_ID3D12GraphicsCommandList, (void **)&second_list));
    transition(second_list, texture, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    ID3D12GraphicsCommandList_ClearRenderTargetView(second_list, rtv, blue, 0, NULL);
    transition(second_list, texture, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    CHECK(ID3D12GraphicsCommandList_Close(second_list));
    submitted[0] = (ID3D12CommandList *)second_list;
    submitted[1] = (ID3D12CommandList *)list;
    ID3D12CommandQueue_ExecuteCommandLists(queue, 2, submitted);
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, 2, event));
    CHECK(ID3D12CommandQueue_Signal(queue, fence, 2));
    EXPECT(WaitForSingleObject(event, 10000) == WAIT_OBJECT_0);
    EXPECT(ID3D12Fence_GetCompletedValue(fence) == 2);
    CHECK(ID3D12CommandAllocator_Reset(allocator));
    CHECK(ID3D12GraphicsCommandList_Reset(list, allocator, NULL));
    copy_texture(list, texture, readback, &layout);
    CHECK(ID3D12GraphicsCommandList_Close(list));
    submitted[0] = (ID3D12CommandList *)list;
    ID3D12CommandQueue_ExecuteCommandLists(queue, 1, submitted);
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, 3, event));
    CHECK(ID3D12CommandQueue_Signal(queue, fence, 3));
    EXPECT(WaitForSingleObject(event, 10000) == WAIT_OBJECT_0);
    EXPECT(ID3D12Fence_GetCompletedValue(fence) == 3);
    EXPECT(check_pixels(readback, &layout, green_bytes, "queue execution order overrides recording order"));
    puts("PASS: offscreen clear/readback, RTV snapshots and deferred command ordering (no shaders or performance tested)");
    result = 0;
done:
    if (fence) ID3D12Fence_Release(fence);
    if (event) CloseHandle(event);
    if (list) ID3D12GraphicsCommandList_Release(list);
    if (second_list) ID3D12GraphicsCommandList_Release(second_list);
    if (allocator) ID3D12CommandAllocator_Release(allocator);
    if (second_allocator) ID3D12CommandAllocator_Release(second_allocator);
    if (rtv_heap) ID3D12DescriptorHeap_Release(rtv_heap);
    if (readback) ID3D12Resource_Release(readback);
    if (readback_b) ID3D12Resource_Release(readback_b);
    if (texture) ID3D12Resource_Release(texture);
    if (texture_b) ID3D12Resource_Release(texture_b);
    if (queue) ID3D12CommandQueue_Release(queue);
    if (device) ID3D12Device_Release(device);
    FreeLibrary(module);
    return result;
}
