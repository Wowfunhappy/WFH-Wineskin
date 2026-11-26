/* D3D12 bring-up gate. Success here is not a rendering or performance result. */
#define COBJMACROS
#include <stdio.h>
#include "windows.h"
#include "d3d12.h"
#include "initguid.h"

static const IID unsupported_iid = {0xb07db82b, 0x52d1, 0x4ad0, {0x91, 0x2e, 0x83, 0xad, 0x67, 0x35, 0x21, 0xf7}};

static BOOL check_interface(IUnknown *object, REFIID iid, const char *name)
{
    IUnknown *base = NULL, *iface = NULL, *identity = NULL;
    HRESULT hr;
    BOOL ok = FALSE;

    if (FAILED(hr = IUnknown_QueryInterface(object, &IID_IUnknown, (void **)&base))) goto done;
    if (FAILED(hr = IUnknown_QueryInterface(object, iid, (void **)&iface))) goto done;
    if (FAILED(hr = IUnknown_QueryInterface(iface, &IID_IUnknown, (void **)&identity))) goto done;
    ok = base == identity;
done:
    printf("%s interface/identity: %s (hr %#lx)\n", name, ok ? "PASS" : "FAIL", (unsigned long)hr);
    if (identity) IUnknown_Release(identity);
    if (iface) IUnknown_Release(iface);
    if (base) IUnknown_Release(base);
    return ok;
}

static BOOL check_unknown_interface(IUnknown *object, const char *name)
{
    void *result = (void *)0xdeadbeef;
    HRESULT hr = IUnknown_QueryInterface(object, &unsupported_iid, &result);
    BOOL ok = hr == E_NOINTERFACE && !result;
    printf("%s unsupported interface clears output: %s (hr %#lx)\n",
            name, ok ? "PASS" : "FAIL", (unsigned long)hr);
    if (SUCCEEDED(hr) && result && result != (void *)0xdeadbeef) IUnknown_Release((IUnknown *)result);
    return ok;
}

static BOOL check_child(ID3D12DeviceChild *child, ID3D12Device *device, const char *name)
{
    ID3D12Device *parent = NULL;
    HRESULT hr = ID3D12DeviceChild_GetDevice(child, &IID_ID3D12Device, (void **)&parent);
    BOOL ok = SUCCEEDED(hr) && parent == device;
    printf("%s GetDevice: %s (hr %#lx)\n", name, ok ? "PASS" : "FAIL", (unsigned long)hr);
    if (parent) ID3D12Device_Release(parent);
    return ok;
}

int main(int argc, char **argv)
{
    HRESULT (WINAPI *create_device)(IUnknown *, D3D_FEATURE_LEVEL, REFIID, void **);
    D3D12_COMMAND_QUEUE_DESC desc = {0};
    ID3D12Device *device = NULL;
    ID3D12Device2 *device2 = NULL;
    ID3D12CommandQueue *queue = NULL;
    ID3D12CommandAllocator *allocator = NULL;
    ID3D12GraphicsCommandList *list = NULL;
    ID3D12GraphicsCommandList *invalid_list = NULL;
    ID3D12CommandList *submitted;
    ID3D12Fence *fence = NULL;
    HMODULE module;
    HANDLE event = NULL;
    HANDLE second_event = NULL;
    HRESULT hr;
    int result = 1;
    const char *dll_path = argc > 1 ? argv[1] : "d3d12.dll";

#define CHECK(call) do { hr = (call); printf("%s: %#lx\n", #call, (unsigned long)hr); \
    fflush(stdout); if (FAILED(hr)) goto done; } while (0)
#define EXPECT(test) do { if (!(test)) { printf("FAIL: %s\n", #test); goto done; } } while (0)
#define EXPECT_HR(call, expected) do { hr = (call); printf("%s: %#lx (expected %#lx)\n", \
    #call, (unsigned long)hr, (unsigned long)(expected)); fflush(stdout); if (hr != (expected)) goto done; } while (0)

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
    EXPECT(check_interface((IUnknown *)device, &IID_ID3D12Device, "device"));
    EXPECT(check_interface((IUnknown *)device, &IID_ID3D12Object, "device object"));
    EXPECT(check_interface((IUnknown *)device, &IID_ID3D12Device1, "device1"));
    EXPECT(check_interface((IUnknown *)device, &IID_ID3D12Device2, "device2"));
    CHECK(ID3D12Device_QueryInterface(device, &IID_ID3D12Device2, (void **)&device2));
    EXPECT(ID3D12Device2_GetNodeCount(device2) == 1);
    EXPECT(check_unknown_interface((IUnknown *)device, "device"));
    CHECK(ID3D12Device_CreateCommandQueue(device, &desc, &IID_ID3D12CommandQueue, (void **)&queue));
    EXPECT(check_interface((IUnknown *)queue, &IID_ID3D12CommandQueue, "queue"));
    EXPECT(check_interface((IUnknown *)queue, &IID_ID3D12Pageable, "queue pageable"));
    EXPECT(check_unknown_interface((IUnknown *)queue, "queue"));
    EXPECT(check_child((ID3D12DeviceChild *)queue, device, "queue"));
    CHECK(ID3D12Device_CreateCommandAllocator(device, D3D12_COMMAND_LIST_TYPE_DIRECT,
            &IID_ID3D12CommandAllocator, (void **)&allocator));
    EXPECT(check_interface((IUnknown *)allocator, &IID_ID3D12CommandAllocator, "allocator"));
    EXPECT(check_interface((IUnknown *)allocator, &IID_ID3D12Pageable, "allocator pageable"));
    EXPECT(check_unknown_interface((IUnknown *)allocator, "allocator"));
    EXPECT(check_child((ID3D12DeviceChild *)allocator, device, "allocator"));
    CHECK(ID3D12Device_CreateCommandList(device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT,
            allocator, NULL, &IID_ID3D12GraphicsCommandList, (void **)&list));
    EXPECT(check_interface((IUnknown *)list, &IID_ID3D12GraphicsCommandList, "graphics list"));
    EXPECT(check_interface((IUnknown *)list, &IID_ID3D12CommandList, "command list"));
    EXPECT(check_unknown_interface((IUnknown *)list, "list"));
    EXPECT(check_child((ID3D12DeviceChild *)list, device, "list"));
    EXPECT(ID3D12GraphicsCommandList_GetType(list) == D3D12_COMMAND_LIST_TYPE_DIRECT);
    EXPECT_HR(ID3D12CommandAllocator_Reset(allocator), E_FAIL);
    EXPECT_HR(ID3D12GraphicsCommandList_Reset(list, allocator, NULL), E_FAIL);
    CHECK(ID3D12GraphicsCommandList_Close(list));
    CHECK(ID3D12Device_CreateFence(device, 7, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&fence));
    EXPECT(check_interface((IUnknown *)fence, &IID_ID3D12Fence, "fence"));
    EXPECT(check_interface((IUnknown *)fence, &IID_ID3D12Pageable, "fence pageable"));
    EXPECT(check_unknown_interface((IUnknown *)fence, "fence"));
    EXPECT(check_child((ID3D12DeviceChild *)fence, device, "fence"));
    EXPECT(ID3D12Fence_GetCompletedValue(fence) == 7);
    if (!(event = CreateEventW(NULL, FALSE, FALSE, NULL))) goto done;
    if (!(second_event = CreateEventW(NULL, FALSE, FALSE, NULL))) goto done;
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, 7, event));
    EXPECT(WaitForSingleObject(event, 10000) == WAIT_OBJECT_0);
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, 9, event));
    EXPECT(WaitForSingleObject(event, 0) == WAIT_TIMEOUT);
    CHECK(ID3D12Fence_Signal(fence, 9));
    EXPECT(WaitForSingleObject(event, 10000) == WAIT_OBJECT_0);
    EXPECT(ID3D12Fence_GetCompletedValue(fence) == 9);
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, 11, event));
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, 11, second_event));
    EXPECT(WaitForSingleObject(event, 0) == WAIT_TIMEOUT);
    EXPECT(WaitForSingleObject(second_event, 0) == WAIT_TIMEOUT);
    submitted = (ID3D12CommandList *)list;
    ID3D12CommandQueue_ExecuteCommandLists(queue, 1, &submitted);
    CHECK(ID3D12CommandQueue_Signal(queue, fence, 11));
    if (WaitForSingleObject(event, 10000) != WAIT_OBJECT_0)
    {
        puts("FAIL: queue completion timed out or wait failed");
        goto done;
    }
    EXPECT(WaitForSingleObject(second_event, 10000) == WAIT_OBJECT_0);
    EXPECT(ID3D12Fence_GetCompletedValue(fence) == 11);
    CHECK(ID3D12CommandAllocator_Reset(allocator));
    CHECK(ID3D12GraphicsCommandList_Reset(list, allocator, NULL));
    CHECK(ID3D12GraphicsCommandList_Close(list));
    ID3D12CommandQueue_ExecuteCommandLists(queue, 1, &submitted);
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, 12, event));
    CHECK(ID3D12CommandQueue_Signal(queue, fence, 12));
    EXPECT(WaitForSingleObject(event, 10000) == WAIT_OBJECT_0);
    EXPECT(ID3D12Fence_GetCompletedValue(fence) == 12);
    CHECK(ID3D12CommandAllocator_Reset(allocator));
    /* A failed Close may permanently invalidate the list: use a separate object. */
    CHECK(ID3D12Device_CreateCommandList(device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT,
            allocator, NULL, &IID_ID3D12GraphicsCommandList, (void **)&invalid_list));
    CHECK(ID3D12GraphicsCommandList_Close(invalid_list));
    EXPECT_HR(ID3D12GraphicsCommandList_Close(invalid_list), E_FAIL);
    puts("PASS: COM identity, command lifecycle, CPU/queue fences, event fan-out and allocator reuse (no rendering tested)");
    result = 0;
done:
    if (fence) ID3D12Fence_Release(fence);
    if (event) CloseHandle(event);
    if (second_event) CloseHandle(second_event);
    if (list) ID3D12GraphicsCommandList_Release(list);
    if (invalid_list) ID3D12GraphicsCommandList_Release(invalid_list);
    if (allocator) ID3D12CommandAllocator_Release(allocator);
    if (queue) ID3D12CommandQueue_Release(queue);
    if (device) ID3D12Device_Release(device);
    if (device2) ID3D12Device2_Release(device2);
    FreeLibrary(module);
    return result;
}
