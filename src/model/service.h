#ifndef GAYBAR_MODEL_SERVICE_H
#define GAYBAR_MODEL_SERVICE_H

#include "model.h"
#include "worker/supervisor.h"

struct gb_model_service;
struct gb_model_service_group;
struct gb_model_service_result {
    uint64_t sequence;
    int status;
    /* Offset in the named payload: name_length u32, name bytes, GBM2 image.
     * For submit_image the implicit name is empty (image starts at offset 4).
     * Zero denotes a job/resource failure, 4 an invalid nonempty name. */
    uint32_t error_offset;
    struct gb_model *model; /* Owned on success, null on failure. */
};
struct gb_model_service_status {
    uint64_t epoch, artifact_bytes;
    uint32_t max_input_bytes;
    int fatal;
    bool ready, busy, result_pending, closing, closed;
};

/* Owns its dedicated trusted worker. A failed start with *out != null retains
 * partial startup ownership: progress to CLOSED, then destroy. Epochs share the
 * reactor's non-reused native owner namespace. Only the installed preparation
 * executable may be used in production: arbitrary native code is not a plugin. */
[[nodiscard]] int gb_model_service_start(struct gb_model_service **out, struct gb_reactor *reactor,
                                         uint64_t epoch, const char *executable,
                                         const struct gb_preparer_limits *limits,
                                         uint64_t deadline_ns);
/* The caller lends immutable input until next returns the matching result,
 * including on stop, timeout or failure. One outstanding/unclaimed result.
 * Full model and name validation runs in the native service. This submits the
 * existing provider MODEL payload without copying it through the controller. */
[[nodiscard]] int gb_model_service_submit(struct gb_model_service *service,
                                          struct gb_bytes named_payload, size_t allocation_limit,
                                          uint64_t deadline_ns, uint64_t *sequence);
[[nodiscard]] int gb_model_service_submit_image(struct gb_model_service *service,
                                                struct gb_bytes image, size_t allocation_limit,
                                                uint64_t deadline_ns, uint64_t *sequence);
/* The source fd contains an assembled, sealed model. The name alone uses the
 * inline request channel. The worker duplicates the fd on admission. */
int gb_model_service_submit_file(struct gb_model_service *service, struct gb_bytes name, int fd,
                                 uint32_t offset, uint32_t size, size_t limit, uint64_t deadline,
                                 uint64_t *sequence);
[[nodiscard]] int gb_model_service_progress(struct gb_model_service *service);
/* 1 transfers result/model and ends the input lease, 0 means no result.
 * A completed result remains consumable after the worker exits or is stopped. */
[[nodiscard]] int gb_model_service_next(struct gb_model_service *service,
                                        struct gb_model_service_result *result);
[[nodiscard]] int gb_model_service_status(const struct gb_model_service *service,
                                          struct gb_model_service_status *status);
/* Cancels an in-flight preparation, otherwise sends orderly STOP. Both paths
 * require progress to closed. Completed results survive stop. */
[[nodiscard]] int gb_model_service_stop(struct gb_model_service *service, uint64_t deadline_ns);
/* Force retirement after owner revocation. Input/results retain the same lease
 * contract as stop; callers must still progress and consume the final result. */
[[nodiscard]] int gb_model_service_abort(struct gb_model_service *service, int reason);
/* Requires closed and no unclaimed result. */
[[nodiscard]] int gb_model_service_destroy(struct gb_model_service **service);
int gb_model_service_observe(struct gb_model_service *service, void (*notify)(void *),
                             void *context);
[[nodiscard]] int gb_model_service_group_create(struct gb_model_service_group **out,
                                                struct gb_reactor *reactor, uint64_t epoch,
                                                const char *executable,
                                                const struct gb_preparer_limits *limits,
                                                uint64_t deadline_ns);
[[nodiscard]] int gb_model_service_group_progress(struct gb_model_service_group *group);
[[nodiscard]] int gb_model_service_group_status(const struct gb_model_service_group *group,
                                                uint32_t *members, bool *ready, bool *closed,
                                                int *error);
[[nodiscard]] int gb_model_service_group_stop(struct gb_model_service_group *group,
                                              uint64_t deadline_ns);
[[nodiscard]] int gb_model_service_group_abort(struct gb_model_service_group *group, int reason);
[[nodiscard]] int gb_model_service_group_destroy(struct gb_model_service_group **group);
[[nodiscard]] int gb_model_service_start_grouped(struct gb_model_service **out,
                                                 struct gb_model_service_group *group,
                                                 uint64_t epoch,
                                                 const struct gb_preparer_limits *limits,
                                                 uint64_t deadline_ns);

#endif
