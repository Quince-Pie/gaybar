#ifndef GAYBAR_BROKER_PROVIDER_H
#define GAYBAR_BROKER_PROVIDER_H

#include "model/model.h"
#include "model/service.h"
#include "protocol/action.h"
#include "service.h"
#include "worker/supervisor.h"

struct gb_provider;
struct gb_pacing;
struct gb_pacing_output;
struct gb_pacing_capture;
struct gb_model_subscription;
/* Native publication participants are fixed before the first invocation.
 * begin/stage may fail while all candidate state is private. begin failure
 * unwinds itself and leaves *transaction null; stage failure leaves that index
 * unowned. Successful stages retire once, in index order, before their borrowed
 * name/model storage can expire. finish runs once after all successful stages.
 * commit is constant-time and nonblocking: failure publishes nothing; success
 * is immediately followed by the provider's nonfallible model-root swap.
 * It must not invoke observers or suspend after making its state visible.
 * Each callback is one bounded owner-thread step; names and models are borrowed
 * prepared inputs, not an invitation to repeat unbounded validation there.
 * Integer callbacks return zero on success or a negative errno on failure;
 * positive results are protocol errors, never retry requests. Callbacks must
 * not reenter provider APIs. Their ops and owner outlive destroy.
 * table_identity is dense within this provider epoch and stable across sorted
 * directory moves. New identities are provisional until commit and may be
 * reused after abort. Each name has one identity; identities are never removed
 * or reused after a successful publication. */
struct gb_provider_publication_ops {
    int (*begin)(void *owner, uint64_t epoch, uint64_t sequence, uint32_t models,
                 void **transaction);
    int (*stage)(void *transaction, uint32_t index, uint32_t table_identity, struct gb_bytes name,
                 struct gb_model *previous, struct gb_model *candidate);
    int (*commit)(void *transaction);
    void (*retire)(void *transaction, uint32_t index, bool committed);
    void (*finish)(void *transaction, bool committed);
};
int gb_provider_publications(struct gb_provider *provider,
                             const struct gb_provider_publication_ops *ops, void *owner);
/* Installs the production model-pacing participant before the first invocation.
 * Mutually exclusive with an explicitly supplied publication participant.
 * Registry stays live through provider destruction; allocation is bounded by
 * budget. Retained subscriptions must be released before destruction. */
int gb_provider_enable_pacing(struct gb_provider *provider, struct gb_pacing *registry,
                              size_t budget);
struct gb_action_handle {
    uint64_t epoch, operation;
};
/* Accepts an immutable loan into the bounded action slots while a Wasm call
 * reserves event credit. Parked actions retain FIFO order and stop as NOT_SENT
 * if the worker never received them. */
int gb_provider_action_queue_borrowed(struct gb_provider *provider, uint64_t epoch,
                                      const struct gb_action *action,
                                      struct gb_action_handle *handle);
struct gb_provider_grant {
    struct gb_bytes name;
    gb_capability capability;
};
struct gb_provider_limits {
    struct gb_wasm_limits wasm;
    uint64_t call_timeout_ns;
    size_t model_bytes; /* Current plus privately prepared candidate retention. */
    uint32_t pending_events;
    double cpu_share;
    uint64_t slice_target_ns;
};
struct gb_provider_status {
    uint64_t epoch, revision, published_ns, completed_actions;
    size_t model_bytes; /* Committed model storage and private publication reservations. */
    uint32_t queued_events, tables, fatal_offset;
    int reported_error, fatal_error;
    /* runnable means another bounded local turn can make progress; do not
     * block waiting for a CQE while it is set. */
    bool initialized, busy, closed, runnable;
    uint64_t compute_wake_ns; /* Absolute monotonic, zero when no timed wake is armed. */
    bool quiesced;
    int quiesce_error;
};
struct gb_compute_usage {
    uint64_t calls, steps, cpu_ns, attempts;
    uint32_t estimate, ceiling;
};
int gb_provider_compute_usage(const struct gb_provider *provider, struct gb_compute_usage *out);
void gb_provider_defer_effects(struct gb_provider *provider, bool defer, bool awaiting_restore);

/* Borrows worker/services and an exclusive native preparer, all on the reactor
 * owner thread. Both workers must outlive this controller's CLOSED boundary.
 * Attach failure transfers no grant, worker or preparer responsibility. */
[[nodiscard]] int gb_provider_attach(struct gb_provider **out, struct gb_services *services,
                                     struct gb_worker *worker, struct gb_model_service *preparer,
                                     uint64_t epoch, const struct gb_provider_limits *limits,
                                     const struct gb_provider_grant *grants, uint32_t count,
                                     struct gb_bytes config);
/* Captures an already held exact group, borrowed through destruction. Failure
 * and stop revoke this group even if the numeric owner later names a new one. */
[[nodiscard]] int gb_provider_attach_group(struct gb_provider **out, struct gb_services *services,
                                           struct gb_worker *worker,
                                           struct gb_model_service *preparer, uint64_t epoch,
                                           const struct gb_provider_limits *limits,
                                           const struct gb_provider_grant *grants, uint32_t count,
                                           struct gb_bytes config,
                                           const struct gb_service_owner_lease *group);
/* A successful delivery takes the result's ack obligation. EAGAIN leaves it
 * with the caller, which can return it to the service queue for fair progress. */
[[nodiscard]] int gb_provider_deliver(struct gb_provider *provider,
                                      const struct gb_service_result *result);
/* Reactor-owner API. action must be a view returned by gb_action_open. Success
 * borrows its immutable image until action_status returns a terminal result.
 * Failure takes no borrow and preserves handle; handle/image overlap rejects.
 * At most pending_events action
 * leases can be retained; each image must fit one input frame. Admission also
 * needs an unreserved event slot (EAGAIN otherwise). The expected epoch binds a
 * view's intent to its actual provider, even across instance replacement. */
[[nodiscard]] int gb_provider_action_submit_borrowed(struct gb_provider *provider, uint64_t epoch,
                                                     const struct gb_action *action,
                                                     struct gb_action_handle *handle);
/* EINPROGRESS preserves result and its source borrow. Terminal results remain
 * queryable, including after provider failure/closure, until explicit release.
 * Stop gives queued actions NOT_SENT and offered unresolved actions UNKNOWN. */
[[nodiscard]] int gb_provider_action_status(struct gb_provider *provider,
                                            struct gb_action_handle handle,
                                            struct gb_action_result *result);
[[nodiscard]] int gb_provider_action_release(struct gb_provider *provider,
                                             struct gb_action_handle handle);
/* Next completed outcome in publication order: 1 result, 0 empty, negative
 * error. Repeated calls return the same retained lease until release. Individual
 * status/release calls can also remove an arbitrary completed action in O(1). */
[[nodiscard]] int gb_provider_action_next(struct gb_provider *provider,
                                          struct gb_action_handle *handle,
                                          struct gb_action_result *result);
[[nodiscard]] int gb_provider_progress(struct gb_provider *provider);
[[nodiscard]] int gb_provider_stop(struct gb_provider *provider);
int gb_provider_quiesce(struct gb_provider *provider);
int gb_provider_abort(struct gb_provider *provider, int error);
/* Pause delivery at an invocation boundary; already issued native I/O keeps
 * its leases and bounded result queue. Check busy before checkpointing. */
[[nodiscard]] int gb_provider_pause(struct gb_provider *provider, bool paused);
[[nodiscard]] int gb_provider_save(struct gb_provider *provider, uint64_t *sequence);
/* Restore is for a freshly initialized, paused instance before its first
 * ordinary event batch. State carries no authority to reuse old capabilities.
 * On success bytes stay accessible/immutable until control_status for the
 * returned sequence ceases to be EINPROGRESS, including cancellation/failure.
 * A failed submission takes no borrow. */
[[nodiscard]] int gb_provider_restore_borrowed(struct gb_provider *provider, struct gb_bytes state,
                                               uint64_t *sequence);
[[nodiscard]] int gb_provider_control_status(struct gb_provider *provider, uint64_t sequence);
struct gb_checkpoint;
void gb_checkpoint_acquire(struct gb_checkpoint *state);
void gb_checkpoint_release(struct gb_checkpoint *state);
struct gb_bytes gb_checkpoint_bytes(const struct gb_checkpoint *state);
/* Borrowed until the next successful save or destruction. */
[[nodiscard]] int gb_provider_checkpoint(struct gb_provider *provider, uint64_t sequence,
                                         struct gb_bytes *state);
/* The immutable payload survives later saves and provider destruction. */
[[nodiscard]] int gb_provider_retain_checkpoint(struct gb_provider *provider, uint64_t sequence,
                                                struct gb_checkpoint **out);
[[nodiscard]] int gb_provider_status(const struct gb_provider *provider,
                                     struct gb_provider_status *status);
/* Cold failure detail from the worker, including its separate guest status.
 * ENODATA leaves output unchanged when no worker diagnostic was supplied. */
[[nodiscard]] int gb_provider_diagnostic(const struct gb_provider *provider,
                                         struct gb_wasm_error *error);
/* Acquires a model reference; caller releases it. */
[[nodiscard]] int gb_provider_model(struct gb_provider *provider, struct gb_bytes name,
                                    struct gb_model **model);
/* Captures model and exact pacing version in one owner-thread operation. The
 * subscription is initialized on its first successful capture and then names
 * this same provider/table/output until explicitly released. */
int gb_provider_capture_model(struct gb_provider *provider, struct gb_bytes name,
                              struct gb_pacing_output *output,
                              struct gb_model_subscription *subscription, struct gb_model **model,
                              struct gb_pacing_capture *capture);
/* Normalized table order. Acquires the model; name is borrowed until the next
 * progress call or destruction of this provider. */
[[nodiscard]] int gb_provider_table(struct gb_provider *provider, uint32_t index,
                                    struct gb_bytes *name, struct gb_model **model);
[[nodiscard]] int gb_provider_destroy(struct gb_provider **provider);
void gb_provider_set_turn_budget_for_test(uint32_t steps, uint32_t bytes);

#endif
