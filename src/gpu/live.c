#include "live.h"
#include "color_format.h"
#include "nodes.h"
#include "points.h"
#include "records.h"
#include "render/arena_fd.h"
#include "render/canvas.h"
#include "render/visual.h"
#include "repaint.h"
#include <errno.h>
#include <freebsd/tree.h>
#include <stdlib.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

struct surface {
    RB_ENTRY(surface) link;
    uint64_t id, generation, writing, slots;
    struct gb_gpu_feedback *feedback;
    struct gb_repaint_policy *policy;
};
struct slot {
    RB_ENTRY(slot) link;
    uint64_t id, refused;
    struct surface *surface;
    struct gb_vk_plan *plan;
    struct gb_vk_image *image;
    struct gb_gpu_points points;
    struct gb_repaint_choice trial;
    uint64_t started, published;
    int producer, previous;
    bool timelines_bound, confirmed, failed;
};
struct gb_gpu_live {
    struct gb_gpu_feedback *metadata;
    struct gb_vk_inventory *cards;
    struct gb_renderer *renderer;
    struct gb_render_service *service;
    RB_HEAD(gpu_surfaces, surface) surfaces;
    RB_HEAD(gpu_slots, slot) slots;
    uint64_t image_limit, allocated, workspace, upload_limit;
    uint64_t bad_slot, bad_point;
    size_t policy_bytes;
    struct gb_gpu_repaint_metrics repaint;
    int candidate_fd, raster_fd;
    uint64_t raster_bytes;
};
static int surface_order(const struct surface *a, const struct surface *b)
{
    return (a->id > b->id) - (a->id < b->id);
}
static int slot_order(const struct slot *a, const struct slot *b)
{
    return (a->id > b->id) - (a->id < b->id);
}
RB_GENERATE_STATIC(gpu_surfaces, surface, link, surface_order)
RB_GENERATE_STATIC(gpu_slots, slot, link, slot_order)
static uint64_t monotonic_ns(void)
{
    struct timespec t;
    return clock_gettime(CLOCK_MONOTONIC, &t)
               ? 0
               : (uint64_t)t.tv_sec * UINT64_C(1000000000) + (uint64_t)t.tv_nsec;
}
static void finish_trial(struct gb_gpu_live *g, struct slot *s, bool collect, uint64_t end)
{
    if (!s->trial.token)
        return;
    if (end >= s->started && end < s->published)
        end = s->published;
    uint64_t elapsed = end > s->started ? end - s->started : 0;
    gb_repaint_finish(s->surface->policy, s->trial, elapsed, collect && !elapsed);
    g->repaint.samples += elapsed != 0;
    g->repaint.unavailable += collect && !elapsed;
    s->trial = (struct gb_repaint_choice){};
}
static void release_candidate(struct gb_gpu_live *g, struct slot *s)
{
    finish_trial(g, s, false, 0);
    if (s->producer >= 0)
        close(s->producer);
    if (s->previous >= 0)
        close(s->previous);
    s->producer = s->previous = -1;
    s->timelines_bound = s->confirmed = false;
    if (s->image) {
        g->allocated -= gb_vk_image_info(s->image)->allocation_bytes;
        gb_vk_image_destroy(&s->image);
    }
    gb_gpu_points_close(&s->points);
}
static void remove_slot(struct gb_gpu_live *g, struct slot *s)
{
    RB_REMOVE(gpu_slots, &g->slots, s);
    --s->surface->slots;
    release_candidate(g, s);
    gb_vk_plan_destroy(&s->plan);
    gb_gpu_feedback_free(g->metadata, s, sizeof(*s));
}
static void remove_surface(struct gb_gpu_live *g, struct surface *v)
{
    if (v->policy) {
        g->policy_bytes -= sizeof(*v->policy);
        free(v->policy);
        gb_vk_inventory_cache_limit(g->cards, (size_t)g->upload_limit - g->policy_bytes);
    }
    RB_REMOVE(gpu_surfaces, &g->surfaces, v);
    gb_gpu_feedback_destroy(&v->feedback);
    gb_gpu_feedback_free(g->metadata, v, sizeof(*v));
}
struct drawing {
    struct gb_renderer *renderer;
    const struct gb_text_geometry *target;
    const struct gb_paint_frame *frame;
    uint32_t *unresolved;
    struct gb_render_composition *ime;
    const struct gb_visual *visual;
};
static int draw(void *context, const struct gb_canvas *canvas)
{
    struct drawing *d = context;
    if (d->visual)
        return gb_visual_draw(d->renderer, canvas, d->visual, canvas->damage);
    return gb_renderer_draw_scene(d->renderer, canvas, d->target, d->frame, d->unresolved, d->ime);
}
static int producer_status(struct gb_gpu_live *g, struct slot *s)
{
    uint64_t completed = 0;
    int r = 0;
    if (s->producer >= 0)
        r = gb_gpu_sync_status(s->producer, s->trial.token ? &completed : nullptr);
    else if (s->timelines_bound && !s->confirmed)
        r = gb_gpu_points_acquire_status(&s->points, s->trial.token ? &completed : nullptr);
    if (!r) {
        if (s->producer >= 0)
            close(s->producer);
        s->producer = -1;
        if (!s->confirmed) {
            s->confirmed = true;
            gb_vk_image_confirmed(s->image);
        }
        finish_trial(g, s, true, completed);
    }
    return r;
}
static int resolve(void *owner, uint64_t id, const struct gb_text_geometry *target, uint64_t seq,
                   struct gb_render_gpu_origin *destination)
{
    struct gb_gpu_live *g = owner;
    struct slot key = {.id = id}, *s = RB_FIND(gpu_slots, &g->slots, &key);
    if (!s || s->surface->id != target->identity || !s->image || s->failed || s->points.event < 0 ||
        seq <= s->points.point)
        return -ESTALE;
    const struct gb_gpu_image_info *info = gb_vk_image_info(s->image);
    if (gb_vk_image_lost(s->image))
        return -EOWNERDEAD;
    if (target->pixel_width != info->width || target->pixel_height != info->height)
        return -ESTALE;
    enum gb_gpu_samples samples;
    bool opaque;
    if (!gb_gpu_format_class(info->format, &samples, &opaque) ||
        (opaque && (target->background >> 24) != 255))
        return -EINVAL;
    int r = gb_gpu_points_ready(&s->points);
    if (!r) {
        if (s->points.point) {
            if (s->timelines_bound) {
                if (s->producer >= 0)
                    r = producer_status(g, s);
                else if (!s->confirmed) {
                    s->confirmed = true;
                    gb_vk_image_confirmed(s->image);
                }
            } else {
                r = producer_status(g, s);
                if (!r && s->previous < 0)
                    r = gb_gpu_points_previous(&s->points, &s->previous);
                if (!r)
                    r = gb_gpu_sync_status(s->previous, nullptr);
            }
            if (r) {
                s->failed = true;
                g->bad_slot = s->id;
                g->bad_point = s->points.point;
                return r < 0 ? r : -EIO;
            }
        }
        *destination = (struct gb_render_gpu_origin){.slot = s,
                                                     .previous = s->points.point,
                                                     .device = info->renderer,
                                                     .modifier = info->modifier,
                                                     .device_epoch = info->device_epoch,
                                                     .format = info->format,
                                                     .encoding = info->encoding};
    }
    return r;
}
static struct gb_repaint_choice choose_repaint(struct gb_gpu_live *g, struct slot *s,
                                               const struct gb_paint_frame *paint,
                                               const struct gb_render_patch *patch)
{
    if (patch->repair.count == GB_DAMAGE_FULL || patch->change.count == GB_DAMAGE_FULL)
        return (struct gb_repaint_choice){.mode = GB_REDRAW_PRESENT_FULL};
    struct surface *v = s->surface;
    if (!v->policy && sizeof(*v->policy) <= g->upload_limit - g->policy_bytes) {
        v->policy = calloc(1, sizeof(*v->policy));
        if (v->policy) {
            g->policy_bytes += sizeof(*v->policy);
            gb_vk_inventory_cache_limit(g->cards, (size_t)g->upload_limit - g->policy_bytes);
        }
    }
    const struct gb_gpu_image_info *i = gb_vk_image_info(s->image);
    struct gb_repaint_domain domain = {i->renderer, i->modifier, i->format,
                                       i->width,    i->height,   i->encoding};
    return gb_repaint_choose(v->policy, domain, patch->sequence, gb_paint_frame_counts(paint).draws,
                             gb_damage_pixels(&patch->repair, i->width, i->height),
                             !patch->change.count);
}
static int paint(void *owner, void *destination, struct gb_renderer *renderer,
                 const struct gb_text_geometry *target, const struct gb_paint_frame *frame,
                 uint64_t seq, uint32_t *unresolved, struct gb_render_composition *ime,
                 struct gb_render_patch *patch)
{
    struct gb_gpu_live *g = owner;
    struct slot *s = destination;
    int previous = s->previous, sync = -1;
    s->previous = -1;
    if (patch->visual && !patch->repair.count) {
        if (previous >= 0)
            close(previous);
        patch->painted_pixels = patch->copied_pixels = 0;
        int result = gb_gpu_points_publish(&s->points, -1, seq, true);
        if (!result)
            s->confirmed = true;
        else
            s->failed = true;
        return result;
    }
    int r;
    struct gb_repaint_choice choice = {};
    uint64_t start = 0;
    if (patch->visual && patch->mode == GB_REDRAW_ADAPTIVE) {
        choice = choose_repaint(g, s, frame, patch);
        patch->mode = choice.mode;
        g->repaint.rects += choice.mode == GB_REDRAW_DRAW_RECTS;
        g->repaint.full += choice.mode == GB_REDRAW_PRESENT_FULL;
        if (choice.token)
            start = monotonic_ns();
    }
    struct drawing job = {renderer, target, frame, unresolved, ime, patch->visual};
    gb_vk_image_set_subpixel(s->image, gb_renderer_subpixel(renderer));
    if (s->timelines_bound) {
        if (previous >= 0)
            close(previous);
        r = gb_vk_image_render_timeline(s->image, g->workspace, s->points.point, seq, draw, &job,
                                        patch, choice.token ? &sync : nullptr);
        if (!r) {
            s->confirmed = false;
            r = gb_gpu_points_arm_timeline(&s->points, seq, true);
        }
    } else {
        r = gb_vk_image_render_patch(s->image, g->workspace, s->points.point != 0, previous, draw,
                                     &job, patch, &sync);
        if (previous >= 0)
            close(previous);
        if (!r) {
            s->confirmed = false;
            r = gb_gpu_points_publish(&s->points, sync, seq, true);
        }
    }
    if (choice.token) {
        if (!r && start && sync >= 0) {
            s->trial = choice;
            s->started = start;
            s->published = monotonic_ns();
        } else {
            uint64_t end = !r && start ? monotonic_ns() : 0;
            uint64_t elapsed = end > start ? end - start : 0;
            gb_repaint_finish(s->surface->policy, choice, elapsed, !r && !elapsed);
            g->repaint.samples += elapsed != 0;
            g->repaint.unavailable += !r && !elapsed;
        }
    }
    if (!r)
        s->producer = sync;
    else if (sync >= 0)
        close(sync);
    if (r)
        s->failed = true;
    return r;
}
struct gb_gpu_repaint_metrics gb_gpu_live_repaint_metrics(const struct gb_gpu_live *g)
{
    return g->repaint;
}
void gb_gpu_live_damage_mode(struct gb_gpu_live *g, uint32_t mode)
{
    gb_render_service_damage_mode(g->service, mode);
}
void gb_gpu_live_set_time(struct gb_gpu_live *g, uint64_t monotonic_ns)
{
    if (g)
        gb_render_service_set_time(g->service, monotonic_ns);
}
void gb_gpu_live_set_subpixel(struct gb_gpu_live *g, uint32_t subpixel)
{
    if (g)
        gb_render_service_set_subpixel(g->service, subpixel);
}
bool gb_gpu_live_animating(const struct gb_gpu_live *g, uint64_t scene)
{
    return g && gb_render_service_animating(g->service, scene);
}
void gb_gpu_live_reply_limit(struct gb_gpu_live *g, uint32_t bytes)
{
    gb_render_service_reply_limit(g->service, bytes);
}
bool gb_gpu_live_take_loss(struct gb_gpu_live *g, struct gb_gpu_loss *out)
{
    return g && gb_vk_inventory_take_loss(g->cards, out);
}
struct gb_render_damage_metrics gb_gpu_live_damage_metrics(const struct gb_gpu_live *g)
{
    return gb_render_service_damage_metrics(g->service);
}
int gb_gpu_live_create(struct gb_gpu_live **out, const struct gb_native_limits *limits,
                       uint32_t reply_limit)
{
    if (!out || !limits || !limits->image_bytes || limits->workspace_bytes > SIZE_MAX ||
        limits->scene_bytes > SIZE_MAX)
        return -EINVAL;
    struct gb_gpu_live *g = calloc(1, sizeof(*g));
    if (!g)
        return -ENOMEM;
    g->image_limit = limits->image_bytes;
    g->upload_limit = limits->resource_bytes;
    g->workspace = limits->workspace_bytes;
    g->candidate_fd = -1;
    g->raster_fd = -1;
    int r = gb_gpu_feedback_create(&g->metadata, (size_t)limits->scene_bytes);
    if (!r)
        r = gb_renderer_create(&g->renderer, limits->resource_bytes);
    if (!r)
        r = gb_render_service_create(&g->service, g->renderer, (size_t)limits->scene_bytes,
                                     (size_t)limits->workspace_bytes);
    if (r) {
        gb_gpu_live_destroy(g);
        return r;
    }
    gb_render_service_reply_limit(g->service, reply_limit);
    gb_render_service_gpu_target(g->service, (struct gb_render_gpu_target){g, resolve, paint});
    *out = g;
    return 0;
}
struct gb_gpu_cache_metrics gb_gpu_live_metrics(const struct gb_gpu_live *g)
{
    return gb_vk_inventory_cache_metrics(g->cards);
}
void gb_gpu_live_destroy(struct gb_gpu_live *g)
{
    if (!g)
        return;
    if (g->raster_fd >= 0)
        close(g->raster_fd);
    if (g->candidate_fd >= 0)
        close(g->candidate_fd);
    struct slot *s;
    while ((s = RB_MIN(gpu_slots, &g->slots)))
        remove_slot(g, s);
    struct surface *v;
    while ((v = RB_MIN(gpu_surfaces, &g->surfaces)))
        remove_surface(g, v);
    gb_render_service_destroy(g->service);
    gb_renderer_destroy(g->renderer);
    gb_vk_inventory_destroy(&g->cards);
    gb_gpu_feedback_destroy(&g->metadata);
    free(g);
}
static int upload(struct gb_gpu_live *g, struct surface **vp, uint64_t id, uint64_t gen,
                  const uint8_t *p, uint32_t n, int *fd)
{
    if (n < GB_GPU_PACKET_HEADER || !gen || gb_get_u32(p) != GB_GPU_RECORDS)
        return -EPROTO;
    struct surface *v = *vp;
    uint32_t flags = gb_get_u32(p + 4);
    if (flags & GB_GPU_FIRST) {
        if (!v) {
            void *m;
            int r = gb_gpu_feedback_storage(g->metadata, sizeof(*v), &m);
            if (r)
                return r;
            v = m;
            *v = (struct surface){.id = id};
            r = gb_gpu_feedback_sibling(&v->feedback, g->metadata);
            if (r) {
                gb_gpu_feedback_free(g->metadata, v, sizeof(*v));
                return r;
            }
            RB_INSERT(gpu_surfaces, &g->surfaces, v);
            *vp = v;
        }
        if (gen <= v->generation || (v->writing && gen < v->writing))
            return -ESTALE;
        gb_gpu_feedback_restart(v->feedback);
        v->writing = gen;
    }
    if (!v || gen != v->writing)
        return -ESTALE;
    int r = gb_gpu_records(v->feedback, p, n, fd);
    if (!r && (flags & GB_GPU_LAST)) {
        r = gb_gpu_feedback_done(v->feedback, nullptr);
        if (!r)
            v->generation = gen;
        v->writing = 0;
    }
    if (r)
        v->writing = 0;
    return r;
}
static int candidate(struct gb_gpu_live *g, struct slot *s, struct gb_gpu_reply *reply, int *out)
{
    int r;
    for (;;) {
        gb_vk_plan_budget(s->plan, g->image_limit - g->allocated);
        int fd = -1;
        r = gb_vk_plan_next(s->plan, &s->image, &fd);
        reply->attempts = gb_vk_plan_stats(s->plan);
        reply->attempts.rejected = s->refused;
        if (r <= 0) {
            if (r == -EAGAIN)
                reply->retry_at = gb_vk_plan_retry_at(s->plan);
            uint64_t needed = gb_vk_plan_needed(s->plan);
            reply->image.allocation_bytes = needed;
            return r                                    ? r
                   : needed && needed <= g->image_limit ? -ENOBUFS
                   : needed                             ? -ENOSPC
                                                        : -ENOTSUP;
        }
        const struct gb_gpu_image_info *info = gb_vk_image_info(s->image);
        g->allocated += info->allocation_bytes;
        r = gb_vk_image_prepare(s->image, g->workspace);
        if (!r)
            r = gb_gpu_points_open(&s->points, info->renderer);
        if (!r) {
            int acq_fd = -1, rel_fd = -1;
            int br = gb_gpu_points_export(&s->points, true, &acq_fd);
            if (!br)
                br = gb_gpu_points_export(&s->points, false, &rel_fd);
            if (!br)
                br = gb_vk_image_bind_timelines(s->image, acq_fd, rel_fd);
            if (acq_fd >= 0)
                close(acq_fd);
            if (rel_fd >= 0)
                close(rel_fd);
            if (!br)
                s->timelines_bound = true;
            else if (br != -ENOTSUP)
                r = br;
        }
        if (!r) {
            reply->kind = GB_GPU_CANDIDATE;
            reply->image = *info;
            g->candidate_fd = fd;
            *out = fd;
            return 0;
        }
        close(fd);
        release_candidate(g, s);
        if (r != -ENODEV && r != -ENOENT && r != -ENOTSUP && r != -EOWNERDEAD)
            return r;
    }
}
static int manage(struct gb_gpu_live *g, uint32_t op, const uint8_t *p, uint32_t n, int *in,
                  int *out, struct gb_gpu_reply *reply)
{
    if (n < 16 ||
        (op == GB_GPU_ALLOCATE ? !gb_color_target_valid(gb_get_u32(p + 4))
                               : gb_get_u32(p + 4) != 0) ||
        !gb_get_u64(p + 8) || (op != GB_GPU_UPLOAD && *in >= 0))
        return -EPROTO;
    uint64_t id = gb_get_u64(p + 8);
    if (op == GB_GPU_UPLOAD || op == GB_GPU_DROP_VIEW) {
        struct surface key = {.id = id}, *v = RB_FIND(gpu_surfaces, &g->surfaces, &key);
        if (op == GB_GPU_UPLOAD) {
            int r = n >= 24 ? upload(g, &v, id, gb_get_u64(p + 16), p + 24, n - 24, in) : -EPROTO;
            if (!r && (gb_get_u32(p + 28) & GB_GPU_LAST)) {
                struct gb_gpu_offer *o = gb_gpu_feedback_capture(v->feedback);
                reply->revision = gb_gpu_offer_revision(o);
                gb_gpu_offer_release(o);
            }
            return r;
        }
        if (n != 16)
            return -EPROTO;
        if (v && v->slots)
            return -EBUSY;
        if (v)
            remove_surface(g, v);
        return 0;
    }
    struct slot key = {.id = id}, *s = RB_FIND(gpu_slots, &g->slots, &key);
    if (op == GB_GPU_ALLOCATE) {
        if (n < 56 || !gb_get_u32(p + 32) || !gb_get_u32(p + 36))
            return -EPROTO;
        struct surface source = {.id = gb_get_u64(p + 16)},
                       *v = RB_FIND(gpu_surfaces, &g->surfaces, &source);
        if (s || !v || !v->generation || gb_get_u64(p + 24) != v->generation)
            return -ESTALE;
        dev_t nodes[2];
        int r = gb_gpu_node_ids(p + 48, n - 48, nodes);
        if (r)
            return r;
        if (!g->cards) {
            r = gb_vk_inventory_create(&g->cards);
            if (!r)
                gb_vk_inventory_cache_limit(g->cards, (size_t)g->upload_limit - g->policy_bytes);
        }
        if (r)
            return r;
        void *m;
        r = gb_gpu_feedback_storage(g->metadata, sizeof(*s), &m);
        if (r)
            return r;
        s = m;
        *s = (struct slot){.id = id,
                           .surface = v,
                           .producer = -1,
                           .previous = -1,
                           .points = {.drm = -1, .event = -1}};
        struct gb_gpu_offer *offer = gb_gpu_feedback_capture(v->feedback);
        r = gb_vk_plan_color(&s->plan, g->cards, offer, gb_get_u32(p + 32), gb_get_u32(p + 36),
                             nodes[0], nodes[1], g->image_limit, gb_get_u32(p + 4));
        gb_gpu_offer_release(offer);
        if (r) {
            gb_gpu_feedback_free(g->metadata, s, sizeof(*s));
            return r;
        }
        gb_vk_plan_preference(s->plan, gb_get_u64(p + 40));
        RB_INSERT(gpu_slots, &g->slots, s);
        ++v->slots;
        r = candidate(g, s, reply, out);
        if (r)
            remove_slot(g, s);
        return r;
    }
    if (op == GB_GPU_LOST_RELEASE_FD || op == GB_GPU_VERIFY_POINT) {
        if (n != 40 || !s || !s->image)
            return n != 40 ? -EPROTO : -ESTALE;
        const struct gb_gpu_image_info *info = gb_vk_image_info(s->image);
        uint64_t point = gb_get_u64(p + 32);
        if (gb_get_u64(p + 16) != info->renderer || gb_get_u64(p + 24) != info->device_epoch ||
            !point || point != s->points.point)
            return -ESTALE;
        if (op == GB_GPU_VERIFY_POINT) {
            if (gb_vk_image_lost(s->image))
                return -EOWNERDEAD;
            int status = producer_status(g, s);
            if (status <= 0)
                reply->revision = point;
            if (status < 0)
                s->failed = true;
            return status > 0 ? 0 : status;
        }
        int r = gb_vk_image_drain_lost(s->image);
        if (!r)
            r = gb_gpu_points_release_event(&s->points, gb_get_u64(p + 32), &g->candidate_fd);
        if (!r)
            *out = g->candidate_fd;
        return r;
    }
    if (n != 16 || !s)
        return n != 16 ? -EPROTO : -ESTALE;
    if (op == GB_GPU_DROP_SLOT) {
        remove_slot(g, s);
        return 0;
    }
    if (op == GB_GPU_REJECT) {
        if (!s->plan || s->points.point)
            return -ESTALE;
        release_candidate(g, s);
        ++s->refused;
        int r = candidate(g, s, reply, out);
        if (r)
            remove_slot(g, s);
        return r;
    }
    if (op == GB_GPU_ACQUIRE_FD || op == GB_GPU_RELEASE_FD) {
        int r = gb_gpu_points_export(&s->points, op == GB_GPU_ACQUIRE_FD, &g->candidate_fd);
        if (!r)
            *out = g->candidate_fd;
        return r;
    }
    if (op == GB_GPU_EVENT_FD) {
        if (s->points.event >= 0)
            return -EALREADY;
        s->points.event = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        if (s->points.event < 0)
            return -errno;
        gb_vk_plan_destroy(&s->plan);
        *out = s->points.event;
        return 0;
    }
    return -EPROTO;
}
struct gb_bytes gb_gpu_live_invoke(struct gb_gpu_live *g, const uint8_t *p, uint32_t n, int *in,
                                   uint64_t seq, int *out, uint8_t ordinary[GB_GPU_REPLY_BYTES])
{
    if (g->candidate_fd >= 0) {
        close(g->candidate_fd);
        g->candidate_fd = -1;
    }
    uint32_t op = n >= 4 ? gb_get_u32(p) : 0;
    if (op == GB_RENDER_RASTER_ARENA) {
        struct gb_render_result r = {.sequence = seq, .error = -EPROTO};
        if (n == 16 && gb_get_u32(p + 4) == n && *in >= 0) {
            uint64_t size = 0;
            r.error = g->raster_fd >= 0 ? -EALREADY : gb_render_arena_size(*in, &size);
            if (!r.error && size != gb_get_u64(p + 8))
                r.error = -EINVAL;
            if (!r.error) {
                g->raster_fd = *in;
                *in = -1;
                g->raster_bytes = size;
            }
        }
        gb_render_result_write(ordinary, &r);
        return (struct gb_bytes){ordinary, GB_RENDER_REPLY_BYTES};
    }
    if (op == GB_RENDER_GRAPHITE_FRAME || op == GB_RENDER_SCENE_FRAME ||
        op == GB_RENDER_SCENE_PATCH || op == GB_RENDER_SCENE_MEASURE ||
        op == GB_RENDER_SCENE_LOAD || op == GB_RENDER_SCENE_DROP || op == GB_RENDER_SCENE_ABORT ||
        op == GB_RENDER_SCENE_BACKDROP || op == GB_RENDER_PIXELS_LOAD ||
        op == GB_RENDER_PIXELS_DROP) {
        struct gb_render_result r;
        g->bad_slot = 0;
        gb_render_service_execute(g->service, g->raster_fd, g->raster_bytes, p, n, *in, seq, &r);
        if (g->bad_slot && r.error) {
            r.flags = GB_RENDER_FENCE_ERROR;
            r.node = g->bad_slot;
            r.offset = g->bad_point;
        }
        if (!r.error && op == GB_RENDER_SCENE_DROP)
            gb_vk_inventory_drop_layer(g->cards, r.scene);
        *out = gb_render_service_resource(g->service);
        return gb_render_service_reply(g->service, &r, ordinary);
    }
    struct gb_gpu_reply reply = {.command = op};
    reply.status = manage(g, op, p, n, in, out, &reply);
    if (reply.status < 0 && !reply.kind && !reply.image.device_name[0]) {
        const char *diag =
            g->cards ? gb_vk_inventory_diagnostic(g->cards) : gb_vk_last_diagnostic();
        if (diag && *diag) {
            strncpy(reply.image.device_name, diag, sizeof(reply.image.device_name) - 1);
            reply.image.device_name[sizeof(reply.image.device_name) - 1] = 0;
        }
    }
    gb_gpu_reply_write(ordinary, &reply);
    return (struct gb_bytes){ordinary, GB_GPU_REPLY_BYTES};
}
