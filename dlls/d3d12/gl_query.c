/* Query heaps and command signatures for the D3D12 frontend.
 * Licensed under the GNU LGPL version 2.1 or (at your option) any later version.
 *
 * Each query of a heap is a wined3d query, made when the query is first begun or ended. Resolving
 * waits for the wined3d results and writes them into the destination buffer in the D3D12 layout; a
 * query that was never issued resolves to zero. A resolve into a readback buffer reads the results
 * later, when the GPU has passed them, and reads the issue it was recorded after: a query issued
 * again while such a resolve still has to read it moves to another wined3d query.
 */
#include <stdlib.h>
#include <string.h>
#include "gl_private.h"
#include "wine/debug.h"
WINE_DEFAULT_DEBUG_CHANNEL(d3d12);

/* A wined3d query of a heap. The heap holds a reference while the query is in a slot or among its spare queries,
 * and each deferred resolve that reads it holds one until it has read the result. */
struct gl_query
{
    LONG refcount;
    struct wined3d_query *wined3d;
};

static void gl_query_release(struct gl_query *query)
{
    if (InterlockedDecrement(&query->refcount)) return;
    wined3d_query_decref(query->wined3d);
    free(query);
}

/* Whether a deferred resolve still has to read the query's present issue. References are added only by the device
 * lock's holder, the caller, so a query seen with the heap's reference alone keeps it so until the caller adds one;
 * a resolve lets its reference go once it has read the result. */
static BOOL gl_query_resolving(struct gl_query *query)
{
    return ReadAcquire(&query->refcount) > 1;
}

struct gl_query_slot
{
    struct gl_query *query;
    BOOL begun; /* begun and not yet ended */
};

struct gl_query_heap
{
    ID3D12QueryHeap ID3D12QueryHeap_iface;
    LONG refcount;
    struct d3d12_gl_device *device;
    D3D12_QUERY_HEAP_DESC desc;
    struct gl_query_slot *slots;
    /* Queries that left their slot while a deferred resolve still had to read them, oldest first, in a ring of
     * spare_capacity entries from spare_start. A slot issued again takes the oldest once no resolve reads it. */
    struct gl_query **spares;
    UINT spare_start, spare_count, spare_capacity;
    /* Stream-output statistics count on the CPU from each stream-output draw's statistics: wined3d's
     * stream-output queries on one stream cannot overlap in OpenGL, and the draws use their own. */
    D3D12_QUERY_DATA_SO_STATISTICS *so_data;
};

static BOOL so_query_type(D3D12_QUERY_TYPE type)
{
    return type >= D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0 && type <= D3D12_QUERY_TYPE_SO_STATISTICS_STREAM3;
}

static void so_query_remove(struct d3d12_gl_device *device, ID3D12QueryHeap *heap,
        const D3D12_QUERY_DATA_SO_STATISTICS *data)
{
    UINT i;
    for (i = 0; i < device->so_query_count;)
    {
        if (device->so_queries[i].heap == heap && (!data || device->so_queries[i].data == data))
            device->so_queries[i] = device->so_queries[--device->so_query_count];
        else ++i;
    }
}

void d3d12_gl_query_so_record(struct d3d12_gl_device *device, UINT stream, UINT64 written, UINT64 needed)
{
    UINT i;
    d3d12_gl_device_lock(device);
    for (i = 0; i < device->so_query_count; ++i)
    {
        if (device->so_queries[i].stream != stream) continue;
        device->so_queries[i].data->NumPrimitivesWritten += written;
        device->so_queries[i].data->PrimitivesStorageNeeded += needed;
    }
    d3d12_gl_device_unlock(device);
}

static const ID3D12QueryHeapVtbl query_heap_vtbl;

static struct gl_query_heap *query_heap_from_iface(ID3D12QueryHeap *iface)
{
    if (!iface || iface->lpVtbl != &query_heap_vtbl) return NULL;
    return CONTAINING_RECORD(iface, struct gl_query_heap, ID3D12QueryHeap_iface);
}

static HRESULT STDMETHODCALLTYPE query_heap_QueryInterface(ID3D12QueryHeap *iface, REFIID iid, void **out)
{
    if (!out) return E_POINTER;
    *out = NULL;
    if (!IsEqualGUID(iid, &IID_IUnknown) && !IsEqualGUID(iid, &IID_ID3D12Object)
            && !IsEqualGUID(iid, &IID_ID3D12DeviceChild) && !IsEqualGUID(iid, &IID_ID3D12Pageable)
            && !IsEqualGUID(iid, &IID_ID3D12QueryHeap)) return E_NOINTERFACE;
    ID3D12QueryHeap_AddRef(iface);
    *out = iface;
    return S_OK;
}

static ULONG STDMETHODCALLTYPE query_heap_AddRef(ID3D12QueryHeap *iface)
{
    return InterlockedIncrement(&query_heap_from_iface(iface)->refcount);
}

static ULONG STDMETHODCALLTYPE query_heap_Release(ID3D12QueryHeap *iface)
{
    struct gl_query_heap *heap = query_heap_from_iface(iface);
    ULONG ref = InterlockedDecrement(&heap->refcount);
    UINT i;
    if (!ref)
    {
        for (i = 0; i < heap->desc.Count; ++i)
            if (heap->slots[i].query) gl_query_release(heap->slots[i].query);
        for (i = 0; i < heap->spare_count; ++i)
            gl_query_release(heap->spares[(heap->spare_start + i) % heap->spare_capacity]);
        d3d12_gl_device_lock(heap->device);
        so_query_remove(heap->device, iface, NULL);
        d3d12_gl_device_unlock(heap->device);
        d3d12_gl_private_destroy(iface);
        ID3D12Device9_Release(&heap->device->ID3D12Device_iface);
        free(heap->so_data);
        free(heap->spares);
        free(heap->slots);
        free(heap);
    }
    return ref;
}

static HRESULT STDMETHODCALLTYPE query_heap_GetPrivateData(ID3D12QueryHeap *iface, REFGUID guid, UINT *size, void *data)
{
    return d3d12_gl_private_get(iface, guid, size, data);
}

static HRESULT STDMETHODCALLTYPE query_heap_SetPrivateData(ID3D12QueryHeap *iface, REFGUID guid, UINT size, const void *data)
{
    return d3d12_gl_private_set(iface, guid, size, data);
}

static HRESULT STDMETHODCALLTYPE query_heap_SetPrivateDataInterface(ID3D12QueryHeap *iface, REFGUID guid, const IUnknown *data)
{
    return d3d12_gl_private_set_interface(iface, guid, data);
}

static HRESULT STDMETHODCALLTYPE query_heap_SetName(ID3D12QueryHeap *iface, const WCHAR *name)
{
    return d3d12_gl_private_set_name(iface, name);
}

static HRESULT STDMETHODCALLTYPE query_heap_GetDevice(ID3D12QueryHeap *iface, REFIID iid, void **out)
{
    return ID3D12Device9_QueryInterface(&query_heap_from_iface(iface)->device->ID3D12Device_iface, iid, out);
}

static const ID3D12QueryHeapVtbl query_heap_vtbl =
{
    query_heap_QueryInterface,
    query_heap_AddRef,
    query_heap_Release,
    query_heap_GetPrivateData,
    query_heap_SetPrivateData,
    query_heap_SetPrivateDataInterface,
    query_heap_SetName,
    query_heap_GetDevice,
};

HRESULT d3d12_gl_query_heap_create(struct d3d12_gl_device *device, const D3D12_QUERY_HEAP_DESC *desc,
        REFIID iid, void **out)
{
    struct gl_query_heap *heap;
    HRESULT hr;

    TRACE("device %p, desc %p, iid %s.\n", device, desc, debugstr_guid(iid));
    if (out) *out = NULL;
    if (!desc || !desc->Count || desc->NodeMask > 1) return E_INVALIDARG;
    switch (desc->Type)
    {
        case D3D12_QUERY_HEAP_TYPE_OCCLUSION:
        case D3D12_QUERY_HEAP_TYPE_TIMESTAMP:
        case D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS:
        case D3D12_QUERY_HEAP_TYPE_SO_STATISTICS:
            break;
        default:
            return E_INVALIDARG;
    }
    if (!(heap = calloc(1, sizeof(*heap)))) return E_OUTOFMEMORY;
    if (!(heap->slots = calloc(desc->Count, sizeof(*heap->slots)))
            || (desc->Type == D3D12_QUERY_HEAP_TYPE_SO_STATISTICS
            && !(heap->so_data = calloc(desc->Count, sizeof(*heap->so_data)))))
    {
        free(heap->slots);
        free(heap);
        return E_OUTOFMEMORY;
    }
    heap->ID3D12QueryHeap_iface.lpVtbl = &query_heap_vtbl;
    heap->refcount = 1;
    heap->device = device;
    heap->desc = *desc;
    ID3D12Device9_AddRef(&device->ID3D12Device_iface);
    if (!out) hr = S_FALSE;
    else hr = ID3D12QueryHeap_QueryInterface(&heap->ID3D12QueryHeap_iface, iid, out);
    ID3D12QueryHeap_Release(&heap->ID3D12QueryHeap_iface);
    return hr;
}

static BOOL query_type_matches(D3D12_QUERY_HEAP_TYPE heap_type, D3D12_QUERY_TYPE type)
{
    switch (type)
    {
        case D3D12_QUERY_TYPE_OCCLUSION:
        case D3D12_QUERY_TYPE_BINARY_OCCLUSION:
            return heap_type == D3D12_QUERY_HEAP_TYPE_OCCLUSION;
        case D3D12_QUERY_TYPE_TIMESTAMP:
            return heap_type == D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        case D3D12_QUERY_TYPE_PIPELINE_STATISTICS:
            return heap_type == D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS;
        case D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0:
        case D3D12_QUERY_TYPE_SO_STATISTICS_STREAM1:
        case D3D12_QUERY_TYPE_SO_STATISTICS_STREAM2:
        case D3D12_QUERY_TYPE_SO_STATISTICS_STREAM3:
            return heap_type == D3D12_QUERY_HEAP_TYPE_SO_STATISTICS;
        default:
            return FALSE;
    }
}

HRESULT d3d12_gl_query_validate(struct d3d12_gl_device *device, ID3D12QueryHeap *iface, D3D12_QUERY_TYPE type,
        UINT index, UINT count, BOOL begin)
{
    struct gl_query_heap *heap = query_heap_from_iface(iface);
    if (!heap || heap->device != device || !query_type_matches(heap->desc.Type, type)) return E_INVALIDARG;
    if (index > heap->desc.Count || count > heap->desc.Count - index) return E_INVALIDARG;
    /* Timestamps have no beginning. */
    if (begin && type == D3D12_QUERY_TYPE_TIMESTAMP) return E_INVALIDARG;
    return S_OK;
}

static enum wined3d_query_type native_query_type(D3D12_QUERY_TYPE type)
{
    switch (type)
    {
        case D3D12_QUERY_TYPE_OCCLUSION: return WINED3D_QUERY_TYPE_OCCLUSION;
        case D3D12_QUERY_TYPE_BINARY_OCCLUSION: return WINED3D_QUERY_TYPE_OCCLUSION;
        case D3D12_QUERY_TYPE_TIMESTAMP: return WINED3D_QUERY_TYPE_TIMESTAMP;
        case D3D12_QUERY_TYPE_PIPELINE_STATISTICS: return WINED3D_QUERY_TYPE_PIPELINE_STATISTICS;
        case D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0: return WINED3D_QUERY_TYPE_SO_STATISTICS_STREAM0;
        case D3D12_QUERY_TYPE_SO_STATISTICS_STREAM1: return WINED3D_QUERY_TYPE_SO_STATISTICS_STREAM1;
        case D3D12_QUERY_TYPE_SO_STATISTICS_STREAM2: return WINED3D_QUERY_TYPE_SO_STATISTICS_STREAM2;
        default: return WINED3D_QUERY_TYPE_SO_STATISTICS_STREAM3;
    }
}

/* Keeps "query", which a deferred resolve still has to read, among the spares; without memory for it the heap lets
 * it go, and the resolve frees it. */
static void query_spare_add(struct gl_query_heap *heap, struct gl_query *query)
{
    struct gl_query **spares;
    UINT capacity, i;

    if (heap->spare_count == heap->spare_capacity)
    {
        capacity = max(16, heap->spare_capacity * 2);
        if (!(spares = malloc(capacity * sizeof(*spares))))
        {
            gl_query_release(query);
            return;
        }
        for (i = 0; i < heap->spare_count; ++i)
            spares[i] = heap->spares[(heap->spare_start + i) % heap->spare_capacity];
        free(heap->spares);
        heap->spares = spares;
        heap->spare_capacity = capacity;
        heap->spare_start = 0;
    }
    heap->spares[(heap->spare_start + heap->spare_count++) % heap->spare_capacity] = query;
}

/* The wined3d query of slot "index" for an issue of it. An issue that starts a new result (a begin, or an end
 * without one, as a timestamp's) keeps the slot's query when no deferred resolve still has to read it; otherwise
 * that query goes among the spares and the slot takes the oldest spare if no resolve reads it any more, or a new
 * query. Deferred resolves complete in about the order they were recorded, and a query becomes a spare after the
 * resolves that read it were recorded, so the oldest spare is the one that comes free first. A heap's queries are
 * all of one wined3d type: the heap's type decides it. */
static HRESULT query_get(struct gl_query_heap *heap, D3D12_QUERY_TYPE type, UINT index, BOOL begin,
        struct wined3d_query **out)
{
    struct gl_query_slot *slot = &heap->slots[index];
    struct gl_query *query = slot->query;
    BOOL new_result = begin || !slot->begun;
    HRESULT hr;

    if (query && (!new_result || !gl_query_resolving(query)))
    {
        slot->begun = begin;
        *out = query->wined3d;
        return S_OK;
    }
    if (heap->spare_count && !gl_query_resolving(heap->spares[heap->spare_start]))
    {
        slot->query = heap->spares[heap->spare_start];
        heap->spare_start = (heap->spare_start + 1) % heap->spare_capacity;
        --heap->spare_count;
    }
    else
    {
        if (!(slot->query = calloc(1, sizeof(*slot->query))))
        {
            slot->query = query;
            return E_OUTOFMEMORY;
        }
        if (FAILED(hr = d3d12_gl_wined3d_query_create(heap->device, native_query_type(type), &slot->query->wined3d)))
        {
            free(slot->query);
            slot->query = query;
            return hr;
        }
        slot->query->refcount = 1;
    }
    if (query) query_spare_add(heap, query);
    slot->begun = begin;
    *out = slot->query->wined3d;
    return S_OK;
}

HRESULT d3d12_gl_query_begin(struct d3d12_gl_device *device, ID3D12QueryHeap *iface, D3D12_QUERY_TYPE type, UINT index)
{
    struct gl_query_heap *heap = query_heap_from_iface(iface);
    struct wined3d_query *query;
    HRESULT hr;
    if (so_query_type(type))
    {
        d3d12_gl_device_lock(device);
        memset(&heap->so_data[index], 0, sizeof(heap->so_data[index]));
        so_query_remove(device, iface, &heap->so_data[index]);
        if (device->so_query_count < ARRAY_SIZE(device->so_queries))
        {
            device->so_queries[device->so_query_count].heap = iface;
            device->so_queries[device->so_query_count].stream = type - D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0;
            device->so_queries[device->so_query_count++].data = &heap->so_data[index];
        }
        else FIXME("Too many stream-output statistics queries at once.\n");
        d3d12_gl_device_unlock(device);
        return S_OK;
    }
    if (FAILED(hr = query_get(heap, type, index, TRUE, &query))) return hr;
    d3d12_gl_wined3d_query_issue(device, query, WINED3DISSUE_BEGIN);
    return S_OK;
}

HRESULT d3d12_gl_query_end(struct d3d12_gl_device *device, ID3D12QueryHeap *iface, D3D12_QUERY_TYPE type, UINT index)
{
    struct gl_query_heap *heap = query_heap_from_iface(iface);
    struct wined3d_query *query;
    HRESULT hr;
    if (so_query_type(type))
    {
        d3d12_gl_device_lock(device);
        so_query_remove(device, iface, &heap->so_data[index]);
        d3d12_gl_device_unlock(device);
        return S_OK;
    }
    if (FAILED(hr = query_get(heap, type, index, FALSE, &query))) return hr;
    d3d12_gl_wined3d_query_issue(device, query, WINED3DISSUE_END);
    return S_OK;
}

static HRESULT query_wait(struct wined3d_query *query, void *data, UINT size)
{
    return d3d12_gl_wined3d_query_get_data_wait(query, data, size);
}

/* The size of one resolved query in the destination buffer. */
static UINT query_result_size(D3D12_QUERY_TYPE type)
{
    switch (type)
    {
        case D3D12_QUERY_TYPE_PIPELINE_STATISTICS: return sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS);
        case D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0:
        case D3D12_QUERY_TYPE_SO_STATISTICS_STREAM1:
        case D3D12_QUERY_TYPE_SO_STATISTICS_STREAM2:
        case D3D12_QUERY_TYPE_SO_STATISTICS_STREAM3: return sizeof(D3D12_QUERY_DATA_SO_STATISTICS);
        default: return sizeof(UINT64);
    }
}

HRESULT d3d12_gl_query_resolve_validate(struct d3d12_gl_device *device, ID3D12QueryHeap *iface, D3D12_QUERY_TYPE type,
        UINT start, UINT count, ID3D12Resource *buffer, UINT64 offset)
{
    D3D12_RESOURCE_DESC desc;
    HRESULT hr;
    if (FAILED(hr = d3d12_gl_query_validate(device, iface, type, start, count, FALSE))) return hr;
    if (!buffer || offset % 8) return E_INVALIDARG;
    desc = ID3D12Resource_GetDesc(buffer);
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || offset > desc.Width
            || (UINT64)count * query_result_size(type) > desc.Width - offset) return E_INVALIDARG;
    return S_OK;
}

/* Results of queries the GPU has passed, written into CPU memory after the fact. */
struct deferred_resolve
{
    struct d3d12_gl_device *device;
    D3D12_QUERY_TYPE type;
    UINT count;
    struct gl_query *queries[1];
};

static HRESULT query_results(struct d3d12_gl_device *device, D3D12_QUERY_TYPE type, struct gl_query *const *queries,
        UINT count, BYTE *results);

static void deferred_resolve_complete(void *context, BYTE *cpu)
{
    struct deferred_resolve *resolve = context;
    UINT i;
    query_results(resolve->device, resolve->type, resolve->queries, resolve->count, cpu);
    for (i = 0; i < resolve->count; ++i)
        if (resolve->queries[i]) gl_query_release(resolve->queries[i]);
    free(resolve);
}

HRESULT d3d12_gl_query_resolve(struct d3d12_gl_device *device, ID3D12QueryHeap *iface, D3D12_QUERY_TYPE type,
        UINT start, UINT count, ID3D12Resource *buffer, UINT64 offset)
{
    struct gl_query_heap *heap = query_heap_from_iface(iface);
    struct deferred_resolve *resolve;
    UINT size = query_result_size(type), i;
    BYTE *results;
    HRESULT hr;

    /* Stream-output statistics are known here: the draws before this point counted them. */
    if (so_query_type(type))
    {
        d3d12_gl_device_lock(device);
        hr = d3d12_gl_buffer_write(device, ID3D12Resource_GetGPUVirtualAddress(buffer) + offset,
                heap->so_data + start, (UINT64)count * size);
        d3d12_gl_device_unlock(device);
        return hr;
    }

    /* A readback buffer receives the results once the GPU has passed them, without waiting here. The resolve holds
     * the slots' queries, and a slot issued again before it has read them moves to another query (query_get()).
     * Other buffers receive them now. */
    if (!(resolve = calloc(1, FIELD_OFFSET(struct deferred_resolve, queries[count])))) return E_OUTOFMEMORY;
    resolve->device = device;
    resolve->type = type;
    resolve->count = count;
    for (i = 0; i < count; ++i)
        if ((resolve->queries[i] = heap->slots[start + i].query)) InterlockedIncrement(&resolve->queries[i]->refcount);
    if (d3d12_gl_readback_callback(device, buffer, offset, deferred_resolve_complete, resolve)) return S_OK;
    if (!(results = calloc(count, size))) hr = E_OUTOFMEMORY;
    else if (SUCCEEDED(hr = query_results(device, type, resolve->queries, count, results)))
        hr = d3d12_gl_buffer_write(device, ID3D12Resource_GetGPUVirtualAddress(buffer) + offset, results, (UINT64)count * size);
    free(results);
    for (i = 0; i < count; ++i)
        if (resolve->queries[i]) gl_query_release(resolve->queries[i]);
    free(resolve);
    return hr;
}

static HRESULT query_results(struct d3d12_gl_device *device, D3D12_QUERY_TYPE type, struct gl_query *const *queries,
        UINT count, BYTE *results)
{
    UINT size = query_result_size(type), i;
    HRESULT hr = S_OK;

    for (i = 0; i < count && SUCCEEDED(hr); ++i)
    {
        struct wined3d_query *query = queries[i] ? queries[i]->wined3d : NULL;
        BYTE *result = results + (SIZE_T)i * size;

        /* A query that was never issued resolves to zero. */
        memset(result, 0, size);
        if (!query) continue;
        switch (type)
        {
            case D3D12_QUERY_TYPE_OCCLUSION:
            case D3D12_QUERY_TYPE_BINARY_OCCLUSION:
            {
                UINT64 samples;
                if (FAILED(hr = query_wait(query, &samples, sizeof(samples)))) break;
                if (type == D3D12_QUERY_TYPE_BINARY_OCCLUSION) samples = !!samples;
                memcpy(result, &samples, sizeof(samples));
                break;
            }
            case D3D12_QUERY_TYPE_TIMESTAMP:
                hr = query_wait(query, result, sizeof(UINT64));
                break;
            case D3D12_QUERY_TYPE_PIPELINE_STATISTICS:
            {
                D3D11_QUERY_DATA_PIPELINE_STATISTICS statistics;
                D3D12_QUERY_DATA_PIPELINE_STATISTICS out;
                if (FAILED(hr = query_wait(query, &statistics, sizeof(statistics)))) break;
                out.IAVertices = statistics.IAVertices;
                out.IAPrimitives = statistics.IAPrimitives;
                out.VSInvocations = statistics.VSInvocations;
                out.GSInvocations = statistics.GSInvocations;
                out.GSPrimitives = statistics.GSPrimitives;
                out.CInvocations = statistics.CInvocations;
                out.CPrimitives = statistics.CPrimitives;
                out.PSInvocations = statistics.PSInvocations;
                out.HSInvocations = statistics.HSInvocations;
                out.DSInvocations = statistics.DSInvocations;
                out.CSInvocations = statistics.CSInvocations;
                memcpy(result, &out, sizeof(out));
                break;
            }
            default:
            {
                D3D11_QUERY_DATA_SO_STATISTICS statistics;
                D3D12_QUERY_DATA_SO_STATISTICS out;
                if (FAILED(hr = query_wait(query, &statistics, sizeof(statistics)))) break;
                out.NumPrimitivesWritten = statistics.NumPrimitivesWritten;
                out.PrimitivesStorageNeeded = statistics.PrimitivesStorageNeeded;
                memcpy(result, &out, sizeof(out));
                break;
            }
        }
    }
    return hr;
}

/* The wait is for the command stream and the GPU, which come to the query behind everything queued before it: an engine asks while it
 * renders, so the device lock, which its submissions need, isn't held meanwhile. */
static HRESULT query_issue_and_wait(struct d3d12_gl_device *device, struct wined3d_query *query, BOOL begin, void *data, UINT size)
{
    d3d12_gl_device_lock(device);
    if (begin) d3d12_gl_wined3d_query_issue(device, query, WINED3DISSUE_BEGIN);
    d3d12_gl_wined3d_query_issue(device, query, WINED3DISSUE_END);
    d3d12_gl_device_unlock(device);
    return query_wait(query, data, size);
}

/* The CPU clock in the units of timestamps: what wined3d's timestamp queries read, in nanoseconds. */
static UINT64 cpu_timestamp(LONGLONG counter)
{
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    return (counter / frequency.QuadPart) * 1000000000 + (counter % frequency.QuadPart) * 1000000000 / frequency.QuadPart;
}

/* The GPU timestamp frequency, constant for the device's life. Timestamps count in the units a disjoint query reports. */
HRESULT d3d12_gl_timestamp_frequency(struct d3d12_gl_device *device, UINT64 *frequency)
{
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT data;
    struct wined3d_query *query;
    HRESULT hr;

    if (!frequency) return E_INVALIDARG;
    if (device->cpu_timestamps)
    {
        *frequency = 1000000000;
        return S_OK;
    }
    if ((*frequency = device->timestamp_frequency)) return S_OK;
    if (FAILED(hr = d3d12_gl_wined3d_query_create(device, WINED3D_QUERY_TYPE_TIMESTAMP_DISJOINT, &query))) return hr;
    hr = query_issue_and_wait(device, query, TRUE, &data, sizeof(data));
    wined3d_query_decref(query);
    if (SUCCEEDED(hr)) *frequency = device->timestamp_frequency = data.Frequency;
    return hr;
}

/* A GPU timestamp and the CPU clock of the same moment. Timestamps of the CPU clock are both at once; others take a query,
 * whose time on the GPU is behind the moment the result is seen by the time the poll takes. */
HRESULT d3d12_gl_clock_calibration(struct d3d12_gl_device *device, UINT64 *gpu, UINT64 *cpu)
{
    LARGE_INTEGER counter;
    struct wined3d_query *query;
    HRESULT hr;

    if (!gpu || !cpu) return E_INVALIDARG;
    if (device->cpu_timestamps)
    {
        QueryPerformanceCounter(&counter);
        *cpu = counter.QuadPart;
        *gpu = cpu_timestamp(counter.QuadPart);
        return S_OK;
    }
    if (FAILED(hr = d3d12_gl_wined3d_query_create(device, WINED3D_QUERY_TYPE_TIMESTAMP, &query))) return hr;
    hr = query_issue_and_wait(device, query, FALSE, gpu, sizeof(*gpu));
    QueryPerformanceCounter(&counter);
    *cpu = counter.QuadPart;
    wined3d_query_decref(query);
    return hr;
}

/* Command signatures. */

struct gl_command_signature
{
    ID3D12CommandSignature ID3D12CommandSignature_iface;
    LONG refcount;
    /* Command lists keep the signatures they use alive without a reference the program sees. */
    LONG internal_refcount;
    struct d3d12_gl_device *device;
    D3D12_COMMAND_SIGNATURE_DESC desc;
    D3D12_INDIRECT_ARGUMENT_DESC *arguments;
};

static const ID3D12CommandSignatureVtbl command_signature_vtbl;

static struct gl_command_signature *signature_from_iface(ID3D12CommandSignature *iface)
{
    if (!iface || iface->lpVtbl != &command_signature_vtbl) return NULL;
    return CONTAINING_RECORD(iface, struct gl_command_signature, ID3D12CommandSignature_iface);
}

static HRESULT STDMETHODCALLTYPE signature_QueryInterface(ID3D12CommandSignature *iface, REFIID iid, void **out)
{
    if (!out) return E_POINTER;
    *out = NULL;
    if (!IsEqualGUID(iid, &IID_IUnknown) && !IsEqualGUID(iid, &IID_ID3D12Object)
            && !IsEqualGUID(iid, &IID_ID3D12DeviceChild) && !IsEqualGUID(iid, &IID_ID3D12Pageable)
            && !IsEqualGUID(iid, &IID_ID3D12CommandSignature)) return E_NOINTERFACE;
    ID3D12CommandSignature_AddRef(iface);
    *out = iface;
    return S_OK;
}

static ULONG STDMETHODCALLTYPE signature_AddRef(ID3D12CommandSignature *iface)
{
    return InterlockedIncrement(&signature_from_iface(iface)->refcount);
}

static void signature_destroy(struct gl_command_signature *signature)
{
    d3d12_gl_private_destroy(&signature->ID3D12CommandSignature_iface);
    ID3D12Device9_Release(&signature->device->ID3D12Device_iface);
    free(signature->arguments);
    free(signature);
}

static ULONG STDMETHODCALLTYPE signature_Release(ID3D12CommandSignature *iface)
{
    struct gl_command_signature *signature = signature_from_iface(iface);
    ULONG ref = InterlockedDecrement(&signature->refcount);
    if (!ref && !InterlockedCompareExchange(&signature->internal_refcount, 0, 0)) signature_destroy(signature);
    return ref;
}

void d3d12_gl_command_signature_internal_addref(ID3D12CommandSignature *iface)
{
    InterlockedIncrement(&signature_from_iface(iface)->internal_refcount);
}

void d3d12_gl_command_signature_internal_release(ID3D12CommandSignature *iface)
{
    struct gl_command_signature *signature = signature_from_iface(iface);
    if (!InterlockedDecrement(&signature->internal_refcount) && !InterlockedCompareExchange(&signature->refcount, 0, 0))
        signature_destroy(signature);
}

static HRESULT STDMETHODCALLTYPE signature_GetPrivateData(ID3D12CommandSignature *iface, REFGUID guid, UINT *size, void *data)
{
    return d3d12_gl_private_get(iface, guid, size, data);
}

static HRESULT STDMETHODCALLTYPE signature_SetPrivateData(ID3D12CommandSignature *iface, REFGUID guid, UINT size, const void *data)
{
    return d3d12_gl_private_set(iface, guid, size, data);
}

static HRESULT STDMETHODCALLTYPE signature_SetPrivateDataInterface(ID3D12CommandSignature *iface, REFGUID guid, const IUnknown *data)
{
    return d3d12_gl_private_set_interface(iface, guid, data);
}

static HRESULT STDMETHODCALLTYPE signature_SetName(ID3D12CommandSignature *iface, const WCHAR *name)
{
    return d3d12_gl_private_set_name(iface, name);
}

static HRESULT STDMETHODCALLTYPE signature_GetDevice(ID3D12CommandSignature *iface, REFIID iid, void **out)
{
    return ID3D12Device9_QueryInterface(&signature_from_iface(iface)->device->ID3D12Device_iface, iid, out);
}

static const ID3D12CommandSignatureVtbl command_signature_vtbl =
{
    signature_QueryInterface,
    signature_AddRef,
    signature_Release,
    signature_GetPrivateData,
    signature_SetPrivateData,
    signature_SetPrivateDataInterface,
    signature_SetName,
    signature_GetDevice,
};

static UINT argument_size(const D3D12_INDIRECT_ARGUMENT_DESC *argument)
{
    switch (argument->Type)
    {
        case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW: return sizeof(D3D12_DRAW_ARGUMENTS);
        case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED: return sizeof(D3D12_DRAW_INDEXED_ARGUMENTS);
        case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH: return sizeof(D3D12_DISPATCH_ARGUMENTS);
        case D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW: return sizeof(D3D12_VERTEX_BUFFER_VIEW);
        case D3D12_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW: return sizeof(D3D12_INDEX_BUFFER_VIEW);
        case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT: return argument->Constant.Num32BitValuesToSet * sizeof(UINT);
        default: return sizeof(D3D12_GPU_VIRTUAL_ADDRESS);
    }
}

HRESULT d3d12_gl_command_signature_create(struct d3d12_gl_device *device, const D3D12_COMMAND_SIGNATURE_DESC *desc,
        ID3D12RootSignature *root, REFIID iid, void **out)
{
    struct gl_command_signature *signature;
    UINT i, size = 0, actions = 0;
    BOOL root_arguments = FALSE;
    HRESULT hr;

    if (out) *out = NULL;
    if (!desc || !desc->NumArgumentDescs || !desc->pArgumentDescs || desc->NodeMask > 1) return E_INVALIDARG;
    for (i = 0; i < desc->NumArgumentDescs; ++i)
    {
        const D3D12_INDIRECT_ARGUMENT_DESC *argument = &desc->pArgumentDescs[i];
        switch (argument->Type)
        {
            case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW:
            case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED:
            case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH:
                /* The draw or dispatch comes last. */
                if (i != desc->NumArgumentDescs - 1) return E_INVALIDARG;
                ++actions;
                break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT:
            case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW:
            case D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW:
            case D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW:
                root_arguments = TRUE;
                break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW:
            case D3D12_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW:
                break;
            default:
                return E_INVALIDARG;
        }
        size += argument_size(argument);
    }
    if (actions != 1) return E_INVALIDARG;
    /* Changing root arguments needs the root signature they belong to; otherwise none is allowed. */
    if (root_arguments != !!root) return E_INVALIDARG;
    if (desc->ByteStride < size || desc->ByteStride % 4) return E_INVALIDARG;
    if (!(signature = calloc(1, sizeof(*signature)))) return E_OUTOFMEMORY;
    if (!(signature->arguments = calloc(desc->NumArgumentDescs, sizeof(*signature->arguments))))
    {
        free(signature);
        return E_OUTOFMEMORY;
    }
    memcpy(signature->arguments, desc->pArgumentDescs, desc->NumArgumentDescs * sizeof(*signature->arguments));
    signature->ID3D12CommandSignature_iface.lpVtbl = &command_signature_vtbl;
    signature->refcount = 1;
    signature->device = device;
    signature->desc = *desc;
    signature->desc.pArgumentDescs = signature->arguments;
    ID3D12Device9_AddRef(&device->ID3D12Device_iface);
    if (!out) hr = S_FALSE;
    else hr = ID3D12CommandSignature_QueryInterface(&signature->ID3D12CommandSignature_iface, iid, out);
    ID3D12CommandSignature_Release(&signature->ID3D12CommandSignature_iface);
    return hr;
}

const D3D12_COMMAND_SIGNATURE_DESC *d3d12_gl_command_signature_desc(ID3D12CommandSignature *iface)
{
    struct gl_command_signature *signature = signature_from_iface(iface);
    return signature ? &signature->desc : NULL;
}

UINT d3d12_gl_indirect_argument_size(const D3D12_INDIRECT_ARGUMENT_DESC *argument)
{
    return argument_size(argument);
}
