#ifndef GAYBAR_SCENE_BOX_TREE_H
#define GAYBAR_SCENE_BOX_TREE_H
#include "layout_input.h"
#include "styles.h"
struct gb_box_tree;
struct gb_box_node {
    uint64_t view, parent, children, profile; /* parent == UINT64_MAX at the root. */
    enum gb_view_kind kind;
    bool direct_children; /* Child ordinal k is box + 1 + k when true. */
};
struct gb_box_children {
    const struct gb_box_tree *tree;
    uint64_t at, end;
};
/* Prepared physical box topology. References alias their concrete root; inner
 * repeats expand directly into their surrounding container. An outermost repeat
 * supplies a row root for the output. Inner repeats may carry typography/tokens,
 * but box declarations require an explicit wrapper and are diagnosed here.
 * No model payload is retained. The sheet and complete original view identities
 * remain available for binding, action, diagnostics and later domain validation.
 *
 * Preparation consumes existing preorder/reduction schedules and constructs
 * compact child ranges directly. It exports complete parent/child/reduction and
 * view-owner relationships before geometry runs. All container kinds survive;
 * this does not claim to implement their layout/paint policies. budget counts
 * the new artifact's owned capacity, excluding old retained artifacts and the
 * shared sheet/topology; their aggregate admission belongs to the scene owner.
 * Failure preserves *tree. Success releases the replaced reference. */
int gb_box_tree_prepare(struct gb_style_sheet *sheet, size_t budget, struct gb_box_tree **tree,
                        struct gb_style_error *error);
void gb_box_tree_acquire(struct gb_box_tree *tree);
void gb_box_tree_release(struct gb_box_tree *tree);
size_t gb_box_tree_allocation(const struct gb_box_tree *tree);
uint64_t gb_box_tree_count(const struct gb_box_tree *tree);
const struct gb_style_sheet *gb_box_tree_styles(const struct gb_box_tree *tree);
int gb_box_tree_node(const struct gb_box_tree *tree, uint64_t box, struct gb_box_node *node);
/* Invalid indexes return UINT64_MAX. Transparent repeat owners are their nearest
 * physical ancestor; reference owners alias their referenced root or fragment. */
uint64_t gb_box_tree_owner(const struct gb_box_tree *tree, uint64_t view);
uint64_t gb_box_tree_child(const struct gb_box_tree *tree, uint64_t box, uint64_t ordinal);
uint64_t gb_box_tree_reduction(const struct gb_box_tree *tree, uint64_t ordinal);
/* Borrowed iterator for sequential consumers. No child-list reconstruction or
 * per-consumer allocation; the tree must outlive the cursor. */
int gb_box_tree_children(const struct gb_box_tree *tree, uint64_t box,
                         struct gb_box_children *cursor);
uint64_t gb_box_tree_next_child(struct gb_box_children *cursor);
/* Export already prepared storage to the renderer-side executor. The borrowed
 * view can retain its owner through its lease callbacks. */
int gb_box_tree_input(struct gb_box_tree *tree, struct gb_layout_input *input);
#endif
