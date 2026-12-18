#include "view_private.h"
#include <errno.h>
#include <math.h>
#include <stdbit.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>

struct view_memory {
    size_t references, used, limit, peak;
};
enum { SOURCE_REPEAT = 1, SOURCE_ACTION = 2, SOURCE_WHEN = 4 };
struct action_row {
    uint64_t node, row;
};
struct popup_index {
    uint64_t count, capacity;
    uint32_t misses;
    bool wide, unordered;
    alignas(uint64_t) unsigned char ordinals[];
};
/* Leaf: key/owner and tagged action ID. Branch: child handles and split bit.
 * GBC's byte bound leaves the action tag bit free. Handles are index+1. */
struct action_route {
    uint64_t a, b;
    uint32_t meta;
};
struct route_segment {
    uint64_t at, root;
};
enum : uint32_t { ROUTE_LEAF = 1u << 31 };
static_assert(sizeof(struct action_route) == 24 &&
              (UINT32_MAX - GB_CONFIG_HEADER) / GB_CONFIG_NODE < ROUTE_LEAF);
struct gb_view_topology {
    size_t references;
    struct view_memory *memory;
    struct gb_view_node *nodes;
    uint64_t *reduction, *contents, *offsets, *consumers;
    uint8_t *repeated;
    struct action_row *action_rows;
    uint64_t action_count, action_capacity;
    struct action_route *routes;
    struct popup_index *popup_index;
    struct route_segment *segments;
    uint64_t route_count, route_capacity, segment_count, segment_capacity;
    uint64_t count, capacity, reduced, reduction_capacity, content_count, content_capacity, edges;
    uint32_t sources;
    bool has_actions;
};
struct gb_view_snapshot {
    size_t references;
    struct view_memory *memory;
    struct gb_view_program *program;
    struct gb_view_topology *topology;
    struct gb_binding_source *sources;
    uint64_t *owners;
    uint32_t *changes, change_count;
    uint64_t revision;
};
struct view_frame {
    uint64_t node, old_child, old_end, row, lookup;
    uint32_t definition, next, count;
    bool match_rows;
};
enum view_phase {
    VIEW_IDLE,
    VIEW_MEMBERSHIP,
    VIEW_BUILD,
    VIEW_COUNT,
    VIEW_ACTIONS,
    VIEW_PREFIX,
    VIEW_INDEX,
    VIEW_COMPARE
};
struct gb_view_state {
    struct view_memory *memory;
    struct gb_view_row root_row;
    uint32_t root_ordinal, published_ordinal;
    struct gb_view_program *program;
    struct gb_epoch_allocator *epochs;
    struct gb_view_snapshot *current, *candidate;
    struct view_frame *stack;
    uint64_t depth, stack_capacity, index_content;
    uint64_t *cursors;
    /* Active indexed repeats share a LIFO range of old subtree handles. */
    uint64_t *matches, match_count, match_capacity;
    const uint32_t *count_sources;
    uint32_t view, source, row, count_index, count_length, index_source;
    uint32_t action, action_end, action_source;
    enum view_phase action_return;
    uint64_t route_root, route_private, action_node, action_parent;
    uint64_t *route_parents;
    uint64_t route_depth, route_parent_capacity;
    bool action_leaf, popup_surface, when_rebuild;
    struct gb_view_error error;
    enum view_phase phase;
    bool started;
};
static_assert(SIZE_MAX >= UINT64_MAX);
static void memory_acquire(struct view_memory *m)
{
    if (m->references == SIZE_MAX)
        abort();
    ++m->references;
}
static void memory_release(struct view_memory *m)
{
    if (!--m->references) {
        if (m->used != sizeof(*m))
            abort();
        free_sized(m, sizeof(*m));
    }
}
static int allocate(struct view_memory *m, void **out, size_t count, size_t width, bool zero)
{
    size_t bytes;
    if (ckd_mul(&bytes, count, width))
        return -EOVERFLOW;
    if (bytes > m->limit - m->used)
        return -ENOSPC;
    void *p = bytes ? (zero ? calloc(count, width) : malloc(bytes)) : nullptr;
    if (bytes && !p)
        return -ENOMEM;
    m->used += bytes;
    if (m->used > m->peak)
        m->peak = m->used;
    *out = p;
    return 0;
}
static void release(struct view_memory *m, void *p, size_t bytes)
{
    if (p) {
        free_sized(p, bytes);
        m->used -= bytes;
    }
}
static int reserve(struct view_memory *m, void **data, uint64_t *capacity, uint64_t need,
                   size_t width)
{
    if (need <= *capacity)
        return 0;
    uint64_t next = *capacity ? *capacity : 16;
    while (next < need)
        if (ckd_mul(&next, next, 2)) {
            next = need;
            break;
        }
    size_t bytes, old = (size_t)*capacity * width;
    if (ckd_mul(&bytes, (size_t)next, width))
        return -EOVERFLOW;
    if (bytes - old > m->limit - m->used) {
        next = need;
        if (ckd_mul(&bytes, (size_t)next, width))
            return -EOVERFLOW;
        if (bytes - old > m->limit - m->used)
            return -ENOSPC;
    }
    void *p = realloc(*data, bytes);
    if (!p)
        return -ENOMEM;
    *data = p;
    *capacity = next;
    m->used += bytes - old;
    if (m->used > m->peak)
        m->peak = m->used;
    return 0;
}
uint32_t gb_view_node_definition(const struct gb_view_node *n)
{
    return n->tag & GB_VIEW_DEFINITION_MASK;
}
enum gb_view_kind gb_view_node_kind(const struct gb_view_node *n)
{
    return (enum gb_view_kind)((n->tag >> GB_VIEW_DEFINITION_BITS) & 15);
}
static bool is_row_root(const struct gb_view_node *n)
{
    return (n->tag & GB_VIEW_ROW_ROOT) != 0;
}
uint64_t gb_view_node_size(const struct gb_view_node *n)
{
    return view_container(gb_view_node_kind(n)) ? n->extent : 1;
}
#include "popup_anchors.h"
static void topology_release(struct gb_view_topology *t)
{
    if (!t || --t->references)
        return;
    struct view_memory *m = t->memory;
    release(m, t->nodes, (size_t)t->capacity * sizeof(*t->nodes));
    release(m, t->reduction, (size_t)t->reduction_capacity * sizeof(*t->reduction));
    release(m, t->contents, (size_t)t->content_capacity * sizeof(*t->contents));
    release(m, t->offsets, ((size_t)t->sources + 1) * sizeof(*t->offsets));
    release(m, t->consumers, (size_t)t->edges * sizeof(*t->consumers));
    release(m, t->repeated, t->sources);
    release(m, t->action_rows, (size_t)t->action_capacity * sizeof(*t->action_rows));
    release(m, t->routes, (size_t)t->route_capacity * sizeof(*t->routes));
    if (t->popup_index)
        release(m, t->popup_index, popup_storage(t->popup_index));
    release(m, t->segments, (size_t)t->segment_capacity * sizeof(*t->segments));
    release(m, t, sizeof(*t));
    memory_release(m);
}
void gb_view_topology_acquire(const struct gb_view_topology *topology)
{
    struct gb_view_topology *t = (struct gb_view_topology *)topology;
    if (t) {
        if (t->references == SIZE_MAX)
            abort();
        ++t->references;
    }
}
void gb_view_topology_release(const struct gb_view_topology *topology)
{
    topology_release((struct gb_view_topology *)topology);
}
void gb_view_snapshot_acquire(struct gb_view_snapshot *s)
{
    if (s) {
        if (s->references == SIZE_MAX)
            abort();
        ++s->references;
    }
}
void gb_view_snapshot_release(struct gb_view_snapshot *s)
{
    if (!s || --s->references)
        return;
    struct view_memory *m = s->memory;
    uint32_t count = s->program->source_count;
    if (s->sources)
        for (uint32_t i = 0; i < count; ++i)
            gb_model_release(s->sources[i].model);
    release(m, s->sources,
            (size_t)count * (sizeof(*s->sources) + sizeof(*s->owners) + sizeof(*s->changes)));
    topology_release(s->topology);
    gb_view_program_release(s->program);
    release(m, s, sizeof(*s));
    memory_release(m);
}
uint64_t gb_view_snapshot_revision(const struct gb_view_snapshot *s)
{
    return s ? s->revision : 0;
}
const struct gb_view_program *gb_view_snapshot_program(const struct gb_view_snapshot *s)
{
    return s ? s->program : nullptr;
}
const struct gb_binding_source *gb_view_snapshot_sources(const struct gb_view_snapshot *s)
{
    return s ? s->sources : nullptr;
}
uint64_t gb_view_snapshot_source_owner(const struct gb_view_snapshot *s, uint32_t source)
{
    return s && source < s->program->source_count ? s->owners[source] : 0;
}
const uint32_t *gb_view_snapshot_changes(const struct gb_view_snapshot *s, uint32_t *count)
{
    if (count)
        *count = s ? s->change_count : 0;
    return s ? s->changes : nullptr;
}
const struct gb_view_topology *gb_view_snapshot_topology(const struct gb_view_snapshot *s)
{
    return s ? s->topology : nullptr;
}
uint64_t gb_view_topology_count(const struct gb_view_topology *t)
{
    return t ? t->count : 0;
}
const struct gb_view_node *gb_view_topology_nodes(const struct gb_view_topology *t)
{
    return t ? t->nodes : nullptr;
}
const uint64_t *gb_view_topology_reduction(const struct gb_view_topology *t)
{
    return t ? t->reduction : nullptr;
}
const uint64_t *gb_view_topology_contents(const struct gb_view_topology *t, uint64_t *count)
{
    if (count)
        *count = t ? t->content_count : 0;
    return t ? t->contents : nullptr;
}
int gb_view_topology_consumers(const struct gb_view_topology *t, uint32_t source,
                               const uint64_t **nodes, uint64_t *count)
{
    if (!t || source >= t->sources || !nodes || !count)
        return -EINVAL;
    uint64_t first = t->offsets[source], end = t->offsets[source + 1];
    *nodes = first == end ? nullptr : t->consumers + first;
    *count = end - first;
    return 0;
}
bool gb_view_topology_repeats_source(const struct gb_view_topology *t, uint32_t source)
{
    return t && source < t->sources && (t->repeated[source] & SOURCE_REPEAT);
}
bool gb_view_topology_action_source(const struct gb_view_topology *t, uint32_t source)
{
    return t && source < t->sources && (t->repeated[source] & SOURCE_ACTION);
}
bool gb_view_topology_has_actions(const struct gb_view_topology *t)
{
    return t && t->has_actions;
}
static const struct action_route *route_find(const struct gb_view_topology *t, uint64_t root,
                                             uint64_t key)
{
    if (!root)
        return nullptr;
    for (;;) {
        const struct action_route *n = &t->routes[root - 1];
        if (n->meta & ROUTE_LEAF)
            return n->a == key ? n : nullptr;
        root = (key >> n->meta) & 1 ? n->b : n->a;
    }
}
int gb_view_snapshot_popup_node(const struct gb_view_snapshot *s, uint64_t identity, uint64_t *node)
{
    if (!s || !node || !identity)
        return -EINVAL;
    const struct gb_view_topology *t = s->topology;
    if (*node < t->count && t->nodes[*node].identity == identity) {
        const struct gb_decl_node *n = gb_declarations_node(
            s->program->declarations, gb_view_node_definition(&t->nodes[*node]));
        return n->flags & GB_NODE_POPUP_OWNER ? 0 : -ESTALE;
    }
    return popup_find(t, identity, node);
}
int gb_view_snapshot_match_action(const struct gb_view_snapshot *s, uint64_t node,
                                  enum gb_action_trigger trigger, uint32_t code, uint64_t *owner,
                                  uint32_t *action)
{
    if (!s || node >= s->topology->count || trigger > GB_TRIGGER_TEXT_COMMIT || !owner || !action)
        return -EINVAL;
    const struct gb_view_topology *t = s->topology;
    uint64_t low = 0, high = t->segment_count;
    while (low < high) {
        uint64_t middle = low + (high - low) / 2;
        if (t->segments[middle].at <= node)
            low = middle + 1;
        else
            high = middle;
    }
    if (!low)
        return 0;
    uint64_t root = t->segments[low - 1].root, prefix = (uint64_t)trigger << 32;
    const struct action_route *exact = route_find(t, root, prefix | code),
                              *any = code == UINT32_MAX ? nullptr
                                                        : route_find(t, root, prefix | UINT32_MAX);
    const struct action_route *found = !exact || (any && any->b > exact->b) ? any : exact;
    if (!found)
        return 0;
    *owner = found->b;
    *action = found->meta & ~ROUTE_LEAF;
    return 1;
}
static int route_segment(struct gb_view_state *s, uint64_t at, uint64_t root)
{
    struct gb_view_topology *t = s->candidate->topology;
    if (t->segment_count) {
        struct route_segment *last = &t->segments[t->segment_count - 1];
        if (last->at == at) {
            last->root = root;
            return 0;
        }
        if (last->root == root)
            return 0;
    } else if (!root)
        return 0;
    int r = reserve(s->memory, (void **)&t->segments, &t->segment_capacity, t->segment_count + 1,
                    sizeof(*t->segments));
    if (!r)
        t->segments[t->segment_count++] = (struct route_segment){at, root};
    return r;
}
static uint64_t route_write(struct gb_view_topology *t, uint64_t handle, uint64_t private_start,
                            struct action_route node)
{
    if (handle && handle - 1 >= private_start) {
        t->routes[handle - 1] = node;
        return handle;
    }
    t->routes[t->route_count++] = node;
    return t->route_count;
}
static int route_insert(struct gb_view_state *s, uint64_t key, uint32_t action, uint64_t owner,
                        uint64_t *root, uint64_t private_start)
{
    struct gb_view_topology *t = s->candidate->topology;
    uint64_t path[64], cursor = *root;
    unsigned depth = 0;
    while (cursor && !(t->routes[cursor - 1].meta & ROUTE_LEAF)) {
        if (depth == 64)
            return -EPROTO;
        path[depth++] = cursor;
        const struct action_route *n = &t->routes[cursor - 1];
        cursor = (key >> n->meta) & 1 ? n->b : n->a;
    }
    bool replacing = cursor && t->routes[cursor - 1].a == key;
    uint32_t split = 0;
    if (cursor && !replacing) {
        split = 63u - stdc_leading_zeros(key ^ t->routes[cursor - 1].a);
        unsigned prefix = 0;
        while (prefix < depth && t->routes[path[prefix] - 1].meta > split)
            ++prefix;
        if (prefix < depth)
            cursor = path[prefix];
        depth = prefix;
    }
    uint64_t needed = cursor && !replacing ? 2 : (!cursor || cursor - 1 < private_start);
    for (unsigned i = 0; i < depth; ++i)
        needed += path[i] - 1 < private_start;
    if (ckd_add(&needed, t->route_count, needed))
        return -EOVERFLOW;
    int r = reserve(s->memory, (void **)&t->routes, &t->route_capacity, needed, sizeof(*t->routes));
    if (r)
        return r;
    uint64_t child = route_write(t, replacing ? cursor : 0, private_start,
                                 (struct action_route){key, owner, ROUTE_LEAF | action});
    if (cursor && !replacing) {
        bool bit = ((key >> split) & 1) != 0;
        child =
            route_write(t, 0, private_start,
                        (struct action_route){bit ? cursor : child, bit ? child : cursor, split});
    }
    while (depth) {
        uint64_t handle = path[--depth];
        struct action_route n = t->routes[handle - 1];
        if ((key >> n.meta) & 1)
            n.b = child;
        else
            n.a = child;
        child = route_write(t, handle, private_start, n);
    }
    *root = child;
    return 0;
}
static int action_row_position(const struct gb_view_snapshot *s, uint64_t node, uint32_t *source,
                               uint32_t *ordinal)
{
    const struct gb_view_node *n = &s->topology->nodes[node];
    uint64_t row = n->extent;
    if (view_container(gb_view_node_kind(n))) {
        const struct gb_view_topology *t = s->topology;
        uint64_t low = 0, high = t->action_count;
        while (low < high) {
            uint64_t middle = low + (high - low) / 2;
            if (t->action_rows[middle].node < node)
                low = middle + 1;
            else
                high = middle;
        }
        if (low == t->action_count || t->action_rows[low].node != node)
            return -ENODATA;
        row = t->action_rows[low].row;
    }
    if (row == UINT64_MAX)
        return -ENODATA;
    *source = (uint32_t)(row >> 32);
    *ordinal = (uint32_t)row;
    return 0;
}
int gb_view_snapshot_action(const struct gb_view_snapshot *s, uint64_t node, uint32_t action,
                            struct gb_decl_action_program *program, uint32_t *target,
                            const uint32_t **sources, uint64_t *row)
{
    if (!s || node >= s->topology->count || !program || !target || !sources || !row)
        return -EINVAL;
    uint32_t definition = gb_view_node_definition(&s->topology->nodes[node]);
    const struct gb_decl_node *n = gb_declarations_node(s->program->declarations, definition);
    const struct gb_decl_action_group *group =
        gb_declarations_action_group(s->program->declarations, n->actions);
    if (!group || action < group->first || action - group->first >= group->count)
        return -EINVAL;
    int r = gb_declarations_action_program(s->program->declarations, action, program);
    if (!r)
        r = gb_view_program_action_sources(s->program, action, target, sources);
    if (r)
        return r;
    *row = 0;
    if (program->bindings.requires_row) {
        uint32_t origin, ordinal;
        r = action_row_position(s, node, &origin, &ordinal);
        if (r)
            return r;
        *row = gb_model_row_id(s->sources[origin].model, ordinal);
    }
    return 0;
}
int gb_view_snapshot_popup_row(const struct gb_view_snapshot *s, uint64_t node, uint32_t action,
                               struct gb_view_row *out)
{
    if (!s || !out || node >= s->topology->count)
        return -EINVAL;
    const struct gb_declarations *d = s->program->declarations;
    const struct gb_decl_node *n =
        gb_declarations_node(d, gb_view_node_definition(&s->topology->nodes[node]));
    const struct gb_decl_action_group *g = gb_declarations_action_group(d, n->actions);
    const struct gb_decl_action *a = gb_declarations_action(d, action);
    if (!g || action < g->first || action - g->first >= g->count || !a || !gb_action_is_popup(a))
        return -EINVAL;
    *out = (struct gb_view_row){};
    if (!(a->popup_rules & GB_POPUP_CURRENT))
        return 0;
    uint32_t source, ordinal;
    int r = action_row_position(s, node, &source, &ordinal);
    if (r)
        return r;
    if (!s->owners[source] || !s->sources[source].model || s->sources[source].stale ||
        ordinal >= gb_model_rows(s->sources[source].model))
        return -ESTALE;
    *out = (struct gb_view_row){s->owners[source],
                                gb_model_row_id(s->sources[source].model, ordinal), source};
    return 0;
}
int gb_view_snapshot_action_sources(const struct gb_view_snapshot *s, uint64_t node,
                                    uint32_t action, struct gb_binding_source *sources,
                                    uint32_t count)
{
    struct gb_decl_action_program program;
    uint32_t target;
    const uint32_t *slots;
    uint64_t row;
    int r = gb_view_snapshot_action(s, node, action, &program, &target, &slots, &row);
    if (r || count != program.bindings.source_count || (count && !sources))
        return r ? r : -EINVAL;
    uint32_t origin = UINT32_MAX, ordinal = 0;
    if (program.bindings.requires_row && (r = action_row_position(s, node, &origin, &ordinal)))
        return r;
    for (uint32_t i = 0; i < count; ++i) {
        sources[i] = s->sources[slots[i]];
        if (slots[i] == origin) {
            sources[i].current_row_known = true;
            sources[i].current_row = ordinal;
        }
    }
    return 0;
}
int gb_view_snapshot_binding(const struct gb_view_snapshot *s, uint64_t node,
                             struct gb_decl_content_program *program, const uint32_t **sources,
                             uint64_t *row)
{
    if (!s || node >= s->topology->count || !program || !sources || !row)
        return -EINVAL;
    const struct gb_view_node *n = &s->topology->nodes[node];
    uint32_t definition = gb_view_node_definition(n);
    int r = gb_declarations_content_program(s->program->declarations, definition, program);
    if (r)
        return r;
    *sources = program->program.source_count
                   ? s->program->relocation + s->program->offsets[definition]
                   : nullptr;
    *row = n->extent == UINT64_MAX ? 0
                                   : gb_model_row_id(s->sources[(uint32_t)(n->extent >> 32)].model,
                                                     (uint32_t)n->extent);
    return 0;
}
int gb_view_snapshot_image(const struct gb_view_snapshot *s, uint64_t node,
                           struct gb_pixel_asset **out)
{
    if (!s || !out || node >= s->topology->count)
        return -EINVAL;
    const struct gb_view_node *n = &s->topology->nodes[node];
    uint32_t definition = gb_view_node_definition(n);
    if (gb_view_node_kind(n) != GB_VIEW_IMAGE)
        return -EINVAL;
    struct gb_decl_content_program program;
    int r = gb_declarations_content_program(s->program->declarations, definition, &program);
    if (r)
        return r;
    const struct gb_binding_code_cell *cell = program.program.cells;
    uint32_t slot = s->program->relocation[s->program->offsets[definition]];
    struct gb_model *model = s->sources[slot].model;
    struct gb_pixel_asset *asset = nullptr;
    if (model) {
        uint32_t row, column;
        if (cell->flags & GB_BIND_CURRENT_ROW) {
            if (n->extent == UINT64_MAX)
                return -EPROTO;
            uint32_t origin = (uint32_t)(n->extent >> 32), ordinal = (uint32_t)n->extent;
            if (origin == slot) {
                /* Topology membership established this ordinal against the
                 * captured model. No repeated row-ID search is needed. */
                row = ordinal;
                r = 0;
            } else
                r = gb_model_find_row(model, gb_model_row_id(s->sources[origin].model, ordinal),
                                      &row);
        } else
            r = gb_model_find_row(model, cell->row, &row);
        if (!r)
            r = gb_model_find_column(
                model,
                (struct gb_bytes){program.program.strings.data + cell->column, cell->column_length},
                &column);
        if (!r) {
            struct gb_model_value value;
            r = gb_model_get(model, row, column, &value);
            if (!r && value.kind != GB_VALUE_IMAGE)
                r = -EPROTOTYPE;
            if (!r && value.present)
                r = gb_model_image(model, value.image, &asset);
        }
        if (r && r != -ENOENT)
            return r;
    }
    *out = asset;
    return 0;
}
static uint32_t repeat_source(const struct gb_view_program *p, uint32_t definition)
{
    return p->relocation[p->offsets[definition]];
}
int gb_view_snapshot_row_position(const struct gb_view_snapshot *s, uint64_t node, uint32_t *source,
                                  uint32_t *ordinal)
{
    if (!s || node >= s->topology->count || !source || !ordinal)
        return -EINVAL;
    const struct gb_view_node *leaf = &s->topology->nodes[node];
    if (!view_container(gb_view_node_kind(leaf))) {
        if (leaf->extent == UINT64_MAX)
            return -ENODATA;
        *source = (uint32_t)(leaf->extent >> 32);
        *ordinal = (uint32_t)leaf->extent;
        return 0;
    }
    for (;;) {
        const struct gb_view_node *n = &s->topology->nodes[node];
        if (is_row_root(n)) {
            const struct gb_view_node *parent = n - n->parent_distance;
            uint32_t slot = repeat_source(s->program, gb_view_node_definition(parent));
            *source = slot;
            *ordinal = n->ordinal;
            return 0;
        }
        if (!n->parent_distance)
            return -ENODATA;
        node -= n->parent_distance;
    }
}
int gb_view_snapshot_row(const struct gb_view_snapshot *s, uint64_t node, uint32_t *source,
                         uint64_t *row)
{
    if (!source || !row)
        return -EINVAL;
    uint32_t slot, ordinal;
    int r = gb_view_snapshot_row_position(s, node, &slot, &ordinal);
    if (!r) {
        *source = slot;
        *row = gb_model_row_id(s->sources[slot].model, ordinal);
    }
    return r;
}
int gb_view_snapshot_binding_sources(const struct gb_view_snapshot *s, uint64_t node,
                                     struct gb_binding_source *sources, uint32_t count)
{
    struct gb_decl_content_program program;
    const uint32_t *slots;
    uint64_t row;
    int r = gb_view_snapshot_binding(s, node, &program, &slots, &row);
    if (r)
        return r;
    if (count != program.program.source_count || (count && !sources))
        return -EINVAL;
    uint32_t origin = UINT32_MAX, ordinal = 0;
    if (program.program.requires_row) {
        r = gb_view_snapshot_row_position(s, node, &origin, &ordinal);
        if (r)
            return r;
    }
    for (uint32_t i = 0; i < count; ++i) {
        sources[i] = s->sources[slots[i]];
        if (slots[i] == origin) {
            sources[i].current_row_known = true;
            sources[i].current_row = ordinal;
        }
    }
    return 0;
}
static int state_create(struct gb_view_state **out, struct gb_view_program *p, uint32_t view,
                        struct gb_epoch_allocator *epochs, size_t budget, struct gb_view_row row,
                        bool popup)
{
    if (!out)
        return -EINVAL;
    *out = nullptr;
    const struct gb_decl_view *v = p ? gb_declarations_view(p->declarations, view) : nullptr;
    if (!v || (v->requires_row && !row.owner) || !epochs ||
        (row.owner && (row.source >= p->source_count ||
                       p->sources[row.source].table_flags & GB_VIEW_SOURCE_IDENTITY)))
        return -EINVAL;
    if (budget < sizeof(struct view_memory) + sizeof(struct gb_view_state))
        return -ENOSPC;
    struct view_memory *m = malloc(sizeof(*m));
    if (!m)
        return -ENOMEM;
    *m = (struct view_memory){1, sizeof(*m), budget, sizeof(*m)};
    struct gb_view_state *s;
    int r = allocate(m, (void **)&s, 1, sizeof(*s), true);
    if (r) {
        memory_release(m);
        return r;
    }
    *s = (struct gb_view_state){.memory = m,
                                .program = p,
                                .epochs = epochs,
                                .view = view,
                                .root_row = row,
                                .popup_surface = popup};
    gb_view_program_acquire(p);
    *out = s;
    return 0;
}
int gb_view_state_create(struct gb_view_state **out, struct gb_view_program *p, uint32_t view,
                         struct gb_epoch_allocator *epochs, size_t budget)
{
    return state_create(out, p, view, epochs, budget, (struct gb_view_row){}, false);
}
int gb_view_state_create_popup(struct gb_view_state **out, struct gb_view_program *p, uint32_t view,
                               struct gb_epoch_allocator *epochs, size_t budget,
                               struct gb_view_row row)
{
    return state_create(out, p, view, epochs, budget, row, true);
}
bool gb_view_state_busy(const struct gb_view_state *s)
{
    return s && s->phase != VIEW_IDLE;
}
size_t gb_view_state_allocation(const struct gb_view_state *s)
{
    return s ? s->memory->used : 0;
}
size_t gb_view_state_peak_allocation(const struct gb_view_state *s)
{
    return s ? s->memory->peak : 0;
}
struct gb_view_error gb_view_state_error(const struct gb_view_state *s)
{
    return s ? s->error : (struct gb_view_error){.error = -EINVAL};
}
void gb_view_state_cancel(struct gb_view_state *s)
{
    if (!s)
        return;
    gb_view_snapshot_release(s->candidate);
    s->candidate = nullptr;
    release(s->memory, s->cursors, (size_t)s->program->source_count * sizeof(*s->cursors));
    s->cursors = nullptr;
    release(s->memory, s->stack, (size_t)s->stack_capacity * sizeof(*s->stack));
    release(s->memory, s->route_parents,
            (size_t)s->route_parent_capacity * sizeof(*s->route_parents));
    s->route_parents = nullptr;
    s->route_depth = s->route_parent_capacity = 0;
    release(s->memory, s->matches, (size_t)s->match_capacity * sizeof(*s->matches));
    s->matches = nullptr;
    s->match_count = s->match_capacity = 0;
    s->stack = nullptr;
    s->stack_capacity = 0;
    s->depth = 0;
    s->phase = VIEW_IDLE;
}
void gb_view_state_destroy(struct gb_view_state **out)
{
    if (!out || !*out)
        return;
    struct gb_view_state *s = *out;
    struct view_memory *m = s->memory;
    gb_view_state_cancel(s);
    gb_view_snapshot_release(s->current);
    gb_view_program_release(s->program);
    release(m, s->stack, (size_t)s->stack_capacity * sizeof(*s->stack));
    release(m, s, sizeof(*s));
    memory_release(m);
    *out = nullptr;
}
struct gb_view_snapshot *gb_view_state_snapshot(struct gb_view_state *s)
{
    if (!s)
        return nullptr;
    gb_view_snapshot_acquire(s->current);
    return s->current;
}
int gb_view_state_begin(struct gb_view_state *s, const struct gb_view_input *sources,
                        uint32_t count)
{
    if (!s || count != s->program->source_count || (count && !sources))
        return -EINVAL;
    if (s->phase != VIEW_IDLE)
        return -EBUSY;
    if (s->root_row.owner) {
        const struct gb_view_input *input = &sources[s->root_row.source];
        if (input->owner != s->root_row.owner || input->stale || !input->model)
            return -ESTALE;
        if (s->current && s->current->sources[s->root_row.source].model == input->model)
            s->root_ordinal = s->published_ordinal;
        else if (gb_model_find_row(input->model, s->root_row.id, &s->root_ordinal))
            return -ESTALE;
    }
    bool changed = !s->current;
    uint64_t owner = 0;
    for (uint32_t i = 0; i < count; ++i) {
        if ((s->program->sources[i].table_flags & GB_VIEW_SOURCE_IDENTITY) && sources[i].model)
            return -EINVAL;
        if (!i || s->program->sources[i].provider != s->program->sources[i - 1].provider)
            owner = 0;
        if ((sources[i].model && !sources[i].owner) ||
            (sources[i].owner && owner && sources[i].owner != owner))
            return -EINVAL;
        if (sources[i].owner)
            owner = sources[i].owner;
        changed |= !s->current || sources[i].model != s->current->sources[i].model ||
                   sources[i].stale != s->current->sources[i].stale ||
                   sources[i].owner != s->current->owners[i];
    }
    if (!changed)
        return 1;
    s->error = (struct gb_view_error){.definition = GB_SCHEMA_NONE, .source = GB_SCHEMA_NONE};
    struct gb_view_snapshot *c;
    int r = allocate(s->memory, (void **)&c, 1, sizeof(*c), true);
    if (r) {
        s->error.error = r;
        return r;
    }
    *c = (struct gb_view_snapshot){.references = 1, .memory = s->memory, .program = s->program};
    memory_acquire(c->memory);
    gb_view_program_acquire(c->program);
    s->candidate = c;
    r = allocate(s->memory, (void **)&c->sources, count,
                 sizeof(*c->sources) + sizeof(*c->owners) + sizeof(*c->changes), true);
    if (!r && count) {
        c->owners = (void *)(c->sources + count);
        c->changes = (void *)(c->owners + count);
    }
    if (!r)
        r = gb_epoch_reserve(s->epochs, 1, &c->revision);
    if (r) {
        gb_view_state_cancel(s);
        s->error.error = r;
        return r;
    }
    for (uint32_t i = 0; i < count; ++i) {
        c->sources[i] =
            (struct gb_binding_source){.model = sources[i].model, .stale = sources[i].stale};
        c->owners[i] = sources[i].owner;
        if (sources[i].model)
            gb_model_acquire(sources[i].model);
        if (!s->current || sources[i].model != s->current->sources[i].model ||
            sources[i].stale != s->current->sources[i].stale ||
            sources[i].owner != s->current->owners[i])
            c->changes[c->change_count++] = i;
    }
    s->source = s->row = 0;
    s->started = false;
    s->when_rebuild = false;
    s->route_root = 0;
    s->route_depth = 0;
    s->phase = VIEW_MEMBERSHIP;
    return 0;
}
static uint32_t rows(const struct gb_model *m)
{
    return m ? gb_model_rows(m) : 0;
}
static int build_start(struct gb_view_state *s)
{
    struct gb_view_topology *t;
    int r = allocate(s->memory, (void **)&t, 1, sizeof(*t), true);
    if (r)
        return r;
    *t = (struct gb_view_topology){
        .references = 1, .memory = s->memory, .sources = s->program->source_count};
    memory_acquire(t->memory);
    s->candidate->topology = t;
    r = allocate(s->memory, (void **)&t->offsets, (size_t)t->sources + 1, sizeof(*t->offsets),
                 true);
    if (!r)
        r = allocate(s->memory, (void **)&t->repeated, t->sources, sizeof(*t->repeated), true);
    if (!r)
        s->phase = VIEW_BUILD;
    return r;
}
static int publish(struct gb_view_state *s)
{
    struct gb_view_snapshot *old = s->current;
    s->current = s->candidate;
    s->published_ordinal = s->root_ordinal;
    s->candidate = nullptr;
    s->phase = VIEW_IDLE;
    release(s->memory, s->cursors, (size_t)s->program->source_count * sizeof(*s->cursors));
    s->cursors = nullptr;
    gb_view_snapshot_release(old);
    return 1;
}
static int membership(struct gb_view_state *s)
{
    if (!s->current || (s->root_row.owner && s->root_ordinal != s->published_ordinal))
        return build_start(s);
    const struct gb_view_topology *t = s->current->topology;
    if (s->source == t->sources) {
        if (t->references == SIZE_MAX)
            return -EOVERFLOW;
        ++s->current->topology->references;
        s->candidate->topology = s->current->topology;
        return publish(s);
    }
    uint32_t source = s->source;
    struct gb_model *before = s->current->sources[source].model;
    struct gb_model *after = s->candidate->sources[source].model;
    bool same_owner = s->current->owners[source] == s->candidate->owners[source];
    if ((t->repeated[source] & SOURCE_WHEN) && !(before == after && same_owner)) {
        s->when_rebuild = true;
        return build_start(s);
    }
    if (!(t->repeated[source] & SOURCE_REPEAT) || (before == after && same_owner) ||
        (!rows(before) && !rows(after))) {
        ++s->source;
        s->row = 0;
        return 0;
    }
    if (!same_owner || rows(before) != rows(after) || !before || !after ||
        gb_model_source(before) != gb_model_source(after))
        return build_start(s);
    if (s->row < rows(before)) {
        uint32_t row = s->row++;
        if (gb_model_row_id(before, row) != gb_model_row_id(after, row))
            return build_start(s);
    } else {
        ++s->source;
        s->row = 0;
    }
    return 0;
}
static int reduce(struct gb_view_state *s, uint64_t node)
{
    struct gb_view_topology *t = s->candidate->topology;
    int r = reserve(s->memory, (void **)&t->reduction, &t->reduction_capacity, t->reduced + 1,
                    sizeof(*t->reduction));
    if (!r)
        t->reduction[t->reduced++] = node;
    return r;
}
static int enter_base(struct gb_view_state *s, uint32_t definition, uint64_t previous, uint64_t row,
                      bool row_root, uint32_t ordinal)
{
    struct gb_view_topology *t = s->candidate->topology;
    const struct gb_decl_node *d = gb_declarations_node(s->program->declarations, definition);
    s->error.definition = definition;
    s->error.source = d->source;
    uint64_t identity;
    if (previous != UINT64_MAX) {
        const struct gb_view_node *old = &s->current->topology->nodes[previous];
        if (gb_view_node_definition(old) != definition)
            return -EINVAL; /* immutable declaration topology invariant */
        identity = old->identity;
    } else {
        int r = gb_epoch_reserve(s->epochs, 1, &identity);
        if (r)
            return r;
    }
    if (t->count == UINT64_MAX)
        return -EOVERFLOW;
    int r = reserve(s->memory, (void **)&t->nodes, &t->capacity, t->count + 1, sizeof(*t->nodes));
    if (r)
        return r;
    uint64_t index = t->count++;
    enum gb_view_kind kind =
        !index && s->popup_surface && d->kind == GB_VIEW_POPUP ? GB_VIEW_COLUMN : d->kind;
    t->nodes[index] =
        (struct gb_view_node){.identity = identity,
                              .extent = view_container(d->kind) ? 0 : row,
                              .parent_distance = s->depth ? index - s->stack[s->depth - 1].node : 0,
                              .ordinal = row_root ? ordinal : 0,
                              .tag = definition | ((uint32_t)kind << GB_VIEW_DEFINITION_BITS) |
                                     (row_root ? GB_VIEW_ROW_ROOT : 0)};
    if (view_container(d->kind)) {
        r = reserve(s->memory, (void **)&s->stack, &s->stack_capacity, s->depth + 1,
                    sizeof(*s->stack));
        if (r)
            return r;
        uint32_t count = d->kind <= GB_VIEW_POPUP ? d->children.count : 1;
        bool match = false;
        uint64_t lookup = 0;
        if (d->kind == GB_VIEW_REPEAT) {
            uint32_t slot = repeat_source(s->program, definition);
            t->repeated[slot] |= SOURCE_REPEAT;
            struct gb_model *model = s->candidate->sources[slot].model;
            struct gb_model *old =
                previous != UINT64_MAX ? s->current->sources[slot].model : nullptr;
            count = rows(model);
            match = old && model && s->current->owners[slot] == s->candidate->owners[slot] &&
                    gb_model_source(old) == gb_model_source(model);
            if (match && count && rows(old) &&
                (gb_model_rows_indexed(old) || gb_model_rows_indexed(model))) {
                uint64_t end;
                if (ckd_add(&end, s->match_count, rows(old)))
                    return -EOVERFLOW;
                r = reserve(s->memory, (void **)&s->matches, &s->match_capacity, end,
                            sizeof(*s->matches));
                if (r)
                    return r;
                memset(s->matches + s->match_count, 0, rows(old) * sizeof(*s->matches));
                lookup = s->match_count + 1;
                s->match_count = end;
            }
        }
        uint64_t old_end =
            previous == UINT64_MAX
                ? 0
                : previous + gb_view_node_size(&s->current->topology->nodes[previous]);
        s->stack[s->depth++] =
            (struct view_frame){.node = index,
                                .old_child = previous == UINT64_MAX ? UINT64_MAX : previous + 1,
                                .old_end = old_end,
                                .row = row,
                                .definition = definition,
                                .count = count,
                                .lookup = lookup,
                                .match_rows = match};
        return 0;
    }
    r = reduce(s, index);
    if (r || (d->kind != GB_VIEW_TEXT && d->kind != GB_VIEW_IMAGE))
        return r;
    r = reserve(s->memory, (void **)&t->contents, &t->content_capacity, t->content_count + 1,
                sizeof(*t->contents));
    if (r)
        return r;
    t->contents[t->content_count++] = index;
    if (d->flags & GB_NODE_CONTENT_PLAN) {
        struct gb_decl_content_program text;
        r = gb_declarations_content_program(s->program->declarations, definition, &text);
        if (r || (text.program.requires_row && row == UINT64_MAX))
            return r ? r : -EINVAL;
        s->count_sources = text.program.source_count
                               ? s->program->relocation + s->program->offsets[definition]
                               : nullptr;
        s->count_index = 0;
        s->count_length = text.program.source_count;
        s->phase = VIEW_COUNT;
    }
    return 0;
}
static int enter(struct gb_view_state *s, uint32_t definition, uint64_t previous, uint64_t row,
                 bool row_root, uint32_t ordinal)
{
    struct gb_view_topology *t = s->candidate->topology;
    uint64_t node = t->count;
    int r = enter_base(s, definition, previous, row, row_root, ordinal);
    if (r)
        return r;
    const struct gb_decl_node *d = gb_declarations_node(s->program->declarations, definition);
    if (d->flags & GB_NODE_POPUP_OWNER) {
        r = popup_append(t, node);
        if (r)
            return r;
    }
    if (d->actions == GB_SCHEMA_NONE)
        return 0;
    const struct gb_decl_action_group *g =
        gb_declarations_action_group(s->program->declarations, d->actions);
    if (!g)
        return -EPROTO;
    if (view_container(d->kind)) {
        r = reserve(s->memory, (void **)&s->route_parents, &s->route_parent_capacity,
                    s->route_depth + 1, sizeof(*s->route_parents));
        if (r)
            return r;
        s->route_parents[s->route_depth++] = s->route_root;
    }
    if (d->flags & GB_NODE_ACTION_ROW) {
        if (row == UINT64_MAX)
            return -EINVAL;
        if (view_container(d->kind)) {
            r = reserve(s->memory, (void **)&t->action_rows, &t->action_capacity,
                        t->action_count + 1, sizeof(*t->action_rows));
            if (r)
                return r;
            t->action_rows[t->action_count++] = (struct action_row){node, row};
        }
    }
    t->has_actions = true;
    s->action_return = s->phase;
    s->phase = VIEW_ACTIONS;
    s->action = g->first;
    s->action_end = g->first + g->count;
    s->action_source = 0;
    s->route_private = t->route_count;
    s->action_node = node;
    s->action_parent = s->route_root;
    s->action_leaf = !view_container(d->kind);
    return 0;
}
static int action_edge(struct gb_view_state *s)
{
    if (s->action == s->action_end) {
        int r = route_segment(s, s->action_node, s->route_root);
        if (r)
            return r;
        if (s->action_leaf) {
            s->route_root = s->action_parent;
            r = route_segment(s, s->action_node + 1, s->route_root);
            if (r)
                return r;
        }
        s->phase = s->action_return;
        return 0;
    }
    struct gb_decl_action_program program;
    int r = gb_declarations_action_program(s->program->declarations, s->action, &program);
    if (r)
        return r;
    uint32_t offset = s->program->offsets[(size_t)s->program->nodes + s->action];
    if (offset != GB_SCHEMA_NONE) {
        uint32_t slot = s->program->relocation[offset + s->action_source];
        s->candidate->topology->repeated[slot] |= SOURCE_ACTION;
    }
    if (offset == GB_SCHEMA_NONE || ++s->action_source > program.bindings.source_count) {
        const struct gb_decl_action *action =
            gb_declarations_action(s->program->declarations, s->action);
        r = route_insert(s, ((uint64_t)action->trigger << 32) | gb_action_selector(action),
                         s->action, s->action_node, &s->route_root, s->route_private);
        if (r)
            return r;
        ++s->action;
        s->action_source = 0;
    }
    return 0;
}
static int node_when_slot(const struct gb_view_program *p, uint32_t definition,
                          struct gb_decl_node_when *when, uint32_t *slot)
{
    int wr = gb_declarations_node_when(p->declarations, definition, when);
    if (wr <= 0)
        return wr;
    const struct gb_decl_node *n = gb_declarations_node(p->declarations, definition);
    uint32_t base = n->kind == GB_VIEW_REPEAT;
    if (n->flags & GB_NODE_CONTENT_PLAN) {
        struct gb_decl_content_program text;
        int r = gb_declarations_content_program(p->declarations, definition, &text);
        if (r)
            return r;
        base = text.program.source_count;
    }
    *slot = p->relocation[p->offsets[definition] + base];
    return 1;
}
static int eval_node_when(struct gb_view_state *s, uint32_t definition, uint64_t row_ctx,
                          bool *keep)
{
    struct gb_decl_node_when when;
    uint32_t slot = 0;
    int wr = node_when_slot(s->program, definition, &when, &slot);
    if (wr <= 0) {
        *keep = true;
        return wr;
    }
    s->candidate->topology->repeated[slot] |= SOURCE_REPEAT | SOURCE_WHEN;
    if ((when.cell.flags & GB_BIND_CURRENT_ROW) && row_ctx == UINT64_MAX)
        return -EINVAL;
    struct gb_model *model = s->candidate->sources[slot].model;
    bool truthy = false;
    if (model) {
        uint32_t row_ord = 0, col_ord = 0;
        int r;
        if (when.cell.flags & GB_BIND_CURRENT_ROW) {
            uint32_t origin = (uint32_t)(row_ctx >> 32), ordinal = (uint32_t)row_ctx;
            if (origin == slot) {
                row_ord = ordinal;
                r = ordinal < gb_model_rows(model) ? 0 : -ENOENT;
            } else {
                r = gb_model_find_row(
                    model, gb_model_row_id(s->candidate->sources[origin].model, ordinal), &row_ord);
            }
        } else {
            r = gb_model_find_row(model, when.cell.row, &row_ord);
        }
        if (!r)
            r = gb_model_find_column(model, when.column, &col_ord);
        if (!r) {
            struct gb_model_value val;
            r = gb_model_get(model, row_ord, col_ord, &val);
            if (!r && val.present) {
                switch (val.kind) {
                case GB_VALUE_BOOL:
                    truthy = val.boolean;
                    break;
                case GB_VALUE_U64:
                    truthy = val.integer != 0;
                    break;
                case GB_VALUE_F64:
                    truthy = val.real != 0.0 && !isnan(val.real);
                    break;
                case GB_VALUE_TEXT:
                    truthy = val.text.length != 0;
                    break;
                case GB_VALUE_IMAGE:
                    truthy = true;
                    break;
                }
            }
        }
        if (r && r != -ENOENT)
            return r;
    }
    *keep = when.negate ? !truthy : truthy;
    return 0;
}
static int build(struct gb_view_state *s)
{
    struct gb_view_topology *t = s->candidate->topology;
    if (!s->started) {
        s->started = true;
        const struct gb_decl_view *v = gb_declarations_view(s->program->declarations, s->view);
        uint64_t context =
            s->root_row.owner ? ((uint64_t)s->root_row.source << 32) | s->root_ordinal : UINT64_MAX;
        bool keep_root = true;
        int wr = eval_node_when(s, v->root, context, &keep_root);
        if (wr) {
            s->error.definition = v->root;
            s->error.source = gb_declarations_node(s->program->declarations, v->root)->source;
            return wr;
        }
        int r = enter(s, v->root, s->current ? 0 : UINT64_MAX, context, false, 0);
        if (!r && !keep_root && s->depth)
            s->stack[s->depth - 1].count = 0;
        return r;
    }
    if (!s->depth) {
        if (t->reduced != t->count)
            return -EINVAL;
        s->source = 0;
        s->phase = VIEW_PREFIX;
        return allocate(s->memory, (void **)&s->cursors, t->sources, sizeof(*s->cursors), false);
    }
    struct view_frame *f = &s->stack[s->depth - 1];
    const struct gb_decl_node *d = gb_declarations_node(s->program->declarations, f->definition);
    if (f->next == f->count) {
        if (d->actions != GB_SCHEMA_NONE) {
            if (!s->route_depth)
                return -EPROTO;
            s->route_root = s->route_parents[--s->route_depth];
            int restored = route_segment(s, t->count, s->route_root);
            if (restored)
                return restored;
        }
        t->nodes[f->node].extent = t->count - f->node;
        int r = reduce(s, f->node);
        if (!r) {
            if (f->lookup)
                s->match_count = f->lookup - 1;
            --s->depth;
        }
        return r;
    }
    uint64_t previous = UINT64_MAX, row = f->row;
    uint32_t child, ordinal = f->next;
    if (d->kind == GB_VIEW_REPEAT) {
        uint32_t slot = repeat_source(s->program, f->definition);
        struct gb_model *model = s->candidate->sources[slot].model;
        uint64_t id = gb_model_row_id(model, ordinal);
        row = (uint64_t)slot << 32 | ordinal;
        child = d->repeat.child;
        if (f->lookup && f->old_child < f->old_end) {
            const struct gb_view_node *prior = &s->current->topology->nodes[f->old_child];
            s->matches[f->lookup - 1 + prior->ordinal] = f->old_child + 1;
            f->old_child += gb_view_node_size(prior);
            return 0;
        }
        if (f->match_rows && f->old_child != UINT64_MAX && f->old_child < f->old_end) {
            struct gb_model *old = s->current->sources[slot].model;
            const struct gb_view_node *old_node = &s->current->topology->nodes[f->old_child];
            if (old_node->ordinal < rows(old)) {
                uint64_t old_id = gb_model_row_id(old, old_node->ordinal);
                if (old_id < id) {
                    f->old_child += gb_view_node_size(old_node);
                    return 0; /* one skipped old child is one bounded step */
                }
            }
        }
        bool keep = true;
        int wr = eval_node_when(s, child, row, &keep);
        if (wr) {
            s->error.definition = child;
            s->error.source = gb_declarations_node(s->program->declarations, child)->source;
            return wr;
        }
        if (f->match_rows && f->old_child != UINT64_MAX && f->old_child < f->old_end) {
            struct gb_model *old = s->current->sources[slot].model;
            const struct gb_view_node *old_node = &s->current->topology->nodes[f->old_child];
            if (old_node->ordinal < rows(old) && gb_model_row_id(old, old_node->ordinal) == id) {
                uint64_t old_child = f->old_child;
                f->old_child += gb_view_node_size(old_node);
                if (keep)
                    previous = old_child;
            }
        }
        if (keep && f->lookup) {
            uint32_t prior;
            if (!gb_model_find_row(s->current->sources[slot].model, id, &prior)) {
                uint64_t handle = s->matches[f->lookup - 1 + prior];
                if (handle)
                    previous = handle - 1;
            }
        }
        ++f->next;
        return keep ? enter(s, child, previous, row, true, ordinal) : 0;
    }
    if (d->kind == GB_VIEW_REFERENCE)
        child = gb_declarations_view(s->program->declarations, d->reference.view)->root;
    else {
        int r = gb_declarations_child(s->program->declarations, f->definition, ordinal, &child);
        if (r)
            return r;
    }
    bool keep = true;
    int wr = eval_node_when(s, child, row, &keep);
    if (wr) {
        s->error.definition = child;
        s->error.source = gb_declarations_node(s->program->declarations, child)->source;
        return wr;
    }
    if (f->old_child != UINT64_MAX && f->old_child < f->old_end) {
        const struct gb_view_node *old_node = &s->current->topology->nodes[f->old_child];
        if (gb_view_node_definition(old_node) == child) {
            uint64_t old_child = f->old_child;
            f->old_child += gb_view_node_size(old_node);
            if (keep)
                previous = old_child;
        }
    }
    ++f->next;
    return keep ? enter(s, child, previous, row, false, ordinal) : 0;
}
static int count_edge(struct gb_view_state *s)
{
    if (s->count_index == s->count_length) {
        s->phase = VIEW_BUILD;
        return 0;
    }
    struct gb_view_topology *t = s->candidate->topology;
    uint32_t source = s->count_sources[s->count_index++];
    if (t->offsets[source + 1] == UINT64_MAX)
        return -EOVERFLOW;
    ++t->offsets[source + 1];
    return 0;
}
static int prefix(struct gb_view_state *s)
{
    struct gb_view_topology *t = s->candidate->topology;
    if (s->source < t->sources) {
        uint32_t i = s->source++;
        s->cursors[i] = t->offsets[i];
        return ckd_add(&t->offsets[i + 1], t->offsets[i + 1], t->offsets[i]) ? -EOVERFLOW : 0;
    }
    t->edges = t->offsets[t->sources];
    int r =
        allocate(s->memory, (void **)&t->consumers, (size_t)t->edges, sizeof(*t->consumers), false);
    if (!r) {
        s->index_content = 0;
        s->index_source = 0;
        s->phase = VIEW_INDEX;
    }
    return r;
}
static int index_edge(struct gb_view_state *s)
{
    struct gb_view_topology *t = s->candidate->topology;
    if (s->index_content == t->content_count) {
        if (s->when_rebuild && s->current &&
            (!s->root_row.owner || s->root_ordinal == s->published_ordinal) &&
            s->current->topology->count == t->count &&
            s->current->topology->action_count == t->action_count &&
            (!t->action_count || !memcmp(t->action_rows, s->current->topology->action_rows,
                                         (size_t)t->action_count * sizeof(*t->action_rows)))) {
            s->index_content = 0;
            s->phase = VIEW_COMPARE;
            return 0;
        }
        return publish(s);
    }
    uint64_t node = t->contents[s->index_content];
    uint32_t definition = gb_view_node_definition(&t->nodes[node]);
    struct gb_decl_content_program text;
    int r = gb_declarations_content_program(s->program->declarations, definition, &text);
    if (r && r != -ENODATA)
        return r;
    if (r == -ENODATA || s->index_source == text.program.source_count) {
        ++s->index_content;
        s->index_source = 0;
        return 0;
    }
    uint32_t source = s->program->relocation[s->program->offsets[definition] + s->index_source++];
    t->consumers[s->cursors[source]++] = s->index_content;
    return 0;
}
/* Rebuilding and equality comparison preserve artifact sharing and renderer
 * invalidation semantics when conditional predicates evaluate unchanged. */
static int compare_topology(struct gb_view_state *s)
{
    struct gb_view_topology *t = s->candidate->topology, *old = s->current->topology;
    if (s->index_content == t->count) {
        if (old->references == SIZE_MAX)
            return -EOVERFLOW;
        ++old->references;
        s->candidate->topology = old;
        topology_release(t);
        return publish(s);
    }
    uint64_t index = s->index_content++;
    const struct gb_view_node *a = &t->nodes[index], *b = &old->nodes[index];
    if (a->identity != b->identity || a->extent != b->extent ||
        a->parent_distance != b->parent_distance || a->ordinal != b->ordinal ||
        gb_view_node_definition(a) != gb_view_node_definition(b) ||
        gb_view_node_kind(a) != gb_view_node_kind(b) || is_row_root(a) != is_row_root(b))
        return publish(s);
    return 0;
}
int gb_view_state_progress(struct gb_view_state *s, uint32_t steps)
{
    if (!s || !steps)
        return -EINVAL;
    if (s->phase == VIEW_IDLE)
        return 0;
    while (steps--) {
        int r;
        switch (s->phase) {
        case VIEW_MEMBERSHIP:
            r = membership(s);
            break;
        case VIEW_BUILD:
            r = build(s);
            break;
        case VIEW_COUNT:
            r = count_edge(s);
            break;
        case VIEW_ACTIONS:
            r = action_edge(s);
            break;
        case VIEW_PREFIX:
            r = prefix(s);
            break;
        case VIEW_INDEX:
            r = index_edge(s);
            break;
        case VIEW_COMPARE:
            r = compare_topology(s);
            break;
        default:
            return -EINVAL;
        }
        if (r < 0) {
            s->error.error = r;
            gb_view_state_cancel(s);
            return r;
        }
        if (r > 0) {
            s->error = (struct gb_view_error){};
            return r;
        }
    }
    return 0;
}
