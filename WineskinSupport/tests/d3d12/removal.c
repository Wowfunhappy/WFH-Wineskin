/* Device-removal fence notifications; this test submits no GPU rendering work. */
#define COBJMACROS
#include <stdio.h>
#include "windows.h"
#include "d3d12.h"
#include "initguid.h"

struct null_wait
{
    ID3D12Fence *fence;
    HANDLE started;
    HRESULT result;
};

static DWORD WINAPI wait_without_event(void *arg)
{
    struct null_wait *wait = arg;
    SetEvent(wait->started);
    wait->result = ID3D12Fence_SetEventOnCompletion(wait->fence, 1, NULL);
    ID3D12Fence_Release(wait->fence);
    return 0;
}

int main(int argc, char **argv)
{
    HRESULT (WINAPI *create_device)(IUnknown *, D3D_FEATURE_LEVEL, REFIID, void **);
    D3D12_COMMAND_QUEUE_DESC desc = {0};
    ID3D12Device *device = NULL;
    ID3D12CommandQueue *queue = NULL;
    ID3D12CommandAllocator *allocator = NULL;
    ID3D12GraphicsCommandList *list = NULL;
    ID3D12CommandList *submitted;
    ID3D12Fence *fence = NULL, *second = NULL, *spare = NULL;
    struct null_wait wait = {0};
    HMODULE module;
    HANDLE event = NULL, second_event = NULL, thread = NULL;
    HRESULT hr, removed;
    int result = 1;

#define CHECK(call) do { hr = (call); printf("%s: %#lx\n", #call, (unsigned long)hr); \
    fflush(stdout); if (FAILED(hr)) goto done; } while (0)
#define REQUIRE(test) do { if (!(test)) { printf("FAIL: %s\n", #test); goto done; } } while (0)

    module = LoadLibraryA(argc > 1 ? argv[1] : "d3d12.dll");
    if (!module) { printf("LoadLibrary: error %lu\n", GetLastError()); return 1; }
    create_device = (void *)GetProcAddress(module, "D3D12CreateDevice");
    if (!create_device) goto done;
    CHECK(create_device(NULL, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&device));
    CHECK(ID3D12Device_CreateCommandQueue(device, &desc, &IID_ID3D12CommandQueue, (void **)&queue));
    CHECK(ID3D12Device_CreateCommandAllocator(device, D3D12_COMMAND_LIST_TYPE_DIRECT,
            &IID_ID3D12CommandAllocator, (void **)&allocator));
    CHECK(ID3D12Device_CreateCommandList(device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT,
            allocator, NULL, &IID_ID3D12GraphicsCommandList, (void **)&list));
    CHECK(ID3D12Device_CreateFence(device, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&fence));
    CHECK(ID3D12Device_CreateFence(device, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&second));
    /* Exercise unlinking a fence while others remain registered. */
    CHECK(ID3D12Device_CreateFence(device, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&spare));
    ID3D12Fence_Release(spare);
    spare = NULL;
    event = CreateEventW(NULL, TRUE, FALSE, NULL);
    second_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    wait.started = CreateEventW(NULL, TRUE, FALSE, NULL);
    REQUIRE(event && second_event && wait.started);
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, 1, event));
    CHECK(ID3D12Fence_SetEventOnCompletion(second, 7, second_event));
    REQUIRE(WaitForSingleObject(event, 0) == WAIT_TIMEOUT);
    wait.fence = fence;
    wait.result = S_OK;
    ID3D12Fence_AddRef(fence);
    thread = CreateThread(NULL, 0, wait_without_event, &wait, 0, NULL);
    if (!thread) { ID3D12Fence_Release(fence); goto done; }
    REQUIRE(WaitForSingleObject(wait.started, 1000) == WAIT_OBJECT_0);
    REQUIRE(WaitForSingleObject(thread, 50) == WAIT_TIMEOUT);

    /* Submitting an open command list is invalid and must remove this device. */
    submitted = (ID3D12CommandList *)list;
    ID3D12CommandQueue_ExecuteCommandLists(queue, 1, &submitted);
    removed = ID3D12Device_GetDeviceRemovedReason(device);
    REQUIRE(removed == DXGI_ERROR_INVALID_CALL);
    REQUIRE(WaitForSingleObject(event, 1000) == WAIT_OBJECT_0);
    REQUIRE(WaitForSingleObject(second_event, 1000) == WAIT_OBJECT_0);
    REQUIRE(WaitForSingleObject(thread, 1000) == WAIT_OBJECT_0);
    REQUIRE(wait.result == removed);
    REQUIRE(ID3D12Fence_GetCompletedValue(fence) == ~(UINT64)0);
    REQUIRE(ID3D12Fence_GetCompletedValue(second) == ~(UINT64)0);
    ResetEvent(event);
    hr = ID3D12Fence_SetEventOnCompletion(fence, 1, event);
    REQUIRE(hr == removed && WaitForSingleObject(event, 0) == WAIT_TIMEOUT);
    REQUIRE(ID3D12Fence_SetEventOnCompletion(fence, 1, NULL) == removed);
    REQUIRE(ID3D12Fence_Signal(fence, 1) == removed);
    REQUIRE(ID3D12CommandQueue_Signal(queue, fence, 1) == removed);
    puts("PASS: removed device wakes both fence events and NULL-event waiter; later waits fail immediately");
    result = 0;
done:
    if (thread && WaitForSingleObject(thread, 0) != WAIT_OBJECT_0)
    {
        /* Allow failure cleanup before removal without destroying a waiting fence. */
        if (fence) ID3D12Fence_Signal(fence, 1);
        if (WaitForSingleObject(thread, 1000) != WAIT_OBJECT_0)
        {
            puts("FAIL: fence waiter remained blocked; ending isolated test process");
            fflush(stdout);
            ExitProcess(1);
        }
    }
    if (thread) CloseHandle(thread);
    if (wait.started) CloseHandle(wait.started);
    if (event) CloseHandle(event);
    if (second_event) CloseHandle(second_event);
    if (spare) ID3D12Fence_Release(spare);
    if (second) ID3D12Fence_Release(second);
    if (fence) ID3D12Fence_Release(fence);
    if (list) ID3D12GraphicsCommandList_Release(list);
    if (allocator) ID3D12CommandAllocator_Release(allocator);
    if (queue) ID3D12CommandQueue_Release(queue);
    if (device) ID3D12Device_Release(device);
    FreeLibrary(module);
    return result;
}
