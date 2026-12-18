#include "tray_host.h"
#include "module/bus_message.h"
#include "protocol/error.h"
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>
#define XXH_INLINE_ALL
#include <xxhash/xxhash.h>
static_assert(XXH_VERSION_NUMBER == 804);

static constexpr uint32_t H_NONE = UINT32_MAX;
enum : uint8_t { H_PRESENT = 1, H_TOUCHED = 2, H_SEEN = 4, H_STAGED = 8, H_CONFIRMED = 16 };
/* Same selected stable-slot/index mechanism as the registration roster. The
 * snapshot flags fit its existing padding; keys and owners have one owner. */
struct gb_tray_host_node {
    uint64_t id;
    uint8_t *bytes;
    uint32_t key_bytes, position, hash;
    uint8_t service_bytes, owner_bytes, flags, owner_capacity;
};
struct gb_tray_host_index {
    uint32_t hash, slot;
};
struct h_snapshot_backup {
    struct gb_tray_host saved;
    bool captured;
};
static_assert(sizeof(struct gb_tray_host_node) == 32);
static_assert(sizeof(struct gb_tray_host_index) == 8);
static bool h_equal(struct gb_bytes a, struct gb_bytes b)
{
    return a.length == b.length && (!a.length || !memcmp(a.data, b.data, a.length));
}
static uint32_t h_hash(struct gb_bytes key)
{
    uint64_t hash =
        key.length <= 240 ? XXH3_64bits(key.data, key.length) : XXH64(key.data, key.length, 0);
    return (uint32_t)(hash ^ (hash >> 32));
}
static struct gb_tray_item_view h_view(const struct gb_tray_host_node *n)
{
    return (struct gb_tray_item_view){
        n->id,
        {n->bytes, n->key_bytes},
        {n->bytes, n->service_bytes},
        {n->bytes + n->service_bytes, n->key_bytes - n->service_bytes},
        {n->owner_capacity ? n->bytes + n->key_bytes : n->bytes, n->owner_bytes}};
}
static int h_key(struct gb_bytes key, uint8_t *service_bytes)
{
    if (!key.data || !key.length)
        return -GB_EINVAL;
    const uint8_t *slash = memchr(key.data, '/', key.length);
    if (!slash)
        return -GB_EINVAL;
    size_t length = (size_t)(slash - key.data);
    if (!length || length > 255)
        return -GB_EINVAL;
    struct gb_bytes service = {key.data, (uint32_t)length},
                    path = {slash, key.length - (uint32_t)length};
    if (gb_bus_name_validate(&service, GB_BUS_NAME_BUS) ||
        gb_bus_name_validate(&path, GB_BUS_NAME_PATH))
        return -GB_EINVAL;
    *service_bytes = (uint8_t)length;
    return 0;
}
static size_t h_metadata(uint32_t capacity)
{
    return (size_t)capacity *
           (sizeof(struct gb_tray_host_node) + 2 * sizeof(struct gb_tray_host_index) +
            2 * sizeof(uint64_t) + 2 * sizeof(uint32_t));
}
static uint32_t h_locate(const struct gb_tray_host *h, struct gb_bytes key, uint32_t hash)
{
    if (!h->count)
        return H_NONE;
    uint32_t mask = h->capacity * 2 - 1, at = hash & mask;
    while (h->index[at].slot != H_NONE) {
        const struct gb_tray_host_node *n = &h->nodes[h->index[at].slot];
        if (h->index[at].hash == hash && h_equal(key, (struct gb_bytes){n->bytes, n->key_bytes}))
            return h->index[at].slot;
        at = (at + 1) & mask;
    }
    return H_NONE;
}
static void h_index_insert(struct gb_tray_host *h, uint32_t slot)
{
    uint32_t mask = h->capacity * 2 - 1, hash = h->nodes[slot].hash, at = hash & mask;
    while (h->index[at].slot != H_NONE)
        at = (at + 1) & mask;
    h->index[at] = (struct gb_tray_host_index){hash, slot};
}
static void h_index_remove(struct gb_tray_host *h, uint32_t slot)
{
    uint32_t mask = h->capacity * 2 - 1, hole = h->nodes[slot].hash & mask;
    while (h->index[hole].slot != slot)
        hole = (hole + 1) & mask;
    for (uint32_t at = (hole + 1) & mask; h->index[at].slot != H_NONE; at = (at + 1) & mask) {
        uint32_t start = h->index[at].hash & mask;
        if (((hole - start) & mask) < ((at - start) & mask)) {
            h->index[hole] = h->index[at];
            hole = at;
        }
    }
    h->index[hole].slot = H_NONE;
}
static int h_grow(struct gb_tray_host *h, struct h_snapshot_backup *backup, uint32_t pending_bytes)
{
    if (h->capacity >= UINT32_MAX / 4)
        return -GB_EOVERFLOW;
    uint32_t capacity = h->capacity ? h->capacity * 2 : 1;
    size_t bytes, total;
    if (ckd_mul(&bytes, capacity, h_metadata(1)) || ckd_add(&total, h->allocation, bytes))
        return -GB_EOVERFLOW;
    if (total > h->budget)
        return -GB_ENOSPC;
    struct gb_tray_host_node *nodes = malloc(bytes);
    if (!nodes)
        return -GB_ENOMEM;
    if (h->capacity)
        memcpy(nodes, h->nodes, (size_t)h->capacity * sizeof(*nodes));
    struct gb_tray_host_index *index = (void *)(nodes + capacity);
    memset(index, 255, (size_t)capacity * 2 * sizeof(*index));
    uint64_t *ids = (void *)(index + capacity * 2);
    uint32_t *slots = (void *)(ids + capacity * 2);
    if (h->used) {
        memcpy(ids, h->order_ids, (size_t)h->used * sizeof(*ids));
        memcpy(slots, h->order_slots, (size_t)h->used * sizeof(*slots));
    }
    for (uint32_t i = h->capacity; i < capacity; ++i)
        nodes[i] = (struct gb_tray_host_node){.position = i + 1 == capacity ? H_NONE : i + 1};
    bool preserve = backup && !backup->captured;
    if (preserve) {
        backup->saved = *h;
        /* h_insert has allocated its incoming key but has not installed it. */
        backup->saved.allocation -= pending_bytes;
        backup->captured = true;
    } else
        free(h->nodes);
    h->allocation = h->allocation - (preserve ? 0 : h_metadata(h->capacity)) + bytes;
    if (total > h->peak)
        h->peak = total;
    h->nodes = nodes;
    h->index = index;
    h->order_ids = ids;
    h->order_slots = slots;
    h->free_head = h->capacity;
    h->capacity = capacity;
    for (uint32_t i = 0; i < h->count; ++i)
        h_index_insert(h, i);
    return 0;
}
static void h_pack(struct gb_tray_host *h)
{
    uint32_t out = 0;
    for (uint32_t i = 0; i < h->used; ++i) {
        uint32_t slot = h->order_slots[i];
        if (slot == H_NONE)
            continue;
        h->order_ids[out] = h->order_ids[i];
        h->order_slots[out] = slot;
        h->nodes[slot].position = out++;
    }
    h->used = out;
}
static void h_compact(struct gb_tray_host *h)
{
    if (h->used > h->count * 2)
        h_pack(h);
}
static uint32_t h_id_slot(const struct gb_tray_host *h, uint64_t id)
{
    if (!id)
        return H_NONE;
    uint32_t low = 0, high = h->used;
    while (low < high) {
        uint32_t middle = low + (high - low) / 2;
        if (h->order_ids[middle] < id)
            low = middle + 1;
        else
            high = middle;
    }
    return low < h->used && h->order_ids[low] == id ? h->order_slots[low] : H_NONE;
}
/* Internal erasure does not compact: a failed private snapshot must restore
 * the original order positions, including existing cursor positions. */
static void h_erase(struct gb_tray_host *h, uint32_t slot)
{
    struct gb_tray_host_node *n = &h->nodes[slot];
    h_index_remove(h, slot);
    h->order_slots[n->position] = H_NONE;
    h->allocation -= (size_t)n->key_bytes + n->owner_capacity;
    free(n->bytes);
    *n = (struct gb_tray_host_node){.position = h->free_head};
    h->free_head = slot;
    --h->count;
}
static void h_retire(struct gb_tray_host *h, uint32_t slot)
{
    struct gb_tray_host_node *n = &h->nodes[slot];
    if (n->flags & H_PRESENT) {
        if (h->retire)
            h->retire(h->context, n->id);
        --h->wanted;
        if (n->owner_bytes) {
            --h->ready;
            h->text_bytes -= (size_t)n->key_bytes + n->owner_bytes;
        }
        n->flags &= (uint8_t)~H_PRESENT;
        n->owner_bytes = 0;
    }
}
static int h_insert(struct gb_tray_host *h, struct gb_bytes key, uint8_t service, uint32_t hash,
                    uint8_t flags, uint32_t *out, struct h_snapshot_backup *backup)
{
    if (h->next_id == UINT64_MAX)
        return -GB_EOVERFLOW;
    if (key.length > h->budget - h->allocation)
        return -GB_ENOSPC;
    uint8_t *copy = malloc(key.length);
    if (!copy)
        return -GB_ENOMEM;
    memcpy(copy, key.data, key.length);
    h->allocation += key.length;
    if (h->allocation > h->peak)
        h->peak = h->allocation;
    if (h->count == h->capacity) {
        int r = h_grow(h, backup, key.length);
        if (r) {
            free(copy);
            h->allocation -= key.length;
            return r;
        }
    }
    uint32_t slot = h->free_head;
    h->free_head = h->nodes[slot].position;
    h->nodes[slot] = (struct gb_tray_host_node){++h->next_id, copy, key.length, h->used, hash,
                                                service,      0,    flags,      0};
    h->order_ids[h->used] = h->next_id;
    h->order_slots[h->used++] = slot;
    h_index_insert(h, slot);
    ++h->count;
    if (flags & H_PRESENT)
        ++h->wanted;
    *out = slot;
    return 0;
}
int gb_tray_host_init(struct gb_tray_host *h, size_t budget, void (*retire)(void *, uint64_t),
                      void *context)
{
    if (!h || budget < sizeof(*h))
        return -GB_EINVAL;
    *h = (struct gb_tray_host){.budget = budget,
                               .allocation = sizeof(*h),
                               .peak = sizeof(*h),
                               .revision = 1,
                               .free_head = H_NONE,
                               .retire = retire,
                               .context = context};
    return 0;
}
static void h_clear(struct gb_tray_host *h)
{
    for (uint32_t i = 0; i < h->capacity; ++i)
        if (h->nodes[i].id) {
            h_retire(h, i);
            h_erase(h, i);
        }
    h->used = 0;
    h->snapshot = 0;
    h->snapshot_obsolete = h->has_confirmed = false;
    free(h->nodes);
    h->allocation -= h_metadata(h->capacity);
    h->nodes = nullptr;
    h->index = nullptr;
    h->order_ids = nullptr;
    h->order_slots = nullptr;
    h->capacity = 0;
    h->free_head = H_NONE;
}
int gb_tray_host_sync(struct gb_tray_host *h, uint64_t generation, uint64_t authority)
{
    if (!h || !h->budget || !generation)
        return -GB_EINVAL;
    if (h->generation == generation && h->authority == authority)
        return 0;
    if (generation < h->generation || h->revision == UINT64_MAX)
        return -GB_EOVERFLOW;
    h_clear(h);
    h->generation = generation;
    h->authority = authority;
    h->needs_snapshot = authority != 0;
    ++h->revision;
    return 1;
}
int gb_tray_host_begin(struct gb_tray_host *h, uint64_t token)
{
    if (!h || !h->authority || !token)
        return -GB_EINVAL;
    if (h->snapshot)
        return -GB_EBUSY;
    h->snapshot = token;
    h->snapshot_obsolete = false;
    h->needs_snapshot = false;
    return 0;
}
int gb_tray_host_abort(struct gb_tray_host *h, uint64_t generation, uint64_t token)
{
    if (!h || !token)
        return -GB_EINVAL;
    if (h->generation != generation || h->snapshot != token)
        return 0;
    if (h->revision == UINT64_MAX)
        return -GB_EOVERFLOW;
    for (uint32_t i = 0; i < h->capacity; ++i)
        if (h->nodes[i].id) {
            if (!(h->nodes[i].flags & H_PRESENT))
                h_erase(h, i);
            else
                h->nodes[i].flags &= H_PRESENT | H_CONFIRMED;
        }
    h_compact(h);
    h->snapshot = 0;
    h->snapshot_obsolete = false;
    h->needs_snapshot = true;
    ++h->revision;
    return 1;
}
void gb_tray_host_invalidate(struct gb_tray_host *h)
{
    if (!h || !h->authority)
        return;
    h->needs_snapshot = true;
    h->snapshot_obsolete = h->snapshot != 0;
    if (h->has_confirmed) {
        for (uint32_t i = 0; i < h->capacity; ++i)
            h->nodes[i].flags &= (uint8_t)~H_CONFIRMED;
        h->has_confirmed = false;
    }
}
int gb_tray_host_delta(struct gb_tray_host *h, uint64_t generation, uint64_t authority,
                       bool registered, struct gb_bytes key)
{
    if (!h || !h->budget)
        return -GB_EINVAL;
    if (!authority || h->generation != generation || h->authority != authority)
        return 0;
    if (!key.data || !key.length)
        return -GB_EINVAL;
    uint32_t hash = h_hash(key), slot = h_locate(h, key, hash);
    uint8_t service = slot == H_NONE ? 0 : h->nodes[slot].service_bytes;
    int r = slot == H_NONE ? h_key(key, &service) : 0;
    if (r)
        return r;
    if (slot != H_NONE && (h->nodes[slot].flags & H_PRESENT) && registered) {
        h->nodes[slot].flags |= H_CONFIRMED;
        h->has_confirmed = true;
        if (h->snapshot)
            h->nodes[slot].flags |= H_TOUCHED;
        return 0;
    }
    if (slot == H_NONE && !registered && !h->snapshot)
        return 0;
    if (h->revision == UINT64_MAX)
        return -GB_EOVERFLOW;
    if (registered) {
        /* Reuse the immutable key and its reserved owner tail under a new ID. */
        if (slot == H_NONE) {
            uint32_t next;
            r = h_insert(h, key, service, hash,
                         H_PRESENT | H_CONFIRMED | (h->snapshot ? H_TOUCHED : 0), &next, nullptr);
        } else if (h->next_id == UINT64_MAX)
            r = -GB_EOVERFLOW;
        else {
            struct gb_tray_host_node *n = &h->nodes[slot];
            h->order_slots[n->position] = H_NONE;
            if (h->used == h->capacity * 2)
                h_pack(h);
            n->id = ++h->next_id;
            n->position = h->used;
            n->owner_bytes = 0;
            n->flags = H_PRESENT | H_CONFIRMED | (h->snapshot ? H_TOUCHED : 0);
            h->order_ids[h->used] = n->id;
            h->order_slots[h->used++] = slot;
            ++h->wanted;
        }
    } else if (slot != H_NONE) {
        h_retire(h, slot);
        if (h->snapshot)
            h->nodes[slot].flags = H_TOUCHED;
        else
            h_erase(h, slot);
    } else {
        uint32_t next;
        r = h_insert(h, key, service, hash, H_TOUCHED, &next, nullptr);
    }
    if (r) {
        /* An unrecorded delta must not let an older snapshot win later. */
        if (h->snapshot)
            (void)gb_tray_host_abort(h, generation, h->snapshot);
        h->needs_snapshot = true;
        return r;
    }
    h->has_confirmed |= registered;
    h_compact(h);
    ++h->revision;
    return 1;
}
static int h_snapshot_apply(struct gb_tray_host *h, struct gb_bytes source,
                            const struct gb_bus_span *keys, uint32_t count,
                            struct gb_tray_host_report *report)
{
    if (h->revision == UINT64_MAX)
        return -GB_EOVERFLOW;
    struct gb_tray_host_report result = {.first_invalid = UINT32_MAX};
    uint32_t initial_used = h->used;
    uint64_t initial_id = h->next_id;
    struct h_snapshot_backup backup = {};
    int r = 0;
    for (uint32_t i = 0; !r && i < count; ++i) {
        struct gb_bus_span span = keys[i];
        if (span.offset > source.length || span.length > source.length - span.offset) {
            r = -GB_EPROTO;
            break;
        }
        struct gb_bytes key = {source.data ? source.data + span.offset : nullptr, span.length};
        uint32_t hash = key.length ? h_hash(key) : 0,
                 slot = key.length ? h_locate(h, key, hash) : H_NONE;
        uint8_t service = slot == H_NONE ? 0 : h->nodes[slot].service_bytes;
        if (slot == H_NONE && h_key(key, &service)) {
            if (!result.invalid)
                result.first_invalid = i;
            ++result.invalid;
            continue;
        }
        if (slot == H_NONE)
            r = h_insert(h, key, service, hash, H_STAGED, &slot, &backup);
        if (r)
            break;
        if (h->nodes[slot].flags & H_SEEN)
            ++result.duplicates;
        else
            ++result.accepted;
        h->nodes[slot].flags |= H_SEEN;
    }
    if (r) {
        if (backup.captured) {
            /* Stable slots below the old capacity still have their original
             * ownership in the saved block. Later private slots own new keys. */
            for (uint32_t i = 0; i < h->capacity; ++i)
                if (h->nodes[i].id && (i >= backup.saved.capacity || !backup.saved.nodes[i].id))
                    free(h->nodes[i].bytes);
            free(h->nodes);
            size_t peak = h->peak;
            *h = backup.saved;
            h->peak = peak;
        }
        for (uint32_t i = 0; i < h->capacity; ++i)
            if (h->nodes[i].id) {
                if (h->nodes[i].flags & H_STAGED)
                    h_erase(h, i);
                else
                    h->nodes[i].flags &= (uint8_t)~H_SEEN;
            }
        h->used = initial_used;
        h->next_id = initial_id;
        return r;
    }
    if (backup.captured) {
        free(backup.saved.nodes);
        h->allocation -= h_metadata(backup.saved.capacity);
    }
    h->has_confirmed = false;
    for (uint32_t i = 0; i < h->capacity; ++i) {
        struct gb_tray_host_node *n = &h->nodes[i];
        if (!n->id)
            continue;
        if (n->flags & H_STAGED) {
            n->flags = H_PRESENT | H_CONFIRMED;
            h->has_confirmed = true;
            ++h->wanted;
        } else if ((n->flags & H_PRESENT) &&
                   ((n->flags & (H_TOUCHED | H_SEEN)) || result.invalid)) {
            /* An invalid key has no target identity. It cannot justify
             * removing an otherwise unmentioned known row. */
            if (!(n->flags & (H_TOUCHED | H_SEEN))) {
                h->needs_snapshot = true;
                n->flags = H_PRESENT;
            } else {
                n->flags = H_PRESENT | H_CONFIRMED;
                h->has_confirmed = true;
            }
        } else {
            h_retire(h, i);
            h_erase(h, i);
        }
    }
    h_compact(h);
    h->snapshot = 0;
    ++h->revision;
    *report = result;
    return 1;
}
int gb_tray_host_snapshot(struct gb_tray_host *h, uint64_t generation, uint64_t token,
                          struct gb_bytes source, const struct gb_bus_span *keys, uint32_t count,
                          struct gb_tray_host_report *report)
{
    if (!h || !token || !report || (count && !keys) || (source.length && !source.data))
        return -GB_EINVAL;
    if (h->generation != generation || h->snapshot != token)
        return 0;
    if (h->snapshot_obsolete) {
        int r = gb_tray_host_abort(h, generation, token);
        if (r == 1)
            *report = (struct gb_tray_host_report){.first_invalid = UINT32_MAX};
        return r;
    }
    return h_snapshot_apply(h, source, keys, count, report);
}
int gb_tray_host_replace(struct gb_tray_host *h, uint64_t generation, uint64_t authority,
                         struct gb_bytes source, const struct gb_bus_span *keys, uint32_t count,
                         struct gb_tray_host_report *report)
{
    if (!h || !report || (count && !keys) || (source.length && !source.data))
        return -GB_EINVAL;
    if (!authority || h->generation != generation || h->authority != authority)
        return 0;
    if (h->snapshot) {
        int r = gb_tray_host_abort(h, generation, h->snapshot);
        if (r < 0)
            return r;
    }
    h->needs_snapshot = false;
    int r = h_snapshot_apply(h, source, keys, count, report);
    if (r < 0)
        gb_tray_host_invalidate(h);
    return r;
}
static int h_lookup(const struct gb_tray_host *h, uint64_t id, uint8_t flags, bool resolved,
                    struct gb_tray_item_view *out)
{
    if (!h || !out)
        return -GB_EINVAL;
    uint32_t slot = h_id_slot(h, id);
    if (slot == H_NONE || (h->nodes[slot].flags & flags) != flags ||
        (resolved && !h->nodes[slot].owner_bytes))
        return 0;
    *out = h_view(&h->nodes[slot]);
    return 1;
}
int gb_tray_host_id(const struct gb_tray_host *h, uint64_t id, bool resolved,
                    struct gb_tray_item_view *out)
{
    return h_lookup(h, id, H_PRESENT, resolved, out);
}
int gb_tray_host_action_id(const struct gb_tray_host *h, uint64_t id, struct gb_tray_item_view *out)
{
    return h_lookup(h, id, H_PRESENT | H_CONFIRMED, true, out);
}
int gb_tray_host_next(const struct gb_tray_host *h, struct gb_tray_roster_cursor *cursor,
                      bool resolved, struct gb_tray_item_view *out)
{
    if (!h || !cursor || !out)
        return -GB_EINVAL;
    if (!cursor->revision)
        cursor->revision = h->revision;
    if (cursor->revision != h->revision)
        return -GB_ESTALE;
    while (cursor->position < h->used) {
        uint32_t slot = h->order_slots[cursor->position++];
        if (slot != H_NONE && (h->nodes[slot].flags & H_PRESENT) &&
            (!resolved || h->nodes[slot].owner_bytes)) {
            *out = h_view(&h->nodes[slot]);
            return 1;
        }
    }
    return 0;
}
int gb_tray_host_bind(struct gb_tray_host *h, uint64_t id, struct gb_bytes owner)
{
    if (!h || gb_bus_name_validate(&owner, GB_BUS_NAME_UNIQUE))
        return -GB_EINVAL;
    uint32_t slot = h_id_slot(h, id);
    if (slot == H_NONE || !(h->nodes[slot].flags & H_PRESENT))
        return 0;
    struct gb_tray_host_node *n = &h->nodes[slot];
    if (n->owner_bytes)
        return h_equal(h_view(n).owner, owner) ? 0 : -GB_ESTALE;
    if (h->revision == UINT64_MAX)
        return -GB_EOVERFLOW;
    if (n->bytes[0] == ':') {
        if (!h_equal((struct gb_bytes){n->bytes, n->service_bytes}, owner))
            return -GB_ESTALE;
        n->owner_bytes = (uint8_t)owner.length;
    } else if (owner.length <= n->owner_capacity) {
        memcpy(n->bytes + n->key_bytes, owner.data, owner.length);
        n->owner_bytes = (uint8_t)owner.length;
    } else {
        size_t bytes;
        if (ckd_add(&bytes, n->key_bytes, owner.length))
            return -GB_EOVERFLOW;
        if (bytes > h->budget - h->allocation)
            return -GB_ENOSPC;
        uint8_t *copy = malloc(bytes);
        if (!copy)
            return -GB_ENOMEM;
        memcpy(copy, n->bytes, n->key_bytes);
        memcpy(copy + n->key_bytes, owner.data, owner.length);
        size_t peak = h->allocation + bytes;
        h->allocation += owner.length - n->owner_capacity;
        if (peak > h->peak)
            h->peak = peak;
        free(n->bytes);
        n->bytes = copy;
        n->owner_bytes = (uint8_t)owner.length;
        n->owner_capacity = n->owner_bytes;
    }
    h->text_bytes += (size_t)n->key_bytes + n->owner_bytes;
    ++h->ready;
    ++h->revision;
    return 1;
}
int gb_tray_host_remove(struct gb_tray_host *h, uint64_t id)
{
    if (!h)
        return -GB_EINVAL;
    uint32_t slot = h_id_slot(h, id);
    if (slot == H_NONE || !(h->nodes[slot].flags & H_PRESENT))
        return 0;
    if (h->revision == UINT64_MAX)
        return -GB_EOVERFLOW;
    h_retire(h, slot);
    if (h->snapshot)
        h->nodes[slot].flags = H_TOUCHED;
    else
        h_erase(h, slot);
    h_compact(h);
    ++h->revision;
    return 1;
}
int gb_tray_host_owner_lost(struct gb_tray_host *h, struct gb_bytes name, struct gb_bytes old)
{
    if (!h || !name.data || !name.length || name.length > 255 || !old.data || !old.length ||
        old.length > 255)
        return -GB_EINVAL;
    if (h->revision == UINT64_MAX)
        return -GB_EOVERFLOW;
    uint8_t names[255], owners[255];
    memcpy(names, name.data, name.length);
    memcpy(owners, old.data, old.length);
    name.data = names;
    old.data = owners;
    uint32_t removed = 0;
    for (uint32_t i = 0; i < h->capacity; ++i) {
        const struct gb_tray_host_node *n = &h->nodes[i];
        if (!n->id || !(n->flags & H_PRESENT))
            continue;
        struct gb_tray_item_view v = h_view(n);
        bool exact = h_equal(v.service, name) && (!v.owner.length || h_equal(v.owner, old));
        bool unique = h_equal(name, old) && h_equal(v.owner, old);
        if (exact || unique) {
            h_retire(h, i);
            if (h->snapshot)
                h->nodes[i].flags = H_TOUCHED;
            else
                h_erase(h, i);
            ++removed;
        }
    }
    if (removed) {
        h_compact(h);
        ++h->revision;
    }
    return removed ? 1 : 0;
}
void gb_tray_host_release(struct gb_tray_host *h)
{
    if (!h)
        return;
    h_clear(h);
    free(h->nodes);
    *h = (struct gb_tray_host){};
}
void gb_tray_host_ids_after(struct gb_tray_host *h, uint64_t last)
{
    if (h && h->next_id < last)
        h->next_id = last;
}
