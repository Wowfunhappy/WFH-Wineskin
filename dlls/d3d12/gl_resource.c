/* Experimental D3D12 resources, heaps, descriptors and buffer caching.
 * Licensed under the GNU LGPL version 2.1 or (at your option) any later version.
 */
#include <stdlib.h>
#include <string.h>
#include "gl_private.h"
#include "wine/debug.h"
WINE_DEFAULT_DEBUG_CHANNEL(d3d12);

/* Sparse CPU knowledge of DEFAULT-buffer contents. Entries are exact ranges,
 * shared by every alias of one physical backing. The device mutex protects
 * both per-backing ranges and the device-wide bounded LRU. Cache allocation
 * failure or eviction only loses an optimization, never rendering work. */
struct gl_buffer_storage
{
    struct d3d12_gl_device *device;
    UINT64 size;
    struct gl_buffer_cache_entry *entries;
    /* id names this backing for the device's lifetime; serial counts the
     * writes it has been told about, and writes holds the ranges of the most
     * recent ones, the write that made serial n at index n modulo its size. */
    UINT64 id, serial;
    struct { UINT64 offset, size; } writes[4096];
};

struct gl_buffer_cache_entry
{
    struct gl_buffer_cache_entry *storage_next, *prev, *next;
    struct gl_buffer_storage *storage;
    UINT64 offset;
    SIZE_T size;
    BYTE data[1];
};

static void buffer_cache_init(struct d3d12_gl_device *device)
{
    char value[32], *end;
    unsigned long mb = 512, configured;
    UINT64 bytes;
    DWORD length;
    if (device->buffer_cache_initialized) return;
    length = GetEnvironmentVariableA("WINESKIN_D3D12_BUFFER_CACHE_MB", value, sizeof(value));
    if (length && length < sizeof(value))
    {
        configured = strtoul(value, &end, 10);
        bytes = (UINT64)configured * 1024 * 1024;
        if (end != value && !*end && value[0] != '-' && configured <= 4096
                && (UINT64)(SIZE_T)bytes == bytes) mb = configured;
    }
    device->buffer_cache_budget = (SIZE_T)mb * 1024 * 1024;
    device->buffer_cache_initialized = TRUE;
    TRACE("Buffer cache budget %lu MiB.\n", mb);
}

static void buffer_cache_touch(struct gl_buffer_cache_entry *entry)
{
    struct d3d12_gl_device *device = entry->storage->device;
    if (device->buffer_cache_tail == entry) return;
    if (entry->prev) entry->prev->next = entry->next;
    else device->buffer_cache_head = entry->next;
    if (entry->next) entry->next->prev = entry->prev;
    entry->prev = device->buffer_cache_tail;
    entry->next = NULL;
    if (entry->prev) entry->prev->next = entry;
    else device->buffer_cache_head = entry;
    device->buffer_cache_tail = entry;
}

static void buffer_cache_remove(struct gl_buffer_cache_entry *entry)
{
    struct d3d12_gl_device *device = entry->storage->device;
    struct gl_buffer_cache_entry **cursor;
    for (cursor = &entry->storage->entries; *cursor; cursor = &(*cursor)->storage_next)
        if (*cursor == entry) { *cursor = entry->storage_next; break; }
    if (entry->prev) entry->prev->next = entry->next;
    else device->buffer_cache_head = entry->next;
    if (entry->next) entry->next->prev = entry->prev;
    else device->buffer_cache_tail = entry->prev;
    device->buffer_cache_bytes -= sizeof(*entry) + entry->size;
    free(entry);
}

static struct gl_buffer_storage *buffer_storage_create(struct d3d12_gl_device *device, UINT64 size)
{
    struct gl_buffer_storage *storage = NULL;
    EnterCriticalSection(&device->mutex);
    buffer_cache_init(device);
    if (device->buffer_cache_budget && (storage = calloc(1, sizeof(*storage))))
    {
        storage->device = device;
        storage->size = size;
        storage->id = ++device->next_storage_id;
    }
    LeaveCriticalSection(&device->mutex);
    return storage;
}

static void buffer_storage_destroy(struct gl_buffer_storage *storage)
{
    struct d3d12_gl_device *device;
    if (!storage) return;
    device = storage->device;
    EnterCriticalSection(&device->mutex);
    while (storage->entries) buffer_cache_remove(storage->entries);
    free(storage);
    LeaveCriticalSection(&device->mutex);
}

static void buffer_cache_invalidate(struct gl_buffer_storage *storage, UINT64 offset, UINT64 size)
{
    struct gl_buffer_cache_entry *entry, *next;
    if (!storage || !size) return;
    if (offset > storage->size || size > storage->size - offset)
    {
        /* Internal callers normally validate first. If an invalid range ever
         * reaches a write notification, dropping all knowledge is conservative. */
        offset = 0;
        size = storage->size;
    }
    ++storage->serial;
    storage->writes[storage->serial % ARRAY_SIZE(storage->writes)].offset = offset;
    storage->writes[storage->serial % ARRAY_SIZE(storage->writes)].size = size;
    for (entry = storage->entries; entry; entry = next)
    {
        next = entry->storage_next;
        if (offset < entry->offset + entry->size && entry->offset < offset + size)
            buffer_cache_remove(entry);
    }
}

static BOOL buffer_cache_read(struct gl_buffer_storage *storage, UINT64 offset, UINT64 size, void *out)
{
    struct gl_buffer_cache_entry *entry;
    UINT64 count;
    BYTE *dst = out;
    if (!storage || offset > storage->size || size > storage->size - offset) return FALSE;
    while (size)
    {
        for (entry = storage->entries; entry; entry = entry->storage_next)
            if (offset >= entry->offset && offset - entry->offset < entry->size) break;
        if (!entry) return FALSE;
        count = min(size, entry->size - (offset - entry->offset));
        if (dst) memcpy(dst, entry->data + (SIZE_T)(offset - entry->offset), (SIZE_T)count);
        buffer_cache_touch(entry);
        if (dst) dst += (SIZE_T)count;
        offset += count;
        size -= count;
    }
    return TRUE;
}

static void buffer_cache_store(struct gl_buffer_storage *storage, UINT64 offset, UINT64 size, const void *data)
{
    struct d3d12_gl_device *device;
    struct gl_buffer_cache_entry *entry;
    SIZE_T cost;
    if (!storage) return;
    buffer_cache_invalidate(storage, offset, size);
    if (!size || offset > storage->size || size > storage->size - offset
            || size > ~(SIZE_T)0 - sizeof(*entry)) return;
    device = storage->device;
    cost = sizeof(*entry) + (SIZE_T)size;
    if (cost > device->buffer_cache_budget) return;
    while (cost > device->buffer_cache_budget - device->buffer_cache_bytes)
        buffer_cache_remove(device->buffer_cache_head);
    if (!(entry = malloc(cost))) return;
    entry->storage = storage;
    entry->offset = offset;
    entry->size = (SIZE_T)size;
    memcpy(entry->data, data, (SIZE_T)size);
    entry->storage_next = storage->entries;
    storage->entries = entry;
    entry->prev = device->buffer_cache_tail;
    entry->next = NULL;
    if (entry->prev) entry->prev->next = entry;
    else device->buffer_cache_head = entry;
    device->buffer_cache_tail = entry;
    device->buffer_cache_bytes += cost;
}

/* Snapshot before destination invalidation: source and destination may share
 * one cache entry even when the actual copied byte ranges do not overlap.
 * This optional temporary is bounded by the same budget as resident entries. */
static BYTE *buffer_cache_snapshot(struct gl_buffer_storage *storage, UINT64 offset, UINT64 size)
{
    BYTE *data;
    if (!storage || !size || size > storage->device->buffer_cache_budget
            || (UINT64)(SIZE_T)size != size || !buffer_cache_read(storage, offset, size, NULL)
            || !(data = malloc((SIZE_T)size))) return NULL;
    if (!buffer_cache_read(storage, offset, size, data)) { free(data); return NULL; }
    return data;
}

/* BC7 is sampled through WineD3D's decoded GL representation. Keep the
 * original encoded blocks as authoritative CPU data: sampling cannot change
 * them, and no supported API writes BC7 except a full CPU subresource upload.
 * This is backing-owned storage, not an evictable cache or one copy per alias. */
struct gl_compressed_subresource
{
    BYTE *data;
    SIZE_T row_bytes;
    UINT rows;
};
struct gl_compressed_texture
{
    UINT count;
    struct gl_compressed_subresource *subresources;
};

static struct gl_compressed_texture *compressed_texture_create(UINT count)
{
    struct gl_compressed_texture *texture;
    if (!(texture = calloc(1, sizeof(*texture)))) return NULL;
    if (!(texture->subresources = calloc(count, sizeof(*texture->subresources))))
    { free(texture); return NULL; }
    texture->count = count;
    return texture;
}

static void compressed_texture_destroy(struct gl_compressed_texture *texture)
{
    UINT i;
    if (!texture) return;
    for (i = 0; i < texture->count; ++i) free(texture->subresources[i].data);
    free(texture->subresources);
    free(texture);
}

struct gl_texture_slot
{
    struct gl_texture_slot *next;
    UINT64 offset, size;
    D3D12_RESOURCE_DESC desc;
    ID3D11Texture2D *texture;
    struct gl_compressed_texture *compressed;
    UINT users; /* Live placed resources; protected by the device mutex. */
};

struct gl_memory_heap
{
    ID3D12Heap ID3D12Heap_iface;
    LONG refcount;
    struct d3d12_gl_device *device;
    D3D12_HEAP_DESC desc;
    BYTE *data;
    ID3D11Buffer *buffer;
    UINT64 gpu_address;
    struct gl_texture_slot *textures;
    struct gl_buffer_storage *storage;
};

struct gl_resource
{
    ID3D12Resource ID3D12Resource_iface;
    LONG refcount;
    struct d3d12_gl_device *device;
    D3D12_RESOURCE_DESC desc;
    D3D12_HEAP_PROPERTIES properties;
    D3D12_HEAP_FLAGS flags;
    ID3D11Texture2D *texture;
    BYTE *readback;
    BYTE *upload;
    struct gl_memory_heap *heap;
    struct gl_texture_slot *texture_slot;
    struct gl_compressed_texture *compressed;
    ID3D11Buffer *buffer;
    UINT64 buffer_offset;
    ID3D11UnorderedAccessView *uav;
    UINT64 gpu_address;
    struct gl_resource *next;
    struct gl_buffer_storage *storage;
};

enum gl_descriptor_kind { GL_DESCRIPTOR_EMPTY, GL_DESCRIPTOR_RTV, GL_DESCRIPTOR_SRV,
    GL_DESCRIPTOR_UAV, GL_DESCRIPTOR_SAMPLER, GL_DESCRIPTOR_CBV, GL_DESCRIPTOR_DSV };
struct gl_descriptor
{
    enum gl_descriptor_kind kind;
    IUnknown *object;
    D3D12_CONSTANT_BUFFER_VIEW_DESC cbv;
};

struct d3d12_gl_heap
{
    ID3D12DescriptorHeap ID3D12DescriptorHeap_iface;
    LONG refcount;
    struct d3d12_gl_device *device;
    D3D12_DESCRIPTOR_HEAP_DESC desc;
    struct d3d12_gl_heap *next;
    struct gl_descriptor *entries;
    UINT64 gpu_address;
};

static const ID3D12ResourceVtbl resource_vtbl;
static const ID3D12DescriptorHeapVtbl heap_vtbl;
static struct gl_resource *resource_from_iface(ID3D12Resource *iface)
{
    if (!iface || iface->lpVtbl != &resource_vtbl) return NULL;
    return CONTAINING_RECORD(iface, struct gl_resource, ID3D12Resource_iface);
}
static struct d3d12_gl_heap *heap_from_iface(ID3D12DescriptorHeap *iface)
{
    return CONTAINING_RECORD(iface, struct d3d12_gl_heap, ID3D12DescriptorHeap_iface);
}

static HRESULT STDMETHODCALLTYPE resource_QueryInterface(ID3D12Resource *iface, REFIID iid, void **out)
{
    if (!out) return E_POINTER;
    *out = NULL;
    if (!IsEqualGUID(iid, &IID_IUnknown) && !IsEqualGUID(iid, &IID_ID3D12Object)
            && !IsEqualGUID(iid, &IID_ID3D12DeviceChild) && !IsEqualGUID(iid, &IID_ID3D12Pageable)
            && !IsEqualGUID(iid, &IID_ID3D12Resource)) return E_NOINTERFACE;
    *out = iface;
    ID3D12Resource_AddRef(iface);
    return S_OK;
}
static ULONG STDMETHODCALLTYPE resource_AddRef(ID3D12Resource *iface)
{
    return InterlockedIncrement(&resource_from_iface(iface)->refcount);
}
static ULONG STDMETHODCALLTYPE resource_Release(ID3D12Resource *iface)
{
    struct gl_resource *resource = resource_from_iface(iface), **cursor;
    ULONG ref;
    /* Address resolution retains resources under this lock. Remove the weak
     * registry entry atomically with the final release to prevent resurrection. */
    EnterCriticalSection(&resource->device->mutex);
    ref = InterlockedDecrement(&resource->refcount);
    if (!ref && resource->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && resource->gpu_address)
    {
        for (cursor = &resource->device->buffers; *cursor; cursor = &(*cursor)->next)
            if (*cursor == resource) { *cursor = resource->next; break; }
    }
    if (!ref && resource->texture_slot) --resource->texture_slot->users;
    LeaveCriticalSection(&resource->device->mutex);
    if (!ref)
    {
        if (!resource->heap)
        {
            buffer_storage_destroy(resource->storage);
            compressed_texture_destroy(resource->compressed);
        }
        if (resource->uav) ID3D11UnorderedAccessView_Release(resource->uav);
        if (resource->buffer) ID3D11Buffer_Release(resource->buffer);
        if (resource->texture) ID3D11Texture2D_Release(resource->texture);
        if (resource->heap) ID3D12Heap_Release(&resource->heap->ID3D12Heap_iface);
        else
        {
            free(resource->readback);
            free(resource->upload);
        }
        ID3D12Device2_Release(&resource->device->ID3D12Device_iface);
        free(resource);
    }
    return ref;
}

static void register_buffer(struct gl_resource *resource)
{
    if (resource->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || !resource->gpu_address) return;
    EnterCriticalSection(&resource->device->mutex);
    resource->next = resource->device->buffers;
    resource->device->buffers = resource;
    LeaveCriticalSection(&resource->device->mutex);
}

static HRESULT STDMETHODCALLTYPE resource_GetPrivateData(ID3D12Resource *iface, REFGUID guid, UINT *size, void *data)
{ return E_NOTIMPL; }
static HRESULT STDMETHODCALLTYPE resource_SetPrivateData(ID3D12Resource *iface, REFGUID guid, UINT size, const void *data)
{ return E_NOTIMPL; }
static HRESULT STDMETHODCALLTYPE resource_SetPrivateDataInterface(ID3D12Resource *iface, REFGUID guid, const IUnknown *data)
{ return E_NOTIMPL; }
static HRESULT STDMETHODCALLTYPE resource_SetName(ID3D12Resource *iface, const WCHAR *name)
{
    TRACE("Object names are not implemented.\n");
    return E_NOTIMPL;
}
static HRESULT STDMETHODCALLTYPE resource_GetDevice(ID3D12Resource *iface, REFIID iid, void **out)
{
    return ID3D12Device2_QueryInterface(&resource_from_iface(iface)->device->ID3D12Device_iface, iid, out);
}
static HRESULT STDMETHODCALLTYPE resource_Map(ID3D12Resource *iface, UINT subresource, const D3D12_RANGE *range, void **out)
{
    struct gl_resource *resource = resource_from_iface(iface);
    if (out) *out = NULL;
    if (subresource || (!resource->readback && !resource->upload)) return E_INVALIDARG;
    if (range && range->Begin < range->End && range->End > resource->desc.Width) return E_INVALIDARG;
    if (out) *out = resource->readback ? resource->readback : resource->upload;
    return S_OK;
}
static void STDMETHODCALLTYPE resource_Unmap(ID3D12Resource *iface, UINT subresource, const D3D12_RANGE *range)
{
    struct gl_resource *resource = resource_from_iface(iface);
    if (subresource || (!resource->readback && !resource->upload)
            || (range && range->Begin < range->End && range->End > resource->desc.Width))
        d3d12_gl_device_mark_removed(resource->device, DXGI_ERROR_INVALID_CALL);
}
static D3D12_RESOURCE_DESC * STDMETHODCALLTYPE resource_GetDesc(ID3D12Resource *iface, D3D12_RESOURCE_DESC *out)
{
    *out = resource_from_iface(iface)->desc;
    return out;
}
static D3D12_GPU_VIRTUAL_ADDRESS STDMETHODCALLTYPE resource_GetGPUVirtualAddress(ID3D12Resource *iface)
{
    return resource_from_iface(iface)->gpu_address;
}
static HRESULT STDMETHODCALLTYPE resource_WriteToSubresource(ID3D12Resource *iface, UINT subresource,
        const D3D12_BOX *box, const void *data, UINT row_pitch, UINT slice_pitch)
{ return E_NOTIMPL; }
static HRESULT STDMETHODCALLTYPE resource_ReadFromSubresource(ID3D12Resource *iface, void *data,
        UINT row_pitch, UINT slice_pitch, UINT subresource, const D3D12_BOX *box)
{ return E_NOTIMPL; }
static HRESULT STDMETHODCALLTYPE resource_GetHeapProperties(ID3D12Resource *iface, D3D12_HEAP_PROPERTIES *properties,
        D3D12_HEAP_FLAGS *flags)
{
    struct gl_resource *resource = resource_from_iface(iface);
    if (properties) *properties = resource->properties;
    if (flags) *flags = resource->flags;
    return S_OK;
}
static const ID3D12ResourceVtbl resource_vtbl =
{
    resource_QueryInterface, resource_AddRef, resource_Release,
    resource_GetPrivateData, resource_SetPrivateData, resource_SetPrivateDataInterface, resource_SetName,
    resource_GetDevice, resource_Map, resource_Unmap, resource_GetDesc, resource_GetGPUVirtualAddress,
    resource_WriteToSubresource, resource_ReadFromSubresource, resource_GetHeapProperties,
};

static BOOL depth_format(DXGI_FORMAT format)
{
    return format == DXGI_FORMAT_D16_UNORM || format == DXGI_FORMAT_D32_FLOAT || format == DXGI_FORMAT_D24_UNORM_S8_UINT
            || format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
}

/* Typeless depth storage has one depth-stencil view format and one format
 * through which shaders read its depth. */
static DXGI_FORMAT typeless_depth_format(DXGI_FORMAT format)
{
    switch (format)
    {
        case DXGI_FORMAT_R32G8X24_TYPELESS: return DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
        case DXGI_FORMAT_R32_TYPELESS: return DXGI_FORMAT_D32_FLOAT;
        case DXGI_FORMAT_R24G8_TYPELESS: return DXGI_FORMAT_D24_UNORM_S8_UINT;
        case DXGI_FORMAT_R16_TYPELESS: return DXGI_FORMAT_D16_UNORM;
        default: return DXGI_FORMAT_UNKNOWN;
    }
}

static DXGI_FORMAT typeless_depth_srv_format(DXGI_FORMAT format)
{
    switch (format)
    {
        case DXGI_FORMAT_R32G8X24_TYPELESS: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        case DXGI_FORMAT_R32_TYPELESS: return DXGI_FORMAT_R32_FLOAT;
        case DXGI_FORMAT_R24G8_TYPELESS: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
        case DXGI_FORMAT_R16_TYPELESS: return DXGI_FORMAT_R16_UNORM;
        default: return DXGI_FORMAT_UNKNOWN;
    }
}

static DXGI_FORMAT depth_view_format(DXGI_FORMAT format)
{
    if (typeless_depth_format(format)) return typeless_depth_format(format);
    return depth_format(format) ? format : DXGI_FORMAT_UNKNOWN;
}

static UINT texture_bind_flags(const D3D12_RESOURCE_DESC *desc)
{
    UINT flags = depth_view_format(desc->Format) ? D3D11_BIND_DEPTH_STENCIL : D3D11_BIND_SHADER_RESOURCE;
    if (typeless_depth_format(desc->Format) && !(desc->Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE))
        flags |= D3D11_BIND_SHADER_RESOURCE;
    if (desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) flags |= D3D11_BIND_RENDER_TARGET;
    return flags;
}

struct texture_block_geometry
{
    UINT width, height, bytes;
};

static BOOL texture_block_geometry(DXGI_FORMAT format, struct texture_block_geometry *block)
{
    block->width = block->height = 1;
    switch (format)
    {
        case DXGI_FORMAT_R32G32B32A32_FLOAT:
        case DXGI_FORMAT_R32G32B32A32_UINT:
        case DXGI_FORMAT_R32G32B32A32_SINT:
            block->bytes = 16;
            return TRUE;
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_UNORM:
        case DXGI_FORMAT_R16G16B16A16_SNORM:
        case DXGI_FORMAT_R16G16B16A16_UINT:
        case DXGI_FORMAT_R16G16B16A16_SINT:
        case DXGI_FORMAT_R32G32_FLOAT:
        case DXGI_FORMAT_R32G32_UINT:
        case DXGI_FORMAT_R32G32_SINT:
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        case DXGI_FORMAT_R32G8X24_TYPELESS:
            block->bytes = 8;
            return TRUE;
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_R8G8B8A8_SNORM:
        case DXGI_FORMAT_R8G8B8A8_UINT:
        case DXGI_FORMAT_R8G8B8A8_SINT:
        case DXGI_FORMAT_R10G10B10A2_UINT:
        case DXGI_FORMAT_R16G16_SNORM:
        case DXGI_FORMAT_R16G16_UINT:
        case DXGI_FORMAT_R16G16_SINT:
        case DXGI_FORMAT_R32_UINT:
        case DXGI_FORMAT_R32_SINT:
        case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8X8_UNORM:
        case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R11G11B10_FLOAT:
        case DXGI_FORMAT_R16G16_FLOAT:
        case DXGI_FORMAT_R16G16_UNORM:
        case DXGI_FORMAT_R32_FLOAT:
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT:
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
            block->bytes = 4;
            return TRUE;
        case DXGI_FORMAT_B4G4R4A4_UNORM:
        case DXGI_FORMAT_B5G6R5_UNORM:
        case DXGI_FORMAT_B5G5R5A1_UNORM:
        case DXGI_FORMAT_R8G8_UNORM:
        case DXGI_FORMAT_R8G8_SNORM:
        case DXGI_FORMAT_R8G8_UINT:
        case DXGI_FORMAT_R8G8_SINT:
        case DXGI_FORMAT_R16_FLOAT:
        case DXGI_FORMAT_R16_UNORM:
        case DXGI_FORMAT_R16_SNORM:
        case DXGI_FORMAT_R16_UINT:
        case DXGI_FORMAT_R16_SINT:
        case DXGI_FORMAT_R16_TYPELESS:
        case DXGI_FORMAT_D16_UNORM:
            block->bytes = 2;
            return TRUE;
        case DXGI_FORMAT_R8_UNORM:
        case DXGI_FORMAT_R8_SNORM:
        case DXGI_FORMAT_R8_UINT:
        case DXGI_FORMAT_R8_SINT:
        case DXGI_FORMAT_A8_UNORM:
            block->bytes = 1;
            return TRUE;
        case DXGI_FORMAT_BC1_UNORM:
        case DXGI_FORMAT_BC1_UNORM_SRGB:
        case DXGI_FORMAT_BC4_UNORM:
        case DXGI_FORMAT_BC4_SNORM:
            block->width = block->height = 4;
            block->bytes = 8;
            return TRUE;
        case DXGI_FORMAT_BC2_UNORM:
        case DXGI_FORMAT_BC2_UNORM_SRGB:
        case DXGI_FORMAT_BC3_UNORM:
        case DXGI_FORMAT_BC3_UNORM_SRGB:
        case DXGI_FORMAT_BC5_UNORM:
        case DXGI_FORMAT_BC5_SNORM:
        case DXGI_FORMAT_BC6H_UF16:
        case DXGI_FORMAT_BC6H_SF16:
        case DXGI_FORMAT_BC7_UNORM:
        case DXGI_FORMAT_BC7_UNORM_SRGB:
            block->width = block->height = 4;
            block->bytes = 16;
            return TRUE;
        default:
            return FALSE;
    }
}

/* Formats WineD3D samples through a decoded GL representation; their encoded
 * blocks are retained on the CPU for readback. */
static BOOL retained_block_format(DXGI_FORMAT format)
{
    return format == DXGI_FORMAT_BC7_UNORM || format == DXGI_FORMAT_BC7_UNORM_SRGB;
}

static BOOL sampled_format(DXGI_FORMAT format)
{
    struct texture_block_geometry block;
    return !depth_view_format(format) && texture_block_geometry(format, &block);
}

/* What the frontend can do with a texture format: FALSE when it cannot hold
 * one at all. */
BOOL d3d12_gl_texture_format_info(DXGI_FORMAT format, BOOL *depth, BOOL *compressed, BOOL *integer)
{
    struct texture_block_geometry block;
    if (!texture_block_geometry(format, &block)) return FALSE;
    *depth = !!depth_view_format(format);
    *compressed = block.width > 1;
    switch (format)
    {
        case DXGI_FORMAT_R32G32B32A32_UINT: case DXGI_FORMAT_R32G32B32A32_SINT:
        case DXGI_FORMAT_R16G16B16A16_UINT: case DXGI_FORMAT_R16G16B16A16_SINT:
        case DXGI_FORMAT_R32G32_UINT: case DXGI_FORMAT_R32G32_SINT:
        case DXGI_FORMAT_R8G8B8A8_UINT: case DXGI_FORMAT_R8G8B8A8_SINT: case DXGI_FORMAT_R10G10B10A2_UINT:
        case DXGI_FORMAT_R16G16_UINT: case DXGI_FORMAT_R16G16_SINT:
        case DXGI_FORMAT_R32_UINT: case DXGI_FORMAT_R32_SINT:
        case DXGI_FORMAT_R8G8_UINT: case DXGI_FORMAT_R8G8_SINT:
        case DXGI_FORMAT_R16_UINT: case DXGI_FORMAT_R16_SINT:
        case DXGI_FORMAT_R8_UINT: case DXGI_FORMAT_R8_SINT:
            *integer = TRUE;
            break;
        default:
            *integer = FALSE;
            break;
    }
    return TRUE;
}

static void texture_block_extent(const struct texture_block_geometry *block, UINT width, UINT height,
        UINT *padded_width, UINT *padded_height, UINT *rows, UINT64 *row_bytes)
{
    UINT columns = (width + block->width - 1) / block->width;
    *rows = (height + block->height - 1) / block->height;
    *padded_width = columns * block->width;
    *padded_height = *rows * block->height;
    *row_bytes = (UINT64)columns * block->bytes;
}

static UINT full_texture_mip_count(const D3D12_RESOURCE_DESC *desc)
{
    UINT64 dimension = max(desc->Width, desc->Height);
    UINT count = 0;
    while (dimension) { ++count; dimension >>= 1; }
    return count;
}

static UINT texture_mip_count(const D3D12_RESOURCE_DESC *desc)
{
    return desc->MipLevels ? desc->MipLevels : full_texture_mip_count(desc);
}

static BOOL supported_texture_desc(const D3D12_RESOURCE_DESC *desc)
{
    UINT mips;
    struct texture_block_geometry block;
    if (!desc || desc->Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D
            || !desc->Width || desc->Width > 16384 || !desc->Height || desc->Height > 16384
            || !desc->DepthOrArraySize || desc->DepthOrArraySize > 2048 || desc->SampleDesc.Count != 1
            || desc->SampleDesc.Quality || desc->Layout != D3D12_TEXTURE_LAYOUT_UNKNOWN
            || (desc->Alignment && desc->Alignment != D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT)) return FALSE;
    mips = texture_mip_count(desc);
    if (!mips || mips > full_texture_mip_count(desc)) return FALSE;
    if (depth_view_format(desc->Format))
        return desc->DepthOrArraySize == 1 && mips == 1 && (desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)
                && !(desc->Flags & ~(D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE));
    if (!sampled_format(desc->Format) || (desc->Flags & ~D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)) return FALSE;
    texture_block_geometry(desc->Format, &block);
    if (desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) return block.width == 1;
    return !(desc->Width % block.width) && !(desc->Height % block.height);
}

static BOOL cube_capable_desc(const D3D12_RESOURCE_DESC *desc)
{
    return sampled_format(desc->Format) && desc->DepthOrArraySize == 6
            && desc->Width == desc->Height && !desc->Flags;
}

static BOOL texture_allocation_size(const D3D12_RESOURCE_DESC *desc, UINT64 *size)
{
    struct texture_block_geometry block;
    UINT64 layer_size = 0, mip_size, row_bytes;
    UINT width = desc->Width, height = desc->Height, i, padded_width, padded_height, rows;
    if (!texture_block_geometry(desc->Format, &block)) return FALSE;
    for (i = 0; i < texture_mip_count(desc); ++i)
    {
        texture_block_extent(&block, width, height, &padded_width, &padded_height, &rows, &row_bytes);
        mip_size = row_bytes * rows;
        if (layer_size > ~(UINT64)0 - mip_size) return FALSE;
        layer_size += mip_size;
        width = max(1, width >> 1);
        height = max(1, height >> 1);
    }
    if (layer_size > ~(UINT64)0 / desc->DepthOrArraySize) return FALSE;
    *size = layer_size * desc->DepthOrArraySize;
    return TRUE;
}

static BOOL valid_texture_state(const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_STATES state)
{
    UINT read_states = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    if (state == D3D12_RESOURCE_STATE_COMMON || state == D3D12_RESOURCE_STATE_COPY_SOURCE
            || state == D3D12_RESOURCE_STATE_COPY_DEST) return TRUE;
    if (depth_view_format(desc->Format))
    {
        if (state == D3D12_RESOURCE_STATE_DEPTH_WRITE || state == D3D12_RESOURCE_STATE_DEPTH_READ) return TRUE;
        if (desc->Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) return FALSE;
        return !(state & ~(read_states | D3D12_RESOURCE_STATE_DEPTH_READ));
    }
    if (state == D3D12_RESOURCE_STATE_RENDER_TARGET)
        return !!(desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    return !(state & ~read_states);
}

static BOOL valid_texture_clear(const D3D12_RESOURCE_DESC *desc, const D3D12_CLEAR_VALUE *clear)
{
    if (!clear) return TRUE;
    if (depth_view_format(desc->Format)) return clear->Format == depth_view_format(desc->Format)
            && clear->DepthStencil.Depth >= 0.0f && clear->DepthStencil.Depth <= 1.0f;
    if (clear->Format != desc->Format) return FALSE;
    return !!(desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
}

static BOOL valid_buffer_state(const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_STATES state)
{
    const UINT read_states = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_INDEX_BUFFER
            | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE
            | D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT | D3D12_RESOURCE_STATE_COPY_SOURCE;
    if (state == D3D12_RESOURCE_STATE_COPY_DEST) return TRUE;
    if (state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS) return !!(desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    return !(state & ~read_states);
}

HRESULT d3d12_gl_resource_create(struct d3d12_gl_device *device, const D3D12_HEAP_PROPERTIES *properties,
        D3D12_HEAP_FLAGS flags, const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_STATES state,
        const D3D12_CLEAR_VALUE *clear, REFIID iid, void **out)
{
    struct gl_resource *resource;
    D3D11_TEXTURE2D_DESC texture_desc = {0};
    D3D11_BUFFER_DESC buffer_desc = {0};
    D3D11_UNORDERED_ACCESS_VIEW_DESC uav_desc = {0};
    HRESULT hr;
    void *object;
    BOOL texture, gpu_buffer;
    UINT64 allocation_size;
    TRACE("device %p, properties %p, desc %p, state %#x.\n", device, properties, desc, state);
    if (out) *out = NULL;
    if (!properties || !desc || !desc->Width) return E_INVALIDARG;
    if (properties->CreationNodeMask > 1 || properties->VisibleNodeMask > 1
            || properties->CPUPageProperty != D3D12_CPU_PAGE_PROPERTY_UNKNOWN
            || properties->MemoryPoolPreference != D3D12_MEMORY_POOL_UNKNOWN || flags)
        return E_NOTIMPL;
    texture = supported_texture_desc(desc) && properties->Type == D3D12_HEAP_TYPE_DEFAULT;
    gpu_buffer = properties->Type == D3D12_HEAP_TYPE_DEFAULT
            && desc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
    if (gpu_buffer)
    {
        if (desc->Height != 1 || desc->DepthOrArraySize != 1 || desc->MipLevels != 1
                || desc->Format != DXGI_FORMAT_UNKNOWN || desc->SampleDesc.Count != 1 || desc->SampleDesc.Quality
                || desc->Layout != D3D12_TEXTURE_LAYOUT_ROW_MAJOR || clear
                || (desc->Flags & ~D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
                || !valid_buffer_state(desc, state)
                || (desc->Alignment && desc->Alignment != D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT)) return E_NOTIMPL;
        if (desc->Width > 0xffffffffu
                || ((desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) && desc->Width % 4)) return E_INVALIDARG;
    }
    else if (texture)
    {
        if (!valid_texture_state(desc, state)) return E_NOTIMPL;
        if (!valid_texture_clear(desc, clear)) return E_INVALIDARG;
    }
    else if ((properties->Type != D3D12_HEAP_TYPE_READBACK && properties->Type != D3D12_HEAP_TYPE_UPLOAD)
            || desc->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER
            || desc->Height != 1 || desc->DepthOrArraySize != 1 || desc->MipLevels != 1
            || desc->Format != DXGI_FORMAT_UNKNOWN || desc->SampleDesc.Count != 1 || desc->SampleDesc.Quality
            || desc->Layout != D3D12_TEXTURE_LAYOUT_ROW_MAJOR || desc->Flags || clear
            || (properties->Type == D3D12_HEAP_TYPE_READBACK && state != D3D12_RESOURCE_STATE_COPY_DEST)
            || (properties->Type == D3D12_HEAP_TYPE_UPLOAD && state != D3D12_RESOURCE_STATE_GENERIC_READ)
            || (desc->Alignment && desc->Alignment != D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT))
        return E_NOTIMPL;
    if (!(resource = calloc(1, sizeof(*resource)))) return E_OUTOFMEMORY;
    resource->ID3D12Resource_iface.lpVtbl = &resource_vtbl;
    resource->refcount = 1;
    resource->device = device;
    resource->desc = *desc;
    if (texture) resource->desc.MipLevels = texture_mip_count(desc);
    resource->properties = *properties;
    resource->flags = flags;
    ID3D12Device2_AddRef(&device->ID3D12Device_iface);
    if (texture)
    {
        texture_desc.Width = desc->Width;
        texture_desc.Height = desc->Height;
        texture_desc.MipLevels = texture_mip_count(desc);
        texture_desc.ArraySize = desc->DepthOrArraySize;
        texture_desc.MiscFlags = cube_capable_desc(desc) ? D3D11_RESOURCE_MISC_TEXTURECUBE : 0;
        texture_desc.Format = desc->Format;
        texture_desc.SampleDesc.Count = 1;
        texture_desc.Usage = D3D11_USAGE_DEFAULT;
        texture_desc.BindFlags = texture_bind_flags(desc);
        hr = ID3D11Device_CreateTexture2D(device->d3d11_device, &texture_desc, NULL, &resource->texture);
        ++d3d12_gl_perf.textures_created;
        if (texture_allocation_size(desc, &allocation_size)) d3d12_gl_perf.texture_bytes_created += allocation_size;
        if (SUCCEEDED(hr) && retained_block_format(desc->Format)
                && !(resource->compressed = compressed_texture_create(texture_desc.MipLevels * texture_desc.ArraySize)))
            hr = E_OUTOFMEMORY;
    }
    else if (gpu_buffer)
    {
        buffer_desc.ByteWidth = desc->Width;
        buffer_desc.Usage = D3D11_USAGE_DEFAULT;
        buffer_desc.BindFlags = D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER | D3D11_BIND_SHADER_RESOURCE;
        if (desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
        {
            buffer_desc.BindFlags |= D3D11_BIND_UNORDERED_ACCESS;
            buffer_desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
        }
        hr = ID3D11Device_CreateBuffer(device->d3d11_device, &buffer_desc, NULL, &resource->buffer);
        ++d3d12_gl_perf.buffers_created;
        if (SUCCEEDED(hr)) resource->storage = buffer_storage_create(device, desc->Width);
        if (SUCCEEDED(hr) && (desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
        {
            uav_desc.Format = DXGI_FORMAT_R32_TYPELESS;
            uav_desc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
            uav_desc.Buffer.NumElements = desc->Width / 4;
            uav_desc.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
            hr = ID3D11Device_CreateUnorderedAccessView(device->d3d11_device,
                    (ID3D11Resource *)resource->buffer, &uav_desc, &resource->uav);
        }
        if (SUCCEEDED(hr))
        {
            allocation_size = (desc->Width + 65535) & ~(UINT64)65535;
            EnterCriticalSection(&device->mutex);
            if (!device->next_gpu_address) device->next_gpu_address = 65536;
            if (device->next_gpu_address > ~(UINT64)0 - allocation_size) hr = E_OUTOFMEMORY;
            else
            {
                resource->gpu_address = device->next_gpu_address;
                device->next_gpu_address += allocation_size;
            }
            LeaveCriticalSection(&device->mutex);
        }
    }
    else
    {
        BYTE **data = properties->Type == D3D12_HEAP_TYPE_UPLOAD ? &resource->upload : &resource->readback;
        if ((UINT64)(SIZE_T)desc->Width != desc->Width
                || desc->Width > ~(UINT64)0 - (D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT - 1)
                || !(*data = calloc(1, (SIZE_T)desc->Width))) hr = E_OUTOFMEMORY;
        else
        {
            allocation_size = (desc->Width + D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT - 1)
                    & ~(UINT64)(D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT - 1);
            hr = S_OK;
            EnterCriticalSection(&device->mutex);
            if (!device->next_gpu_address) device->next_gpu_address = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
            if (device->next_gpu_address > ~(UINT64)0 - allocation_size) hr = E_OUTOFMEMORY;
            else
            {
                resource->gpu_address = device->next_gpu_address;
                device->next_gpu_address += allocation_size;
            }
            LeaveCriticalSection(&device->mutex);
        }
    }
    if (SUCCEEDED(hr))
    {
        register_buffer(resource);
        hr = ID3D12Resource_QueryInterface(&resource->ID3D12Resource_iface, iid, &object);
        if (SUCCEEDED(hr))
        {
            if (out) *out = object;
            else { IUnknown_Release((IUnknown *)object); hr = S_FALSE; }
        }
    }
    ID3D12Resource_Release(&resource->ID3D12Resource_iface);
    return hr;
}

void d3d12_gl_footprints(const D3D12_RESOURCE_DESC *desc, UINT first, UINT count, UINT64 base_offset,
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT *layouts, UINT *rows, UINT64 *row_sizes, UINT64 *total)
{
    UINT64 pitch, size, offset = 0, end = 0, row_bytes;
    struct texture_block_geometry block;
    UINT mips, subresources, mip, width, height, i, row_count;
    if (total) *total = ~(UINT64)0;
    if (!supported_texture_desc(desc) || !sampled_format(desc->Format)
            || base_offset % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT) return;
    texture_block_geometry(desc->Format, &block);
    mips = texture_mip_count(desc);
    subresources = mips * desc->DepthOrArraySize;
    if (first > subresources || count > subresources - first) return;
    for (i = 0; i < count; ++i)
    {
        mip = (first + i) % mips;
        width = max(1, (UINT)desc->Width >> mip);
        height = max(1, desc->Height >> mip);
        texture_block_extent(&block, width, height, &width, &height, &row_count, &row_bytes);
        pitch = (row_bytes + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1)
                & ~(UINT64)(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1);
        size = pitch * (row_count - 1) + row_bytes;
        if (offset > ~(UINT64)0 - size || base_offset > ~(UINT64)0 - offset
                || base_offset + offset > ~(UINT64)0 - size) return;
        if (layouts)
        {
            layouts[i].Offset = base_offset + offset;
            layouts[i].Footprint.Format = desc->Format;
            layouts[i].Footprint.Width = width;
            layouts[i].Footprint.Height = height;
            layouts[i].Footprint.Depth = 1;
            layouts[i].Footprint.RowPitch = pitch;
        }
        if (rows) rows[i] = row_count;
        if (row_sizes) row_sizes[i] = row_bytes;
        end = offset + size;
        if (i + 1 < count)
        {
            if (end > ~(UINT64)0 - (D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1)) return;
            offset = (end + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1)
                    & ~(UINT64)(D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1);
        }
    }
    if (total) *total = end;
}

HRESULT d3d12_gl_validate_copy_texture(struct d3d12_gl_device *device, const D3D12_TEXTURE_COPY_LOCATION *dst,
        UINT x, UINT y, UINT z, const D3D12_TEXTURE_COPY_LOCATION *src, const D3D12_BOX *box)
{
    struct gl_resource *d, *s, *texture, *buffer;
    const D3D12_PLACED_SUBRESOURCE_FOOTPRINT *p;
    UINT64 end, row_bytes;
    struct texture_block_geometry block;
    UINT subresource, mip, width, height, row_count;
    if (!dst || !src || !(d = resource_from_iface(dst->pResource)) || !(s = resource_from_iface(src->pResource))
            || d->device != device || s->device != device) return E_INVALIDARG;
    if (x || y || z || box) return E_NOTIMPL;
    if (d->texture && s->upload && dst->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX
            && src->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT)
    {
        texture = d;
        buffer = s;
        p = &src->PlacedFootprint;
        subresource = dst->SubresourceIndex;
    }
    else if (d->readback && s->texture && dst->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT
            && src->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX)
    {
        texture = s;
        buffer = d;
        p = &dst->PlacedFootprint;
        subresource = src->SubresourceIndex;
    }
    else return E_NOTIMPL;
    if (!sampled_format(texture->desc.Format)) return E_NOTIMPL;
    texture_block_geometry(texture->desc.Format, &block);
    if (subresource >= texture->desc.MipLevels * texture->desc.DepthOrArraySize) return E_INVALIDARG;
    mip = subresource % texture->desc.MipLevels;
    width = max(1, (UINT)texture->desc.Width >> mip);
    height = max(1, texture->desc.Height >> mip);
    texture_block_extent(&block, width, height, &width, &height, &row_count, &row_bytes);
    if (p->Offset % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT || p->Footprint.Format != texture->desc.Format
            || p->Footprint.Width != width || p->Footprint.Height != height || p->Footprint.Depth != 1
            || p->Footprint.RowPitch % D3D12_TEXTURE_DATA_PITCH_ALIGNMENT || p->Footprint.RowPitch < row_bytes)
        return E_INVALIDARG;
    end = (UINT64)p->Footprint.RowPitch * (row_count - 1) + row_bytes;
    if (p->Offset > buffer->desc.Width || end > buffer->desc.Width - p->Offset) return E_INVALIDARG;
    return S_OK;
}

static HRESULT copy_compressed_texture(struct d3d12_gl_device *device,
        const D3D12_TEXTURE_COPY_LOCATION *dst, const D3D12_TEXTURE_COPY_LOCATION *src)
{
    struct gl_resource *d = resource_from_iface(dst->pResource), *s = resource_from_iface(src->pResource);
    struct gl_resource *texture = s->upload ? d : s;
    struct gl_compressed_subresource *subresource;
    const D3D12_PLACED_SUBRESOURCE_FOOTPRINT *footprint = s->upload ? &src->PlacedFootprint : &dst->PlacedFootprint;
    UINT index = s->upload ? dst->SubresourceIndex : src->SubresourceIndex;
    struct texture_block_geometry block;
    UINT mip, width, height, padded_width, padded_height, rows, row;
    UINT64 row_bytes, size;
    BYTE *data;
    HRESULT hr;
    if (!texture->compressed || index >= texture->compressed->count) return E_NOTIMPL;
    subresource = &texture->compressed->subresources[index];
    mip = index % texture->desc.MipLevels;
    width = max(1, (UINT)texture->desc.Width >> mip);
    height = max(1, texture->desc.Height >> mip);
    texture_block_geometry(texture->desc.Format, &block);
    texture_block_extent(&block, width, height, &padded_width, &padded_height, &rows, &row_bytes);
    size = row_bytes * rows;
    if ((UINT64)(SIZE_T)size != size) return E_OUTOFMEMORY;
    if (s->upload)
    {
        /* Snapshot before touching the GPU, so retained blocks and native
         * upload see exactly the same bytes and OOM cannot leave a stale copy. */
        if (!(data = malloc((SIZE_T)size))) return E_OUTOFMEMORY;
        ++d3d12_gl_perf.texture_uploads;
        d3d12_gl_perf.texture_upload_bytes += size;
        for (row = 0; row < rows; ++row)
            memcpy(data + (SIZE_T)row * row_bytes,
                    s->upload + (SIZE_T)footprint->Offset + (SIZE_T)row * footprint->Footprint.RowPitch, (SIZE_T)row_bytes);
        ID3D11DeviceContext_UpdateSubresource(device->d3d11_context, (ID3D11Resource *)texture->texture,
                index, NULL, data, row_bytes, 0);
        hr = ID3D11Device_GetDeviceRemovedReason(device->d3d11_device);
        free(subresource->data);
        memset(subresource, 0, sizeof(*subresource));
        if (FAILED(hr)) { free(data); return hr; }
        subresource->data = data;
        subresource->row_bytes = row_bytes;
        subresource->rows = rows;
        return S_OK;
    }
    if (!subresource->data || subresource->row_bytes != row_bytes || subresource->rows != rows)
    {
        WARN("Subresource %u has no tracked compressed contents; refusing converted GL readback.\n", index);
        return E_NOTIMPL;
    }
    for (row = 0; row < rows; ++row)
        memcpy(d->readback + (SIZE_T)footprint->Offset + (SIZE_T)row * footprint->Footprint.RowPitch,
                subresource->data + (SIZE_T)row * subresource->row_bytes, (SIZE_T)row_bytes);
    return S_OK;
}

HRESULT d3d12_gl_copy_texture(struct d3d12_gl_device *device, const D3D12_TEXTURE_COPY_LOCATION *dst,
        UINT x, UINT y, UINT z, const D3D12_TEXTURE_COPY_LOCATION *src, const D3D12_BOX *box)
{
    struct gl_resource *d, *s;
    D3D11_TEXTURE2D_DESC desc;
    D3D11_MAPPED_SUBRESOURCE mapped;
    ID3D11Texture2D *staging;
    HRESULT hr;
    UINT row, mip, stage_subresource = 0, logical_width, logical_height, padded_width, padded_height, row_count;
    UINT64 row_bytes;
    struct texture_block_geometry block;
    if (FAILED(hr = d3d12_gl_validate_copy_texture(device, dst, x, y, z, src, box))) return hr;
    d = resource_from_iface(dst->pResource);
    s = resource_from_iface(src->pResource);
    if (retained_block_format(s->upload ? d->desc.Format : s->desc.Format))
        return copy_compressed_texture(device, dst, src);
    if (s->upload)
    {
        ++d3d12_gl_perf.texture_uploads;
        d3d12_gl_perf.texture_upload_bytes += (UINT64)src->PlacedFootprint.Footprint.RowPitch
                * src->PlacedFootprint.Footprint.Height;
        ID3D11DeviceContext_UpdateSubresource(device->d3d11_context, (ID3D11Resource *)d->texture, dst->SubresourceIndex, NULL,
                s->upload + (SIZE_T)src->PlacedFootprint.Offset, src->PlacedFootprint.Footprint.RowPitch, 0);
        return ID3D11Device_GetDeviceRemovedReason(device->d3d11_device);
    }
    ++d3d12_gl_perf.texture_readbacks;
    ID3D11Texture2D_GetDesc(s->texture, &desc);
    mip = src->SubresourceIndex % s->desc.MipLevels;
    logical_width = max(1, (UINT)s->desc.Width >> mip);
    logical_height = max(1, s->desc.Height >> mip);
    texture_block_geometry(s->desc.Format, &block);
    texture_block_extent(&block, logical_width, logical_height, &padded_width, &padded_height, &row_count, &row_bytes);
    desc.Width = logical_width;
    desc.Height = logical_height;
    while (desc.Width % block.width || desc.Height % block.height)
    {
        desc.Width <<= 1;
        desc.Height <<= 1;
        ++stage_subresource;
    }
    desc.MipLevels = stage_subresource + 1;
    desc.ArraySize = 1;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    desc.MiscFlags = 0;
    if (FAILED(hr = ID3D11Device_CreateTexture2D(device->d3d11_device, &desc, NULL, &staging))) return hr;
    ID3D11DeviceContext_CopySubresourceRegion(device->d3d11_context, (ID3D11Resource *)staging,
            stage_subresource, 0, 0, 0, (ID3D11Resource *)s->texture, src->SubresourceIndex, NULL);
    hr = ID3D11DeviceContext_Map(device->d3d11_context, (ID3D11Resource *)staging, stage_subresource, D3D11_MAP_READ, 0, &mapped);
    if (SUCCEEDED(hr))
    {
        for (row = 0; row < row_count; ++row)
            memcpy(d->readback + (SIZE_T)dst->PlacedFootprint.Offset + (SIZE_T)row * dst->PlacedFootprint.Footprint.RowPitch,
                    (BYTE *)mapped.pData + (SIZE_T)row * mapped.RowPitch, (SIZE_T)row_bytes);
        ID3D11DeviceContext_Unmap(device->d3d11_context, (ID3D11Resource *)staging, stage_subresource);
    }
    ID3D11Texture2D_Release(staging);
    return hr;
}

HRESULT d3d12_gl_transition_resource(struct d3d12_gl_device *device,
        const D3D12_RESOURCE_TRANSITION_BARRIER *barrier, BOOL execute)
{
    struct gl_resource *resource;
    D3D12_RESOURCE_STATES before, after;
    if (!barrier || !(resource = resource_from_iface(barrier->pResource)) || resource->device != device
            || (barrier->Subresource != D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES
            && barrier->Subresource >= (resource->desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D
            ? resource->desc.MipLevels * resource->desc.DepthOrArraySize : 1)))
        return E_INVALIDARG;
    before = barrier->StateBefore;
    after = barrier->StateAfter;
    if (resource->readback)
    {
        if (before != D3D12_RESOURCE_STATE_COPY_DEST || after != D3D12_RESOURCE_STATE_COPY_DEST)
            return E_INVALIDARG;
    }
    else if (resource->upload)
    {
        if (before != D3D12_RESOURCE_STATE_GENERIC_READ || after != D3D12_RESOURCE_STATE_GENERIC_READ)
            return E_INVALIDARG;
    }
    else if (resource->buffer)
    {
        if (!valid_buffer_state(&resource->desc, before) || !valid_buffer_state(&resource->desc, after)) return E_NOTIMPL;
    }
    else
    {
        if (!valid_texture_state(&resource->desc, before) || !valid_texture_state(&resource->desc, after)) return E_NOTIMPL;
    }
    /* The synchronous D3D11 context owns hazard transitions in this backend. */
    return S_OK;
}

static void descriptor_cleanup(struct gl_descriptor *entry)
{
    if (entry->object) IUnknown_Release(entry->object);
    memset(entry, 0, sizeof(*entry));
}
static HRESULT STDMETHODCALLTYPE heap_QueryInterface(ID3D12DescriptorHeap *iface, REFIID iid, void **out)
{
    if (!out) return E_POINTER;
    *out = NULL;
    if (!IsEqualGUID(iid, &IID_IUnknown) && !IsEqualGUID(iid, &IID_ID3D12Object)
            && !IsEqualGUID(iid, &IID_ID3D12DeviceChild) && !IsEqualGUID(iid, &IID_ID3D12Pageable)
            && !IsEqualGUID(iid, &IID_ID3D12DescriptorHeap)) return E_NOINTERFACE;
    *out = iface;
    ID3D12DescriptorHeap_AddRef(iface);
    return S_OK;
}
static ULONG STDMETHODCALLTYPE heap_AddRef(ID3D12DescriptorHeap *iface)
{ return InterlockedIncrement(&heap_from_iface(iface)->refcount); }
static ULONG STDMETHODCALLTYPE heap_Release(ID3D12DescriptorHeap *iface)
{
    struct d3d12_gl_heap *heap = heap_from_iface(iface), **cursor;
    ULONG ref = InterlockedDecrement(&heap->refcount);
    UINT i;
    if (!ref)
    {
        EnterCriticalSection(&heap->device->mutex);
        for (cursor = &heap->device->descriptor_heaps; *cursor; cursor = &(*cursor)->next)
            if (*cursor == heap) { *cursor = heap->next; break; }
        for (i = 0; i < heap->desc.NumDescriptors; ++i) descriptor_cleanup(&heap->entries[i]);
        LeaveCriticalSection(&heap->device->mutex);
        free(heap->entries);
        ID3D12Device2_Release(&heap->device->ID3D12Device_iface);
        free(heap);
    }
    return ref;
}
static HRESULT STDMETHODCALLTYPE heap_GetPrivateData(ID3D12DescriptorHeap *iface, REFGUID guid, UINT *size, void *data)
{ return E_NOTIMPL; }
static HRESULT STDMETHODCALLTYPE heap_SetPrivateData(ID3D12DescriptorHeap *iface, REFGUID guid, UINT size, const void *data)
{ return E_NOTIMPL; }
static HRESULT STDMETHODCALLTYPE heap_SetPrivateDataInterface(ID3D12DescriptorHeap *iface, REFGUID guid, const IUnknown *data)
{ return E_NOTIMPL; }
static HRESULT STDMETHODCALLTYPE heap_SetName(ID3D12DescriptorHeap *iface, const WCHAR *name)
{
    TRACE("Object names are not implemented.\n");
    return E_NOTIMPL;
}
static HRESULT STDMETHODCALLTYPE heap_GetDevice(ID3D12DescriptorHeap *iface, REFIID iid, void **out)
{ return ID3D12Device2_QueryInterface(&heap_from_iface(iface)->device->ID3D12Device_iface, iid, out); }
static D3D12_DESCRIPTOR_HEAP_DESC * STDMETHODCALLTYPE heap_GetDesc(ID3D12DescriptorHeap *iface, D3D12_DESCRIPTOR_HEAP_DESC *out)
{ *out = heap_from_iface(iface)->desc; return out; }
static D3D12_CPU_DESCRIPTOR_HANDLE * STDMETHODCALLTYPE heap_GetCPUDescriptorHandleForHeapStart(
        ID3D12DescriptorHeap *iface, D3D12_CPU_DESCRIPTOR_HANDLE *out)
{
    struct d3d12_gl_heap *heap = heap_from_iface(iface);
    out->ptr = (SIZE_T)heap->entries;
    TRACE("heap %p type %u count %u CPU base %#Ix stride %Iu.\n",
            iface, heap->desc.Type, heap->desc.NumDescriptors, out->ptr, sizeof(*heap->entries));
    return out;
}
static D3D12_GPU_DESCRIPTOR_HANDLE * STDMETHODCALLTYPE heap_GetGPUDescriptorHandleForHeapStart(
        ID3D12DescriptorHeap *iface, D3D12_GPU_DESCRIPTOR_HANDLE *out)
{ out->ptr = heap_from_iface(iface)->gpu_address; return out; }
static const ID3D12DescriptorHeapVtbl heap_vtbl =
{
    heap_QueryInterface, heap_AddRef, heap_Release,
    heap_GetPrivateData, heap_SetPrivateData, heap_SetPrivateDataInterface, heap_SetName, heap_GetDevice,
    heap_GetDesc, heap_GetCPUDescriptorHandleForHeapStart, heap_GetGPUDescriptorHandleForHeapStart,
};
UINT d3d12_gl_descriptor_size(D3D12_DESCRIPTOR_HEAP_TYPE type)
{
    return type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV || type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV
            || type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV
            || type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER ? sizeof(struct gl_descriptor) : 0;
}
HRESULT d3d12_gl_heap_create(struct d3d12_gl_device *device, const D3D12_DESCRIPTOR_HEAP_DESC *desc,
        REFIID iid, void **out)
{
    struct d3d12_gl_heap *heap;
    HRESULT hr = S_OK;
    void *object;
    UINT64 allocation_size;
    if (out) *out = NULL;
    if (!desc || !desc->NumDescriptors) return E_INVALIDARG;
    if (!d3d12_gl_descriptor_size(desc->Type) || (desc->Flags & ~D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)
            || desc->NodeMask > 1) return E_NOTIMPL;
    if ((desc->Type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV || desc->Type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV)
            && desc->Flags) return E_INVALIDARG;
    if (desc->Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER && desc->Flags && desc->NumDescriptors > 2048)
        return E_INVALIDARG;
    allocation_size = (UINT64)desc->NumDescriptors * sizeof(*heap->entries);
    if ((UINT64)(SIZE_T)allocation_size != allocation_size) return E_OUTOFMEMORY;
    if (!(heap = calloc(1, sizeof(*heap)))) return E_OUTOFMEMORY;
    if (!(heap->entries = calloc(desc->NumDescriptors, sizeof(*heap->entries))))
    { free(heap); return E_OUTOFMEMORY; }
    heap->ID3D12DescriptorHeap_iface.lpVtbl = &heap_vtbl;
    heap->refcount = 1;
    heap->device = device;
    heap->desc = *desc;
    ID3D12Device2_AddRef(&device->ID3D12Device_iface);
    EnterCriticalSection(&device->mutex);
    if (desc->Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)
    {
        if (!device->next_descriptor_address) device->next_descriptor_address = sizeof(struct gl_descriptor);
        if (device->next_descriptor_address > ~(UINT64)0 - allocation_size) hr = E_OUTOFMEMORY;
        else
        {
            heap->gpu_address = device->next_descriptor_address;
            device->next_descriptor_address += allocation_size;
        }
    }
    heap->next = device->descriptor_heaps;
    device->descriptor_heaps = heap;
    LeaveCriticalSection(&device->mutex);
    if (SUCCEEDED(hr))
    {
        hr = ID3D12DescriptorHeap_QueryInterface(&heap->ID3D12DescriptorHeap_iface, iid, &object);
        if (SUCCEEDED(hr))
        {
            if (out) *out = object;
            else { IUnknown_Release((IUnknown *)object); hr = S_FALSE; }
        }
    }
    ID3D12DescriptorHeap_Release(&heap->ID3D12DescriptorHeap_iface);
    return hr;
}
/* Caller holds device->mutex. Never dereference a caller-provided CPU address. */
static struct gl_descriptor *find_descriptor(struct d3d12_gl_device *device, D3D12_CPU_DESCRIPTOR_HANDLE handle,
        D3D12_DESCRIPTOR_HEAP_TYPE type, UINT count, struct d3d12_gl_heap **owner)
{
    struct d3d12_gl_heap *heap;
    SIZE_T start, offset;
    for (heap = device->descriptor_heaps; heap; heap = heap->next)
    {
        if (heap->desc.Type != type) continue;
        start = (SIZE_T)heap->entries;
        if (handle.ptr < start) continue;
        offset = handle.ptr - start;
        if (offset % sizeof(*heap->entries)) continue;
        offset /= sizeof(*heap->entries);
        if (offset >= heap->desc.NumDescriptors || count > heap->desc.NumDescriptors - offset) continue;
        if (owner) *owner = heap;
        return &heap->entries[offset];
    }
    return NULL;
}
static HRESULT write_descriptor(struct d3d12_gl_device *device, D3D12_CPU_DESCRIPTOR_HANDLE handle,
        D3D12_DESCRIPTOR_HEAP_TYPE type, const struct gl_descriptor *value)
{
    struct gl_descriptor *entry;
    HRESULT hr = E_INVALIDARG;
    EnterCriticalSection(&device->mutex);
    if ((entry = find_descriptor(device, handle, type, 1, NULL)))
    {
        if (value->object) IUnknown_AddRef(value->object);
        descriptor_cleanup(entry);
        *entry = *value;
        hr = S_OK;
    }
    else
    {
        struct d3d12_gl_heap *heap;
        WARN("Descriptor write rejected: type %u handle %#Ix.\n", type, handle.ptr);
        for (heap = device->descriptor_heaps; heap; heap = heap->next)
            WARN("Live heap %p type %u count %u CPU base %p stride %Iu.\n",
                    heap, heap->desc.Type, heap->desc.NumDescriptors, heap->entries, sizeof(*heap->entries));
    }
    LeaveCriticalSection(&device->mutex);
    return hr;
}
HRESULT d3d12_gl_descriptor_heap_validate(struct d3d12_gl_device *device, ID3D12DescriptorHeap *iface,
        D3D12_DESCRIPTOR_HEAP_TYPE type)
{
    struct d3d12_gl_heap *heap;
    if (!iface || iface->lpVtbl != &heap_vtbl) return E_INVALIDARG;
    heap = heap_from_iface(iface);
    if (heap->device != device || heap->desc.Type != type || !(heap->desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE))
        return E_INVALIDARG;
    return S_OK;
}
HRESULT d3d12_gl_descriptor_handle_validate(struct d3d12_gl_device *device, ID3D12DescriptorHeap *iface,
        D3D12_DESCRIPTOR_HEAP_TYPE type, D3D12_GPU_DESCRIPTOR_HANDLE handle)
{
    struct d3d12_gl_heap *heap;
    UINT64 offset;
    HRESULT hr;
    if (FAILED(hr = d3d12_gl_descriptor_heap_validate(device, iface, type))) return hr;
    heap = heap_from_iface(iface);
    if (handle.ptr < heap->gpu_address) return E_INVALIDARG;
    offset = handle.ptr - heap->gpu_address;
    return offset % sizeof(*heap->entries) || offset / sizeof(*heap->entries) >= heap->desc.NumDescriptors
            ? E_INVALIDARG : S_OK;
}
static HRESULT acquire_gpu_descriptor(struct d3d12_gl_device *device, ID3D12DescriptorHeap *iface,
        D3D12_GPU_DESCRIPTOR_HANDLE handle, D3D12_DESCRIPTOR_HEAP_TYPE type, enum gl_descriptor_kind kind, IUnknown **out)
{
    struct d3d12_gl_heap *heap;
    struct gl_descriptor *entry;
    HRESULT hr;
    *out = NULL;
    if (FAILED(hr = d3d12_gl_descriptor_handle_validate(device, iface, type, handle))) return hr;
    heap = heap_from_iface(iface);
    EnterCriticalSection(&device->mutex);
    entry = &heap->entries[(handle.ptr - heap->gpu_address) / sizeof(*heap->entries)];
    if (entry->kind != kind) hr = E_INVALIDARG;
    else
    {
        *out = entry->object;
        if (*out) IUnknown_AddRef(*out);
    }
    LeaveCriticalSection(&device->mutex);
    return hr;
}
HRESULT d3d12_gl_srv_acquire(struct d3d12_gl_device *device, ID3D12DescriptorHeap *heap,
        D3D12_GPU_DESCRIPTOR_HANDLE handle, ID3D11ShaderResourceView **out)
{ return acquire_gpu_descriptor(device, heap, handle, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, GL_DESCRIPTOR_SRV, (IUnknown **)out); }
HRESULT d3d12_gl_sampler_acquire(struct d3d12_gl_device *device, ID3D12DescriptorHeap *heap,
        D3D12_GPU_DESCRIPTOR_HANDLE handle, ID3D11SamplerState **out)
{ return acquire_gpu_descriptor(device, heap, handle, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, GL_DESCRIPTOR_SAMPLER, (IUnknown **)out); }

HRESULT d3d12_gl_create_rtv(struct d3d12_gl_device *device, ID3D12Resource *iface,
        const D3D12_RENDER_TARGET_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE handle)
{
    struct gl_resource *resource = resource_from_iface(iface);
    struct gl_descriptor value = {GL_DESCRIPTOR_RTV};
    D3D11_RENDER_TARGET_VIEW_DESC view_desc = {0};
    ID3D11RenderTargetView *view;
    HRESULT hr;
    TRACE("resource %p, desc %p, destination %#Ix.\n", iface, desc, handle.ptr);
    if (desc) TRACE("RTV format %u, dimension %u, mip %u, plane %u.\n",
            desc->Format, desc->ViewDimension, desc->Texture2D.MipSlice, desc->Texture2D.PlaneSlice);
    if (!iface)
    {
        if (!desc || !sampled_format(desc->Format)) return E_INVALIDARG;
        return write_descriptor(device, handle, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, &value);
    }
    if (!resource || resource->device != device || !resource->texture
            || !(resource->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)) return E_INVALIDARG;
    if (desc)
    {
        view_desc.Format = desc->Format != DXGI_FORMAT_UNKNOWN ? desc->Format : resource->desc.Format;
        if (desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2D)
        {
            if (desc->Texture2D.PlaneSlice) return E_NOTIMPL;
            view_desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
            view_desc.Texture2D.MipSlice = desc->Texture2D.MipSlice;
        }
        else if (desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DARRAY)
        {
            if (desc->Texture2DArray.PlaneSlice) return E_NOTIMPL;
            view_desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
            view_desc.Texture2DArray.MipSlice = desc->Texture2DArray.MipSlice;
            view_desc.Texture2DArray.FirstArraySlice = desc->Texture2DArray.FirstArraySlice;
            view_desc.Texture2DArray.ArraySize = desc->Texture2DArray.ArraySize;
        }
        else
        {
            WARN("Render target view dimension %u is not implemented.\n", desc->ViewDimension);
            return E_NOTIMPL;
        }
    }
    if (FAILED(hr = ID3D11Device_CreateRenderTargetView(device->d3d11_device,
            (ID3D11Resource *)resource->texture, desc ? &view_desc : NULL, &view))) return hr;
    value.object = (IUnknown *)view;
    hr = write_descriptor(device, handle, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, &value);
    ID3D11RenderTargetView_Release(view);
    return hr;
}
HRESULT d3d12_gl_rtv_acquire(struct d3d12_gl_device *device, D3D12_CPU_DESCRIPTOR_HANDLE handle,
        ID3D11RenderTargetView **out)
{
    struct gl_descriptor *entry;
    HRESULT hr = E_INVALIDARG;
    *out = NULL;
    EnterCriticalSection(&device->mutex);
    if ((entry = find_descriptor(device, handle, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, NULL))
            && entry->kind == GL_DESCRIPTOR_RTV)
    {
        if (entry->object) IUnknown_AddRef(entry->object);
        *out = (ID3D11RenderTargetView *)entry->object;
        hr = S_OK;
    }
    LeaveCriticalSection(&device->mutex);
    return hr;
}
/* Four bytes under this GUID give a native view its component mapping; the
 * Direct3D 11 layer passes them to WineD3D. */
static const GUID component_mapping_guid =
        {0x5d0c8f2e, 0x3b71, 0x4c5a, {0x9e, 0x44, 0x1a, 0x6f, 0x0b, 0xd2, 0x77, 0x31}};
HRESULT d3d12_gl_create_srv(struct d3d12_gl_device *device, ID3D12Resource *iface,
        const D3D12_SHADER_RESOURCE_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE handle)
{
    struct gl_resource *resource = resource_from_iface(iface);
    struct gl_descriptor value = {GL_DESCRIPTOR_SRV};
    D3D11_SHADER_RESOURCE_VIEW_DESC view_desc = {0};
    ID3D11ShaderResourceView *view = NULL;
    UINT first_mip = 0, mip_count, first_layer = 0, layer_count;
    BOOL array, cube, typeless_depth, mapped = FALSE;
    UINT i;
    BYTE mapping[4];
    HRESULT hr;
    TRACE("resource %p, desc %p, destination %#Ix.\n", iface, desc, handle.ptr);
    if (desc) TRACE("format %u, dimension %u, mapping %#x.\n",
            desc->Format, desc->ViewDimension, desc->Shader4ComponentMapping);
    if (iface && (!resource || resource->device != device || !resource->texture)) return E_INVALIDARG;
    if (!resource && !desc) return E_INVALIDARG;
    typeless_depth = resource && typeless_depth_format(resource->desc.Format);
    if (resource && ((!sampled_format(resource->desc.Format) && !typeless_depth)
            || (resource->desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE))) return E_NOTIMPL;
    if (typeless_depth && (!desc || desc->Format != typeless_depth_srv_format(resource->desc.Format)
            || desc->ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2D)) return E_INVALIDARG;
    array = desc ? desc->ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY : resource->desc.DepthOrArraySize > 1;
    cube = desc && desc->ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBE;
    mip_count = resource ? resource->desc.MipLevels : 1;
    layer_count = resource ? resource->desc.DepthOrArraySize : 1;
    if (desc)
    {
        UINT zero_mapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(
                D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0, D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0,
                D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0, D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0);
        /* A typed null resource has no storage format to allocate. Native
         * null sampling already returns zeros, including an all-zero swizzle. */
        if ((!typeless_depth && !sampled_format(desc->Format)
                && (resource || (desc->Format != DXGI_FORMAT_R32_FLOAT && desc->Format != DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS)))
                || (resource && !typeless_depth && desc->Format != resource->desc.Format)
                || (desc->ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2D && !array && !cube)
                || (desc->Shader4ComponentMapping != D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING
                && !resource && desc->Shader4ComponentMapping != zero_mapping)) return E_NOTIMPL;
        if (resource && desc->Shader4ComponentMapping != D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING)
        {
            for (i = 0; i < 4; ++i)
                if ((mapping[i] = D3D12_DECODE_SHADER_4_COMPONENT_MAPPING(i, desc->Shader4ComponentMapping)) > 5)
                    return E_INVALIDARG;
            mapped = TRUE;
        }
        if (cube)
        {
            if (desc->TextureCube.ResourceMinLODClamp != 0.0f) return E_NOTIMPL;
            if (resource && !cube_capable_desc(&resource->desc)) return E_INVALIDARG;
            first_mip = desc->TextureCube.MostDetailedMip;
            mip_count = desc->TextureCube.MipLevels;
            layer_count = 6;
        }
        else if (array)
        {
            if (desc->Texture2DArray.PlaneSlice || desc->Texture2DArray.ResourceMinLODClamp != 0.0f) return E_NOTIMPL;
            first_mip = desc->Texture2DArray.MostDetailedMip;
            mip_count = desc->Texture2DArray.MipLevels;
            first_layer = desc->Texture2DArray.FirstArraySlice;
            layer_count = desc->Texture2DArray.ArraySize;
        }
        else
        {
            if (desc->Texture2D.PlaneSlice || desc->Texture2D.ResourceMinLODClamp != 0.0f) return E_NOTIMPL;
            if (resource && resource->desc.DepthOrArraySize != 1) return E_INVALIDARG;
            first_mip = desc->Texture2D.MostDetailedMip;
            mip_count = desc->Texture2D.MipLevels;
            layer_count = 1;
        }
        if (!resource) TRACE("Null SRV first mip %u, mip count %u, first layer %u, layer count %u.\n",
                first_mip, mip_count, first_layer, layer_count);
    }
    if (resource)
    {
        /* A typed null view has no storage subresources to bound. Its type
         * and zero-read behavior do not depend on mip or array extents. */
        if (!mip_count || !layer_count) return E_INVALIDARG;
        if (first_mip >= resource->desc.MipLevels || first_layer >= resource->desc.DepthOrArraySize) return E_INVALIDARG;
        if (mip_count == ~0u) mip_count = resource->desc.MipLevels - first_mip;
        if (layer_count == ~0u) layer_count = resource->desc.DepthOrArraySize - first_layer;
        if (mip_count > resource->desc.MipLevels - first_mip || layer_count > resource->desc.DepthOrArraySize - first_layer)
            return E_INVALIDARG;
        view_desc.Format = typeless_depth ? desc->Format : resource->desc.Format;
        view_desc.ViewDimension = cube ? D3D11_SRV_DIMENSION_TEXTURECUBE
                : array ? D3D11_SRV_DIMENSION_TEXTURE2DARRAY : D3D11_SRV_DIMENSION_TEXTURE2D;
        if (cube)
        {
            view_desc.TextureCube.MostDetailedMip = first_mip;
            view_desc.TextureCube.MipLevels = mip_count;
        }
        else if (array)
        {
            view_desc.Texture2DArray.MostDetailedMip = first_mip;
            view_desc.Texture2DArray.MipLevels = mip_count;
            view_desc.Texture2DArray.FirstArraySlice = first_layer;
            view_desc.Texture2DArray.ArraySize = layer_count;
        }
        else
        {
            view_desc.Texture2D.MostDetailedMip = first_mip;
            view_desc.Texture2D.MipLevels = mip_count;
        }
        ++d3d12_gl_perf.views_created;
        if (FAILED(hr = ID3D11Device_CreateShaderResourceView(device->d3d11_device,
                (ID3D11Resource *)resource->texture, &view_desc, &view))) return hr;
        if (mapped && FAILED(hr = ID3D11ShaderResourceView_SetPrivateData(view,
                &component_mapping_guid, sizeof(mapping), mapping)))
        {
            ID3D11ShaderResourceView_Release(view);
            return hr;
        }
    }
    value.object = (IUnknown *)view;
    hr = write_descriptor(device, handle, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, &value);
    if (view) ID3D11ShaderResourceView_Release(view);
    return hr;
}
HRESULT d3d12_gl_create_uav(struct d3d12_gl_device *device, ID3D12Resource *iface, ID3D12Resource *counter,
        const D3D12_UNORDERED_ACCESS_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE handle)
{
    struct gl_resource *resource = resource_from_iface(iface);
    struct gl_descriptor value = {GL_DESCRIPTOR_UAV};
    D3D11_UNORDERED_ACCESS_VIEW_DESC view_desc = {0};
    ID3D11UnorderedAccessView *view;
    UINT64 first, count;
    HRESULT hr;
    TRACE("resource %p, counter %p, desc %p, destination %#Ix.\n", iface, counter, desc, handle.ptr);
    if (!resource || resource->device != device || !resource->buffer || !resource->uav) return E_INVALIDARG;
    if (counter) return E_NOTIMPL;
    if (desc)
    {
        if (desc->Format != DXGI_FORMAT_R32_TYPELESS || desc->ViewDimension != D3D12_UAV_DIMENSION_BUFFER
                || desc->Buffer.Flags != D3D12_BUFFER_UAV_FLAG_RAW || desc->Buffer.StructureByteStride
                || desc->Buffer.CounterOffsetInBytes) return E_NOTIMPL;
        first = desc->Buffer.FirstElement;
        count = desc->Buffer.NumElements;
    }
    else { first = 0; count = resource->desc.Width / 4; }
    if (!count || first > resource->desc.Width / 4 || count > resource->desc.Width / 4 - first) return E_INVALIDARG;
    view_desc.Format = DXGI_FORMAT_R32_TYPELESS;
    view_desc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    view_desc.Buffer.FirstElement = resource->buffer_offset / 4 + first;
    view_desc.Buffer.NumElements = count;
    view_desc.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
    if (FAILED(hr = ID3D11Device_CreateUnorderedAccessView(device->d3d11_device,
            (ID3D11Resource *)resource->buffer, &view_desc, &view))) return hr;
    value.object = (IUnknown *)view;
    hr = write_descriptor(device, handle, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, &value);
    ID3D11UnorderedAccessView_Release(view);
    return hr;
}
HRESULT d3d12_gl_create_cbv(struct d3d12_gl_device *device, const D3D12_CONSTANT_BUFFER_VIEW_DESC *desc,
        D3D12_CPU_DESCRIPTOR_HANDLE handle)
{
    struct gl_descriptor value = {GL_DESCRIPTOR_CBV};
    TRACE("desc %p, destination %#Ix.\n", desc, handle.ptr);
    if (desc)
    {
        if (desc->BufferLocation % D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT
                || (!desc->BufferLocation && desc->SizeInBytes)
                || desc->SizeInBytes % D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT
                || desc->SizeInBytes > 65536 || desc->BufferLocation > ~(UINT64)0 - desc->SizeInBytes) return E_INVALIDARG;
        value.cbv = *desc;
    }
    return write_descriptor(device, handle, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, &value);
}
HRESULT d3d12_gl_create_sampler(struct d3d12_gl_device *device, const D3D12_SAMPLER_DESC *desc,
        D3D12_CPU_DESCRIPTOR_HANDLE handle)
{
    struct gl_descriptor value = {GL_DESCRIPTOR_SAMPLER};
    D3D11_SAMPLER_DESC sampler_desc;
    ID3D11SamplerState *sampler;
    HRESULT hr;
    TRACE("desc %p, destination %#Ix.\n", desc, handle.ptr);
    if (!desc) return E_INVALIDARG;
    if ((UINT)desc->Filter >= 0x100) return E_NOTIMPL; /* Minimum/maximum reduction filters. */
    sampler_desc.Filter = (D3D11_FILTER)desc->Filter;
    sampler_desc.AddressU = (D3D11_TEXTURE_ADDRESS_MODE)desc->AddressU;
    sampler_desc.AddressV = (D3D11_TEXTURE_ADDRESS_MODE)desc->AddressV;
    sampler_desc.AddressW = (D3D11_TEXTURE_ADDRESS_MODE)desc->AddressW;
    sampler_desc.MipLODBias = desc->MipLODBias;
    sampler_desc.MaxAnisotropy = desc->MaxAnisotropy;
    sampler_desc.ComparisonFunc = (D3D11_COMPARISON_FUNC)desc->ComparisonFunc;
    memcpy(sampler_desc.BorderColor, desc->BorderColor, sizeof(sampler_desc.BorderColor));
    sampler_desc.MinLOD = desc->MinLOD;
    sampler_desc.MaxLOD = desc->MaxLOD;
    if (FAILED(hr = ID3D11Device_CreateSamplerState(device->d3d11_device, &sampler_desc, &sampler))) return hr;
    value.object = (IUnknown *)sampler;
    hr = write_descriptor(device, handle, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, &value);
    ID3D11SamplerState_Release(sampler);
    return hr;
}

HRESULT d3d12_gl_copy_descriptors(struct d3d12_gl_device *device, UINT dst_count,
        const D3D12_CPU_DESCRIPTOR_HANDLE *dst_starts, const UINT *dst_sizes, UINT src_count,
        const D3D12_CPU_DESCRIPTOR_HANDLE *src_starts, const UINT *src_sizes, D3D12_DESCRIPTOR_HEAP_TYPE type)
{
    struct gl_descriptor *snapshots, **destinations, *entry;
    struct d3d12_gl_heap *owner;
    UINT64 dst_total = 0, src_total = 0, bytes, other_bytes;
    ++d3d12_gl_perf.descriptor_copies;
    SIZE_T index, j;
    UINT i, k, count, other_count;
    HRESULT hr = S_OK;
    if (!d3d12_gl_descriptor_size(type)) return E_NOTIMPL;
    if ((dst_count && !dst_starts) || (src_count && !src_starts)) return E_INVALIDARG;
    for (i = 0; i < dst_count; ++i)
    {
        count = dst_sizes ? dst_sizes[i] : 1;
        if (dst_total > ~(UINT64)0 - count) return E_INVALIDARG;
        dst_total += count;
    }
    for (i = 0; i < src_count; ++i)
    {
        count = src_sizes ? src_sizes[i] : 1;
        if (src_total > ~(UINT64)0 - count) return E_INVALIDARG;
        src_total += count;
    }
    if (dst_total != src_total) return E_INVALIDARG;
    if (!dst_total) return S_OK;
    if (dst_total > ~(SIZE_T)0 / sizeof(*snapshots) || dst_total > ~(SIZE_T)0 / sizeof(*destinations))
        return E_OUTOFMEMORY;
    if (!(snapshots = calloc((SIZE_T)dst_total, sizeof(*snapshots)))) return E_OUTOFMEMORY;
    if (!(destinations = malloc((SIZE_T)dst_total * sizeof(*destinations))))
    { free(snapshots); return E_OUTOFMEMORY; }
    EnterCriticalSection(&device->mutex);
    index = 0;
    for (i = 0; i < dst_count; ++i)
    {
        count = dst_sizes ? dst_sizes[i] : 1;
        if (!count) continue;
        if (!(entry = find_descriptor(device, dst_starts[i], type, count, NULL))) { hr = E_INVALIDARG; goto done; }
        for (j = 0; j < count; ++j) destinations[index++] = &entry[j];
        bytes = (UINT64)count * sizeof(*entry);
        for (k = 0; k < i; ++k)
        {
            other_count = dst_sizes ? dst_sizes[k] : 1;
            other_bytes = (UINT64)other_count * sizeof(*entry);
            if (other_count && (UINT64)dst_starts[i].ptr < (UINT64)dst_starts[k].ptr + other_bytes
                    && (UINT64)dst_starts[k].ptr < (UINT64)dst_starts[i].ptr + bytes)
            { hr = E_INVALIDARG; goto done; }
        }
    }
    index = 0;
    for (i = 0; i < src_count; ++i)
    {
        count = src_sizes ? src_sizes[i] : 1;
        if (!count) continue;
        if (!(entry = find_descriptor(device, src_starts[i], type, count, &owner))
                || (owner->desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)) { hr = E_INVALIDARG; goto done; }
        bytes = (UINT64)count * sizeof(*entry);
        for (k = 0; k < dst_count; ++k)
        {
            other_count = dst_sizes ? dst_sizes[k] : 1;
            other_bytes = (UINT64)other_count * sizeof(*entry);
            if (other_count && (UINT64)src_starts[i].ptr < (UINT64)dst_starts[k].ptr + other_bytes
                    && (UINT64)dst_starts[k].ptr < (UINT64)src_starts[i].ptr + bytes)
            { hr = E_INVALIDARG; goto done; }
        }
        for (j = 0; j < count; ++j)
        {
            if (entry[j].kind == GL_DESCRIPTOR_EMPTY) { hr = E_INVALIDARG; goto done; }
            snapshots[index] = entry[j];
            if (snapshots[index].object) IUnknown_AddRef(snapshots[index].object);
            ++index;
        }
    }
    for (index = 0; index < dst_total; ++index)
    {
        descriptor_cleanup(destinations[index]);
        *destinations[index] = snapshots[index];
        snapshots[index].object = NULL; /* Ownership transferred. */
    }
 done:
    for (index = 0; index < dst_total; ++index) descriptor_cleanup(&snapshots[index]);
    LeaveCriticalSection(&device->mutex);
    free(destinations);
    free(snapshots);
    return hr;
}


HRESULT d3d12_gl_uav_acquire(struct d3d12_gl_device *device, D3D12_GPU_VIRTUAL_ADDRESS address,
        ID3D11UnorderedAccessView **out)
{
    struct gl_resource *resource;
    D3D11_BUFFER_DESC buffer_desc;
    D3D11_UNORDERED_ACCESS_VIEW_DESC view_desc = {0};
    HRESULT hr = E_INVALIDARG;
    *out = NULL;
    EnterCriticalSection(&device->mutex);
    for (resource = device->buffers; resource; resource = resource->next)
    {
        if (resource->gpu_address != address || !resource->uav) continue;
        /* A root UAV carries an address, not the bounds of a particular
         * resource wrapper. Aliases with this same address may have different
         * widths. Resolve to the shared storage suffix, independent of which
         * wrapper happens to be first in the address registry. */
        ID3D11Buffer_GetDesc(resource->buffer, &buffer_desc);
        view_desc.Format = DXGI_FORMAT_R32_TYPELESS;
        view_desc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        view_desc.Buffer.FirstElement = resource->buffer_offset / 4;
        view_desc.Buffer.NumElements = (buffer_desc.ByteWidth - resource->buffer_offset) / 4;
        view_desc.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
        hr = ID3D11Device_CreateUnorderedAccessView(device->d3d11_device,
                (ID3D11Resource *)resource->buffer, &view_desc, out);
        break;
    }
    LeaveCriticalSection(&device->mutex);
    return hr;
}

HRESULT d3d12_gl_validate_copy_buffer(struct d3d12_gl_device *device, ID3D12Resource *dst, UINT64 dst_offset,
        ID3D12Resource *src, UINT64 src_offset, UINT64 size)
{
    struct gl_resource *d = resource_from_iface(dst), *s = resource_from_iface(src);
    UINT64 dstart, sstart;
    if (!d || !s || d->device != device || s->device != device) return E_INVALIDARG;
    if (!((d->buffer && (s->upload || s->buffer)) || (d->readback && s->buffer))) return E_NOTIMPL;
    if (dst_offset > d->desc.Width || size > d->desc.Width - dst_offset
            || src_offset > s->desc.Width || size > s->desc.Width - src_offset) return E_INVALIDARG;
    if (d->buffer && d->buffer == s->buffer && size)
    {
        dstart = d->buffer_offset + dst_offset;
        sstart = s->buffer_offset + src_offset;
        if (dstart < sstart + size && sstart < dstart + size) return E_INVALIDARG;
    }
    return S_OK;
}

static HRESULT execute_buffer_copy(struct d3d12_gl_device *device, ID3D12Resource *dst, UINT64 dst_offset,
        ID3D12Resource *src, UINT64 src_offset, UINT64 size)
{
    struct gl_resource *d, *s;
    D3D11_BUFFER_DESC desc = {0};
    D3D11_BOX box = {0};
    D3D11_MAPPED_SUBRESOURCE mapped;
    ID3D11UnorderedAccessView *null_uav = NULL;
    ID3D11Buffer *staging;
    HRESULT hr;
    if (FAILED(hr = d3d12_gl_validate_copy_buffer(device, dst, dst_offset, src, src_offset, size)) || !size) return hr;
    d = resource_from_iface(dst);
    s = resource_from_iface(src);
    box.bottom = box.back = 1;
    ID3D11DeviceContext_CSSetUnorderedAccessViews(device->d3d11_context, 0, 1, &null_uav, NULL);
    if (s->upload)
    {
        box.left = d->buffer_offset + dst_offset;
        box.right = box.left + size;
        ID3D11DeviceContext_UpdateSubresource(device->d3d11_context, (ID3D11Resource *)d->buffer,
                0, &box, s->upload + (SIZE_T)src_offset, 0, 0);
        return ID3D11Device_GetDeviceRemovedReason(device->d3d11_device);
    }
    box.left = s->buffer_offset + src_offset;
    box.right = box.left + size;
    if (d->buffer)
    {
        if (d->buffer == s->buffer)
        {
            /* WineD3D rejects a copy within the same resource/subresource,
             * even when ranges do not overlap. Preserve shared-heap storage
             * with a temporary GPU allocation instead of dropping the copy. */
            desc.ByteWidth = size;
            desc.Usage = D3D11_USAGE_DEFAULT;
            if (FAILED(hr = ID3D11Device_CreateBuffer(device->d3d11_device, &desc, NULL, &staging))) return hr;
            ID3D11DeviceContext_CopySubresourceRegion(device->d3d11_context, (ID3D11Resource *)staging,
                    0, 0, 0, 0, (ID3D11Resource *)s->buffer, 0, &box);
            box.left = 0;
            box.right = size;
            ID3D11DeviceContext_CopySubresourceRegion(device->d3d11_context, (ID3D11Resource *)d->buffer,
                    0, d->buffer_offset + dst_offset, 0, 0, (ID3D11Resource *)staging, 0, &box);
            ID3D11Buffer_Release(staging);
            return ID3D11Device_GetDeviceRemovedReason(device->d3d11_device);
        }
        ID3D11DeviceContext_CopySubresourceRegion(device->d3d11_context, (ID3D11Resource *)d->buffer,
                0, d->buffer_offset + dst_offset, 0, 0, (ID3D11Resource *)s->buffer, 0, &box);
        return ID3D11Device_GetDeviceRemovedReason(device->d3d11_device);
    }
    desc.ByteWidth = size;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(hr = ID3D11Device_CreateBuffer(device->d3d11_device, &desc, NULL, &staging))) return hr;
    ID3D11DeviceContext_CopySubresourceRegion(device->d3d11_context, (ID3D11Resource *)staging,
            0, 0, 0, 0, (ID3D11Resource *)s->buffer, 0, &box);
    hr = ID3D11DeviceContext_Map(device->d3d11_context, (ID3D11Resource *)staging, 0, D3D11_MAP_READ, 0, &mapped);
    if (SUCCEEDED(hr))
    {
        memcpy(d->readback + (SIZE_T)dst_offset, mapped.pData, (SIZE_T)size);
        ID3D11DeviceContext_Unmap(device->d3d11_context, (ID3D11Resource *)staging, 0);
    }
    ID3D11Buffer_Release(staging);
    return hr;
}

HRESULT d3d12_gl_copy_buffer(struct d3d12_gl_device *device, ID3D12Resource *dst, UINT64 dst_offset,
        ID3D12Resource *src, UINT64 src_offset, UINT64 size)
{
    struct gl_resource *d, *s;
    BYTE *snapshot = NULL;
    HRESULT hr;
    if (FAILED(hr = d3d12_gl_validate_copy_buffer(device, dst, dst_offset, src, src_offset, size)) || !size) return hr;
    d = resource_from_iface(dst);
    s = resource_from_iface(src);
    ++d3d12_gl_perf.buffer_copies;
    d3d12_gl_perf.buffer_copy_bytes += size;
    EnterCriticalSection(&device->mutex);
    if (d->storage && s->storage)
        snapshot = buffer_cache_snapshot(s->storage, s->buffer_offset + src_offset, size);
    buffer_cache_invalidate(d->storage, d->buffer_offset + dst_offset, size);
    hr = execute_buffer_copy(device, dst, dst_offset, src, src_offset, size);
    if (SUCCEEDED(hr))
    {
        if (s->upload) buffer_cache_store(d->storage, d->buffer_offset + dst_offset, size, s->upload + (SIZE_T)src_offset);
        else if (snapshot) buffer_cache_store(d->storage, d->buffer_offset + dst_offset, size, snapshot);
    }
    free(snapshot);
    LeaveCriticalSection(&device->mutex);
    return hr;
}

HRESULT d3d12_gl_copy_resource(struct d3d12_gl_device *device, ID3D12Resource *dst, ID3D12Resource *src, BOOL execute)
{
    struct gl_resource *d = resource_from_iface(dst), *s = resource_from_iface(src);
    if (!d || !s || d->device != device || s->device != device || d == s) return E_INVALIDARG;
    if (d->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && s->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
    {
        if (d->desc.Width != s->desc.Width) return E_INVALIDARG;
        return execute ? d3d12_gl_copy_buffer(device, dst, 0, src, 0, s->desc.Width)
                : d3d12_gl_validate_copy_buffer(device, dst, 0, src, 0, s->desc.Width);
    }
    if (!d->texture || !s->texture)
    {
        WARN("Whole-resource copy between dimensions %u and %u is not implemented.\n",
                s->desc.Dimension, d->desc.Dimension);
        return E_NOTIMPL;
    }
    if (d->desc.Width != s->desc.Width || d->desc.Height != s->desc.Height
            || d->desc.DepthOrArraySize != s->desc.DepthOrArraySize || d->desc.MipLevels != s->desc.MipLevels
            || d->desc.SampleDesc.Count != s->desc.SampleDesc.Count) return E_INVALIDARG;
    if (d->compressed || s->compressed)
    {
        WARN("Whole-resource copy of retained compressed textures is not implemented.\n");
        return E_NOTIMPL;
    }
    if (!execute) return S_OK;
    ++d3d12_gl_perf.resource_copies;
    ID3D11DeviceContext_CopyResource(device->d3d11_context, (ID3D11Resource *)d->texture, (ID3D11Resource *)s->texture);
    return ID3D11Device_GetDeviceRemovedReason(device->d3d11_device);
}

HRESULT d3d12_gl_uav_barrier(struct d3d12_gl_device *device, ID3D12Resource *iface, BOOL execute)
{
    struct gl_resource *resource;
    if (!iface) return S_OK;
    if (!(resource = resource_from_iface(iface)) || resource->device != device) return E_INVALIDARG;
    if (!resource->uav) return E_NOTIMPL;
    /* Ordered D3D11 dispatches use the existing GL/CL hazard handling. */
    return S_OK;
}

static const ID3D12HeapVtbl memory_heap_vtbl;
static struct gl_memory_heap *memory_heap_from_iface(ID3D12Heap *iface)
{
    if (!iface || iface->lpVtbl != &memory_heap_vtbl) return NULL;
    return CONTAINING_RECORD(iface, struct gl_memory_heap, ID3D12Heap_iface);
}
static HRESULT STDMETHODCALLTYPE memory_heap_QueryInterface(ID3D12Heap *iface, REFIID iid, void **out)
{
    if (!out) return E_POINTER;
    *out = NULL;
    if (!IsEqualGUID(iid, &IID_IUnknown) && !IsEqualGUID(iid, &IID_ID3D12Object)
            && !IsEqualGUID(iid, &IID_ID3D12DeviceChild) && !IsEqualGUID(iid, &IID_ID3D12Pageable)
            && !IsEqualGUID(iid, &IID_ID3D12Heap)) return E_NOINTERFACE;
    *out = iface;
    ID3D12Heap_AddRef(iface);
    return S_OK;
}
static ULONG STDMETHODCALLTYPE memory_heap_AddRef(ID3D12Heap *iface)
{ return InterlockedIncrement(&memory_heap_from_iface(iface)->refcount); }
static ULONG STDMETHODCALLTYPE memory_heap_Release(ID3D12Heap *iface)
{
    struct gl_memory_heap *heap = memory_heap_from_iface(iface);
    struct gl_texture_slot *slot, *next;
    ULONG ref = InterlockedDecrement(&heap->refcount);
    if (!ref)
    {
        for (slot = heap->textures; slot; slot = next)
        {
            next = slot->next;
            compressed_texture_destroy(slot->compressed);
            ID3D11Texture2D_Release(slot->texture);
            free(slot);
        }
        buffer_storage_destroy(heap->storage);
        free(heap->data);
        if (heap->buffer) ID3D11Buffer_Release(heap->buffer);
        ID3D12Device2_Release(&heap->device->ID3D12Device_iface);
        free(heap);
    }
    return ref;
}
static HRESULT STDMETHODCALLTYPE memory_heap_GetPrivateData(ID3D12Heap *iface, REFGUID guid, UINT *size, void *data)
{ return E_NOTIMPL; }
static HRESULT STDMETHODCALLTYPE memory_heap_SetPrivateData(ID3D12Heap *iface, REFGUID guid, UINT size, const void *data)
{ return E_NOTIMPL; }
static HRESULT STDMETHODCALLTYPE memory_heap_SetPrivateDataInterface(ID3D12Heap *iface, REFGUID guid, const IUnknown *data)
{ return E_NOTIMPL; }
static HRESULT STDMETHODCALLTYPE memory_heap_SetName(ID3D12Heap *iface, const WCHAR *name)
{
    TRACE("Object names are not implemented.\n");
    return E_NOTIMPL;
}
static HRESULT STDMETHODCALLTYPE memory_heap_GetDevice(ID3D12Heap *iface, REFIID iid, void **out)
{ return ID3D12Device2_QueryInterface(&memory_heap_from_iface(iface)->device->ID3D12Device_iface, iid, out); }
static D3D12_HEAP_DESC * STDMETHODCALLTYPE memory_heap_GetDesc(ID3D12Heap *iface, D3D12_HEAP_DESC *out)
{ *out = memory_heap_from_iface(iface)->desc; return out; }
static const ID3D12HeapVtbl memory_heap_vtbl =
{
    memory_heap_QueryInterface, memory_heap_AddRef, memory_heap_Release,
    memory_heap_GetPrivateData, memory_heap_SetPrivateData, memory_heap_SetPrivateDataInterface,
    memory_heap_SetName, memory_heap_GetDevice, memory_heap_GetDesc,
};

HRESULT d3d12_gl_memory_heap_create(struct d3d12_gl_device *device, const D3D12_HEAP_DESC *desc,
        REFIID iid, void **out)
{
    struct gl_memory_heap *heap;
    D3D11_BUFFER_DESC buffer_desc = {0};
    void *object;
    HRESULT hr = S_OK;
    UINT64 allocation_size;
    BOOL texture_heap;
    if (out) *out = NULL;
    if (!desc || !desc->SizeInBytes
            || (desc->Alignment && desc->Alignment != D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT)) return E_INVALIDARG;
    texture_heap = desc->Flags == D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES
            || desc->Flags == D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES;
    if ((desc->Properties.Type != D3D12_HEAP_TYPE_UPLOAD && desc->Properties.Type != D3D12_HEAP_TYPE_READBACK
            && desc->Properties.Type != D3D12_HEAP_TYPE_DEFAULT)
            || desc->Properties.CPUPageProperty != D3D12_CPU_PAGE_PROPERTY_UNKNOWN
            || desc->Properties.MemoryPoolPreference != D3D12_MEMORY_POOL_UNKNOWN
            || desc->Properties.CreationNodeMask > 1 || desc->Properties.VisibleNodeMask > 1
            || (!texture_heap && desc->Flags != D3D12_HEAP_FLAG_NONE && desc->Flags != D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS))
        return E_NOTIMPL;
    if (desc->SizeInBytes > ~(UINT64)0 - (D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT - 1)) return E_OUTOFMEMORY;
    allocation_size = (desc->SizeInBytes + D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT - 1)
            & ~(UINT64)(D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT - 1);
    if ((UINT64)(SIZE_T)allocation_size != allocation_size
            || (!texture_heap && desc->Properties.Type == D3D12_HEAP_TYPE_DEFAULT && allocation_size > 0xffffffffu)) return E_OUTOFMEMORY;
    if (!(heap = calloc(1, sizeof(*heap)))) return E_OUTOFMEMORY;
    if (texture_heap && desc->Properties.Type == D3D12_HEAP_TYPE_DEFAULT)
    {
        /* Texture backing is allocated lazily per nonoverlapping heap slot. */
    }
    else if (desc->Properties.Type == D3D12_HEAP_TYPE_DEFAULT)
    {
        buffer_desc.ByteWidth = allocation_size;
        buffer_desc.Usage = D3D11_USAGE_DEFAULT;
        buffer_desc.BindFlags = D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER
                | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        buffer_desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
        hr = ID3D11Device_CreateBuffer(device->d3d11_device, &buffer_desc, NULL, &heap->buffer);
        if (FAILED(hr)) { free(heap); return hr; }
        heap->storage = buffer_storage_create(device, desc->SizeInBytes);
    }
    else if (!(heap->data = calloc(1, (SIZE_T)allocation_size))) { free(heap); return E_OUTOFMEMORY; }
    heap->ID3D12Heap_iface.lpVtbl = &memory_heap_vtbl;
    heap->refcount = 1;
    heap->device = device;
    heap->desc = *desc;
    heap->desc.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    ID3D12Device2_AddRef(&device->ID3D12Device_iface);
    /* Virtual addresses are opaque device-local tokens. Reserve the entire heap
     * once, so overlapping placed buffers expose the same address range. */
    EnterCriticalSection(&device->mutex);
    if (!device->next_gpu_address) device->next_gpu_address = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    if (device->next_gpu_address > ~(UINT64)0 - allocation_size) hr = E_OUTOFMEMORY;
    else
    {
        heap->gpu_address = device->next_gpu_address;
        device->next_gpu_address += allocation_size;
    }
    LeaveCriticalSection(&device->mutex);
    if (SUCCEEDED(hr))
    {
        hr = ID3D12Heap_QueryInterface(&heap->ID3D12Heap_iface, iid, &object);
        if (SUCCEEDED(hr))
        {
            if (out) *out = object;
            else { IUnknown_Release((IUnknown *)object); hr = S_FALSE; }
        }
    }
    ID3D12Heap_Release(&heap->ID3D12Heap_iface);
    return hr;
}

static BOOL supported_placed_buffer_desc(const D3D12_RESOURCE_DESC *desc)
{
    return desc && desc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && desc->Width
            && desc->Height == 1 && desc->DepthOrArraySize == 1 && desc->MipLevels == 1
            && desc->Format == DXGI_FORMAT_UNKNOWN && desc->SampleDesc.Count == 1 && !desc->SampleDesc.Quality
            && desc->Layout == D3D12_TEXTURE_LAYOUT_ROW_MAJOR
            && !(desc->Flags & ~D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
            && (!desc->Alignment || desc->Alignment == D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT);
}

void d3d12_gl_allocation_info(UINT visible_mask, UINT count, const D3D12_RESOURCE_DESC *descs,
        D3D12_RESOURCE_ALLOCATION_INFO *info)
{
    UINT64 total = 0, size;
    UINT i;
    info->Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    info->SizeInBytes = ~(UINT64)0;
    if (visible_mask > 1 || !count || !descs) return;
    for (i = 0; i < count; ++i)
    {
        if (supported_placed_buffer_desc(&descs[i])) size = descs[i].Width;
        else if (supported_texture_desc(&descs[i]))
        {
            if (!texture_allocation_size(&descs[i], &size)) return;
        }
        else return;
        if (size > ~(UINT64)0 - (D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT - 1)) return;
        size = (size + D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT - 1)
                & ~(UINT64)(D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT - 1);
        if (total > ~(UINT64)0 - size) return;
        total += size;
    }
    info->SizeInBytes = total;
}

static HRESULT create_placed_texture(struct d3d12_gl_device *device, struct gl_memory_heap *heap, UINT64 offset,
        const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE *clear,
        REFIID iid, void **out)
{
    struct gl_texture_slot *slot, **previous;
    struct gl_resource *resource;
    D3D12_RESOURCE_ALLOCATION_INFO allocation;
    D3D11_TEXTURE2D_DESC texture_desc = {0};
    BOOL attachment = !!(desc->Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL));
    HRESULT hr = S_OK;
    void *object;
    if (heap->desc.Properties.Type != D3D12_HEAP_TYPE_DEFAULT || !supported_texture_desc(desc)) return E_NOTIMPL;
    if ((attachment && heap->desc.Flags != D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES)
            || (!attachment && heap->desc.Flags != D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES)) return E_INVALIDARG;
    if (!valid_texture_state(desc, state)) return E_NOTIMPL;
    if (!valid_texture_clear(desc, clear)) return E_INVALIDARG;
    d3d12_gl_allocation_info(0, 1, desc, &allocation);
    if (allocation.SizeInBytes == ~(UINT64)0 || offset % allocation.Alignment || offset > heap->desc.SizeInBytes
            || allocation.SizeInBytes > heap->desc.SizeInBytes - offset) return E_INVALIDARG;
    if (!(resource = calloc(1, sizeof(*resource)))) return E_OUTOFMEMORY;
    EnterCriticalSection(&device->mutex);
    /* A slot keeps its texture while the same description is placed at the
     * same offset again. A different description reuses the heap range: slots
     * no resource refers to are released, and slots still in use alias it. */
    for (previous = &heap->textures; (slot = *previous);)
    {
        if (offset >= slot->offset + slot->size || slot->offset >= offset + allocation.SizeInBytes)
        { previous = &slot->next; continue; }
        /* Compare normalized description fields, never API structure padding. */
        if (offset == slot->offset && allocation.SizeInBytes == slot->size && desc->Width == slot->desc.Width
                && desc->Height == slot->desc.Height && desc->Flags == slot->desc.Flags && desc->Format == slot->desc.Format
                && desc->DepthOrArraySize == slot->desc.DepthOrArraySize && texture_mip_count(desc) == slot->desc.MipLevels)
            break;
        if (slot->users) { previous = &slot->next; continue; }
        *previous = slot->next;
        compressed_texture_destroy(slot->compressed);
        ID3D11Texture2D_Release(slot->texture);
        free(slot);
    }
    if (SUCCEEDED(hr) && !slot)
    {
        if (!(slot = calloc(1, sizeof(*slot)))) hr = E_OUTOFMEMORY;
        else
        {
            texture_desc.Width = desc->Width;
            texture_desc.Height = desc->Height;
            texture_desc.MipLevels = texture_mip_count(desc);
            texture_desc.ArraySize = desc->DepthOrArraySize;
            texture_desc.MiscFlags = cube_capable_desc(desc) ? D3D11_RESOURCE_MISC_TEXTURECUBE : 0;
            texture_desc.Format = desc->Format;
            texture_desc.SampleDesc.Count = 1;
            texture_desc.Usage = D3D11_USAGE_DEFAULT;
            texture_desc.BindFlags = texture_bind_flags(desc);
            hr = ID3D11Device_CreateTexture2D(device->d3d11_device, &texture_desc, NULL, &slot->texture);
            ++d3d12_gl_perf.textures_created;
            d3d12_gl_perf.texture_bytes_created += allocation.SizeInBytes;
            if (SUCCEEDED(hr) && retained_block_format(desc->Format)
                    && !(slot->compressed = compressed_texture_create(texture_desc.MipLevels * texture_desc.ArraySize)))
            {
                ID3D11Texture2D_Release(slot->texture);
                slot->texture = NULL;
                hr = E_OUTOFMEMORY;
            }
            if (FAILED(hr)) { free(slot); slot = NULL; }
            else
            {
                slot->offset = offset;
                slot->size = allocation.SizeInBytes;
                slot->desc = *desc;
                slot->desc.MipLevels = texture_mip_count(desc);
                slot->desc.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
                slot->next = heap->textures;
                heap->textures = slot;
            }
        }
    }
    if (SUCCEEDED(hr))
    {
        resource->texture_slot = slot;
        ++slot->users;
        resource->texture = slot->texture;
        resource->compressed = slot->compressed;
        ID3D11Texture2D_AddRef(resource->texture);
    }
    LeaveCriticalSection(&device->mutex);
    if (FAILED(hr)) { free(resource); return hr; }
    resource->ID3D12Resource_iface.lpVtbl = &resource_vtbl;
    resource->refcount = 1;
    resource->device = device;
    resource->desc = *desc;
    resource->desc.MipLevels = texture_mip_count(desc);
    resource->properties = heap->desc.Properties;
    resource->flags = heap->desc.Flags;
    resource->heap = heap;
    ID3D12Device2_AddRef(&device->ID3D12Device_iface);
    ID3D12Heap_AddRef(&heap->ID3D12Heap_iface);
    hr = ID3D12Resource_QueryInterface(&resource->ID3D12Resource_iface, iid, &object);
    if (SUCCEEDED(hr))
    {
        if (out) *out = object;
        else { IUnknown_Release((IUnknown *)object); hr = S_FALSE; }
    }
    ID3D12Resource_Release(&resource->ID3D12Resource_iface);
    return hr;
}

HRESULT d3d12_gl_placed_resource_create(struct d3d12_gl_device *device, ID3D12Heap *iface, UINT64 offset,
        const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE *clear,
        REFIID iid, void **out)
{
    struct gl_memory_heap *heap = memory_heap_from_iface(iface);
    struct gl_resource *resource;
    D3D12_RESOURCE_ALLOCATION_INFO allocation;
    D3D11_UNORDERED_ACCESS_VIEW_DESC uav_desc = {0};
    HRESULT hr = S_OK;
    void *object;
    if (out) *out = NULL;
    if (!heap || heap->device != device || !desc) return E_INVALIDARG;
    if (desc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D)
        return create_placed_texture(device, heap, offset, desc, state, clear, iid, out);
    if (heap->desc.Flags == D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES
            || heap->desc.Flags == D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES) return E_INVALIDARG;
    if (!supported_placed_buffer_desc(desc) || clear) return E_NOTIMPL;
    if (heap->buffer)
    {
        if (!valid_buffer_state(desc, state)) return E_NOTIMPL;
        if ((state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS && !(desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
                || ((desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) && desc->Width % 4)) return E_INVALIDARG;
    }
    else if (desc->Flags || (heap->desc.Properties.Type == D3D12_HEAP_TYPE_UPLOAD && state != D3D12_RESOURCE_STATE_GENERIC_READ)
            || (heap->desc.Properties.Type == D3D12_HEAP_TYPE_READBACK && state != D3D12_RESOURCE_STATE_COPY_DEST))
        return E_INVALIDARG;
    d3d12_gl_allocation_info(0, 1, desc, &allocation);
    if (allocation.SizeInBytes == ~(UINT64)0 || offset % allocation.Alignment || offset > heap->desc.SizeInBytes
            || allocation.SizeInBytes > heap->desc.SizeInBytes - offset) return E_INVALIDARG;
    if (!(resource = calloc(1, sizeof(*resource)))) return E_OUTOFMEMORY;
    resource->ID3D12Resource_iface.lpVtbl = &resource_vtbl;
    resource->refcount = 1;
    resource->device = device;
    resource->desc = *desc;
    resource->properties = heap->desc.Properties;
    resource->flags = heap->desc.Flags;
    resource->heap = heap;
    resource->gpu_address = heap->gpu_address + offset;
    resource->storage = heap->storage;
    if (heap->desc.Properties.Type == D3D12_HEAP_TYPE_UPLOAD) resource->upload = heap->data + (SIZE_T)offset;
    else if (heap->desc.Properties.Type == D3D12_HEAP_TYPE_READBACK) resource->readback = heap->data + (SIZE_T)offset;
    else
    {
        resource->buffer = heap->buffer;
        resource->buffer_offset = offset;
        ID3D11Buffer_AddRef(resource->buffer);
        if (desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
        {
            uav_desc.Format = DXGI_FORMAT_R32_TYPELESS;
            uav_desc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
            uav_desc.Buffer.FirstElement = offset / 4;
            uav_desc.Buffer.NumElements = desc->Width / 4;
            uav_desc.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
            hr = ID3D11Device_CreateUnorderedAccessView(device->d3d11_device,
                    (ID3D11Resource *)resource->buffer, &uav_desc, &resource->uav);
        }
    }
    ID3D12Device2_AddRef(&device->ID3D12Device_iface);
    ID3D12Heap_AddRef(iface);
    if (SUCCEEDED(hr))
    {
        register_buffer(resource);
        hr = ID3D12Resource_QueryInterface(&resource->ID3D12Resource_iface, iid, &object);
    }
    if (SUCCEEDED(hr))
    {
        if (out) *out = object;
        else { IUnknown_Release((IUnknown *)object); hr = S_FALSE; }
    }
    ID3D12Resource_Release(&resource->ID3D12Resource_iface);
    return hr;
}

HRESULT d3d12_gl_aliasing_barrier(struct d3d12_gl_device *device, ID3D12Resource *before_iface,
        ID3D12Resource *after_iface, BOOL execute)
{
    struct gl_resource *before = resource_from_iface(before_iface), *after = resource_from_iface(after_iface);
    ID3D11UnorderedAccessView *null_uav = NULL;
    if ((before_iface && (!before || before->device != device))
            || (after_iface && (!after || after->device != device))) return E_INVALIDARG;
    if ((before && (!before->heap || (!before->buffer && !before->texture_slot)))
            || (after && (!after->heap || (!after->buffer && !after->texture_slot)))) return E_NOTIMPL;
    /* Buffer aliases share one actual buffer and textures placed again with the
     * same description share one texture slot, so their contents carry over.
     * Other aliases start with undefined contents, as the API specifies.
     * Unbinding UAVs removes a previous writable binding. */
    if (execute)
        ID3D11DeviceContext_CSSetUnorderedAccessViews(device->d3d11_context, 0, 1, &null_uav, NULL);
    return S_OK;
}

HRESULT d3d12_gl_texture_acquire(struct d3d12_gl_device *device, ID3D12Resource *iface, ID3D11Texture2D **out)
{
    struct gl_resource *resource = resource_from_iface(iface);
    *out = NULL;
    if (!resource || resource->device != device || !resource->texture) return E_INVALIDARG;
    ID3D11Texture2D_AddRef(resource->texture);
    *out = resource->texture;
    return S_OK;
}

HRESULT d3d12_gl_create_dsv(struct d3d12_gl_device *device, ID3D12Resource *iface,
        const D3D12_DEPTH_STENCIL_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE handle)
{
    struct gl_resource *resource = resource_from_iface(iface);
    struct gl_descriptor value = {GL_DESCRIPTOR_DSV};
    D3D11_DEPTH_STENCIL_VIEW_DESC view_desc = {0};
    ID3D11DepthStencilView *view;
    HRESULT hr;
    TRACE("resource %p, desc %p, destination %#Ix.\n", iface, desc, handle.ptr);
    if (desc) TRACE("DSV format %u, dimension %u, flags %#x, mip %u.\n",
            desc->Format, desc->ViewDimension, desc->Flags, desc->Texture2D.MipSlice);
    if (!iface)
    {
        if (!desc || !depth_format(desc->Format) || desc->ViewDimension != D3D12_DSV_DIMENSION_TEXTURE2D
                || desc->Texture2D.MipSlice || (desc->Flags & ~(D3D12_DSV_FLAG_READ_ONLY_DEPTH | D3D12_DSV_FLAG_READ_ONLY_STENCIL)))
            return E_INVALIDARG;
        return write_descriptor(device, handle, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, &value);
    }
    if (!resource || resource->device != device || !resource->texture
            || !depth_view_format(resource->desc.Format) || !(resource->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))
        return E_INVALIDARG;
    if (typeless_depth_format(resource->desc.Format)
            && (!desc || desc->Format != typeless_depth_format(resource->desc.Format))) return E_INVALIDARG;
    if (desc && ((desc->Format != DXGI_FORMAT_UNKNOWN && desc->Format != depth_view_format(resource->desc.Format))
            || desc->ViewDimension != D3D12_DSV_DIMENSION_TEXTURE2D || desc->Texture2D.MipSlice || desc->Flags)) return E_NOTIMPL;
    view_desc.Format = depth_view_format(resource->desc.Format);
    view_desc.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
    if (FAILED(hr = ID3D11Device_CreateDepthStencilView(device->d3d11_device,
            (ID3D11Resource *)resource->texture, &view_desc, &view))) return hr;
    value.object = (IUnknown *)view;
    hr = write_descriptor(device, handle, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, &value);
    ID3D11DepthStencilView_Release(view);
    return hr;
}

HRESULT d3d12_gl_dsv_acquire(struct d3d12_gl_device *device, D3D12_CPU_DESCRIPTOR_HANDLE handle,
        ID3D11DepthStencilView **out)
{
    struct gl_descriptor *entry;
    HRESULT hr = E_INVALIDARG;
    *out = NULL;
    EnterCriticalSection(&device->mutex);
    if ((entry = find_descriptor(device, handle, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, NULL))
            && entry->kind == GL_DESCRIPTOR_DSV)
    {
        if (entry->object) IUnknown_AddRef(entry->object);
        *out = (ID3D11DepthStencilView *)entry->object;
        hr = S_OK;
    }
    LeaveCriticalSection(&device->mutex);
    return hr;
}

HRESULT d3d12_gl_buffer_reference_acquire_aligned(struct d3d12_gl_device *device, D3D12_GPU_VIRTUAL_ADDRESS address,
        UINT alignment, struct d3d12_gl_buffer_reference *out)
{
    struct gl_resource *resource;
    UINT64 base, size, offset;
    HRESULT hr = E_INVALIDARG;
    memset(out, 0, sizeof(*out));
    if (!address || !alignment || address % alignment) return E_INVALIDARG;
    EnterCriticalSection(&device->mutex);
    for (resource = device->buffers; resource; resource = resource->next)
    {
        if (resource->properties.Type == D3D12_HEAP_TYPE_READBACK) continue;
        if (resource->heap)
        {
            base = resource->heap->gpu_address;
            size = resource->heap->desc.SizeInBytes;
        }
        else
        {
            base = resource->gpu_address;
            size = resource->desc.Width;
        }
        if (address < base || address - base >= size) continue;
        offset = address - base;
        if (resource->heap)
        {
            out->owner = (IUnknown *)&resource->heap->ID3D12Heap_iface;
            out->buffer = resource->heap->buffer;
            if (resource->upload) out->cpu_data = resource->heap->data + (SIZE_T)offset;
        }
        else
        {
            out->owner = (IUnknown *)&resource->ID3D12Resource_iface;
            out->buffer = resource->buffer;
            if (resource->upload) out->cpu_data = resource->upload + (SIZE_T)offset;
        }
        if (!out->cpu_data && !out->buffer)
        {
            memset(out, 0, sizeof(*out));
            continue;
        }
        out->offset = offset;
        out->size = size - offset;
        out->storage = resource->storage;
        IUnknown_AddRef(out->owner);
        hr = S_OK;
        break;
    }
    LeaveCriticalSection(&device->mutex);
    return hr;
}

void d3d12_gl_buffer_reference_release(struct d3d12_gl_buffer_reference *reference)
{
    if (reference->owner) IUnknown_Release(reference->owner);
    memset(reference, 0, sizeof(*reference));
}

HRESULT d3d12_gl_buffer_reference_acquire(struct d3d12_gl_device *device, D3D12_GPU_VIRTUAL_ADDRESS address,
        struct d3d12_gl_buffer_reference *out)
{
    return d3d12_gl_buffer_reference_acquire_aligned(device, address, D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT, out);
}

/* Identifies the contents behind a GPU buffer reference: equal ids and serials
 * mean equal bytes. CPU-visible memory changes without notice and has none. */
BOOL d3d12_gl_buffer_reference_identity(struct d3d12_gl_device *device,
        const struct d3d12_gl_buffer_reference *reference, UINT64 *id, UINT64 *serial)
{
    BOOL ret = FALSE;
    if (!reference || !reference->owner || reference->cpu_data || !reference->storage) return FALSE;
    EnterCriticalSection(&device->mutex);
    *id = reference->storage->id;
    *serial = reference->storage->serial;
    ret = TRUE;
    LeaveCriticalSection(&device->mutex);
    return ret;
}

/* Whether "size" bytes at "offset" from the reference's address are as they
 * were when the backing's serial was "since". The writes since then must still
 * be in the backing's record and none may touch the range. Returns the current
 * serial when they are unchanged. */
BOOL d3d12_gl_buffer_reference_unchanged(struct d3d12_gl_device *device,
        const struct d3d12_gl_buffer_reference *reference, UINT64 since, UINT64 offset, UINT64 size, UINT64 *serial)
{
    struct gl_buffer_storage *storage;
    UINT64 begin, write;
    BOOL ret = TRUE;
    if (!reference || !reference->owner || reference->cpu_data || !(storage = reference->storage)) return FALSE;
    begin = reference->offset + offset;
    EnterCriticalSection(&device->mutex);
    if (since > storage->serial || storage->serial - since >= ARRAY_SIZE(storage->writes)) ret = FALSE;
    for (write = since + 1; ret && write <= storage->serial; ++write)
    {
        UINT64 write_offset = storage->writes[write % ARRAY_SIZE(storage->writes)].offset;
        UINT64 write_size = storage->writes[write % ARRAY_SIZE(storage->writes)].size;
        if (begin < write_offset + write_size && write_offset < begin + size) ret = FALSE;
    }
    if (ret) *serial = storage->serial;
    LeaveCriticalSection(&device->mutex);
    return ret;
}

HRESULT d3d12_gl_buffer_materialize(struct d3d12_gl_device *device, const struct d3d12_gl_buffer_reference *reference,
        UINT size, UINT bind_flags, ID3D11Buffer **out, UINT *offset)
{
    D3D11_BUFFER_DESC desc = {0};
    D3D11_SUBRESOURCE_DATA data = {0};
    *out = NULL;
    *offset = 0;
    if (!reference || !reference->owner || !size || size > reference->size) return E_INVALIDARG;
    if (bind_flags != D3D11_BIND_VERTEX_BUFFER && bind_flags != D3D11_BIND_INDEX_BUFFER) return E_NOTIMPL;
    if (reference->cpu_data)
    {
        /* Called only while executing a draw, after application writes made
         * following command-list recording. The new object snapshots exactly
         * the view's bytes; recording retains only the backing allocation. */
        desc.ByteWidth = size;
        desc.Usage = D3D11_USAGE_IMMUTABLE;
        desc.BindFlags = bind_flags;
        data.pSysMem = reference->cpu_data;
        return ID3D11Device_CreateBuffer(device->d3d11_device, &desc, &data, out);
    }
    if (!reference->buffer) return E_INVALIDARG;
    ID3D11Buffer_GetDesc(reference->buffer, &desc);
    if (reference->offset > desc.ByteWidth || size > desc.ByteWidth - reference->offset) return E_INVALIDARG;
    if (!(desc.BindFlags & bind_flags)) return E_NOTIMPL;
    ID3D11Buffer_AddRef(reference->buffer);
    *out = reference->buffer;
    *offset = reference->offset;
    return S_OK;
}

HRESULT d3d12_gl_buffer_reference_read(struct d3d12_gl_device *device,
        const struct d3d12_gl_buffer_reference *reference, UINT64 offset, UINT64 size, void *out)
{
    D3D11_BUFFER_DESC desc = {0}, source_desc;
    D3D11_MAPPED_SUBRESOURCE mapped;
    D3D11_BOX box = {0};
    ID3D11UnorderedAccessView *null_uav = NULL;
    ID3D11Buffer *staging;
    LONGLONG staging_start;
    HRESULT hr;
    if (!reference || !reference->owner || offset > reference->size || size > reference->size - offset
            || (UINT64)(SIZE_T)size != size || (size && !out)) return E_INVALIDARG;
    if (!size) return S_OK;
    ++d3d12_gl_perf.buffer_reads;
    d3d12_gl_perf.buffer_read_bytes += size;
    if (reference->cpu_data)
    {
        memcpy(out, reference->cpu_data + (SIZE_T)offset, (SIZE_T)size);
        return S_OK;
    }
    if (!reference->buffer) return E_INVALIDARG;
    ID3D11Buffer_GetDesc(reference->buffer, &source_desc);
    if (reference->offset > source_desc.ByteWidth || offset > source_desc.ByteWidth - reference->offset
            || size > source_desc.ByteWidth - reference->offset - offset) return E_INVALIDARG;
    desc.ByteWidth = size;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    box.left = reference->offset + offset;
    box.right = box.left + size;
    box.bottom = box.back = 1;
    EnterCriticalSection(&device->mutex);
    buffer_cache_init(device);
    if (buffer_cache_read(reference->storage, reference->offset + offset, size, out))
    {
        ++device->buffer_cache_hits;
        ++d3d12_gl_perf.buffer_cache_hits;
        TRACE("Buffer cache hit: offset %#I64x, size %#I64x, hits %I64u, staging reads %I64u, resident %Iu.\n",
                reference->offset + offset, size, device->buffer_cache_hits, device->buffer_cache_reads, device->buffer_cache_bytes);
        LeaveCriticalSection(&device->mutex);
        return S_OK;
    }
    ++device->buffer_cache_reads;
    ++d3d12_gl_perf.staging_reads;
    d3d12_gl_perf.staging_bytes += size;
    staging_start = d3d12_gl_perf_ticks();
    TRACE("Buffer cache staging read: offset %#I64x, size %#I64x, hits %I64u, staging reads %I64u, resident %Iu.\n",
            reference->offset + offset, size, device->buffer_cache_hits, device->buffer_cache_reads, device->buffer_cache_bytes);
    hr = ID3D11Device_CreateBuffer(device->d3d11_device, &desc, NULL, &staging);
    if (SUCCEEDED(hr))
    {
        /* The existing D3D11 copy/map path resolves pending OpenCL writes and
         * shared-buffer ownership. Do not bypass its mirrors or read stale
         * host storage. Callers read a contiguous range once per source draw. */
        ID3D11DeviceContext_CSSetUnorderedAccessViews(device->d3d11_context, 0, 1, &null_uav, NULL);
        ID3D11DeviceContext_CopySubresourceRegion(device->d3d11_context, (ID3D11Resource *)staging,
                0, 0, 0, 0, (ID3D11Resource *)reference->buffer, 0, &box);
        hr = ID3D11DeviceContext_Map(device->d3d11_context, (ID3D11Resource *)staging, 0, D3D11_MAP_READ, 0, &mapped);
        if (SUCCEEDED(hr))
        {
            memcpy(out, mapped.pData, (SIZE_T)size);
            buffer_cache_store(reference->storage, reference->offset + offset, size, out);
            ID3D11DeviceContext_Unmap(device->d3d11_context, (ID3D11Resource *)staging, 0);
        }
        ID3D11Buffer_Release(staging);
    }
    staging_start = d3d12_gl_perf_ticks() - staging_start;
    d3d12_gl_perf.staging_ticks += staging_start;
    d3d12_gl_perf.staging_max = max(d3d12_gl_perf.staging_max, staging_start);
    LeaveCriticalSection(&device->mutex);
    return hr;
}

HRESULT d3d12_gl_buffer_read(struct d3d12_gl_device *device, const struct d3d12_gl_buffer_reference *reference,
        UINT64 offset, UINT64 size, void *out)
{
    return d3d12_gl_buffer_reference_read(device, reference, offset, size, out);
}

HRESULT d3d12_gl_uav_acquire_with_reference(struct d3d12_gl_device *device, D3D12_GPU_VIRTUAL_ADDRESS address,
        ID3D11UnorderedAccessView **out, struct d3d12_gl_buffer_reference *reference)
{
    HRESULT hr;
    *out = NULL;
    memset(reference, 0, sizeof(*reference));
    EnterCriticalSection(&device->mutex);
    hr = d3d12_gl_uav_acquire(device, address, out);
    if (SUCCEEDED(hr)) hr = d3d12_gl_buffer_reference_acquire_aligned(device, address, 4, reference);
    if (FAILED(hr) && *out)
    {
        ID3D11UnorderedAccessView_Release(*out);
        *out = NULL;
    }
    LeaveCriticalSection(&device->mutex);
    return hr;
}

void d3d12_gl_buffer_reference_invalidate(struct d3d12_gl_device *device,
        const struct d3d12_gl_buffer_reference *reference, UINT64 offset, UINT64 size)
{
    if (!reference || !reference->storage || reference->storage->device != device) return;
    EnterCriticalSection(&device->mutex);
    /* Required before every GPU writer: current compute dispatches use this
     * hook. Future UAV clears, pixel UAVs and stream-output APIs must also
     * invalidate their written backing ranges. Binding alone writes nothing. */
    if (offset > reference->size || size > reference->size - offset
            || reference->offset > reference->storage->size
            || offset > reference->storage->size - reference->offset)
        buffer_cache_invalidate(reference->storage, 0, reference->storage->size);
    else
        buffer_cache_invalidate(reference->storage, reference->offset + offset, size);
    LeaveCriticalSection(&device->mutex);
}
