#include "tray_items.h"
#include "protocol/error.h"
#include "tray_picture.h"
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>
static constexpr uint32_t I_NONE = UINT32_MAX;
static uint64_t i_text_bytes(const struct gb_tray_state *state, uint16_t fields)
{
    uint64_t total = 0;
    fields &= state->usable;
    for (unsigned f = 0; f < GB_TRAY_PROPERTY_COUNT; ++f) {
        if (!(fields & (1U << f)))
            continue;
        struct gb_tray_saved_property value;
        if (gb_tray_state_get(state, (enum gb_tray_property)f, &value) == 1)
            for (unsigned t = 0; t < 3; ++t)
                total += value.text[t].length;
    }
    return total;
}
struct gb_tray_items_index {
    uint32_t hash, slot;
};
static uint32_t i_hash(uint64_t id)
{
    id = (id ^ (id >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    id = (id ^ (id >> 27)) * UINT64_C(0x94d049bb133111eb);
    return (uint32_t)(id ^ (id >> 31) ^ (id >> 32));
}
static size_t i_metadata(uint32_t cap)
{
    return (size_t)cap * (sizeof(struct gb_tray_item) + 2 * sizeof(struct gb_tray_items_index) +
                          sizeof(uint64_t) + sizeof(uint32_t));
}
static uint32_t i_locate(const struct gb_tray_items *s, uint64_t id, uint32_t hash)
{
    if (!s->count)
        return I_NONE;
    uint32_t mask = s->capacity * 2 - 1, at = hash & mask;
    while (s->index[at].slot != I_NONE) {
        uint32_t slot = s->index[at].slot;
        if (s->index[at].hash == hash && s->items[slot].id == id)
            return slot;
        at = (at + 1) & mask;
    }
    return I_NONE;
}
static void i_index_insert(struct gb_tray_items *s, uint32_t slot)
{
    uint32_t hash = i_hash(s->items[slot].id), mask = s->capacity * 2 - 1, at = hash & mask;
    while (s->index[at].slot != I_NONE)
        at = (at + 1) & mask;
    s->index[at] = (struct gb_tray_items_index){hash, slot};
}
static void i_index_remove(struct gb_tray_items *s, uint32_t slot)
{
    uint32_t mask = s->capacity * 2 - 1, hole = i_hash(s->items[slot].id) & mask;
    while (s->index[hole].slot != slot)
        hole = (hole + 1) & mask;
    for (uint32_t at = (hole + 1) & mask; s->index[at].slot != I_NONE; at = (at + 1) & mask) {
        uint32_t start = s->index[at].hash & mask;
        if (((hole - start) & mask) < ((at - start) & mask)) {
            s->index[hole] = s->index[at];
            hole = at;
        }
    }
    s->index[hole].slot = I_NONE;
}
static int i_grow(struct gb_tray_items *s)
{
    if (s->capacity >= UINT32_MAX / 4)
        return -GB_EOVERFLOW;
    uint32_t cap = s->capacity ? s->capacity * 2 : 1;
    size_t bytes;
    if (ckd_mul(&bytes, cap, i_metadata(1)))
        return -GB_EOVERFLOW;
    if (bytes > s->budget - s->allocation)
        return -GB_ENOSPC;
    struct gb_tray_item *items = malloc(bytes);
    if (!items)
        return -GB_ENOMEM;
    if (s->capacity)
        memcpy(items, s->items, s->capacity * sizeof(*items));
    struct gb_tray_items_index *index = (void *)(items + cap);
    uint64_t *deadlines = (void *)(index + cap * 2);
    uint32_t *heap = (void *)(deadlines + cap);
    memset(index, 255, cap * 2 * sizeof(*index));
    if (s->heap_count) {
        memcpy(deadlines, s->deadlines, s->heap_count * sizeof(*deadlines));
        memcpy(heap, s->heap, s->heap_count * sizeof(*heap));
    }
    for (uint32_t i = s->capacity; i < cap; ++i)
        items[i] = (struct gb_tray_item){.waiting = {I_NONE, i + 1 == cap ? s->free_head : i + 1}};
    if (s->allocation + bytes > s->peak)
        s->peak = s->allocation + bytes;
    free(s->items);
    s->allocation = s->allocation - i_metadata(s->capacity) + bytes;
    s->items = items;
    s->index = index;
    s->deadlines = deadlines;
    s->heap = heap;
    s->free_head = s->capacity;
    s->capacity = cap;
    for (uint32_t i = 0; i < cap; ++i)
        if (items[i].id)
            i_index_insert(s, i);
    return 0;
}
static void i_heap_set(struct gb_tray_items *s, uint32_t at, uint32_t slot, uint64_t deadline)
{
    s->heap[at] = slot;
    s->deadlines[at] = deadline;
    s->items[slot].waiting.heap = at;
}
static void i_heap_up(struct gb_tray_items *s, uint32_t at, uint32_t slot, uint64_t deadline)
{
    while (at) {
        uint32_t parent = (at - 1) / 4;
        if (s->deadlines[parent] <= deadline)
            break;
        i_heap_set(s, at, s->heap[parent], s->deadlines[parent]);
        at = parent;
    }
    i_heap_set(s, at, slot, deadline);
}
static void i_heap_remove(struct gb_tray_items *s, uint32_t slot)
{
    uint32_t at = s->items[slot].waiting.heap;
    if (at == I_NONE)
        return;
    uint32_t count = --s->heap_count;
    s->items[slot].waiting.heap = I_NONE;
    if (at == count)
        return;
    uint32_t moved = s->heap[count];
    uint64_t deadline = s->deadlines[count];
    if (at && deadline < s->deadlines[(at - 1) / 4]) {
        i_heap_up(s, at, moved, deadline);
        return;
    }
    while ((uint64_t)at * 4 + 1 < count) {
        uint32_t first = at * 4 + 1, child = first;
        for (uint32_t i = 1; i < 4 && i < count - first; ++i)
            if (s->deadlines[first + i] < s->deadlines[child])
                child = first + i;
        if (deadline <= s->deadlines[child])
            break;
        i_heap_set(s, at, s->heap[child], s->deadlines[child]);
        at = child;
    }
    i_heap_set(s, at, moved, deadline);
}
static void i_schedule(struct gb_tray_items *s, uint32_t slot)
{
    struct gb_tray_item *i = &s->items[slot];
    if (i->state.pending)
        return;
    i_heap_remove(s, slot);
    if (i->state.dirty)
        i_heap_up(s, s->heap_count++, slot, i->retry);
}
static int i_state_apply(struct gb_tray_items *s, uint32_t slot, const struct gb_bus_packet *p,
                         const struct gb_tray_properties *v, uint32_t serial)
{
    struct gb_tray_item *i = gb_tray_items_at(s, slot);
    if (!i || !p || !v)
        return -GB_EINVAL;
    size_t old = i->state.allocation, old_peak = i->state.peak;
    uint16_t fields = serial ? i->state.accepting : v->present | v->invalidated;
    uint8_t touched = 0, changed = 0;
    if (s->images) {
        for (unsigned k = 0; k < GB_TRAY_ICON_FAMILIES; ++k) {
            uint16_t watch = gb_tray_icon_watch_mask(k);
            if (!(fields & watch))
                continue;
            struct gb_tray_icon_spec prev = gb_tray_icon_spec_get(&i->state, k);
            struct gb_tray_icon_spec next = gb_tray_icon_spec_preview(&i->state, fields, p, v, k);
            if (!gb_tray_icon_bytes_same(prev.name, next.name) ||
                !gb_tray_icon_bytes_same(prev.theme_path, next.theme_path))
                i->query_missed &= (uint8_t)~(1u << k);
            if ((fields & (1u << gb_tray_picture_field(k))) ||
                (fields & (1u << gb_tray_icon_name_field(k))) ||
                (fields & (1u << GB_TRAY_ICON_THEME_PATH)))
                touched |= (uint8_t)(1u << k);
            if (!gb_tray_icon_spec_equal(prev, next)) {
                touched |= (uint8_t)(1u << k);
                changed |= (uint8_t)(1u << k);
            }
        }
    }
    uint64_t previous_text = i_text_bytes(&i->state, fields);
    size_t allowed = old + (s->budget - s->allocation);
    i->state.budget = allowed < s->item_budget ? allowed : s->item_budget;
    i->state.peak = old;
    int r = serial ? gb_tray_state_fetch_finish(&i->state, serial, p, v)
                   : gb_tray_state_change(&i->state, p, v);
    size_t peak = s->allocation - old + i->state.peak;
    if (peak > s->peak)
        s->peak = peak;
    if (old_peak > i->state.peak)
        i->state.peak = old_peak;
    s->allocation = s->allocation - old + i->state.allocation;
    s->text_bytes = s->text_bytes - previous_text + i_text_bytes(&i->state, fields);
    if (touched && (serial ? r == 1 : !r))
        s->images(s->context, slot, touched, changed, false);
    return r;
}
static void i_query_drop(struct gb_tray_items *s, uint32_t slot, uint32_t serial)
{
    struct gb_tray_item *i = &s->items[slot];
    if (s->cancel)
        s->cancel(s->context, i->generation, serial);
    s->allocation -= i->message.capacity;
    gb_bus_message_release(&i->message);
    i->waiting.heap = I_NONE;
}
int gb_tray_items_init(struct gb_tray_items *s, size_t budget, size_t item_budget,
                       void (*cancel)(void *, uint64_t, uint32_t), void *context)
{
    if (!s || budget < sizeof(*s) || item_budget < sizeof(struct gb_tray_state))
        return -GB_EINVAL;
    *s = (struct gb_tray_items){.budget = budget,
                                .item_budget = item_budget,
                                .allocation = sizeof(*s),
                                .peak = sizeof(*s),
                                .free_head = I_NONE,
                                .cancel = cancel,
                                .context = context};
    return 0;
}
int gb_tray_items_find(const struct gb_tray_items *s, uint64_t id, uint32_t *slot)
{
    if (!s || !slot || !id)
        return -GB_EINVAL;
    uint32_t at = i_locate(s, id, i_hash(id));
    if (at == I_NONE)
        return 0;
    *slot = at;
    return 1;
}
struct gb_tray_item *gb_tray_items_at(struct gb_tray_items *s, uint32_t slot)
{
    return s && slot < s->capacity && s->items[slot].id ? &s->items[slot] : nullptr;
}
int gb_tray_items_add(struct gb_tray_items *s, uint64_t id, uint64_t generation, uint32_t *slot)
{
    if (!s || !id || !generation || !slot)
        return -GB_EINVAL;
    int found = gb_tray_items_find(s, id, slot);
    if (found)
        return found < 0 ? found : s->items[*slot].generation == generation ? 0 : -GB_ESTALE;
    int r = s->free_head == I_NONE ? i_grow(s) : 0;
    if (r)
        return r;
    uint32_t at = s->free_head;
    s->free_head = s->items[at].waiting.next;
    s->items[at] =
        (struct gb_tray_item){.id = id, .generation = generation, .waiting = {I_NONE, 0}};
    r = gb_tray_state_init(&s->items[at].state, s->item_budget);
    if (r)
        return r; /* Constructor validation above establishes this cannot fail. */
    ++s->count;
    i_index_insert(s, at);
    i_schedule(s, at);
    *slot = at;
    return 1;
}
int gb_tray_items_remove(struct gb_tray_items *s, uint64_t id)
{
    uint32_t slot;
    int r = gb_tray_items_find(s, id, &slot);
    if (r != 1)
        return r;
    struct gb_tray_item *i = &s->items[slot];
    s->text_bytes -= i_text_bytes(&i->state, UINT16_MAX);
    if (s->images)
        s->images(s->context, slot, 15, 15, true);
    if (i->state.pending)
        i_query_drop(s, slot, (uint32_t)i->state.pending);
    else
        i_heap_remove(s, slot);
    s->allocation -= i->state.allocation - sizeof(i->state);
    gb_tray_state_release(&i->state);
    i_index_remove(s, slot);
    *i = (struct gb_tray_item){.waiting = {I_NONE, s->free_head}};
    s->free_head = slot;
    --s->count;
    return 1;
}
int gb_tray_items_due(const struct gb_tray_items *s, uint64_t now, uint32_t *slot)
{
    if (!s || !slot)
        return -GB_EINVAL;
    if (!s->heap_count || s->deadlines[0] > now)
        return 0;
    *slot = s->heap[0];
    return 1;
}
uint64_t gb_tray_items_deadline(const struct gb_tray_items *s)
{
    return s && s->heap_count ? s->deadlines[0] : UINT64_MAX;
}
int gb_tray_items_begin(struct gb_tray_items *s, uint32_t slot, uint32_t serial, uint64_t deadline)
{
    struct gb_tray_item *i = gb_tray_items_at(s, slot);
    if (!i || !serial || !deadline)
        return -GB_EINVAL;
    int r = gb_tray_state_fetch_begin(&i->state, serial);
    if (r != 1)
        return r;
    i_heap_remove(s, slot);
    i->message = (struct gb_bus_message){};
    i->deadline = deadline;
    return 1;
}
int gb_tray_items_message(struct gb_tray_items *s, uint32_t slot, struct gb_bus_message *message)
{
    struct gb_tray_item *i = gb_tray_items_at(s, slot);
    if (!i || !i->state.pending || !message || i->message.data || i->message.capacity)
        return -GB_EINVAL;
    if (message->capacity > s->budget - s->allocation)
        return -GB_ENOSPC;
    s->allocation += message->capacity;
    if (s->allocation > s->peak)
        s->peak = s->allocation;
    i->message = *message;
    *message = (struct gb_bus_message){};
    return 0;
}
void gb_tray_items_sent(struct gb_tray_items *s, uint32_t slot)
{
    struct gb_tray_item *i = gb_tray_items_at(s, slot);
    if (i && i->state.pending) {
        s->allocation -= i->message.capacity;
        gb_bus_message_release(&i->message);
    }
}
int gb_tray_items_finish(struct gb_tray_items *s, uint32_t slot, uint32_t serial,
                         const struct gb_bus_packet *p, const struct gb_tray_properties *v)
{
    struct gb_tray_item *i = gb_tray_items_at(s, slot);
    if (!i || !serial || !p || !v)
        return -GB_EINVAL;
    if (i->generation != p->generation || i->state.pending != serial)
        return 0;
    int r = i_state_apply(s, slot, p, v, serial);
    if (r == 1) {
        i_query_drop(s, slot, serial);
        if (!i->state.dirty) {
            i->error = 0;
            i->retry = 0;
        }
        i_schedule(s, slot);
    }
    return r;
}
int gb_tray_items_fail(struct gb_tray_items *s, uint32_t slot, uint32_t serial, int error,
                       uint64_t retry)
{
    struct gb_tray_item *i = gb_tray_items_at(s, slot);
    if (!i || !serial || error >= 0)
        return -GB_EINVAL;
    if (i->state.pending != serial)
        return 0;
    int r = gb_tray_state_fetch_fail(&i->state, serial);
    if (r == 1) {
        i_query_drop(s, slot, serial);
        i->error = error;
        i->retry = retry;
        i_schedule(s, slot);
    }
    return r;
}
int gb_tray_items_change(struct gb_tray_items *s, uint32_t slot, const struct gb_bus_packet *p,
                         const struct gb_tray_properties *v)
{
    struct gb_tray_item *i = gb_tray_items_at(s, slot);
    if (!i || !p || !v)
        return -GB_EINVAL;
    if (i->generation != p->generation)
        return 0;
    int r = i_state_apply(s, slot, p, v, 0);
    if (!r) {
        i->retry = 0;
        if (!i->state.dirty && !i->state.pending)
            i->error = 0;
        i_schedule(s, slot);
    }
    return r;
}
int gb_tray_items_invalidate(struct gb_tray_items *s, uint32_t slot, uint16_t fields)
{
    struct gb_tray_item *i = gb_tray_items_at(s, slot);
    if (!i)
        return -GB_EINVAL;
    struct gb_tray_icon_spec before[GB_TRAY_ICON_FAMILIES] = {};
    if (s->images) {
        for (unsigned k = 0; k < GB_TRAY_ICON_FAMILIES; ++k) {
            before[k] = gb_tray_icon_spec_get(&i->state, k);
            if (fields & ((1u << gb_tray_icon_name_field(k)) | (1u << GB_TRAY_ICON_THEME_PATH)))
                i->query_missed &= (uint8_t)~(1u << k);
        }
    }
    uint64_t previous_text = i_text_bytes(&i->state, fields);
    int r = gb_tray_state_invalidate(&i->state, fields);
    if (!r) {
        if (s->images) {
            uint8_t mask = 0;
            for (unsigned k = 0; k < GB_TRAY_ICON_FAMILIES; ++k) {
                if (!(fields & gb_tray_icon_watch_mask(k)))
                    continue;
                struct gb_tray_icon_spec after = gb_tray_icon_spec_get(&i->state, k);
                if (!gb_tray_icon_spec_equal(before[k], after))
                    mask |= (uint8_t)(1u << k);
            }
            if (mask)
                s->images(s->context, slot, mask, mask, false);
        }
        s->text_bytes -= previous_text;
        i->retry = 0;
        i_schedule(s, slot);
    }
    return r;
}
void gb_tray_items_clear(struct gb_tray_items *s)
{
    if (!s)
        return;
    for (uint32_t i = 0; i < s->capacity; ++i)
        if (s->items[i].id)
            (void)gb_tray_items_remove(s, s->items[i].id);
    free(s->items);
    s->items = nullptr;
    s->index = nullptr;
    s->heap = nullptr;
    s->deadlines = nullptr;
    s->allocation = sizeof(*s);
    s->capacity = 0;
    s->free_head = I_NONE;
}
int gb_tray_items_delay(struct gb_tray_items *s, uint32_t slot, int error, uint64_t retry)
{
    struct gb_tray_item *i = gb_tray_items_at(s, slot);
    if (!i || error >= 0)
        return -GB_EINVAL;
    i->error = error;
    i->retry = retry;
    i_schedule(s, slot);
    return 0;
}
void gb_tray_items_release(struct gb_tray_items *s)
{
    if (s) {
        gb_tray_items_clear(s);
        *s = (struct gb_tray_items){};
    }
}
