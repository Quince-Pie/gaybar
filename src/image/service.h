#ifndef GAYBAR_IMAGE_SERVICE_H
#define GAYBAR_IMAGE_SERVICE_H
#include "directory.h"
#include "protocol.h"
#include "worker/supervisor.h"
struct gb_pixel_service;
struct gb_pixel_service_result {
    uint64_t sequence;
    gb_pixel_handle handle;
    int status;
    struct gb_pixel_error diagnostic;
    struct gb_pixel_asset *asset;
    bool catalog_pressure;
};
struct gb_pixel_service_status {
    uint64_t epoch;
    uint32_t max_chunk_bytes;
    int fatal;
    bool ready, busy, pending, closing, closed;
};
/* Accepted kernel events enqueue parent work; callbacks must not reenter this
 * client. Registration notifies immediately. Local mutations still need the
 * caller to schedule progress. Callback context stays live until detachment. */
int gb_pixel_service_observe(struct gb_pixel_service *service, void (*notify)(void *),
                             void *context);
/* Transport storage excludes this client's owner, already charged to its pool. */
int gb_pixel_service_transport_allocation(const struct gb_pixel_service *service, size_t *bytes);
/* Installed native helper only. It owns the byte normalization, complete
 * directory validation and sealing work; the reactor adopts its prepared
 * invariant. pool bounds parent-side assets and client metadata independently
 * of the worker's artifact_bytes. Both upload and transferred-asset lifetimes
 * survive the caller's pool release. Start failure with *out != null requires
 * progress through CLOSED and destroy. */
int gb_pixel_service_start(struct gb_pixel_service **out, struct gb_reactor *reactor,
                           uint64_t epoch, const char *executable,
                           const struct gb_preparer_limits *limits, uint32_t files,
                           struct gb_pixel_pool *pool, uint64_t deadline_ns);
int gb_pixel_service_set_theme(struct gb_pixel_service *service, const char *theme,
                               const char *theme_dirs);
/* One outstanding/unclaimed job, any number of interleaved upload handles
 * within configured limits. BEGIN: handle=0, argument=total bytes. APPEND:
 * handle, nonempty bytes, argument=0. FINISH/DROP: handle, no body/argument.
 * APPEND borrows bytes through next's matching result, including cancellation
 * and worker failure; a failed submission takes no borrow. */
int gb_pixel_service_submit(struct gb_pixel_service *service, enum gb_pixel_job kind,
                            gb_pixel_handle handle, uint64_t argument, struct gb_bytes bytes,
                            uint64_t deadline_ns, uint64_t *sequence);
int gb_pixel_service_progress(struct gb_pixel_service *service);
/* 1 transfers a result and optional asset; 0 empty. Completed results survive
 * stop and producer exit. A FINISH asset is independently immutable and owned. */
int gb_pixel_service_next(struct gb_pixel_service *service, struct gb_pixel_service_result *out);
int gb_pixel_service_status(const struct gb_pixel_service *service,
                            struct gb_pixel_service_status *out);
int gb_pixel_service_stop(struct gb_pixel_service *service, uint64_t deadline_ns);
int gb_pixel_service_abort(struct gb_pixel_service *service, int reason);
int gb_pixel_service_destroy(struct gb_pixel_service **service);
#endif
