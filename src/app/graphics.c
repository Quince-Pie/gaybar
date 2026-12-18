#include "graphics.h"
#include "gpu/admission.h"
#include "gpu/color_format.h"
#include "gpu/nodes.h"
#include "gpu/reply.h"
#include "reactor/syscalls.h"
#include <errno.h>
#include <inttypes.h>
#include <stdckdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysmacros.h>
#include <unistd.h>

enum phase {
    ALLOCATE,
    BUFFER_FD,
    IMPORTING,
    REJECT,
    ACQUIRE,
    ACQUIRE_FD,
    RELEASE,
    RELEASE_FD,
    EVENT,
    EVENT_FD,
    READY
};
struct gb_graphics_view {
    struct gb_surface *surface;
    struct gb_gpu_loss displayed_device;
    uint64_t retry_at, displayed_point;
    uint64_t displayed_bytes, minimum_bytes, upgrade_bytes;
    uint32_t color_target;
    struct gb_graphics_view *next, **back;
    struct gb_graphics *g;
    struct gb_dmabuf_view *view;
    struct gb_graphics_slot *slots, *free, *building;
    uint32_t active;
    uint64_t logged_modifier, logged_epoch;
    dev_t logged_renderer, logged_sampler;
    uint32_t logged_w, logged_h, logged_format, logged_encoding;
    struct gb_bytes paths[2];
    uint64_t policy;
    struct gb_gpu_batch *batch;
    const struct gb_gpu_piece *piece;
    uint64_t id, sending, uploaded, revision, failed_gen, failed_geometry, needed, need_geometry,
        need_revision;
    int failure;
    bool remote, upgrade_pending, leaving, staged;
    void (*wake)(void *, bool);
    bool (*can_render)(void *, uint64_t);
    void (*lost)(void *, bool, int);
    void *ctx;
};
struct gb_graphics_slot {
    union {
        uint64_t preferred_bytes, witness_after;
    };
    uint32_t color_target;
    struct gb_graphics_slot *next, *older, *newer, *available_next, **available_back;
    struct gb_graphics_view *v;
    struct gb_dmabuf_import *image;
    struct gb_gpu_image_info info;
    uint64_t id, revision, geometry, draw_gen, last, policy;
    uint32_t width, height;
    int fd;
    enum phase phase;
    uint8_t witness_retries;
    enum : uint8_t { AUDIT_NONE, AUDIT_SENT_ONE, AUDIT_SENT_BOTH, AUDIT_PENDING, AUDIT_DONE } audit;
    bool remote, retire, rendering, credited, lost, bad_fence;
};
struct gb_graphics {
    struct gb_gpu_loss *losses;
    size_t loss_count;
    uint64_t retry_at;
    struct gb_reactor *reactor;
    struct gb_worker *worker;
    struct gb_gpu_capture_pool *pool;
    struct gb_graphics_view *views, *pending, *compacting;
    struct gb_graphics_slot *oldest, *newest;
    uint64_t retiring_bytes;
    bool waiting_idle, check_quality, waiting_quality;
    struct gb_graphics_slot *slot;
    struct gb_graphics_stats stats;
    uint64_t owner, limit, next, seq;
    uint32_t max_slots, command;
    bool dead;
    char last_refusal[256];
};
const char *gb_graphics_refusal(const struct gb_graphics *g)
{
    return g && g->last_refusal[0] ? g->last_refusal : nullptr;
}
uint64_t gb_graphics_generation(const struct gb_graphics_view *v)
{
    return v ? gb_gpu_capture_generation(gb_dmabuf_view_feedback(v->view)) : 0;
}
static void close_fd(struct gb_graphics_slot *s)
{
    if (s->fd >= 0) {
        close(s->fd);
        s->fd = -1;
    }
}
int gb_graphics_create(struct gb_graphics **out, struct gb_reactor *r, struct gb_worker *worker,
                       uint64_t owner, uint64_t bytes, size_t metadata, uint32_t slots)
{
    if (!out || !r || !worker || !owner || !bytes || !slots)
        return -EINVAL;
    struct gb_graphics *g = calloc(1, sizeof(*g));
    if (!g)
        return -ENOMEM;
    int err = gb_gpu_capture_pool_create(&g->pool, metadata);
    if (err) {
        free(g);
        return err;
    }
    g->reactor = r;
    g->worker = worker;
    g->owner = owner;
    g->limit = bytes;
    g->max_slots = slots;
    *out = g;
    return 0;
}
int gb_graphics_view_open(struct gb_graphics_view **out, struct gb_graphics *g,
                          struct gb_surface *surface, uint64_t id, uint32_t background,
                          void (*wake)(void *, bool), bool (*can_render)(void *, uint64_t),
                          void (*lost)(void *, bool, int), void *ctx)
{
    if (!out || !g || !surface || !wake || !lost || !can_render || !id)
        return -EINVAL;
    struct gb_graphics_view *v = calloc(1, sizeof(*v));
    if (!v)
        return -ENOMEM;
    int r = gb_dmabuf_view_create(&v->view, surface, g->pool, 65536);
    if (r) {
        free(v);
        return r;
    }
    v->id = id;
    v->surface = surface;
    v->color_target = gb_surface_gpu_target(surface, background);
    v->g = g;
    v->wake = wake;
    v->can_render = can_render;
    v->lost = lost;
    v->ctx = ctx;
    v->next = g->views;
    v->back = &g->views;
    if (v->next)
        v->next->back = &v->next;
    g->views = v;
    *out = v;
    return 0;
}
static void policy_changed(struct gb_graphics_view *v)
{
    if (v->g->compacting == v)
        v->g->compacting = nullptr;
    ++v->policy;
    v->failure = 0;
    v->retry_at = 0;
    v->needed = 0;
    v->minimum_bytes = 0;
    v->upgrade_bytes = 0;
    v->upgrade_pending = false;
    v->wake(v->ctx, true);
}
int gb_graphics_set_nodes(struct gb_graphics_view *v, const struct gb_bytes paths[2])
{
    bool differs = false;
    for (unsigned k = 0; k < 2; ++k)
        differs |= v->paths[k].length != paths[k].length ||
                   (paths[k].length && memcmp(paths[k].data, v->paths[k].data, paths[k].length));
    if (!differs)
        return 0;
    if (v->policy == UINT64_MAX)
        return -EOVERFLOW;
    memcpy(v->paths, paths, sizeof(v->paths));
    policy_changed(v);
    return 1;
}
int gb_graphics_set_color(struct gb_graphics_view *v, uint32_t target)
{
    if (!gb_color_target_valid(target))
        return -EINVAL;
    uint32_t prior = v->color_target;
    if (prior == target)
        return 0;
    uint32_t added = target & ~prior;
    bool reselect =
        (prior & ~target) || (added & gb_color_bit(GB_COLOR_LINEAR203)) ||
        ((added & gb_color_bit(GB_COLOR_SCRGB)) && !(prior & gb_color_bit(GB_COLOR_LINEAR203))) ||
        v->failure || v->needed || v->building;
    if (reselect && v->policy == UINT64_MAX)
        return -EOVERFLOW;
    v->color_target = target;
    if (!reselect)
        return 0;
    policy_changed(v);
    return 1;
}
bool gb_graphics_busy(const struct gb_graphics *g)
{
    return g && g->pending;
}
bool gb_graphics_has_views(const struct gb_graphics *g)
{
    return g && g->views;
}
void gb_graphics_closed(struct gb_graphics *g)
{
    if (g) {
        g->dead = true;
        g->retry_at = 0;
        g->pending = nullptr;
        g->slot = nullptr;
    }
}
static int issue(struct gb_graphics_view *v, struct gb_graphics_slot *s, uint32_t op)
{
    struct gb_graphics *g = v->g;
    if (g->pending || g->dead)
        return -EBUSY;
    uint32_t len = 16;
    struct gb_gpu_piece_view piece = {.table_fd = -1};
    if (op == GB_GPU_UPLOAD) {
        piece = gb_gpu_piece_view(v->piece);
        if (ckd_add(&len, piece.length, 24))
            return -EOVERFLOW;
    } else if (op == GB_GPU_LOST_RELEASE_FD || op == GB_GPU_VERIFY_POINT)
        len = 40;
    else if (op == GB_GPU_ALLOCATE) {
        int r = gb_gpu_nodes_size(v->paths, 48, &len);
        if (r)
            return r;
    }
    uint64_t now, end;
    int r = gb_sys_monotonic(&now);
    if (r)
        return r;
    if (ckd_add(&end, now, UINT64_C(5000000000)))
        return -EOVERFLOW;
    uint8_t *request;
    r = gb_worker_prepare_invoke(g->worker, len, end, &request, &g->seq);
    if (r)
        return r;
    gb_put_u32(request, op);
    gb_put_u32(request + 4, op == GB_GPU_ALLOCATE ? s->color_target : 0);
    gb_put_u64(request + 8, s ? s->id : v->id);
    if (op == GB_GPU_UPLOAD) {
        gb_put_u64(request + 16, v->sending);
        memcpy(request + 24, piece.bytes, piece.length);
    } else if (op == GB_GPU_LOST_RELEASE_FD || op == GB_GPU_VERIFY_POINT) {
        gb_put_u64(request + 16, s->info.renderer);
        gb_put_u64(request + 24, s->info.device_epoch);
        gb_put_u64(request + 32, s->last);
    } else if (op == GB_GPU_ALLOCATE) {
        gb_put_u64(request + 16, v->id);
        gb_put_u64(request + 24, v->uploaded);
        gb_put_u32(request + 32, s->width);
        gb_put_u32(request + 36, s->height);
        gb_put_u64(request + 40, s->preferred_bytes);
        gb_gpu_nodes_write(request + 48, v->paths);
    }
    r = piece.table_fd < 0 ? gb_worker_commit_invoke(g->worker)
                           : gb_worker_commit_resource(g->worker, piece.table_fd);
    if (r)
        return r;
    g->pending = v;
    g->slot = s;
    g->command = op;
    g->stats.producer_checks += op == GB_GPU_VERIFY_POINT;
    g->stats.release_witnesses += op == GB_GPU_LOST_RELEASE_FD;
    return 1;
}
static int verify_point(struct gb_graphics_slot *s)
{
    bool both = gb_dmabuf_import_check_due(s->image, true);
    int r = issue(s->v, s, GB_GPU_VERIFY_POINT);
    if (r > 0)
        s->audit = both ? AUDIT_SENT_BOTH : AUDIT_SENT_ONE;
    return r;
}
static void acquire_idle(struct gb_graphics_slot *s)
{
    if (!s->available_back)
        return;
    struct gb_graphics *g = s->v->g;
    *s->available_back = s->available_next;
    if (s->available_next)
        s->available_next->available_back = s->available_back;
    s->available_next = nullptr;
    s->available_back = nullptr;
    if (s->older)
        s->older->newer = s->newer;
    else
        g->oldest = s->newer;
    if (s->newer)
        s->newer->older = s->older;
    else
        g->newest = s->older;
    s->older = s->newer = nullptr;
}
static void credit_retirement(struct gb_graphics_slot *s)
{
    if (!s->credited) {
        s->credited = true;
        s->v->g->retiring_bytes += s->info.allocation_bytes;
        if (s->v->g->waiting_quality)
            s->v->g->check_quality = true;
    }
}
static void end_compaction(struct gb_graphics_view *v)
{
    if (v->g->compacting == v) {
        v->g->compacting = nullptr;
        v->wake(v->ctx, true);
    }
}
bool gb_graphics_compacting(const struct gb_graphics_view *v)
{
    return v && v->g->compacting == v;
}
void gb_graphics_stage_view(struct gb_graphics_view *v, bool staged)
{
    if (v)
        v->staged = staged;
}
static void slot_idle(void *ctx)
{
    struct gb_graphics_slot *s = ctx;
    struct gb_graphics_view *v = s->v;
    struct gb_graphics *g = v->g;
    if (s->retire) {
        credit_retirement(s);
        v->wake(v->ctx, true);
        return;
    }
    if (s->available_back || s->rendering)
        abort();
    s->available_next = v->free;
    s->available_back = &v->free;
    if (v->free)
        v->free->available_back = &s->available_next;
    v->free = s;
    s->older = g->newest;
    if (g->newest)
        g->newest->newer = s;
    else
        g->oldest = s;
    g->newest = s;
    if (g->waiting_quality)
        g->check_quality = true;
    if (s->last || g->waiting_quality)
        v->wake(v->ctx, s->last != 0);
}
static void retire_slot(struct gb_graphics_slot *s)
{
    if (s->retire)
        return;
    s->retire = true;
    acquire_idle(s);
    if (s->v->building == s)
        s->v->building = nullptr;
    --s->v->active;
    if (!s->rendering && (!s->image || gb_dmabuf_import_writable(s->image)))
        credit_retirement(s);
}
bool gb_graphics_slot_failed(const struct gb_graphics_slot *s)
{
    return s && (s->lost || s->bad_fence);
}
static int failed_point(struct gb_graphics_slot *s, uint64_t id, uint64_t point, int error)
{
    if (!s || s->id != id || !point || s->last != point || error >= 0)
        return -EPROTO;
    struct gb_graphics_view *v = s->v;
    bool displayed = v->displayed_point == point &&
                     v->displayed_device.renderer == s->info.renderer &&
                     v->displayed_device.epoch == s->info.device_epoch;
    s->bad_fence = true;
    retire_slot(s);
    if (displayed) {
        v->displayed_device = (struct gb_gpu_loss){};
        v->displayed_point = v->displayed_bytes = v->upgrade_bytes = 0;
    }
    fprintf(stderr,
            "gaybar: GPU fence error slot=%" PRIu64 " point=%" PRIu64 " displayed=%u status=%d\n",
            id, point, displayed, error);
    if (!s->lost)
        v->lost(v->ctx, displayed, error);
    return 0;
}
int gb_graphics_bad_fence(struct gb_graphics_slot *s, uint64_t id, uint64_t point, int error)
{
    return s && s->rendering ? failed_point(s, id, point, error) : -EPROTO;
}
static struct gb_gpu_loss *lost_record(struct gb_graphics *g, uint64_t renderer)
{
    for (size_t i = 0; i < g->loss_count; ++i)
        if (g->losses[i].renderer == renderer)
            return &g->losses[i];
    return nullptr;
}
int gb_graphics_device_lost(struct gb_graphics *g, uint64_t renderer, uint64_t epoch)
{
    if (!g || !renderer || !epoch)
        return -EPROTO;
    struct gb_gpu_loss *record = lost_record(g, renderer);
    if (record && epoch <= record->epoch)
        return 0;
    if (!record) {
        size_t bytes;
        if (ckd_mul(&bytes, g->loss_count + 1, sizeof(*record)))
            return -EOVERFLOW;
        void *grown = realloc(g->losses, bytes);
        if (!grown)
            return -ENOMEM;
        g->losses = grown;
        record = &g->losses[g->loss_count++];
    }
    *record = (struct gb_gpu_loss){renderer, epoch};
    size_t slots = 0, displays = 0;
    for (struct gb_graphics_view *v = g->views; v; v = v->next) {
        bool visible =
            v->displayed_device.renderer == renderer && v->displayed_device.epoch == epoch;
        bool changed = visible;
        bool invalidated = visible;
        for (struct gb_graphics_slot *s = v->slots; s; s = s->next)
            if (s->info.renderer == renderer && s->info.device_epoch == epoch && !s->lost) {
                invalidated |= s->rendering && !s->retire && s->policy == v->policy &&
                               s->revision == v->revision;
                s->lost = true;
                s->witness_after = 0;
                retire_slot(s);
                changed = true;
                ++slots;
            }
        if (visible) {
            v->displayed_device = (struct gb_gpu_loss){};
            v->displayed_point = v->displayed_bytes = v->upgrade_bytes = 0;
            ++displays;
        }
        if (invalidated)
            v->lost(v->ctx, visible, -EOWNERDEAD);
        else if (changed)
            v->wake(v->ctx, true);
    }
    fprintf(stderr,
            "gaybar: GPU device lost renderer=%u:%u epoch=%" PRIu64 " slots=%zu displays=%zu\n",
            major(renderer), minor(renderer), epoch, slots, displays);
    return 0;
}
uint64_t gb_graphics_retry_deadline(const struct gb_graphics *g)
{
    return g && g->retry_at ? g->retry_at : UINT64_MAX;
}
int gb_graphics_recover_due(struct gb_graphics *g)
{
    if (!g || !g->retry_at)
        return 0;
    uint64_t now;
    int r = gb_sys_monotonic(&now);
    if (r || now < g->retry_at)
        return r;
    g->retry_at = 0;
    bool work = false;
    for (struct gb_graphics_view *v = g->views; v; v = v->next) {
        for (struct gb_graphics_slot *s = v->slots; s; s = s->next) {
            if (!s->lost || !s->witness_after || !gb_dmabuf_import_needs_loss_release(s->image))
                continue;
            if (s->witness_after <= now) {
                s->witness_after = 0;
                v->wake(v->ctx, true);
                work = true;
            } else if (!g->retry_at || s->witness_after < g->retry_at)
                g->retry_at = s->witness_after;
        }
        if (!v->retry_at || v->leaving)
            continue;
        if (v->retry_at <= now) {
            v->retry_at = 0;
            v->wake(v->ctx, true);
            work = true;
        } else if (!g->retry_at || v->retry_at < g->retry_at)
            g->retry_at = v->retry_at;
    }
    return work;
}
bool gb_graphics_retry_idle(struct gb_graphics *g)
{
    bool work = g && g->waiting_idle;
    if (g)
        g->waiting_idle = false;
    return work;
}
static void forget_size(struct gb_graphics_slot *s)
{
    if (s->credited)
        s->v->g->retiring_bytes -= s->info.allocation_bytes;
    s->v->g->stats.allocated -= s->info.allocation_bytes;
    s->info = (struct gb_gpu_image_info){};
}
static void end_batch(struct gb_graphics_view *v)
{
    gb_gpu_batch_release(v->batch);
    v->batch = nullptr;
    v->piece = nullptr;
}
int gb_graphics_reply(struct gb_graphics *g, const struct gb_worker_notice *n)
{
    if (!g || !g->pending || !n || n->kind != GB_WORKER_NOTICE_RESULT || n->sequence != g->seq)
        return -EPROTO;
    if (n->status || n->records != 1)
        return n->status ? n->status : -EPROTO;
    uint32_t op = g->command;
    struct gb_graphics_view *v = g->pending;
    struct gb_graphics_slot *s = g->slot;
    struct gb_gpu_reply reply;
    int r = gb_gpu_reply_read(n->bytes, n->length, op, n->has_resource, &reply);
    if (r)
        return r;
    if (reply.status < 0 && reply.image.device_name[0])
        snprintf(g->last_refusal, sizeof(g->last_refusal), "%s", reply.image.device_name);
    if (n->has_resource) {
        if (!s || s->fd >= 0)
            return -EPROTO;
        r = gb_worker_take_resource(g->worker, n->sequence, &s->fd);
        if (r)
            return r;
    }
    g->pending = nullptr;
    g->slot = nullptr;
    bool space = false;
    if (op == GB_GPU_UPLOAD) {
        v->remote = true;
        if (reply.status) {
            v->failure = reply.status;
            v->failed_gen = v->sending;
            v->failed_geometry = 0;
            end_batch(v);
        } else if (!(v->piece = gb_gpu_piece_next(v->piece))) {
            if (!reply.revision)
                return -EPROTO;
            v->uploaded = v->sending;
            v->revision = reply.revision;
            end_batch(v);
        }
    } else if (op == GB_GPU_ALLOCATE || op == GB_GPU_REJECT) {
        if (op == GB_GPU_REJECT) {
            forget_size(s);
            space = true;
        }
        s->remote = !reply.status;
        if (reply.status) {
            bool obsolete = s->retire || s->policy != v->policy || s->revision != v->revision;
            retire_slot(s);
            if (obsolete) {
                v->wake(v->ctx, space);
                return 0;
            }
            if (reply.retry_at) {
                if (v->staged)
                    v->lost(v->ctx, false, -EOWNERDEAD);
                v->retry_at = reply.retry_at;
                if (!g->retry_at || v->retry_at < g->retry_at)
                    g->retry_at = v->retry_at;
                v->wake(v->ctx, false);
                return 0;
            }
            if (reply.status == -ENOBUFS && reply.image.allocation_bytes &&
                reply.image.allocation_bytes <= g->limit) {
                v->needed = reply.image.allocation_bytes;
                v->minimum_bytes = v->needed;
                v->need_geometry = s->geometry;
                v->need_revision = s->revision;
            } else {
                end_compaction(v);
                v->failure = reply.status;
                v->failed_gen = v->uploaded;
                v->failed_geometry = s->geometry;
            }
        } else {
            enum gb_color_encoding encoding;
            uint8_t quality;
            if (!gb_gpu_select_encoding(reply.image.format, s->color_target, &encoding, &quality) ||
                encoding != reply.image.encoding || reply.image.width != s->width ||
                reply.image.height != s->height ||
                reply.image.allocation_bytes > g->limit - g->stats.allocated)
                return -EPROTO;
            s->info = reply.image;
            if (s->credited)
                g->retiring_bytes += s->info.allocation_bytes;
            g->stats.allocated += s->info.allocation_bytes;
            if (g->stats.peak < g->stats.allocated)
                g->stats.peak = g->stats.allocated;
            if (!s->retire && s->revision == v->revision && s->policy == v->policy &&
                s->info.allocation_bytes > s->preferred_bytes)
                v->minimum_bytes = s->info.allocation_bytes;
            s->phase = BUFFER_FD;
            const struct gb_gpu_loss *loss = lost_record(g, s->info.renderer);
            if (loss && s->info.device_epoch <= loss->epoch) {
                s->lost = true;
                s->witness_after = 0;
                retire_slot(s);
            }
        }
    } else if (op == GB_GPU_VERIFY_POINT) {
        if (!s || (s->audit != AUDIT_SENT_ONE && s->audit != AUDIT_SENT_BOTH) || s->rendering)
            return -EPROTO;
        bool both = s->audit == AUDIT_SENT_BOTH;
        s->audit = AUDIT_DONE;
        if (!s->retire) {
            if (reply.revision && reply.revision != s->last)
                return -EPROTO;
            if (reply.status) {
                if (!reply.revision)
                    return -EPROTO;
                return failed_point(s, s->id, reply.revision, reply.status);
            }
            if (!reply.revision) {
                if (both)
                    return failed_point(s, s->id, s->last, -EIO);
                s->audit = AUDIT_PENDING;
            }
        }
    } else if (op == GB_GPU_LOST_RELEASE_FD) {
        int error = reply.status;
        if (!error) {
            error = gb_dmabuf_import_loss_release(s->image, s->last, s->fd);
            close_fd(s);
        }
        uint64_t now;
        if ((r = gb_sys_monotonic(&now)))
            return r;
        uint64_t delay = UINT64_C(50000000) << s->witness_retries;
        if (s->witness_retries < 6)
            ++s->witness_retries;
        s->witness_after = now >= UINT64_MAX - delay ? UINT64_MAX - 1 : now + delay;
        if (error && s->witness_retries == 1)
            fprintf(stderr, "gaybar: GPU slot %" PRIu64 " release proof deferred (%d)\n", s->id,
                    error);
    } else if (op == GB_GPU_DROP_SLOT) {
        if (reply.status)
            return reply.status;
        forget_size(s);
        s->remote = false;
        space = true;
        if (g->waiting_quality)
            g->check_quality = true;
        ++g->stats.retired;
    } else if (op == GB_GPU_DROP_VIEW) {
        if (reply.status)
            return reply.status;
        v->remote = false;
    } else if (reply.status) {
        bool obsolete = s->retire || s->policy != v->policy || s->revision != v->revision;
        retire_slot(s);
        if (obsolete) {
            v->wake(v->ctx, false);
            return 0;
        }
        v->failure = reply.status;
        end_compaction(v);
        v->failed_gen = v->uploaded;
        v->failed_geometry = s->geometry;
    } else if (op == GB_GPU_ACQUIRE_FD)
        s->phase = ACQUIRE_FD;
    else if (op == GB_GPU_RELEASE_FD)
        s->phase = RELEASE_FD;
    else if (op == GB_GPU_EVENT_FD)
        s->phase = EVENT_FD;
    else
        return -EPROTO;
    v->wake(v->ctx, space);
    return 0;
}
static int compact_peer(struct gb_graphics_view *v, const struct gb_frame *frame,
                        struct gb_graphics_slot *candidate);
static int next_phase(struct gb_graphics_slot *s, const struct gb_frame *frame)
{
    struct gb_graphics_view *v = s->v;
    int r;
    for (;;)
        switch (s->phase) {
        case ALLOCATE:
            return issue(v, s, GB_GPU_ALLOCATE);
        case BUFFER_FD:
            r = gb_dmabuf_import_create(&s->image, v->view, &s->info, s->fd);
            if (r)
                return r;
            close_fd(s);
            s->phase = IMPORTING;
            return -EBUSY;
        case IMPORTING:
            r = gb_dmabuf_import_status(s->image);
            if (r == -EINPROGRESS)
                return -EBUSY;
            if (r == -EXDEV) {
                r = gb_dmabuf_import_destroy(&s->image);
                if (r)
                    return r;
                s->phase = REJECT;
                continue;
            }
            if (r)
                return r;
            r = compact_peer(v, frame, s);
            if (r)
                return r;
            const struct gb_gpu_image_info *i = &s->info;
            if (v->logged_epoch != i->device_epoch || v->logged_renderer != i->renderer ||
                v->logged_sampler != i->sampler || v->logged_modifier != i->modifier ||
                v->logged_w != i->width || v->logged_h != i->height ||
                v->logged_format != i->format || v->logged_encoding != i->encoding) {
                fprintf(stderr,
                        "gaybar: GPU output=%s view=%" PRIu64
                        " pixels=%ux%u renderer=%u:%u sampler=%u:%u format=%08" PRIx32
                        " modifier=%016" PRIx64 " encoding=%s device_epoch=%" PRIu64 "\n",
                        gb_dmabuf_output_name(v->view), v->id, i->width, i->height,
                        major(i->renderer), minor(i->renderer), major(i->sampler),
                        minor(i->sampler), i->format, i->modifier,
                        gb_color_encoding_name(i->encoding), i->device_epoch);
                v->logged_epoch = i->device_epoch;
                v->logged_renderer = i->renderer;
                v->logged_sampler = i->sampler;
                v->logged_modifier = i->modifier;
                v->logged_w = i->width;
                v->logged_h = i->height;
                v->logged_format = i->format;
                v->logged_encoding = i->encoding;
            }
            ++v->g->stats.imports;
            s->phase = ACQUIRE;
            continue;
        case REJECT:
            return issue(v, s, GB_GPU_REJECT);
        case ACQUIRE:
            return issue(v, s, GB_GPU_ACQUIRE_FD);
        case RELEASE:
            return issue(v, s, GB_GPU_RELEASE_FD);
        case EVENT:
            return issue(v, s, GB_GPU_EVENT_FD);
        case ACQUIRE_FD:
        case RELEASE_FD:
            r = gb_dmabuf_import_timeline(s->image, s->phase == ACQUIRE_FD, s->fd);
            if (r)
                return r;
            close_fd(s);
            s->phase = s->phase == ACQUIRE_FD ? RELEASE : EVENT;
            continue;
        case EVENT_FD:
            r = gb_dmabuf_import_completion(s->image, v->g->reactor, v->g->owner, s->fd, slot_idle,
                                            s);
            if (r)
                return r;
            close_fd(s);
            s->phase = READY;
            v->building = nullptr;
            slot_idle(s);
            return 0;
        case READY:
            return 0;
        }
}
static void reclaim(struct gb_graphics *g, uint64_t need)
{
    while (g->oldest && g->limit - g->stats.allocated + g->retiring_bytes < need) {
        struct gb_graphics_slot *old = g->oldest;
        retire_slot(old);
        ++g->stats.evicted;
        old->v->wake(old->v->ctx, false);
    }
}
uint64_t gb_graphics_revision(const struct gb_graphics_view *v)
{
    return v ? v->revision : 0;
}
static int graphics_upload(struct gb_graphics_view *v, uint64_t gen)
{

    if (v->batch && v->sending != gen)
        end_batch(v);
    if (!v->batch) {
        v->batch = gb_gpu_capture_latest(gb_dmabuf_view_feedback(v->view));
        if (!v->batch)
            return -ENODATA;
        v->piece = gb_gpu_batch_first(v->batch);
        v->sending = gen;
    }
    return issue(v, nullptr, GB_GPU_UPLOAD);
}
static uint64_t image_estimate(const struct gb_graphics_view *v, const struct gb_frame *frame)
{
    if (v->minimum_bytes && v->need_geometry == frame->geometry && v->need_revision == v->revision)
        return v->minimum_bytes;
    bool four = (v->color_target & gb_color_bit(GB_COLOR_SRGB)) ||
                ((v->color_target & GB_COLOR_TARGET_OPAQUE) &&
                 (v->color_target & gb_color_bit(GB_COLOR_BT2100)));
    uint64_t bytes;
    return ckd_mul(&bytes, (uint64_t)frame->pixel_width * frame->pixel_height, four ? 4u : 8u)
               ? UINT64_MAX
               : bytes;
}
static uint64_t view_claim(const struct gb_graphics_view *v, const struct gb_surface_status *status)
{
    uint64_t bytes = v->displayed_bytes;
    if (v->building && v->building->info.allocation_bytes > bytes)
        bytes = v->building->info.allocation_bytes;
    if (status->configured) {
        uint64_t estimate = image_estimate(v, &status->geometry);
        if (estimate > bytes)
            bytes = estimate;
    }
    return bytes;
}
static struct gb_gpu_demand demand_without(const struct gb_graphics *g,
                                           const struct gb_graphics_view *omit)
{
    struct gb_gpu_demand demand = {};
    for (const struct gb_graphics_view *p = g->views; p; p = p->next) {
        if (p == omit || p->staged != (omit && omit->staged))
            continue;
        struct gb_surface_status status;
        if (gb_surface_get_status(p->surface, &status) || status.closed)
            continue;
        gb_gpu_demand_add(&demand, view_claim(p, &status));
    }
    return demand;
}
static uint64_t preferred_bytes(const struct gb_graphics_view *v)
{
    struct gb_gpu_demand others = demand_without(v->g, v);
    return gb_gpu_demand_except(&others, 0, v->g->limit, v->g->max_slots > 1);
}
static uint64_t recoverable_room(const struct gb_graphics *g)
{
    uint64_t room = g->limit - g->stats.allocated + g->retiring_bytes;
    for (const struct gb_graphics_slot *s = g->oldest; s; s = s->newer)
        room += s->info.allocation_bytes;
    return room;
}
static int reconsider_quality(struct gb_graphics *g)
{
    bool already_waiting = g->waiting_quality;
    g->check_quality = g->waiting_quality = false;
    struct gb_gpu_demand demand = demand_without(g, nullptr);
    uint64_t room = recoverable_room(g);
    for (struct gb_graphics_view *p = g->views; p; p = p->next) {
        uint64_t charge = p->upgrade_bytes;
        if (!charge || p->leaving || p->upgrade_pending || p->staged)
            continue;
        struct gb_surface_status status;
        int r = gb_surface_get_status(p->surface, &status);
        if (r)
            return r;
        if (status.closed || !status.configured || status.error ||
            p->need_geometry != status.geometry.geometry ||
            p->uploaded != gb_graphics_generation(p) ||
            charge >
                gb_gpu_demand_except(&demand, view_claim(p, &status), g->limit, g->max_slots > 1))
            continue;
        if (charge > room) {
            g->waiting_quality = true;
            if (!already_waiting)
                fprintf(stderr,
                        "gaybar: GPU output=%s higher precision needs %" PRIu64 " bytes, %" PRIu64
                        " reclaimable\n",
                        gb_dmabuf_output_name(p->view), charge, room);
            continue;
        }
        if (p->policy == UINT64_MAX)
            return -EOVERFLOW;
        policy_changed(p);
        p->upgrade_pending = true;
        p->upgrade_bytes = charge;
        r = gb_surface_repaint(p->surface);
        if (r)
            return r;
    }
    return 0;
}
/* An arriving or growing view can consume the last replaceable image. Before
 * attaching it, give an existing, runnable view a turn to shrink. Its old
 * scanout stays attached until an accepted replacement really commits. */
static int compact_peer(struct gb_graphics_view *v, const struct gb_frame *frame,
                        struct gb_graphics_slot *candidate)
{
    struct gb_graphics *g = v->g;
    if (g->max_slots == 1 || g->compacting == v)
        return 0;
    if (v->staged)
        return 0;
    uint64_t claim = candidate ? candidate->info.allocation_bytes : image_estimate(v, frame);
    if (g->compacting) {
        const struct gb_graphics_view *p = g->compacting;
        uint64_t free_bytes = g->limit - g->stats.allocated;
        uint64_t reserve =
            p->building && p->building->info.allocation_bytes ? 0 : p->displayed_bytes - 1;
        if (reserve <= free_bytes && (candidate || claim <= free_bytes - reserve))
            return 0;
        if (candidate && !candidate->last) {
            retire_slot(candidate);
            v->wake(v->ctx, false);
        }
        return -ENOBUFS;
    }
    if (claim <= v->displayed_bytes)
        return 0;
    /* Prefer a successful compositor import before changing another view.
     * If its smallest native candidate cannot even be imported alongside
     * current leases, the worker's measured requirement can start the move. */
    if (!candidate && (!v->needed || v->needed <= recoverable_room(g)))
        return 0;
    struct gb_gpu_demand demand = demand_without(g, v);
    if (claim <= gb_gpu_demand_except(&demand, 0, g->limit, true))
        return 0;
    gb_gpu_demand_add(&demand, claim);
    uint64_t room = recoverable_room(g);
    if (candidate && !candidate->available_back)
        room += candidate->info.allocation_bytes;
    struct gb_graphics_view *best = nullptr;
    uint64_t saving = 0;
    for (struct gb_graphics_view *p = g->views; p; p = p->next) {
        if (p == v || p->staged || !p->displayed_bytes || p->building || p->failure ||
            (p->active >= g->max_slots && !p->free))
            continue;
        struct gb_surface_status status;
        int r = gb_surface_get_status(p->surface, &status);
        if (r)
            return r;
        if (!status.configured || status.closed || status.error || status.rendering ||
            status.frame_pending || !p->uploaded || p->uploaded != gb_graphics_generation(p) ||
            !p->can_render(p->ctx, status.geometry.geometry))
            continue;
        if (p->need_geometry == status.geometry.geometry && p->need_revision == p->revision &&
            (p->minimum_bytes >= p->displayed_bytes || p->minimum_bytes > room))
            continue;
        uint64_t target = gb_gpu_demand_except(&demand, view_claim(p, &status), g->limit, true);
        if (target < p->displayed_bytes && p->displayed_bytes - target > saving) {
            saving = p->displayed_bytes - target;
            best = p;
        }
    }
    if (!best)
        return 0;
    g->compacting = best;
    if (candidate && !candidate->last)
        retire_slot(candidate);
    best->wake(best->ctx, true);
    return -ENOBUFS;
}
bool gb_graphics_short_of_storage(const struct gb_graphics_view *v)
{
    return v && v->needed > recoverable_room(v->g);
}
bool gb_graphics_writable(const struct gb_graphics_view *v, const struct gb_frame *frame)
{
    if (!v || !frame || v->leaving || !v->g || v->g->dead)
        return false;
    uint64_t gen = gb_graphics_generation(v);
    if (!gen || v->uploaded != gen || gb_gpu_capture_error(gb_dmabuf_view_feedback(v->view)))
        return false;
    if (v->failure && v->failed_gen == gen &&
        (!v->failed_geometry || v->failed_geometry == frame->geometry))
        return false;
    for (const struct gb_graphics_slot *s = v->free; s; s = s->available_next)
        if (!s->retire && !s->rendering && s->phase == READY && s->revision == v->revision &&
            s->policy == v->policy && s->width == frame->pixel_width &&
            s->height == frame->pixel_height &&
            (v->g->compacting != v || s->info.allocation_bytes < v->displayed_bytes) &&
            (!s->image || gb_dmabuf_import_writable(s->image)))
            return true;
    bool short_storage = v->need_geometry == frame->geometry && v->need_revision == v->revision &&
                         gb_graphics_short_of_storage(v);
    return !v->building && !v->retry_at && v->active < v->g->max_slots && !short_storage;
}
int gb_graphics_select(struct gb_graphics_view *v, const struct gb_frame *frame,
                       struct gb_graphics_slot **out)
{
    struct gb_graphics *g = v->g;
    uint64_t gen = gb_graphics_generation(v);
    if (!gen)
        return -EBUSY;
    int error = gb_gpu_capture_error(gb_dmabuf_view_feedback(v->view));
    if (error)
        return error;
    if (v->failure && v->failed_gen == gen &&
        (!v->failed_geometry || v->failed_geometry == frame->geometry))
        return v->failure;
    if (v->uploaded != gen)
        return graphics_upload(v, gen);
    if (v->need_geometry != frame->geometry || v->need_revision != v->revision) {
        end_compaction(v);
        v->needed = 0;
        v->minimum_bytes = 0;
        v->upgrade_pending = false;
        v->need_geometry = frame->geometry;
        v->need_revision = v->revision;
    }
    while (v->free) {
        struct gb_graphics_slot *s = v->free;
        if (s->revision == v->revision && s->policy == v->policy &&
            s->width == frame->pixel_width && s->height == frame->pixel_height &&
            (g->compacting != v || s->info.allocation_bytes < v->displayed_bytes)) {
            if (s->info.allocation_bytes > v->displayed_bytes) {
                int r = compact_peer(v, frame, s);
                if (r)
                    return r;
            }
            *out = s;
            return 0;
        }
        retire_slot(s);
        v->wake(v->ctx, false);
    }
    if (v->building) {
        struct gb_graphics_slot *s = v->building;
        if (s->phase == BUFFER_FD) {
            if (g->compacting == v && s->info.allocation_bytes >= v->displayed_bytes) {
                retire_slot(s);
                end_compaction(v);
                return -EBUSY;
            }
        }
        int r = next_phase(s, frame);
        if (!r)
            *out = s;
        else if (r < 0 && r != -EBUSY && r != -EAGAIN && r != -ENOBUFS) {
            end_compaction(v);
            v->failure = r;
            v->failed_gen = gen;
            v->failed_geometry = frame->geometry;
            retire_slot(s);
            v->wake(v->ctx, false);
        }
        return r;
    }
    if (v->retry_at)
        return -EBUSY;
    if (v->active >= g->max_slots) {
        for (struct gb_graphics_slot *p = v->slots; p; p = p->next)
            if (!p->retire && p->last && p->last == v->displayed_point && p->audit == AUDIT_NONE) {
                gb_dmabuf_import_check_credit(p->image);
                if (gb_dmabuf_import_check_due(p->image, false))
                    return verify_point(p);
                break;
            }
        return -EBUSY;
    }
    int defer = compact_peer(v, frame, nullptr);
    if (defer)
        return defer;
    if (v->needed && v->needed > g->limit - g->stats.allocated) {
        reclaim(g, v->needed);
        if (g->compacting == v && v->needed > recoverable_room(g))
            end_compaction(v);
        return -ENOBUFS;
    }
    if (v->upgrade_pending) {
        if (v->upgrade_bytes > g->limit - g->stats.allocated &&
            v->upgrade_bytes <= recoverable_room(g)) {
            reclaim(g, v->upgrade_bytes);
            return -ENOBUFS;
        }
        v->upgrade_pending = false;
    }
    v->needed = 0;
    if (g->next == UINT64_MAX)
        return -EOVERFLOW;
    struct gb_graphics_slot *s = calloc(1, sizeof(*s));
    if (!s)
        return -ENOMEM;
    *s = (struct gb_graphics_slot){.v = v,
                                   .preferred_bytes = preferred_bytes(v),
                                   .color_target = v->color_target,
                                   .id = ++g->next,
                                   .fd = -1,
                                   .width = frame->pixel_width,
                                   .height = frame->pixel_height,
                                   .revision = v->revision,
                                   .policy = v->policy,
                                   .geometry = frame->geometry,
                                   .next = v->slots};
    if (g->compacting == v && s->preferred_bytes >= v->displayed_bytes)
        s->preferred_bytes = v->displayed_bytes - 1;
    v->slots = v->building = s;
    ++v->active;
    int r = next_phase(s, frame);
    if (r < 0) {
        v->slots = s->next;
        v->building = nullptr;
        --v->active;
        free(s);
    }
    return r;
}
int gb_graphics_begin(struct gb_graphics_slot *s, struct gb_frame *frame, uint64_t *id)
{
    if (gb_graphics_compacting(s->v)) {
        int r = gb_surface_repaint(s->v->surface);
        if (r)
            return r;
    }
    s->draw_gen = gb_graphics_generation(s->v);
    int r = gb_dmabuf_frame_begin(s->image, s->draw_gen, frame);
    if (!r) {
        acquire_idle(s);
        s->rendering = true;
        *id = s->id;
    }
    return r;
}
uint64_t gb_graphics_buffer_sequence(const struct gb_graphics_slot *s)
{
    return s->last;
}
bool gb_graphics_slot_current(const struct gb_graphics_slot *s)
{
    return s && !s->retire && s->policy == s->v->policy && s->revision == s->v->revision &&
           s->draw_gen == gb_graphics_generation(s->v);
}
int gb_graphics_finish(struct gb_graphics_slot *s, const struct gb_frame *frame, uint64_t point,
                       int outcome, struct gb_text_target text, struct gb_cursor_rect base,
                       struct gb_bytes positions, const struct gb_damage *damage)
{
    if (!outcome &&
        (gb_graphics_slot_failed(s) || s->policy != s->v->policy || s->revision != s->v->revision))
        outcome = -ESTALE;
    int r = gb_dmabuf_frame_finish(s->image, frame, s->draw_gen, point, outcome, text, base,
                                   positions, damage);
    if (r == -EAGAIN && !outcome)
        return r;
    s->rendering = false;
    if (r)
        retire_slot(s);
    else {
        if (s->last)
            ++s->v->g->stats.reuses;
        s->last = point;
        s->audit = AUDIT_NONE;
        s->v->displayed_point = point;
        s->v->displayed_device = (struct gb_gpu_loss){s->info.renderer, s->info.device_epoch};
        s->v->displayed_bytes = s->info.allocation_bytes;
        s->v->upgrade_bytes = s->info.upgrade_bytes;
        if (s->v->g->max_slots == 1) {
            gb_dmabuf_import_check_credit(s->image);
            if (gb_dmabuf_import_check_due(s->image, false))
                s->v->wake(s->v->ctx, false);
        }
    }
    if (r)
        s->v->wake(s->v->ctx, false);
    end_compaction(s->v);
    return r;
}
int gb_graphics_maintain(struct gb_graphics_view **handle, const struct gb_surface_status *status,
                         bool idle, bool shutdown)
{
    struct gb_graphics_view *v = *handle;
    if (!v)
        return 0;
    struct gb_graphics *g = v->g;
    int work = 0;
    bool closed = status->closed || shutdown || g->dead;
    if (closed && !v->leaving) {
        v->leaving = true;
        g->check_quality = true;
    }
    if (g->check_quality && !shutdown && !g->dead) {
        int r = reconsider_quality(g);
        if (r)
            return r;
    }
    if (closed || status->error || v->uploaded != gb_graphics_generation(v) ||
        v->need_geometry != status->geometry.geometry ||
        (gb_graphics_compacting(v) && !v->can_render(v->ctx, status->geometry.geometry)))
        end_compaction(v);
    for (struct gb_graphics_slot **at = &v->slots; *at;) {
        struct gb_graphics_slot *s = *at;
        if (closed || s->policy != v->policy ||
            (status->configured && (s->width != status->geometry.pixel_width ||
                                    s->height != status->geometry.pixel_height)) ||
            (v->uploaded && v->uploaded == gb_graphics_generation(v) && v->revision != s->revision))
            retire_slot(s);
        if (!s->retire && !s->rendering && (s->audit == AUDIT_NONE || s->audit == AUDIT_PENDING) &&
            gb_dmabuf_import_check_due(s->image, s->audit == AUDIT_PENDING)) {
            if (idle && !g->pending)
                return verify_point(s);
            g->waiting_idle = true;
        }
        if (!s->retire || s->rendering || (g->slot == s)) {
            at = &s->next;
            continue;
        }
        if (s->lost && s->remote && !g->dead && gb_dmabuf_import_needs_loss_release(s->image)) {
            if (s->witness_after) {
                if (!g->retry_at || s->witness_after < g->retry_at)
                    g->retry_at = s->witness_after;
            } else if (idle && !g->pending)
                return issue(v, s, GB_GPU_LOST_RELEASE_FD);
            else
                g->waiting_idle = true;
        }
        int r = gb_dmabuf_import_destroy(&s->image);
        if (r == -EBUSY) {
            at = &s->next;
            continue;
        }
        if (r)
            return r;
        credit_retirement(s);
        close_fd(s);
        if (s->remote && !shutdown && !g->dead) {
            if (idle && !g->pending)
                return issue(v, s, GB_GPU_DROP_SLOT);
            g->waiting_idle = true;
            at = &s->next;
            continue;
        }
        forget_size(s);
        *at = s->next;
        free(s);
        ++work;
    }
    uint64_t gen = gb_graphics_generation(v);
    if (!closed && gen && gen != v->uploaded && !(v->failure && v->failed_gen == gen) &&
        !gb_gpu_capture_error(gb_dmabuf_view_feedback(v->view))) {
        if (idle && !g->pending)
            return graphics_upload(v, gen);
        g->waiting_idle = true;
    }
    if (closed && !v->slots && g->pending != v) {
        if (v->remote && !shutdown && !g->dead) {
            if (idle && !g->pending)
                return issue(v, nullptr, GB_GPU_DROP_VIEW);
            g->waiting_idle = true;
            return work;
        }
        struct gb_gpu_display_stats stats = gb_dmabuf_view_stats(v->view);
        int r = gb_dmabuf_view_destroy(&v->view);
        if (r)
            return r;
        g->stats.presented += stats.presented;
        g->stats.discarded += stats.discarded;
        g->stats.unsampled += stats.unsampled;
        g->stats.abandoned += stats.abandoned;
        end_batch(v);
        *v->back = v->next;
        if (v->next)
            v->next->back = v->back;
        free(v);
        *handle = nullptr;
        ++work;
    }
    return work;
}
struct gb_graphics_stats gb_graphics_stats(const struct gb_graphics *g)
{
    return g ? g->stats : (struct gb_graphics_stats){};
}
int gb_graphics_destroy(struct gb_graphics **handle)
{
    if (!handle)
        return -EINVAL;
    struct gb_graphics *g = *handle;
    if (!g)
        return 0;
    if (g->views || g->pending || g->stats.allocated)
        return -EBUSY;
    gb_gpu_capture_pool_release(g->pool);
    free(g->losses);
    free(g);
    *handle = nullptr;
    return 0;
}
