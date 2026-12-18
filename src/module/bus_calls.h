#ifndef GAYBAR_MODULE_BUS_CALLS_H
#define GAYBAR_MODULE_BUS_CALLS_H
#include <stddef.h>
#include <stdint.h>

struct gb_bus_call {
    uint64_t tag, deadline;
    uint32_t serial;
    bool offered;
};
struct gb_bus_call_entry;
struct gb_bus_call_index;
/* One invocation thread owns this registry. Public observations are generation,
 * count and allocation/peak. Other fields are private. No entry pointer escapes. */
struct gb_bus_calls {
    struct gb_bus_call_entry *entries;
    uint32_t *heap;
    struct gb_bus_call_index *index;
    size_t budget, allocation, peak;
    uint64_t generation;
    uint32_t capacity, count, free_head, head, tail, next_serial;
};
/* Budget includes this object, capacity and old+new storage during growth. */
int gb_bus_calls_init(struct gb_bus_calls *calls, size_t allocation_bytes);
/* A new connection requires a strictly newer nonzero generation and no pending
 * calls. Drain old calls first, preserving each tag and offered outcome. */
int gb_bus_calls_begin(struct gb_bus_calls *calls, uint64_t generation);
/* Reserves a serial for a signal/reply/NO_REPLY_EXPECTED message without adding
 * an RPC waiter. The caller must discard queued bytes on connection retirement. */
int gb_bus_calls_serial(struct gb_bus_calls *calls, uint32_t *serial);
/* Enqueues metadata only. Caller owns arguments and revalidates the exact
 * service/item/menu owner immediately before the first transport offer.
 * Serial numbers are never reused within a connection, even after cancellation.
 * Exhaustion requires a new connection, not wraparound. Allocation errors leave
 * the queue, serial counter and out parameter unchanged. */
int gb_bus_calls_add(struct gb_bus_calls *calls, uint64_t tag, uint64_t deadline, uint32_t *serial);
/* 1 returns the oldest unoffered call; 0 means no such call. */
int gb_bus_calls_front(const struct gb_bus_calls *calls, struct gb_bus_call *out);
/* Call only after transport_offer succeeds, in the same invocation. Requires
 * the exact queue head. This transition cannot allocate or fail for that head. */
int gb_bus_calls_offered(struct gb_bus_calls *calls, uint64_t generation, uint32_t serial);
/* Reply lookup does not retire the call: validate sender and the entire reply
 * envelope before remove. 0 means absent/stale; 1 returns the pending call. */
int gb_bus_calls_find(const struct gb_bus_calls *calls, uint64_t generation, uint32_t serial,
                      struct gb_bus_call *out);
/* Removes once for reply/cancel/timeout/connection failure. An offered operation
 * may have executed remotely; cancellation never implies remote rollback. */
int gb_bus_calls_remove(struct gb_bus_calls *calls, uint64_t generation, uint32_t serial,
                        struct gb_bus_call *out);
/* Earliest deadline, then serial. Use upper=UINT64_MAX to drain on disconnect;
 * use now to expire. Each successful take retires exactly one call, so the caller
 * can bound completion work per turn. */
int gb_bus_calls_take(struct gb_bus_calls *calls, uint64_t upper, struct gb_bus_call *out);
/* Observes the earliest due call without retiring it; its owner then performs
 * the matching cancellation/retirement path. */
int gb_bus_calls_due(const struct gb_bus_calls *calls, uint64_t now, struct gb_bus_call *out);
uint64_t gb_bus_calls_deadline(const struct gb_bus_calls *calls);
void gb_bus_calls_release(struct gb_bus_calls *calls);
#endif
