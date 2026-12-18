#include "prepared.h"
#include "export.h"
#include "glob_private.h"
#include "kdl.h"
#include "protocol/wallpaper.h"
#include "schema_private.h"
#include "worker/wire.h"
#include <errno.h>
#include <fcntl.h>
#include <stdckdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

/* One ephemeral native ABI, never a module protocol or persistent cache. All
 * records are pointer-free. Header and GBC are little endian; native records
 * have fixed layouts on the supported little-endian 64-bit Linux targets. */
static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ && sizeof(size_t) == 8);
static_assert(sizeof(struct gb_decl_provider) == 24 && sizeof(struct gb_decl_view) == 20 &&
              sizeof(struct gb_decl_node) == 40 && sizeof(struct gb_decl_output) == 184 &&
              sizeof(struct gb_decl_alias) == 24 && sizeof(struct interval) == 8 &&
              sizeof(struct pattern) == 16);
enum {
    SOURCE,
    TYPED,
    PROVIDERS,
    VIEWS,
    NODES,
    OUTPUTS,
    CHILDREN,
    REDUCTION,
    DEPENDENCIES,
    CODE,
    RANGES,
    PATTERNS,
    BIND_PLANS,
    BIND_SOURCES,
    BIND_CELLS,
    BIND_PARTS,
    BIND_ORIGINS,
    BIND_TEXT,
    PROVIDER_PLANS,
    GRANTS,
    PATHS,
    CONFIGURATIONS,
    PROVIDER_ORDER,
    PROVIDER_BUCKETS,
    STREAMS,
    ACTION_GROUPS,
    ACTIONS,
    ARGUMENTS,
    IMAGES,
    ALIASES,
    SECTIONS,
    KEYBOARD = 32 + SECTIONS * 8,
    RUNTIME_EXT = KEYBOARD + 48,
    HEADER = RUNTIME_EXT + 112,
    MAGIC = 0x31434447,
    VERSION = 37
};
static const uint32_t widths[SECTIONS] = {1,
                                          1,
                                          24,
                                          20,
                                          sizeof(struct gb_decl_node),
                                          sizeof(struct gb_decl_output),
                                          4,
                                          4,
                                          4,
                                          4,
                                          8,
                                          16,
                                          28,
                                          8,
                                          24,
                                          20,
                                          12,
                                          1,
                                          sizeof(struct gb_decl_provider_plan),
                                          sizeof(struct gb_decl_grant),
                                          1,
                                          1,
                                          4,
                                          4,
                                          72,
                                          12,
                                          sizeof(struct gb_decl_action),
                                          12,
                                          sizeof(struct gb_decl_image),
                                          sizeof(struct gb_decl_alias)};
static_assert(sizeof(struct gb_decl_limits) == 96 && sizeof(struct gb_decl_restart) == 32 &&
              sizeof(struct gb_decl_provider_plan) == 160 && sizeof(struct gb_decl_grant) == 40);
static_assert(sizeof(struct gb_decl_stream) == 72);
static_assert(sizeof(struct gb_decl_image) == 48);
static_assert(sizeof(struct gb_decl_plan) == 28 && sizeof(struct gb_decl_model_source) == 8 &&
              sizeof(struct gb_decl_origin) == 12);
static int geometry(const uint32_t counts[SECTIONS], size_t offsets[SECTIONS], size_t *total)
{
    size_t at = HEADER;
    for (unsigned i = 0; i < SECTIONS; ++i) {
        size_t bytes;
        if (ckd_add(&at, at, 7))
            return -EOVERFLOW;
        at &= ~(size_t)7;
        offsets[i] = at;
        if (ckd_mul(&bytes, (size_t)counts[i], widths[i]) || ckd_add(&at, at, bytes))
            return -EOVERFLOW;
    }
    if (at > INT64_MAX)
        return -EOVERFLOW;
    *total = at;
    return 0;
}
/* Copy fields, not C padding or inactive union storage. Bounded producer
 * scratch avoids a second complete representation just for serialization. */
#define COPY(field) memcpy(out + offsetof(__typeof__(*p), field), &p->field, sizeof(p->field))
static void pack(unsigned section, uint8_t *out, const void *record)
{
    memset(out, 0, widths[section]);
    if (section == PROVIDERS) {
        const struct gb_decl_provider *p = record;
        COPY(source);
        COPY(module);
        COPY(config);
        COPY(grants);
        COPY(limits);
        COPY(scope);
        COPY(start);
        COPY(module_location);
    } else if (section == VIEWS) {
        const struct gb_decl_view *p = record;
        COPY(source);
        COPY(root);
        COPY(first);
        COPY(count);
        COPY(requires_row);
        COPY(interactive);
        COPY(pointer_actions);
        COPY(text_input);
    } else if (section == NODES) {
        const struct gb_decl_node *p = record;
        COPY(source);
        COPY(parent);
        COPY(subtree_end);
        COPY(style);
        COPY(actions);
        COPY(when_plan);
        COPY(kind);
        COPY(flags);
        COPY(cursor);
        COPY(when_flags);
        if (p->kind <= GB_VIEW_POPUP) {
            COPY(children);
        } else if (p->kind == GB_VIEW_IMAGE && (p->flags & GB_NODE_CONTENT_PLAN)) {
            COPY(image);
        } else if (p->kind == GB_VIEW_TEXT) {
            if (p->flags & GB_NODE_CONTENT_PLAN) {
                COPY(text);
            } else {
                COPY(literal);
            }
        } else if (p->kind == GB_VIEW_REFERENCE) {
            COPY(reference);
        } else if (p->kind == GB_VIEW_REPEAT) {
            COPY(repeat);
        } else {
            COPY(widget);
        }
    } else if (section == OUTPUTS) {
        const struct gb_decl_output *p = record;
        COPY(source);
        COPY(bar);
        COPY(view);
        COPY(style);
        COPY(autohide);
        COPY(patterns);
        COPY(node_paths);
        COPY(alias_id);
        COPY(migration_target);
        COPY(present);
        COPY(width);
        COPY(height);
        COPY(exclusive_zone);
        COPY(margin);
        COPY(scale);
        COPY(ui_scale);
        COPY(edge);
        COPY(layer);
        COPY(keyboard);
        COPY(specificity);
        COPY(exclusive_mode);
        COPY(color_policy);
        COPY(visible);
        COPY(autohide_enabled);
        COPY(autohide_present);
        COPY(exclusive_edge);
        COPY(input_region);
        COPY(migration_mode);
        COPY(glass_radius);
        COPY(glass_tint_amount);
        COPY(glass_interactive);
        COPY(popup_backdrop);
        COPY(glass_kind);
        COPY(glass_backdrop);
        COPY(glass_elements);
        COPY(reveal_ns);
        COPY(hide_ns);
        COPY(configure_timeout_ns);
    } else if (section == PATTERNS) {
        const struct pattern *p = record;
        COPY(first);
        COPY(words);
        COPY(states);
        COPY(kind);
    } else if (section == PROVIDER_PLANS) {
        const struct gb_decl_provider_plan *p = record;
        COPY(limits.model_bytes);
        COPY(limits.call_timeout_ns);
        COPY(limits.startup_timeout_ns);
        COPY(limits.cpu_share);
        COPY(limits.slice_target_ns);
        COPY(limits.shutdown_grace_ns);
        COPY(limits.stack_bytes);
        COPY(limits.memory_pages);
        COPY(limits.input_bytes);
        COPY(limits.output_bytes);
        COPY(limits.pending_events);
        COPY(limits.capabilities);
        COPY(limits.address_bytes);
        COPY(limits.icu_bytes);
        COPY(limits.calendar_work);
        COPY(restart.max_attempts);
        COPY(restart.disabled);
        COPY(restart.restart_uninitialized);
        COPY(restart.initial_backoff_ns);
        COPY(restart.max_backoff_ns);
        COPY(restart.window_ns);
        COPY(module_offset);
        COPY(config_offset);
        COPY(first_grant);
        COPY(grant_count);
        COPY(service_bytes);
        COPY(file_count);
        COPY(initial_bytes);
    } else if (section == IMAGES) {
        const struct gb_decl_image *p = record;
        COPY(allocation_bytes);
        COPY(worker_bytes);
        COPY(timeout_ns);
        COPY(files);
        COPY(chunk_bytes);
        COPY(theme_offset);
        COPY(theme_length);
        COPY(theme_dirs_offset);
        COPY(theme_dirs_length);
    } else if (section == ALIASES) {
        const struct gb_decl_alias *p = record;
        COPY(source);
        COPY(patterns);
        COPY(flags);
    } else if (section == GRANTS) {
        const struct gb_decl_grant *p = record;
        COPY(source);
        COPY(kind);
        COPY(location);
        if (gb_decl_file_grant(p->kind)) {
            COPY(file.path_offset);
            COPY(file.path_length);
            COPY(file.path_source);
            COPY(file.max_bytes);
            COPY(file.seed_offset);
            COPY(file.seed_length);
            COPY(file.seed_source);
            COPY(file.seed_location);
            if (p->kind == GB_GRANT_BLOCK) {
                COPY(writable);
            }
        } else if (p->kind == GB_GRANT_TIMER) {
            COPY(timer.minimum_ns);
            COPY(timer.minimum_source);
        } else if (p->kind == GB_GRANT_STREAM) {
            COPY(stream.plan);
        } else if (p->kind == GB_GRANT_IMAGE_DECODE) {
            COPY(image.plan);
        } else if (p->kind == GB_GRANT_CLOCK) {
            COPY(clock.allocation_bytes);
            COPY(clock.formatting);
        } else if (p->kind == GB_GRANT_FRAME) {
            COPY(frame.allocation_bytes);
            COPY(frame.result_bytes);
        }
    } else
        memcpy(out, record, widths[section]);
}
#undef COPY
/* A flush ends a scratch lifetime. Direct sections remain borrowed until the
 * syscall completes. A section split by scratch exhaustion starts a new batch,
 * so there is at most one data vector and one alignment vector per section. */
struct section_writer {
    int fd, count;
    struct iovec vec[1 + 2 * SECTIONS];
};
static void append(struct section_writer *w, const void *p, size_t size)
{
    if (size)
        w->vec[w->count++] = (struct iovec){(void *)p, size};
}
static int flush(struct section_writer *w)
{
    struct iovec *v = w->vec;
    int count = w->count;
    while (count) {
        ssize_t n = writev(w->fd, v, count);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return n < 0 ? -errno : -EIO;
        size_t used = (size_t)n;
        while (count && used >= v->iov_len) {
            used -= v->iov_len;
            ++v;
            --count;
        }
        if (used) {
            v->iov_base = (uint8_t *)v->iov_base + used;
            v->iov_len -= used;
        }
    }
    w->count = 0;
    return 0;
}
static int write_sections(int fd, const uint8_t header[HEADER], const void *const data[SECTIONS],
                          const uint32_t counts[SECTIONS], const size_t offsets[SECTIONS])
{
    struct section_writer w;
    w.fd = fd;
    w.count = 0;
    uint8_t scratch[16384];
    const uint8_t zero[8] = {};
    size_t used = 0, end = HEADER;
    append(&w, header, HEADER);
    for (unsigned s = 0; s < SECTIONS; ++s) {
        size_t width = widths[s], bytes = (size_t)counts[s] * width;
        append(&w, zero, offsets[s] - end);
        end = offsets[s] + bytes;
        if (s < PROVIDERS || (s >= CHILDREN && s <= RANGES) ||
            (s >= BIND_PLANS && s != GRANTS && s != PROVIDER_PLANS && s != IMAGES &&
             s != ALIASES)) {
            append(&w, data[s], bytes);
            continue;
        }
        const uint8_t *records = data[s];
        while (bytes) {
            size_t n = (sizeof(scratch) - used) / width;
            if (!n) {
                int r = flush(&w);
                if (r)
                    return r;
                used = 0;
                continue;
            }
            size_t chunk = n * width;
            if (chunk > bytes)
                chunk = bytes;
            for (size_t i = 0; i < chunk; i += width)
                pack(s, scratch + used + i, records + i);
            append(&w, scratch + used, chunk);
            used += chunk;
            records += chunk;
            bytes -= chunk;
        }
    }
    return flush(&w);
}
static int publish(int *out, const struct gb_declarations *d, struct gb_bytes source, size_t budget)
{
    const struct gb_globs empty = {}, *g = d->globs ? d->globs : &empty;
    const struct gb_decl_bindings *b = &d->bindings;
    uint32_t counts[SECTIONS] = {source.length,     d->input.image.length,
                                 d->provider_count, d->view_count,
                                 d->node_count,     d->output_count,
                                 d->child_count,    d->reduction_count,
                                 d->view_count,     g->words,
                                 g->range_count,    g->count,
                                 b->plan_count,     b->source_count,
                                 b->cell_count,     b->part_count,
                                 b->part_count,     b->string_count,
                                 d->provider_count, d->grant_count,
                                 d->path_length,    d->configuration_length,
                                 d->provider_count, 6,
                                 d->stream_count,   d->actions.group_count,
                                 d->actions.count,  d->actions.node_count,
                                 d->image_count,    d->alias_count};
    const void *data[SECTIONS] = {source.data,       d->input.image.data,
                                  d->providers,      d->views,
                                  d->nodes,          d->outputs,
                                  d->children,       d->reduction,
                                  d->dependencies,   g->code,
                                  g->ranges,         g->patterns,
                                  b->plans,          b->sources,
                                  b->cells,          b->parts,
                                  b->origins,        b->strings,
                                  d->provider_plans, d->grants,
                                  d->paths,          d->configurations,
                                  d->provider_order, d->provider_buckets,
                                  d->streams,        d->actions.groups,
                                  d->actions.items,  d->actions.nodes,
                                  d->images,         d->aliases};
    size_t offsets[SECTIONS], total;
    int r = geometry(counts, offsets, &total);
    if (r < 0)
        return r;
    if (budget < sizeof(*d) + sizeof(*g) || total > budget - sizeof(*d) - sizeof(*g))
        return -ENOSPC;
    uint8_t header[HEADER] = {};
    gb_put_u32(header, MAGIC);
    gb_put_u32(header + 4, VERSION);
    gb_put_u32(header + 8, HEADER);
    gb_put_u32(header + 12, 0x01020304);
    gb_put_u64(header + 16, total);
    gb_put_u32(header + 24, d->runtime.renderer);
    gb_put_u32(header + 28, d->runtime.theme);
    const struct gb_keyboard_limits *k = &d->runtime.keyboard;
    gb_put_u64(header + KEYBOARD, k->metadata_bytes);
    gb_put_u64(header + KEYBOARD + 8, k->address_bytes);
    gb_put_u64(header + KEYBOARD + 16, k->total_address_bytes);
    gb_put_u64(header + KEYBOARD + 24, k->timeout_ns);
    gb_put_u32(header + KEYBOARD + 32, k->output_bytes);
    gb_put_u32(header + KEYBOARD + 36, k->batch_keys);
    gb_put_u64(header + KEYBOARD + 40, d->runtime.composition_bytes);
    uint8_t *rx = header + RUNTIME_EXT;
    uint32_t rt_flags = (d->runtime.share_worker_group ? 1u : 0u) |
                        (d->runtime.explicit_renderer ? 2u : 0u) |
                        (d->runtime.restart.disabled ? 4u : 0u) |
                        (d->runtime.restart.restart_uninitialized ? 8u : 0u);
    gb_put_u32(rx, rt_flags);
    gb_put_u32(rx + 4, d->runtime.restart.max_attempts);
    gb_put_u64(rx + 8, d->runtime.restart.initial_backoff_ns);
    gb_put_u64(rx + 16, d->runtime.restart.max_backoff_ns);
    gb_put_u64(rx + 24, d->runtime.restart.window_ns);
    gb_put_u64(rx + 32, d->runtime.arena_bytes);
    gb_put_u64(rx + 40, d->runtime.cache_bytes);
    gb_put_u64(rx + 48, d->runtime.gpu_bytes);
    gb_put_u64(rx + 56, d->runtime.view_bytes);
    gb_put_u64(rx + 64, d->runtime.text_bytes);
    gb_put_u64(rx + 72, d->runtime.registry_bytes);
    gb_put_u64(rx + 80, d->runtime.service_bytes);
    gb_put_u64(rx + 88, d->runtime.wasm_bytes);
    gb_put_u32(rx + 96, d->runtime.buffers);
    gb_put_u32(rx + 100, d->runtime.max_instances);
    gb_put_u32(rx + 104, d->runtime.starting_limit);
    gb_put_u32(rx + 108, d->runtime.wallpaper);
    for (unsigned i = 0; i < SECTIONS; ++i) {
        gb_put_u32(header + 32 + i * 4, counts[i]);
        gb_put_u32(header + 32 + SECTIONS * 4 + i * 4, widths[i]);
    }
    int fd =
        memfd_create("gaybar-configuration", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
    if (fd < 0)
        return -errno;
    r = write_sections(fd, header, data, counts, offsets);
    if (!r && fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL) < 0)
        r = -errno;
    if (r < 0)
        (void)close(fd);
    else
        *out = fd;
    return r;
}
int gb_declarations_prepare_file(int *out, struct gb_bytes source, size_t budget,
                                 struct gb_schema_error *error)
{
    if (!out || !error || (source.length && !source.data))
        return -EINVAL;
    *out = -1;
    *error = (struct gb_schema_error){};
    struct gb_config_image image = {};
    struct gb_declarations *d = nullptr;
    int r = gb_kdl_config(source, budget, &image, error);
    if (r < 0)
        goto done;
    struct gb_config input;
    r = gb_config_open(&input, (struct gb_bytes){image.data, image.length}, nullptr);
    if (!r)
        r = gb_declarations_compile(&d, &input, budget - image.length, error);
    if (!r)
        r = publish(out, d, source, budget);
done:
    gb_declarations_destroy(&d);
    gb_config_image_free(&image);
    if (r < 0 && !error->error) {
        error->error = r;
        snprintf(error->message, sizeof(error->message), "configuration preparation failed: %s",
                 r >= -4095 ? strerror(-r) : "native error");
    }
    return r;
}
int gb_declarations_map_trusted(struct gb_declarations **out, int fd, size_t budget)
{
    if (!out)
        return -EINVAL;
    *out = nullptr;
    int seals = fcntl(fd, F_GET_SEALS);
    if (seals < 0)
        return -errno;
    constexpr int required = F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL;
    if ((seals & required) != required)
        return -EPERM;
    struct stat info;
    if (fstat(fd, &info) < 0)
        return -errno;
    if (!S_ISREG(info.st_mode) || info.st_size < HEADER || (uint64_t)info.st_size > SIZE_MAX)
        return -EPROTO;
    size_t bytes = (size_t)info.st_size,
           overhead = sizeof(struct gb_declarations) + sizeof(struct gb_globs);
    if (budget < overhead || bytes > budget - overhead)
        return -ENOSPC;
    uint8_t *mapping = mmap(nullptr, bytes, PROT_READ, MAP_PRIVATE, fd, 0);
    if (mapping == MAP_FAILED)
        return -errno;
    int r = -EPROTO;
    const uint8_t *k = mapping + KEYBOARD;
    struct gb_keyboard_limits keyboard = {gb_get_u64(k),      gb_get_u64(k + 8),
                                          gb_get_u64(k + 16), gb_get_u64(k + 24),
                                          gb_get_u32(k + 32), gb_get_u32(k + 36)};
    uint32_t counts[SECTIONS];
    size_t offsets[SECTIONS], total;
    if (gb_get_u32(mapping) != MAGIC || gb_get_u32(mapping + 4) != VERSION ||
        gb_get_u32(mapping + 8) != HEADER || gb_get_u32(mapping + 12) != 0x01020304 ||
        gb_get_u64(mapping + 16) != bytes || gb_get_u32(mapping + 24) > GB_RENDERER_AUTO ||
        !gb_keyboard_limits_valid(&keyboard))
        goto failed;
    for (unsigned i = 0; i < SECTIONS; ++i) {
        counts[i] = gb_get_u32(mapping + 32 + i * 4);
        if (gb_get_u32(mapping + 32 + SECTIONS * 4 + i * 4) != widths[i])
            goto failed;
    }
    if (geometry(counts, offsets, &total) || total != bytes || counts[TYPED] < GB_CONFIG_HEADER ||
        (!counts[VIEWS] && (!gb_get_u32(mapping + RUNTIME_EXT + 108) || counts[OUTPUTS])) ||
        (!!counts[VIEWS] != !!counts[NODES]) || counts[NODES] != counts[REDUCTION] ||
        counts[VIEWS] != counts[DEPENDENCIES] || counts[BIND_PARTS] != counts[BIND_ORIGINS] ||
        counts[PROVIDERS] != counts[PROVIDER_PLANS] ||
        counts[PROVIDERS] != counts[PROVIDER_ORDER] || counts[PROVIDER_BUCKETS] != 6)
        goto failed;
    uint64_t bucket_total = 0;
    for (unsigned i = 0; i < 6; ++i)
        bucket_total += gb_get_u32(mapping + offsets[PROVIDER_BUCKETS] + i * 4);
    if (bucket_total != counts[PROVIDERS])
        goto failed;
    uint32_t wallpaper = gb_get_u32(mapping + RUNTIME_EXT + 108);
    if (wallpaper) {
        uint32_t pos = wallpaper - 1, size = counts[CONFIGURATIONS];
        if (pos > size || size - pos < sizeof(struct gb_wall_header))
            goto failed;
        const uint8_t *plan = mapping + offsets[CONFIGURATIONS] + pos;
        uint32_t length = gb_get_u32(plan + 4);
        if (length > size - pos || !gb_wall_valid((struct gb_bytes){plan, length}))
            goto failed;
    }
    const uint8_t *typed = mapping + offsets[TYPED];
    uint32_t count = gb_get_u32(typed + 12), keys = gb_get_u32(typed + 16),
             text = gb_get_u32(typed + 20);
    if (gb_get_u32(typed) != GB_CONFIG_MAGIC || gb_get_u32(typed + 4) != GB_CONFIG_VERSION ||
        gb_get_u32(typed + 8) != counts[TYPED] || !count || gb_get_u32(typed + 28) ||
        GB_CONFIG_HEADER + (uint64_t)count * GB_CONFIG_NODE + keys + text != counts[TYPED] ||
        gb_get_u32(typed + 24) > counts[SOURCE])
        goto failed;
    struct gb_declarations *d = calloc(1, sizeof(*d));
    struct gb_globs *g = calloc(1, sizeof(*g));
    if (!d || !g) {
        free(d);
        free(g);
        r = -ENOMEM;
        goto failed;
    }
    d->references = 1;
    d->mapping = mapping;
    d->mapping_bytes = bytes;
    d->allocation = bytes + sizeof(*d);
    uint32_t key_offset = GB_CONFIG_HEADER + count * GB_CONFIG_NODE;
    d->input = (struct gb_config){.image = {typed, counts[TYPED]},
                                  .count = count,
                                  .keys = key_offset,
                                  .text = key_offset + keys,
                                  .origin_limit = gb_get_u32(typed + 24)};
    d->source = (struct gb_bytes){mapping + offsets[SOURCE], counts[SOURCE]};
    const uint8_t *rx = mapping + RUNTIME_EXT;
    uint32_t rt_flags = gb_get_u32(rx);
    d->runtime =
        (struct gb_decl_runtime){.renderer = (enum gb_runtime_renderer)gb_get_u32(mapping + 24),
                                 .share_worker_group = (rt_flags & 1u) != 0,
                                 .explicit_renderer = (rt_flags & 2u) != 0,
                                 .theme = gb_get_u32(mapping + 28),
                                 .keyboard = keyboard,
                                 .composition_bytes = gb_get_u64(k + 40),
                                 .restart = {.max_attempts = gb_get_u32(rx + 4),
                                             .disabled = (rt_flags & 4u) != 0,
                                             .restart_uninitialized = (rt_flags & 8u) != 0,
                                             .initial_backoff_ns = gb_get_u64(rx + 8),
                                             .max_backoff_ns = gb_get_u64(rx + 16),
                                             .window_ns = gb_get_u64(rx + 24)},
                                 .arena_bytes = gb_get_u64(rx + 32),
                                 .cache_bytes = gb_get_u64(rx + 40),
                                 .gpu_bytes = gb_get_u64(rx + 48),
                                 .view_bytes = gb_get_u64(rx + 56),
                                 .text_bytes = gb_get_u64(rx + 64),
                                 .registry_bytes = gb_get_u64(rx + 72),
                                 .service_bytes = gb_get_u64(rx + 80),
                                 .wasm_bytes = gb_get_u64(rx + 88),
                                 .buffers = gb_get_u32(rx + 96),
                                 .max_instances = gb_get_u32(rx + 100),
                                 .starting_limit = gb_get_u32(rx + 104),
                                 .wallpaper = gb_get_u32(rx + 108)};
    d->providers = (void *)(mapping + offsets[PROVIDERS]);
    d->provider_count = counts[PROVIDERS];
    d->provider_plans = (void *)(mapping + offsets[PROVIDER_PLANS]);
    d->grants = (void *)(mapping + offsets[GRANTS]);
    d->grant_count = counts[GRANTS];
    d->streams = (void *)(mapping + offsets[STREAMS]);
    d->stream_count = counts[STREAMS];
    d->images = (void *)(mapping + offsets[IMAGES]);
    d->image_count = counts[IMAGES];
    d->aliases = (void *)(mapping + offsets[ALIASES]);
    d->alias_count = counts[ALIASES];
    d->actions.groups = (void *)(mapping + offsets[ACTION_GROUPS]);
    d->actions.group_count = counts[ACTION_GROUPS];
    d->actions.items = (void *)(mapping + offsets[ACTIONS]);
    d->actions.count = counts[ACTIONS];
    d->actions.nodes = (void *)(mapping + offsets[ARGUMENTS]);
    d->actions.node_count = counts[ARGUMENTS];
    d->paths = (void *)(mapping + offsets[PATHS]);
    d->path_length = counts[PATHS];
    d->configurations = mapping + offsets[CONFIGURATIONS];
    d->configuration_length = counts[CONFIGURATIONS];
    d->provider_order = (void *)(mapping + offsets[PROVIDER_ORDER]);
    memcpy(d->provider_buckets, mapping + offsets[PROVIDER_BUCKETS], sizeof(d->provider_buckets));
    d->views = (void *)(mapping + offsets[VIEWS]);
    d->view_count = counts[VIEWS];
    d->nodes = (void *)(mapping + offsets[NODES]);
    d->node_count = counts[NODES];
    d->outputs = (void *)(mapping + offsets[OUTPUTS]);
    d->output_count = counts[OUTPUTS];
    d->children = (void *)(mapping + offsets[CHILDREN]);
    d->child_count = counts[CHILDREN];
    d->reduction = (void *)(mapping + offsets[REDUCTION]);
    d->reduction_count = counts[REDUCTION];
    d->dependencies = (void *)(mapping + offsets[DEPENDENCIES]);
    struct gb_decl_bindings *b = &d->bindings;
    b->plans = (void *)(mapping + offsets[BIND_PLANS]);
    b->plan_count = counts[BIND_PLANS];
    b->sources = (void *)(mapping + offsets[BIND_SOURCES]);
    b->source_count = counts[BIND_SOURCES];
    b->cells = (void *)(mapping + offsets[BIND_CELLS]);
    b->cell_count = counts[BIND_CELLS];
    b->parts = (void *)(mapping + offsets[BIND_PARTS]);
    b->part_count = counts[BIND_PARTS];
    b->origins = (void *)(mapping + offsets[BIND_ORIGINS]);
    b->strings = mapping + offsets[BIND_TEXT];
    b->string_count = counts[BIND_TEXT];
    b->fallback = GB_SCHEMA_NONE;
    d->globs = g;
    g->borrowed = true;
    g->allocation = sizeof(*g);
    g->code = (void *)(mapping + offsets[CODE]);
    g->words = counts[CODE];
    g->ranges = (void *)(mapping + offsets[RANGES]);
    g->range_count = counts[RANGES];
    g->patterns = (void *)(mapping + offsets[PATTERNS]);
    g->count = counts[PATTERNS];
    *out = d;
    return 0;
failed:
    if (munmap(mapping, bytes))
        abort();
    return r;
}
struct gb_bytes gb_declarations_source(const struct gb_declarations *d)
{
    return d ? d->source : (struct gb_bytes){};
}
