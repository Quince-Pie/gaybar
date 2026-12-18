#include "protocol/configuration_private.h"
#include "schema.h"
#include "worker/wire.h"
#include <string.h>

static bool same_bytes(struct gb_bytes a, struct gb_bytes b)
{
    return a.length == b.length && (!a.length || !memcmp(a.data, b.data, a.length));
}
static bool same_key(const struct gb_declarations *a, uint32_t x, const struct gb_declarations *b,
                     uint32_t y)
{
    struct gb_config_value left, right;
    return !gb_config_get(gb_declarations_input(a), x, &left) &&
           !gb_config_get(gb_declarations_input(b), y, &right) && same_bytes(left.key, right.key);
}
static bool same_options(struct gb_bytes a, struct gb_bytes b)
{
    /* The provider projection already has canonical node order, local child
     * ranges and packed key/text arenas. Only the origin limit and each
     * node's start/end offsets vary with unrelated edits in the KDL. */
    if (a.length != b.length || a.length < GB_CONFIG_HEADER || memcmp(a.data, b.data, 24))
        return false;
    uint32_t n = gb_get_u32(a.data + 12);
    uint64_t arenas = GB_CONFIG_HEADER + (uint64_t)n * GB_CONFIG_NODE;
    if (arenas > a.length)
        return false;
    const uint8_t *x = a.data + GB_CONFIG_HEADER, *y = b.data + GB_CONFIG_HEADER;
    for (uint32_t i = 0; i < n; ++i, x += GB_CONFIG_NODE, y += GB_CONFIG_NODE)
        if (memcmp(x, y, 12) || memcmp(x + 20, y + 20, GB_CONFIG_NODE - 20))
            return false;
    return !memcmp(x, y, a.length - (size_t)arenas);
}
bool gb_declarations_same_values(const struct gb_declarations *a, const struct gb_declarations *b)
{
    return a && b && same_options(gb_declarations_input(a)->image, gb_declarations_input(b)->image);
}
/* Each depth of a prepared subtree has one contiguous interval. Equal child
 * counts preserve the parent of every paired node even when sibling fields
 * outside these subtrees changed their absolute indices. */
static bool same_subtree(const struct gb_config *a, uint32_t ai, const struct gb_config *b,
                         uint32_t bi)
{
    uint32_t width = 1;
    while (width) {
        uint32_t next = 0, ax = 0, bx = 0;
        for (uint32_t i = 0; i < width; ++i) {
            struct gb_config_value x, y;
            if (gb_config_get(a, ai + i, &x) || gb_config_get(b, bi + i, &y) || x.kind != y.kind ||
                !same_bytes(x.key, y.key))
                return false;
            if (gb_config_container(x.kind)) {
                if (x.children.count != y.children.count)
                    return false;
                if (!next && x.children.count) {
                    ax = x.children.first;
                    bx = y.children.first;
                }
                next += x.children.count;
            } else if (gb_config_textual(x.kind)) {
                if (!same_bytes(x.text, y.text))
                    return false;
            } else if (x.bits != y.bits)
                return false;
        }
        ai = ax;
        bi = bx;
        width = next;
    }
    return true;
}
static bool same_table_except(const struct gb_config *a, uint32_t ai, const struct gb_config *b,
                              uint32_t bi, struct gb_bytes key)
{
    struct gb_config_value x, y;
    if (gb_config_get(a, ai, &x) || gb_config_get(b, bi, &y) || x.kind != GB_CONFIG_TABLE ||
        y.kind != GB_CONFIG_TABLE)
        return false;
    uint32_t omit_a, omit_b;
    if (gb_config_find(a, ai, key, &omit_a))
        omit_a = GB_CONFIG_NONE;
    if (gb_config_find(b, bi, key, &omit_b))
        omit_b = GB_CONFIG_NONE;
    uint32_t count = x.children.count - (omit_a != GB_CONFIG_NONE);
    if (count != y.children.count - (omit_b != GB_CONFIG_NONE))
        return false;
    ai = x.children.first;
    bi = y.children.first;
    for (uint32_t i = 0; i < count; ++i) {
        ai += ai == omit_a;
        bi += bi == omit_b;
        if (!same_subtree(a, ai++, b, bi++))
            return false;
    }
    return true;
}
bool gb_declarations_same_live_values(const struct gb_declarations *a,
                                      const struct gb_declarations *b)
{
    if (gb_declarations_same_values(a, b))
        return true;
    uint32_t count = gb_declarations_output_count(a);
    if (!a || !b || count != gb_declarations_output_count(b))
        return false;
    bool policy = false;
    for (uint32_t i = 0; !policy && i < count; ++i)
        policy = ((gb_declarations_output(a, i)->present | gb_declarations_output(b, i)->present) &
                  GB_OUTPUT_CONFIGURE_TIMEOUT) != 0;
    const struct gb_config *x = gb_declarations_input(a), *y = gb_declarations_input(b);
    if (!policy || !same_table_except(x, 0, y, 0, GB_BYTES_LITERAL("outputs")))
        return false;
    for (uint32_t i = 0; i < count; ++i)
        if (!same_table_except(x, gb_declarations_output(a, i)->source, y,
                               gb_declarations_output(b, i)->source,
                               GB_BYTES_LITERAL("configure_timeout")))
            return false;
    return true;
}
static bool same_limits(const struct gb_decl_limits *a, const struct gb_decl_limits *b)
{
    return a->model_bytes == b->model_bytes && a->call_timeout_ns == b->call_timeout_ns &&
           a->startup_timeout_ns == b->startup_timeout_ns && a->cpu_share == b->cpu_share &&
           a->stack_bytes == b->stack_bytes && a->memory_pages == b->memory_pages &&
           a->input_bytes == b->input_bytes && a->output_bytes == b->output_bytes &&
           a->pending_events == b->pending_events && a->capabilities == b->capabilities &&
           a->address_bytes == b->address_bytes && a->icu_bytes == b->icu_bytes &&
           a->calendar_work == b->calendar_work && a->slice_target_ns == b->slice_target_ns &&
           a->shutdown_grace_ns == b->shutdown_grace_ns;
}
static bool same_restart(const struct gb_decl_restart *a, const struct gb_decl_restart *b)
{
    return a->max_attempts == b->max_attempts && a->disabled == b->disabled &&
           a->restart_uninitialized == b->restart_uninitialized &&
           a->initial_backoff_ns == b->initial_backoff_ns &&
           a->max_backoff_ns == b->max_backoff_ns && a->window_ns == b->window_ns;
}
static bool same_opt_cstr(const char *a, const char *b)
{
    if (!a && !b)
        return true;
    return a && b && !strcmp(a, b);
}
static bool same_grant(const struct gb_declarations *a, uint32_t ai,
                       const struct gb_declarations *b, uint32_t bi, uint32_t i)
{
    const struct gb_decl_grant *x = gb_declarations_provider_grant(a, ai, i),
                               *y = gb_declarations_provider_grant(b, bi, i);
    if (x->kind != y->kind || !same_key(a, x->source, b, y->source))
        return false;
    switch (x->kind) {
    case GB_GRANT_SNAPSHOT:
    case GB_GRANT_BLOCK:
    case GB_GRANT_ASSET:
        return x->location == y->location && x->writable == y->writable &&
               x->file.max_bytes == y->file.max_bytes &&
               x->file.seed_location == y->file.seed_location &&
               !strcmp(gb_declarations_file_path(a, ai, i), gb_declarations_file_path(b, bi, i)) &&
               same_opt_cstr(gb_declarations_file_seed_path(a, ai, i),
                             gb_declarations_file_seed_path(b, bi, i));
    case GB_GRANT_TIMER:
        return x->timer.minimum_ns == y->timer.minimum_ns;
    case GB_GRANT_CLOCK:
        return x->clock.allocation_bytes == y->clock.allocation_bytes &&
               x->clock.formatting == y->clock.formatting;
    case GB_GRANT_FRAME:
        return x->frame.allocation_bytes == y->frame.allocation_bytes &&
               x->frame.result_bytes == y->frame.result_bytes;
    case GB_GRANT_IMAGE_DECODE: {
        const struct gb_decl_image *p = gb_declarations_image(a, ai, i),
                                   *q = gb_declarations_image(b, bi, i);
        return p->allocation_bytes == q->allocation_bytes && p->worker_bytes == q->worker_bytes &&
               p->timeout_ns == q->timeout_ns && p->files == q->files &&
               p->chunk_bytes == q->chunk_bytes &&
               same_opt_cstr(gb_declarations_image_theme(a, ai, i),
                             gb_declarations_image_theme(b, bi, i)) &&
               same_opt_cstr(gb_declarations_image_theme_dirs(a, ai, i),
                             gb_declarations_image_theme_dirs(b, bi, i));
    }
    case GB_GRANT_STREAM: {
        const struct gb_decl_stream *p = gb_declarations_stream(a, ai, i),
                                    *q = gb_declarations_stream(b, bi, i);
        return x->location == y->location && p->kind == q->kind && p->port == q->port &&
               p->no_delay == q->no_delay && p->connections == q->connections &&
               p->connect_timeout_ns == q->connect_timeout_ns &&
               p->attempt_delay_ns == q->attempt_delay_ns &&
               p->allocation_bytes == q->allocation_bytes &&
               p->resolution_bytes == q->resolution_bytes && p->receive_bytes == q->receive_bytes &&
               p->send_bytes == q->send_bytes &&
               p->socket_receive_bytes == q->socket_receive_bytes &&
               p->socket_send_bytes == q->socket_send_bytes &&
               p->address_bytes == q->address_bytes &&
               !strcmp(gb_declarations_stream_name(a, ai, i),
                       gb_declarations_stream_name(b, bi, i));
    }
    case GB_GRANT_BUS:
        return false; /* The configured backend rejects this reserved grant kind. */
    }
    return false;
}
bool gb_declarations_same_provider(const struct gb_declarations *a, uint32_t ai,
                                   const struct gb_declarations *b, uint32_t bi)
{
    const struct gb_decl_provider *x = gb_declarations_provider(a, ai),
                                  *y = gb_declarations_provider(b, bi);
    if (!x || !y || x->scope != y->scope || x->module_location != y->module_location ||
        !same_key(a, x->source, b, y->source) ||
        strcmp(gb_declarations_module_path(a, ai), gb_declarations_module_path(b, bi)))
        return false;
    const struct gb_decl_provider_plan *p = gb_declarations_provider_plan(a, ai),
                                       *q = gb_declarations_provider_plan(b, bi);
    if (p->grant_count != q->grant_count || !same_limits(&p->limits, &q->limits) ||
        !same_restart(&p->restart, &q->restart) ||
        !same_options(gb_declarations_provider_configuration(a, ai),
                      gb_declarations_provider_configuration(b, bi)))
        return false;
    for (uint32_t i = 0; i < p->grant_count; ++i)
        if (!same_grant(a, ai, b, bi, i))
            return false;
    return true;
}
