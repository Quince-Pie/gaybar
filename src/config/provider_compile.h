/* Native provider declarations; included once by schema.c. Module-owned
 * configuration remains opaque typed data and is never interpreted here. */
#include "protocol/address.h"
#include "protocol/provider.h"
#include "system/clock.h"
#include "worker/runtime.h"
#include <limits.h>
static int provider_name(struct gb_declarations *d, struct gb_bytes path, uint32_t *offset,
                         uint32_t *length)
{
    uint32_t end;
    if (ckd_add(&end, d->path_length, path.length) || ckd_add(&end, end, 1))
        return -EOVERFLOW;
    int r = grow(d, (void **)&d->paths, &d->path_capacity, end, 1);
    if (r < 0)
        return r;
    *offset = d->path_length;
    *length = path.length;
    memcpy(d->paths + d->path_length, path.data, path.length);
    d->paths[end - 1] = 0;
    d->path_length = end;
    return 0;
}
static int provider_path(struct gb_declarations *d, uint32_t source, struct gb_bytes path,
                         uint32_t *offset, uint32_t *length, enum gb_path_location *location)
{
    *location = GB_PATH_CONFIG;
    if (path.length >= 7 && !memcmp(path.data, "bundle:", 7)) {
        path.data += 7;
        path.length -= 7;
        if (!path.length || path.data[0] == '/')
            return problem(d, source, -EINVAL, "bundle path must be nonempty and relative");
        *location = GB_PATH_BUNDLE;
    } else if (path.data[0] == '/')
        *location = GB_PATH_ABSOLUTE;
    return provider_name(d, path, offset, length);
}
static int provider_limit32(struct gb_declarations *d, uint32_t input, bool bytes, uint32_t *out)
{
    uint64_t n;
    int r =
        bytes ? gb_config_size_bytes(&d->input, input, &n) : gb_config_u64(&d->input, input, &n);
    if (r < 0 || !n || n > UINT32_MAX)
        return problem(d, input, r < 0 ? r : -ERANGE,
                       "provider limit must be positive and fit u32");
    *out = (uint32_t)n;
    return 0;
}
static int provider_limits(struct gb_declarations *d, const struct gb_decl_provider *p,
                           struct gb_decl_limits *limits, bool *explicit_input)
{
    *limits = (struct gb_decl_limits){.model_bytes = 1 << 26,
                                      .call_timeout_ns = 5'000'000'000,
                                      .stack_bytes = 65536,
                                      .memory_pages = 4096,
                                      .input_bytes = 1 << 20,
                                      .output_bytes = 1 << 24,
                                      .pending_events = 64};
    *explicit_input = false;
    int r;
    if (p->limits != GB_SCHEMA_NONE) {
        static const char *const names[] = {
            "stack_bytes",         "memory_pages",   "input_bytes",   "output_bytes",
            "model_bytes",         "pending_events", "call_timeout",  "cpu_share",
            "address_space_bytes", "icu_heap_bytes", "calendar_work", "startup_timeout",
            "slice_target",        "shutdown_grace"};
        if ((r = fields(d, p->limits, names, sizeof(names) / sizeof(*names))) < 0)
            return r;
        uint32_t *const destinations[] = {&limits->stack_bytes, &limits->memory_pages,
                                          &limits->input_bytes, &limits->output_bytes,
                                          &limits->pending_events};
        const unsigned fields_[] = {0, 1, 2, 3, 5};
        for (unsigned i = 0; i < 5; ++i) {
            uint32_t id = member(d, p->limits, names[fields_[i]]);
            if (id == GB_SCHEMA_NONE)
                continue;
            if ((r = provider_limit32(d, id, i != 1 && i != 4, destinations[i])) < 0)
                return r;
            if (i == 2)
                *explicit_input = true;
        }
        uint32_t id = member(d, p->limits, "model_bytes");
        if (id != GB_SCHEMA_NONE &&
            ((r = gb_config_size_bytes(&d->input, id, &limits->model_bytes)) < 0 ||
             !limits->model_bytes))
            return problem(d, id, r < 0 ? r : -ERANGE, "model budget must be positive bytes");
        id = member(d, p->limits, "call_timeout");
        if (id != GB_SCHEMA_NONE &&
            ((r = gb_config_duration_ns(&d->input, id, &limits->call_timeout_ns)) < 0 ||
             !limits->call_timeout_ns))
            return problem(d, id, r < 0 ? r : -ERANGE, "call timeout must be a positive duration");
        id = member(d, p->limits, "startup_timeout");
        if (id != GB_SCHEMA_NONE &&
            ((r = gb_config_duration_ns(&d->input, id, &limits->startup_timeout_ns)) < 0 ||
             !limits->startup_timeout_ns))
            return problem(d, id, r < 0 ? r : -ERANGE,
                           "startup timeout must be a positive duration");
        id = member(d, p->limits, "cpu_share");
        if (id != GB_SCHEMA_NONE &&
            ((r = numeric(d, id, false, &limits->cpu_share)) < 0 || limits->cpu_share <= 0))
            return problem(d, id, r < 0 ? r : -ERANGE, "CPU share must be positive");
        id = member(d, p->limits, "slice_target");
        if (id != GB_SCHEMA_NONE &&
            (limits->cpu_share <= 0.0 ||
             (r = gb_config_duration_ns(&d->input, id, &limits->slice_target_ns)) ||
             !limits->slice_target_ns))
            return problem(d, id, r ? r : -EINVAL,
                           "slice target requires CPU share and a positive duration");
        id = member(d, p->limits, "shutdown_grace");
        if (id != GB_SCHEMA_NONE &&
            (r = gb_config_duration_ns(&d->input, id, &limits->shutdown_grace_ns)))
            return problem(d, id, r, "invalid shutdown grace duration");
        uint64_t *const native_bytes[] = {&limits->address_bytes, &limits->icu_bytes};
        for (unsigned i = 0; i < 2; ++i) {
            id = member(d, p->limits, names[8 + i]);
            if (id != GB_SCHEMA_NONE &&
                ((r = gb_config_size_bytes(&d->input, id, native_bytes[i])) || !*native_bytes[i] ||
                 *native_bytes[i] == UINT64_MAX))
                return problem(d, id, r ? r : -ERANGE, "invalid native memory ceiling");
        }
        id = member(d, p->limits, "calendar_work");
        if (id != GB_SCHEMA_NONE && (r = provider_limit32(d, id, false, &limits->calendar_work)))
            return r;
    }
    if (limits->memory_pages > 65536)
        return problem(d, member(d, p->limits, "memory_pages"), -ERANGE,
                       "Wasm32 memory limit exceeds 65536 pages");
    if (limits->cpu_share > 0.0 &&
        limits->output_bytes < 4 + GB_PROVIDER_HEADER + GB_COMPUTE_REPORT_RECORD)
        return problem(d, p->source, -EMSGSIZE, "compute reply budget cannot carry a STEP report");
    if (limits->output_bytes < GB_PROVIDER_HEADER + GB_RECORD_HEADER + 8 + 4)
        return problem(d, member(d, p->limits, "output_bytes"), -EMSGSIZE,
                       "output budget cannot carry a provider reply");
    uint32_t imports = member(d, p->source, "imports");
    if (imports != GB_SCHEMA_NONE) {
        struct gb_config_value list = value(d, imports);
        if (list.kind != GB_CONFIG_ARRAY && list.kind != GB_CONFIG_STRING)
            return problem(d, imports, -EINVAL, "expected one or more import names");
        uint32_t count = list.kind == GB_CONFIG_ARRAY ? list.children.count : 1;
        uint32_t first = list.kind == GB_CONFIG_ARRAY ? list.children.first : imports;
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t id = first + i;
            struct gb_bytes name;
            if ((r = string(d, id, false, &name)) < 0)
                return r;
            if (equal(name, "bar.monotonic_ns"))
                limits->capabilities |= GB_WASM_CAP_MONOTONIC;
            else if (equal(name, "bar.calendar"))
                limits->capabilities |= GB_WASM_CAP_CALENDAR;
            else if (equal(name, "bar.entropy"))
                limits->capabilities |= GB_WASM_CAP_ENTROPY;
            else
                return problem(d, id, -ENOTSUP, "unknown optional host import");
        }
    }
    if (limits->capabilities & GB_WASM_CAP_CALENDAR) {
        if (!limits->address_bytes)
            limits->address_bytes = ((uint64_t)limits->memory_pages << 16) + (UINT64_C(256) << 20);
        if (!limits->icu_bytes)
            limits->icu_bytes = UINT64_C(16) << 20;
        if (!limits->calendar_work)
            limits->calendar_work = 64;
        if (limits->input_bytes < 64 || limits->output_bytes < 112 ||
            limits->icu_bytes > limits->address_bytes)
            return problem(d, p->limits, -ERANGE,
                           "calendar exchange or memory limits are inconsistent");
    } else {
        if (limits->icu_bytes || limits->calendar_work)
            return problem(d, p->limits, -EINVAL,
                           "calendar limits require the bar.calendar import");
        if (limits->address_bytes &&
            limits->address_bytes < ((uint64_t)limits->memory_pages << 16) + (UINT64_C(16) << 20))
            return problem(d, p->limits, -ERANGE,
                           "address_space_bytes is below Wasm linear-memory reservation");
    }
    return 0;
}
static int provider_stream(struct gb_declarations *d, uint32_t options, struct gb_decl_grant *grant,
                           uint64_t *service_bytes, uint64_t *minimum)
{
    static const char *const names[] = {"path",
                                        "socket",
                                        "host",
                                        "port",
                                        "connect_timeout",
                                        "attempt_delay",
                                        "connections",
                                        "receive_bytes",
                                        "send_bytes",
                                        "socket_receive_bytes",
                                        "socket_send_bytes",
                                        "allocation_bytes",
                                        "resolution_bytes",
                                        "address_bytes",
                                        "tcp_nodelay"};
    int r = 0;
    if (options != GB_SCHEMA_NONE &&
        (r = fields(d, options, names, sizeof(names) / sizeof(*names))))
        return r;
    uint32_t path = options != GB_SCHEMA_NONE ? member(d, options, "path") : GB_SCHEMA_NONE;
    uint32_t sock = options != GB_SCHEMA_NONE ? member(d, options, "socket") : GB_SCHEMA_NONE;
    uint32_t host = options != GB_SCHEMA_NONE ? member(d, options, "host") : GB_SCHEMA_NONE;
    if ((path != GB_SCHEMA_NONE) + (sock != GB_SCHEMA_NONE) + (host != GB_SCHEMA_NONE) > 1)
        return problem(d, options, -EINVAL, "stream requires at most one of path, socket, or host");
    uint32_t unix_src = path != GB_SCHEMA_NONE ? path : sock;
    struct gb_decl_stream s = {.connect_timeout_ns = 10'000'000'000,
                               .allocation_bytes = 4 << 20,
                               .connections = 4,
                               .receive_bytes = 16 << 10,
                               .send_bytes = 64 << 10,
                               .name_source = unix_src != GB_SCHEMA_NONE ? unix_src
                                              : host != GB_SCHEMA_NONE   ? host
                                                                         : grant->source};
    struct gb_bytes name = {};
    bool is_auto = (unix_src == GB_SCHEMA_NONE && host == GB_SCHEMA_NONE);
    if (!is_auto) {
        if ((r = string(d, s.name_source, false, &name)))
            return r;
        if (equal(name, "auto"))
            is_auto = true;
    }
    bool is_tilde = name.length >= 2 && name.data[0] == '~' && name.data[1] == '/';
    bool host_is_unix = !is_auto && host != GB_SCHEMA_NONE &&
                        ((name.length >= 1 && name.data[0] == '/') || is_tilde);
    if (is_auto) {
        if (unix_src != GB_SCHEMA_NONE) {
            const char *const tcp[] = {"host",          "port",
                                       "attempt_delay", "resolution_bytes",
                                       "address_bytes", "tcp_nodelay"};
            for (unsigned i = 0; i < sizeof(tcp) / sizeof(*tcp); ++i) {
                uint32_t id = member(d, options, tcp[i]);
                if (id != GB_SCHEMA_NONE)
                    return problem(d, id, -EINVAL, "TCP option on a Unix endpoint");
            }
        } else if (options != GB_SCHEMA_NONE) {
            uint32_t id = member(d, options, "port");
            if (id != GB_SCHEMA_NONE) {
                uint64_t port;
                if ((r = gb_config_u64(&d->input, id, &port)) || !port || port > UINT16_MAX)
                    return problem(d, id, -ERANGE, "TCP port must be 1..65535");
                s.port = (uint16_t)port;
            }
        }
        s.kind = GB_DECL_STREAM_AUTO;
        s.attempt_delay_ns = 250'000'000;
        s.resolution_bytes = 256 << 10;
        s.address_bytes = 4096;
        s.no_delay = true;
        r = provider_name(d, (struct gb_bytes){(const uint8_t *)"", 0}, &s.name_offset,
                          &s.name_length);
    } else if (unix_src != GB_SCHEMA_NONE) {
        s.kind = GB_DECL_UNIX;
        const char *const tcp[] = {
            "host", "port", "attempt_delay", "resolution_bytes", "address_bytes", "tcp_nodelay"};
        for (unsigned i = 0; i < sizeof(tcp) / sizeof(*tcp); ++i) {
            uint32_t id = member(d, options, tcp[i]);
            if (id != GB_SCHEMA_NONE)
                return problem(d, id, -EINVAL, "TCP option on a Unix endpoint");
        }
        if (is_tilde) {
            grant->location = GB_PATH_ABSOLUTE;
            r = provider_name(d, name, &s.name_offset, &s.name_length);
        } else
            r = provider_path(d, unix_src, name, &s.name_offset, &s.name_length, &grant->location);
    } else if (host_is_unix) {
        s.kind = GB_DECL_UNIX;
        uint32_t id = member(d, options, "port");
        if (id != GB_SCHEMA_NONE) {
            uint64_t port;
            if ((r = gb_config_u64(&d->input, id, &port)) || !port || port > UINT16_MAX)
                return problem(d, id, -ERANGE, "TCP port must be 1..65535");
        }
        grant->location = GB_PATH_ABSOLUTE;
        r = provider_name(d, name, &s.name_offset, &s.name_length);
    } else {
        s.kind = GB_DECL_TCP;
        uint32_t id = member(d, options, "port");
        uint64_t port;
        if (id == GB_SCHEMA_NONE || (r = gb_config_u64(&d->input, id, &port)) || !port ||
            port > UINT16_MAX)
            return problem(d, id == GB_SCHEMA_NONE ? options : id, -ERANGE,
                           "TCP port must be 1..65535");
        s.port = (uint16_t)port;
        s.attempt_delay_ns = 250'000'000;
        s.resolution_bytes = 256 << 10;
        s.address_bytes = 4096;
        s.no_delay = true;
        r = provider_name(d, name, &s.name_offset, &s.name_length);
    }
    if (r)
        return r;
    const char *const durations[] = {"connect_timeout", "attempt_delay"};
    uint64_t *times[] = {&s.connect_timeout_ns, &s.attempt_delay_ns};
    for (unsigned i = 0; i < 2; ++i) {
        uint32_t id = options != GB_SCHEMA_NONE ? member(d, options, durations[i]) : GB_SCHEMA_NONE;
        if (id != GB_SCHEMA_NONE && ((r = gb_config_duration_ns(&d->input, id, times[i])) ||
                                     !*times[i] || (i == 1 && *times[i] < 10'000'000)))
            return problem(d, id, r ? r : -ERANGE,
                           "invalid stream duration; attempt delay must be at least 10ms");
    }
    uint32_t *limits[] = {&s.connections, &s.receive_bytes, &s.send_bytes, &s.address_bytes};
    const char *const sizes[] = {"connections", "receive_bytes", "send_bytes", "address_bytes"};
    for (unsigned i = 0; i < 4; ++i) {
        uint32_t id = options != GB_SCHEMA_NONE ? member(d, options, sizes[i]) : GB_SCHEMA_NONE;
        if (id != GB_SCHEMA_NONE && (r = provider_limit32(d, id, i != 0, limits[i])))
            return r;
    }
    if ((s.kind == GB_DECL_TCP || s.kind == GB_DECL_STREAM_AUTO) &&
        (s.name_length > UINT32_MAX - 4 ||
         s.address_bytes < GB_LOOKUP_HEADER + GB_IP_ADDRESS_BYTES))
        return problem(d, options != GB_SCHEMA_NONE ? options : grant->source, -EMSGSIZE,
                       "stream name or address reply cannot fit native transport");
    const char *const budgets[] = {"allocation_bytes", "resolution_bytes"};
    uint64_t *capacities[] = {&s.allocation_bytes, &s.resolution_bytes};
    for (unsigned i = 0; i < 2; ++i) {
        uint32_t id = options != GB_SCHEMA_NONE ? member(d, options, budgets[i]) : GB_SCHEMA_NONE;
        if (id != GB_SCHEMA_NONE &&
            ((r = gb_config_size_bytes(&d->input, id, capacities[i])) || !*capacities[i]))
            return problem(d, id, r ? r : -ERANGE, "stream allocation budget must be positive");
    }
    const char *const sockets[] = {"socket_receive_bytes", "socket_send_bytes"};
    uint32_t *buffers[] = {&s.socket_receive_bytes, &s.socket_send_bytes};
    for (unsigned i = 0; i < 2; ++i) {
        uint32_t id = options != GB_SCHEMA_NONE ? member(d, options, sockets[i]) : GB_SCHEMA_NONE;
        if (id == GB_SCHEMA_NONE)
            continue;
        uint64_t n;
        if ((r = gb_config_size_bytes(&d->input, id, &n)) || n > INT_MAX)
            return problem(d, id, r ? r : -ERANGE, "socket buffer must fit a nonnegative int");
        *buffers[i] = (uint32_t)n;
    }
    uint32_t id = options != GB_SCHEMA_NONE ? member(d, options, "tcp_nodelay") : GB_SCHEMA_NONE;
    if (id != GB_SCHEMA_NONE && (r = boolean(d, id, &s.no_delay)))
        return r;
    uint64_t reservation;
    if (ckd_mul(&reservation, s.resolution_bytes, s.connections) ||
        ckd_add(&reservation, reservation, s.allocation_bytes) ||
        ckd_add(service_bytes, *service_bytes, reservation))
        return problem(d, options != GB_SCHEMA_NONE ? options : grant->source, -EOVERFLOW,
                       "stream reservation overflow");
    uint64_t needed = GB_PROVIDER_HEADER + GB_PROVIDER_LIMITS_RECORD + GB_RECORD_HEADER + 32 +
                      (uint64_t)s.receive_bytes;
    if (needed > *minimum)
        *minimum = needed;
    if (d->stream_count == UINT32_MAX)
        return -EOVERFLOW;
    r = grow(d, (void **)&d->streams, &d->stream_capacity, d->stream_count + 1,
             sizeof(*d->streams));
    if (r)
        return r;
    grant->stream.plan = d->stream_count;
    d->streams[d->stream_count++] = s;
    return 0;
}
static int provider_image(struct gb_declarations *d, uint32_t options, struct gb_decl_grant *grant,
                          struct gb_decl_provider_plan *plan, uint64_t *minimum)
{
    static const char *const names[] = {"allocation_bytes", "worker_bytes", "timeout",   "files",
                                        "chunk_bytes",      "theme",        "theme_dirs"};
    int r;
    if (options != GB_SCHEMA_NONE && (r = fields(d, options, names, 7)))
        return r;
    struct gb_decl_image image = {16 << 20, 16 << 20, 2'000'000'000, 256, 64 << 10, 0, 0, 0, 0};
    uint64_t *budgets[] = {&image.allocation_bytes, &image.worker_bytes};
    for (unsigned i = 0; i < 2; ++i) {
        uint32_t id = member(d, options, names[i]);
        if (id != GB_SCHEMA_NONE &&
            ((r = gb_config_size_bytes(&d->input, id, budgets[i])) || !*budgets[i]))
            return problem(d, id, r ? r : -ERANGE, "image allocation budget must be positive");
    }
    uint32_t id = member(d, options, "timeout");
    if (id != GB_SCHEMA_NONE &&
        ((r = gb_config_duration_ns(&d->input, id, &image.timeout_ns)) || !image.timeout_ns))
        return problem(d, id, r ? r : -ERANGE, "image timeout must be positive");
    id = member(d, options, "files");
    if (id != GB_SCHEMA_NONE && (r = provider_limit32(d, id, false, &image.files)))
        return r;
    id = member(d, options, "chunk_bytes");
    if (id != GB_SCHEMA_NONE && (r = provider_limit32(d, id, true, &image.chunk_bytes)))
        return r;
    id = member(d, options, "theme");
    if (id != GB_SCHEMA_NONE) {
        struct gb_bytes theme;
        if ((r = string(d, id, false, &theme)))
            return r;
        if (theme.length > 63)
            return problem(d, id, -ENAMETOOLONG, "icon theme name exceeds 63 bytes");
        if ((r = provider_name(d, theme, &image.theme_offset, &image.theme_length)))
            return r;
    }
    id = member(d, options, "theme_dirs");
    if (id != GB_SCHEMA_NONE) {
        struct gb_config_value dirs = value(d, id);
        if (dirs.kind != GB_CONFIG_ARRAY)
            return problem(d, id, -EINVAL, "theme_dirs must be an array of paths");
        uint32_t joined_len = 0;
        for (uint32_t i = 0; i < dirs.children.count; ++i) {
            uint32_t entry = dirs.children.first + i;
            struct gb_bytes dir;
            if ((r = string(d, entry, false, &dir)))
                return r;
            if (dir.data[0] != '/' || dir.length >= 512 || memchr(dir.data, ':', dir.length))
                return problem(d, entry, -EINVAL,
                               "theme_dirs entry must be a bounded absolute path");
            if (ckd_add(&joined_len, joined_len, dir.length + (i ? 1u : 0u)))
                return -EOVERFLOW;
        }
        if (joined_len) {
            uint32_t end_off;
            if (ckd_add(&end_off, d->path_length, joined_len) || ckd_add(&end_off, end_off, 1u))
                return -EOVERFLOW;
            if ((r = grow(d, (void **)&d->paths, &d->path_capacity, end_off, 1)) < 0)
                return r;
            image.theme_dirs_offset = d->path_length;
            image.theme_dirs_length = joined_len;
            uint32_t cursor = d->path_length;
            for (uint32_t i = 0; i < dirs.children.count; ++i) {
                struct gb_bytes dir = value(d, dirs.children.first + i).text;
                if (i)
                    d->paths[cursor++] = ':';
                memcpy(d->paths + cursor, dir.data, dir.length);
                cursor += dir.length;
            }
            d->paths[cursor] = '\0';
            d->path_length = end_off;
        }
    }
    if (image.chunk_bytes > UINT32_MAX - GB_IMAGE_REQUEST_HEADER)
        return problem(d, id, -ERANGE, "image chunk cannot fit provider framing");
    /* Parent pool/transport, child artifact pool and simultaneous input growth.
     * These component reservations are not a whole-process RSS estimate. */
    uint64_t reservation = (uint64_t)image.chunk_bytes * 2 + 48;
    if (ckd_add(&reservation, reservation, image.allocation_bytes) ||
        ckd_add(&reservation, reservation, image.worker_bytes) ||
        ckd_add(&plan->service_bytes, plan->service_bytes, reservation))
        return problem(d, options, -EOVERFLOW, "image reservation overflow");
    uint64_t needed = GB_PROVIDER_HEADER + GB_PROVIDER_LIMITS_RECORD + GB_RECORD_HEADER + 32 +
                      GB_IMAGE_RESULT_BYTES;
    if (needed > *minimum)
        *minimum = needed;
    if (plan->limits.output_bytes <
        GB_PROVIDER_HEADER + GB_RECORD_HEADER + GB_IMAGE_REQUEST_HEADER + 5)
        return problem(d, options, -EMSGSIZE,
                       "output budget cannot carry an image command and one pixel byte");
    if (d->image_count == UINT32_MAX)
        return -EOVERFLOW;
    r = grow(d, (void **)&d->images, &d->image_capacity, d->image_count + 1, sizeof(*d->images));
    if (r)
        return r;
    grant->image.plan = d->image_count;
    d->images[d->image_count++] = image;
    return 0;
}
static int provider_plan_compile(struct gb_declarations *d, struct gb_decl_provider *p,
                                 uint32_t index, struct gb_bytes module,
                                 const struct gb_decl_restart *prov_restart)
{
    static_assert((unsigned)GB_GRANT_SNAPSHOT == (unsigned)GB_CAP_SNAPSHOT &&
                  (unsigned)GB_GRANT_TIMER == (unsigned)GB_CAP_TIMER);
    struct gb_decl_provider_plan plan = {.restart = *prov_restart,
                                         .first_grant = d->grant_count,
                                         .file_count = 1,
                                         .config_offset = d->configuration_length};
    bool explicit_input;
    int r = provider_limits(d, p, &plan.limits, &explicit_input);
    if (r < 0)
        return r;
    uint32_t module_length;
    if ((r = provider_path(d, p->module, module, &plan.module_offset, &module_length,
                           &p->module_location)) < 0)
        return r;
    uint32_t config_length = GB_CONFIG_HEADER + GB_CONFIG_NODE;
    struct gb_config_selection selected;
    if (p->config != GB_SCHEMA_NONE) {
        if ((r = gb_config_select(&d->input, p->config, &selected)) < 0)
            return r;
        config_length = selected.length;
    }
    uint32_t end;
    if (ckd_add(&end, d->configuration_length, config_length))
        return -EOVERFLOW;
    if ((r = grow(d, (void **)&d->configurations, &d->configuration_capacity, end, 1)) < 0)
        return r;
    if (p->config != GB_SCHEMA_NONE)
        r = gb_config_write_selection(&selected, d->configurations + d->configuration_length,
                                      config_length);
    else {
        const struct gb_config_value empty = {.kind = GB_CONFIG_TABLE, .children = {1, 0}};
        uint32_t written;
        r = gb_config_encode(d->configurations + d->configuration_length, config_length, &empty, 1,
                             0, &written, nullptr);
    }
    if (r < 0)
        return r;
    d->configuration_length = end;
    uint64_t initial =
        GB_PROVIDER_HEADER + GB_PROVIDER_LIMITS_RECORD + GB_RECORD_HEADER + (uint64_t)config_length;
    uint64_t minimum = GB_PROVIDER_HEADER + GB_PROVIDER_LIMITS_RECORD + 56;
    if (p->grants != GB_SCHEMA_NONE) {
        struct gb_config_value grants = value(d, p->grants);
        static const char *const names[] = {"kind", "config"};
        static const char *const kinds[] = {"snapshot", "timer",        "stream", "clock", "bus",
                                            "block",    "image-decode", "frame",  "asset"};
        for (uint32_t i = 0; i < grants.children.count; ++i) {
            uint32_t input = grants.children.first + i;
            struct gb_config_value g = value(d, input);
            if (!g.key.length || memchr(g.key.data, 0, g.key.length))
                return problem(d, input, -EINVAL, "invalid grant name");
            if ((r = fields(d, input, names, 2)) < 0)
                return r;
            uint8_t kind;
            if ((r = choice(d, member(d, input, "kind"), kinds, sizeof(kinds) / sizeof(*kinds),
                            &kind)) < 0)
                return r;
            uint32_t options = member(d, input, "config");
            if ((r = table(d, options)) < 0)
                return r;
            struct gb_decl_grant grant = {.source = input,
                                          .kind = (enum gb_decl_grant_kind)(kind + 1)};
            if (gb_decl_file_grant(grant.kind)) {
                bool block = grant.kind == GB_GRANT_BLOCK;
                bool storage = block || grant.kind == GB_GRANT_ASSET;
                static const char *const snapshot_fields[] = {"path", "max_bytes"};
                static const char *const block_fields[] = {"path", "chunk_bytes", "writable",
                                                           "seed"};
                if (options == GB_SCHEMA_NONE)
                    return problem(d, input, -EINVAL, "file grant requires config.path");
                if ((r = fields(d, options, storage ? block_fields : snapshot_fields,
                                block ? 4 : 2)))
                    return r;
                grant.file.seed_source = GB_SCHEMA_NONE;
                grant.file.path_source = member(d, options, "path");
                struct gb_bytes path;
                if ((r = string(d, grant.file.path_source, false, &path)) < 0 ||
                    (r = provider_path(d, grant.file.path_source, path, &grant.file.path_offset,
                                       &grant.file.path_length, &grant.location)) < 0)
                    return r;
                grant.file.max_bytes = storage ? 64 << 10 : 1 << 20;
                uint32_t id = member(d, options, storage ? "chunk_bytes" : "max_bytes");
                if (id != GB_SCHEMA_NONE &&
                    (r = provider_limit32(d, id, true, &grant.file.max_bytes)) < 0)
                    return r;
                uint64_t reservation = grant.file.max_bytes, body = grant.file.max_bytes;
                if (storage)
                    reservation = gb_block_storage_bytes(grant.file.max_bytes);
                if (block) {
                    id = member(d, options, "writable");
                    if (id != GB_SCHEMA_NONE && (r = boolean(d, id, &grant.writable)))
                        return r;
                    uint32_t seed_id = member(d, options, "seed");
                    if (seed_id != GB_SCHEMA_NONE) {
                        if (!grant.writable)
                            return problem(d, seed_id, -EINVAL,
                                           "block grant seed requires writable = true");
                        if (grant.location == GB_PATH_BUNDLE)
                            return problem(
                                d, grant.file.path_source, -EINVAL,
                                "writable seeded block grant path cannot target bundle:");
                        struct gb_bytes seed_bytes;
                        if ((r = string(d, seed_id, false, &seed_bytes)) < 0 ||
                            (r = provider_path(d, seed_id, seed_bytes, &grant.file.seed_offset,
                                               &grant.file.seed_length,
                                               &grant.file.seed_location)) < 0)
                            return r;
                        grant.file.seed_source = seed_id;
                    }
                    body = gb_block_result_limit(grant.file.max_bytes);
                    uint64_t request = GB_PROVIDER_HEADER + GB_RECORD_HEADER + GB_BLOCK_HEADER +
                                       (uint64_t)(grant.writable ? 1 : 0);
                    if (plan.limits.output_bytes < request + 4)
                        return problem(d, options, -EMSGSIZE,
                                       "output budget cannot carry a block request");
                }
                uint64_t needed =
                    GB_PROVIDER_HEADER + GB_PROVIDER_LIMITS_RECORD + GB_RECORD_HEADER + 32 + body;
                if (needed > minimum)
                    minimum = needed;
                if (ckd_add(&plan.service_bytes, plan.service_bytes, reservation))
                    return problem(d, input, -EOVERFLOW, "service reservation overflow");
                if (plan.file_count == UINT32_MAX)
                    return -EOVERFLOW;
                ++plan.file_count;
            } else if (grant.kind == GB_GRANT_TIMER) {
                static const char *const fields_[] = {"minimum_period"};
                if (options != GB_SCHEMA_NONE && (r = fields(d, options, fields_, 1)) < 0)
                    return r;
                grant.timer.minimum_source = member(d, options, "minimum_period");
                if (grant.timer.minimum_source != GB_SCHEMA_NONE &&
                    (r = gb_config_duration_ns(&d->input, grant.timer.minimum_source,
                                               &grant.timer.minimum_ns)) < 0)
                    return problem(d, grant.timer.minimum_source, r, "invalid timer period");
            } else if (grant.kind == GB_GRANT_STREAM) {
                if ((r = provider_stream(d, options, &grant, &plan.service_bytes, &minimum)))
                    return r;
            } else if (grant.kind == GB_GRANT_IMAGE_DECODE) {
                if ((r = provider_image(d, options, &grant, &plan, &minimum)))
                    return r;
            } else if (grant.kind == GB_GRANT_FRAME) {
                static const char *const names_[] = {"allocation_bytes", "max_bytes"};
                if (options != GB_SCHEMA_NONE && (r = fields(d, options, names_, 2)))
                    return r;
                grant.frame.allocation_bytes = 1 << 20;
                grant.frame.result_bytes = 64 << 10;
                uint32_t id = member(d, options, "allocation_bytes");
                if (id != GB_SCHEMA_NONE &&
                    ((r = gb_config_size_bytes(&d->input, id, &grant.frame.allocation_bytes)) ||
                     !grant.frame.allocation_bytes))
                    return problem(d, id, r ? r : -ERANGE, "invalid frame allocation budget");
                id = member(d, options, "max_bytes");
                if (id != GB_SCHEMA_NONE &&
                    (r = provider_limit32(d, id, true, &grant.frame.result_bytes)))
                    return r;
                if (grant.frame.result_bytes < GB_FRAME_RESULT_HEADER)
                    return problem(d, input, -ERANGE, "frame result budget is too small");
                if (ckd_add(&plan.service_bytes, plan.service_bytes, grant.frame.allocation_bytes))
                    return problem(d, input, -EOVERFLOW, "frame reservation overflow");
                uint64_t needed = GB_PROVIDER_HEADER + GB_PROVIDER_LIMITS_RECORD +
                                  GB_RECORD_HEADER + 32 + (uint64_t)grant.frame.result_bytes;
                if (needed > minimum)
                    minimum = needed;
            } else if (grant.kind == GB_GRANT_BUS) {
                static const char *const names_[] = {
                    "bus",           "service",         "menus",
                    "path",          "connect_timeout", "connections",
                    "receive_bytes", "send_bytes",      "allocation_bytes"};
                if (options != GB_SCHEMA_NONE && (r = fields(d, options, names_, 9)))
                    return r;
                grant.location = GB_PATH_ABSOLUTE;
                uint32_t id = member(d, options, "bus");
                if (id != GB_SCHEMA_NONE) {
                    static const char *const buses[] = {"session", "system"};
                    uint8_t picked;
                    if ((r = choice(d, id, buses, 2, &picked)))
                        return r;
                }
                id = member(d, options, "service");
                if (id != GB_SCHEMA_NONE) {
                    struct gb_bytes service;
                    if ((r = string(d, id, false, &service)))
                        return r;
                }
                id = member(d, options, "menus");
                if (id != GB_SCHEMA_NONE) {
                    bool menus;
                    if ((r = boolean(d, id, &menus)))
                        return r;
                }
                id = member(d, options, "path");
                if (id != GB_SCHEMA_NONE) {
                    struct gb_bytes path;
                    if ((r = string(d, id, false, &path)))
                        return r;
                    grant.location = GB_PATH_CONFIG;
                    if (path.length >= 7 && !memcmp(path.data, "bundle:", 7)) {
                        path.data += 7;
                        path.length -= 7;
                        if (!path.length || path.data[0] == '/')
                            return problem(d, id, -EINVAL,
                                           "bundle path must be nonempty and relative");
                        grant.location = GB_PATH_BUNDLE;
                    } else if (path.data[0] == '/')
                        grant.location = GB_PATH_ABSOLUTE;
                    if (path.length >= 256)
                        return problem(d, id, -ENAMETOOLONG, "bus socket path exceeds 255 bytes");
                }
                uint64_t timeout_ns = 10'000'000'000, allocation_bytes = 512 << 10;
                id = member(d, options, "connect_timeout");
                if (id != GB_SCHEMA_NONE &&
                    ((r = gb_config_duration_ns(&d->input, id, &timeout_ns)) || !timeout_ns))
                    return problem(d, id, r ? r : -ERANGE,
                                   "bus connect_timeout must be a positive duration");
                uint32_t connections = 4, receive_bytes = 16 << 10, send_bytes = 64 << 10;
                id = member(d, options, "connections");
                if (id != GB_SCHEMA_NONE && (r = provider_limit32(d, id, false, &connections)))
                    return r;
                id = member(d, options, "receive_bytes");
                if (id != GB_SCHEMA_NONE && (r = provider_limit32(d, id, true, &receive_bytes)))
                    return r;
                id = member(d, options, "send_bytes");
                if (id != GB_SCHEMA_NONE && (r = provider_limit32(d, id, true, &send_bytes)))
                    return r;
                id = member(d, options, "allocation_bytes");
                if (id != GB_SCHEMA_NONE &&
                    ((r = gb_config_size_bytes(&d->input, id, &allocation_bytes)) ||
                     !allocation_bytes))
                    return problem(d, id, r ? r : -ERANGE, "bus allocation_bytes must be positive");
                uint64_t needed = GB_PROVIDER_HEADER + GB_PROVIDER_LIMITS_RECORD +
                                  GB_RECORD_HEADER + 32 + (uint64_t)receive_bytes;
                if (needed > minimum)
                    minimum = needed;
            } else if (grant.kind == GB_GRANT_CLOCK) {
                static const char *const names_[] = {"allocation_bytes", "timezone", "locale"};
                if (options != GB_SCHEMA_NONE && (r = fields(d, options, names_, 3)))
                    return r;
                grant.clock.allocation_bytes = 64 << 10;
                uint32_t id = member(d, options, "allocation_bytes");
                if (id != GB_SCHEMA_NONE &&
                    ((r = gb_config_size_bytes(&d->input, id, &grant.clock.allocation_bytes)) ||
                     !grant.clock.allocation_bytes))
                    return problem(d, id, r ? r : -ERANGE, "invalid clock allocation budget");
                for (unsigned flag = 0; flag < 2; ++flag) {
                    id = member(d, options, names_[flag + 1]);
                    bool enabled = false;
                    if (id != GB_SCHEMA_NONE && (r = boolean(d, id, &enabled)))
                        return r;
                    if (enabled)
                        grant.clock.formatting |= 1u << flag;
                }
                if (ckd_add(&plan.service_bytes, plan.service_bytes, grant.clock.allocation_bytes))
                    return problem(d, input, -EOVERFLOW, "clock reservation overflow");
                uint64_t body = grant.clock.formatting ? GB_CLOCK_FORMATTED_MAX_BYTES
                                                       : GB_CLOCK_OBSERVATION_BYTES;
                uint64_t needed =
                    GB_PROVIDER_HEADER + GB_PROVIDER_LIMITS_RECORD + GB_RECORD_HEADER + 32 + body;
                if (needed > minimum)
                    minimum = needed;
            }
            /* Other known services retain their typed option subtree. Admission
             * must reject an unavailable implementation before opening resources. */
            if (d->grant_count == UINT32_MAX)
                return -EOVERFLOW;
            if ((r = grow(d, (void **)&d->grants, &d->grant_capacity, d->grant_count + 1,
                          sizeof(*d->grants))) < 0)
                return r;
            d->grants[d->grant_count++] = grant;
            ++plan.grant_count;
            initial += 48 + (uint64_t)g.key.length;
        }
    }
    if (initial > minimum)
        minimum = initial;
    if (minimum > UINT32_MAX || (explicit_input && minimum > plan.limits.input_bytes))
        return problem(
            d,
            member(d, p->limits, "input_bytes") == GB_SCHEMA_NONE
                ? p->source
                : member(d, p->limits, "input_bytes"),
            -EMSGSIZE,
            "input budget cannot carry configuration, grants or a maximum service result");
    if (!explicit_input && minimum > plan.limits.input_bytes)
        plan.limits.input_bytes = (uint32_t)minimum;
    plan.initial_bytes = (uint32_t)initial;
    d->provider_plans[index] = plan;
    return 0;
}
