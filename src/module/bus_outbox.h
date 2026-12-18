#ifndef GAYBAR_MODULE_BUS_OUTBOX_H
#define GAYBAR_MODULE_BUS_OUTBOX_H
#include "bus_calls.h"
#include "bus_message.h"

struct gb_bus_outgoing {
    struct gb_bus_message message;
    uint64_t generation, scope;
};
struct gb_bus_outbox {
    struct gb_bus_outgoing *entries;
    size_t budget, allocation, peak;
    uint32_t capacity, head, count, mark, message_limit;
    bool staging;
};
/* Budget covers retained encoded capacities, ring metadata and metadata-growth
 * overlap. Encoding's temporary storage belongs to the separate message/worker
 * limits. All records own their bytes; no input packet pointer is retained. */
int gb_bus_outbox_init(struct gb_bus_outbox *outbox, size_t retained_bytes, uint32_t message_bytes);
int gb_bus_outbox_begin(struct gb_bus_outbox *outbox);
int gb_bus_outbox_push(struct gb_bus_outbox *outbox, struct gb_bus_calls *serials,
                       const struct gb_bus_message_spec *message, const struct gb_bus_body *body,
                       uint64_t generation, uint64_t scope);
/* Commit cannot allocate. Abort restores the committed queue, but never reuses
 * consumed serials. Capacity retained from staging still counts against budget. */
int gb_bus_outbox_commit(struct gb_bus_outbox *outbox);
int gb_bus_outbox_abort(struct gb_bus_outbox *outbox);
/* A staging transaction exposes no message for transmission. Caller rechecks
 * generation/scope immediately before offer, then pops after acceptance or when
 * a message became stale. The view is invalidated by any outbox mutation. */
const struct gb_bus_outgoing *gb_bus_outbox_front(const struct gb_bus_outbox *outbox);
int gb_bus_outbox_pop(struct gb_bus_outbox *outbox);
/* Discards obsolete committed messages in one pass, preserving survivor order.
 * The predicate must not access/mutate the outbox. Views expire on return. */
int gb_bus_outbox_filter(struct gb_bus_outbox *outbox,
                         bool (*keep)(void *, const struct gb_bus_outgoing *), void *context);
void gb_bus_outbox_clear(struct gb_bus_outbox *outbox);
void gb_bus_outbox_release(struct gb_bus_outbox *outbox);
#endif
