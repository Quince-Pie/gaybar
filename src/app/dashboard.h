#ifndef GAYBAR_APP_DASHBOARD_H
#define GAYBAR_APP_DASHBOARD_H
#include "broker/scopes.h"
#include "inspect.h"
#include "scene/presentation.h"
struct gb_dashboard;
struct gb_dashboard_view;
struct gb_dashboard_options {
    struct gb_configured_options modules;
    struct gb_scope_limits module_budget;
    size_t registry_bytes, view_bytes, text_bytes;
    uint32_t output_bytes, starting_limit;
    uint64_t timeout_ns;
    bool user_cache;
};
/* Native owner thread. Executable strings/declarations/epochs outlive destroy;
 * scope admission duplicates directory FDs. The dashboard owns model publication
 * participation; modules.publication_ops and modules.pacing must be null.
 * registry_bytes also bounds each provider's native pacing allocation capacity.
 * view_bytes is a ceiling for each
 * view-preparation owner, not a claim about total process RSS. */
int gb_dashboard_start(struct gb_dashboard **out, struct gb_reactor *reactor,
                       struct gb_declarations *declarations, struct gb_epoch_allocator *epochs,
                       const struct gb_dashboard_options *options);
void gb_dashboard_set_config_paths(struct gb_dashboard *dashboard, const char *active_path,
                                   const char *candidate_path);
[[nodiscard]] int gb_dashboard_set_config_directory(struct gb_dashboard *dashboard, int directory);
int gb_dashboard_output_open(struct gb_dashboard *dashboard, uint64_t *context);
int gb_dashboard_seat_open(struct gb_dashboard *dashboard, uint64_t *context);
int gb_dashboard_seat_close(struct gb_dashboard *dashboard, uint64_t context);
int gb_dashboard_stage(struct gb_dashboard *dashboard, struct gb_declarations *replacement,
                       const struct gb_file_scan *files);
int gb_dashboard_stage_residents(struct gb_dashboard *dashboard);
bool gb_dashboard_stage_unchanged(struct gb_dashboard *dashboard);
int gb_dashboard_publish(struct gb_dashboard *dashboard, struct gb_scope_change *change);
int gb_dashboard_discard(struct gb_dashboard *dashboard);
int gb_dashboard_stage_context(struct gb_dashboard *dashboard, uint64_t output_context);
void gb_dashboard_reset_stage_contexts(struct gb_dashboard *dashboard);
int gb_dashboard_candidate_ready(struct gb_dashboard *dashboard, uint32_t *source);
int gb_dashboard_output_close(struct gb_dashboard *dashboard, uint64_t context);
int gb_dashboard_view_create(struct gb_dashboard_view **out, struct gb_dashboard *dashboard,
                             uint64_t output_context, const struct gb_output_effective *effective,
                             void (*notify)(void *), void *owner);
int gb_dashboard_view_set_seat(struct gb_dashboard_view *view, uint64_t seat_context);
uint64_t gb_dashboard_view_seat(const struct gb_dashboard_view *view);
int gb_dashboard_view_scroll(struct gb_dashboard_view *view, uint64_t view_node, double scroll_x,
                             double scroll_y);
int gb_dashboard_view_follower_target(struct gb_dashboard_view *view, uint64_t follower_view,
                                      uint64_t target_view);
int gb_dashboard_view_pointer_state(struct gb_dashboard_view *view, uint64_t hovered_identity,
                                    uint64_t active_identity);
int gb_dashboard_view_progress(struct gb_dashboard_view *view, uint32_t steps);
int gb_dashboard_popup_view_create(struct gb_dashboard_view **out, struct gb_dashboard_view *parent,
                                   const struct gb_output_effective *effective,
                                   struct gb_view_row row, void (*notify)(void *), void *owner);
int gb_dashboard_popup_view_create_seat(struct gb_dashboard_view **out,
                                        struct gb_dashboard_view *parent, uint64_t seat_context,
                                        const struct gb_output_effective *effective,
                                        struct gb_view_row row, void (*notify)(void *),
                                        void *owner);
typedef int (*gb_dashboard_provider_emit)(struct gb_inspect_builder *builder,
                                          const struct gb_inspect_provider_entry *entry);
int gb_dashboard_inspect_providers(struct gb_dashboard *dashboard, gb_dashboard_provider_emit emit,
                                   struct gb_inspect_builder *builder, uint32_t *active_count);
int gb_dashboard_poll_clipboard(struct gb_dashboard *dashboard, uint64_t *last_stamp,
                                uint8_t **out_bytes, uint32_t *out_length);
/* Candidate-source readiness. 2 requests fresh leases for this view. */
int gb_dashboard_view_admission(const struct gb_dashboard_view *view, uint32_t *source);
bool gb_dashboard_view_continues(const struct gb_dashboard_view *view,
                                 const struct gb_declarations *active);
struct gb_presentation_snapshot *gb_dashboard_view_capture(struct gb_dashboard_view *view);
struct gb_style_error gb_dashboard_view_error(const struct gb_dashboard_view *view);
int gb_dashboard_view_destroy(struct gb_dashboard_view **view);
/* One view currently owns one fresh surface lifetime. Feed completed callback
 * counts at notification time; never copy a retired surface's counter into a
 * replacement. Availability is permission to prepare another sample, separate
 * from the frontend's stricter conditions for an idle callback-only commit. */
int gb_dashboard_view_output(struct gb_dashboard_view *view, uint64_t frames, bool available);
int gb_dashboard_view_retry(struct gb_dashboard_view *view);
/* Coalesced frontend work, carrying the owner supplied to view_create. Recheck
 * the view immediately before asking its surface for a hint. */
int gb_dashboard_probe(struct gb_dashboard *dashboard, void **owner, uint64_t *after);
int gb_dashboard_view_probe(struct gb_dashboard_view *view);
/* One action consumer owns result draining. Registration is native owner-thread
 * only; callback enqueues work and performs no reentrant dashboard mutation. */
int gb_dashboard_observe_actions(struct gb_dashboard *dashboard, void (*notify)(void *, uint64_t),
                                 void *owner);
int gb_dashboard_action_submit(struct gb_dashboard *dashboard,
                               const struct gb_view_snapshot *snapshot, uint64_t node,
                               uint32_t action, const struct gb_action *image,
                               struct gb_scope_action *out);
int gb_dashboard_action_next(struct gb_dashboard *dashboard, uint64_t instance,
                             struct gb_action_handle *handle, struct gb_action_result *result);
int gb_dashboard_progress(struct gb_dashboard *dashboard);
int gb_dashboard_dispatch(struct gb_dashboard *dashboard, const struct gb_io_event *event);
int gb_dashboard_wait_deadline(struct gb_dashboard *dashboard, uint64_t upper, uint64_t *deadline);
int gb_dashboard_stop(struct gb_dashboard *dashboard);
bool gb_dashboard_closed(struct gb_dashboard *dashboard);
uint64_t gb_dashboard_quiesce_deadline(const struct gb_dashboard *dashboard);
int gb_dashboard_destroy(struct gb_dashboard **dashboard);
#endif
