#include "bus_outbox.h"
#include "protocol/error.h"
#include <stdckdint.h>
#include <stdlib.h>

static void discard(struct gb_bus_outbox *b, uint32_t slot)
{
    b->allocation -= b->entries[slot].message.capacity;
    gb_bus_message_release(&b->entries[slot].message);
}
int gb_bus_outbox_init(struct gb_bus_outbox *b, size_t budget, uint32_t maximum)
{
    if (!b || budget < sizeof(*b) || maximum < 16 || maximum > (1U << 27))
        return -GB_EINVAL;
    *b = (struct gb_bus_outbox){
        .budget = budget, .allocation = sizeof(*b), .peak = sizeof(*b), .message_limit = maximum};
    return 0;
}
int gb_bus_outbox_begin(struct gb_bus_outbox *b)
{
    if (!b || !b->budget)
        return -GB_EINVAL;
    if (b->staging)
        return -GB_EBUSY;
    b->mark = b->count;
    b->staging = true;
    return 0;
}
int gb_bus_outbox_push(struct gb_bus_outbox *b, struct gb_bus_calls *serials,
                       const struct gb_bus_message_spec *spec, const struct gb_bus_body *body,
                       uint64_t generation, uint64_t scope)
{
    if (!b || !b->staging || !serials || !spec || !body ||
        !(spec->kind == 2 || spec->kind == 3 || spec->kind == 4 ||
          (spec->kind == 1 && (spec->flags & 1))))
        return -GB_EINVAL;
    if (!generation || serials->generation != generation)
        return -GB_ESTALE;
    struct gb_bus_message_spec message = *spec;
    int r = gb_bus_calls_serial(serials, &message.serial);
    if (r)
        return r;
    struct gb_bus_message encoded = {};
    r = gb_bus_message_encode(&message, body, b->message_limit, &encoded);
    if (r)
        return r;
    size_t live;
    if (ckd_add(&live, b->allocation, encoded.capacity) || live > b->budget) {
        gb_bus_message_release(&encoded);
        return -GB_ENOSPC;
    }
    if (b->count == b->capacity) {
        uint32_t capacity = b->capacity ? b->capacity * 2 : 1;
        size_t bytes, overlap;
        if (b->capacity > UINT32_MAX / 2 || ckd_mul(&bytes, capacity, sizeof(*b->entries)) ||
            ckd_add(&overlap, live, bytes))
            r = -GB_EOVERFLOW;
        else if (overlap > b->budget)
            r = -GB_ENOSPC;
        else {
            struct gb_bus_outgoing *entries = malloc(bytes);
            if (!entries)
                r = -GB_ENOMEM;
            else {
                for (uint32_t i = 0; i < b->count; ++i)
                    entries[i] = b->entries[(b->head + i) % b->capacity];
                free(b->entries);
                live = live - (size_t)b->capacity * sizeof(*entries) + bytes;
                b->entries = entries;
                b->capacity = capacity;
                b->head = 0;
                if (overlap > b->peak)
                    b->peak = overlap;
            }
        }
        if (r) {
            gb_bus_message_release(&encoded);
            return r;
        }
    }
    b->entries[(b->head + b->count) % b->capacity] =
        (struct gb_bus_outgoing){encoded, generation, scope};
    ++b->count;
    b->allocation = live;
    if (live > b->peak)
        b->peak = live;
    return 0;
}
int gb_bus_outbox_commit(struct gb_bus_outbox *b)
{
    if (!b || !b->staging)
        return -GB_EINVAL;
    b->staging = false;
    return 0;
}
int gb_bus_outbox_abort(struct gb_bus_outbox *b)
{
    if (!b || !b->staging)
        return -GB_EINVAL;
    while (b->count > b->mark) {
        --b->count;
        discard(b, (b->head + b->count) % b->capacity);
    }
    b->staging = false;
    return 0;
}
const struct gb_bus_outgoing *gb_bus_outbox_front(const struct gb_bus_outbox *b)
{
    return b && b->count && !b->staging ? &b->entries[b->head] : nullptr;
}
int gb_bus_outbox_pop(struct gb_bus_outbox *b)
{
    if (!b || !b->count)
        return -GB_ENOENT;
    if (b->staging)
        return -GB_EBUSY;
    discard(b, b->head);
    b->head = (b->head + 1) % b->capacity;
    --b->count;
    return 0;
}
void gb_bus_outbox_clear(struct gb_bus_outbox *b)
{
    if (!b)
        return;
    b->staging = false;
    for (uint32_t i = 0; i < b->count && b->capacity; ++i)
        discard(b, (b->head + i) % b->capacity);
    b->count = b->head = b->mark = 0;
}
int gb_bus_outbox_filter(struct gb_bus_outbox *b,
                         bool (*keep)(void *, const struct gb_bus_outgoing *), void *context)
{
    if (!b || !keep)
        return -GB_EINVAL;
    if (b->staging)
        return -GB_EBUSY;
    uint32_t out = 0;
    for (uint32_t i = 0; i < b->count; ++i) {
        uint32_t slot = (b->head + i) % b->capacity;
        if (keep(context, &b->entries[slot]))
            b->entries[(b->head + out++) % b->capacity] = b->entries[slot];
        else
            discard(b, slot);
    }
    b->count = out;
    return 0;
}
void gb_bus_outbox_release(struct gb_bus_outbox *b)
{
    if (b) {
        gb_bus_outbox_clear(b);
        free(b->entries);
        *b = (struct gb_bus_outbox){};
    }
}
