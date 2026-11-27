/* Device creation levels and CheckFeatureSupport answers of the D3D12 frontend. */
#define COBJMACROS
#include <stdio.h>
#include "windows.h"
#include "d3d12.h"
#include "initguid.h"

static unsigned int failures;
#define EXPECT(x) do { if (!(x)) { printf("FAIL: %s\n", #x); ++failures; } } while (0)

int main(int argc, char **argv)
{
    static const D3D_FEATURE_LEVEL requested[] = {D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_0,
            D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    static const D3D_FEATURE_LEVEL only_higher[] = {D3D_FEATURE_LEVEL_12_0};
    HRESULT (WINAPI *create_device)(IUnknown *, D3D_FEATURE_LEVEL, REFIID, void **);
    D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS samples = {DXGI_FORMAT_R8G8B8A8_UNORM, 4};
    D3D12_FEATURE_DATA_FEATURE_LEVELS levels = {ARRAYSIZE(requested), requested};
    D3D12_FEATURE_DATA_SHADER_MODEL model = {D3D_SHADER_MODEL_6_0};
    D3D12_FEATURE_DATA_ROOT_SIGNATURE root = {D3D_ROOT_SIGNATURE_VERSION_1_1};
    D3D12_FEATURE_DATA_FORMAT_INFO info = {DXGI_FORMAT_D32_FLOAT_S8X24_UINT};
    D3D12_FEATURE_DATA_D3D12_OPTIONS5 options5;
    D3D12_FEATURE_DATA_D3D12_OPTIONS options;
    D3D12_FEATURE_DATA_FORMAT_SUPPORT format;
    D3D12_FEATURE_DATA_ARCHITECTURE arch = {0};
    ID3D12Device *device = NULL, *other = (ID3D12Device *)0xdeadbeef;
    HMODULE module;
    HRESULT hr;

    if (!(module = LoadLibraryA(argc > 1 ? argv[1] : "d3d12.dll"))
            || !(create_device = (void *)GetProcAddress(module, "D3D12CreateDevice")))
    { puts("FAIL: no D3D12CreateDevice"); return 1; }
    hr = create_device(NULL, D3D_FEATURE_LEVEL_12_0, &IID_ID3D12Device, (void **)&other);
    printf("minimum level 12_0: hr %#lx\n", (unsigned long)hr);
    EXPECT(FAILED(hr) && !other);
    hr = create_device(NULL, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&device);
    printf("minimum level 11_0: hr %#lx\n", (unsigned long)hr);
    if (FAILED(hr)) { puts("FAIL: no device"); return 1; }

    hr = ID3D12Device_CheckFeatureSupport(device, D3D12_FEATURE_FEATURE_LEVELS, &levels, sizeof(levels));
    printf("highest feature level of 12_1/12_0/11_1/11_0: %#x (hr %#lx)\n", levels.MaxSupportedFeatureLevel, (unsigned long)hr);
    EXPECT(hr == S_OK && levels.MaxSupportedFeatureLevel == D3D_FEATURE_LEVEL_11_0);
    levels.NumFeatureLevels = 1; levels.pFeatureLevelsRequested = only_higher;
    hr = ID3D12Device_CheckFeatureSupport(device, D3D12_FEATURE_FEATURE_LEVELS, &levels, sizeof(levels));
    EXPECT(hr == S_OK && !levels.MaxSupportedFeatureLevel);
    hr = ID3D12Device_CheckFeatureSupport(device, D3D12_FEATURE_SHADER_MODEL, &model, sizeof(model));
    printf("highest shader model up to 6.0: %#x (hr %#lx)\n", model.HighestShaderModel, (unsigned long)hr);
    EXPECT(hr == S_OK && model.HighestShaderModel == D3D_SHADER_MODEL_6_0);
    model.HighestShaderModel = 0x67;
    hr = ID3D12Device_CheckFeatureSupport(device, D3D12_FEATURE_SHADER_MODEL, &model, sizeof(model));
    printf("highest shader model up to 6.7: %#x (hr %#lx)\n", model.HighestShaderModel, (unsigned long)hr);
    EXPECT(hr == S_OK && model.HighestShaderModel == D3D_SHADER_MODEL_6_5);
    hr = ID3D12Device_CheckFeatureSupport(device, D3D12_FEATURE_ROOT_SIGNATURE, &root, sizeof(root));
    EXPECT(hr == S_OK && root.HighestVersion == D3D_ROOT_SIGNATURE_VERSION_1_1);
    hr = ID3D12Device_CheckFeatureSupport(device, D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options));
    printf("binding tier %u, heap tier %u, tiled %u, logic op %u (hr %#lx)\n", options.ResourceBindingTier,
            options.ResourceHeapTier, options.TiledResourcesTier, options.OutputMergerLogicOp, (unsigned long)hr);
    EXPECT(hr == S_OK && options.ResourceBindingTier == D3D12_RESOURCE_BINDING_TIER_1
            && options.ResourceHeapTier == D3D12_RESOURCE_HEAP_TIER_2 && !options.TiledResourcesTier
            && !options.ConservativeRasterizationTier);
    hr = ID3D12Device_CheckFeatureSupport(device, D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options) - 4);
    EXPECT(hr == E_INVALIDARG);
    memset(&options5, 0xff, sizeof(options5));
    hr = ID3D12Device_CheckFeatureSupport(device, D3D12_FEATURE_D3D12_OPTIONS5, &options5, sizeof(options5));
    EXPECT(hr == S_OK && !options5.RaytracingTier && !options5.RenderPassesTier);
    hr = ID3D12Device_CheckFeatureSupport(device, D3D12_FEATURE_ARCHITECTURE, &arch, sizeof(arch));
    printf("UMA %u, tile based %u (hr %#lx)\n", arch.UMA, arch.TileBasedRenderer, (unsigned long)hr);
    EXPECT(hr == S_OK && !arch.TileBasedRenderer);
    hr = ID3D12Device_CheckFeatureSupport(device, D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &samples, sizeof(samples));
    printf("4 samples: %u quality levels (hr %#lx)\n", samples.NumQualityLevels, (unsigned long)hr);
    EXPECT(hr == S_OK && samples.NumQualityLevels >= 1);
    samples.SampleCount = 1;
    hr = ID3D12Device_CheckFeatureSupport(device, D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &samples, sizeof(samples));
    EXPECT(hr == S_OK && samples.NumQualityLevels == 1);
    hr = ID3D12Device_CheckFeatureSupport(device, D3D12_FEATURE_FORMAT_INFO, &info, sizeof(info));
    EXPECT(hr == S_OK && info.PlaneCount == 2);

    format.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    hr = ID3D12Device_CheckFeatureSupport(device, D3D12_FEATURE_FORMAT_SUPPORT, &format, sizeof(format));
    printf("R8G8B8A8_UNORM support %#x\n", format.Support1);
    EXPECT(hr == S_OK && (format.Support1 & D3D12_FORMAT_SUPPORT1_TEXTURE2D) && (format.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET)
            && (format.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE) && (format.Support1 & D3D12_FORMAT_SUPPORT1_BLENDABLE)
            && (format.Support1 & D3D12_FORMAT_SUPPORT1_IA_VERTEX_BUFFER));
    format.Format = DXGI_FORMAT_BC3_UNORM;
    hr = ID3D12Device_CheckFeatureSupport(device, D3D12_FEATURE_FORMAT_SUPPORT, &format, sizeof(format));
    printf("BC3_UNORM support %#x\n", format.Support1);
    EXPECT(hr == S_OK && (format.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE) && !(format.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET));
    format.Format = DXGI_FORMAT_D32_FLOAT;
    hr = ID3D12Device_CheckFeatureSupport(device, D3D12_FEATURE_FORMAT_SUPPORT, &format, sizeof(format));
    printf("D32_FLOAT support %#x\n", format.Support1);
    EXPECT(hr == S_OK && (format.Support1 & D3D12_FORMAT_SUPPORT1_DEPTH_STENCIL) && !(format.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET));
    format.Format = DXGI_FORMAT_R16_UINT;
    hr = ID3D12Device_CheckFeatureSupport(device, D3D12_FEATURE_FORMAT_SUPPORT, &format, sizeof(format));
    EXPECT(hr == S_OK && (format.Support1 & D3D12_FORMAT_SUPPORT1_IA_INDEX_BUFFER) && !(format.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE));
    format.Format = DXGI_FORMAT_NV12;
    hr = ID3D12Device_CheckFeatureSupport(device, D3D12_FEATURE_FORMAT_SUPPORT, &format, sizeof(format));
    EXPECT(hr == S_OK && !format.Support1 && !format.Support2);
    hr = ID3D12Device_CheckFeatureSupport(device, (D3D12_FEATURE)9999, &options, sizeof(options));
    EXPECT(hr == E_INVALIDARG);
    hr = ID3D12Device_CheckFeatureSupport(device, D3D12_FEATURE_D3D12_OPTIONS, NULL, sizeof(options));
    EXPECT(hr == E_INVALIDARG);

    ID3D12Device_Release(device);
    if (failures) printf("FAIL: %u feature checks\n", failures);
    else puts("PASS: feature level 11_0 only, shader model 6.5, root signature 1.1, tier 1 binding, tier 2 heaps, multisampling, per-format support and size validation");
    return !!failures;
}
