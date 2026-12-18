#include "styles.h"
#include <errno.h>
#include <freebsd/tree.h>
#include <stdbit.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>
#if __has_include(<tracy/TracyC.h>)
#include <tracy/TracyC.h>
#else
#define TracyCAllocN(ptr, size, name) ((void)0)
#define TracyCFreeN(ptr, name) ((void)0)
#endif

enum : uint32_t { NONE = UINT32_MAX, CONTAINER = 1u << 31, ESCAPED = 1u << 30 };
static_assert((UINT32_MAX - GB_CONFIG_HEADER) / GB_CONFIG_NODE < ESCAPED / 2);
enum cache_state { INVALID, ACTIVE, TERMINAL, CYCLE };
/* Geometrically sized stable blocks. RB links never move; rollback releases
 * every newly allocated block rather than stranding failed-candidate quota. */
struct pool {
    void *blocks[64];
    uint64_t count;
    size_t width;
};
struct vector {
    void *data;
    size_t count, capacity, width;
};
struct symbol {
    RB_ENTRY(symbol) link;
    struct gb_bytes name;
    uint32_t id, source, target, incoming, previous, next;
    enum cache_state state;
    uint32_t anchor, predecessor;
};
struct group {
    RB_ENTRY(group) link;
    uint32_t *tables, count;
    bool box_fields;
    uint64_t id;
    struct gb_style_cascade *cascade;
};
struct edge {
    uint32_t usage, target;
};
struct container {
    uint32_t source, first, count;
};
static_assert(sizeof(struct edge) == 8 && sizeof(struct container) == 12);
struct context {
    RB_ENTRY(context) link;
    uint64_t id, parent, group, empty_child;
    struct gb_style_engine *engine;
    struct vector edges, containers;
    uint32_t properties;
    bool ready;
    struct gb_typography *typography;
    uint64_t box;
};
struct box_entry {
    RB_ENTRY(box_entry) link;
    struct gb_box_profile profile;
    uint64_t id;
};
/* A one-record first block avoids reserving sixteen large diagnostic profiles
 * for a common output. Existing hot symbol pools keep their qualified layout. */
struct box_pool {
    struct box_entry *blocks[64];
    uint64_t count;
};
RB_HEAD(symbols, symbol);
RB_HEAD(groups, group);
RB_HEAD(contexts, context);
RB_HEAD(boxes, box_entry);
struct gb_style_engine {
    struct gb_declarations *declarations;
    size_t references, allocation, budget;
    uint32_t *base, base_count;
    struct pool symbols, groups, contexts;
    struct symbols symbol_index;
    struct groups group_index;
    struct contexts context_index;
    struct box_pool boxes;
    struct boxes box_index;
    struct gb_box_profile default_box;
};
struct gb_style_sheet {
    struct gb_style_engine *engine;
    const struct gb_view_topology *topology;
    size_t references;
    void *contexts;
    bool wide;
};
struct undo {
    uint32_t symbol, source, target;
};
struct scope {
    uint64_t end;
    size_t undo;
};
static int fail(struct gb_style_error *error, int code, uint32_t usage, uint32_t value)
{
    if (error)
        *error = (struct gb_style_error){code, usage, value};
    return code;
}
static int bytes_order(struct gb_bytes a, struct gb_bytes b)
{
    uint32_t n = a.length < b.length ? a.length : b.length;
    int r = n ? memcmp(a.data, b.data, n) : 0;
    return r ? r : (a.length > b.length) - (a.length < b.length);
}
static int symbol_order(const struct symbol *a, const struct symbol *b)
{
    return bytes_order(a->name, b->name);
}
static int group_order(const struct group *a, const struct group *b)
{
    uint32_t n = a->count < b->count ? a->count : b->count;
    int r = n ? memcmp(a->tables, b->tables, (size_t)n * sizeof(*a->tables)) : 0;
    return r ? r : (a->count > b->count) - (a->count < b->count);
}
static int context_order(const struct context *a, const struct context *b)
{
    return a->parent != b->parent ? (a->parent > b->parent) - (a->parent < b->parent)
                                  : (a->group > b->group) - (a->group < b->group);
}
RB_GENERATE_STATIC(symbols, symbol, link, symbol_order)
RB_GENERATE_STATIC(groups, group, link, group_order)
RB_GENERATE_STATIC(contexts, context, link, context_order)
static int box_order(const struct box_entry *a, const struct box_entry *b)
{
    return memcmp(&a->profile, &b->profile, sizeof(a->profile));
}
RB_GENERATE_STATIC(boxes, box_entry, link, box_order)

static int allocate(struct gb_style_engine *e, size_t bytes, void **out)
{
    if (bytes > e->budget - e->allocation)
        return -ENOSPC;
    void *p = bytes ? malloc(bytes) : nullptr;
    if (bytes && !p)
        return -ENOMEM;
    if (p) {
        TracyCAllocN(p, bytes, "StyleEngine");
    }
    e->allocation += bytes;
    *out = p;
    return 0;
}
static void release(struct gb_style_engine *e, void *p, size_t bytes)
{
    if (p) {
        TracyCFreeN(p, "StyleEngine");
        e->allocation -= bytes;
        free_sized(p, bytes);
    }
}
static struct box_entry *box_at(const struct box_pool *p, uint64_t id)
{
    unsigned block = stdc_bit_width(id + 1) - 1;
    return p->blocks[block] + (size_t)(id + 1 - (UINT64_C(1) << block));
}
static int box_intern(struct gb_style_engine *e, const struct gb_box_profile *profile,
                      uint64_t *out)
{
    if (!memcmp(profile, &e->default_box, sizeof(*profile))) {
        *out = 0;
        return 0;
    }
    struct box_entry key = {.profile = *profile};
    struct box_entry *entry = RB_FIND(boxes, &e->box_index, &key);
    if (!entry) {
        if (e->boxes.count == UINT64_MAX)
            return -EOVERFLOW;
        unsigned block = stdc_bit_width(e->boxes.count + 1) - 1;
        if (!e->boxes.blocks[block]) {
            size_t bytes;
            if (ckd_mul(&bytes, UINT64_C(1) << block, sizeof(*entry)))
                return -EOVERFLOW;
            int r = allocate(e, bytes, (void **)&e->boxes.blocks[block]);
            if (r)
                return r;
        }
        entry = box_at(&e->boxes, e->boxes.count++);
        *entry = key;
        entry->id = e->boxes.count;
        if (RB_INSERT(boxes, &e->box_index, entry))
            abort();
    }
    *out = entry->id;
    return 0;
}
static const struct gb_box_profile *box_profile(const struct gb_style_engine *e, uint64_t index)
{
    return index ? &box_at(&e->boxes, index - 1)->profile : &e->default_box;
}
static void box_rollback(struct gb_style_engine *e, uint64_t count)
{
    for (uint64_t i = e->boxes.count; i > count;) {
        struct box_entry *entry = box_at(&e->boxes, --i);
        (void)RB_REMOVE(boxes, &e->box_index, entry);
    }
    for (unsigned b = 0; b < 64 && e->boxes.blocks[b]; ++b)
        if ((UINT64_C(1) << b) - 1 >= count) {
            release(e, e->boxes.blocks[b], (size_t)(UINT64_C(1) << b) * sizeof(struct box_entry));
            e->boxes.blocks[b] = nullptr;
        }
    e->boxes.count = count;
}
static unsigned bucket(uint64_t id)
{
    return (unsigned)(63 - __builtin_clzll(id + 16)) - 4;
}
static void *at(const struct pool *p, uint64_t id)
{
    unsigned b = bucket(id);
    uint64_t start = (UINT64_C(16) << b) - 16;
    return (uint8_t *)p->blocks[b] + (size_t)(id - start) * p->width;
}
static int append(struct gb_style_engine *e, struct pool *p, void **out)
{
    if (p->count > UINT64_MAX - 16)
        return -EOVERFLOW;
    unsigned b = bucket(p->count);
    if (!p->blocks[b]) {
        size_t bytes;
        if (ckd_mul(&bytes, UINT64_C(16) << b, p->width))
            return -EOVERFLOW;
        int r = allocate(e, bytes, &p->blocks[b]);
        if (r)
            return r;
    }
    void *v = at(p, p->count++);
    memset(v, 0, p->width);
    *out = v;
    return 0;
}
static void trim(struct gb_style_engine *e, struct pool *p, uint64_t count)
{
    for (unsigned b = 0; b < 60 && p->blocks[b]; ++b) {
        uint64_t start = (UINT64_C(16) << b) - 16;
        if (start >= count) {
            release(e, p->blocks[b], (size_t)(UINT64_C(16) << b) * p->width);
            p->blocks[b] = nullptr;
        }
    }
    p->count = count;
}
static int reserve(struct gb_style_engine *e, struct vector *v, size_t count)
{
    if (count <= v->capacity)
        return 0;
    size_t capacity = v->capacity ? v->capacity : 8;
    while (capacity < count) {
        if (capacity > SIZE_MAX / 2) {
            capacity = count;
            break;
        }
        capacity *= 2;
    }
    size_t bytes;
    if (ckd_mul(&bytes, capacity, v->width))
        return -EOVERFLOW;
    void *next;
    int r = allocate(e, bytes, &next);
    if (r)
        return r;
    if (v->count)
        memcpy(next, v->data, v->count * v->width);
    release(e, v->data, v->capacity * v->width);
    v->data = next;
    v->capacity = capacity;
    return 0;
}
static void vector_destroy(struct gb_style_engine *e, struct vector *v)
{
    release(e, v->data, v->capacity * v->width);
    v->data = nullptr;
    v->count = v->capacity = 0;
}
static int symbol_id(struct gb_style_engine *e, struct gb_bytes name, uint32_t *out)
{
    struct symbol key = {.name = name};
    struct symbol *s = RB_FIND(symbols, &e->symbol_index, &key);
    if (!s) {
        if (e->symbols.count == NONE)
            return -EOVERFLOW;
        int r = append(e, &e->symbols, (void **)&s);
        if (r)
            return r;
        *s = (struct symbol){.name = name,
                             .id = (uint32_t)(e->symbols.count - 1),
                             .source = NONE,
                             .target = NONE,
                             .incoming = NONE,
                             .previous = NONE,
                             .next = NONE};
        if (RB_INSERT(symbols, &e->symbol_index, s))
            abort();
    }
    *out = s->id;
    return 0;
}
/* Malformed references remain unused terminal bindings until consumed. */
static int reference(struct gb_config_value v, struct gb_bytes *name)
{
    if (v.kind != GB_CONFIG_STRING || v.text.length < 2 || memcmp(v.text.data, "${", 2))
        return 0;
    if (v.text.length < 4 || v.text.data[v.text.length - 1] != '}' ||
        memchr(v.text.data, 0, v.text.length))
        return -EINVAL;
    *name = (struct gb_bytes){v.text.data + 2, v.text.length - 3};
    return 1;
}
static void invalidate(struct gb_style_engine *e, uint32_t id)
{
    struct symbol *s = at(&e->symbols, id);
    if (s->state == INVALID)
        return;
    s->state = INVALID;
    s->anchor = NONE;
    uint32_t pending = id;
    while (pending != NONE) {
        s = at(&e->symbols, pending);
        pending = s->anchor;
        for (uint32_t d = s->incoming; d != NONE;) {
            struct symbol *dependent = at(&e->symbols, d);
            if (dependent->state != INVALID) {
                dependent->state = INVALID;
                dependent->anchor = pending;
                pending = d;
            }
            d = dependent->next;
        }
    }
}
static void bind(struct gb_style_engine *e, uint32_t id, uint32_t source, uint32_t target)
{
    struct symbol *s = at(&e->symbols, id);
    s->source = source;
    if (s->target == target)
        return; /* Cache anchors name bindings, never stale literal sources. */
    invalidate(e, id);
    if (s->target != NONE) {
        struct symbol *old = at(&e->symbols, s->target);
        if (s->previous == NONE)
            old->incoming = s->next;
        else
            ((struct symbol *)at(&e->symbols, s->previous))->next = s->next;
        if (s->next != NONE)
            ((struct symbol *)at(&e->symbols, s->next))->previous = s->previous;
    }
    s->target = target;
    s->previous = s->next = NONE;
    if (target != NONE) {
        struct symbol *next = at(&e->symbols, target);
        s->next = next->incoming;
        if (s->next != NONE)
            ((struct symbol *)at(&e->symbols, s->next))->previous = id;
        next->incoming = id;
    }
}
static void unwind(struct gb_style_engine *e, struct vector *undos, size_t count)
{
    struct undo *items = undos->data;
    while (undos->count > count) {
        struct undo u = items[--undos->count];
        bind(e, u.symbol, u.source, u.target);
    }
}
static int apply_tokens(struct gb_style_engine *e, const struct group *g, struct vector *undos)
{
    const struct gb_config *input = gb_declarations_input(e->declarations);
    for (uint32_t i = 0; i < gb_style_cascade_tokens(g->cascade); ++i) {
        struct gb_bytes name;
        uint32_t source, id, target = NONE;
        int r = gb_style_cascade_token(g->cascade, i, &name, &source);
        if (!r)
            r = symbol_id(e, name, &id);
        if (r)
            return r;
        struct symbol *s = at(&e->symbols, id);
        if (s->source == source)
            continue;
        struct gb_config_value v;
        r = gb_config_get(input, source, &v);
        if (!r && reference(v, &name) == 1)
            r = symbol_id(e, name, &target);
        if (r)
            return r;
        r = reserve(e, undos, undos->count + 1);
        if (r)
            return r;
        ((struct undo *)undos->data)[undos->count++] = (struct undo){id, s->source, s->target};
        bind(e, id, source, target);
    }
    return 0;
}
static int resolve(struct gb_style_engine *e, uint32_t usage, uint32_t *source,
                   struct gb_config_value *out, struct gb_style_error *error)
{
    const struct gb_config *input = gb_declarations_input(e->declarations);
    struct gb_config_value v;
    int r = gb_config_get(input, usage, &v);
    if (r)
        return fail(error, r, usage, usage);
    struct gb_bytes name;
    r = reference(v, &name);
    if (r < 0)
        return fail(error, r, usage, usage);
    uint32_t actual = usage;
    if (r) {
        uint32_t id;
        r = symbol_id(e, name, &id);
        if (r)
            return fail(error, r, usage, usage);
        uint32_t anchor = NONE, predecessor = NONE;
        enum cache_state state;
        uint32_t previous = NONE;
        for (;;) {
            struct symbol *s = at(&e->symbols, id);
            if (s->state == ACTIVE) {
                state = CYCLE;
                anchor = id;
                break;
            }
            if (s->state != INVALID) {
                state = s->state;
                anchor = s->anchor;
                predecessor = s->predecessor;
                break;
            }
            if (s->target == NONE) {
                state = s->state = TERMINAL;
                anchor = s->anchor = id;
                s->predecessor = NONE;
                break;
            }
            s->state = ACTIVE;
            s->anchor = previous;
            previous = id;
            id = s->target;
        }
        while (previous != NONE) {
            struct symbol *s = at(&e->symbols, previous);
            uint32_t next = s->anchor;
            if (state == TERMINAL && predecessor == NONE)
                predecessor = previous;
            s->state = state;
            s->anchor = anchor;
            s->predecessor = predecessor;
            previous = next;
        }
        struct symbol *terminal = at(&e->symbols, anchor);
        actual = terminal->source;
        if (state == CYCLE)
            return fail(error, -ELOOP, usage, actual);
        if (actual == NONE) {
            uint32_t missing = predecessor == NONE
                                   ? usage
                                   : ((struct symbol *)at(&e->symbols, predecessor))->source;
            return fail(error, -ENOENT, usage, missing);
        }
        r = gb_config_get(input, actual, &v);
        if (r)
            return fail(error, r, usage, actual);
        r = reference(v, &name);
        if (r)
            return fail(error, r < 0 ? r : -EPROTO, usage, actual);
    }
    *source = actual;
    *out = v;
    return 0;
}

static int get_group(struct gb_style_engine *e, const uint32_t *tables, uint32_t count,
                     struct group **out, struct gb_style_error *error)
{
    struct group key = {.tables = (uint32_t *)tables, .count = count};
    struct group *g = RB_FIND(groups, &e->group_index, &key);
    if (!g) {
        struct gb_style_layer *layers;
        int r = allocate(e, (size_t)count * sizeof(*layers), (void **)&layers);
        if (r)
            return r;
        for (uint32_t i = 0; i < count; ++i)
            layers[i] = (struct gb_style_layer){tables[i], false};
        struct gb_style_cascade *cascade = nullptr;
        r = gb_style_cascade_create(&cascade, e->declarations, layers, count,
                                    e->budget - e->allocation, error);
        release(e, layers, (size_t)count * sizeof(*layers));
        if (r)
            return r;
        size_t bytes = gb_style_cascade_allocation(cascade);
        e->allocation += bytes;
        uint32_t *copy = nullptr;
        r = allocate(e, (size_t)count * sizeof(*copy), (void **)&copy);
        if (!r)
            r = append(e, &e->groups, (void **)&g);
        if (r) {
            release(e, copy, (size_t)count * sizeof(*copy));
            e->allocation -= bytes;
            gb_style_cascade_release(cascade);
            return r;
        }
        if (count)
            memcpy(copy, tables, (size_t)count * sizeof(*copy));
        *g = (struct group){
            .tables = copy, .count = count, .id = e->groups.count - 1, .cascade = cascade};
        for (uint32_t i = 0; i < gb_style_cascade_count(cascade); ++i) {
            uint32_t source, table;
            struct gb_bytes name;
            if (gb_style_cascade_at(cascade, i, &source, &table, &name))
                abort();
            g->box_fields |= gb_box_property(name);
        }
        if (RB_INSERT(groups, &e->group_index, g))
            abort();
    }
    *out = g;
    return 0;
}

/* A map entry is also an active construction frame. Child ranges are reserved
 * at entry; completed containers are shared by source within this context.
 * No full graph is built and then traversed to construct another graph. */
struct building {
    RB_ENTRY(building) link;
    uint32_t source, container, parent, next, first;
    bool active;
};
RB_HEAD(buildings, building);
static int building_order(const struct building *a, const struct building *b)
{
    return (a->source > b->source) - (a->source < b->source);
}
RB_GENERATE_STATIC(buildings, building, link, building_order)
static int build_graph(struct context *c, const struct group *g, struct gb_style_error *error)
{
    struct gb_style_engine *e = c->engine;
    struct pool frames = {.width = sizeof(struct building)};
    struct buildings index = RB_INITIALIZER(&index);
    c->properties = gb_style_cascade_count(g->cascade);
    int r = reserve(e, &c->edges, c->properties);
    if (r)
        return r;
    c->edges.count = c->properties;
    uint32_t root = 0, active = NONE;
    while (root < c->properties || active != NONE) {
        uint32_t usage, destination;
        if (active == NONE) {
            uint32_t table;
            struct gb_bytes name;
            r = gb_style_cascade_at(g->cascade, root, &usage, &table, &name);
            if (r)
                break;
            destination = root++;
        } else {
            struct building *f = at(&frames, active);
            struct container *container = &((struct container *)c->containers.data)[f->container];
            if (f->next == container->count) {
                f->active = false;
                active = f->parent;
                continue;
            }
            usage = f->first + f->next;
            destination = container->first + f->next++;
        }
        struct gb_config_value v;
        uint32_t source;
        r = resolve(e, usage, &source, &v, error);
        if (r)
            break;
        uint32_t target = source;
        if (v.kind == GB_CONFIG_ARRAY || v.kind == GB_CONFIG_TABLE) {
            struct building key = {.source = source};
            struct building *f = RB_FIND(buildings, &index, &key);
            if (f && f->active) {
                r = fail(error, -ELOOP, usage, source);
                break;
            }
            if (!f) {
                size_t edges;
                if (ckd_add(&edges, c->edges.count, (size_t)v.children.count) ||
                    edges >= CONTAINER || c->containers.count >= CONTAINER) {
                    r = -EOVERFLOW;
                    break;
                }
                r = reserve(e, &c->edges, edges);
                if (!r)
                    r = reserve(e, &c->containers, c->containers.count + 1);
                if (!r)
                    r = append(e, &frames, (void **)&f);
                if (r)
                    break;
                *f = (struct building){.source = source,
                                       .container = (uint32_t)c->containers.count,
                                       .parent = active,
                                       .first = v.children.first,
                                       .active = true};
                ((struct container *)c->containers.data)[c->containers.count++] =
                    (struct container){source, (uint32_t)c->edges.count, v.children.count};
                c->edges.count = edges;
                if (RB_INSERT(buildings, &index, f))
                    abort();
                active = (uint32_t)(frames.count - 1);
            }
            target = CONTAINER | f->container;
        } else if (v.kind == GB_CONFIG_STRING && v.text.length >= 3 &&
                   !memcmp(v.text.data, "$${", 3)) {
            target |= ESCAPED;
        }
        ((struct edge *)c->edges.data)[destination] = (struct edge){usage, target};
    }
    trim(e, &frames, 0);
    return r;
}
static int prepared_get(const void *context, uint32_t handle, struct gb_style_value *out,
                        struct gb_style_error *error)
{
    const struct context *c = context;
    if (!out || handle >= c->edges.count)
        return fail(error, -EINVAL, NONE, NONE);
    struct edge edge = ((const struct edge *)c->edges.data)[handle];
    const struct gb_config *input = gb_declarations_input(c->engine->declarations);
    struct gb_config_value original, value;
    uint32_t source = edge.target & ~(CONTAINER | ESCAPED);
    const struct container *container = nullptr;
    if (edge.target & CONTAINER) {
        container = &((const struct container *)c->containers.data)[source];
        source = container->source;
    }
    int r = gb_config_get(input, edge.usage, &original);
    if (!r)
        r = gb_config_get(input, source, &value);
    if (r)
        return fail(error, r, edge.usage, source);
    value.key = original.key;
    if (container) {
        value.children.first = container->first;
        value.children.count = container->count;
    } else if (edge.target & ESCAPED) {
        ++value.text.data;
        --value.text.length;
    }
    *out = (struct gb_style_value){.value = value, .usage = edge.usage, .resolved = source};
    return 0;
}
static int prepared_property(const void *context, uint32_t ordinal, struct gb_style_value *out,
                             struct gb_style_error *error)
{
    const struct context *c = context;
    if (ordinal >= c->properties)
        return fail(error, -EINVAL, NONE, NONE);
    int r = prepared_get(c, ordinal, out, error);
    const struct group *g = at(&c->engine->groups, c->group);
    return r ? r : gb_style_cascade_rank(g->cascade, ordinal, &out->precedence);
}
static struct gb_style_reader reader(const struct context *c)
{
    return (struct gb_style_reader){c->engine->declarations, c, c->properties, prepared_property,
                                    prepared_get};
}
static int get_context(struct gb_style_engine *e, uint64_t parent, struct group *g, uint64_t *out,
                       struct gb_style_error *error)
{
    struct context *p = parent == UINT64_MAX ? nullptr : at(&e->contexts, parent);
    if (!g->count && p && p->empty_child != UINT64_MAX) {
        *out = p->empty_child;
        return 0;
    }
    struct context key = {.parent = parent, .group = g->id};
    struct context *c = RB_FIND(contexts, &e->context_index, &key);
    if (!c) {
        int r = append(e, &e->contexts, (void **)&c);
        if (r)
            return r;
        *c = (struct context){.id = e->contexts.count - 1,
                              .parent = parent,
                              .group = g->id,
                              .empty_child = UINT64_MAX,
                              .engine = e,
                              .edges = {.width = sizeof(struct edge)},
                              .containers = {.width = sizeof(struct container)}};
        r = build_graph(c, g, error);
        if (!r) {
            const struct gb_style_reader values = reader(c);
            r = gb_typography_prepare(&c->typography, &values, p ? p->typography : nullptr,
                                      e->budget - e->allocation, error);
            if (!r)
                e->allocation += gb_typography_allocation(c->typography);
        }
        if (r)
            return r;
        c->box = 0;
        if (g->box_fields) {
            const struct gb_style_reader values = reader(c);
            struct gb_box_profile profile;
            r = gb_box_prepare(&profile, &values, p ? box_profile(e, p->box) : nullptr,
                               e->budget - e->allocation, error);
            if (!r)
                r = box_intern(e, &profile, &c->box);
            if (r)
                return r;
        }
        c->ready = true;
        if (RB_INSERT(contexts, &e->context_index, c))
            abort();
        if (!c->properties)
            c->empty_child = c->id; /* Already normalized for noninherited fields. */
        if (!g->count && p)
            p->empty_child = c->id;
    }
    *out = c->id;
    return 0;
}
static void rollback(struct gb_style_engine *e, uint64_t contexts, uint64_t groups,
                     uint64_t symbols, uint64_t boxes)
{
    for (uint64_t i = e->contexts.count; i > contexts;) {
        struct context *c = at(&e->contexts, --i);
        if (c->ready)
            (void)RB_REMOVE(contexts, &e->context_index, c);
        if (c->parent != UINT64_MAX) {
            struct context *parent = at(&e->contexts, c->parent);
            if (parent->empty_child == c->id)
                parent->empty_child = UINT64_MAX;
        }
        vector_destroy(e, &c->edges);
        vector_destroy(e, &c->containers);
        e->allocation -= gb_typography_allocation(c->typography);
        gb_typography_destroy(&c->typography);
    }
    trim(e, &e->contexts, contexts);
    box_rollback(e, boxes);
    for (uint64_t i = e->groups.count; i > groups;) {
        struct group *g = at(&e->groups, --i);
        (void)RB_REMOVE(groups, &e->group_index, g);
        release(e, g->tables, (size_t)g->count * sizeof(*g->tables));
        e->allocation -= gb_style_cascade_allocation(g->cascade);
        gb_style_cascade_release(g->cascade);
    }
    trim(e, &e->groups, groups);
    for (uint64_t i = e->symbols.count; i > symbols;) {
        struct symbol *s = at(&e->symbols, --i);
        /* All scope changes must have been unwound before symbol reclamation. */
        if (s->source != NONE || s->target != NONE || s->incoming != NONE)
            abort();
        (void)RB_REMOVE(symbols, &e->symbol_index, s);
    }
    trim(e, &e->symbols, symbols);
}
static void engine_release(struct gb_style_engine *e)
{
    if (!e || --e->references)
        return;
    rollback(e, 0, 0, 0, 0);
    release(e, e->base, (size_t)e->base_count * sizeof(*e->base));
    gb_declarations_destroy(&e->declarations);
    if (e->allocation != sizeof(*e))
        abort();
    free_sized(e, sizeof(*e));
}
static size_t map_width(const struct gb_style_sheet *s)
{
    return s->wide ? sizeof(uint64_t) : sizeof(uint32_t);
}
static uint64_t map_get(const struct gb_style_sheet *s, uint64_t node)
{
    return s->wide ? ((const uint64_t *)s->contexts)[node] : ((const uint32_t *)s->contexts)[node];
}
/* Nodes are filled in preorder. Widen only the initialized prefix, preserving
 * the complete u64 context-ID domain and the candidate on allocation failure. */
static int map_set(struct gb_style_sheet *s, uint64_t node, uint64_t context_id)
{
    if (!s->wide && context_id > UINT32_MAX) {
        size_t bytes;
        uint64_t count = gb_view_topology_count(s->topology);
        if (ckd_mul(&bytes, count, sizeof(uint64_t)))
            return -EOVERFLOW;
        uint64_t *wide;
        int r = allocate(s->engine, bytes, (void **)&wide);
        if (r)
            return r;
        for (uint64_t i = 0; i < node; ++i)
            wide[i] = ((const uint32_t *)s->contexts)[i];
        release(s->engine, s->contexts, (size_t)count * sizeof(uint32_t));
        s->contexts = wide;
        s->wide = true;
    }
    if (s->wide)
        ((uint64_t *)s->contexts)[node] = context_id;
    else
        ((uint32_t *)s->contexts)[node] = (uint32_t)context_id;
    return 0;
}
int gb_style_engine_create(struct gb_style_engine **out, struct gb_declarations *declarations,
                           const uint32_t *base, uint32_t count, size_t budget)
{
    if (!out || !declarations || (count && !base))
        return -EINVAL;
    if (budget < sizeof(struct gb_style_engine))
        return -ENOSPC;
    struct gb_style_engine *e = calloc(1, sizeof(*e));
    if (!e)
        return -ENOMEM;
    *e = (struct gb_style_engine){.declarations = declarations,
                                  .references = 1,
                                  .allocation = sizeof(*e),
                                  .budget = budget,
                                  .symbols = {.width = sizeof(struct symbol)},
                                  .groups = {.width = sizeof(struct group)},
                                  .contexts = {.width = sizeof(struct context)}};
    gb_declarations_acquire(declarations);
    e->default_box = gb_box_profile_default();
    int r = allocate(e, (size_t)count * sizeof(*base), (void **)&e->base);
    if (!r) {
        e->base_count = count;
        if (count)
            memcpy(e->base, base, (size_t)count * sizeof(*base));
    }
    if (r) {
        engine_release(e);
        return r;
    }
    *out = e;
    return 0;
}
void gb_style_engine_destroy(struct gb_style_engine **engine)
{
    if (engine) {
        engine_release(*engine);
        *engine = nullptr;
    }
}
size_t gb_style_engine_allocation(const struct gb_style_engine *e)
{
    return e ? e->allocation : 0;
}
uint64_t gb_style_engine_contexts(const struct gb_style_engine *e)
{
    return e ? e->contexts.count : 0;
}
void gb_style_sheet_acquire(struct gb_style_sheet *s)
{
    if (s) {
        if (s->references == SIZE_MAX)
            abort();
        ++s->references;
    }
}
void gb_style_sheet_release(struct gb_style_sheet *s)
{
    if (!s || --s->references)
        return;
    struct gb_style_engine *e = s->engine;
    release(e, s->contexts, (size_t)gb_view_topology_count(s->topology) * map_width(s));
    gb_view_topology_release(s->topology);
    release(e, s, sizeof(*s));
    engine_release(e);
}
static int add_table(struct gb_style_engine *e, struct vector *tables, uint32_t table)
{
    if (table == GB_SCHEMA_NONE)
        return 0;
    int r = reserve(e, tables, tables->count + 1);
    if (!r)
        ((uint32_t *)tables->data)[tables->count++] = table;
    return r;
}
int gb_style_sheet_prepare(struct gb_style_engine *e, const struct gb_view_snapshot *snapshot,
                           struct gb_style_sheet **out, struct gb_style_error *error)
{
    if (error)
        *error = (struct gb_style_error){};
    if (!e || !snapshot || !out)
        return fail(error, -EINVAL, NONE, NONE);
    if (gb_view_program_declarations(gb_view_snapshot_program(snapshot)) != e->declarations)
        return fail(error, -EXDEV, NONE, NONE);
    const struct gb_view_topology *topology = gb_view_snapshot_topology(snapshot);
    if (*out && (*out)->engine == e && (*out)->topology == topology)
        return 0;
    if (e->references == SIZE_MAX)
        return fail(error, -EOVERFLOW, NONE, NONE);
    size_t bytes;
    uint64_t count = gb_view_topology_count(topology);
    if (ckd_mul(&bytes, count, sizeof(uint32_t)))
        return fail(error, -EOVERFLOW, NONE, NONE);
    struct gb_style_sheet *s;
    int r = allocate(e, sizeof(*s), (void **)&s);
    if (r)
        return fail(error, r, NONE, NONE);
    *s = (struct gb_style_sheet){.engine = e, .topology = topology, .references = 1, .wide = false};
    ++e->references;
    gb_view_topology_acquire(topology);
    r = allocate(e, bytes, (void **)&s->contexts);
    uint64_t old_contexts = e->contexts.count, old_groups = e->groups.count,
             old_symbols = e->symbols.count, old_boxes = e->boxes.count;
    struct vector tables = {.width = sizeof(uint32_t)}, undos = {.width = sizeof(struct undo)},
                  scopes = {.width = sizeof(struct scope)};
    const struct gb_view_node *nodes = gb_view_topology_nodes(topology);
    for (uint64_t i = 0; !r && i < count;) {
        while (scopes.count) {
            struct scope f = ((struct scope *)scopes.data)[scopes.count - 1];
            if (f.end > i)
                break;
            unwind(e, &undos, f.undo);
            --scopes.count;
        }
        uint64_t start = i, end = i + gb_view_node_size(&nodes[i]);
        uint64_t parent = i ? map_get(s, i - nodes[i].parent_distance) : UINT64_MAX;
        while (gb_view_node_kind(&nodes[i]) == GB_VIEW_REFERENCE)
            ++i;
        tables.count = 0;
        if (!start)
            for (uint32_t b = 0; !r && b < e->base_count; ++b)
                r = add_table(e, &tables, e->base[b]);
        for (uint64_t n = i + 1; !r && n > start;) {
            const struct gb_decl_node *definition =
                gb_declarations_node(e->declarations, gb_view_node_definition(&nodes[--n]));
            r = add_table(e, &tables, definition->style);
        }
        struct group *g;
        if (!r && tables.count > UINT32_MAX)
            r = -EOVERFLOW;
        if (!r)
            r = get_group(e, tables.data, (uint32_t)tables.count, &g, error);
        size_t checkpoint = undos.count;
        if (!r)
            r = apply_tokens(e, g, &undos);
        if (!r && checkpoint != undos.count) {
            r = reserve(e, &scopes, scopes.count + 1);
            if (!r)
                ((struct scope *)scopes.data)[scopes.count++] = (struct scope){end, checkpoint};
        }
        uint64_t context_id;
        if (!r)
            r = get_context(e, parent, g, &context_id, error);
        if (!r)
            for (uint64_t n = start; !r && n <= i; ++n)
                r = map_set(s, n, context_id);
        ++i;
    }
    unwind(e, &undos, 0);
    vector_destroy(e, &tables);
    vector_destroy(e, &undos);
    vector_destroy(e, &scopes);
    if (r) {
        rollback(e, old_contexts, old_groups, old_symbols, old_boxes);
        gb_style_sheet_release(s);
        if (!error || !error->error)
            fail(error, r, NONE, NONE);
        return r;
    }
    struct gb_style_sheet *old = *out;
    *out = s;
    gb_style_sheet_release(old);
    return 0;
}
const struct gb_view_topology *gb_style_sheet_topology(const struct gb_style_sheet *s)
{
    return s ? s->topology : nullptr;
}
const struct gb_typography *gb_style_sheet_typography(const struct gb_style_sheet *s, uint64_t node)
{
    if (!s || node >= gb_view_topology_count(s->topology))
        return nullptr;
    const struct context *c = at(&s->engine->contexts, map_get(s, node));
    return c->typography;
}
const struct gb_box_profile *gb_style_sheet_box(const struct gb_style_sheet *s, uint64_t node)
{
    if (!s || node >= gb_view_topology_count(s->topology))
        return nullptr;
    const struct context *c = at(&s->engine->contexts, map_get(s, node));
    return box_profile(s->engine, c->box);
}
uint64_t gb_style_sheet_box_count(const struct gb_style_sheet *s)
{
    return s ? s->engine->boxes.count + 1 : 0;
}
uint64_t gb_style_sheet_context_count(const struct gb_style_sheet *s)
{
    return s ? s->engine->contexts.count : 0;
}
uint64_t gb_style_sheet_context(const struct gb_style_sheet *s, uint64_t node)
{
    return !s || node >= gb_view_topology_count(s->topology) ? UINT64_MAX : map_get(s, node);
}
uint64_t gb_style_sheet_context_parent(const struct gb_style_sheet *s, uint64_t context)
{
    if (!s || context >= s->engine->contexts.count)
        return UINT64_MAX;
    return ((const struct context *)at(&s->engine->contexts, context))->parent;
}
const struct gb_typography *gb_style_sheet_context_typography(const struct gb_style_sheet *s,
                                                              uint64_t context)
{
    if (!s || context >= s->engine->contexts.count)
        return nullptr;
    return ((const struct context *)at(&s->engine->contexts, context))->typography;
}
int gb_style_sheet_context_reader(const struct gb_style_sheet *s, uint64_t context,
                                  struct gb_style_reader *out)
{
    if (!s || !out || context >= s->engine->contexts.count)
        return -EINVAL;
    *out = reader(at(&s->engine->contexts, context));
    return 0;
}
uint64_t gb_style_sheet_box_index(const struct gb_style_sheet *s, uint64_t node)
{
    if (!s || node >= gb_view_topology_count(s->topology))
        return UINT64_MAX;
    const struct context *c = at(&s->engine->contexts, map_get(s, node));
    return c->box;
}
const struct gb_box_profile *gb_style_sheet_box_at(const struct gb_style_sheet *s, uint64_t index)
{
    return !s || index > s->engine->boxes.count ? nullptr : box_profile(s->engine, index);
}
int gb_style_sheet_reader(const struct gb_style_sheet *s, uint64_t node,
                          struct gb_style_reader *out)
{
    if (!s || !out || node >= gb_view_topology_count(s->topology))
        return -EINVAL;
    *out = reader(at(&s->engine->contexts, map_get(s, node)));
    return 0;
}
