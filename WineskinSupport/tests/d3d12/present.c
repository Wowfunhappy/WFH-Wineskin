/* Windowed D3D12 presentation probe; not an in-game performance test. */
#define COBJMACROS
#define WIDL_C_INLINE_WRAPPERS
#include <stdio.h>
#include "windows.h"
#include "d3d12.h"
#include "dxgi1_4.h"

int main(int argc, char **argv)
{
    HRESULT (WINAPI *create_device)(IUnknown *, D3D_FEATURE_LEVEL, REFIID, void **);
    HRESULT (WINAPI *create_factory)(UINT, REFIID, void **);
    HMODULE module = NULL, dxgi = NULL;
    ID3D12Device *device = NULL, *parent = NULL;
    ID3D12CommandQueue *queue = NULL;
    ID3D12CommandAllocator *allocator = NULL;
    ID3D12GraphicsCommandList *list = NULL;
    ID3D12CommandList *submitted;
    ID3D12DescriptorHeap *heap = NULL;
    ID3D12Resource *buffer = NULL;
    ID3D12Fence *fence = NULL;
    IDXGIFactory2 *factory = NULL;
    IDXGISwapChain1 *chain1 = NULL;
    IDXGISwapChain3 *chain = NULL;
    D3D12_COMMAND_QUEUE_DESC queue_desc = {0};
    D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {0};
    DXGI_SWAP_CHAIN_DESC1 desc = {0}, reported;
    DXGI_SWAP_CHAIN_DESC legacy;
    char tearing_option[2];
    BOOL tearing = GetEnvironmentVariableA("WINESKIN_D3D12_TEST_TEARING", tearing_option, sizeof(tearing_option)) == 1
            && tearing_option[0] == '1';
    D3D12_RESOURCE_BARRIER barrier = {0};
    D3D12_CPU_DESCRIPTOR_HANDLE rtv;
    WNDCLASSA wc = {0};
    RECT rect = {0, 0, 128, 128};
    HWND window = NULL;
    HANDLE event = NULL;
    MSG message;
    HRESULT hr;
    UINT frame;
    DWORD start;
    int result = 1;
    const float green[4] = {0, 1, 0, 1};

#define CHECK(call) do { hr = (call); printf("%s: %#lx\n", #call, (unsigned long)hr); \
    fflush(stdout); if (FAILED(hr)) goto done; } while (0)
#define EXPECT(test) do { if (!(test)) { printf("FAIL: %s\n", #test); goto done; } } while (0)

    if (!(module = LoadLibraryA(argc > 1 ? argv[1] : "d3d12.dll"))) goto done;
    if (!(dxgi = LoadLibraryA("dxgi.dll"))) goto done;
    create_device = (void *)GetProcAddress(module, "D3D12CreateDevice");
    create_factory = (void *)GetProcAddress(dxgi, "CreateDXGIFactory2");
    EXPECT(create_device && create_factory);
    CHECK(create_device(NULL, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&device));
    CHECK(create_factory(0, &IID_IDXGIFactory2, (void **)&factory));
    wc.lpfnWndProc = DefWindowProcA;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.lpszClassName = "D3D12GLPresentationProbe";
    EXPECT(RegisterClassA(&wc));
    AdjustWindowRect(&rect, WS_OVERLAPPEDWINDOW, FALSE);
    window = CreateWindowA(wc.lpszClassName, "D3D12 OpenGL presentation probe", WS_OVERLAPPEDWINDOW,
            100, 100, rect.right - rect.left, rect.bottom - rect.top, NULL, NULL, wc.hInstance, NULL);
    EXPECT(window);
    ShowWindow(window, SW_SHOW);
    while (PeekMessageA(&message, NULL, 0, 0, PM_REMOVE))
    { TranslateMessage(&message); DispatchMessageA(&message); }
    CHECK(ID3D12Device_CreateCommandQueue(device, &queue_desc, &IID_ID3D12CommandQueue, (void **)&queue));
    desc.Width = desc.Height = 128;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    desc.Flags = tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
    CHECK(IDXGIFactory2_CreateSwapChainForHwnd(factory, (IUnknown *)queue, window,
            &desc, NULL, NULL, &chain1));
    CHECK(IDXGISwapChain1_QueryInterface(chain1, &IID_IDXGISwapChain3, (void **)&chain));
    CHECK(IDXGISwapChain3_GetDevice(chain, &IID_ID3D12Device, (void **)&parent));
    EXPECT(parent == device);
    EXPECT(IDXGISwapChain3_GetCurrentBackBufferIndex(chain) == 0);
    CHECK(IDXGISwapChain3_GetDesc1(chain, &reported));
    CHECK(IDXGISwapChain3_GetDesc(chain, &legacy));
    EXPECT(reported.Flags == desc.Flags && legacy.Flags == desc.Flags);
    EXPECT(IDXGISwapChain3_Present(chain, 1, DXGI_PRESENT_ALLOW_TEARING) == DXGI_ERROR_INVALID_CALL);
    if (!tearing) EXPECT(IDXGISwapChain3_Present(chain, 0, DXGI_PRESENT_ALLOW_TEARING) == DXGI_ERROR_INVALID_CALL);
    EXPECT(IDXGISwapChain3_GetCurrentBackBufferIndex(chain) == 0);
    CHECK(IDXGISwapChain3_Present(chain, 0, DXGI_PRESENT_TEST | (tearing ? DXGI_PRESENT_ALLOW_TEARING : 0)));
    EXPECT(IDXGISwapChain3_GetCurrentBackBufferIndex(chain) == 0);
    CHECK(ID3D12Device_CreateCommandAllocator(device, D3D12_COMMAND_LIST_TYPE_DIRECT,
            &IID_ID3D12CommandAllocator, (void **)&allocator));
    CHECK(ID3D12Device_CreateCommandList(device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT,
            allocator, NULL, &IID_ID3D12GraphicsCommandList, (void **)&list));
    heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    heap_desc.NumDescriptors = 1;
    CHECK(ID3D12Device_CreateDescriptorHeap(device, &heap_desc, &IID_ID3D12DescriptorHeap, (void **)&heap));
    rtv = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(heap);
    CHECK(ID3D12Device_CreateFence(device, 0, 0, &IID_ID3D12Fence, (void **)&fence));
    EXPECT(event = CreateEventW(NULL, FALSE, FALSE, NULL));
    for (frame = 0; frame < 4; ++frame)
    {
        if (frame)
        {
            CHECK(ID3D12CommandAllocator_Reset(allocator));
            CHECK(ID3D12GraphicsCommandList_Reset(list, allocator, NULL));
        }
        CHECK(IDXGISwapChain3_GetBuffer(chain, frame % 2, &IID_ID3D12Resource, (void **)&buffer));
        ID3D12Device_CreateRenderTargetView(device, buffer, NULL, rtv);
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = buffer;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
        ID3D12GraphicsCommandList_ClearRenderTargetView(list, rtv, green, 0, NULL);
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
        CHECK(ID3D12GraphicsCommandList_Close(list));
        submitted = (ID3D12CommandList *)list;
        ID3D12CommandQueue_ExecuteCommandLists(queue, 1, &submitted);
        CHECK(IDXGISwapChain3_Present(chain, 0, tearing ? DXGI_PRESENT_ALLOW_TEARING : 0));
        EXPECT(hr == S_OK);
        EXPECT(IDXGISwapChain3_GetCurrentBackBufferIndex(chain) == (frame + 1) % 2);
        CHECK(ID3D12Fence_SetEventOnCompletion(fence, frame + 1, event));
        CHECK(ID3D12CommandQueue_Signal(queue, fence, frame + 1));
        EXPECT(WaitForSingleObject(event, 10000) == WAIT_OBJECT_0);
        ID3D12Resource_Release(buffer);
        buffer = NULL;
        while (PeekMessageA(&message, NULL, 0, 0, PM_REMOVE))
        { TranslateMessage(&message); DispatchMessageA(&message); }
    }
    printf("Presentation API checks complete (allow tearing %u); no physical tearing/scanout claim.\n", tearing);
    fflush(stdout);
    start = GetTickCount();
    while (GetTickCount() - start < 1000)
    {
        while (PeekMessageA(&message, NULL, 0, 0, PM_REMOVE))
        { TranslateMessage(&message); DispatchMessageA(&message); }
        Sleep(10);
    }
    puts("PASS: HWND presentation, D3D12 backbuffers, device identity and buffer rotation (visual capture checked separately)");
    result = 0;
done:
    if (buffer) ID3D12Resource_Release(buffer);
    if (list) ID3D12GraphicsCommandList_Release(list);
    if (allocator) ID3D12CommandAllocator_Release(allocator);
    if (heap) ID3D12DescriptorHeap_Release(heap);
    if (fence) ID3D12Fence_Release(fence);
    if (event) CloseHandle(event);
    if (chain) IDXGISwapChain3_Release(chain);
    if (chain1) IDXGISwapChain1_Release(chain1);
    if (queue) ID3D12CommandQueue_Release(queue);
    if (parent) ID3D12Device_Release(parent);
    if (device) ID3D12Device_Release(device);
    if (factory) IDXGIFactory2_Release(factory);
    if (window) DestroyWindow(window);
    if (dxgi) FreeLibrary(dxgi);
    if (module) FreeLibrary(module);
    return result;
}
