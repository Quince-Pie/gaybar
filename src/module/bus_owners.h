#ifndef GAYBAR_MODULE_BUS_OWNERS_H
#define GAYBAR_MODULE_BUS_OWNERS_H
#include "protocol/value.h"
#include <stddef.h>

struct gb_owner_consumer {
    uint64_t id;
    uint32_t domain;
};
struct gb_owner_query {
    uint64_t id;
    uint32_t slot;
};
struct gb_owner_work {
    struct gb_owner_query query;
    struct gb_bytes name;
};
struct gb_owner_result {
    struct gb_owner_consumer consumer;
    struct gb_bytes name, owner, error;
    uint64_t lease;
    int status; /* 0: qualified bus outcome; negative: local error/stale result. */
};
struct gb_owner_name;
struct gb_owner_group;
struct gb_owner_waiter;
struct gb_owner_death;
struct gb_owner_index;
struct gb_bus_owners {
    struct gb_owner_name *names;
    struct gb_owner_group *groups;
    struct gb_owner_waiter *waiters;
    struct gb_owner_death *deaths;
    struct gb_owner_index *name_index, *consumer_index, *death_index;
    uint64_t *deadlines;
    uint32_t *heap;
    size_t budget, allocation, peak;
    uint64_t generation, sequence, invalid_before, next_query, next_lease;
    uint32_t name_capacity, group_capacity, waiter_capacity, death_capacity;
    uint32_t name_free, group_free, waiter_free, death_free;
    uint32_t name_count, group_count, waiter_count, death_count, heap_count;
    uint32_t needed_head, needed_tail, ready_head, ready_tail;
    uint32_t issued_head, issued_tail, death_head, death_tail;
    uint32_t local_head, local_tail, loan;
    uint64_t loan_lease;
    int loan_status;
    bool local_turn, active;
    /* Cancels a queued/offered RPC locally before its group storage retires.
     * The callback must not access this resolver. Remote execution is not undone. */
    void (*cancel_query)(void *context, uint64_t generation, uint32_t serial);
    void *context;
};
/* One invocation thread. The single budget accounts for every owned name,
 * outcome, pool/index/heap capacity and simultaneous growth allocation.
 * Concurrent requests for the same name share a query cohort. Requests after
 * completion start a new cohort; this is not a persistent owner cache. */
int gb_bus_owners_init(struct gb_bus_owners *owners, size_t allocation_bytes,
                       void (*cancel_query)(void *, uint64_t, uint32_t), void *context);
/* Retires old work and requires a strictly newer nonzero connection generation.
 * Query/loan IDs remain nonreused for the resolver lifetime. */
int gb_bus_owners_begin(struct gb_bus_owners *owners, uint64_t generation);
int gb_bus_owners_reset(struct gb_bus_owners *owners);
bool gb_bus_owners_pending(const struct gb_bus_owners *owners, struct gb_owner_consumer consumer);
/* Replaces only this exact consumer. Failure preserves its prior request.
 * Names are copied once per shared name entry; caller storage can then retire. */
int gb_bus_owners_request(struct gb_bus_owners *owners, struct gb_owner_consumer consumer,
                          struct gb_bytes name, uint64_t deadline);
int gb_bus_owners_cancel(struct gb_bus_owners *owners, struct gb_owner_consumer consumer);
/* next_query borrows the name until the next mutation. Associate the encoded
 * RPC serial before offering it, then mark offered in the same invocation as
 * transport admission. Only offered queries pin observation history. */
int gb_bus_owners_next_query(const struct gb_bus_owners *owners, struct gb_owner_work *out);
int gb_bus_owners_attach(struct gb_bus_owners *owners, struct gb_owner_query query,
                         uint32_t serial);
int gb_bus_owners_offered(struct gb_bus_owners *owners, struct gb_owner_query query,
                          uint32_t serial);
/* The caller qualified the bus sender, reply serial and body. owner/error are
 * mutually exclusive validated names; status supplies a local transport error.
 * Retired query IDs/serials cannot complete replacement work. */
int gb_bus_owners_finish(struct gb_bus_owners *owners, uint64_t generation,
                         struct gb_owner_query query, uint32_t serial, struct gb_bytes owner,
                         struct gb_bytes error, int status);
/* Already validated NameOwnerChanged. Exact-name changes invalidate outstanding
 * results; unique-name deaths also qualify replies whose owner was not known
 * when the query was issued. If history storage is unavailable, a constant-size
 * barrier invalidates all overlapping results instead; return 1 reports that
 * conservative recovery. Later queries remain usable. */
int gb_bus_owners_observe(struct gb_bus_owners *owners, struct gb_bytes name,
                          struct gb_bytes old_owner, struct gb_bytes new_owner);
/* One result loan at a time. Request/cancel/current are allowed during the loan;
 * begin/observe/finish/another next_result are not. Borrowed spans survive a
 * consumer cancellation/replacement until consume. Deadline expiry is local to
 * a waiter and cannot cancel another consumer's shared query. */
int gb_bus_owners_next_result(struct gb_bus_owners *owners, uint64_t now,
                              struct gb_owner_result *out);
bool gb_bus_owners_current(const struct gb_bus_owners *owners, uint64_t lease, struct gb_bytes name,
                           struct gb_bytes owner);
/* defer returns an unacknowledged result to the fair delivery queue. It never
 * extends the original deadline or applies an old result to a new consumer. */
int gb_bus_owners_consume(struct gb_bus_owners *owners, uint64_t lease, bool defer);
uint64_t gb_bus_owners_deadline(const struct gb_bus_owners *owners);
/* Bounded history reclamation. 1 means more immediately reclaimable work. */
int gb_bus_owners_collect(struct gb_bus_owners *owners, uint32_t work);
void gb_bus_owners_release(struct gb_bus_owners *owners);
#endif
