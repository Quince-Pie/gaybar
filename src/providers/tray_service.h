#ifndef GAYBAR_PROVIDERS_TRAY_SERVICE_H
#define GAYBAR_PROVIDERS_TRAY_SERVICE_H
#include "module/bus_outbox.h"
#include "tray_roster.h"
#include "tray_watch.h"

struct gb_tray_service_hooks {
    /* The service-name borrow remains valid through cancel(request), which
     * runs before reclamation even after successful completion. No callback
     * may reenter this service. A negative result leaves no published request. */
    int (*lookup)(void *context, uint64_t request, struct gb_bytes service, uint64_t deadline);
    void (*cancel)(void *context, uint64_t request);
    /* The shared owner resolver establishes this lease from bus observations.
     * Include both the service generation and unique-owner liveness. */
    bool (*current)(void *context, struct gb_bytes service, struct gb_bytes owner, uint64_t lease);
};
struct gb_tray_service_options {
    size_t item_bytes, host_bytes, pending_bytes, snapshot_bytes;
    uint64_t timeout_ns;
};
struct gb_tray_registration;
struct gb_tray_service {
    struct gb_tray_roster items, hosts;
    struct gb_bus_outbox *outbox;
    struct gb_bus_calls *serials;
    struct gb_tray_service_hooks hooks;
    struct gb_tray_service_options options;
    void *context;
    struct gb_tray_registration *pending;
    size_t allocation, peak;
    uint64_t next_request, generation, authority;
    uint32_t capacity, count, free_head;
    uint8_t unique[255], host[96], machine[32];
    uint32_t unique_bytes, host_bytes;
    bool active, self_host, machine_ready, changed;
};
int gb_tray_service_init(struct gb_tray_service *service, struct gb_bus_outbox *outbox,
                         struct gb_bus_calls *serials,
                         const struct gb_tray_service_options *options,
                         const struct gb_tray_service_hooks *hooks, void *context);
/* Call after controller transitions, before dispatching later messages. */
int gb_tray_service_sync(struct gb_tray_service *service, uint64_t generation,
                         const struct gb_tray_watch *watch);
/* packet/header share one validated transport loan. Handles METHOD_CALL only;
 * replies are private outbox transactions. Malformed method arguments produce
 * method errors, not a negative module return or partial registration. */
int gb_tray_service_dispatch(struct gb_tray_service *service, const struct gb_bus_packet *packet,
                             const struct gb_bus_header *header, uint64_t now);
/* A qualified owner-resolver result. Stale leases retry within the original
 * deadline; stale request IDs cannot complete a replacement request. */
int gb_tray_service_resolved(struct gb_tray_service *service, uint64_t request,
                             struct gb_bytes owner, uint64_t lease, struct gb_bytes error,
                             uint64_t now);
/* Already validated NameOwnerChanged arguments. Exact old-owner matching keeps
 * newly rebound registrations and unrelated aliases intact. */
int gb_tray_service_owner_lost(struct gb_tray_service *service, struct gb_bytes name,
                               struct gb_bytes old_owner);
int gb_tray_service_expire(struct gb_tray_service *service, uint64_t now);
uint64_t gb_tray_service_deadline(const struct gb_tray_service *service);
/* Connection retirement: cancel input leases and clear membership without
 * sending replies on a new connection. Row/request IDs remain nonreused. */
int gb_tray_service_reset(struct gb_tray_service *service);
void gb_tray_service_release(struct gb_tray_service *service);
#endif
