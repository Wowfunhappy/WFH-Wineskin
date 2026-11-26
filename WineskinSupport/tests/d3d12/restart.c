/* Native D3D11 primitive-restart regression; no window or D3D12 frontend used. */
#define COBJMACROS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "windows.h"
#include "d3d11.h"
#include "d3dcompiler.h"

struct vertex
{
    FLOAT position[2];
    FLOAT color[4];
};

static void set_vertex(struct vertex *vertex, FLOAT x, FLOAT y, BOOL green)
{
    vertex->position[0] = x;
    vertex->position[1] = y;
    vertex->color[0] = 0;
    vertex->color[1] = green ? 1 : 0;
    vertex->color[2] = green ? 0 : 1;
    vertex->color[3] = 1;
}

static BOOL check_pixels(ID3D11DeviceContext *context, ID3D11Texture2D *staging, UINT pass)
{
    D3D11_MAPPED_SUBRESOURCE map;
    BYTE expected[4];
    UINT x, y;
    HRESULT hr;
    BOOL ok = TRUE;
    hr = ID3D11DeviceContext_Map(context, (ID3D11Resource *)staging, 0, D3D11_MAP_READ, 0, &map);
    if (FAILED(hr)) { printf("FAIL: staging Map %#lx\n", (unsigned long)hr); return FALSE; }
    for (y = 0; y < 3 && ok; ++y)
        for (x = 0; x < 9; ++x)
        {
            const BYTE *pixel = (const BYTE *)map.pData + y * map.RowPitch + x * 4;
            expected[0] = pass == 1 && x >= 3 && x < 6 ? 255 : 0;
            expected[1] = pass == 1 ? 0 : 255;
            expected[2] = pass == 1 && (x < 3 || x >= 6) ? 255 : 0;
            expected[3] = 255;
            if (memcmp(pixel, expected, 4))
            {
                printf("FAIL: pass %u pixel (%u,%u)={%u,%u,%u,%u}, expected {%u,%u,%u,%u}\n",
                        pass, x, y, pixel[0], pixel[1], pixel[2], pixel[3],
                        expected[0], expected[1], expected[2], expected[3]);
                ok = FALSE;
                break;
            }
        }
    ID3D11DeviceContext_Unmap(context, (ID3D11Resource *)staging, 0);
    return ok;
}

int main(void)
{
    static const char source[] =
        "struct V { float4 position : SV_Position; float4 color : COLOR0; };"
        "V vs_main(float2 p : POSITION, float4 c : COLOR0) {"
        "V o; o.position = float4(p, 0, 1); o.color = c; return o; }"
        "float4 ps_main(V input) : SV_Target0 { return input.color; }";
    static const D3D11_INPUT_ELEMENT_DESC elements[] =
    {
        {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0},
    };
    static const WORD list_indices[9] = {0, 1, 0xffff, 0, 0, 0, 0, 0, 0};
    static const WORD strip_indices[9] = {0, 1, 2, 3, 0xffff, 4, 5, 6, 7};
    const FLOAT clear[4] = {1, 0, 0, 1};
    const D3D_FEATURE_LEVEL requested = D3D_FEATURE_LEVEL_11_0;
    HRESULT (WINAPI *create_device)(IDXGIAdapter *, D3D_DRIVER_TYPE, HMODULE, UINT,
            const D3D_FEATURE_LEVEL *, UINT, UINT, ID3D11Device **, D3D_FEATURE_LEVEL *, ID3D11DeviceContext **);
    pD3DCompile compile;
    HMODULE d3d11 = NULL, compiler = NULL;
    ID3D11Device *device = NULL;
    ID3D11DeviceContext *context = NULL;
    ID3D11VertexShader *vs = NULL;
    ID3D11PixelShader *ps = NULL;
    ID3D11InputLayout *input = NULL;
    ID3D11Buffer *vb = NULL, *ib = NULL;
    ID3D11Texture2D *target = NULL, *staging = NULL;
    ID3D11RenderTargetView *rtv = NULL;
    ID3D11RasterizerState *rasterizer = NULL;
    ID3D11DepthStencilState *depth = NULL;
    ID3D11BlendState *blend = NULL;
    ID3DBlob *vs_code = NULL, *ps_code = NULL, *errors = NULL;
    D3D11_BUFFER_DESC buffer_desc = {0};
    D3D11_SUBRESOURCE_DATA initial = {0};
    D3D11_TEXTURE2D_DESC texture_desc = {0};
    D3D11_RASTERIZER_DESC raster_desc = {0};
    D3D11_DEPTH_STENCIL_DESC depth_desc = {0};
    D3D11_BLEND_DESC blend_desc = {0};
    D3D11_VIEWPORT viewport = {0, 0, 9, 3, 0, 1};
    D3D11_BOX first_vertices = {0, 0, 0, 8 * sizeof(struct vertex), 1, 1};
    struct vertex *vertices = NULL;
    UINT stride = sizeof(struct vertex), offset = 0, pass;
    HRESULT hr = E_FAIL;
    int result = 1;

#define CHECK(call) do { hr = (call); printf("%s: %#lx\n", #call, (unsigned long)hr); \
    fflush(stdout); if (FAILED(hr)) goto done; } while (0)
#define EXPECT(test) do { if (!(test)) { printf("FAIL: %s\n", #test); goto done; } } while (0)

    d3d11 = LoadLibraryA("d3d11.dll");
    compiler = LoadLibraryA("d3dcompiler_47.dll");
    EXPECT(d3d11 && compiler);
    create_device = (void *)GetProcAddress(d3d11, "D3D11CreateDevice");
    compile = (void *)GetProcAddress(compiler, "D3DCompile");
    EXPECT(create_device && compile);
    CHECK(create_device(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, &requested, 1,
            D3D11_SDK_VERSION, &device, NULL, &context));
    CHECK(compile(source, sizeof(source) - 1, "restart", NULL, NULL, "vs_main", "vs_5_0", 0, 0, &vs_code, &errors));
    if (errors) { ID3D10Blob_Release(errors); errors = NULL; }
    CHECK(compile(source, sizeof(source) - 1, "restart", NULL, NULL, "ps_main", "ps_5_0", 0, 0, &ps_code, &errors));
    if (errors) { ID3D10Blob_Release(errors); errors = NULL; }
    CHECK(ID3D11Device_CreateVertexShader(device, ID3D10Blob_GetBufferPointer(vs_code),
            ID3D10Blob_GetBufferSize(vs_code), NULL, &vs));
    CHECK(ID3D11Device_CreatePixelShader(device, ID3D10Blob_GetBufferPointer(ps_code),
            ID3D10Blob_GetBufferSize(ps_code), NULL, &ps));
    CHECK(ID3D11Device_CreateInputLayout(device, elements, 2, ID3D10Blob_GetBufferPointer(vs_code),
            ID3D10Blob_GetBufferSize(vs_code), &input));
    EXPECT((vertices = calloc(65536, sizeof(*vertices))) != NULL);
    set_vertex(&vertices[0], -1, -1, TRUE);
    set_vertex(&vertices[1], -1, 3, TRUE);
    set_vertex(&vertices[65535], 3, -1, TRUE);
    buffer_desc.ByteWidth = 65536 * sizeof(*vertices);
    buffer_desc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    initial.pSysMem = vertices;
    CHECK(ID3D11Device_CreateBuffer(device, &buffer_desc, &initial, &vb));
    buffer_desc.ByteWidth = sizeof(list_indices);
    buffer_desc.BindFlags = D3D11_BIND_INDEX_BUFFER;
    initial.pSysMem = list_indices;
    CHECK(ID3D11Device_CreateBuffer(device, &buffer_desc, &initial, &ib));
    texture_desc.Width = 9;
    texture_desc.Height = 3;
    texture_desc.MipLevels = texture_desc.ArraySize = texture_desc.SampleDesc.Count = 1;
    texture_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    texture_desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    CHECK(ID3D11Device_CreateTexture2D(device, &texture_desc, NULL, &target));
    CHECK(ID3D11Device_CreateRenderTargetView(device, (ID3D11Resource *)target, NULL, &rtv));
    texture_desc.Usage = D3D11_USAGE_STAGING;
    texture_desc.BindFlags = 0;
    texture_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    CHECK(ID3D11Device_CreateTexture2D(device, &texture_desc, NULL, &staging));
    raster_desc.FillMode = D3D11_FILL_SOLID;
    raster_desc.CullMode = D3D11_CULL_NONE;
    raster_desc.DepthClipEnable = TRUE;
    CHECK(ID3D11Device_CreateRasterizerState(device, &raster_desc, &rasterizer));
    depth_desc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    depth_desc.DepthFunc = D3D11_COMPARISON_ALWAYS;
    CHECK(ID3D11Device_CreateDepthStencilState(device, &depth_desc, &depth));
    blend_desc.RenderTarget[0].SrcBlend = blend_desc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    blend_desc.RenderTarget[0].DestBlend = blend_desc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
    blend_desc.RenderTarget[0].BlendOp = blend_desc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    blend_desc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    CHECK(ID3D11Device_CreateBlendState(device, &blend_desc, &blend));
    ID3D11DeviceContext_IASetInputLayout(context, input);
    ID3D11DeviceContext_IASetVertexBuffers(context, 0, 1, &vb, &stride, &offset);
    ID3D11DeviceContext_IASetIndexBuffer(context, ib, DXGI_FORMAT_R16_UINT, 0);
    ID3D11DeviceContext_VSSetShader(context, vs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(context, ps, NULL, 0);
    ID3D11DeviceContext_RSSetState(context, rasterizer);
    ID3D11DeviceContext_RSSetViewports(context, 1, &viewport);
    ID3D11DeviceContext_OMSetRenderTargets(context, 1, &rtv, NULL);
    ID3D11DeviceContext_OMSetDepthStencilState(context, depth, 0);
    ID3D11DeviceContext_OMSetBlendState(context, blend, NULL, ~0u);

    for (pass = 0; pass < 3; ++pass)
    {
        if (pass == 1)
        {
            set_vertex(&vertices[0], -1, -1, FALSE);
            set_vertex(&vertices[1], -1, 1, FALSE);
            set_vertex(&vertices[2], -0.4f, -1, FALSE);
            set_vertex(&vertices[3], -0.4f, 1, FALSE);
            set_vertex(&vertices[4], 0.4f, -1, FALSE);
            set_vertex(&vertices[5], 0.4f, 1, FALSE);
            set_vertex(&vertices[6], 1, -1, FALSE);
            set_vertex(&vertices[7], 1, 1, FALSE);
        }
        else if (pass == 2)
        {
            set_vertex(&vertices[0], -1, -1, TRUE);
            set_vertex(&vertices[1], -1, 3, TRUE);
        }
        if (pass)
        {
            ID3D11DeviceContext_UpdateSubresource(context, (ID3D11Resource *)vb, 0, &first_vertices, vertices, 0, 0);
            ID3D11DeviceContext_UpdateSubresource(context, (ID3D11Resource *)ib, 0, NULL,
                    pass == 1 ? strip_indices : list_indices, 0, 0);
        }
        ID3D11DeviceContext_ClearRenderTargetView(context, rtv, clear);
        ID3D11DeviceContext_IASetPrimitiveTopology(context,
                pass == 1 ? D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP : D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ID3D11DeviceContext_DrawIndexed(context, pass == 1 ? 9 : 3, 0, 0);
        ID3D11DeviceContext_CopyResource(context, (ID3D11Resource *)staging, (ID3D11Resource *)target);
        EXPECT(check_pixels(context, staging, pass));
        puts(pass == 1 ? "PASS: R16 triangle-strip restart preserves the three-column red gap"
                : pass == 0 ? "PASS: R16 triangle-list index 65535 is a real green vertex"
                : "PASS: switching back to triangle-list disables restart again");
    }
    puts("PASS: primitive restart follows topology across list/strip/list (81 pixels checked; no game tested)");
    result = 0;
done:
    if (errors)
    {
        printf("Compiler diagnostics: %.*s\n", (int)ID3D10Blob_GetBufferSize(errors),
                (const char *)ID3D10Blob_GetBufferPointer(errors));
        ID3D10Blob_Release(errors);
    }
    if (context) { ID3D11DeviceContext_ClearState(context); ID3D11DeviceContext_Flush(context); }
    if (blend) ID3D11BlendState_Release(blend);
    if (depth) ID3D11DepthStencilState_Release(depth);
    if (rasterizer) ID3D11RasterizerState_Release(rasterizer);
    if (rtv) ID3D11RenderTargetView_Release(rtv);
    if (target) ID3D11Texture2D_Release(target);
    if (staging) ID3D11Texture2D_Release(staging);
    if (vb) ID3D11Buffer_Release(vb);
    if (ib) ID3D11Buffer_Release(ib);
    if (input) ID3D11InputLayout_Release(input);
    if (vs) ID3D11VertexShader_Release(vs);
    if (ps) ID3D11PixelShader_Release(ps);
    if (vs_code) ID3D10Blob_Release(vs_code);
    if (ps_code) ID3D10Blob_Release(ps_code);
    if (context) ID3D11DeviceContext_Release(context);
    if (device) ID3D11Device_Release(device);
    if (compiler) FreeLibrary(compiler);
    if (d3d11) FreeLibrary(d3d11);
    free(vertices);
    return result;
}
