#include "scene_resources.h"
#include <errno.h>
#include <freebsd/tree.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>

struct resource {
    RB_ENTRY(resource) link;
    struct resource *previous, *next;
    struct gb_pixel_asset *asset;
    uint64_t name, stamp;
    size_t claims;
    bool loaded;
};
RB_HEAD(directory, resource);
struct gb_scene_resources {
    struct directory directory;
    struct gb_epoch_allocator *epochs;
    struct gb_scene_imports *building, *retired, *last_retired;
    struct resource *first, *last, *pending;
    size_t bytes, budget, plans;
    struct gb_scene_resource_stats stats;
    bool dropping;
};
struct gb_scene_imports {
    struct gb_scene_resources *owner;
    struct gb_scene_imports *retired;
    uint64_t *names;
    uint64_t leaves, filled, stamp;
    struct resource **claims, *single;
    size_t count, capacity, cursor;
};
static int order(const struct resource *a, const struct resource *b)
{
    uintptr_t x = (uintptr_t)a->asset, y = (uintptr_t)b->asset;
    return (x > y) - (x < y);
}
RB_GENERATE_STATIC(directory, resource, link, order)
int gb_scene_resources_create(struct gb_scene_resources **out, struct gb_epoch_allocator *epochs,
                              size_t budget)
{
    if (!out || !epochs)
        return -EINVAL;
    if (budget < sizeof(struct gb_scene_resources))
        return -ENOSPC;
    struct gb_scene_resources *r = calloc(1, sizeof(*r));
    if (!r)
        return -ENOMEM;
    r->bytes = sizeof(*r);
    r->budget = budget;
    r->epochs = epochs;
    *out = r;
    return 0;
}
size_t gb_scene_resources_bytes(const struct gb_scene_resources *r)
{
    return r ? r->bytes : 0;
}
struct gb_scene_resource_stats gb_scene_resources_stats(const struct gb_scene_resources *r)
{
    return r ? r->stats : (struct gb_scene_resource_stats){};
}
static void unlink_drop(struct gb_scene_resources *r, struct resource *e)
{
    if (e->previous)
        e->previous->next = e->next;
    else
        r->first = e->next;
    if (e->next)
        e->next->previous = e->previous;
    else
        r->last = e->previous;
    e->next = e->previous = nullptr;
}
static void dispose(struct gb_scene_resources *r, struct resource *e)
{
    gb_pixel_asset_release(e->asset);
    free(e);
    r->bytes -= sizeof(*e);
}
static void unused(struct gb_scene_resources *r, struct resource *e)
{
    if (e->claims || e == r->pending)
        return;
    if (e->loaded) {
        e->previous = r->last;
        if (r->last)
            r->last->next = e;
        else
            r->first = e;
        r->last = e;
    } else {
        RB_REMOVE(directory, &r->directory, e);
        dispose(r, e);
    }
}
int gb_scene_imports_begin(struct gb_scene_resources *r, uint64_t leaves,
                           struct gb_scene_imports **out)
{
    if (!r || !out)
        return -EINVAL;
    if (!leaves) {
        *out = nullptr;
        return 0;
    }
    if (r->building)
        return -EBUSY;
    size_t names, charge;
    if (ckd_mul(&names, leaves, sizeof(uint64_t)) ||
        ckd_add(&charge, names, sizeof(struct gb_scene_imports)))
        return -EOVERFLOW;
    if (charge > r->budget - r->bytes)
        return -ENOSPC;
    struct gb_scene_imports *p = calloc(1, sizeof(*p));
    if (!p)
        return -ENOMEM;
    p->names = malloc(names);
    if (!p->names) {
        free(p);
        return -ENOMEM;
    }
    int status = gb_epoch_reserve(r->epochs, 1, &p->stamp);
    if (status) {
        free(p->names);
        free(p);
        return status;
    }
    p->owner = r;
    p->leaves = leaves;
    p->claims = &p->single;
    p->capacity = 1;
    r->building = p;
    r->bytes += charge;
    ++r->plans;
    *out = p;
    return 0;
}
static int grow_claims(struct gb_scene_imports *p, size_t entry_bytes)
{
    struct gb_scene_resources *r = p->owner;
    size_t available = r->budget - r->bytes;
    if (entry_bytes > available)
        return -ENOSPC;
    if (p->count < p->capacity)
        return 0;
    size_t maximum = (available - entry_bytes) / sizeof(*p->claims);
    if (maximum <= p->count)
        return -ENOSPC;
    size_t capacity = p->count > maximum / 2 ? maximum : p->count * 2;
    if (capacity > p->leaves)
        capacity = (size_t)p->leaves;
    size_t bytes = capacity * sizeof(*p->claims);
    struct resource **claims = malloc(bytes);
    if (!claims)
        return -ENOMEM;
    memcpy(claims, p->claims, p->count * sizeof(*claims));
    r->bytes += bytes;
    if (p->claims != &p->single) {
        r->bytes -= p->capacity * sizeof(*claims);
        free(p->claims);
    }
    p->capacity = capacity;
    p->claims = claims;
    return 0;
}
int gb_scene_imports_append(struct gb_scene_imports *p, struct gb_pixel_asset *asset)
{
    if (!p || p->owner->building != p || p->filled >= p->leaves ||
        (asset && !gb_pixel_asset_family(asset)))
        return -EINVAL;
    struct gb_scene_resources *r = p->owner;
    struct resource *e = nullptr;
    if (asset) {
        struct resource key = {.asset = asset};
        e = RB_FIND(directory, &r->directory, &key);
        if (!e || e->stamp != p->stamp) {
            int status = grow_claims(p, e ? 0 : sizeof(*e));
            if (status)
                return status;
            if (!e) {
                e = calloc(1, sizeof(*e));
                if (!e)
                    return -ENOMEM;
                status = gb_epoch_reserve(r->epochs, 1, &e->name);
                if (status) {
                    free(e);
                    return status;
                }
                gb_pixel_asset_acquire(asset);
                e->asset = asset;
                if (RB_INSERT(directory, &r->directory, e))
                    abort();
                r->bytes += sizeof(*e);
            } else if (!e->claims && e->loaded)
                unlink_drop(r, e);
            ++e->claims;
            e->stamp = p->stamp;
            p->claims[p->count++] = e;
        }
    }
    p->names[p->filled++] = e ? e->name : 0;
    if (p->filled == p->leaves)
        r->building = nullptr;
    return 0;
}
const uint64_t *gb_scene_imports_names(const struct gb_scene_imports *p, uint64_t *count)
{
    if (!count)
        return nullptr;
    *count = p && p->filled == p->leaves && p->names ? p->leaves : 0;
    return *count ? p->names : nullptr;
}
static void release_names(struct gb_scene_imports *p)
{
    if (p && p->names) {
        p->owner->bytes -= (size_t)p->leaves * sizeof(*p->names);
        free(p->names);
        p->names = nullptr;
    }
}
void gb_scene_imports_encoded(struct gb_scene_imports *p)
{
    if (p && p->filled == p->leaves)
        release_names(p);
}
int gb_scene_imports_load(struct gb_scene_imports *p, uint32_t steps, struct gb_pixel_transfer *out)
{
    if (!out || !steps)
        return -EINVAL;
    if (!p)
        return 0;
    struct gb_scene_resources *r = p->owner;
    if (r->pending || p->filled != p->leaves)
        return -EBUSY;
    while (steps-- && p->cursor < p->count) {
        struct resource *e = p->claims[p->cursor];
        if (!e->loaded) {
            r->pending = e;
            *out = (struct gb_pixel_transfer){e->name, gb_pixel_asset_fd(e->asset)};
            return 1;
        }
        ++p->cursor;
    }
    return p->cursor == p->count ? 0 : 2;
}
int gb_scene_resources_drop(struct gb_scene_resources *r, struct gb_pixel_transfer *out)
{
    if (!r || !out)
        return -EINVAL;
    if (r->pending)
        return -EBUSY;
    struct resource *e = r->first;
    if (!e)
        return 0;
    unlink_drop(r, e);
    RB_REMOVE(directory, &r->directory, e);
    r->pending = e;
    r->dropping = true;
    *out = (struct gb_pixel_transfer){e->name, -1};
    return 1;
}
int gb_scene_resources_complete(struct gb_scene_resources *r, uint64_t name, int status)
{
    if (!r || !r->pending || r->pending->name != name)
        return -ESTALE;
    struct resource *e = r->pending;
    r->pending = nullptr;
    if (r->dropping) {
        r->dropping = false;
        if (!status && r->stats.drops != UINT64_MAX)
            ++r->stats.drops;
        dispose(r, e);
        return status; /* Failed DROP requires closing the renderer epoch. */
    }
    e->loaded = status == 0;
    if (e->loaded) {
        if (r->stats.loads != UINT64_MAX)
            ++r->stats.loads;
        size_t bytes = gb_pixel_asset_family(e->asset)->length;
        if (ckd_add(&r->stats.admitted_bytes, r->stats.admitted_bytes, bytes))
            r->stats.admitted_bytes = UINT64_MAX;
    }
    unused(r, e);
    return 0;
}
void gb_scene_imports_release(struct gb_scene_imports **handle)
{
    if (!handle || !*handle)
        return;
    struct gb_scene_imports *p = *handle;
    struct gb_scene_resources *r = p->owner;
    if (r->building == p)
        r->building = nullptr;
    release_names(p);
    if (r->last_retired)
        r->last_retired->retired = p;
    else
        r->retired = p;
    r->last_retired = p;
    --r->plans;
    *handle = nullptr;
}
bool gb_scene_resources_progress(struct gb_scene_resources *r, uint32_t steps)
{
    if (!r)
        return false;
    while (steps-- && r->retired) {
        struct gb_scene_imports *p = r->retired;
        if (p->count) {
            struct resource *e = p->claims[--p->count];
            if (!e->claims)
                abort();
            --e->claims;
            unused(r, e);
        }
        if (!p->count) {
            r->retired = p->retired;
            if (!r->retired)
                r->last_retired = nullptr;
            if (p->claims != &p->single) {
                free(p->claims);
                r->bytes -= p->capacity * sizeof(*p->claims);
            }
            free(p);
            r->bytes -= sizeof(*p);
        }
    }
    return r->retired != nullptr;
}
int gb_scene_resources_destroy(struct gb_scene_resources **handle)
{
    if (!handle || !*handle)
        return handle ? 0 : -EINVAL;
    struct gb_scene_resources *r = *handle;
    if (r->plans || r->pending)
        return -EBUSY;
    while (gb_scene_resources_progress(r, UINT32_MAX)) {
    }
    while (r->first) {
        struct resource *e = r->first;
        unlink_drop(r, e);
        RB_REMOVE(directory, &r->directory, e);
        dispose(r, e);
    }
    if (!RB_EMPTY(&r->directory) || r->bytes != sizeof(*r))
        abort();
    free(r);
    *handle = nullptr;
    return 0;
}
