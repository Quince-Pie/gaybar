#include "broker/block.h"
#include "protocol/abi.h"
#include "protocol/action.h"
#include "protocol/frame.h"
#include "protocol/image.h"
#include "protocol/pixels.h"
#include "protocol/wallpaper.h"
#include "schema_private.h"
#include <errno.h>
#include <float.h>
#include <math.h>
#include <stdckdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
static int problem(struct gb_declarations *d, uint32_t source, int error, const char *message)
{
    if (error >= 0)
        abort(); /* An error path cannot authorize use of an unprepared output. */
    struct gb_config_value v = {};
    if (source != GB_SCHEMA_NONE) {
        int r = gb_config_get(&d->input, source, &v);
        (void)r;
    }
    *d->error = (struct gb_schema_error){.error = error, .start = v.start, .end = v.end};
    snprintf(d->error->message, sizeof(d->error->message), "%s", message);
    return error;
}
static int reserve(struct gb_declarations *d, void **memory, size_t old, size_t bytes)
{
    size_t globs = gb_globs_allocation(d->globs);
    if (d->allocation > d->budget || globs > d->budget - d->allocation || bytes < old ||
        bytes - old > d->budget - d->allocation - globs)
        return problem(d, GB_SCHEMA_NONE, -ENOSPC, "declaration allocation quota exceeded");
    if (!bytes)
        return 0;
    void *p = realloc(*memory, bytes);
    if (!p)
        return problem(d, GB_SCHEMA_NONE, -ENOMEM, "declaration allocation failed");
    *memory = p;
    d->allocation += bytes - old;
    return 0;
}
static int grow(struct gb_declarations *d, void **memory, uint32_t *capacity, uint32_t need,
                size_t item)
{
    if (need <= *capacity)
        return 0;
    uint32_t n = *capacity ? *capacity : 16;
    while (n < need)
        if (ckd_mul(&n, n, 2)) {
            n = need;
            break;
        }
    size_t size;
    if (ckd_mul(&size, (size_t)n, item))
        return -EOVERFLOW;
    int r = reserve(d, memory, (size_t)*capacity * item, size);
    if (!r)
        *capacity = n;
    return r;
}
static struct gb_config_value value(const struct gb_declarations *d, uint32_t source)
{
    struct gb_config_value v = {};
    if (gb_config_get(&d->input, source, &v))
        abort();
    return v;
}
static uint32_t member(const struct gb_declarations *d, uint32_t table, const char *name)
{
    if (table == GB_SCHEMA_NONE)
        return GB_SCHEMA_NONE;
    uint32_t id;
    int r = gb_config_find(&d->input, table,
                           (struct gb_bytes){(const uint8_t *)name, (uint32_t)strlen(name)}, &id);
    return r ? GB_SCHEMA_NONE : id;
}
static bool equal(struct gb_bytes a, const char *b)
{
    size_t n = strlen(b);
    return a.length == n && (!n || !memcmp(a.data, b, n));
}
static int fields(struct gb_declarations *d, uint32_t table, const char *const *names, size_t count)
{
    struct gb_config_value v = value(d, table);
    if (v.kind != GB_CONFIG_TABLE)
        return problem(d, table, -EINVAL, "expected a table");
    for (uint32_t i = 0; i < v.children.count; ++i) {
        uint32_t id = v.children.first + i;
        struct gb_config_value child = value(d, id);
        size_t j = 0;
        for (; j < count; ++j)
            if (equal(child.key, names[j]))
                break;
        if (j == count)
            return problem(d, id, -EINVAL, "unknown declaration field");
    }
    return 0;
}
static int table(struct gb_declarations *d, uint32_t id)
{
    return id == GB_SCHEMA_NONE || value(d, id).kind == GB_CONFIG_TABLE
               ? 0
               : problem(d, id, -EINVAL, "expected an option table");
}
static int string(struct gb_declarations *d, uint32_t id, bool empty, struct gb_bytes *out)
{
    if (id == GB_SCHEMA_NONE)
        return problem(d, id, -EINVAL, "missing required string");
    struct gb_config_value v = value(d, id);
    if (v.kind != GB_CONFIG_STRING || (!empty && !v.text.length) ||
        memchr(v.text.data, 0, v.text.length))
        return problem(d, id, -EINVAL, "expected a non-NUL string");
    *out = v.text;
    return 0;
}
static int choice(struct gb_declarations *d, uint32_t id, const char *const *choices, size_t count,
                  uint8_t *out)
{
    struct gb_bytes text;
    int r = string(d, id, false, &text);
    if (r < 0)
        return r;
    for (size_t i = 0; i < count; ++i)
        if (equal(text, choices[i])) {
            *out = (uint8_t)i;
            return 0;
        }
    return problem(d, id, -EINVAL, "unsupported declaration value");
}
static int numeric(struct gb_declarations *d, uint32_t id, bool negative, double *out)
{
    struct gb_config_value v = value(d, id);
    double n;
    if (v.kind == GB_CONFIG_F64)
        memcpy(&n, &v.bits, 8);
    else if (v.kind == GB_CONFIG_I64) {
        int64_t integer;
        memcpy(&integer, &v.bits, 8);
        n = (double)integer;
        if ((long double)n != (long double)integer)
            return problem(d, id, -ERANGE, "integer geometry is not exactly representable");
    } else if (v.kind == GB_CONFIG_U64) {
        n = (double)v.bits;
        if ((long double)n != (long double)v.bits)
            return problem(d, id, -ERANGE, "integer geometry is not exactly representable");
    } else
        return problem(d, id, -EINVAL, "expected numeric geometry");
    if (!isfinite(n) || (!negative && n < 0))
        return problem(d, id, -ERANGE, "geometry outside its valid range");
    *out = n;
    return 0;
}
static int boolean(struct gb_declarations *d, uint32_t id, bool *out)
{
    struct gb_config_value v = value(d, id);
    if (v.kind != GB_CONFIG_BOOL)
        return problem(d, id, -EINVAL, "expected a boolean");
    *out = v.bits != 0;
    return 0;
}
static uint32_t lookup_provider(const struct gb_declarations *d, struct gb_bytes name)
{
    uint32_t low = 0, high = d->provider_count;
    while (low < high) {
        uint32_t mid = low + (high - low) / 2;
        struct gb_bytes key = value(d, d->providers[mid].source).key;
        uint32_t n = key.length < name.length ? key.length : name.length;
        int r = n ? memcmp(key.data, name.data, n) : 0;
        if (!r)
            r = (key.length > name.length) - (key.length < name.length);
        if (r < 0)
            low = mid + 1;
        else if (r > 0)
            high = mid;
        else
            return mid;
    }
    return GB_SCHEMA_NONE;
}
uint32_t gb_declarations_find_provider(const struct gb_declarations *d, struct gb_bytes name)
{
    return d && (!name.length || name.data) ? lookup_provider(d, name) : GB_SCHEMA_NONE;
}
static uint32_t lookup_view(const struct gb_declarations *d, struct gb_bytes name)
{
    uint32_t low = 0, high = d->view_count;
    while (low < high) {
        uint32_t mid = low + (high - low) / 2;
        struct gb_bytes key = value(d, d->views[mid].source).key;
        uint32_t n = key.length < name.length ? key.length : name.length;
        int r = n ? memcmp(key.data, name.data, n) : 0;
        if (!r)
            r = (key.length > name.length) - (key.length < name.length);
        if (r < 0)
            low = mid + 1;
        else if (r > 0)
            high = mid;
        else
            return mid;
    }
    return GB_SCHEMA_NONE;
}
static int provider_reference(struct gb_declarations *d, uint32_t source, uint32_t *out)
{
    struct gb_bytes name;
    int r = string(d, source, false, &name);
    if (r < 0)
        return r;
    uint32_t id = lookup_provider(d, name);
    if (id == GB_SCHEMA_NONE)
        return problem(d, source, -ENOENT, "unknown provider reference");
    *out = id;
    return 0;
}
static int keyboard_limits(struct gb_declarations *d, uint32_t table_id)
{
    if (table_id == GB_SCHEMA_NONE)
        return 0;
    static const char *const names[] = {"metadata_bytes",   "address_bytes", "total_address_bytes",
                                        "timeout",          "output_bytes",  "batch_keys",
                                        "composition_bytes"};
    int r = fields(d, table_id, names, 7);
    if (r)
        return r;
    struct gb_keyboard_limits *p = &d->runtime.keyboard;
    uint32_t composition = member(d, table_id, "composition_bytes");
    if (composition != GB_SCHEMA_NONE &&
        (r = gb_config_size_bytes(&d->input, composition, &d->runtime.composition_bytes)))
        return problem(d, composition, r, "invalid composition budget");
    uint64_t value[6] = {p->metadata_bytes, p->address_bytes, p->total_address_bytes,
                         p->timeout_ns,     p->output_bytes,  p->batch_keys};
    for (unsigned i = 0; i < 6; ++i) {
        uint32_t id = member(d, table_id, names[i]);
        if (id == GB_SCHEMA_NONE)
            continue;
        r = i == 5   ? gb_config_u64(&d->input, id, &value[i])
            : i == 3 ? gb_config_duration_ns(&d->input, id, &value[i])
                     : gb_config_size_bytes(&d->input, id, &value[i]);
        if (r || (i >= 4 && value[i] > UINT32_MAX))
            return problem(d, id, r ? r : -ERANGE, "invalid keyboard resource policy");
    }
    *p = (struct gb_keyboard_limits){(size_t)value[0], value[1],           value[2],
                                     value[3],         (uint32_t)value[4], (uint32_t)value[5]};
    return gb_keyboard_limits_valid(p)
               ? 0
               : problem(d, table_id, -EINVAL, "inconsistent keyboard limits");
}
static int restart_policy(struct gb_declarations *d, uint32_t table_id, struct gb_decl_restart *out)
{
    if (table_id == GB_SCHEMA_NONE)
        return 0;
    static const char *const names[] = {"enabled",     "max_attempts", "initial_backoff",
                                        "max_backoff", "window",       "restart_uninitialized"};
    int r = fields(d, table_id, names, sizeof(names) / sizeof(*names));
    if (r)
        return r;
    struct gb_decl_restart p = *out;
    uint32_t id = member(d, table_id, "enabled");
    if (id != GB_SCHEMA_NONE) {
        bool enabled = true;
        if ((r = boolean(d, id, &enabled)))
            return r;
        p.disabled = !enabled;
    }
    id = member(d, table_id, "restart_uninitialized");
    if (id != GB_SCHEMA_NONE && (r = boolean(d, id, &p.restart_uninitialized)))
        return r;
    id = member(d, table_id, "max_attempts");
    if (id != GB_SCHEMA_NONE) {
        uint64_t n = 0;
        if ((r = gb_config_u64(&d->input, id, &n)) || !n || n > UINT32_MAX)
            return problem(d, id, r ? r : -ERANGE, "restart max_attempts must be 1..UINT32_MAX");
        p.max_attempts = (uint32_t)n;
    }
    const char *const durations[] = {"initial_backoff", "max_backoff", "window"};
    uint64_t *targets[] = {&p.initial_backoff_ns, &p.max_backoff_ns, &p.window_ns};
    for (unsigned i = 0; i < 3; ++i) {
        id = member(d, table_id, durations[i]);
        if (id != GB_SCHEMA_NONE &&
            ((r = gb_config_duration_ns(&d->input, id, targets[i])) || !*targets[i]))
            return problem(d, id, r ? r : -ERANGE, "restart duration must be positive");
    }
    if (p.initial_backoff_ns && p.max_backoff_ns && p.max_backoff_ns < p.initial_backoff_ns)
        return problem(d, member(d, table_id, "max_backoff"), -EINVAL,
                       "restart max_backoff cannot be less than initial_backoff");
    *out = p;
    return 0;
}
static int runtime(struct gb_declarations *d, uint32_t root)
{
    static const char *const top[] = {"schema",    "runtime", "theme",   "aliases",
                                      "providers", "views",   "outputs", "wallpaper"};
    int r = fields(d, root, top, sizeof(top) / sizeof(*top));
    if (r < 0)
        return r;
    uint32_t id = member(d, root, "schema");
    uint64_t schema;
    if (id == GB_SCHEMA_NONE || gb_config_u64(&d->input, id, &schema) || schema != 1)
        return problem(d, id, -EPROTONOSUPPORT, "configuration schema must equal 1");
    d->runtime = (struct gb_decl_runtime){.renderer = GB_RENDERER_AUTO,
                                          .theme = member(d, root, "theme"),
                                          .keyboard = gb_keyboard_default_limits(),
                                          .composition_bytes = 4u << 20};
    if ((r = table(d, d->runtime.theme)) < 0)
        return r;
    uint32_t options = member(d, root, "runtime");
    if (options == GB_SCHEMA_NONE)
        return 0;
    static const char *const names[] = {"kernel_series",
                                        "module_abi",
                                        "reactor",
                                        "renderer",
                                        "module_failure_domain",
                                        "keyboard",
                                        "share_worker_group",
                                        "restart",
                                        "arena_bytes",
                                        "cache_bytes",
                                        "gpu_bytes",
                                        "view_bytes",
                                        "text_bytes",
                                        "registry_bytes",
                                        "service_bytes",
                                        "wasm_bytes",
                                        "buffers",
                                        "max_instances",
                                        "starting_limit"};
    if ((r = fields(d, options, names, sizeof(names) / sizeof(*names))) < 0)
        return r;
    r = keyboard_limits(d, member(d, options, "keyboard"));
    if (r)
        return r;
    uint32_t share_id = member(d, options, "share_worker_group");
    bool explicit_share = share_id != GB_SCHEMA_NONE;
    if (explicit_share && (r = boolean(d, share_id, &d->runtime.share_worker_group)))
        return r;
    if ((r = restart_policy(d, member(d, options, "restart"), &d->runtime.restart)))
        return r;
    id = member(d, options, "module_abi");
    if (id != GB_SCHEMA_NONE &&
        (gb_config_u64(&d->input, id, &schema) || schema != GB_PROVIDER_ABI))
        return problem(d, id, -EPROTONOSUPPORT, "module ABI mismatch");
    const char *fields_to_check[] = {"kernel_series", "reactor"};
    const char *expected[] = {"6.18", "deferred"};
    for (unsigned i = 0; i < 2; ++i) {
        id = member(d, options, fields_to_check[i]);
        if (id != GB_SCHEMA_NONE) {
            struct gb_bytes v;
            if ((r = string(d, id, false, &v)) < 0)
                return r;
            if (!equal(v, expected[i]))
                return problem(d, id, -ENOTSUP, "unsupported runtime policy");
        }
    }
    id = member(d, options, "module_failure_domain");
    if (id != GB_SCHEMA_NONE) {
        struct gb_bytes v;
        if ((r = string(d, id, false, &v)) < 0)
            return r;
        if (equal(v, "provider")) {
            if (explicit_share && d->runtime.share_worker_group)
                return problem(d, id, -EINVAL,
                               "conflicting module_failure_domain and share_worker_group");
        } else if (equal(v, "group") || equal(v, "shared-group")) {
            if (explicit_share && !d->runtime.share_worker_group)
                return problem(d, id, -EINVAL,
                               "conflicting module_failure_domain and share_worker_group");
            d->runtime.share_worker_group = true;
        } else
            return problem(d, id, -ENOTSUP, "unsupported runtime policy");
    }
    const char *const size_keys[] = {"arena_bytes",   "cache_bytes", "gpu_bytes",
                                     "view_bytes",    "text_bytes",  "registry_bytes",
                                     "service_bytes", "wasm_bytes"};
    uint64_t *const size_targets[] = {&d->runtime.arena_bytes,   &d->runtime.cache_bytes,
                                      &d->runtime.gpu_bytes,     &d->runtime.view_bytes,
                                      &d->runtime.text_bytes,    &d->runtime.registry_bytes,
                                      &d->runtime.service_bytes, &d->runtime.wasm_bytes};
    for (unsigned i = 0; i < sizeof(size_keys) / sizeof(*size_keys); ++i) {
        id = member(d, options, size_keys[i]);
        if (id != GB_SCHEMA_NONE &&
            ((r = gb_config_size_bytes(&d->input, id, size_targets[i])) || !*size_targets[i]))
            return problem(d, id, r ? r : -ERANGE, "runtime memory budget must be positive bytes");
    }
    const char *const count_keys[] = {"buffers", "max_instances", "starting_limit"};
    const uint64_t count_max[] = {64, 65536, 1024};
    uint32_t *const count_targets[] = {&d->runtime.buffers, &d->runtime.max_instances,
                                       &d->runtime.starting_limit};
    for (unsigned i = 0; i < 3; ++i) {
        id = member(d, options, count_keys[i]);
        uint64_t val = 0;
        if (id != GB_SCHEMA_NONE) {
            if ((r = gb_config_u64(&d->input, id, &val)) || !val || val > count_max[i])
                return problem(d, id, r ? r : -ERANGE, "runtime count limit out of range");
            *count_targets[i] = (uint32_t)val;
        }
    }
    id = member(d, options, "renderer");
    if (id != GB_SCHEMA_NONE) {
        static const char *const renderers[] = {"skia-software-sdr", "skia-graphite-vulkan",
                                                "auto"};
        uint8_t selected;
        if ((r = choice(d, id, renderers, 3, &selected)) < 0)
            return r;
        d->runtime.renderer = (enum gb_runtime_renderer)selected;
        d->runtime.explicit_renderer = true;
    }
    return 0;
}
#include "provider_compile.h"
static int providers(struct gb_declarations *d, uint32_t root)
{
    uint32_t node = member(d, root, "providers");
    if (node == GB_SCHEMA_NONE)
        return 0;
    int r = table(d, node);
    if (r < 0)
        return r;
    struct gb_config_value collection = value(d, node);
    uint32_t count = collection.children.count;
    r = reserve(d, (void **)&d->providers, 0, (size_t)count * sizeof(*d->providers));
    if (r < 0)
        return r;
    d->provider_count = count;
    if ((r = reserve(d, (void **)&d->provider_plans, 0,
                     (size_t)count * sizeof(*d->provider_plans))) < 0)
        return r;
    static const char *const names[] = {"module", "scope",  "start",   "config",
                                        "grants", "limits", "imports", "restart"};
    static const char *const scopes[] = {"global", "output", "seat"};
    static const char *const starts[] = {"eager", "on-demand"};
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t source = collection.children.first + i;
        struct gb_config_value definition = value(d, source);
        if (!definition.key.length || memchr(definition.key.data, 0, definition.key.length))
            return problem(d, source, -EINVAL, "invalid provider name");
        if ((r = fields(d, source, names, sizeof(names) / sizeof(*names))) < 0)
            return r;
        struct gb_decl_restart prov_restart = d->runtime.restart;
        if ((r = restart_policy(d, member(d, source, "restart"), &prov_restart)) < 0)
            return r;
        struct gb_decl_provider p = {.source = source,
                                     .module = member(d, source, "module"),
                                     .config = member(d, source, "config"),
                                     .grants = member(d, source, "grants"),
                                     .limits = member(d, source, "limits")};
        struct gb_bytes module;
        if ((r = string(d, p.module, false, &module)) < 0)
            return r;
        if ((r = table(d, p.config)) < 0 || (r = table(d, p.grants)) < 0 ||
            (r = table(d, p.limits)) < 0)
            return r;
        uint32_t id = member(d, source, "scope");
        uint8_t selected;
        if (id != GB_SCHEMA_NONE) {
            if ((r = choice(d, id, scopes, 3, &selected)) < 0)
                return r;
            p.scope = (enum gb_provider_scope)selected;
        }
        id = member(d, source, "start");
        if (id != GB_SCHEMA_NONE) {
            if ((r = choice(d, id, starts, 2, &selected)) < 0)
                return r;
            p.start = (enum gb_provider_start)selected;
        }
        if ((r = provider_plan_compile(d, &p, i, module, &prov_restart)) < 0)
            return r;
        d->providers[i] = p;
        ++d->provider_buckets[(unsigned)p.scope * 2 + p.start];
    }
    if ((r = reserve(d, (void **)&d->provider_order, 0,
                     (size_t)count * sizeof(*d->provider_order))) < 0)
        return r;
    uint32_t cursors[6], first = 0;
    for (unsigned i = 0; i < 6; ++i) {
        cursors[i] = first;
        first += d->provider_buckets[i];
    }
    for (uint32_t i = 0; i < count; ++i) {
        const struct gb_decl_provider *p = &d->providers[i];
        d->provider_order[cursors[(unsigned)p->scope * 2 + p->start]++] = i;
    }
    return 0;
}
struct binding_source_options {
    uint64_t row;
    uint32_t provider, table;
    bool current;
};
static int source_options(struct gb_declarations *d, uint32_t source,
                          struct binding_source_options *out)
{
    *out = (struct binding_source_options){.provider = GB_SCHEMA_NONE, .table = GB_SCHEMA_NONE};
    if (source == GB_SCHEMA_NONE) {
        return 0;
    }
    static const char *const fields_[] = {"provider", "table", "row"};
    int r = fields(d, source, fields_, 3);
    if (r < 0)
        return r;
    if ((r = provider_reference(d, member(d, source, "provider"), &out->provider)) < 0)
        return r;
    struct gb_bytes text;
    out->table = member(d, source, "table");
    if ((r = string(d, out->table, false, &text)) < 0)
        return r;
    uint32_t row = member(d, source, "row");
    if (row != GB_SCHEMA_NONE) {
        struct gb_config_value v = value(d, row);
        uint64_t n;
        if (v.kind == GB_CONFIG_STRING) {
            if (equal(v.text, "current")) {
                out->current = true;
                return 0;
            }
            if (!v.text.length)
                return problem(d, row, -EINVAL, "empty row ID");
            n = 0;
            for (uint32_t i = 0; i < v.text.length; ++i)
                if (v.text.data[i] < '0' || v.text.data[i] > '9' || ckd_mul(&n, n, 10) ||
                    ckd_add(&n, n, v.text.data[i] - '0'))
                    return problem(d, row, -ERANGE, "row ID outside u64 range");
        } else if (gb_config_u64(&d->input, row, &n))
            return problem(d, row, -EINVAL, "invalid row ID");
        out->row = n;
    }
    return 0;
}
#include "binding_compile.h"
/* Action compilation consumes the binding interner above. */
#include "action_compile.h"
struct frame {
    uint32_t node, source_array, next;
};
static int node_cursor(struct gb_declarations *d, uint32_t id, uint8_t *out)
{
    if (id == GB_SCHEMA_NONE)
        return 0;
    static const char *const shapes[] = {
        "auto",       "default",    "context-menu", "help",        "pointer",       "progress",
        "wait",       "cell",       "crosshair",    "text",        "vertical-text", "alias",
        "copy",       "move",       "no-drop",      "not-allowed", "grab",          "grabbing",
        "e-resize",   "n-resize",   "ne-resize",    "nw-resize",   "s-resize",      "se-resize",
        "sw-resize",  "w-resize",   "ew-resize",    "ns-resize",   "nesw-resize",   "nwse-resize",
        "col-resize", "row-resize", "all-scroll",   "zoom-in",     "zoom-out"};
    return choice(d, id, shapes, sizeof(shapes) / sizeof(*shapes), out);
}
static int compile_node_when(struct gb_declarations *d, struct gb_decl_node *node,
                             uint32_t cond_source, const struct binding_source_options *defaults)
{
    struct gb_decl_bindings *p = &d->bindings;
    struct binding_builder b = {.d = d,
                                .plan = {.first_source = p->source_count,
                                         .first_cell = p->cell_count,
                                         .first_part = p->part_count}};
    uint32_t prov = GB_SCHEMA_NONE, field_node = GB_SCHEMA_NONE, cell = GB_SCHEMA_NONE;
    bool neg = false;
    int r = action_condition_cell(&b, cond_source, defaults, true, &prov, &field_node, &cell, &neg);
    if (!r) {
        if (p->plan_count == UINT32_MAX)
            r = -EOVERFLOW;
        else
            r = grow(d, (void **)&p->plans, &p->plan_capacity, p->plan_count + 1,
                     sizeof(*p->plans));
        if (!r) {
            node->when_plan = p->plan_count;
            p->plans[p->plan_count++] = b.plan;
            if (neg)
                node->when_flags |= GB_NODE_WHEN_NEGATE;
            if ((b.plan.flags & GB_BIND_CURRENT_ROW) && !(node->flags & GB_NODE_ROW_CONTEXT))
                node->flags |= GB_NODE_REQUIRES_ROW;
        }
    }
    free_binding_pages(&b);
    return r;
}
static int node(struct gb_declarations *d, uint32_t source, uint32_t parent, uint32_t *id,
                uint32_t *array)
{
    static const char *const names[] = {"type",   "layout",  "children",   "use",    "provider",
                                        "source", "format",  "text",       "parts",  "config",
                                        "style",  "actions", "ime_cursor", "cursor", "when"};
    int r = fields(d, source, names, sizeof(names) / sizeof(*names));
    if (r < 0)
        return r;
    uint32_t layout = member(d, source, "layout"), use = member(d, source, "use"),
             type = member(d, source, "type");
    struct gb_decl_node n = {.source = source,
                             .parent = parent,
                             .style = member(d, source, "style"),
                             .actions = member(d, source, "actions"),
                             .when_plan = GB_SCHEMA_NONE};
    if ((r = node_cursor(d, member(d, source, "cursor"), &n.cursor)) < 0)
        return r;
    if (parent != GB_SCHEMA_NONE &&
        (d->nodes[parent].kind == GB_VIEW_REPEAT || (d->nodes[parent].flags & GB_NODE_ROW_CONTEXT)))
        n.flags |= GB_NODE_ROW_CONTEXT;
    if ((r = table(d, n.style)) < 0 || (r = table(d, n.actions)) < 0)
        return r;
    if ((layout != GB_SCHEMA_NONE) + (use != GB_SCHEMA_NONE) + (type != GB_SCHEMA_NONE) != 1)
        return problem(d, source, -EINVAL, "view requires exactly one of layout, type or use");
    if (layout != GB_SCHEMA_NONE) {
        static const char *const layouts[] = {"row",    "column",  "grid", "overlay",
                                              "scroll", "triband", "fits", "popup"};
        static_assert(GB_VIEW_ROW == 0 && GB_VIEW_COLUMN == 1 && GB_VIEW_GRID == 2 &&
                      GB_VIEW_OVERLAY == 3 && GB_VIEW_SCROLL == 4 && GB_VIEW_TRIBAND == 5 &&
                      GB_VIEW_FITS == 6 && GB_VIEW_POPUP == 7);
        uint8_t selected;
        if ((r = choice(d, layout, layouts, 8, &selected)) < 0)
            return r;
        n.kind = (enum gb_view_kind)selected;
    } else if (use != GB_SCHEMA_NONE) {
        struct gb_bytes name;
        if ((r = string(d, use, false, &name)) < 0)
            return r;
        n.kind = GB_VIEW_REFERENCE;
        n.reference.view = lookup_view(d, name);
        if (n.reference.view == GB_SCHEMA_NONE)
            return problem(d, use, -ENOENT, "unknown view reference");
    } else {
        static const char *const types[] = {"text", "image", "provider", "repeat"};
        uint8_t selected;
        if ((r = choice(d, type, types, 4, &selected)) < 0)
            return r;
        n.kind = selected == 0   ? GB_VIEW_TEXT
                 : selected == 1 ? GB_VIEW_IMAGE
                 : selected == 2 ? GB_VIEW_PROVIDER
                                 : GB_VIEW_REPEAT;
    }
    uint32_t children = member(d, source, "children"), provider = member(d, source, "provider"),
             config = member(d, source, "config"), binding = member(d, source, "source");
    uint32_t text = member(d, source, "text"), format = member(d, source, "format"),
             parts = member(d, source, "parts");
    *array = GB_SCHEMA_NONE;
    if (n.kind <= GB_VIEW_POPUP || n.kind == GB_VIEW_REPEAT) {
        if (children == GB_SCHEMA_NONE || value(d, children).kind != GB_CONFIG_ARRAY)
            return problem(d, source, -EINVAL, "container children must be an array");
        if (text != GB_SCHEMA_NONE || format != GB_SCHEMA_NONE || parts != GB_SCHEMA_NONE ||
            config != GB_SCHEMA_NONE || provider != GB_SCHEMA_NONE)
            return problem(d, source, -EINVAL, "leaf options on a container");
        struct gb_config_value c = value(d, children);
        if (n.kind == GB_VIEW_REPEAT) {
            if (c.children.count != 1)
                return problem(d, children, -EINVAL, "repeat requires exactly one child template");
            if (binding == GB_SCHEMA_NONE)
                return problem(d, source, -EINVAL, "repeat requires a model source");
            struct binding_source_options selected_source;
            if ((r = source_options(d, binding, &selected_source)) < 0)
                return r;
            if (member(d, binding, "row") != GB_SCHEMA_NONE)
                return problem(d, binding, -EINVAL, "repeat selects a table, not a single row");
            n.repeat.provider = selected_source.provider;
            n.repeat.table = selected_source.table;
            n.repeat.child = GB_SCHEMA_NONE;
        } else {
            if (binding != GB_SCHEMA_NONE)
                return problem(d, binding, -EINVAL,
                               "model source belongs to a text or repeat node");
            if (n.kind == GB_VIEW_TRIBAND && c.children.count > 3)
                return problem(
                    d, children, -EINVAL,
                    "triband layout supports at most 3 band children (start, center, end)");
            uint32_t needed;
            if (ckd_add(&needed, d->child_count, c.children.count))
                return -EOVERFLOW;
            if ((r = grow(d, (void **)&d->children, &d->child_capacity, needed,
                          sizeof(*d->children))) < 0)
                return r;
            n.children = (typeof(n.children)){d->child_count, c.children.count};
            d->child_count = needed;
        }
        *array = children;
    } else {
        if (children != GB_SCHEMA_NONE)
            return problem(d, children, -EINVAL, "leaf/reference cannot contain children");
        if (n.kind == GB_VIEW_TEXT) {
            if (provider != GB_SCHEMA_NONE || config != GB_SCHEMA_NONE)
                return problem(d, source, -EINVAL, "text uses source and content fields");
            if ((text != GB_SCHEMA_NONE) + (format != GB_SCHEMA_NONE) + (parts != GB_SCHEMA_NONE) !=
                1)
                return problem(d, source, -EINVAL,
                               "text requires exactly one of text, format or parts");
            if ((r = binding_compile_text(d, &n, binding, text, format, parts,
                                          member(d, source, "ime_cursor"))) < 0)
                return r;
        } else if (n.kind == GB_VIEW_PROVIDER) {
            if (binding != GB_SCHEMA_NONE || text != GB_SCHEMA_NONE || format != GB_SCHEMA_NONE ||
                parts != GB_SCHEMA_NONE)
                return problem(d, source, -EINVAL, "provider view options belong in config");
            if ((r = provider_reference(d, provider, &n.widget.provider)) < 0 ||
                (r = table(d, config)) < 0)
                return r;
            uint32_t table_id = member(d, config, "table");
            if (table_id != GB_SCHEMA_NONE) {
                struct gb_bytes tname;
                if ((r = string(d, table_id, false, &tname)) < 0)
                    return r;
            }
            n.widget.representation = table_id;
            n.widget.config = config;
        } else if (n.kind == GB_VIEW_IMAGE) {
            if (provider != GB_SCHEMA_NONE || text != GB_SCHEMA_NONE || format != GB_SCHEMA_NONE ||
                parts != GB_SCHEMA_NONE)
                return problem(d, source, -EINVAL, "image options belong in config");
            if ((r = table(d, config)) < 0)
                return r;
            if (binding != GB_SCHEMA_NONE) {
                if ((r = binding_compile_image(d, &n, binding, config)))
                    return r;
            } else {
                if (member(d, config, "column") != GB_SCHEMA_NONE ||
                    member(d, config, "representation") != GB_SCHEMA_NONE)
                    return problem(d, config, -EINVAL,
                                   "image column and representation require a model source");
                if (config != GB_SCHEMA_NONE) {
                    static const char *const static_fields[] = {"path", "source", "name", "size",
                                                                "theme"};
                    if ((r = fields(d, config, static_fields, 5)) < 0)
                        return r;
                    for (unsigned k = 0; k < 5; ++k) {
                        uint32_t fid = member(d, config, static_fields[k]);
                        if (fid == GB_SCHEMA_NONE)
                            continue;
                        if (k == 3) {
                            uint64_t sz = 0;
                            if ((r = gb_config_u64(&d->input, fid, &sz)) || !sz || sz > 8192)
                                return problem(d, fid, r ? r : -ERANGE,
                                               "static image size must be 1..8192");
                        } else {
                            struct gb_bytes s;
                            if ((r = string(d, fid, false, &s)) < 0)
                                return r;
                            if (k < 2 && s.length >= 7 && !memcmp(s.data, "bundle:", 7) &&
                                (s.length == 7 || s.data[7] == '/'))
                                return problem(d, fid, -EINVAL,
                                               "bundle path must be nonempty and relative");
                        }
                    }
                }
                n.widget.provider = GB_SCHEMA_NONE;
                n.widget.representation = GB_PIXEL_AUTO;
                n.widget.config = config;
            }
        } else if (provider != GB_SCHEMA_NONE || binding != GB_SCHEMA_NONE ||
                   config != GB_SCHEMA_NONE || text != GB_SCHEMA_NONE || format != GB_SCHEMA_NONE ||
                   parts != GB_SCHEMA_NONE)
            return problem(d, source, -EINVAL, "reference cannot redefine its target's content");
    }
    if (n.kind != GB_VIEW_TEXT && member(d, source, "ime_cursor") != GB_SCHEMA_NONE)
        return problem(d, member(d, source, "ime_cursor"), -EINVAL, "ime_cursor requires text");
    uint32_t when_id = member(d, source, "when");
    if (when_id != GB_SCHEMA_NONE) {
        struct binding_source_options when_defaults = {.provider = GB_SCHEMA_NONE,
                                                       .table = GB_SCHEMA_NONE};
        if (binding != GB_SCHEMA_NONE && n.kind != GB_VIEW_REPEAT) {
            if ((r = source_options(d, binding, &when_defaults)) < 0)
                return r;
        } else {
            for (uint32_t anc = parent; anc != GB_SCHEMA_NONE; anc = d->nodes[anc].parent) {
                if (d->nodes[anc].kind == GB_VIEW_REPEAT) {
                    when_defaults =
                        (struct binding_source_options){.provider = d->nodes[anc].repeat.provider,
                                                        .table = d->nodes[anc].repeat.table,
                                                        .current = true};
                    break;
                }
            }
        }
        if ((r = compile_node_when(d, &n, when_id, &when_defaults)))
            return r;
    }
    if ((r = action_compile(d, &n)))
        return r;
    if (d->node_count == UINT32_MAX)
        return -EOVERFLOW;
    if ((r = grow(d, (void **)&d->nodes, &d->node_capacity, d->node_count + 1, sizeof(*d->nodes))) <
        0)
        return r;
    *id = d->node_count;
    d->nodes[d->node_count++] = n;
    return 0;
}
static int views(struct gb_declarations *d, uint32_t root)
{
    uint32_t views = member(d, root, "views");
    if (views == GB_SCHEMA_NONE && d->runtime.wallpaper &&
        member(d, root, "outputs") == GB_SCHEMA_NONE)
        return 0;
    if (views == GB_SCHEMA_NONE)
        return problem(d, root, -EINVAL, "views are required");
    int r = table(d, views);
    if (r < 0)
        return r;
    struct gb_config_value collection = value(d, views);
    d->view_count = collection.children.count;
    if (!d->view_count)
        return problem(d, views, -EINVAL, "views must not be empty");
    if ((r = reserve(d, (void **)&d->views, 0, (size_t)d->view_count * sizeof(*d->views))) < 0)
        return r;
    for (uint32_t i = 0; i < d->view_count; ++i) {
        uint32_t source = collection.children.first + i;
        struct gb_config_value v = value(d, source);
        if (!v.key.length || memchr(v.key.data, 0, v.key.length))
            return problem(d, source, -EINVAL, "invalid view name");
        d->views[i] = (struct gb_decl_view){.source = source};
    }
    struct frame *stack = nullptr;
    uint32_t depth = 0, capacity = 0;
    for (uint32_t definition = 0; definition < d->view_count; ++definition) {
        struct gb_decl_view *view = &d->views[definition];
        view->first = d->node_count;
        uint32_t source = view->source, parent = GB_SCHEMA_NONE;
        for (;;) {
            uint32_t id, array;
            if ((r = node(d, source, parent, &id, &array)) < 0)
                goto done;
            if (parent == GB_SCHEMA_NONE)
                view->root = id;
            else {
                struct gb_decl_node *p = &d->nodes[parent];
                if (p->kind == GB_VIEW_REPEAT)
                    p->repeat.child = id;
                else
                    d->children[p->children.first + stack[depth - 1].next - 1] = id;
            }
            if (depth == UINT32_MAX) {
                r = -EOVERFLOW;
                goto done;
            }
            if ((r = grow(d, (void **)&stack, &capacity, depth + 1, sizeof(*stack))) < 0)
                goto done;
            stack[depth++] = (struct frame){id, array, 0};
            for (;;) {
                struct frame *f = &stack[depth - 1];
                if (f->source_array != GB_SCHEMA_NONE) {
                    struct gb_config_value a = value(d, f->source_array);
                    if (f->next < a.children.count) {
                        source = a.children.first + f->next++;
                        parent = f->node;
                        break;
                    }
                }
                d->nodes[f->node].subtree_end = d->node_count;
                if ((r = grow(d, (void **)&d->reduction, &d->reduction_capacity,
                              d->reduction_count + 1, sizeof(*d->reduction))) < 0)
                    goto done;
                d->reduction[d->reduction_count++] = f->node;
                if (!--depth)
                    break;
            }
            if (!depth)
                break;
        }
        view->count = d->node_count - view->first;
    }
done:
    d->allocation -= (size_t)capacity * sizeof(*stack);
    free_sized(stack, (size_t)capacity * sizeof(*stack));
    return r;
}
static int dependencies(struct gb_declarations *d)
{
    size_t bytes = (size_t)d->view_count * sizeof(uint32_t);
    int r = reserve(d, (void **)&d->dependencies, 0, bytes);
    if (r < 0)
        return r;
    uint8_t *color = nullptr;
    struct frame *stack = nullptr;
    if ((r = reserve(d, (void **)&color, 0, d->view_count)) < 0)
        return r;
    memset(color, 0, d->view_count);
    if ((r = reserve(d, (void **)&stack, 0, (size_t)d->view_count * sizeof(*stack))) < 0)
        goto done;
    uint32_t used = 0;
    for (uint32_t root = 0; root < d->view_count; ++root) {
        if (color[root])
            continue;
        uint32_t depth = 1;
        color[root] = 1;
        stack[0] = (struct frame){.node = root, .next = d->views[root].first};
        while (depth) {
            struct frame *f = &stack[depth - 1];
            const struct gb_decl_view *v = &d->views[f->node];
            if (f->next == v->first + v->count) {
                color[f->node] = 2;
                d->dependencies[used++] = f->node;
                --depth;
                continue;
            }
            const struct gb_decl_node *n = &d->nodes[f->next++];
            if (n->kind != GB_VIEW_REFERENCE)
                continue;
            uint32_t target = n->reference.view;
            if (color[target] == 1) {
                r = problem(d, member(d, n->source, "use"), -ELOOP,
                            "cyclic view-template reference");
                goto done;
            }
            if (color[target] == 2)
                continue;
            color[target] = 1;
            stack[depth++] = (struct frame){.node = target, .next = d->views[target].first};
        }
    }
    if (used != d->view_count)
        abort();
    for (uint32_t i = 0; i < d->view_count; ++i) {
        struct gb_decl_view *v = &d->views[d->dependencies[i]];
        for (uint32_t j = v->first; j < v->first + v->count; ++j) {
            const struct gb_decl_node *n = &d->nodes[j];
            if ((n->flags & GB_NODE_REQUIRES_ROW) ||
                (n->kind == GB_VIEW_REFERENCE && !(n->flags & GB_NODE_ROW_CONTEXT) &&
                 d->views[n->reference.view].requires_row))
                v->requires_row = true;
            if (n->cursor) {
                v->interactive = true;
                v->pointer_actions |= GB_VIEW_CURSOR_HINTS;
            }
            if (n->actions != GB_SCHEMA_NONE ||
                (n->kind == GB_VIEW_REFERENCE && d->views[n->reference.view].interactive))
                v->interactive = true;
            if (n->actions != GB_SCHEMA_NONE) {
                const struct gb_decl_action_group *group =
                    gb_declarations_action_group(d, n->actions);
                /* Actions in a group are sorted by trigger. Key follows every pointer trigger. */
                if (group->count &&
                    gb_declarations_action(d, group->first)->trigger < GB_TRIGGER_KEY)
                    v->pointer_actions |= GB_VIEW_POINTER_ACTIONS;
                for (uint32_t k = 0; k < group->count; ++k) {
                    const struct gb_decl_action *action =
                        gb_declarations_action(d, group->first + k);
                    if (gb_action_is_popup(action)) {
                        v->pointer_actions |= GB_VIEW_POPUP_ACTIONS;
                        continue;
                    }
                    if (action->trigger == GB_TRIGGER_RESIZE)
                        v->pointer_actions |= GB_VIEW_RESIZE_ACTIONS;
                    uint32_t plan = action->plan;
                    if (plan == GB_SCHEMA_NONE)
                        continue;
                    uint32_t events = d->bindings.plans[plan].flags >> 1;
                    if (events & (1u << GB_EVENT_ACTIVATION_TOKEN))
                        v->pointer_actions |= GB_VIEW_ACTIVATION;
                    if (events & ((1u << GB_EVENT_SCREEN_X) | (1u << GB_EVENT_SCREEN_Y)))
                        v->pointer_actions |= GB_VIEW_SCREEN_HINTS;
                }
                if (group->count &&
                    gb_declarations_action(d, group->first + group->count - 1)->trigger ==
                        GB_TRIGGER_TEXT_COMMIT)
                    v->text_input = true;
            }
            if (n->kind == GB_VIEW_REFERENCE)
                v->pointer_actions |= d->views[n->reference.view].pointer_actions;
            if (n->kind == GB_VIEW_REFERENCE && d->views[n->reference.view].text_input)
                v->text_input = true;
        }
    }
    for (uint32_t i = 0; i < d->actions.count; ++i) {
        const struct gb_decl_action *a = &d->actions.items[i];
        if (gb_action_is_popup(a) && !(a->popup_rules & GB_POPUP_CURRENT) &&
            d->views[a->provider & ~GB_ACTION_POPUP].requires_row) {
            r = problem(d, a->source, -EINVAL, "popup view requires row = 'current'");
            break;
        }
    }
done:
    if (stack) {
        d->allocation -= (size_t)d->view_count * sizeof(*stack);
        free_sized(stack, (size_t)d->view_count * sizeof(*stack));
    }
    d->allocation -= d->view_count;
    free_sized(color, d->view_count);
    return r;
}
static uint32_t lookup_alias(const struct gb_declarations *d, struct gb_bytes name)
{
    uint32_t low = 0, high = d->alias_count;
    while (low < high) {
        uint32_t mid = low + (high - low) / 2;
        struct gb_bytes key = value(d, d->aliases[mid].source).key;
        uint32_t n = key.length < name.length ? key.length : name.length;
        int r = n ? memcmp(key.data, name.data, n) : 0;
        if (!r)
            r = (key.length > name.length) - (key.length < name.length);
        if (r < 0)
            low = mid + 1;
        else if (r > 0)
            high = mid;
        else
            return mid;
    }
    return GB_SCHEMA_NONE;
}
static int aliases(struct gb_declarations *d, uint32_t root)
{
    uint32_t tbl = member(d, root, "aliases");
    if (tbl == GB_SCHEMA_NONE)
        return 0;
    struct gb_config_value list = value(d, tbl);
    if (list.kind != GB_CONFIG_TABLE)
        return problem(d, tbl, -EINVAL, "aliases must be a table");
    if (!list.children.count)
        return 0;
    int r = reserve(d, (void **)&d->aliases, 0, (size_t)list.children.count * sizeof(*d->aliases));
    if (r < 0)
        return r;
    d->alias_count = list.children.count;
    static const char *const identities[] = {"name", "description", "make", "model"};
    for (uint32_t i = 0; i < list.children.count; ++i) {
        uint32_t source = list.children.first + i;
        struct gb_decl_alias a = {
            .source = source,
            .patterns = {GB_SCHEMA_NONE, GB_SCHEMA_NONE, GB_SCHEMA_NONE, GB_SCHEMA_NONE}};
        struct gb_config_value entry = value(d, source);
        bool exact = true, constrained = false;
        if (entry.kind == GB_CONFIG_STRING) {
            struct gb_bytes text;
            if ((r = string(d, source, false, &text)) < 0)
                return r;
            struct gb_glob_error error;
            uint32_t pattern;
            r = gb_globs_add(&d->globs, text, d->budget - d->allocation, &pattern, &error);
            if (r < 0)
                return problem(d, source, r, "invalid alias glob or matcher resource limit");
            enum gb_glob_kind kind;
            if (gb_globs_kind(d->globs, pattern, &kind))
                abort();
            if (kind != GB_GLOB_UNIVERSAL) {
                a.patterns[0] = pattern;
                constrained = true;
                exact = kind == GB_GLOB_LITERAL;
            }
        } else {
            if ((r = fields(d, source, identities, 4)) < 0)
                return r;
            for (unsigned j = 0; j < 4; ++j) {
                uint32_t id = member(d, source, identities[j]);
                if (id == GB_SCHEMA_NONE)
                    continue;
                struct gb_bytes text;
                if ((r = string(d, id, true, &text)) < 0)
                    return r;
                struct gb_glob_error error;
                uint32_t pattern;
                r = gb_globs_add(&d->globs, text, d->budget - d->allocation, &pattern, &error);
                if (r < 0)
                    return problem(d, id, r, "invalid alias glob or matcher resource limit");
                enum gb_glob_kind kind;
                if (gb_globs_kind(d->globs, pattern, &kind))
                    abort();
                if (kind == GB_GLOB_UNIVERSAL)
                    continue;
                a.patterns[j] = pattern;
                constrained = true;
                exact &= kind == GB_GLOB_LITERAL;
            }
        }
        if (!constrained)
            return problem(d, source, -EINVAL,
                           "output alias must constrain at least one identity field");
        a.flags = exact ? 1u : 0u;
        d->aliases[i] = a;
    }
    return 0;
}
static int glass_tint_amount(struct gb_declarations *d, uint32_t id, float *out)
{
    double amount;
    int r = numeric(d, id, false, &amount);
    if (r)
        return r;
    if (amount > 1.0)
        return problem(d, id, -ERANGE, "glass tint_amount must be in [0, 1]");
    *out = (float)amount;
    return 0;
}
#include "wallpaper_compile.h"
struct gb_bytes gb_declarations_wallpaper(const struct gb_declarations *d)
{
    if (!d || !d->runtime.wallpaper)
        return (struct gb_bytes){};
    const uint8_t *plan = d->configurations + d->runtime.wallpaper - 1;
    return (struct gb_bytes){plan, gb_get_u32(plan + 4)};
}
/* Geometry shares the configuration pool with separately addressed provider payloads. */
static int material_elements(struct gb_declarations *d, uint32_t id, double spacing,
                             bool controls_only, struct gb_decl_output *output)
{
    struct gb_config_value list = value(d, id);
    bool from_view = list.kind == GB_CONFIG_STRING && equal(list.text, "view");
    if (!from_view && list.kind != GB_CONFIG_ARRAY)
        return problem(d, id, -EINVAL, "glass elements require view or a list of rectangles");
    uint32_t entries = from_view ? 0 : list.children.count;
    uint32_t first = d->configuration_length, length, end;
    if (ckd_mul(&length, entries, 32) || ckd_add(&length, length, 16) ||
        ckd_add(&end, first, length))
        return problem(d, id, -EOVERFLOW, "glass element storage exceeds the configuration image");
    int r = grow(d, (void **)&d->configurations, &d->configuration_capacity, end, 1);
    if (r)
        return r;
    uint8_t *data = d->configurations + first;
    memcpy(data, controls_only ? "GGH1" : from_view ? "GBV1" : "GGE1", 4);
    memcpy(data + 8, &spacing, 8);
    uint32_t count = 0;
    for (uint32_t i = 0; i < entries; ++i) {
        uint32_t node = list.children.first + i;
        struct gb_config_value rect = value(d, node);
        if (rect.kind != GB_CONFIG_ARRAY || rect.children.count != 4)
            return problem(d, node, -EINVAL, "a glass element takes x, y, width and height");
        double v[4];
        for (unsigned j = 0; j < 4; ++j)
            if ((r = numeric(d, rect.children.first + j, j < 2, v + j)) < 0)
                return r;
        if (v[2] == 0 || v[3] == 0)
            continue;
        memcpy(data + 16 + (size_t)count * 32, v, sizeof(v));
        ++count;
    }
    if (!count && !from_view) {
        output->glass_kind = GB_MATERIAL_NONE;
        output->glass_backdrop = GB_GLASS_BACKDROP_AUTO;
        return 0;
    }
    gb_put_u32(data + 4, count);
    d->configuration_length = first + 16 + count * 32;
    output->glass_elements = first + 1;
    return 0;
}
static int outputs(struct gb_declarations *d, uint32_t root)
{
    uint32_t outputs = member(d, root, "outputs");
    if (outputs == GB_SCHEMA_NONE && d->runtime.wallpaper && !d->view_count)
        return 0;
    if (outputs == GB_SCHEMA_NONE)
        return problem(d, root, -EINVAL, "outputs are required");
    struct gb_config_value list = value(d, outputs);
    if (list.kind != GB_CONFIG_ARRAY)
        return problem(d, outputs, -EINVAL, "outputs must be an array");
    int r = reserve(d, (void **)&d->outputs, 0, (size_t)list.children.count * sizeof(*d->outputs));
    if (r < 0)
        return r;
    d->output_count = list.children.count;
    static const char *const names[] = {"bar",
                                        "match",
                                        "alias",
                                        "view",
                                        "style",
                                        "autohide",
                                        "edge",
                                        "layer",
                                        "keyboard",
                                        "width",
                                        "height",
                                        "exclusive_zone",
                                        "exclusive_edge",
                                        "margin",
                                        "visible",
                                        "color_policy",
                                        "scale",
                                        "ui_scale",
                                        "render_node",
                                        "sample_node",
                                        "configure_timeout",
                                        "input_region",
                                        "migration",
                                        "glass"};
    static const char *const identities[] = {"name", "description", "make", "model", "alias"};
    static const char *const edges[] = {"top", "right", "bottom", "left"};
    static const char *const exclusive_edges[] = {"auto", "top", "right", "bottom", "left"};
    static const char *const input_regions[] = {"auto", "full", "none", "interactive"};
    static const char *const layers[] = {"background", "bottom", "top", "overlay"};
    static const char *const keyboards[] = {"none", "exclusive", "on-demand"};
    static const char *const color_policies[] = {"sdr-managed", "hdr-managed", "compositor-default",
                                                 "auto"};
    for (uint32_t i = 0; i < list.children.count; ++i) {
        uint32_t source = list.children.first + i;
        if ((r = fields(d, source, names, sizeof(names) / sizeof(*names))) < 0)
            return r;
        struct gb_decl_output o = {.bar = member(d, source, "bar"),
                                   .source = source,
                                   .view = GB_SCHEMA_NONE,
                                   .style = GB_SCHEMA_NONE,
                                   .autohide = GB_SCHEMA_NONE,
                                   .alias_id = GB_SCHEMA_NONE,
                                   .migration_target = GB_SCHEMA_NONE};
        for (unsigned j = 0; j < 4; ++j)
            o.patterns[j] = GB_SCHEMA_NONE;
        uint32_t id = o.bar;
        struct gb_bytes bar;
        if (id != GB_SCHEMA_NONE && (r = string(d, id, false, &bar)) < 0)
            return r;
        uint32_t alias_node = member(d, source, "alias");
        uint32_t match = member(d, source, "match");
        bool exact = true, constrained = false;
        if (match != GB_SCHEMA_NONE) {
            if ((r = fields(d, match, identities, 5)) < 0)
                return r;
            uint32_t match_alias = member(d, match, "alias");
            if (match_alias != GB_SCHEMA_NONE) {
                if (alias_node != GB_SCHEMA_NONE)
                    return problem(d, match_alias, -EINVAL, "duplicate output alias selector");
                alias_node = match_alias;
            }
            for (unsigned j = 0; j < 4; ++j) {
                id = member(d, match, identities[j]);
                if (id == GB_SCHEMA_NONE)
                    continue;
                struct gb_bytes text;
                if ((r = string(d, id, true, &text)) < 0)
                    return r;
                struct gb_glob_error error;
                uint32_t pattern;
                r = gb_globs_add(&d->globs, text, d->budget - d->allocation, &pattern, &error);
                if (r < 0)
                    return problem(d, id, r, "invalid output glob or matcher resource limit");
                enum gb_glob_kind kind;
                if (gb_globs_kind(d->globs, pattern, &kind))
                    abort();
                if (kind == GB_GLOB_UNIVERSAL)
                    continue;
                o.patterns[j] = pattern;
                constrained = true;
                exact &= kind == GB_GLOB_LITERAL;
            }
        }
        if (alias_node != GB_SCHEMA_NONE) {
            struct gb_bytes alias_name;
            if ((r = string(d, alias_node, false, &alias_name)) < 0)
                return r;
            uint32_t aid = lookup_alias(d, alias_name);
            if (aid == GB_SCHEMA_NONE)
                return problem(d, alias_node, -ENOENT, "unknown output alias");
            o.alias_id = aid;
            constrained = true;
            exact &= (d->aliases[aid].flags & 1u) != 0;
        }
        o.specificity = constrained ? (exact ? 2 : 1) : 0;
        id = member(d, source, "view");
        if (id != GB_SCHEMA_NONE) {
            struct gb_bytes name;
            if ((r = string(d, id, false, &name)) < 0)
                return r;
            o.view = lookup_view(d, name);
            if (o.view == GB_SCHEMA_NONE)
                return problem(d, id, -ENOENT, "unknown output view");
            if (d->views[o.view].requires_row)
                return problem(d, id, -EINVAL, "output view requires a repeat-row context");
            o.present |= GB_OUTPUT_VIEW;
        }
        o.style = member(d, source, "style");
        if (o.style != GB_SCHEMA_NONE) {
            if ((r = table(d, o.style)) < 0)
                return r;
            o.present |= GB_OUTPUT_STYLE;
        }
        o.autohide = member(d, source, "autohide");
        if (o.autohide != GB_SCHEMA_NONE) {
            static const char *const fields_[] = {"enabled", "reveal_delay", "hide_delay"};
            if ((r = fields(d, o.autohide, fields_, 3)) < 0)
                return r;
            for (unsigned j = 0; j < 3; ++j) {
                uint32_t field = member(d, o.autohide, fields_[j]);
                if (field == GB_SCHEMA_NONE)
                    continue;
                bool b;
                uint64_t duration;
                r = !j ? boolean(d, field, &b) : gb_config_duration_ns(&d->input, field, &duration);
                if (r < 0)
                    return problem(d, field, r, "invalid autohide setting");
                o.autohide_present |= (uint8_t)(1u << j);
                if (!j)
                    o.autohide_enabled = b;
                else if (j == 1)
                    o.reveal_ns = duration;
                else
                    o.hide_ns = duration;
            }
            o.present |= GB_OUTPUT_AUTOHIDE;
        }
        uint8_t selected;
        id = member(d, source, "edge");
        if (id != GB_SCHEMA_NONE) {
            if ((r = choice(d, id, edges, 4, &selected)) < 0)
                return r;
            o.edge = (enum gb_edge)selected;
            o.present |= GB_OUTPUT_EDGE;
        }
        id = member(d, source, "layer");
        if (id != GB_SCHEMA_NONE) {
            if ((r = choice(d, id, layers, 4, &o.layer)) < 0)
                return r;
            o.present |= GB_OUTPUT_LAYER;
        }
        id = member(d, source, "keyboard");
        if (id != GB_SCHEMA_NONE) {
            if ((r = choice(d, id, keyboards, 3, &o.keyboard)) < 0)
                return r;
            o.present |= GB_OUTPUT_KEYBOARD;
        }
        id = member(d, source, "width");
        if (id != GB_SCHEMA_NONE) {
            if ((r = numeric(d, id, false, &o.width)) < 0)
                return r;
            o.present |= GB_OUTPUT_WIDTH;
        }
        id = member(d, source, "height");
        if (id != GB_SCHEMA_NONE) {
            if ((r = numeric(d, id, false, &o.height)) < 0)
                return r;
            o.present |= GB_OUTPUT_HEIGHT;
        }
        id = member(d, source, "exclusive_zone");
        if (id != GB_SCHEMA_NONE) {
            struct gb_config_value v = value(d, id);
            if (v.kind == GB_CONFIG_STRING && equal(v.text, "height"))
                o.exclusive_mode = 1;
            else if (v.kind == GB_CONFIG_STRING && equal(v.text, "width"))
                o.exclusive_mode = 2;
            else if (v.kind == GB_CONFIG_STRING && equal(v.text, "auto"))
                o.exclusive_mode = 3;
            else if ((r = numeric(d, id, true, &o.exclusive_zone)) < 0)
                return r;
            o.present |= GB_OUTPUT_EXCLUSIVE;
        }
        id = member(d, source, "exclusive_edge");
        if (id != GB_SCHEMA_NONE) {
            if ((r = choice(d, id, exclusive_edges, 5, &o.exclusive_edge)) < 0)
                return r;
            o.present |= GB_OUTPUT_EXCLUSIVE_EDGE;
        }
        id = member(d, source, "input_region");
        if (id != GB_SCHEMA_NONE) {
            if ((r = choice(d, id, input_regions, 4, &o.input_region)) < 0)
                return r;
            o.present |= GB_OUTPUT_INPUT_REGION;
        }
        id = member(d, source, "margin");
        if (id != GB_SCHEMA_NONE) {
            struct gb_config_value v = value(d, id);
            double values[4];
            if (v.kind == GB_CONFIG_ARRAY) {
                uint32_t n = v.children.count;
                if (n < 1 || n > 4)
                    return problem(d, id, -EINVAL, "margin requires one to four values");
                for (uint32_t j = 0; j < n; ++j)
                    if ((r = numeric(d, v.children.first + j, true, &values[j])) < 0)
                        return r;
                o.margin[0] = values[0];
                o.margin[1] = n > 1 ? values[1] : values[0];
                o.margin[2] = n > 2 ? values[2] : values[0];
                o.margin[3] = n > 3 ? values[3] : o.margin[1];
            } else {
                if ((r = numeric(d, id, true, &values[0])) < 0)
                    return r;
                for (unsigned j = 0; j < 4; ++j)
                    o.margin[j] = values[0];
            }
            o.present |= GB_OUTPUT_MARGIN;
        }
        id = member(d, source, "visible");
        if (id != GB_SCHEMA_NONE) {
            if ((r = boolean(d, id, &o.visible)) < 0)
                return r;
            o.present |= GB_OUTPUT_VISIBLE;
        }
        id = member(d, source, "color_policy");
        if (id != GB_SCHEMA_NONE) {
            if ((r = choice(d, id, color_policies, 4, &o.color_policy)) < 0)
                return r;
            if (o.color_policy == GB_COLOR_HDR_MANAGED) {
                if (d->runtime.renderer == GB_RENDERER_SOFTWARE_SDR)
                    return problem(d, id, -ENOTSUP,
                                   "HDR policy conflicts with the software-SDR renderer");
                d->runtime.renderer = GB_RENDERER_GRAPHITE_VULKAN;
            }
            o.present |= GB_OUTPUT_COLOR;
        }
        id = member(d, source, "glass");
        if (id != GB_SCHEMA_NONE) {
            static const char *const glass_fields[] = {
                "style",   "appearance", "radius",      "backdrop",    "elements",
                "spacing", "active",     "tint_amount", "interactive", "popup_backdrop"};
            static const char *const styles[] = {"none", "regular", "clear"};
            static const char *const appearances[] = {"light", "dark"};
            uint8_t kind = 1, dark = 0;
            bool active = true;
            uint32_t elements = GB_SCHEMA_NONE, controls = GB_SCHEMA_NONE;
            double spacing = 0;
            o.glass_radius = -1.0f;
            o.glass_tint_amount = 0.5f;
            if (value(d, id).kind == GB_CONFIG_TABLE) {
                if ((r = fields(d, id, glass_fields,
                                sizeof(glass_fields) / sizeof(*glass_fields))) < 0)
                    return r;
                uint32_t st = member(d, id, "style"), ap = member(d, id, "appearance"),
                         rad = member(d, id, "radius");
                if (st != GB_SCHEMA_NONE && (r = choice(d, st, styles, 3, &kind)) < 0)
                    return r;
                if (ap != GB_SCHEMA_NONE && (r = choice(d, ap, appearances, 2, &dark)) < 0)
                    return r;
                uint32_t state = member(d, id, "active");
                if (state != GB_SCHEMA_NONE && (r = boolean(d, state, &active)) < 0)
                    return r;
                uint32_t tint = member(d, id, "tint_amount");
                if (tint != GB_SCHEMA_NONE) {
                    if (!kind)
                        return problem(d, tint, -EINVAL, "tint_amount requires a glass style");
                    if ((r = glass_tint_amount(d, tint, &o.glass_tint_amount)) < 0)
                        return r;
                }
                uint32_t interaction = member(d, id, "interactive");
                if (interaction != GB_SCHEMA_NONE) {
                    if (!kind)
                        return problem(d, interaction, -EINVAL,
                                       "interactive requires a glass style");
                    struct gb_config_value selector = value(d, interaction);
                    if (selector.kind == GB_CONFIG_STRING && equal(selector.text, "view")) {
                        controls = interaction;
                        o.glass_interactive = true;
                    } else if (selector.kind == GB_CONFIG_BOOL) {
                        o.glass_interactive = selector.bits != 0;
                    } else {
                        return problem(d, interaction, -EINVAL,
                                       "glass interactive requires #true, #false or view");
                    }
                }
                elements = member(d, id, "elements");
                uint32_t space = member(d, id, "spacing");
                if (space != GB_SCHEMA_NONE) {
                    if (elements == GB_SCHEMA_NONE)
                        return problem(d, space, -EINVAL, "glass spacing requires elements");
                    if ((r = numeric(d, space, false, &spacing)) < 0)
                        return r;
                }
                uint32_t popup = member(d, id, "popup_backdrop");
                if (popup != GB_SCHEMA_NONE) {
                    static const char *const modes[] = {"auto", "compositor", "live"};
                    uint8_t mode;
                    if ((r = choice(d, popup, modes, 3, &mode)) < 0)
                        return r;
                    if (!kind)
                        return problem(d, popup, -EINVAL, "popup_backdrop requires a glass style");
                    o.popup_backdrop = mode;
                }
                uint32_t image = member(d, id, "backdrop");
                if (image != GB_SCHEMA_NONE) {
                    static const char *const backdrops[] = {"auto", "wallpaper", "compositor"};
                    if ((r = choice(d, image, backdrops, 3, &o.glass_backdrop)) < 0)
                        return r;
                    if (!kind)
                        return problem(d, image, -EINVAL, "backdrop requires a glass style");
                }
                if (rad != GB_SCHEMA_NONE) {
                    struct gb_config_value v = value(d, rad);
                    if (!(v.kind == GB_CONFIG_STRING && equal(v.text, "auto"))) {
                        double radius;
                        if ((r = numeric(d, rad, false, &radius)) < 0)
                            return r;
                        if (radius > (double)FLT_MAX)
                            return problem(d, rad, -ERANGE,
                                           "glass radius exceeds the rendering range");
                        o.glass_radius = (float)radius;
                    }
                }
            } else if ((r = choice(d, id, styles, 3, &kind)) < 0)
                return r;
            o.glass_kind = (uint8_t)(kind ? 2u * kind - 1u + dark + (active ? 0u : 4u) : 0);
            if (!kind && elements != GB_SCHEMA_NONE)
                return problem(d, id, -EINVAL, "elements require a glass style");
            if (elements != GB_SCHEMA_NONE) {
                if (controls != GB_SCHEMA_NONE && value(d, elements).kind == GB_CONFIG_ARRAY)
                    return problem(d, controls, -EINVAL,
                                   "use interactive=#true for explicit glass rectangles");
                if ((r = material_elements(d, elements, spacing, false, &o)) < 0)
                    return r;
            } else if (controls != GB_SCHEMA_NONE &&
                       (r = material_elements(d, controls, 0., true, &o)) < 0) {
                return r;
            }
            if (!o.glass_kind) {
                o.glass_radius = 0;
                o.glass_tint_amount = 0;
                o.glass_interactive = false;
                o.popup_backdrop = GB_POPUP_BACKDROP_AUTO;
            }
            o.present |= GB_OUTPUT_GLASS;
        }
        id = member(d, source, "migration");
        if (id != GB_SCHEMA_NONE) {
            struct gb_bytes mig;
            if ((r = string(d, id, false, &mig)) < 0)
                return r;
            if (equal(mig, "none")) {
                o.migration_mode = GB_MIGRATE_NONE;
                o.migration_target = GB_SCHEMA_NONE;
            } else if (equal(mig, "fallback")) {
                o.migration_mode = GB_MIGRATE_FALLBACK;
                o.migration_target = GB_SCHEMA_NONE;
            } else {
                o.migration_mode = GB_MIGRATE_TARGET;
                o.migration_target = id;
            }
            o.present |= GB_OUTPUT_MIGRATION;
        }
        id = member(d, source, "scale");
        if (id != GB_SCHEMA_NONE) {
            struct gb_config_value v = value(d, id);
            if (!(v.kind == GB_CONFIG_STRING && equal(v.text, "compositor"))) {
                double factor;
                if ((r = numeric(d, id, false, &factor)) < 0)
                    return r;
                o.scale = gb_scale_from_factor(factor);
                if (!o.scale)
                    return problem(d, id, -ERANGE, "scale must be positive");
            }
            o.present |= GB_OUTPUT_SCALE;
        }
        id = member(d, source, "ui_scale");
        if (id != GB_SCHEMA_NONE) {
            struct gb_config_value v = value(d, id);
            if (!(v.kind == GB_CONFIG_STRING && equal(v.text, "auto"))) {
                double factor;
                if ((r = numeric(d, id, false, &factor)) < 0)
                    return r;
                if (factor < 0.25 || factor > 16.0)
                    return problem(d, id, -ERANGE, "ui_scale must be 'auto' or in 0.25..16.0");
                o.ui_scale = gb_scale_from_factor(factor);
                if (!o.ui_scale)
                    return problem(d, id, -ERANGE, "ui_scale must be positive");
            }
            o.present |= GB_OUTPUT_UI_SCALE;
        }
        id = member(d, source, "configure_timeout");
        if (id != GB_SCHEMA_NONE) {
            if ((r = gb_config_duration_ns(&d->input, id, &o.configure_timeout_ns)))
                return problem(d, id, r, "configure_timeout must be a duration");
            o.present |= GB_OUTPUT_CONFIGURE_TIMEOUT;
        }
        const char *const node_names[] = {"render_node", "sample_node"};
        for (unsigned k = 0; k < 2; ++k) {
            id = member(d, source, node_names[k]);
            o.node_paths[k] = GB_SCHEMA_NONE;
            if (id == GB_SCHEMA_NONE)
                continue;
            struct gb_bytes path;
            if ((r = string(d, id, false, &path)))
                return r;
            if (!equal(path, "auto")) {
                if (path.data[0] != '/')
                    return problem(d, id, -EINVAL, "GPU node must be an absolute path or auto");
                o.node_paths[k] = id;
            }
            o.present |= k ? GB_OUTPUT_SAMPLE_NODE : GB_OUTPUT_RENDER_NODE;
        }
        d->outputs[i] = o;
    }
    return 0;
}
int gb_declarations_compile(struct gb_declarations **out, const struct gb_config *input,
                            size_t budget, struct gb_schema_error *error)
{
    if (!out || !input || !input->image.data || !error)
        return -EINVAL;
    *out = nullptr;
    *error = (struct gb_schema_error){};
    if (budget < sizeof(struct gb_declarations)) {
        error->error = -ENOSPC;
        snprintf(error->message, sizeof(error->message), "declaration allocation quota exceeded");
        return -ENOSPC;
    }
    struct gb_declarations *d = calloc(1, sizeof(*d));
    if (!d) {
        error->error = -ENOMEM;
        snprintf(error->message, sizeof(error->message), "declaration allocation failed");
        return -ENOMEM;
    }
    d->references = 1;
    d->input = *input;
    d->bindings.fallback = GB_SCHEMA_NONE;
    d->budget = budget;
    d->allocation = sizeof(*d);
    d->error = error;
    int r = runtime(d, 0);
    if (!r)
        r = providers(d, 0);
    if (!r)
        r = wallpaper(d);
    if (!r)
        r = views(d, 0);
    if (!r && d->view_count)
        r = dependencies(d);
    if (!r)
        r = aliases(d, 0);
    if (!r)
        r = outputs(d, 0);
    if (r < 0) {
        if (!error->error)
            problem(d, GB_SCHEMA_NONE, r, "declaration resource/representation limit");
        gb_declarations_destroy(&d);
        return r;
    }
    d->error = nullptr;
    *out = d;
    return 0;
}
void gb_declarations_acquire(struct gb_declarations *d)
{
    if (d) {
        if (d->references == SIZE_MAX)
            abort();
        ++d->references;
    }
}
void gb_declarations_destroy(struct gb_declarations **handle)
{
    if (!handle || !*handle)
        return;
    struct gb_declarations *d = *handle;
    *handle = nullptr;
    if (--d->references)
        return;
    if (d->mapping) {
        gb_globs_destroy(&d->globs);
        if (munmap(d->mapping, d->mapping_bytes))
            abort();
        free_sized(d, sizeof(*d));
        *handle = nullptr;
        return;
    }
    free_sized(d->providers, (size_t)d->provider_count * sizeof(*d->providers));
    free_sized(d->provider_plans, (size_t)d->provider_count * sizeof(*d->provider_plans));
    free_sized(d->provider_order, (size_t)d->provider_count * sizeof(*d->provider_order));
    free_sized(d->grants, (size_t)d->grant_capacity * sizeof(*d->grants));
    free_sized(d->streams, (size_t)d->stream_capacity * sizeof(*d->streams));
    free_sized(d->images, (size_t)d->image_capacity * sizeof(*d->images));
    free_sized(d->paths, d->path_capacity);
    free_sized(d->configurations, d->configuration_capacity);
    free_sized(d->views, (size_t)d->view_count * sizeof(*d->views));
    free_sized(d->aliases, (size_t)d->alias_count * sizeof(*d->aliases));
    free_sized(d->outputs, (size_t)d->output_count * sizeof(*d->outputs));
    free_sized(d->nodes, (size_t)d->node_capacity * sizeof(*d->nodes));
    free_sized(d->children, (size_t)d->child_capacity * sizeof(*d->children));
    free_sized(d->reduction, (size_t)d->reduction_capacity * sizeof(*d->reduction));
    free_sized(d->dependencies, (size_t)d->view_count * sizeof(*d->dependencies));
    struct gb_decl_bindings *b = &d->bindings;
    free_sized(b->plans, (size_t)b->plan_capacity * sizeof(*b->plans));
    free_sized(b->sources, (size_t)b->source_capacity * sizeof(*b->sources));
    free_sized(b->cells, (size_t)b->cell_capacity * sizeof(*b->cells));
    free_sized(b->parts, (size_t)b->part_capacity * sizeof(*b->parts));
    free_sized(b->origins, (size_t)b->origin_capacity * sizeof(*b->origins));
    free_sized(b->strings, b->string_capacity);
    free_sized(d->actions.groups, (size_t)d->actions.group_capacity * sizeof(*d->actions.groups));
    free_sized(d->actions.items, (size_t)d->actions.capacity * sizeof(*d->actions.items));
    free_sized(d->actions.nodes, (size_t)d->actions.node_capacity * sizeof(*d->actions.nodes));
    gb_globs_destroy(&d->globs);
    free_sized(d, sizeof(*d));
    *handle = nullptr;
}
size_t gb_declarations_allocation(const struct gb_declarations *d)
{
    return d ? d->allocation + gb_globs_allocation(d->globs) : 0;
}
const struct gb_decl_action_group *gb_declarations_action_group(const struct gb_declarations *d,
                                                                uint32_t group)
{
    return d && group < d->actions.group_count ? &d->actions.groups[group] : nullptr;
}
const struct gb_decl_action *gb_declarations_action(const struct gb_declarations *d,
                                                    uint32_t action)
{
    return d && action < d->actions.count ? &d->actions.items[action] : nullptr;
}
uint32_t gb_declarations_action_count(const struct gb_declarations *d)
{
    return d ? d->actions.count : 0;
}
int gb_declarations_action_program(const struct gb_declarations *d, uint32_t action,
                                   struct gb_decl_action_program *out)
{
    const struct gb_decl_action *a = gb_declarations_action(d, action);
    if (!a || !out)
        return -EINVAL;
    if (gb_action_is_popup(a)) {
        *out = (struct gb_decl_action_program){.dynamic = GB_SCHEMA_NONE};
        return 0;
    }
    struct gb_decl_action_program p = {.nodes = d->actions.nodes + a->arguments,
                                       .count = a->count,
                                       .key_bytes = a->key_bytes,
                                       .text_bytes = a->text_bytes,
                                       .dynamic = a->dynamic};
    if (a->plan != GB_SCHEMA_NONE) {
        const struct gb_decl_plan *plan = &d->bindings.plans[a->plan];
        p.events = plan->flags >> 1;
        if (p.events & (1u << GB_EVENT_ACTIVATION_TOKEN))
            p.activation_timeout_ns =
                (uint64_t)plan->activation_wait[1] << 32 | plan->activation_wait[0];
        p.sources = plan->source_count ? d->bindings.sources + plan->first_source : nullptr;
        p.bindings = (struct gb_binding_program){
            .cells = plan->cell_count ? d->bindings.cells + plan->first_cell : nullptr,
            .strings = {d->bindings.strings, d->bindings.string_count},
            .source_count = plan->source_count,
            .cell_count = plan->cell_count,
            .requires_row = (plan->flags & GB_BIND_CURRENT_ROW) != 0};
    }
    *out = p;
    return 0;
}
const struct gb_config *gb_declarations_input(const struct gb_declarations *d)
{
    return d ? &d->input : nullptr;
}
struct gb_bytes gb_declarations_output_bar(const struct gb_declarations *d, uint32_t id)
{
    if (!d || id >= d->output_count)
        return (struct gb_bytes){};
    uint32_t source = d->outputs[id].bar;
    return source == GB_SCHEMA_NONE ? GB_BYTES_LITERAL("main") : value(d, source).text;
}
const struct gb_decl_runtime *gb_declarations_runtime(const struct gb_declarations *d)
{
    return d ? &d->runtime : nullptr;
}
uint32_t gb_declarations_provider_count(const struct gb_declarations *d)
{
    return d ? d->provider_count : 0;
}
int gb_declarations_provider_bucket(const struct gb_declarations *d, enum gb_provider_scope scope,
                                    enum gb_provider_start start, const uint32_t **ids,
                                    uint32_t *count)
{
    if (!d || !ids || !count || scope > GB_SCOPE_SEAT || start > GB_START_DEMAND)
        return -EINVAL;
    unsigned bucket = (unsigned)scope * 2 + start;
    uint32_t first = 0;
    for (unsigned i = 0; i < bucket; ++i)
        first += d->provider_buckets[i];
    *count = d->provider_buckets[bucket];
    *ids = *count ? d->provider_order + first : nullptr;
    return 0;
}
const struct gb_decl_provider *gb_declarations_provider(const struct gb_declarations *d,
                                                        uint32_t id)
{
    return d && id < d->provider_count ? &d->providers[id] : nullptr;
}
const struct gb_decl_provider_plan *gb_declarations_provider_plan(const struct gb_declarations *d,
                                                                  uint32_t id)
{
    return d && id < d->provider_count ? &d->provider_plans[id] : nullptr;
}
const struct gb_decl_grant *gb_declarations_provider_grant(const struct gb_declarations *d,
                                                           uint32_t id, uint32_t ordinal)
{
    const struct gb_decl_provider_plan *p = gb_declarations_provider_plan(d, id);
    return p && ordinal < p->grant_count ? &d->grants[p->first_grant + ordinal] : nullptr;
}
const char *gb_declarations_module_path(const struct gb_declarations *d, uint32_t id)
{
    const struct gb_decl_provider_plan *p = gb_declarations_provider_plan(d, id);
    return p ? d->paths + p->module_offset : nullptr;
}
const char *gb_declarations_file_path(const struct gb_declarations *d, uint32_t id,
                                      uint32_t ordinal)
{
    const struct gb_decl_grant *g = gb_declarations_provider_grant(d, id, ordinal);
    return g && gb_decl_file_grant(g->kind) ? d->paths + g->file.path_offset : nullptr;
}
const char *gb_declarations_file_seed_path(const struct gb_declarations *d, uint32_t id,
                                           uint32_t ordinal)
{
    const struct gb_decl_grant *g = gb_declarations_provider_grant(d, id, ordinal);
    return g && g->kind == GB_GRANT_BLOCK && g->file.seed_length ? d->paths + g->file.seed_offset
                                                                 : nullptr;
}
const struct gb_decl_stream *gb_declarations_stream(const struct gb_declarations *d,
                                                    uint32_t provider, uint32_t ordinal)
{
    const struct gb_decl_grant *g = gb_declarations_provider_grant(d, provider, ordinal);
    return g && g->kind == GB_GRANT_STREAM && g->stream.plan < d->stream_count
               ? &d->streams[g->stream.plan]
               : nullptr;
}
const char *gb_declarations_stream_name(const struct gb_declarations *d, uint32_t provider,
                                        uint32_t ordinal)
{
    const struct gb_decl_stream *s = gb_declarations_stream(d, provider, ordinal);
    return s ? (s->name_length ? d->paths + s->name_offset : "") : nullptr;
}
const struct gb_decl_image *gb_declarations_image(const struct gb_declarations *d,
                                                  uint32_t provider, uint32_t ordinal)
{
    const struct gb_decl_grant *g = gb_declarations_provider_grant(d, provider, ordinal);
    return g && g->kind == GB_GRANT_IMAGE_DECODE && g->image.plan < d->image_count
               ? &d->images[g->image.plan]
               : nullptr;
}
const char *gb_declarations_image_theme(const struct gb_declarations *d, uint32_t provider,
                                        uint32_t ordinal)
{
    const struct gb_decl_image *img = gb_declarations_image(d, provider, ordinal);
    return img && img->theme_length ? d->paths + img->theme_offset : nullptr;
}
const char *gb_declarations_image_theme_dirs(const struct gb_declarations *d, uint32_t provider,
                                             uint32_t ordinal)
{
    const struct gb_decl_image *img = gb_declarations_image(d, provider, ordinal);
    return img && img->theme_dirs_length ? d->paths + img->theme_dirs_offset : nullptr;
}
struct gb_bytes gb_declarations_provider_configuration(const struct gb_declarations *d, uint32_t id)
{
    const struct gb_decl_provider_plan *p = gb_declarations_provider_plan(d, id);
    if (!p)
        return (struct gb_bytes){};
    const uint8_t *data = d->configurations + p->config_offset;
    return (struct gb_bytes){data, gb_get_u32(data + 8)};
}
uint32_t gb_declarations_view_count(const struct gb_declarations *d)
{
    return d ? d->view_count : 0;
}
const struct gb_decl_view *gb_declarations_view(const struct gb_declarations *d, uint32_t id)
{
    return d && id < d->view_count ? &d->views[id] : nullptr;
}
uint32_t gb_declarations_node_count(const struct gb_declarations *d)
{
    return d ? d->node_count : 0;
}
const struct gb_decl_node *gb_declarations_node(const struct gb_declarations *d, uint32_t id)
{
    return d && id < d->node_count ? &d->nodes[id] : nullptr;
}
int gb_declarations_node_when(const struct gb_declarations *d, uint32_t id,
                              struct gb_decl_node_when *out)
{
    const struct gb_decl_node *n = gb_declarations_node(d, id);
    if (!n || !out)
        return -EINVAL;
    if (n->when_plan == GB_SCHEMA_NONE) {
        *out = (struct gb_decl_node_when){};
        return 0;
    }
    const struct gb_decl_bindings *b = &d->bindings;
    if (n->when_plan >= b->plan_count)
        return -EPROTO;
    const struct gb_decl_plan *p = &b->plans[n->when_plan];
    if (p->source_count != 1 || p->cell_count != 1)
        return -EPROTO;
    const struct gb_binding_code_cell *cell = b->cells + p->first_cell;
    *out = (struct gb_decl_node_when){.source = b->sources[p->first_source],
                                      .cell = *cell,
                                      .column = {b->strings + cell->column, cell->column_length},
                                      .origin = member(d, n->source, "when"),
                                      .negate = (n->when_flags & GB_NODE_WHEN_NEGATE) != 0};
    return 1;
}
int gb_declarations_content_program(const struct gb_declarations *d, uint32_t id,
                                    struct gb_decl_content_program *out)
{
    const struct gb_decl_node *n = gb_declarations_node(d, id);
    if (!n || !out || (n->kind != GB_VIEW_TEXT && n->kind != GB_VIEW_IMAGE))
        return -EINVAL;
    if (!(n->flags & GB_NODE_CONTENT_PLAN))
        return -ENODATA;
    const struct gb_decl_bindings *b = &d->bindings;
    if (n->kind == GB_VIEW_IMAGE) {
        const struct gb_binding_code_cell *cell = b->cells + n->image.cell;
        *out = (struct gb_decl_content_program){
            .program = {.cells = cell,
                        .strings = d->input.image,
                        .source_count = 1,
                        .cell_count = 1,
                        .requires_row = (cell->flags & GB_BIND_CURRENT_ROW) != 0},
            .sources = b->sources + n->image.source};
        return 0;
    }
    const struct gb_decl_plan *p = &b->plans[n->text.plan];
    *out = (struct gb_decl_content_program){
        .program = {.cells = p->cell_count ? b->cells + p->first_cell : nullptr,
                    .parts = p->part_count ? b->parts + p->first_part : nullptr,
                    .strings = {b->strings, b->string_count},
                    .source_count = p->source_count,
                    .cell_count = p->cell_count,
                    .part_count = p->part_count,
                    .requires_row = (p->flags & GB_BIND_CURRENT_ROW) != 0},
        .sources = p->source_count ? b->sources + p->first_source : nullptr,
        .origins = p->part_count ? b->origins + p->first_part : nullptr};
    return 0;
}
int gb_declarations_text_literal(const struct gb_declarations *d, uint32_t id, struct gb_bytes *out)
{
    const struct gb_decl_node *n = gb_declarations_node(d, id);
    if (!n || !out || n->kind != GB_VIEW_TEXT)
        return -EINVAL;
    if (n->flags & GB_NODE_CONTENT_PLAN)
        return -ENODATA;
    *out = n->literal.length
               ? (struct gb_bytes){d->bindings.strings + n->literal.offset, n->literal.length}
               : (struct gb_bytes){};
    return 0;
}
const uint32_t *gb_declarations_reduction(const struct gb_declarations *d)
{
    return d ? d->reduction : nullptr;
}
const uint32_t *gb_declarations_dependencies(const struct gb_declarations *d)
{
    return d ? d->dependencies : nullptr;
}
uint32_t gb_declarations_output_count(const struct gb_declarations *d)
{
    return d ? d->output_count : 0;
}
const struct gb_decl_output *gb_declarations_output(const struct gb_declarations *d, uint32_t id)
{
    return d && id < d->output_count ? &d->outputs[id] : nullptr;
}
int gb_declarations_child(const struct gb_declarations *d, uint32_t id, uint32_t ordinal,
                          uint32_t *out)
{
    if (!d || !out || id >= d->node_count)
        return -EINVAL;
    const struct gb_decl_node *n = &d->nodes[id];
    if (n->kind == GB_VIEW_REPEAT) {
        if (ordinal)
            return -ENOENT;
        *out = n->repeat.child;
        return 0;
    }
    if (n->kind > GB_VIEW_POPUP)
        return -EINVAL;
    if (ordinal >= n->children.count)
        return -ENOENT;
    *out = d->children[n->children.first + ordinal];
    return 0;
}
void gb_output_effective_destroy(struct gb_output_effective *out)
{
    if (out) {
        free_sized(out->styles, (size_t)out->style_capacity * sizeof(*out->styles));
        *out = (struct gb_output_effective){};
    }
}
static int add_style(struct gb_output_effective *out, uint32_t source, uint32_t rule, size_t budget,
                     size_t scratch)
{
    if (source == GB_SCHEMA_NONE)
        return 0;
    if (out->style_count == out->style_capacity) {
        uint32_t next = out->style_capacity ? out->style_capacity : 4;
        if (out->style_capacity && ckd_mul(&next, next, 2))
            return -EOVERFLOW;
        size_t bytes;
        if (ckd_mul(&bytes, (size_t)next, sizeof(*out->styles)))
            return -EOVERFLOW;
        if (scratch > budget || bytes > budget - scratch)
            return -ENOSPC;
        void *p = realloc(out->styles, bytes);
        if (!p)
            return -ENOMEM;
        out->styles = p;
        out->style_capacity = next;
    }
    out->styles[out->style_count++] = (struct gb_style_declaration){source, rule};
    return 0;
}
uint32_t gb_declarations_alias_count(const struct gb_declarations *d)
{
    return d ? d->alias_count : 0;
}
static int match_identity_patterns(const struct gb_declarations *d, const uint32_t patterns[4],
                                   const struct gb_glob_text text[4],
                                   const struct gb_glob_text layout_text[2],
                                   const bool has_layout[2], struct gb_glob_workspace **workspace,
                                   size_t budget, bool *out)
{
    bool matched = true;
    for (unsigned j = 0; j < 4 && matched; ++j) {
        if (patterns[j] == GB_SCHEMA_NONE)
            continue;
        int r = gb_globs_match(d->globs, patterns[j], &text[j], workspace, budget, &matched);
        if (r < 0)
            return r;
        if (!matched && j < 2 && has_layout[j]) {
            r = gb_globs_match(d->globs, patterns[j], &layout_text[j], workspace, budget, &matched);
            if (r < 0)
                return r;
        }
    }
    *out = matched;
    return 0;
}
int gb_declarations_output_alias(const struct gb_declarations *d,
                                 const struct gb_output_identity *identity,
                                 struct gb_glob_workspace **workspace, size_t budget,
                                 struct gb_bytes *out_alias)
{
    if (!d || !identity || !workspace || !out_alias)
        return -EINVAL;
    *out_alias = (struct gb_bytes){};
    if (!d->alias_count)
        return -ENOENT;
    const struct gb_bytes inputs[] = {identity->name, identity->description, identity->make,
                                      identity->model};
    struct gb_glob_text text[4];
    for (unsigned i = 0; i < 4; ++i) {
        int r = gb_glob_text_prepare(&text[i], inputs[i], nullptr);
        if (r < 0)
            return r;
    }
    const struct gb_bytes linputs[] = {identity->layout_name, identity->layout_description};
    struct gb_glob_text layout_text[2] = {};
    bool has_layout[2] = {};
    for (unsigned i = 0; i < 2; ++i) {
        if (!linputs[i].length)
            continue;
        int r = gb_glob_text_prepare(&layout_text[i], linputs[i], nullptr);
        if (r < 0)
            return r;
        has_layout[i] = true;
    }
    for (unsigned pass = 0; pass < 2; ++pass) {
        bool want_exact = pass == 0;
        for (uint32_t i = 0; i < d->alias_count; ++i) {
            const struct gb_decl_alias *a = &d->aliases[i];
            if (((a->flags & 1u) != 0) != want_exact)
                continue;
            bool matched = false;
            int r = match_identity_patterns(d, a->patterns, text, layout_text, has_layout,
                                            workspace, budget, &matched);
            if (r < 0)
                return r;
            if (matched) {
                *out_alias = value(d, a->source).key;
                return 0;
            }
        }
    }
    return -ENOENT;
}
int gb_declarations_resolve(const struct gb_declarations *d, struct gb_bytes bar,
                            const struct gb_output_identity *identity,
                            struct gb_glob_workspace **workspace, size_t budget,
                            struct gb_output_effective *out)
{
    if (!d || !identity || !workspace || !out || (bar.length && !bar.data))
        return -EINVAL;
    const struct gb_bytes inputs[] = {identity->name, identity->description, identity->make,
                                      identity->model};
    struct gb_glob_text text[4];
    for (unsigned i = 0; i < 4; ++i) {
        int r = gb_glob_text_prepare(&text[i], inputs[i], nullptr);
        if (r < 0)
            return r;
    }
    const struct gb_bytes linputs[] = {identity->layout_name, identity->layout_description};
    struct gb_glob_text layout_text[2] = {};
    bool has_layout[2] = {};
    for (unsigned i = 0; i < 2; ++i) {
        if (!linputs[i].length)
            continue;
        int r = gb_glob_text_prepare(&layout_text[i], linputs[i], nullptr);
        if (r < 0)
            return r;
        has_layout[i] = true;
    }
    struct gb_output_effective effective = {.owner = d,
                                            .view = GB_SCHEMA_NONE,
                                            .edge = GB_EDGE_TOP,
                                            .layer = 2,
                                            .color_policy = GB_COLOR_AUTO,
                                            .visible = true,
                                            .configure_timeout_ns = UINT64_C(10000000000)};
    for (unsigned i = 0; i < GB_WIN_COUNT; ++i)
        effective.winners[i] = GB_SCHEMA_NONE;
    int r = add_style(&effective, d->runtime.theme, GB_SCHEMA_NONE, budget,
                      gb_glob_workspace_allocation(*workspace));
    if (r < 0)
        goto done;
    bool any = false;
    for (unsigned priority = 0; priority < 3; ++priority)
        for (uint32_t i = 0; i < d->output_count; ++i) {
            const struct gb_decl_output *rule = &d->outputs[i];
            struct gb_bytes rule_bar = gb_declarations_output_bar(d, i);
            if (rule->specificity != priority || rule_bar.length != bar.length ||
                (bar.length && memcmp(rule_bar.data, bar.data, bar.length)))
                continue;
            size_t style_bytes = (size_t)effective.style_capacity * sizeof(*effective.styles);
            if (style_bytes > budget) {
                r = -ENOSPC;
                goto done;
            }
            size_t rem_budget = budget - style_bytes;
            bool matched = true;
            if (rule->alias_id != GB_SCHEMA_NONE && rule->alias_id < d->alias_count) {
                const struct gb_decl_alias *a = &d->aliases[rule->alias_id];
                struct gb_bytes akey = value(d, a->source).key;
                if (identity->alias.length && identity->alias.length == akey.length &&
                    !memcmp(identity->alias.data, akey.data, akey.length)) {
                    matched = true;
                } else {
                    r = match_identity_patterns(d, a->patterns, text, layout_text, has_layout,
                                                workspace, rem_budget, &matched);
                    if (r < 0)
                        goto done;
                }
            }
            if (matched) {
                r = match_identity_patterns(d, rule->patterns, text, layout_text, has_layout,
                                            workspace, rem_budget, &matched);
                if (r < 0)
                    goto done;
            }
            if (!matched)
                continue;
            any = true;
            effective.bar = rule_bar;
            effective.present |= rule->present;
            static constexpr uint32_t masks[] = {
                GB_OUTPUT_VIEW,        GB_OUTPUT_EDGE,        GB_OUTPUT_LAYER,
                GB_OUTPUT_KEYBOARD,    GB_OUTPUT_WIDTH,       GB_OUTPUT_HEIGHT,
                GB_OUTPUT_EXCLUSIVE,   GB_OUTPUT_MARGIN,      GB_OUTPUT_VISIBLE,
                GB_OUTPUT_COLOR,       GB_OUTPUT_SCALE,       GB_OUTPUT_UI_SCALE,
                GB_OUTPUT_RENDER_NODE, GB_OUTPUT_SAMPLE_NODE, GB_OUTPUT_CONFIGURE_TIMEOUT};
            for (unsigned bit = 0; bit < sizeof(masks) / sizeof(*masks); ++bit)
                if (rule->present & masks[bit])
                    effective.winners[bit] = i;
            if ((r = add_style(&effective, rule->style, i, budget,
                               gb_glob_workspace_allocation(*workspace))) < 0)
                goto done;
            if (rule->present & GB_OUTPUT_VIEW)
                effective.view = rule->view;
            if (rule->present & GB_OUTPUT_EDGE)
                effective.edge = rule->edge;
            if (rule->present & GB_OUTPUT_LAYER)
                effective.layer = rule->layer;
            if (rule->present & GB_OUTPUT_KEYBOARD)
                effective.keyboard = rule->keyboard;
            if (rule->present & GB_OUTPUT_WIDTH)
                effective.width = rule->width;
            if (rule->present & GB_OUTPUT_HEIGHT)
                effective.height = rule->height;
            if (rule->present & GB_OUTPUT_EXCLUSIVE) {
                effective.exclusive_mode = rule->exclusive_mode;
                effective.exclusive_zone = rule->exclusive_zone;
            }
            if (rule->present & GB_OUTPUT_EXCLUSIVE_EDGE) {
                effective.exclusive_edge = rule->exclusive_edge;
                effective.winners[GB_WIN_EXCLUSIVE_EDGE] = i;
            }
            if (rule->present & GB_OUTPUT_INPUT_REGION) {
                effective.input_region = rule->input_region;
                effective.winners[GB_WIN_INPUT_REGION] = i;
            }
            if (rule->present & GB_OUTPUT_GLASS) {
                effective.glass = (struct gb_panel_material){rule->glass_kind, rule->glass_radius,
                                                             rule->glass_tint_amount};
                effective.glass_interactive = rule->glass_interactive;
                effective.popup_backdrop = rule->popup_backdrop;
                effective.glass_backdrop = rule->glass_backdrop;
                effective.glass_elements = (struct gb_bytes){};
                if (rule->glass_elements) {
                    const uint8_t *group = d->configurations + rule->glass_elements - 1;
                    effective.glass_elements =
                        (struct gb_bytes){group, 16 + gb_get_u32(group + 4) * 32};
                }
                effective.winners[GB_WIN_GLASS] = i;
            }
            if (rule->present & GB_OUTPUT_MIGRATION) {
                effective.migration_mode = rule->migration_mode;
                effective.migration_target = rule->migration_target == GB_SCHEMA_NONE
                                                 ? (struct gb_bytes){}
                                                 : value(d, rule->migration_target).text;
                effective.winners[GB_WIN_MIGRATION] = i;
            }
            if (rule->present & GB_OUTPUT_MARGIN)
                memcpy(effective.margin, rule->margin, sizeof(rule->margin));
            if (rule->present & GB_OUTPUT_VISIBLE)
                effective.visible = rule->visible;
            if (rule->present & GB_OUTPUT_COLOR)
                effective.color_policy = rule->color_policy;
            if (rule->present & GB_OUTPUT_SCALE) {
                effective.scale = rule->scale;
            }
            if (rule->present & GB_OUTPUT_UI_SCALE) {
                effective.ui_scale = rule->ui_scale;
            }
            if (rule->present & GB_OUTPUT_CONFIGURE_TIMEOUT)
                effective.configure_timeout_ns = rule->configure_timeout_ns;
            for (unsigned k = 0; k < 2; ++k)
                if (rule->present & (k ? GB_OUTPUT_SAMPLE_NODE : GB_OUTPUT_RENDER_NODE))
                    effective.node_paths[k] = rule->node_paths[k] == GB_SCHEMA_NONE
                                                  ? (struct gb_bytes){}
                                                  : value(d, rule->node_paths[k]).text;
            for (unsigned field = 0; field < 3; ++field)
                if (rule->autohide_present & (1u << field))
                    effective.winners[GB_WIN_AUTOHIDE + field] = i;
            if (rule->autohide_present & 1)
                effective.autohide_enabled = rule->autohide_enabled;
            if (rule->autohide_present & 2)
                effective.reveal_ns = rule->reveal_ns;
            if (rule->autohide_present & 4)
                effective.hide_ns = rule->hide_ns;
        }
    if (!any) {
        r = -ENOENT;
        goto done;
    }
    if (effective.view == GB_SCHEMA_NONE) {
        r = -EINVAL;
        goto done;
    }
    gb_output_effective_destroy(out);
    *out = effective;
    return 0;
done:
    gb_output_effective_destroy(&effective);
    return r;
}
