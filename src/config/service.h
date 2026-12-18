#ifndef GAYBAR_CONFIG_SERVICE_H
#define GAYBAR_CONFIG_SERVICE_H
#include "prepared.h"
#include "worker/supervisor.h"
struct gb_configuration_service;
struct gb_configuration_result {
    uint64_t sequence;
    struct gb_schema_error error;
    struct gb_declarations *declarations; /* Owned on success. */
};
struct gb_configuration_status {
    uint64_t epoch, artifact_bytes;
    uint32_t max_input_bytes;
    int fatal;
    bool ready, busy, result_pending, closing, closed;
};
/* Installed trusted executable only. Partial startup returns a non-null owner:
 * drive it to CLOSED before destruction even when start returns an error. */
[[nodiscard]] int gb_configuration_start(struct gb_configuration_service **out,
                                         struct gb_reactor *reactor, uint64_t epoch,
                                         const char *executable,
                                         const struct gb_preparer_limits *limits,
                                         uint64_t deadline_ns);
/* Borrows immutable source until next() transfers the corresponding result.
 * Failure/timeout ends that lease only after CLOSED. One outstanding result. */
[[nodiscard]] int gb_configuration_submit(struct gb_configuration_service *service,
                                          struct gb_bytes source, size_t allocation_budget,
                                          uint64_t deadline_ns, uint64_t *sequence);
[[nodiscard]] int gb_configuration_progress(struct gb_configuration_service *service);
/* Accept one read-only source. The worker owns its duplicate after submission.
 * The byte ceiling matches an inline source on this service. */
[[nodiscard]] int gb_configuration_submit_fd(struct gb_configuration_service *service, int source,
                                             size_t budget, uint64_t deadline_ns,
                                             uint64_t *sequence);
[[nodiscard]] int gb_configuration_next(struct gb_configuration_service *service,
                                        struct gb_configuration_result *result);
[[nodiscard]] int gb_configuration_status(const struct gb_configuration_service *service,
                                          struct gb_configuration_status *status);
[[nodiscard]] int gb_configuration_stop(struct gb_configuration_service *service,
                                        uint64_t deadline_ns);
[[nodiscard]] int gb_configuration_abort(struct gb_configuration_service *service, int reason);
/* Requires CLOSED and all results claimed. Completed declarations outlive the
 * service and source lease; retirement frees them only when consumers finish. */
[[nodiscard]] int gb_configuration_destroy(struct gb_configuration_service **service);
#endif
