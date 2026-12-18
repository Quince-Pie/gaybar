#include "gpu_check.h"
#include "cli/diag.h"
#include "gpu/nodes.h"
#include "gpu/reply.h"
#include "output.h"
#include "reactor/syscalls.h"
#include "system/paths.h"
#include "wayland/dmabuf.h"
#include "worker/supervisor.h"

#include <errno.h>
#include <inttypes.h>
#include <stdckdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <wayland-client-protocol.h>

enum { packet_bytes = 65536 };
struct check {
    struct gb_reactor *reactor;
    struct gb_wayland *connection;
    struct gb_shell *shell;
    struct gb_worker *worker;
    struct gb_gpu_capture_pool *pool;
    uint64_t deadline, timeout, sequence, gpu_bytes;
    struct gb_bytes override_nodes[2];
    struct gb_gpu_reply reply;
    uint32_t command;
    int fd, failure;
    bool received, ready, closed, stopping_display, present;
};

/* Once the command loses the display or cannot retire a kernel operation,
 * process teardown owns the outstanding borrows. The child monitors its parent. */
static void transport_error(struct check *c, int r)
{
    struct gb_wayland_error e = {};
    if (c->connection && !gb_wayland_get_error(c->connection, &e) && e.protocol_code)
        fprintf(stderr, "gaybar: Wayland %s@%u error %u\n", e.interface ? e.interface : "object",
                e.object_id, e.protocol_code);
    fprintf(stderr, "gaybar: GPU preflight transport: %s (%d)\n", strerror(-r), r);
    _Exit(1);
}
static void renew(struct check *c)
{
    uint64_t now;
    int r = gb_sys_monotonic(&now);
    if (r || ckd_add(&c->deadline, now, c->timeout))
        transport_error(c, r ? r : -EOVERFLOW);
}
static int progress_worker(struct check *c)
{
    if (!c->worker)
        return 0;
    int r = gb_worker_progress(c->worker), work = 0;
    if (r < 0)
        return r;
    struct gb_worker_notice n;
    while ((r = gb_worker_next(c->worker, &n)) > 0) {
        work = 1;
        switch (n.kind) {
        case GB_WORKER_NOTICE_GPU_LOSS:
            return -EPROTO; /* Only the live Graphite role produces intermediate notices. */
        case GB_WORKER_NOTICE_READY:
            c->ready = !n.status;
            if (n.status)
                c->failure = n.status;
            break;
        case GB_WORKER_NOTICE_CLOSED:
            c->closed = true;
            break;
        case GB_WORKER_NOTICE_FAILED:
            c->failure = n.status ? n.status : -EPIPE;
            break;
        case GB_WORKER_NOTICE_RESULT:
            if (!c->command || c->received || n.sequence != c->sequence)
                return -EPROTO;
            if (n.status)
                c->failure = n.status;
            else {
                if (n.records != 1)
                    return -EPROTO;
                r = gb_gpu_reply_read(n.bytes, n.length, c->command, n.has_resource, &c->reply);
                if (!r && n.has_resource)
                    r = gb_worker_take_resource(c->worker, n.sequence, &c->fd);
                if (r)
                    return r;
            }
            c->received = true;
            break;
        }
    }
    return r < 0 ? r : work;
}
static void advance(struct check *c)
{
    uint64_t now;
    int r = gb_sys_monotonic(&now);
    if (r || now >= c->deadline)
        transport_error(c, r ? r : -ETIMEDOUT);
    int work = c->shell ? gb_shell_progress(c->shell, 32) : 0;
    if (work < 0)
        transport_error(c, work);
    r = progress_worker(c);
    if (r < 0)
        transport_error(c, r);
    bool local = work || r, display = c->connection && !c->stopping_display;
    if (display) {
        struct gb_wayland_stats before, after;
        if ((r = gb_wayland_get_stats(c->connection, &before)) < 0)
            transport_error(c, r);
        r = gb_wayland_begin(c->connection, 64);
        if (r < 0)
            transport_error(c, r);
        local |= r > 0;
        if ((r = gb_wayland_get_stats(c->connection, &after)) < 0)
            transport_error(c, r);
        local |=
            before.dispatched != after.dispatched || after.output_credit > before.output_credit;
    }
    struct gb_io_event events[32];
    size_t n = 0;
    r = gb_reactor_poll(c->reactor, events, 32, local ? 0 : c->deadline, &n);
    for (size_t i = 0; i < n; ++i) {
        int used = gb_event_dispatch(events + i);
        if (!r && used < 0)
            r = used;
    }
    if (display) {
        int finished = gb_wayland_finish(c->connection);
        if (!r)
            r = finished;
    }
    if (r < 0)
        transport_error(c, r);
}
static void crossed(void *data, struct wl_callback *callback, uint32_t serial)
{
    (void)serial;
    wl_callback_destroy(callback);
    *(bool *)data = true;
}
static int barrier(struct check *c)
{
    int r;
    while ((r = gb_wayland_reserve_output(c->connection, 12)) == -EAGAIN)
        advance(c);
    if (r)
        return r;
    bool done = false;
    struct wl_callback *cb = wl_display_sync(gb_wayland_display(c->connection));
    static const struct wl_callback_listener listener = {crossed};
    if (!cb)
        return -ENOMEM;
    if (wl_callback_add_listener(cb, &listener, &done))
        abort();
    while (!done)
        advance(c);
    return 0;
}
static void close_fd(struct check *c)
{
    if (c->fd >= 0) {
        (void)close(c->fd);
        c->fd = -1;
    }
}
static int invoke(struct check *c, const uint8_t *p, uint32_t len, int fd)
{
    if (c->failure || c->closed)
        return c->failure ? c->failure : -EPIPE;
    close_fd(c);
    c->received = false;
    c->command = gb_get_u32(p);
    int r = fd >= 0 ? gb_worker_invoke_resource(c->worker, p, len, fd, c->deadline, &c->sequence)
                    : gb_worker_invoke(c->worker, p, len, c->deadline, &c->sequence);
    if (r)
        return r;
    while (!c->received && !c->failure && !c->closed)
        advance(c);
    c->command = 0;
    return c->failure ? c->failure : c->received ? c->reply.status : -EPIPE;
}
static int command(struct check *c, uint32_t op)
{
    uint8_t bytes[4];
    gb_put_u32(bytes, op);
    return invoke(c, bytes, sizeof(bytes), -1);
}
static int send_feedback(struct check *c, const struct gb_gpu_capture *capture)
{
    struct gb_gpu_batch *batch = gb_gpu_capture_latest(capture);
    if (!batch)
        return -ENODATA;
    int r = 0;
    for (const struct gb_gpu_piece *p = gb_gpu_batch_first(batch); p && !r;
         p = gb_gpu_piece_next(p)) {
        struct gb_gpu_piece_view v = gb_gpu_piece_view(p);
        r = invoke(c, v.bytes, v.length, v.table_fd);
    }
    gb_gpu_batch_release(batch);
    return r;
}
static int timelink(struct check *c, struct gb_dmabuf_import *image, bool acquire)
{
    int r = command(c, acquire ? GB_GPU_ACQUIRE : GB_GPU_RELEASE);
    if (!r)
        while ((r = gb_dmabuf_import_timeline(image, acquire, c->fd)) == -EAGAIN)
            advance(c);
    close_fd(c);
    return r;
}
static int surface_state(struct gb_surface *surface, struct gb_surface_status *status)
{
    int r = gb_surface_get_status(surface, status);
    return r ? r : status->closed ? -ESTALE : status->error;
}
static int present_once(struct check *c, struct gb_surface *surface, struct gb_dmabuf_import *image,
                        const struct gb_frame *geometry, uint64_t generation,
                        struct gb_gpu_presentation *receipt)
{
    int r = command(c, GB_GPU_RELEASE_EVENT);
    if (r)
        return r;
    while ((r = gb_dmabuf_import_present(image, geometry, generation, 1, 1, c->reactor, 3,
                                         c->fd)) == -EAGAIN)
        advance(c);
    close_fd(c);
    if (r)
        return r;
    for (;;) {
        r = gb_dmabuf_import_receipt(image, receipt);
        if (r)
            transport_error(c, r);
        if (receipt->status != -EINPROGRESS)
            break;
        advance(c);
    }
    /* A compositor can keep its current buffer until the surface unmaps. */
    r = gb_surface_close(surface);
    if (r)
        transport_error(c, r);
    while (!receipt->released) {
        advance(c);
        if ((r = gb_dmabuf_import_receipt(image, receipt)))
            transport_error(c, r);
    }
    return receipt->status;
}
static int admit(struct check *c, struct gb_surface *surface, struct gb_dmabuf_view *view,
                 const struct gb_frame *geometry, uint64_t generation,
                 const struct gb_bytes nodes[2], struct gb_gpu_reply *accepted,
                 struct gb_gpu_presentation *receipt)
{
    uint32_t len;
    int r = gb_gpu_nodes_size(nodes, 24, &len);
    if (r)
        return r;
    uint8_t *bytes = calloc(1, len);
    if (!bytes)
        return -ENOMEM;
    gb_put_u32(bytes, GB_GPU_CHOOSE);
    gb_put_u32(bytes + 12, gb_surface_gpu_target(surface, 0));
    gb_put_u32(bytes + 4, geometry->pixel_width);
    gb_put_u32(bytes + 8, geometry->pixel_height);
    gb_put_u64(bytes + 16, c->gpu_bytes);
    gb_gpu_nodes_write(bytes + 24, nodes);
    r = invoke(c, bytes, len, -1);
    free(bytes);
    while (!r) {
        struct gb_gpu_reply candidate = c->reply;
        struct gb_dmabuf_import *image = nullptr;
        while ((r = gb_dmabuf_import_create(&image, view, &candidate.image, c->fd)) == -EAGAIN)
            advance(c);
        close_fd(c);
        if (r)
            return r;
        while ((r = gb_dmabuf_import_status(image)) == -EINPROGRESS)
            advance(c);
        bool rejected = r == -EXDEV;
        if (!r)
            r = timelink(c, image, true);
        if (!r)
            r = timelink(c, image, false);
        if (!r)
            r = barrier(c);
        if (!r && c->present)
            r = present_once(c, surface, image, geometry, generation, receipt);
        int drop;
        while ((drop = gb_dmabuf_import_destroy(&image)) == -EAGAIN)
            advance(c);
        if (drop)
            transport_error(c, drop);
        if (!r) {
            *accepted = candidate;
            break;
        }
        if (!rejected)
            break;
        r = command(c, GB_GPU_NEXT);
    }
    return r;
}
struct target {
    struct gb_surface_config config;
    struct gb_bytes bar, nodes[2];
    char *output;
    uint64_t identity;
    int error;
};
static void report(const struct target *t, const struct gb_gpu_reply *r,
                   const struct gb_gpu_presentation *receipt)
{
    const struct gb_gpu_image_info *i = &r->image;
    printf("output=%s bar=", t->output);
    fwrite(t->bar.data, 1, t->bar.length, stdout);
    printf(" pixels=%ux%u renderer=%u:%u sampler=%u:%u format=%08" PRIx32 " modifier=%016" PRIx64
           " bytes=%" PRIu64 " planes=%u",
           i->width, i->height, major(i->renderer), minor(i->renderer), major(i->sampler),
           minor(i->sampler), i->format, i->modifier, i->allocation_bytes, i->plane_count);
    for (uint32_t k = 0; k < i->plane_count; ++k)
        printf(" plane%u=%u/%u", k, i->planes[k].offset, i->planes[k].stride);
    printf(" tranches=%" PRIu64 " queries=%" PRIu64 " allocations=%" PRIu64 " refused=%" PRIu64
           " timelines=2 device=\"%s\"",
           r->tranches, r->attempts.property_queries, r->attempts.allocations, r->attempts.rejected,
           i->device_name);
    if (receipt->released)
        printf(" presented=%" PRIu64 ".%09u clock=%u sequence=%" PRIu64
               " refresh_ns=%u flags=%u sync_output=%s released=1",
               receipt->seconds, receipt->nanoseconds, receipt->clock_id, receipt->sequence,
               receipt->refresh_ns, receipt->flags,
               !receipt->output_reported   ? "unreported"
               : receipt->requested_output ? "requested"
                                           : "other");
    putchar('\n');
}
static int check_target(struct check *c, const struct target *t)
{
    struct gb_surface *surface = nullptr;
    struct gb_dmabuf_view *view = nullptr;
    int r;
    while ((r = gb_surface_create(&surface, c->shell, t->identity, &t->config)) == -EAGAIN)
        advance(c);
    if (r)
        return r;
    while ((r = gb_dmabuf_view_create(&view, surface, c->pool, packet_bytes)) == -EAGAIN)
        advance(c);
    const struct gb_gpu_capture *capture = gb_dmabuf_view_feedback(view);
    while (!r) {
        struct gb_surface_status s = {};
        uint64_t generation;
        while (!(r = surface_state(surface, &s)) &&
               (!(generation = gb_gpu_capture_generation(capture)) || !s.configured))
            advance(c);
        if (!r)
            r = gb_gpu_capture_error(capture);
        if (r)
            break;
        struct gb_frame geometry = s.geometry;
        struct gb_gpu_reply accepted = {};
        struct gb_gpu_presentation receipt = {};
        r = send_feedback(c, capture);
        if (!r)
            r = admit(c, surface, view, &geometry, generation, t->nodes, &accepted, &receipt);
        int done = command(c, GB_GPU_FINISH);
        if (done) {
            if (!r)
                r = done;
            break;
        }
        if (receipt.released) {
            if (!r)
                report(t, &accepted, &receipt);
            break;
        }
        int state = surface_state(surface, &s);
        if (state) {
            r = state;
            break;
        }
        if (generation != gb_gpu_capture_generation(capture) ||
            geometry.geometry != s.geometry.geometry) {
            r = 0;
            continue;
        }
        if (!r)
            report(t, &accepted, &receipt);
        break;
    }
    close_fd(c);
    int drop;
    while ((drop = gb_dmabuf_view_destroy(&view)) == -EAGAIN)
        advance(c);
    if (!drop)
        drop = gb_surface_close(surface);
    if (drop)
        transport_error(c, drop);
    while ((drop = gb_surface_destroy(&surface)) == -EAGAIN || drop == -EBUSY)
        advance(c);
    if (drop)
        transport_error(c, drop);
    return r;
}
static struct gb_bytes string_bytes(const char *s)
{
    return (struct gb_bytes){(const uint8_t *)s, s ? (uint32_t)strlen(s) : 0};
}
static bool matches(struct gb_bytes filter, struct gb_bytes actual)
{
    return !filter.data || (filter.length == actual.length &&
                            (!filter.length || !memcmp(filter.data, actual.data, filter.length)));
}
/* Resolve one complete catalog snapshot before dispatch can invalidate any
 * borrowed output string. Only selected visible bars retain probe state. */
static int targets(struct check *c, const struct gb_configuration_options *o,
                   const struct gb_declarations *d, struct target **out, size_t *count)
{
    struct gb_bytes *bars = nullptr;
    uint32_t nb = 0;
    int r = gb_output_bars(d, o->bar_filter, &bars, &nb);
    if (r)
        return r;
    struct gb_output_info *infos = nullptr;
    uint32_t no = 0;
    uint64_t revision = 0;
    for (;;) {
        no = gb_shell_output_count(c->shell);
        free(infos);
        infos = no ? calloc(no, sizeof(*infos)) : nullptr;
        if (no && !infos) {
            r = -ENOMEM;
            break;
        }
        r = gb_shell_outputs(c->shell, infos, no, &no, &revision);
        if (r)
            break;
        bool ready = true;
        for (uint32_t i = 0; i < no; ++i)
            ready &= infos[i].ready || infos[i].error;
        if (ready)
            break;
        advance(c);
    }
    size_t capacity = 0;
    struct gb_glob_workspace *workspace = nullptr;
    for (uint32_t j = 0; !r && j < no; ++j) {
        const struct gb_output_info *p = infos + j;
        struct gb_output_identity id = {.name = string_bytes(p->name),
                                        .description = string_bytes(p->description),
                                        .make = string_bytes(p->make),
                                        .model = string_bytes(p->model)};
        if (!matches(o->output.name, id.name) || !matches(o->output.description, id.description) ||
            !matches(o->output.make, id.make) || !matches(o->output.model, id.model))
            continue;
        for (uint32_t k = 0; !r && k < nb; ++k) {
            struct gb_output_effective effective = {};
            int status = p->error ? p->error
                                  : gb_declarations_resolve(d, bars[k], &id, &workspace, o->budget,
                                                            &effective);
            if (status == -ENOENT || (!status && !effective.visible)) {
                gb_output_effective_destroy(&effective);
                continue;
            }
            struct target t = {.identity = p->identity, .bar = bars[k]};
            for (unsigned pin = 0; pin < 2; ++pin)
                t.nodes[pin] = c->override_nodes[pin].data ? c->override_nodes[pin]
                                                           : effective.node_paths[pin];
            t.error = status ? status : gb_output_surface_config(&effective, &t.config);
            gb_output_effective_destroy(&effective);
            t.config.requires_cursor = t.config.text_input = t.config.accepts_input = false;
            t.config.keyboard_mode = 0;
            if (*count == capacity) {
                if (ckd_mul(&capacity, capacity ? capacity : 1, 2)) {
                    r = -EOVERFLOW;
                    break;
                }
                void *m = reallocarray(*out, capacity, sizeof(t));
                if (!m) {
                    r = -ENOMEM;
                    break;
                }
                *out = m;
            }
            t.output = strdup(p->name ? p->name : "(unnamed)");
            if (!t.output) {
                r = -ENOMEM;
                break;
            }
            (*out)[(*count)++] = t;
        }
    }
    gb_glob_workspace_destroy(&workspace);
    free(infos);
    free(bars);
    return r ? r : *count ? 0 : -ENOENT;
}
int gb_check_gpu_buffers(const struct gb_configuration_options *o, const struct gb_declarations *d)
{
    struct check c = {.fd = -1,
                      .present = o->present_test_frame,
                      .timeout = o->timeout_ns,
                      .gpu_bytes = o->gpu_bytes < o->budget ? o->gpu_bytes : o->budget};
    if (!c.gpu_bytes)
        return -EINVAL;
    c.override_nodes[0] = string_bytes(o->render_node);
    c.override_nodes[1] = string_bytes(o->sample_node);
    renew(&c);
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    int r = gb_reactor_create(&c.reactor, &config, &diagnostic);
    if (r) {
        gb_diag_ring_refusal("GPU preflight reactor", &diagnostic);
        return r;
    }
    struct target *list = nullptr;
    size_t n = 0;
    char *path = nullptr;
    struct wl_display *display = wl_display_connect(nullptr);
    if (!display) {
        r = -errno;
        gb_diag_wayland_refusal("cannot connect to WAYLAND_DISPLAY", r);
        goto finish;
    }
    r = gb_wayland_attach(&c.connection, c.reactor, 1, display, 65536);
    if (r) {
        wl_display_disconnect(display);
        goto finish;
    }
    if ((r = gb_shell_create(&c.shell, c.connection)))
        goto finish;
    gb_shell_request_gpu(c.shell, c.present);
    uint32_t req_caps = GB_SHELL_COMPOSITOR | GB_SHELL_LAYER | GB_SHELL_VIEWPORT |
                        GB_SHELL_FRACTIONAL | GB_SHELL_DMABUF | GB_SHELL_SYNCOBJ |
                        (c.present ? GB_SHELL_PRESENTATION : 0);
    while ((r = gb_shell_require(c.shell, req_caps)) == -EAGAIN)
        advance(&c);
    if (r) {
        if (r == -ENOTSUP) {
            char missing[512];
            gb_shell_diagnose_missing(c.shell, req_caps, missing, sizeof(missing));
            gb_diag_wayland_refusal(
                missing[0] ? missing
                           : "GPU preflight requires layer shell, viewport, fractional scale, "
                             "linux-dmabuf v6 and DRM syncobj v1",
                r);
        }
        goto finish;
    }
    /* Finish binding all announced outputs before requesting the snapshot. */
    while ((r = gb_shell_progress(c.shell, 32)) > 0) {
    }
    if (r || (r = barrier(&c)) || (r = targets(&c, o, d, &list, &n)) ||
        (r = gb_gpu_capture_pool_create(&c.pool, o->budget)) ||
        (r = gb_bundle_path("gaybar-gpu-prepare", &path)))
        goto finish;
    struct gb_preparer_limits limits = {o->budget, packet_bytes, GB_GPU_REPLY_BYTES};
    r = gb_worker_start_gpu(&c.worker, c.reactor, 2, path, &limits, c.deadline);
    if (r)
        goto finish;
    while (!c.ready && !c.failure && !c.closed)
        advance(&c);
    for (size_t i = 0; i < n && !c.failure && !c.closed; ++i) {
        renew(&c);
        int status = list[i].error ? list[i].error : check_target(&c, list + i);
        if (status) {
            if (c.reply.status < 0 && c.reply.image.device_name[0])
                gb_diag_vulkan_refusal(c.reply.image.device_name, status, false);
            else {
                fprintf(stderr, "gaybar: output=%s bar=", list[i].output);
                fwrite(list[i].bar.data, 1, list[i].bar.length, stderr);
                fprintf(stderr, " GPU preflight: %s (%d)\n", strerror(-status), status);
            }
            if (!r)
                r = status;
        }
    }
    if (!r && (c.failure || c.closed))
        r = c.failure ? c.failure : -EPIPE;
finish:
    renew(&c);
    close_fd(&c);
    free(path);
    for (size_t i = 0; i < n; ++i)
        free(list[i].output);
    free(list);
    if (c.worker) {
        int drop = c.closed    ? 0
                   : c.failure ? gb_worker_abort(c.worker, c.failure)
                               : gb_worker_shutdown(c.worker, c.deadline);
        if (drop && (drop = gb_worker_abort(c.worker, drop)) < 0)
            transport_error(&c, drop);
        while (!c.closed)
            advance(&c);
        if ((drop = gb_worker_destroy(&c.worker)))
            transport_error(&c, drop);
    }
    gb_gpu_capture_pool_release(c.pool);
    if (c.shell) {
        int drop = gb_shell_stop(c.shell);
        if (drop)
            transport_error(&c, drop);
        while ((drop = gb_shell_destroy(&c.shell)) == -EBUSY)
            advance(&c);
        if (drop)
            transport_error(&c, drop);
    }
    if (c.connection) {
        int drop = gb_wayland_stop(c.connection);
        if (drop)
            transport_error(&c, drop);
        c.stopping_display = true;
        while ((drop = gb_wayland_destroy(&c.connection)) == -EBUSY)
            advance(&c);
        if (drop)
            transport_error(&c, drop);
    }
    int drop = gb_reactor_destroy(&c.reactor);
    if (drop)
        transport_error(&c, drop);
    return !r && (fflush(stdout) == EOF || ferror(stdout)) ? -EIO : r;
}
