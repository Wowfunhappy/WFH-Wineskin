/* Application-managed Direct3D 12 shader caches.
 * Licensed under the GNU LGPL version 2.1 or (at your option) any later version.
 */
#include <stdlib.h>
#include <string.h>
#include "gl_private.h"
#include "wine/debug.h"
#include "wine/list.h"

WINE_DEFAULT_DEBUG_CHANNEL(d3d12);

struct gl_cache_entry
{
    struct list entry;
    UINT key_size;
    UINT value_size;
    BYTE data[1];
};

struct gl_cache_store
{
    struct list entry;
    struct list values;
    D3D12_SHADER_CACHE_SESSION_DESC desc;
    UINT refcount;
    UINT entry_count;
    SIZE_T size;
};

struct gl_cache_session
{
    ID3D12ShaderCacheSession iface;
    LONG refcount;
    struct d3d12_gl_device *device;
    struct gl_cache_store *store;
};

static struct list cache_stores = LIST_INIT(cache_stores);
static SRWLOCK cache_lock = SRWLOCK_INIT;

static struct gl_cache_session *cache_session_from_iface(ID3D12ShaderCacheSession *iface)
{
    return CONTAINING_RECORD(iface, struct gl_cache_session, iface);
}

static void cache_store_clear(struct gl_cache_store *store)
{
    struct gl_cache_entry *entry, *next;

    LIST_FOR_EACH_ENTRY_SAFE(entry, next, &store->values, struct gl_cache_entry, entry)
    {
        list_remove(&entry->entry);
        free(entry);
    }
    store->entry_count = 0;
    store->size = 0;
}

static HRESULT STDMETHODCALLTYPE cache_session_QueryInterface(ID3D12ShaderCacheSession *iface,
        REFIID iid, void **object)
{
    if (!object) return E_POINTER;
    *object = NULL;
    if (iid && (IsEqualGUID(iid, &IID_IUnknown) || IsEqualGUID(iid, &IID_ID3D12Object)
            || IsEqualGUID(iid, &IID_ID3D12DeviceChild)
            || IsEqualGUID(iid, &IID_ID3D12ShaderCacheSession)))
    {
        *object = iface;
        ID3D12ShaderCacheSession_AddRef(iface);
        return S_OK;
    }
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE cache_session_AddRef(ID3D12ShaderCacheSession *iface)
{
    return InterlockedIncrement(&cache_session_from_iface(iface)->refcount);
}

static ULONG STDMETHODCALLTYPE cache_session_Release(ID3D12ShaderCacheSession *iface)
{
    struct gl_cache_session *session = cache_session_from_iface(iface);
    struct d3d12_gl_device *device = session->device;
    ULONG refcount = InterlockedDecrement(&session->refcount);

    if (!refcount)
    {
        d3d12_gl_private_destroy(iface);
        AcquireSRWLockExclusive(&cache_lock);
        if (!--session->store->refcount)
        {
            list_remove(&session->store->entry);
            cache_store_clear(session->store);
            free(session->store);
        }
        ReleaseSRWLockExclusive(&cache_lock);
        free(session);
        ID3D12Device9_Release(&device->ID3D12Device_iface);
    }
    return refcount;
}

static HRESULT STDMETHODCALLTYPE cache_session_GetPrivateData(ID3D12ShaderCacheSession *iface,
        REFGUID guid, UINT *size, void *data)
{
    return d3d12_gl_private_get(iface, guid, size, data);
}

static HRESULT STDMETHODCALLTYPE cache_session_SetPrivateData(ID3D12ShaderCacheSession *iface,
        REFGUID guid, UINT size, const void *data)
{
    return d3d12_gl_private_set(iface, guid, size, data);
}

static HRESULT STDMETHODCALLTYPE cache_session_SetPrivateDataInterface(ID3D12ShaderCacheSession *iface,
        REFGUID guid, const IUnknown *data)
{
    return d3d12_gl_private_set_interface(iface, guid, data);
}

static HRESULT STDMETHODCALLTYPE cache_session_SetName(ID3D12ShaderCacheSession *iface, const WCHAR *name)
{
    return d3d12_gl_private_set_name(iface, name);
}

static HRESULT STDMETHODCALLTYPE cache_session_GetDevice(ID3D12ShaderCacheSession *iface,
        REFIID iid, void **device)
{
    struct gl_cache_session *session = cache_session_from_iface(iface);
    return ID3D12Device9_QueryInterface(&session->device->ID3D12Device_iface, iid, device);
}

static struct gl_cache_entry *cache_find(struct gl_cache_store *store, const void *key, UINT key_size)
{
    struct gl_cache_entry *entry;

    LIST_FOR_EACH_ENTRY(entry, &store->values, struct gl_cache_entry, entry)
        if (entry->key_size == key_size && !memcmp(entry->data, key, key_size)) return entry;
    return NULL;
}

static HRESULT STDMETHODCALLTYPE cache_session_FindValue(ID3D12ShaderCacheSession *iface,
        const void *key, UINT key_size, void *value, UINT *value_size)
{
    struct gl_cache_session *session = cache_session_from_iface(iface);
    struct gl_cache_entry *entry;
    HRESULT hr = S_OK;

    if (!key || !key_size || !value_size) return E_INVALIDARG;
    AcquireSRWLockShared(&cache_lock);
    if (session->device->application_shader_cache_disabled
            || !(entry = cache_find(session->store, key, key_size)))
        hr = DXGI_ERROR_NOT_FOUND;
    else if (!value)
        *value_size = entry->value_size;
    else if (*value_size < entry->value_size)
    {
        *value_size = entry->value_size;
        hr = DXGI_ERROR_MORE_DATA;
    }
    else
    {
        *value_size = entry->value_size;
        memcpy(value, entry->data + entry->key_size, entry->value_size);
    }
    ReleaseSRWLockShared(&cache_lock);
    return hr;
}

static HRESULT STDMETHODCALLTYPE cache_session_StoreValue(ID3D12ShaderCacheSession *iface,
        const void *key, UINT key_size, const void *value, UINT value_size)
{
    struct gl_cache_session *session = cache_session_from_iface(iface);
    struct gl_cache_store *store = session->store;
    struct gl_cache_entry *entry;
    UINT64 cost = (UINT64)key_size + value_size;

    if (!key || !key_size || !value || !value_size) return E_INVALIDARG;
    if (cost > ~(SIZE_T)0 - FIELD_OFFSET(struct gl_cache_entry, data)) return E_OUTOFMEMORY;
    AcquireSRWLockExclusive(&cache_lock);
    if (session->device->application_shader_cache_disabled)
    {
        ReleaseSRWLockExclusive(&cache_lock);
        return S_OK;
    }
    if (cache_find(store, key, key_size))
    {
        ReleaseSRWLockExclusive(&cache_lock);
        return DXGI_ERROR_ALREADY_EXISTS;
    }
    if (cost > store->desc.MaximumInMemoryCacheSizeBytes)
    {
        ReleaseSRWLockExclusive(&cache_lock);
        return DXGI_ERROR_CACHE_FULL;
    }
    while (store->entry_count && (store->entry_count >= store->desc.MaximumInMemoryCacheEntries
            || store->size + cost > store->desc.MaximumInMemoryCacheSizeBytes))
    {
        entry = LIST_ENTRY(list_head(&store->values), struct gl_cache_entry, entry);
        list_remove(&entry->entry);
        --store->entry_count;
        store->size -= (SIZE_T)entry->key_size + entry->value_size;
        free(entry);
    }
    if (!(entry = malloc(FIELD_OFFSET(struct gl_cache_entry, data) + (SIZE_T)cost)))
    {
        ReleaseSRWLockExclusive(&cache_lock);
        return E_OUTOFMEMORY;
    }
    entry->key_size = key_size;
    entry->value_size = value_size;
    memcpy(entry->data, key, key_size);
    memcpy(entry->data + key_size, value, value_size);
    list_add_tail(&store->values, &entry->entry);
    ++store->entry_count;
    store->size += cost;
    ReleaseSRWLockExclusive(&cache_lock);
    return S_OK;
}

static void STDMETHODCALLTYPE cache_session_SetDeleteOnDestroy(ID3D12ShaderCacheSession *iface)
{
    TRACE("iface %p.\n", iface);
}

static D3D12_SHADER_CACHE_SESSION_DESC * STDMETHODCALLTYPE cache_session_GetDesc(
        ID3D12ShaderCacheSession *iface, D3D12_SHADER_CACHE_SESSION_DESC *desc)
{
    *desc = cache_session_from_iface(iface)->store->desc;
    return desc;
}

static const ID3D12ShaderCacheSessionVtbl cache_session_vtbl =
{
    cache_session_QueryInterface,
    cache_session_AddRef,
    cache_session_Release,
    cache_session_GetPrivateData,
    cache_session_SetPrivateData,
    cache_session_SetPrivateDataInterface,
    cache_session_SetName,
    cache_session_GetDevice,
    cache_session_FindValue,
    cache_session_StoreValue,
    cache_session_SetDeleteOnDestroy,
    cache_session_GetDesc,
};

HRESULT d3d12_gl_cache_session_create(struct d3d12_gl_device *device,
        const D3D12_SHADER_CACHE_SESSION_DESC *desc, REFIID iid, void **out)
{
    static const GUID null_guid;
    struct gl_cache_session *session;
    struct gl_cache_store *store;
    D3D12_SHADER_CACHE_SESSION_DESC normalized;
    HRESULT hr;

    if (!desc || IsEqualGUID(&desc->Identifier, &null_guid)) return E_INVALIDARG;
    if (desc->MaximumValueFileSizeBytes > 1024u * 1024 * 1024) return E_INVALIDARG;
    if (desc->Flags & ~(D3D12_SHADER_CACHE_FLAG_DRIVER_VERSIONED | D3D12_SHADER_CACHE_FLAG_USE_WORKING_DIR))
        return E_INVALIDARG;
    if (desc->Mode != D3D12_SHADER_CACHE_MODE_MEMORY && desc->Mode != D3D12_SHADER_CACHE_MODE_DISK)
        return E_INVALIDARG;
    if (!out) return S_FALSE;
    *out = NULL;

    normalized = *desc;
    if (!normalized.MaximumInMemoryCacheEntries) normalized.MaximumInMemoryCacheEntries = 128;
    if (!normalized.MaximumInMemoryCacheSizeBytes) normalized.MaximumInMemoryCacheSizeBytes = 1024 * 1024;
    if (!normalized.MaximumValueFileSizeBytes) normalized.MaximumValueFileSizeBytes = 128 * 1024 * 1024;

    if (!(session = calloc(1, sizeof(*session)))) return E_OUTOFMEMORY;
    session->iface.lpVtbl = &cache_session_vtbl;
    session->refcount = 1;
    session->device = device;

    AcquireSRWLockExclusive(&cache_lock);
    LIST_FOR_EACH_ENTRY(store, &cache_stores, struct gl_cache_store, entry)
    {
        if (!IsEqualGUID(&store->desc.Identifier, &normalized.Identifier)) continue;
        if (store->desc.Version != normalized.Version)
        {
            ReleaseSRWLockExclusive(&cache_lock);
            free(session);
            return DXGI_ERROR_ALREADY_EXISTS;
        }
        ++store->refcount;
        session->store = store;
        break;
    }
    if (!session->store)
    {
        if (!(store = calloc(1, sizeof(*store))))
        {
            ReleaseSRWLockExclusive(&cache_lock);
            free(session);
            return E_OUTOFMEMORY;
        }
        list_init(&store->values);
        store->desc = normalized;
        store->refcount = 1;
        list_add_tail(&cache_stores, &store->entry);
        session->store = store;
    }
    ReleaseSRWLockExclusive(&cache_lock);

    ID3D12Device9_AddRef(&device->ID3D12Device_iface);
    hr = ID3D12ShaderCacheSession_QueryInterface(&session->iface, iid, out);
    ID3D12ShaderCacheSession_Release(&session->iface);
    return hr;
}

HRESULT d3d12_gl_cache_control(struct d3d12_gl_device *device,
        D3D12_SHADER_CACHE_KIND_FLAGS kinds, D3D12_SHADER_CACHE_CONTROL_FLAGS control)
{
    const UINT valid_kinds = D3D12_SHADER_CACHE_KIND_FLAG_IMPLICIT_D3D_CACHE_FOR_DRIVER
            | D3D12_SHADER_CACHE_KIND_FLAG_IMPLICIT_D3D_CONVERSIONS
            | D3D12_SHADER_CACHE_KIND_FLAG_IMPLICIT_DRIVER_MANAGED
            | D3D12_SHADER_CACHE_KIND_FLAG_APPLICATION_MANAGED;
    const UINT valid_control = D3D12_SHADER_CACHE_CONTROL_FLAG_DISABLE
            | D3D12_SHADER_CACHE_CONTROL_FLAG_ENABLE | D3D12_SHADER_CACHE_CONTROL_FLAG_CLEAR;
    struct gl_cache_store *store;

    if (!kinds || (kinds & ~valid_kinds) || !control || (control & ~valid_control)
            || ((control & D3D12_SHADER_CACHE_CONTROL_FLAG_DISABLE)
            && (control & D3D12_SHADER_CACHE_CONTROL_FLAG_ENABLE)))
        return E_INVALIDARG;
    if (!(kinds & D3D12_SHADER_CACHE_KIND_FLAG_APPLICATION_MANAGED)) return S_OK;

    AcquireSRWLockExclusive(&cache_lock);
    if (control & D3D12_SHADER_CACHE_CONTROL_FLAG_CLEAR)
        LIST_FOR_EACH_ENTRY(store, &cache_stores, struct gl_cache_store, entry) cache_store_clear(store);
    if (control & D3D12_SHADER_CACHE_CONTROL_FLAG_DISABLE) device->application_shader_cache_disabled = TRUE;
    if (control & D3D12_SHADER_CACHE_CONTROL_FLAG_ENABLE) device->application_shader_cache_disabled = FALSE;
    ReleaseSRWLockExclusive(&cache_lock);
    return S_OK;
}
