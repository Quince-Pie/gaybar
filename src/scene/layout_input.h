#ifndef GAYBAR_SCENE_LAYOUT_INPUT_H
#define GAYBAR_SCENE_LAYOUT_INPUT_H
#include "box.h"
#include "kind.h"
#ifdef __cplusplus
extern "C" {
#endif
enum { GB_LAYOUT_KIND_MASK = 15, GB_LAYOUT_DIRECT_CHILDREN = 128 };
/* Borrowed native view of a completely prepared hierarchy. Arrays have count
 * entries, except offsets has count+1 and children count-1 for explicit ranges.
 * For implicit topology, offsets stores arities and children stores subtree
 * extents. Sources/profile indexes are local to owner. Parent distances are
 * zero only for the root. All references, ranges and direct-span facts have
 * already been established by the producer; this is not an untrusted decoder.
 * The owner supplies immutable styles and lease operations, never wire pointers.
 * These callbacks must not re-enter the executor using this input. */
struct gb_layout_input {
    uint64_t count;
    const void *sources, *parents, *offsets, *children, *profiles;
    const uint8_t *kinds;
    void *owner;
    const struct gb_box_style *(*style)(const void *owner, uint64_t profile);
    void (*acquire)(void *owner);
    void (*release)(void *owner);
    bool wide, implicit;
};
struct gb_layout_node {
    uint64_t source, parent, children;
    const struct gb_box_style *style;
    enum gb_view_kind kind;
    bool direct;
};
struct gb_layout_children {
    uint64_t at, end;
    bool direct;
};
int gb_layout_input_node(const struct gb_layout_input *input, uint64_t index,
                         struct gb_layout_node *node);
void gb_layout_input_children(const struct gb_layout_input *input, uint64_t index,
                              const struct gb_layout_node *node, struct gb_layout_children *cursor);
uint64_t gb_layout_input_next(const struct gb_layout_input *input,
                              struct gb_layout_children *cursor);
#ifdef __cplusplus
}
#endif
#endif
