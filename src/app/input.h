#ifndef GAYBAR_APP_INPUT_H
#define GAYBAR_APP_INPUT_H
#include "dashboard.h"
#include "keyboard/seat.h"
#include "scene/hit.h"
#include "wayland/pointer.h"
struct gb_input;
struct gb_input_snapshot;
struct gb_sp120_rect;
struct gb_popup_ticket;
struct gb_action_image;
struct gb_popup_launch {
    const struct gb_view_program *program;
    struct gb_input_snapshot *snapshot;
    uint64_t surface, seat, identity, ordinal, opened_view;
    struct gb_view_row row;
    struct gb_popup_policy policy;
    int32_t pointer_x, pointer_y;
    uint32_t action, view;
};
typedef int (*gb_popup_handler)(void *, struct gb_popup_launch *, struct gb_popup_ticket **);
void gb_input_popups(struct gb_input *, gb_popup_handler, void *owner);
typedef void (*gb_popup_lifecycle_fn)(void *owner, uint64_t id, bool by_surface, int outcome);
void gb_input_popup_lifecycle(struct gb_input *input, gb_popup_lifecycle_fn handler, void *owner);
int gb_input_prepare_close(struct gb_input *input, struct gb_input_snapshot *snapshot,
                           uint64_t owner_node, uint32_t action,
                           struct gb_action_image **out_image);
void gb_input_submit_prepared(struct gb_input *input, struct gb_input_snapshot *snapshot,
                              uint64_t owner_node, uint32_t action, struct gb_action_image **image);
void gb_input_discard_prepared(struct gb_action_image **image);
int gb_input_popup_open_while(const struct gb_presentation_snapshot *parent_presentation,
                              uint64_t identity, uint32_t popup_action, bool *out_open);
int gb_input_popup_ready_when(const struct gb_presentation_snapshot *parent_presentation,
                              uint64_t identity, uint32_t popup_action, bool *out_ready);
typedef int (*gb_scroll_handler)(void *owner, uint64_t surface, uint64_t view_node, double scroll_x,
                                 double scroll_y);
void gb_input_scrolls(struct gb_input *input, gb_scroll_handler handler, void *owner);
typedef int (*gb_pointer_state_handler)(void *owner, uint64_t surface, uint64_t hovered_identity,
                                        uint64_t active_identity);
void gb_input_pointer_states(struct gb_input *input, gb_pointer_state_handler handler, void *owner);
/* Coordinates are in 24.8 design units, including over a surface without
 * semantic hits. A null position ends this surface's pointer interaction. */
struct gb_pointer_position {
    uint64_t device;
    int32_t x, y;
    bool primary;
};
typedef void (*gb_pointer_position_handler)(void *owner, uint64_t surface,
                                            const struct gb_pointer_position *position);
void gb_input_pointer_positions(struct gb_input *input, gb_pointer_position_handler handler,
                                void *owner);
void gb_input_refresh_position(struct gb_input *input, uint64_t surface);
void gb_input_surface_refreshed(struct gb_input *input, uint64_t surface,
                                struct gb_input_snapshot *snapshot);
int gb_input_popup_anchor(struct gb_input_snapshot *, struct gb_popup_launch *,
                          struct gb_sp120_rect *);
struct gb_input_stats {
    uint64_t submitted, completed, failed;
    uint64_t popups;
};
/* Borrows shell/dashboard until destroy. Metadata and argument-image budgets
 * are distinct; borrowed presentation/model/hit-image owners are excluded. */
int gb_input_create(struct gb_input **out, struct gb_shell *shell, struct gb_dashboard *dashboard,
                    size_t metadata_bytes, size_t argument_bytes);
int gb_input_progress(struct gb_input *input, uint32_t steps);
uint64_t gb_input_deadline(const struct gb_input *input);
void gb_input_stop(struct gb_input *input);
bool gb_input_closed(const struct gb_input *input);
int gb_input_destroy(struct gb_input **input);
struct gb_input_stats gb_input_stats(const struct gb_input *input);
int gb_input_key(void *input, const struct gb_key_event *event, const struct gb_key_result *result);
bool gb_input_same_key_target(void *previous, void *current, uint32_t keycode);
struct gb_text_target gb_input_text_target(void *snapshot);
/* Capture a coherent committed visual/semantic pair. References can outlive
 * the view and input manager. Source callback's owner is a pointer to the
 * view's current snapshot pointer; update it only outside Wayland dispatch. */
int gb_input_snapshot_create(struct gb_input *input, struct gb_presentation_snapshot *presentation,
                             struct gb_hit_image *hits, uint64_t content, uint64_t geometry,
                             struct gb_input_snapshot **out);
int gb_input_snapshot_refresh(struct gb_input_snapshot *old,
                              struct gb_presentation_snapshot *presentation,
                              struct gb_input_snapshot **out);
void gb_input_snapshot_acquire(void *snapshot);
void gb_input_snapshot_release(void *snapshot);
int gb_input_capture(void *owner, uint64_t content, uint64_t geometry,
                     struct gb_pointer_snapshot *snapshot);
int gb_input_snapshot_interactive_rects(const struct gb_input_snapshot *snapshot,
                                        struct gb_sp120_rect **out_rects, uint32_t *out_count);
int gb_input_resize(struct gb_input *input, struct gb_input_snapshot *snapshot, uint32_t width,
                    uint32_t height);
#endif
