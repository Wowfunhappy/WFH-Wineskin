/* Views the D3D12 frontend reuses: programs write the same descriptor over and over, and every view costs an object, its
 * wined3d view and command stream operations. */
#include "gl_private.h"
#include "wine/list.h"

#define VIEW_CACHE_BUCKETS 4096
#define VIEW_CACHE_ENTRIES 4096

/* What a view is made of: the same key gives the same view. */
struct gl_view_key
{
    UINT kind;
    BOOL mapped; /* "mapping" is there: {0, 0, 0, 0} is a mapping too. */
    struct wined3d_resource *target;
    BYTE desc[32], mapping[4];
    FLOAT min_lod;
};

struct gl_cached_view
{
    struct gl_cached_view *next;
    struct list used; /* Least recently used at the tail. */
    UINT hash;
    struct gl_view_key key;
    struct gl_view *view;
};

struct gl_view_cache
{
    struct list used;
    UINT count;
    struct gl_cached_view *buckets[VIEW_CACHE_BUCKETS];
};

static UINT view_key_hash(const struct gl_view_key *key)
{
    const BYTE *bytes = (const BYTE *)key;
    UINT hash = 2166136261u, i;

    for (i = 0; i < sizeof(*key); ++i) hash = (hash ^ bytes[i]) * 16777619u;
    return hash;
}

static void view_key_init(struct gl_view_key *key, enum d3d12_gl_view_kind kind, struct wined3d_resource *target,
        const void *desc, SIZE_T size, const BYTE *mapping, FLOAT min_lod)
{
    memset(key, 0, sizeof(*key));
    key->kind = kind;
    key->target = target;
    memcpy(key->desc, desc, min(size, sizeof(key->desc)));
    if ((key->mapped = !!mapping)) memcpy(key->mapping, mapping, sizeof(key->mapping));
    key->min_lod = min_lod;
}

static void view_cache_remove(struct gl_view_cache *cache, struct gl_cached_view *entry)
{
    struct gl_cached_view **cursor;

    for (cursor = &cache->buckets[entry->hash % VIEW_CACHE_BUCKETS]; *cursor != entry; cursor = &(*cursor)->next);
    *cursor = entry->next;
    list_remove(&entry->used);
    --cache->count;
    d3d12_gl_view_release(entry->view);
    free(entry);
}

/* The cached view of a key, referenced for the caller, or NULL. Caller holds the device mutex. */
struct gl_view *d3d12_gl_view_cache_get(struct d3d12_gl_device *device, enum d3d12_gl_view_kind kind,
        struct wined3d_resource *target, const void *desc, SIZE_T size, const BYTE *mapping, FLOAT min_lod)
{
    struct gl_view_cache *cache = device->view_cache;
    struct gl_cached_view *entry;
    struct gl_view_key key;
    UINT hash;

    if (!cache) return NULL;
    view_key_init(&key, kind, target, desc, size, mapping, min_lod);
    hash = view_key_hash(&key);
    for (entry = cache->buckets[hash % VIEW_CACHE_BUCKETS]; entry; entry = entry->next)
    {
        if (entry->hash != hash || memcmp(&entry->key, &key, sizeof(key))) continue;
        list_remove(&entry->used);
        list_add_head(&cache->used, &entry->used);
        d3d12_gl_view_addref(entry->view);
        ++d3d12_gl_perf.view_reuses;
        return entry->view;
    }
    return NULL;
}

/* Keeps a view, the least recently used one going when there are too many. Caller holds the device mutex. */
void d3d12_gl_view_cache_put(struct d3d12_gl_device *device, enum d3d12_gl_view_kind kind, struct wined3d_resource *target,
        const void *desc, SIZE_T size, const BYTE *mapping, FLOAT min_lod, struct gl_view *view)
{
    struct gl_view_cache *cache = device->view_cache;
    struct gl_cached_view *entry;

    if (!cache)
    {
        if (!(cache = calloc(1, sizeof(*cache)))) return;
        list_init(&cache->used);
        device->view_cache = cache;
    }
    if (!(entry = calloc(1, sizeof(*entry)))) return;
    view_key_init(&entry->key, kind, target, desc, size, mapping, min_lod);
    entry->hash = view_key_hash(&entry->key);
    entry->next = cache->buckets[entry->hash % VIEW_CACHE_BUCKETS];
    cache->buckets[entry->hash % VIEW_CACHE_BUCKETS] = entry;
    list_add_head(&cache->used, &entry->used);
    d3d12_gl_view_addref(entry->view = view);
    if (++cache->count > VIEW_CACHE_ENTRIES)
        view_cache_remove(cache, LIST_ENTRY(list_tail(&cache->used), struct gl_cached_view, used));
}

/* Drops the views of "target", or of every target when it is NULL. Caller holds the device mutex. */
void d3d12_gl_view_cache_purge(struct d3d12_gl_device *device, struct wined3d_resource *target)
{
    struct gl_view_cache *cache = device->view_cache;
    struct gl_cached_view *entry, *next;

    if (!cache || !cache->count) return;
    LIST_FOR_EACH_ENTRY_SAFE(entry, next, &cache->used, struct gl_cached_view, used)
        if (!target || entry->key.target == target) view_cache_remove(cache, entry);
}

void d3d12_gl_view_cache_destroy(struct d3d12_gl_device *device)
{
    d3d12_gl_view_cache_purge(device, NULL);
    free(device->view_cache);
    device->view_cache = NULL;
}
