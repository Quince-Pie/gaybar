#ifndef GAYBAR_BROKER_SCOPES_H
#define GAYBAR_BROKER_SCOPES_H
#include "configured.h"
#include "system/epoch.h"

struct gb_scopes;
struct gb_scope_catalog;
struct gb_scope_action;
struct gb_file_scan;
struct gb_scope_limits {
    uint64_t instances, service_bytes, wasm_bytes;
};
struct gb_scope_budget {
    const void *owner;
    struct gb_scope_limits limit, used;
};
/* One native owner thread; may be shared by concurrent configuration generations.
 * These reserve instances, snapshot/stream capacity, declared resolver staging
 * for each possible connection, and Wasm linear memory,
 * not complete process RSS or retained external model accounting. */
void gb_scope_budget_init(struct gb_scope_budget *budget, struct gb_scope_limits limits);
[[nodiscard]] int gb_scope_budget_status(const struct gb_scope_budget *budget,
                                         struct gb_scope_limits *used);
struct gb_scope_restart_policy {
    uint32_t max_attempts;       /* Default 3 when zero (unless disabled). */
    bool disabled;               /* True disables automatic runtime restart. */
    bool restart_uninitialized;  /* True also restarts pre-INIT failures/timeouts. */
    uint64_t initial_backoff_ns; /* Default 1s when zero. */
    uint64_t max_backoff_ns;     /* Default 8s when zero. */
    uint64_t window_ns;          /* Healthy uptime window resetting attempts; default 60s. */
};
struct gb_scopes_options {
    struct gb_configured_options backend; /* first_epoch/deadline are assigned per instance. */
    struct gb_epoch_allocator *epochs;
    struct gb_scope_budget *budget;
    size_t metadata_bytes;
    uint32_t starting_limit;
    uint64_t admission_timeout_ns;
    struct gb_scope_restart_policy restart;
    bool share_worker_group; /* Place eligible AOT providers into one shared worker group. */
    bool user_cache;         /* Resolve the private XDG cache on first actual provider demand. */
};
struct gb_scope_contexts {
    uint64_t output, seat;
};
/* Unique ownership of one observation reference; do not copy an active lease.
 * Moving it requires clearing the original. Release clears the handle. */
struct gb_scope_lease {
    struct gb_scopes *registry;
    uint64_t instance;
};
/* One candidate shares unchanged instances and their exact owner epochs.
 * Its borrowed file inventory lives through publish/discard. A changed file
 * replaces only the affected scope instances. Current and staged catalogs
 * are borrowed unless explicitly acquired. */
struct gb_scope_catalog *gb_scopes_current(struct gb_scopes *registry);
[[nodiscard]] int gb_scopes_set_config_directory(struct gb_scopes *registry, int directory);
int gb_scopes_stage(struct gb_scopes *registry, struct gb_declarations *declarations,
                    const struct gb_file_scan *files, struct gb_scope_catalog **candidate);
int gb_scopes_stage_resident(struct gb_scopes *registry, uint64_t *cursor,
                             struct gb_scope_lease *out);
bool gb_scopes_stage_matches(const struct gb_scope_catalog *catalog,
                             const struct gb_scope_lease *lease);
struct gb_scope_change {
    uint64_t retained, started, retired;
};
bool gb_scopes_stage_unchanged(struct gb_scopes *registry);
/* Held provisional instances must pass admission. A pending (-EAGAIN) or
 * failed admission leaves the incumbent catalog and its leases active. */
int gb_scopes_publish(struct gb_scopes *registry, struct gb_scope_catalog *candidate,
                      struct gb_scope_change *change);
int gb_scopes_discard(struct gb_scopes *registry, struct gb_scope_catalog *candidate);
void gb_scope_catalog_acquire(struct gb_scope_catalog *catalog);
bool gb_scope_catalog_same_lineage(const struct gb_scope_catalog *a,
                                   const struct gb_scope_catalog *b);
void gb_scope_catalog_release(struct gb_scope_catalog **catalog);
int gb_scopes_acquire_from(struct gb_scopes *registry, const struct gb_scope_catalog *catalog,
                           uint32_t provider, struct gb_scope_contexts contexts,
                           struct gb_scope_lease *lease);
int gb_scopes_action_submit_from(struct gb_scopes *registry, const struct gb_scope_catalog *catalog,
                                 uint32_t provider, uint64_t epoch, const struct gb_action *action,
                                 struct gb_scope_action *out);
/* One accepted action owns its own instance lease. Move, do not copy, an active
 * handle. Its source image remains borrowed until terminal status. */
struct gb_scope_action {
    struct gb_scope_lease lifetime;
    struct gb_action_handle handle;
};
struct gb_scope_context_status {
    enum gb_provider_scope kind;
    uint32_t seeding_remaining, error_provider;
    uint64_t instances, starting, retiring, failures;
    int error;
    bool live, ready;
};
enum : uint32_t {
    GB_SCOPE_CREATED = 1,
    GB_SCOPE_INITIALIZED = 2,
    GB_SCOPE_MODEL = 4,
    GB_SCOPE_HEALTH = 8,
    GB_SCOPE_RETIRING = 16,
    GB_SCOPE_CLOSED = 32,
    GB_SCOPE_CONTEXT = 64,
    GB_SCOPE_ACTION = 128,
    GB_SCOPE_CHECKPOINT = 256
};
struct gb_scope_notice {
    uint64_t instance, context, revision;
    uint32_t provider, changes;
    int error;
    enum gb_provider_scope scope;
    bool initialized, retiring, closed;
};
struct gb_scopes_status {
    uint64_t contexts, instances, leases, starting, notices;
    size_t allocation;
    int retirement_error;
    uint64_t last_quiesce_deadline;
    bool stopping, runnable, closed;
    uint64_t restarts;
    uint32_t grouped_workers;
};
/* Borrows declarations, shared budgets/epochs and executable strings through
 * destroy; duplicates directory descriptors. Eager globals are seeded in bounded
 * progress turns. No process starts in this constructor. */
[[nodiscard]] int gb_scopes_create(struct gb_scopes **out, struct gb_reactor *reactor,
                                   struct gb_services *services,
                                   const struct gb_declarations *declarations,
                                   const struct gb_scopes_options *options);
/* Context IDs are registry-issued and never reused. Names are deliberately not
 * identities. Context 0 is the implicit global context and cannot be closed
 * separately. Closing an output/seat denies new acquisition immediately. */
[[nodiscard]] int gb_scopes_context_open(struct gb_scopes *registry, enum gb_provider_scope kind,
                                         uint64_t *context);
[[nodiscard]] int gb_scopes_context_close(struct gb_scopes *registry, uint64_t context);
[[nodiscard]] int gb_scopes_context_status(const struct gb_scopes *registry, uint64_t context,
                                           struct gb_scope_context_status *status);
[[nodiscard]] int gb_scopes_acquire(struct gb_scopes *registry, uint32_t provider,
                                    struct gb_scope_contexts contexts,
                                    struct gb_scope_lease *lease);
[[nodiscard]] int gb_scopes_release(struct gb_scope_lease *lease);
/* Returns -EAGAIN during a pending checkpoint. New acquisition of its key waits for CLOSED;
 * after that a fresh instance can start while old leases retain old models.
 * No automatic restart loop is hidden in acquisition. */
[[nodiscard]] int gb_scopes_retire(const struct gb_scope_lease *lease);
/* Concurrent requests on one lease join its pending SAVE. Completion raises
 * GB_SCOPE_CHECKPOINT. A successful checkpoint survives explicit retire/acquire.
 * Poll returns zero on success, -EINPROGRESS while pending or a concrete error.
 * A later SAVE on this instance supersedes the sequence. */
[[nodiscard]] int gb_scopes_checkpoint(const struct gb_scope_lease *lease, uint64_t *sequence);
[[nodiscard]] int gb_scopes_checkpoint_status(const struct gb_scope_lease *lease,
                                              uint64_t sequence);
[[nodiscard]] int gb_scopes_worker_group_pidfd(const struct gb_scopes *registry, int *pidfd);
[[nodiscard]] int gb_scopes_instance_status(const struct gb_scope_lease *lease,
                                            struct gb_configured_status *status);
[[nodiscard]] int gb_scopes_diagnostic(const struct gb_scope_lease *lease,
                                       struct gb_wasm_error *error);
[[nodiscard]] int gb_scopes_status_by_id(const struct gb_scopes *registry, uint64_t instance,
                                         struct gb_configured_status *status);
[[nodiscard]] int gb_scopes_diagnostic_by_id(const struct gb_scopes *registry, uint64_t instance,
                                             struct gb_wasm_error *error);
[[nodiscard]] int gb_scopes_restart_policy_by_id(const struct gb_scopes *registry,
                                                 uint64_t instance,
                                                 struct gb_scope_restart_policy *policy);
[[nodiscard]] int gb_scopes_model(const struct gb_scope_lease *lease, struct gb_bytes name,
                                  struct gb_model **model, bool *stale);
/* The caller retains this exact scope lease until releasing the subscription.
 * Dead providers keep their last models through gb_scopes_model, but cannot
 * create or acknowledge live pacing subscriptions. */
int gb_scopes_capture_model(const struct gb_scope_lease *lease, struct gb_bytes name,
                            struct gb_pacing_output *output,
                            struct gb_model_subscription *subscription, struct gb_model **model,
                            bool *stale, struct gb_pacing_capture *capture);
/* The expected epoch comes from the displayed snapshot. Successful admission
 * pins the exact instance independently of the observation lease. Closing a
 * context/instance denies new actions; existing outcomes remain accessible.
 * Failure preserves out and borrows nothing. out must be zero and disjoint
 * from the action image. */
[[nodiscard]] int gb_scopes_action_submit_borrowed(const struct gb_scope_lease *lease,
                                                   uint64_t expected_epoch,
                                                   const struct gb_action *action,
                                                   struct gb_scope_action *out);
/* Captured native epoch, never a module-provided model ID. Resolves only that
 * exact provider instance; no current-instance rebinding is performed. */
int gb_scopes_action_submit_epoch(struct gb_scopes *registry, uint32_t provider, uint64_t epoch,
                                  const struct gb_action *action, struct gb_scope_action *out);
[[nodiscard]] int gb_scopes_action_status(const struct gb_scope_action *action,
                                          struct gb_action_result *result);
[[nodiscard]] int gb_scopes_action_release(struct gb_scope_action *action);
/* GB_SCOPE_ACTION notices identify ready instances. Peek returns the next
 * retained result (1), no result (0), or an error, without consuming ownership.
 * Release it through its original action handle. No scan of pending intents. */
[[nodiscard]] int gb_scopes_action_next(struct gb_scopes *registry, uint64_t instance,
                                        struct gb_action_handle *handle,
                                        struct gb_action_result *result);
/* Route actual reactor events before invoking a generic dispatcher. ENOENT means
 * this registry does not own the event; do not blindly dispatch an unknown stale
 * context. Accepted service events must come from the supplied service registry. */
[[nodiscard]] int gb_scopes_dispatch(struct gb_scopes *registry, const struct gb_io_event *event);
[[nodiscard]] int gb_scopes_deliver(struct gb_scopes *registry,
                                    const struct gb_service_result *event);
[[nodiscard]] int gb_scopes_progress(struct gb_scopes *registry, uint32_t steps);
[[nodiscard]] int gb_scopes_wait_deadline(const struct gb_scopes *registry, uint64_t upper,
                                          uint64_t *deadline);
/* Coalesced state notifications, one pending record per instance/context.
 * Copies scalar state. Leases, not notices, keep model access alive. */
[[nodiscard]] int gb_scopes_next(struct gb_scopes *registry, struct gb_scope_notice *notice);
[[nodiscard]] int gb_scopes_status(const struct gb_scopes *registry,
                                   struct gb_scopes_status *status);
[[nodiscard]] int gb_scopes_stop(struct gb_scopes *registry);
/* Requires stopped, closed backends, released leases and consumed notices. */
[[nodiscard]] int gb_scopes_destroy(struct gb_scopes **registry);
#endif
