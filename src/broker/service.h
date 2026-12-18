#ifndef GAYBAR_BROKER_SERVICE_H
#define GAYBAR_BROKER_SERVICE_H

#include "worker/supervisor.h"
struct gb_dial_target;
struct gb_epoch_allocator;
struct gb_pacing;
struct gb_model_pacing;
#include "protocol/block.h"
#include "protocol/frame.h"
#include "protocol/image.h"
#include "protocol/provider.h"
#include "reactor/dispatch.h"

struct gb_services;
/* Native lease for one exact owner group. hold is exclusive; borrow retains an
 * independent observer reference. Zero-initialize and do not copy. A later group
 * reusing the numeric owner is a different object. */
struct gb_service_owner_lease {
    struct gb_services *services;
    void *group;
    bool shared; /* Native observer reference; does not own exclusive lifecycle control. */
};
[[nodiscard]] int gb_services_owner_hold(struct gb_services *services, uint64_t owner,
                                         struct gb_service_owner_lease *lease);
int gb_services_owner_borrow(struct gb_services *services, uint64_t owner,
                             struct gb_service_owner_lease *lease);
[[nodiscard]] int gb_services_owner_state(const struct gb_service_owner_lease *lease, bool *active,
                                          bool *drained);
[[nodiscard]] int gb_services_owner_revoke(const struct gb_service_owner_lease *lease);
/* Arm one notification for final drain of this exact revoked exclusive lease.
 * 1 already drained, 0 armed, negative failure. The callback runs once on the
 * owner thread and may only enqueue work. Releasing the lease disarms it. */
struct gb_service_drain_watch {
    void (*notify)(void *);
    void *owner;
};
int gb_services_owner_watch_drain(const struct gb_service_owner_lease *lease,
                                  const struct gb_service_drain_watch *watch);
[[nodiscard]] int gb_services_owner_identity(const struct gb_service_owner_lease *lease,
                                             uint64_t *owner);
[[nodiscard]] int gb_services_owner_release(struct gb_service_owner_lease *lease);
[[nodiscard]] int gb_services_owner_contains(const struct gb_service_owner_lease *lease,
                                             uint64_t capability, bool *contains);
typedef uint64_t gb_capability;
/* Transfers fd only on success. The native admission path has already locked
 * this private, non-append regular-file description and verified its size and
 * access on the very same description. The lock lives through final ACK. */
int gb_services_grant_prepared_block(struct gb_services *services, uint64_t owner, int fd,
                                     const struct gb_block_info *info, uint64_t source,
                                     gb_capability *capability);
/* Both owners are native admission identities. The caller established that
 * this exact writable grant will retire and matched the inode and capacity
 * from the successor's freshly opened file. Appends to the tail only. The
 * watch outlives this grant. It fires on the owner thread when the last
 * predecessor retires or is disarmed when this grant is revoked first. */
int gb_services_queue_block(struct gb_services *services, uint64_t owner, uint64_t predecessor,
                            gb_capability disk, const struct gb_block_info *info, uint64_t source,
                            const struct gb_service_drain_watch *watch, gb_capability *capability);
int gb_services_grant_prepared_asset(struct gb_services *services, uint64_t owner, int fd,
                                     uint64_t size, uint32_t chunk, uint64_t source,
                                     gb_capability *capability);
int gb_services_asset_read(struct gb_services *services, uint64_t owner, gb_capability capability,
                           uint64_t operation, uint64_t offset, uint32_t requested);
/* One outstanding transfer per grant. Successful admission owes one terminal
 * result. For WRITE the caller must supply the body in bounded parts or revoke
 * the operation. Kernel requests borrow only service-owned storage. */
int gb_services_block_prepare(struct gb_services *services, uint64_t owner, uint64_t operation,
                              const struct gb_block_request *request);
int gb_services_block_part(struct gb_services *services, uint64_t owner, gb_capability capability,
                           uint64_t operation, struct gb_bytes bytes);
struct gb_service_result {
    gb_capability capability;
    uint64_t owner, operation, observed_ns, source_id;
    enum gb_capability_kind kind;
    int status;
    struct gb_bytes bytes;
};
struct gb_service_stats {
    uint64_t capabilities, operations, ready, retained_bytes;
    uint64_t pending_owners, pending_cancels, deferred;
    uint64_t stream_jobs, stream_retries;
    uint64_t frame_jobs;
    uint64_t image_jobs;
    /* 0 means local work is runnable, UINT64_MAX means none, otherwise an
     * absolute monotonic retry time to merge into the reactor wait deadline. */
    uint64_t next_progress_ns;
    int retry_error;
    bool clock_pending; /* Shared watch/control retirement or outstanding clock waits. */
};
struct gb_service_grant {
    gb_capability capability;
    uint64_t source, limit;
    enum gb_capability_kind kind;
    bool active;
    uint32_t result_limit; /* Maximum body bytes, including derived stream reads. */
};
static_assert(sizeof(struct gb_service_grant) == 32);
struct gb_frame_options {
    size_t allocation_bytes;
    uint32_t result_bytes;
};
struct gb_pixel_asset;
struct gb_image_options {
    size_t allocation_bytes;
    uint64_t worker_bytes, timeout_ns;
    uint32_t files, chunk_bytes;
    const char *theme, *theme_dirs;
};
/* One immutable asset namespace and preparation worker per grant. Constructor
 * copies the installed helper path and reserves bounded parent storage; worker
 * startup is lazy. source_epoch is a fresh global native epoch, distinct from
 * owner and retained through the exact helper lifetime. No automatic restart. */
int gb_services_grant_image(struct gb_services *services, uint64_t owner, uint64_t source_epoch,
                            const char *executable, const struct gb_image_options *options,
                            gb_capability *capability);
/* prepare admits one whole command and takes the terminal-result obligation.
 * APPEND input is copied in bounded parts; request bytes are otherwise not
 * borrowed. Its declared length must fit the granted chunk limit. Cancellation
 * retires that upload, with remote cleanup before completion, leaving neighbors
 * usable. DROP retires its local handle at admission; cancellation cannot undo
 * that removal. Owner/grant revocation retires the complete namespace. */
int gb_services_image_prepare(struct gb_services *services, uint64_t owner, uint64_t operation,
                              const struct gb_image_request *request);
int gb_services_image_part(struct gb_services *services, uint64_t owner, gb_capability capability,
                           uint64_t operation, struct gb_bytes bytes);
/* Acquires a completed image belonging to the exact live provider/capability.
 * Retained assets survive revocation; new captures after revocation reject. */
int gb_services_image_capture(struct gb_services *services, uint64_t owner,
                              gb_capability capability, uint64_t resource,
                              struct gb_pixel_asset **asset);
int gb_services_grant_frame(struct gb_services *services, uint64_t owner,
                            struct gb_pacing *registry, struct gb_epoch_allocator *epochs,
                            const struct gb_frame_options *options, gb_capability *capability);
/* Accepted requests own one eventual result. Copy at most the remainder of one
 * 24-byte target per append; input bytes are never retained after append. The
 * catalog stays borrowed through input staging. Committed plans keep exact source
 * leases through DROP or revocation, including between receives. Cancellation
 * after complete admission ends the receiver and preserves the committed plans.
 * ECANCELED from append means accepted work
 * owns its terminal result and no further input is wanted, including rejection. */
int gb_services_frame_begin(struct gb_services *services, uint64_t owner, uint64_t operation,
                            struct gb_model_pacing *catalog,
                            const struct gb_frame_request *request);
int gb_services_frame_append(struct gb_services *services, uint64_t owner, gb_capability capability,
                             uint64_t operation, struct gb_bytes bytes);
[[nodiscard]] int gb_services_describe(struct gb_services *services, uint64_t owner,
                                       gb_capability capability, struct gb_service_grant *grant);
/* Metadata for allocated handles, including revoked handles retaining results.
 * root is the original grant that authorizes this handle; no authority is added
 * by inspecting it. Admission still checks current revocation separately. */
int gb_services_inspect(struct gb_services *services, uint64_t owner, gb_capability capability,
                        struct gb_service_grant *grant, gb_capability *root);
int gb_services_validate_result(struct gb_services *services,
                                const struct gb_service_result *result);
struct sockaddr;
struct gb_endpoint_options {
    uint64_t connect_timeout_ns;
    size_t allocation_bytes;
    /* Connections count admitted owners, including closing/retained generations. */
    uint32_t connections, receive_bytes, send_bytes, socket_receive_bytes, socket_send_bytes;
    bool no_delay;
};
struct gb_endpoint_resolution {
    const char *executable;
    struct gb_epoch_allocator *epochs;
    struct gb_preparer_limits limits;
    uint64_t attempt_delay_ns;
};
/* Copies target names and resolver executable; duplicates directory/peer FDs.
 * Epoch allocator remains borrowed through all descendant retirement. Lookup
 * starts only on OPEN. allocation_bytes includes dialer/lookup transport
 * reservations, while retained_bytes statistics report actual owned capacity. */
int gb_services_grant_target(struct gb_services *services, uint64_t owner,
                             const struct gb_dial_target *target, uint64_t source,
                             const struct gb_endpoint_options *options,
                             const struct gb_endpoint_resolution *resolution,
                             gb_capability *capability);
/* Native authorization boundary. Copies one already authorized/resolved peer;
 * descendants cannot choose a different address. allocation_bytes counts this
 * endpoint, connection owners and native stream storage, including held results;
 * capability-table storage is separately included in service stats. */
int gb_services_grant_endpoint(struct gb_services *services, uint64_t owner,
                               const struct sockaddr *address, uint32_t address_bytes,
                               uint64_t source, const struct gb_endpoint_options *options,
                               gb_capability *capability);
int gb_services_stream_open(struct gb_services *services, uint64_t owner, gb_capability endpoint,
                            uint64_t operation);
/* peer is zero for fresh resolution, otherwise a live control handle derived
 * from this exact endpoint. It selects that connection's peer, including a
 * pinned Unix socket inode, without expanding endpoint authority. */
int gb_services_stream_open_peer(struct gb_services *services, uint64_t owner,
                                 gb_capability endpoint, gb_capability peer, uint64_t operation);
int gb_services_stream_read(struct gb_services *services, uint64_t owner, gb_capability capability,
                            uint64_t operation);
int gb_services_stream_write(struct gb_services *services, uint64_t owner, gb_capability capability,
                             uint64_t operation, struct gb_bytes bytes);
int gb_services_stream_write_prepare(struct gb_services *services, uint64_t owner,
                                     gb_capability capability, uint64_t operation, uint32_t bytes);
int gb_services_stream_write_part(struct gb_services *services, uint64_t owner,
                                  gb_capability capability, uint64_t operation,
                                  struct gb_bytes bytes);
int gb_services_stream_close(struct gb_services *services, uint64_t owner, gb_capability capability,
                             uint64_t operation);
/* Consumes request's fresh per-capability ID and requests cancellation of the
 * separate target ID. Success means intent accepted, never proof of outcome. */
int gb_services_cancel_request(struct gb_services *services, uint64_t owner,
                               gb_capability capability, uint64_t request, uint64_t target);

[[nodiscard]] int gb_services_create(struct gb_services **out, struct gb_reactor *reactor);
/* Takes an exclusive read-only regular/proc file description only on success.
 * A grant has at most one pending read. max_bytes is an explicit snapshot quota;
 * its contiguous capacity is reserved at admission, avoiding growth copies while
 * reading. This is allocation capacity, not a promise to prefault resident pages.
 * An extra EOF probe distinguishes exact fit from oversized input. */
[[nodiscard]] int gb_services_grant_snapshot(struct gb_services *services, uint64_t owner, int fd,
                                             uint32_t max_bytes, uint64_t source_id,
                                             gb_capability *capability);
/* Native admission boundary: caller exclusively owns a readable O_RDONLY
 * regular-file description whose type/access have already been established on
 * that same open description. No repeated filesystem metadata operation. */
[[nodiscard]] int gb_services_grant_prepared_snapshot(struct gb_services *services, uint64_t owner,
                                                      int fd, uint32_t max_bytes,
                                                      uint64_t source_id,
                                                      gb_capability *capability);
[[nodiscard]] int gb_services_grant_timer(struct gb_services *services, uint64_t owner,
                                          uint64_t minimum_period_ns, gb_capability *capability);
/* One shared monitor per service registry, with a separate epoch. budget
 * charges this wait/result record plus the monitor on its first admission;
 * reactor tables and the native capability directory have separate accounting. */
int gb_services_grant_clock(struct gb_services *services, uint64_t owner,
                            struct gb_epoch_allocator *epochs, size_t budget,
                            gb_capability *capability);
int gb_services_grant_clock_formatted(struct gb_services *services, uint64_t owner,
                                      struct gb_epoch_allocator *epochs, size_t budget,
                                      uint32_t formatting, gb_capability *capability);
int gb_services_clock_set_paths(struct gb_services *services, struct gb_epoch_allocator *epochs,
                                size_t budget, const char *localtime_path, const char *locale_path);
int gb_services_clock(struct gb_services *services, uint64_t owner, gb_capability capability,
                      uint64_t operation, uint64_t source, uint64_t generation, uint64_t deadline);
/* Operation IDs are nonzero and strictly increasing per capability. An
 * authorized well-formed attempt consumes its ID even when admission fails.
 * Negative returns create no completion; the broker reports that request error. */
[[nodiscard]] int gb_services_snapshot(struct gb_services *services, uint64_t owner,
                                       gb_capability capability, uint64_t operation);
[[nodiscard]] int gb_services_timer(struct gb_services *services, uint64_t owner,
                                    gb_capability capability, uint64_t operation, uint64_t when_ns);
[[nodiscard]] int gb_services_cancel(struct gb_services *services, uint64_t owner,
                                     gb_capability capability, uint64_t operation);
/* Cancellation intent survives allocation pressure; transient failure queues
 * a retry and is reflected in stats rather than rejecting the intent.
 * Revoke prevents new work. Accepted completions remain consumable; a revoked
 * grant is freed only after target/control retirement and the last result ack.
 * Owner revocation switches authority immediately and queues bounded retirement.
 * Later grants with the same numeric owner form a distinct active group. */
[[nodiscard]] int gb_services_revoke(struct gb_services *services, uint64_t owner,
                                     gb_capability capability);
[[nodiscard]] int gb_services_revoke_owner(struct gb_services *services, uint64_t owner);
[[nodiscard]] int gb_services_progress(struct gb_services *services);
/* Progress before waiting, and merge this deadline with every other source.
 * This pure query performs no I/O or work scans; deadline 0 is a nonblocking poll. */
[[nodiscard]] int gb_services_wait_deadline(const struct gb_services *services,
                                            uint64_t upper_bound, uint64_t *deadline);
/* Result bytes are borrowed until ack. Results already include terminal-I/O and
 * cancellation-control retirement; no kernel lease remains on those bytes. */
[[nodiscard]] int gb_services_next(struct gb_services *services, struct gb_service_result *result);
/* Park an unconsumed result on its exact owner group when input credit is
 * exhausted. It leaves the ready queue until resumed or revoked. */
[[nodiscard]] int gb_services_defer(struct gb_services *services, uint64_t owner,
                                    gb_capability capability, uint64_t operation);
/* Requeue at most budget parked results from the exact retained group. No I/O
 * authority is restored. pending reports whether more results remain parked. */
int gb_services_resume(const struct gb_service_owner_lease *lease, uint32_t budget,
                       uint32_t *resumed, bool *pending);
/* claim transfers only the matching head's acknowledgement obligation.
 * Failed claims preserve the exact group's queue and its result loans. */
int gb_services_parked_head(const struct gb_service_owner_lease *lease,
                            struct gb_service_result *out);
int gb_services_claim_parked(const struct gb_service_owner_lease *lease,
                             const struct gb_service_result *event);
[[nodiscard]] int gb_services_ack(struct gb_services *services, uint64_t owner,
                                  gb_capability capability, uint64_t operation);
[[nodiscard]] int gb_services_stats(const struct gb_services *services,
                                    struct gb_service_stats *stats);
[[nodiscard]] int gb_services_destroy(struct gb_services **services);
void gb_services_set_turn_steps_for_test(uint32_t steps);

#endif
