/* Experimental D3D12 resources, heaps, descriptors and buffer caching.
 * Licensed under the GNU LGPL version 2.1 or (at your option) any later version.
 */
#include <stdlib.h>
#include <string.h>
#include "gl_private.h"
#include "vkd3d_shader.h"
#include "wine/wined3d.h"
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
    d3d12_gl_device_lock(device);
    buffer_cache_init(device);
    if (device->buffer_cache_budget && (storage = calloc(1, sizeof(*storage))))
    {
        storage->device = device;
        storage->size = size;
        storage->id = ++device->next_storage_id;
    }
    d3d12_gl_device_unlock(device);
    return storage;
}

static void buffer_storage_destroy(struct gl_buffer_storage *storage)
{
    struct d3d12_gl_device *device;
    if (!storage) return;
    device = storage->device;
    d3d12_gl_device_lock(device);
    while (storage->entries) buffer_cache_remove(storage->entries);
    free(storage);
    d3d12_gl_device_unlock(device);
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

/* DXGI formats a resource can have. "typeless" is the format's typeless
 * family: formats of one family are copy and view compatible. */
enum gl_format_flags
{
    FORMAT_TYPELESS = 0x01,     /* the family's own typeless format */
    FORMAT_DEPTH = 0x02,        /* a depth-stencil view format */
    FORMAT_STENCIL = 0x04,
    FORMAT_INTEGER = 0x08,
    FORMAT_PLANAR = 0x10,       /* depth and stencil are two Direct3D 12 planes */
    FORMAT_DEPTH_FAMILY = 0x20, /* a family that holds a depth format */
};

struct gl_format
{
    DXGI_FORMAT format, typeless;
    enum wined3d_format_id wined3d_format;
    BYTE block_width, block_height, bytes, flags;
};

#define GL_FORMAT(f, t, w, h, b, fl) {DXGI_FORMAT_##f, DXGI_FORMAT_##t, WINED3DFMT_##f, w, h, b, fl}
static const struct gl_format gl_formats[] =
{
    GL_FORMAT(R32G32B32A32_TYPELESS, R32G32B32A32_TYPELESS, 1, 1, 16, FORMAT_TYPELESS),
    GL_FORMAT(R32G32B32A32_FLOAT, R32G32B32A32_TYPELESS, 1, 1, 16, 0),
    GL_FORMAT(R32G32B32A32_UINT, R32G32B32A32_TYPELESS, 1, 1, 16, FORMAT_INTEGER),
    GL_FORMAT(R32G32B32A32_SINT, R32G32B32A32_TYPELESS, 1, 1, 16, FORMAT_INTEGER),
    GL_FORMAT(R32G32B32_TYPELESS, R32G32B32_TYPELESS, 1, 1, 12, FORMAT_TYPELESS),
    GL_FORMAT(R32G32B32_FLOAT, R32G32B32_TYPELESS, 1, 1, 12, 0),
    GL_FORMAT(R32G32B32_UINT, R32G32B32_TYPELESS, 1, 1, 12, FORMAT_INTEGER),
    GL_FORMAT(R32G32B32_SINT, R32G32B32_TYPELESS, 1, 1, 12, FORMAT_INTEGER),
    GL_FORMAT(R16G16B16A16_TYPELESS, R16G16B16A16_TYPELESS, 1, 1, 8, FORMAT_TYPELESS),
    GL_FORMAT(R16G16B16A16_FLOAT, R16G16B16A16_TYPELESS, 1, 1, 8, 0),
    GL_FORMAT(R16G16B16A16_UNORM, R16G16B16A16_TYPELESS, 1, 1, 8, 0),
    GL_FORMAT(R16G16B16A16_UINT, R16G16B16A16_TYPELESS, 1, 1, 8, FORMAT_INTEGER),
    GL_FORMAT(R16G16B16A16_SNORM, R16G16B16A16_TYPELESS, 1, 1, 8, 0),
    GL_FORMAT(R16G16B16A16_SINT, R16G16B16A16_TYPELESS, 1, 1, 8, FORMAT_INTEGER),
    GL_FORMAT(R32G32_TYPELESS, R32G32_TYPELESS, 1, 1, 8, FORMAT_TYPELESS),
    GL_FORMAT(R32G32_FLOAT, R32G32_TYPELESS, 1, 1, 8, 0),
    GL_FORMAT(R32G32_UINT, R32G32_TYPELESS, 1, 1, 8, FORMAT_INTEGER),
    GL_FORMAT(R32G32_SINT, R32G32_TYPELESS, 1, 1, 8, FORMAT_INTEGER),
    GL_FORMAT(R32G8X24_TYPELESS, R32G8X24_TYPELESS, 1, 1, 8, FORMAT_TYPELESS | FORMAT_PLANAR | FORMAT_DEPTH_FAMILY),
    GL_FORMAT(D32_FLOAT_S8X24_UINT, R32G8X24_TYPELESS, 1, 1, 8,
            FORMAT_DEPTH | FORMAT_STENCIL | FORMAT_PLANAR | FORMAT_DEPTH_FAMILY),
    GL_FORMAT(R32_FLOAT_X8X24_TYPELESS, R32G8X24_TYPELESS, 1, 1, 8, FORMAT_PLANAR | FORMAT_DEPTH_FAMILY),
    GL_FORMAT(X32_TYPELESS_G8X24_UINT, R32G8X24_TYPELESS, 1, 1, 8,
            FORMAT_INTEGER | FORMAT_PLANAR | FORMAT_DEPTH_FAMILY),
    GL_FORMAT(R10G10B10A2_TYPELESS, R10G10B10A2_TYPELESS, 1, 1, 4, FORMAT_TYPELESS),
    GL_FORMAT(R10G10B10A2_UNORM, R10G10B10A2_TYPELESS, 1, 1, 4, 0),
    GL_FORMAT(R10G10B10A2_UINT, R10G10B10A2_TYPELESS, 1, 1, 4, FORMAT_INTEGER),
    GL_FORMAT(R11G11B10_FLOAT, R11G11B10_FLOAT, 1, 1, 4, 0),
    GL_FORMAT(R8G8B8A8_TYPELESS, R8G8B8A8_TYPELESS, 1, 1, 4, FORMAT_TYPELESS),
    GL_FORMAT(R8G8B8A8_UNORM, R8G8B8A8_TYPELESS, 1, 1, 4, 0),
    GL_FORMAT(R8G8B8A8_UNORM_SRGB, R8G8B8A8_TYPELESS, 1, 1, 4, 0),
    GL_FORMAT(R8G8B8A8_UINT, R8G8B8A8_TYPELESS, 1, 1, 4, FORMAT_INTEGER),
    GL_FORMAT(R8G8B8A8_SNORM, R8G8B8A8_TYPELESS, 1, 1, 4, 0),
    GL_FORMAT(R8G8B8A8_SINT, R8G8B8A8_TYPELESS, 1, 1, 4, FORMAT_INTEGER),
    GL_FORMAT(R16G16_TYPELESS, R16G16_TYPELESS, 1, 1, 4, FORMAT_TYPELESS),
    GL_FORMAT(R16G16_FLOAT, R16G16_TYPELESS, 1, 1, 4, 0),
    GL_FORMAT(R16G16_UNORM, R16G16_TYPELESS, 1, 1, 4, 0),
    GL_FORMAT(R16G16_UINT, R16G16_TYPELESS, 1, 1, 4, FORMAT_INTEGER),
    GL_FORMAT(R16G16_SNORM, R16G16_TYPELESS, 1, 1, 4, 0),
    GL_FORMAT(R16G16_SINT, R16G16_TYPELESS, 1, 1, 4, FORMAT_INTEGER),
    GL_FORMAT(R32_TYPELESS, R32_TYPELESS, 1, 1, 4, FORMAT_TYPELESS | FORMAT_DEPTH_FAMILY),
    GL_FORMAT(D32_FLOAT, R32_TYPELESS, 1, 1, 4, FORMAT_DEPTH | FORMAT_DEPTH_FAMILY),
    GL_FORMAT(R32_FLOAT, R32_TYPELESS, 1, 1, 4, FORMAT_DEPTH_FAMILY),
    GL_FORMAT(R32_UINT, R32_TYPELESS, 1, 1, 4, FORMAT_INTEGER | FORMAT_DEPTH_FAMILY),
    GL_FORMAT(R32_SINT, R32_TYPELESS, 1, 1, 4, FORMAT_INTEGER | FORMAT_DEPTH_FAMILY),
    GL_FORMAT(R24G8_TYPELESS, R24G8_TYPELESS, 1, 1, 4, FORMAT_TYPELESS | FORMAT_PLANAR | FORMAT_DEPTH_FAMILY),
    GL_FORMAT(D24_UNORM_S8_UINT, R24G8_TYPELESS, 1, 1, 4,
            FORMAT_DEPTH | FORMAT_STENCIL | FORMAT_PLANAR | FORMAT_DEPTH_FAMILY),
    GL_FORMAT(R24_UNORM_X8_TYPELESS, R24G8_TYPELESS, 1, 1, 4, FORMAT_PLANAR | FORMAT_DEPTH_FAMILY),
    GL_FORMAT(X24_TYPELESS_G8_UINT, R24G8_TYPELESS, 1, 1, 4, FORMAT_INTEGER | FORMAT_PLANAR | FORMAT_DEPTH_FAMILY),
    GL_FORMAT(R8G8_TYPELESS, R8G8_TYPELESS, 1, 1, 2, FORMAT_TYPELESS),
    GL_FORMAT(R8G8_UNORM, R8G8_TYPELESS, 1, 1, 2, 0),
    GL_FORMAT(R8G8_UINT, R8G8_TYPELESS, 1, 1, 2, FORMAT_INTEGER),
    GL_FORMAT(R8G8_SNORM, R8G8_TYPELESS, 1, 1, 2, 0),
    GL_FORMAT(R8G8_SINT, R8G8_TYPELESS, 1, 1, 2, FORMAT_INTEGER),
    GL_FORMAT(R16_TYPELESS, R16_TYPELESS, 1, 1, 2, FORMAT_TYPELESS | FORMAT_DEPTH_FAMILY),
    GL_FORMAT(R16_FLOAT, R16_TYPELESS, 1, 1, 2, FORMAT_DEPTH_FAMILY),
    GL_FORMAT(D16_UNORM, R16_TYPELESS, 1, 1, 2, FORMAT_DEPTH | FORMAT_DEPTH_FAMILY),
    GL_FORMAT(R16_UNORM, R16_TYPELESS, 1, 1, 2, FORMAT_DEPTH_FAMILY),
    GL_FORMAT(R16_UINT, R16_TYPELESS, 1, 1, 2, FORMAT_INTEGER | FORMAT_DEPTH_FAMILY),
    GL_FORMAT(R16_SNORM, R16_TYPELESS, 1, 1, 2, FORMAT_DEPTH_FAMILY),
    GL_FORMAT(R16_SINT, R16_TYPELESS, 1, 1, 2, FORMAT_INTEGER | FORMAT_DEPTH_FAMILY),
    GL_FORMAT(R8_TYPELESS, R8_TYPELESS, 1, 1, 1, FORMAT_TYPELESS),
    GL_FORMAT(R8_UNORM, R8_TYPELESS, 1, 1, 1, 0),
    GL_FORMAT(R8_UINT, R8_TYPELESS, 1, 1, 1, FORMAT_INTEGER),
    GL_FORMAT(R8_SNORM, R8_TYPELESS, 1, 1, 1, 0),
    GL_FORMAT(R8_SINT, R8_TYPELESS, 1, 1, 1, FORMAT_INTEGER),
    GL_FORMAT(A8_UNORM, A8_UNORM, 1, 1, 1, 0),
    GL_FORMAT(R9G9B9E5_SHAREDEXP, R9G9B9E5_SHAREDEXP, 1, 1, 4, 0),
    GL_FORMAT(R8G8_B8G8_UNORM, R8G8_B8G8_UNORM, 2, 1, 4, 0),
    GL_FORMAT(G8R8_G8B8_UNORM, G8R8_G8B8_UNORM, 2, 1, 4, 0),
    GL_FORMAT(BC1_TYPELESS, BC1_TYPELESS, 4, 4, 8, FORMAT_TYPELESS),
    GL_FORMAT(BC1_UNORM, BC1_TYPELESS, 4, 4, 8, 0),
    GL_FORMAT(BC1_UNORM_SRGB, BC1_TYPELESS, 4, 4, 8, 0),
    GL_FORMAT(BC2_TYPELESS, BC2_TYPELESS, 4, 4, 16, FORMAT_TYPELESS),
    GL_FORMAT(BC2_UNORM, BC2_TYPELESS, 4, 4, 16, 0),
    GL_FORMAT(BC2_UNORM_SRGB, BC2_TYPELESS, 4, 4, 16, 0),
    GL_FORMAT(BC3_TYPELESS, BC3_TYPELESS, 4, 4, 16, FORMAT_TYPELESS),
    GL_FORMAT(BC3_UNORM, BC3_TYPELESS, 4, 4, 16, 0),
    GL_FORMAT(BC3_UNORM_SRGB, BC3_TYPELESS, 4, 4, 16, 0),
    GL_FORMAT(BC4_TYPELESS, BC4_TYPELESS, 4, 4, 8, FORMAT_TYPELESS),
    GL_FORMAT(BC4_UNORM, BC4_TYPELESS, 4, 4, 8, 0),
    GL_FORMAT(BC4_SNORM, BC4_TYPELESS, 4, 4, 8, 0),
    GL_FORMAT(BC5_TYPELESS, BC5_TYPELESS, 4, 4, 16, FORMAT_TYPELESS),
    GL_FORMAT(BC5_UNORM, BC5_TYPELESS, 4, 4, 16, 0),
    GL_FORMAT(BC5_SNORM, BC5_TYPELESS, 4, 4, 16, 0),
    GL_FORMAT(B5G6R5_UNORM, B5G6R5_UNORM, 1, 1, 2, 0),
    GL_FORMAT(B5G5R5A1_UNORM, B5G5R5A1_UNORM, 1, 1, 2, 0),
    GL_FORMAT(B8G8R8A8_UNORM, B8G8R8A8_TYPELESS, 1, 1, 4, 0),
    GL_FORMAT(B8G8R8X8_UNORM, B8G8R8X8_TYPELESS, 1, 1, 4, 0),
    GL_FORMAT(R10G10B10_XR_BIAS_A2_UNORM, R10G10B10A2_TYPELESS, 1, 1, 4, 0),
    GL_FORMAT(B8G8R8A8_TYPELESS, B8G8R8A8_TYPELESS, 1, 1, 4, FORMAT_TYPELESS),
    GL_FORMAT(B8G8R8A8_UNORM_SRGB, B8G8R8A8_TYPELESS, 1, 1, 4, 0),
    GL_FORMAT(B8G8R8X8_TYPELESS, B8G8R8X8_TYPELESS, 1, 1, 4, FORMAT_TYPELESS),
    GL_FORMAT(B8G8R8X8_UNORM_SRGB, B8G8R8X8_TYPELESS, 1, 1, 4, 0),
    GL_FORMAT(BC6H_TYPELESS, BC6H_TYPELESS, 4, 4, 16, FORMAT_TYPELESS),
    GL_FORMAT(BC6H_UF16, BC6H_TYPELESS, 4, 4, 16, 0),
    GL_FORMAT(BC6H_SF16, BC6H_TYPELESS, 4, 4, 16, 0),
    GL_FORMAT(BC7_TYPELESS, BC7_TYPELESS, 4, 4, 16, FORMAT_TYPELESS),
    GL_FORMAT(BC7_UNORM, BC7_TYPELESS, 4, 4, 16, 0),
    GL_FORMAT(BC7_UNORM_SRGB, BC7_TYPELESS, 4, 4, 16, 0),
    GL_FORMAT(B4G4R4A4_UNORM, B4G4R4A4_UNORM, 1, 1, 2, 0),
};
#undef GL_FORMAT

static const struct gl_format *get_format(DXGI_FORMAT format)
{
    unsigned int i;
    if (format == DXGI_FORMAT_UNKNOWN) return NULL;
    for (i = 0; i < ARRAY_SIZE(gl_formats); ++i)
        if (gl_formats[i].format == format) return &gl_formats[i];
    return NULL;
}

/* The enum wined3d_format_id of a format. */
UINT d3d12_gl_wined3d_format(DXGI_FORMAT format)
{
    const struct gl_format *info = get_format(format);
    return info ? info->wined3d_format : WINED3DFMT_UNKNOWN;
}

static BOOL format_compressed(const struct gl_format *format)
{
    return format->block_width > 1 && format->block_height > 1;
}

static UINT format_plane_count(DXGI_FORMAT format)
{
    const struct gl_format *info = get_format(format);
    return info && (info->flags & FORMAT_PLANAR) ? 2 : 1;
}

/* Formats of one family, or block-compressed and uncompressed formats whose
 * blocks and texels have the same size. */
static BOOL formats_copy_compatible(DXGI_FORMAT a, DXGI_FORMAT b)
{
    const struct gl_format *fa = get_format(a), *fb = get_format(b);
    if (a == b) return TRUE;
    if (!fa || !fb) return FALSE;
    if (fa->typeless == fb->typeless) return TRUE;
    if (format_compressed(fa) != format_compressed(fb) && fa->bytes == fb->bytes
            && !(fa->flags & (FORMAT_DEPTH_FAMILY | FORMAT_PLANAR)) && !(fb->flags & (FORMAT_DEPTH_FAMILY | FORMAT_PLANAR)))
        return TRUE;
    return FALSE;
}

static BOOL depth_format(DXGI_FORMAT format)
{
    const struct gl_format *info = get_format(format);
    return info && (info->flags & FORMAT_DEPTH);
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

static DXGI_FORMAT depth_view_format(DXGI_FORMAT format)
{
    if (typeless_depth_format(format)) return typeless_depth_format(format);
    return depth_format(format) ? format : DXGI_FORMAT_UNKNOWN;
}

/* Whether a texture is stored as a depth-stencil texture. */
static BOOL resource_depth_storage(const D3D12_RESOURCE_DESC *desc)
{
    return depth_format(desc->Format) || (typeless_depth_format(desc->Format)
            && (desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL));
}

struct texture_block_geometry
{
    UINT width, height, bytes;
};

static BOOL texture_block_geometry(DXGI_FORMAT format, struct texture_block_geometry *block)
{
    const struct gl_format *info = get_format(format);
    block->width = block->height = 1;
    block->bytes = 0;
    if (!info) return FALSE;
    block->width = info->block_width;
    block->height = info->block_height;
    block->bytes = info->bytes;
    return TRUE;
}

/* Formats WineD3D samples through a decoded GL representation; their encoded
 * blocks are retained on the CPU for readback and copies. */
static BOOL retained_block_format(DXGI_FORMAT format)
{
    const struct gl_format *info = get_format(format);
    return info && (info->typeless == DXGI_FORMAT_BC7_TYPELESS || info->typeless == DXGI_FORMAT_BC6H_TYPELESS);
}

static BOOL sampled_format(DXGI_FORMAT format)
{
    const struct gl_format *info = get_format(format);
    return info && !(info->flags & FORMAT_DEPTH);
}

/* What the frontend can do with a texture format: FALSE when it cannot hold
 * one at all. */
BOOL d3d12_gl_texture_format_info(DXGI_FORMAT format, BOOL *depth, BOOL *compressed, BOOL *integer)
{
    const struct gl_format *info = get_format(format);
    if (!info) return FALSE;
    *depth = !!depth_view_format(format);
    *compressed = format_compressed(info);
    *integer = !!(info->flags & FORMAT_INTEGER);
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

static UINT desc_depth(const D3D12_RESOURCE_DESC *desc)
{
    return desc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? desc->DepthOrArraySize : 1;
}

static UINT desc_layers(const D3D12_RESOURCE_DESC *desc)
{
    return desc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : desc->DepthOrArraySize;
}

static UINT full_texture_mip_count(const D3D12_RESOURCE_DESC *desc)
{
    UINT64 dimension = max(desc->Width, desc->Height);
    UINT count = 0;
    dimension = max(dimension, desc_depth(desc));
    while (dimension) { ++count; dimension >>= 1; }
    return count;
}

static UINT texture_mip_count(const D3D12_RESOURCE_DESC *desc)
{
    return desc->MipLevels ? desc->MipLevels : full_texture_mip_count(desc);
}

/* Direct3D 12 accepts more levels than a full chain; the levels past it are
 * 1x1 and share the Direct3D 11 texture's last level. */
static UINT d3d11_mip_count(const D3D12_RESOURCE_DESC *desc)
{
    return min(texture_mip_count(desc), full_texture_mip_count(desc));
}

static UINT mip_extent(UINT64 size, UINT mip)
{
    return max(1, (UINT)(size >> mip));
}

/* Subresources of one plane; planar depth-stencil formats have two planes. */
static UINT plane_subresource_count(const D3D12_RESOURCE_DESC *desc)
{
    if (desc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) return 1;
    return texture_mip_count(desc) * desc_layers(desc);
}

static UINT subresource_count(const D3D12_RESOURCE_DESC *desc)
{
    if (desc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) return 1;
    return plane_subresource_count(desc) * format_plane_count(desc->Format);
}

/* Whether the device draws a texture of the description's format with its sample count and quality. */
static BOOL texture_samples_supported(struct d3d12_gl_device *device, const D3D12_RESOURCE_DESC *desc)
{
    UINT levels = 0;

    if (desc->SampleDesc.Count == 1) return TRUE;
    return SUCCEEDED(ID3D11Device_CheckMultisampleQualityLevels(device->d3d11_device, desc->Format,
            desc->SampleDesc.Count, &levels)) && desc->SampleDesc.Quality < levels;
}

/* Direct3D 11 textures are created as cube maps or not. Square sampled arrays
 * of whole cubes are created as cube maps, which cube views read directly; a
 * cube view of another array is a texture of its own in WineD3D, a copy of the
 * array's layers (view_copy_gl.c). */
static BOOL cube_capable_desc(const D3D12_RESOURCE_DESC *desc)
{
    return desc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && sampled_format(desc->Format)
            && desc->DepthOrArraySize && !(desc->DepthOrArraySize % 6) && desc->Width == desc->Height
            && !desc->Flags && desc->SampleDesc.Count == 1;
}

/* BC6H and BC7 are sampled through WineD3D's decoded GL representation. Keep
 * the original encoded blocks as authoritative CPU data: sampling cannot
 * change them, and only uploads and copies write them. This is backing-owned
 * storage, not an evictable cache or one copy per alias. */
struct gl_compressed_subresource
{
    BYTE *data;
    SIZE_T row_bytes;
    UINT rows, depth;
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

/* CPU-visible memory. "data" is authoritative; "buffer" is a Direct3D 11 copy
 * for GPU access, created when a view, copy or draw needs one. Direct3D 12
 * applications finish their CPU writes before they execute the command lists
 * that read them, so the bytes a command reads through the copy are uploaded
 * when it executes (cpu_memory_prepare()), once each per execution:
 * "ranges" are the byte ranges uploaded since the device's upload serial was
 * "serial", sorted and disjoint. Memories with a copy are on the device's list
 * and "id" names them for the device's lifetime.
 *
 * Much of what is read is the same as at the last execution: programs submit
 * several times a frame and keep meshes that don't change in upload heaps. So
 * "shadow" keeps what was uploaded, and "blocks" which bytes of each block of
 * it the GPU copy holds; bytes that are equal to them are not uploaded again
 * (cpu_memory_upload()). Uploads that a block's record covers come from the
 * shadow, so that it is what the GPU copy holds also while the program writes
 * next to the bytes. Whatever else writes the GPU copy drops the record
 * (cpu_memory_shadow_drop()). */
struct gl_upload_range
{
    UINT64 begin, end;
};

#define GL_UPLOAD_BLOCK_SIZE 4096u
/* A block that was different this many times in a row is uploaded without a record for the next
 * GL_UPLOAD_BLOCK_SKIPS times: it holds data that are new each time. */
#define GL_UPLOAD_BLOCK_MISSES 3
#define GL_UPLOAD_BLOCK_SKIPS 100
/* Unchanged bytes between two changed ranges that cost less to upload than a second command. */
#define GL_UPLOAD_MERGE_SIZE 16384u

struct gl_upload_block
{
    /* Bytes [begin, end) of the block are in the shadow and in the GPU copy; none when end is 0. */
    UINT16 begin, end;
    BYTE misses, skips;
};
struct gl_cpu_memory
{
    struct gl_cpu_memory *next;
    BYTE *data;
    UINT64 size;
    SIZE_T allocation;
    BOOL virtual_allocated, mapped_view;
    ID3D11Buffer *buffer;
    UINT bind_flags;
    BOOL listed;
    UINT64 id, serial;
    struct gl_upload_range *ranges;
    SIZE_T range_count, range_capacity;
    BYTE *shadow;
    struct gl_upload_block *blocks;
    BOOL no_shadow;
};

static HRESULT cpu_memory_init(struct gl_cpu_memory *memory, UINT64 size, BOOL unordered_access)
{
    SYSTEM_INFO info;
    UINT64 allocation;
    memset(memory, 0, sizeof(*memory));
    GetSystemInfo(&info);
    if (!size || size > ~(UINT64)0 - info.dwPageSize) return E_OUTOFMEMORY;
    allocation = (size + info.dwPageSize - 1) & ~(UINT64)(info.dwPageSize - 1);
    if ((UINT64)(SIZE_T)allocation != allocation) return E_OUTOFMEMORY;
    if (!(memory->data = VirtualAlloc(NULL, (SIZE_T)allocation, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)))
        return E_OUTOFMEMORY;
    memory->size = size;
    memory->allocation = (SIZE_T)allocation;
    memory->virtual_allocated = TRUE;
    memory->bind_flags = D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER | D3D11_BIND_SHADER_RESOURCE
            | D3D11_BIND_STREAM_OUTPUT | (unordered_access ? D3D11_BIND_UNORDERED_ACCESS : 0);
    return S_OK;
}

/* Caller holds the device mutex. */
static void cpu_memory_cleanup(struct d3d12_gl_device *device, struct gl_cpu_memory *memory)
{
    struct gl_cpu_memory **cursor;
    if (memory->listed)
    {
        for (cursor = &device->cpu_memories; *cursor; cursor = &(*cursor)->next)
            if (*cursor == memory) { *cursor = memory->next; break; }
    }
    if (memory->buffer)
    {
        d3d12_gl_view_cache_purge(device, (ID3D11Resource *)memory->buffer);
        ID3D11Buffer_Release(memory->buffer);
    }
    if (memory->mapped_view) UnmapViewOfFile(memory->data);
    else if (memory->virtual_allocated) VirtualFree(memory->data, 0, MEM_RELEASE);
    free(memory->ranges);
    free(memory->blocks);
    if (memory->shadow) VirtualFree(memory->shadow, 0, MEM_RELEASE);
    memset(memory, 0, sizeof(*memory));
}

/* The Direct3D 11 copy of CPU-visible memory, created with the memory's
 * current contents. Caller holds the device mutex. */
static ID3D11Buffer *cpu_memory_buffer(struct d3d12_gl_device *device, struct gl_cpu_memory *memory)
{
    D3D11_BUFFER_DESC desc = {0};
    D3D11_SUBRESOURCE_DATA data = {0};
    UINT64 width;
    if (memory->buffer) return memory->buffer;
    width = (memory->size + 255) & ~(UINT64)255;
    if (width > 0xffffffffu || width > memory->allocation) width = memory->size;
    if (width > 0xffffffffu) return NULL;
    desc.ByteWidth = width;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = memory->bind_flags;
    desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS | D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS;
    data.pSysMem = memory->data;
    if (FAILED(ID3D11Device_CreateBuffer(device->d3d11_device, &desc, &data, &memory->buffer)))
    {
        WARN("Failed to create a GPU copy of %#I64x bytes of CPU-visible memory.\n", memory->size);
        memory->buffer = NULL;
        return NULL;
    }
    ++d3d12_gl_perf.buffers_created;
    memory->next = device->cpu_memories;
    device->cpu_memories = memory;
    memory->listed = TRUE;
    memory->id = ++device->next_memory_id;
    /* The copy holds all of the memory as it is now. */
    memory->serial = device->upload_serial;
    memory->range_count = 0;
    if (memory->range_capacity || (memory->ranges = malloc(16 * sizeof(*memory->ranges))))
    {
        if (!memory->range_capacity) memory->range_capacity = 16;
        memory->ranges[0].begin = 0;
        memory->ranges[0].end = memory->size;
        memory->range_count = 1;
    }
    return memory->buffer;
}

static void cpu_memory_upload_bytes(struct d3d12_gl_device *device, struct gl_cpu_memory *memory,
        const BYTE *source, UINT64 begin, UINT64 end)
{
    D3D11_BOX box = {0, 0, 0, 0, 1, 1};
    box.left = begin;
    box.right = end;
    ID3D11DeviceContext_UpdateSubresource(device->d3d11_context, (ID3D11Resource *)memory->buffer,
            0, &box, source + (SIZE_T)begin, 0, 0);
    ++d3d12_gl_perf.upload_copies;
    d3d12_gl_perf.upload_copy_bytes += end - begin;
}

/* The shadow's pages take memory when they are written. */
static BOOL cpu_memory_shadow_init(struct gl_cpu_memory *memory)
{
    SIZE_T block_count = (SIZE_T)((memory->size + GL_UPLOAD_BLOCK_SIZE - 1) / GL_UPLOAD_BLOCK_SIZE);

    if (memory->blocks) return TRUE;
    if (memory->no_shadow) return FALSE;
    /* A 32-bit process has no address space to spare for a second copy of large heaps. */
    if ((sizeof(void *) > 4 || memory->size <= 0x100000)
            && (memory->shadow = VirtualAlloc(NULL, memory->allocation, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE))
            && (memory->blocks = calloc(block_count, sizeof(*memory->blocks))))
        return TRUE;
    if (memory->shadow) VirtualFree(memory->shadow, 0, MEM_RELEASE);
    memory->shadow = NULL;
    memory->no_shadow = TRUE;
    return FALSE;
}

/* The GPU copy's bytes [begin, end) were written by something else than cpu_memory_upload(). Caller holds the
 * device mutex. */
static void cpu_memory_shadow_drop(struct gl_cpu_memory *memory, UINT64 begin, UINT64 end)
{
    UINT64 i;

    if (!memory->blocks) return;
    end = min(end, memory->size);
    for (i = begin / GL_UPLOAD_BLOCK_SIZE; i * GL_UPLOAD_BLOCK_SIZE < end; ++i)
        memory->blocks[i].begin = memory->blocks[i].end = 0;
}

static BOOL bytes_equal(const BYTE *a, const BYTE *b, SIZE_T size)
{
    SIZE_T i, j;

    for (i = 0; i + 64 <= size; i += 64)
    {
        UINT64 x[8], y[8], difference = 0;

        memcpy(x, a + i, sizeof(x));
        memcpy(y, b + i, sizeof(y));
        for (j = 0; j < ARRAY_SIZE(x); ++j) difference |= x[j] ^ y[j];
        if (difference) return FALSE;
    }
    return !memcmp(a + i, b + i, size - i);
}

/* Uploads the bytes [begin, end) that are not those the GPU copy holds. Caller holds the device mutex. */
static void cpu_memory_upload(struct d3d12_gl_device *device, struct gl_cpu_memory *memory, UINT64 begin, UINT64 end)
{
    UINT64 pos, next, run_begin = 0, run_end = 0;
    const BYTE *run_source = NULL;

    if (!cpu_memory_shadow_init(memory))
    {
        cpu_memory_upload_bytes(device, memory, memory->data, begin, end);
        return;
    }
    for (pos = begin; pos < end; pos = next)
    {
        struct gl_upload_block *block = &memory->blocks[pos / GL_UPLOAD_BLOCK_SIZE];
        UINT first = pos % GL_UPLOAD_BLOCK_SIZE, last;
        const BYTE *source = memory->shadow;

        next = min(end, pos - first + GL_UPLOAD_BLOCK_SIZE);
        last = first + (UINT)(next - pos);
        if (block->skips)
        {
            --block->skips;
            source = memory->data;
        }
        else if (first >= block->begin && last <= block->end
                && bytes_equal(memory->data + (SIZE_T)pos, memory->shadow + (SIZE_T)pos, (SIZE_T)(next - pos)))
        {
            block->misses = 0;
            d3d12_gl_perf.upload_unchanged_bytes += next - pos;
            continue;
        }
        else if (block->end && ++block->misses >= GL_UPLOAD_BLOCK_MISSES)
        {
            /* One more difference after the skips starts them again. */
            block->misses = GL_UPLOAD_BLOCK_MISSES - 1;
            block->skips = GL_UPLOAD_BLOCK_SKIPS;
            block->begin = block->end = 0;
            source = memory->data;
        }
        else
        {
            memcpy(memory->shadow + (SIZE_T)pos, memory->data + (SIZE_T)pos, (SIZE_T)(next - pos));
            if (!block->end || first > block->end || last < block->begin)
            {
                block->begin = first;
                block->end = last;
            }
            else
            {
                block->begin = min(block->begin, first);
                block->end = max(block->end, last);
            }
        }
        /* The bytes between two ranges from the shadow are unchanged, so the shadow has them. */
        if (run_source && (source != run_source || (pos != run_end
                && (source != memory->shadow || pos - run_end > GL_UPLOAD_MERGE_SIZE))))
        {
            cpu_memory_upload_bytes(device, memory, run_source, run_begin, run_end);
            run_source = NULL;
        }
        if (!run_source)
        {
            run_source = source;
            run_begin = pos;
        }
        run_end = next;
    }
    if (run_source) cpu_memory_upload_bytes(device, memory, run_source, run_begin, run_end);
}

/* Brings "size" bytes at "offset" of the GPU copy up to date with the CPU's
 * writes, unless this execution has uploaded them already. Caller holds the
 * device mutex. */
static void cpu_memory_prepare(struct d3d12_gl_device *device, struct gl_cpu_memory *memory, UINT64 offset, UINT64 size)
{
    struct gl_upload_range *ranges;
    SIZE_T low, high, first, last, j;
    UINT64 begin, end, cursor, gap_end;
    if (!memory->buffer || !size || offset >= memory->size) return;
    begin = offset;
    end = offset + min(size, memory->size - offset);
    if (memory->serial != device->upload_serial)
    {
        memory->serial = device->upload_serial;
        memory->range_count = 0;
    }
    ranges = memory->ranges;
    /* The first range that ends at or after "begin". */
    low = 0;
    high = memory->range_count;
    while (low < high)
    {
        SIZE_T middle = (low + high) / 2;
        if (ranges[middle].end < begin) low = middle + 1;
        else high = middle;
    }
    first = low;
    /* Upload the gaps between the ranges already uploaded. */
    cursor = begin;
    for (j = first; cursor < end; )
    {
        if (j < memory->range_count && ranges[j].begin <= cursor)
        {
            cursor = max(cursor, ranges[j].end);
            ++j;
            continue;
        }
        gap_end = j < memory->range_count ? min(end, ranges[j].begin) : end;
        if (gap_end > cursor) cpu_memory_upload(device, memory, cursor, gap_end);
        cursor = gap_end;
    }
    /* Record [begin, end), merged with the ranges it overlaps or touches. */
    for (last = first; last < memory->range_count && ranges[last].begin <= end; ++last);
    if (first < last)
    {
        ranges[first].begin = min(ranges[first].begin, begin);
        ranges[first].end = max(ranges[last - 1].end, end);
        memmove(&ranges[first + 1], &ranges[last], (memory->range_count - last) * sizeof(*ranges));
        memory->range_count -= last - first - 1;
        return;
    }
    if (memory->range_count == memory->range_capacity)
    {
        SIZE_T capacity = max(16, memory->range_capacity * 2);
        if (!(ranges = realloc(memory->ranges, capacity * sizeof(*ranges))))
        {
            /* Without a record the range is uploaded again when read again. */
            return;
        }
        memory->ranges = ranges;
        memory->range_capacity = capacity;
    }
    memmove(&ranges[first + 1], &ranges[first], (memory->range_count - first) * sizeof(*ranges));
    ranges[first].begin = begin;
    ranges[first].end = end;
    ++memory->range_count;
}

/* Whether "memory" is a live memory with a GPU copy named "id". Caller holds the device mutex. */
static BOOL cpu_memory_listed(struct d3d12_gl_device *device, const struct gl_cpu_memory *memory, UINT64 id)
{
    const struct gl_cpu_memory *cursor;
    for (cursor = device->cpu_memories; cursor; cursor = cursor->next)
        if (cursor == memory) return cursor->id == id;
    return FALSE;
}

/* Starts a new execution: what commands read of CPU-visible memory is
 * uploaded again. */
void d3d12_gl_sync_upload_heaps(struct d3d12_gl_device *device)
{
    d3d12_gl_device_lock(device);
    ++device->upload_serial;
    d3d12_gl_device_unlock(device);
}

/* Writes CPU-visible memory and its GPU copy. Caller holds the device mutex. */
static void cpu_memory_write(struct d3d12_gl_device *device, struct gl_cpu_memory *memory, UINT64 offset,
        const void *data, UINT64 size)
{
    D3D11_BOX box = {0, 0, 0, 0, 1, 1};
    if (!size) return;
    memmove(memory->data + (SIZE_T)offset, data, (SIZE_T)size);
    if (!memory->buffer) return;
    cpu_memory_shadow_drop(memory, offset, offset + size);
    box.left = offset;
    box.right = offset + size;
    ID3D11DeviceContext_UpdateSubresource(device->d3d11_context, (ID3D11Resource *)memory->buffer,
            0, &box, memory->data + (SIZE_T)offset, 0, 0);
}

struct gl_texture_slot
{
    struct gl_texture_slot *next;
    UINT64 offset, size;
    D3D12_RESOURCE_DESC desc;
    ID3D11Resource *texture;
    struct gl_compressed_texture *compressed;
    UINT users; /* Live placed resources; protected by the device mutex. */
};

/* The Direct3D 11 buffer of the buffers placed at one range of a GPU heap with the same use. */
struct gl_buffer_slot
{
    struct gl_buffer_slot *next; /* Most recently placed first. */
    UINT64 offset, size;
    BOOL unordered_access;
    ID3D11Buffer *buffer;
    struct gl_view *uav;
    struct gl_buffer_storage *storage;
    UINT users; /* Live placed resources; protected by the device mutex. */
};

/* A heap lives while the application or a placed resource refers to it:
 * "refcount" counts the application's references, "internal" the placed
 * resources and one for the application's references together. */
struct gl_memory_heap
{
    ID3D12Heap ID3D12Heap_iface;
    LONG refcount, internal;
    struct d3d12_gl_device *device;
    D3D12_HEAP_DESC desc;
    BOOL cpu_visible;
    struct gl_cpu_memory memory;
    UINT64 gpu_address;
    struct gl_texture_slot *textures;
    struct gl_buffer_slot *buffers;
    UINT64 unused_buffer_bytes; /* In buffer slots without users. */
};

struct gl_resource
{
    ID3D12Resource ID3D12Resource_iface;
    LONG refcount;
    /* A swapchain's back buffer lives as long as its swapchain: while anything references the buffer, the
     * buffer references the swapchain. */
    IUnknown *swapchain;
    /* Command lists that name a back buffer; the buffer outlives its swapchain until they let it go. */
    LONG list_refs;
    BOOL detached;
    struct d3d12_gl_device *device;
    D3D12_RESOURCE_DESC desc;
    D3D12_HEAP_PROPERTIES properties;
    D3D12_HEAP_FLAGS flags;
    BOOL reserved;
    /* Textures: the Direct3D 11 texture of the resource's dimension. */
    ID3D11Resource *texture;
    struct gl_memory_heap *heap;
    struct gl_texture_slot *texture_slot;
    struct gl_compressed_texture *compressed;
    /* CPU-visible buffers: the memory and the resource's bytes in it, at
     * "buffer_offset". GPU buffers: the Direct3D 11 buffer and the offset. */
    struct gl_cpu_memory *memory;
    struct gl_cpu_memory own_memory;
    BYTE *cpu;
    ID3D11Buffer *buffer;
    UINT64 buffer_offset;
    struct gl_view *uav;
    UINT64 gpu_address;
    struct gl_resource *next;
    struct gl_buffer_storage *storage;
    /* A buffer placed in a GPU heap: the slot whose Direct3D 11 buffer it uses, so that OpenCL and OpenGL track
     * it apart from the heap's other buffers; aliases in other slots share contents through aliasing barriers. */
    struct gl_buffer_slot *buffer_slot;
};

enum gl_descriptor_kind { GL_DESCRIPTOR_EMPTY, GL_DESCRIPTOR_RTV, GL_DESCRIPTOR_SRV,
    GL_DESCRIPTOR_UAV, GL_DESCRIPTOR_SAMPLER, GL_DESCRIPTOR_CBV, GL_DESCRIPTOR_DSV };
/* One descriptor. "object" is the struct gl_view or struct gl_sampler, NULL for a
 * null descriptor and for constant buffer views, which keep their address. */
struct gl_descriptor
{
    enum gl_descriptor_kind kind;
    IUnknown *object;
    D3D12_CONSTANT_BUFFER_VIEW_DESC cbv;
    ID3D12Resource *counter;
    UINT64 counter_offset;
    ID3D12Resource *resource;
    /* A buffer view of CPU-visible memory: the bytes of the memory it reads. */
    struct gl_cpu_memory *memory;
    UINT64 memory_id, memory_offset, memory_size;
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

static const struct gl_resource_vtbl
{
    ID3D12ResourceVtbl resource;
    HRESULT (STDMETHODCALLTYPE *GetProtectedResourceSession)(ID3D12Resource2 *, REFIID, void **);
    D3D12_RESOURCE_DESC1 *(STDMETHODCALLTYPE *GetDesc1)(ID3D12Resource2 *, D3D12_RESOURCE_DESC1 *);
} resource_vtbl;
static const ID3D12DescriptorHeapVtbl heap_vtbl;
static const struct gl_memory_heap_vtbl
{
    ID3D12HeapVtbl heap;
    HRESULT (STDMETHODCALLTYPE *GetProtectedResourceSession)(ID3D12Heap1 *, REFIID, void **);
} memory_heap_vtbl;
static struct gl_resource *resource_from_iface(ID3D12Resource *iface)
{
    if (!iface || iface->lpVtbl != &resource_vtbl.resource) return NULL;
    return CONTAINING_RECORD(iface, struct gl_resource, ID3D12Resource_iface);
}
static struct d3d12_gl_heap *heap_from_iface(ID3D12DescriptorHeap *iface)
{
    return CONTAINING_RECORD(iface, struct d3d12_gl_heap, ID3D12DescriptorHeap_iface);
}
static struct gl_memory_heap *memory_heap_from_iface(ID3D12Heap *iface)
{
    if (!iface || iface->lpVtbl != &memory_heap_vtbl.heap) return NULL;
    return CONTAINING_RECORD(iface, struct gl_memory_heap, ID3D12Heap_iface);
}

static BOOL is_buffer(const struct gl_resource *resource)
{
    return resource->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
}

static BOOL cpu_visible_properties(const D3D12_HEAP_PROPERTIES *properties)
{
    if (properties->Type == D3D12_HEAP_TYPE_UPLOAD || properties->Type == D3D12_HEAP_TYPE_READBACK) return TRUE;
    return properties->Type == D3D12_HEAP_TYPE_CUSTOM
            && (properties->CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE
            || properties->CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_BACK);
}

static BOOL resource_cpu_visible(const struct gl_resource *resource)
{
    return !resource->reserved && cpu_visible_properties(&resource->properties);
}

static void memory_heap_destroy(struct gl_memory_heap *heap);
static void memory_heap_release_internal(struct gl_memory_heap *heap)
{
    if (!InterlockedDecrement(&heap->internal)) memory_heap_destroy(heap);
}

static void wrapped_forget(struct d3d12_gl_device *device, struct gl_resource *resource);

static HRESULT STDMETHODCALLTYPE resource_QueryInterface(ID3D12Resource *iface, REFIID iid, void **out)
{
    if (!out) return E_POINTER;
    *out = NULL;
    if (!IsEqualGUID(iid, &IID_IUnknown) && !IsEqualGUID(iid, &IID_ID3D12Object)
            && !IsEqualGUID(iid, &IID_ID3D12DeviceChild) && !IsEqualGUID(iid, &IID_ID3D12Pageable)
            && !IsEqualGUID(iid, &IID_ID3D12Resource) && !IsEqualGUID(iid, &IID_ID3D12Resource1)
            && !IsEqualGUID(iid, &IID_ID3D12Resource2)) return E_NOINTERFACE;
    *out = iface;
    ID3D12Resource_AddRef(iface);
    return S_OK;
}
static ULONG STDMETHODCALLTYPE resource_AddRef(ID3D12Resource *iface)
{
    struct gl_resource *resource = resource_from_iface(iface);
    ULONG ref = InterlockedIncrement(&resource->refcount);
    if (ref == 1 && resource->swapchain) IUnknown_AddRef(resource->swapchain);
    return ref;
}
/* Drops the cached views of a Direct3D 11 object whose owner lets it go. */
static void view_cache_purge(struct d3d12_gl_device *device, ID3D11Resource *target)
{
    d3d12_gl_device_lock(device);
    d3d12_gl_view_cache_purge(device, target);
    d3d12_gl_device_unlock(device);
}
static ULONG STDMETHODCALLTYPE resource_Release(ID3D12Resource *iface)
{
    struct gl_resource *resource = resource_from_iface(iface), **cursor;
    struct d3d12_gl_device *device = resource->device;
    ULONG ref;
    if (resource->swapchain)
    {
        IUnknown *swapchain = resource->swapchain;
        if (!(ref = InterlockedDecrement(&resource->refcount))) IUnknown_Release(swapchain);
        return ref;
    }
    /* Address resolution retains resources under this lock. Remove the weak
     * registry entry atomically with the final release to prevent resurrection. */
    d3d12_gl_device_lock(device);
    ref = InterlockedDecrement(&resource->refcount);
    if (!ref && is_buffer(resource) && resource->gpu_address)
    {
        for (cursor = &device->buffers; *cursor; cursor = &(*cursor)->next)
            if (*cursor == resource) { *cursor = resource->next; break; }
        memset(device->buffer_lookup, 0, sizeof(device->buffer_lookup));
    }
    if (!ref && resource->texture_slot) --resource->texture_slot->users;
    if (!ref && resource->buffer_slot && !--resource->buffer_slot->users)
        resource->heap->unused_buffer_bytes += resource->buffer_slot->size;
    if (!ref && resource->memory == &resource->own_memory) cpu_memory_cleanup(device, &resource->own_memory);
    if (!ref) wrapped_forget(device, resource);
    d3d12_gl_device_unlock(device);
    if (!ref)
    {
        if (!resource->heap)
        {
            buffer_storage_destroy(resource->storage);
            compressed_texture_destroy(resource->compressed);
        }
        d3d12_gl_view_release(resource->uav);
        if (resource->buffer)
        {
            if (!resource->buffer_slot) view_cache_purge(device, (ID3D11Resource *)resource->buffer);
            ID3D11Buffer_Release(resource->buffer);
        }
        if (resource->texture)
        {
            if (!resource->texture_slot) view_cache_purge(device, resource->texture);
            ID3D11Resource_Release(resource->texture);
        }
        if (resource->heap) memory_heap_release_internal(resource->heap);
        d3d12_gl_private_destroy(iface);
        free(resource);
        ID3D12Device9_Release(&device->ID3D12Device_iface);
    }
    return ref;
}

static void register_buffer(struct gl_resource *resource)
{
    if (!is_buffer(resource) || !resource->gpu_address) return;
    d3d12_gl_device_lock(resource->device);
    resource->next = resource->device->buffers;
    resource->device->buffers = resource;
    memset(resource->device->buffer_lookup, 0, sizeof(resource->device->buffer_lookup));
    d3d12_gl_device_unlock(resource->device);
}

static HRESULT STDMETHODCALLTYPE resource_GetPrivateData(ID3D12Resource *iface, REFGUID guid, UINT *size, void *data)
{
    return d3d12_gl_private_get(iface, guid, size, data);
}
static HRESULT STDMETHODCALLTYPE resource_SetPrivateData(ID3D12Resource *iface, REFGUID guid, UINT size, const void *data)
{
    return d3d12_gl_private_set(iface, guid, size, data);
}
static HRESULT STDMETHODCALLTYPE resource_SetPrivateDataInterface(ID3D12Resource *iface, REFGUID guid, const IUnknown *data)
{
    return d3d12_gl_private_set_interface(iface, guid, data);
}
static HRESULT STDMETHODCALLTYPE resource_SetName(ID3D12Resource *iface, const WCHAR *name)
{
    return d3d12_gl_private_set_name(iface, name);
}
static HRESULT STDMETHODCALLTYPE resource_GetDevice(ID3D12Resource *iface, REFIID iid, void **out)
{
    return ID3D12Device9_QueryInterface(&resource_from_iface(iface)->device->ID3D12Device_iface, iid, out);
}

/* A buffer's CPU memory stays at one address for the resource's lifetime, so
 * every Map returns the same pointer and mapping nests freely. Textures in
 * CPU-visible heaps are mapped without an address and accessed through
 * WriteToSubresource and ReadFromSubresource. */
static void readbacks_complete_for(struct d3d12_gl_device *device, struct gl_resource *resource);
static HRESULT STDMETHODCALLTYPE resource_Map(ID3D12Resource *iface, UINT subresource, const D3D12_RANGE *range, void **out)
{
    struct gl_resource *resource = resource_from_iface(iface);
    TRACE("resource %p, subresource %u, range %p, out %p.\n", iface, subresource, range, out);
    if (!resource_cpu_visible(resource))
    {
        WARN("Resource %p is not CPU-visible.\n", iface);
        return E_INVALIDARG;
    }
    if (subresource >= subresource_count(&resource->desc)) return E_INVALIDARG;
    if (!is_buffer(resource))
    {
        if (out) return E_INVALIDARG;
        return S_OK;
    }
    if (range && range->Begin < range->End && range->End > resource->desc.Width) return E_INVALIDARG;
    readbacks_complete_for(resource->device, resource);
    if (out) *out = resource->cpu;
    return S_OK;
}
static void STDMETHODCALLTYPE resource_Unmap(ID3D12Resource *iface, UINT subresource, const D3D12_RANGE *range)
{
    struct gl_resource *resource = resource_from_iface(iface);
    TRACE("resource %p, subresource %u, range %p.\n", iface, subresource, range);
    if (!resource_cpu_visible(resource) || subresource >= subresource_count(&resource->desc))
        WARN("Unmapping resource %p subresource %u, which cannot be mapped.\n", iface, subresource);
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

static BOOL subresource_box_valid(const struct gl_resource *resource, UINT subresource, const D3D12_BOX *box)
{
    struct texture_block_geometry block;
    UINT mip = subresource % resource->desc.MipLevels;
    UINT width = mip_extent(resource->desc.Width, mip), height = mip_extent(resource->desc.Height, mip);
    UINT depth = mip_extent(desc_depth(&resource->desc), mip);
    texture_block_geometry(resource->desc.Format, &block);
    return box->left <= width && box->right <= width && box->top <= height && box->bottom <= height
            && box->front <= depth && box->back <= depth
            && !(box->left % block.width) && !(box->top % block.height)
            && (!(box->right % block.width) || box->right == width)
            && (!(box->bottom % block.height) || box->bottom == height);
}

static void subresource_full_box(const struct gl_resource *resource, UINT subresource, D3D12_BOX *box)
{
    UINT mip = subresource % resource->desc.MipLevels;
    box->left = box->top = box->front = 0;
    box->right = mip_extent(resource->desc.Width, mip);
    box->bottom = mip_extent(resource->desc.Height, mip);
    box->back = mip_extent(desc_depth(&resource->desc), mip);
}

static HRESULT texture_write(struct d3d12_gl_device *device, struct gl_resource *texture, UINT subresource,
        const D3D12_BOX *box, const BYTE *data, UINT64 row_pitch, UINT64 slice_pitch);
static HRESULT texture_read(struct d3d12_gl_device *device, struct gl_resource *texture, UINT subresource,
        const D3D12_BOX *box, BYTE *data, UINT64 row_pitch, UINT64 slice_pitch);

static HRESULT STDMETHODCALLTYPE resource_WriteToSubresource(ID3D12Resource *iface, UINT subresource,
        const D3D12_BOX *box, const void *data, UINT row_pitch, UINT slice_pitch)
{
    struct gl_resource *resource = resource_from_iface(iface);
    D3D12_BOX full;
    HRESULT hr;
    TRACE("resource %p, subresource %u, box %p, data %p, pitches %u/%u.\n",
            iface, subresource, box, data, row_pitch, slice_pitch);
    if (is_buffer(resource) || !resource_cpu_visible(resource)
            || subresource >= subresource_count(&resource->desc)) return E_INVALIDARG;
    if (!box) subresource_full_box(resource, subresource, &full);
    else if (!subresource_box_valid(resource, subresource, box)) return E_INVALIDARG;
    else full = *box;
    if (full.left >= full.right || full.top >= full.bottom || full.front >= full.back) return S_OK;
    if (!data) return E_INVALIDARG;
    d3d12_gl_device_lock(resource->device);
    hr = texture_write(resource->device, resource, subresource, &full, data, row_pitch, slice_pitch);
    d3d12_gl_device_unlock(resource->device);
    return hr;
}
static HRESULT STDMETHODCALLTYPE resource_ReadFromSubresource(ID3D12Resource *iface, void *data,
        UINT row_pitch, UINT slice_pitch, UINT subresource, const D3D12_BOX *box)
{
    struct gl_resource *resource = resource_from_iface(iface);
    D3D12_BOX full;
    HRESULT hr;
    TRACE("resource %p, data %p, pitches %u/%u, subresource %u, box %p.\n",
            iface, data, row_pitch, slice_pitch, subresource, box);
    if (is_buffer(resource) || !resource_cpu_visible(resource)
            || subresource >= subresource_count(&resource->desc)) return E_INVALIDARG;
    if (!box) subresource_full_box(resource, subresource, &full);
    else if (!subresource_box_valid(resource, subresource, box)) return E_INVALIDARG;
    else full = *box;
    if (full.left >= full.right || full.top >= full.bottom || full.front >= full.back) return S_OK;
    if (!data) return E_INVALIDARG;
    d3d12_gl_device_lock(resource->device);
    hr = texture_read(resource->device, resource, subresource, &full, data, row_pitch, slice_pitch);
    d3d12_gl_device_unlock(resource->device);
    return hr;
}
static HRESULT STDMETHODCALLTYPE resource_GetHeapProperties(ID3D12Resource *iface, D3D12_HEAP_PROPERTIES *properties,
        D3D12_HEAP_FLAGS *flags)
{
    struct gl_resource *resource = resource_from_iface(iface);
    if (resource->reserved) return E_INVALIDARG;
    if (properties) *properties = resource->properties;
    if (flags) *flags = resource->flags;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE resource_GetProtectedResourceSession(ID3D12Resource2 *iface,
        REFIID iid, void **session)
{
    if (session) *session = NULL;
    return DXGI_ERROR_NOT_FOUND;
}
static D3D12_RESOURCE_DESC1 * STDMETHODCALLTYPE resource_GetDesc1(ID3D12Resource2 *iface,
        D3D12_RESOURCE_DESC1 *out)
{
    const D3D12_RESOURCE_DESC *desc = &resource_from_iface((ID3D12Resource *)iface)->desc;
    memset(out, 0, sizeof(*out));
    out->Dimension = desc->Dimension;
    out->Alignment = desc->Alignment;
    out->Width = desc->Width;
    out->Height = desc->Height;
    out->DepthOrArraySize = desc->DepthOrArraySize;
    out->MipLevels = desc->MipLevels;
    out->Format = desc->Format;
    out->SampleDesc = desc->SampleDesc;
    out->Layout = desc->Layout;
    out->Flags = desc->Flags;
    return out;
}
static const struct gl_resource_vtbl resource_vtbl =
{
    {
        resource_QueryInterface, resource_AddRef, resource_Release,
        resource_GetPrivateData, resource_SetPrivateData, resource_SetPrivateDataInterface, resource_SetName,
        resource_GetDevice, resource_Map, resource_Unmap, resource_GetDesc, resource_GetGPUVirtualAddress,
        resource_WriteToSubresource, resource_ReadFromSubresource, resource_GetHeapProperties,
    },
    resource_GetProtectedResourceSession,
    resource_GetDesc1,
};

static BOOL is_write_state(D3D12_RESOURCE_STATES state)
{
    return !!(state & (D3D12_RESOURCE_STATE_RENDER_TARGET | D3D12_RESOURCE_STATE_UNORDERED_ACCESS
            | D3D12_RESOURCE_STATE_DEPTH_WRITE | D3D12_RESOURCE_STATE_STREAM_OUT | D3D12_RESOURCE_STATE_COPY_DEST
            | D3D12_RESOURCE_STATE_RESOLVE_DEST));
}

static BOOL valid_resource_state(D3D12_RESOURCE_STATES state)
{
    const D3D12_RESOURCE_STATES valid = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER
            | D3D12_RESOURCE_STATE_INDEX_BUFFER | D3D12_RESOURCE_STATE_RENDER_TARGET
            | D3D12_RESOURCE_STATE_UNORDERED_ACCESS | D3D12_RESOURCE_STATE_DEPTH_WRITE
            | D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
            | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_STREAM_OUT
            | D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT | D3D12_RESOURCE_STATE_COPY_DEST
            | D3D12_RESOURCE_STATE_COPY_SOURCE | D3D12_RESOURCE_STATE_RESOLVE_DEST
            | D3D12_RESOURCE_STATE_RESOLVE_SOURCE | D3D12_RESOURCE_STATE_PREDICATION;
    if (state & ~valid) return FALSE;
    /* A write state is the only state a resource is in. */
    return !is_write_state(state) || !(state & (state - 1));
}

/* Heap types and CPU page / memory pool combinations a heap or committed
 * resource can have. Custom heaps name both; the other types name neither. */
static BOOL valid_heap_properties(struct d3d12_gl_device *device, const D3D12_HEAP_PROPERTIES *properties)
{
    D3D12_FEATURE_DATA_ARCHITECTURE architecture = {0};
    if (properties->CreationNodeMask > 1 || properties->VisibleNodeMask > 1) return FALSE;
    switch (properties->Type)
    {
        case D3D12_HEAP_TYPE_DEFAULT:
        case D3D12_HEAP_TYPE_UPLOAD:
        case D3D12_HEAP_TYPE_READBACK:
            return properties->CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_UNKNOWN
                    && properties->MemoryPoolPreference == D3D12_MEMORY_POOL_UNKNOWN;
        case D3D12_HEAP_TYPE_CUSTOM:
            if (properties->CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_UNKNOWN
                    || properties->CPUPageProperty > D3D12_CPU_PAGE_PROPERTY_WRITE_BACK
                    || properties->MemoryPoolPreference == D3D12_MEMORY_POOL_UNKNOWN
                    || properties->MemoryPoolPreference > D3D12_MEMORY_POOL_L1) return FALSE;
            if (properties->MemoryPoolPreference == D3D12_MEMORY_POOL_L1)
            {
                /* L1 is the GPU's own memory: never CPU-visible here. */
                if (properties->CPUPageProperty != D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE) return FALSE;
                ID3D12Device9_CheckFeatureSupport(&device->ID3D12Device_iface, D3D12_FEATURE_ARCHITECTURE,
                        &architecture, sizeof(architecture));
                if (architecture.UMA) return FALSE;
            }
            return TRUE;
        default:
            return FALSE;
    }
}

void d3d12_gl_custom_heap_properties(struct d3d12_gl_device *device, D3D12_HEAP_TYPE type,
        D3D12_HEAP_PROPERTIES *properties)
{
    D3D12_FEATURE_DATA_ARCHITECTURE architecture = {0};
    ID3D12Device9_CheckFeatureSupport(&device->ID3D12Device_iface, D3D12_FEATURE_ARCHITECTURE,
            &architecture, sizeof(architecture));
    memset(properties, 0, sizeof(*properties));
    properties->Type = D3D12_HEAP_TYPE_CUSTOM;
    switch (type)
    {
        case D3D12_HEAP_TYPE_DEFAULT:
            properties->CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE;
            properties->MemoryPoolPreference = architecture.UMA ? D3D12_MEMORY_POOL_L0 : D3D12_MEMORY_POOL_L1;
            break;
        case D3D12_HEAP_TYPE_UPLOAD:
            properties->CPUPageProperty = architecture.CacheCoherentUMA
                    ? D3D12_CPU_PAGE_PROPERTY_WRITE_BACK : D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE;
            properties->MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
            break;
        case D3D12_HEAP_TYPE_READBACK:
            properties->CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_BACK;
            properties->MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
            break;
        default:
            WARN("Heap type %#x has no custom properties.\n", type);
            break;
    }
    properties->CreationNodeMask = 1;
    properties->VisibleNodeMask = 1;
}

/* Whether a texture with this description fits in 4 KiB placement: its
 * top-level slice is at most 64 KiB. */
static BOOL small_texture(const D3D12_RESOURCE_DESC *desc)
{
    const struct gl_format *format = get_format(desc->Format);
    UINT64 size;
    if (!format) return FALSE;
    size = ((desc->Width + format->block_width - 1) / format->block_width)
            * ((desc->Height + format->block_height - 1) / format->block_height) * format->bytes;
    return size <= D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
}

/* Checks a resource description; "reserved" selects the rules of reserved
 * resources. Without a device, multisample support is not checked. */
static HRESULT validate_resource_desc(struct d3d12_gl_device *device, const D3D12_RESOURCE_DESC *desc, BOOL reserved)
{
    const struct gl_format *format;
    UINT max_size, flags;
    if (!desc) return E_INVALIDARG;
    flags = desc->Flags;
    if (desc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
    {
        if (desc->MipLevels != 1 || desc->Format != DXGI_FORMAT_UNKNOWN || desc->Layout != D3D12_TEXTURE_LAYOUT_ROW_MAJOR
                || desc->Height != 1 || desc->DepthOrArraySize != 1 || desc->SampleDesc.Count != 1
                || desc->SampleDesc.Quality || !desc->Width
                || (desc->Alignment && desc->Alignment != D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT)
                || (flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL
                | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS)))
        {
            WARN("Invalid buffer description.\n");
            return E_INVALIDARG;
        }
        return S_OK;
    }
    if (desc->Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D && desc->Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D
            && desc->Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D) return E_INVALIDARG;
    if (!(format = get_format(desc->Format)))
    {
        WARN("Invalid texture format %#x.\n", desc->Format);
        return E_INVALIDARG;
    }
    max_size = desc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? D3D12_REQ_TEXTURE3D_U_V_OR_W_DIMENSION
            : desc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D ? D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION
            : D3D12_REQ_TEXTURE1D_U_DIMENSION;
    if (!desc->Width || desc->Width > max_size || !desc->Height || desc->Height > max_size
            || !desc->DepthOrArraySize
            || desc->DepthOrArraySize > (desc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? max_size
            : D3D12_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION)) return E_INVALIDARG;
    if (desc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D && desc->Height != 1) return E_INVALIDARG;
    if (desc->MipLevels > D3D12_REQ_MIP_LEVELS) return E_INVALIDARG;
    if (!desc->SampleDesc.Count || desc->SampleDesc.Count > 32) return E_INVALIDARG;
    if (desc->SampleDesc.Count > 1)
    {
        if (desc->Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc->MipLevels != 1
                || !(flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))
                || (flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
                || (device && !texture_samples_supported(device, desc)))
            return E_INVALIDARG;
    }
    else if (desc->SampleDesc.Quality) return E_INVALIDARG;
    if (format_compressed(format))
    {
        if (desc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D
                || (flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL
                | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))) return E_INVALIDARG;
    }
    if (flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)
    {
        if (!depth_view_format(desc->Format) || desc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D
                || (flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)))
            return E_INVALIDARG;
    }
    else
    {
        if (flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) return E_INVALIDARG;
        if (depth_format(desc->Format) && (flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET
                | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))) return E_INVALIDARG;
    }
    if (depth_format(desc->Format) && desc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) return E_INVALIDARG;
    if (reserved)
    {
        if (desc->Layout != D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE) return E_INVALIDARG;
    }
    else if (desc->Layout != D3D12_TEXTURE_LAYOUT_UNKNOWN && desc->Layout != D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE)
        return E_INVALIDARG;
    if (desc->Alignment && desc->Alignment != D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT)
    {
        if (desc->Alignment == D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT)
        {
            if (desc->SampleDesc.Count > 1 || !small_texture(desc)
                    || (flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)))
                return E_INVALIDARG;
        }
        else if (desc->Alignment == D3D12_SMALL_MSAA_RESOURCE_PLACEMENT_ALIGNMENT
                || desc->Alignment == D3D12_DEFAULT_MSAA_RESOURCE_PLACEMENT_ALIGNMENT)
        {
            if (desc->SampleDesc.Count == 1) return E_INVALIDARG;
        }
        else return E_INVALIDARG;
    }
    return S_OK;
}

/* Footprints of subresources in a buffer, laid out from "base_offset". */
void d3d12_gl_footprints(const D3D12_RESOURCE_DESC *desc, UINT first, UINT count, UINT64 base_offset,
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT *layouts, UINT *rows, UINT64 *row_sizes, UINT64 *total)
{
    const struct gl_format *format;
    UINT64 pitch, size, offset = 0, end = 0, row_bytes;
    UINT i, index, plane, planes, per_plane, mip, width, height, depth, row_count, pitch_alignment;
    DXGI_FORMAT plane_format;
    if (layouts) memset(layouts, 0xff, sizeof(*layouts) * count);
    if (rows) memset(rows, 0xff, sizeof(*rows) * count);
    if (row_sizes) memset(row_sizes, 0xff, sizeof(*row_sizes) * count);
    if (total) *total = ~(UINT64)0;
    if (!desc) return;
    if (desc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
    {
        if (desc->MipLevels != 1 || desc->Format != DXGI_FORMAT_UNKNOWN || desc->Layout != D3D12_TEXTURE_LAYOUT_ROW_MAJOR
                || desc->Height != 1 || desc->DepthOrArraySize != 1 || desc->SampleDesc.Count != 1
                || desc->SampleDesc.Quality || (desc->Alignment && desc->Alignment != D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT)
                || desc->Width > 0xffffffffu) return;
        if (first > 1 || count > 1 - first) return;
        for (i = 0; i < count; ++i)
        {
            if (layouts)
            {
                layouts[i].Offset = base_offset;
                layouts[i].Footprint.Format = DXGI_FORMAT_UNKNOWN;
                layouts[i].Footprint.Width = desc->Width;
                layouts[i].Footprint.Height = 1;
                layouts[i].Footprint.Depth = 1;
                layouts[i].Footprint.RowPitch = (desc->Width + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1)
                        & ~(UINT64)(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1);
            }
            if (rows) rows[i] = 1;
            if (row_sizes) row_sizes[i] = desc->Width;
            end = desc->Width;
        }
        if (total) *total = end;
        return;
    }
    if (!(format = get_format(desc->Format))) return;
    if (desc->Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D && desc->Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D
            && desc->Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D) return;
    if (!desc->Width || !desc->Height || !desc->DepthOrArraySize || !desc->SampleDesc.Count
            || (desc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D && desc->Height != 1)
            || desc->MipLevels > D3D12_REQ_MIP_LEVELS
            || (desc->Alignment && desc->Alignment != D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT
            && desc->Alignment != D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT
            && desc->Alignment != D3D12_DEFAULT_MSAA_RESOURCE_PLACEMENT_ALIGNMENT)) return;
    if (format_compressed(format) && desc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D) return;
    planes = format_plane_count(desc->Format);
    per_plane = plane_subresource_count(desc);
    if (first > per_plane * planes || count > per_plane * planes - first) return;
    pitch_alignment = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT * planes;
    for (i = 0; i < count; ++i)
    {
        index = first + i;
        plane = index / per_plane;
        mip = (index % per_plane) % texture_mip_count(desc);
        plane_format = planes > 1 ? (plane ? DXGI_FORMAT_R8_TYPELESS : DXGI_FORMAT_R32_TYPELESS) : desc->Format;
        if (planes > 1) format = get_format(plane_format);
        width = mip_extent(desc->Width, mip);
        height = mip_extent(desc->Height, mip);
        depth = mip_extent(desc_depth(desc), mip);
        width = (width + format->block_width - 1) / format->block_width * format->block_width;
        height = (height + format->block_height - 1) / format->block_height * format->block_height;
        row_count = height / format->block_height;
        row_bytes = (UINT64)(width / format->block_width) * format->bytes;
        pitch = (row_bytes + pitch_alignment - 1) / pitch_alignment * pitch_alignment;
        size = pitch * (row_count - 1) + row_bytes;
        size = (UINT64)(depth - 1) * ((size + pitch_alignment - 1) / pitch_alignment * pitch_alignment) + size;
        if (layouts)
        {
            layouts[i].Offset = base_offset + offset;
            layouts[i].Footprint.Format = plane_format;
            layouts[i].Footprint.Width = width;
            layouts[i].Footprint.Height = height;
            layouts[i].Footprint.Depth = depth;
            layouts[i].Footprint.RowPitch = pitch;
        }
        if (rows) rows[i] = row_count;
        if (row_sizes) row_sizes[i] = row_bytes;
        end = offset + size;
        offset = (end + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1) & ~(UINT64)(D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1);
    }
    if (total) *total = end;
}

/* The bytes a texture occupies in a heap: every subresource's footprint,
 * times the sample count. */
static BOOL texture_allocation_size(const D3D12_RESOURCE_DESC *desc, UINT64 *size)
{
    D3D12_RESOURCE_DESC normalized = *desc;
    UINT64 total;
    normalized.MipLevels = texture_mip_count(desc);
    normalized.Alignment = 0;
    d3d12_gl_footprints(&normalized, 0, subresource_count(&normalized), 0, NULL, NULL, NULL, &total);
    if (total == ~(UINT64)0 || total > ~(UINT64)0 / 32) return FALSE;
    *size = total * desc->SampleDesc.Count;
    return TRUE;
}

/* Size and alignment of one resource in a heap; FALSE for an invalid description. */
static BOOL resource_allocation(struct d3d12_gl_device *device, const D3D12_RESOURCE_DESC *desc,
        UINT64 *size, UINT64 *alignment)
{
    if (FAILED(validate_resource_desc(device, desc, FALSE))) return FALSE;
    if (desc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
    {
        *alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
        if (desc->Width > ~(UINT64)0 - (*alignment - 1)) return FALSE;
        *size = (desc->Width + *alignment - 1) & ~(*alignment - 1);
        return TRUE;
    }
    if (!texture_allocation_size(desc, size)) return FALSE;
    *alignment = desc->Alignment ? desc->Alignment : D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    *size = (*size + *alignment - 1) & ~(*alignment - 1);
    return TRUE;
}

void d3d12_gl_allocation_info(UINT visible_mask, UINT count, const D3D12_RESOURCE_DESC *descs,
        D3D12_RESOURCE_ALLOCATION_INFO *info, D3D12_RESOURCE_ALLOCATION_INFO1 *info1)
{
    UINT64 total = 0, size, alignment, max_alignment = 0;
    UINT i;
    info->Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    info->SizeInBytes = 0;
    if (!count) return;
    info->SizeInBytes = ~(UINT64)0;
    if (!descs) return;
    for (i = 0; i < count; ++i)
    {
        if (!resource_allocation(NULL, &descs[i], &size, &alignment))
        {
            if (descs[i].SampleDesc.Count > 1) info->Alignment = D3D12_DEFAULT_MSAA_RESOURCE_PLACEMENT_ALIGNMENT;
            return;
        }
        total = (total + alignment - 1) & ~(alignment - 1);
        if (total > ~(UINT64)0 - size) return;
        if (info1)
        {
            info1[i].Offset = total;
            info1[i].Alignment = alignment;
            info1[i].SizeInBytes = size;
        }
        total += size;
        max_alignment = max(max_alignment, alignment);
    }
    info->Alignment = max_alignment;
    info->SizeInBytes = (total + max_alignment - 1) & ~(max_alignment - 1);
}

/* Whether shaders read a texture of a depth format. Views of the family's depth and stencil read formats
 * (R32_FLOAT of D32_FLOAT) are views of the typed format too in Direct3D 12, and resolves of multisampled
 * depth other than averages are draws that read it (d3d12_gl_resolve_region()). */
static BOOL depth_read_by_shaders(const D3D12_RESOURCE_DESC *desc)
{
    return depth_format(desc->Format) && desc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D
            && (desc->SampleDesc.Count > 1 || !(desc->Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE));
}

/* Depth that shaders read is kept in the typeless format of its family, as Direct3D 11 has it. */
static DXGI_FORMAT texture_storage_format(const D3D12_RESOURCE_DESC *desc)
{
    return depth_read_by_shaders(desc) ? get_format(desc->Format)->typeless : desc->Format;
}

static UINT texture_bind_flags(struct d3d12_gl_device *device, const D3D12_RESOURCE_DESC *desc)
{
    UINT flags = 0, support = 0;
    /* A depth format is stored as depth whether or not the texture has depth-stencil views. */
    if (resource_depth_storage(desc))
    {
        flags |= D3D11_BIND_DEPTH_STENCIL;
        if ((typeless_depth_format(desc->Format) && !(desc->Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE))
                || depth_read_by_shaders(desc))
            flags |= D3D11_BIND_SHADER_RESOURCE;
        return flags;
    }
    flags |= D3D11_BIND_SHADER_RESOURCE;
    if (desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) flags |= D3D11_BIND_RENDER_TARGET;
    if (desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
    {
        flags |= D3D11_BIND_UNORDERED_ACCESS;
        /* Unordered access views clear rectangles through render target views of the same texture. */
        if (SUCCEEDED(ID3D11Device_CheckFormatSupport(device->d3d11_device, desc->Format, &support))
                && (support & D3D11_FORMAT_SUPPORT_RENDER_TARGET))
            flags |= D3D11_BIND_RENDER_TARGET;
    }
    return flags;
}

/* Render targets of a format with an sRGB counterpart are stored so that sRGB render target views of them
 * write sRGB (D3D11_RESOURCE_MISC_WINE_SRGB_VIEWS), unless they have unordered access, whose storage
 * OpenCL shares. WINESKIN_D3D12_NO_SRGB_VIEWS=1 stores them as their format. */
static BOOL texture_srgb_views(const D3D12_RESOURCE_DESC *desc)
{
    static int disabled = -1;

    if (disabled < 0)
    {
        const char *value = getenv("WINESKIN_D3D12_NO_SRGB_VIEWS");
        disabled = value && *value && *value != '0';
    }
    if (disabled || !(desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)
            || (desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) return FALSE;
    switch (desc->Format)
    {
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8X8_UNORM:
            return TRUE;
        default:
            return FALSE;
    }
}

/* A Direct3D 11 texture, through the frontend's entry point, which takes D3D11_RESOURCE_MISC_WINE_* flags. */
static HRESULT d3d11_texture_create(struct d3d12_gl_device *device, D3D11_RESOURCE_DIMENSION dimension,
        void *desc, UINT *misc_flags, ID3D11Resource **out)
{
    if (device->d3d11_frontend)
        return device->d3d11_frontend->lpVtbl->CreateTexture(device->d3d11_frontend, dimension, desc, NULL, out);
    *misc_flags &= ~D3D11_RESOURCE_MISC_WINE_PRIVATE;
    if (dimension == D3D11_RESOURCE_DIMENSION_TEXTURE1D)
        return ID3D11Device_CreateTexture1D(device->d3d11_device, desc, NULL, (ID3D11Texture1D **)out);
    if (dimension == D3D11_RESOURCE_DIMENSION_TEXTURE3D)
        return ID3D11Device_CreateTexture3D(device->d3d11_device, desc, NULL, (ID3D11Texture3D **)out);
    return ID3D11Device_CreateTexture2D(device->d3d11_device, desc, NULL, (ID3D11Texture2D **)out);
}

/* The Direct3D 11 texture of a texture description of any dimension. */
static HRESULT create_d3d11_texture(struct d3d12_gl_device *device, const D3D12_RESOURCE_DESC *desc,
        ID3D11Resource **out)
{
    const struct gl_format *format = get_format(desc->Format);
    const BOOL allow_view_casting = TRUE;
    HRESULT hr;
    *out = NULL;
    if (desc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D)
    {
        D3D11_TEXTURE1D_DESC d = {0};
        d.Width = desc->Width;
        d.MipLevels = d3d11_mip_count(desc);
        d.ArraySize = desc->DepthOrArraySize;
        d.Format = desc->Format;
        d.Usage = D3D11_USAGE_DEFAULT;
        d.BindFlags = texture_bind_flags(device, desc);
        hr = d3d11_texture_create(device, D3D11_RESOURCE_DIMENSION_TEXTURE1D, &d, &d.MiscFlags, out);
    }
    else if (desc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
    {
        D3D11_TEXTURE3D_DESC d = {0};
        d.Width = desc->Width;
        d.Height = desc->Height;
        d.Depth = desc->DepthOrArraySize;
        d.MipLevels = d3d11_mip_count(desc);
        d.Format = desc->Format;
        d.Usage = D3D11_USAGE_DEFAULT;
        d.BindFlags = texture_bind_flags(device, desc);
        if (format_compressed(format)
                && (desc->Width % format->block_width || desc->Height % format->block_height))
            d.MiscFlags |= D3D11_RESOURCE_MISC_WINE_UNALIGNED_BLOCKS;
        if (texture_srgb_views(desc)) d.MiscFlags |= D3D11_RESOURCE_MISC_WINE_SRGB_VIEWS;
        hr = d3d11_texture_create(device, D3D11_RESOURCE_DIMENSION_TEXTURE3D, &d, &d.MiscFlags, out);
    }
    else
    {
        D3D11_TEXTURE2D_DESC d = {0};
        d.Width = desc->Width;
        d.Height = desc->Height;
        d.MipLevels = d3d11_mip_count(desc);
        d.ArraySize = desc->DepthOrArraySize;
        d.MiscFlags = cube_capable_desc(desc) ? D3D11_RESOURCE_MISC_TEXTURECUBE : 0;
        if (format_compressed(format)
                && (desc->Width % format->block_width || desc->Height % format->block_height))
            d.MiscFlags |= D3D11_RESOURCE_MISC_WINE_UNALIGNED_BLOCKS;
        if (texture_srgb_views(desc)) d.MiscFlags |= D3D11_RESOURCE_MISC_WINE_SRGB_VIEWS;
        d.Format = texture_storage_format(desc);
        d.SampleDesc = desc->SampleDesc;
        d.Usage = D3D11_USAGE_DEFAULT;
        d.BindFlags = texture_bind_flags(device, desc);
        hr = d3d11_texture_create(device, D3D11_RESOURCE_DIMENSION_TEXTURE2D, &d, &d.MiscFlags, out);
    }
    if (FAILED(hr))
    {
        WARN("Failed to create a texture: dimension %u, %I64ux%ux%u, mips %u, format %u, flags %#x, hr %#lx.\n",
                desc->Dimension, desc->Width, desc->Height, desc->DepthOrArraySize, desc->MipLevels,
                desc->Format, desc->Flags, hr);
        *out = NULL;
        return hr;
    }
    if (FAILED(hr = ID3D11Resource_SetPrivateData(*out, &GUID_WineD3D12GLViewCasting,
            sizeof(allow_view_casting), &allow_view_casting)))
    {
        ID3D11Resource_Release(*out);
        *out = NULL;
        return hr;
    }
    ++d3d12_gl_perf.textures_created;
    return S_OK;
}

/* Bind flags of a GPU buffer. Direct3D 12 buffers are used as vertex, index,
 * shader resource, stream output, copy and indirect argument buffers without
 * declaring it; constant buffer views copy into separate Direct3D 11
 * constant buffers, which cannot share a buffer with other uses. */
static UINT gpu_buffer_bind_flags(BOOL unordered_access)
{
    return D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER | D3D11_BIND_SHADER_RESOURCE
            | D3D11_BIND_STREAM_OUTPUT | (unordered_access ? D3D11_BIND_UNORDERED_ACCESS : 0);
}

static HRESULT create_gpu_buffer(struct d3d12_gl_device *device, UINT64 size, BOOL unordered_access, ID3D11Buffer **out)
{
    D3D11_BUFFER_DESC desc = {0};
    UINT64 width = (size + 255) & ~(UINT64)255;
    HRESULT hr;
    *out = NULL;
    if (width > 0xffffffffu) return E_OUTOFMEMORY;
    desc.ByteWidth = width;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = gpu_buffer_bind_flags(unordered_access);
    desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS | D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS;
    if (FAILED(hr = ID3D11Device_CreateBuffer(device->d3d11_device, &desc, NULL, out)))
    {
        /* Fall back to the uses every build of the layer below accepts. */
        desc.BindFlags &= ~D3D11_BIND_STREAM_OUTPUT;
        desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
        hr = ID3D11Device_CreateBuffer(device->d3d11_device, &desc, NULL, out);
    }
    if (SUCCEEDED(hr)) ++d3d12_gl_perf.buffers_created;
    return hr;
}

static HRESULT create_buffer_uav(struct d3d12_gl_device *device, ID3D11Buffer *buffer, UINT64 offset, UINT64 size,
        struct gl_view **out)
{
    D3D11_UNORDERED_ACCESS_VIEW_DESC desc = {0};
    desc.Format = DXGI_FORMAT_R32_TYPELESS;
    desc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    desc.Buffer.FirstElement = offset / 4;
    desc.Buffer.NumElements = max(1, size / 4);
    desc.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
    return d3d12_gl_view_create(device, D3D12_GL_VIEW_UAV, (ID3D11Resource *)buffer, &desc, sizeof(desc), NULL, 0.0f,
            out);
}

static HRESULT allocate_gpu_address(struct d3d12_gl_device *device, UINT64 size, UINT64 *address)
{
    UINT64 allocation;
    HRESULT hr = S_OK;
    if (size > ~(UINT64)0 - (D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT - 1)) return E_OUTOFMEMORY;
    allocation = (size + D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT - 1)
            & ~(UINT64)(D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT - 1);
    d3d12_gl_device_lock(device);
    if (!device->next_gpu_address) device->next_gpu_address = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    if (device->next_gpu_address > ~(UINT64)0 - allocation) hr = E_OUTOFMEMORY;
    else
    {
        *address = device->next_gpu_address;
        device->next_gpu_address += allocation;
    }
    d3d12_gl_device_unlock(device);
    return hr;
}

static struct gl_resource *resource_alloc(struct d3d12_gl_device *device, const D3D12_RESOURCE_DESC *desc)
{
    struct gl_resource *resource;
    if (!(resource = calloc(1, sizeof(*resource)))) return NULL;
    resource->ID3D12Resource_iface.lpVtbl = &resource_vtbl.resource;
    resource->refcount = 1;
    resource->device = device;
    resource->desc = *desc;
    if (desc->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) resource->desc.MipLevels = texture_mip_count(desc);
    ID3D12Device9_AddRef(&device->ID3D12Device_iface);
    return resource;
}

static HRESULT resource_return(struct gl_resource *resource, HRESULT hr, REFIID iid, void **out)
{
    void *object;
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

/* Creates the storage of a resource that owns it: committed and reserved resources. */
static HRESULT resource_init_storage(struct d3d12_gl_device *device, struct gl_resource *resource)
{
    const D3D12_RESOURCE_DESC *desc = &resource->desc;
    UINT64 allocation_size;
    HRESULT hr;
    if (desc->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
    {
        if (FAILED(hr = create_d3d11_texture(device, desc, &resource->texture))) return hr;
        if (texture_allocation_size(desc, &allocation_size)) d3d12_gl_perf.texture_bytes_created += allocation_size;
        if (retained_block_format(desc->Format)
                && !(resource->compressed = compressed_texture_create(subresource_count(desc))))
            return E_OUTOFMEMORY;
        return S_OK;
    }
    if (resource_cpu_visible(resource))
    {
        if (FAILED(hr = cpu_memory_init(&resource->own_memory, desc->Width,
                !!(desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)))) return hr;
        resource->memory = &resource->own_memory;
        resource->cpu = resource->own_memory.data;
    }
    else
    {
        if (FAILED(hr = create_gpu_buffer(device, desc->Width,
                !!(desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS), &resource->buffer))) return hr;
        resource->storage = buffer_storage_create(device, desc->Width);
        if ((desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
                && FAILED(hr = create_buffer_uav(device, resource->buffer, 0, desc->Width, &resource->uav))) return hr;
    }
    return allocate_gpu_address(device, desc->Width, &resource->gpu_address);
}

HRESULT d3d12_gl_resource_create(struct d3d12_gl_device *device, const D3D12_HEAP_PROPERTIES *properties,
        D3D12_HEAP_FLAGS flags, const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_STATES state,
        const D3D12_CLEAR_VALUE *clear, REFIID iid, void **out)
{
    struct gl_resource *resource;
    HRESULT hr;
    TRACE("device %p, properties %p, desc %p, state %#x.\n", device, properties, desc, state);
    if (out) *out = NULL;
    if (!properties || !desc) return E_INVALIDARG;
    if (!valid_heap_properties(device, properties)) return E_INVALIDARG;
    if (FAILED(hr = validate_resource_desc(device, desc, FALSE))) return hr;
    if (!valid_resource_state(state)) return E_INVALIDARG;
    if (state == D3D12_RESOURCE_STATE_RENDER_TARGET && !(desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET))
        return E_INVALIDARG;
    if (desc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && clear) return E_INVALIDARG;
    if (properties->Type == D3D12_HEAP_TYPE_UPLOAD || properties->Type == D3D12_HEAP_TYPE_READBACK)
    {
        if (desc->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER
                || (desc->Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)))
            return E_INVALIDARG;
        /* Upload memory stays in states the GPU reads; readback memory is written by copies. */
        if (properties->Type == D3D12_HEAP_TYPE_UPLOAD && (state & ~D3D12_RESOURCE_STATE_GENERIC_READ))
            return E_INVALIDARG;
        if (properties->Type == D3D12_HEAP_TYPE_READBACK && state != D3D12_RESOURCE_STATE_COPY_DEST
                && state != D3D12_RESOURCE_STATE_COMMON) return E_INVALIDARG;
    }
    if (!(resource = resource_alloc(device, desc))) return E_OUTOFMEMORY;
    resource->properties = *properties;
    if (!resource->properties.CreationNodeMask) resource->properties.CreationNodeMask = 1;
    if (!resource->properties.VisibleNodeMask) resource->properties.VisibleNodeMask = 1;
    resource->flags = flags;
    hr = resource_init_storage(device, resource);
    return resource_return(resource, hr, iid, out);
}

/* A reserved resource is created with storage behind every tile: tiles the
 * application never maps read as whatever was last written to them. */
HRESULT d3d12_gl_reserved_resource_create(struct d3d12_gl_device *device, const D3D12_RESOURCE_DESC *desc,
        D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE *clear, REFIID iid, void **out)
{
    struct gl_resource *resource;
    HRESULT hr;
    if (out) *out = NULL;
    if (FAILED(hr = validate_resource_desc(device, desc, TRUE))) return hr;
    if (!valid_resource_state(state)) return E_INVALIDARG;
    if (desc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && clear) return E_INVALIDARG;
    if (desc->SampleDesc.Count > 1) return E_INVALIDARG;
    if (!(resource = resource_alloc(device, desc))) return E_OUTOFMEMORY;
    resource->reserved = TRUE;
    resource->properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    hr = resource_init_storage(device, resource);
    return resource_return(resource, hr, iid, out);
}

/* Tiling of a resource in standard 64 KiB tiles. */
void d3d12_gl_resource_tiling(struct d3d12_gl_device *device, ID3D12Resource *iface, UINT *total_tiles,
        D3D12_PACKED_MIP_INFO *packed, D3D12_TILE_SHAPE *shape, UINT *tiling_count, UINT first_tiling,
        D3D12_SUBRESOURCE_TILING *tilings)
{
    struct gl_resource *resource = resource_from_iface(iface);
    const struct gl_format *format;
    UINT tile_w, tile_h, tile_d, mips, layers, standard, mip, layer, i, count, total = 0, packed_tiles = 0;
    UINT texel_bytes, w, h, d;
    if (!resource) return;
    if (is_buffer(resource))
    {
        UINT tiles = (resource->desc.Width + D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES - 1)
                / D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES;
        if (total_tiles) *total_tiles = tiles;
        if (packed) memset(packed, 0, sizeof(*packed));
        if (shape)
        {
            shape->WidthInTexels = D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES;
            shape->HeightInTexels = shape->DepthInTexels = 1;
        }
        if (tiling_count)
        {
            if (first_tiling >= 1) *tiling_count = 0;
            else if (*tiling_count && tilings)
            {
                tilings[0].WidthInTiles = tiles;
                tilings[0].HeightInTiles = tilings[0].DepthInTiles = 1;
                tilings[0].StartTileIndexInOverallResource = 0;
                *tiling_count = 1;
            }
        }
        return;
    }
    format = get_format(resource->desc.Format);
    texel_bytes = format->bytes;
    /* Standard tile shapes: 64 KiB of texels (or blocks). */
    if (resource->desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
    {
        switch (texel_bytes)
        {
            case 1: tile_w = 64; tile_h = 32; tile_d = 32; break;
            case 2: tile_w = 32; tile_h = 32; tile_d = 32; break;
            case 4: tile_w = 32; tile_h = 32; tile_d = 16; break;
            case 8: tile_w = 32; tile_h = 16; tile_d = 16; break;
            default: tile_w = 16; tile_h = 16; tile_d = 16; break;
        }
    }
    else
    {
        tile_d = 1;
        switch (texel_bytes)
        {
            case 1: tile_w = 256; tile_h = 256; break;
            case 2: tile_w = 256; tile_h = 128; break;
            case 4: tile_w = 128; tile_h = 128; break;
            case 8: tile_w = 128; tile_h = 64; break;
            default: tile_w = 64; tile_h = 64; break;
        }
    }
    tile_w *= format->block_width;
    tile_h *= format->block_height;
    mips = resource->desc.MipLevels;
    layers = desc_layers(&resource->desc);
    /* Mips at least one tile in each dimension are standard; the rest are packed. */
    for (standard = 0; standard < mips; ++standard)
    {
        if (mip_extent(resource->desc.Width, standard) < tile_w || mip_extent(resource->desc.Height, standard) < tile_h
                || mip_extent(desc_depth(&resource->desc), standard) < tile_d) break;
    }
    for (layer = 0; layer < layers; ++layer)
    {
        for (mip = 0; mip < standard; ++mip)
        {
            w = (mip_extent(resource->desc.Width, mip) + tile_w - 1) / tile_w;
            h = (mip_extent(resource->desc.Height, mip) + tile_h - 1) / tile_h;
            d = (mip_extent(desc_depth(&resource->desc), mip) + tile_d - 1) / tile_d;
            total += w * h * d;
        }
        if (standard < mips)
        {
            D3D12_RESOURCE_DESC tail = resource->desc;
            UINT64 bytes = 0, size;
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout;
            for (mip = standard; mip < mips; ++mip)
            {
                tail.DepthOrArraySize = resource->desc.DepthOrArraySize;
                d3d12_gl_footprints(&tail, mip, 1, 0, &layout, NULL, NULL, &size);
                bytes += size;
            }
            packed_tiles = (bytes + D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES - 1) / D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES;
            total += packed_tiles;
        }
    }
    if (total_tiles) *total_tiles = total;
    if (packed)
    {
        packed->NumStandardMips = standard;
        packed->NumPackedMips = mips - standard;
        packed->NumTilesForPackedMips = packed_tiles;
        packed->StartTileIndexInOverallResource = 0;
        if (standard < mips)
        {
            UINT start = 0;
            for (mip = 0; mip < standard; ++mip)
                start += ((mip_extent(resource->desc.Width, mip) + tile_w - 1) / tile_w)
                        * ((mip_extent(resource->desc.Height, mip) + tile_h - 1) / tile_h)
                        * ((mip_extent(desc_depth(&resource->desc), mip) + tile_d - 1) / tile_d);
            packed->StartTileIndexInOverallResource = start;
        }
    }
    if (shape)
    {
        shape->WidthInTexels = tile_w;
        shape->HeightInTexels = tile_h;
        shape->DepthInTexels = tile_d;
    }
    if (tiling_count)
    {
        UINT subresources = mips * layers, start = 0, per_layer = total / layers;
        count = 0;
        for (i = first_tiling; tilings && i < subresources && count < *tiling_count; ++i, ++count)
        {
            mip = i % mips;
            layer = i / mips;
            start = layer * per_layer;
            if (mip >= standard)
            {
                tilings[count].WidthInTiles = tilings[count].HeightInTiles = tilings[count].DepthInTiles = 0;
                tilings[count].StartTileIndexInOverallResource = ~0u;
                continue;
            }
            for (w = 0; w < mip; ++w)
                start += ((mip_extent(resource->desc.Width, w) + tile_w - 1) / tile_w)
                        * ((mip_extent(resource->desc.Height, w) + tile_h - 1) / tile_h)
                        * ((mip_extent(desc_depth(&resource->desc), w) + tile_d - 1) / tile_d);
            tilings[count].WidthInTiles = (mip_extent(resource->desc.Width, mip) + tile_w - 1) / tile_w;
            tilings[count].HeightInTiles = (mip_extent(resource->desc.Height, mip) + tile_h - 1) / tile_h;
            tilings[count].DepthInTiles = (mip_extent(desc_depth(&resource->desc), mip) + tile_d - 1) / tile_d;
            tilings[count].StartTileIndexInOverallResource = start;
        }
        if (tilings) *tiling_count = count;
        else if (first_tiling >= subresources) *tiling_count = 0;
    }
}

/* Texture data movement. Boxes are in texels of the subresource's level;
 * data is laid out in rows of blocks with the given pitches. A Direct3D 12
 * subresource index names a plane as well: depth-stencil formats keep depth
 * in plane 0 (four bytes a texel, R32_TYPELESS) and stencil in plane 1 (one
 * byte, R8_TYPELESS), while Direct3D 11 stores both in one texel. */

static UINT texture_plane(const struct gl_resource *texture, UINT subresource)
{
    return subresource / plane_subresource_count(&texture->desc);
}

static UINT texture_d3d11_subresource(const struct gl_resource *texture, UINT subresource)
{
    UINT index = subresource % plane_subresource_count(&texture->desc), mips = texture->desc.MipLevels;
    UINT d3d11_mips = d3d11_mip_count(&texture->desc);
    return min(index % mips, d3d11_mips - 1) + index / mips * d3d11_mips;
}

/* A staging texture whose level "*level" has the dimensions of the subresource's mip: a single level of
 * those dimensions, which may end in partial blocks (D3D11_RESOURCE_MISC_WINE_UNALIGNED_BLOCKS). */
static HRESULT create_staging_texture(struct d3d12_gl_device *device, const struct gl_resource *texture,
        UINT mip, ID3D11Resource **out, UINT *level)
{
    struct texture_block_geometry block;
    UINT width = mip_extent(texture->desc.Width, mip), height = mip_extent(texture->desc.Height, mip);
    UINT depth = mip_extent(desc_depth(&texture->desc), mip);
    UINT misc_flags = 0;
    texture_block_geometry(texture->desc.Format, &block);
    *level = 0;
    if (width % block.width || height % block.height) misc_flags = D3D11_RESOURCE_MISC_WINE_UNALIGNED_BLOCKS;
    if (texture->desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D)
    {
        D3D11_TEXTURE1D_DESC d = {0};
        d.Width = width;
        d.MipLevels = 1;
        d.ArraySize = 1;
        d.Format = texture->desc.Format;
        d.Usage = D3D11_USAGE_STAGING;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        return d3d11_texture_create(device, D3D11_RESOURCE_DIMENSION_TEXTURE1D, &d, &d.MiscFlags, out);
    }
    if (texture->desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
    {
        D3D11_TEXTURE3D_DESC d = {0};
        d.Width = width;
        d.Height = height;
        d.Depth = depth;
        d.MipLevels = 1;
        d.Format = texture->desc.Format;
        d.Usage = D3D11_USAGE_STAGING;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        d.MiscFlags = misc_flags;
        return d3d11_texture_create(device, D3D11_RESOURCE_DIMENSION_TEXTURE3D, &d, &d.MiscFlags, out);
    }
    else
    {
        D3D11_TEXTURE2D_DESC d = {0};
        d.Width = width;
        d.Height = height;
        d.MipLevels = 1;
        d.ArraySize = 1;
        d.Format = texture->desc.Format;
        d.SampleDesc.Count = 1;
        d.Usage = D3D11_USAGE_STAGING;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        d.MiscFlags = misc_flags;
        return d3d11_texture_create(device, D3D11_RESOURCE_DIMENSION_TEXTURE2D, &d, &d.MiscFlags, out);
    }
}

static void box_extent(DXGI_FORMAT format, const D3D12_BOX *box, UINT *rows, UINT64 *row_bytes)
{
    struct texture_block_geometry block;
    texture_block_geometry(format, &block);
    *rows = (box->bottom - box->top + block.height - 1) / block.height;
    *row_bytes = (UINT64)((box->right - box->left + block.width - 1) / block.width) * block.bytes;
}

/* Reads a box of a Direct3D 11 subresource in the texture's own format. */
static HRESULT d3d11_texture_read(struct d3d12_gl_device *device, struct gl_resource *texture, UINT d3d11_sub,
        const D3D12_BOX *box, BYTE *data, UINT64 row_pitch, UINT64 slice_pitch)
{
    struct texture_block_geometry block;
    D3D11_MAPPED_SUBRESOURCE mapped;
    ID3D11Resource *staging;
    UINT mip = d3d11_sub % d3d11_mip_count(&texture->desc), level, rows, row, slice;
    UINT64 row_bytes;
    const BYTE *source;
    HRESULT hr;
    if (texture->desc.SampleDesc.Count > 1) return E_INVALIDARG;
    ++d3d12_gl_perf.texture_readbacks;
    texture_block_geometry(texture->desc.Format, &block);
    box_extent(texture->desc.Format, box, &rows, &row_bytes);
    if (FAILED(hr = create_staging_texture(device, texture, mip, &staging, &level))) return hr;
    /* WineD3D copies 3D boxes that start past the first slice wrongly: 3D
     * subresources are staged whole. */
    if (texture->desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
        ID3D11DeviceContext_CopySubresourceRegion(device->d3d11_context, staging, level,
                0, 0, 0, texture->texture, d3d11_sub, NULL);
    else
        ID3D11DeviceContext_CopySubresourceRegion(device->d3d11_context, staging, level,
                box->left, box->top, box->front, texture->texture, d3d11_sub, (const D3D11_BOX *)box);
    hr = ID3D11DeviceContext_Map(device->d3d11_context, staging, level, D3D11_MAP_READ, 0, &mapped);
    if (SUCCEEDED(hr))
    {
        for (slice = 0; slice < box->back - box->front; ++slice)
        {
            source = (const BYTE *)mapped.pData + (SIZE_T)(box->front + slice) * mapped.DepthPitch
                    + (SIZE_T)(box->top / block.height) * mapped.RowPitch + (SIZE_T)(box->left / block.width) * block.bytes;
            for (row = 0; row < rows; ++row)
                memcpy(data + (SIZE_T)(slice * slice_pitch + row * row_pitch),
                        source + (SIZE_T)row * mapped.RowPitch, (SIZE_T)row_bytes);
        }
        ID3D11DeviceContext_Unmap(device->d3d11_context, staging, level);
    }
    ID3D11Resource_Release(staging);
    return hr;
}

/* A GPU write to CPU-visible memory reaches the CPU through a staging copy made in command order and read
 * once the GPU has passed it: when the next fence signal completes, or when the buffer is mapped. */
struct gl_readback
{
    struct gl_readback *next;
    struct d3d12_gl_device *device;
    ID3D11Buffer *staging;
    ID3D12Resource *resource;
    BYTE *cpu;
    SIZE_T size;
    /* A texture region instead: the staging texture's level, the box in it, and the destination layout. */
    ID3D11Resource *texture;
    UINT level, rows, block_width, block_height, block_bytes;
    D3D12_BOX box;
    UINT64 row_bytes, row_pitch, slice_pitch;
    /* Or work of its own, given the readback's CPU destination. */
    void (*callback)(void *context, BYTE *cpu);
    void *context;
};

/* A texture region bound for CPU-visible memory: copied into staging in command order, read once the GPU has passed the
 * copy (struct gl_readback). */
static HRESULT texture_read_deferred(struct d3d12_gl_device *device, struct gl_resource *texture, UINT d3d11_sub,
        const D3D12_BOX *box, struct gl_resource *destination, BYTE *data, UINT64 row_pitch, UINT64 slice_pitch)
{
    struct texture_block_geometry block;
    struct gl_readback *readback;
    ID3D11Resource *staging;
    UINT mip = d3d11_sub % d3d11_mip_count(&texture->desc), level, rows;
    UINT64 row_bytes;
    HRESULT hr;

    ++d3d12_gl_perf.texture_readbacks;
    texture_block_geometry(texture->desc.Format, &block);
    box_extent(texture->desc.Format, box, &rows, &row_bytes);
    if (!(readback = calloc(1, sizeof(*readback)))) return E_OUTOFMEMORY;
    if (FAILED(hr = create_staging_texture(device, texture, mip, &staging, &level)))
    {
        free(readback);
        return hr;
    }
    /* WineD3D copies 3D boxes that start past the first slice wrongly: 3D subresources are staged whole. */
    if (texture->desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
        ID3D11DeviceContext_CopySubresourceRegion(device->d3d11_context, staging, level,
                0, 0, 0, texture->texture, d3d11_sub, NULL);
    else
        ID3D11DeviceContext_CopySubresourceRegion(device->d3d11_context, staging, level,
                box->left, box->top, box->front, texture->texture, d3d11_sub, (const D3D11_BOX *)box);
    readback->device = device;
    readback->texture = staging;
    readback->level = level;
    readback->box = *box;
    readback->rows = rows;
    readback->row_bytes = row_bytes;
    readback->row_pitch = row_pitch;
    readback->slice_pitch = slice_pitch;
    readback->block_width = block.width;
    readback->block_height = block.height;
    readback->block_bytes = block.bytes;
    readback->cpu = data;
    readback->resource = &destination->ID3D12Resource_iface;
    ID3D12Resource_AddRef(readback->resource);
    readback->next = device->readbacks;
    device->readbacks = readback;
    return S_OK;
}

static HRESULT d3d11_texture_write(struct d3d12_gl_device *device, struct gl_resource *texture, UINT d3d11_sub,
        const D3D12_BOX *box, const BYTE *data, UINT64 row_pitch, UINT64 slice_pitch)
{
    UINT rows;
    UINT64 row_bytes;
    box_extent(texture->desc.Format, box, &rows, &row_bytes);
    ++d3d12_gl_perf.texture_uploads;
    d3d12_gl_perf.texture_upload_bytes += row_pitch * rows * (box->back - box->front);
    ID3D11DeviceContext_UpdateSubresource(device->d3d11_context, texture->texture, d3d11_sub,
            (const D3D11_BOX *)box, data, row_pitch, slice_pitch);
    return ID3D11Device_GetDeviceRemovedReason(device->d3d11_device);
}

/* Where a plane's bytes are in a Direct3D 11 depth-stencil texel. */
static void plane_layout(DXGI_FORMAT format, UINT plane, UINT *offset, UINT *size, UINT *texel)
{
    const struct gl_format *info = get_format(format);
    *texel = info->bytes;
    if (!plane) { *offset = 0; *size = 4; }
    else { *offset = info->bytes == 8 ? 4 : 3; *size = 1; }
}

static struct gl_compressed_subresource *retained_subresource(struct gl_resource *texture, UINT subresource)
{
    struct gl_compressed_subresource *retained;
    struct texture_block_geometry block;
    UINT mip = subresource % d3d11_mip_count(&texture->desc), padded_width, padded_height, rows, depth;
    UINT64 row_bytes, size;
    if (!texture->compressed || subresource >= texture->compressed->count) return NULL;
    retained = &texture->compressed->subresources[subresource];
    if (retained->data) return retained;
    texture_block_geometry(texture->desc.Format, &block);
    texture_block_extent(&block, mip_extent(texture->desc.Width, mip), mip_extent(texture->desc.Height, mip),
            &padded_width, &padded_height, &rows, &row_bytes);
    depth = mip_extent(desc_depth(&texture->desc), mip);
    size = row_bytes * rows * depth;
    if ((UINT64)(SIZE_T)size != size || !(retained->data = calloc(1, (SIZE_T)size))) return NULL;
    retained->row_bytes = row_bytes;
    retained->rows = rows;
    retained->depth = depth;
    return retained;
}

static HRESULT texture_read(struct d3d12_gl_device *device, struct gl_resource *texture, UINT subresource,
        const D3D12_BOX *box, BYTE *data, UINT64 row_pitch, UINT64 slice_pitch)
{
    struct gl_compressed_subresource *retained;
    struct texture_block_geometry block;
    UINT plane = texture_plane(texture, subresource), sub = texture_d3d11_subresource(texture, subresource);
    UINT rows, row, slice, x, offset, size, texel, width;
    UINT64 row_bytes, native_pitch;
    BYTE *native;
    HRESULT hr;
    if (texture->compressed)
    {
        if (!(retained = retained_subresource(texture, sub))) return E_OUTOFMEMORY;
        texture_block_geometry(texture->desc.Format, &block);
        box_extent(texture->desc.Format, box, &rows, &row_bytes);
        for (slice = 0; slice < box->back - box->front; ++slice)
            for (row = 0; row < rows; ++row)
                memcpy(data + (SIZE_T)(slice * slice_pitch + row * row_pitch),
                        retained->data + (SIZE_T)(((UINT64)(box->front + slice) * retained->rows + box->top / block.height + row)
                        * retained->row_bytes) + (SIZE_T)(box->left / block.width) * block.bytes, (SIZE_T)row_bytes);
        return S_OK;
    }
    if (format_plane_count(texture->desc.Format) == 1)
        return d3d11_texture_read(device, texture, sub, box, data, row_pitch, slice_pitch);
    plane_layout(texture->desc.Format, plane, &offset, &size, &texel);
    width = box->right - box->left;
    rows = box->bottom - box->top;
    native_pitch = (UINT64)width * texel;
    if (!(native = malloc((SIZE_T)(native_pitch * rows * (box->back - box->front))))) return E_OUTOFMEMORY;
    if (SUCCEEDED(hr = d3d11_texture_read(device, texture, sub, box, native, native_pitch, native_pitch * rows)))
    {
        for (slice = 0; slice < box->back - box->front; ++slice)
            for (row = 0; row < rows; ++row)
                for (x = 0; x < width; ++x)
                {
                    BYTE *dst = data + (SIZE_T)(slice * slice_pitch + row * row_pitch + x * (plane ? 1 : 4));
                    const BYTE *src = native + (SIZE_T)((slice * rows + row) * native_pitch + x * texel + offset);
                    memcpy(dst, src, size);
                    /* 24-bit depth leaves the stencil byte out of plane 0. */
                    if (!plane && texel == 4) dst[3] = 0;
                }
    }
    free(native);
    return hr;
}

static HRESULT texture_write(struct d3d12_gl_device *device, struct gl_resource *texture, UINT subresource,
        const D3D12_BOX *box, const BYTE *data, UINT64 row_pitch, UINT64 slice_pitch)
{
    struct gl_compressed_subresource *retained;
    struct texture_block_geometry block;
    UINT plane = texture_plane(texture, subresource), sub = texture_d3d11_subresource(texture, subresource);
    UINT rows, row, slice, x, offset, size, texel, width;
    UINT64 row_bytes, native_pitch;
    D3D12_BOX full;
    BYTE *native;
    HRESULT hr;
    if (texture->compressed)
    {
        if (!(retained = retained_subresource(texture, sub))) return E_OUTOFMEMORY;
        texture_block_geometry(texture->desc.Format, &block);
        box_extent(texture->desc.Format, box, &rows, &row_bytes);
        for (slice = 0; slice < box->back - box->front; ++slice)
            for (row = 0; row < rows; ++row)
                memcpy(retained->data + (SIZE_T)(((UINT64)(box->front + slice) * retained->rows + box->top / block.height + row)
                        * retained->row_bytes) + (SIZE_T)(box->left / block.width) * block.bytes,
                        data + (SIZE_T)(slice * slice_pitch + row * row_pitch), (SIZE_T)row_bytes);
        /* The decoded texture is rebuilt from whole blocks of the subresource. */
        subresource_full_box(texture, subresource, &full);
        return d3d11_texture_write(device, texture, sub, &full, retained->data, retained->row_bytes,
                retained->row_bytes * retained->rows);
    }
    if (format_plane_count(texture->desc.Format) == 1)
        return d3d11_texture_write(device, texture, sub, box, data, row_pitch, slice_pitch);
    plane_layout(texture->desc.Format, plane, &offset, &size, &texel);
    width = box->right - box->left;
    rows = box->bottom - box->top;
    native_pitch = (UINT64)width * texel;
    if (!(native = malloc((SIZE_T)(native_pitch * rows * (box->back - box->front))))) return E_OUTOFMEMORY;
    if (SUCCEEDED(hr = d3d11_texture_read(device, texture, sub, box, native, native_pitch, native_pitch * rows)))
    {
        for (slice = 0; slice < box->back - box->front; ++slice)
            for (row = 0; row < rows; ++row)
                for (x = 0; x < width; ++x)
                    memcpy(native + (SIZE_T)((slice * rows + row) * native_pitch + x * texel + offset),
                            data + (SIZE_T)(slice * slice_pitch + row * row_pitch + x * (plane ? 1 : 4)),
                            !plane && texel == 4 ? 3 : size);
        hr = d3d11_texture_write(device, texture, sub, box, native, native_pitch, native_pitch * rows);
    }
    free(native);
    return hr;
}

/* Buffer bytes, whichever memory holds them. GPU buffers are read from the
 * GPU, not the CPU-side cache: copies see every GPU write. */
static HRESULT buffer_read(struct d3d12_gl_device *device, struct gl_resource *buffer, UINT64 offset, UINT64 size,
        void *out)
{
    struct d3d12_gl_buffer_reference reference = {0};
    if (buffer->cpu)
    {
        memcpy(out, buffer->cpu + (SIZE_T)offset, (SIZE_T)size);
        return S_OK;
    }
    reference.owner = (IUnknown *)&buffer->ID3D12Resource_iface;
    reference.buffer = buffer->buffer;
    reference.offset = buffer->buffer_offset;
    reference.size = buffer->desc.Width;
    return d3d12_gl_buffer_reference_read(device, &reference, offset, size, out);
}

static HRESULT buffer_write(struct d3d12_gl_device *device, struct gl_resource *buffer, UINT64 offset, UINT64 size,
        const void *data)
{
    D3D11_BOX box = {0, 0, 0, 0, 1, 1};
    if (!size) return S_OK;
    if (buffer->cpu)
    {
        cpu_memory_write(device, buffer->memory, buffer->buffer_offset + offset, data, size);
        return S_OK;
    }
    buffer_cache_invalidate(buffer->storage, buffer->buffer_offset + offset, size);
    box.left = buffer->buffer_offset + offset;
    box.right = box.left + size;
    ID3D11DeviceContext_UpdateSubresource(device->d3d11_context, (ID3D11Resource *)buffer->buffer, 0, &box, data, 0, 0);
    return ID3D11Device_GetDeviceRemovedReason(device->d3d11_device);
}

/* Where a copy location's texture subresource is, and its format. */
static BOOL location_subresource(const struct gl_resource *texture, UINT subresource, DXGI_FORMAT *format)
{
    UINT planes = format_plane_count(texture->desc.Format);
    if (subresource >= subresource_count(&texture->desc)) return FALSE;
    if (planes == 1) *format = texture->desc.Format;
    else *format = texture_plane(texture, subresource) ? DXGI_FORMAT_R8_TYPELESS : DXGI_FORMAT_R32_TYPELESS;
    return TRUE;
}

static BOOL footprint_format_compatible(DXGI_FORMAT footprint, DXGI_FORMAT plane_format, DXGI_FORMAT texture_format)
{
    const struct gl_format *a = get_format(footprint), *b = get_format(plane_format);
    if (footprint == plane_format || footprint == texture_format) return TRUE;
    if (!a || !b) return FALSE;
    if (a->typeless == b->typeless) return TRUE;
    return a->bytes == b->bytes && a->block_width == b->block_width && a->block_height == b->block_height
            && format_plane_count(texture_format) > 1;
}

struct copy_region
{
    struct gl_resource *dst, *src;
    UINT dst_sub, src_sub;
    DXGI_FORMAT dst_format, src_format;
    const D3D12_PLACED_SUBRESOURCE_FOOTPRINT *footprint;
    D3D12_BOX src_box, dst_box;
};

/* Fills "region" from CopyTextureRegion's arguments, checking them. */
static HRESULT copy_region_init(struct d3d12_gl_device *device, const D3D12_TEXTURE_COPY_LOCATION *dst,
        UINT x, UINT y, UINT z, const D3D12_TEXTURE_COPY_LOCATION *src, const D3D12_BOX *box,
        struct copy_region *region)
{
    const struct gl_format *src_info, *dst_info;
    const D3D12_SUBRESOURCE_FOOTPRINT *f;
    UINT width, height, depth, mip, columns, rows;
    D3D12_BOX limit, logical;
    UINT64 end;
    memset(region, 0, sizeof(*region));
    if (!dst || !src || !(region->dst = resource_from_iface(dst->pResource))
            || !(region->src = resource_from_iface(src->pResource))
            || region->dst->device != device || region->src->device != device) return E_INVALIDARG;
    if (dst->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT && src->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT)
        return E_INVALIDARG;
    if (dst->Type != D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT && dst->Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX)
        return E_INVALIDARG;
    if (src->Type != D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT && src->Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX)
        return E_INVALIDARG;
    if (dst->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT)
    {
        if (!is_buffer(region->dst)) return E_INVALIDARG;
        region->footprint = &dst->PlacedFootprint;
    }
    else
    {
        if (is_buffer(region->dst) || !location_subresource(region->dst, dst->SubresourceIndex, &region->dst_format))
            return E_INVALIDARG;
        region->dst_sub = dst->SubresourceIndex;
    }
    if (src->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT)
    {
        if (!is_buffer(region->src)) return E_INVALIDARG;
        region->footprint = &src->PlacedFootprint;
    }
    else
    {
        if (is_buffer(region->src) || !location_subresource(region->src, src->SubresourceIndex, &region->src_format))
            return E_INVALIDARG;
        region->src_sub = src->SubresourceIndex;
    }
    if ((f = region->footprint ? &region->footprint->Footprint : NULL))
    {
        const struct gl_resource *buffer = src->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT ? region->src : region->dst;
        const struct gl_resource *texture = buffer == region->src ? region->dst : region->src;
        DXGI_FORMAT plane_format = buffer == region->src ? region->dst_format : region->src_format;
        if (region->footprint->Offset % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT
                || f->RowPitch % D3D12_TEXTURE_DATA_PITCH_ALIGNMENT || !f->Width || !f->Height || !f->Depth
                || !footprint_format_compatible(f->Format, plane_format, texture->desc.Format)) return E_INVALIDARG;
        if (texture->desc.SampleDesc.Count > 1) return E_INVALIDARG;
        if (buffer == region->src) region->src_format = f->Format;
        else region->dst_format = f->Format;
        src_info = get_format(f->Format);
        columns = (f->Width + src_info->block_width - 1) / src_info->block_width;
        rows = (f->Height + src_info->block_height - 1) / src_info->block_height;
        if ((UINT64)columns * src_info->bytes > f->RowPitch) return E_INVALIDARG;
        end = region->footprint->Offset + (UINT64)f->RowPitch * rows * (f->Depth - 1)
                + (UINT64)f->RowPitch * (rows - 1) + (UINT64)columns * src_info->bytes;
        if (end > buffer->desc.Width) return E_INVALIDARG;
    }
    /* The source box, defaulting to the whole source. A box of a block-compressed level ends at the
     * level's edge or at the edge of its last whole block. */
    if (src->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT)
    {
        limit.left = limit.top = limit.front = 0;
        limit.right = f->Width;
        limit.bottom = f->Height;
        limit.back = f->Depth;
        logical = limit;
    }
    else
    {
        subresource_full_box(region->src, region->src_sub, &limit);
        logical = limit;
        if (!(src_info = get_format(region->src_format))) return E_INVALIDARG;
        if (src_info->block_width > 1)
        {
            limit.right = (limit.right + src_info->block_width - 1) & ~(src_info->block_width - 1);
            limit.bottom = (limit.bottom + src_info->block_height - 1) & ~(src_info->block_height - 1);
        }
    }
    if (box)
    {
        if (box->left >= box->right || box->top >= box->bottom || box->front >= box->back)
        {
            region->src_box = *box;
            region->src_box.right = region->src_box.left;
            return S_OK;
        }
        if (box->right > limit.right || box->bottom > limit.bottom || box->back > limit.back) return E_INVALIDARG;
        region->src_box = *box;
    }
    else region->src_box = limit;
    src_info = get_format(region->src_format);
    dst_info = get_format(region->dst_format);
    if (!src_info || !dst_info) return E_INVALIDARG;
    if (region->src_box.left % src_info->block_width || region->src_box.top % src_info->block_height
            || ((region->src_box.right % src_info->block_width) && region->src_box.right != logical.right)
            || ((region->src_box.bottom % src_info->block_height) && region->src_box.bottom != logical.bottom))
        return E_INVALIDARG;
    /* The destination region, in destination texels: blocks map to blocks. */
    width = (region->src_box.right - region->src_box.left + src_info->block_width - 1) / src_info->block_width
            * dst_info->block_width;
    height = (region->src_box.bottom - region->src_box.top + src_info->block_height - 1) / src_info->block_height
            * dst_info->block_height;
    depth = region->src_box.back - region->src_box.front;
    if (src_info->block_width == dst_info->block_width && src_info->block_height == dst_info->block_height)
    {
        width = region->src_box.right - region->src_box.left;
        height = region->src_box.bottom - region->src_box.top;
    }
    if (src->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX)
    {
        subresource_full_box(region->src, region->src_sub, &limit);
        region->src_box.right = min(region->src_box.right, limit.right);
        region->src_box.bottom = min(region->src_box.bottom, limit.bottom);
    }
    if (dst->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT)
    {
        limit.left = limit.top = limit.front = 0;
        limit.right = region->footprint->Footprint.Width;
        limit.bottom = region->footprint->Footprint.Height;
        limit.back = region->footprint->Footprint.Depth;
    }
    else
    {
        subresource_full_box(region->dst, region->dst_sub, &limit);
        if (dst_info->block_width > 1)
        {
            mip = region->dst_sub % region->dst->desc.MipLevels;
            limit.right = (mip_extent(region->dst->desc.Width, mip) + dst_info->block_width - 1)
                    / dst_info->block_width * dst_info->block_width;
            limit.bottom = (mip_extent(region->dst->desc.Height, mip) + dst_info->block_height - 1)
                    / dst_info->block_height * dst_info->block_height;
        }
    }
    if (x % dst_info->block_width || y % dst_info->block_height) return E_INVALIDARG;
    if (x > limit.right || width > limit.right - x || y > limit.bottom || height > limit.bottom - y
            || z > limit.back || depth > limit.back - z) return E_INVALIDARG;
    region->dst_box.left = x;
    region->dst_box.top = y;
    region->dst_box.front = z;
    region->dst_box.right = x + width;
    region->dst_box.bottom = y + height;
    region->dst_box.back = z + depth;
    if (dst->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX)
    {
        /* Partial blocks are named by the level's edge. */
        subresource_full_box(region->dst, region->dst_sub, &limit);
        region->dst_box.right = min(region->dst_box.right, limit.right);
        region->dst_box.bottom = min(region->dst_box.bottom, limit.bottom);
    }
    if (src->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX && dst->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX)
    {
        if (!formats_copy_compatible(region->src_format, region->dst_format)
                && !(format_plane_count(region->src->desc.Format) > 1 && region->src_format == region->dst_format))
            return E_INVALIDARG;
        if (region->src->desc.SampleDesc.Count != region->dst->desc.SampleDesc.Count) return E_INVALIDARG;
    }
    return S_OK;
}

HRESULT d3d12_gl_validate_copy_texture(struct d3d12_gl_device *device, const D3D12_TEXTURE_COPY_LOCATION *dst,
        UINT x, UINT y, UINT z, const D3D12_TEXTURE_COPY_LOCATION *src, const D3D12_BOX *box)
{
    struct copy_region region;
    HRESULT hr = copy_region_init(device, dst, x, y, z, src, box, &region);
    if (FAILED(hr))
    {
        D3D12_RESOURCE_DESC resource_desc;
        WARN("Invalid texture copy, hr %#lx: dst %p type %u sub %u at %u,%u,%u; "
                "src %p type %u sub %u; box %s.\n", hr,
                dst ? dst->pResource : NULL, dst ? dst->Type : 0,
                dst && dst->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX ? dst->SubresourceIndex : 0,
                x, y, z, src ? src->pResource : NULL, src ? src->Type : 0,
                src && src->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX ? src->SubresourceIndex : 0,
                box ? wine_dbg_sprintf("%u,%u,%u-%u,%u,%u", box->left, box->top, box->front,
                box->right, box->bottom, box->back) : "full");
        if (dst && dst->pResource)
        {
            resource_desc = ID3D12Resource_GetDesc(dst->pResource);
            WARN("Destination resource dimension %u, %I64ux%u, layers %u, mips %u, format %u, samples %u.\n",
                    resource_desc.Dimension, resource_desc.Width, resource_desc.Height,
                    resource_desc.DepthOrArraySize, resource_desc.MipLevels, resource_desc.Format,
                    resource_desc.SampleDesc.Count);
        }
        if (src && src->pResource)
        {
            resource_desc = ID3D12Resource_GetDesc(src->pResource);
            WARN("Source resource dimension %u, %I64ux%u, layers %u, mips %u, format %u, samples %u.\n",
                    resource_desc.Dimension, resource_desc.Width, resource_desc.Height,
                    resource_desc.DepthOrArraySize, resource_desc.MipLevels, resource_desc.Format,
                    resource_desc.SampleDesc.Count);
        }
        if (dst && dst->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT)
            WARN("Destination footprint offset %#I64x, format %u, %ux%ux%u, pitch %u.\n",
                    dst->PlacedFootprint.Offset, dst->PlacedFootprint.Footprint.Format,
                    dst->PlacedFootprint.Footprint.Width, dst->PlacedFootprint.Footprint.Height,
                    dst->PlacedFootprint.Footprint.Depth, dst->PlacedFootprint.Footprint.RowPitch);
        if (src && src->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT)
            WARN("Source footprint offset %#I64x, format %u, %ux%ux%u, pitch %u.\n",
                    src->PlacedFootprint.Offset, src->PlacedFootprint.Footprint.Format,
                    src->PlacedFootprint.Footprint.Width, src->PlacedFootprint.Footprint.Height,
                    src->PlacedFootprint.Footprint.Depth, src->PlacedFootprint.Footprint.RowPitch);
    }
    return hr;
}

static UINT64 box_bytes(DXGI_FORMAT format, const D3D12_BOX *box, UINT64 *row_pitch, UINT64 *slice_pitch)
{
    UINT rows;
    UINT64 row_bytes;
    box_extent(format, box, &rows, &row_bytes);
    *row_pitch = row_bytes;
    *slice_pitch = row_bytes * rows;
    return *slice_pitch * (box->back - box->front);
}

/* Whether Direct3D 11 copies the region between the two textures itself. */
static BOOL native_texture_copy(const struct copy_region *region)
{
    const struct gl_format *src = get_format(region->src->desc.Format), *dst = get_format(region->dst->desc.Format);
    if (region->src->compressed || region->dst->compressed) return FALSE;
    if (format_plane_count(region->src->desc.Format) > 1 && (texture_plane(region->src, region->src_sub)
            || texture_plane(region->dst, region->dst_sub))) return FALSE;
    if (src->typeless != dst->typeless) return FALSE;
    if (format_compressed(src)
            && (region->src_box.right - region->src_box.left != region->dst_box.right - region->dst_box.left
            || region->src_box.bottom - region->src_box.top != region->dst_box.bottom - region->dst_box.top))
        return FALSE;
    /* Depth and colour textures are different kinds of GL objects. */
    if (!!(src->flags & FORMAT_DEPTH) != !!(dst->flags & FORMAT_DEPTH)
            || !!resource_depth_storage(&region->src->desc) != !!resource_depth_storage(&region->dst->desc)) return FALSE;
    if (region->src == region->dst && texture_d3d11_subresource(region->src, region->src_sub)
            == texture_d3d11_subresource(region->dst, region->dst_sub)) return FALSE;
    return TRUE;
}

static HRESULT copy_texture_region(struct d3d12_gl_device *device, struct copy_region *region)
{
    const D3D12_PLACED_SUBRESOURCE_FOOTPRINT *footprint = region->footprint;
    const struct gl_format *info;
    UINT64 row_pitch, slice_pitch, size, offset, span;
    UINT rows;
    UINT64 row_bytes;
    BYTE *data, *span_data;
    HRESULT hr;
    if (region->src_box.left >= region->src_box.right) return S_OK;
    if (!footprint)
    {
        if (native_texture_copy(region))
        {
            ++d3d12_gl_perf.resource_copies;
            ID3D11DeviceContext_CopySubresourceRegion(device->d3d11_context, region->dst->texture,
                    texture_d3d11_subresource(region->dst, region->dst_sub), region->dst_box.left, region->dst_box.top,
                    region->dst_box.front, region->src->texture, texture_d3d11_subresource(region->src, region->src_sub),
                    (const D3D11_BOX *)&region->src_box);
            return ID3D11Device_GetDeviceRemovedReason(device->d3d11_device);
        }
        size = box_bytes(region->src_format, &region->src_box, &row_pitch, &slice_pitch);
        if ((UINT64)(SIZE_T)size != size || !(data = malloc((SIZE_T)size))) return E_OUTOFMEMORY;
        if (SUCCEEDED(hr = texture_read(device, region->src, region->src_sub, &region->src_box, data, row_pitch, slice_pitch)))
            hr = texture_write(device, region->dst, region->dst_sub, &region->dst_box, data, row_pitch, slice_pitch);
        free(data);
        return hr;
    }
    info = get_format(footprint->Footprint.Format);
    row_pitch = footprint->Footprint.RowPitch;
    slice_pitch = row_pitch * ((footprint->Footprint.Height + info->block_height - 1) / info->block_height);
    if (is_buffer(region->src))
    {
        /* Buffer to texture: the source box selects bytes of the footprint. */
        offset = footprint->Offset + region->src_box.front * slice_pitch
                + (UINT64)(region->src_box.top / info->block_height) * row_pitch
                + (UINT64)(region->src_box.left / info->block_width) * info->bytes;
        box_extent(footprint->Footprint.Format, &region->src_box, &rows, &row_bytes);
        span = (UINT64)(region->src_box.back - region->src_box.front - 1) * slice_pitch
                + (UINT64)(rows - 1) * row_pitch + row_bytes;
        if (region->src->cpu)
            return texture_write(device, region->dst, region->dst_sub, &region->dst_box,
                    region->src->cpu + (SIZE_T)offset, row_pitch, slice_pitch);
        if ((UINT64)(SIZE_T)span != span || !(data = malloc((SIZE_T)span))) return E_OUTOFMEMORY;
        if (SUCCEEDED(hr = buffer_read(device, region->src, offset, span, data)))
            hr = texture_write(device, region->dst, region->dst_sub, &region->dst_box, data, row_pitch, slice_pitch);
        free(data);
        return hr;
    }
    /* Texture to buffer: the region lands at the destination offset in the footprint. */
    offset = footprint->Offset + region->dst_box.front * slice_pitch
            + (UINT64)(region->dst_box.top / info->block_height) * row_pitch
            + (UINT64)(region->dst_box.left / info->block_width) * info->bytes;
    box_extent(footprint->Footprint.Format, &region->dst_box, &rows, &row_bytes);
    span = (UINT64)(region->dst_box.back - region->dst_box.front - 1) * slice_pitch
            + (UINT64)(rows - 1) * row_pitch + row_bytes;
    if (region->dst->cpu && !region->src->compressed && format_plane_count(region->src->desc.Format) == 1
            && region->src->desc.SampleDesc.Count == 1 && !region->dst->memory->buffer
            && SUCCEEDED(texture_read_deferred(device, region->src, texture_d3d11_subresource(region->src, region->src_sub),
            &region->src_box, region->dst, region->dst->cpu + (SIZE_T)offset, row_pitch, slice_pitch)))
        return S_OK;
    if (region->dst->cpu)
    {
        hr = texture_read(device, region->src, region->src_sub, &region->src_box,
                region->dst->cpu + (SIZE_T)offset, row_pitch, slice_pitch);
        if (SUCCEEDED(hr) && region->dst->memory->buffer)
            cpu_memory_write(device, region->dst->memory, region->dst->buffer_offset + offset,
                    region->dst->cpu + (SIZE_T)offset, span);
        return hr;
    }
    if ((UINT64)(SIZE_T)span != span || !(span_data = malloc((SIZE_T)span))) return E_OUTOFMEMORY;
    /* Bytes between the rows keep their contents. */
    if (row_bytes != row_pitch || rows * row_pitch != slice_pitch)
        hr = buffer_read(device, region->dst, offset, span, span_data);
    else hr = S_OK;
    if (SUCCEEDED(hr)) hr = texture_read(device, region->src, region->src_sub, &region->src_box,
            span_data, row_pitch, slice_pitch);
    if (SUCCEEDED(hr)) hr = buffer_write(device, region->dst, offset, span, span_data);
    free(span_data);
    return hr;
}

HRESULT d3d12_gl_copy_texture(struct d3d12_gl_device *device, const D3D12_TEXTURE_COPY_LOCATION *dst,
        UINT x, UINT y, UINT z, const D3D12_TEXTURE_COPY_LOCATION *src, const D3D12_BOX *box)
{
    struct copy_region region;
    HRESULT hr;
    if (FAILED(hr = copy_region_init(device, dst, x, y, z, src, box, &region))) return hr;
    d3d12_gl_device_lock(device);
    hr = copy_texture_region(device, &region);
    d3d12_gl_device_unlock(device);
    return hr;
}

HRESULT d3d12_gl_transition_resource(struct d3d12_gl_device *device,
        const D3D12_RESOURCE_TRANSITION_BARRIER *barrier, BOOL execute)
{
    struct gl_resource *resource;
    if (!barrier || !(resource = resource_from_iface(barrier->pResource)) || resource->device != device
            || (barrier->Subresource != D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES
            && barrier->Subresource >= subresource_count(&resource->desc)))
        return E_INVALIDARG;
    if (!valid_resource_state(barrier->StateBefore) || !valid_resource_state(barrier->StateAfter)) return E_INVALIDARG;
    /* The synchronous D3D11 context owns hazard transitions in this backend. */
    return S_OK;
}

HRESULT d3d12_gl_validate_copy_buffer(struct d3d12_gl_device *device, ID3D12Resource *dst, UINT64 dst_offset,
        ID3D12Resource *src, UINT64 src_offset, UINT64 size)
{
    struct gl_resource *d = resource_from_iface(dst), *s = resource_from_iface(src);
    if (!d || !s || d->device != device || s->device != device || !is_buffer(d) || !is_buffer(s)) return E_INVALIDARG;
    if (dst_offset > d->desc.Width || size > d->desc.Width - dst_offset
            || src_offset > s->desc.Width || size > s->desc.Width - src_offset) return E_INVALIDARG;
    if (d == s && size && dst_offset < src_offset + size && src_offset < dst_offset + size) return E_INVALIDARG;
    return S_OK;
}

static HRESULT readback_defer(struct d3d12_gl_device *device, ID3D11Buffer *staging, struct gl_resource *resource,
        BYTE *cpu, UINT64 size);
static HRESULT execute_buffer_copy(struct d3d12_gl_device *device, struct gl_resource *d, UINT64 dst_offset,
        struct gl_resource *s, UINT64 src_offset, UINT64 size)
{
    D3D11_BUFFER_DESC desc = {0};
    D3D11_BOX box = {0};
    struct gl_view *null_uav = NULL;
    ID3D11Buffer *staging;
    BYTE *data;
    HRESULT hr;
    box.bottom = box.back = 1;
    if (s->cpu) return buffer_write(device, d, dst_offset, size, s->cpu + (SIZE_T)src_offset);
    if (d->cpu && s->buffer)
    {
        /* A GPU buffer copied into CPU-visible memory: the copy runs on the GPU, into the destination's
         * Direct3D 11 copy if it has one and into a staging buffer whose contents reach the CPU once the
         * GPU has passed the copy (readback_defer()). */
        box.left = s->buffer_offset + src_offset;
        box.right = box.left + size;
        if (d->memory->buffer)
        {
            cpu_memory_shadow_drop(d->memory, d->buffer_offset + dst_offset, d->buffer_offset + dst_offset + size);
            ID3D11DeviceContext_CopySubresourceRegion(device->d3d11_context, (ID3D11Resource *)d->memory->buffer,
                    0, d->buffer_offset + dst_offset, 0, 0, (ID3D11Resource *)s->buffer, 0, &box);
        }
        desc.ByteWidth = size;
        desc.Usage = D3D11_USAGE_STAGING;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (SUCCEEDED(hr = ID3D11Device_CreateBuffer(device->d3d11_device, &desc, NULL, &staging)))
        {
            ID3D11DeviceContext_CopySubresourceRegion(device->d3d11_context, (ID3D11Resource *)staging,
                    0, 0, 0, 0, (ID3D11Resource *)s->buffer, 0, &box);
            hr = readback_defer(device, staging, d, d->cpu + (SIZE_T)dst_offset, size);
            ID3D11Buffer_Release(staging);
            return hr;
        }
    }
    if (d->cpu)
    {
        if (SUCCEEDED(hr = buffer_read(device, s, src_offset, size, d->cpu + (SIZE_T)dst_offset))
                && d->memory->buffer)
            cpu_memory_write(device, d->memory, d->buffer_offset + dst_offset, d->cpu + (SIZE_T)dst_offset, size);
        return hr;
    }
    d3d12_gl_set_compute_uavs(device, 0, 1, &null_uav, NULL);
    box.left = s->buffer_offset + src_offset;
    box.right = box.left + size;
    if (d->buffer == s->buffer)
    {
        /* WineD3D rejects a copy within the same resource/subresource,
         * even when ranges do not overlap. Preserve shared-heap storage
         * with a temporary GPU allocation instead of dropping the copy. */
        desc.ByteWidth = size;
        desc.Usage = D3D11_USAGE_DEFAULT;
        if (FAILED(hr = ID3D11Device_CreateBuffer(device->d3d11_device, &desc, NULL, &staging)))
        {
            if (!(data = malloc((SIZE_T)size))) return E_OUTOFMEMORY;
            if (SUCCEEDED(hr = buffer_read(device, s, src_offset, size, data)))
                hr = buffer_write(device, d, dst_offset, size, data);
            free(data);
            return hr;
        }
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
    d3d12_gl_device_lock(device);
    if (d->storage && s->storage)
        snapshot = buffer_cache_snapshot(s->storage, s->buffer_offset + src_offset, size);
    buffer_cache_invalidate(d->storage, d->buffer_offset + dst_offset, size);
    hr = execute_buffer_copy(device, d, dst_offset, s, src_offset, size);
    if (SUCCEEDED(hr) && d->storage)
    {
        if (s->cpu) buffer_cache_store(d->storage, d->buffer_offset + dst_offset, size, s->cpu + (SIZE_T)src_offset);
        else if (snapshot) buffer_cache_store(d->storage, d->buffer_offset + dst_offset, size, snapshot);
    }
    free(snapshot);
    d3d12_gl_device_unlock(device);
    return hr;
}

HRESULT d3d12_gl_copy_resource(struct d3d12_gl_device *device, ID3D12Resource *dst, ID3D12Resource *src, BOOL execute)
{
    struct gl_resource *d = resource_from_iface(dst), *s = resource_from_iface(src);
    struct copy_region region;
    UINT i, count;
    HRESULT hr = S_OK;
    if (!d || !s || d->device != device || s->device != device || d == s) return E_INVALIDARG;
    if (d->desc.Dimension != s->desc.Dimension) return E_INVALIDARG;
    if (is_buffer(d))
    {
        if (d->desc.Width != s->desc.Width) return E_INVALIDARG;
        return execute ? d3d12_gl_copy_buffer(device, dst, 0, src, 0, s->desc.Width)
                : d3d12_gl_validate_copy_buffer(device, dst, 0, src, 0, s->desc.Width);
    }
    if (d->desc.Width != s->desc.Width || d->desc.Height != s->desc.Height
            || d->desc.DepthOrArraySize != s->desc.DepthOrArraySize || d->desc.MipLevels != s->desc.MipLevels
            || d->desc.SampleDesc.Count != s->desc.SampleDesc.Count
            || !formats_copy_compatible(d->desc.Format, s->desc.Format)) return E_INVALIDARG;
    if (!execute) return S_OK;
    d3d12_gl_device_lock(device);
    if (!d->compressed && !s->compressed && get_format(d->desc.Format)->typeless == get_format(s->desc.Format)->typeless
            && !!resource_depth_storage(&d->desc) == !!resource_depth_storage(&s->desc))
    {
        ++d3d12_gl_perf.resource_copies;
        ID3D11DeviceContext_CopyResource(device->d3d11_context, d->texture, s->texture);
        hr = ID3D11Device_GetDeviceRemovedReason(device->d3d11_device);
    }
    else
    {
        count = plane_subresource_count(&s->desc);
        for (i = 0; i < count && SUCCEEDED(hr); ++i)
        {
            memset(&region, 0, sizeof(region));
            region.dst = d;
            region.src = s;
            region.dst_sub = region.src_sub = i;
            region.dst_format = d->desc.Format;
            region.src_format = s->desc.Format;
            subresource_full_box(s, i, &region.src_box);
            subresource_full_box(d, i, &region.dst_box);
            hr = copy_texture_region(device, &region);
        }
    }
    d3d12_gl_device_unlock(device);
    return hr;
}

/* ResolveSubresource: a multisampled subresource averaged into a single-sampled one of the same size, in
 * "format", which both resources' formats must be or be the typeless format of. */
HRESULT d3d12_gl_resolve_subresource(struct d3d12_gl_device *device, ID3D12Resource *dst, UINT dst_sub,
        ID3D12Resource *src, UINT src_sub, DXGI_FORMAT format, BOOL execute)
{
    struct gl_resource *d = resource_from_iface(dst), *s = resource_from_iface(src);
    UINT d_mip, s_mip;
    if (!d || !s || d->device != device || s->device != device || !d->texture || !s->texture) return E_INVALIDARG;
    if (s->desc.SampleDesc.Count <= 1 || d->desc.SampleDesc.Count != 1) return E_INVALIDARG;
    if (dst_sub >= d->desc.MipLevels * desc_layers(&d->desc) || src_sub >= s->desc.DepthOrArraySize)
        return E_INVALIDARG;
    d_mip = dst_sub % d->desc.MipLevels;
    s_mip = 0;
    if (mip_extent(d->desc.Width, d_mip) != mip_extent(s->desc.Width, s_mip)
            || mip_extent(d->desc.Height, d_mip) != mip_extent(s->desc.Height, s_mip)) return E_INVALIDARG;
    if (d->compressed || s->compressed) return E_INVALIDARG;
    if (!execute) return S_OK;
    ID3D11DeviceContext_ResolveSubresource(device->d3d11_context, d->texture, texture_d3d11_subresource(d, dst_sub),
            s->texture, src_sub, format);
    return ID3D11Device_GetDeviceRemovedReason(device->d3d11_device);
}

/* ResolveSubresourceRegion(): an average of the whole source is a ResolveSubresource() into the destination
 * itself, or into a scratch texture of the device copied from there; minimums and maximums are draws that read
 * each sample of the source and write the destination, or a scratch texture copied from there, in a Direct3D 11
 * context state of their own. */
struct gl_resolve_scratch
{
    struct gl_resolve_scratch *next;
    DXGI_FORMAT format;
    UINT width, height, bind_flags;
    ID3D11Texture2D *texture;
};

enum gl_resolve_kind
{
    GL_RESOLVE_FLOAT, GL_RESOLVE_UINT, GL_RESOLVE_SINT, GL_RESOLVE_DEPTH, GL_RESOLVE_KIND_COUNT,
};

struct gl_resolve
{
    struct gl_resolve_scratch *scratch;
    UINT scratch_count;
    ID3DDeviceContextState *state;
    ID3D11VertexShader *vs;
    ID3D11PixelShader *ps[GL_RESOLVE_KIND_COUNT][2][2];
    struct gl_state *depth_write, *depth_off, *rasterizer;
    ID3D11Buffer *constants;
};

void d3d12_gl_resolve_destroy(struct d3d12_gl_device *device)
{
    struct gl_resolve *resolve = device->resolve;
    struct gl_resolve_scratch *scratch;
    UINT i, j, k;

    if (!resolve) return;
    while ((scratch = resolve->scratch))
    {
        resolve->scratch = scratch->next;
        ID3D11Texture2D_Release(scratch->texture);
        free(scratch);
    }
    if (resolve->state) ID3DDeviceContextState_Release(resolve->state);
    if (resolve->vs) ID3D11VertexShader_Release(resolve->vs);
    for (i = 0; i < GL_RESOLVE_KIND_COUNT; ++i)
        for (j = 0; j < 2; ++j)
            for (k = 0; k < 2; ++k)
                if (resolve->ps[i][j][k]) ID3D11PixelShader_Release(resolve->ps[i][j][k]);
    d3d12_gl_state_release(resolve->depth_write);
    d3d12_gl_state_release(resolve->depth_off);
    d3d12_gl_state_release(resolve->rasterizer);
    if (resolve->constants) ID3D11Buffer_Release(resolve->constants);
    free(resolve);
    device->resolve = NULL;
}

/* A single-sampled texture of the device the resolves of a format and size share, with "bind_flags"; the eight
 * used last are kept. Caller holds the device lock. */
static ID3D11Texture2D *resolve_scratch(struct d3d12_gl_device *device, DXGI_FORMAT format, UINT width, UINT height,
        UINT bind_flags)
{
    struct gl_resolve *resolve = device->resolve;
    struct gl_resolve_scratch *scratch, **cursor;
    D3D11_TEXTURE2D_DESC desc = {0};

    for (cursor = &resolve->scratch; (scratch = *cursor); cursor = &scratch->next)
    {
        if (scratch->format != format || scratch->width != width || scratch->height != height
                || scratch->bind_flags != bind_flags) continue;
        *cursor = scratch->next;
        scratch->next = resolve->scratch;
        resolve->scratch = scratch;
        return scratch->texture;
    }
    if (!(scratch = calloc(1, sizeof(*scratch)))) return NULL;
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = desc.ArraySize = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = bind_flags;
    if (FAILED(ID3D11Device_CreateTexture2D(device->d3d11_device, &desc, NULL, &scratch->texture)))
    {
        free(scratch);
        return NULL;
    }
    scratch->format = format;
    scratch->width = width;
    scratch->height = height;
    scratch->bind_flags = bind_flags;
    scratch->next = resolve->scratch;
    resolve->scratch = scratch;
    if (++resolve->scratch_count > 8)
    {
        for (cursor = &resolve->scratch; (*cursor)->next; cursor = &(*cursor)->next);
        ID3D11Texture2D_Release((*cursor)->texture);
        free(*cursor);
        *cursor = NULL;
        --resolve->scratch_count;
    }
    return scratch->texture;
}

static HRESULT resolve_compile(struct d3d12_gl_device *device, const char *source, const char *profile,
        ID3D11DeviceChild **shader)
{
    struct vkd3d_shader_hlsl_source_info hlsl = {VKD3D_SHADER_STRUCTURE_TYPE_HLSL_SOURCE_INFO};
    struct vkd3d_shader_compile_info info = {VKD3D_SHADER_STRUCTURE_TYPE_COMPILE_INFO};
    struct vkd3d_shader_code code;
    char *messages = NULL;
    HRESULT hr;

    hlsl.entry_point = "main";
    hlsl.profile = profile;
    info.next = &hlsl;
    info.source.code = source;
    info.source.size = strlen(source);
    info.source_type = VKD3D_SHADER_SOURCE_HLSL;
    info.target_type = VKD3D_SHADER_TARGET_DXBC_TPF;
    info.log_level = VKD3D_SHADER_LOG_WARNING;
    if (vkd3d_shader_compile(&info, &code, &messages) < 0)
    {
        ERR("Failed to compile a resolve shader: %s\n", debugstr_a(messages));
        vkd3d_shader_free_messages(messages);
        return E_FAIL;
    }
    vkd3d_shader_free_messages(messages);
    if (profile[0] == 'v')
        hr = ID3D11Device_CreateVertexShader(device->d3d11_device, code.code, code.size, NULL,
                (ID3D11VertexShader **)shader);
    else
        hr = ID3D11Device_CreatePixelShader(device->d3d11_device, code.code, code.size, NULL,
                (ID3D11PixelShader **)shader);
    vkd3d_shader_free_shader_code(&code);
    return hr;
}

/* The shaders and states of resolve draws. Caller holds the device lock. */
static HRESULT resolve_prepare(struct d3d12_gl_device *device, enum gl_resolve_kind kind, BOOL max, BOOL array,
        ID3D11PixelShader **ps)
{
    static const char vs_source[] =
            "float4 main(uint id : SV_VertexID) : SV_Position\n"
            "{ return float4((id & 1) ? 3.0 : -1.0, (id & 2) ? -3.0 : 1.0, 0.0, 1.0); }\n";
    static const char ps_2d_format[] =
            "Texture2DMS<%s> t : register(t0);\n"
            "cbuffer resolve : register(b0) { int4 offset_samples; };\n"
            "%s main(float4 position : SV_Position) : %s\n"
            "{\n"
            "    int2 coord = int2(position.xy) + offset_samples.xy;\n"
            "    %s value = t.Load(coord, 0);\n";
    static const char ps_array_format[] =
            "Texture2DMSArray<%s> t : register(t0);\n"
            "cbuffer resolve : register(b0) { int4 offset_samples; };\n"
            "%s main(float4 position : SV_Position) : %s\n"
            "{\n"
            "    int3 coord = int3(int2(position.xy) + offset_samples.xy, 0);\n"
            "    %s value = t.Load(coord, 0);\n";
    static const char *const types[] = {"float4", "uint4", "int4", "float"};
    struct gl_resolve *resolve;
    char source[2048];
    size_t length;
    UINT i;
    HRESULT hr;

    if (!device->resolve && !(device->resolve = calloc(1, sizeof(*device->resolve)))) return E_OUTOFMEMORY;
    resolve = device->resolve;
    if (!resolve->state)
    {
        D3D12_DEPTH_STENCIL_DESC depth = {TRUE, D3D12_DEPTH_WRITE_MASK_ALL, D3D12_COMPARISON_FUNC_ALWAYS};
        D3D12_RASTERIZER_DESC rasterizer = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
        D3D11_BUFFER_DESC constants = {16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER};
        D3D_FEATURE_LEVEL level = ID3D11Device_GetFeatureLevel(device->d3d11_device);
        ID3D11Device1 *device1;

        if (FAILED(hr = resolve_compile(device, vs_source, "vs_5_0", (ID3D11DeviceChild **)&resolve->vs))) return hr;
        if (FAILED(hr = d3d12_gl_depth_stencil_state_create(device, &depth, &resolve->depth_write))) return hr;
        depth.DepthEnable = FALSE;
        if (FAILED(hr = d3d12_gl_depth_stencil_state_create(device, &depth, &resolve->depth_off))) return hr;
        rasterizer.DepthClipEnable = TRUE;
        if (FAILED(hr = d3d12_gl_rasterizer_state_create(device, &rasterizer, &resolve->rasterizer))) return hr;
        if (FAILED(hr = ID3D11Device_CreateBuffer(device->d3d11_device, &constants, NULL, &resolve->constants)))
            return hr;
        if (FAILED(hr = ID3D11Device_QueryInterface(device->d3d11_device, &IID_ID3D11Device1, (void **)&device1)))
            return hr;
        hr = ID3D11Device1_CreateDeviceContextState(device1, 0, &level, 1, D3D11_SDK_VERSION, &IID_ID3D11Device,
                NULL, &resolve->state);
        ID3D11Device1_Release(device1);
        if (FAILED(hr)) return hr;
    }
    if (!resolve->ps[kind][max][array])
    {
        length = snprintf(source, sizeof(source), array ? ps_array_format : ps_2d_format, types[kind], types[kind],
                kind == GL_RESOLVE_DEPTH ? "SV_Depth" : "SV_Target", types[kind]);
        for (i = 1; i < 8; ++i)
            length += snprintf(source + length, sizeof(source) - length,
                    "    if (offset_samples.z > %u) value = %s(value, t.Load(coord, %u));\n",
                    i, max ? "max" : "min", i);
        snprintf(source + length, sizeof(source) - length, "    return value;\n}\n");
        if (FAILED(hr = resolve_compile(device, source, "ps_5_0",
                (ID3D11DeviceChild **)&resolve->ps[kind][max][array])))
            return hr;
    }
    *ps = resolve->ps[kind][max][array];
    return S_OK;
}

static BOOL format_sint(DXGI_FORMAT format)
{
    switch (format)
    {
        case DXGI_FORMAT_R32G32B32A32_SINT: case DXGI_FORMAT_R32G32B32_SINT: case DXGI_FORMAT_R16G16B16A16_SINT:
        case DXGI_FORMAT_R32G32_SINT: case DXGI_FORMAT_R8G8B8A8_SINT: case DXGI_FORMAT_R16G16_SINT:
        case DXGI_FORMAT_R32_SINT: case DXGI_FORMAT_R8G8_SINT: case DXGI_FORMAT_R16_SINT: case DXGI_FORMAT_R8_SINT:
            return TRUE;
        default:
            return FALSE;
    }
}

/* The format shaders read the depth of a depth family in. */
static DXGI_FORMAT depth_read_format(DXGI_FORMAT format)
{
    const struct gl_format *info = get_format(format);
    switch (info ? info->typeless : DXGI_FORMAT_UNKNOWN)
    {
        case DXGI_FORMAT_R32_TYPELESS: return DXGI_FORMAT_R32_FLOAT;
        case DXGI_FORMAT_R24G8_TYPELESS: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
        case DXGI_FORMAT_R32G8X24_TYPELESS: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        case DXGI_FORMAT_R16_TYPELESS: return DXGI_FORMAT_R16_UNORM;
        default: return DXGI_FORMAT_UNKNOWN;
    }
}

/* Draws the minimum or maximum of the samples of layer "src_layer" of "s" in "rect" into the destination
 * subresource at (dst_x, dst_y). Caller holds the device lock. */
static HRESULT resolve_draw(struct d3d12_gl_device *device, struct gl_resource *d, UINT dst_sub, UINT dst_x,
        UINT dst_y, struct gl_resource *s, UINT src_layer, const D3D12_RECT *rect, DXGI_FORMAT format, BOOL max)
{
    const BOOL depth = !!(s->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    const BOOL array = s->desc.DepthOrArraySize > 1;
    const UINT width = rect->right - rect->left, height = rect->bottom - rect->top;
    UINT mip = dst_sub % d->desc.MipLevels, layer = (dst_sub % plane_subresource_count(&d->desc)) / d->desc.MipLevels;
    enum gl_resolve_kind kind = depth ? GL_RESOLVE_DEPTH : !(get_format(format)->flags & FORMAT_INTEGER)
            ? GL_RESOLVE_FLOAT : format_sint(format) ? GL_RESOLVE_SINT : GL_RESOLVE_UINT;
    D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc = {0};
    D3D12_VIEWPORT viewport = {(FLOAT)dst_x, (FLOAT)dst_y, (FLOAT)width, (FLOAT)height, 0.0f, 1.0f};
    RECT scissor = {dst_x, dst_y, dst_x + width, dst_y + height};
    ID3DDeviceContextState *previous = NULL;
    struct gl_view *srv = NULL, *rtv = NULL, *dsv = NULL, *null_srv = NULL;
    struct wined3d_buffer *constant_buffer;
    ID3D11Resource *target = d->texture;
    ID3D11DeviceContext1 *context1;
    ID3D11Texture2D *scratch = NULL;
    BOOL bounds_enabled = FALSE;
    FLOAT bounds_min = 0.0f, bounds_max = 1.0f;
    UINT x = dst_x, y = dst_y;
    INT constants[4];
    ID3D11PixelShader *ps;
    HRESULT hr;

    if (FAILED(hr = resolve_prepare(device, kind, max, array, &ps))) return hr;
    srv_desc.Format = depth ? depth_read_format(s->desc.Format) : format;
    if (array)
    {
        srv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMSARRAY;
        srv_desc.Texture2DMSArray.FirstArraySlice = src_layer;
        srv_desc.Texture2DMSArray.ArraySize = 1;
    }
    else
    {
        srv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMS;
    }
    if (FAILED(hr = d3d12_gl_view_create(device, D3D12_GL_VIEW_SRV, s->texture, &srv_desc, sizeof(srv_desc), NULL,
            0.0f, &srv))) return hr;
    /* The destination itself where it can be drawn to; a scratch texture of the region's size otherwise. */
    if (!(d->desc.Flags & (depth ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL : D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET))
            || d->desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D)
    {
        if (!(scratch = resolve_scratch(device, depth ? depth_view_format(d->desc.Format) : format, width, height,
                depth ? D3D11_BIND_DEPTH_STENCIL : D3D11_BIND_RENDER_TARGET)))
        {
            d3d12_gl_view_release(srv);
            return E_OUTOFMEMORY;
        }
        target = (ID3D11Resource *)scratch;
        mip = layer = 0;
        viewport.TopLeftX = viewport.TopLeftY = 0.0f;
        SetRect(&scissor, 0, 0, width, height);
        x = y = 0;
    }
    if (depth)
    {
        D3D11_DEPTH_STENCIL_VIEW_DESC dsv_desc = {0};
        dsv_desc.Format = depth_view_format(scratch ? depth_view_format(d->desc.Format) : d->desc.Format);
        dsv_desc.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DARRAY;
        dsv_desc.Texture2DArray.MipSlice = mip;
        dsv_desc.Texture2DArray.FirstArraySlice = layer;
        dsv_desc.Texture2DArray.ArraySize = 1;
        hr = d3d12_gl_view_create(device, D3D12_GL_VIEW_DSV, target, &dsv_desc, sizeof(dsv_desc), NULL, 0.0f, &dsv);
    }
    else
    {
        D3D11_RENDER_TARGET_VIEW_DESC rtv_desc = {0};
        rtv_desc.Format = format;
        rtv_desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
        rtv_desc.Texture2DArray.MipSlice = mip;
        rtv_desc.Texture2DArray.FirstArraySlice = layer;
        rtv_desc.Texture2DArray.ArraySize = 1;
        hr = d3d12_gl_view_create(device, D3D12_GL_VIEW_RTV, target, &rtv_desc, sizeof(rtv_desc), NULL, 0.0f, &rtv);
    }
    if (FAILED(hr) || FAILED(hr = ID3D11DeviceContext_QueryInterface(device->d3d11_context,
            &IID_ID3D11DeviceContext1, (void **)&context1)))
    {
        d3d12_gl_view_release(dsv);
        d3d12_gl_view_release(rtv);
        d3d12_gl_view_release(srv);
        return hr;
    }

    /* Depth bounds belong to no context state: off for the draw, then back. */
    if (device->depth_bounds_known && device->depth_bounds_enable)
    {
        bounds_enabled = TRUE;
        bounds_min = device->depth_bounds_min;
        bounds_max = device->depth_bounds_max;
        d3d12_gl_set_depth_bounds(device, FALSE, 0.0f, 1.0f);
    }
    ID3D11DeviceContext1_SwapDeviceContextState(context1, device->resolve->state, &previous);
    constant_buffer = d3d12_gl_wined3d_buffer(device, device->resolve->constants);
    constants[0] = rect->left - (INT)x;
    constants[1] = rect->top - (INT)y;
    constants[2] = s->desc.SampleDesc.Count;
    constants[3] = 0;
    ID3D11DeviceContext_UpdateSubresource(device->d3d11_context, (ID3D11Resource *)device->resolve->constants, 0, NULL,
            constants, 0, 0);
    d3d12_gl_set_topology(device, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(device->d3d11_context, device->resolve->vs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(device->d3d11_context, ps, NULL, 0);
    d3d12_gl_set_shader_resources(device, D3D12_GL_STAGE_PS, 0, 1, &srv);
    d3d12_gl_set_constant_buffers(device, D3D12_GL_STAGE_PS, 0, 1, &constant_buffer);
    d3d12_gl_set_rasterizer_state(device, device->resolve->rasterizer);
    d3d12_gl_set_viewports(device, 1, &viewport);
    d3d12_gl_set_scissor_rects(device, 1, &scissor);
    d3d12_gl_set_depth_stencil_state(device, depth ? device->resolve->depth_write : device->resolve->depth_off, 0);
    d3d12_gl_set_render_targets(device, 1, &rtv, dsv);
    ID3D11DeviceContext_Draw(device->d3d11_context, 3, 0);
    d3d12_gl_set_render_targets(device, 0, NULL, NULL);
    d3d12_gl_set_shader_resources(device, D3D12_GL_STAGE_PS, 0, 1, &null_srv);
    ID3D11DeviceContext1_SwapDeviceContextState(context1, previous, NULL);
    if (previous) ID3DDeviceContextState_Release(previous);
    ID3D11DeviceContext1_Release(context1);
    if (bounds_enabled) d3d12_gl_set_depth_bounds(device, TRUE, bounds_min, bounds_max);
    if (scratch)
    {
        D3D11_BOX box = {0, 0, 0, width, height, 1};
        ID3D11DeviceContext_CopySubresourceRegion(device->d3d11_context, d->texture,
                texture_d3d11_subresource(d, dst_sub), dst_x, dst_y, 0, (ID3D11Resource *)scratch, 0, &box);
    }
    d3d12_gl_view_release(dsv);
    d3d12_gl_view_release(rtv);
    d3d12_gl_view_release(srv);
    return ID3D11Device_GetDeviceRemovedReason(device->d3d11_device);
}

/* "rect" NULL is the whole source; "format" UNKNOWN the source's format. Stencil resolves are not
 * implemented and leave the destination's stencil as it is. */
HRESULT d3d12_gl_resolve_region(struct d3d12_gl_device *device, ID3D12Resource *dst, UINT dst_sub, UINT dst_x,
        UINT dst_y, ID3D12Resource *src, UINT src_sub, const D3D12_RECT *rect, DXGI_FORMAT format,
        D3D12_RESOLVE_MODE mode, BOOL execute)
{
    struct gl_resource *d = resource_from_iface(dst), *s = resource_from_iface(src);
    const struct gl_format *info;
    D3D12_RECT whole = {0, 0, 0, 0};
    UINT mip, width, height;
    ID3D11Texture2D *scratch;
    D3D11_BOX box;
    BOOL depth;
    HRESULT hr;

    if (!d || !s || d->device != device || s->device != device || !d->texture || !s->texture) return E_INVALIDARG;
    if (s->desc.SampleDesc.Count <= 1 || d->desc.SampleDesc.Count != 1 || d->compressed || s->compressed)
        return E_INVALIDARG;
    if (mode != D3D12_RESOLVE_MODE_AVERAGE && mode != D3D12_RESOLVE_MODE_MIN && mode != D3D12_RESOLVE_MODE_MAX)
        return E_INVALIDARG;
    depth = !!(s->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    if (format == DXGI_FORMAT_UNKNOWN) format = s->desc.Format;
    if (!(info = get_format(format)) || !formats_copy_compatible(format, s->desc.Format)
            || !formats_copy_compatible(format, d->desc.Format)) return E_INVALIDARG;
    if (mode == D3D12_RESOLVE_MODE_AVERAGE && (depth || (info->flags & FORMAT_INTEGER))) return E_INVALIDARG;
    if (src_sub >= subresource_count(&s->desc) || dst_sub >= subresource_count(&d->desc)) return E_INVALIDARG;
    if (src_sub >= plane_subresource_count(&s->desc) || dst_sub >= plane_subresource_count(&d->desc))
    {
        FIXME("Stencil resolves are not implemented.\n");
        return S_OK;
    }
    whole.right = s->desc.Width;
    whole.bottom = s->desc.Height;
    if (!rect) rect = &whole;
    if (rect->left < 0 || rect->top < 0 || rect->right > whole.right || rect->bottom > whole.bottom
            || rect->left >= rect->right || rect->top >= rect->bottom) return E_INVALIDARG;
    width = rect->right - rect->left;
    height = rect->bottom - rect->top;
    mip = dst_sub % d->desc.MipLevels;
    if (dst_x > mip_extent(d->desc.Width, mip) || width > mip_extent(d->desc.Width, mip) - dst_x
            || dst_y > mip_extent(d->desc.Height, mip) || height > mip_extent(d->desc.Height, mip) - dst_y)
        return E_INVALIDARG;
    if (!execute) return S_OK;

    if (mode != D3D12_RESOLVE_MODE_AVERAGE)
    {
        if (SUCCEEDED(hr = resolve_draw(device, d, dst_sub, dst_x, dst_y, s, src_sub, rect, format,
                mode == D3D12_RESOLVE_MODE_MAX))) return hr;
        FIXME("Failed to draw a resolve, hr %#lx; resolving through ResolveSubresource().\n", hr);
    }
    if (!rect->left && !rect->top && rect->right == whole.right && rect->bottom == whole.bottom && !dst_x && !dst_y
            && width == mip_extent(d->desc.Width, mip) && height == mip_extent(d->desc.Height, mip))
    {
        ID3D11DeviceContext_ResolveSubresource(device->d3d11_context, d->texture, texture_d3d11_subresource(d, dst_sub),
                s->texture, src_sub, format);
        return ID3D11Device_GetDeviceRemovedReason(device->d3d11_device);
    }
    if (!device->resolve && !(device->resolve = calloc(1, sizeof(*device->resolve)))) return E_OUTOFMEMORY;
    if (!(scratch = resolve_scratch(device, depth ? depth_view_format(format) : format, whole.right, whole.bottom,
            depth ? D3D11_BIND_DEPTH_STENCIL : 0)))
        return E_OUTOFMEMORY;
    ID3D11DeviceContext_ResolveSubresource(device->d3d11_context, (ID3D11Resource *)scratch, 0, s->texture, src_sub,
            depth ? depth_view_format(format) : format);
    box.left = rect->left;
    box.top = rect->top;
    box.front = 0;
    box.right = rect->right;
    box.bottom = rect->bottom;
    box.back = 1;
    ID3D11DeviceContext_CopySubresourceRegion(device->d3d11_context, d->texture, texture_d3d11_subresource(d, dst_sub),
            dst_x, dst_y, 0, (ID3D11Resource *)scratch, 0, &box);
    return ID3D11Device_GetDeviceRemovedReason(device->d3d11_device);
}

/* A depth-stencil view like "view" that the render pass flags make read-only in depth, stencil or both;
 * wined3d then keeps shader resource views of the same planes bound beside it. */
HRESULT d3d12_gl_dsv_read_only(struct d3d12_gl_device *device, const struct gl_view *view,
        D3D12_RENDER_PASS_FLAGS flags, struct gl_view **out)
{
    D3D11_DEPTH_STENCIL_VIEW_DESC desc = view->desc.dsv;
    const struct gl_format *info = get_format(desc.Format);

    if (flags & D3D12_RENDER_PASS_FLAG_BIND_READ_ONLY_DEPTH) desc.Flags |= D3D11_DSV_READ_ONLY_DEPTH;
    if ((flags & D3D12_RENDER_PASS_FLAG_BIND_READ_ONLY_STENCIL) && info && (info->flags & FORMAT_STENCIL))
        desc.Flags |= D3D11_DSV_READ_ONLY_STENCIL;
    return d3d12_gl_view_create(device, D3D12_GL_VIEW_DSV, view->resource, &desc, sizeof(desc), NULL, 0.0f, out);
}

HRESULT d3d12_gl_uav_barrier(struct d3d12_gl_device *device, ID3D12Resource *iface, BOOL execute)
{
    struct gl_resource *resource;
    if (!iface) return S_OK;
    if (!(resource = resource_from_iface(iface)) || resource->device != device) return E_INVALIDARG;
    /* Ordered D3D11 dispatches use the existing GL/CL hazard handling. */
    return S_OK;
}

/* Caller holds the device mutex. */

static void readback_complete(struct gl_readback *readback)
{
    D3D11_MAPPED_SUBRESOURCE mapped;
    const BYTE *source;
    UINT slice, row;

    if (readback->callback)
    {
        readback->callback(readback->context, readback->cpu);
        ID3D12Resource_Release(readback->resource);
        free(readback);
        return;
    }
    if (readback->texture)
    {
        if (SUCCEEDED(ID3D11DeviceContext_Map(readback->device->d3d11_context, readback->texture, readback->level,
                D3D11_MAP_READ, 0, &mapped)))
        {
            for (slice = 0; slice < readback->box.back - readback->box.front; ++slice)
            {
                source = (const BYTE *)mapped.pData + (SIZE_T)(readback->box.front + slice) * mapped.DepthPitch
                        + (SIZE_T)(readback->box.top / readback->block_height) * mapped.RowPitch
                        + (SIZE_T)(readback->box.left / readback->block_width) * readback->block_bytes;
                for (row = 0; row < readback->rows; ++row)
                    memcpy(readback->cpu + (SIZE_T)(slice * readback->slice_pitch + row * readback->row_pitch), source + (SIZE_T)row * mapped.RowPitch, (SIZE_T)readback->row_bytes);
            }
            ID3D11DeviceContext_Unmap(readback->device->d3d11_context, readback->texture, readback->level);
        }
        ID3D11Resource_Release(readback->texture);
        ID3D12Resource_Release(readback->resource);
        free(readback);
        return;
    }
    if (SUCCEEDED(ID3D11DeviceContext_Map(readback->device->d3d11_context, (ID3D11Resource *)readback->staging, 0,
            D3D11_MAP_READ, 0, &mapped)))
    {
        memcpy(readback->cpu, mapped.pData, readback->size);
        ID3D11DeviceContext_Unmap(readback->device->d3d11_context, (ID3D11Resource *)readback->staging, 0);
    }
    ID3D11Buffer_Release(readback->staging);
    ID3D12Resource_Release(readback->resource);
    free(readback);
}

/* The readbacks the next fence signal covers. */
struct gl_readback *d3d12_gl_readbacks_take(struct d3d12_gl_device *device)
{
    struct gl_readback *list;
    d3d12_gl_device_lock(device);
    list = device->readbacks;
    device->readbacks = NULL;
    d3d12_gl_device_unlock(device);
    return list;
}

void d3d12_gl_readbacks_complete(struct gl_readback *list)
{
    struct gl_readback *next;
    for (; list; list = next)
    {
        next = list->next;
        readback_complete(list);
    }
}

/* Mapping a buffer reads what the GPU wrote to it before. */
static void readbacks_complete_for(struct d3d12_gl_device *device, struct gl_resource *resource)
{
    struct gl_readback **cursor, *readback;
    d3d12_gl_device_lock(device);
    for (cursor = &device->readbacks; (readback = *cursor);)
    {
        if (readback->resource != &resource->ID3D12Resource_iface) { cursor = &readback->next; continue; }
        *cursor = readback->next;
        readback_complete(readback);
    }
    d3d12_gl_device_unlock(device);
}

/* Takes a reference to "staging", whose contents go to "cpu" later. */
static HRESULT readback_defer(struct d3d12_gl_device *device, ID3D11Buffer *staging, struct gl_resource *resource,
        BYTE *cpu, UINT64 size)
{
    struct gl_readback *readback;

    if (!(readback = calloc(1, sizeof(*readback)))) return E_OUTOFMEMORY;
    readback->device = device;
    ID3D11Buffer_AddRef(readback->staging = staging);
    readback->resource = &resource->ID3D12Resource_iface;
    ID3D12Resource_AddRef(readback->resource);
    readback->cpu = cpu;
    readback->size = size;
    d3d12_gl_device_lock(device);
    readback->next = device->readbacks;
    device->readbacks = readback;
    d3d12_gl_device_unlock(device);
    return S_OK;
}

static void buffer_gpu_readback(struct d3d12_gl_device *device, struct gl_resource *resource, UINT64 offset,
        UINT64 size);

/* Caller holds the device mutex. */
static void buffer_gpu_written(struct d3d12_gl_device *device, struct gl_resource *resource, UINT64 offset, UINT64 size)
{
    struct gl_cpu_memory *memory;
    UINT64 begin, end;
    SIZE_T i;
    if (offset > resource->desc.Width) return;
    size = min(size, resource->desc.Width - offset);
    if (!size) return;
    if (resource->storage) buffer_cache_invalidate(resource->storage, resource->buffer_offset + offset, size);
    if (!resource->cpu || !(memory = resource->memory)->buffer) return;
    cpu_memory_shadow_drop(memory, resource->buffer_offset + offset, resource->buffer_offset + offset + size);
    /* Only bytes uploaded for this execution can have been read or written
     * by the GPU since; the rest of the copy is older than the CPU memory. */
    if (memory->serial != device->upload_serial) return;
    begin = resource->buffer_offset + offset;
    end = begin + size;
    for (i = 0; i < memory->range_count; ++i)
    {
        UINT64 a = max(begin, memory->ranges[i].begin), b = min(end, memory->ranges[i].end);
        if (a < b) buffer_gpu_readback(device, resource, a - resource->buffer_offset, b - a);
    }
}

/* Reads "size" bytes at "offset" of a CPU-visible buffer back from its GPU copy when the GPU has passed this
 * point. Caller holds the device mutex. */
static void buffer_gpu_readback(struct d3d12_gl_device *device, struct gl_resource *resource, UINT64 offset,
        UINT64 size)
{
    D3D11_BUFFER_DESC desc = {0};
    D3D11_BOX box = {0, 0, 0, 0, 1, 1};
    struct gl_readback *readback;
    ID3D11Buffer *staging;
    desc.ByteWidth = size;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(ID3D11Device_CreateBuffer(device->d3d11_device, &desc, NULL, &staging))) return;
    box.left = resource->buffer_offset + offset;
    box.right = box.left + size;
    ID3D11DeviceContext_CopySubresourceRegion(device->d3d11_context, (ID3D11Resource *)staging, 0, 0, 0, 0,
            (ID3D11Resource *)resource->memory->buffer, 0, &box);
    if (!(readback = calloc(1, sizeof(*readback))))
    {
        ID3D11Buffer_Release(staging);
        return;
    }
    readback->device = device;
    readback->staging = staging;
    readback->resource = &resource->ID3D12Resource_iface;
    ID3D12Resource_AddRef(readback->resource);
    readback->cpu = resource->cpu + (SIZE_T)offset;
    readback->size = size;
    readback->next = device->readbacks;
    device->readbacks = readback;
}

/* "iface" may name a released resource (descriptors do not keep theirs):
 * only buffers still in the device's registry are touched. */
void d3d12_gl_resource_gpu_written(struct d3d12_gl_device *device, ID3D12Resource *iface)
{
    struct gl_resource *resource;
    if (!iface) return;
    d3d12_gl_device_lock(device);
    for (resource = device->buffers; resource; resource = resource->next)
        if (&resource->ID3D12Resource_iface == iface) break;
    if (resource) buffer_gpu_written(device, resource, 0, resource->desc.Width);
    d3d12_gl_device_unlock(device);
}

void d3d12_gl_buffer_gpu_written(struct d3d12_gl_device *device, D3D12_GPU_VIRTUAL_ADDRESS address, UINT64 size)
{
    struct gl_resource *resource;
    d3d12_gl_device_lock(device);
    for (resource = device->buffers; resource; resource = resource->next)
    {
        if (address < resource->gpu_address || address - resource->gpu_address >= resource->desc.Width) continue;
        buffer_gpu_written(device, resource, address - resource->gpu_address, size);
        break;
    }
    d3d12_gl_device_unlock(device);
}

/* D3D11On12's wrapped resources: the Direct3D 11 resource D3D11On12 gave for each resource, so that work
 * Direct3D 11 did on it reaches the frontend's knowledge of the resource (d3d12_gl_wrapped_written()). An
 * entry lives as long as its resource; neither is referenced. */
struct gl_wrapped
{
    struct gl_wrapped *next;
    ID3D11Resource *native;
    struct gl_resource *resource;
};

/* Caller holds the device lock. */
static void wrapped_forget(struct d3d12_gl_device *device, struct gl_resource *resource)
{
    struct gl_wrapped **cursor, *entry;

    for (cursor = &device->wrapped; (entry = *cursor);)
    {
        if (entry->resource != resource) { cursor = &entry->next; continue; }
        *cursor = entry->next;
        free(entry);
    }
}

void d3d12_gl_wrapped_destroy(struct d3d12_gl_device *device)
{
    struct gl_wrapped *entry;

    while ((entry = device->wrapped))
    {
        device->wrapped = entry->next;
        free(entry);
    }
}

/* What D3D11On12CreateWrappedResource() gives: the resource's own Direct3D 11 resource, for the Direct3D 11
 * bindings and misc flags it has. Buffers of CPU-visible memory, whose bytes live on the CPU, and buffers
 * placed at an offset in a heap, which share the heap's Direct3D 11 buffer, are not wrapped. */
HRESULT d3d12_gl_resource_wrap(struct d3d12_gl_device *device, IUnknown *iface, const D3D11_RESOURCE_FLAGS *flags,
        REFIID iid, void **out)
{
    UINT bind_flags = 0, misc_flags = 0, allowed_misc;
    struct gl_resource *resource;
    ID3D12Resource *d3d12;
    ID3D11Resource *native;
    struct gl_wrapped *entry;
    HRESULT hr;

    *out = NULL;
    if (FAILED(IUnknown_QueryInterface(iface, &IID_ID3D12Resource, (void **)&d3d12))) return E_INVALIDARG;
    resource = resource_from_iface(d3d12);
    ID3D12Resource_Release(d3d12);
    if (!resource || resource->device != device) return E_INVALIDARG;
    if (flags->CPUAccessFlags)
    {
        FIXME("CPU access %#x to wrapped resources is not implemented.\n", flags->CPUAccessFlags);
        return E_INVALIDARG;
    }
    if (is_buffer(resource))
    {
        D3D11_BUFFER_DESC desc;
        if (resource_cpu_visible(resource))
        {
            FIXME("Wrapping buffers of CPU-visible memory is not implemented.\n");
            return E_INVALIDARG;
        }
        if (!resource->buffer || resource->buffer_offset)
        {
            FIXME("Wrapping a buffer placed at offset %#I64x of its heap is not implemented.\n", resource->buffer_offset);
            return E_INVALIDARG;
        }
        native = (ID3D11Resource *)resource->buffer;
        ID3D11Buffer_GetDesc(resource->buffer, &desc);
        bind_flags = desc.BindFlags;
        misc_flags = desc.MiscFlags;
        allowed_misc = misc_flags;
        if (flags->MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED)
        {
            FIXME("Structured wrapped buffers are not implemented.\n");
            return E_INVALIDARG;
        }
    }
    else
    {
        native = resource->texture;
        if (resource->desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D)
        {
            D3D11_TEXTURE1D_DESC desc;
            ID3D11Texture1D_GetDesc((ID3D11Texture1D *)native, &desc);
            bind_flags = desc.BindFlags;
            misc_flags = desc.MiscFlags;
        }
        else if (resource->desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
        {
            D3D11_TEXTURE3D_DESC desc;
            ID3D11Texture3D_GetDesc((ID3D11Texture3D *)native, &desc);
            bind_flags = desc.BindFlags;
            misc_flags = desc.MiscFlags;
        }
        else
        {
            D3D11_TEXTURE2D_DESC desc;
            ID3D11Texture2D_GetDesc((ID3D11Texture2D *)native, &desc);
            bind_flags = desc.BindFlags;
            misc_flags = desc.MiscFlags;
        }
        allowed_misc = misc_flags & D3D11_RESOURCE_MISC_TEXTURECUBE;
        if (resource->compressed)
            FIXME("Direct3D 12 copies and readbacks of this texture do not see what Direct3D 11 writes to it.\n");
    }
    if ((flags->BindFlags & ~bind_flags) || (flags->MiscFlags & ~allowed_misc))
    {
        WARN("Bindings %#x and misc flags %#x requested; the resource has %#x and %#x.\n",
                flags->BindFlags, flags->MiscFlags, bind_flags, misc_flags);
        return E_INVALIDARG;
    }
    if (FAILED(hr = ID3D11Resource_QueryInterface(native, iid, out))) return hr;
    d3d12_gl_device_lock(device);
    for (entry = device->wrapped; entry; entry = entry->next)
        if (entry->resource == resource && entry->native == native) break;
    if (!entry && (entry = calloc(1, sizeof(*entry))))
    {
        entry->native = native;
        entry->resource = resource;
        entry->next = device->wrapped;
        device->wrapped = entry;
    }
    d3d12_gl_device_unlock(device);
    return S_OK;
}

/* Direct3D 11 may have written the wrapped resources: what the frontend keeps of a buffer's contents goes. */
void d3d12_gl_wrapped_written(struct d3d12_gl_device *device, ID3D11Resource *const *natives, UINT count)
{
    struct gl_wrapped *entry;
    UINT i;

    d3d12_gl_device_lock(device);
    for (i = 0; i < count; ++i)
    {
        for (entry = device->wrapped; entry; entry = entry->next)
        {
            if (entry->native != natives[i]) continue;
            if (is_buffer(entry->resource)) buffer_gpu_written(device, entry->resource, 0, entry->resource->desc.Width);
        }
    }
    d3d12_gl_device_unlock(device);
}

HRESULT d3d12_gl_texture_acquire(struct d3d12_gl_device *device, ID3D12Resource *iface, ID3D11Texture2D **out)
{
    struct gl_resource *resource = resource_from_iface(iface);
    *out = NULL;
    if (!resource || resource->device != device || !resource->texture
            || resource->desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) return E_INVALIDARG;
    return ID3D11Resource_QueryInterface(resource->texture, &IID_ID3D11Texture2D, (void **)out);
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
        d3d12_gl_device_lock(heap->device);
        for (cursor = &heap->device->descriptor_heaps; *cursor; cursor = &(*cursor)->next)
            if (*cursor == heap) { *cursor = heap->next; break; }
        for (i = 0; i < heap->desc.NumDescriptors; ++i) descriptor_cleanup(&heap->entries[i]);
        d3d12_gl_device_unlock(heap->device);
        free(heap->entries);
        ID3D12Device9_Release(&heap->device->ID3D12Device_iface);
        d3d12_gl_private_destroy(iface);
        free(heap);
    }
    return ref;
}
static HRESULT STDMETHODCALLTYPE heap_GetPrivateData(ID3D12DescriptorHeap *iface, REFGUID guid, UINT *size, void *data)
{
    return d3d12_gl_private_get(iface, guid, size, data);
}
static HRESULT STDMETHODCALLTYPE heap_SetPrivateData(ID3D12DescriptorHeap *iface, REFGUID guid, UINT size, const void *data)
{
    return d3d12_gl_private_set(iface, guid, size, data);
}
static HRESULT STDMETHODCALLTYPE heap_SetPrivateDataInterface(ID3D12DescriptorHeap *iface, REFGUID guid, const IUnknown *data)
{
    return d3d12_gl_private_set_interface(iface, guid, data);
}
static HRESULT STDMETHODCALLTYPE heap_SetName(ID3D12DescriptorHeap *iface, const WCHAR *name)
{
    return d3d12_gl_private_set_name(iface, name);
}
static HRESULT STDMETHODCALLTYPE heap_GetDevice(ID3D12DescriptorHeap *iface, REFIID iid, void **out)
{ return ID3D12Device9_QueryInterface(&heap_from_iface(iface)->device->ID3D12Device_iface, iid, out); }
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
    if (!desc || !desc->NumDescriptors || !d3d12_gl_descriptor_size(desc->Type)
            || (desc->Flags & ~D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) || desc->NodeMask > 1) return E_INVALIDARG;
    if ((desc->Type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV || desc->Type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV)
            && desc->Flags) return E_INVALIDARG;
    if (desc->Flags && ((desc->Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER
            && desc->NumDescriptors > D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE)
            || (desc->Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV
            && desc->NumDescriptors > D3D12_MAX_SHADER_VISIBLE_DESCRIPTOR_HEAP_SIZE_TIER_1)))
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
    ID3D12Device9_AddRef(&device->ID3D12Device_iface);
    d3d12_gl_device_lock(device);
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
    d3d12_gl_device_unlock(device);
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
    d3d12_gl_device_lock(device);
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
    d3d12_gl_device_unlock(device);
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
/* Uploads what a descriptor's view reads of CPU-visible memory. Caller holds the device mutex. */
static void descriptor_prepare(struct d3d12_gl_device *device, struct gl_descriptor *entry)
{
    if (entry->memory && cpu_memory_listed(device, entry->memory, entry->memory_id))
        cpu_memory_prepare(device, entry->memory, entry->memory_offset, entry->memory_size);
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
    d3d12_gl_device_lock(device);
    entry = &heap->entries[(handle.ptr - heap->gpu_address) / sizeof(*heap->entries)];
    descriptor_prepare(device, entry);
    if (entry->kind != kind) hr = E_INVALIDARG;
    else
    {
        *out = entry->object;
        if (*out) IUnknown_AddRef(*out);
    }
    d3d12_gl_device_unlock(device);
    return hr;
}
HRESULT d3d12_gl_srv_acquire(struct d3d12_gl_device *device, ID3D12DescriptorHeap *heap,
        D3D12_GPU_DESCRIPTOR_HANDLE handle, struct gl_view **out)
{ return acquire_gpu_descriptor(device, heap, handle, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, GL_DESCRIPTOR_SRV, (IUnknown **)out); }
HRESULT d3d12_gl_sampler_acquire(struct d3d12_gl_device *device, ID3D12DescriptorHeap *heap,
        D3D12_GPU_DESCRIPTOR_HANDLE handle, struct gl_sampler **out)
{ return acquire_gpu_descriptor(device, heap, handle, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, GL_DESCRIPTOR_SAMPLER, (IUnknown **)out); }

static struct d3d12_gl_heap *find_gpu_heap(struct d3d12_gl_device *device, D3D12_GPU_DESCRIPTOR_HANDLE handle,
        D3D12_DESCRIPTOR_HEAP_TYPE type, UINT *index)
{
    struct d3d12_gl_heap *heap;
    UINT64 offset;
    for (heap = device->descriptor_heaps; heap; heap = heap->next)
    {
        if (heap->desc.Type != type || !(heap->desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)
                || handle.ptr < heap->gpu_address) continue;
        offset = handle.ptr - heap->gpu_address;
        if (offset % sizeof(*heap->entries) || offset / sizeof(*heap->entries) >= heap->desc.NumDescriptors) continue;
        *index = offset / sizeof(*heap->entries);
        return heap;
    }
    return NULL;
}

HRESULT d3d12_gl_descriptor_read(struct d3d12_gl_device *device, D3D12_GPU_DESCRIPTOR_HANDLE handle,
        D3D12_DESCRIPTOR_HEAP_TYPE type, struct d3d12_gl_descriptor_value *value)
{
    struct gl_descriptor *entry;
    struct d3d12_gl_heap *heap;
    HRESULT hr = S_OK;
    UINT index;
    memset(value, 0, sizeof(*value));
    d3d12_gl_device_lock(device);
    if (!(heap = find_gpu_heap(device, handle, type, &index))) hr = E_INVALIDARG;
    else
    {
        entry = &heap->entries[index];
        descriptor_prepare(device, entry);
        switch (entry->kind)
        {
            case GL_DESCRIPTOR_SRV: value->type = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; break;
            case GL_DESCRIPTOR_UAV: value->type = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; break;
            case GL_DESCRIPTOR_CBV: value->type = D3D12_DESCRIPTOR_RANGE_TYPE_CBV; break;
            case GL_DESCRIPTOR_SAMPLER: value->type = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER; break;
            default:
                value->type = type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER
                        ? D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER : D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
                break;
        }
        if (entry->kind == GL_DESCRIPTOR_CBV)
        {
            value->cbv_address = entry->cbv.BufferLocation;
            value->cbv_size = entry->cbv.SizeInBytes;
            value->null = !entry->cbv.BufferLocation;
        }
        else if ((value->object = entry->object)) IUnknown_AddRef(value->object);
        else value->null = TRUE;
        value->counter = entry->counter;
        value->counter_offset = entry->counter_offset;
        value->resource = entry->resource;
    }
    d3d12_gl_device_unlock(device);
    return hr;
}

void d3d12_gl_descriptor_value_cleanup(struct d3d12_gl_descriptor_value *value)
{
    if (value->object) IUnknown_Release(value->object);
    memset(value, 0, sizeof(*value));
}

/* The view of a description on "target", the Direct3D 11 object of "resource", reused if there is one; a back
 * buffer's views aren't kept for reuse, so that the swapchain can be resized. */
static HRESULT resource_view(struct d3d12_gl_device *device, enum d3d12_gl_view_kind kind,
        const struct gl_resource *resource, ID3D11Resource *target, const void *desc, SIZE_T size, const BYTE *mapping,
        FLOAT min_lod, struct gl_view **view)
{
    BOOL reuse = !resource->swapchain && !resource->detached;
    HRESULT hr;

    if (reuse)
    {
        d3d12_gl_device_lock(device);
        *view = d3d12_gl_view_cache_get(device, kind, target, desc, size, mapping, min_lod);
        d3d12_gl_device_unlock(device);
        if (*view) return S_OK;
    }
    if (FAILED(hr = d3d12_gl_view_create(device, kind, target, desc, size, mapping, min_lod, view))) return hr;
    ++d3d12_gl_perf.views_created;
    if (reuse)
    {
        d3d12_gl_device_lock(device);
        d3d12_gl_view_cache_put(device, kind, target, desc, size, mapping, min_lod, *view);
        d3d12_gl_device_unlock(device);
    }
    return S_OK;
}

/* The Direct3D 11 buffer that views of a buffer resource use, and the
 * resource's offset in it. Caller holds the device mutex. */
static HRESULT buffer_view_storage(struct d3d12_gl_device *device, struct gl_resource *resource, BOOL unordered_access,
        ID3D11Buffer **buffer, UINT64 *offset)
{
    *offset = resource->buffer_offset;
    if (resource->cpu)
    {
        if (unordered_access && !(resource->memory->bind_flags & D3D11_BIND_UNORDERED_ACCESS)) return E_INVALIDARG;
        if (!(*buffer = cpu_memory_buffer(device, resource->memory))) return E_OUTOFMEMORY;
        return S_OK;
    }
    if (!(*buffer = resource->buffer)) return E_INVALIDARG;
    if (unordered_access)
    {
        D3D11_BUFFER_DESC desc;
        ID3D11Buffer_GetDesc(*buffer, &desc);
        if (!(desc.BindFlags & D3D11_BIND_UNORDERED_ACCESS)) return E_INVALIDARG;
    }
    return S_OK;
}

/* A buffer view's element range as Direct3D 11 elements: raw and structured
 * views are raw views in four-byte units, typed views use the format. */
static HRESULT buffer_view_range(const struct gl_resource *resource, UINT64 offset, DXGI_FORMAT format, BOOL raw,
        UINT stride, UINT64 first, UINT count, UINT *d3d11_first, UINT *d3d11_count, BOOL *as_raw,
        UINT64 *byte_offset, UINT64 *byte_size)
{
    const struct gl_format *info;
    UINT64 element, begin, size;
    if (raw)
    {
        if (format != DXGI_FORMAT_R32_TYPELESS) return E_INVALIDARG;
        element = 4;
    }
    else if (stride)
    {
        if (format != DXGI_FORMAT_UNKNOWN) return E_INVALIDARG;
        element = stride;
    }
    else
    {
        if (!(info = get_format(format)) || format_compressed(info)) return E_INVALIDARG;
        element = info->bytes;
    }
    if (!count || first > resource->desc.Width / element || count > resource->desc.Width / element - first)
        return E_INVALIDARG;
    begin = offset + first * element;
    size = (UINT64)count * element;
    *byte_offset = begin;
    *byte_size = size;
    *as_raw = raw || stride;
    if (*as_raw)
    {
        if (begin % 4)
        {
            FIXME("Buffer view at byte %#I64x is not four-byte aligned.\n", begin);
            return E_NOTIMPL;
        }
        *d3d11_first = begin / 4;
        *d3d11_count = (size + 3) / 4;
        return S_OK;
    }
    if (begin % element)
    {
        FIXME("Typed buffer view at byte %#I64x is not aligned to its %I64u-byte elements.\n", begin, element);
        return E_NOTIMPL;
    }
    *d3d11_first = begin / element;
    *d3d11_count = count;
    return S_OK;
}

static BOOL view_format_compatible(const struct gl_resource *resource, DXGI_FORMAT format)
{
    const struct gl_format *a = get_format(resource->desc.Format), *b = get_format(format);
    return a && b && a->typeless == b->typeless;
}

/* "-1" mip counts and array sizes mean "the rest". */
static HRESULT texture_view_range(UINT first, UINT *count, UINT total)
{
    if (first >= total) return E_INVALIDARG;
    if (*count == ~0u || !*count) *count = total - first;
    if (*count > total - first) return E_INVALIDARG;
    return S_OK;
}

/* Normalizes the layer range of a render target view. */
static HRESULT rtv_layer_range(const struct gl_resource *resource, D3D11_RENDER_TARGET_VIEW_DESC *desc)
{
    UINT layers = desc_layers(&resource->desc);
    switch (desc->ViewDimension)
    {
        case D3D11_RTV_DIMENSION_TEXTURE1DARRAY:
            return texture_view_range(desc->Texture1DArray.FirstArraySlice, &desc->Texture1DArray.ArraySize, layers);
        case D3D11_RTV_DIMENSION_TEXTURE2DARRAY:
            return texture_view_range(desc->Texture2DArray.FirstArraySlice, &desc->Texture2DArray.ArraySize, layers);
        case D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY:
            return texture_view_range(desc->Texture2DMSArray.FirstArraySlice, &desc->Texture2DMSArray.ArraySize, layers);
        case D3D11_RTV_DIMENSION_TEXTURE3D:
            return texture_view_range(desc->Texture3D.FirstWSlice, &desc->Texture3D.WSize,
                    mip_extent(resource->desc.DepthOrArraySize, desc->Texture3D.MipSlice));
        default:
            return S_OK;
    }
}

HRESULT d3d12_gl_create_rtv(struct d3d12_gl_device *device, ID3D12Resource *iface,
        const D3D12_RENDER_TARGET_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE handle)
{
    struct gl_resource *resource = resource_from_iface(iface);
    struct gl_descriptor value = {GL_DESCRIPTOR_RTV};
    D3D11_RENDER_TARGET_VIEW_DESC view_desc = {0};
    D3D11_TEXTURE2D_DESC target_desc = {0};
    ID3D11Texture2D *target_texture;
    struct gl_view *view;
    ID3D11Resource *target;
    UINT first, count;
    UINT64 byte_offset, byte_size;
    BOOL as_raw;
    HRESULT hr;
    TRACE("resource %p, desc %p, destination %#Ix.\n", iface, desc, handle.ptr);
    if (desc) TRACE("RTV format %u, dimension %u, mip %u, plane %u.\n",
            desc->Format, desc->ViewDimension, desc->Texture2D.MipSlice, desc->Texture2D.PlaneSlice);
    if (!iface)
    {
        if (!desc) return E_INVALIDARG;
        return write_descriptor(device, handle, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, &value);
    }
    if (!resource || resource->device != device) return E_INVALIDARG;
    if (is_buffer(resource))
    {
        UINT64 offset;
        ID3D11Buffer *buffer;
        if (!desc || desc->ViewDimension != D3D12_RTV_DIMENSION_BUFFER) return E_INVALIDARG;
        d3d12_gl_device_lock(device);
        hr = buffer_view_storage(device, resource, FALSE, &buffer, &offset);
        d3d12_gl_device_unlock(device);
        if (FAILED(hr)) return hr;
        if (FAILED(hr = buffer_view_range(resource, offset, desc->Format, FALSE, 0, desc->Buffer.FirstElement,
                desc->Buffer.NumElements, &first, &count, &as_raw, &byte_offset, &byte_size))) return hr;
        view_desc.Format = desc->Format;
        view_desc.ViewDimension = D3D11_RTV_DIMENSION_BUFFER;
        view_desc.Buffer.FirstElement = first;
        view_desc.Buffer.NumElements = count;
        target = (ID3D11Resource *)buffer;
    }
    else
    {
        if (!resource->texture || !(resource->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET))
        {
            WARN("Resource %p has texture %p, format %u and flags %#x; it cannot have an RTV.\n",
                    iface, resource->texture, resource->desc.Format, resource->desc.Flags);
            return E_INVALIDARG;
        }
        target = resource->texture;
        if (desc)
        {
            view_desc.Format = desc->Format != DXGI_FORMAT_UNKNOWN ? desc->Format : resource->desc.Format;
            if (!view_format_compatible(resource, view_desc.Format)) return E_INVALIDARG;
            switch (desc->ViewDimension)
            {
                case D3D12_RTV_DIMENSION_TEXTURE1D:
                    view_desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE1D;
                    view_desc.Texture1D.MipSlice = desc->Texture1D.MipSlice;
                    break;
                case D3D12_RTV_DIMENSION_TEXTURE1DARRAY:
                    view_desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE1DARRAY;
                    view_desc.Texture1DArray.MipSlice = desc->Texture1DArray.MipSlice;
                    view_desc.Texture1DArray.FirstArraySlice = desc->Texture1DArray.FirstArraySlice;
                    view_desc.Texture1DArray.ArraySize = desc->Texture1DArray.ArraySize;
                    break;
                case D3D12_RTV_DIMENSION_TEXTURE2D:
                    view_desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
                    view_desc.Texture2D.MipSlice = desc->Texture2D.MipSlice;
                    break;
                case D3D12_RTV_DIMENSION_TEXTURE2DARRAY:
                    view_desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
                    view_desc.Texture2DArray.MipSlice = desc->Texture2DArray.MipSlice;
                    view_desc.Texture2DArray.FirstArraySlice = desc->Texture2DArray.FirstArraySlice;
                    view_desc.Texture2DArray.ArraySize = desc->Texture2DArray.ArraySize;
                    break;
                case D3D12_RTV_DIMENSION_TEXTURE2DMS:
                    view_desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DMS;
                    break;
                case D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY:
                    view_desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY;
                    view_desc.Texture2DMSArray.FirstArraySlice = desc->Texture2DMSArray.FirstArraySlice;
                    view_desc.Texture2DMSArray.ArraySize = desc->Texture2DMSArray.ArraySize;
                    break;
                case D3D12_RTV_DIMENSION_TEXTURE3D:
                    view_desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE3D;
                    view_desc.Texture3D.MipSlice = desc->Texture3D.MipSlice;
                    view_desc.Texture3D.FirstWSlice = desc->Texture3D.FirstWSlice;
                    view_desc.Texture3D.WSize = desc->Texture3D.WSize;
                    break;
                default:
                    WARN("Render target view dimension %u is invalid.\n", desc->ViewDimension);
                    return E_INVALIDARG;
            }
            if ((view_desc.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DMS
                    || view_desc.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY) != (resource->desc.SampleDesc.Count > 1))
                return E_INVALIDARG;
            if (FAILED(hr = rtv_layer_range(resource, &view_desc))) return hr;
        }
        else
        {
            UINT layers = desc_layers(&resource->desc);
            view_desc.Format = resource->desc.Format;
            if (resource->desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D)
            {
                view_desc.ViewDimension = layers > 1 ? D3D11_RTV_DIMENSION_TEXTURE1DARRAY
                        : D3D11_RTV_DIMENSION_TEXTURE1D;
                view_desc.Texture1DArray.ArraySize = layers;
            }
            else if (resource->desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
            {
                view_desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE3D;
                view_desc.Texture3D.WSize = resource->desc.DepthOrArraySize;
            }
            else if (resource->desc.SampleDesc.Count > 1)
            {
                view_desc.ViewDimension = layers > 1 ? D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY
                        : D3D11_RTV_DIMENSION_TEXTURE2DMS;
                view_desc.Texture2DMSArray.ArraySize = layers;
            }
            else
            {
                view_desc.ViewDimension = layers > 1 ? D3D11_RTV_DIMENSION_TEXTURE2DARRAY
                        : D3D11_RTV_DIMENSION_TEXTURE2D;
                view_desc.Texture2DArray.ArraySize = layers;
            }
        }
    }
    if (FAILED(hr = resource_view(device, D3D12_GL_VIEW_RTV, resource, target, &view_desc, sizeof(view_desc), NULL,
            0.0f, &view)))
    {
        if (SUCCEEDED(ID3D11Resource_QueryInterface(target, &IID_ID3D11Texture2D, (void **)&target_texture)))
        {
            ID3D11Texture2D_GetDesc(target_texture, &target_desc);
            ID3D11Texture2D_Release(target_texture);
        }
        WARN("Native RTV creation failed for resource %p (%I64ux%u, layers %u, mips %u, format %u, flags %#x), "
                "target %p (%ux%u, array %u, mips %u, format %u, binds %#x), view format %u, dimension %u, hr %#lx.\n",
                iface, resource->desc.Width, resource->desc.Height, resource->desc.DepthOrArraySize,
                resource->desc.MipLevels, resource->desc.Format, resource->desc.Flags,
                target, target_desc.Width, target_desc.Height, target_desc.ArraySize, target_desc.MipLevels,
                target_desc.Format, target_desc.BindFlags, view_desc.Format, view_desc.ViewDimension, hr);
        return hr;
    }
    value.object = &view->IUnknown_iface;
    hr = write_descriptor(device, handle, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, &value);
    d3d12_gl_view_release(view);
    return hr;
}
HRESULT d3d12_gl_rtv_acquire(struct d3d12_gl_device *device, D3D12_CPU_DESCRIPTOR_HANDLE handle,
        struct gl_view **out)
{
    struct gl_descriptor *entry;
    HRESULT hr = E_INVALIDARG;
    *out = NULL;
    d3d12_gl_device_lock(device);
    if ((entry = find_descriptor(device, handle, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, NULL))
            && entry->kind == GL_DESCRIPTOR_RTV)
    {
        if (entry->object) IUnknown_AddRef(entry->object);
        *out = (struct gl_view *)entry->object;
        hr = S_OK;
    }
    d3d12_gl_device_unlock(device);
    return hr;
}
/* The ResourceMinLODClamp of a texture view, 0 for other views. */
static float srv_min_lod_clamp(const D3D12_SHADER_RESOURCE_VIEW_DESC *desc)
{
    switch (desc->ViewDimension)
    {
        case D3D12_SRV_DIMENSION_TEXTURE1D: return desc->Texture1D.ResourceMinLODClamp;
        case D3D12_SRV_DIMENSION_TEXTURE1DARRAY: return desc->Texture1DArray.ResourceMinLODClamp;
        case D3D12_SRV_DIMENSION_TEXTURE2D: return desc->Texture2D.ResourceMinLODClamp;
        case D3D12_SRV_DIMENSION_TEXTURE2DARRAY: return desc->Texture2DArray.ResourceMinLODClamp;
        case D3D12_SRV_DIMENSION_TEXTURE3D: return desc->Texture3D.ResourceMinLODClamp;
        case D3D12_SRV_DIMENSION_TEXTURECUBE: return desc->TextureCube.ResourceMinLODClamp;
        case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY: return desc->TextureCubeArray.ResourceMinLODClamp;
        default: return 0.0f;
    }
}


static HRESULT srv_desc_from_d3d12(const struct gl_resource *resource, const D3D12_SHADER_RESOURCE_VIEW_DESC *desc,
        D3D11_SHADER_RESOURCE_VIEW_DESC *out)
{
    UINT mips = d3d11_mip_count(&resource->desc), layers = desc_layers(&resource->desc);
    BOOL ms = resource->desc.SampleDesc.Count > 1;
    HRESULT hr = S_OK;
    out->Format = desc->Format != DXGI_FORMAT_UNKNOWN ? desc->Format : resource->desc.Format;
    if (!view_format_compatible(resource, out->Format)) return E_INVALIDARG;
    switch (desc->ViewDimension)
    {
        case D3D12_SRV_DIMENSION_TEXTURE1D:
            if (resource->desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D) return E_INVALIDARG;
            out->ViewDimension = D3D11_SRV_DIMENSION_TEXTURE1D;
            out->Texture1D.MostDetailedMip = desc->Texture1D.MostDetailedMip;
            out->Texture1D.MipLevels = desc->Texture1D.MipLevels;
            hr = texture_view_range(out->Texture1D.MostDetailedMip, &out->Texture1D.MipLevels, mips);
            break;
        case D3D12_SRV_DIMENSION_TEXTURE1DARRAY:
            if (resource->desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D) return E_INVALIDARG;
            out->ViewDimension = D3D11_SRV_DIMENSION_TEXTURE1DARRAY;
            out->Texture1DArray.MostDetailedMip = desc->Texture1DArray.MostDetailedMip;
            out->Texture1DArray.MipLevels = desc->Texture1DArray.MipLevels;
            out->Texture1DArray.FirstArraySlice = desc->Texture1DArray.FirstArraySlice;
            out->Texture1DArray.ArraySize = desc->Texture1DArray.ArraySize;
            if (SUCCEEDED(hr = texture_view_range(out->Texture1DArray.MostDetailedMip, &out->Texture1DArray.MipLevels, mips)))
                hr = texture_view_range(out->Texture1DArray.FirstArraySlice, &out->Texture1DArray.ArraySize, layers);
            break;
        case D3D12_SRV_DIMENSION_TEXTURE2D:
            if (resource->desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || ms) return E_INVALIDARG;
            out->ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            out->Texture2D.MostDetailedMip = desc->Texture2D.MostDetailedMip;
            out->Texture2D.MipLevels = desc->Texture2D.MipLevels;
            hr = texture_view_range(out->Texture2D.MostDetailedMip, &out->Texture2D.MipLevels, mips);
            break;
        case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:
            if (resource->desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || ms) return E_INVALIDARG;
            out->ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
            out->Texture2DArray.MostDetailedMip = desc->Texture2DArray.MostDetailedMip;
            out->Texture2DArray.MipLevels = desc->Texture2DArray.MipLevels;
            out->Texture2DArray.FirstArraySlice = desc->Texture2DArray.FirstArraySlice;
            out->Texture2DArray.ArraySize = desc->Texture2DArray.ArraySize;
            if (SUCCEEDED(hr = texture_view_range(out->Texture2DArray.MostDetailedMip, &out->Texture2DArray.MipLevels, mips)))
                hr = texture_view_range(out->Texture2DArray.FirstArraySlice, &out->Texture2DArray.ArraySize, layers);
            break;
        case D3D12_SRV_DIMENSION_TEXTURE2DMS:
            if (resource->desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || !ms) return E_INVALIDARG;
            out->ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMS;
            break;
        case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY:
            if (resource->desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || !ms) return E_INVALIDARG;
            out->ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMSARRAY;
            out->Texture2DMSArray.FirstArraySlice = desc->Texture2DMSArray.FirstArraySlice;
            out->Texture2DMSArray.ArraySize = desc->Texture2DMSArray.ArraySize;
            hr = texture_view_range(out->Texture2DMSArray.FirstArraySlice, &out->Texture2DMSArray.ArraySize, layers);
            break;
        case D3D12_SRV_DIMENSION_TEXTURE3D:
            if (resource->desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D) return E_INVALIDARG;
            out->ViewDimension = D3D11_SRV_DIMENSION_TEXTURE3D;
            out->Texture3D.MostDetailedMip = desc->Texture3D.MostDetailedMip;
            out->Texture3D.MipLevels = desc->Texture3D.MipLevels;
            hr = texture_view_range(out->Texture3D.MostDetailedMip, &out->Texture3D.MipLevels, mips);
            break;
        case D3D12_SRV_DIMENSION_TEXTURECUBE:
            if (resource->desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || ms || layers < 6) return E_INVALIDARG;
            out->ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBE;
            out->TextureCube.MostDetailedMip = desc->TextureCube.MostDetailedMip;
            out->TextureCube.MipLevels = desc->TextureCube.MipLevels;
            hr = texture_view_range(out->TextureCube.MostDetailedMip, &out->TextureCube.MipLevels, mips);
            break;
        case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY:
            if (resource->desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || ms || layers < 6) return E_INVALIDARG;
            out->ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBEARRAY;
            out->TextureCubeArray.MostDetailedMip = desc->TextureCubeArray.MostDetailedMip;
            out->TextureCubeArray.MipLevels = desc->TextureCubeArray.MipLevels;
            out->TextureCubeArray.First2DArrayFace = desc->TextureCubeArray.First2DArrayFace;
            out->TextureCubeArray.NumCubes = desc->TextureCubeArray.NumCubes;
            if (SUCCEEDED(hr = texture_view_range(out->TextureCubeArray.MostDetailedMip,
                    &out->TextureCubeArray.MipLevels, mips)))
            {
                if (out->TextureCubeArray.NumCubes == ~0u)
                    out->TextureCubeArray.NumCubes = (layers - out->TextureCubeArray.First2DArrayFace) / 6;
                if (out->TextureCubeArray.First2DArrayFace + out->TextureCubeArray.NumCubes * 6 > layers)
                    hr = E_INVALIDARG;
            }
            break;
        default:
            WARN("Shader resource view dimension %u is invalid for a texture.\n", desc->ViewDimension);
            return E_INVALIDARG;
    }
    return hr;
}

/* The default view of a texture: all of it, as an array view when it has layers. */
static void default_srv_desc(const struct gl_resource *resource, D3D12_SHADER_RESOURCE_VIEW_DESC *desc)
{
    BOOL array = desc_layers(&resource->desc) > 1, ms = resource->desc.SampleDesc.Count > 1;
    memset(desc, 0, sizeof(*desc));
    desc->Format = resource->desc.Format;
    desc->Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    switch (resource->desc.Dimension)
    {
        case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
            desc->ViewDimension = array ? D3D12_SRV_DIMENSION_TEXTURE1DARRAY : D3D12_SRV_DIMENSION_TEXTURE1D;
            desc->Texture1DArray.MipLevels = ~0u;
            desc->Texture1DArray.ArraySize = ~0u;
            if (!array) desc->Texture1D.MipLevels = ~0u;
            break;
        case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
            desc->ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
            desc->Texture3D.MipLevels = ~0u;
            break;
        default:
            if (ms)
            {
                desc->ViewDimension = array ? D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY : D3D12_SRV_DIMENSION_TEXTURE2DMS;
                desc->Texture2DMSArray.ArraySize = ~0u;
            }
            else if (array)
            {
                desc->ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
                desc->Texture2DArray.MipLevels = ~0u;
                desc->Texture2DArray.ArraySize = ~0u;
            }
            else
            {
                desc->ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                desc->Texture2D.MipLevels = ~0u;
            }
            break;
    }
}

HRESULT d3d12_gl_create_srv(struct d3d12_gl_device *device, ID3D12Resource *iface,
        const D3D12_SHADER_RESOURCE_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE handle)
{
    struct gl_resource *resource = resource_from_iface(iface);
    struct gl_descriptor value = {GL_DESCRIPTOR_SRV};
    D3D11_SHADER_RESOURCE_VIEW_DESC view_desc = {0};
    D3D12_SHADER_RESOURCE_VIEW_DESC default_desc;
    struct gl_view *view;
    ID3D11Resource *target;
    BOOL mapped = FALSE;
    float min_lod;
    UINT i;
    BYTE mapping[4];
    HRESULT hr;
    TRACE("resource %p, desc %p, destination %#Ix.\n", iface, desc, handle.ptr);
    if (desc) TRACE("format %u, dimension %u, mapping %#x.\n",
            desc->Format, desc->ViewDimension, desc->Shader4ComponentMapping);
    if (!iface)
    {
        /* A null descriptor: shader reads return zeros. */
        if (!desc) return E_INVALIDARG;
        return write_descriptor(device, handle, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, &value);
    }
    if (!resource || resource->device != device) return E_INVALIDARG;
    if (resource->desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) return E_INVALIDARG;
    if (desc && desc->Shader4ComponentMapping != D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING)
    {
        for (i = 0; i < 4; ++i)
            if ((mapping[i] = D3D12_DECODE_SHADER_4_COMPONENT_MAPPING(i, desc->Shader4ComponentMapping)) > 5)
                return E_INVALIDARG;
        mapped = TRUE;
    }
    if (is_buffer(resource))
    {
        UINT64 offset;
        ID3D11Buffer *buffer;
        UINT first, count;
        UINT64 byte_offset, byte_size;
        BOOL as_raw;
        if (!desc || desc->ViewDimension != D3D12_SRV_DIMENSION_BUFFER) return E_INVALIDARG;
        d3d12_gl_device_lock(device);
        hr = buffer_view_storage(device, resource, FALSE, &buffer, &offset);
        d3d12_gl_device_unlock(device);
        if (FAILED(hr)) return hr;
        if (FAILED(hr = buffer_view_range(resource, offset, desc->Format, !!(desc->Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW),
                desc->Buffer.StructureByteStride, desc->Buffer.FirstElement, desc->Buffer.NumElements,
                &first, &count, &as_raw, &byte_offset, &byte_size))) return hr;
        if (resource->cpu)
        {
            value.memory = resource->memory;
            value.memory_id = resource->memory->id;
            value.memory_offset = byte_offset;
            value.memory_size = byte_size;
        }
        if (as_raw && desc->Buffer.StructureByteStride && !(desc->Buffer.StructureByteStride % 16) && !(first % 4))
        {
            /* The GL layer reads structures that are whole texels of four
             * words (16-byte strides) as such texels, and others as words; a
             * structured view on a buffer that is not structured in
             * Direct3D 11 is a view of the texels the shader reads. */
            view_desc.Format = DXGI_FORMAT_R32G32B32A32_UINT;
            view_desc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
            view_desc.Buffer.FirstElement = first / 4;
            view_desc.Buffer.NumElements = (count + 3) / 4;
        }
        else if (as_raw)
        {
            view_desc.Format = DXGI_FORMAT_R32_TYPELESS;
            view_desc.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
            view_desc.BufferEx.FirstElement = first;
            view_desc.BufferEx.NumElements = count;
            view_desc.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
        }
        else
        {
            view_desc.Format = desc->Format;
            view_desc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
            view_desc.Buffer.FirstElement = first;
            view_desc.Buffer.NumElements = count;
        }
        target = (ID3D11Resource *)buffer;
    }
    else
    {
        if (!resource->texture) return E_INVALIDARG;
        if (!desc)
        {
            const struct gl_format *format = get_format(resource->desc.Format);
            if (format->flags & FORMAT_TYPELESS) return E_INVALIDARG;
            default_srv_desc(resource, &default_desc);
            desc = &default_desc;
        }
        if (FAILED(hr = srv_desc_from_d3d12(resource, desc, &view_desc))) return hr;
        target = resource->texture;
    }
    min_lod = desc ? srv_min_lod_clamp(desc) : 0.0f;
    if (FAILED(hr = resource_view(device, D3D12_GL_VIEW_SRV, resource, target, &view_desc, sizeof(view_desc),
            mapped ? mapping : NULL, min_lod, &view)))
    {
        WARN("Failed to create a shader resource view: format %u, dimension %u, hr %#lx.\n",
                view_desc.Format, view_desc.ViewDimension, hr);
        return hr;
    }
    value.object = &view->IUnknown_iface;
    value.resource = iface;
    hr = write_descriptor(device, handle, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, &value);
    d3d12_gl_view_release(view);
    return hr;
}

HRESULT d3d12_gl_create_uav(struct d3d12_gl_device *device, ID3D12Resource *iface, ID3D12Resource *counter_iface,
        const D3D12_UNORDERED_ACCESS_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE handle)
{
    struct gl_resource *resource = resource_from_iface(iface), *counter = resource_from_iface(counter_iface);
    struct gl_descriptor value = {GL_DESCRIPTOR_UAV};
    D3D11_UNORDERED_ACCESS_VIEW_DESC view_desc = {0};
    struct gl_view *view;
    ID3D11Resource *target;
    UINT mips, layers;
    HRESULT hr = S_OK;
    TRACE("resource %p, counter %p, desc %p, destination %#Ix.\n", iface, counter_iface, desc, handle.ptr);
    if (!iface)
    {
        if (!desc || counter_iface) return E_INVALIDARG;
        return write_descriptor(device, handle, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, &value);
    }
    if (!resource || resource->device != device
            || !(resource->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) return E_INVALIDARG;
    if (counter_iface && (!counter || counter->device != device || !is_buffer(counter))) return E_INVALIDARG;
    if (is_buffer(resource))
    {
        UINT64 offset;
        ID3D11Buffer *buffer;
        UINT first, count;
        UINT64 byte_offset, byte_size;
        BOOL as_raw;
        if (!desc || desc->ViewDimension != D3D12_UAV_DIMENSION_BUFFER) return E_INVALIDARG;
        if (counter)
        {
            if (!desc->Buffer.StructureByteStride || desc->Buffer.CounterOffsetInBytes % D3D12_UAV_COUNTER_PLACEMENT_ALIGNMENT
                    || desc->Buffer.CounterOffsetInBytes > counter->desc.Width
                    || counter->desc.Width - desc->Buffer.CounterOffsetInBytes < 4) return E_INVALIDARG;
            value.counter = counter_iface;
            value.counter_offset = desc->Buffer.CounterOffsetInBytes;
        }
        d3d12_gl_device_lock(device);
        hr = buffer_view_storage(device, resource, TRUE, &buffer, &offset);
        d3d12_gl_device_unlock(device);
        if (FAILED(hr)) return hr;
        if (FAILED(hr = buffer_view_range(resource, offset, desc->Format, !!(desc->Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW),
                desc->Buffer.StructureByteStride, desc->Buffer.FirstElement, desc->Buffer.NumElements,
                &first, &count, &as_raw, &byte_offset, &byte_size))) return hr;
        if (resource->cpu)
        {
            value.memory = resource->memory;
            value.memory_id = resource->memory->id;
            value.memory_offset = byte_offset;
            value.memory_size = byte_size;
        }
        view_desc.Format = as_raw ? DXGI_FORMAT_R32_TYPELESS : desc->Format;
        view_desc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        view_desc.Buffer.FirstElement = first;
        view_desc.Buffer.NumElements = count;
        view_desc.Buffer.Flags = (as_raw ? D3D11_BUFFER_UAV_FLAG_RAW : 0) | (counter ? D3D11_BUFFER_UAV_FLAG_COUNTER : 0);
        target = (ID3D11Resource *)buffer;
    }
    else
    {
        if (!resource->texture || counter_iface) return E_INVALIDARG;
        mips = d3d11_mip_count(&resource->desc);
        layers = desc_layers(&resource->desc);
        target = resource->texture;
        if (!desc)
        {
            if (get_format(resource->desc.Format)->flags & FORMAT_TYPELESS) return E_INVALIDARG;
            view_desc.Format = resource->desc.Format;
            switch (resource->desc.Dimension)
            {
                case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
                    view_desc.ViewDimension = layers > 1 ? D3D11_UAV_DIMENSION_TEXTURE1DARRAY : D3D11_UAV_DIMENSION_TEXTURE1D;
                    view_desc.Texture1DArray.ArraySize = layers;
                    break;
                case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
                    view_desc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE3D;
                    view_desc.Texture3D.WSize = resource->desc.DepthOrArraySize;
                    break;
                default:
                    view_desc.ViewDimension = layers > 1 ? D3D11_UAV_DIMENSION_TEXTURE2DARRAY : D3D11_UAV_DIMENSION_TEXTURE2D;
                    view_desc.Texture2DArray.ArraySize = layers;
                    break;
            }
        }
        else
        {
            view_desc.Format = desc->Format != DXGI_FORMAT_UNKNOWN ? desc->Format : resource->desc.Format;
            if (!view_format_compatible(resource, view_desc.Format)) return E_INVALIDARG;
            switch (desc->ViewDimension)
            {
                case D3D12_UAV_DIMENSION_TEXTURE1D:
                    if (resource->desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D) return E_INVALIDARG;
                    view_desc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE1D;
                    view_desc.Texture1D.MipSlice = desc->Texture1D.MipSlice;
                    if (desc->Texture1D.MipSlice >= mips) return E_INVALIDARG;
                    break;
                case D3D12_UAV_DIMENSION_TEXTURE1DARRAY:
                    if (resource->desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D) return E_INVALIDARG;
                    view_desc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE1DARRAY;
                    view_desc.Texture1DArray.MipSlice = desc->Texture1DArray.MipSlice;
                    view_desc.Texture1DArray.FirstArraySlice = desc->Texture1DArray.FirstArraySlice;
                    view_desc.Texture1DArray.ArraySize = desc->Texture1DArray.ArraySize;
                    if (desc->Texture1DArray.MipSlice >= mips) return E_INVALIDARG;
                    hr = texture_view_range(view_desc.Texture1DArray.FirstArraySlice, &view_desc.Texture1DArray.ArraySize, layers);
                    break;
                case D3D12_UAV_DIMENSION_TEXTURE2D:
                    if (resource->desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) return E_INVALIDARG;
                    if (desc->Texture2D.MipSlice >= mips) return E_INVALIDARG;
                    view_desc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
                    view_desc.Texture2D.MipSlice = desc->Texture2D.MipSlice;
                    break;
                case D3D12_UAV_DIMENSION_TEXTURE2DARRAY:
                    if (resource->desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) return E_INVALIDARG;
                    view_desc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
                    view_desc.Texture2DArray.MipSlice = desc->Texture2DArray.MipSlice;
                    view_desc.Texture2DArray.FirstArraySlice = desc->Texture2DArray.FirstArraySlice;
                    view_desc.Texture2DArray.ArraySize = desc->Texture2DArray.ArraySize;
                    if (desc->Texture2DArray.MipSlice >= mips) return E_INVALIDARG;
                    hr = texture_view_range(view_desc.Texture2DArray.FirstArraySlice, &view_desc.Texture2DArray.ArraySize, layers);
                    break;
                case D3D12_UAV_DIMENSION_TEXTURE3D:
                    if (resource->desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D) return E_INVALIDARG;
                    view_desc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE3D;
                    view_desc.Texture3D.MipSlice = desc->Texture3D.MipSlice;
                    view_desc.Texture3D.FirstWSlice = desc->Texture3D.FirstWSlice;
                    view_desc.Texture3D.WSize = desc->Texture3D.WSize;
                    if (desc->Texture3D.MipSlice >= mips) return E_INVALIDARG;
                    hr = texture_view_range(view_desc.Texture3D.FirstWSlice, &view_desc.Texture3D.WSize,
                            mip_extent(resource->desc.DepthOrArraySize, desc->Texture3D.MipSlice));
                    break;
                default:
                    WARN("Unordered access view dimension %u is invalid for a texture.\n", desc->ViewDimension);
                    return E_INVALIDARG;
            }
            if (FAILED(hr)) return hr;
        }
    }
    /* A view with a counter holds the counter's value, so it belongs to its descriptor. */
    if (counter)
    {
        hr = d3d12_gl_view_create(device, D3D12_GL_VIEW_UAV, target, &view_desc, sizeof(view_desc), NULL, 0.0f, &view);
        ++d3d12_gl_perf.views_created;
    }
    else hr = resource_view(device, D3D12_GL_VIEW_UAV, resource, target, &view_desc, sizeof(view_desc), NULL, 0.0f, &view);
    if (FAILED(hr))
    {
        WARN("Failed to create an unordered access view: format %u, dimension %u, hr %#lx.\n",
                view_desc.Format, view_desc.ViewDimension, hr);
        return hr;
    }
    value.object = &view->IUnknown_iface;
    value.resource = iface;
    hr = write_descriptor(device, handle, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, &value);
    d3d12_gl_view_release(view);
    return hr;
}
HRESULT d3d12_gl_create_cbv(struct d3d12_gl_device *device, const D3D12_CONSTANT_BUFFER_VIEW_DESC *desc,
        D3D12_CPU_DESCRIPTOR_HANDLE handle)
{
    struct gl_descriptor value = {GL_DESCRIPTOR_CBV};
    TRACE("desc %p, destination %#Ix.\n", desc, handle.ptr);
    if (desc && desc->BufferLocation)
    {
        if (desc->BufferLocation % D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT
                || desc->SizeInBytes % D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT
                || desc->SizeInBytes > D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16
                || desc->BufferLocation > ~(UINT64)0 - desc->SizeInBytes) return E_INVALIDARG;
        value.cbv = *desc;
    }
    return write_descriptor(device, handle, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, &value);
}
HRESULT d3d12_gl_create_sampler(struct d3d12_gl_device *device, const D3D12_SAMPLER_DESC *desc,
        D3D12_CPU_DESCRIPTOR_HANDLE handle)
{
    struct gl_descriptor value = {GL_DESCRIPTOR_SAMPLER};
    D3D11_SAMPLER_DESC sampler_desc;
    struct gl_sampler *sampler;
    HRESULT hr;
    TRACE("desc %p, destination %#Ix.\n", desc, handle.ptr);
    if (!desc) return E_INVALIDARG;
    if ((UINT)desc->Filter >= 0x100) return E_NOTIMPL; /* Minimum/maximum reduction filters. */
    sampler_desc.Filter = (D3D11_FILTER)desc->Filter;
    sampler_desc.AddressU = (D3D11_TEXTURE_ADDRESS_MODE)desc->AddressU;
    sampler_desc.AddressV = (D3D11_TEXTURE_ADDRESS_MODE)desc->AddressV;
    sampler_desc.AddressW = (D3D11_TEXTURE_ADDRESS_MODE)desc->AddressW;
    sampler_desc.MipLODBias = desc->MipLODBias;
    sampler_desc.MaxAnisotropy = min(desc->MaxAnisotropy, D3D12_MAX_MAXANISOTROPY);
    if (D3D12_DECODE_IS_ANISOTROPIC_FILTER(desc->Filter) && !sampler_desc.MaxAnisotropy) sampler_desc.MaxAnisotropy = 1;
    sampler_desc.ComparisonFunc = (D3D11_COMPARISON_FUNC)desc->ComparisonFunc;
    if (!sampler_desc.ComparisonFunc) sampler_desc.ComparisonFunc = D3D11_COMPARISON_NEVER;
    memcpy(sampler_desc.BorderColor, desc->BorderColor, sizeof(sampler_desc.BorderColor));
    sampler_desc.MinLOD = desc->MinLOD;
    sampler_desc.MaxLOD = desc->MaxLOD;
    if (FAILED(hr = d3d12_gl_sampler_create(device, &sampler_desc, &sampler))) return hr;
    value.object = (IUnknown *)sampler;
    hr = write_descriptor(device, handle, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, &value);
    d3d12_gl_sampler_release(sampler);
    return hr;
}

/* Copies as many descriptors as both lists of ranges hold, in order. Sources
 * are read before any destination is written: overlapping ranges copy the
 * sources' earlier contents. */
HRESULT d3d12_gl_copy_descriptors(struct d3d12_gl_device *device, UINT dst_count,
        const D3D12_CPU_DESCRIPTOR_HANDLE *dst_starts, const UINT *dst_sizes, UINT src_count,
        const D3D12_CPU_DESCRIPTOR_HANDLE *src_starts, const UINT *src_sizes, D3D12_DESCRIPTOR_HEAP_TYPE type)
{
    struct gl_descriptor *snapshots, **destinations, *entry;
    UINT64 dst_total = 0, src_total = 0, total;
    SIZE_T index, j;
    UINT i, count;
    HRESULT hr = S_OK;
    ++d3d12_gl_perf.descriptor_copies;
    if (!d3d12_gl_descriptor_size(type)) return E_INVALIDARG;
    if ((dst_count && !dst_starts) || (src_count && !src_starts)) return E_INVALIDARG;
    for (i = 0; i < dst_count; ++i) dst_total += dst_sizes ? dst_sizes[i] : 1;
    for (i = 0; i < src_count; ++i) src_total += src_sizes ? src_sizes[i] : 1;
    if (dst_total != src_total) WARN("Copying %I64u descriptors to %I64u.\n", src_total, dst_total);
    if (!(total = min(dst_total, src_total))) return S_OK;
    if (total > ~(SIZE_T)0 / sizeof(*snapshots)) return E_OUTOFMEMORY;
    if (!(snapshots = calloc((SIZE_T)total, sizeof(*snapshots)))) return E_OUTOFMEMORY;
    if (!(destinations = calloc((SIZE_T)total, sizeof(*destinations))))
    { free(snapshots); return E_OUTOFMEMORY; }
    d3d12_gl_device_lock(device);
    for (i = 0, index = 0; i < dst_count && index < total; ++i)
    {
        count = min(dst_sizes ? dst_sizes[i] : 1, total - index);
        if (!count) continue;
        if (!(entry = find_descriptor(device, dst_starts[i], type, count, NULL))) { hr = E_INVALIDARG; goto done; }
        for (j = 0; j < count; ++j) destinations[index++] = &entry[j];
    }
    for (i = 0, index = 0; i < src_count && index < total; ++i)
    {
        count = min(src_sizes ? src_sizes[i] : 1, total - index);
        if (!count) continue;
        if (!(entry = find_descriptor(device, src_starts[i], type, count, NULL))) { hr = E_INVALIDARG; goto done; }
        for (j = 0; j < count; ++j)
        {
            snapshots[index] = entry[j];
            if (snapshots[index].object) IUnknown_AddRef(snapshots[index].object);
            ++index;
        }
    }
    for (index = 0; index < total; ++index)
    {
        descriptor_cleanup(destinations[index]);
        *destinations[index] = snapshots[index];
        snapshots[index].object = NULL; /* Ownership transferred. */
    }
 done:
    for (index = 0; index < total; ++index) descriptor_cleanup(&snapshots[index]);
    d3d12_gl_device_unlock(device);
    free(destinations);
    free(snapshots);
    return hr;
}


HRESULT d3d12_gl_uav_acquire(struct d3d12_gl_device *device, D3D12_GPU_VIRTUAL_ADDRESS address,
        struct gl_view **out)
{
    struct gl_resource *resource;
    D3D11_BUFFER_DESC buffer_desc;
    HRESULT hr = E_INVALIDARG;
    *out = NULL;
    d3d12_gl_device_lock(device);
    for (resource = device->buffers; resource; resource = resource->next)
    {
        if (resource->gpu_address != address || !resource->uav) continue;
        /* A root UAV carries an address, not the bounds of a particular
         * resource wrapper. Aliases with this same address may have different
         * widths. Resolve to the shared storage suffix, independent of which
         * wrapper happens to be first in the address registry. */
        ID3D11Buffer_GetDesc(resource->buffer, &buffer_desc);
        hr = create_buffer_uav(device, resource->buffer, resource->buffer_offset,
                buffer_desc.ByteWidth - resource->buffer_offset, out);
        break;
    }
    d3d12_gl_device_unlock(device);
    return hr;
}

HRESULT d3d12_gl_create_dsv(struct d3d12_gl_device *device, ID3D12Resource *iface,
        const D3D12_DEPTH_STENCIL_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE handle)
{
    struct gl_resource *resource = resource_from_iface(iface);
    struct gl_descriptor value = {GL_DESCRIPTOR_DSV};
    D3D11_DEPTH_STENCIL_VIEW_DESC view_desc = {0};
    struct gl_view *view;
    UINT layers;
    HRESULT hr;
    TRACE("resource %p, desc %p, destination %#Ix.\n", iface, desc, handle.ptr);
    if (desc) TRACE("DSV format %u, dimension %u, flags %#x, mip %u.\n",
            desc->Format, desc->ViewDimension, desc->Flags, desc->Texture2D.MipSlice);
    if (!iface)
    {
        if (!desc) return E_INVALIDARG;
        return write_descriptor(device, handle, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, &value);
    }
    if (!resource || resource->device != device || !resource->texture
            || !depth_view_format(resource->desc.Format) || !(resource->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))
        return E_INVALIDARG;
    if (typeless_depth_format(resource->desc.Format)
            && (!desc || desc->Format != typeless_depth_format(resource->desc.Format))) return E_INVALIDARG;
    if (desc && desc->Format != DXGI_FORMAT_UNKNOWN && desc->Format != depth_view_format(resource->desc.Format))
        return E_INVALIDARG;
    layers = desc_layers(&resource->desc);
    view_desc.Format = depth_view_format(resource->desc.Format);
    if (!desc)
    {
        if (resource->desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D)
        {
            view_desc.ViewDimension = layers > 1 ? D3D11_DSV_DIMENSION_TEXTURE1DARRAY : D3D11_DSV_DIMENSION_TEXTURE1D;
            view_desc.Texture1DArray.ArraySize = layers;
        }
        else if (resource->desc.SampleDesc.Count > 1)
        {
            view_desc.ViewDimension = layers > 1 ? D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY : D3D11_DSV_DIMENSION_TEXTURE2DMS;
            view_desc.Texture2DMSArray.ArraySize = layers;
        }
        else
        {
            view_desc.ViewDimension = layers > 1 ? D3D11_DSV_DIMENSION_TEXTURE2DARRAY : D3D11_DSV_DIMENSION_TEXTURE2D;
            view_desc.Texture2DArray.ArraySize = layers;
        }
    }
    else
    {
        if (desc->Flags & ~(D3D12_DSV_FLAG_READ_ONLY_DEPTH | D3D12_DSV_FLAG_READ_ONLY_STENCIL)) return E_INVALIDARG;
        view_desc.Flags = (desc->Flags & D3D12_DSV_FLAG_READ_ONLY_DEPTH ? D3D11_DSV_READ_ONLY_DEPTH : 0)
                | (desc->Flags & D3D12_DSV_FLAG_READ_ONLY_STENCIL ? D3D11_DSV_READ_ONLY_STENCIL : 0);
        switch (desc->ViewDimension)
        {
            case D3D12_DSV_DIMENSION_TEXTURE1D:
                view_desc.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE1D;
                view_desc.Texture1D.MipSlice = desc->Texture1D.MipSlice;
                break;
            case D3D12_DSV_DIMENSION_TEXTURE1DARRAY:
                view_desc.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE1DARRAY;
                view_desc.Texture1DArray.MipSlice = desc->Texture1DArray.MipSlice;
                view_desc.Texture1DArray.FirstArraySlice = desc->Texture1DArray.FirstArraySlice;
                view_desc.Texture1DArray.ArraySize = desc->Texture1DArray.ArraySize;
                break;
            case D3D12_DSV_DIMENSION_TEXTURE2D:
                view_desc.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
                view_desc.Texture2D.MipSlice = desc->Texture2D.MipSlice;
                break;
            case D3D12_DSV_DIMENSION_TEXTURE2DARRAY:
                view_desc.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DARRAY;
                view_desc.Texture2DArray.MipSlice = desc->Texture2DArray.MipSlice;
                view_desc.Texture2DArray.FirstArraySlice = desc->Texture2DArray.FirstArraySlice;
                view_desc.Texture2DArray.ArraySize = desc->Texture2DArray.ArraySize;
                break;
            case D3D12_DSV_DIMENSION_TEXTURE2DMS:
                view_desc.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DMS;
                break;
            case D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY:
                view_desc.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY;
                view_desc.Texture2DMSArray.FirstArraySlice = desc->Texture2DMSArray.FirstArraySlice;
                view_desc.Texture2DMSArray.ArraySize = desc->Texture2DMSArray.ArraySize;
                break;
            default:
                return E_INVALIDARG;
        }
        if ((view_desc.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2DMS
                || view_desc.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY) != (resource->desc.SampleDesc.Count > 1))
            return E_INVALIDARG;
        if (view_desc.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE1DARRAY
                && FAILED(hr = texture_view_range(view_desc.Texture1DArray.FirstArraySlice,
                &view_desc.Texture1DArray.ArraySize, layers))) return hr;
        if (view_desc.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2DARRAY
                && FAILED(hr = texture_view_range(view_desc.Texture2DArray.FirstArraySlice,
                &view_desc.Texture2DArray.ArraySize, layers))) return hr;
        if (view_desc.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY
                && FAILED(hr = texture_view_range(view_desc.Texture2DMSArray.FirstArraySlice,
                &view_desc.Texture2DMSArray.ArraySize, layers))) return hr;
    }
    if (FAILED(hr = resource_view(device, D3D12_GL_VIEW_DSV, resource, resource->texture, &view_desc,
            sizeof(view_desc), NULL, 0.0f, &view))) return hr;
    value.object = &view->IUnknown_iface;
    hr = write_descriptor(device, handle, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, &value);
    d3d12_gl_view_release(view);
    return hr;
}

HRESULT d3d12_gl_dsv_acquire(struct d3d12_gl_device *device, D3D12_CPU_DESCRIPTOR_HANDLE handle,
        struct gl_view **out)
{
    struct gl_descriptor *entry;
    HRESULT hr = E_INVALIDARG;
    *out = NULL;
    d3d12_gl_device_lock(device);
    if ((entry = find_descriptor(device, handle, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, NULL))
            && entry->kind == GL_DESCRIPTOR_DSV)
    {
        if (entry->object) IUnknown_AddRef(entry->object);
        *out = (struct gl_view *)entry->object;
        hr = S_OK;
    }
    d3d12_gl_device_unlock(device);
    return hr;
}

static HRESULT STDMETHODCALLTYPE memory_heap_QueryInterface(ID3D12Heap *iface, REFIID iid, void **out)
{
    if (!out) return E_POINTER;
    *out = NULL;
    if (!IsEqualGUID(iid, &IID_IUnknown) && !IsEqualGUID(iid, &IID_ID3D12Object)
            && !IsEqualGUID(iid, &IID_ID3D12DeviceChild) && !IsEqualGUID(iid, &IID_ID3D12Pageable)
            && !IsEqualGUID(iid, &IID_ID3D12Heap) && !IsEqualGUID(iid, &IID_ID3D12Heap1)) return E_NOINTERFACE;
    *out = iface;
    ID3D12Heap_AddRef(iface);
    return S_OK;
}
static ULONG STDMETHODCALLTYPE memory_heap_AddRef(ID3D12Heap *iface)
{
    struct gl_memory_heap *heap = memory_heap_from_iface(iface);
    ULONG ref = InterlockedIncrement(&heap->refcount);
    /* A heap that only placed resources keep alive gains references again
     * through addresses that resolve to it. */
    if (ref == 1) InterlockedIncrement(&heap->internal);
    return ref;
}
static void buffer_slot_destroy(struct d3d12_gl_device *device, struct gl_buffer_slot *slot)
{
    if (slot->buffer)
    {
        d3d12_gl_device_lock(device);
        d3d12_gl_view_cache_purge(device, (ID3D11Resource *)slot->buffer);
        d3d12_gl_device_unlock(device);
    }
    buffer_storage_destroy(slot->storage);
    d3d12_gl_view_release(slot->uav);
    if (slot->buffer) ID3D11Buffer_Release(slot->buffer);
    free(slot);
}

static void memory_heap_destroy(struct gl_memory_heap *heap)
{
    struct d3d12_gl_device *device = heap->device;
    struct gl_buffer_slot *buffer_slot, *next_buffer_slot;
    struct gl_texture_slot *slot, *next;
    for (slot = heap->textures; slot; slot = next)
    {
        next = slot->next;
        compressed_texture_destroy(slot->compressed);
        view_cache_purge(device, slot->texture);
        ID3D11Resource_Release(slot->texture);
        free(slot);
    }
    for (buffer_slot = heap->buffers; buffer_slot; buffer_slot = next_buffer_slot)
    {
        next_buffer_slot = buffer_slot->next;
        buffer_slot_destroy(device, buffer_slot);
    }
    d3d12_gl_device_lock(device);
    cpu_memory_cleanup(device, &heap->memory);
    d3d12_gl_device_unlock(device);
    d3d12_gl_private_destroy(&heap->ID3D12Heap_iface);
    free(heap);
    ID3D12Device9_Release(&device->ID3D12Device_iface);
}
static ULONG STDMETHODCALLTYPE memory_heap_Release(ID3D12Heap *iface)
{
    struct gl_memory_heap *heap = memory_heap_from_iface(iface);
    ULONG ref = InterlockedDecrement(&heap->refcount);
    if (!ref) memory_heap_release_internal(heap);
    return ref;
}
static HRESULT STDMETHODCALLTYPE memory_heap_GetPrivateData(ID3D12Heap *iface, REFGUID guid, UINT *size, void *data)
{
    return d3d12_gl_private_get(iface, guid, size, data);
}
static HRESULT STDMETHODCALLTYPE memory_heap_SetPrivateData(ID3D12Heap *iface, REFGUID guid, UINT size, const void *data)
{
    return d3d12_gl_private_set(iface, guid, size, data);
}
static HRESULT STDMETHODCALLTYPE memory_heap_SetPrivateDataInterface(ID3D12Heap *iface, REFGUID guid, const IUnknown *data)
{
    return d3d12_gl_private_set_interface(iface, guid, data);
}
static HRESULT STDMETHODCALLTYPE memory_heap_SetName(ID3D12Heap *iface, const WCHAR *name)
{
    return d3d12_gl_private_set_name(iface, name);
}
static HRESULT STDMETHODCALLTYPE memory_heap_GetDevice(ID3D12Heap *iface, REFIID iid, void **out)
{ return ID3D12Device9_QueryInterface(&memory_heap_from_iface(iface)->device->ID3D12Device_iface, iid, out); }
static D3D12_HEAP_DESC * STDMETHODCALLTYPE memory_heap_GetDesc(ID3D12Heap *iface, D3D12_HEAP_DESC *out)
{ *out = memory_heap_from_iface(iface)->desc; return out; }
static HRESULT STDMETHODCALLTYPE memory_heap_GetProtectedResourceSession(ID3D12Heap1 *iface,
        REFIID iid, void **session)
{
    if (session) *session = NULL;
    return DXGI_ERROR_NOT_FOUND;
}
static const struct gl_memory_heap_vtbl memory_heap_vtbl =
{
    {
        memory_heap_QueryInterface, memory_heap_AddRef, memory_heap_Release,
        memory_heap_GetPrivateData, memory_heap_SetPrivateData, memory_heap_SetPrivateDataInterface,
        memory_heap_SetName, memory_heap_GetDevice, memory_heap_GetDesc,
    },
    memory_heap_GetProtectedResourceSession,
};

HRESULT d3d12_gl_memory_heap_create(struct d3d12_gl_device *device, const D3D12_HEAP_DESC *desc,
        REFIID iid, void **out)
{
    struct gl_memory_heap *heap;
    void *object;
    HRESULT hr = S_OK;
    UINT64 alignment, allocation_size;
    if (out) *out = NULL;
    if (!desc || !desc->SizeInBytes) return E_INVALIDARG;
    alignment = desc->Alignment ? desc->Alignment : D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    if ((alignment != D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT && alignment != D3D12_DEFAULT_MSAA_RESOURCE_PLACEMENT_ALIGNMENT)
            || (desc->Flags & D3D12_HEAP_FLAG_ALLOW_DISPLAY) || !valid_heap_properties(device, &desc->Properties))
        return E_INVALIDARG;
    if (desc->SizeInBytes > ~(UINT64)0 - (alignment - 1)) return E_OUTOFMEMORY;
    allocation_size = (desc->SizeInBytes + alignment - 1) & ~(alignment - 1);
    if ((UINT64)(SIZE_T)allocation_size != allocation_size) return E_OUTOFMEMORY;
    if (!(heap = calloc(1, sizeof(*heap)))) return E_OUTOFMEMORY;
    heap->cpu_visible = cpu_visible_properties(&desc->Properties);
    if (heap->cpu_visible && FAILED(hr = cpu_memory_init(&heap->memory, desc->SizeInBytes,
            desc->Properties.Type == D3D12_HEAP_TYPE_CUSTOM)))
    {
        free(heap);
        return hr;
    }
    heap->ID3D12Heap_iface.lpVtbl = &memory_heap_vtbl.heap;
    heap->refcount = 1;
    heap->internal = 1;
    heap->device = device;
    heap->desc = *desc;
    heap->desc.Alignment = alignment;
    if (!heap->desc.Properties.CreationNodeMask) heap->desc.Properties.CreationNodeMask = 1;
    if (!heap->desc.Properties.VisibleNodeMask) heap->desc.Properties.VisibleNodeMask = 1;
    ID3D12Device9_AddRef(&device->ID3D12Device_iface);
    /* Virtual addresses are opaque device-local tokens. Reserve the entire heap
     * once, so overlapping placed buffers expose the same address range. */
    hr = allocate_gpu_address(device, allocation_size, &heap->gpu_address);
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

HRESULT d3d12_gl_existing_heap_create(struct d3d12_gl_device *device, void *data, SIZE_T size,
        BOOL mapped_view, REFIID iid, void **out)
{
    const UINT64 alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    struct gl_memory_heap *heap;
    UINT64 allocation_size;
    void *object;
    HRESULT hr;

    if (out) *out = NULL;
    if (!data || !size || size > ~(UINT64)0 - (alignment - 1))
    {
        if (mapped_view && data) UnmapViewOfFile(data);
        return E_INVALIDARG;
    }
    allocation_size = ((UINT64)size + alignment - 1) & ~(alignment - 1);
    if (!(heap = calloc(1, sizeof(*heap))))
    {
        if (mapped_view) UnmapViewOfFile(data);
        return E_OUTOFMEMORY;
    }
    heap->ID3D12Heap_iface.lpVtbl = &memory_heap_vtbl.heap;
    heap->refcount = 1;
    heap->internal = 1;
    heap->device = device;
    heap->cpu_visible = TRUE;
    heap->desc.SizeInBytes = size;
    heap->desc.Properties.Type = D3D12_HEAP_TYPE_CUSTOM;
    heap->desc.Properties.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_BACK;
    heap->desc.Properties.MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
    heap->desc.Properties.CreationNodeMask = 1;
    heap->desc.Properties.VisibleNodeMask = 1;
    heap->desc.Alignment = alignment;
    heap->desc.Flags = D3D12_HEAP_FLAG_SHARED | D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER;
    heap->memory.data = data;
    heap->memory.size = size;
    heap->memory.allocation = size;
    heap->memory.mapped_view = mapped_view;
    heap->memory.bind_flags = D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER
            | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_STREAM_OUTPUT | D3D11_BIND_UNORDERED_ACCESS;
    ID3D12Device9_AddRef(&device->ID3D12Device_iface);
    hr = allocate_gpu_address(device, allocation_size, &heap->gpu_address);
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

static HRESULT create_placed_texture(struct d3d12_gl_device *device, struct gl_memory_heap *heap,
        struct gl_resource *resource, UINT64 offset, UINT64 size)
{
    const D3D12_RESOURCE_DESC *desc = &resource->desc;
    struct gl_texture_slot *slot, **previous;
    HRESULT hr = S_OK;
    d3d12_gl_device_lock(device);
    /* A slot keeps its texture while the same description is placed at the
     * same offset again. A different description reuses the heap range: slots
     * no resource refers to are released, and slots still in use alias it. */
    for (previous = &heap->textures; (slot = *previous);)
    {
        if (offset >= slot->offset + slot->size || slot->offset >= offset + size)
        { previous = &slot->next; continue; }
        /* Compare normalized description fields, never API structure padding. */
        if (offset == slot->offset && size == slot->size && desc->Dimension == slot->desc.Dimension
                && desc->Width == slot->desc.Width && desc->Height == slot->desc.Height
                && desc->Flags == slot->desc.Flags && desc->Format == slot->desc.Format
                && desc->DepthOrArraySize == slot->desc.DepthOrArraySize && desc->MipLevels == slot->desc.MipLevels
                && desc->SampleDesc.Count == slot->desc.SampleDesc.Count
                && desc->SampleDesc.Quality == slot->desc.SampleDesc.Quality)
            break;
        if (slot->users) { previous = &slot->next; continue; }
        *previous = slot->next;
        compressed_texture_destroy(slot->compressed);
        view_cache_purge(device, slot->texture);
        ID3D11Resource_Release(slot->texture);
        free(slot);
    }
    if (!slot)
    {
        if (!(slot = calloc(1, sizeof(*slot)))) hr = E_OUTOFMEMORY;
        else if (FAILED(hr = create_d3d11_texture(device, desc, &slot->texture))) { free(slot); slot = NULL; }
        else
        {
            d3d12_gl_perf.texture_bytes_created += size;
            if (retained_block_format(desc->Format)
                    && !(slot->compressed = compressed_texture_create(subresource_count(desc))))
            {
                ID3D11Resource_Release(slot->texture);
                free(slot);
                slot = NULL;
                hr = E_OUTOFMEMORY;
            }
            else
            {
                slot->offset = offset;
                slot->size = size;
                slot->desc = *desc;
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
        ID3D11Resource_AddRef(resource->texture);
    }
    d3d12_gl_device_unlock(device);
    return hr;
}

/* Placing a buffer of the same size and use at the same offset again takes over the slot's Direct3D 11 buffer.
 * Programs place and release buffers of a few layouts in one range in turn, so slots no resource refers to stay,
 * the least recently placed going first, while their bytes exceed the heap's size. */
static HRESULT create_placed_buffer(struct d3d12_gl_device *device, struct gl_memory_heap *heap,
        struct gl_resource *resource, UINT64 offset)
{
    BOOL unordered_access = !!(resource->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    struct gl_buffer_slot *slot, **previous, **oldest;
    UINT64 size = resource->desc.Width;
    HRESULT hr = S_OK;

    d3d12_gl_device_lock(device);
    for (previous = &heap->buffers; (slot = *previous); previous = &slot->next)
        if (offset == slot->offset && size == slot->size && unordered_access == slot->unordered_access) break;
    if (slot)
    {
        *previous = slot->next;
        if (!slot->users) heap->unused_buffer_bytes -= slot->size;
        ++d3d12_gl_perf.placed_buffers_reused;
    }
    else if (!(slot = calloc(1, sizeof(*slot)))) hr = E_OUTOFMEMORY;
    else if (FAILED(hr = create_gpu_buffer(device, size, unordered_access, &slot->buffer))
            || (unordered_access && FAILED(hr = create_buffer_uav(device, slot->buffer, 0, size, &slot->uav))))
    {
        buffer_slot_destroy(device, slot);
        slot = NULL;
    }
    else
    {
        TRACE("heap %p of %s bytes: new slot at %s, %s bytes, unordered access %u.\n", heap,
                wine_dbgstr_longlong(heap->desc.SizeInBytes), wine_dbgstr_longlong(offset),
                wine_dbgstr_longlong(size), unordered_access);
        slot->storage = buffer_storage_create(device, size);
        slot->offset = offset;
        slot->size = size;
        slot->unordered_access = unordered_access;
        ++d3d12_gl_perf.placed_buffers_made;
    }
    if (SUCCEEDED(hr))
    {
        slot->next = heap->buffers;
        heap->buffers = slot;
        ++slot->users;
        resource->buffer_slot = slot;
        resource->storage = slot->storage;
        resource->buffer = slot->buffer;
        ID3D11Buffer_AddRef(resource->buffer);
        d3d12_gl_view_addref(resource->uav = slot->uav);
        while (heap->unused_buffer_bytes > heap->desc.SizeInBytes)
        {
            for (oldest = NULL, previous = &heap->buffers; *previous; previous = &(*previous)->next)
                if (!(*previous)->users) oldest = previous;
            slot = *oldest;
            *oldest = slot->next;
            heap->unused_buffer_bytes -= slot->size;
            buffer_slot_destroy(device, slot);
        }
    }
    d3d12_gl_device_unlock(device);
    return hr;
}

HRESULT d3d12_gl_placed_resource_create(struct d3d12_gl_device *device, ID3D12Heap *iface, UINT64 offset,
        const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE *clear,
        REFIID iid, void **out)
{
    struct gl_memory_heap *heap = memory_heap_from_iface(iface);
    struct gl_resource *resource;
    UINT64 size, alignment;
    BOOL attachment;
    HRESULT hr = S_OK;
    if (out) *out = NULL;
    if (!heap || heap->device != device || !desc) return E_INVALIDARG;
    if (FAILED(hr = validate_resource_desc(device, desc, FALSE))) return hr;
    if (!valid_resource_state(state)) return E_INVALIDARG;
    if (state == D3D12_RESOURCE_STATE_RENDER_TARGET && !(desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET))
        return E_INVALIDARG;
    attachment = !!(desc->Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL));
    if (desc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
    {
        if (clear || (heap->desc.Flags & D3D12_HEAP_FLAG_DENY_BUFFERS)) return E_INVALIDARG;
    }
    else if ((attachment && (heap->desc.Flags & D3D12_HEAP_FLAG_DENY_RT_DS_TEXTURES))
            || (!attachment && (heap->desc.Flags & D3D12_HEAP_FLAG_DENY_NON_RT_DS_TEXTURES))) return E_INVALIDARG;
    /* Cross-adapter heaps, among them heaps over existing memory, hold only buffers and row-major textures,
     * a layout validate_resource_desc() does not accept. */
    else if (heap->desc.Flags & D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER) return E_INVALIDARG;
    if (heap->desc.Properties.Type == D3D12_HEAP_TYPE_UPLOAD || heap->desc.Properties.Type == D3D12_HEAP_TYPE_READBACK)
    {
        if (desc->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER
                || (desc->Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)))
            return E_INVALIDARG;
        if (heap->desc.Properties.Type == D3D12_HEAP_TYPE_UPLOAD && (state & ~D3D12_RESOURCE_STATE_GENERIC_READ))
            return E_INVALIDARG;
        if (heap->desc.Properties.Type == D3D12_HEAP_TYPE_READBACK && state != D3D12_RESOURCE_STATE_COPY_DEST
                && state != D3D12_RESOURCE_STATE_COMMON) return E_INVALIDARG;
    }
    if (!resource_allocation(device, desc, &size, &alignment)) return E_INVALIDARG;
    if (offset % alignment || offset > heap->desc.SizeInBytes || size > heap->desc.SizeInBytes - offset)
    {
        /* The last buffer of a heap needs only its own bytes, not a whole
         * placement unit. */
        if (desc->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || offset % alignment
                || offset > heap->desc.SizeInBytes || desc->Width > heap->desc.SizeInBytes - offset)
            return E_INVALIDARG;
    }
    if (!(resource = resource_alloc(device, desc))) return E_OUTOFMEMORY;
    resource->properties = heap->desc.Properties;
    resource->flags = heap->desc.Flags;
    resource->heap = heap;
    InterlockedIncrement(&heap->internal);
    if (desc->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
        hr = create_placed_texture(device, heap, resource, offset, size);
    else
    {
        resource->gpu_address = heap->gpu_address + offset;
        resource->buffer_offset = offset;
        if (heap->cpu_visible)
        {
            resource->memory = &heap->memory;
            resource->cpu = heap->memory.data + (SIZE_T)offset;
        }
        else
        {
            resource->buffer_offset = 0;
            hr = create_placed_buffer(device, heap, resource, offset);
        }
    }
    return resource_return(resource, hr, iid, out);
}

/* Makes "after", a buffer placed in a GPU heap, the active one of the buffers that share its bytes: it gets
 * their contents from "before", or without one from the buffer active there until now, and addresses in its
 * range resolve to it. */
static void placed_buffer_activate(struct d3d12_gl_device *device, struct gl_resource *before,
        struct gl_resource *after)
{
    UINT64 after_begin = after->gpu_address, after_end = after->gpu_address + after->desc.Width, begin, end;
    struct gl_resource **cursor, *source = NULL;
    D3D11_BOX box = {0, 0, 0, 0, 1, 1};

    d3d12_gl_device_lock(device);
    if (before && before != after && before->buffer_slot && before->heap == after->heap)
        source = before;
    for (cursor = &device->buffers; *cursor; cursor = &(*cursor)->next)
    {
        struct gl_resource *resource = *cursor;
        if (resource == after) continue;
        if (!source && resource->buffer_slot && resource->heap == after->heap
                && resource->gpu_address < after_end && resource->gpu_address + resource->desc.Width > after_begin)
            source = resource;
    }
    /* Buffers in one slot are one Direct3D 11 buffer. */
    if (source && source->buffer_slot != after->buffer_slot)
    {
        begin = max(after_begin, source->gpu_address);
        end = min(after_end, source->gpu_address + source->desc.Width);
        if (begin < end && end - begin <= 0xffffffffu)
        {
            box.left = begin - source->gpu_address;
            box.right = end - source->gpu_address;
            ID3D11DeviceContext_CopySubresourceRegion(device->d3d11_context, (ID3D11Resource *)after->buffer, 0,
                    begin - after_begin, 0, 0, (ID3D11Resource *)source->buffer, 0, &box);
            buffer_cache_invalidate(after->storage, begin - after_begin, end - begin);
        }
    }
    /* The list holds each buffer once; the active one goes first. */
    for (cursor = &device->buffers; *cursor; cursor = &(*cursor)->next)
    {
        if (*cursor != after) continue;
        *cursor = after->next;
        after->next = device->buffers;
        device->buffers = after;
        break;
    }
    memset(device->buffer_lookup, 0, sizeof(device->buffer_lookup));
    d3d12_gl_device_unlock(device);
}

HRESULT d3d12_gl_aliasing_barrier(struct d3d12_gl_device *device, ID3D12Resource *before_iface,
        ID3D12Resource *after_iface, BOOL execute)
{
    struct gl_resource *before = resource_from_iface(before_iface), *after = resource_from_iface(after_iface);
    struct gl_view *null_uav = NULL;
    if ((before_iface && (!before || before->device != device))
            || (after_iface && (!after || after->device != device))) return E_INVALIDARG;
    /* Textures placed again with the same description share one texture slot, so their contents carry over;
     * a buffer placed in a GPU heap takes over the bytes it shares with the buffer active there before it
     * (placed_buffer_activate()). Other aliases start with undefined contents, as the API specifies.
     * Unbinding UAVs removes a previous writable binding. */
    if (execute)
    {
        d3d12_gl_set_compute_uavs(device, 0, 1, &null_uav, NULL);
        if (after && after->buffer_slot) placed_buffer_activate(device, before, after);
    }
    return S_OK;
}

/* Fills "out" for "address" in "resource", whose range starts at "base" and spans "size" bytes; FALSE if the
 * resource has neither CPU memory nor a buffer there. */
static BOOL buffer_reference_fill(struct gl_resource *resource, UINT64 base, UINT64 size,
        D3D12_GPU_VIRTUAL_ADDRESS address, struct d3d12_gl_buffer_reference *out)
{
    UINT64 offset = address - base;

    memset(out, 0, sizeof(*out));
    if (resource->heap && !resource->buffer_slot)
    {
        out->owner = (IUnknown *)&resource->heap->ID3D12Heap_iface;
        out->cpu_data = resource->heap->memory.data + (SIZE_T)offset;
    }
    else
    {
        out->owner = (IUnknown *)&resource->ID3D12Resource_iface;
        if (resource->cpu) out->cpu_data = resource->cpu + (SIZE_T)offset;
        else out->buffer = resource->buffer;
    }
    if (!out->cpu_data && !out->buffer)
    {
        memset(out, 0, sizeof(*out));
        return FALSE;
    }
    out->offset = offset;
    out->size = size - offset;
    out->storage = resource->storage;
    IUnknown_AddRef(out->owner);
    return TRUE;
}

/* The buffer is the first of the device's buffers whose range has the address: a buffer placed in CPU-visible
 * memory has its heap's range, and the buffers placed in a GPU heap are ordered by their last activation
 * (d3d12_gl_aliasing_barrier()), so an address that aliases resolves to the active one. Ranges found recently
 * are looked up first (struct d3d12_gl_device's buffer_lookup). */
HRESULT d3d12_gl_buffer_reference_acquire_aligned(struct d3d12_gl_device *device, D3D12_GPU_VIRTUAL_ADDRESS address,
        UINT alignment, struct d3d12_gl_buffer_reference *out)
{
    struct gl_resource *resource;
    UINT64 base, size;
    HRESULT hr = E_INVALIDARG;
    UINT i;
    memset(out, 0, sizeof(*out));
    if (!address || !alignment || address % alignment) return E_INVALIDARG;
    d3d12_gl_device_lock(device);
    for (i = 0; i < ARRAY_SIZE(device->buffer_lookup); ++i)
    {
        if (!(resource = device->buffer_lookup[i].resource)) break;
        if (address - device->buffer_lookup[i].base >= device->buffer_lookup[i].size) continue;
        if (buffer_reference_fill(resource, device->buffer_lookup[i].base, device->buffer_lookup[i].size, address, out))
        {
            d3d12_gl_device_unlock(device);
            return S_OK;
        }
        break;
    }
    for (resource = device->buffers; resource; resource = resource->next)
    {
        if (resource->heap && !resource->buffer_slot)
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
        if (!buffer_reference_fill(resource, base, size, address, out)) continue;
        memmove(&device->buffer_lookup[1], &device->buffer_lookup[0],
                sizeof(device->buffer_lookup) - sizeof(device->buffer_lookup[0]));
        device->buffer_lookup[0].base = base;
        device->buffer_lookup[0].size = size;
        device->buffer_lookup[0].resource = resource;
        hr = S_OK;
        break;
    }
    d3d12_gl_device_unlock(device);
    return hr;
}

void d3d12_gl_buffer_reference_release(struct d3d12_gl_buffer_reference *reference)
{
    if (reference->owner) IUnknown_Release(reference->owner);
    memset(reference, 0, sizeof(*reference));
}

/* Resolves any address inside a buffer. */
HRESULT d3d12_gl_buffer_reference_acquire(struct d3d12_gl_device *device, D3D12_GPU_VIRTUAL_ADDRESS address,
        struct d3d12_gl_buffer_reference *out)
{
    return d3d12_gl_buffer_reference_acquire_aligned(device, address, 1, out);
}

/* Identifies the contents behind a GPU buffer reference: equal ids and serials
 * mean equal bytes. CPU-visible memory changes without notice and has none. */
BOOL d3d12_gl_buffer_reference_identity(struct d3d12_gl_device *device,
        const struct d3d12_gl_buffer_reference *reference, UINT64 *id, UINT64 *serial)
{
    BOOL ret = FALSE;
    if (!reference || !reference->owner || reference->cpu_data || !reference->storage) return FALSE;
    d3d12_gl_device_lock(device);
    *id = reference->storage->id;
    *serial = reference->storage->serial;
    ret = TRUE;
    d3d12_gl_device_unlock(device);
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
    d3d12_gl_device_lock(device);
    if (since > storage->serial || storage->serial - since >= ARRAY_SIZE(storage->writes)) ret = FALSE;
    for (write = since + 1; ret && write <= storage->serial; ++write)
    {
        UINT64 write_offset = storage->writes[write % ARRAY_SIZE(storage->writes)].offset;
        UINT64 write_size = storage->writes[write % ARRAY_SIZE(storage->writes)].size;
        if (begin < write_offset + write_size && write_offset < begin + size) ret = FALSE;
    }
    if (ret) *serial = storage->serial;
    d3d12_gl_device_unlock(device);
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
    struct gl_view *null_uav = NULL;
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
    d3d12_gl_device_lock(device);
    buffer_cache_init(device);
    if (buffer_cache_read(reference->storage, reference->offset + offset, size, out))
    {
        ++device->buffer_cache_hits;
        ++d3d12_gl_perf.buffer_cache_hits;
        TRACE("Buffer cache hit: offset %#I64x, size %#I64x, hits %I64u, staging reads %I64u, resident %Iu.\n",
                reference->offset + offset, size, device->buffer_cache_hits, device->buffer_cache_reads, device->buffer_cache_bytes);
        d3d12_gl_device_unlock(device);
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
        d3d12_gl_set_compute_uavs(device, 0, 1, &null_uav, NULL);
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
    d3d12_gl_device_unlock(device);
    return hr;
}

HRESULT d3d12_gl_buffer_read_known(struct d3d12_gl_device *device, const struct d3d12_gl_buffer_reference *reference,
        UINT64 offset, UINT64 size, void *out)
{
    BOOL known;

    if (!reference || !reference->owner || offset > reference->size || size > reference->size - offset
            || (UINT64)(SIZE_T)size != size || (size && !out)) return E_INVALIDARG;
    if (!size) return S_OK;
    if (reference->cpu_data)
    {
        memcpy(out, reference->cpu_data + (SIZE_T)offset, (SIZE_T)size);
        return S_OK;
    }
    d3d12_gl_device_lock(device);
    known = buffer_cache_read(reference->storage, reference->offset + offset, size, out);
    d3d12_gl_device_unlock(device);
    return known ? S_OK : S_FALSE;
}

HRESULT d3d12_gl_buffer_read(struct d3d12_gl_device *device, const struct d3d12_gl_buffer_reference *reference,
        UINT64 offset, UINT64 size, void *out)
{
    return d3d12_gl_buffer_reference_read(device, reference, offset, size, out);
}

HRESULT d3d12_gl_uav_acquire_with_reference(struct d3d12_gl_device *device, D3D12_GPU_VIRTUAL_ADDRESS address,
        struct gl_view **out, struct d3d12_gl_buffer_reference *reference)
{
    HRESULT hr;
    *out = NULL;
    memset(reference, 0, sizeof(*reference));
    d3d12_gl_device_lock(device);
    hr = d3d12_gl_uav_acquire(device, address, out);
    if (SUCCEEDED(hr)) hr = d3d12_gl_buffer_reference_acquire_aligned(device, address, 4, reference);
    if (FAILED(hr) && *out)
    {
        d3d12_gl_view_release(*out);
        *out = NULL;
    }
    d3d12_gl_device_unlock(device);
    return hr;
}

void d3d12_gl_buffer_reference_invalidate(struct d3d12_gl_device *device,
        const struct d3d12_gl_buffer_reference *reference, UINT64 offset, UINT64 size)
{
    if (!reference || !reference->storage || reference->storage->device != device) return;
    d3d12_gl_device_lock(device);
    /* Required before every GPU writer: current compute dispatches use this
     * hook. Future UAV clears, pixel UAVs and stream-output APIs must also
     * invalidate their written backing ranges. Binding alone writes nothing. */
    if (offset > reference->size || size > reference->size - offset
            || reference->offset > reference->storage->size
            || offset > reference->storage->size - reference->offset)
        buffer_cache_invalidate(reference->storage, 0, reference->storage->size);
    else
        buffer_cache_invalidate(reference->storage, reference->offset + offset, size);
    d3d12_gl_device_unlock(device);
}

/* Writes bytes at a GPU virtual address in command order: CPU-visible memory
 * (and its GPU copy) or the GPU buffer, whose cached contents are dropped. */
HRESULT d3d12_gl_buffer_write(struct d3d12_gl_device *device, D3D12_GPU_VIRTUAL_ADDRESS address,
        const void *data, UINT64 size)
{
    struct gl_resource *resource;
    HRESULT hr = E_INVALIDARG;
    UINT64 offset;
    d3d12_gl_device_lock(device);
    for (resource = device->buffers; resource; resource = resource->next)
    {
        if (address < resource->gpu_address || address - resource->gpu_address >= resource->desc.Width) continue;
        offset = address - resource->gpu_address;
        if (size > resource->desc.Width - offset) break;
        hr = buffer_write(device, resource, offset, size, data);
        break;
    }
    d3d12_gl_device_unlock(device);
    return hr;
}

/* The Direct3D 11 buffer that holds "size" bytes a reference names: CPU-visible memory's own GPU copy (made
 * on first use, with those bytes uploaded for this execution), or a GPU buffer. A size of ~0 names the rest
 * of the buffer resource the reference points into. */
HRESULT d3d12_gl_buffer_gpu_copy_range(struct d3d12_gl_device *device, const struct d3d12_gl_buffer_reference *reference,
        UINT64 size, ID3D11Buffer **out, UINT *offset)
{
    struct gl_cpu_memory *memory = NULL;
    struct gl_resource *resource;
    ID3D11Buffer *buffer;
    UINT64 memory_offset, end = 0;
    HRESULT hr = E_INVALIDARG;

    *out = NULL;
    *offset = 0;
    if (!reference->cpu_data)
    {
        if (!reference->buffer || reference->offset > 0xffffffffu) return E_INVALIDARG;
        ID3D11Buffer_AddRef(*out = reference->buffer);
        *offset = (UINT)reference->offset;
        return S_OK;
    }
    d3d12_gl_device_lock(device);
    for (resource = device->buffers; resource; resource = resource->next)
    {
        struct gl_cpu_memory *candidate;
        if (!resource->cpu) continue;
        candidate = resource->heap ? &resource->heap->memory : resource->memory;
        if (!candidate || !candidate->data || reference->cpu_data < candidate->data
                || reference->cpu_data >= candidate->data + candidate->size) continue;
        memory = candidate;
        /* The resource the address is in bounds the bytes a reference without a size names. */
        if (reference->cpu_data >= resource->cpu && reference->cpu_data < resource->cpu + resource->desc.Width)
        {
            end = resource->buffer_offset + resource->desc.Width;
            break;
        }
    }
    if (memory && (buffer = cpu_memory_buffer(device, memory)))
    {
        memory_offset = reference->cpu_data - memory->data;
        if (size == ~(UINT64)0) size = (end > memory_offset ? end : memory->size) - memory_offset;
        cpu_memory_prepare(device, memory, memory_offset, size);
        ID3D11Buffer_AddRef(*out = buffer);
        *offset = (UINT)memory_offset;
        hr = S_OK;
    }
    d3d12_gl_device_unlock(device);
    return hr;
}

HRESULT d3d12_gl_buffer_gpu_copy(struct d3d12_gl_device *device, const struct d3d12_gl_buffer_reference *reference,
        ID3D11Buffer **out, UINT *offset)
{
    return d3d12_gl_buffer_gpu_copy_range(device, reference, ~(UINT64)0, out, offset);
}

/* Runs "callback" with the CPU memory at "offset" in the buffer once the GPU has passed this point, or when
 * the buffer is mapped; FALSE when the buffer is not CPU-visible memory without a GPU copy. */
BOOL d3d12_gl_readback_callback(struct d3d12_gl_device *device, ID3D12Resource *iface, UINT64 offset,
        void (*callback)(void *, BYTE *), void *context)
{
    struct gl_resource *resource = resource_from_iface(iface);
    struct gl_readback *readback;

    if (!resource || !resource->cpu || !is_buffer(resource) || (resource->memory && resource->memory->buffer)
            || offset > resource->desc.Width) return FALSE;
    if (!(readback = calloc(1, sizeof(*readback)))) return FALSE;
    readback->device = device;
    readback->resource = iface;
    ID3D12Resource_AddRef(iface);
    readback->cpu = resource->cpu + (SIZE_T)offset;
    readback->callback = callback;
    readback->context = context;
    d3d12_gl_device_lock(device);
    readback->next = device->readbacks;
    device->readbacks = readback;
    d3d12_gl_device_unlock(device);
    return TRUE;
}

/* Whether "iface" is a buffer of the device that is still alive: descriptors name resources without
 * referencing them. */
BOOL d3d12_gl_buffer_alive(struct d3d12_gl_device *device, ID3D12Resource *iface)
{
    struct gl_resource *resource;
    BOOL alive = FALSE;
    if (!iface) return FALSE;
    d3d12_gl_device_lock(device);
    for (resource = device->buffers; resource; resource = resource->next)
        if (&resource->ID3D12Resource_iface == iface) { alive = TRUE; break; }
    d3d12_gl_device_unlock(device);
    return alive;
}

/* Gives a back buffer to "swapchain"; the caller's creation reference goes away. */
void d3d12_gl_resource_attach_swapchain(ID3D12Resource *iface, IUnknown *swapchain)
{
    struct gl_resource *resource = resource_from_iface(iface);
    resource->swapchain = swapchain;
    InterlockedDecrement(&resource->refcount);
}

/* Destroys a back buffer as its swapchain goes away or resizes, once no command list names it. */
void d3d12_gl_resource_detach_swapchain(ID3D12Resource *iface)
{
    struct gl_resource *resource = resource_from_iface(iface);
    struct d3d12_gl_device *device = resource->device;
    BOOL destroy;
    d3d12_gl_device_lock(device);
    resource->swapchain = NULL;
    resource->detached = TRUE;
    destroy = !resource->list_refs;
    d3d12_gl_device_unlock(device);
    if (destroy)
    {
        resource->refcount = 1;
        ID3D12Resource_Release(iface);
    }
}

/* Command lists reference what they record. A reference to a back buffer does not count in its public
 * reference count: the program resizes a swapchain while closed lists still name the old buffers. */
void d3d12_gl_resource_hold(ID3D12Resource *iface)
{
    struct gl_resource *resource = resource_from_iface(iface);
    if (!resource || !resource->swapchain)
    {
        ID3D12Resource_AddRef(iface);
        return;
    }
    d3d12_gl_device_lock(resource->device);
    ++resource->list_refs;
    d3d12_gl_device_unlock(resource->device);
}

void d3d12_gl_resource_drop(ID3D12Resource *iface)
{
    struct gl_resource *resource = resource_from_iface(iface);
    struct d3d12_gl_device *device;
    BOOL destroy;
    if (!resource || (!resource->swapchain && !resource->list_refs))
    {
        ID3D12Resource_Release(iface);
        return;
    }
    device = resource->device;
    d3d12_gl_device_lock(device);
    destroy = !--resource->list_refs && resource->detached;
    d3d12_gl_device_unlock(device);
    if (destroy)
    {
        resource->refcount = 1;
        ID3D12Resource_Release(iface);
    }
}
