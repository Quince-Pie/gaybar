#include "view_private.h"
#include <errno.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>

struct occurrence {
    struct gb_bytes name;
    uint32_t provider, table_flags, destination;
};
static int failure(struct gb_view_error *error, int code, uint32_t definition, uint32_t source)
{
    if (error)
        *error = (struct gb_view_error){code, definition, source};
    return code;
}
static int source_order(uint32_t provider, struct gb_bytes name, uint32_t other_provider,
                        struct gb_bytes other)
{
    if (provider != other_provider)
        return (provider > other_provider) - (provider < other_provider);
    uint32_t n = name.length < other.length ? name.length : other.length;
    int order = n ? memcmp(name.data, other.data, n) : 0;
    return order ? order : (name.length > other.length) - (name.length < other.length);
}
static int compare(const struct occurrence *a, const struct occurrence *b)
{
    return source_order(a->provider, a->name, b->provider, b->name);
}
static void swap(struct occurrence *a, struct occurrence *b)
{
    struct occurrence temporary = *a;
    *a = *b;
    *b = temporary;
}
static void sift(struct occurrence *items, uint32_t count, uint32_t root)
{
    while (root < count / 2) {
        uint32_t child = root * 2 + 1;
        if (child + 1 < count && compare(&items[child], &items[child + 1]) < 0)
            ++child;
        if (compare(&items[root], &items[child]) >= 0)
            break;
        swap(&items[root], &items[child]);
        root = child;
    }
}
static void sort(struct occurrence *items, uint32_t count)
{
    for (uint32_t i = count / 2; i; --i)
        sift(items, count, i - 1);
    for (uint32_t i = count; i > 1; --i) {
        swap(&items[0], &items[i - 1]);
        sift(items, i - 1, 0);
    }
}
void gb_view_program_acquire(struct gb_view_program *p)
{
    if (p) {
        if (p->references == SIZE_MAX)
            abort();
        ++p->references;
    }
}
void gb_view_program_release(struct gb_view_program *p)
{
    if (!p || --p->references)
        return;
    gb_declarations_destroy(&p->declarations);
    free_sized(p->offsets, ((size_t)p->nodes + p->action_count) * sizeof(*p->offsets));
    free_sized(p->relocation, (size_t)p->edges * sizeof(*p->relocation));
    free_sized(p->sources, (size_t)p->source_count * sizeof(*p->sources));
    free_sized(p, sizeof(*p));
}
size_t gb_view_program_allocation(const struct gb_view_program *p)
{
    return p ? p->allocation : 0;
}
const struct gb_declarations *gb_view_program_declarations(const struct gb_view_program *p)
{
    return p ? p->declarations : nullptr;
}
uint32_t gb_view_program_sources(const struct gb_view_program *p)
{
    return p ? p->source_count : 0;
}
int gb_view_program_source(const struct gb_view_program *p, uint32_t slot,
                           struct gb_view_source_info *out)
{
    if (!p || slot >= p->source_count || !out)
        return -EINVAL;
    const struct view_source *s = &p->sources[slot];
    *out = (struct gb_view_source_info){.provider = s->provider};
    if (s->table_flags & GB_VIEW_SOURCE_IDENTITY)
        return 0;
    struct gb_config_value v;
    int r = gb_config_get(gb_declarations_input(p->declarations),
                          s->table_flags & ~GB_VIEW_SOURCE_REPEAT, &v);
    if (r)
        return r;
    out->name = v.text;
    out->model = true;
    out->repeated = (s->table_flags & GB_VIEW_SOURCE_REPEAT) != 0;
    return 0;
}
uint32_t gb_view_program_model_slot(const struct gb_view_program *p, uint32_t provider,
                                    struct gb_bytes name)
{
    uint32_t lo = 0, hi = gb_view_program_sources(p);
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        struct gb_view_source_info info;
        if (gb_view_program_source(p, mid, &info))
            return UINT32_MAX;
        int order = source_order(provider, name, info.provider, info.name);
        if (!order)
            return info.model ? mid : UINT32_MAX;
        if (order < 0)
            hi = mid;
        else
            lo = mid + 1;
    }
    return UINT32_MAX;
}
int gb_view_program_action_sources(const struct gb_view_program *p, uint32_t action,
                                   uint32_t *target, const uint32_t **sources)
{
    if (!p || action >= p->action_count || !target || !sources)
        return -EINVAL;
    struct gb_decl_action_program program;
    int r = gb_declarations_action_program(p->declarations, action, &program);
    if (r)
        return r;
    uint32_t offset = p->offsets[(size_t)p->nodes + action];
    if (offset == GB_SCHEMA_NONE) {
        *target = GB_SCHEMA_NONE;
        *sources = nullptr;
        return 0;
    }
    *target = p->relocation[offset];
    *sources = program.bindings.source_count ? p->relocation + offset + 1 : nullptr;
    return 0;
}
int gb_view_program_create(struct gb_view_program **out, struct gb_declarations *d, size_t budget,
                           struct gb_view_error *error)
{
    if (!out)
        return -EINVAL;
    *out = nullptr;
    if (error)
        *error = (struct gb_view_error){};
    if (!d)
        return failure(error, -EINVAL, GB_SCHEMA_NONE, GB_SCHEMA_NONE);
    uint32_t count = gb_declarations_node_count(d), edges = 0,
             actions = gb_declarations_action_count(d);
    if ((uint64_t)count > (uint64_t)GB_VIEW_DEFINITION_MASK + 1)
        return failure(error, -EINVAL, GB_SCHEMA_NONE, GB_SCHEMA_NONE); /* producer invariant */
    for (uint32_t i = 0; i < count; ++i) {
        const struct gb_decl_node *n = gb_declarations_node(d, i);
        uint32_t add = n->kind == GB_VIEW_REPEAT;
        if (n->flags & GB_NODE_CONTENT_PLAN) {
            struct gb_decl_content_program text;
            int r = gb_declarations_content_program(d, i, &text);
            if (r)
                return failure(error, r, i, n->source);
            add = text.program.source_count;
        }
        struct gb_decl_node_when when;
        int wr = gb_declarations_node_when(d, i, &when);
        if (wr < 0)
            return failure(error, wr, i, n->source);
        if (wr > 0 && ckd_add(&add, add, 1))
            return failure(error, -EOVERFLOW, i, n->source);
        if (ckd_add(&edges, edges, add))
            return failure(error, -EOVERFLOW, i, n->source);
    }
    for (uint32_t i = 0; i < actions; ++i) {
        if (gb_action_is_popup(gb_declarations_action(d, i)))
            continue;
        struct gb_decl_action_program program;
        int r = gb_declarations_action_program(d, i, &program);
        if (r)
            return failure(error, r, GB_SCHEMA_NONE, GB_SCHEMA_NONE);
        if (ckd_add(&edges, edges, program.bindings.source_count) || ckd_add(&edges, edges, 1))
            return failure(error, -EOVERFLOW, GB_SCHEMA_NONE, GB_SCHEMA_NONE);
    }
    size_t fixed, temporary, map;
    if (ckd_mul(&fixed, (size_t)count + actions, sizeof(uint32_t)) ||
        ckd_add(&fixed, fixed, sizeof(struct gb_view_program)) ||
        ckd_mul(&map, (size_t)edges, sizeof(uint32_t)) || ckd_add(&fixed, fixed, map) ||
        ckd_mul(&temporary, (size_t)edges, sizeof(struct occurrence)))
        return failure(error, -EOVERFLOW, GB_SCHEMA_NONE, GB_SCHEMA_NONE);
    if (fixed > budget || temporary > budget - fixed)
        return failure(error, -ENOSPC, GB_SCHEMA_NONE, GB_SCHEMA_NONE);
    struct gb_view_program *p = calloc(1, sizeof(*p));
    if (!p)
        return failure(error, -ENOMEM, GB_SCHEMA_NONE, GB_SCHEMA_NONE);
    *p = (struct gb_view_program){.references = 1,
                                  .allocation = fixed,
                                  .declarations = d,
                                  .nodes = count,
                                  .edges = edges,
                                  .action_count = actions};
    gb_declarations_acquire(d);
    p->offsets =
        count || actions ? malloc(((size_t)count + actions) * sizeof(*p->offsets)) : nullptr;
    p->relocation = edges ? malloc(map) : nullptr;
    struct occurrence *occurrences = edges ? malloc(temporary) : nullptr;
    int r = 0;
    if (((count || actions) && !p->offsets) || (edges && (!p->relocation || !occurrences))) {
        r = failure(error, -ENOMEM, GB_SCHEMA_NONE, GB_SCHEMA_NONE);
        goto done;
    }
    uint32_t at = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const struct gb_decl_node *n = gb_declarations_node(d, i);
        struct gb_decl_content_program text = {};
        uint32_t local = n->kind == GB_VIEW_REPEAT;
        if (n->flags & GB_NODE_CONTENT_PLAN) {
            r = gb_declarations_content_program(d, i, &text);
            if (r)
                goto done;
            local = text.program.source_count;
        }
        p->offsets[i] = at;
        for (uint32_t j = 0; j < local; ++j) {
            if (at >= edges || !occurrences || (n->kind != GB_VIEW_REPEAT && !text.sources)) {
                r = failure(error, -EPROTO, i, n->source);
                goto done;
            }
            uint32_t provider =
                n->kind == GB_VIEW_REPEAT ? n->repeat.provider : text.sources[j].provider;
            uint32_t table = n->kind == GB_VIEW_REPEAT ? n->repeat.table : text.sources[j].table;
            struct gb_config_value v;
            r = gb_config_get(gb_declarations_input(d), table, &v);
            /* The declaration producer already established nonempty, non-NUL
             * UTF-8 model names. Preserve and consume that invariant. */
            if (r || v.kind != GB_CONFIG_STRING) {
                r = failure(error, r ? r : -EINVAL, i, table);
                goto done;
            }
            occurrences[at] = (struct occurrence){
                v.text, provider, table | (n->kind == GB_VIEW_REPEAT ? GB_VIEW_SOURCE_REPEAT : 0),
                at};
            ++at;
        }
        struct gb_decl_node_when when;
        int wr = gb_declarations_node_when(d, i, &when);
        if (wr < 0) {
            r = failure(error, wr, i, n->source);
            goto done;
        }
        if (wr > 0) {
            if (at >= edges || !occurrences) {
                r = failure(error, -EPROTO, i, n->source);
                goto done;
            }
            struct gb_config_value v;
            r = gb_config_get(gb_declarations_input(d), when.source.table, &v);
            if (r || v.kind != GB_CONFIG_STRING || !v.text.length) {
                r = failure(error, r ? r : -EINVAL, i, when.source.table);
                goto done;
            }
            occurrences[at] = (struct occurrence){v.text, when.source.provider,
                                                  when.source.table | GB_VIEW_SOURCE_REPEAT, at};
            ++at;
        }
    }
    for (uint32_t i = 0; i < actions; ++i) {
        const struct gb_decl_action *action = gb_declarations_action(d, i);
        if (gb_action_is_popup(action)) {
            p->offsets[(size_t)count + i] = GB_SCHEMA_NONE;
            continue;
        }
        struct gb_decl_action_program program;
        r = gb_declarations_action_program(d, i, &program);
        if (r)
            goto done;
        if (at >= edges || !occurrences) {
            r = failure(error, -EPROTO, GB_SCHEMA_NONE, GB_SCHEMA_NONE);
            goto done;
        }
        p->offsets[(size_t)count + i] = at;
        occurrences[at] = (struct occurrence){.provider = action->provider,
                                              .table_flags = GB_VIEW_SOURCE_IDENTITY,
                                              .destination = at};
        ++at;
        for (uint32_t j = 0; j < program.bindings.source_count; ++j) {
            if (at >= edges || !occurrences || !program.sources) {
                r = failure(error, -EPROTO, GB_SCHEMA_NONE, GB_SCHEMA_NONE);
                goto done;
            }
            const struct gb_decl_model_source *source = &program.sources[j];
            struct gb_config_value table;
            r = gb_config_get(gb_declarations_input(d), source->table, &table);
            if (r || table.kind != GB_CONFIG_STRING || !table.text.length) {
                r = failure(error, r ? r : -EINVAL, GB_SCHEMA_NONE, source->table);
                goto done;
            }
            occurrences[at] = (struct occurrence){table.text, source->provider, source->table, at};
            ++at;
        }
    }
    if (at != edges)
        abort();
    sort(occurrences, edges);
    for (uint32_t i = 0; i < edges; ++i)
        if (!i || compare(&occurrences[i - 1], &occurrences[i]))
            ++p->source_count;
    size_t sources = (size_t)p->source_count * sizeof(*p->sources);
    if (sources > budget - fixed - temporary) {
        r = failure(error, -ENOSPC, GB_SCHEMA_NONE, GB_SCHEMA_NONE);
        goto done;
    }
    p->sources = sources ? malloc(sources) : nullptr;
    if (sources && !p->sources) {
        r = failure(error, -ENOMEM, GB_SCHEMA_NONE, GB_SCHEMA_NONE);
        goto done;
    }
    p->allocation += sources;
    uint32_t slot = 0;
    for (uint32_t i = 0; i < edges; ++i) {
        if (!i || compare(&occurrences[i - 1], &occurrences[i])) {
            if (i)
                ++slot;
            p->sources[slot] =
                (struct view_source){occurrences[i].provider, occurrences[i].table_flags};
        } else {
            p->sources[slot].table_flags |= occurrences[i].table_flags & GB_VIEW_SOURCE_REPEAT;
        }
        p->relocation[occurrences[i].destination] = slot;
    }
done:
    free_sized(occurrences, temporary);
    if (r) {
        gb_view_program_release(p);
        return r;
    }
    *out = p;
    return 0;
}
