#ifndef GAYBAR_NET_SERVICE_H
#define GAYBAR_NET_SERVICE_H
#include "address.h"
#include "worker/supervisor.h"
struct gb_resolver;
struct gb_resolver_result {
    uint64_t sequence;
    int status, gai_error;
    struct gb_bytes addresses; /* count * GB_IP_ADDRESS_BYTES, owned through storage. */
    uint32_t count;
    struct gb_worker_output storage;
};
struct gb_resolver_status {
    int fatal;
    bool ready, busy, pending, closing, closed;
};
/* Trusted installed executable, fresh native epoch. Partial startup with a
 * non-null owner must retire to CLOSED. artifact_bytes bounds helper-owned
 * staging, excluding libc/NSS/IDNA internals; input/output have separate limits. */
int gb_resolver_start(struct gb_resolver **out, struct gb_reactor *reactor, uint64_t epoch,
                      const char *executable, const struct gb_preparer_limits *limits,
                      uint64_t deadline_ns);
/* One request or unclaimed result. Borrows host until next() delivers its
 * result. Failure without a completed reply ends that input lease only after
 * worker CLOSED. */
int gb_resolver_submit(struct gb_resolver *resolver, struct gb_bytes host, uint16_t port,
                       uint64_t deadline_ns, uint64_t *sequence);
int gb_resolver_progress(struct gb_resolver *resolver);
/* Transfers the result and its allocation; caller destroys it independently of
 * the resolver. No copy and no worker/process lease remains on the addresses. */
int gb_resolver_next(struct gb_resolver *resolver, struct gb_resolver_result *result);
void gb_resolver_result_destroy(struct gb_resolver_result *result);
int gb_resolver_observe(struct gb_resolver *resolver, void (*notify)(void *), void *context);
int gb_resolver_allocation(const struct gb_resolver *resolver, size_t *bytes);
int gb_resolver_storage(uint32_t max_output, size_t *bytes);
int gb_resolver_status(const struct gb_resolver *resolver, struct gb_resolver_status *status);
/* Stop cancels an active lookup. Completed results survive shutdown. */
int gb_resolver_stop(struct gb_resolver *resolver, uint64_t deadline_ns);
/* Closed, no input lease or unclaimed result. DNS failures are ordinary results; fatal worker
 * failure requires a new service with a fresh epoch, never a hidden retry. */
int gb_resolver_destroy(struct gb_resolver **resolver);
#endif
