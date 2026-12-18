#ifndef GAYBAR_BROKER_PACING_H
#define GAYBAR_BROKER_PACING_H
#include <stdint.h>

struct gb_pacing_source;
struct gb_pacing_output;
struct gb_pacing_binding;
struct gb_pacing_request;
struct gb_pacing_change;
struct gb_pacing_gate;
struct gb_pacing_gate_queue {
    struct gb_pacing_gate *first, *last;
};
struct gb_pacing_source_link {
    struct gb_pacing_source *previous, *next;
};
struct gb_pacing_output_link {
    struct gb_pacing_output *previous, *next;
};
struct gb_pacing_source_queue {
    struct gb_pacing_source *first, *last;
};
struct gb_pacing_output_queue {
    struct gb_pacing_output *first, *last;
};
/* Caller-owned stable records. Zero before init/bind; fields are private to this
 * implementation. One native owner thread, no callbacks, no per-frame allocation.
 * The epoch is supplied by the application's non-reusing epoch allocator.
 * Output arguments must be disjoint from registered records. */
struct gb_pacing {
    const void *owner;
    uint64_t epoch, order;
    struct gb_pacing_source_queue ready;
    struct gb_pacing_output_queue probes;
    struct gb_pacing_source_queue source_work;
    struct gb_pacing_output_queue output_work;
    struct gb_pacing_gate_queue ready_gates;
    uint64_t sources, outputs, publications, gates;
    bool output_turn, gate_turn;
};
struct gb_pacing_source {
    struct gb_pacing *registry;
    uint64_t identity;
    union {
        uint64_t version;
        struct gb_pacing_change *proposal;
    };
    uint64_t consumed;
    bool closed, work_queued, ready_queued, staged;
    struct gb_pacing_request *request;
    struct gb_pacing_binding *ready_first, *ready_last, *first, *cursor;
    struct gb_pacing_source_link work, ready;
};
struct gb_pacing_output {
    struct gb_pacing *registry;
    uint64_t identity, frame, hint_order;
    bool available, closed, work_queued, again, probe_queued, probe_notified;
    struct gb_pacing_binding *first, *cursor, *probe_candidate;
    struct gb_pacing_output_link work, probe;
};
struct gb_pacing_binding {
    struct gb_pacing *registry;
    struct gb_pacing_source *source;
    struct gb_pacing_output *output;
    uint64_t identity, acknowledged, ready_generation;
    struct gb_pacing_binding *source_next, *output_next;
    struct gb_pacing_binding *source_previous, *output_previous, *ready_previous, *ready_next;
};
struct gb_pacing_request {
    const void *thread; /* Immutable after first borrow, including between uses. */
    struct gb_pacing *registry;
    struct gb_pacing_source *source;
    void *owner; /* Opaque caller context; never dereferenced. */
    struct gb_pacing_gate *gate;
};
/* Delivery gates retain registered interest while no receiver is active.
 * Hint observation/probes continue, but successful claims wait for enable.
 * Ready sources stay on the gate's local queue, so pause/resume is O(1).
 * Closed requests use the registry's ordinary terminal queue even when paused. */
struct gb_pacing_gate {
    struct gb_pacing *registry;
    struct gb_pacing_source_queue ready;
    struct {
        struct gb_pacing_gate *previous, *next;
    } link;
    uint64_t requests;
    bool enabled, ready_queued;
};
struct gb_pacing_version {
    uint64_t epoch, source, version;
};
struct gb_pacing_capture {
    struct gb_pacing_version model;
    uint64_t consumer;
};
struct gb_pacing_grant {
    struct gb_pacing_version model;
    uint64_t sequence, output, frame;
    int status;
};
enum gb_pacing_publication_state : uint8_t {
    GB_PACING_OPEN,
    GB_PACING_COMMITTED,
    GB_PACING_ABORTED
};
struct gb_pacing_publication {
    struct gb_pacing *registry;
    uint64_t pending, version;
    enum gb_pacing_publication_state state;
};
struct gb_pacing_change {
    const void *thread;
    struct gb_pacing_publication *publication;
    struct gb_pacing_source *source;
    uint64_t before;
};

int gb_pacing_init(struct gb_pacing *registry, uint64_t epoch);
int gb_pacing_finish(struct gb_pacing *registry);
int gb_pacing_source_init(struct gb_pacing_source *source, struct gb_pacing *registry);
int gb_pacing_output_init(struct gb_pacing_output *output, struct gb_pacing *registry);
/* Batch publication validates every source and counter capacity before effects.
 * Sources belong to this registry and are distinct (already established by the
 * model producer). Their new versions invalidate old acknowledgments at once. */
int gb_pacing_publish(struct gb_pacing *registry, struct gb_pacing_source *const *sources,
                      uint32_t count);
/* Incremental preparation with one constant-time publication point. Stable
 * caller-owned change records are borrowed until change_finish. Open/aborted
 * groups expose the old versions; committed groups expose every new version,
 * including before their individual records have been retired. One shared
 * version is stamped at actual commit, after a final counter-capacity check.
 * Thus a publication staged before a request but committed afterward is newer
 * than that request's event-order cutoff. */
int gb_pacing_publication_init(struct gb_pacing_publication *publication,
                               struct gb_pacing *registry);
int gb_pacing_stage(struct gb_pacing_source *source, struct gb_pacing_publication *publication,
                    struct gb_pacing_change *change);
int gb_pacing_publication_commit(struct gb_pacing_publication *publication);
int gb_pacing_publication_abort(struct gb_pacing_publication *publication);
int gb_pacing_change_finish(struct gb_pacing_change *change);
int gb_pacing_publication_finish(struct gb_pacing_publication *publication);
int gb_pacing_version(const struct gb_pacing_source *source, struct gb_pacing_version *version);
int gb_pacing_bind(struct gb_pacing_binding *binding, struct gb_pacing_source *source,
                   struct gb_pacing_output *output);
int gb_pacing_unbind(struct gb_pacing_binding *binding);
/* Capture before preparing a consumer, acknowledge after that work completes.
 * Identity includes the binding incarnation: a valid model version from an old
 * or different consumer cannot authorize a replacement view. */
int gb_pacing_capture(const struct gb_pacing_binding *binding, struct gb_pacing_capture *capture);
int gb_pacing_acknowledge(struct gb_pacing_binding *binding, struct gb_pacing_capture capture);
/* frame is the surface's completed-hint sequence, not a timestamp. available
 * additionally covers view settlement, render work, frame and buffer credits.
 * Repeated readiness or release notifications do not manufacture a new hint. */
int gb_pacing_output_update(struct gb_pacing_output *output, uint64_t frame, bool available);
/* Re-arm an acknowledged probe only after a real external retry condition,
 * e.g. Wayland output credit. Never call this as a periodic poll. */
int gb_pacing_output_retry(struct gb_pacing_output *output);
int gb_pacing_begin(struct gb_pacing_source *source, struct gb_pacing_request *request);
int gb_pacing_gate_init(struct gb_pacing_gate *gate, struct gb_pacing *registry);
int gb_pacing_gate_enable(struct gb_pacing_gate *gate, bool enabled);
int gb_pacing_gate_finish(struct gb_pacing_gate *gate);
/* Inspect one gate without claiming. EINPROGRESS means bounded stale pruning
 * left candidates. Terminal source closure is discovered by global inspect. */
int gb_pacing_gate_inspect(struct gb_pacing_gate *gate, uint32_t budget,
                           struct gb_pacing_request **request);
int gb_pacing_begin_gated(struct gb_pacing_source *source, struct gb_pacing_request *request,
                          struct gb_pacing_gate *gate);
bool gb_pacing_offers(const struct gb_pacing *registry);
/* Cancels the currently borrowed native record. The service adapter must first
 * validate its external capability/operation IDs; the core does not own those
 * wire identities. Copying an active request does not transfer ownership. */
int gb_pacing_cancel(struct gb_pacing_request *request);
/* Bounded affected-binding reconciliation, round-robin across sources/outputs.
 * The next/probe methods also spend at most budget stale-candidate inspections.
 * 1 returns an item, 0 none yet, negative error. Failure/0 preserve outputs. */
int gb_pacing_progress(struct gb_pacing *registry, uint32_t budget);
int gb_pacing_next(struct gb_pacing *registry, uint32_t budget, struct gb_pacing_request **request,
                   struct gb_pacing_grant *grant);
/* Nonconsuming discovery for batched services. Rotates an eligible source to
 * the ready queue's tail; sequence is zero. The returned request is borrowed
 * only until another registry mutation. No hint frontier advances. */
int gb_pacing_inspect(struct gb_pacing *registry, uint32_t budget,
                      struct gb_pacing_request **request, struct gb_pacing_grant *grant);
/* Claim this exact request only for the captured model version. A stale model
 * returns ESTALE without consuming a hint or ending the request. 1 transfers
 * the result, 0 has no eligible consumer now, EINPROGRESS needs the source's
 * remaining bounded reconciliation. All non-1 results preserve grant. */
int gb_pacing_take(struct gb_pacing_request *request, uint32_t budget,
                   struct gb_pacing_version expected, struct gb_pacing_grant *grant);
/* The returned output is borrowed through the next registry mutation. The
 * frontend processes it or copies its identity into its own retained queue.
 * It then updates readiness or explicitly retries on an external wake. */
int gb_pacing_probe(struct gb_pacing *registry, uint32_t budget, struct gb_pacing_output **output);
/* Revalidate a delivered notification immediately before requesting a surface
 * hint. 1 still needs it; 0 retires an obsolete notification and schedules any
 * other affected bindings. This prevents a canceled/replaced request from
 * causing an idle commit after notification delivery. */
int gb_pacing_probe_validate(struct gb_pacing_output *output);
bool gb_pacing_runnable(const struct gb_pacing *registry);
/* Source close completes its current request with ESHUTDOWN via next(). Output
 * close immediately removes its eligibility/probes. Bindings remain caller-owned
 * until unbound. Finish refuses outstanding bindings/requests and clears storage. */
int gb_pacing_source_close(struct gb_pacing_source *source);
int gb_pacing_output_close(struct gb_pacing_output *output);
int gb_pacing_source_finish(struct gb_pacing_source *source);
int gb_pacing_output_finish(struct gb_pacing_output *output);
#endif
