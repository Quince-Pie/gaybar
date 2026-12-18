#include "configured_internal.h"
#include "net/dial.h"
#include "reactor/syscalls.h"
#include "source/seed.h"
#include "system/clock.h"
#include "worker/channel.h"
#include "worker/supervisor.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdckdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/syscall.h>
#include <unistd.h>

static thread_local unsigned char configured_owner;

const void *gb_configured__owner_cookie(void)
{
    return &configured_owner;
}
bool gb_configured_files_match(const struct gb_configured_module *m,
                               const struct gb_file_stamp *files, uint32_t count)
{
    if (!m || !files || count != m->plan->file_count || m->files_ready != count ||
        (m->spec.compiled_source && !m->status.module.attached))
        return false;
    for (uint32_t i = 0; i < count; ++i)
        if (!gb_file_stamp_equal(&m->files[i], &files[i]))
            return false;
    return true;
}
bool gb_configured_writable_disk(const struct gb_configured_module *m,
                                 const struct gb_file_stamp *file, struct gb_disk_predecessor *out)
{
    if (!m || !m->status.initialized || m->status.closing || m->status.closed)
        return false;
    uint32_t slot = 1; /* The module occupies the first file stamp. */
    for (uint32_t i = 0; i < m->plan->grant_count; ++i) {
        const struct gb_decl_grant *g =
            gb_declarations_provider_grant(m->declarations, m->provider, i);
        if (!gb_decl_file_grant(g->kind))
            continue;
        if (g->kind == GB_GRANT_BLOCK && g->writable &&
            gb_file_stamp_equal(&m->files[slot], file)) {
            *out = (struct gb_disk_predecessor){m->spec.provider_epoch, m->grants[i].capability};
            return true;
        }
        ++slot;
    }
    return false;
}
static int owned_configured(const struct gb_configured_module *m)
{
    return !m ? -EINVAL : m->owner == &configured_owner ? 0 : -EXDEV;
}
static void fail_configured(struct gb_configured_module *m, int error, uint32_t source)
{
    if (!m->status.error) {
        m->status.error = error;
        m->status.error_source = source;
    }
    m->status.closing = true;
}
static void ready(struct file_job *j)
{
    if (j->queued)
        return;
    struct gb_configured_module *m = j->parent;
    j->next = NO_JOB;
    j->queued = true;
    if (m->ready_tail != NO_JOB)
        m->jobs[m->ready_tail].next = j->index;
    else
        m->ready_head = j->index;
    m->ready_tail = j->index;
}
static bool transient(int r)
{
    return r == -ENOMEM || r == -EAGAIN || r == -ENOSPC || r == -EOVERFLOW;
}
static void retry(struct gb_configured_module *m, uint64_t now)
{
    if (m->retry_at)
        return;
    m->retry_delay = m->retry_delay
                         ? (m->retry_delay < 64'000'000 ? m->retry_delay * 2 : m->retry_delay)
                         : 1'000'000;
    m->retry_at = now > UINT64_MAX - m->retry_delay ? UINT64_MAX : now + m->retry_delay;
}
static int file_event(void *context, const struct gb_io_event *event)
{
    struct file_job *j = context;
    struct gb_configured_module *m = j->parent;
    int r = owned_configured(m);
    if (r < 0)
        return r;
    if (event->context != j || event->owner != m->options.first_epoch || event->flags)
        return -EPROTO;
    bool control = event->ticket == j->cancel;
    if (control) {
        if (event->result < 0 && event->result != -ENOENT && event->result != -EALREADY) {
            j->cancel_sent = false;
            uint64_t now;
            int clock_error = gb_sys_monotonic(&now);
            if (clock_error)
                fail_configured(m, clock_error, j->origin);
            else
                retry(m, now);
        }
    } else if (event->ticket == j->io) {
        j->error = event->result < 0 ? event->result : 0;
        if (j->phase == FILE_OPEN) {
            if (event->result >= 0 && !m->status.closing) {
                r = gb_reactor_take_descriptor(m->reactor, event->owner, event->ticket, &j->fd);
                if (r < 0)
                    return r;
            }
            j->phase = FILE_OPENED;
        } else if (j->phase == FILE_STAT)
            j->phase = FILE_VERIFIED;
        else
            return -EPROTO;
    } else
        return -ESTALE;
    r = gb_reactor_retire(m->reactor, event->owner, event->ticket);
    if (r < 0) {
        struct gb_reactor_stats stats;
        if (gb_reactor_get_stats(m->reactor, &stats) < 0)
            return r;
        fail_configured(m, r, j->origin);
    }
    if (control)
        j->cancel = 0;
    else
        j->io = 0;
    ready(j);
    return 0;
}
int gb_configured__file_event(void *context, const struct gb_io_event *event)
{
    return file_event(context, event);
}
static int configured_event(void *context, const struct gb_io_event *event)
{
    struct gb_configured_module *m = context;
    int r = owned_configured(m);
    if (r < 0)
        return r;
    if (event->context != m || event->owner != m->options.first_epoch || event->flags)
        return -EPROTO;
    if (event->ticket == m->deadline_cancel) {
        m->deadline_cancel = 0;
        if (event->result < 0 && event->result != -ENOENT && event->result != -EALREADY) {
            m->deadline_cancel_sent = false;
            uint64_t now;
            int clock_error = gb_sys_monotonic(&now);
            if (clock_error)
                fail_configured(m, clock_error, GB_SCHEMA_NONE);
            else
                retry(m, now);
        }
    } else if (event->ticket == m->deadline) {
        m->deadline = 0;
        if (!m->status.initialized && !m->status.closing)
            fail_configured(m, event->result < 0 ? event->result : -ETIMEDOUT,
                            gb_declarations_provider(m->declarations, m->provider)->source);
    } else
        return -ESTALE;
    return gb_reactor_retire(m->reactor, event->owner, event->ticket);
}
static int duplicate(int fd)
{
    if (fd < 0)
        return -1;
    int copy = fcntl(fd, F_DUPFD_CLOEXEC, 3);
    return copy < 0 ? -errno : copy;
}
static void proof_wake(void *context, void *job);
static void owner_drained(void *owner);

int gb_configured_start(struct gb_configured_module **out, struct gb_reactor *r,
                        struct gb_services *services, const struct gb_declarations *d,
                        uint32_t provider, const struct gb_configured_options *options)
{
    if (!out)
        return -EINVAL;
    *out = nullptr;
    const struct gb_decl_provider_plan *p = gb_declarations_provider_plan(d, provider);
    if (!p || !r || !services || !options || !options->compiler || !options->worker ||
        !options->preparer || !options->file_parallelism || !options->first_epoch ||
        !options->deadline_ns || options->cache_directory < 0 ||
        options->first_epoch > UINT64_MAX - 3 - p->grant_count)
        return -EINVAL;
    if ((options->expected_files && options->expected_file_count != p->file_count) ||
        (!options->expected_files && options->expected_file_count))
        return -EINVAL;
    if (p->service_bytes > options->service_budget)
        return -ENOSPC;
    uint32_t jobs =
        options->file_parallelism < p->file_count ? options->file_parallelism : p->file_count;
    size_t bytes, array;
    if (ckd_mul(&array, (size_t)p->grant_count, sizeof(struct gb_provider_grant)) ||
        ckd_add(&bytes, sizeof(struct gb_configured_module), array) ||
        ckd_mul(&array, (size_t)p->file_count, sizeof(struct gb_file_stamp)) ||
        ckd_add(&bytes, bytes, array))
        return -EOVERFLOW;
    if (bytes > options->allocation_budget)
        return -ENOSPC;
    int capacity =
        gb_file_lanes(d, provider, 1, false, options->immutable_bundle,
                      options->allocation_budget - bytes, sizeof(struct file_job), &jobs);
    if (capacity < 0)
        return capacity;
    bytes += (size_t)jobs * sizeof(struct file_job);
    size_t control_bytes;
    int control = gb_worker_preparer_storage(GB_SOURCE_REPLY, &control_bytes);
    if (control < 0)
        return control;
    struct gb_configured_module *m = calloc(1, bytes);
    if (!m)
        return -ENOMEM;
    *out = m;
    m->sink.accept = configured_event;
    m->owner = &configured_owner;
    m->reactor = r;
    m->services = services;
    m->declarations = d;
    m->plan = p;
    m->options = *options;
    m->provider = provider;
    m->allocation = bytes;
    m->proof_bytes = control_bytes;
    m->jobs_count = jobs;
    m->grants = (void *)(m + 1);
    m->jobs = (void *)(m->grants + p->grant_count);
    m->files = (void *)(m->jobs + jobs);
    gb_source_pool_init(&m->pool, m->jobs, offsetof(struct file_job, lane), sizeof(struct file_job),
                        jobs, proof_wake, m);
    if (options->expected_files) {
        memcpy(m->files, options->expected_files, (size_t)p->file_count * sizeof(*m->files));
        m->file_check = true;
        m->options.expected_files = nullptr;
        m->options.expected_file_count = 0;
    }
    m->free_head = m->ready_head = m->ready_tail = NO_JOB;
    m->config_fd = m->bundle_fd = m->cache_fd = m->module_fd = -1;
    m->status.provider_epoch = options->first_epoch + 1;
    m->status.error_source = GB_SCHEMA_NONE;
    m->spec =
        (struct gb_module_spec){.defer_effects = options->defer_effects,
                                .compiler = options->compiler,
                                .worker = options->worker,
                                .preparer = options->preparer,
                                .provider_epoch = options->first_epoch + 1,
                                .compiler_epoch = options->first_epoch + 2,
                                .preparer_epoch = options->first_epoch + 3,
                                .startup_deadline_ns = options->deadline_ns,
                                .grants = m->grants,
                                .grant_count = p->grant_count,
                                .owner_group = &m->lease,
                                .publication_ops = options->publication_ops,
                                .publication_owner = options->publication_owner,
                                .pacing = options->pacing,
                                .pacing_bytes = options->pacing_bytes,
                                .worker_group = options->worker_group,
                                .preparer_group = options->preparer_group,
                                .wake = owner_drained,
                                .wake_owner = m,
                                .restore_state = options->restore_state,
                                .has_restore = options->has_restore,
                                .config = gb_declarations_provider_configuration(d, provider),
                                .limits = {.wasm = {.stack_bytes = p->limits.stack_bytes,
                                                    .max_memory_pages = p->limits.memory_pages,
                                                    .max_input_bytes = p->limits.input_bytes,
                                                    .max_output_bytes = p->limits.output_bytes,
                                                    .capabilities = p->limits.capabilities,
                                                    .address_bytes = p->limits.address_bytes,
                                                    .icu_bytes = p->limits.icu_bytes,
                                                    .calendar_work = p->limits.calendar_work},
                                           .call_timeout_ns = p->limits.call_timeout_ns,
                                           .model_bytes = (size_t)p->limits.model_bytes,
                                           .pending_events = p->limits.pending_events,
                                           .cpu_share = p->limits.cpu_share,
                                           .slice_target_ns = p->limits.slice_target_ns}};
    int error = gb_services_owner_hold(services, m->spec.provider_epoch, &m->lease);
    if (!error && options->config_directory >= 0) {
        int fd = duplicate(options->config_directory);
        if (fd < 0)
            error = fd;
        else
            m->config_fd = fd;
    }
    if (!error && options->bundle_directory >= 0) {
        int fd = duplicate(options->bundle_directory);
        if (fd < 0)
            error = fd;
        else
            m->bundle_fd = fd;
    }
    if (!error) {
        int fd = duplicate(options->cache_directory);
        if (fd < 0)
            error = fd;
        else
            m->cache_fd = fd;
    }
    if (!error)
        error = gb_reactor_at(r, options->first_epoch, options->deadline_ns, m, &m->deadline);
    if (error < 0)
        fail_configured(m, error, gb_declarations_provider(d, provider)->source);
    return error;
}
static int location(struct gb_configured_module *m, enum gb_path_location place, gb_source *source)
{
    *source = place == GB_PATH_ABSOLUTE ? 0 : m->directories[place == GB_PATH_BUNDLE];
    return place != GB_PATH_ABSOLUTE && !*source ? -EBADF : 0;
}
static int issue_file(struct gb_configured_module *m, uint32_t grant)
{
    struct file_job *j = &m->jobs[m->free_head];
    m->free_head = j->next;
    j->grant = grant;
    j->next = NO_JOB;
    j->fd = -1;
    j->error = 0;
    j->cancel_sent = false;
    j->locked_elsewhere = false;
    j->seeded = false;
    struct gb_file_requirement request = gb_file_requirement(m->declarations, m->provider, grant);
    j->origin = request.origin;
    j->how = request.how;
    j->file_index = m->files_issued++;
    j->phase = FILE_OPEN;
    ++m->busy_files;
    gb_source base;
    int r = location(m, request.location, &base);
    if (!r)
        r = gb_reactor_openat2(m->reactor, m->options.first_epoch, base, request.path, &j->how,
                               true, j, &j->io);
    if (r < 0) {
        j->error = r;
        ready(j);
    }
    return r;
}
static bool is_socket_path(const char *path)
{
    struct stat st;
    return path && path[0] == '/' && stat(path, &st) == 0 && S_ISSOCK(st.st_mode);
}

static bool probe_socket_prefix(const char *prefix, const char *suffix, char buf[512],
                                uint32_t *out_len, bool *out_unix)
{
    if (!prefix || prefix[0] != '/')
        return false;
    size_t plen = strlen(prefix);
    while (plen > 1 && prefix[plen - 1] == '/')
        --plen;
    int n = plen == 1 ? snprintf(buf, 512, "/%s", suffix)
                      : snprintf(buf, 512, "%.*s/%s", (int)plen, prefix, suffix);
    if (n <= 0 || (size_t)n >= 512 || !is_socket_path(buf))
        return false;
    *out_len = (uint32_t)n;
    *out_unix = true;
    return true;
}

int gb_stream_expand_tilde(const char *name, char buf[512], const char **out_path)
{
    if (!name || !out_path)
        return -EINVAL;
    if (name[0] == '~' && name[1] == '/') {
        const char *home = getenv("HOME");
        if (!home || home[0] != '/')
            return -ENOENT;
        size_t hlen = strlen(home);
        while (hlen > 1 && home[hlen - 1] == '/')
            --hlen;
        int n = hlen == 1 ? snprintf(buf, 512, "/%s", name + 2)
                          : snprintf(buf, 512, "%.*s/%s", (int)hlen, home, name + 2);
        if (n <= 0 || (size_t)n >= 512)
            return -ENAMETOOLONG;
        *out_path = buf;
        return 0;
    }
    *out_path = name;
    return 0;
}

void gb_stream_resolve_auto(const struct gb_decl_stream *p, char buf[512], uint32_t *out_len,
                            uint16_t *out_port, bool *out_unix)
{
    uint16_t port = p && p->port ? p->port : 6600;
    const char *port_env = getenv("MPD_PORT");
    if (port_env && *port_env) {
        char *end = nullptr;
        errno = 0;
        unsigned long val = strtoul(port_env, &end, 10);
        if (!errno && end != port_env && !*end && val >= 1 && val <= UINT16_MAX)
            port = (uint16_t)val;
    }
    *out_port = port;

    const char *host_env = getenv("MPD_HOST");
    if (host_env && *host_env) {
        const char *at = strchr(host_env, '@');
        if (at && host_env[0] != '@')
            host_env = at + 1;
        if (host_env[0] == '/') {
            int n = snprintf(buf, 512, "%s", host_env);
            if (n > 0 && (size_t)n < 512) {
                *out_len = (uint32_t)n;
                *out_unix = true;
                return;
            }
        } else if (host_env[0] == '~' && host_env[1] == '/') {
            const char *resolved = nullptr;
            if (gb_stream_expand_tilde(host_env, buf, &resolved) == 0 && resolved == buf) {
                *out_len = (uint32_t)strlen(buf);
                *out_unix = true;
                return;
            }
        } else if (*host_env) {
            int n = snprintf(buf, 512, "%s", host_env);
            if (n > 0 && (size_t)n < 512) {
                *out_len = (uint32_t)n;
                *out_unix = false;
                return;
            }
        }
    }

    const char *home = getenv("HOME");
    if (probe_socket_prefix(getenv("XDG_RUNTIME_DIR"), "mpd/socket", buf, out_len, out_unix) ||
        probe_socket_prefix(getenv("XDG_CONFIG_HOME"), "mpd/socket", buf, out_len, out_unix) ||
        probe_socket_prefix(home, ".config/mpd/socket", buf, out_len, out_unix) ||
        probe_socket_prefix(home, ".mpd/socket", buf, out_len, out_unix))
        return;

    static const char *const sys_socks[] = {"/run/mpd/socket", "/var/run/mpd/socket"};
    for (size_t i = 0; i < sizeof(sys_socks) / sizeof(sys_socks[0]); ++i) {
        if (is_socket_path(sys_socks[i])) {
            int n = snprintf(buf, 512, "%s", sys_socks[i]);
            *out_len = (uint32_t)n;
            *out_unix = true;
            return;
        }
    }
    memcpy(buf, "localhost", sizeof("localhost"));
    *out_len = sizeof("localhost") - 1;
    *out_unix = false;
}

bool gb_stream_is_auto(const struct gb_decl_stream *p, const char *name)
{
    return p && (p->kind == GB_DECL_STREAM_AUTO || !name || !*name || !p->name_length ||
                 !strcmp(name, "auto"));
}

int gb_configured_grant_stream_target(const struct gb_decl_grant *grant,
                                      const struct gb_decl_stream *p, const char *name,
                                      struct gb_reactor *reactor, uint64_t dir_epoch,
                                      gb_source config_src, gb_source bundle_src,
                                      const char *resolver, struct gb_epoch_allocator *epochs,
                                      struct gb_services *services, uint64_t owner_epoch,
                                      uint64_t grant_source, gb_capability *capability)
{
    if (!grant || !p || p->allocation_bytes > SIZE_MAX || (!gb_stream_is_auto(p, name) && !name))
        return -EINVAL;
    struct gb_endpoint_options options = {.connect_timeout_ns = p->connect_timeout_ns,
                                          .allocation_bytes = (size_t)p->allocation_bytes,
                                          .connections = p->connections,
                                          .receive_bytes = p->receive_bytes,
                                          .send_bytes = p->send_bytes,
                                          .socket_receive_bytes = p->socket_receive_bytes,
                                          .socket_send_bytes = p->socket_send_bytes,
                                          .no_delay = p->no_delay};
    struct gb_dial_target target = {};
    struct gb_endpoint_resolution resolution = {.executable = resolver,
                                                .epochs = epochs,
                                                .attempt_delay_ns = p->attempt_delay_ns,
                                                .limits = {.artifact_bytes = p->resolution_bytes,
                                                           .max_input_bytes = p->name_length + 4,
                                                           .max_output_bytes = p->address_bytes}};
    char auto_buf[512];
    bool use_tcp = p->kind == GB_DECL_TCP;
    if (gb_stream_is_auto(p, name)) {
        uint32_t auto_len = 0;
        uint16_t auto_port = 6600;
        bool auto_unix = false;
        gb_stream_resolve_auto(p, auto_buf, &auto_len, &auto_port, &auto_unix);
        if (auto_unix) {
            use_tcp = false;
            options.no_delay = false;
            target = (struct gb_dial_target){
                .kind = GB_DIAL_PATH, .path = {.name = auto_buf, .directory = -1, .resolve = 0}};
        } else {
            use_tcp = true;
            options.no_delay = p->kind == GB_DECL_UNIX ? true : p->no_delay;
            if (!resolution.attempt_delay_ns)
                resolution.attempt_delay_ns = 250'000'000;
            if (!resolution.limits.artifact_bytes)
                resolution.limits.artifact_bytes = 256u << 10;
            if (resolution.limits.max_output_bytes < 48u)
                resolution.limits.max_output_bytes = 4096u;
            resolution.limits.max_input_bytes = auto_len + 4;
            target = (struct gb_dial_target){
                .kind = GB_DIAL_HOST, .host = {{(const uint8_t *)auto_buf, auto_len}, auto_port}};
        }
    } else if (p->kind == GB_DECL_TCP) {
        target = (struct gb_dial_target){
            .kind = GB_DIAL_HOST, .host = {{(const uint8_t *)name, p->name_length}, p->port}};
    } else {
        options.no_delay = false;
        const char *unix_name = name;
        int directory = -1;
        uint64_t resolve = 0;
        int r = gb_stream_expand_tilde(name, auto_buf, &unix_name);
        if (r < 0)
            return r;
        if (unix_name == name) {
            gb_source base = grant->location == GB_PATH_ABSOLUTE ? 0
                             : grant->location == GB_PATH_BUNDLE ? bundle_src
                                                                 : config_src;
            if (grant->location != GB_PATH_ABSOLUTE && !base)
                return -EBADF;
            if (base && (r = gb_reactor_source_borrow(reactor, dir_epoch, base, &directory)) < 0)
                return r;
            resolve =
                grant->location == GB_PATH_BUNDLE ? RESOLVE_BENEATH | RESOLVE_NO_MAGICLINKS : 0;
        }
        target = (struct gb_dial_target){
            .kind = GB_DIAL_PATH,
            .path = {.name = unix_name, .directory = directory, .resolve = resolve}};
    }
    return gb_services_grant_target(services, owner_epoch, &target, grant_source, &options,
                                    use_tcp ? &resolution : nullptr, capability);
}

static int grant_stream(struct gb_configured_module *m, uint32_t ordinal)
{
    const struct gb_decl_grant *grant =
        gb_declarations_provider_grant(m->declarations, m->provider, ordinal);
    const struct gb_decl_stream *p = gb_declarations_stream(m->declarations, m->provider, ordinal);
    const char *name = gb_declarations_stream_name(m->declarations, m->provider, ordinal);
    return gb_configured_grant_stream_target(
        grant, p, name, m->reactor, m->options.first_epoch, m->directories[0], m->directories[1],
        m->options.resolver, m->options.epochs, m->services, m->spec.provider_epoch,
        m->options.first_epoch + 4 + ordinal, &m->grants[ordinal].capability);
}

static bool bytes_equal(struct gb_bytes b, const char *literal)
{
    size_t n = strlen(literal);
    return b.length == n && !memcmp(b.data, literal, n);
}

static int hex_nibble(unsigned char c)
{
    return c >= '0' && c <= '9'   ? c - '0'
           : c >= 'a' && c <= 'f' ? 10 + (c - 'a')
           : c >= 'A' && c <= 'F' ? 10 + (c - 'A')
                                  : -1;
}

static int resolve_session_bus_path(char out[256], bool fallback_default)
{
    const char *address = getenv("DBUS_SESSION_BUS_ADDRESS");
    if (address && *address) {
        const char *cursor = address;
        while (*cursor) {
            const char *semi = strchr(cursor, ';');
            size_t entry_len = semi ? (size_t)(semi - cursor) : strlen(cursor);
            if (entry_len > 5 && !memcmp(cursor, "unix:", 5)) {
                const char *params = cursor + 5, *params_end = cursor + entry_len;
                const char *path_val = nullptr;
                size_t path_len = 0;
                bool unsupported = false;
                while (params < params_end) {
                    const char *comma = memchr(params, ',', (size_t)(params_end - params));
                    size_t kv_len =
                        comma ? (size_t)(comma - params) : (size_t)(params_end - params);
                    if (kv_len > 5 && !memcmp(params, "path=", 5)) {
                        path_val = params + 5;
                        path_len = kv_len - 5;
                    } else if ((kv_len >= 9 && !memcmp(params, "abstract=", 9)) ||
                               (kv_len >= 7 && !memcmp(params, "tmpdir=", 7)) ||
                               (kv_len >= 4 && !memcmp(params, "dir=", 4))) {
                        unsupported = true;
                    }
                    if (!comma)
                        break;
                    params = comma + 1;
                }
                if (path_val && path_len && !unsupported) {
                    size_t pos = 0;
                    bool ok = true;
                    for (size_t i = 0; i < path_len; ++i) {
                        unsigned char ch = (unsigned char)path_val[i];
                        if (ch == '%') {
                            if (i + 2 >= path_len) {
                                ok = false;
                                break;
                            }
                            int hi = hex_nibble((unsigned char)path_val[i + 1]);
                            int lo = hex_nibble((unsigned char)path_val[i + 2]);
                            if (hi < 0 || lo < 0 || (hi == 0 && lo == 0)) {
                                ok = false;
                                break;
                            }
                            ch = (unsigned char)((hi << 4) | lo);
                            i += 2;
                        }
                        if (!ch || pos + 1 >= 256) {
                            ok = false;
                            break;
                        }
                        out[pos++] = (char)ch;
                    }
                    if (ok && pos && out[0] == '/') {
                        out[pos] = 0;
                        return 0;
                    }
                }
            }
            if (!semi)
                break;
            cursor = semi + 1;
        }
    }
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    if (runtime && runtime[0] == '/') {
        size_t n = strlen(runtime);
        while (n > 1 && runtime[n - 1] == '/')
            --n;
        if (n + 5 <= 256) {
            memcpy(out, runtime, n);
            memcpy(out + n, "/bus", 5);
            return 0;
        }
        return -ENAMETOOLONG;
    }
    if (fallback_default) {
        memcpy(out, "/run/user/1000/bus", sizeof("/run/user/1000/bus"));
        return 0;
    }
    return -ENOENT;
}

static constexpr uint64_t bus_input_overhead =
    GB_PROVIDER_HEADER + GB_PROVIDER_LIMITS_RECORD + GB_RECORD_HEADER + 32;

static uint32_t default_bus_receive_bytes(uint64_t max_input_bytes)
{
    uint64_t avail =
        max_input_bytes > bus_input_overhead ? max_input_bytes - bus_input_overhead : 0;
    uint64_t recv = max_input_bytes / 2;
    if (recv < (16u << 10))
        recv = 16u << 10;
    if (recv > (256u << 10))
        recv = 256u << 10;
    if (avail && recv > avail)
        recv = avail;
    return (uint32_t)recv;
}

int gb_configured_parse_bus_grant(const struct gb_declarations *declarations,
                                  const struct gb_decl_grant *g, uint64_t max_input_bytes,
                                  bool fallback_session_path, struct gb_bus_grant_plan *plan,
                                  uint32_t *error_source)
{
    if (!declarations || !g || !plan)
        return -EINVAL;
    uint32_t local_source = g->source;
    uint32_t *src = error_source ? error_source : &local_source;
    *src = g->source;
    *plan = (struct gb_bus_grant_plan){
        .endpoint = {.connect_timeout_ns = 10'000'000'000,
                     .allocation_bytes = 2u << 20,
                     .connections = 4,
                     .receive_bytes = default_bus_receive_bytes(max_input_bytes),
                     .send_bytes = 64u << 10},
        .location = GB_PATH_ABSOLUTE,
        .path_source = g->source};
    const struct gb_config *input = gb_declarations_input(declarations);
    uint32_t options = GB_CONFIG_NONE;
    int r = gb_config_find(input, g->source, GB_BYTES_LITERAL("config"), &options);
    if (r < 0 && r != -ENOENT)
        return r;
    if (options != GB_CONFIG_NONE) {
        struct gb_config_value table;
        if ((r = gb_config_get(input, options, &table)) < 0)
            return r;
        if (table.kind != GB_CONFIG_TABLE) {
            *src = options;
            return -EINVAL;
        }
        for (uint32_t i = 0; i < table.children.count; ++i) {
            uint32_t id = table.children.first + i;
            struct gb_config_value v;
            if ((r = gb_config_get(input, id, &v)) < 0)
                return r;
            *src = id;
            if (bytes_equal(v.key, "bus")) {
                if (v.kind != GB_CONFIG_STRING)
                    return -EINVAL;
                if (bytes_equal(v.text, "session"))
                    plan->system_bus = false;
                else if (bytes_equal(v.text, "system"))
                    plan->system_bus = true;
                else
                    return -EOPNOTSUPP;
            } else if (bytes_equal(v.key, "service")) {
                if (v.kind != GB_CONFIG_STRING || !v.text.length ||
                    memchr(v.text.data, 0, v.text.length))
                    return -EINVAL;
            } else if (bytes_equal(v.key, "menus")) {
                if (v.kind != GB_CONFIG_BOOL)
                    return -EINVAL;
            } else if (bytes_equal(v.key, "path")) {
                if (v.kind != GB_CONFIG_STRING || !v.text.length ||
                    memchr(v.text.data, 0, v.text.length))
                    return -EINVAL;
                struct gb_bytes p = v.text;
                plan->location = GB_PATH_CONFIG;
                if (p.length >= 7 && !memcmp(p.data, "bundle:", 7)) {
                    p.data += 7;
                    p.length -= 7;
                    if (!p.length || p.data[0] == '/')
                        return -EINVAL;
                    plan->location = GB_PATH_BUNDLE;
                } else if (p.data[0] == '/')
                    plan->location = GB_PATH_ABSOLUTE;
                if (p.length >= sizeof(plan->path))
                    return -ENAMETOOLONG;
                memcpy(plan->path, p.data, p.length);
                plan->path[p.length] = 0;
                plan->explicit_path = true;
                plan->path_source = id;
            } else if (bytes_equal(v.key, "connect_timeout")) {
                if ((r = gb_config_duration_ns(input, id, &plan->endpoint.connect_timeout_ns)) ||
                    !plan->endpoint.connect_timeout_ns)
                    return r ? r : -ERANGE;
            } else if (bytes_equal(v.key, "connections")) {
                uint64_t n;
                if ((r = gb_config_u64(input, id, &n)) || !n || n > UINT32_MAX)
                    return r ? r : -ERANGE;
                plan->endpoint.connections = (uint32_t)n;
            } else if (bytes_equal(v.key, "receive_bytes") || bytes_equal(v.key, "send_bytes")) {
                uint64_t n;
                if ((r = gb_config_size_bytes(input, id, &n)) || !n || n > UINT32_MAX)
                    return r ? r : -ERANGE;
                if (bytes_equal(v.key, "receive_bytes"))
                    plan->endpoint.receive_bytes = (uint32_t)n;
                else
                    plan->endpoint.send_bytes = (uint32_t)n;
            } else if (bytes_equal(v.key, "allocation_bytes")) {
                uint64_t n;
                if ((r = gb_config_size_bytes(input, id, &n)) || !n || n > SIZE_MAX)
                    return r ? r : -ERANGE;
                plan->endpoint.allocation_bytes = (size_t)n;
            } else
                return -EOPNOTSUPP;
        }
    }
    *src = plan->path_source;
    if (!plan->explicit_path) {
        if (plan->system_bus)
            memcpy(plan->path, "/run/dbus/system_bus_socket",
                   sizeof("/run/dbus/system_bus_socket"));
        else if ((r = resolve_session_bus_path(plan->path, fallback_session_path)) < 0)
            return r;
    }
    return 0;
}

int gb_configured_grant_bus_plan(const struct gb_bus_grant_plan *plan, struct gb_reactor *reactor,
                                 uint64_t dir_epoch, gb_source config_src, gb_source bundle_src,
                                 struct gb_services *services, uint64_t owner_epoch,
                                 uint64_t grant_source, gb_capability *capability)
{
    if (!plan)
        return -EINVAL;
    int directory = -1;
    gb_source base = plan->location == GB_PATH_ABSOLUTE ? 0
                     : plan->location == GB_PATH_BUNDLE ? bundle_src
                                                        : config_src;
    if (plan->location != GB_PATH_ABSOLUTE && !base)
        return -EBADF;
    int r = 0;
    if (base && (r = gb_reactor_source_borrow(reactor, dir_epoch, base, &directory)) < 0)
        return r;
    struct gb_dial_target target = {
        .kind = GB_DIAL_PATH,
        .path = {.name = plan->path,
                 .directory = directory,
                 .resolve = plan->location == GB_PATH_BUNDLE
                                ? RESOLVE_BENEATH | RESOLVE_NO_MAGICLINKS
                                : 0}};
    return gb_services_grant_target(services, owner_epoch, &target, grant_source, &plan->endpoint,
                                    nullptr, capability);
}

static int parse_bus_grant(const struct gb_configured_module *m, const struct gb_decl_grant *g,
                           struct gb_bus_grant_plan *plan, uint32_t *error_source)
{
    *error_source = g->source;
    if (!m->options.epochs)
        return -EOPNOTSUPP;
    return gb_configured_parse_bus_grant(m->declarations, g, m->spec.limits.wasm.max_input_bytes,
                                         false, plan, error_source);
}

static int grant_bus(struct gb_configured_module *m, uint32_t ordinal)
{
    const struct gb_decl_grant *grant =
        gb_declarations_provider_grant(m->declarations, m->provider, ordinal);
    struct gb_bus_grant_plan plan;
    uint32_t source;
    int r = parse_bus_grant(m, grant, &plan, &source);
    if (r < 0)
        return r;
    return gb_configured_grant_bus_plan(
        &plan, m->reactor, m->options.first_epoch, m->directories[0], m->directories[1],
        m->services, m->spec.provider_epoch, m->options.first_epoch + 4 + ordinal,
        &m->grants[ordinal].capability);
}
static uint64_t file_source_id(const struct gb_file_stamp *stamp, uint32_t grant, uint64_t fallback)
{
    if (!gb_file_comparable(stamp))
        return fallback;
    uint64_t first, second;
    if (stamp->identity == GB_FILE_CONTENT) {
        memcpy(&first, stamp->content.bytes, sizeof(first));
        memcpy(&second, stamp->content.bytes + sizeof(first), sizeof(second));
    } else {
        first = stamp->device;
        second = stamp->inode;
    }
    uint64_t h = first ^ (second * UINT64_C(0x9e3779b97f4a7c15)) ^
                 ((uint64_t)(grant + 1) * UINT64_C(0xbf58476d1ce4e5b9));
    h = (h ^ (h >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    h = (h ^ (h >> 27)) * UINT64_C(0x94d049bb133111eb);
    h ^= h >> 31;
    return h ? h : fallback;
}
static void proof_wake(void *context, void *job)
{
    struct gb_configured_module *m = context;
    struct file_job *j = job;
    if (j && j->phase == FILE_PROVING)
        ready(j);
    if (m->options.wake)
        m->options.wake(m->options.wake_owner, m->options.first_epoch);
}

struct seed_job {
    struct gb_worker *worker;
    uint64_t sequence;
    size_t budget;
    int source_anchor;
    int result;
    uint32_t length;
    bool replied, stopping;
};
static int seed_progress(struct file_job *j, bool cancel);
static int cleanup_file(struct file_job *j)
{
    struct gb_configured_module *m = j->parent;
    if (j->seed) {
        int r = seed_progress(j, true);
        if (j->seed || r < 0)
            return r;
    }
    if (j->io || j->cancel || (j->turn.lane && j->turn.lane->proof.worker))
        return 0;
    int r = 0;
    if (j->source) {
        r = gb_reactor_source_release(m->reactor, m->options.first_epoch, j->source);
        j->source = 0;
    }
    if (j->fd >= 0) {
        if (close(j->fd) < 0 && !r)
            r = -errno;
        j->fd = -1;
    }
    j->phase = FILE_FREE;
    --m->busy_files;
    j->next = m->free_head;
    m->free_head = j->index;
    return r;
}
static void predecessor_drained(void *owner)
{
    struct gb_configured_module *m = owner;
    if (!m->waiting_disks)
        abort();
    --m->waiting_disks;
    if (!m->waiting_disks && !m->options.defer_effects && !m->status.closing) {
        m->status.runnable = true;
        if (m->options.wake)
            m->options.wake(m->options.wake_owner, m->options.first_epoch);
    }
}
static int seed_anchor(struct gb_configured_module *m, enum gb_path_location loc, int *fd)
{
    if (loc == GB_PATH_ABSOLUTE) {
        *fd = AT_FDCWD;
        return 0;
    }
    gb_source base;
    int r = location(m, loc, &base);
    return r ? r : gb_reactor_source_borrow(m->reactor, m->options.first_epoch, base, fd);
}

static void seed_wake(void *context)
{
    struct file_job *j = context;
    ready(j);
    j->parent->status.runnable = true;
    if (j->parent->options.wake)
        j->parent->options.wake(j->parent->options.wake_owner, j->parent->options.first_epoch);
}

/* Only missing writable grants start this helper. Blocking traversal, new
 * directory creation, sparsification and durable publication run there. */
static void file_credit(struct gb_configured_module *m)
{
    size_t available = m->options.allocation_budget - m->allocation - m->seed_bytes;
    gb_source_pool_limit(&m->pool, available, m->proof_bytes, m->waiting_seeds != 0);
}
static int seed_start(struct file_job *j, const struct gb_decl_grant *g)
{
    if (!g)
        return -EINVAL;
    struct gb_configured_module *m = j->parent;
    const char *from = gb_declarations_file_seed_path(m->declarations, m->provider, j->grant);
    const char *to = gb_declarations_file_path(m->declarations, m->provider, j->grant);
    j->origin = g->file.seed_source != GB_SCHEMA_NONE ? g->file.seed_source : g->source;
    if (!from || !*from)
        return -EINVAL;
    int source, target;
    int r = seed_anchor(m, g->file.seed_location, &source);
    if (r)
        return r;
    j->origin = g->file.path_source;
    if (!to || !*to)
        return -EINVAL;
    if (g->location == GB_PATH_BUNDLE)
        return -EROFS;
    r = seed_anchor(m, g->location, &target);
    if (r)
        return r;
    size_t n, budget;
    if (ckd_add(&n, strlen(from), strlen(to)) || ckd_add(&n, n, GB_SEED_HEADER + 2) ||
        n > UINT32_MAX)
        return -EOVERFLOW;
    r = gb_worker_preparer_storage(GB_SEED_REPLY, &budget);
    if (r)
        return r;
    /* The supervisor retains its bootstrap and optional larger invocation in
     * the same transmit buffer. Its diagnostic allocation is already counted. */
    if (n > GB_WORKER_LIMIT_BYTES && ckd_add(&budget, budget, n - GB_WORKER_LIMIT_BYTES))
        return -EOVERFLOW;
    if (ckd_add(&budget, budget, sizeof(struct seed_job)))
        return -EOVERFLOW;
    size_t available = m->options.allocation_budget - m->allocation;
    if (budget > available)
        return -ENOSPC;
    available -= m->seed_bytes;
    if (budget > available || m->pool.reserved > (available - budget) / m->proof_bytes)
        return 1;
    struct seed_job *task = calloc(1, sizeof(*task));
    if (!task)
        return -ENOMEM;
    j->seed = task;
    task->budget = budget;
    task->source_anchor = source == AT_FDCWD ? m->cache_fd : source;
    task->length = (uint32_t)n;
    m->seed_bytes += budget;
    struct gb_preparer_limits limits = {.artifact_bytes = SIZE_MAX,
                                        .max_input_bytes = (uint32_t)n,
                                        .max_output_bytes = GB_SEED_REPLY};
    r = gb_worker_start_file_preparer(&task->worker, m->reactor, m->options.first_epoch,
                                      m->options.preparer, target == AT_FDCWD ? -1 : target,
                                      &limits, m->options.deadline_ns);
    if (task->worker) {
        int observed = gb_worker_observe(task->worker, seed_wake, j);
        if (!r)
            r = observed;
    }
    return r;
}

static int seed_submit(struct file_job *j)
{
    struct gb_configured_module *m = j->parent;
    struct seed_job *task = j->seed;
    uint8_t *data;
    uint64_t sequence;
    int r = gb_worker_prepare_invoke(task->worker, task->length, m->options.deadline_ns, &data,
                                     &sequence);
    if (r)
        return r;
    const char *from = gb_declarations_file_seed_path(m->declarations, m->provider, j->grant);
    const char *to = gb_declarations_file_path(m->declarations, m->provider, j->grant);
    uint32_t first = (uint32_t)strlen(from) + 1;
    uint32_t second = task->length - GB_SEED_HEADER - first;
    gb_put_u32(data, GB_SEED_REQUEST_MAGIC);
    gb_put_u32(data + 4, first);
    gb_put_u32(data + 8, second);
    memcpy(data + GB_SEED_HEADER, from, first);
    memcpy(data + GB_SEED_HEADER + first, to, second);
    r = gb_worker_commit_resource(task->worker, task->source_anchor);
    if (!r)
        task->sequence = sequence;
    return r;
}

static int seed_progress(struct file_job *j, bool cancel)
{
    struct seed_job *task = j->seed;
    if (task->worker) {
        if (cancel && !task->stopping) {
            task->stopping = true;
            int r = gb_worker_abort(task->worker, -ECANCELED);
            if (r)
                return r;
        }
        int r = gb_worker_progress(task->worker);
        if (r)
            return r;
        struct gb_worker_notice n;
        while ((r = gb_worker_next(task->worker, &n)) > 0) {
            if (n.kind == GB_WORKER_NOTICE_CLOSED) {
                if (!task->replied && !cancel && !task->result)
                    task->result = n.status ? n.status : -EPIPE;
                r = gb_worker_destroy(&task->worker);
                if (r)
                    return r;
                break;
            }
            if (cancel)
                continue;
            if (n.status) {
                if (!task->result)
                    task->result = n.status;
                continue;
            }
            if (n.kind == GB_WORKER_NOTICE_READY && !task->sequence && !task->replied) {
                if (n.length || n.has_resource)
                    return -EPROTO;
                r = seed_submit(j);
            } else if (n.kind == GB_WORKER_NOTICE_RESULT && task->sequence &&
                       n.sequence == task->sequence && n.records == 1 && !n.has_resource &&
                       n.length == GB_SEED_REPLY && !task->replied &&
                       gb_get_u32(n.bytes) == GB_SEED_REPLY - 4) {
                int error = (int32_t)gb_get_u32(n.bytes + 4);
                uint32_t where = gb_get_u32(n.bytes + 8);
                if (error > 0 || error < -4095 || where > 1)
                    return -EPROTO;
                if (where) {
                    struct gb_configured_module *m = j->parent;
                    const struct gb_decl_grant *g =
                        gb_declarations_provider_grant(m->declarations, m->provider, j->grant);
                    j->origin =
                        g->file.seed_source != GB_SCHEMA_NONE ? g->file.seed_source : g->source;
                }
                task->result = error;
                task->replied = true;
                r = gb_worker_shutdown(task->worker, j->parent->options.deadline_ns);
                task->stopping = !r;
            } else
                return -EPROTO;
            if (r)
                return r;
        }
        if (r < 0 || task->worker)
            return r < 0 ? r : 0;
    }
    int result = cancel ? 0 : task->result;
    j->parent->seed_bytes -= task->budget;
    if (!j->parent->status.closing)
        file_credit(j->parent);
    free(task);
    j->seed = nullptr;
    return result;
}
static int finish_file(struct file_job *j)
{
    struct gb_configured_module *m = j->parent;
    const struct gb_decl_grant *g =
        j->grant == NO_JOB ? nullptr
                           : gb_declarations_provider_grant(m->declarations, m->provider, j->grant);
    if (!m->status.closing && (j->phase == FILE_SEED_CREDIT ||
                               (j->phase == FILE_OPENED && j->error == -ENOENT && !j->seeded && g &&
                                g->kind == GB_GRANT_BLOCK && g->writable && g->file.seed_length))) {
        int sr = seed_start(j, g);
        if (sr > 0) {
            if (j->phase != FILE_SEED_CREDIT)
                ++m->waiting_seeds;
            j->phase = FILE_SEED_CREDIT;
            m->pool.blocked = true;
            return 0;
        }
        if (j->phase == FILE_SEED_CREDIT)
            --m->waiting_seeds;
        j->seeded = true;
        j->phase = FILE_SEEDING;
        j->error = sr;
        file_credit(m);
    }
    if (j->phase == FILE_SEEDING && !j->error && !m->status.closing) {
        int sr = seed_progress(j, false);
        if (sr < 0) {
            fail_configured(m, sr, j->origin);
            return cleanup_file(j);
        }
        if (j->seed)
            return 0;
        struct gb_file_requirement req =
            gb_file_requirement(m->declarations, m->provider, j->grant);
        j->error = 0;
        j->origin = req.origin;
        j->how = req.how;
        j->phase = FILE_OPEN;
        gb_source base;
        int r = location(m, req.location, &base);
        if (!r)
            r = gb_reactor_openat2(m->reactor, m->options.first_epoch, base, req.path, &j->how,
                                   true, j, &j->io);
        if (r < 0) {
            fail_configured(m, r, j->origin);
            return cleanup_file(j);
        }
        return 0;
    }
    if (j->error && !m->status.closing)
        fail_configured(m, j->error, j->origin);
    if (m->status.closing)
        return cleanup_file(j);
    bool block = g && g->kind == GB_GRANT_BLOCK;
    bool asset = g && g->kind == GB_GRANT_ASSET;
    uint8_t kind = g ? g->kind : 0;
    uint32_t mask = gb_file_stat_mask(kind);
    int r = 0;
    if (j->phase == FILE_OPENED) {
        if ((block || asset) && flock(j->fd, (g->writable ? LOCK_EX : LOCK_SH) | LOCK_NB) < 0) {
            if (errno == EWOULDBLOCK && block && g->writable && m->options.defer_effects &&
                m->options.replacing_disk)
                j->locked_elsewhere = true;
            else
                r = -errno;
        }
        if (!r)
            r = gb_reactor_source_adopt(m->reactor, m->options.first_epoch, j->fd, &j->source);
        if (!r) {
            j->fd = -1;
            j->phase = FILE_STAT;
            r = gb_reactor_statx(m->reactor, m->options.first_epoch, j->source, "", AT_EMPTY_PATH,
                                 mask, &j->metadata, j, &j->io);
        }
    } else if (j->phase == FILE_VERIFIED || j->phase == FILE_PROVING) {
        struct gb_file_stamp stamp;
        r = gb_file_stamp(&j->metadata, kind, &stamp);
        bool trusted =
            m->options.immutable_bundle &&
            (g ? g->location
               : gb_declarations_provider(m->declarations, m->provider)->module_location) ==
                GB_PATH_BUNDLE;
        bool capture_asset = asset && !trusted;
        if (!r && capture_asset) {
            struct gb_content_id captured;
            if (j->phase == FILE_VERIFIED) {
                j->phase = FILE_PROVING;
                gb_source_pool_enter(&m->pool, &j->turn, j, stamp.size, true);
            }
            if (j->phase == FILE_PROVING) {
                int source;
                r = gb_reactor_source_borrow(m->reactor, m->options.first_epoch, j->source,
                                             &source);
                if (!r)
                    r = gb_source_pool_poll(&j->turn, m->reactor, m->options.first_epoch,
                                            m->options.preparer, source, m->cache_fd,
                                            GB_SOURCE_CAPTURE, INT64_MAX, m->options.deadline_ns,
                                            &captured, &j->fd);
                if (!r)
                    return 0;
                if (r > 0)
                    r = 0;
            }
            if (!r && captured.size != stamp.size)
                r = -ESTALE;
            if (!r) {
                stamp.content = captured;
                stamp.identity = GB_FILE_CONTENT;
            }
        }
        if (!r) {
            struct gb_file_stamp *saved = &m->files[j->file_index];
            if (!g && !trusted) {
                if (m->file_check && saved->identity == GB_FILE_CONTENT)
                    m->spec.expected_source = &saved->content;
                else {
                    *saved = stamp;
                    saved->identity = GB_FILE_CONTENT;
                }
                m->spec.compiled_source = &saved->content;
            } else if (m->file_check && gb_file_comparable(saved) &&
                       !gb_file_stamp_equal(saved, &stamp))
                r = -ESTALE;
            else
                *saved = stamp;
            if (!r)
                ++m->files_ready;
        }
        if (!r) {
            if (capture_asset)
                r = gb_reactor_source_release(m->reactor, m->options.first_epoch, j->source);
            else
                r = gb_reactor_source_take(m->reactor, m->options.first_epoch, j->source, &j->fd);
        }
        if (!r) {
            j->source = 0;
            if (j->grant == NO_JOB) {
                m->module_fd = j->fd;
                j->fd = -1;
            } else {
                uint64_t source =
                    file_source_id(&stamp, j->grant, m->options.first_epoch + 4 + j->grant);
                if (block) {
                    struct gb_block_info info = {j->metadata.stx_size, g->file.max_bytes,
                                                 g->writable};
                    if (j->locked_elsewhere) {
                        /* The kernel lock may have become available during statx. */
                        if (!flock(j->fd, LOCK_EX | LOCK_NB))
                            j->locked_elsewhere = false;
                        else if (errno != EWOULDBLOCK)
                            r = -errno;
                    }
                    if (!r && j->locked_elsewhere) {
                        struct gb_disk_predecessor prior;
                        if (!m->options.replacing_disk(m->options.wake_owner,
                                                       m->options.first_epoch, &stamp, &prior))
                            r = -EWOULDBLOCK;
                        else {
                            m->disk_watch = (struct gb_service_drain_watch){predecessor_drained, m};
                            r = gb_services_queue_block(
                                m->services, m->spec.provider_epoch, prior.owner, prior.capability,
                                &info, source, &m->disk_watch, &m->grants[j->grant].capability);
                            if (!r)
                                ++m->waiting_disks;
                        }
                    } else if (!r)
                        r = gb_services_grant_prepared_block(m->services, m->spec.provider_epoch,
                                                             j->fd, &info, source,
                                                             &m->grants[j->grant].capability);
                } else if (asset)
                    r = gb_services_grant_prepared_asset(m->services, m->spec.provider_epoch, j->fd,
                                                         j->metadata.stx_size, g->file.max_bytes,
                                                         source, &m->grants[j->grant].capability);
                else
                    r = gb_services_grant_prepared_snapshot(m->services, m->spec.provider_epoch,
                                                            j->fd, g->file.max_bytes, source,
                                                            &m->grants[j->grant].capability);
                if (!r && !j->locked_elsewhere)
                    j->fd = -1;
            }
        }
        if (!r)
            return cleanup_file(j);
    }
    if (r < 0) {
        fail_configured(m, r, j->origin);
        return cleanup_file(j);
    }
    return 0;
}
static int cancel_ticket(struct gb_configured_module *m, gb_ticket target, gb_ticket *control,
                         bool *sent, void *context, uint64_t now)
{
    if (!target || *control || *sent || m->retry_at)
        return 0;
    int r = gb_reactor_cancel(m->reactor, m->options.first_epoch, target, context, control);
    if (!r)
        *sent = true;
    else if (transient(r)) {
        retry(m, now);
        return 0;
    }
    return r;
}
static void close_fd(struct gb_configured_module *m, int *fd)
{
    if (*fd >= 0) {
        int closing = *fd;
        *fd = -1;
        if (close(closing) < 0)
            fail_configured(m, -errno, GB_SCHEMA_NONE);
    }
}
static void release_roots(struct gb_configured_module *m)
{
    if (m->roots_released)
        return;
    for (unsigned i = 0; i < 2; ++i)
        if (m->directories[i]) {
            int r =
                gb_reactor_source_release(m->reactor, m->options.first_epoch, m->directories[i]);
            m->directories[i] = 0;
            if (r < 0)
                fail_configured(m, r, GB_SCHEMA_NONE);
        }
    close_fd(m, &m->config_fd);
    close_fd(m, &m->bundle_fd);
    close_fd(m, &m->cache_fd);
    close_fd(m, &m->module_fd);
    m->roots_released = true;
}
static void owner_drained(void *owner)
{
    struct gb_configured_module *m = owner;
    m->status.runnable = true;
    if (m->options.wake)
        m->options.wake(m->options.wake_owner, m->options.first_epoch);
}
int gb_configured_progress(struct gb_configured_module *m)
{
    int r = owned_configured(m);
    if (r < 0 || m->status.closed)
        return r;
    if (m->spec.defer_effects && !m->options.defer_effects && !m->waiting_disks &&
        !m->status.closing)
        gb_configured_activate(m);
    uint64_t now;
    if ((r = gb_sys_monotonic(&now)) < 0)
        return r;
    if (m->retry_at && now >= m->retry_at) {
        m->retry_at = 0;
        m->close_cursor = 0;
    }
    if (!m->status.initialized && !m->status.closing && now >= m->options.deadline_ns)
        fail_configured(m, -ETIMEDOUT,
                        gb_declarations_provider(m->declarations, m->provider)->source);
    if (m->quiesce_end && !m->status.closing &&
        (m->status.module.provider.quiesced || now >= m->quiesce_end)) {
        int status = m->status.module.provider.quiesce_error;
        if (!m->status.module.provider.quiesced) {
            status = -ETIMEDOUT;
            r = gb_module_abort_quiesce(m->module, status);
            if (r)
                return r;
        }
        m->quiesce_end = 0;
        if (status)
            fail_configured(m, status,
                            gb_declarations_provider(m->declarations, m->provider)->source);
        else
            m->status.closing = true;
    }
    bool active = false, drained = true;
    if (m->lease.services) {
        if ((r = gb_services_owner_state(&m->lease, &active, &drained)) < 0)
            return r;
        if (!active && !m->status.closing)
            fail_configured(m, -ESHUTDOWN,
                            gb_declarations_provider(m->declarations, m->provider)->source);
    }
    m->status.runnable = false;
    if (m->status.closing) {
        m->quiesce_end = 0;
        if (m->lease.services && (r = gb_services_owner_revoke(&m->lease)) < 0)
            return r;
        if (m->lease.services && !m->drain_watched) {
            m->drain_watch = (struct gb_service_drain_watch){owner_drained, m};
            r = gb_services_owner_watch_drain(&m->lease, &m->drain_watch);
            if (r < 0)
                return r;
            m->drain_watched = true;
        }
        release_roots(m);
        if (m->module && (r = gb_module_stop(m->module)) < 0)
            return r;
    }
    if (m->pool.reserved &&
        (m->status.closing ||
         (m->module_issued && m->next_grant == m->plan->grant_count && !m->busy_files))) {
        r = gb_source_pool_close(&m->pool, m->options.deadline_ns, m->status.closing);
        if (r < 0)
            return r;
    }
    if (m->status.closing || m->status.initialized) {
        if ((r = cancel_ticket(m, m->deadline, &m->deadline_cancel, &m->deadline_cancel_sent, m,
                               now)) < 0)
            return r;
    }
    for (unsigned step = 0; step < STEPS; ++step) {
        if (m->ready_head != NO_JOB) {
            struct file_job *j = &m->jobs[m->ready_head];
            m->ready_head = j->next;
            if (m->ready_head == NO_JOB)
                m->ready_tail = NO_JOB;
            j->queued = false;
            j->next = NO_JOB;
            if ((r = finish_file(j)) < 0)
                fail_configured(m, r, j->origin);
        } else if (m->status.closing) {
            if (m->close_cursor == m->initialized_jobs || m->retry_at)
                break;
            struct file_job *j = &m->jobs[m->close_cursor++];
            if (j->phase != FILE_FREE) {
                if ((r = cancel_ticket(m, j->io, &j->cancel, &j->cancel_sent, j, now)) < 0)
                    return r;
                if (!j->io && !j->cancel && (r = cleanup_file(j)) < 0)
                    fail_configured(m, r, j->origin);
            }
        } else if (m->initialized_jobs < m->jobs_count) {
            uint32_t i = m->initialized_jobs++;
            struct file_job *j = &m->jobs[i];
            j->sink.accept = file_event;
            j->parent = m;
            j->index = i;
            j->fd = -1;
            j->next = m->free_head;
            m->free_head = i;
        } else if (m->validated < m->plan->grant_count) {
            uint32_t i = m->validated++;
            const struct gb_decl_grant *g =
                gb_declarations_provider_grant(m->declarations, m->provider, i);
            if (!gb_decl_file_grant(g->kind) && g->kind != GB_GRANT_TIMER &&
                g->kind != GB_GRANT_STREAM && g->kind != GB_GRANT_CLOCK &&
                g->kind != GB_GRANT_BUS && g->kind != GB_GRANT_FRAME &&
                g->kind != GB_GRANT_IMAGE_DECODE) {
                fail_configured(m, -EOPNOTSUPP, g->source);
                continue;
            }
            struct gb_config_value v;
            if (gb_config_get(gb_declarations_input(m->declarations), g->source, &v))
                abort();
            m->grants[i].name = v.key;
            if (g->kind == GB_GRANT_CLOCK) {
                if (!m->options.epochs)
                    fail_configured(m, -EOPNOTSUPP, g->source);
                else if (g->clock.formatting && m->spec.limits.wasm.max_input_bytes <
                                                    GB_PROVIDER_HEADER + GB_PROVIDER_LIMITS_RECORD +
                                                        GB_RECORD_HEADER + 32 +
                                                        GB_CLOCK_FORMATTED_MAX_BYTES)
                    fail_configured(m, -EMSGSIZE, g->source);
            }
            if (g->kind == GB_GRANT_BUS) {
                struct gb_bus_grant_plan bus;
                uint32_t err_src = g->source;
                int br = parse_bus_grant(m, g, &bus, &err_src);
                if (br < 0)
                    fail_configured(m, br, err_src);
                else if ((bus.location == GB_PATH_CONFIG && m->config_fd < 0) ||
                         (bus.location == GB_PATH_BUNDLE && m->bundle_fd < 0))
                    fail_configured(m, -EBADF, bus.path_source);
                else if (m->spec.limits.wasm.max_input_bytes <= bus_input_overhead ||
                         (uint64_t)bus.endpoint.receive_bytes >
                             m->spec.limits.wasm.max_input_bytes - bus_input_overhead)
                    fail_configured(m, -EMSGSIZE, g->source);
                else if (ckd_add(&m->extra_service_bytes, m->extra_service_bytes,
                                 (uint64_t)bus.endpoint.allocation_bytes) ||
                         m->extra_service_bytes >
                             m->options.service_budget - m->plan->service_bytes)
                    fail_configured(m, -ENOSPC, g->source);
            }
            if (g->kind == GB_GRANT_FRAME && (!m->options.epochs || !m->options.pacing))
                fail_configured(m, -EOPNOTSUPP, g->source);
            if (g->kind == GB_GRANT_IMAGE_DECODE) {
                const struct gb_decl_image *image =
                    gb_declarations_image(m->declarations, m->provider, i);
                if (!m->options.pixels || !image)
                    fail_configured(m, -EOPNOTSUPP, g->source);
                else if (image->allocation_bytes > SIZE_MAX || image->worker_bytes > SIZE_MAX)
                    fail_configured(m, -EOVERFLOW, g->source);
            }
            if (g->kind == GB_GRANT_STREAM) {
                const struct gb_decl_stream *stream =
                    gb_declarations_stream(m->declarations, m->provider, i);
                const char *sname = gb_declarations_stream_name(m->declarations, m->provider, i);
                if (!stream) {
                    fail_configured(m, -EOPNOTSUPP, g->source);
                } else if (gb_stream_is_auto(stream, sname)) {
                    char auto_buf[512];
                    uint32_t auto_len = 0;
                    uint16_t auto_port = 0;
                    bool auto_unix = false;
                    gb_stream_resolve_auto(stream, auto_buf, &auto_len, &auto_port, &auto_unix);
                    if (!auto_unix && (!m->options.resolver || !m->options.epochs))
                        fail_configured(m, -EOPNOTSUPP, g->source);
                } else if (stream->kind == GB_DECL_TCP &&
                           (!m->options.resolver || !m->options.epochs)) {
                    fail_configured(m, -EOPNOTSUPP, g->source);
                } else if (stream->kind == GB_DECL_UNIX) {
                    char tilde_buf[512];
                    const char *unix_name = nullptr;
                    int tr = gb_stream_expand_tilde(sname, tilde_buf, &unix_name);
                    if (tr < 0)
                        fail_configured(m, tr, stream->name_source);
                    else if (unix_name == sname &&
                             ((g->location == GB_PATH_CONFIG && m->config_fd < 0) ||
                              (g->location == GB_PATH_BUNDLE && m->bundle_fd < 0)))
                        fail_configured(m, -EBADF, stream->name_source);
                }
            }
            if (gb_decl_file_grant(g->kind) &&
                ((g->location == GB_PATH_CONFIG && m->config_fd < 0) ||
                 (g->location == GB_PATH_BUNDLE && m->bundle_fd < 0)))
                fail_configured(m, -EBADF, g->file.path_source);
        } else if (!m->admitted) {
            int *fds[] = {&m->config_fd, &m->bundle_fd};
            for (unsigned i = 0; i < 2; ++i)
                if (*fds[i] >= 0) {
                    r = gb_reactor_source_adopt(m->reactor, m->options.first_epoch, *fds[i],
                                                &m->directories[i]);
                    if (r < 0)
                        break;
                    *fds[i] = -1;
                }
            if (r < 0) {
                fail_configured(m, r, GB_SCHEMA_NONE);
                continue;
            }
            m->admitted = true;
        } else if (!m->module_issued && m->free_head != NO_JOB) {
            m->module_issued = true;
            r = issue_file(m, NO_JOB);
            if (r < 0)
                fail_configured(m, r,
                                gb_declarations_provider(m->declarations, m->provider)->module);
        } else if (m->next_grant < m->plan->grant_count) {
            uint32_t i = m->next_grant;
            const struct gb_decl_grant *g =
                gb_declarations_provider_grant(m->declarations, m->provider, i);
            if (gb_decl_file_grant(g->kind)) {
                if (m->free_head == NO_JOB)
                    break;
                r = issue_file(m, i);
            } else if (g->kind == GB_GRANT_STREAM)
                r = grant_stream(m, i);
            else if (g->kind == GB_GRANT_BUS)
                r = grant_bus(m, i);
            else if (g->kind == GB_GRANT_CLOCK)
                r = gb_services_grant_clock_formatted(
                    m->services, m->spec.provider_epoch, m->options.epochs,
                    (size_t)g->clock.allocation_bytes, g->clock.formatting,
                    &m->grants[i].capability);
            else if (g->kind == GB_GRANT_FRAME) {
                const struct gb_frame_options frame = {(size_t)g->frame.allocation_bytes,
                                                       g->frame.result_bytes};
                r = gb_services_grant_frame(m->services, m->spec.provider_epoch, m->options.pacing,
                                            m->options.epochs, &frame, &m->grants[i].capability);
            } else if (g->kind == GB_GRANT_IMAGE_DECODE) {
                const struct gb_decl_image *image =
                    gb_declarations_image(m->declarations, m->provider, i);
                const struct gb_image_options options = {
                    .allocation_bytes = (size_t)image->allocation_bytes,
                    .worker_bytes = image->worker_bytes,
                    .timeout_ns = image->timeout_ns,
                    .files = image->files,
                    .chunk_bytes = image->chunk_bytes,
                    .theme = gb_declarations_image_theme(m->declarations, m->provider, i),
                    .theme_dirs =
                        gb_declarations_image_theme_dirs(m->declarations, m->provider, i)};
                r = gb_services_grant_image(m->services, m->spec.provider_epoch,
                                            m->options.first_epoch + 4 + i, m->options.pixels,
                                            &options, &m->grants[i].capability);
            } else
                r = gb_services_grant_timer(m->services, m->spec.provider_epoch,
                                            g->timer.minimum_ns, &m->grants[i].capability);
            ++m->next_grant;
            if (r < 0)
                fail_configured(m, r, g->source);
        } else
            break;
    }
    if (!m->status.closing && m->module_issued && m->next_grant == m->plan->grant_count &&
        !m->busy_files && !m->module) {
        r = gb_module_start(&m->module, m->reactor, m->services, &m->spec, m->module_fd,
                            m->cache_fd);
        release_roots(m);
        if (r < 0)
            fail_configured(m, r, gb_declarations_provider(m->declarations, m->provider)->module);
    }
    if (m->module) {
        if ((r = gb_module_progress(m->module)) < 0 ||
            (r = gb_module_status(m->module, &m->status.module)) < 0)
            return r;
        m->status.restore_rejected = m->status.module.restore_rejected;
        if (m->status.module.error && !m->status.closing)
            fail_configured(m, m->status.module.error,
                            gb_declarations_provider(m->declarations, m->provider)->source);
        bool ready_init = m->status.module.provider.initialized &&
                          (!m->spec.has_restore || m->status.module.restore_completed);
        if (!m->status.closing && !m->status.initialized && ready_init) {
            if ((r = gb_sys_monotonic(&now)) < 0)
                return r;
            if (now >= m->options.deadline_ns)
                fail_configured(m, -ETIMEDOUT,
                                gb_declarations_provider(m->declarations, m->provider)->source);
            else
                m->status.initialized = true;
        }
    }
    if (m->lease.services && (r = gb_services_owner_state(&m->lease, &active, &drained)) < 0)
        return r;
    m->status.closed = !m->pool.workers && m->status.closing && m->roots_released &&
                       (!m->module || m->status.module.closed) && !m->busy_files && !m->deadline &&
                       !m->deadline_cancel && drained;
    m->status.pending_files = m->busy_files;
    if (!m->status.closing && m->waiting_seeds && !m->pool.active) {
        if (m->pool.reserved) {
            r = gb_source_pool_close(&m->pool, m->options.deadline_ns, false);
            if (r < 0)
                return r;
        }
        if (!m->pool.reserved && !m->seed_bytes)
            for (uint32_t i = 0; i < m->initialized_jobs; ++i)
                if (m->jobs[i].phase == FILE_SEED_CREDIT)
                    ready(&m->jobs[i]);
    }
    bool grant_runnable =
        m->next_grant < m->plan->grant_count &&
        (m->free_head != NO_JOB ||
         !gb_decl_file_grant(
             gb_declarations_provider_grant(m->declarations, m->provider, m->next_grant)->kind));
    m->status.runnable =
        !m->status.closed &&
        (m->ready_head != NO_JOB || (m->quiesce_end && m->status.module.provider.quiesced) ||
         ((m->status.closing || m->status.initialized) && m->deadline && !m->deadline_cancel &&
          !m->deadline_cancel_sent && !m->retry_at) ||
         (m->status.closing && !m->roots_released) ||
         (m->status.closing
              ? (!m->retry_at && m->close_cursor < m->initialized_jobs)
              : m->initialized_jobs < m->jobs_count || m->validated < m->plan->grant_count ||
                    !m->admitted || (!m->module_issued && m->free_head != NO_JOB) ||
                    grant_runnable) ||
         (m->module && m->status.module.provider.runnable));
    return 0;
}
int gb_configured_status(const struct gb_configured_module *m, struct gb_configured_status *out)
{
    int r = owned_configured(m);
    if (r < 0 || !out)
        return r < 0 ? r : -EINVAL;
    *out = m->status;
    return 0;
}
int gb_configured_compute_usage(const struct gb_configured_module *m, struct gb_compute_usage *out)
{
    int r = owned_configured(m);
    return r || !out   ? (r ? r : -EINVAL)
           : m->module ? gb_module_compute_usage(m->module, out)
                       : -ENODATA;
}
int gb_configured_save_begin(struct gb_configured_module *m)
{
    int r = owned_configured(m);
    if (r < 0)
        return r;
    if (!m->module || m->status.closing || m->status.closed)
        return -ESHUTDOWN;
    r = gb_module_save_begin(m->module);
    if (!r)
        m->status.runnable = true;
    return r;
}
int gb_configured_save_poll(struct gb_configured_module *m, struct gb_checkpoint **state)
{
    int r = owned_configured(m);
    if (r < 0 || !state)
        return r < 0 ? r : -EINVAL;
    return m->module ? gb_module_save_poll(m->module, state) : -ESHUTDOWN;
}
int gb_configured_diagnostic(const struct gb_configured_module *m, struct gb_wasm_error *error)
{
    int r = owned_configured(m);
    if (r < 0 || !error)
        return r < 0 ? r : -EINVAL;
    return m->module ? gb_module_diagnostic(m->module, error) : -ENODATA;
}
int gb_configured_wait_deadline(const struct gb_configured_module *m, uint64_t upper, uint64_t *out)
{
    int r = owned_configured(m);
    if (r < 0 || !out)
        return r < 0 ? r : -EINVAL;
    *out = m->status.runnable ? 0 : m->retry_at && m->retry_at < upper ? m->retry_at : upper;
    uint64_t compute = m->status.module.provider.compute_wake_ns;
    if (!m->status.closing && compute && compute < *out)
        *out = compute;
    if (!m->status.closing && m->quiesce_end && m->quiesce_end < *out)
        *out = m->quiesce_end;
    return 0;
}
int gb_configured_deliver(struct gb_configured_module *m, const struct gb_service_result *event)
{
    int r = owned_configured(m);
    if (r < 0 || !event || event->owner != m->spec.provider_epoch)
        return r < 0 ? r : -EINVAL;
    if (m->module) {
        r = gb_module_deliver(m->module, event);
        if (!r)
            m->status.runnable = true;
        return r;
    }
    bool contains;
    if ((r = gb_services_owner_contains(&m->lease, event->capability, &contains)) < 0)
        return r;
    if (!contains)
        return -EPERM;
    r = gb_services_ack(m->services, event->owner, event->capability, event->operation);
    if (!r)
        m->status.runnable = true;
    return r;
}
int gb_configured_get_model(struct gb_configured_module *m, struct gb_bytes name,
                            struct gb_model **out)
{
    int r = owned_configured(m);
    if (r < 0 || !out)
        return r < 0 ? r : -EINVAL;
    *out = nullptr;
    return m->module ? gb_module_get_model(m->module, name, out) : -ENOENT;
}
int gb_configured_capture_model(struct gb_configured_module *m, struct gb_bytes name,
                                struct gb_pacing_output *output,
                                struct gb_model_subscription *subscription, struct gb_model **model,
                                struct gb_pacing_capture *capture)
{
    int r = owned_configured(m);
    if (r || !model)
        return r ? r : -EINVAL;
    *model = nullptr;
    return m->module
               ? gb_module_capture_model(m->module, name, output, subscription, model, capture)
               : -ENOENT;
}
int gb_configured_action_submit_borrowed(struct gb_configured_module *m, uint64_t epoch,
                                         const struct gb_action *action,
                                         struct gb_action_handle *handle)
{
    int r = owned_configured(m);
    if (r)
        return r;
    if (epoch != m->status.provider_epoch)
        return -ESTALE;
    if (m->status.closing || m->status.closed || m->quiesce_end)
        return -ESHUTDOWN;
    r = m->module ? gb_module_action_submit_borrowed(m->module, epoch, action, handle) : -EAGAIN;
    if (!r) {
        if (gb_module_status(m->module, &m->status.module))
            abort();
        m->status.runnable |= m->status.module.provider.runnable;
    }
    return r;
}
int gb_configured_action_status(struct gb_configured_module *m, struct gb_action_handle handle,
                                struct gb_action_result *result)
{
    int r = owned_configured(m);
    if (r || !result)
        return r ? r : -EINVAL;
    return m->module ? gb_module_action_status(m->module, handle, result) : -ESTALE;
}
int gb_configured_action_next(struct gb_configured_module *m, struct gb_action_handle *handle,
                              struct gb_action_result *result)
{
    int r = owned_configured(m);
    if (r || !handle || !result)
        return r ? r : -EINVAL;
    return m->module ? gb_module_action_next(m->module, handle, result) : 0;
}
int gb_configured_action_release(struct gb_configured_module *m, struct gb_action_handle handle)
{
    int r = owned_configured(m);
    if (r)
        return r;
    return m->module ? gb_module_action_release(m->module, handle) : -ESTALE;
}
int gb_configured_graceful_stop(struct gb_configured_module *m, uint64_t requested_at)
{
    int r = owned_configured(m);
    if (r || m->status.closing || m->status.closed || m->quiesce_end)
        return r;
    if (!m->status.initialized || m->spec.defer_effects || !m->plan->limits.shutdown_grace_ns)
        return gb_configured_stop(m);
    r = gb_module_quiesce(m->module);
    if (r)
        return r;
    if (ckd_add(&m->quiesce_end, requested_at, m->plan->limits.shutdown_grace_ns) ||
        m->quiesce_end == UINT64_MAX)
        m->quiesce_end = UINT64_MAX - 1;
    m->status.runnable = true;
    return 0;
}
int gb_configured_stop(struct gb_configured_module *m)
{
    int r = owned_configured(m);
    if (!r && !m->status.closing && !m->status.closed) {
        m->quiesce_end = 0;
        m->status.closing = true;
        m->status.runnable = true;
    }
    return r;
}
void gb_configured_activate(struct gb_configured_module *m)
{
    if (m) {
        m->options.defer_effects = false;
        if (!m->waiting_disks) {
            m->spec.defer_effects = false;
            gb_module_activate(m->module);
            m->status.runnable = true;
        }
    }
}
int gb_configured_destroy(struct gb_configured_module **handle)
{
    if (!handle)
        return -EINVAL;
    struct gb_configured_module *m = *handle;
    if (!m)
        return 0;
    int r = owned_configured(m);
    if (r < 0)
        return r;
    if (!m->status.closed)
        return -EBUSY;
    if ((r = gb_module_destroy(&m->module)) < 0)
        return r;
    if (m->lease.services && (r = gb_services_owner_release(&m->lease)) < 0)
        return r;
    free_sized(m, m->allocation);
    *handle = nullptr;
    return 0;
}
