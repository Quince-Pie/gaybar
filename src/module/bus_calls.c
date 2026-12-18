#include "bus_calls.h"
#include "protocol/error.h"
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>

static constexpr uint32_t NONE = UINT32_MAX;
static constexpr uint32_t OFFERED = UINT32_MAX - 1;
struct gb_bus_call_entry {
    uint64_t tag, deadline;
    uint32_t serial, position, previous, next;
};
struct gb_bus_call_index {
    uint32_t serial, slot;
};
static_assert(sizeof(struct gb_bus_call_entry) == 32);
static_assert(sizeof(struct gb_bus_call_index) == 8);

static uint32_t home(uint32_t serial, uint32_t mask)
{
    /* Cancelled calls can leave widely spaced survivors. Mix high bits into
     * low bits before the power-of-two mask, including those serial patterns. */
    serial ^= serial >> 16;
    serial *= UINT32_C(0x7feb352d);
    serial ^= serial >> 15;
    serial *= UINT32_C(0x846ca68b);
    serial ^= serial >> 16;
    return serial & mask;
}
static uint32_t locate(const struct gb_bus_calls *c, uint32_t serial)
{
    if (!serial || !c->count)
        return NONE;
    uint32_t mask = c->capacity * 2 - 1, at = home(serial, mask);
    while (c->index[at].serial) {
        if (c->index[at].serial == serial)
            return at;
        at = (at + 1) & mask;
    }
    return NONE;
}
static void index_insert(struct gb_bus_call_index *index, uint32_t capacity, uint32_t serial,
                         uint32_t slot)
{
    uint32_t mask = capacity * 2 - 1, at = home(serial, mask);
    while (index[at].serial)
        at = (at + 1) & mask;
    index[at] = (struct gb_bus_call_index){serial, slot};
}
static void index_remove(struct gb_bus_calls *c, uint32_t hole)
{
    uint32_t mask = c->capacity * 2 - 1;
    for (uint32_t at = (hole + 1) & mask; c->index[at].serial; at = (at + 1) & mask) {
        uint32_t start = home(c->index[at].serial, mask);
        if (((hole - start) & mask) < ((at - start) & mask)) {
            c->index[hole] = c->index[at];
            hole = at;
        }
    }
    c->index[hole] = (struct gb_bus_call_index){};
}
static bool before(const struct gb_bus_calls *c, uint32_t a, uint32_t b)
{
    const struct gb_bus_call_entry *x = &c->entries[a], *y = &c->entries[b];
    return x->deadline < y->deadline || (x->deadline == y->deadline && x->serial < y->serial);
}
static void place(struct gb_bus_calls *c, uint32_t position, uint32_t slot)
{
    c->heap[position] = slot;
    c->entries[slot].position = position;
}
static void up(struct gb_bus_calls *c, uint32_t position, uint32_t slot)
{
    while (position) {
        uint32_t parent = (position - 1) / 4, other = c->heap[parent];
        if (!before(c, slot, other))
            break;
        place(c, position, other);
        position = parent;
    }
    place(c, position, slot);
}
static void down(struct gb_bus_calls *c, uint32_t position, uint32_t slot)
{
    while ((uint64_t)position * 4 + 1 < c->count) {
        uint32_t first = position * 4 + 1, best = first;
        uint32_t end = c->count - first < 4 ? c->count : first + 4;
        for (uint32_t i = first + 1; i < end; ++i)
            if (before(c, c->heap[i], c->heap[best]))
                best = i;
        if (!before(c, c->heap[best], slot))
            break;
        place(c, position, c->heap[best]);
        position = best;
    }
    place(c, position, slot);
}
static int grow(struct gb_bus_calls *c)
{
    if (c->capacity >= UINT32_MAX / 4)
        return -GB_EOVERFLOW;
    uint32_t capacity = c->capacity ? c->capacity * 2 : 1;
    size_t bytes, total;
    if (ckd_mul(&bytes, capacity,
                sizeof(struct gb_bus_call_entry) + sizeof(uint32_t) +
                    2 * sizeof(struct gb_bus_call_index)) ||
        ckd_add(&total, c->allocation, bytes))
        return -GB_EOVERFLOW;
    if (total > c->budget)
        return -GB_ENOSPC;
    struct gb_bus_call_entry *entries = malloc(bytes);
    if (!entries)
        return -GB_ENOMEM;
    uint32_t *heap = (uint32_t *)(entries + capacity);
    struct gb_bus_call_index *index = (struct gb_bus_call_index *)(heap + capacity);
    if (c->count) {
        memcpy(entries, c->entries, (size_t)c->capacity * sizeof(*entries));
        memcpy(heap, c->heap, (size_t)c->count * sizeof(*heap));
    }
    memset(index, 0, (size_t)capacity * 2 * sizeof(*index));
    for (uint32_t i = 0; i < c->capacity; ++i)
        index_insert(index, capacity, entries[i].serial, i);
    for (uint32_t i = c->capacity; i < capacity; ++i)
        entries[i] = (struct gb_bus_call_entry){.next = i + 1 == capacity ? NONE : i + 1};
    free(c->entries);
    c->entries = entries;
    c->heap = heap;
    c->index = index;
    c->free_head = c->capacity;
    c->capacity = capacity;
    c->allocation = sizeof(*c) + bytes;
    if (total > c->peak)
        c->peak = total;
    return 0;
}
static struct gb_bus_call view(const struct gb_bus_call_entry *e)
{
    return (struct gb_bus_call){e->tag, e->deadline, e->serial, e->previous == OFFERED};
}
static void unqueue(struct gb_bus_calls *c, struct gb_bus_call_entry *e)
{
    if (e->previous == NONE)
        c->head = e->next;
    else
        c->entries[e->previous].next = e->next;
    if (e->next == NONE)
        c->tail = e->previous;
    else
        c->entries[e->next].previous = e->previous;
    e->previous = OFFERED;
}
int gb_bus_calls_init(struct gb_bus_calls *c, size_t bytes)
{
    if (!c || bytes < sizeof(*c))
        return -GB_EINVAL;
    *c = (struct gb_bus_calls){.budget = bytes,
                               .allocation = sizeof(*c),
                               .peak = sizeof(*c),
                               .free_head = NONE,
                               .head = NONE,
                               .tail = NONE};
    return 0;
}
int gb_bus_calls_begin(struct gb_bus_calls *c, uint64_t generation)
{
    if (!c || !c->budget || !generation || generation <= c->generation)
        return -GB_EINVAL;
    if (c->count)
        return -GB_EBUSY;
    c->generation = generation;
    c->next_serial = 1;
    return 0;
}
int gb_bus_calls_add(struct gb_bus_calls *c, uint64_t tag, uint64_t deadline, uint32_t *serial)
{
    if (!c || !c->generation || !deadline || !serial)
        return -GB_EINVAL;
    if (!c->next_serial)
        return -GB_EOVERFLOW;
    if (c->free_head == NONE) {
        int r = grow(c);
        if (r)
            return r;
    }
    uint32_t slot = c->free_head;
    struct gb_bus_call_entry *e = &c->entries[slot];
    c->free_head = e->next;
    *e = (struct gb_bus_call_entry){.tag = tag,
                                    .deadline = deadline,
                                    .serial = c->next_serial++,
                                    .previous = c->tail,
                                    .next = NONE};
    if (c->tail == NONE)
        c->head = slot;
    else
        c->entries[c->tail].next = slot;
    c->tail = slot;
    index_insert(c->index, c->capacity, e->serial, slot);
    up(c, c->count++, slot);
    *serial = e->serial;
    return 0;
}
int gb_bus_calls_serial(struct gb_bus_calls *c, uint32_t *serial)
{
    if (!c || !c->generation || !serial)
        return -GB_EINVAL;
    if (!c->next_serial)
        return -GB_EOVERFLOW;
    *serial = c->next_serial++;
    return 0;
}
int gb_bus_calls_front(const struct gb_bus_calls *c, struct gb_bus_call *out)
{
    if (!c || !out)
        return -GB_EINVAL;
    if (!c->count || c->head == NONE)
        return 0;
    *out = view(&c->entries[c->head]);
    return 1;
}
int gb_bus_calls_offered(struct gb_bus_calls *c, uint64_t generation, uint32_t serial)
{
    if (!c)
        return -GB_EINVAL;
    if (!generation || c->generation != generation || !c->count || c->head == NONE ||
        c->entries[c->head].serial != serial)
        return -GB_ESTALE;
    unqueue(c, &c->entries[c->head]);
    return 0;
}
int gb_bus_calls_find(const struct gb_bus_calls *c, uint64_t generation, uint32_t serial,
                      struct gb_bus_call *out)
{
    if (!c || !out)
        return -GB_EINVAL;
    uint32_t at = generation && generation == c->generation ? locate(c, serial) : NONE;
    if (at == NONE)
        return 0;
    *out = view(&c->entries[c->index[at].slot]);
    return 1;
}
int gb_bus_calls_remove(struct gb_bus_calls *c, uint64_t generation, uint32_t serial,
                        struct gb_bus_call *out)
{
    if (!c || !out)
        return -GB_EINVAL;
    uint32_t at = generation && generation == c->generation ? locate(c, serial) : NONE;
    if (at == NONE)
        return 0;
    uint32_t slot = c->index[at].slot;
    struct gb_bus_call_entry *e = &c->entries[slot];
    *out = view(e);
    if (!out->offered)
        unqueue(c, e);
    index_remove(c, at);
    uint32_t position = e->position, last = c->heap[--c->count];
    if (position != c->count) {
        if (position && before(c, last, c->heap[(position - 1) / 4]))
            up(c, position, last);
        else
            down(c, position, last);
    }
    e->serial = 0;
    e->next = c->free_head;
    c->free_head = slot;
    return 1;
}
int gb_bus_calls_take(struct gb_bus_calls *c, uint64_t upper, struct gb_bus_call *out)
{
    if (!c || !out)
        return -GB_EINVAL;
    if (!c->count || c->entries[c->heap[0]].deadline > upper)
        return 0;
    return gb_bus_calls_remove(c, c->generation, c->entries[c->heap[0]].serial, out);
}
uint64_t gb_bus_calls_deadline(const struct gb_bus_calls *c)
{
    return c && c->count ? c->entries[c->heap[0]].deadline : UINT64_MAX;
}
int gb_bus_calls_due(const struct gb_bus_calls *c, uint64_t now, struct gb_bus_call *out)
{
    if (!c || !out)
        return -GB_EINVAL;
    if (!c->count || c->entries[c->heap[0]].deadline > now)
        return 0;
    *out = view(&c->entries[c->heap[0]]);
    return 1;
}
void gb_bus_calls_release(struct gb_bus_calls *c)
{
    if (c) {
        free(c->entries);
        *c = (struct gb_bus_calls){};
    }
}
