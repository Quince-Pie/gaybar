/* Native Wayland owner. The immutable capture goes to the GPU worker; the
 * display callbacks only retain descriptors and bounded native event bytes. */
struct gb_dmabuf_view {
    struct gb_surface *surface;
    struct gb_gpu_capture *capture;
    struct zwp_linux_dmabuf_feedback_v1 *feedback;
    struct wp_linux_drm_syncobj_surface_v1 *sync;
    size_t imports;
    struct gb_gpu_display_stats stats;
    uint32_t version;
    bool main_seen;
};
struct gpu_release_witness {
    struct gb_event_sink sink;
    struct gb_dmabuf_import *image;
    gb_source source;
    gb_ticket watch;
    uint64_t point;
};
struct gb_dmabuf_import {
    struct gb_event_sink sink;
    struct gb_reactor *reactor;
    struct wp_presentation_feedback *receipt_proxy;
    struct gb_gpu_presentation receipt;
    gb_source source;
    gb_ticket watch, cancel;
    struct gpu_release_witness *witness;
    uint64_t owner, point, sampled;
    unsigned remaining;
    bool reusable, implicit_sync, reserved, stopping, abandoned, cancel_sent, quarantined,
        check_credit;
    void (*available)(void *);
    void *available_ctx;
    uint32_t width, height;
    enum gb_color_encoding encoding;
    bool committed;
    struct gb_dmabuf_view *view;
    struct zwp_linux_buffer_params_v1 *params;
    struct wl_buffer *buffer;
    struct wp_linux_drm_syncobj_timeline_v1 *acquire, *release;
    int state;
};
static void gpu_done(void *owner, struct zwp_linux_dmabuf_feedback_v1 *feedback)
{
    (void)feedback;
    struct gb_dmabuf_view *v = owner;
    if (v->version < 6 && !v->main_seen)
        gb_gpu_capture_event(v->capture, 0, nullptr, 0);
    v->main_seen = false;
    gb_gpu_capture_done(v->capture);
    changed(v->surface, GB_SURFACE_MAINTENANCE);
}
static void gpu_table(void *owner, struct zwp_linux_dmabuf_feedback_v1 *feedback, int fd,
                      uint32_t bytes)
{
    (void)feedback;
    gb_gpu_capture_table(((struct gb_dmabuf_view *)owner)->capture, fd, bytes);
}
static void gpu_deprecated(void *owner, struct zwp_linux_dmabuf_feedback_v1 *feedback,
                           struct wl_array *device)
{
    (void)feedback;
    struct gb_dmabuf_view *v = owner;
    if (v->version >= 6 || !device || device->size != sizeof(dev_t) || v->main_seen) {
        gb_gpu_capture_event(v->capture, 0, nullptr, 0);
        return;
    }
    v->main_seen = true;
}
static void gpu_device(void *owner, struct zwp_linux_dmabuf_feedback_v1 *feedback,
                       struct wl_array *v)
{
    (void)feedback;
    gb_gpu_capture_event(((struct gb_dmabuf_view *)owner)->capture, GB_GPU_DEVICE_EVENT, v->data,
                         v->size);
}
static void gpu_flags(void *owner, struct zwp_linux_dmabuf_feedback_v1 *feedback, uint32_t flags)
{
    (void)feedback;
    struct gb_dmabuf_view *v = owner;
    if (v->version < 6) {
        if (flags & ~(uint32_t)ZWP_LINUX_DMABUF_FEEDBACK_V1_TRANCHE_FLAGS_SCANOUT) {
            gb_gpu_capture_event(v->capture, 0, nullptr, 0);
            return;
        }
        if (!flags)
            flags = GB_GPU_SAMPLING;
    }
    gb_gpu_capture_event(v->capture, GB_GPU_FLAGS_EVENT, &flags, 4);
}
static void gpu_formats(void *owner, struct zwp_linux_dmabuf_feedback_v1 *feedback,
                        struct wl_array *v)
{
    (void)feedback;
    gb_gpu_capture_event(((struct gb_dmabuf_view *)owner)->capture, GB_GPU_INDICES_EVENT, v->data,
                         v->size);
}
static void gpu_tranche(void *owner, struct zwp_linux_dmabuf_feedback_v1 *feedback)
{
    (void)feedback;
    gb_gpu_capture_event(((struct gb_dmabuf_view *)owner)->capture, GB_GPU_TRANCHE_EVENT, nullptr,
                         0);
}
static const struct zwp_linux_dmabuf_feedback_v1_listener gpu_feedback_listener = {
    .done = gpu_done,
    .format_table = gpu_table,
    .main_device = gpu_deprecated,
    .tranche_target_device = gpu_device,
    .tranche_flags = gpu_flags,
    .tranche_formats = gpu_formats,
    .tranche_done = gpu_tranche};
void gb_shell_request_gpu(struct gb_shell *s, bool presentation)
{
    if (!owned(s)) {
        s->gpu_requested = true;
        s->presentation_requested |= presentation;
    }
}
int gb_dmabuf_view_create(struct gb_dmabuf_view **out, struct gb_surface *surface,
                          struct gb_gpu_capture_pool *pool, uint32_t packet_bytes)
{
    if (!out || !surface)
        return -EINVAL;
    int r = owned(surface->shell);
    if (r)
        return r;
    if (surface->status.closed || !surface->proxy)
        return -ESHUTDOWN;
    if (surface->dmabuf)
        return -EALREADY;
    if (surface->status.rendering || surface->status.attached_buffers)
        return -EBUSY;
    struct gb_shell *s = surface->shell;
    gb_shell_request_gpu(s, false);
    r = gb_shell_require(s, GB_SHELL_DMABUF | GB_SHELL_SYNCOBJ);
    if (r)
        return r;
    struct gb_dmabuf_view *v = calloc(1, sizeof(*v));
    if (!v)
        return -ENOMEM;
    v->surface = surface;
    v->version = s->managers[DMABUF].version;
    r = gb_gpu_capture_create(&v->capture, pool, packet_bytes);
    if (!r)
        r = credit(s, 48);
    if (!r) {
        v->feedback =
            zwp_linux_dmabuf_v1_get_surface_feedback(s->managers[DMABUF].proxy, surface->proxy);
        if (v->feedback)
            v->sync = wp_linux_drm_syncobj_manager_v1_get_surface(s->managers[SYNCOBJ].proxy,
                                                                  surface->proxy);
        if (!v->sync)
            r = -ENOMEM;
    }
    if (r) {
        if (v->feedback)
            zwp_linux_dmabuf_feedback_v1_destroy(v->feedback);
        gb_gpu_capture_destroy(&v->capture);
        free(v);
        return r;
    }
    if (zwp_linux_dmabuf_feedback_v1_add_listener(v->feedback, &gpu_feedback_listener, v))
        abort();
    surface->dmabuf = v;
    *out = v;
    return 0;
}
int gb_dmabuf_wallpaper_view_create(struct gb_dmabuf_view **out, struct gb_surface *surface,
                                    struct gb_gpu_capture_pool *pool, uint32_t packet_bytes,
                                    bool *explicit_sync)
{
    if (!out || !surface || !explicit_sync)
        return -EINVAL;
    *explicit_sync = false;
    int r = owned(surface->shell);
    if (r)
        return r;
    if (surface->status.closed || !surface->proxy)
        return -ESHUTDOWN;
    if (surface->dmabuf)
        return -EALREADY;
    if (surface->status.rendering || surface->status.attached_buffers)
        return -EBUSY;
    struct gb_shell *s = surface->shell;
    gb_shell_request_gpu(s, false);
    r = gb_shell_require(s, GB_SHELL_DMABUF);
    if (r)
        return r;
    int sr = gb_shell_require(s, GB_SHELL_SYNCOBJ);
    if (sr && sr != -ENOTSUP)
        return sr;
    bool want_sync = (sr == 0);
    struct gb_dmabuf_view *v = calloc(1, sizeof(*v));
    if (!v)
        return -ENOMEM;
    v->surface = surface;
    v->version = s->managers[DMABUF].version;
    r = gb_gpu_capture_create(&v->capture, pool, packet_bytes);
    if (!r)
        r = credit(s, want_sync ? 48u : 28u);
    if (!r) {
        v->feedback =
            zwp_linux_dmabuf_v1_get_surface_feedback(s->managers[DMABUF].proxy, surface->proxy);
        if (!v->feedback)
            r = -ENOMEM;
        else if (want_sync) {
            v->sync = wp_linux_drm_syncobj_manager_v1_get_surface(s->managers[SYNCOBJ].proxy,
                                                                  surface->proxy);
            if (!v->sync)
                r = -ENOMEM;
        }
    }
    if (r) {
        if (v->feedback)
            zwp_linux_dmabuf_feedback_v1_destroy(v->feedback);
        gb_gpu_capture_destroy(&v->capture);
        free(v);
        return r;
    }
    if (zwp_linux_dmabuf_feedback_v1_add_listener(v->feedback, &gpu_feedback_listener, v))
        abort();
    surface->dmabuf = v;
    *explicit_sync = want_sync;
    *out = v;
    return 0;
}
int gb_dmabuf_wallpaper_view_disable_explicit(struct gb_dmabuf_view *v)
{
    if (!v)
        return -EINVAL;
    int r = owned(v->surface->shell);
    if (r)
        return r;
    if (!v->sync)
        return 0;
    if (v->imports)
        return -EBUSY;
    r = credit(v->surface->shell, 8);
    if (r)
        return r;
    wp_linux_drm_syncobj_surface_v1_destroy(v->sync);
    v->sync = nullptr;
    return 0;
}
const char *gb_dmabuf_output_name(const struct gb_dmabuf_view *v)
{
    return v && v->surface->output->current.name ? v->surface->output->current.name : "(unnamed)";
}
const struct gb_gpu_capture *gb_dmabuf_view_feedback(const struct gb_dmabuf_view *v)
{
    return v ? v->capture : nullptr;
}
int gb_dmabuf_view_destroy(struct gb_dmabuf_view **owner)
{
    if (!owner)
        return -EINVAL;
    struct gb_dmabuf_view *v = *owner;
    if (!v)
        return 0;
    int r = owned(v->surface->shell);
    if (r)
        return r;
    if (v->imports)
        return -EBUSY;
    r = credit(v->surface->shell, v->sync ? 16u : 8u);
    if (r)
        return r;
    if (v->sync)
        wp_linux_drm_syncobj_surface_v1_destroy(v->sync);
    zwp_linux_dmabuf_feedback_v1_destroy(v->feedback);
    v->surface->dmabuf = nullptr;
    gb_gpu_capture_destroy(&v->capture);
    free(v);
    *owner = nullptr;
    return 0;
}
static void gpu_imported(void *owner, struct zwp_linux_buffer_params_v1 *params,
                         struct wl_buffer *buffer)
{
    struct gb_dmabuf_import *i = owner;
    if (i->params != params || i->state != -EINPROGRESS || !buffer) {
        i->view->surface->shell->error = -EPROTO;
        return;
    }
    i->buffer = buffer;
    i->state = 0;
    changed(i->view->surface, GB_SURFACE_READY);
}
static void gpu_refused(void *owner, struct zwp_linux_buffer_params_v1 *params)
{
    struct gb_dmabuf_import *i = owner;
    if (i->params != params || i->state != -EINPROGRESS) {
        i->view->surface->shell->error = -EPROTO;
        return;
    }
    i->state = -EXDEV;
    changed(i->view->surface, GB_SURFACE_READY);
}
static const struct zwp_linux_buffer_params_v1_listener gpu_params_listener = {gpu_imported,
                                                                               gpu_refused};
int gb_dmabuf_import_create(struct gb_dmabuf_import **out, struct gb_dmabuf_view *v,
                            const struct gb_gpu_image_info *info, int fd)
{
    if (!out || !v || !info || fd < 0 || !info->width || info->width > INT32_MAX || !info->height ||
        info->height > INT32_MAX || !info->plane_count || info->plane_count > 4)
        return -EINVAL;
    struct gb_shell *s = v->surface->shell;
    int r = owned(s);
    if (r)
        return r;
    if (v->surface->status.closed || s->stopping)
        return -ESHUTDOWN;
    if (color_request_bytes(v->surface, info->encoding) < 0)
        return -ENOTSUP;
    enum gb_color_encoding actual;
    uint8_t quality;
    uint32_t target = gb_color_bit(info->encoding) | GB_COLOR_TARGET_OPAQUE |
                      (v->surface->color ? 0u : GB_COLOR_TARGET_BYTE_SDR);
    if (!gb_gpu_select_encoding(info->format, target, &actual, &quality) ||
        actual != info->encoding)
        return -EINVAL;
    if (v->imports == SIZE_MAX)
        return -EOVERFLOW;
    r = gb_shell_require(s, GB_SHELL_DMABUF);
    if (r)
        return r;
    struct gb_dmabuf_import *i = calloc(1, sizeof(*i));
    if (!i)
        return -ENOMEM;
    r = credit(s, 56 + 32 * info->plane_count);
    if (r) {
        free(i);
        return r;
    }
    i->params = zwp_linux_dmabuf_v1_create_params(s->managers[DMABUF].proxy);
    if (!i->params) {
        free(i);
        return -ENOMEM;
    }
    i->width = info->width;
    i->encoding = info->encoding;
    i->height = info->height;
    i->view = v;
    i->state = -EINPROGRESS;
    if (zwp_linux_buffer_params_v1_add_listener(i->params, &gpu_params_listener, i))
        abort();
    if (s->managers[DMABUF].version >= 6) {
        dev_t sampler = info->sampler;
        struct wl_array device = {sizeof(sampler), sizeof(sampler), &sampler};
        zwp_linux_buffer_params_v1_set_sampling_device(i->params, &device);
    }
    for (uint32_t k = 0; k < info->plane_count; ++k)
        zwp_linux_buffer_params_v1_add(i->params, fd, k, info->planes[k].offset,
                                       info->planes[k].stride, (uint32_t)(info->modifier >> 32),
                                       (uint32_t)info->modifier);
    zwp_linux_buffer_params_v1_create(i->params, (int32_t)info->width, (int32_t)info->height,
                                      info->format, 0);
    ++v->imports;
    *out = i;
    return 0;
}
int gb_dmabuf_import_status(const struct gb_dmabuf_import *i)
{
    return i ? i->state : -EINVAL;
}
int gb_dmabuf_import_timeline(struct gb_dmabuf_import *i, bool acquire, int fd)
{
    if (!i || fd < 0)
        return -EINVAL;
    struct gb_shell *s = i->view->surface->shell;
    int r = owned(s);
    if (r)
        return r;
    if (i->state)
        return i->state;
    if (i->view->surface->status.closed || s->stopping)
        return -ESHUTDOWN;
    struct wp_linux_drm_syncobj_timeline_v1 **target = acquire ? &i->acquire : &i->release;
    if (*target)
        return -EALREADY;
    r = gb_shell_require(s, GB_SHELL_SYNCOBJ);
    if (r)
        return r;
    r = credit(s, 16);
    if (r)
        return r;
    *target = wp_linux_drm_syncobj_manager_v1_import_timeline(s->managers[SYNCOBJ].proxy, fd);
    return *target ? 0 : -ENOMEM;
}
static void gpu_output(void *data, struct wp_presentation_feedback *feedback,
                       struct wl_output *output)
{
    struct gb_dmabuf_import *i = data;
    if (feedback == i->receipt_proxy && i->sampled == i->point)
        i->receipt.output_reported = true;
    if (feedback == i->receipt_proxy && i->sampled == i->point &&
        output == i->view->surface->output->proxy)
        i->receipt.requested_output = true;
}
static void gpu_presented(void *data, struct wp_presentation_feedback *feedback, uint32_t hi,
                          uint32_t lo, uint32_t ns, uint32_t refresh, uint32_t shi, uint32_t slo,
                          uint32_t flags)
{
    struct gb_dmabuf_import *i = data;
    struct gb_surface *v = i->view->surface;
    if (i->view->stats.presented < UINT64_MAX)
        ++i->view->stats.presented;
    uint64_t secs = ((uint64_t)hi << 32) | lo;
    uint64_t seq = ((uint64_t)shi << 32) | slo;
    int st = ns < 1000000000 ? 0 : -EPROTO;
    if (i->sampled == i->point) {
        i->receipt.seconds = secs;
        i->receipt.nanoseconds = ns;
        i->receipt.refresh_ns = refresh;
        i->receipt.sequence = seq;
        i->receipt.flags = flags;
        i->receipt.status = st;
    }
    v->last_presentation =
        (struct gb_surface_presentation){.seconds = secs,
                                         .sequence = seq,
                                         .nanoseconds = ns,
                                         .refresh_ns = refresh,
                                         .flags = flags,
                                         .clock_id = v->shell->presentation_clock,
                                         .status = st};
    v->has_presentation = true;
    wp_presentation_feedback_destroy(feedback);
    i->receipt_proxy = nullptr;
    changed(v, GB_SURFACE_PRESENTATION);
}
static void gpu_discarded(void *data, struct wp_presentation_feedback *feedback)
{
    struct gb_dmabuf_import *i = data;
    struct gb_surface *v = i->view->surface;
    if (i->view->stats.discarded < UINT64_MAX)
        ++i->view->stats.discarded;
    if (i->sampled == i->point)
        i->receipt.status = -ENODATA;
    v->last_presentation = (struct gb_surface_presentation){
        .clock_id = v->shell->presentation_clock, .status = -ENODATA};
    v->has_presentation = true;
    wp_presentation_feedback_destroy(feedback);
    i->receipt_proxy = nullptr;
    changed(v, GB_SURFACE_PRESENTATION);
}
static const struct wp_presentation_feedback_listener gpu_receipt_listener = {
    gpu_output, gpu_presented, gpu_discarded};
static int gpu_released(void *, const struct gb_io_event *);
struct gb_gpu_display_stats gb_dmabuf_view_stats(const struct gb_dmabuf_view *v)
{
    return v ? v->stats : (struct gb_gpu_display_stats){};
}
static int gpu_arm_completion(struct gb_dmabuf_import *i)
{
    return gb_reactor_watch_counter(i->reactor, i->owner, i->source, 2, i, &i->watch);
}
int gb_dmabuf_import_completion(struct gb_dmabuf_import *i, struct gb_reactor *reactor,
                                uint64_t owner, int fd, void (*available)(void *), void *ctx)
{
    if (!i || !reactor || !owner || fd < 0)
        return -EINVAL;
    int r = owned(i->view->surface->shell);
    if (r)
        return r;
    if (i->state || i->reusable || i->committed || !i->acquire || !i->release)
        return -EINVAL;
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0)
        return -errno;
    if (!(flags & O_NONBLOCK))
        return -EINVAL;
    r = gb_reactor_source_duplicate(reactor, owner, fd, &i->source);
    if (r)
        return r;
    i->sink.accept = gpu_released;
    i->reactor = reactor;
    i->owner = owner;
    r = gpu_arm_completion(i);
    if (r) {
        int drop = gb_reactor_source_release(reactor, owner, i->source);
        i->source = 0;
        return drop ? drop : r;
    }
    i->available = available;
    i->available_ctx = ctx;
    i->reusable = true;
    return r;
}
bool gb_dmabuf_import_writable(const struct gb_dmabuf_import *i)
{
    return i && !i->state && i->reusable && !i->stopping && !i->abandoned && !i->quarantined &&
           !i->remaining && i->view->surface->render_import != i &&
           (!i->committed || i->receipt.released);
}
int gb_dmabuf_frame_begin(struct gb_dmabuf_import *i, uint64_t generation, struct gb_frame *frame)
{
    if (!i || !frame)
        return -EINVAL;
    struct gb_surface *v = i->view->surface;
    int r = owned(v->shell);
    if (r)
        return r;
    if (!v->proxy || v->status.closed)
        return -ESHUTDOWN;
    if (v->status.error)
        return v->status.error;
    if (!v->status.configured || !v->status.dirty || v->status.frame_pending ||
        v->status.rendering || !gb_dmabuf_import_writable(i))
        return -EAGAIN;
    if (i->width != v->status.geometry.pixel_width ||
        i->height != v->status.geometry.pixel_height ||
        generation != gb_gpu_capture_generation(i->view->capture))
        return -ESTALE;
    if (v->next_ticket == UINT64_MAX)
        return -EOVERFLOW;
    v->job = v->status.geometry;
    v->job.ticket = ++v->next_ticket;
    i->remaining = 2;
    i->check_credit = false;
    v->render_import = i;
    v->status.rendering = true;
    *frame = v->job;
    return 0;
}
void gb_dmabuf_import_check_credit(struct gb_dmabuf_import *i)
{
    if (i)
        i->check_credit = true;
}
bool gb_dmabuf_import_check_due(const struct gb_dmabuf_import *i, bool both)
{
    return i && i->committed && i->check_credit && !i->abandoned && !i->quarantined &&
           i->remaining <= (both ? 0u : 1u);
}
static void gpu_release_complete(struct gb_dmabuf_import *i)
{
    if (i->receipt.released)
        return;
    struct gb_surface *v = i->view->surface;
    i->receipt.released = true;
    --v->status.attached_buffers;
    if (v->status.releases == UINT64_MAX)
        v->status.error = -EOVERFLOW;
    else
        ++v->status.releases;
    if (i->available)
        i->available(i->available_ctx);
    changed(v, GB_SURFACE_BUFFER_RELEASED | (i->check_credit ? GB_SURFACE_MAINTENANCE : 0));
}
static void gpu_implicit_released(void *data, struct wl_buffer *proxy)
{
    (void)proxy;
    struct gb_dmabuf_import *i = data;
    if (!i->committed || i->receipt.released) {
        i->view->surface->status.error = -EPROTO;
        changed(i->view->surface, GB_SURFACE_MAINTENANCE);
        return;
    }
    gpu_release_complete(i);
}
static const struct wl_buffer_listener gpu_implicit_buffer_listener = {
    .release = gpu_implicit_released,
};
int gb_dmabuf_wallpaper_import_arm_implicit(struct gb_dmabuf_import *i, void (*available)(void *),
                                            void *ctx)
{
    if (!i)
        return -EINVAL;
    int r = owned(i->view->surface->shell);
    if (r)
        return r;
    if (i->state || i->reusable || i->committed || !i->buffer || i->view->sync)
        return -EINVAL;
    if (wl_buffer_add_listener(i->buffer, &gpu_implicit_buffer_listener, i))
        abort();
    i->implicit_sync = true;
    i->available = available;
    i->available_ctx = ctx;
    i->reusable = true;
    return 0;
}
static int gpu_witness_ready(void *data, const struct gb_io_event *e)
{
    struct gpu_release_witness *w = data;
    struct gb_dmabuf_import *i = w->image;
    if (e->owner != i->owner || e->ticket != w->watch || e->flags || i->witness != w ||
        !i->committed || i->point != w->point)
        return -ESTALE;
    int r = gb_reactor_retire(i->reactor, i->owner, e->ticket);
    if (r)
        return r;
    int fd;
    r = gb_reactor_source_take(i->reactor, i->owner, w->source, &fd);
    if (r)
        return r;
    uint64_t count = 0;
    ssize_t n;
    do {
        n = read(fd, &count, sizeof(count));
    } while (n < 0 && errno == EINTR);
    r = e->result == POLLIN && n == sizeof(count) && count == 1 ? 0 : -EIO;
    close(fd);
    free(w);
    i->witness = nullptr;
    if (!r) {
        i->abandoned = true;
        i->remaining = 0;
        gpu_release_complete(i);
    } else
        fprintf(stderr, "gaybar: compositor release witness failed for point %llu (%d)\n",
                (unsigned long long)i->point, r);
    changed(i->view->surface, GB_SURFACE_MAINTENANCE);
    return 0;
}
bool gb_dmabuf_import_needs_loss_release(const struct gb_dmabuf_import *i)
{
    return i && i->reusable && i->committed && !i->receipt.released && !i->witness;
}
int gb_dmabuf_import_loss_release(struct gb_dmabuf_import *i, uint64_t point, int fd)
{
    if (!i || fd < 0)
        return -EINVAL;
    int r = owned(i->view->surface->shell);
    if (r || !point || !i->reusable || !i->committed || point != i->point)
        return r ? r : -ESTALE;
    if (i->receipt.released || i->witness) {
        i->quarantined = true;
        return 0;
    }
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0 || !(flags & O_NONBLOCK))
        return flags < 0 ? -errno : -EINVAL;
    struct gpu_release_witness *w = calloc(1, sizeof(*w));
    if (!w)
        return -ENOMEM;
    *w = (struct gpu_release_witness){.sink = {gpu_witness_ready}, .image = i, .point = point};
    r = gb_reactor_source_duplicate(i->reactor, i->owner, fd, &w->source);
    if (!r)
        r = gb_reactor_watch(i->reactor, i->owner, w->source, POLLIN, false, w, &w->watch);
    if (r) {
        if (w->source) {
            int cleanup = gb_reactor_source_release(i->reactor, i->owner, w->source);
            if (cleanup)
                r = cleanup;
        }
        free(w);
    } else {
        i->quarantined = true;
        i->witness = w;
    }
    return r;
}
static int gpu_released(void *data, const struct gb_io_event *e)
{
    struct gb_dmabuf_import *i = data;
    if (e->owner != i->owner)
        return -ESTALE;
    bool terminal = !(e->flags & IORING_CQE_F_MORE);
    if (i->cancel && e->ticket == i->cancel) {
        if (!terminal || (e->result && e->result != -ENOENT && e->result != -EALREADY))
            return -EPROTO;
        int r = gb_reactor_retire(i->reactor, i->owner, i->cancel);
        if (r)
            return r;
        i->cancel = 0;
        changed(i->view->surface, GB_SURFACE_MAINTENANCE);
        return 0;
    }
    if (!i->watch || e->ticket != i->watch)
        return -ESTALE;
    int r = 0;
    if (terminal) {
        r = gb_reactor_retire(i->reactor, i->owner, i->watch);
        if (r)
            return r;
        i->watch = 0;
    }
    if (i->reusable) {
        if (i->stopping || i->abandoned) {
            if (terminal)
                changed(i->view->surface, GB_SURFACE_MAINTENANCE);
            return 0;
        }
        if (e->result < 0 && !(terminal && e->result == -ENOBUFS))
            return e->result;
        if (terminal && (r = gpu_arm_completion(i)))
            return r;
        if (e->result == -ENOBUFS)
            return 0;
        if (e->result <= 0 || (unsigned)e->result > i->remaining)
            return -EPROTO;
        i->remaining -= (unsigned)e->result;
        if (i->remaining) {
            if (i->committed && i->check_credit)
                changed(i->view->surface, GB_SURFACE_MAINTENANCE);
            return 0;
        }
        if (i->view->surface->render_import == i || i->reserved || !i->committed)
            return -EPROTO;
    } else {
        if (!terminal || !i->committed)
            return -EPROTO;
        int fd;
        r = gb_reactor_source_take(i->reactor, i->owner, i->source, &fd);
        if (r)
            return r;
        i->source = 0;
        uint64_t count = 0;
        if (e->result == POLLIN) {
            ssize_t n;
            do {
                n = read(fd, &count, sizeof(count));
            } while (n < 0 && errno == EINTR);
            if (n < 0)
                r = -errno;
            else if (n != sizeof(count) || count != 1)
                r = -EPROTO;
        } else
            r = e->result < 0 ? e->result : -EIO;
        (void)close(fd);
        if (r)
            return r;
    }
    gpu_release_complete(i);
    return 0;
}
static int gpu_commit(struct gb_dmabuf_import *i, const struct gb_frame *frame, uint64_t generation,
                      uint64_t acquire_point, uint64_t release_point, struct gb_reactor *reactor,
                      uint64_t owner, int fd, struct gb_text_target text,
                      struct gb_cursor_rect base, struct gb_bytes positions,
                      const struct gb_damage *requested)
{
    if (!i || !frame || !generation || !reactor || !owner || (!i->reusable && fd < 0) ||
        !acquire_point || !release_point)
        return -EINVAL;
    struct gb_surface *v = i->view->surface;
    struct gb_shell *s = v->shell;
    int r = owned(s);
    if (r)
        return r;
    if (i->committed && (!i->reusable || !i->receipt.released || release_point <= i->point))
        return -EALREADY;
    if (i->state)
        return i->state;
    if (!i->acquire || !i->release)
        return -EINVAL;
    if (!v->proxy || v->status.closed || !v->status.configured || v->status.error ||
        frame->geometry != v->status.geometry.geometry ||
        frame->width != v->status.geometry.width || frame->height != v->status.geometry.height ||
        frame->pixel_width != i->width || frame->pixel_height != i->height ||
        i->width != v->status.geometry.pixel_width ||
        i->height != v->status.geometry.pixel_height ||
        frame->content < v->status.committed_content ||
        frame->content > v->status.geometry.content ||
        generation != gb_gpu_capture_generation(i->view->capture))
        return -ESTALE;
    gb_shell_request_gpu(s, true);
    r = gb_shell_require(s, GB_SHELL_PRESENTATION);
    if (r)
        return r;
    if (v->status.frame_pending || !s->clock_known)
        return -EAGAIN;
    if (v->status.commits == UINT64_MAX || v->status.frames == UINT64_MAX ||
        v->status.attached_buffers == UINT32_MAX)
        return -EOVERFLOW;
    struct gb_damage damage;
    int color_bytes = color_request_bytes(v, i->encoding);
    if (color_bytes < 0)
        return color_bytes;
    if (v->color && v->applied_encoding != i->encoding)
        requested = nullptr;
    r = reserve_damage(v, frame, requested, 56 + (uint32_t)color_bytes, &damage);
    if (r)
        return r;
    if (!i->reusable) {
        int flags = fcntl(fd, F_GETFL);
        if (flags < 0)
            return -errno;
        if (!(flags & O_NONBLOCK))
            return -EINVAL;
        r = gb_reactor_source_duplicate(reactor, owner, fd, &i->source);
        if (r)
            return r;
    }
    /* No fallible marshalling after admitting the kernel watch. None of the
     * preparatory feedback or region requests attaches memory or sets a timeline point. */
    bool sample = !i->receipt_proxy;
    struct wp_presentation_feedback *receipt =
        sample ? wp_presentation_feedback(s->managers[PRESENTATION].proxy, v->proxy) : nullptr;
    struct wl_callback *callback = (!sample || receipt) ? wl_surface_frame(v->proxy) : nullptr;
    if (!callback)
        r = -ENOMEM;
    struct prepared_regions prep = {};
    if (!r)
        r = prepare_surface_regions(v, &prep);
    i->sink.accept = gpu_released;
    i->owner = owner;
    i->reactor = reactor;
    if (!r)
        r = i->reusable ? 0
                        : gb_reactor_watch(reactor, owner, i->source, POLLIN, false, i, &i->watch);
    if (r) {
        destroy_prepared_regions(&prep);
        if (receipt)
            wp_presentation_feedback_destroy(receipt);
        if (callback)
            wl_callback_destroy(callback);
        if (!i->reusable) {
            int dropped = gb_reactor_source_release(reactor, owner, i->source);
            i->source = 0;
            if (dropped)
                return dropped;
        }
        return r;
    }
    i->point = release_point;
    i->receipt = (struct gb_gpu_presentation){.status = sample ? -EINPROGRESS : -ENOMSG,
                                              .clock_id = s->presentation_clock};
    if (receipt) {
        i->receipt_proxy = receipt;
        i->sampled = release_point;
        if (wp_presentation_feedback_add_listener(receipt, &gpu_receipt_listener, i))
            abort();
    } else if (i->view->stats.unsampled < UINT64_MAX)
        ++i->view->stats.unsampled;
    if (wl_callback_add_listener(callback, &frame_listener, v))
        abort();
    apply_frame_geometry_prepared(v, frame, &prep);
    if (v->text_input)
        ime_frame_rects(v, text, base, positions);
    wp_linux_drm_syncobj_surface_v1_set_acquire_point(
        i->view->sync, i->acquire, (uint32_t)(acquire_point >> 32), (uint32_t)acquire_point);
    wp_linux_drm_syncobj_surface_v1_set_release_point(
        i->view->sync, i->release, (uint32_t)(release_point >> 32), (uint32_t)release_point);
    color_apply(v, i->encoding);
    wl_surface_attach(v->proxy, i->buffer, 0, 0);
    apply_damage(v, frame, &damage);
    wl_surface_commit(v->proxy);
    i->committed = true;
    v->frame_callback = callback;
    v->status.frame_pending = true;
    ++v->status.attached_buffers;
    ++v->status.commits;
    v->status.committed_content = frame->content;
    v->committed_geometry = frame->geometry;
    v->status.dirty = frame->content != v->status.geometry.content;
    if (!i->reusable)
        changed(v, GB_SURFACE_READY);
    return 0;
}
int gb_dmabuf_import_present(struct gb_dmabuf_import *i, const struct gb_frame *frame,
                             uint64_t generation, uint64_t acquire, uint64_t release,
                             struct gb_reactor *r, uint64_t owner, int fd)
{
    if (!i || i->reusable || i->view->surface->status.rendering)
        return -EINVAL;
    return gpu_commit(i, frame, generation, acquire, release, r, owner, fd,
                      (struct gb_text_target){}, (struct gb_cursor_rect){}, (struct gb_bytes){},
                      nullptr);
}
int gb_dmabuf_frame_finish(struct gb_dmabuf_import *i, const struct gb_frame *frame,
                           uint64_t generation, uint64_t point, int outcome,
                           struct gb_text_target text, struct gb_cursor_rect base,
                           struct gb_bytes positions, const struct gb_damage *damage)
{
    if (!i || !frame || !i->reusable || outcome > 0 || !gb_cursor_rect_valid(base) ||
        positions.length % 24 || (positions.length && !positions.data))
        return -EINVAL;
    struct gb_surface *v = i->view->surface;
    int r = owned(v->shell);
    if (r)
        return r;
    if (v->render_import != i || !v->status.rendering || !same_frame(frame, &v->job))
        return -ESTALE;
    if (v->shell->input && v->shell->input->capturing)
        return -EDEADLK;
    if (!outcome && !live_glass_ready(v, frame))
        outcome = -ENOTSUP;
    r = outcome ? outcome
                : gpu_commit(i, frame, generation, point, point, i->reactor, i->owner, -1, text,
                             base, positions, damage);
    if (r != -EAGAIN || outcome) {
        if (r) {
            i->abandoned = point != 0 || i->remaining != 2;
            i->remaining = 0;
        }
        v->render_import = nullptr;
        v->status.rendering = false;
        changed(v, r ? GB_SURFACE_MAINTENANCE | GB_SURFACE_READY : GB_SURFACE_READY);
    }
    return r;
}
int gb_dmabuf_wallpaper_begin(struct gb_dmabuf_import *i)
{
    if (!i || !i->reusable)
        return -EINVAL;
    int r = owned(i->view->surface->shell);
    if (r)
        return r;
    if (!gb_dmabuf_import_writable(i))
        return -EALREADY;
    if (i->view->sync) {
        if (!i->acquire || !i->release)
            return -EINVAL;
        i->remaining = 2;
        i->reserved = true;
    }
    return 0;
}
void gb_dmabuf_wallpaper_cancel(struct gb_dmabuf_import *i)
{
    if (!i || !i->reserved)
        return;
    i->reserved = false;
    i->remaining = 0;
}
int gb_dmabuf_wallpaper_commit(struct gb_dmabuf_import *i, const struct gb_frame *frame,
                               uint64_t generation, uint64_t acquire_point, uint64_t release_point,
                               bool request_frame, const struct gb_damage *requested)
{
    if (!i || !frame || !generation || !i->reusable)
        return -EINVAL;
    struct gb_surface *v = i->view->surface;
    struct gb_shell *s = v->shell;
    int r = owned(s);
    if (r)
        return r;
    if (i->state)
        return i->state;
    if (i->reserved) {
        if (i->stopping || i->abandoned || i->quarantined || !i->remaining ||
            v->render_import == i || (i->committed && !i->receipt.released))
            return -EALREADY;
    } else if (!gb_dmabuf_import_writable(i)) {
        return -EALREADY;
    }
    bool explicit_sync = i->view->sync != nullptr;
    if (explicit_sync) {
        if (!i->acquire || !i->release || !acquire_point || !release_point ||
            (i->committed && release_point <= i->point))
            return -EINVAL;
    } else if (!i->implicit_sync) {
        return -EINVAL;
    }
    if (!v->proxy || v->status.closed || !v->status.configured || v->status.error ||
        frame->geometry != v->status.geometry.geometry ||
        frame->width != v->status.geometry.width || frame->height != v->status.geometry.height ||
        frame->pixel_width != i->width || frame->pixel_height != i->height ||
        i->width != v->status.geometry.pixel_width ||
        i->height != v->status.geometry.pixel_height ||
        frame->content < v->status.committed_content ||
        frame->content > v->status.geometry.content ||
        generation != gb_gpu_capture_generation(i->view->capture))
        return -ESTALE;
    if (v->status.frame_pending)
        return -EAGAIN;
    if (v->status.commits == UINT64_MAX || v->status.frames == UINT64_MAX ||
        v->status.attached_buffers == UINT32_MAX)
        return -EOVERFLOW;
    struct gb_damage damage;
    int color_bytes = color_request_bytes(v, i->encoding);
    if (color_bytes < 0)
        return color_bytes;
    if (v->color && v->applied_encoding != i->encoding)
        requested = nullptr;
    r = reserve_damage(v, frame, requested, 56u + (uint32_t)color_bytes, &damage);
    if (r)
        return r;
    struct wl_callback *callback = nullptr;
    if (request_frame) {
        callback = wl_surface_frame(v->proxy);
        if (!callback)
            return -ENOMEM;
    }
    struct prepared_regions prep = {};
    r = prepare_surface_regions(v, &prep);
    if (r) {
        if (callback)
            wl_callback_destroy(callback);
        return r;
    }
    if (callback && wl_callback_add_listener(callback, &frame_listener, v))
        abort();
    apply_frame_geometry_prepared(v, frame, &prep);
    if (explicit_sync) {
        if (!i->reserved)
            i->remaining = 2;
        i->reserved = false;
        i->point = release_point;
        wp_linux_drm_syncobj_surface_v1_set_acquire_point(
            i->view->sync, i->acquire, (uint32_t)(acquire_point >> 32), (uint32_t)acquire_point);
        wp_linux_drm_syncobj_surface_v1_set_release_point(
            i->view->sync, i->release, (uint32_t)(release_point >> 32), (uint32_t)release_point);
    }
    color_apply(v, i->encoding);
    wl_surface_attach(v->proxy, i->buffer, 0, 0);
    apply_damage(v, frame, &damage);
    wl_surface_commit(v->proxy);
    i->committed = true;
    i->receipt = (struct gb_gpu_presentation){.status = -ENOMSG};
    if (callback) {
        v->frame_callback = callback;
        v->status.frame_pending = true;
    }
    ++v->status.attached_buffers;
    ++v->status.commits;
    v->status.committed_content = frame->content;
    v->committed_geometry = frame->geometry;
    v->status.dirty = frame->content != v->status.geometry.content;
    changed(v, GB_SURFACE_READY);
    return 0;
}
int gb_dmabuf_import_receipt(const struct gb_dmabuf_import *i, struct gb_gpu_presentation *out)
{
    if (!i || !out)
        return -EINVAL;
    int r = owned(i->view->surface->shell);
    if (r)
        return r;
    if (!i->committed)
        return -ENOENT;
    *out = i->receipt;
    return 0;
}
int gb_dmabuf_import_destroy(struct gb_dmabuf_import **owner)
{
    if (!owner)
        return -EINVAL;
    struct gb_dmabuf_import *i = *owner;
    if (!i)
        return 0;
    int r = owned(i->view->surface->shell);
    if (r)
        return r;
    if (i->witness || i->view->surface->render_import == i || i->state == -EINPROGRESS ||
        (i->committed && !i->receipt.released))
        return -EBUSY;
    if (i->reusable) {
        i->stopping = true;
        if (i->watch && !i->cancel_sent) {
            r = gb_reactor_cancel(i->reactor, i->owner, i->watch, i, &i->cancel);
            if (r)
                return r;
            i->cancel_sent = true;
        }
        if (i->watch || i->cancel)
            return -EBUSY;
    } else if (i->watch)
        return -EBUSY;
    r = credit(i->view->surface->shell, 8u * (1u + !!i->buffer + !!i->acquire + !!i->release));
    if (r)
        return r;
    if (i->source) {
        r = gb_reactor_source_release(i->reactor, i->owner, i->source);
        if (r)
            return r;
        i->source = 0;
    }
    if (i->receipt_proxy) {
        wp_presentation_feedback_destroy(i->receipt_proxy);
        if (i->view->stats.abandoned < UINT64_MAX)
            ++i->view->stats.abandoned;
    }
    if (i->buffer)
        wl_buffer_destroy(i->buffer);
    if (i->acquire)
        wp_linux_drm_syncobj_timeline_v1_destroy(i->acquire);
    if (i->release)
        wp_linux_drm_syncobj_timeline_v1_destroy(i->release);
    zwp_linux_buffer_params_v1_destroy(i->params);
    --i->view->imports;
    free(i);
    *owner = nullptr;
    return 0;
}
