#include "box_tree.h"
#include <errno.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>

enum { BOX_KIND_MASK = 15, BOX_DIRECT_CHILDREN = 128 };
static_assert((unsigned)GB_VIEW_PROVIDER <= BOX_KIND_MASK);
struct gb_box_tree {
    struct gb_style_sheet *sheet;
    size_t references, allocation;
    uint64_t count, views;
    void *data, *owners, *sources, *parents, *offsets, *children, *reduction, *profiles;
    uint8_t *kinds;
    bool wide;
};
static uint64_t read_index(const struct gb_box_tree *t, const void *array, uint64_t at)
{
    return t->wide ? ((const uint64_t *)array)[at] : ((const uint32_t *)array)[at];
}
static void write_index(const struct gb_box_tree *t, void *array, uint64_t at, uint64_t value)
{
    if (t->wide)
        ((uint64_t *)array)[at] = value;
    else
        ((uint32_t *)array)[at] = (uint32_t)value;
}
static int tree_fail(struct gb_style_error *error, int code, uint32_t usage, uint32_t value)
{
    if (error)
        *error = (struct gb_style_error){code, usage, value};
    return code;
}
static bool physical(enum gb_view_kind kind, uint64_t view, uint64_t root)
{
    return kind != GB_VIEW_REFERENCE && (kind != GB_VIEW_REPEAT || view == root);
}
static bool needs_wide(uint64_t views, uint64_t boxes, uint64_t profile)
{
    return views - 1 > UINT32_MAX || profile > UINT32_MAX || boxes > UINT32_MAX;
}
void gb_box_tree_acquire(struct gb_box_tree *t)
{
    if (t) {
        if (t->references == SIZE_MAX)
            abort();
        ++t->references;
    }
}
void gb_box_tree_release(struct gb_box_tree *t)
{
    if (!t || --t->references)
        return;
    gb_style_sheet_release(t->sheet);
    free_sized(t->data, t->allocation - sizeof(*t));
    free_sized(t, sizeof(*t));
}
int gb_box_tree_prepare(struct gb_style_sheet *sheet, size_t budget, struct gb_box_tree **out,
                        struct gb_style_error *error)
{
    if (error)
        *error = (struct gb_style_error){};
    if (!sheet || !out)
        return tree_fail(error, -EINVAL, GB_SCHEMA_NONE, GB_SCHEMA_NONE);
    if (*out && (*out)->sheet == sheet)
        return (*out)->allocation <= budget
                   ? 0
                   : tree_fail(error, -ENOSPC, GB_SCHEMA_NONE, GB_SCHEMA_NONE);
    const struct gb_view_topology *topology = gb_style_sheet_topology(sheet);
    const struct gb_view_node *views = gb_view_topology_nodes(topology);
    const uint64_t *reduction = gb_view_topology_reduction(topology);
    uint64_t count = gb_view_topology_count(topology), root = 0, boxes = 0, largest_profile = 0;
    if (!count)
        return tree_fail(error, -EPROTO, GB_SCHEMA_NONE, GB_SCHEMA_NONE);
    while (gb_view_node_kind(&views[root]) == GB_VIEW_REFERENCE)
        ++root;
    for (uint64_t i = 0; i < count; ++i) {
        enum gb_view_kind kind = gb_view_node_kind(&views[i]);
        if (physical(kind, i, root)) {
            ++boxes;
            uint64_t profile = gb_style_sheet_box_index(sheet, i);
            if (profile > largest_profile)
                largest_profile = profile;
        } else if (kind == GB_VIEW_REPEAT) {
            const struct gb_box_profile *p = gb_style_sheet_box(sheet, i);
            for (unsigned field = 0; field < GB_BOX_FIELD_COUNT; ++field)
                if (p->origins[field].usage != GB_SCHEMA_NONE)
                    return tree_fail(error, -EINVAL, p->origins[field].usage,
                                     p->origins[field].value);
        }
    }
    bool wide = needs_wide(count, boxes, largest_profile);
    size_t width = wide ? sizeof(uint64_t) : sizeof(uint32_t), words, data_bytes, allocation;
    if (ckd_mul(&words, boxes, 6) || ckd_add(&words, words, count) ||
        ckd_mul(&data_bytes, words, width) || ckd_add(&data_bytes, data_bytes, boxes) ||
        ckd_add(&allocation, data_bytes, sizeof(struct gb_box_tree)))
        return tree_fail(error, -EOVERFLOW, GB_SCHEMA_NONE, GB_SCHEMA_NONE);
    if (allocation > budget)
        return tree_fail(error, -ENOSPC, GB_SCHEMA_NONE, GB_SCHEMA_NONE);
    struct gb_box_tree *t = malloc(sizeof(*t));
    if (!t)
        return tree_fail(error, -ENOMEM, GB_SCHEMA_NONE, GB_SCHEMA_NONE);
    *t = (struct gb_box_tree){.sheet = sheet,
                              .references = 1,
                              .allocation = allocation,
                              .count = boxes,
                              .views = count,
                              .wide = wide};
    gb_style_sheet_acquire(sheet);
    t->data = calloc(1, data_bytes);
    if (!t->data) {
        gb_box_tree_release(t);
        return tree_fail(error, -ENOMEM, GB_SCHEMA_NONE, GB_SCHEMA_NONE);
    }
    uint8_t *next = t->data;
    t->owners = next;
    next += (size_t)count * width;
    t->sources = next;
    next += (size_t)boxes * width;
    t->parents = next;
    next += (size_t)boxes * width;
    t->offsets = next;
    next += (size_t)boxes * width;
    t->children = next;
    next += (size_t)boxes * width;
    t->reduction = next;
    next += (size_t)boxes * width;
    t->profiles = next;
    next += (size_t)boxes * width;
    t->kinds = next;
    uint64_t emitted = 0;
    for (uint64_t i = 0; i < count; ++i) {
        enum gb_view_kind kind = gb_view_node_kind(&views[i]);
        uint64_t parent =
            views[i].parent_distance ? read_index(t, t->owners, i - views[i].parent_distance) : 0;
        if (!physical(kind, i, root)) {
            write_index(t, t->owners, i, parent);
            continue;
        }
        uint64_t box = emitted++;
        write_index(t, t->sources, box, i);
        write_index(t, t->parents, box, box ? box - parent : 0);
        write_index(t, t->profiles, box, gb_style_sheet_box_index(sheet, i));
        t->kinds[box] =
            (uint8_t)((kind == GB_VIEW_REPEAT ? GB_VIEW_ROW : kind) | BOX_DIRECT_CHILDREN);
        /* Preorder plus subtree extents supplies sibling traversal directly.
         * offsets holds arities; children holds extents. */
        write_index(t, t->children, box, 1);
        if (box) {
            uint64_t ordinal = read_index(t, t->offsets, parent);
            if (box != parent + 1 + ordinal)
                t->kinds[parent] &= (uint8_t)~BOX_DIRECT_CHILDREN;
            write_index(t, t->offsets, parent, ordinal + 1);
        }
        write_index(t, t->owners, i, box);
        /* Each reference is backfilled once, as its one concrete child arrives.
         * References to inner repeat fragments retain the surrounding owner. */
        uint64_t source = i;
        while (views[source].parent_distance) {
            uint64_t p = source - views[source].parent_distance;
            if (gb_view_node_kind(&views[p]) != GB_VIEW_REFERENCE)
                break;
            write_index(t, t->owners, p, box);
            source = p;
        }
    }
    if (emitted != boxes)
        abort();
    uint64_t reduced = 0;
    for (uint64_t order = 0; order < count; ++order) {
        uint64_t view = reduction[order], box = read_index(t, t->owners, view);
        if (read_index(t, t->sources, box) == view) {
            write_index(t, t->reduction, reduced++, box);
            if (box) {
                uint64_t parent = box - read_index(t, t->parents, box);
                uint64_t extent =
                    read_index(t, t->children, parent) + read_index(t, t->children, box);
                if (extent > boxes)
                    abort();
                write_index(t, t->children, parent, extent);
            }
        }
    }
    if (reduced != boxes)
        abort();
    if (read_index(t, t->children, 0) != boxes)
        abort();
    struct gb_box_tree *old = *out;
    *out = t;
    gb_box_tree_release(old);
    return 0;
}
size_t gb_box_tree_allocation(const struct gb_box_tree *t)
{
    return t ? t->allocation : 0;
}
uint64_t gb_box_tree_count(const struct gb_box_tree *t)
{
    return t ? t->count : 0;
}
const struct gb_style_sheet *gb_box_tree_styles(const struct gb_box_tree *t)
{
    return t ? t->sheet : nullptr;
}
int gb_box_tree_node(const struct gb_box_tree *t, uint64_t box, struct gb_box_node *out)
{
    if (!t || !out || box >= t->count)
        return -EINVAL;
    *out = (struct gb_box_node){.view = read_index(t, t->sources, box),
                                .parent = box ? box - read_index(t, t->parents, box) : UINT64_MAX,
                                .children = read_index(t, t->offsets, box),
                                .profile = read_index(t, t->profiles, box),
                                .kind = (enum gb_view_kind)(t->kinds[box] & BOX_KIND_MASK),
                                .direct_children = (t->kinds[box] & BOX_DIRECT_CHILDREN) != 0};
    return 0;
}
uint64_t gb_box_tree_owner(const struct gb_box_tree *t, uint64_t view)
{
    return !t || view >= t->views ? UINT64_MAX : read_index(t, t->owners, view);
}
uint64_t gb_box_tree_child(const struct gb_box_tree *t, uint64_t box, uint64_t ordinal)
{
    if (!t || box >= t->count)
        return UINT64_MAX;
    if (ordinal >= read_index(t, t->offsets, box))
        return UINT64_MAX;
    if (t->kinds[box] & BOX_DIRECT_CHILDREN)
        return box + 1 + ordinal;
    uint64_t child = box + 1;
    for (uint64_t i = 0; i < ordinal; ++i)
        child += read_index(t, t->children, child);
    return child;
}
uint64_t gb_box_tree_reduction(const struct gb_box_tree *t, uint64_t ordinal)
{
    return !t || ordinal >= t->count ? UINT64_MAX : read_index(t, t->reduction, ordinal);
}
int gb_box_tree_children(const struct gb_box_tree *t, uint64_t box, struct gb_box_children *out)
{
    if (!t || !out || box >= t->count)
        return -EINVAL;
    if (t->kinds[box] & BOX_DIRECT_CHILDREN) {
        uint64_t count = read_index(t, t->offsets, box);
        /* No backing array is needed for an already established direct span. */
        *out = (struct gb_box_children){.at = box + 1, .end = box + 1 + count};
        return 0;
    }
    *out = (struct gb_box_children){
        .tree = t, .at = box + 1, .end = box + read_index(t, t->children, box)};
    return 0;
}
uint64_t gb_box_tree_next_child(struct gb_box_children *cursor)
{
    if (!cursor || cursor->at >= cursor->end)
        return UINT64_MAX;
    if (!cursor->tree)
        return cursor->at++;
    const struct gb_box_tree *t = cursor->tree;
    uint64_t child = cursor->at;
    cursor->at += read_index(t, t->children, child);
    return child;
}
static const struct gb_box_style *input_style(const void *owner, uint64_t profile)
{
    const struct gb_box_tree *tree = owner;
    const struct gb_box_profile *p = gb_style_sheet_box_at(tree->sheet, profile);
    return p ? &p->style : nullptr;
}
static void input_acquire(void *owner)
{
    gb_box_tree_acquire(owner);
}
static void input_release(void *owner)
{
    gb_box_tree_release(owner);
}
int gb_box_tree_input(struct gb_box_tree *tree, struct gb_layout_input *out)
{
    if (!tree || !out)
        return -EINVAL;
    *out = (struct gb_layout_input){.count = tree->count,
                                    .sources = tree->sources,
                                    .parents = tree->parents,
                                    .offsets = tree->offsets,
                                    .children = tree->children,
                                    .profiles = tree->profiles,
                                    .kinds = tree->kinds,
                                    .owner = tree,
                                    .style = input_style,
                                    .acquire = input_acquire,
                                    .release = input_release,
                                    .wide = tree->wide,
                                    .implicit = true};
    return 0;
}
