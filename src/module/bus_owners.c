#include "bus_owners.h"
#include "bus_message.h"
#include "protocol/error.h"
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>
#define XXH_INLINE_ALL
#include <xxhash/xxhash.h>
static_assert(XXH_VERSION_NUMBER == 804);

static constexpr uint32_t O_NONE = UINT32_MAX;
enum owner_phase : uint8_t { O_FREE, O_NEEDED, O_ATTACHED, O_OFFERED, O_READY, O_STOPPED };
enum waiter_phase : uint8_t { W_FREE, W_WAITING, W_LOAN, W_CANCELED, W_LOCAL };
struct gb_owner_index {
    uint32_t hash, slot;
};
struct gb_owner_name {
    uint64_t version;
    uint8_t *bytes;
    uint32_t hash, groups, accepting, next;
    uint8_t length;
};
struct gb_owner_group {
    uint64_t id, sequence, version;
    union {
        uint32_t serial;
        struct {
            uint8_t *bytes;
            int status;
            uint8_t length;
            bool error;
        } answer;
    };
    uint32_t name, references, head, tail, previous, next, issued_previous, issued_next;
    enum owner_phase phase;
};
struct gb_owner_waiter {
    uint64_t consumer, deadline;
    uint32_t domain, group, hash, previous, next;
    union {
        uint32_t heap;
        int local_status;
    };
    enum waiter_phase phase;
};
struct gb_owner_death {
    uint64_t sequence;
    uint8_t *bytes;
    uint32_t hash, next;
    uint8_t length;
};
static bool o_equal(struct gb_bytes a, struct gb_bytes b)
{
    return a.length == b.length && (!a.length || !memcmp(a.data, b.data, a.length));
}
static uint32_t o_hash(struct gb_bytes name)
{
    uint64_t h =
        name.length <= 240 ? XXH3_64bits(name.data, name.length) : XXH64(name.data, name.length, 0);
    return (uint32_t)(h ^ (h >> 32));
}
static uint32_t o_consumer_hash(struct gb_owner_consumer c)
{
    uint64_t h = c.id ^ ((uint64_t)c.domain * UINT64_C(0x9e3779b97f4a7c15));
    h = (h ^ (h >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    h = (h ^ (h >> 27)) * UINT64_C(0x94d049bb133111eb);
    return (uint32_t)(h ^ (h >> 31) ^ (h >> 32));
}
static struct gb_bytes o_name(const struct gb_bus_owners *o, uint32_t slot)
{
    return (struct gb_bytes){o->names[slot].bytes, o->names[slot].length};
}
static int o_allocate(struct gb_bus_owners *o, size_t bytes, void **out)
{
    if (bytes > o->budget - o->allocation)
        return -GB_ENOSPC;
    void *p = malloc(bytes);
    if (!p)
        return -GB_ENOMEM;
    o->allocation += bytes;
    if (o->allocation > o->peak)
        o->peak = o->allocation;
    *out = p;
    return 0;
}
static void o_free(struct gb_bus_owners *o, void *p, size_t bytes)
{
    if (p) {
        free(p);
        o->allocation -= bytes;
    }
}
static void o_index_put(struct gb_owner_index *index, uint32_t capacity, uint32_t hash,
                        uint32_t slot)
{
    uint32_t mask = capacity * 2 - 1, at = hash & mask;
    while (index[at].slot != O_NONE)
        at = (at + 1) & mask;
    index[at] = (struct gb_owner_index){hash, slot};
}
static void o_index_remove(struct gb_owner_index *index, uint32_t capacity, uint32_t hash,
                           uint32_t slot)
{
    uint32_t mask = capacity * 2 - 1, hole = hash & mask;
    while (index[hole].slot != slot)
        hole = (hole + 1) & mask;
    for (uint32_t at = (hole + 1) & mask; index[at].slot != O_NONE; at = (at + 1) & mask) {
        uint32_t start = index[at].hash & mask;
        if (((hole - start) & mask) < ((at - start) & mask)) {
            index[hole] = index[at];
            hole = at;
        }
    }
    index[hole].slot = O_NONE;
}
static uint32_t o_find_name(const struct gb_bus_owners *o, struct gb_bytes name, uint32_t hash)
{
    if (!o->name_count)
        return O_NONE;
    uint32_t mask = o->name_capacity * 2 - 1, at = hash & mask;
    while (o->name_index[at].slot != O_NONE) {
        uint32_t slot = o->name_index[at].slot;
        if (o->name_index[at].hash == hash && o_equal(name, o_name(o, slot)))
            return slot;
        at = (at + 1) & mask;
    }
    return O_NONE;
}
static uint32_t o_find_consumer(const struct gb_bus_owners *o, struct gb_owner_consumer c,
                                uint32_t hash)
{
    if (!o->waiter_count)
        return O_NONE;
    uint32_t mask = o->waiter_capacity * 2 - 1, at = hash & mask;
    while (o->consumer_index[at].slot != O_NONE) {
        uint32_t slot = o->consumer_index[at].slot;
        const struct gb_owner_waiter *w = &o->waiters[slot];
        if (o->consumer_index[at].hash == hash && w->consumer == c.id && w->domain == c.domain)
            return slot;
        at = (at + 1) & mask;
    }
    return O_NONE;
}
static uint32_t o_find_death(const struct gb_bus_owners *o, struct gb_bytes name, uint32_t hash)
{
    if (!o->death_count)
        return O_NONE;
    uint32_t mask = o->death_capacity * 2 - 1, at = hash & mask;
    while (o->death_index[at].slot != O_NONE) {
        uint32_t slot = o->death_index[at].slot;
        const struct gb_owner_death *d = &o->deaths[slot];
        if (o->death_index[at].hash == hash &&
            o_equal(name, (struct gb_bytes){d->bytes, d->length}))
            return slot;
        at = (at + 1) & mask;
    }
    return O_NONE;
}
static int o_capacity(uint32_t old, size_t stride, uint32_t *capacity, size_t *bytes)
{
    if (old >= UINT32_MAX / 4)
        return -GB_EOVERFLOW;
    *capacity = old ? old * 2 : 4;
    return ckd_mul(bytes, *capacity, stride) ? -GB_EOVERFLOW : 0;
}
static int o_grow_names(struct gb_bus_owners *o)
{
    uint32_t cap;
    size_t bytes;
    size_t stride = sizeof(*o->names) + 2 * sizeof(*o->name_index);
    int r = o_capacity(o->name_capacity, stride, &cap, &bytes);
    struct gb_owner_name *next = nullptr;
    if (!r)
        r = o_allocate(o, bytes, (void **)&next);
    if (r)
        return r;
    if (o->name_capacity)
        memcpy(next, o->names, o->name_capacity * sizeof(*next));
    struct gb_owner_index *index = (void *)(next + cap);
    memset(index, 255, cap * 2 * sizeof(*index));
    for (uint32_t i = 0; i < o->name_capacity; ++i)
        if (next[i].length)
            o_index_put(index, cap, next[i].hash, i);
    for (uint32_t i = o->name_capacity; i < cap; ++i)
        next[i] = (struct gb_owner_name){.next = i + 1 == cap ? o->name_free : i + 1};
    o_free(o, o->names, (size_t)o->name_capacity * stride);
    o->names = next;
    o->name_index = index;
    o->name_free = o->name_capacity;
    o->name_capacity = cap;
    return 0;
}
static int o_grow_groups(struct gb_bus_owners *o)
{
    uint32_t cap;
    size_t bytes;
    int r = o_capacity(o->group_capacity, sizeof(*o->groups), &cap, &bytes);
    struct gb_owner_group *next = nullptr;
    if (!r)
        r = o_allocate(o, bytes, (void **)&next);
    if (r)
        return r;
    if (o->group_capacity)
        memcpy(next, o->groups, o->group_capacity * sizeof(*next));
    for (uint32_t i = o->group_capacity; i < cap; ++i)
        next[i] = (struct gb_owner_group){.next = i + 1 == cap ? o->group_free : i + 1};
    o_free(o, o->groups, (size_t)o->group_capacity * sizeof(*next));
    o->groups = next;
    o->group_free = o->group_capacity;
    o->group_capacity = cap;
    return 0;
}
static size_t o_waiter_stride(void)
{
    return sizeof(struct gb_owner_waiter) + 2 * sizeof(struct gb_owner_index) + sizeof(uint64_t) +
           sizeof(uint32_t);
}
static int o_grow_waiters(struct gb_bus_owners *o)
{
    uint32_t cap;
    size_t bytes;
    int r = o_capacity(o->waiter_capacity, o_waiter_stride(), &cap, &bytes);
    struct gb_owner_waiter *next = nullptr;
    if (!r)
        r = o_allocate(o, bytes, (void **)&next);
    if (r)
        return r;
    if (o->waiter_capacity)
        memcpy(next, o->waiters, o->waiter_capacity * sizeof(*next));
    struct gb_owner_index *index = (void *)(next + cap);
    uint64_t *deadlines = (void *)(index + cap * 2);
    uint32_t *heap = (void *)(deadlines + cap);
    memset(index, 255, cap * 2 * sizeof(*index));
    if (o->heap_count) {
        memcpy(deadlines, o->deadlines, o->heap_count * sizeof(*deadlines));
        memcpy(heap, o->heap, o->heap_count * sizeof(*heap));
    }
    for (uint32_t i = 0; i < o->waiter_capacity; ++i)
        if (next[i].phase != W_FREE && next[i].phase != W_CANCELED)
            o_index_put(index, cap, next[i].hash, i);
    for (uint32_t i = o->waiter_capacity; i < cap; ++i)
        next[i] = (struct gb_owner_waiter){.next = i + 1 == cap ? o->waiter_free : i + 1};
    o_free(o, o->waiters, (size_t)o->waiter_capacity * o_waiter_stride());
    o->waiters = next;
    o->consumer_index = index;
    o->deadlines = deadlines;
    o->heap = heap;
    o->waiter_free = o->waiter_capacity;
    o->waiter_capacity = cap;
    return 0;
}
static int o_grow_deaths(struct gb_bus_owners *o)
{
    uint32_t cap;
    size_t bytes;
    size_t stride = sizeof(*o->deaths) + 2 * sizeof(*o->death_index);
    int r = o_capacity(o->death_capacity, stride, &cap, &bytes);
    struct gb_owner_death *next = nullptr;
    if (!r)
        r = o_allocate(o, bytes, (void **)&next);
    if (r)
        return r;
    if (o->death_capacity)
        memcpy(next, o->deaths, o->death_capacity * sizeof(*next));
    struct gb_owner_index *index = (void *)(next + cap);
    memset(index, 255, cap * 2 * sizeof(*index));
    for (uint32_t i = 0; i < o->death_capacity; ++i)
        if (next[i].length)
            o_index_put(index, cap, next[i].hash, i);
    for (uint32_t i = o->death_capacity; i < cap; ++i)
        next[i] = (struct gb_owner_death){.next = i + 1 == cap ? o->death_free : i + 1};
    o_free(o, o->deaths, (size_t)o->death_capacity * stride);
    o->deaths = next;
    o->death_index = index;
    o->death_free = o->death_capacity;
    o->death_capacity = cap;
    return 0;
}
static void o_queue_add(struct gb_bus_owners *o, uint32_t slot, bool ready)
{
    uint32_t *head = ready ? &o->ready_head : &o->needed_head,
             *tail = ready ? &o->ready_tail : &o->needed_tail;
    struct gb_owner_group *g = &o->groups[slot];
    g->previous = *tail;
    g->next = O_NONE;
    if (*tail != O_NONE)
        o->groups[*tail].next = slot;
    else
        *head = slot;
    *tail = slot;
}
static void o_queue_remove(struct gb_bus_owners *o, uint32_t slot, bool ready)
{
    uint32_t *head = ready ? &o->ready_head : &o->needed_head,
             *tail = ready ? &o->ready_tail : &o->needed_tail;
    struct gb_owner_group *g = &o->groups[slot];
    if (g->previous != O_NONE)
        o->groups[g->previous].next = g->next;
    else
        *head = g->next;
    if (g->next != O_NONE)
        o->groups[g->next].previous = g->previous;
    else
        *tail = g->previous;
    g->previous = g->next = O_NONE;
}
static void o_issued_add(struct gb_bus_owners *o, uint32_t slot)
{
    struct gb_owner_group *g = &o->groups[slot];
    g->issued_previous = o->issued_tail;
    g->issued_next = O_NONE;
    if (o->issued_tail != O_NONE)
        o->groups[o->issued_tail].issued_next = slot;
    else
        o->issued_head = slot;
    o->issued_tail = slot;
}
static void o_issued_remove(struct gb_bus_owners *o, uint32_t slot)
{
    struct gb_owner_group *g = &o->groups[slot];
    if (g->issued_previous != O_NONE)
        o->groups[g->issued_previous].issued_next = g->issued_next;
    else
        o->issued_head = g->issued_next;
    if (g->issued_next != O_NONE)
        o->groups[g->issued_next].issued_previous = g->issued_previous;
    else
        o->issued_tail = g->issued_previous;
    g->issued_previous = g->issued_next = O_NONE;
    g->sequence = 0;
}
static void o_heap_set(struct gb_bus_owners *o, uint32_t at, uint32_t slot, uint64_t deadline)
{
    o->heap[at] = slot;
    o->deadlines[at] = deadline;
    o->waiters[slot].heap = at;
}
static uint32_t o_heap_up(struct gb_bus_owners *o, uint32_t at, uint32_t slot, uint64_t deadline)
{
    while (at) {
        uint32_t parent = (at - 1) / 4;
        if (o->deadlines[parent] <= deadline)
            break;
        o_heap_set(o, at, o->heap[parent], o->deadlines[parent]);
        at = parent;
    }
    o_heap_set(o, at, slot, deadline);
    return at;
}
static void o_heap_remove(struct gb_bus_owners *o, uint32_t slot)
{
    uint32_t at = o->waiters[slot].heap, count = --o->heap_count;
    if (at == count)
        return;
    uint32_t moved = o->heap[count];
    uint64_t deadline = o->deadlines[count];
    if (at && deadline < o->deadlines[(at - 1) / 4]) {
        (void)o_heap_up(o, at, moved, deadline);
        return;
    }
    while ((uint64_t)at * 4 + 1 < count) {
        uint32_t first = at * 4 + 1, child = first;
        for (uint32_t i = 1; i < 4 && i < count - first; ++i)
            if (o->deadlines[first + i] < o->deadlines[child])
                child = first + i;
        if (deadline <= o->deadlines[child])
            break;
        o_heap_set(o, at, o->heap[child], o->deadlines[child]);
        at = child;
    }
    o_heap_set(o, at, moved, deadline);
}
static void o_member_add(struct gb_bus_owners *o, uint32_t slot)
{
    struct gb_owner_waiter *w = &o->waiters[slot];
    struct gb_owner_group *g = &o->groups[w->group];
    bool empty = g->head == O_NONE;
    w->previous = g->tail;
    w->next = O_NONE;
    if (g->tail != O_NONE)
        o->waiters[g->tail].next = slot;
    else
        g->head = slot;
    g->tail = slot;
    if (empty && g->phase == O_READY)
        o_queue_add(o, w->group, true);
}
static void o_member_remove(struct gb_bus_owners *o, uint32_t slot, bool keep_empty)
{
    struct gb_owner_waiter *w = &o->waiters[slot];
    struct gb_owner_group *g = &o->groups[w->group];
    if (w->previous != O_NONE)
        o->waiters[w->previous].next = w->next;
    else
        g->head = w->next;
    if (w->next != O_NONE)
        o->waiters[w->next].previous = w->previous;
    else
        g->tail = w->previous;
    if (g->head == O_NONE) {
        if (g->phase == O_READY)
            o_queue_remove(o, w->group, true);
        else if (!keep_empty) {
            if (g->phase == O_NEEDED)
                o_queue_remove(o, w->group, false);
            if (g->phase == O_ATTACHED || g->phase == O_OFFERED)
                if (o->cancel_query)
                    o->cancel_query(o->context, o->generation, g->serial);
            if (g->phase == O_OFFERED)
                o_issued_remove(o, w->group);
            if (o->names[g->name].accepting == w->group)
                o->names[g->name].accepting = O_NONE;
            g->phase = O_STOPPED;
        }
    }
    w->previous = w->next = O_NONE;
}
static void o_local_add(struct gb_bus_owners *o, uint32_t slot)
{
    struct gb_owner_waiter *w = &o->waiters[slot];
    w->previous = o->local_tail;
    w->next = O_NONE;
    if (o->local_tail != O_NONE)
        o->waiters[o->local_tail].next = slot;
    else
        o->local_head = slot;
    o->local_tail = slot;
}
static void o_local_remove(struct gb_bus_owners *o, uint32_t slot)
{
    struct gb_owner_waiter *w = &o->waiters[slot];
    if (w->previous != O_NONE)
        o->waiters[w->previous].next = w->next;
    else
        o->local_head = w->next;
    if (w->next != O_NONE)
        o->waiters[w->next].previous = w->previous;
    else
        o->local_tail = w->previous;
    w->previous = w->next = O_NONE;
}
static void o_group_release(struct gb_bus_owners *o, uint32_t slot)
{
    struct gb_owner_group *g = &o->groups[slot];
    if (--g->references)
        return;
    if (g->phase == O_READY) {
        if (g->sequence)
            o_issued_remove(o, slot);
        o_free(o, g->answer.bytes, g->answer.length);
    }
    uint32_t name = g->name;
    *g = (struct gb_owner_group){.next = o->group_free};
    o->group_free = slot;
    --o->group_count;
    struct gb_owner_name *n = &o->names[name];
    if (!--n->groups) {
        o_index_remove(o->name_index, o->name_capacity, n->hash, name);
        o_free(o, n->bytes, n->length);
        *n = (struct gb_owner_name){.next = o->name_free};
        o->name_free = name;
        --o->name_count;
    }
}
static void o_waiter_free(struct gb_bus_owners *o, uint32_t slot, bool reuse)
{
    uint32_t group = o->waiters[slot].group;
    o->waiters[slot] = (struct gb_owner_waiter){.next = o->waiter_free};
    if (!reuse) {
        o->waiter_free = slot;
        --o->waiter_count;
    }
    o_group_release(o, group);
}
static void o_cancel_slot(struct gb_bus_owners *o, uint32_t slot, bool reuse, bool keep_group)
{
    struct gb_owner_waiter *w = &o->waiters[slot];
    o_index_remove(o->consumer_index, o->waiter_capacity, w->hash, slot);
    if (w->phase == W_LOAN) {
        w->phase = W_CANCELED;
        return;
    }
    if (w->phase == W_LOCAL)
        o_local_remove(o, slot);
    else {
        o_heap_remove(o, slot);
        o_member_remove(o, slot, keep_group);
    }
    o_waiter_free(o, slot, reuse);
}
static int o_name_get(struct gb_bus_owners *o, struct gb_bytes name, uint32_t *out)
{
    if (!name.data || !name.length || name.length > 255)
        return -GB_EINVAL;
    uint32_t hash = o_hash(name), slot = o_find_name(o, name, hash);
    if (slot != O_NONE) {
        *out = slot;
        return 0;
    }
    if (gb_bus_name_validate(&name, GB_BUS_NAME_BUS))
        return -GB_EINVAL;
    uint8_t *copy;
    int r = o_allocate(o, name.length, (void **)&copy);
    if (r)
        return r;
    memcpy(copy, name.data, name.length);
    if (o->name_free == O_NONE)
        r = o_grow_names(o);
    if (r) {
        o_free(o, copy, name.length);
        return r;
    }
    slot = o->name_free;
    o->name_free = o->names[slot].next;
    o->names[slot] = (struct gb_owner_name){.version = o->sequence,
                                            .bytes = copy,
                                            .hash = hash,
                                            .accepting = O_NONE,
                                            .length = (uint8_t)name.length};
    o_index_put(o->name_index, o->name_capacity, hash, slot);
    ++o->name_count;
    *out = slot;
    return 0;
}
static void o_unused_name(struct gb_bus_owners *o, uint32_t slot)
{
    struct gb_owner_name *n = &o->names[slot];
    if (n->groups)
        return;
    o_index_remove(o->name_index, o->name_capacity, n->hash, slot);
    o_free(o, n->bytes, n->length);
    *n = (struct gb_owner_name){.next = o->name_free};
    o->name_free = slot;
    --o->name_count;
}
static int o_group_get(struct gb_bus_owners *o, uint32_t name, uint32_t *out)
{
    uint32_t slot = o->names[name].accepting;
    if (slot != O_NONE) {
        ++o->groups[slot].references;
        *out = slot;
        return 0;
    }
    if (o->next_query == UINT64_MAX)
        return -GB_EOVERFLOW;
    int r = o->group_free == O_NONE ? o_grow_groups(o) : 0;
    if (r)
        return r;
    slot = o->group_free;
    o->group_free = o->groups[slot].next;
    o->groups[slot] = (struct gb_owner_group){.id = ++o->next_query,
                                              .name = name,
                                              .references = 1,
                                              .head = O_NONE,
                                              .tail = O_NONE,
                                              .previous = O_NONE,
                                              .next = O_NONE,
                                              .issued_previous = O_NONE,
                                              .issued_next = O_NONE,
                                              .phase = O_NEEDED};
    o->names[name].accepting = slot;
    ++o->names[name].groups;
    ++o->group_count;
    o_queue_add(o, slot, false);
    *out = slot;
    return 0;
}
static bool o_query_matches(const struct gb_bus_owners *o, struct gb_owner_query q)
{
    return q.id && q.slot < o->group_capacity && o->groups[q.slot].id == q.id;
}
int gb_bus_owners_init(struct gb_bus_owners *o, size_t budget,
                       void (*cancel)(void *, uint64_t, uint32_t), void *context)
{
    if (!o || budget < sizeof(*o))
        return -GB_EINVAL;
    *o = (struct gb_bus_owners){.budget = budget,
                                .allocation = sizeof(*o),
                                .peak = sizeof(*o),
                                .name_free = O_NONE,
                                .group_free = O_NONE,
                                .waiter_free = O_NONE,
                                .death_free = O_NONE,
                                .needed_head = O_NONE,
                                .needed_tail = O_NONE,
                                .ready_head = O_NONE,
                                .ready_tail = O_NONE,
                                .issued_head = O_NONE,
                                .issued_tail = O_NONE,
                                .death_head = O_NONE,
                                .death_tail = O_NONE,
                                .local_head = O_NONE,
                                .local_tail = O_NONE,
                                .loan = O_NONE,
                                .cancel_query = cancel,
                                .context = context};
    return 0;
}
int gb_bus_owners_request(struct gb_bus_owners *o, struct gb_owner_consumer c, struct gb_bytes name,
                          uint64_t deadline)
{
    if (!o || !o->active || !deadline || deadline == UINT64_MAX)
        return -GB_EINVAL;
    uint32_t hash = o_consumer_hash(c), old = o_find_consumer(o, c, hash), name_slot, group;
    bool reuse = old != O_NONE && old != o->loan;
    int r = o_name_get(o, name, &name_slot);
    if (r)
        return r;
    r = o_group_get(o, name_slot, &group);
    if (r) {
        o_unused_name(o, name_slot);
        return r;
    }
    if (!reuse && o->waiter_free == O_NONE)
        r = o_grow_waiters(o);
    if (r) {
        struct gb_owner_group *g = &o->groups[group];
        if (g->references == 1 && g->head == O_NONE && g->phase == O_NEEDED) {
            o_queue_remove(o, group, false);
            o->names[g->name].accepting = O_NONE;
            g->phase = O_STOPPED;
        }
        o_group_release(o, group);
        return r;
    }
    uint32_t slot = reuse ? old : o->waiter_free;
    if (!reuse) {
        o->waiter_free = o->waiters[slot].next;
        ++o->waiter_count;
    }
    if (old != O_NONE)
        o_cancel_slot(o, old, reuse, o->waiters[old].group == group);
    o->waiters[slot] = (struct gb_owner_waiter){.consumer = c.id,
                                                .domain = c.domain,
                                                .deadline = deadline,
                                                .group = group,
                                                .hash = hash,
                                                .phase = W_WAITING};
    o_index_put(o->consumer_index, o->waiter_capacity, hash, slot);
    o_member_add(o, slot);
    (void)o_heap_up(o, o->heap_count++, slot, deadline);
    return 0;
}
int gb_bus_owners_cancel(struct gb_bus_owners *o, struct gb_owner_consumer c)
{
    if (!o)
        return -GB_EINVAL;
    uint32_t at = o_find_consumer(o, c, o_consumer_hash(c));
    if (at == O_NONE)
        return 0;
    o_cancel_slot(o, at, false, false);
    return 1;
}
bool gb_bus_owners_pending(const struct gb_bus_owners *o, struct gb_owner_consumer c)
{
    return o && o_find_consumer(o, c, o_consumer_hash(c)) != O_NONE;
}
int gb_bus_owners_next_query(const struct gb_bus_owners *o, struct gb_owner_work *out)
{
    if (!o || !out)
        return -GB_EINVAL;
    if (o->loan != O_NONE)
        return -GB_EBUSY;
    if (o->needed_head == O_NONE)
        return 0;
    uint32_t slot = o->needed_head;
    *out = (struct gb_owner_work){{o->groups[slot].id, slot}, o_name(o, o->groups[slot].name)};
    return 1;
}
int gb_bus_owners_attach(struct gb_bus_owners *o, struct gb_owner_query q, uint32_t serial)
{
    if (!o || !serial)
        return -GB_EINVAL;
    if (o->loan != O_NONE)
        return -GB_EBUSY;
    if (!o_query_matches(o, q) || o->groups[q.slot].phase != O_NEEDED)
        return 0;
    o_queue_remove(o, q.slot, false);
    o->groups[q.slot].phase = O_ATTACHED;
    o->groups[q.slot].serial = serial;
    return 1;
}
int gb_bus_owners_offered(struct gb_bus_owners *o, struct gb_owner_query q, uint32_t serial)
{
    if (!o)
        return -GB_EINVAL;
    if (o->loan != O_NONE)
        return -GB_EBUSY;
    if (!o_query_matches(o, q))
        return 0;
    struct gb_owner_group *g = &o->groups[q.slot];
    if (g->phase != O_ATTACHED || g->serial != serial)
        return 0;
    g->phase = O_OFFERED;
    g->sequence = o->sequence;
    g->version = o->names[g->name].version;
    o_issued_add(o, q.slot);
    return 1;
}
static bool o_group_current(const struct gb_bus_owners *o, const struct gb_owner_group *g)
{
    if (g->answer.status || g->version != o->names[g->name].version ||
        g->sequence < o->invalid_before)
        return false;
    if (g->answer.error || !g->answer.length)
        return true;
    struct gb_bytes owner = {g->answer.bytes, g->answer.length};
    uint32_t dead = o_find_death(o, owner, o_hash(owner));
    return dead == O_NONE || o->deaths[dead].sequence <= g->sequence;
}
int gb_bus_owners_finish(struct gb_bus_owners *o, uint64_t generation, struct gb_owner_query q,
                         uint32_t serial, struct gb_bytes owner, struct gb_bytes error, int status)
{
    if (!o || status > 0 || (owner.length && error.length) || owner.length > 255 ||
        error.length > 255 || (owner.length && !owner.data) || (error.length && !error.data))
        return -GB_EINVAL;
    if (o->loan != O_NONE)
        return -GB_EBUSY;
    if (generation != o->generation || !o_query_matches(o, q))
        return 0;
    struct gb_owner_group *g = &o->groups[q.slot];
    if ((g->phase != O_OFFERED && !(status && g->phase == O_ATTACHED)) || g->serial != serial)
        return 0;
    struct gb_bytes answer = error.length ? error : owner;
    if (!status && !answer.length)
        return -GB_EINVAL;
    if (status)
        answer = (struct gb_bytes){};
    uint8_t *copy = nullptr;
    int r = answer.length ? o_allocate(o, answer.length, (void **)&copy) : 0;
    if (r)
        return r;
    if (answer.length)
        memcpy(copy, answer.data, answer.length);
    if (g->phase == O_ATTACHED) {
        g->version = o->names[g->name].version;
        g->sequence = 0;
    }
    o->names[g->name].accepting = O_NONE;
    g->phase = O_READY;
    g->answer.bytes = copy;
    g->answer.length = (uint8_t)answer.length;
    g->answer.error = error.length != 0;
    g->answer.status = status;
    o_queue_add(o, q.slot, true);
    return 1;
}
int gb_bus_owners_observe(struct gb_bus_owners *o, struct gb_bytes name, struct gb_bytes old,
                          struct gb_bytes next)
{
    if (!o || !o->active || !name.data || !name.length || name.length > 255 || old.length > 255 ||
        next.length > 255 || (old.length && !old.data) || (next.length && !next.data))
        return -GB_EINVAL;
    if (o->loan != O_NONE)
        return -GB_EBUSY;
    if (o_equal(old, next))
        return 0;
    if (o->sequence == UINT64_MAX)
        return -GB_EOVERFLOW;
    uint64_t sequence = o->sequence + 1;
    uint32_t hash = o_hash(name), found = o_find_name(o, name, hash);
    bool dead = !next.length && o_equal(name, old) && o->issued_head != O_NONE;
    bool collapsed = false;
    if (dead && o_find_death(o, name, hash) == O_NONE) {
        uint8_t *copy = nullptr;
        int r = o_allocate(o, name.length, (void **)&copy);
        if (!r)
            memcpy(copy, name.data, name.length);
        if (!r && o->death_free == O_NONE)
            r = o_grow_deaths(o);
        if (r) {
            o_free(o, copy, name.length);
            o->invalid_before = sequence;
            collapsed = true;
        } else {
            uint32_t slot = o->death_free;
            o->death_free = o->deaths[slot].next;
            o->deaths[slot] =
                (struct gb_owner_death){sequence, copy, hash, O_NONE, (uint8_t)name.length};
            o_index_put(o->death_index, o->death_capacity, hash, slot);
            if (o->death_tail != O_NONE)
                o->deaths[o->death_tail].next = slot;
            else
                o->death_head = slot;
            o->death_tail = slot;
            ++o->death_count;
        }
    }
    o->sequence = sequence;
    if (found != O_NONE) {
        struct gb_owner_name *n = &o->names[found];
        n->version = sequence;
        uint32_t slot = n->accepting;
        if (slot != O_NONE && o->groups[slot].phase == O_OFFERED) {
            struct gb_owner_group *g = &o->groups[slot];
            if (o->cancel_query)
                o->cancel_query(o->context, o->generation, g->serial);
            o_issued_remove(o, slot);
            n->accepting = O_NONE;
            g->phase = O_READY;
            g->answer.bytes = nullptr;
            g->answer.length = 0;
            g->answer.error = false;
            g->answer.status = -GB_ESTALE;
            o_queue_add(o, slot, true);
        }
    }
    return collapsed ? 1 : 0;
}
int gb_bus_owners_next_result(struct gb_bus_owners *o, uint64_t now, struct gb_owner_result *out)
{
    if (!o || !out)
        return -GB_EINVAL;
    if (o->loan != O_NONE)
        return -GB_EBUSY;
    if (o->next_lease == UINT64_MAX)
        return -GB_EOVERFLOW;
    uint32_t slot;
    int status = 0;
    if (o->heap_count && o->deadlines[0] <= now) {
        slot = o->heap[0];
        status = -GB_ETIMEDOUT;
        o_heap_remove(o, slot);
        o_member_remove(o, slot, false);
    } else if (o->local_head != O_NONE && (o->local_turn || o->ready_head == O_NONE)) {
        slot = o->local_head;
        status = o->waiters[slot].local_status;
        o_local_remove(o, slot);
        o->local_turn = false;
    } else if (o->ready_head != O_NONE) {
        uint32_t group = o->ready_head;
        struct gb_owner_group *g = &o->groups[group];
        slot = g->head;
        status = g->answer.status ? g->answer.status : o_group_current(o, g) ? 0 : -GB_ESTALE;
        o_heap_remove(o, slot);
        o_member_remove(o, slot, false);
        if (g->head != O_NONE) {
            o_queue_remove(o, group, true);
            o_queue_add(o, group, true);
        }
        o->local_turn = true;
    } else
        return 0;
    struct gb_owner_waiter *w = &o->waiters[slot];
    struct gb_owner_group *g = &o->groups[w->group];
    if (status && g->head == O_NONE && g->phase == O_READY) {
        if (g->sequence)
            o_issued_remove(o, w->group);
        o_free(o, g->answer.bytes, g->answer.length);
        g->phase = O_STOPPED;
    }
    w->phase = W_LOAN;
    o->loan = slot;
    o->loan_status = status;
    o->loan_lease = ++o->next_lease;
    *out = (struct gb_owner_result){.consumer = {w->consumer, w->domain},
                                    .name = o_name(o, g->name),
                                    .lease = o->loan_lease,
                                    .status = status};
    if (!status) {
        struct gb_bytes answer = {g->answer.bytes, g->answer.length};
        if (g->answer.error)
            out->error = answer;
        else
            out->owner = answer;
    }
    return 1;
}
bool gb_bus_owners_current(const struct gb_bus_owners *o, uint64_t lease, struct gb_bytes name,
                           struct gb_bytes owner)
{
    if (!o || o->loan == O_NONE || lease != o->loan_lease || o->loan_status)
        return false;
    const struct gb_owner_waiter *w = &o->waiters[o->loan];
    const struct gb_owner_group *g = &o->groups[w->group];
    if (w->phase != W_LOAN || g->phase != O_READY || !o_group_current(o, g))
        return false;
    struct gb_bytes expected = g->answer.error
                                   ? (struct gb_bytes){}
                                   : (struct gb_bytes){g->answer.bytes, g->answer.length};
    return o_equal(name, o_name(o, g->name)) && o_equal(owner, expected);
}
int gb_bus_owners_consume(struct gb_bus_owners *o, uint64_t lease, bool defer)
{
    if (!o || !lease)
        return -GB_EINVAL;
    if (o->loan == O_NONE || lease != o->loan_lease)
        return 0;
    uint32_t slot = o->loan;
    struct gb_owner_waiter *w = &o->waiters[slot];
    if (defer && w->phase == W_LOAN) {
        if (o->loan_status) {
            w->phase = W_LOCAL;
            w->local_status = o->loan_status;
            o_local_add(o, slot);
        } else {
            w->phase = W_WAITING;
            o_member_add(o, slot);
            (void)o_heap_up(o, o->heap_count++, slot, w->deadline);
        }
    } else {
        if (w->phase == W_LOAN)
            o_index_remove(o->consumer_index, o->waiter_capacity, w->hash, slot);
        o_waiter_free(o, slot, false);
    }
    o->loan = O_NONE;
    o->loan_lease = 0;
    o->loan_status = 0;
    return 1;
}
uint64_t gb_bus_owners_deadline(const struct gb_bus_owners *o)
{
    return o && o->heap_count ? o->deadlines[0] : UINT64_MAX;
}
int gb_bus_owners_collect(struct gb_bus_owners *o, uint32_t work)
{
    if (!o || !work)
        return -GB_EINVAL;
    if (o->loan != O_NONE)
        return -GB_EBUSY;
    uint64_t first = o->issued_head == O_NONE ? UINT64_MAX : o->groups[o->issued_head].sequence;
    if (o->invalid_before > first)
        first = o->invalid_before;
    while (work && o->death_head != O_NONE && o->deaths[o->death_head].sequence <= first) {
        uint32_t slot = o->death_head;
        struct gb_owner_death *d = &o->deaths[slot];
        o->death_head = d->next;
        if (o->death_head == O_NONE)
            o->death_tail = O_NONE;
        o_index_remove(o->death_index, o->death_capacity, d->hash, slot);
        o_free(o, d->bytes, d->length);
        *d = (struct gb_owner_death){.next = o->death_free};
        o->death_free = slot;
        --o->death_count;
        --work;
    }
    return o->death_head != O_NONE && o->deaths[o->death_head].sequence <= first;
}
int gb_bus_owners_begin(struct gb_bus_owners *o, uint64_t generation)
{
    if (!o || !o->budget || !generation || generation <= o->generation)
        return -GB_EINVAL;
    if (o->loan != O_NONE)
        return -GB_EBUSY;
    uint64_t query = o->next_query, lease = o->next_lease;
    size_t budget = o->budget, peak = o->peak;
    void (*cancel)(void *, uint64_t, uint32_t) = o->cancel_query;
    void *context = o->context;
    gb_bus_owners_release(o);
    int r = gb_bus_owners_init(o, budget, cancel, context);
    if (!r) {
        o->generation = generation;
        o->active = true;
        o->sequence = 1;
        o->next_query = query;
        o->next_lease = lease;
        o->peak = peak;
    }
    return r;
}
int gb_bus_owners_reset(struct gb_bus_owners *o)
{
    if (!o || !o->budget)
        return -GB_EINVAL;
    if (o->loan != O_NONE)
        return -GB_EBUSY;
    uint64_t generation = o->generation, query = o->next_query, lease = o->next_lease;
    size_t budget = o->budget, peak = o->peak;
    void (*cancel)(void *, uint64_t, uint32_t) = o->cancel_query;
    void *context = o->context;
    gb_bus_owners_release(o);
    int r = gb_bus_owners_init(o, budget, cancel, context);
    if (!r) {
        o->generation = generation;
        o->next_query = query;
        o->next_lease = lease;
        o->peak = peak;
    }
    return r;
}
void gb_bus_owners_release(struct gb_bus_owners *o)
{
    if (!o)
        return;
    for (uint32_t i = 0; i < o->group_capacity; ++i) {
        struct gb_owner_group *g = &o->groups[i];
        if (g->phase == O_ATTACHED || g->phase == O_OFFERED) {
            if (o->cancel_query)
                o->cancel_query(o->context, o->generation, g->serial);
        } else if (g->phase == O_READY)
            o_free(o, g->answer.bytes, g->answer.length);
    }
    for (uint32_t i = 0; i < o->name_capacity; ++i)
        if (o->names[i].length)
            o_free(o, o->names[i].bytes, o->names[i].length);
    for (uint32_t i = 0; i < o->death_capacity; ++i)
        if (o->deaths[i].length)
            o_free(o, o->deaths[i].bytes, o->deaths[i].length);
    free(o->names);
    free(o->groups);
    free(o->waiters);
    free(o->deaths);
    *o = (struct gb_bus_owners){};
}
