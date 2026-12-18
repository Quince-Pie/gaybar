#ifndef GAYBAR_SCENE_PRESENTATION_H
#define GAYBAR_SCENE_PRESENTATION_H
#include "box_tree.h"
#include "image.h"
#include "protocol/caret.h"
#include "text_target.h"
#ifdef __cplusplus
extern "C" {
#endif
struct gb_presentation_program;
struct gb_presentation_state;
struct gb_presentation_snapshot;
struct gb_provider_cursor {
    uint32_t row, column;
};
struct gb_provider_model_options {
    uint64_t row_id;
    bool has_row_id;
    float font_size;   /* <= 0 defaults to 13.0f */
    float cell_width;  /* <= 0 defaults to 0.6f * font_size */
    float line_height; /* <= 0 defaults to ceil(font_size * 1.38f) */
    uint32_t columns;  /* 0 = auto from spans */
    uint32_t rows;     /* 0 = auto from spans */
    bool has_cursor;
    uint32_t cursor_row;
    uint32_t cursor_col;
};
/* Cold preparation of the complete supported style/view domains. Captures
 * stable box/font pointers and computed visual/semantic profiles; image
 * serialization never reads a mutable style-engine directory. Unknown
 * properties/kinds fail explicitly. The supplied snapshot and tree must have
 * the same topology. */
int gb_presentation_program_create(struct gb_presentation_program **out, struct gb_box_tree *tree,
                                   const struct gb_view_snapshot *snapshot, size_t budget,
                                   struct gb_style_error *error);
void gb_presentation_program_acquire(struct gb_presentation_program *program);
void gb_presentation_program_release(struct gb_presentation_program *program);
size_t gb_presentation_program_allocation(const struct gb_presentation_program *program);
int gb_presentation_state_create(struct gb_presentation_state **out,
                                 struct gb_presentation_program *program,
                                 struct gb_epoch_allocator *epochs,
                                 struct gb_text_budget *text_budget, uint32_t output_bytes,
                                 size_t metadata_budget);
int gb_presentation_begin(struct gb_presentation_state *state, struct gb_view_snapshot *snapshot);
int gb_presentation_progress(struct gb_presentation_state *state, uint32_t steps);
bool gb_presentation_busy(const struct gb_presentation_state *state);
void gb_presentation_cancel(struct gb_presentation_state *state);
void gb_presentation_state_destroy(struct gb_presentation_state **state);
size_t gb_presentation_allocation(const struct gb_presentation_state *state);
struct gb_style_error gb_presentation_error(const struct gb_presentation_state *state);
struct gb_presentation_snapshot *gb_presentation_capture(struct gb_presentation_state *state);
void gb_presentation_snapshot_acquire(struct gb_presentation_snapshot *snapshot);
void gb_presentation_snapshot_release(struct gb_presentation_snapshot *snapshot);
uint64_t gb_presentation_revision(const struct gb_presentation_snapshot *snapshot);
struct gb_text_anchor gb_presentation_anchor(const struct gb_presentation_snapshot *snapshot);
uint64_t gb_presentation_edit_node(const struct gb_presentation_snapshot *snapshot);
struct gb_text_target gb_presentation_text_target(const struct gb_presentation_snapshot *snapshot,
                                                  uint64_t *owner);
uint64_t gb_presentation_semantic_revision(const struct gb_presentation_snapshot *snapshot);
/* O(1) lookup from retained view-node identity (0 = none) to view-topology
 * ordinal, or UINT64_MAX when absent. */
uint64_t gb_presentation_source_identity(const struct gb_presentation_snapshot *snapshot,
                                         uint64_t source);
uint64_t gb_presentation_find_view(const struct gb_presentation_snapshot *snapshot,
                                   uint64_t identity);
/* Count of physical box nodes carrying a non-empty semantic role,
 * accessibility_id, or label. Matches gb_scene_image_semantic_count() without
 * allocating or sealing a GSI4 memfd. */
uint64_t gb_presentation_semantic_count(const struct gb_presentation_snapshot *snapshot);
/* Extract all semantic nodes in box-tree preorder into out[0..capacity-1],
 * writing the total semantic count to *out_count when non-null. Borrowed
 * accessibility_id/label slices remain valid for the lifetime of snapshot.
 * Returns 0 on success, -EINVAL on bad arguments, or -ENOSPC if capacity is
 * smaller than the semantic count. */
int gb_presentation_snapshot_extract_semantics(const struct gb_presentation_snapshot *snapshot,
                                               struct gb_semantic_node *out, uint64_t capacity,
                                               uint64_t *out_count);
struct gb_view_snapshot *gb_presentation_input(const struct gb_presentation_snapshot *snapshot);
uint64_t gb_presentation_box_count(const struct gb_presentation_snapshot *snapshot);
uint64_t gb_presentation_source_count(const struct gb_presentation_snapshot *snapshot);
uint64_t gb_presentation_action_box(const struct gb_presentation_snapshot *snapshot, uint64_t node);
uint64_t gb_presentation_pixel_count(const struct gb_presentation_snapshot *snapshot);
int gb_presentation_pixel(const struct gb_presentation_snapshot *snapshot, uint64_t index,
                          struct gb_image_run *run);
/* Bind or replace a static pixel asset on an unbound GB_VIEW_IMAGE view node.
 * State must be idle. Updates the published snapshot revision atomically if one
 * already exists, or stages the asset for the initial presentation pass. */
int gb_presentation_bind_static_image(struct gb_presentation_state *state, uint64_t view_node,
                                      struct gb_pixel_asset *asset);
/* Validate and attach a pointer-free GWP1 custom Wasm widget subtree to a
 * GB_VIEW_PROVIDER view node. Malformed, cyclic, or over-budget blobs fail
 * atomically without altering any published presentation snapshot. */
int gb_presentation_set_provider_subtree(struct gb_presentation_state *state, uint64_t view_node,
                                         struct gb_bytes subtree);
/* Decode or synthesize a validated GWP1 subtree from a GBM2 model:
 * - Hex-encoded `gwp1` or `subtree` text column (optional `gwp1:` / `0x` prefix).
 * - Terminal `console_spans` table (`row`, `start_col`, `end_col`, `text`, `fg`,
 *   `bg`, `bold`, `italic`, `underline`, `dim`, `inverse`, `selected`, `has_bg`)
 *   into a cell-aligned, pixel-snapped zero-seam GWP1 subtree.
 * Caller frees *out_data with free(). On error *out_data is nullptr. */
int gb_provider_subtree_from_model(const struct gb_model *model,
                                   const struct gb_provider_model_options *options,
                                   uint8_t **out_data, uint32_t *out_length);
int gb_presentation_set_provider_model(struct gb_presentation_state *state, uint64_t view_node,
                                       const struct gb_model *model,
                                       const struct gb_provider_cursor *cursor);
enum gb_provider_update_kind {
    GB_PROVIDER_MODEL_REPLACE,
    GB_PROVIDER_CURSOR_MOVE,
    GB_PROVIDER_MODEL_RETRY
};
struct gb_provider_update {
    bool retryable;
    size_t applied;
    uint64_t rejected_view;
};
/* All views consume the same immutable table and cursor. Equal projections share
 * a blob. Cursor motion requires the same successfully installed model and epoch.
 * A failed projection preserves that view and leaves other views eligible. */
int gb_presentation_set_provider_models(struct gb_presentation_state *state, const uint64_t *views,
                                        size_t count, const struct gb_model *model,
                                        const struct gb_provider_cursor *cursor,
                                        enum gb_provider_update_kind kind,
                                        struct gb_provider_update *result);
int gb_presentation_set_scroll(struct gb_presentation_state *state, uint64_t view_node,
                               double scroll_x, double scroll_y);
int gb_presentation_get_scroll(const struct gb_presentation_snapshot *snapshot, uint64_t view_node,
                               double *scroll_x, double *scroll_y);
/* Designate or clear (target_view == UINT64_MAX) an explicit target for a
 * follower = true box. Returns 1 when changed, 0 when unchanged, or < 0 on
 * error (-EINVAL, -EBUSY, -ENOENT). */
int gb_presentation_set_follower_target(struct gb_presentation_state *state, uint64_t follower_view,
                                        uint64_t target_view);
int gb_presentation_get_follower_target(const struct gb_presentation_snapshot *snapshot,
                                        uint64_t follower_view, uint64_t *out_target_view);
/* Update hovered and active leaf view-node identities (0 = none). Resolves each
 * identity and its ancestor chain against compiled style.hover / style.active
 * overrides and follower sibling targets. Returns 1 when any node's effective
 * visual or follower state changed (marking state dirty), 0 when unchanged, or
 * < 0 on error. */
int gb_presentation_set_pointer_state(struct gb_presentation_state *state,
                                      uint64_t hovered_identity, uint64_t active_identity);
/* Return true iff old_snapshot -> new_snapshot is eligible for inline GSP2
 * incremental patching (identical gb_presentation_program, strictly increasing
 * visual revision, and unchanged pixel assets and GWP1 provider subtrees). */
bool gb_presentation_patch_eligible(const struct gb_presentation_snapshot *old_snapshot,
                                    const struct gb_presentation_snapshot *new_snapshot);
/* Encode a same-topology GSP2 incremental patch from old_snapshot to
 * new_snapshot for scene into out[0..capacity-1], writing total bytes to
 * *out_length. Returns 0 on success, -EXDEV if not patch-eligible (caller falls
 * back to full GSL1), -ENOSPC if capacity is too small, -EILSEQ on invalid
 * UTF-8, or -EINVAL/-EOVERFLOW. */
int gb_presentation_encode_patch(const struct gb_presentation_snapshot *old_snapshot,
                                 const struct gb_presentation_snapshot *new_snapshot,
                                 uint64_t scene, uint8_t *out, uint32_t capacity,
                                 uint32_t *out_length);
struct gb_scene_image_source
gb_presentation_image_source(struct gb_presentation_snapshot *snapshot);
#ifdef __cplusplus
}
#endif
#endif
