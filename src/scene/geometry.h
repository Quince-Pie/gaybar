#ifndef GAYBAR_SCENE_GEOMETRY_H
#define GAYBAR_SCENE_GEOMETRY_H
#include "budget.h"
#include "layout.h"
#include "layout_input.h"
#include "protocol/scale.h"
#ifdef __cplusplus
extern "C" {
#endif
struct gb_geometry_state;
struct gb_geometry_frame;
struct gb_geometry_query {
    const struct gb_geometry_state *owner;
    uint64_t serial, node, source;
    double width, height; /* Content constraints; +infinity is unconstrained. */
};
struct gb_geometry_measurement {
    struct gb_box_content content[2]; /* Intrinsic min/preferred/max at these constraints. */
    double baseline[2]; /* Content-coordinate baseline/anchor in each physical axis. */
};
enum { GB_GEOMETRY_HIDDEN = 1 };
struct gb_geometry_box {
    double x, y, width, height;
    double padding[4];
    uint64_t flags;
};
/* Published, pointer-free coordinates. meta bit 0 is HIDDEN; its remaining
 * bits are a one-based padding-array index, with zero denoting zero padding.
 * Hidden records have zero coordinates and meta == HIDDEN. These invariants
 * hold at publication, independently of any later consumer. */
struct gb_geometry_record {
    double x, y, width, height;
    uint64_t meta;
};
static_assert(sizeof(struct gb_geometry_record) == 40);
struct gb_geometry_storage {
    const struct gb_geometry_record *boxes;
    const double (*padding)[4];
    uint64_t count, padding_count;
};
struct gb_geometry_error {
    int error;
    uint64_t node, source;
};
/* One native owner-thread executor over immutable prepared input. Row/column
 * policies are implemented here; unsupported container kinds fail explicitly.
 * The native input lease is retained. budget includes state, reusable workspace,
 * per-pass memoization and all retained frames sharing this state, excluding
 * input resources and allocator bookkeeping. No native recursion or fixed depth
 * limit. Measurements must refer to one immutable content generation per pass. */
int gb_geometry_state_create(struct gb_geometry_state **out, const struct gb_layout_input *input,
                             size_t budget);
/* Start a complete candidate at raster scale `scale` (canonical N/120 or binary64).
 * When `input` is non-null, reconciles the persistent retained struct gb_layout_ctx
 * against `input` by stable source_id (preserving sibling firewall watermarks,
 * hysteresis variants, PWL knot plans, and active followers across topology/property
 * revisions); when `input` is null, reuses the state's currently bound input.
 * Root auto dimensions fill the supplied viewport; explicit preferences/bounds are
 * honored. `width` and/or `height` may be NAN to measure an indefinite dimension.
 * Existing published frames survive failure/cancel. */
int gb_geometry_begin(struct gb_geometry_state *state, const struct gb_layout_input *input,
                      double width, double height, gb_raster_scale scale);
/* Query intrinsic content size (min/pref/HFW) of `node` (0 = root) at `avail_w`
 * (<= 0 or NAN = unconstrained) without disturbing live firewall watermarks or
 * active follower state. */
int gb_geometry_measure_intrinsic(struct gb_geometry_state *state, uint64_t node, double avail_w,
                                  struct gb_layout_intrinsic_size *out_size);
/* O(1) lookup of current box index and persistent layout handle by stable source_id. */
bool gb_geometry_state_find_source(const struct gb_geometry_state *state, uint64_t source_id,
                                   uint64_t *out_box_idx, gb_layout_node_id *out_layout_id);
/* Direct O(1) incremental patches on the retained struct gb_layout_ctx (valid when
 * quiescent after a native layout solve). Commit with gb_geometry_commit_patches(). */
int gb_geometry_patch_paint_dirty(struct gb_geometry_state *state, uint64_t source_id);
int gb_geometry_patch_leaf_invalidate(struct gb_geometry_state *state, uint64_t source_id,
                                      const struct gb_geometry_measurement *measurement);
int gb_geometry_patch_text_metrics(struct gb_geometry_state *state, uint64_t source_id,
                                   uint16_t glyphs, int32_t pref_w_lpx);
int gb_geometry_patch_pref_size(struct gb_geometry_state *state, uint64_t source_id,
                                int32_t pref_w_lpx, int32_t pref_h_lpx, bool adjust_first_variant);
int gb_geometry_patch_scroll(struct gb_geometry_state *state, uint64_t source_id, double scroll_x,
                             double scroll_y);
int gb_geometry_patch_visible(struct gb_geometry_state *state, uint64_t source_id, bool visible);
/* Solve pending incremental patches with gb_layout_solve_incremental_scale(...)
 * without rebuilding all N nodes, publishing a new immutable gb_geometry_frame. */
int gb_geometry_commit_patches(struct gb_geometry_state *state, double width, double height,
                               gb_raster_scale scale);
struct gb_layout_frame_stats gb_geometry_state_last_stats(const struct gb_geometry_state *state);
/* Persistent O(1) sp120 subpixel follower lifecycle (0 layout solves at 240 Hz;
 * bindings survive live cross-revision topology reconciliation by source_id). */
int gb_geometry_reserve_followers(struct gb_geometry_state *state, uint32_t count);
int32_t gb_geometry_attach_follower(struct gb_geometry_state *state, uint64_t target_source_id,
                                    uint32_t tau_usec);
/* Scene images name an exact box, including boxes sharing a source identity. */
int32_t gb_geometry_attach_box_follower(struct gb_geometry_state *state, uint64_t target_box,
                                        uint32_t tau_usec, const struct gb_layout_log_box *origin);
int gb_geometry_set_box_follower(struct gb_geometry_state *s, int32_t id, uint64_t target,
                                 uint32_t tau);
int gb_geometry_retarget_follower(struct gb_geometry_state *state, int32_t follower_id,
                                  uint64_t new_target_source_id);
int gb_geometry_detach_follower(struct gb_geometry_state *state, int32_t follower_id);
int gb_geometry_step_followers(struct gb_geometry_state *state, uint32_t dt_usec,
                               gb_raster_scale scale, struct gb_layout_damage_rect *out_damage,
                               size_t max_damage, size_t *out_count);
bool gb_geometry_followers_animating(const struct gb_geometry_state *state);
bool gb_geometry_get_follower_boxes(const struct gb_geometry_state *state, int32_t follower_id,
                                    struct gb_layout_log_box *out_sp120,
                                    struct gb_layout_phys_box *out_phys);
/* 0 = work budget exhausted, 1 = pending leaf query, 2 = complete publication,
 * negative = candidate failure. Steps bound state transitions, not allocation,
 * a whole line's allocator or the leaf library's own execution time. */
int gb_geometry_progress(struct gb_geometry_state *state, uint32_t steps,
                         struct gb_geometry_query *query);
int gb_geometry_answer(struct gb_geometry_state *state, const struct gb_geometry_query *query,
                       const struct gb_geometry_measurement *measurement);
int gb_geometry_reject(struct gb_geometry_state *state, const struct gb_geometry_query *query,
                       int error);
void gb_geometry_cancel(struct gb_geometry_state *state);
void gb_geometry_state_destroy(struct gb_geometry_state **state);
struct gb_geometry_error gb_geometry_state_error(const struct gb_geometry_state *state);
size_t gb_geometry_allocation(const struct gb_geometry_state *state);
/* Owner-thread aggregate admission: changing a quiescent state's ceiling may
 * not revoke already retained storage. Frames can outlive a destroyed executor;
 * their allocation reports the shared memory owner, not just record payload. */
int gb_geometry_set_budget(struct gb_geometry_state *state, size_t budget);
/* Set/clear only while quiescent. Allocations can ask this borrowed callback to
 * grow the quota without replaying completed work. Clear before its owner dies. */
int gb_geometry_set_reclaimer(struct gb_geometry_state *state,
                              const struct gb_workspace_reclaimer *reclaimer);
size_t gb_geometry_frame_allocation(const struct gb_geometry_frame *frame);
bool gb_geometry_owns_frame(const struct gb_geometry_state *state,
                            const struct gb_geometry_frame *frame);
size_t gb_geometry_peak_allocation(const struct gb_geometry_state *state);
uint64_t gb_geometry_queries(const struct gb_geometry_state *state);
uint64_t gb_geometry_cache_hits(const struct gb_geometry_state *state);
struct gb_geometry_frame *gb_geometry_snapshot(struct gb_geometry_state *state);
void gb_geometry_frame_acquire(struct gb_geometry_frame *frame);
void gb_geometry_frame_release(struct gb_geometry_frame *frame);
uint64_t gb_geometry_frame_count(const struct gb_geometry_frame *frame);
/* Original logical target, independent of the root's own preferences/margins. */
void gb_geometry_frame_viewport(const struct gb_geometry_frame *frame, double extent[2]);
/* Immutable borrowed spans; retain frame while consuming them. */
struct gb_geometry_storage gb_geometry_frame_storage(const struct gb_geometry_frame *frame);
/* Exact conservative equality of coordinates, padding, visibility, source
 * indexes and viewport; excludes styles/content that do not change them. */
bool gb_geometry_frame_same_coordinates(const struct gb_geometry_frame *a,
                                        const struct gb_geometry_frame *b);
const struct gb_layout_input *gb_geometry_frame_input(const struct gb_geometry_frame *frame);
int gb_geometry_frame_box(const struct gb_geometry_frame *frame, uint64_t node,
                          struct gb_geometry_box *box);
enum { GB_SCROLL_AXIS_X = 1u, GB_SCROLL_AXIS_Y = 2u };
struct gb_geometry_scroll {
    uint64_t node;
    double max_x, max_y;
    uint32_t axes, pad;
};
uint64_t gb_geometry_frame_scroll_count(const struct gb_geometry_frame *frame);
const struct gb_geometry_scroll *gb_geometry_frame_scrolls(const struct gb_geometry_frame *frame);
int gb_geometry_frame_scroll(const struct gb_geometry_frame *frame, uint64_t node,
                             struct gb_geometry_scroll *out);
/* Canonical snapped physical and sp120 dual-coordinate outputs. */
bool gb_geometry_frame_has_phys(const struct gb_geometry_frame *frame);
gb_raster_scale gb_geometry_frame_scale(const struct gb_geometry_frame *frame);
struct gb_layout_phys_box gb_geometry_frame_phys(const struct gb_geometry_frame *frame,
                                                 uint64_t node);
struct gb_layout_phys_box gb_geometry_frame_clip(const struct gb_geometry_frame *frame,
                                                 uint64_t node);
int32_t gb_geometry_frame_baseline_py(const struct gb_geometry_frame *frame, uint64_t node);
struct gb_layout_log_box gb_geometry_frame_sp120(const struct gb_geometry_frame *frame,
                                                 uint64_t node);
const struct gb_layout_damage_rect *gb_geometry_frame_damage(const struct gb_geometry_frame *frame,
                                                             size_t *count, bool *valid);
uint8_t gb_geometry_frame_active_variant(const struct gb_geometry_frame *frame, uint64_t node);
bool gb_geometry_frame_sp120_by_source(const struct gb_geometry_frame *frame, uint64_t source_id,
                                       struct gb_layout_log_box *out_box);
#ifdef __cplusplus
}
#endif
#endif
