#include "tray_roster.h"
#include "protocol/error.h"
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>
#define XXH_INLINE_ALL
#include <xxhash/xxhash.h>
static_assert(XXH_VERSION_NUMBER == 804);

static constexpr uint32_t NONE = UINT32_MAX;
struct gb_tray_roster_node {
    uint64_t id;
    uint8_t *bytes;
    uint32_t key_bytes, position, hash;
    uint8_t service_bytes, owner_bytes;
};
struct gb_tray_roster_index {
    uint32_t hash, slot;
};
static_assert(sizeof(struct gb_tray_roster_node) == 32);
static_assert(sizeof(struct gb_tray_roster_index) == 8);

static uint32_t hash_key(struct gb_bytes key)
{
    /* XXH3's short/midsize path ends at 240 bytes. WAMR qualification favors
     * that path for short keys and XXH64 for long keys. Hashes are internal. */
    uint64_t hash =
        key.length <= 240 ? XXH3_64bits(key.data, key.length) : XXH64(key.data, key.length, 0);
    return (uint32_t)(hash ^ (hash >> 32));
}
static bool equal(struct gb_bytes a, struct gb_bytes b)
{
    return a.length == b.length && (!a.length || !memcmp(a.data, b.data, a.length));
}
static struct gb_tray_item_view view(const struct gb_tray_roster_node *n)
{
    return (struct gb_tray_item_view){
        n->id,
        {n->bytes, n->key_bytes},
        {n->bytes, n->service_bytes},
        {n->bytes + n->service_bytes, n->key_bytes - n->service_bytes},
        {n->bytes + n->key_bytes, n->owner_bytes}};
}
static uint32_t locate(const struct gb_tray_roster *r, struct gb_bytes key, uint32_t hash)
{
    if (!r->count)
        return NONE;
    uint32_t mask = r->capacity * 2 - 1, at = hash & mask;
    while (r->index[at].slot != NONE) {
        const struct gb_tray_roster_node *n = &r->nodes[r->index[at].slot];
        if (r->index[at].hash == hash && equal(key, (struct gb_bytes){n->bytes, n->key_bytes}))
            return at;
        at = (at + 1) & mask;
    }
    return NONE;
}
static void insert_index(struct gb_tray_roster *r, uint32_t slot)
{
    uint32_t mask = r->capacity * 2 - 1, hash = r->nodes[slot].hash, at = hash & mask;
    while (r->index[at].slot != NONE)
        at = (at + 1) & mask;
    r->index[at] = (struct gb_tray_roster_index){hash, slot};
}
static void remove_index(struct gb_tray_roster *r, uint32_t hole)
{
    uint32_t mask = r->capacity * 2 - 1;
    for (uint32_t at = (hole + 1) & mask; r->index[at].slot != NONE; at = (at + 1) & mask) {
        uint32_t start = r->index[at].hash & mask;
        if (((hole - start) & mask) < ((at - start) & mask)) {
            r->index[hole] = r->index[at];
            hole = at;
        }
    }
    r->index[hole].slot = NONE;
}
static size_t metadata(uint32_t capacity)
{
    return (size_t)capacity *
           (sizeof(struct gb_tray_roster_node) + 2 * sizeof(struct gb_tray_roster_index) +
            2 * sizeof(uint64_t) + 2 * sizeof(uint32_t));
}
static int grow(struct gb_tray_roster *r)
{
    if (r->capacity >= UINT32_MAX / 4)
        return -GB_EOVERFLOW;
    uint32_t capacity = r->capacity ? r->capacity * 2 : 1;
    size_t bytes;
    if (ckd_mul(&bytes, capacity, metadata(1)))
        return -GB_EOVERFLOW;
    size_t total;
    if (ckd_add(&total, r->allocation, bytes))
        return -GB_EOVERFLOW;
    if (total > r->budget)
        return -GB_ENOSPC;
    struct gb_tray_roster_node *nodes = malloc(bytes);
    if (!nodes)
        return -GB_ENOMEM;
    if (r->capacity)
        memcpy(nodes, r->nodes, (size_t)r->capacity * sizeof(*nodes));
    struct gb_tray_roster_index *index = (void *)(nodes + capacity);
    memset(index, 255, (size_t)capacity * 2 * sizeof(*index));
    uint64_t *ids = (void *)(index + capacity * 2);
    uint32_t *slots = (void *)(ids + capacity * 2);
    if (r->used) {
        memcpy(ids, r->order_ids, (size_t)r->used * sizeof(*ids));
        memcpy(slots, r->order_slots, (size_t)r->used * sizeof(*slots));
    }
    for (uint32_t i = r->capacity; i < capacity; ++i)
        nodes[i] = (struct gb_tray_roster_node){.position = i + 1 == capacity ? NONE : i + 1};
    r->free_head = r->capacity;
    r->order_ids = ids;
    r->order_slots = slots;
    free(r->nodes);
    r->allocation = r->allocation - metadata(r->capacity) + bytes;
    if (total > r->peak)
        r->peak = total;
    r->nodes = nodes;
    r->index = index;
    r->capacity = capacity;
    for (uint32_t i = 0; i < r->count; ++i)
        insert_index(r, i); /* Growth happens only with all existing slots live. */
    return 0;
}
static void compact(struct gb_tray_roster *r)
{
    uint32_t out = 0;
    for (uint32_t i = 0; i < r->used; ++i) {
        uint32_t slot = r->order_slots[i];
        if (slot == NONE)
            continue;
        r->order_ids[out] = r->order_ids[i];
        r->order_slots[out] = slot;
        r->nodes[slot].position = out++;
    }
    r->used = out;
}
static uint32_t id_slot(const struct gb_tray_roster *r, uint64_t id)
{
    if (!id)
        return NONE;
    uint32_t low = 0, high = r->used;
    while (low < high) {
        uint32_t middle = low + (high - low) / 2;
        if (r->order_ids[middle] < id)
            low = middle + 1;
        else
            high = middle;
    }
    return low < r->used && r->order_ids[low] == id ? r->order_slots[low] : NONE;
}
static void free_value(struct gb_tray_roster *r, struct gb_tray_roster_node *n)
{
    r->allocation -= (size_t)n->key_bytes + n->owner_bytes;
    free(n->bytes);
}
static void erase(struct gb_tray_roster *r, uint32_t slot)
{
    struct gb_tray_roster_node *n = &r->nodes[slot];
    /* Identity is already established. Do not compare a known record's key
     * bytes again while finding its index bucket. */
    uint32_t mask = r->capacity * 2 - 1, bucket = n->hash & mask;
    while (r->index[bucket].slot != slot)
        bucket = (bucket + 1) & mask;
    remove_index(r, bucket);
    r->order_slots[n->position] = NONE;
    free_value(r, n);
    *n = (struct gb_tray_roster_node){.position = r->free_head};
    r->free_head = slot;
    --r->count;
    if (r->used > r->count * 2)
        compact(r);
}
int gb_tray_roster_init(struct gb_tray_roster *r, size_t budget)
{
    if (!r || budget < sizeof(*r))
        return -GB_EINVAL;
    *r = (struct gb_tray_roster){.budget = budget,
                                 .allocation = sizeof(*r),
                                 .peak = sizeof(*r),
                                 .revision = 1,
                                 .free_head = NONE};
    return 0;
}
int gb_tray_roster_put(struct gb_tray_roster *r, struct gb_bytes key, uint32_t service,
                       struct gb_bytes owner, uint64_t *id, uint64_t *retired)
{
    if (!r || !r->budget || !id || !retired || !key.data || !owner.data || !service ||
        service > 255 || service > key.length ||
        (service < key.length && key.data[service] != '/') || memchr(key.data, '/', service) ||
        !owner.length || owner.length > 255 || owner.data[0] != ':')
        return -GB_EINVAL;
    uint32_t hash = hash_key(key), found = locate(r, key, hash),
             slot = found == NONE ? NONE : r->index[found].slot;
    if (slot != NONE && equal(view(&r->nodes[slot]).owner, owner)) {
        *id = r->nodes[slot].id;
        *retired = 0;
        return 0;
    }
    if (r->next_id == UINT64_MAX || r->revision == UINT64_MAX)
        return -GB_EOVERFLOW;
    size_t bytes, total;
    if (ckd_add(&bytes, key.length, owner.length) || ckd_add(&total, r->allocation, bytes))
        return -GB_EOVERFLOW;
    if (total > r->budget)
        return -GB_ENOSPC;
    uint8_t *value = malloc(bytes);
    if (!value)
        return -GB_ENOMEM;
    memcpy(value, key.data, key.length);
    memcpy(value + key.length, owner.data, owner.length);
    r->allocation = total;
    if (total > r->peak)
        r->peak = total;
    if (slot == NONE && r->count == r->capacity) {
        int error = grow(r);
        if (error) {
            free(value);
            r->allocation -= bytes;
            return error;
        }
    }
    uint64_t old = slot == NONE ? 0 : r->nodes[slot].id;
    if (slot != NONE)
        erase(r, slot);
    slot = r->free_head;
    r->free_head = r->nodes[slot].position;
    uint32_t position = r->used++;
    r->order_ids[position] = r->next_id + 1;
    r->order_slots[position] = slot;
    r->nodes[slot] = (struct gb_tray_roster_node){
        ++r->next_id, value, key.length, position, hash, (uint8_t)service, (uint8_t)owner.length};
    ++r->count;
    insert_index(r, slot);
    ++r->revision;
    *id = r->next_id;
    *retired = old;
    return old ? 2 : 1;
}
int gb_tray_roster_key(const struct gb_tray_roster *r, struct gb_bytes key,
                       struct gb_tray_item_view *out)
{
    if (!r || !out || (key.length && !key.data))
        return -GB_EINVAL;
    uint32_t at = locate(r, key, hash_key(key));
    if (at == NONE)
        return 0;
    *out = view(&r->nodes[r->index[at].slot]);
    return 1;
}
int gb_tray_roster_id(const struct gb_tray_roster *r, uint64_t id, struct gb_tray_item_view *out)
{
    if (!r || !out)
        return -GB_EINVAL;
    uint32_t slot = id_slot(r, id);
    if (slot == NONE)
        return 0;
    *out = view(&r->nodes[slot]);
    return 1;
}
int gb_tray_roster_remove(struct gb_tray_roster *r, uint64_t id)
{
    if (!r)
        return -GB_EINVAL;
    uint32_t slot = id_slot(r, id);
    if (slot == NONE)
        return 0;
    if (r->revision == UINT64_MAX)
        return -GB_EOVERFLOW;
    erase(r, slot);
    ++r->revision;
    return 1;
}
int gb_tray_roster_retire(struct gb_tray_roster *r, struct gb_bytes service, struct gb_bytes owner,
                          int (*notify)(void *, const struct gb_tray_item_view *), void *context,
                          uint32_t *removed)
{
    if (!r || !removed || service.length > 255 || owner.length > 255 ||
        (service.length && !service.data) || !owner.data || !owner.length)
        return -GB_EINVAL;
    if (!r->count) {
        *removed = 0;
        return 0;
    }
    if (r->revision == UINT64_MAX)
        return -GB_EOVERFLOW;
    /* Selectors may themselves be borrowed from a row that will retire. */
    uint8_t service_copy[255], owner_copy[255];
    if (service.length)
        memcpy(service_copy, service.data, service.length);
    memcpy(owner_copy, owner.data, owner.length);
    service.data = service_copy;
    owner.data = owner_copy;
    uint32_t count = 0;
    int error = 0;
    for (uint32_t i = 0; i < r->capacity; ++i) {
        if (!r->nodes[i].id)
            continue;
        struct gb_tray_item_view v = view(&r->nodes[i]);
        if (equal(v.owner, owner) && (!service.length || equal(v.service, service))) {
            int result = notify ? notify(context, &v) : 0;
            if (!error && result)
                error = result;
            erase(r, i);
            ++count;
        }
    }
    if (count)
        ++r->revision;
    *removed = count;
    return error;
}
int gb_tray_roster_next(const struct gb_tray_roster *r, struct gb_tray_roster_cursor *cursor,
                        struct gb_tray_item_view *out)
{
    if (!r || !cursor || !out)
        return -GB_EINVAL;
    if (!cursor->revision)
        cursor->revision = r->revision;
    if (cursor->revision != r->revision)
        return -GB_ESTALE;
    while (cursor->position < r->used) {
        uint32_t slot = r->order_slots[cursor->position++];
        if (slot != NONE) {
            *out = view(&r->nodes[slot]);
            return 1;
        }
    }
    return 0;
}
int gb_tray_roster_clear(struct gb_tray_roster *r)
{
    if (!r)
        return -GB_EINVAL;
    if (!r->count)
        return 0;
    if (r->revision == UINT64_MAX)
        return -GB_EOVERFLOW;
    for (uint32_t i = 0; i < r->capacity; ++i) {
        if (r->nodes[i].id)
            free_value(r, &r->nodes[i]);
        r->nodes[i] = (struct gb_tray_roster_node){.position = i + 1 == r->capacity ? NONE : i + 1};
    }
    r->free_head = 0;
    r->used = 0;
    memset(r->index, 255, (size_t)r->capacity * 2 * sizeof(*r->index));
    r->count = 0;
    ++r->revision;
    return 0;
}
size_t gb_tray_roster_text_bytes(const struct gb_tray_roster *r)
{
    return r->allocation - sizeof(*r) - metadata(r->capacity);
}
void gb_tray_roster_release(struct gb_tray_roster *r)
{
    if (r) {
        r->revision = 1;
        (void)gb_tray_roster_clear(r);
        free(r->nodes);
        *r = (struct gb_tray_roster){};
    }
}
void gb_tray_roster_ids_after(struct gb_tray_roster *r, uint64_t last)
{
    if (r && r->next_id < last)
        r->next_id = last;
}
