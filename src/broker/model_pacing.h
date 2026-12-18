#ifndef GAYBAR_BROKER_MODEL_PACING_H
#define GAYBAR_BROKER_MODEL_PACING_H
#include "pacing.h"
#include <stddef.h>

struct gb_model_pacing;
struct gb_provider_publication_ops;
/* One outstanding frame intent per table. The catalog/source remain borrowed
 * through release, including while waiting for time rather than a frame.
 * changed is a fixed native notification: enqueue bounded work, never reenter
 * provider/catalog publication. cutoff is borrowed through release and names
 * the current operation's event order; native model publication stamps are
 * compared against it at claim time. Fields are private after binding. */
struct gb_model_frame {
    struct gb_model_pacing *owner;
    struct gb_pacing_source *source;
    const uint64_t *cutoff;
    void (*changed)(struct gb_model_frame *frame);
};
/* Stable caller-owned record, zero before first use. Its exact provider/model
 * and output remain borrowed until release. Do not copy or mutate the fields. */
struct gb_model_subscription {
    struct gb_pacing_binding binding;
    struct gb_model_pacing *owner;
};
int gb_model_subscription_release(struct gb_model_subscription *subscription);
int gb_model_subscription_acknowledge(struct gb_model_subscription *subscription,
                                      struct gb_pacing_capture capture);

/* Provider-owned native participant. Dense identities and uniqueness come from
 * the provider's completed name matching, not from guest-supplied indices.
 * Registry outlives this object. budget covers all owned allocation capacities.
 * Output arguments are disjoint from registered records and each other. */
int gb_model_pacing_create(struct gb_model_pacing **out, struct gb_pacing *registry,
                           uint64_t provider_epoch, size_t budget);
extern const struct gb_provider_publication_ops gb_model_pacing_publications;
int gb_model_pacing_authorize(const struct gb_model_pacing *pacing, struct gb_pacing *registry,
                              uint64_t provider_epoch);
int gb_model_pacing_capture(struct gb_model_pacing *pacing, uint32_t table,
                            struct gb_pacing_output *output,
                            struct gb_model_subscription *subscription,
                            struct gb_pacing_capture *capture);
int gb_model_frame_bind(struct gb_model_pacing *pacing, uint32_t table, struct gb_pacing *registry,
                        struct gb_model_frame *frame);
/* Native source-slot lookup; returns a borrowed identity, never guest authority.
 * The caller must verify that an existing reference belongs to its capability. */
int gb_model_frame_lookup(struct gb_model_pacing *pacing, uint32_t table,
                          struct gb_pacing *registry, struct gb_model_frame **frame);
int gb_model_frame_status(const struct gb_model_frame *frame);
int gb_model_frame_begin(struct gb_model_frame *frame, struct gb_pacing_request *request);
/* Register persistent interest without claiming against an inactive receiver's
 * cutoff. The gate controls delivery; take still validates the active cutoff. */
int gb_model_frame_prepare(struct gb_model_frame *frame, struct gb_pacing_request *request,
                           struct gb_pacing_gate *gate);
int gb_model_frame_take(struct gb_model_frame *frame, struct gb_pacing_request *request,
                        uint32_t budget, struct gb_pacing_grant *grant);
int gb_model_frame_release(struct gb_model_frame *frame);
/* Stop denies new subscriptions/acknowledgments immediately. Source closure is
 * bounded by progress's budget; closed providers can retain existing view leases.
 * Release and publication retirement finish closed sources when the last native
 * borrow ends. Destroy refuses any remaining source/publication/subscription. */
int gb_model_pacing_stop(struct gb_model_pacing *pacing);
int gb_model_pacing_progress(struct gb_model_pacing *pacing, uint32_t budget);
bool gb_model_pacing_stopped(const struct gb_model_pacing *pacing);
size_t gb_model_pacing_allocation(const struct gb_model_pacing *pacing);
int gb_model_pacing_destroy(struct gb_model_pacing **pacing);
#endif
