/*
 * NVAPI, NVIDIA's driver interface: the calls Direct3D programs make on an NVIDIA GPU.
 *
 * Windows has nvapi64.dll (64-bit programs) and nvapi.dll (32-bit programs) wherever NVIDIA's display driver
 * is installed. Programs reach them through the NVAPI SDK's static library, which loads the DLL and asks its
 * one export, nvapi_QueryInterface(), for each function by an ID (NVIDIA's nvapi_interface.h). The library
 * returns NVAPI_NO_IMPLEMENTATION for a function that nvapi_QueryInterface() gives no address for.
 *
 * Programs rely on some of these calls being there on NVIDIA GPUs. Unreal Engine's Direct3D 11 renderer
 * limits each cascade of a directional light's shadow to its depth range with NvAPI_D3D11_SetDepthBoundsTest()
 * on any NVIDIA GPU: when the call fails, every cascade shades the whole screen.
 *
 * The GPUs are the NVIDIA adapters that DXGI lists, the driver version is the one DXGI reports for them, and
 * the depth bounds test is wined3d's (Direct3D 11 through the device context's IWineD3D11ContextExt).
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#define COBJMACROS
#include <stdarg.h>
#include <stdio.h>

#include "windef.h"
#include "winbase.h"
#include "objbase.h"
#include "dxgi1_6.h"
#include "d3d11_4.h"
#include "d3d12.h"
#include "wine/d3d11_ext.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(nvapi);

typedef unsigned int NvU32;
typedef char NvAPI_ShortString[64];
typedef void *NvPhysicalGpuHandle;
typedef void *NvLogicalGpuHandle;

#define NVAPI_MAX_PHYSICAL_GPUS 64
#define NVAPI_MAX_LOGICAL_GPUS  64

/* nvapi_lite_common.h */
typedef enum
{
    NVAPI_OK                           = 0,
    NVAPI_ERROR                        = -1,
    NVAPI_LIBRARY_NOT_FOUND            = -2,
    NVAPI_NO_IMPLEMENTATION            = -3,
    NVAPI_API_NOT_INITIALIZED          = -4,
    NVAPI_INVALID_ARGUMENT             = -5,
    NVAPI_NVIDIA_DEVICE_NOT_FOUND      = -6,
    NVAPI_END_ENUMERATION              = -7,
    NVAPI_INVALID_HANDLE               = -8,
    NVAPI_INCOMPATIBLE_STRUCT_VERSION  = -9,
    NVAPI_INVALID_POINTER              = -14,
    NVAPI_EXPECTED_PHYSICAL_GPU_HANDLE = -101,
    NVAPI_NOT_SUPPORTED                = -104,
} NvAPI_Status;

#define MAKE_NVAPI_VERSION(type, ver) (NvU32)(sizeof(type) | ((ver) << 16))

/* nvapi_lite_sli.h */
typedef struct
{
    NvU32 version;
    NvU32 maxNumAFRGroups;
    NvU32 numAFRGroups;
    NvU32 currentAFRIndex;
    NvU32 nextFrameAFRIndex;
    NvU32 previousFrameAFRIndex;
    NvU32 bIsCurAFRGroupNew;
} NV_GET_CURRENT_SLI_STATE_V1;

typedef struct
{
    NvU32 version;
    NvU32 maxNumAFRGroups;
    NvU32 numAFRGroups;
    NvU32 currentAFRIndex;
    NvU32 nextFrameAFRIndex;
    NvU32 previousFrameAFRIndex;
    NvU32 bIsCurAFRGroupNew;
    NvU32 numVRSLIGpus;
} NV_GET_CURRENT_SLI_STATE_V2;

#define NV_GET_CURRENT_SLI_STATE_VER1 MAKE_NVAPI_VERSION(NV_GET_CURRENT_SLI_STATE_V1, 1)
#define NV_GET_CURRENT_SLI_STATE_VER2 MAKE_NVAPI_VERSION(NV_GET_CURRENT_SLI_STATE_V2, 1)

struct nvapi_gpu
{
    char name[64];
};

static CRITICAL_SECTION nvapi_cs;
static CRITICAL_SECTION_DEBUG nvapi_cs_debug =
{
    0, 0, &nvapi_cs,
    {&nvapi_cs_debug.ProcessLocksList, &nvapi_cs_debug.ProcessLocksList},
    0, 0, {(DWORD_PTR)(__FILE__ ": nvapi_cs")}
};
static CRITICAL_SECTION nvapi_cs = {&nvapi_cs_debug, -1, 0, 0, 0, 0};

/* Guarded by nvapi_cs while it changes; the GPUs stay as the first NvAPI_Initialize() found them. */
static LONG init_count;
static struct nvapi_gpu gpus[NVAPI_MAX_PHYSICAL_GPUS];
static NvU32 gpu_count;
static NvU32 driver_version;

static BOOL nvapi_initialized(void)
{
    return ReadNoFence(&init_count) > 0;
}

/* NVIDIA's driver version from DXGI's user mode driver version, as NVIDIA numbers its drivers:
 * 31.0.15.6094 is 560.94, which NVAPI gives as 56094. */
static NvU32 nvidia_version(LARGE_INTEGER umd_version)
{
    return (HIWORD(umd_version.LowPart) % 10) * 10000 + LOWORD(umd_version.LowPart);
}

static void find_gpus(void)
{
    IDXGIFactory1 *factory;
    IDXGIAdapter1 *adapter;
    DXGI_ADAPTER_DESC1 desc;
    LARGE_INTEGER umd_version;
    unsigned int i;

    gpu_count = 0;
    if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&factory)))
        return;
    for (i = 0; gpu_count < ARRAY_SIZE(gpus)
            && IDXGIFactory1_EnumAdapters1(factory, i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i)
    {
        if (SUCCEEDED(IDXGIAdapter1_GetDesc1(adapter, &desc)) && desc.VendorId == 0x10de
                && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
        {
            WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, gpus[gpu_count].name,
                    sizeof(gpus[gpu_count].name), NULL, NULL);
            gpus[gpu_count].name[sizeof(gpus[gpu_count].name) - 1] = 0;
            if (!gpu_count && SUCCEEDED(IDXGIAdapter1_CheckInterfaceSupport(adapter,
                    &IID_IDXGIDevice, &umd_version)))
                driver_version = nvidia_version(umd_version);
            TRACE("GPU %u: %s, driver %u.\n", gpu_count, debugstr_a(gpus[gpu_count].name), driver_version);
            ++gpu_count;
        }
        IDXGIAdapter1_Release(adapter);
    }
    IDXGIFactory1_Release(factory);
}

static struct nvapi_gpu *gpu_from_handle(NvPhysicalGpuHandle handle)
{
    ULONG_PTR offset = (ULONG_PTR)handle - (ULONG_PTR)gpus;

    if ((ULONG_PTR)handle < (ULONG_PTR)gpus || offset >= gpu_count * sizeof(*gpus) || offset % sizeof(*gpus))
        return NULL;
    return handle;
}

static NvAPI_Status __cdecl NvAPI_Initialize(void)
{
    NvAPI_Status status = NVAPI_OK;

    TRACE(".\n");

    EnterCriticalSection(&nvapi_cs);
    if (!init_count && !gpu_count)
        find_gpus();
    if (gpu_count)
        InterlockedIncrement(&init_count);
    else
        status = NVAPI_NVIDIA_DEVICE_NOT_FOUND;
    LeaveCriticalSection(&nvapi_cs);
    return status;
}

static NvAPI_Status __cdecl NvAPI_Unload(void)
{
    NvAPI_Status status = NVAPI_OK;

    TRACE(".\n");

    EnterCriticalSection(&nvapi_cs);
    if (init_count)
        InterlockedDecrement(&init_count);
    else
        status = NVAPI_API_NOT_INITIALIZED;
    LeaveCriticalSection(&nvapi_cs);
    return status;
}

static NvAPI_Status __cdecl NvAPI_GetErrorMessage(NvAPI_Status status, NvAPI_ShortString desc)
{
    static const struct
    {
        NvAPI_Status status;
        const char *name;
    }
    names[] =
    {
#define X(x) {x, #x}
        X(NVAPI_OK),
        X(NVAPI_ERROR),
        X(NVAPI_LIBRARY_NOT_FOUND),
        X(NVAPI_NO_IMPLEMENTATION),
        X(NVAPI_API_NOT_INITIALIZED),
        X(NVAPI_INVALID_ARGUMENT),
        X(NVAPI_NVIDIA_DEVICE_NOT_FOUND),
        X(NVAPI_END_ENUMERATION),
        X(NVAPI_INVALID_HANDLE),
        X(NVAPI_INCOMPATIBLE_STRUCT_VERSION),
        X(NVAPI_INVALID_POINTER),
        X(NVAPI_EXPECTED_PHYSICAL_GPU_HANDLE),
        X(NVAPI_NOT_SUPPORTED),
#undef X
    };
    unsigned int i;

    TRACE("status %d, desc %p.\n", status, desc);

    if (!desc)
        return NVAPI_INVALID_ARGUMENT;
    for (i = 0; i < ARRAY_SIZE(names); ++i)
    {
        if (names[i].status == status)
        {
            lstrcpynA(desc, names[i].name, sizeof(NvAPI_ShortString));
            return NVAPI_OK;
        }
    }
    snprintf(desc, sizeof(NvAPI_ShortString), "NVAPI error %d", status);
    return NVAPI_OK;
}

static NvAPI_Status __cdecl NvAPI_GetInterfaceVersionString(NvAPI_ShortString desc)
{
    TRACE("desc %p.\n", desc);

    if (!desc)
        return NVAPI_INVALID_ARGUMENT;
    lstrcpynA(desc, "NVidia Complete Version 1.10", sizeof(NvAPI_ShortString));
    return NVAPI_OK;
}

static NvAPI_Status __cdecl NvAPI_SYS_GetDriverAndBranchVersion(NvU32 *version, NvAPI_ShortString branch)
{
    TRACE("version %p, branch %p.\n", version, branch);

    if (!nvapi_initialized())
        return NVAPI_API_NOT_INITIALIZED;
    if (!version || !branch)
        return NVAPI_INVALID_ARGUMENT;
    *version = driver_version;
    snprintf(branch, sizeof(NvAPI_ShortString), "r%u_00", driver_version / 100);
    return NVAPI_OK;
}

static NvAPI_Status __cdecl NvAPI_EnumPhysicalGPUs(NvPhysicalGpuHandle handles[NVAPI_MAX_PHYSICAL_GPUS], NvU32 *count)
{
    unsigned int i;

    TRACE("handles %p, count %p.\n", handles, count);

    if (!nvapi_initialized())
        return NVAPI_API_NOT_INITIALIZED;
    if (!handles || !count)
        return NVAPI_INVALID_ARGUMENT;
    for (i = 0; i < gpu_count; ++i)
        handles[i] = &gpus[i];
    *count = gpu_count;
    return NVAPI_OK;
}

/* Each GPU is a logical GPU of its own: no SLI. */
static NvAPI_Status __cdecl NvAPI_EnumLogicalGPUs(NvLogicalGpuHandle handles[NVAPI_MAX_LOGICAL_GPUS], NvU32 *count)
{
    TRACE("handles %p, count %p.\n", handles, count);

    return NvAPI_EnumPhysicalGPUs(handles, count);
}

static NvAPI_Status __cdecl NvAPI_GPU_GetFullName(NvPhysicalGpuHandle handle, NvAPI_ShortString name)
{
    struct nvapi_gpu *gpu;

    TRACE("handle %p, name %p.\n", handle, name);

    if (!nvapi_initialized())
        return NVAPI_API_NOT_INITIALIZED;
    if (!name)
        return NVAPI_INVALID_ARGUMENT;
    if (!(gpu = gpu_from_handle(handle)))
        return NVAPI_EXPECTED_PHYSICAL_GPU_HANDLE;
    lstrcpynA(name, gpu->name, sizeof(NvAPI_ShortString));
    return NVAPI_OK;
}

/* One GPU renders every frame. */
static NvAPI_Status __cdecl NvAPI_D3D_GetCurrentSLIState(IUnknown *device, void *state)
{
    NV_GET_CURRENT_SLI_STATE_V2 *sli = state;

    TRACE("device %p, state %p.\n", device, state);

    if (!nvapi_initialized())
        return NVAPI_API_NOT_INITIALIZED;
    if (!device || !state)
        return NVAPI_INVALID_ARGUMENT;
    if (sli->version != NV_GET_CURRENT_SLI_STATE_VER1 && sli->version != NV_GET_CURRENT_SLI_STATE_VER2)
        return NVAPI_INCOMPATIBLE_STRUCT_VERSION;
    sli->maxNumAFRGroups = 1;
    sli->numAFRGroups = 1;
    sli->currentAFRIndex = 0;
    sli->nextFrameAFRIndex = 0;
    sli->previousFrameAFRIndex = 0;
    sli->bIsCurAFRGroupNew = FALSE;
    if (sli->version == NV_GET_CURRENT_SLI_STATE_VER2)
        sli->numVRSLIGpus = 0;
    return NVAPI_OK;
}

/* The private extension interface of a Direct3D 11 device context, or of a device's immediate context. */
static IWineD3D11ContextExt *d3d11_context_ext(IUnknown *device_or_context)
{
    IWineD3D11ContextExt *ext = NULL;
    ID3D11DeviceContext *context;
    ID3D11Device *device;

    if (SUCCEEDED(IUnknown_QueryInterface(device_or_context, &IID_ID3D11DeviceContext, (void **)&context)))
    {
        ID3D11DeviceContext_QueryInterface(context, &IID_IWineD3D11ContextExt, (void **)&ext);
        ID3D11DeviceContext_Release(context);
    }
    else if (SUCCEEDED(IUnknown_QueryInterface(device_or_context, &IID_ID3D11Device, (void **)&device)))
    {
        ID3D11Device_GetImmediateContext(device, &context);
        ID3D11DeviceContext_QueryInterface(context, &IID_IWineD3D11ContextExt, (void **)&ext);
        ID3D11DeviceContext_Release(context);
        ID3D11Device_Release(device);
    }
    return ext;
}

static NvAPI_Status __cdecl NvAPI_D3D11_SetDepthBoundsTest(IUnknown *device_or_context, NvU32 enable,
        float min, float max)
{
    IWineD3D11ContextExt *ext;
    HRESULT hr;

    TRACE("device_or_context %p, enable %#x, min %.8e, max %.8e.\n", device_or_context, enable, min, max);

    if (!nvapi_initialized())
        return NVAPI_API_NOT_INITIALIZED;
    if (!device_or_context)
        return NVAPI_INVALID_ARGUMENT;
    if (!(ext = d3d11_context_ext(device_or_context)))
        return NVAPI_INVALID_ARGUMENT;
    hr = ext->lpVtbl->SetDepthBounds(ext, !!enable, min, max);
    ext->lpVtbl->Release(ext);
    return SUCCEEDED(hr) ? NVAPI_OK : NVAPI_NOT_SUPPORTED;
}

static NvAPI_Status __cdecl NvAPI_D3D12_SetDepthBoundsTestValues(ID3D12GraphicsCommandList *list,
        float min, float max)
{
    ID3D12GraphicsCommandList1 *list1;

    TRACE("list %p, min %.8e, max %.8e.\n", list, min, max);

    if (!nvapi_initialized())
        return NVAPI_API_NOT_INITIALIZED;
    if (!list)
        return NVAPI_INVALID_ARGUMENT;
    if (FAILED(ID3D12GraphicsCommandList_QueryInterface(list, &IID_ID3D12GraphicsCommandList1, (void **)&list1)))
        return NVAPI_NOT_SUPPORTED;
    ID3D12GraphicsCommandList1_OMSetDepthBounds(list1, min, max);
    ID3D12GraphicsCommandList1_Release(list1);
    return NVAPI_OK;
}

/* Overlapping unordered access lets the driver leave out the waits between draws and dispatches that use one
 * view; keeping them is always correct. */
static NvAPI_Status __cdecl NvAPI_D3D11_BeginUAVOverlap(IUnknown *device_or_context)
{
    TRACE("device_or_context %p.\n", device_or_context);

    if (!nvapi_initialized())
        return NVAPI_API_NOT_INITIALIZED;
    return device_or_context ? NVAPI_OK : NVAPI_INVALID_ARGUMENT;
}

static NvAPI_Status __cdecl NvAPI_D3D11_EndUAVOverlap(IUnknown *device_or_context)
{
    TRACE("device_or_context %p.\n", device_or_context);

    if (!nvapi_initialized())
        return NVAPI_API_NOT_INITIALIZED;
    return device_or_context ? NVAPI_OK : NVAPI_INVALID_ARGUMENT;
}

/* No NVIDIA shader extension opcode can be compiled. */
static NvAPI_Status __cdecl NvAPI_D3D11_IsNvShaderExtnOpCodeSupported(IUnknown *device, NvU32 opcode,
        BOOLEAN *supported)
{
    TRACE("device %p, opcode %u, supported %p.\n", device, opcode, supported);

    if (!nvapi_initialized())
        return NVAPI_API_NOT_INITIALIZED;
    if (!device || !supported)
        return NVAPI_INVALID_ARGUMENT;
    *supported = FALSE;
    return NVAPI_OK;
}

static NvAPI_Status __cdecl NvAPI_D3D12_IsNvShaderExtnOpCodeSupported(ID3D12Device *device, NvU32 opcode,
        BOOLEAN *supported)
{
    TRACE("device %p, opcode %u, supported %p.\n", device, opcode, supported);

    if (!nvapi_initialized())
        return NVAPI_API_NOT_INITIALIZED;
    if (!device || !supported)
        return NVAPI_INVALID_ARGUMENT;
    *supported = FALSE;
    return NVAPI_OK;
}

/* IDs from NVIDIA's nvapi_interface.h. */
static const struct
{
    unsigned int id;
    void *function;
}
functions[] =
{
    {0x0150e828, NvAPI_Initialize},
    {0xd22bdd7e, NvAPI_Unload},
    {0x6c2d048c, NvAPI_GetErrorMessage},
    {0x01053fa5, NvAPI_GetInterfaceVersionString},
    {0x2926aaad, NvAPI_SYS_GetDriverAndBranchVersion},
    {0xe5ac921f, NvAPI_EnumPhysicalGPUs},
    {0x48b3ea59, NvAPI_EnumLogicalGPUs},
    {0xceee8e9f, NvAPI_GPU_GetFullName},
    {0x4b708b54, NvAPI_D3D_GetCurrentSLIState},
    {0x7aaf7a04, NvAPI_D3D11_SetDepthBoundsTest},
    {0xb9333fe9, NvAPI_D3D12_SetDepthBoundsTestValues},
    {0x65b93ca8, NvAPI_D3D11_BeginUAVOverlap},
    {0x2216a357, NvAPI_D3D11_EndUAVOverlap},
    {0x5f68da40, NvAPI_D3D11_IsNvShaderExtnOpCodeSupported},
    {0x3dfacec8, NvAPI_D3D12_IsNvShaderExtnOpCodeSupported},
};

void * __cdecl nvapi_QueryInterface(unsigned int id)
{
    static unsigned int reported[64], reported_count;
    unsigned int i;

    TRACE("id %#x.\n", id);

    for (i = 0; i < ARRAY_SIZE(functions); ++i)
    {
        if (functions[i].id == id)
            return functions[i].function;
    }
    EnterCriticalSection(&nvapi_cs);
    for (i = 0; i < reported_count && reported[i] != id; ++i);
    if (i == reported_count && reported_count < ARRAY_SIZE(reported))
    {
        reported[reported_count++] = id;
        FIXME("Function %#x is not implemented (names in NVIDIA's nvapi_interface.h).\n", id);
    }
    LeaveCriticalSection(&nvapi_cs);
    return NULL;
}
