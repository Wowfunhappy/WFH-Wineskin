/* Private data and debug names for the D3D12 frontend's objects.
 * Licensed under the GNU LGPL version 2.1 or (at your option) any later version.
 *
 * Every object keeps its private data here, keyed by its ID3D12Object interface pointer; an object's
 * destruction calls d3d12_gl_private_destroy() to release what it holds.
 */
#include <stdlib.h>
#include <string.h>
#include "gl_private.h"
#include "wine/list.h"

struct gl_private_entry
{
    struct list entry;
    const void *owner;
    GUID guid;
    BOOL is_interface;
    UINT size;
    union
    {
        IUnknown *object;
        BYTE data[1];
    } u;
};

static struct list gl_private_entries = LIST_INIT(gl_private_entries);
static CRITICAL_SECTION gl_private_cs;
static CRITICAL_SECTION_DEBUG gl_private_cs_debug =
{
    0, 0, &gl_private_cs,
    {&gl_private_cs_debug.ProcessLocksList, &gl_private_cs_debug.ProcessLocksList},
    0, 0, {(DWORD_PTR)(__FILE__ ": gl_private_cs")}
};
static CRITICAL_SECTION gl_private_cs = {&gl_private_cs_debug, -1, 0, 0, 0, 0};

static struct gl_private_entry *private_find(const void *owner, REFGUID guid)
{
    struct gl_private_entry *entry;
    LIST_FOR_EACH_ENTRY(entry, &gl_private_entries, struct gl_private_entry, entry)
        if (entry->owner == owner && IsEqualGUID(&entry->guid, guid)) return entry;
    return NULL;
}

static void private_free(struct gl_private_entry *entry)
{
    list_remove(&entry->entry);
    if (entry->is_interface && entry->u.object) IUnknown_Release(entry->u.object);
    free(entry);
}

static HRESULT private_store(const void *owner, REFGUID guid, UINT size, const void *data, const IUnknown *object)
{
    struct gl_private_entry *old, *entry;
    SIZE_T bytes = object || !data ? sizeof(*entry) : FIELD_OFFSET(struct gl_private_entry, u.data[size]);

    if (!(entry = calloc(1, bytes))) return E_OUTOFMEMORY;
    entry->owner = owner;
    entry->guid = *guid;
    if (data)
    {
        entry->size = size;
        memcpy(entry->u.data, data, size);
    }
    else
    {
        entry->is_interface = TRUE;
        entry->size = sizeof(IUnknown *);
        if ((entry->u.object = (IUnknown *)object)) IUnknown_AddRef(entry->u.object);
    }
    if ((old = private_find(owner, guid))) private_free(old);
    list_add_tail(&gl_private_entries, &entry->entry);
    return S_OK;
}

HRESULT d3d12_gl_private_get(const void *owner, REFGUID guid, UINT *size, void *data)
{
    struct gl_private_entry *entry;
    HRESULT hr = S_OK;

    if (!guid || !size) return E_INVALIDARG;
    EnterCriticalSection(&gl_private_cs);
    if (!(entry = private_find(owner, guid)))
    {
        *size = 0;
        hr = DXGI_ERROR_NOT_FOUND;
    }
    else if (!data)
        *size = entry->size;
    else if (*size < entry->size)
    {
        *size = entry->size;
        hr = DXGI_ERROR_MORE_DATA;
    }
    else
    {
        *size = entry->size;
        if (entry->is_interface)
        {
            if (entry->u.object) IUnknown_AddRef(entry->u.object);
            memcpy(data, &entry->u.object, sizeof(entry->u.object));
        }
        else memcpy(data, entry->u.data, entry->size);
    }
    LeaveCriticalSection(&gl_private_cs);
    return hr;
}

HRESULT d3d12_gl_private_set(const void *owner, REFGUID guid, UINT size, const void *data)
{
    struct gl_private_entry *entry;
    HRESULT hr;

    if (!guid) return E_INVALIDARG;
    EnterCriticalSection(&gl_private_cs);
    if (!data)
    {
        /* No data removes the entry; S_FALSE says there was none. */
        if ((entry = private_find(owner, guid))) { private_free(entry); hr = S_OK; }
        else hr = S_FALSE;
    }
    else hr = private_store(owner, guid, size, data, NULL);
    LeaveCriticalSection(&gl_private_cs);
    return hr;
}

HRESULT d3d12_gl_private_set_interface(const void *owner, REFGUID guid, const IUnknown *object)
{
    HRESULT hr;

    if (!guid) return E_INVALIDARG;
    EnterCriticalSection(&gl_private_cs);
    hr = private_store(owner, guid, 0, NULL, object);
    LeaveCriticalSection(&gl_private_cs);
    return hr;
}

/* The name is kept as UTF-8 under WKPDID_D3DDebugObjectName, as the device keeps its own. */
HRESULT d3d12_gl_private_set_name(const void *owner, const WCHAR *name)
{
    char *utf8;
    int length;
    HRESULT hr;

    if (!name) return E_INVALIDARG;
    if (!(length = WideCharToMultiByte(CP_UTF8, 0, name, -1, NULL, 0, NULL, NULL))) return E_INVALIDARG;
    if (!(utf8 = malloc(length))) return E_OUTOFMEMORY;
    WideCharToMultiByte(CP_UTF8, 0, name, -1, utf8, length, NULL, NULL);
    hr = d3d12_gl_private_set(owner, &WKPDID_D3DDebugObjectName, length - 1, length > 1 ? utf8 : NULL);
    free(utf8);
    return SUCCEEDED(hr) ? S_OK : hr;
}

void d3d12_gl_private_destroy(const void *owner)
{
    struct gl_private_entry *entry, *next;
    struct list released = LIST_INIT(released);

    EnterCriticalSection(&gl_private_cs);
    LIST_FOR_EACH_ENTRY_SAFE(entry, next, &gl_private_entries, struct gl_private_entry, entry)
    {
        if (entry->owner != owner) continue;
        list_remove(&entry->entry);
        list_add_tail(&released, &entry->entry);
    }
    LeaveCriticalSection(&gl_private_cs);
    /* Interfaces are released outside the lock: releasing one can destroy another object. */
    LIST_FOR_EACH_ENTRY_SAFE(entry, next, &released, struct gl_private_entry, entry)
        private_free(entry);
}
