/* D3D12 line-list and point-list rasterization gate; no game tested. */
#define COBJMACROS
#define WIDL_C_INLINE_WRAPPERS
#include <stdio.h>
#include "windows.h"
#include "d3d12.h"
#include "d3dcompiler.h"

int main(int argc, char **argv)
{
    static const char shader_source[] =
        "float4 vs_main(float2 position : POSITION) : SV_Position { return float4(position, 0, 1); }"
        "float4 ps_line() : SV_Target0 { return float4(0, 1, 0, 1); }"
        "float4 ps_point() : SV_Target0 { return float4(0, 0, 1, 1); }";
    const char *dll_path = argc > 1 ? argv[1] : "d3d12.dll";
    const FLOAT red[4] = {1, 0, 0, 1};
    const UINT width = 9, height = 3;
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
    ID3D12Resource *texture = NULL, *readback = NULL;
    ID3D12Resource *geometry = NULL;
    ID3D12DescriptorHeap *rtv_heap = NULL;
    ID3D12RootSignature *root = NULL;
    ID3D12PipelineState *pipeline = NULL;
    ID3D12PipelineState *point_pipeline = NULL;
    ID3DBlob *vs = NULL, *ps = NULL, *root_blob = NULL, *errors = NULL;
    ID3DBlob *point_ps = NULL;
    D3D12_ROOT_SIGNATURE_DESC root_desc = {0};
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pipeline_desc = {0};
    D3D12_INPUT_ELEMENT_DESC input_element = {0};
    D3D12_RENDER_TARGET_BLEND_DESC *blend = &pipeline_desc.BlendState.RenderTarget[0];
    D3D12_COMMAND_QUEUE_DESC queue_desc = {0};
    D3D12_HEAP_PROPERTIES heap = {0};
    D3D12_RESOURCE_DESC texture_desc = {0}, buffer_desc = {0};
    D3D12_RESOURCE_DESC geometry_desc;
    D3D12_VERTEX_BUFFER_VIEW vertex_view = {0};
    D3D12_DESCRIPTOR_HEAP_DESC rtv_desc = {0};
    D3D12_CPU_DESCRIPTOR_HANDLE rtv;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout = {0};
    D3D12_TEXTURE_COPY_LOCATION src = {0}, dst = {0};
    D3D12_RESOURCE_BARRIER barrier = {0};
    D3D12_VIEWPORT viewport = {0, 0, 9, 3, 0, 1};
    D3D12_RECT scissor = {0, 0, 9, 3};
    D3D12_RANGE read_range, written_range = {0, 0};
    D3D12_RANGE no_read = {0, 0}, geometry_written = {0, 0};
    UINT64 row_size = 0, total_bytes = 0;
    UINT rows = 0, x, y, pass, vertices;
    BYTE *mapped = NULL;
    FLOAT (*positions)[2] = NULL;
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
    CHECK(compile(shader_source, sizeof(shader_source) - 1, "primitives", NULL, NULL,
            "vs_main", "vs_5_0", 0, 0, &vs, &errors));
    if (errors) { ID3D10Blob_Release(errors); errors = NULL; }
    CHECK(compile(shader_source, sizeof(shader_source) - 1, "primitives", NULL, NULL,
            "ps_line", "ps_5_0", 0, 0, &ps, &errors));
    if (errors) { ID3D10Blob_Release(errors); errors = NULL; }
    CHECK(compile(shader_source, sizeof(shader_source) - 1, "primitives", NULL, NULL,
            "ps_point", "ps_5_0", 0, 0, &point_ps, &errors));
    if (errors) { ID3D10Blob_Release(errors); errors = NULL; }
    root_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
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
    pipeline_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
    pipeline_desc.NumRenderTargets = 1;
    pipeline_desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    pipeline_desc.SampleDesc.Count = 1;
    input_element.SemanticName = "POSITION";
    input_element.Format = DXGI_FORMAT_R32G32_FLOAT;
    input_element.InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
    pipeline_desc.InputLayout.NumElements = 1;
    pipeline_desc.InputLayout.pInputElementDescs = &input_element;
    CHECK(ID3D12Device_CreateGraphicsPipelineState(device, &pipeline_desc, &IID_ID3D12PipelineState, (void **)&pipeline));
    pipeline_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
    pipeline_desc.PS.pShaderBytecode = ID3D10Blob_GetBufferPointer(point_ps);
    pipeline_desc.PS.BytecodeLength = ID3D10Blob_GetBufferSize(point_ps);
    CHECK(ID3D12Device_CreateGraphicsPipelineState(device, &pipeline_desc, &IID_ID3D12PipelineState, (void **)&point_pipeline));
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
    EXPECT(rows == height && row_size == width * 4 && total_bytes == 548);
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
    geometry_desc = buffer_desc;
    geometry_desc.Width = 256;
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    CHECK(ID3D12Device_CreateCommittedResource(device, &heap, D3D12_HEAP_FLAG_NONE,
            &geometry_desc, D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void **)&geometry));
    vertex_view.BufferLocation = ID3D12Resource_GetGPUVirtualAddress(geometry);
    EXPECT(vertex_view.BufferLocation != 0);
    vertex_view.StrideInBytes = sizeof(*positions);
    for (pass = 0; pass < 2; ++pass)
    {
        if (pass)
        {
            CHECK(ID3D12CommandAllocator_Reset(allocator));
            CHECK(ID3D12GraphicsCommandList_Reset(list, allocator, NULL));
            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
            barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
            ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
        }
        vertices = pass ? width * height : 2 * height;
        vertex_view.SizeInBytes = vertices * sizeof(*positions);
        CHECK(ID3D12Resource_Map(geometry, 0, &no_read, (void **)&positions));
        EXPECT(positions != NULL);
        for (y = 0; y < height; ++y)
        {
            FLOAT clip_y = 1.0f - 2.0f * ((FLOAT)y + 0.5f) / height;
            if (!pass)
            {
                positions[y * 2][0] = -1.0f;
                positions[y * 2 + 1][0] = 1.0f;
                positions[y * 2][1] = positions[y * 2 + 1][1] = clip_y;
            }
            else for (x = 0; x < width; ++x)
            {
                positions[y * width + x][0] = 2.0f * ((FLOAT)x + 0.5f) / width - 1.0f;
                positions[y * width + x][1] = clip_y;
            }
        }
        geometry_written.End = vertex_view.SizeInBytes;
        ID3D12Resource_Unmap(geometry, 0, &geometry_written);
        positions = NULL;
        ID3D12GraphicsCommandList_ClearRenderTargetView(list, rtv, red, 0, NULL);
        ID3D12GraphicsCommandList_SetGraphicsRootSignature(list, root);
        ID3D12GraphicsCommandList_SetPipelineState(list, pass ? point_pipeline : pipeline);
        ID3D12GraphicsCommandList_OMSetRenderTargets(list, 1, &rtv, TRUE, NULL);
        ID3D12GraphicsCommandList_RSSetViewports(list, 1, &viewport);
        ID3D12GraphicsCommandList_RSSetScissorRects(list, 1, &scissor);
        ID3D12GraphicsCommandList_IASetPrimitiveTopology(list,
                pass ? D3D_PRIMITIVE_TOPOLOGY_POINTLIST : D3D_PRIMITIVE_TOPOLOGY_LINELIST);
        ID3D12GraphicsCommandList_IASetVertexBuffers(list, 0, 1, &vertex_view);
        ID3D12GraphicsCommandList_DrawInstanced(list, vertices, 1, 0, 0);
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = texture;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
        src.pResource = texture;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.pResource = readback;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint = layout;
        ID3D12GraphicsCommandList_CopyTextureRegion(list, &dst, 0, 0, 0, &src, NULL);
        CHECK(ID3D12GraphicsCommandList_Close(list));
        submitted = (ID3D12CommandList *)list;
        ID3D12CommandQueue_ExecuteCommandLists(queue, 1, &submitted);
        CHECK(ID3D12Fence_SetEventOnCompletion(fence, pass + 1, event));
        CHECK(ID3D12CommandQueue_Signal(queue, fence, pass + 1));
        EXPECT(WaitForSingleObject(event, 10000) == WAIT_OBJECT_0);
        EXPECT(ID3D12Fence_GetCompletedValue(fence) == pass + 1);
        read_range.Begin = (SIZE_T)layout.Offset;
        read_range.End = (SIZE_T)buffer_desc.Width;
        CHECK(ID3D12Resource_Map(readback, 0, &read_range, (void **)&mapped));
        EXPECT(mapped != NULL);
        for (y = 0; y < height; ++y)
            for (x = 0; x < width; ++x)
            {
                const BYTE *pixel = mapped + layout.Offset + y * layout.Footprint.RowPitch + x * 4;
                UINT green = pass ? 0 : 255, blue = pass ? 255 : 0;
                if (pixel[0] || pixel[1] != green || pixel[2] != blue || pixel[3] != 255)
                {
                    printf("FAIL: pass %u pixel (%u,%u)={%u,%u,%u,%u}, expected {0,%u,%u,255}\n",
                            pass, x, y, pixel[0], pixel[1], pixel[2], pixel[3], green, blue);
                    goto done;
                }
            }
        ID3D12Resource_Unmap(readback, 0, &written_range);
        mapped = NULL;
        puts(pass ? "PASS: point-list covers all 27 pixel centers blue"
                : "PASS: line-list covers all 27 pixel centers green");
    }
    puts("PASS: line-list and point-list topology categories (no game or performance tested)");
    result = 0;
done:
    if (errors)
    {
        printf("Compiler/serialization diagnostics: %.*s\n", (int)ID3D10Blob_GetBufferSize(errors),
                (const char *)ID3D10Blob_GetBufferPointer(errors));
        ID3D10Blob_Release(errors);
    }
    if (mapped) ID3D12Resource_Unmap(readback, 0, &written_range);
    if (positions) ID3D12Resource_Unmap(geometry, 0, &geometry_written);
    if (fence) ID3D12Fence_Release(fence);
    if (event) CloseHandle(event);
    if (list) ID3D12GraphicsCommandList_Release(list);
    if (allocator) ID3D12CommandAllocator_Release(allocator);
    if (rtv_heap) ID3D12DescriptorHeap_Release(rtv_heap);
    if (readback) ID3D12Resource_Release(readback);
    if (texture) ID3D12Resource_Release(texture);
    if (geometry) ID3D12Resource_Release(geometry);
    if (pipeline) ID3D12PipelineState_Release(pipeline);
    if (point_pipeline) ID3D12PipelineState_Release(point_pipeline);
    if (root) ID3D12RootSignature_Release(root);
    if (queue) ID3D12CommandQueue_Release(queue);
    if (device) ID3D12Device_Release(device);
    if (vs) ID3D10Blob_Release(vs);
    if (ps) ID3D10Blob_Release(ps);
    if (point_ps) ID3D10Blob_Release(point_ps);
    if (root_blob) ID3D10Blob_Release(root_blob);
    if (compiler) FreeLibrary(compiler);
    FreeLibrary(module);
    return result;
}
