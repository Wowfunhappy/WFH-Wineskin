/* Direct3D 12 pipeline libraries for the OpenGL frontend.
 * Licensed under the GNU LGPL version 2.1 or (at your option) any later version.
 */
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include "gl_private.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(d3d12);

struct gl_pipeline_entry
{
    struct gl_pipeline_entry *next;
    WCHAR *name;
    ID3D12PipelineState *pipeline;
};

struct gl_pipeline_library
{
    ID3D12PipelineLibrary1 iface;
    LONG refcount;
    struct d3d12_gl_device *device;
    struct gl_pipeline_entry *entries;
};

static struct gl_pipeline_library *library_from_iface(ID3D12PipelineLibrary1 *iface)
{
    return CONTAINING_RECORD(iface, struct gl_pipeline_library, iface);
}

static HRESULT STDMETHODCALLTYPE library_QueryInterface(ID3D12PipelineLibrary1 *iface, REFIID iid, void **out)
{
    if (!out) return E_POINTER;
    *out = NULL;
    if (IsEqualGUID(iid, &IID_IUnknown) || IsEqualGUID(iid, &IID_ID3D12Object)
            || IsEqualGUID(iid, &IID_ID3D12DeviceChild) || IsEqualGUID(iid, &IID_ID3D12PipelineLibrary)
            || IsEqualGUID(iid, &IID_ID3D12PipelineLibrary1))
    {
        *out = iface;
        ID3D12PipelineLibrary1_AddRef(iface);
        return S_OK;
    }
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE library_AddRef(ID3D12PipelineLibrary1 *iface)
{
    return InterlockedIncrement(&library_from_iface(iface)->refcount);
}

static ULONG STDMETHODCALLTYPE library_Release(ID3D12PipelineLibrary1 *iface)
{
    struct gl_pipeline_library *library = library_from_iface(iface);
    struct gl_pipeline_entry *entry;
    ULONG refcount = InterlockedDecrement(&library->refcount);

    if (!refcount)
    {
        while ((entry = library->entries))
        {
            library->entries = entry->next;
            ID3D12PipelineState_Release(entry->pipeline);
            free(entry->name);
            free(entry);
        }
        d3d12_gl_private_destroy(iface);
        ID3D12Device9_Release(&library->device->ID3D12Device_iface);
        free(library);
    }
    return refcount;
}

static HRESULT STDMETHODCALLTYPE library_GetPrivateData(ID3D12PipelineLibrary1 *iface,
        REFGUID guid, UINT *size, void *data)
{
    return d3d12_gl_private_get(iface, guid, size, data);
}

static HRESULT STDMETHODCALLTYPE library_SetPrivateData(ID3D12PipelineLibrary1 *iface,
        REFGUID guid, UINT size, const void *data)
{
    return d3d12_gl_private_set(iface, guid, size, data);
}

static HRESULT STDMETHODCALLTYPE library_SetPrivateDataInterface(ID3D12PipelineLibrary1 *iface,
        REFGUID guid, const IUnknown *data)
{
    return d3d12_gl_private_set_interface(iface, guid, data);
}

static HRESULT STDMETHODCALLTYPE library_SetName(ID3D12PipelineLibrary1 *iface, const WCHAR *name)
{
    return d3d12_gl_private_set_name(iface, name);
}

static HRESULT STDMETHODCALLTYPE library_GetDevice(ID3D12PipelineLibrary1 *iface, REFIID iid, void **device)
{
    struct gl_pipeline_library *library = library_from_iface(iface);
    return ID3D12Device9_QueryInterface(&library->device->ID3D12Device_iface, iid, device);
}

static struct gl_pipeline_entry *library_find(struct gl_pipeline_library *library, const WCHAR *name)
{
    struct gl_pipeline_entry *entry;
    for (entry = library->entries; entry; entry = entry->next)
        if (!wcscmp(entry->name, name)) return entry;
    return NULL;
}

static HRESULT library_store(struct gl_pipeline_library *library,
        const WCHAR *name, ID3D12PipelineState *pipeline)
{
    struct gl_pipeline_entry *entry;
    SIZE_T bytes;

    if (!name || !*name || FAILED(d3d12_gl_pipeline_validate(library->device, pipeline))) return E_INVALIDARG;
    EnterCriticalSection(&library->device->mutex);
    if (library_find(library, name))
    {
        LeaveCriticalSection(&library->device->mutex);
        return E_INVALIDARG;
    }
    bytes = (wcslen(name) + 1) * sizeof(*name);
    if (!(entry = calloc(1, sizeof(*entry))) || !(entry->name = malloc(bytes)))
    {
        free(entry);
        LeaveCriticalSection(&library->device->mutex);
        return E_OUTOFMEMORY;
    }
    memcpy(entry->name, name, bytes);
    ID3D12PipelineState_AddRef(entry->pipeline = pipeline);
    entry->next = library->entries;
    library->entries = entry;
    LeaveCriticalSection(&library->device->mutex);
    return S_OK;
}

static ID3D12PipelineState *library_get(struct gl_pipeline_library *library, const WCHAR *name)
{
    struct gl_pipeline_entry *entry;
    ID3D12PipelineState *pipeline = NULL;

    EnterCriticalSection(&library->device->mutex);
    if ((entry = library_find(library, name))) ID3D12PipelineState_AddRef(pipeline = entry->pipeline);
    LeaveCriticalSection(&library->device->mutex);
    return pipeline;
}

static HRESULT STDMETHODCALLTYPE library_StorePipeline(ID3D12PipelineLibrary1 *iface,
        const WCHAR *name, ID3D12PipelineState *pipeline)
{
    TRACE("iface %p, name %s, pipeline %p.\n", iface, debugstr_w(name), pipeline);
    return library_store(library_from_iface(iface), name, pipeline);
}

static HRESULT library_return(struct gl_pipeline_library *library, const WCHAR *name,
        ID3D12PipelineState *pipeline, REFIID iid, void **out)
{
    HRESULT hr = library_store(library, name, pipeline);
    if (hr == E_INVALIDARG) hr = S_OK;
    if (SUCCEEDED(hr)) hr = ID3D12PipelineState_QueryInterface(pipeline, iid, out);
    return hr;
}

static HRESULT STDMETHODCALLTYPE library_LoadGraphicsPipeline(ID3D12PipelineLibrary1 *iface,
        const WCHAR *name, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc, REFIID iid, void **out)
{
    struct gl_pipeline_library *library = library_from_iface(iface);
    ID3D12PipelineState *pipeline;
    HRESULT hr;

    if (!out) return E_POINTER;
    *out = NULL;
    TRACE("iface %p, name %s, desc %p, iid %s.\n", iface, debugstr_w(name), desc, debugstr_guid(iid));
    if (!name || !*name || !desc) return E_INVALIDARG;
    if ((pipeline = library_get(library, name)))
    {
        hr = ID3D12PipelineState_QueryInterface(pipeline, iid, out);
        ID3D12PipelineState_Release(pipeline);
        return hr;
    }
    if (FAILED(hr = d3d12_gl_pipeline_create(library->device, desc,
            &IID_ID3D12PipelineState, (void **)&pipeline))) return hr;
    hr = library_return(library, name, pipeline, iid, out);
    ID3D12PipelineState_Release(pipeline);
    return hr;
}

static HRESULT STDMETHODCALLTYPE library_LoadComputePipeline(ID3D12PipelineLibrary1 *iface,
        const WCHAR *name, const D3D12_COMPUTE_PIPELINE_STATE_DESC *desc, REFIID iid, void **out)
{
    struct gl_pipeline_library *library = library_from_iface(iface);
    ID3D12PipelineState *pipeline;
    HRESULT hr;

    if (!out) return E_POINTER;
    *out = NULL;
    TRACE("iface %p, name %s, desc %p, iid %s.\n", iface, debugstr_w(name), desc, debugstr_guid(iid));
    if (!name || !*name || !desc) return E_INVALIDARG;
    if ((pipeline = library_get(library, name)))
    {
        hr = ID3D12PipelineState_QueryInterface(pipeline, iid, out);
        ID3D12PipelineState_Release(pipeline);
        return hr;
    }
    if (FAILED(hr = d3d12_gl_compute_pipeline_create(library->device, desc,
            &IID_ID3D12PipelineState, (void **)&pipeline))) return hr;
    hr = library_return(library, name, pipeline, iid, out);
    ID3D12PipelineState_Release(pipeline);
    return hr;
}

static SIZE_T STDMETHODCALLTYPE library_GetSerializedSize(ID3D12PipelineLibrary1 *iface)
{
    return 0;
}

static HRESULT STDMETHODCALLTYPE library_Serialize(ID3D12PipelineLibrary1 *iface, void *data, SIZE_T size)
{
    return size ? E_INVALIDARG : S_OK;
}

static HRESULT STDMETHODCALLTYPE library_LoadPipeline(ID3D12PipelineLibrary1 *iface,
        const WCHAR *name, const D3D12_PIPELINE_STATE_STREAM_DESC *desc, REFIID iid, void **out)
{
    struct gl_pipeline_library *library = library_from_iface(iface);
    ID3D12PipelineState *pipeline;
    HRESULT hr;

    if (!out) return E_POINTER;
    *out = NULL;
    TRACE("iface %p, name %s, desc %p, iid %s.\n", iface, debugstr_w(name), desc, debugstr_guid(iid));
    if (!name || !*name || !desc) return E_INVALIDARG;
    if ((pipeline = library_get(library, name)))
    {
        hr = ID3D12PipelineState_QueryInterface(pipeline, iid, out);
        ID3D12PipelineState_Release(pipeline);
        return hr;
    }
    if (FAILED(hr = d3d12_gl_pipeline_stream_create(library->device, desc,
            &IID_ID3D12PipelineState, (void **)&pipeline))) return hr;
    hr = library_return(library, name, pipeline, iid, out);
    ID3D12PipelineState_Release(pipeline);
    return hr;
}

static const ID3D12PipelineLibrary1Vtbl library_vtbl =
{
    library_QueryInterface,
    library_AddRef,
    library_Release,
    library_GetPrivateData,
    library_SetPrivateData,
    library_SetPrivateDataInterface,
    library_SetName,
    library_GetDevice,
    library_StorePipeline,
    library_LoadGraphicsPipeline,
    library_LoadComputePipeline,
    library_GetSerializedSize,
    library_Serialize,
    library_LoadPipeline,
};

HRESULT d3d12_gl_pipeline_library_create(struct d3d12_gl_device *device,
        const void *blob, SIZE_T blob_size, REFIID iid, void **out)
{
    struct gl_pipeline_library *library;
    HRESULT hr;

    if (out) *out = NULL;
    TRACE("device %p, blob %p, size %Iu, iid %s, out %p.\n",
            device, blob, blob_size, debugstr_guid(iid), out);
    if (blob_size && !blob) return E_INVALIDARG;
    if (!(library = calloc(1, sizeof(*library)))) return E_OUTOFMEMORY;
    library->iface.lpVtbl = &library_vtbl;
    library->refcount = 1;
    library->device = device;
    ID3D12Device9_AddRef(&device->ID3D12Device_iface);
    if (!out) hr = S_FALSE;
    else hr = ID3D12PipelineLibrary1_QueryInterface(&library->iface, iid, out);
    ID3D12PipelineLibrary1_Release(&library->iface);
    return hr;
}
