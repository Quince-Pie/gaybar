#include "wallpaper.h"
#include "gpu/capture.h"
#include "protocol/wallpaper.h"
#include "reactor/syscalls.h"
#include "render/damage.h"
#include "source/content.h"
#include "system/paths.h"
#include "system/sealed.h"
#include "wallpaper/image.h"
#include "wallpaper/plan.h"
#include "wallpaper/portal_bus.h"
#include "wallpaper/protocol.h"
#include "wayland/dmabuf.h"
#include "wayland/shell.h"
#include "worker/supervisor.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <spawn.h>
#include <stdckdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/pidfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

enum : uint32_t {
    PREVIEW_CAPTURE_WIDTH = 1280u,
    PREVIEW_CAPTURE_HEIGHT = 720u,
    PREVIEW_CAPTURE_STATES = 61u,
};

constexpr size_t CACHE_HIGH_WATERMARK = 512UL * 1024UL * 1024UL;
constexpr size_t CACHE_LOW_WATERMARK = 384UL * 1024UL * 1024UL;
constexpr uint64_t WORKER_OP_TIMEOUT_NS = UINT64_C(60'000'000'000);
constexpr uint64_t SHUTDOWN_TIMEOUT_NS = UINT64_C(5'000'000'000);
constexpr uint64_t GPU_IDLE_LINGER_NS = UINT64_C(150'000'000);
constexpr uint64_t ROTATION_PREWARM_LEAD_NS = UINT64_C(200'000'000);

enum slot_phase : uint8_t {
    SLOT_EMPTY = 0,
    SLOT_ALLOCATING,
    SLOT_IMPORTING,
    SLOT_REJECTING,
    SLOT_CONFIRMING,
    SLOT_EXPORT_ACQ,
    SLOT_EXPORT_REL,
    SLOT_EXPORT_EVT,
    SLOT_READY,
    SLOT_DROPPING,
};

enum transition_phase : uint8_t {
    T_IDLE = 0,
    T_STAGE_CURRENT,
    T_UPLOAD_STATIC,
    T_COMMIT_STATIC,
    T_UPLOAD_TRANSITION,
    T_WAIT_MATERIAL,
    T_ARMED,
    T_RUNNING,
    T_RENDERING_STEP,
    T_COMMIT_STEP,
    T_PROMOTING,
    T_ABORTING,
};

enum pending_gpu_kind : uint8_t {
    PGPU_NONE = 0,
    PGPU_INIT_DEVICE,
    PGPU_LOAD_MATERIAL,
    PGPU_UPLOAD_FEEDBACK,
    PGPU_CREATE_OUTPUT,
    PGPU_RESIZE_OUTPUT,
    PGPU_DROP_OUTPUT,
    PGPU_ALLOCATE_SLOT,
    PGPU_REJECT_SLOT,
    PGPU_CONFIRM_SLOT,
    PGPU_EXPORT_ACQ,
    PGPU_EXPORT_REL,
    PGPU_EXPORT_EVT,
    PGPU_DROP_SLOT,
    PGPU_STAGE_CURRENT,
    PGPU_PREPARE_STATIC,
    PGPU_PRESENT_STATIC,
    PGPU_PREPARE_TRANSITION,
    PGPU_RENDER_STEP,
    PGPU_PROMOTE,
    PGPU_ABORT_TRANSITION,
};

enum pending_decode_kind : uint8_t {
    PDEC_NONE = 0,
    PDEC_PLAN,
    PDEC_IMAGE,
};

struct wall_image_source {
    int fd;
    int32_t width, height;
    enum gb_image_fit fit;
    enum gb_image_crop crop;
    uint8_t digest[32];
};

struct retiring_import {
    struct retiring_import *next;
    struct gb_dmabuf_import *import;
};

struct wall_slot {
    struct gb_dmabuf_import *import;
    struct gb_gpu_image_info info;
    enum slot_phase phase;
    bool drop_pending;
};

struct gb_wall_output_state {
    struct gb_event_sink rot_sink;
    struct gb_wall_service *service;
    struct gb_wall_output_state *next;

    uint64_t shell_identity;
    uint64_t gpu_output_id;
    char *name;

    struct gb_wall_item *owned_items;
    size_t item_count;
    size_t current_index;
    uint64_t interval_ns;
    uint64_t duration_ns;
    struct wm_tint tint;
    float tint_amount;
    uint8_t style, appearance, motion;
    bool randomize, gamemode, transition_on;

    struct gb_surface *surface;
    struct gb_dmabuf_view *dmabuf_view;
    struct gb_gpu_batch *fb_batch;
    const struct gb_gpu_piece *fb_piece;
    uint64_t sending_fb_gen;
    uint64_t uploaded_fb_gen;
    uint64_t content_seq;

    struct wall_slot slots[2];
    struct gb_dmabuf_import *displayed_import;
    struct retiring_import *retiring;
    struct gb_wall_gpu_reply ready_rep;
    uint8_t ready_slot;
    uint8_t last_committed_slot;
    bool has_committed_slot;
    bool view_explicit_sync;
    bool explicit_sync;

    uint32_t pixel_w, pixel_h;
    uint32_t wl_w, wl_h;
    uint32_t backdrop_wl_w, backdrop_wl_h;
    gb_raster_scale backdrop_scale;
    uint64_t backdrop_revision;
    struct gb_wall_backdrop_frame displayed_frame, next_frame;
    uint64_t preceding_draw;
    gb_raster_scale raster_scale;
    bool vk_created;
    bool gpu_known;
    bool needs_gpu_resize;
    bool needs_gpu_drop;

    struct wall_image_source current_source;
    struct wall_image_source pending_source;
    struct wall_image_source decoded_source;
    int decode_source_fd;
    uint32_t decode_req_w, decode_req_h;
    enum gb_image_fit decode_req_fit;
    enum gb_image_crop decode_req_crop;
    size_t decode_item_index;
    bool decode_queued;
    bool decode_inflight;
    bool verify_visible;

    enum transition_phase t_state;
    bool transition_immediate;
    bool transition_reverse;
    bool boot_complete;
    bool pending_cycle;
    bool pending_reload;
    uint32_t required_material_mask;
    uint64_t anim_start_ns;
    double reveal_origin[2];
    double step_progress;
    bool step_finished;

    gb_ticket rot_ticket;
    gb_ticket rot_cancel;
    gb_ticket prewarm_ticket;
    gb_ticket prewarm_cancel;
    uint64_t rot_due;
    bool rot_cancel_sent;
    bool prewarm_cancel_sent;
    bool prewarm_gpu_due;

    uint32_t preview_state;
    bool preview_owned;
    bool preview_active;
    bool closing;
};
static_assert(offsetof(struct gb_wall_output_state, rot_sink) == 0);

struct gb_wall_prewarm_watch {
    struct gb_event_sink sink;
    struct gb_wall_service *service;
    gb_source source;
    gb_ticket ticket;
    gb_ticket cancel;
    int pidfd;
    uint32_t mask;
    bool cancel_sent;
};
static_assert(offsetof(struct gb_wall_prewarm_watch, sink) == 0);

int gb_wall_probe_start(struct gb_bytes plan, int directory, bool allow_missing)
{
    if (!plan.length)
        return -EINVAL;
    char *helper = nullptr;
    int r = gb_bundle_path("gaybar-wallpaper-decode", &helper);
    if (r)
        return r;
    int fd = gb_sealed_bytes("gaybar-wallpaper-plan", plan);
    if (fd < 0) {
        free(helper);
        return fd;
    }
    int pfd = -1;
    posix_spawn_file_actions_t actions;
    r = posix_spawn_file_actions_init(&actions);
    if (!r) {
        r = posix_spawn_file_actions_addfchdir_np(&actions, directory);
        if (!r)
            r = posix_spawn_file_actions_adddup2(&actions, fd, STDIN_FILENO);
        if (!r)
            r = posix_spawn_file_actions_addclosefrom_np(&actions, 3);
        if (!r) {
            char *args[] = {helper, allow_missing ? "--check-available" : "--check", nullptr};
            r = pidfd_spawn(&pfd, helper, &actions, nullptr, args, environ);
        }
        posix_spawn_file_actions_destroy(&actions);
    }
    close(fd);
    free(helper);
    return r ? -r : pfd;
}

static void mark_dirty(void *ctx)
{
    struct gb_wall_service *s = ctx;
    if (s)
        s->dirty = true;
}

static void surface_notified(void *ctx, unsigned mask)
{
    (void)mask;
    struct gb_wall_output_state *o = ctx;
    if (o && o->service)
        o->service->dirty = true;
}

static void slot_became_writable(void *ctx)
{
    struct gb_wall_output_state *o = ctx;
    if (o && o->service)
        o->service->dirty = true;
}

static bool mkdir_parents(char *path, mode_t mode)
{
    for (char *p = path + 1; *p; ++p) {
        if (*p != '/')
            continue;
        *p = '\0';
        if (mkdir(path, mode) < 0 && errno != EEXIST) {
            *p = '/';
            return false;
        }
        *p = '/';
    }
    return mkdir(path, mode) == 0 || errno == EEXIST;
}

static int open_wall_cache_dir(void)
{
    char *path = nullptr;
    const char *xdg = getenv("XDG_CACHE_HOME");
    if (xdg && xdg[0] == '/') {
        if (asprintf(&path, "%s/gaybar-wallpaper", xdg) < 0)
            return -1;
    } else {
        const char *home = getenv("HOME");
        char pwbuf[4096];
        struct passwd pw, *pwp = nullptr;
        if ((!home || home[0] != '/') &&
            getpwuid_r(getuid(), &pw, pwbuf, sizeof pwbuf, &pwp) == 0 && pwp && pwp->pw_dir &&
            pwp->pw_dir[0] == '/')
            home = pwp->pw_dir;
        if (!home || home[0] != '/' || asprintf(&path, "%s/.cache/gaybar-wallpaper", home) < 0)
            return -1;
    }
    int fd = -1;
    if (mkdir_parents(path, 0700)) {
        fd = open(path, O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        struct stat st = {};
        if (fd >= 0 && (fstat(fd, &st) || st.st_uid != getuid() || (st.st_mode & 0022))) {
            close(fd);
            fd = -1;
        }
    }
    free(path);
    return fd;
}

static int open_empty_preview_dir(const char *path)
{
    int dir_fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (dir_fd < 0)
        return -errno;
    int scan_fd = fcntl(dir_fd, F_DUPFD_CLOEXEC, 0);
    if (scan_fd < 0) {
        int err = -errno;
        close(dir_fd);
        return err;
    }
    DIR *dir = fdopendir(scan_fd);
    if (!dir) {
        int err = -errno;
        close(scan_fd);
        close(dir_fd);
        return err;
    }
    bool empty = true;
    errno = 0;
    for (struct dirent *e; (e = readdir(dir)) != nullptr;) {
        if (strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0) {
            empty = false;
            break;
        }
    }
    int err = errno ? -errno : 0;
    if (closedir(dir) < 0 && !err)
        err = -errno;
    if (!empty && !err)
        err = -ENOTEMPTY;
    if (err) {
        close(dir_fd);
        return err;
    }
    return dir_fd;
}

static void preview_fail(struct gb_wall_service *s, const char *reason, int err)
{
    if (!s->preview_capture || s->preview_complete)
        return;
    fprintf(stderr, "[PREVIEW] Failed: %s\n", reason);
    s->preview_error = err < 0 ? err : -EIO;
    s->preview_complete = true;
    s->dirty = true;
}

static void close_image_source(struct wall_image_source *src)
{
    if (src->fd >= 0)
        close(src->fd);
    *src = (struct wall_image_source){.fd = -1};
}

static void discard_backdrop_frame(struct gb_wall_backdrop_frame *crop)
{
    if (crop->revision && crop->fd >= 0)
        close(crop->fd);
    *crop = (struct gb_wall_backdrop_frame){};
}

static void discard_backdrop_frames(struct gb_wall_output_state *o)
{
    discard_backdrop_frame(&o->displayed_frame);
    discard_backdrop_frame(&o->next_frame);
}

static bool same_image_source(const struct wall_image_source *src, uint32_t w, uint32_t h,
                              enum gb_image_fit fit, enum gb_image_crop crop,
                              const uint8_t digest[32])
{
    return src->fd >= 0 && (uint32_t)src->width == w && (uint32_t)src->height == h &&
           src->fit == fit && src->crop == crop && memcmp(src->digest, digest, 32) == 0;
}

static void free_owned_items(struct gb_wall_output_state *o)
{
    for (size_t i = 0; i < o->item_count; ++i)
        free(o->owned_items[i].filename);
    free(o->owned_items);
    o->owned_items = nullptr;
    o->item_count = 0;
}

static int copy_output_plan(struct gb_wall_output_state *o, const struct gb_wall_output_plan *plan)
{
    struct gb_wall_item *items = nullptr;
    if (plan->item_count) {
        items = calloc(plan->item_count, sizeof *items);
        if (!items)
            return -ENOMEM;
        for (size_t i = 0; i < plan->item_count; ++i) {
            items[i] = plan->items[i];
            items[i].filename = strdup(plan->items[i].filename);
            if (!items[i].filename) {
                for (size_t k = 0; k < i; ++k)
                    free(items[k].filename);
                free(items);
                return -ENOMEM;
            }
            /* Preserve cached BLAKE3 digests across no-op reloads of identical files! */
            for (size_t old = 0; old < o->item_count; ++old) {
                if (o->owned_items[old].has_cached_id &&
                    o->owned_items[old].source.device == items[i].source.device &&
                    o->owned_items[old].source.inode == items[i].source.inode &&
                    strcmp(o->owned_items[old].filename, items[i].filename) == 0) {
                    items[i].cached_size = o->owned_items[old].cached_size;
                    items[i].mtime_sec = o->owned_items[old].mtime_sec;
                    items[i].mtime_nsec = o->owned_items[old].mtime_nsec;
                    items[i].ctime_sec = o->owned_items[old].ctime_sec;
                    items[i].ctime_nsec = o->owned_items[old].ctime_nsec;
                    items[i].cached_id = o->owned_items[old].cached_id;
                    items[i].has_cached_id = true;
                    break;
                }
            }
        }
    }
    free_owned_items(o);
    o->owned_items = items;
    o->item_count = plan->item_count;
    o->interval_ns = plan->interval_ns;
    o->duration_ns = plan->duration_ns;
    o->tint = plan->tint;
    o->tint_amount = plan->tint_amount;
    o->style = plan->style;
    o->appearance = plan->appearance;
    o->motion = plan->motion;
    o->randomize = plan->randomize;
    o->gamemode = plan->gamemode;
    o->transition_on = plan->transition_on;
    return 0;
}

static uint64_t rotation_after(uint64_t due, uint64_t now, uint64_t interval)
{
    if (now < due)
        return due;
    uint64_t next = 0;
    return ckd_add(&next, now, interval - (now - due) % interval) ? UINT64_MAX : next;
}

static void disarm_rotation(struct gb_wall_output_state *o)
{
    o->prewarm_gpu_due = false;
    if (o->prewarm_ticket && !o->prewarm_cancel_sent) {
        if (gb_reactor_cancel(o->service->reactor, o->service->owner, o->prewarm_ticket, o,
                              &o->prewarm_cancel) == 0)
            o->prewarm_cancel_sent = true;
    }
    if (o->rot_ticket && !o->rot_cancel_sent) {
        if (gb_reactor_cancel(o->service->reactor, o->service->owner, o->rot_ticket, o,
                              &o->rot_cancel) == 0)
            o->rot_cancel_sent = true;
    }
}

static int arm_rotation(struct gb_wall_output_state *o, uint64_t due)
{
    struct gb_wall_service *s = o->service;
    if (o->closing || s->closing || o->preview_owned || !o->boot_complete || !o->interval_ns ||
        o->item_count < 2u || (o->gamemode && s->gamemode_active)) {
        disarm_rotation(o);
        return 0;
    }
    if (!o->prewarm_ticket && !o->prewarm_cancel && o->interval_ns > ROTATION_PREWARM_LEAD_NS) {
        uint64_t pw_due = due > ROTATION_PREWARM_LEAD_NS ? due - ROTATION_PREWARM_LEAD_NS : due;
        o->prewarm_cancel_sent = false;
        (void)gb_reactor_at(s->reactor, s->owner, pw_due, o, &o->prewarm_ticket);
    }
    if (o->rot_ticket)
        return 0;
    if (o->rot_cancel)
        return 0;
    o->rot_due = due;
    o->rot_cancel_sent = false;
    return gb_reactor_at(s->reactor, s->owner, due, o, &o->rot_ticket);
}

static int arm_rotation_fresh(struct gb_wall_output_state *o)
{
    if (!o->interval_ns || o->item_count < 2u) {
        disarm_rotation(o);
        return 0;
    }
    uint64_t now = 0, due = 0;
    int r = gb_sys_monotonic(&now);
    if (r)
        return r;
    if (ckd_add(&due, now, o->interval_ns))
        due = UINT64_MAX - 1u;
    return arm_rotation(o, due);
}

static void trigger_cycle(struct gb_wall_output_state *o);

static int rotation_fired(void *ctx, const struct gb_io_event *ev)
{
    struct gb_wall_output_state *o = ctx;
    struct gb_wall_service *s = o->service;
    if (ev->owner != s->owner)
        return -EPROTO;
    if (o->prewarm_cancel && ev->ticket == o->prewarm_cancel) {
        int r = gb_reactor_retire(s->reactor, s->owner, o->prewarm_cancel);
        o->prewarm_cancel = 0;
        s->dirty = true;
        return r;
    }
    if (o->prewarm_ticket && ev->ticket == o->prewarm_ticket) {
        int r = gb_reactor_retire(s->reactor, s->owner, o->prewarm_ticket);
        bool canceled = o->prewarm_cancel_sent;
        o->prewarm_ticket = 0;
        o->prewarm_cancel_sent = false;
        s->dirty = true;
        if (r)
            return r;
        if (ev->result == -ECANCELED || canceled || o->closing || s->closing)
            return 0;
        if (ev->result < 0 && ev->result != -ETIME)
            return ev->result;
        if (!o->gamemode || !s->gamemode_active)
            o->prewarm_gpu_due = true;
        return 0;
    }
    if (o->rot_cancel && ev->ticket == o->rot_cancel) {
        int r = gb_reactor_retire(s->reactor, s->owner, o->rot_cancel);
        o->rot_cancel = 0;
        s->dirty = true;
        return r;
    }
    if (!o->rot_ticket || ev->ticket != o->rot_ticket)
        return -ESTALE;
    int r = gb_reactor_retire(s->reactor, s->owner, o->rot_ticket);
    bool canceled = o->rot_cancel_sent;
    o->rot_ticket = 0;
    o->rot_cancel_sent = false;
    s->dirty = true;
    if (r)
        return r;
    if (ev->result == -ECANCELED || canceled || o->closing || s->closing)
        return 0;
    if (ev->result < 0 && ev->result != -ETIME)
        return ev->result;

    uint64_t now = 0;
    if (gb_sys_monotonic(&now) == 0 && o->interval_ns) {
        uint64_t next_due = rotation_after(o->rot_due, now, o->interval_ns);
        trigger_cycle(o);
        return arm_rotation(o, next_due);
    }
    return 0;
}

static void on_portal_gamemode(void *ctx, bool active)
{
    struct gb_wall_service *s = ctx;
    if (s->gamemode_active == active)
        return;
    s->gamemode_active = active;
    s->dirty = true;
    for (struct gb_wall_output_state *o = s->outputs; o; o = o->next) {
        if (o->closing || !o->gamemode)
            continue;
        if (active) {
            disarm_rotation(o);
        } else {
            (void)arm_rotation_fresh(o);
            if (o->pending_cycle && o->t_state == T_IDLE)
                trigger_cycle(o);
        }
    }
}

static void on_portal_appearance(void *ctx, bool dark)
{
    struct gb_wall_service *s = ctx;
    s->desktop_dark = dark;
}

static struct gb_wall_output_state *find_output_by_gpu_id(struct gb_wall_service *s, uint64_t id)
{
    for (struct gb_wall_output_state *o = s->outputs; o; o = o->next)
        if (o->gpu_output_id == id)
            return o;
    return nullptr;
}

static void retire_import_ptr(struct gb_wall_output_state *o, struct gb_dmabuf_import **imp)
{
    if (!imp || !*imp)
        return;
    struct retiring_import *node = calloc(1, sizeof *node);
    if (node) {
        node->import = *imp;
        node->next = o->retiring;
        o->retiring = node;
        *imp = nullptr;
    } else {
        (void)gb_dmabuf_import_destroy(imp);
    }
}

static void move_slot_to_retiring(struct gb_wall_output_state *o, unsigned idx)
{
    struct wall_slot *sl = &o->slots[idx];
    retire_import_ptr(o, &sl->import);
    *sl = (struct wall_slot){};
}

static int drain_retiring_imports(struct gb_wall_output_state *o)
{
    int work = 0;
    for (struct retiring_import **link = &o->retiring; *link;) {
        struct retiring_import *node = *link;
        int r = gb_dmabuf_import_destroy(&node->import);
        if (r == -EBUSY || r == -EAGAIN) {
            if (r == -EAGAIN)
                o->service->dirty = true;
            link = &node->next;
            continue;
        }
        if (r < 0)
            return r;
        *link = node->next;
        free(node);
        ++work;
    }
    return work;
}

static int ensure_decoder_started(struct gb_wall_service *s)
{
    if (s->decoder && !s->decoder_stopping)
        return 0;
    if (s->decoder)
        return -EAGAIN; /* Wait for retiring decoder to close first. */

    char *exe = nullptr;
    int r = gb_bundle_path("gaybar-wallpaper-decode", &exe);
    if (r)
        return r;

    uint64_t epoch = 0, now = 0, deadline = 0;
    r = gb_epoch_reserve(s->epochs, 1, &epoch);
    if (!r)
        r = gb_sys_monotonic(&now);
    if (!r && ckd_add(&deadline, now, WORKER_OP_TIMEOUT_NS))
        r = -EOVERFLOW;
    if (!r) {
        struct gb_preparer_limits lim = {
            .artifact_bytes = CACHE_HIGH_WATERMARK,
            .max_input_bytes = GB_WALL_PREP_MAX_INPUT,
            .max_output_bytes = GB_WALL_DECODE_REPLY_WIRE,
        };
        r = gb_worker_start_file_preparer(&s->decoder, s->reactor, epoch, exe, s->cache.directory,
                                          &lim, deadline);
    }
    free(exe);
    if (r && !s->decoder)
        return r;
    if (s->decoder)
        (void)gb_worker_observe(s->decoder, mark_dirty, s);
    s->decoder_ready = false;
    s->decoder_busy = false;
    s->decoder_stopping = false;
    s->pending_decode_kind = PDEC_NONE;
    return r;
}

static int ensure_gpu_worker(struct gb_wall_service *s, struct gb_worker **slot, bool *ready_flag,
                             bool *busy_flag)
{
    if (*slot)
        return 0;
    char *exe = nullptr;
    int r = gb_bundle_path("gaybar-wallpaper", &exe);
    if (r)
        return r;

    uint64_t epoch = 0, now = 0, deadline = 0;
    r = gb_epoch_reserve(s->epochs, 1, &epoch);
    if (!r)
        r = gb_sys_monotonic(&now);
    if (!r && ckd_add(&deadline, now, WORKER_OP_TIMEOUT_NS))
        r = -EOVERFLOW;
    if (!r) {
        struct gb_preparer_limits lim = {
            .artifact_bytes = 64u << 20,
            .max_input_bytes = GB_WALL_GPU_MAX_INPUT,
            .max_output_bytes = GB_WALL_GPU_REPLY_WIRE,
        };
        r = gb_worker_start_gpu(slot, s->reactor, epoch, exe, &lim, deadline);
    }
    free(exe);
    if (r && !*slot)
        return r;
    if (*slot)
        (void)gb_worker_observe(*slot, mark_dirty, s);
    *ready_flag = false;
    *busy_flag = false;
    return r;
}

static int prewarm_exited(void *ctx, const struct gb_io_event *ev)
{
    struct gb_wall_prewarm_watch *pw = ctx;
    struct gb_wall_service *s = pw->service;
    if (ev->owner != s->owner)
        return -EPROTO;
    if (pw->cancel && ev->ticket == pw->cancel) {
        int r = gb_reactor_retire(s->reactor, s->owner, pw->cancel);
        pw->cancel = 0;
        if (!pw->ticket) {
            if (pw->source)
                (void)gb_reactor_source_release(s->reactor, s->owner, pw->source);
            if (pw->pidfd >= 0) {
                (void)pidfd_send_signal(pw->pidfd, SIGKILL, nullptr, 0);
                siginfo_t si = {};
                while (waitid(P_PIDFD, (id_t)pw->pidfd, &si, WEXITED) < 0 && errno == EINTR) {
                }
                close(pw->pidfd);
            }
            if (s->prewarm == pw)
                s->prewarm = nullptr;
            free(pw);
        }
        s->dirty = true;
        return r;
    }
    if (!pw->ticket || ev->ticket != pw->ticket)
        return -ESTALE;
    int r = gb_reactor_retire(s->reactor, s->owner, pw->ticket);
    pw->ticket = 0;
    if (pw->cancel) {
        s->dirty = true;
        return r;
    }
    int rel = pw->source ? gb_reactor_source_release(s->reactor, s->owner, pw->source) : 0;
    if (!r)
        r = rel;
    siginfo_t si = {};
    while (waitid(P_PIDFD, (id_t)pw->pidfd, &si, WEXITED) < 0 && errno == EINTR) {
    }
    close(pw->pidfd);
    uint32_t mask = pw->mask;
    if (s->prewarm == pw)
        s->prewarm = nullptr;
    free(pw);

    if (!s->closing) {
        if (ev->result != -ECANCELED && si.si_code == CLD_EXITED && si.si_status == 0) {
            s->reload_warm_mask |= mask;
            s->reload_warm_pending = true;
        } else if (ev->result != -ECANCELED) {
            /* Even if --prewarm could not write a disk cache (e.g. read-only HOME),
             * reload_warm_pending with reload_cache=1 triggers the worker fallback. */
            s->reload_warm_mask |= mask;
            s->reload_warm_pending = true;
        }
    }
    s->dirty = true;
    return r;
}

static int start_prewarm_child(struct gb_wall_service *s, uint32_t mask)
{
    if (s->prewarm || s->closing || !mask)
        return 0;
    char *exe = nullptr;
    int r = gb_bundle_path("gaybar-wallpaper", &exe);
    if (r)
        return r;

    char sel_buf[32], mask_buf[32];
    snprintf(sel_buf, sizeof sel_buf, "%u", s->gpu_selected_index);
    snprintf(mask_buf, sizeof mask_buf, "0x%x", mask);

    struct gb_wall_prewarm_watch *pw = calloc(1, sizeof *pw);
    if (!pw) {
        free(exe);
        return -ENOMEM;
    }
    pw->sink.accept = prewarm_exited;
    pw->service = s;
    pw->pidfd = -1;
    pw->mask = mask;

    posix_spawn_file_actions_t actions;
    r = posix_spawn_file_actions_init(&actions);
    if (!r) {
        r = posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
        if (!r && !getenv("GAYBAR_WALLPAPER_VALIDATION") && !getenv("VK_LOADER_DEBUG"))
            r = posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
        if (!r)
            r = posix_spawn_file_actions_addclosefrom_np(&actions, 3);
        if (!r) {
            char *args[] = {exe, "--prewarm", sel_buf, mask_buf, nullptr};
            r = pidfd_spawn(&pw->pidfd, exe, &actions, nullptr, args, environ);
        }
        posix_spawn_file_actions_destroy(&actions);
    }
    free(exe);
    if (r) {
        free(pw);
        return -r;
    }

    r = gb_reactor_source_duplicate(s->reactor, s->owner, pw->pidfd, &pw->source);
    if (!r)
        r = gb_reactor_watch(s->reactor, s->owner, pw->source, POLLIN, false, pw, &pw->ticket);
    if (r) {
        if (pw->source)
            (void)gb_reactor_source_release(s->reactor, s->owner, pw->source);
        (void)pidfd_send_signal(pw->pidfd, SIGKILL, nullptr, 0);
        siginfo_t si = {};
        while (waitid(P_PIDFD, (id_t)pw->pidfd, &si, WEXITED) < 0 && errno == EINTR) {
        }
        close(pw->pidfd);
        free(pw);
        return r;
    }
    s->prewarm = pw;
    return 0;
}

static void cancel_prewarm_child(struct gb_wall_service *s)
{
    struct gb_wall_prewarm_watch *pw = s->prewarm;
    if (!pw || pw->cancel_sent)
        return;
    (void)pidfd_send_signal(pw->pidfd, SIGTERM, nullptr, 0);
    if (pw->ticket && gb_reactor_cancel(s->reactor, s->owner, pw->ticket, pw, &pw->cancel) == 0) {
        pw->cancel_sent = true;
    }
}

static uint32_t output_expected_material_mask(const struct gb_wall_output_state *o)
{
    if (!o->transition_on || (o->item_count < 2u && !o->boot_complete))
        return 0;
    uint32_t style = o->style == 1u ? GB_WALL_VK_REGULAR_MATERIAL : GB_WALL_VK_CLEAR_MATERIAL;
    uint32_t groups = GB_WALL_VK_COMMON_MATERIAL | style;
    if (o->tint.present)
        groups |= GB_WALL_VK_TINTED_MATERIAL;
    return groups;
}

static void cancel_output_decode(struct gb_wall_output_state *o)
{
    o->decode_queued = false;
    if (o->decode_source_fd >= 0) {
        close(o->decode_source_fd);
        o->decode_source_fd = -1;
    }
    close_image_source(&o->decoded_source);
}

static int prepare_output_image(struct gb_wall_output_state *o, bool verify_visible)
{
    struct gb_wall_service *s = o->service;
    if (o->closing || s->closing || !o->item_count || !o->pixel_w || !o->pixel_h)
        return 0;
    if (o->decode_inflight) {
        /* Let in-flight RPC finish; result handler checks current geometry/item. */
        return 0;
    }
    cancel_output_decode(o);
    o->verify_visible = verify_visible;

    struct gb_wall_item *item = &o->owned_items[o->current_index];
    size_t pixels = 0, raw_sz = 0;
    if (ckd_mul(&pixels, (size_t)o->pixel_w, (size_t)o->pixel_h) || ckd_mul(&raw_sz, pixels, 4u) ||
        !raw_sz) {
        preview_fail(s, "output extent exceeds addressable storage", -EOVERFLOW);
        return -EOVERFLOW;
    }

    int src_fd = open(item->filename, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (src_fd < 0) {
        int err = -errno;
        fprintf(stderr, "[wallpaper] could not open %s: %s\n", item->filename, strerror(-err));
        preview_fail(s, "wallpaper source open failed", err);
        return 0;
    }

    struct stat st = {};
    struct gb_content_id id = {};
    bool have_id = false;
    if (fstat(src_fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
        if (item->has_cached_id && (uint64_t)st.st_size == item->cached_size &&
            st.st_mtim.tv_sec == item->mtime_sec &&
            (uint32_t)st.st_mtim.tv_nsec == item->mtime_nsec &&
            st.st_ctim.tv_sec == item->ctime_sec &&
            (uint32_t)st.st_ctim.tv_nsec == item->ctime_nsec) {
            id = item->cached_id;
            have_id = true;
        } else if (gb_content_identify(src_fd, UINT64_MAX, &id) == 0) {
            item->cached_size = (uint64_t)st.st_size;
            item->mtime_sec = st.st_mtim.tv_sec;
            item->mtime_nsec = (uint32_t)st.st_mtim.tv_nsec;
            item->ctime_sec = st.st_ctim.tv_sec;
            item->ctime_nsec = (uint32_t)st.st_ctim.tv_nsec;
            item->cached_id = id;
            item->has_cached_id = true;
            have_id = true;
        }
    }

    if (have_id) {
        if (verify_visible && o->boot_complete &&
            same_image_source(&o->current_source, o->pixel_w, o->pixel_h, item->fit, item->crop,
                              id.bytes)) {
            close(src_fd);
            o->verify_visible = false;
            if (o->pending_cycle)
                trigger_cycle(o);
            return 1;
        }
        if (s->cache.directory >= 0) {
            char key[GB_WALL_CACHE_NAME];
            gb_wall_cache_key(key, &id, o->pixel_w, o->pixel_h, item->fit, item->crop);
            int hit_fd = gb_wall_cache_read(&s->cache, key, raw_sz);
            if (hit_fd >= 0) {
                close(src_fd);
                o->decoded_source = (struct wall_image_source){
                    .fd = hit_fd,
                    .width = (int32_t)o->pixel_w,
                    .height = (int32_t)o->pixel_h,
                    .fit = item->fit,
                    .crop = item->crop,
                };
                memcpy(o->decoded_source.digest, id.bytes, 32);
                s->dirty = true;
                return 1;
            }
        }
    }

    /* Cache miss: queue ephemeral helper decode. */
    o->decode_source_fd = src_fd;
    o->decode_req_w = o->pixel_w;
    o->decode_req_h = o->pixel_h;
    o->decode_req_fit = item->fit;
    o->decode_req_crop = item->crop;
    o->decode_item_index = o->current_index;
    o->decode_queued = true;
    s->dirty = true;
    return 1;
}

static void begin_decoded_upload(struct gb_wall_output_state *o)
{
    struct gb_wall_service *s = o->service;
    if (o->decoded_source.fd < 0)
        return;
    if ((uint32_t)o->decoded_source.width != o->pixel_w ||
        (uint32_t)o->decoded_source.height != o->pixel_h) {
        close_image_source(&o->decoded_source);
        (void)prepare_output_image(o, false);
        return;
    }

    bool first_boot = !o->boot_complete;
    bool immediate = first_boot || !o->transition_on || o->current_source.fd < 0;
    close_image_source(&o->pending_source);
    o->pending_source = o->decoded_source;
    o->decoded_source = (struct wall_image_source){.fd = -1};
    o->transition_immediate = immediate;

    if (immediate) {
        o->t_state = T_UPLOAD_STATIC;
    } else {
        if (o->preview_owned) {
            o->preview_state = 0;
            o->preview_active = true;
            o->reveal_origin[0] = 640.0 / (double)o->pixel_w;
            o->reveal_origin[1] = 360.0 / (double)o->pixel_h;
            o->transition_reverse = false;
        } else {
            double rx = 0.25 + 0.5 * (double)(gb_wall_rng_next(&s->rng) >> 11) * 0x1p-53;
            double ry = 0.25 + 0.5 * (double)(gb_wall_rng_next(&s->rng) >> 11) * 0x1p-53;
            float cx = (float)(rx * (double)o->pixel_w);
            float cy = (float)(ry * (double)o->pixel_h);
            o->reveal_origin[0] = (double)(cx / (float)o->pixel_w);
            o->reveal_origin[1] = (double)(cy / (float)o->pixel_h);
        }
        o->t_state = T_STAGE_CURRENT;
    }
    s->dirty = true;
}

static void trigger_cycle(struct gb_wall_output_state *o)
{
    struct gb_wall_service *s = o->service;
    if (o->closing || s->closing || !o->item_count) {
        o->pending_cycle = false;
        o->prewarm_gpu_due = false;
        return;
    }
    if (!o->boot_complete || o->decode_queued || o->decode_inflight || o->decoded_source.fd >= 0 ||
        o->t_state != T_IDLE || (o->gamemode && s->gamemode_active)) {
        o->pending_cycle = true;
        return;
    }
    o->pending_cycle = false;
    o->prewarm_gpu_due = false;
    if (o->randomize) {
        if (o->item_count > 1u) {
            size_t next = (size_t)gb_wall_rng_bounded(&s->rng, o->item_count - 1u);
            o->current_index = next + (size_t)(next >= o->current_index);
        }
    } else {
        o->current_index = (o->current_index + 1u) % o->item_count;
    }
    (void)prepare_output_image(o, false);
}

static int apply_active_plan_to_output(struct gb_wall_output_state *o,
                                       const struct gb_wall_output_plan *plan, bool initial)
{
    struct gb_wall_service *s = o->service;
    size_t selected = 0;
    if (initial) {
        if (o->preview_owned) {
            selected = 0;
        } else if (plan->randomize && plan->item_count) {
            selected = (size_t)gb_wall_rng_bounded(&s->rng, plan->item_count);
        }
    } else {
        selected = gb_wall_plan_retain_occurrence(o->owned_items, o->item_count, o->current_index,
                                                  plan, &s->rng);
    }

    uint64_t prev_interval = o->interval_ns;
    bool prev_gamemode = o->gamemode;
    bool prev_multi = o->item_count > 1u;

    int r = copy_output_plan(o, plan);
    if (r)
        return r;
    o->current_index = selected;

    if (o->preview_owned) {
        o->interval_ns = 0;
        o->gamemode = false;
        o->randomize = false;
        o->transition_on = true;
    }

    uint32_t expected_mat = output_expected_material_mask(o);
    s->prewarm_wanted_mask |= expected_mat;

    bool rearm = initial || prev_interval != o->interval_ns || prev_gamemode != o->gamemode ||
                 prev_multi != (o->item_count > 1u);
    if (rearm) {
        disarm_rotation(o);
        if (o->boot_complete)
            (void)arm_rotation_fresh(o);
    }
    return 0;
}

static void close_output_state(struct gb_wall_output_state *o)
{
    if (o->closing)
        return;
    o->closing = true;
    if (o->preview_owned)
        preview_fail(o->service, "capture output closed before completion", -ENODEV);
    disarm_rotation(o);
    cancel_output_decode(o);
    bool had_backdrop = o->backdrop_revision != 0;
    o->backdrop_revision = 0;
    discard_backdrop_frames(o);
    close_image_source(&o->current_source);
    close_image_source(&o->pending_source);
    if (o->fb_batch) {
        gb_gpu_batch_release(o->fb_batch);
        o->fb_batch = nullptr;
        o->fb_piece = nullptr;
    }
    for (unsigned k = 0; k < 2; ++k)
        move_slot_to_retiring(o, k);
    retire_import_ptr(o, &o->displayed_import);
    if (o->surface)
        (void)gb_surface_close(o->surface);
    if (o->gpu_known)
        o->needs_gpu_drop = true;
    o->service->dirty = true;
    if (had_backdrop && o->service->on_backdrop_change)
        o->service->on_backdrop_change(o->service->backdrop_context, o->shell_identity);
}

static int reconcile_outputs(struct gb_wall_service *s)
{
    if (!s->shell || s->closing)
        return 0;
    uint64_t rev = gb_shell_catalog_revision(s->shell);
    uint32_t count = gb_shell_output_count(s->shell);
    struct gb_output_info stack_infos[16];
    struct gb_output_info *infos = stack_infos;
    if (count > 16u) {
        infos = calloc(count, sizeof *infos);
        if (!infos)
            return -ENOMEM;
    }
    int r = gb_shell_outputs(s->shell, infos, count, &count, &rev);
    if (r < 0) {
        if (infos != stack_infos)
            free(infos);
        return r == -ENOSPC ? 0 : r;
    }
    s->catalog_revision = rev;

    /* Close outputs whose Wayland wl_output disappeared or lacks an active plan. */
    for (struct gb_wall_output_state *o = s->outputs; o; o = o->next) {
        if (o->closing)
            continue;
        const struct gb_output_info *found = nullptr;
        for (uint32_t i = 0; i < count; ++i) {
            if (infos[i].identity == o->shell_identity && infos[i].active) {
                found = &infos[i];
                break;
            }
        }
        const struct gb_wall_output_plan *matched =
            (found && found->ready && found->name && s->active_plan)
                ? gb_wall_plan_match_output(s->active_plan, found->name)
                : nullptr;
        if (!found || !s->active_plan || (found->ready && (!matched || !matched->item_count))) {
            close_output_state(o);
        }
    }

    if (s->active_plan) {
        for (uint32_t i = 0; i < count; ++i) {
            const struct gb_output_info *info = &infos[i];
            if (!info->active || !info->ready || info->error || !info->name)
                continue;
            struct gb_wall_output_state *existing = nullptr;
            for (struct gb_wall_output_state *o = s->outputs; o; o = o->next) {
                if (!o->closing && o->shell_identity == info->identity) {
                    existing = o;
                    break;
                }
            }
            if (existing)
                continue;

            const struct gb_wall_output_plan *plan =
                gb_wall_plan_match_output(s->active_plan, info->name);
            if (!plan || !plan->item_count) {
                if (s->preview_capture && !s->preview_output_claimed)
                    preview_fail(s, "no configured wallpapers for capture output", -ENODATA);
                continue;
            }
            if (s->preview_capture) {
                if (s->preview_output_claimed)
                    continue;
                if (plan->item_count != 2u) {
                    s->preview_output_claimed = true;
                    preview_fail(s, "capture config does not contain two wallpapers", -EINVAL);
                    continue;
                }
            }

            struct gb_wall_output_state *o = calloc(1, sizeof *o);
            if (!o) {
                if (infos != stack_infos)
                    free(infos);
                return -ENOMEM;
            }
            *o = (struct gb_wall_output_state){
                .rot_sink = {.accept = rotation_fired},
                .service = s,
                .shell_identity = info->identity,
                .gpu_output_id = ++s->next_output_id,
                .name = strdup(info->name),
                .current_source = {.fd = -1},
                .pending_source = {.fd = -1},
                .decoded_source = {.fd = -1},
                .decode_source_fd = -1,
                .preview_owned = s->preview_capture && !s->preview_output_claimed,
            };
            if (!o->name) {
                free(o);
                if (infos != stack_infos)
                    free(infos);
                return -ENOMEM;
            }
            if (o->preview_owned)
                s->preview_output_claimed = true;

            r = apply_active_plan_to_output(o, plan, true);
            if (r) {
                free(o->name);
                free(o);
                if (infos != stack_infos)
                    free(infos);
                return r;
            }
            o->next = s->outputs;
            s->outputs = o;
            s->dirty = true;
        }
    }

    if (infos != stack_infos)
        free(infos);
    return 0;
}

static int issue_gpu_bytes(struct gb_worker *worker, const void *payload, uint32_t len, int fd,
                           uint64_t *seq_out)
{
    uint64_t now = 0, end = 0;
    int r = gb_sys_monotonic(&now);
    if (r)
        return r;
    if (ckd_add(&end, now, WORKER_OP_TIMEOUT_NS))
        return -EOVERFLOW;
    return fd >= 0 ? gb_worker_invoke_resource(worker, payload, len, fd, end, seq_out)
                   : gb_worker_invoke(worker, payload, len, end, seq_out);
}

static int issue_gpu_init_device(struct gb_worker *worker, const char *selector, int preview_dir_fd,
                                 uint64_t *seq_out)
{
    struct gb_wall_req_init_device req = {.op = GB_WALL_OP_INIT_DEVICE};
    const char *sel = selector ? selector : "";
    size_t slen = strlen(sel);
    if (slen >= sizeof req.selector)
        return -ENAMETOOLONG;
    req.selector_bytes = (uint32_t)slen;
    memcpy(req.selector, sel, slen + 1u);
    return issue_gpu_bytes(worker, &req, sizeof req, preview_dir_fd, seq_out);
}

static int write_preview_manifest(struct gb_wall_service *s, const struct gb_wall_output_state *o)
{
    int fd = openat(s->preview_dir_fd, "frames.json",
                    O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0)
        return -errno;
    int n = dprintf(fd,
                    "{\"width\":%u,\"height\":%u,\"frames\":%u,"
                    "\"format\":\"BGRA8 top-left\",\"callbacks\":%u,"
                    "\"scene_clock_start\":%.17g,\"duration_seconds\":%.17g}\n",
                    o->pixel_w, o->pixel_h, s->preview_swaps, s->preview_callbacks,
                    (double)o->anim_start_ns * 1e-9, (double)o->duration_ns * 1e-9);
    int close_rc = close(fd);
    if (n < 0 || close_rc < 0)
        return -EIO;
    printf("Preview complete: %u full-color frames (%ux%u).\n", s->preview_swaps, o->pixel_w,
           o->pixel_h);
    fflush(stdout);
    return 0;
}

static int commit_rendered_slot(struct gb_wall_output_state *o, unsigned slot_idx,
                                const struct gb_wall_gpu_reply *rep)
{
    struct gb_wall_service *s = o->service;
    bool first_boot = !o->boot_complete;

    if (o->closing || o->needs_gpu_resize || slot_idx >= 2u ||
        o->slots[slot_idx].phase != SLOT_READY || !o->slots[slot_idx].import)
        return -ESTALE;

    if (!o->preview_active && (rep->flags & GB_WALL_REPLY_FLAG_NOOP)) {
        gb_dmabuf_wallpaper_cancel(o->slots[slot_idx].import);
        if (!o->step_finished) {
            struct gb_surface_status st = {};
            if (gb_surface_get_status(o->surface, &st) == 0)
                (void)gb_surface_pace(o->surface, st.frames);
            o->t_state = T_RUNNING;
            return 0;
        }
    } else {
        if (o->content_seq == UINT64_MAX)
            return -EOVERFLOW;
        int r = gb_surface_invalidate(o->surface, ++o->content_seq);
        if (r)
            return r;
        struct gb_surface_status st = {};
        r = gb_surface_get_status(o->surface, &st);
        if (r)
            return r;
        if (st.closed || !st.configured || st.geometry.pixel_width != o->pixel_w ||
            st.geometry.pixel_height != o->pixel_h)
            return -ESTALE;

        if (st.geometry.width <= (uint32_t)(INT32_MAX / 120) &&
            st.geometry.height <= (uint32_t)(INT32_MAX / 120)) {
            struct gb_sp120_rect opaque = {
                0,
                0,
                (int32_t)(st.geometry.width * 120u),
                (int32_t)(st.geometry.height * 120u),
            };
            (void)gb_surface_stage_frame_regions(o->surface, nullptr, 0, &opaque, 1u);
        }

        struct gb_damage dmg = {};
        if (rep->damage[2] > 0 && rep->damage[3] > 0) {
            dmg.count = 1u;
            dmg.rects[0] = (struct gb_damage_rect){
                .l = rep->damage[0],
                .t = rep->damage[1],
                .r = rep->damage[0] + rep->damage[2],
                .b = rep->damage[1] + rep->damage[3],
            };
        } else {
            dmg.count = 0u;
        }

        bool req_frame = !o->step_finished;
        r = gb_dmabuf_wallpaper_commit(o->slots[slot_idx].import, &st.geometry, o->uploaded_fb_gen,
                                       rep->acquire_point, rep->release_point, req_frame, &dmg);
        if (r)
            return r;
        retire_import_ptr(o, &o->displayed_import);
        o->last_committed_slot = (uint8_t)slot_idx;
        o->has_committed_slot = true;
    }

    if (o->preview_active) {
        ++s->preview_swaps;
        if (!o->step_finished)
            ++o->preview_state;
    }

    if (o->step_finished) {
        if (first_boot)
            o->boot_complete = true;
        o->t_state = T_PROMOTING;
    } else {
        o->t_state = T_RUNNING;
    }
    return 0;
}

static int commit_step(struct gb_wall_output_state *o, uint8_t slot,
                       const struct gb_wall_gpu_reply *rep)
{
    int cr = commit_rendered_slot(o, slot, rep);
    if (cr) {
        if (o->explicit_sync && !(rep->flags & GB_WALL_REPLY_FLAG_NOOP))
            o->slots[slot].drop_pending = true;
        if (cr == -ESTALE || cr == -EAGAIN)
            o->t_state = T_RUNNING;
        else {
            preview_fail(o->service, "Wayland wallpaper commit failed", cr);
            o->t_state = T_ABORTING;
        }
    }
    return cr;
}

static bool present_step(struct gb_wall_output_state *o)
{
    struct gb_wall_service *s = o->service;
    s->dirty = true;
    if (commit_step(o, o->ready_slot, &o->ready_rep)) {
        discard_backdrop_frame(&o->next_frame);
        if (s->on_backdrop_change)
            s->on_backdrop_change(s->backdrop_context, o->shell_identity);
        return false;
    }
    discard_backdrop_frame(&o->displayed_frame);
    o->displayed_frame = o->next_frame;
    o->next_frame = (struct gb_wall_backdrop_frame){};
    return true;
}

bool gb_wall_finish_frame(struct gb_wall_service *s)
{
    uint64_t revision = s->reading_frame;
    if (!revision)
        return false;
    for (struct gb_wall_output_state *o = s->outputs; o; o = o->next) {
        if (o->closing || o->shell_identity != s->reading_output)
            continue;
        if (o->t_state == T_COMMIT_STEP && o->next_frame.revision == revision)
            return present_step(o);
        if (o->displayed_frame.revision == revision || o->backdrop_revision == revision)
            return true;
    }
    return false;
}

int gb_wall_flush_frames(struct gb_wall_service *s, uint64_t binding)
{
    if (!s->pending_frames)
        return 0;
    int work = 0;
    s->pending_frames = false;
    for (struct gb_wall_output_state *o = s->outputs; o; o = o->next) {
        if (o->closing || o->t_state != T_COMMIT_STEP)
            continue;
        /* Never wait for a callback, storage, or an occluded surface.
         * Only an already submitted draw or endpoint bind can defer it. */
        if (o->next_frame.revision == binding ||
            (s->reading_frame && (o->next_frame.revision == s->reading_frame ||
                                  o->displayed_frame.revision == s->reading_frame ||
                                  o->preceding_draw == s->reading_frame))) {
            s->pending_frames = true;
            continue;
        }
        (void)present_step(o);
        ++work;
    }
    return work;
}

static void publish_backdrop(struct gb_wall_output_state *o, uint64_t endpoint)
{
    struct gb_wall_service *s = o->service;
    if (o->current_source.fd >= 0 && o->wl_w && o->wl_h && gb_scale_canonical(o->raster_scale)) {
        o->backdrop_wl_w = o->wl_w;
        o->backdrop_wl_h = o->wl_h;
        o->backdrop_scale = o->raster_scale;
        o->backdrop_revision = endpoint ? endpoint : ++s->next_backdrop_revision;
    } else {
        o->backdrop_revision = 0;
    }
    if (s->on_backdrop_change)
        s->on_backdrop_change(s->backdrop_context, o->shell_identity);
}

static void complete_output_promotion(struct gb_wall_output_state *o)
{
    struct gb_wall_service *s = o->service;
    bool was_first_boot = (o->current_source.fd < 0);
    uint64_t endpoint = o->displayed_frame.endpoint ? o->displayed_frame.revision : 0;
    discard_backdrop_frames(o);
    close_image_source(&o->current_source);
    o->current_source = o->pending_source;
    o->pending_source = (struct wall_image_source){.fd = -1};
    o->boot_complete = true;
    o->prewarm_gpu_due = false;
    o->t_state = T_IDLE;
    publish_backdrop(o, endpoint);

    if (o->preview_active) {
        o->preview_active = false;
        int mr = write_preview_manifest(s, o);
        if (mr)
            preview_fail(s, "could not write frames.json", mr);
        else {
            s->preview_error = 0;
            s->preview_complete = true;
        }
        return;
    }

    if (was_first_boot)
        (void)arm_rotation_fresh(o);

    if (o->pending_reload && s->active_plan) {
        o->pending_reload = false;
        const struct gb_wall_output_plan *pl = gb_wall_plan_match_output(s->active_plan, o->name);
        if (!pl || !pl->item_count) {
            close_output_state(o);
            return;
        }
        if (apply_active_plan_to_output(o, pl, false) == 0)
            (void)prepare_output_image(o, true);
        return;
    }

    if ((was_first_boot && o->preview_owned) || o->pending_cycle)
        trigger_cycle(o);
}

static int handle_gpu_notice(struct gb_wall_service *s, const struct gb_worker_notice *nt)
{
    if (nt->kind == GB_WORKER_NOTICE_READY) {
        s->gpu_ready = true;
        s->dirty = true;
        return 1;
    }
    if (nt->kind == GB_WORKER_NOTICE_GPU_LOSS) {
        s->dirty = true;
        return 1;
    }
    if (nt->kind == GB_WORKER_NOTICE_FAILED) {
        s->gpu_busy = false;
        if (s->closing || s->gpu_stopping) {
            s->dirty = true;
            return 1;
        }
        int err = nt->status < 0 ? nt->status : -EIO;
        if (s->staged && !s->stage_gpu_ready) {
            s->stage_error = err;
        } else {
            preview_fail(s, "GPU worker failed", err);
            s->runtime_error = err;
        }
        s->dirty = true;
        return 1;
    }
    if (nt->kind == GB_WORKER_NOTICE_CLOSED) {
        s->gpu_busy = false;
        s->gpu_ready = false;
        s->gpu_device_ready = false;
        (void)gb_worker_destroy(&s->gpu);
        s->gpu_stopping = false;
        s->dirty = true;
        return 1;
    }
    if (nt->kind != GB_WORKER_NOTICE_RESULT)
        return 0;

    int res_fd = -1;
    if (nt->has_resource) {
        int tr = gb_worker_take_resource(s->gpu, nt->sequence, &res_fd);
        if (tr < 0)
            res_fd = -1;
    }

    enum pending_gpu_kind kind = s->pending_gpu_kind;
    uint64_t out_id = s->pending_gpu_output_id;
    uint8_t slot_idx = s->pending_slot;
    s->gpu_busy = false;
    s->pending_gpu_kind = PGPU_NONE;
    s->dirty = true;

    struct gb_wall_gpu_reply rep = {};
    if (!nt->bytes || nt->length < GB_WALL_GPU_REPLY_WIRE ||
        gb_get_u32(nt->bytes) != sizeof(struct gb_wall_gpu_reply)) {
        if (res_fd >= 0)
            close(res_fd);
        preview_fail(s, "malformed GPU worker reply", -EPROTO);
        return -EPROTO;
    }
    memcpy(&rep, nt->bytes + 4, sizeof rep);

    if (rep.kind == GB_WALL_REPLY_DEVICE || rep.kind == GB_WALL_REPLY_MATERIAL ||
        rep.kind == GB_WALL_REPLY_STEP) {
        s->gpu_selected_index = rep.selected_index;
        if (rep.max_image_dimension)
            s->gpu_max_dim = rep.max_image_dimension;
        s->gpu_ready_materials = rep.ready_material_mask;
        if (rep.kind == GB_WALL_REPLY_DEVICE)
            s->gpu_explicit_sync = (rep.flags & GB_WALL_REPLY_FLAG_EXPLICIT_SYNC) != 0;
        s->gpu_has_cache_file = (rep.flags & GB_WALL_REPLY_FLAG_HAS_CACHE_FILE) != 0;
    }
    if (rep.validation_errors > 0) {
        preview_fail(s, "Vulkan validation errors reported", -EIO);
        s->runtime_error = -EIO;
    }

    if (kind == PGPU_INIT_DEVICE) {
        if (res_fd >= 0)
            close(res_fd);
        if (rep.status < 0) {
            if (s->staged)
                s->stage_error = rep.status;
            else
                s->runtime_error = rep.status;
        } else {
            s->gpu_device_ready = true;
            s->stage_gpu_ready = true;
            s->gpu_validated_once = true;
        }
        return 1;
    }

    if (kind == PGPU_LOAD_MATERIAL) {
        if (res_fd >= 0)
            close(res_fd);
        if (rep.status < 0) {
            s->prewarm_failed_mask |= s->prewarm_wanted_mask;
        } else {
            s->disk_warm_materials |= s->gpu_ready_materials;
            if (rep.missing_material_mask != 0)
                (void)start_prewarm_child(s, rep.missing_material_mask);
        }
        for (struct gb_wall_output_state *o = s->outputs; o; o = o->next) {
            if (o->t_state != T_WAIT_MATERIAL || o->closing)
                continue;
            if ((o->required_material_mask & ~s->gpu_ready_materials) == 0) {
                uint64_t now = 0;
                (void)gb_sys_monotonic(&now);
                o->anim_start_ns = now - o->anim_start_ns;
                o->t_state = T_RUNNING;
            } else if (rep.status < 0) {
                preview_fail(s, "glass pipeline compilation failed", rep.status);
                o->t_state = T_ABORTING;
            }
        }
        return 1;
    }

    struct gb_wall_output_state *o = find_output_by_gpu_id(s, out_id);
    if (!o) {
        if (res_fd >= 0)
            close(res_fd);
        return 1;
    }

    switch (kind) {
    case PGPU_UPLOAD_FEEDBACK:
        if (res_fd >= 0)
            close(res_fd);
        if (rep.status < 0) {
            if (o->fb_batch) {
                gb_gpu_batch_release(o->fb_batch);
                o->fb_batch = nullptr;
                o->fb_piece = nullptr;
            }
            preview_fail(s, "DMA-BUF feedback upload failed", rep.status);
        } else if (o->fb_piece) {
            o->fb_piece = gb_gpu_piece_next(o->fb_piece);
            if (!o->fb_piece) {
                o->uploaded_fb_gen = o->sending_fb_gen;
                gb_gpu_batch_release(o->fb_batch);
                o->fb_batch = nullptr;
                o->gpu_known = true;
            }
        }
        break;

    case PGPU_CREATE_OUTPUT:
        if (res_fd >= 0)
            close(res_fd);
        if (rep.status < 0) {
            preview_fail(s, "Vulkan output creation failed", rep.status);
            close_output_state(o);
        } else {
            o->vk_created = true;
            o->gpu_known = true;
            bool gpu_out_explicit = (rep.flags & GB_WALL_REPLY_FLAG_EXPLICIT_SYNC) != 0;
            if (o->view_explicit_sync && !gpu_out_explicit) {
                (void)gb_dmabuf_wallpaper_view_disable_explicit(o->dmabuf_view);
                o->view_explicit_sync = false;
                o->explicit_sync = false;
            } else {
                o->explicit_sync = o->view_explicit_sync && gpu_out_explicit;
            }
            if (!o->boot_complete && !o->decode_queued && !o->decode_inflight &&
                o->decoded_source.fd < 0 && o->pending_source.fd < 0)
                (void)prepare_output_image(o, false);
        }
        break;

    case PGPU_RESIZE_OUTPUT:
        if (res_fd >= 0)
            close(res_fd);
        o->needs_gpu_resize = false;
        if (rep.status < 0) {
            preview_fail(s, "Vulkan output resize failed", rep.status);
            close_output_state(o);
        } else {
            (void)prepare_output_image(o, false);
        }
        break;

    case PGPU_DROP_OUTPUT:
        if (res_fd >= 0)
            close(res_fd);
        o->needs_gpu_drop = false;
        o->gpu_known = false;
        o->vk_created = false;
        break;

    case PGPU_ALLOCATE_SLOT:
    case PGPU_REJECT_SLOT:
        if (rep.status < 0 || res_fd < 0) {
            if (res_fd >= 0)
                close(res_fd);
            o->slots[slot_idx].phase = SLOT_EMPTY;
            preview_fail(s, "DMA-BUF candidate allocation failed",
                         rep.status < 0 ? rep.status : -EIO);
            close_output_state(o);
        } else {
            o->slots[slot_idx].info = rep.image;
            int ir = gb_dmabuf_import_create(&o->slots[slot_idx].import, o->dmabuf_view,
                                             &o->slots[slot_idx].info, res_fd);
            close(res_fd);
            if (ir) {
                o->slots[slot_idx].phase = SLOT_EMPTY;
                preview_fail(s, "Wayland DMA-BUF import create failed", ir);
                close_output_state(o);
            } else {
                o->slots[slot_idx].phase = SLOT_IMPORTING;
            }
        }
        break;

    case PGPU_CONFIRM_SLOT:
        if (res_fd >= 0)
            close(res_fd);
        if (rep.status < 0) {
            move_slot_to_retiring(o, slot_idx);
            preview_fail(s, "slot confirmation failed", rep.status);
        } else if (o->explicit_sync) {
            o->slots[slot_idx].phase = SLOT_EXPORT_ACQ;
        } else {
            int ir = gb_dmabuf_wallpaper_import_arm_implicit(o->slots[slot_idx].import,
                                                             slot_became_writable, o);
            if (ir) {
                move_slot_to_retiring(o, slot_idx);
                preview_fail(s, "implicit sync release arm failed", ir);
            } else {
                o->slots[slot_idx].phase = SLOT_READY;
            }
        }
        break;

    case PGPU_EXPORT_ACQ:
    case PGPU_EXPORT_REL:
        if (rep.status < 0 || res_fd < 0) {
            if (res_fd >= 0)
                close(res_fd);
            move_slot_to_retiring(o, slot_idx);
            preview_fail(s, "DRM syncobj timeline export failed", -EIO);
        } else {
            int ir = gb_dmabuf_import_timeline(o->slots[slot_idx].import, kind == PGPU_EXPORT_ACQ,
                                               res_fd);
            close(res_fd);
            if (ir) {
                move_slot_to_retiring(o, slot_idx);
                preview_fail(s, "Wayland syncobj timeline import failed", ir);
            } else {
                o->slots[slot_idx].phase =
                    kind == PGPU_EXPORT_ACQ ? SLOT_EXPORT_REL : SLOT_EXPORT_EVT;
            }
        }
        break;

    case PGPU_EXPORT_EVT:
        if (rep.status < 0 || res_fd < 0) {
            if (res_fd >= 0)
                close(res_fd);
            move_slot_to_retiring(o, slot_idx);
            preview_fail(s, "DRM syncobj eventfd export failed", -EIO);
        } else {
            int ir = gb_dmabuf_import_completion(o->slots[slot_idx].import, s->reactor, s->owner,
                                                 res_fd, slot_became_writable, o);
            close(res_fd);
            if (ir) {
                move_slot_to_retiring(o, slot_idx);
                preview_fail(s, "DRM syncobj reactor watch failed", ir);
            } else {
                o->slots[slot_idx].phase = SLOT_READY;
            }
        }
        break;

    case PGPU_DROP_SLOT:
        if (res_fd >= 0)
            close(res_fd);
        o->slots[slot_idx] = (struct wall_slot){};
        break;

    case PGPU_STAGE_CURRENT:
        if (res_fd >= 0)
            close(res_fd);
        if (rep.status < 0) {
            preview_fail(s, "current wallpaper upload failed", rep.status);
            close_image_source(&o->pending_source);
            o->t_state = T_IDLE;
        } else {
            o->t_state = T_UPLOAD_TRANSITION;
        }
        break;

    case PGPU_PRESENT_STATIC:
        if (res_fd >= 0)
            close(res_fd);
        if (o->closing || o->needs_gpu_resize)
            break;
        if (rep.status < 0 || rep.frame_status != GB_WALL_VK_FRAME_OK) {
            if (!rep.acquire_point)
                gb_dmabuf_wallpaper_cancel(o->slots[slot_idx].import);
            else if (o->explicit_sync)
                o->slots[slot_idx].drop_pending = true;
            preview_fail(s, "static wallpaper DMA upload failed",
                         rep.status < 0 ? rep.status : -EIO);
            close_image_source(&o->pending_source);
            o->t_state = T_IDLE;
        } else {
            o->step_finished = true;
            int cr = commit_rendered_slot(o, slot_idx, &rep);
            if (cr == 0) {
                complete_output_promotion(o);
            } else if (cr == -EAGAIN) {
                o->ready_rep = rep;
                o->ready_slot = slot_idx;
                o->t_state = T_COMMIT_STATIC;
            } else if (cr == -ESTALE) {
                if (o->explicit_sync)
                    o->slots[slot_idx].drop_pending = true;
                o->t_state = T_UPLOAD_STATIC;
            } else {
                if (o->explicit_sync)
                    o->slots[slot_idx].drop_pending = true;
                preview_fail(s, "Wayland static wallpaper commit failed", cr);
                close_image_source(&o->pending_source);
                o->t_state = T_IDLE;
            }
        }
        break;

    case PGPU_PREPARE_STATIC:
    case PGPU_PREPARE_TRANSITION:
        if (res_fd >= 0)
            close(res_fd);
        if (rep.status < 0) {
            preview_fail(s, "wallpaper texture/transition preparation failed", rep.status);
            close_image_source(&o->pending_source);
            o->t_state = T_IDLE;
        } else {
            if (kind == PGPU_PREPARE_TRANSITION) {
                o->required_material_mask = rep.missing_material_mask | s->gpu_ready_materials;
                if (rep.missing_material_mask)
                    s->prewarm_wanted_mask |= rep.missing_material_mask;
                if (!o->preview_owned)
                    o->transition_reverse = !o->transition_reverse;
            }
            o->t_state = T_ARMED;
        }
        break;

    case PGPU_RENDER_STEP:
        if (res_fd >= 0 && (o->closing || o->needs_gpu_resize || rep.status ||
                            rep.frame_status != GB_WALL_VK_FRAME_OK || o->step_finished ||
                            !o->next_frame.rect.x1 || (rep.flags & GB_WALL_REPLY_FLAG_NOOP))) {
            close(res_fd);
            res_fd = -1;
        }
        if (o->closing || o->needs_gpu_resize)
            break;
        if (rep.status < 0 || rep.frame_status == GB_WALL_VK_FRAME_FATAL) {
            if (!rep.acquire_point)
                gb_dmabuf_wallpaper_cancel(o->slots[slot_idx].import);
            else if (o->explicit_sync)
                o->slots[slot_idx].drop_pending = true;
            preview_fail(s, "Vulkan transition render step failed",
                         rep.status < 0 ? rep.status : -EIO);
            o->t_state = T_ABORTING;
        } else if (rep.frame_status == GB_WALL_VK_FRAME_WAIT_MATERIAL) {
            gb_dmabuf_wallpaper_cancel(o->slots[slot_idx].import);
            o->required_material_mask |= rep.missing_material_mask;
            s->prewarm_wanted_mask |= rep.missing_material_mask;
            uint64_t now = 0;
            (void)gb_sys_monotonic(&now);
            o->anim_start_ns = now >= o->anim_start_ns ? now - o->anim_start_ns : 0;
            o->t_state = T_WAIT_MATERIAL;
        } else if (rep.frame_status == GB_WALL_VK_FRAME_WAIT_BUFFER ||
                   rep.frame_status == GB_WALL_VK_FRAME_RETRY) {
            gb_dmabuf_wallpaper_cancel(o->slots[slot_idx].import);
            o->t_state = T_RUNNING;
        } else if (res_fd >= 0 || (o->step_finished && o->displayed_frame.revision)) {
            /* The final composition is exactly the decoded incoming image.
             * Bind it once, before the paired commit, then keep its identity
             * across promotion. No final readback or redundant bar draw. */
            o->next_frame.endpoint = o->step_finished;
            o->ready_rep = rep;
            o->ready_slot = slot_idx;
            /* Other outputs can already be drawing. Offer this frame to
             * the single renderer when that particular command retires. */
            o->preceding_draw = s->reading_frame;
            o->next_frame.fd = res_fd;
            o->next_frame.revision = ++s->next_backdrop_revision;
            o->next_frame.dmabuf = (rep.flags & GB_WALL_REPLY_FLAG_CROP_DMABUF) != 0;
            o->t_state = T_COMMIT_STEP;
            s->pending_frames = true;
            if (s->on_backdrop_change)
                s->on_backdrop_change(s->backdrop_context, o->shell_identity);
        } else {
            (void)commit_step(o, slot_idx, &rep);
        }
        break;

    case PGPU_PROMOTE:
        if (res_fd >= 0)
            close(res_fd);
        if (!o->closing && !o->needs_gpu_resize)
            complete_output_promotion(o);
        break;

    case PGPU_ABORT_TRANSITION:
        if (res_fd >= 0)
            close(res_fd);
        if (o->displayed_frame.revision) {
            discard_backdrop_frames(o);
            if (s->on_backdrop_change)
                s->on_backdrop_change(s->backdrop_context, o->shell_identity);
        }
        close_image_source(&o->pending_source);
        o->prewarm_gpu_due = false;
        o->t_state = T_IDLE;
        break;

    case PGPU_NONE:
    case PGPU_INIT_DEVICE:
    case PGPU_LOAD_MATERIAL:
        if (res_fd >= 0)
            close(res_fd);
        break;
    }
    return 1;
}

static int handle_candidate_gpu_notice(struct gb_wall_service *s, const struct gb_worker_notice *nt)
{
    if (nt->kind == GB_WORKER_NOTICE_READY) {
        s->candidate_gpu_ready = true;
        s->dirty = true;
        return 1;
    }
    if (nt->kind == GB_WORKER_NOTICE_FAILED) {
        s->candidate_gpu_busy = false;
        s->stage_error = nt->status < 0 ? nt->status : -ENODEV;
        s->dirty = true;
        return 1;
    }
    if (nt->kind == GB_WORKER_NOTICE_CLOSED) {
        s->candidate_gpu_busy = false;
        s->candidate_gpu_ready = false;
        (void)gb_worker_destroy(&s->candidate_gpu);
        s->dirty = true;
        return 1;
    }
    if (nt->kind == GB_WORKER_NOTICE_RESULT) {
        s->candidate_gpu_busy = false;
        s->dirty = true;
        struct gb_wall_gpu_reply rep = {};
        if (!nt->bytes || nt->length < GB_WALL_GPU_REPLY_WIRE ||
            gb_get_u32(nt->bytes) != sizeof rep) {
            s->stage_error = -EPROTO;
            return 1;
        }
        memcpy(&rep, nt->bytes + 4, sizeof rep);
        if (rep.status < 0) {
            s->stage_error = rep.status;
        } else {
            s->candidate_selected_index = rep.selected_index;
            s->candidate_max_dim = rep.max_image_dimension;
            s->candidate_ready_materials = rep.ready_material_mask;
            s->candidate_explicit_sync = (rep.flags & GB_WALL_REPLY_FLAG_EXPLICIT_SYNC) != 0;
            s->candidate_has_cache_file = (rep.flags & GB_WALL_REPLY_FLAG_HAS_CACHE_FILE) != 0;
            s->stage_gpu_ready = true;
        }
        return 1;
    }
    return 0;
}

static int handle_decoder_notice(struct gb_wall_service *s, const struct gb_worker_notice *nt)
{
    if (nt->kind == GB_WORKER_NOTICE_READY) {
        s->decoder_ready = true;
        s->dirty = true;
        return 1;
    }
    if (nt->kind == GB_WORKER_NOTICE_FAILED) {
        enum pending_decode_kind kind = s->pending_decode_kind;
        uint64_t out_id = s->pending_decode_output_id;
        s->decoder_busy = false;
        s->pending_decode_kind = PDEC_NONE;
        s->pending_decode_output_id = 0;
        int err = nt->status < 0 ? nt->status : -EIO;
        if (kind == PDEC_PLAN && s->staged)
            s->stage_error = err;
        else if (kind == PDEC_IMAGE) {
            struct gb_wall_output_state *o = find_output_by_gpu_id(s, out_id);
            if (o) {
                o->decode_inflight = false;
                if (o->preview_owned)
                    preview_fail(s, "wallpaper decode worker failed", err);
            }
        }
        s->dirty = true;
        return 1;
    }
    if (nt->kind == GB_WORKER_NOTICE_CLOSED) {
        s->decoder_busy = false;
        s->decoder_ready = false;
        s->decoder_stopping = false;
        (void)gb_worker_destroy(&s->decoder);
        s->dirty = true;
        return 1;
    }
    if (nt->kind != GB_WORKER_NOTICE_RESULT)
        return 0;

    int res_fd = -1;
    if (nt->has_resource) {
        if (gb_worker_take_resource(s->decoder, nt->sequence, &res_fd) < 0)
            res_fd = -1;
    }
    enum pending_decode_kind kind = s->pending_decode_kind;
    uint64_t out_id = s->pending_decode_output_id;
    s->decoder_busy = false;
    s->pending_decode_kind = PDEC_NONE;
    s->pending_decode_output_id = 0;
    s->dirty = true;

    struct gb_wall_decode_reply rep = {};
    if (!nt->bytes || nt->length < GB_WALL_DECODE_REPLY_WIRE ||
        gb_get_u32(nt->bytes) != sizeof rep) {
        if (res_fd >= 0)
            close(res_fd);
        if (kind == PDEC_PLAN && s->staged)
            s->stage_error = -EPROTO;
        return 1;
    }
    memcpy(&rep, nt->bytes + 4, sizeof rep);

    if (kind == PDEC_PLAN) {
        if (!s->staged) {
            if (res_fd >= 0)
                close(res_fd);
            return 1;
        }
        if (rep.status < 0 || res_fd < 0) {
            if (res_fd >= 0)
                close(res_fd);
            s->stage_error = rep.status < 0 ? rep.status : -EBADMSG;
            return 1;
        }
        int dr = gb_wall_plan_deserialize_fd(res_fd, &s->staged_plan);
        close(res_fd);
        if (dr < 0)
            s->stage_error = dr;
        else
            s->stage_plan_done = true;
        return 1;
    }

    if (kind == PDEC_IMAGE) {
        struct gb_wall_output_state *o = find_output_by_gpu_id(s, out_id);
        if (!o || o->closing) {
            if (res_fd >= 0)
                close(res_fd);
            return 1;
        }
        o->decode_inflight = false;
        if (rep.status < 0 || res_fd < 0) {
            if (res_fd >= 0)
                close(res_fd);
            fprintf(stderr, "[wallpaper] could not prepare image for %s: %s\n", o->name,
                    rep.error[0] ? rep.error : strerror(-(rep.status < 0 ? rep.status : EBADMSG)));
            if (o->preview_owned)
                preview_fail(s, "wallpaper preparation failed", rep.status < 0 ? rep.status : -EIO);
            else if (o->pending_cycle)
                trigger_cycle(o);
            return 1;
        }

        size_t raw_sz = (size_t)rep.width * (size_t)rep.height * 4u;
        if (rep.cache_backed && s->cache.directory >= 0) {
            char key[GB_WALL_CACHE_NAME];
            gb_wall_cache_key(key, &rep.captured, rep.width, rep.height, rep.fit, rep.crop);
            gb_wall_cache_publish(&s->cache, res_fd, key, raw_sz);
        }
        if (o->decode_item_index < o->item_count) {
            o->owned_items[o->decode_item_index].cached_id = rep.captured;
            o->owned_items[o->decode_item_index].cached_size = rep.captured.size;
            o->owned_items[o->decode_item_index].has_cached_id = true;
        }

        if (rep.width != o->pixel_w || rep.height != o->pixel_h) {
            close(res_fd);
            if (o->preview_owned)
                preview_fail(s, "surface size changed during capture", -ESTALE);
            else
                (void)prepare_output_image(o, false);
            return 1;
        }

        if (o->verify_visible && o->boot_complete &&
            same_image_source(&o->current_source, rep.width, rep.height, (enum gb_image_fit)rep.fit,
                              (enum gb_image_crop)rep.crop, rep.captured.bytes)) {
            close(res_fd);
            o->verify_visible = false;
            if (o->pending_cycle)
                trigger_cycle(o);
            return 1;
        }

        close_image_source(&o->decoded_source);
        o->decoded_source = (struct wall_image_source){
            .fd = res_fd,
            .width = (int32_t)rep.width,
            .height = (int32_t)rep.height,
            .fit = (enum gb_image_fit)rep.fit,
            .crop = (enum gb_image_crop)rep.crop,
        };
        memcpy(o->decoded_source.digest, rep.captured.bytes, 32);
        return 1;
    }

    if (res_fd >= 0)
        close(res_fd);
    return 1;
}

static int drive_decoder_queue(struct gb_wall_service *s)
{
    if (s->closing)
        return 0;

    bool need_plan = s->staged && !s->removing && !s->stage_error && !s->stage_plan_sent;
    struct gb_wall_output_state *next_img = nullptr;
    for (struct gb_wall_output_state *o = s->outputs; o; o = o->next) {
        if (!o->closing && o->decode_queued && o->decode_source_fd >= 0) {
            next_img = o;
            break;
        }
    }

    if (!need_plan && !next_img) {
        /* Reclaim 100% of codec + Skia SVG heap when idle via kernel exit_mmap! */
        if (s->decoder && s->decoder_ready && !s->decoder_busy && !s->decoder_stopping &&
            !s->staged) {
            uint64_t now = 0, end = 0;
            if (gb_sys_monotonic(&now) == 0 && !ckd_add(&end, now, SHUTDOWN_TIMEOUT_NS)) {
                if (gb_worker_shutdown(s->decoder, end) == 0) {
                    s->decoder_stopping = true;
                    return 1;
                }
            }
        }
        return 0;
    }

    int r = ensure_decoder_started(s);
    if (r == -EAGAIN)
        return 0;
    if (r < 0) {
        if (need_plan)
            s->stage_error = r;
        return r;
    }
    if (!s->decoder_ready || s->decoder_busy || s->decoder_stopping)
        return 0;

    uint64_t now = 0, end = 0;
    r = gb_sys_monotonic(&now);
    if (r || ckd_add(&end, now, WORKER_OP_TIMEOUT_NS))
        return r ? r : -EOVERFLOW;

    if (need_plan) {
        uint32_t total = 0;
        if (ckd_add(&total, (uint32_t)sizeof(struct gb_wall_plan_req), s->stage_raw_len)) {
            s->stage_error = -EOVERFLOW;
            return 0;
        }
        uint8_t *wire = nullptr;
        r = gb_worker_prepare_invoke(s->decoder, total, end, &wire, &s->decode_seq);
        if (r) {
            s->stage_error = r;
            return 0;
        }
        struct gb_wall_plan_req hdr = {
            .magic = GB_WALL_PLAN_REQ_MAGIC,
            .raw_plan_bytes = s->stage_raw_len,
        };
        memcpy(wire, &hdr, sizeof hdr);
        memcpy(wire + sizeof hdr, s->stage_raw_bytes, s->stage_raw_len);
        r = gb_worker_commit_resource(s->decoder, s->stage_dir_fd);
        if (r) {
            s->stage_error = r;
            return 0;
        }
        s->stage_plan_sent = true;
        s->decoder_busy = true;
        s->pending_decode_kind = PDEC_PLAN;
        return 1;
    }

    struct gb_wall_decode_req req = {
        .magic = GB_WALL_DECODE_MAGIC,
        .width = next_img->decode_req_w,
        .height = next_img->decode_req_h,
        .fit = (uint8_t)next_img->decode_req_fit,
        .crop = (uint8_t)next_img->decode_req_crop,
    };
    r = gb_worker_invoke_resource(s->decoder, &req, sizeof req, next_img->decode_source_fd, end,
                                  &s->decode_seq);
    close(next_img->decode_source_fd);
    next_img->decode_source_fd = -1;
    next_img->decode_queued = false;
    if (r) {
        preview_fail(s, "could not invoke wallpaper decode helper", r);
        return 0;
    }
    next_img->decode_inflight = true;
    s->decoder_busy = true;
    s->pending_decode_kind = PDEC_IMAGE;
    s->pending_decode_output_id = next_img->gpu_output_id;
    return 1;
}

static bool output_wakes_gpu(const struct gb_wall_output_state *o)
{
    if (o->closing)
        return false;
    return !o->boot_complete || o->decode_queued || o->decode_inflight ||
           o->decoded_source.fd >= 0 || o->pending_source.fd >= 0 ||
           (o->t_state != T_IDLE && o->t_state != T_COMMIT_STATIC) || o->needs_gpu_resize ||
           o->prewarm_gpu_due;
}

static bool wall_needs_gpu_worker(const struct gb_wall_service *s)
{
    if (s->closing || !s->active_plan)
        return false;
    if (s->preview_capture && !s->preview_complete)
        return true;
    if (s->prewarm || s->reload_warm_pending)
        return true;
    if ((s->prewarm_wanted_mask & ~s->disk_warm_materials & ~s->prewarm_failed_mask) != 0)
        return true;
    for (const struct gb_wall_output_state *o = s->outputs; o; o = o->next) {
        if (o->needs_gpu_drop && s->gpu && !s->gpu_stopping)
            return true;
        if (output_wakes_gpu(o))
            return true;
    }
    return false;
}

static void disarm_gpu_idle(struct gb_wall_service *s)
{
    if (s->gpu_idle_ticket && !s->gpu_idle_cancel_sent) {
        if (gb_reactor_cancel(s->reactor, s->owner, s->gpu_idle_ticket, s, &s->gpu_idle_cancel) ==
            0)
            s->gpu_idle_cancel_sent = true;
    }
}

static void arm_gpu_idle(struct gb_wall_service *s)
{
    if (s->closing || s->gpu_idle_ticket || s->gpu_idle_cancel)
        return;
    uint64_t now = 0, due = 0;
    if (gb_sys_monotonic(&now) != 0 || ckd_add(&due, now, GPU_IDLE_LINGER_NS))
        return;
    s->gpu_idle_cancel_sent = false;
    (void)gb_reactor_at(s->reactor, s->owner, due, s, &s->gpu_idle_ticket);
}

static void hibernate_gpu_worker(struct gb_wall_service *s)
{
    if (s->closing || s->staged || s->retiring_gpu || !s->gpu || !s->gpu_ready || s->gpu_busy ||
        s->gpu_stopping || wall_needs_gpu_worker(s))
        return;
    uint64_t now = 0, end = 0;
    if (gb_sys_monotonic(&now) != 0 || ckd_add(&end, now, SHUTDOWN_TIMEOUT_NS))
        return;
    if (gb_worker_shutdown(s->gpu, end) != 0)
        return;

    s->retiring_gpu = s->gpu;
    s->gpu = nullptr;
    s->gpu_ready = false;
    s->gpu_device_ready = false;
    s->gpu_busy = false;
    s->gpu_stopping = false;
    s->gpu_ready_materials = 0;
    s->warm_attempted_mask = 0;

    for (struct gb_wall_output_state *o = s->outputs; o; o = o->next) {
        if (o->fb_batch) {
            gb_gpu_batch_release(o->fb_batch);
            o->fb_batch = nullptr;
            o->fb_piece = nullptr;
        }
        if (!o->closing && o->has_committed_slot) {
            unsigned keep = o->last_committed_slot & 1u;
            if (o->slots[keep].import) {
                retire_import_ptr(o, &o->displayed_import);
                o->displayed_import = o->slots[keep].import;
                o->slots[keep].import = nullptr;
            }
            o->slots[keep] = (struct wall_slot){};
            move_slot_to_retiring(o, keep ^ 1u);
        } else {
            move_slot_to_retiring(o, 0u);
            move_slot_to_retiring(o, 1u);
        }
        o->has_committed_slot = false;
        o->vk_created = false;
        o->gpu_known = false;
        o->uploaded_fb_gen = 0;
        o->sending_fb_gen = 0;
        o->needs_gpu_drop = false;
        o->needs_gpu_resize = false;
    }
}

static int gpu_idle_fired(void *ctx, const struct gb_io_event *ev)
{
    struct gb_wall_service *s = ctx;
    if (ev->owner != s->owner)
        return -EPROTO;
    if (s->gpu_idle_cancel && ev->ticket == s->gpu_idle_cancel) {
        int r = gb_reactor_retire(s->reactor, s->owner, s->gpu_idle_cancel);
        s->gpu_idle_cancel = 0;
        s->dirty = true;
        return r;
    }
    if (!s->gpu_idle_ticket || ev->ticket != s->gpu_idle_ticket)
        return -ESTALE;
    int r = gb_reactor_retire(s->reactor, s->owner, s->gpu_idle_ticket);
    bool canceled = s->gpu_idle_cancel_sent;
    s->gpu_idle_ticket = 0;
    s->gpu_idle_cancel_sent = false;
    s->dirty = true;
    if (r)
        return r;
    if (ev->result == -ECANCELED || canceled || s->closing)
        return 0;
    if (ev->result < 0 && ev->result != -ETIME)
        return ev->result;
    hibernate_gpu_worker(s);
    return 0;
}

static int advance_stage_gpu(struct gb_wall_service *s)
{
    if (!s->staged || s->removing || s->stage_error || !s->stage_plan_done || s->stage_gpu_ready)
        return 0;

    constexpr uint32_t req_caps = GB_SHELL_COMPOSITOR | GB_SHELL_LAYER | GB_SHELL_VIEWPORT |
                                  GB_SHELL_FRACTIONAL | GB_SHELL_DMABUF;
    int caps = gb_shell_require(s->shell, req_caps);
    if (caps == -EAGAIN)
        return 0;
    if (caps < 0) {
        s->stage_error = caps;
        return 1;
    }

    bool same_device =
        s->active_plan && strcmp(s->active_plan->device, s->staged_plan->device) == 0 &&
        (s->gpu_validated_once || (s->gpu && s->gpu_device_ready && !s->gpu_stopping));
    if (same_device) {
        s->stage_gpu_ready = true;
        return 1;
    }

    if (s->retiring_gpu)
        return 0;

    if (!s->active_plan && !s->gpu) {
        int r = ensure_gpu_worker(s, &s->gpu, &s->gpu_ready, &s->gpu_busy);
        if (r < 0) {
            s->stage_error = r;
            return 1;
        }
        if (!s->gpu_ready || s->gpu_busy || s->stage_gpu_init_sent)
            return 0;
        r = issue_gpu_init_device(s->gpu, s->staged_plan->device,
                                  s->preview_capture ? s->preview_dir_fd : -1, &s->gpu_seq);
        if (r < 0) {
            s->stage_error = r;
            return 1;
        }
        s->stage_gpu_init_sent = true;
        s->gpu_busy = true;
        s->pending_gpu_kind = PGPU_INIT_DEVICE;
        return 1;
    }

    /* Device switch on live reload: validate candidate_gpu before committing! */
    int r =
        ensure_gpu_worker(s, &s->candidate_gpu, &s->candidate_gpu_ready, &s->candidate_gpu_busy);
    if (r < 0) {
        s->stage_error = r;
        return 1;
    }
    if (!s->candidate_gpu_ready || s->candidate_gpu_busy || s->stage_gpu_init_sent)
        return 0;
    r = issue_gpu_init_device(s->candidate_gpu, s->staged_plan->device,
                              s->preview_capture ? s->preview_dir_fd : -1, &s->candidate_gpu_seq);
    if (r < 0) {
        s->stage_error = r;
        return 1;
    }
    s->stage_gpu_init_sent = true;
    s->candidate_gpu_busy = true;
    return 1;
}

static int select_writable_slot(const struct gb_wall_output_state *o, bool prefer_alternate)
{
    unsigned start =
        (prefer_alternate && o->has_committed_slot) ? (unsigned)(o->last_committed_slot ^ 1u) : 0u;
    for (unsigned i = 0; i < 2u; ++i) {
        unsigned k = (start + i) & 1u;
        if (o->slots[k].phase == SLOT_READY && gb_dmabuf_import_writable(o->slots[k].import))
            return (int)k;
    }
    return -1;
}

static int drive_surfaces_and_gpu(struct gb_wall_service *s)
{
    int work = 0;

    /* Phase A: Wayland surface creation, configure tracking, import status, and decode handoff */
    for (struct gb_wall_output_state *o = s->outputs; o; o = o->next) {
        int dw = drain_retiring_imports(o);
        if (dw < 0)
            return dw;
        work += dw;

        if (o->closing)
            continue;

        if (!o->surface) {
            struct gb_surface_config cfg = {
                .raster_scale = o->preview_owned ? 120u : 0u,
                .width = o->preview_owned ? PREVIEW_CAPTURE_WIDTH : 0u,
                .height = o->preview_owned ? PREVIEW_CAPTURE_HEIGHT : 0u,
                .preferred_width = o->preview_owned ? PREVIEW_CAPTURE_WIDTH : 1920u,
                .preferred_height = o->preview_owned ? PREVIEW_CAPTURE_HEIGHT : 1080u,
                .anchors = o->preview_owned ? 5u : 15u,
                .layer = 0u,
                .color_policy = GB_COLOR_COMPOSITOR_DEFAULT,
                .exclusive_zone = -1,
                .input_region_mode = 1u,
                .namespace = "gaybar-wallpaper",
            };
            int r = gb_surface_create(&o->surface, s->shell, o->shell_identity, &cfg);
            if (r == -EAGAIN)
                continue;
            if (r < 0) {
                preview_fail(s, "Wayland wallpaper surface creation failed", r);
                close_output_state(o);
                continue;
            }
            r = gb_surface_observe(o->surface, surface_notified, o);
            if (!r)
                r = gb_dmabuf_wallpaper_view_create(&o->dmabuf_view, o->surface, s->capture_pool,
                                                    65536u, &o->view_explicit_sync);
            if (r < 0) {
                preview_fail(s, "Wayland DMA-BUF view creation failed", r);
                close_output_state(o);
                continue;
            }
            if (o->view_explicit_sync && s->gpu_device_ready && !s->gpu_explicit_sync) {
                (void)gb_dmabuf_wallpaper_view_disable_explicit(o->dmabuf_view);
                o->view_explicit_sync = false;
                o->explicit_sync = false;
            } else {
                o->explicit_sync = s->gpu_device_ready
                                       ? (o->view_explicit_sync && s->gpu_explicit_sync)
                                       : o->view_explicit_sync;
            }
            ++work;
        }

        struct gb_surface_status st = {};
        if (gb_surface_get_status(o->surface, &st) < 0)
            continue;
        if (st.closed || (st.error && st.error != -ERANGE)) {
            close_output_state(o);
            ++work;
            continue;
        }

        /* Poll asynchronous zwp_linux_buffer_params_v1 import completions */
        for (unsigned k = 0; k < 2u; ++k) {
            if (o->slots[k].phase != SLOT_IMPORTING)
                continue;
            int ir = gb_dmabuf_import_status(o->slots[k].import);
            if (ir == -EINPROGRESS)
                continue;
            if (ir == -EXDEV) {
                (void)gb_dmabuf_import_destroy(&o->slots[k].import);
                o->slots[k].phase = SLOT_REJECTING;
                ++work;
            } else if (ir < 0) {
                move_slot_to_retiring(o, k);
                preview_fail(s, "Wayland DMA-BUF import failed", ir);
                close_output_state(o);
                ++work;
            } else {
                o->slots[k].phase = SLOT_CONFIRMING;
                ++work;
            }
        }

        if (!st.configured || !st.geometry.pixel_width || !st.geometry.pixel_height)
            continue;

        if (o->preview_owned && (st.geometry.pixel_width != PREVIEW_CAPTURE_WIDTH ||
                                 st.geometry.pixel_height != PREVIEW_CAPTURE_HEIGHT)) {
            preview_fail(s, "compositor did not accept 1280x720 preview surface size", -ENODEV);
            close_output_state(o);
            continue;
        }
        if (s->gpu_max_dim && (st.geometry.pixel_width > s->gpu_max_dim ||
                               st.geometry.pixel_height > s->gpu_max_dim)) {
            preview_fail(s, "surface dimensions exceed Vulkan maxImageDimension2D", -ERANGE);
            close_output_state(o);
            continue;
        }

        bool wl_changed = (o->wl_w != st.geometry.width || o->wl_h != st.geometry.height);
        bool scale_changed = (o->raster_scale != st.geometry.scale);
        o->wl_w = st.geometry.width;
        o->wl_h = st.geometry.height;
        if (o->pixel_w != st.geometry.pixel_width || o->pixel_h != st.geometry.pixel_height ||
            scale_changed) {
            bool size_changed =
                (o->pixel_w != st.geometry.pixel_width || o->pixel_h != st.geometry.pixel_height);
            o->pixel_w = st.geometry.pixel_width;
            o->pixel_h = st.geometry.pixel_height;
            o->raster_scale = st.geometry.scale;
            if (size_changed && (o->vk_created || o->boot_complete)) {
                if (o->vk_created) {
                    for (unsigned k = 0; k < 2u; ++k)
                        move_slot_to_retiring(o, k);
                    o->has_committed_slot = false;
                    o->needs_gpu_resize = true;
                }
                o->boot_complete = false;
                discard_backdrop_frames(o);
                cancel_output_decode(o);
                close_image_source(&o->pending_source);
                o->t_state = T_IDLE;
            }
            ++work;
        }
        if ((wl_changed || scale_changed) && o->current_source.fd >= 0) {
            /* A viewport change can preserve physical dimensions. Finish
             * any reserved scanout, but retire both crops (including a
             * pending request) before changing the base geometry revision. */
            if (o->t_state == T_COMMIT_STEP)
                (void)present_step(o);
            discard_backdrop_frames(o);
            publish_backdrop(o, 0);
            ++work;
        }

        if (o->t_state == T_COMMIT_STATIC && !st.frame_pending && st.output_ready) {
            o->step_finished = true;
            int cr = commit_rendered_slot(o, o->ready_slot, &o->ready_rep);
            if (cr == 0) {
                complete_output_promotion(o);
                ++work;
            } else if (cr != -EAGAIN) {
                if (o->explicit_sync)
                    o->slots[o->ready_slot].drop_pending = true;
                if (cr == -ESTALE) {
                    o->t_state = T_UPLOAD_STATIC;
                } else {
                    preview_fail(s, "Wayland static wallpaper commit failed", cr);
                    close_image_source(&o->pending_source);
                    o->t_state = T_IDLE;
                }
                ++work;
            }
        }

        if (o->vk_created && !o->needs_gpu_resize && o->t_state == T_IDLE &&
            o->decoded_source.fd >= 0) {
            begin_decoded_upload(o);
            ++work;
        }
    }

    /* Ephemeral on-demand GPU worker wakeup & idle hibernation scheduling */
    if (wall_needs_gpu_worker(s)) {
        disarm_gpu_idle(s);
        if (!s->gpu && !s->retiring_gpu) {
            int r = ensure_gpu_worker(s, &s->gpu, &s->gpu_ready, &s->gpu_busy);
            if (r < 0) {
                preview_fail(s, "could not start GPU worker", r);
                s->runtime_error = r;
                return r;
            }
            if (s->gpu)
                ++work;
        }
        if (s->gpu && s->gpu_ready && !s->gpu_device_ready && !s->gpu_busy && !s->gpu_stopping &&
            !s->stage_gpu_init_sent && s->active_plan) {
            int r = issue_gpu_init_device(s->gpu, s->active_plan->device,
                                          s->preview_capture ? s->preview_dir_fd : -1, &s->gpu_seq);
            if (r < 0) {
                preview_fail(s, "could not initialize GPU device", r);
                s->runtime_error = r;
                return r;
            }
            s->gpu_busy = true;
            s->pending_gpu_kind = PGPU_INIT_DEVICE;
            return work + 1;
        }
    } else if (s->gpu && s->gpu_ready && !s->gpu_busy && !s->gpu_stopping && !s->staged) {
        arm_gpu_idle(s);
    }

    /* Phase B: Issue next serialized GPU command if GPU worker is ready and idle */
    if (!s->gpu || !s->gpu_ready || !s->gpu_device_ready || s->gpu_busy || s->gpu_stopping)
        return work;

    /* 1. Warm material pipeline load / post-prewarm reload */
    if (s->reload_warm_pending) {
        struct gb_wall_req_material req = {
            .op = GB_WALL_OP_LOAD_WARM_MATERIAL,
            .requested_mask = s->reload_warm_mask,
            .reload_cache = 1u,
        };
        if (issue_gpu_bytes(s->gpu, &req, sizeof req, -1, &s->gpu_seq) == 0) {
            s->reload_warm_pending = false;
            s->reload_warm_mask = 0;
            s->gpu_busy = true;
            s->pending_gpu_kind = PGPU_LOAD_MATERIAL;
            return work + 1;
        }
    }

    bool want_warm_check =
        (s->prewarm_wanted_mask & ~s->disk_warm_materials & ~s->prewarm_failed_mask) != 0;
    bool transition_imminent = false;
    for (const struct gb_wall_output_state *o = s->outputs; o; o = o->next) {
        if (!o->closing && ((o->t_state != T_IDLE && !o->transition_immediate) ||
                            (o->prewarm_gpu_due && o->transition_on))) {
            transition_imminent = true;
            break;
        }
    }
    uint32_t unattempted_mat =
        s->prewarm_wanted_mask & ~s->gpu_ready_materials & ~s->warm_attempted_mask;
    if (unattempted_mat && !s->prewarm && (want_warm_check || transition_imminent)) {
        struct gb_wall_req_material req = {
            .op = GB_WALL_OP_LOAD_WARM_MATERIAL,
            .requested_mask = unattempted_mat,
            .reload_cache = 0u,
        };
        if (issue_gpu_bytes(s->gpu, &req, sizeof req, -1, &s->gpu_seq) == 0) {
            s->warm_attempted_mask |= unattempted_mat;
            s->gpu_busy = true;
            s->pending_gpu_kind = PGPU_LOAD_MATERIAL;
            return work + 1;
        }
    }

    /* 2. Per-output GPU operations */
    for (struct gb_wall_output_state *o = s->outputs; o; o = o->next) {
        if (o->needs_gpu_drop) {
            struct gb_wall_req_output req = {
                .op = GB_WALL_OP_DROP_OUTPUT,
                .output_id = o->gpu_output_id,
            };
            if (issue_gpu_bytes(s->gpu, &req, sizeof req, -1, &s->gpu_seq) == 0) {
                s->gpu_busy = true;
                s->pending_gpu_kind = PGPU_DROP_OUTPUT;
                s->pending_gpu_output_id = o->gpu_output_id;
                return work + 1;
            }
            continue;
        }
        if (o->closing || !o->dmabuf_view || !o->pixel_w || !o->pixel_h)
            continue;
        if (!o->vk_created && !output_wakes_gpu(o))
            continue;

        /* 2a. Upload DMA-BUF feedback tranches */
        const struct gb_gpu_capture *cap = gb_dmabuf_view_feedback(o->dmabuf_view);
        uint64_t fb_gen = gb_gpu_capture_generation(cap);
        if (!fb_gen)
            continue;
        if (fb_gen != o->uploaded_fb_gen) {
            if (o->fb_batch && o->sending_fb_gen != fb_gen) {
                gb_gpu_batch_release(o->fb_batch);
                o->fb_batch = nullptr;
                o->fb_piece = nullptr;
            }
            if (!o->fb_batch) {
                o->fb_batch = gb_gpu_capture_latest(cap);
                if (!o->fb_batch)
                    continue;
                o->fb_piece = gb_gpu_batch_first(o->fb_batch);
                o->sending_fb_gen = fb_gen;
            }
            struct gb_gpu_piece_view pv = gb_gpu_piece_view(o->fb_piece);
            uint32_t total = 0;
            if (ckd_add(&total, (uint32_t)sizeof(struct gb_wall_req_feedback_prefix), pv.length))
                continue;
            uint64_t now = 0, end = 0;
            if (gb_sys_monotonic(&now) || ckd_add(&end, now, WORKER_OP_TIMEOUT_NS))
                continue;
            uint8_t *wire = nullptr;
            if (gb_worker_prepare_invoke(s->gpu, total, end, &wire, &s->gpu_seq) == 0) {
                struct gb_wall_req_feedback_prefix pre = {
                    .op = GB_WALL_OP_UPLOAD_FEEDBACK,
                    .output_id = o->gpu_output_id,
                    .generation = o->sending_fb_gen,
                };
                memcpy(wire, &pre, sizeof pre);
                memcpy(wire + sizeof pre, pv.bytes, pv.length);
                int cr = pv.table_fd >= 0 ? gb_worker_commit_resource(s->gpu, pv.table_fd)
                                          : gb_worker_commit_invoke(s->gpu);
                if (cr == 0) {
                    s->gpu_busy = true;
                    s->pending_gpu_kind = PGPU_UPLOAD_FEEDBACK;
                    s->pending_gpu_output_id = o->gpu_output_id;
                    return work + 1;
                }
            }
            continue;
        }

        /* 2b. Create or resize Vulkan output */
        if (!o->vk_created) {
            if (o->view_explicit_sync && !s->gpu_explicit_sync) {
                (void)gb_dmabuf_wallpaper_view_disable_explicit(o->dmabuf_view);
                o->view_explicit_sync = false;
                o->explicit_sync = false;
            } else {
                o->explicit_sync = o->view_explicit_sync && s->gpu_explicit_sync;
            }
            struct gb_wall_req_output req = {
                .op = GB_WALL_OP_CREATE_OUTPUT,
                .flags = (o->explicit_sync ? 1u : 0u) | (o->preview_owned ? 2u : 0u),
                .output_id = o->gpu_output_id,
                .width = o->pixel_w,
                .height = o->pixel_h,
                .scale = gb_scale_factor(o->raster_scale ? o->raster_scale : 120u),
            };
            if (issue_gpu_bytes(s->gpu, &req, sizeof req, -1, &s->gpu_seq) == 0) {
                s->gpu_busy = true;
                s->pending_gpu_kind = PGPU_CREATE_OUTPUT;
                s->pending_gpu_output_id = o->gpu_output_id;
                return work + 1;
            }
            continue;
        }
        if (o->needs_gpu_resize) {
            struct gb_wall_req_output req = {
                .op = GB_WALL_OP_RESIZE_OUTPUT,
                .output_id = o->gpu_output_id,
                .width = o->pixel_w,
                .height = o->pixel_h,
                .scale = gb_scale_factor(o->raster_scale ? o->raster_scale : 120u),
            };
            if (issue_gpu_bytes(s->gpu, &req, sizeof req, -1, &s->gpu_seq) == 0) {
                s->gpu_busy = true;
                s->pending_gpu_kind = PGPU_RESIZE_OUTPUT;
                s->pending_gpu_output_id = o->gpu_output_id;
                return work + 1;
            }
            continue;
        }

        /* 2c. Unconditional idle backbuffer compaction & slot state machine */
        bool active_slot_busy =
            o->has_committed_slot &&
            (o->slots[o->last_committed_slot].phase != SLOT_READY ||
             !gb_dmabuf_import_writable(o->slots[o->last_committed_slot].import));
        bool need_two_slots =
            (o->t_state != T_IDLE && (!o->transition_immediate || active_slot_busy)) ||
            (o->prewarm_gpu_due && o->transition_on && o->item_count > 1u);

        for (unsigned k = 0; k < 2u; ++k) {
            struct wall_slot *sl = &o->slots[k];
            bool should_drop =
                sl->phase == SLOT_READY &&
                (sl->drop_pending ||
                 (!need_two_slots && o->t_state == T_IDLE && o->has_committed_slot &&
                  k != o->last_committed_slot && gb_dmabuf_import_writable(sl->import)));
            if (should_drop) {
                move_slot_to_retiring(o, k);
                sl->phase = SLOT_DROPPING;
                struct gb_wall_req_slot req = {
                    .op = GB_WALL_OP_DROP_SLOT,
                    .slot = k,
                    .output_id = o->gpu_output_id,
                };
                if (issue_gpu_bytes(s->gpu, &req, sizeof req, -1, &s->gpu_seq) == 0) {
                    s->gpu_busy = true;
                    s->pending_gpu_kind = PGPU_DROP_SLOT;
                    s->pending_gpu_output_id = o->gpu_output_id;
                    s->pending_slot = (uint8_t)k;
                    return work + 1;
                }
            }
            if (sl->phase == SLOT_EMPTY &&
                ((!o->has_committed_slot && k == 0u) || need_two_slots)) {
                struct gb_wall_req_slot req = {
                    .op = GB_WALL_OP_ALLOCATE_SLOT,
                    .slot = k,
                    .output_id = o->gpu_output_id,
                };
                if (issue_gpu_bytes(s->gpu, &req, sizeof req, -1, &s->gpu_seq) == 0) {
                    sl->phase = SLOT_ALLOCATING;
                    s->gpu_busy = true;
                    s->pending_gpu_kind = PGPU_ALLOCATE_SLOT;
                    s->pending_gpu_output_id = o->gpu_output_id;
                    s->pending_slot = (uint8_t)k;
                    return work + 1;
                }
            }
            if (sl->phase == SLOT_REJECTING) {
                struct gb_wall_req_slot req = {
                    .op = GB_WALL_OP_REJECT_SLOT,
                    .slot = k,
                    .output_id = o->gpu_output_id,
                };
                if (issue_gpu_bytes(s->gpu, &req, sizeof req, -1, &s->gpu_seq) == 0) {
                    sl->phase = SLOT_ALLOCATING;
                    s->gpu_busy = true;
                    s->pending_gpu_kind = PGPU_REJECT_SLOT;
                    s->pending_gpu_output_id = o->gpu_output_id;
                    s->pending_slot = (uint8_t)k;
                    return work + 1;
                }
            }
            if (sl->phase == SLOT_CONFIRMING) {
                struct gb_wall_req_slot req = {
                    .op = GB_WALL_OP_CONFIRM_SLOT,
                    .slot = k,
                    .output_id = o->gpu_output_id,
                };
                if (issue_gpu_bytes(s->gpu, &req, sizeof req, -1, &s->gpu_seq) == 0) {
                    s->gpu_busy = true;
                    s->pending_gpu_kind = PGPU_CONFIRM_SLOT;
                    s->pending_gpu_output_id = o->gpu_output_id;
                    s->pending_slot = (uint8_t)k;
                    return work + 1;
                }
            }
            if (sl->phase == SLOT_EXPORT_ACQ || sl->phase == SLOT_EXPORT_REL ||
                sl->phase == SLOT_EXPORT_EVT) {
                uint32_t sk = sl->phase == SLOT_EXPORT_ACQ   ? GB_WALL_VK_SYNC_ACQUIRE_FD
                              : sl->phase == SLOT_EXPORT_REL ? GB_WALL_VK_SYNC_RELEASE_FD
                                                             : GB_WALL_VK_SYNC_EVENT_FD;
                enum pending_gpu_kind pk = sl->phase == SLOT_EXPORT_ACQ   ? PGPU_EXPORT_ACQ
                                           : sl->phase == SLOT_EXPORT_REL ? PGPU_EXPORT_REL
                                                                          : PGPU_EXPORT_EVT;
                struct gb_wall_req_slot req = {
                    .op = GB_WALL_OP_EXPORT_SYNC,
                    .slot = k,
                    .output_id = o->gpu_output_id,
                    .sync_kind = sk,
                };
                if (issue_gpu_bytes(s->gpu, &req, sizeof req, -1, &s->gpu_seq) == 0) {
                    s->gpu_busy = true;
                    s->pending_gpu_kind = pk;
                    s->pending_gpu_output_id = o->gpu_output_id;
                    s->pending_slot = (uint8_t)k;
                    return work + 1;
                }
            }
        }

        /* 2d. Image upload & transition frame steps */
        if (o->t_state == T_STAGE_CURRENT) {
            struct gb_wall_req_image req = {
                .op = GB_WALL_OP_STAGE_CURRENT,
                .output_id = o->gpu_output_id,
                .byte_size =
                    (uint64_t)o->current_source.width * (uint64_t)o->current_source.height * 4u,
                .width = o->current_source.width,
                .height = o->current_source.height,
            };
            if (issue_gpu_bytes(s->gpu, &req, sizeof req, o->current_source.fd, &s->gpu_seq) == 0) {
                s->gpu_busy = true;
                s->pending_gpu_kind = PGPU_STAGE_CURRENT;
                s->pending_gpu_output_id = o->gpu_output_id;
                return work + 1;
            }
        } else if (o->t_state == T_UPLOAD_STATIC) {
            struct gb_surface_status st = {};
            if (gb_surface_get_status(o->surface, &st) != 0 || st.closed || !st.configured ||
                st.frame_pending || !st.output_ready)
                continue;
            int writable_slot = select_writable_slot(o, o->has_committed_slot);
            if (writable_slot < 0)
                continue;
            if (gb_dmabuf_wallpaper_begin(o->slots[writable_slot].import) != 0)
                continue;
            struct gb_wall_req_image req = {
                .op = GB_WALL_OP_PRESENT_STATIC,
                .slot = (uint32_t)writable_slot,
                .output_id = o->gpu_output_id,
                .byte_size =
                    (uint64_t)o->pending_source.width * (uint64_t)o->pending_source.height * 4u,
                .width = o->pending_source.width,
                .height = o->pending_source.height,
            };
            if (issue_gpu_bytes(s->gpu, &req, sizeof req, o->pending_source.fd, &s->gpu_seq) == 0) {
                o->step_progress = 1.0;
                o->step_finished = true;
                s->gpu_busy = true;
                s->pending_gpu_kind = PGPU_PRESENT_STATIC;
                s->pending_gpu_output_id = o->gpu_output_id;
                s->pending_slot = (uint8_t)writable_slot;
                return work + 1;
            }
            gb_dmabuf_wallpaper_cancel(o->slots[writable_slot].import);
        } else if (o->t_state == T_UPLOAD_TRANSITION) {
            bool dark = o->appearance == 0u ? s->desktop_dark : (o->appearance == 2u);
            struct gb_wall_req_transition req = {
                .op = GB_WALL_OP_PREPARE_TRANSITION,
                .duration_ns = o->duration_ns,
                .flags = 1u | (dark ? 2u : 0u) | 4u | (o->tint.present ? 8u : 0u),
                .output_id = o->gpu_output_id,
                .byte_size =
                    (uint64_t)o->pending_source.width * (uint64_t)o->pending_source.height * 4u,
                .width = o->pending_source.width,
                .height = o->pending_source.height,
                .scale = gb_scale_factor(o->raster_scale ? o->raster_scale : 120u),
                .origin = {o->reveal_origin[0], o->reveal_origin[1]},
                .direction = {o->transition_reverse ? -1.0 : 1.0, 0.0},
                .style = o->style == 1u ? WM_REGULAR : WM_CLEAR,
                .tint_amount = o->tint_amount,
                .motion = o->motion,
            };
            memcpy(req.tint_srgb, o->tint.srgb, 4);
            if (issue_gpu_bytes(s->gpu, &req, sizeof req, o->pending_source.fd, &s->gpu_seq) == 0) {
                s->gpu_busy = true;
                s->pending_gpu_kind = PGPU_PREPARE_TRANSITION;
                s->pending_gpu_output_id = o->gpu_output_id;
                return work + 1;
            }
        } else if (o->t_state == T_ARMED || o->t_state == T_RUNNING) {
            struct gb_surface_status st = {};
            if (gb_surface_get_status(o->surface, &st) != 0 || st.closed || !st.configured ||
                st.frame_pending || !st.output_ready)
                continue;

            int writable_slot = select_writable_slot(o, o->has_committed_slot);
            if (writable_slot < 0)
                continue;

            if (!o->transition_immediate &&
                (o->required_material_mask & ~s->gpu_ready_materials) != 0) {
                uint64_t now = 0;
                (void)gb_sys_monotonic(&now);
                o->anim_start_ns = (o->t_state == T_ARMED)
                                       ? 0
                                       : (now >= o->anim_start_ns ? now - o->anim_start_ns : 0);
                o->t_state = T_WAIT_MATERIAL;
                continue;
            }

            struct timespec ts = {};
            clock_gettime(CLOCK_MONOTONIC, &ts);
            uint64_t now_ns = (uint64_t)ts.tv_sec * UINT64_C(1'000'000'000) + (uint64_t)ts.tv_nsec;
            if (o->t_state == T_ARMED) {
                o->anim_start_ns = now_ns;
                o->t_state = T_RUNNING;
            } else if (o->preview_active) {
                ++s->preview_callbacks;
            }

            double progress = 1.0;
            bool finished = true;
            if (o->transition_immediate) {
                progress = 1.0;
                finished = true;
            } else if (o->preview_active) {
                progress = (double)o->preview_state / (double)(PREVIEW_CAPTURE_STATES - 1u);
                finished = (o->preview_state == PREVIEW_CAPTURE_STATES - 1u);
            } else {
                uint64_t elapsed = now_ns >= o->anim_start_ns ? now_ns - o->anim_start_ns : 0;
                finished = elapsed >= o->duration_ns;
                progress = finished ? 1.0 : (double)elapsed / (double)o->duration_ns;
            }

            double scene_time = o->preview_active ? (double)o->anim_start_ns * 1e-9 +
                                                        progress * ((double)o->duration_ns * 1e-9)
                                                  : (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
            uint32_t step_flags = 0;
            if (o->transition_immediate)
                step_flags |= GB_WALL_STEP_PLAIN_INCOMING;
            if (!o->boot_complete)
                step_flags |= GB_WALL_STEP_FIRST_BOOT;
            if (o->preview_active)
                step_flags |= GB_WALL_STEP_WRITE_PREVIEW;

            struct gb_wall_req_render_step req = {
                .op = GB_WALL_OP_RENDER_STEP,
                .slot = (uint32_t)writable_slot,
                .output_id = o->gpu_output_id,
                .step_flags = step_flags,
                .preview_frame_index = o->preview_state,
                .progress = progress,
                .scene_time = scene_time,
            };
            if (!finished && progress > 0. && !o->preview_active && s->backdrop_region) {
                req.crop = s->backdrop_region(s->backdrop_context, o->shell_identity);
                /* The published crop can become a reader while this command
                 * runs. Protect both it and any older in-flight reader. */
                while ((o->displayed_frame.revision && req.crop_slot == o->displayed_frame.slot) ||
                       (s->reading_frame && s->reading_output == o->shell_identity &&
                        req.crop_slot == s->reading_slot))
                    ++req.crop_slot;
            }
            if (gb_dmabuf_wallpaper_begin(o->slots[writable_slot].import) != 0)
                continue;
            if (issue_gpu_bytes(s->gpu, &req, sizeof req, -1, &s->gpu_seq) == 0) {
                o->next_frame = (struct gb_wall_backdrop_frame){.rect = req.crop,
                                                                .slot = (uint8_t)req.crop_slot};
                o->step_progress = progress;
                o->step_finished = finished;
                o->t_state = T_RENDERING_STEP;
                s->gpu_busy = true;
                s->pending_gpu_kind = PGPU_RENDER_STEP;
                s->pending_gpu_output_id = o->gpu_output_id;
                s->pending_slot = (uint8_t)writable_slot;
                return work + 1;
            }
            gb_dmabuf_wallpaper_cancel(o->slots[writable_slot].import);
        } else if (o->t_state == T_PROMOTING) {
            struct gb_wall_req_slot req = {
                .op = GB_WALL_OP_PROMOTE,
                .slot = o->last_committed_slot,
                .output_id = o->gpu_output_id,
            };
            if (issue_gpu_bytes(s->gpu, &req, sizeof req, -1, &s->gpu_seq) == 0) {
                s->gpu_busy = true;
                s->pending_gpu_kind = PGPU_PROMOTE;
                s->pending_gpu_output_id = o->gpu_output_id;
                return work + 1;
            }
        } else if (o->t_state == T_ABORTING) {
            struct gb_wall_req_slot req = {
                .op = GB_WALL_OP_ABORT_TRANSITION,
                .output_id = o->gpu_output_id,
            };
            if (issue_gpu_bytes(s->gpu, &req, sizeof req, -1, &s->gpu_seq) == 0) {
                s->gpu_busy = true;
                s->pending_gpu_kind = PGPU_ABORT_TRANSITION;
                s->pending_gpu_output_id = o->gpu_output_id;
                return work + 1;
            }
        }
    }

    return work;
}

static int reap_closed_outputs_and_workers(struct gb_wall_service *s)
{
    int work = 0;
    for (struct gb_wall_output_state **link = &s->outputs; *link;) {
        struct gb_wall_output_state *o = *link;
        if (!o->closing) {
            link = &o->next;
            continue;
        }
        int dw = drain_retiring_imports(o);
        if (dw < 0)
            return dw;
        work += dw;
        if (o->retiring) {
            link = &o->next;
            continue;
        }
        if (o->dmabuf_view) {
            int vr = gb_dmabuf_view_destroy(&o->dmabuf_view);
            if (vr == -EBUSY || vr == -EAGAIN) {
                if (vr == -EAGAIN)
                    s->dirty = true;
                link = &o->next;
                continue;
            }
            if (vr < 0)
                return vr;
            ++work;
        }
        if (o->surface) {
            int sr = gb_surface_destroy(&o->surface);
            if (sr == -EBUSY || sr == -EAGAIN) {
                if (sr == -EAGAIN)
                    s->dirty = true;
                link = &o->next;
                continue;
            }
            if (sr < 0)
                return sr;
            ++work;
        }
        if ((!s->closing &&
             (o->decode_inflight || (o->needs_gpu_drop && s->gpu && !s->gpu_stopping))) ||
            o->rot_ticket || o->rot_cancel || o->prewarm_ticket || o->prewarm_cancel) {
            link = &o->next;
            continue;
        }
        *link = o->next;
        free_owned_items(o);
        free(o->name);
        free(o);
        ++work;
    }

    /* Shut down GPU worker if wallpaper was removed or service is closing */
    if (!s->active_plan && !s->staged && !s->outputs && s->gpu && !s->gpu_stopping &&
        !s->gpu_busy) {
        uint64_t now = 0, end = 0;
        if (gb_sys_monotonic(&now) == 0 && !ckd_add(&end, now, SHUTDOWN_TIMEOUT_NS)) {
            int r = s->gpu_ready ? gb_worker_shutdown(s->gpu, end)
                                 : gb_worker_abort(s->gpu, -ECANCELED);
            if (r == 0) {
                s->gpu_stopping = true;
                ++work;
            }
        }
    }

    if (s->retiring_gpu) {
        int pr = gb_worker_progress(s->retiring_gpu);
        if (pr > 0)
            work += pr;
        struct gb_worker_notice nt = {};
        while (gb_worker_next(s->retiring_gpu, &nt) > 0) {
            ++work;
            if (nt.kind == GB_WORKER_NOTICE_CLOSED) {
                (void)gb_worker_destroy(&s->retiring_gpu);
                break;
            }
        }
    }

    return work;
}

int gb_wall_init(struct gb_wall_service *s, struct gb_reactor *reactor, struct gb_shell *shell,
                 struct gb_epoch_allocator *epochs)
{
    if (!s || !reactor || !shell || !epochs)
        return -EINVAL;
    *s = (struct gb_wall_service){
        .idle_sink = {.accept = gpu_idle_fired},
        .reactor = reactor,
        .shell = shell,
        .epochs = epochs,
        .stage_dir_fd = -1,
        .preview_dir_fd = -1,
        .gpu_max_dim = UINT32_MAX,
        .cache =
            {
                .directory = open_wall_cache_dir(),
                .low = CACHE_LOW_WATERMARK,
                .high = CACHE_HIGH_WATERMARK,
            },
    };
    gb_wall_rng_seed(&s->rng);
    int r = gb_epoch_reserve(epochs, 1, &s->owner);
    if (!r)
        r = gb_epoch_reserve(epochs, 1, &s->bus_owner);
    if (r) {
        if (s->cache.directory >= 0) {
            close(s->cache.directory);
            s->cache.directory = -1;
        }
        return r;
    }

    const char *prev_env = getenv("GAYBAR_WALLPAPER_PREVIEW_DIR");
    if (prev_env && prev_env[0]) {
        s->preview_capture = true;
        int pfd = open_empty_preview_dir(prev_env);
        if (pfd < 0) {
            fprintf(stderr, "Could not open empty preview directory '%s': %s\n", prev_env,
                    strerror(-pfd));
            s->preview_error = pfd;
        } else {
            s->preview_dir_fd = pfd;
        }
    }

    s->initialized = true;
    return 0;
}

int gb_wall_stage(struct gb_wall_service *s, struct gb_reactor *reactor, struct gb_bytes prior,
                  struct gb_bytes next, int directory)
{
    (void)reactor;
    (void)prior;
    if (!s || !s->initialized)
        return -EINVAL;
    if (s->staged)
        return -EBUSY;
    if (!next.length && !s->active_plan)
        return 0;
    if (s->preview_capture && s->preview_dir_fd < 0)
        return s->preview_error ? s->preview_error : -EINVAL;

    if (!s->capture_pool && next.length) {
        int pr = gb_gpu_capture_pool_create(&s->capture_pool, 2u << 20);
        if (pr)
            return pr;
    }

    s->staged = true;
    s->removing = !next.length;
    s->stage_error = 0;
    s->stage_plan_sent = false;
    s->stage_plan_done = false;
    s->stage_gpu_init_sent = false;
    s->stage_gpu_ready = false;
    s->dirty = true;

    if (!next.length)
        return 0;

    gb_shell_request_gpu(s->shell, false);

    int dup_dir = fcntl(directory, F_DUPFD_CLOEXEC, 0);
    if (dup_dir < 0) {
        s->staged = false;
        return -errno;
    }
    uint8_t *copy = malloc(next.length);
    if (!copy) {
        close(dup_dir);
        s->staged = false;
        return -ENOMEM;
    }
    memcpy(copy, next.data, next.length);
    s->stage_dir_fd = dup_dir;
    s->stage_raw_bytes = copy;
    s->stage_raw_len = next.length;
    return 0;
}

int gb_wall_ready(const struct gb_wall_service *s)
{
    if (!s || !s->staged)
        return 1;
    if (s->stage_error)
        return s->stage_error;
    if (s->removing)
        return 1;
    return (s->stage_plan_done && s->stage_gpu_ready) ? 1 : 0;
}

static void clear_stage_resources(struct gb_wall_service *s)
{
    gb_wall_plan_destroy(&s->staged_plan);
    if (s->stage_dir_fd >= 0) {
        close(s->stage_dir_fd);
        s->stage_dir_fd = -1;
    }
    free(s->stage_raw_bytes);
    s->stage_raw_bytes = nullptr;
    s->stage_raw_len = 0;
    s->staged = false;
    s->removing = false;
    s->stage_plan_sent = false;
    s->stage_plan_done = false;
    s->stage_gpu_init_sent = false;
    s->stage_gpu_ready = false;
    s->stage_error = 0;
}

void gb_wall_abort(struct gb_wall_service *s)
{
    if (!s || !s->staged)
        return;
    if (s->candidate_gpu) {
        (void)gb_worker_abort(s->candidate_gpu, 0);
        if (!s->retiring_gpu) {
            s->retiring_gpu = s->candidate_gpu;
            s->candidate_gpu = nullptr;
        }
    }
    if (!s->active_plan && s->gpu && !s->gpu_stopping) {
        uint64_t now = 0, end = 0;
        if (s->gpu_ready && !s->gpu_busy && gb_sys_monotonic(&now) == 0 &&
            !ckd_add(&end, now, SHUTDOWN_TIMEOUT_NS) && gb_worker_shutdown(s->gpu, end) == 0) {
            s->gpu_stopping = true;
        } else if (gb_worker_abort(s->gpu, 0) == 0) {
            s->gpu_stopping = true;
        }
    }
    clear_stage_resources(s);
    s->dirty = true;
}

int gb_wall_commit(struct gb_wall_service *s)
{
    if (!s || !s->staged)
        return 0;
    int ready = gb_wall_ready(s);
    if (ready != 1)
        return ready ? ready : -EAGAIN;

    if (s->removing) {
        gb_wall_plan_destroy(&s->active_plan);
        for (struct gb_wall_output_state *o = s->outputs; o; o = o->next)
            close_output_state(o);
        gb_wall_portal_bus_stop(s->portal_bus);
        cancel_prewarm_child(s);
        disarm_gpu_idle(s);
        clear_stage_resources(s);
        s->dirty = true;
        return 0;
    }

    /* If candidate_gpu was validated for a GPU device switch, swap cleanly! */
    if (s->candidate_gpu) {
        disarm_gpu_idle(s);
        for (struct gb_wall_output_state *o = s->outputs; o; o = o->next) {
            if (!o->closing && o->has_committed_slot) {
                unsigned keep = o->last_committed_slot & 1u;
                if (o->slots[keep].import) {
                    retire_import_ptr(o, &o->displayed_import);
                    o->displayed_import = o->slots[keep].import;
                    o->slots[keep].import = nullptr;
                }
                o->slots[keep] = (struct wall_slot){};
                move_slot_to_retiring(o, keep ^ 1u);
            } else {
                for (unsigned k = 0; k < 2u; ++k)
                    move_slot_to_retiring(o, k);
            }
            o->has_committed_slot = false;
            o->vk_created = false;
            o->gpu_known = false;
            o->uploaded_fb_gen = 0;
            o->sending_fb_gen = 0;
            o->boot_complete = false;
            discard_backdrop_frames(o);
            o->t_state = T_IDLE;
        }
        cancel_prewarm_child(s);
        if (s->gpu) {
            uint64_t now = 0, end = 0;
            if (gb_sys_monotonic(&now) == 0 && !ckd_add(&end, now, SHUTDOWN_TIMEOUT_NS))
                (void)gb_worker_shutdown(s->gpu, end);
            else
                (void)gb_worker_abort(s->gpu, -ECANCELED);
            s->retiring_gpu = s->gpu;
        }
        s->gpu = s->candidate_gpu;
        s->candidate_gpu = nullptr;
        s->gpu_validated_once = true;
        s->gpu_ready = true;
        s->gpu_device_ready = true;
        s->gpu_busy = false;
        s->gpu_stopping = false;
        s->gpu_selected_index = s->candidate_selected_index;
        s->gpu_max_dim = s->candidate_max_dim;
        s->gpu_ready_materials = s->candidate_ready_materials;
        s->gpu_explicit_sync = s->candidate_explicit_sync;
        s->gpu_has_cache_file = s->candidate_has_cache_file;
        s->disk_warm_materials = 0;
        s->warm_attempted_mask = 0;
        s->prewarm_failed_mask = 0;
    }

    gb_wall_plan_destroy(&s->active_plan);
    s->active_plan = s->staged_plan;
    s->staged_plan = nullptr;
    clear_stage_resources(s);

    if (!s->portal_bus) {
        (void)gb_wall_portal_bus_start(&s->portal_bus, s->reactor, s->bus_owner,
                                       !s->preview_capture, on_portal_gamemode,
                                       on_portal_appearance, s);
    }

    /* Update existing active outputs with occurrence-preserving reload */
    for (struct gb_wall_output_state *o = s->outputs; o; o = o->next) {
        if (o->closing)
            continue;
        const struct gb_wall_output_plan *pl = gb_wall_plan_match_output(s->active_plan, o->name);
        if (!pl || !pl->item_count) {
            close_output_state(o);
            continue;
        }
        if (o->t_state != T_IDLE || o->decode_inflight) {
            o->pending_reload = true;
            continue;
        }
        int r = apply_active_plan_to_output(o, pl, false);
        if (r)
            return r;
        if (o->boot_complete || o->vk_created)
            (void)prepare_output_image(o, true);
    }

    (void)reconcile_outputs(s);
    s->dirty = true;
    return 0;
}

int gb_wall_progress(struct gb_wall_service *s)
{
    if (!s || !s->initialized)
        return 0;
    int work = 0;

    if (s->gpu) {
        int pr = gb_worker_progress(s->gpu);
        if (pr < 0)
            return pr;
        work += pr;
        struct gb_worker_notice nt = {};
        int nr;
        while ((nr = gb_worker_next(s->gpu, &nt)) > 0) {
            int hr = handle_gpu_notice(s, &nt);
            if (hr < 0)
                return hr;
            work += hr;
            if (!s->gpu)
                break;
        }
        if (nr < 0)
            return nr;
    }

    if (s->candidate_gpu) {
        int pr = gb_worker_progress(s->candidate_gpu);
        if (pr < 0)
            return pr;
        work += pr;
        struct gb_worker_notice nt = {};
        int nr;
        while ((nr = gb_worker_next(s->candidate_gpu, &nt)) > 0) {
            work += handle_candidate_gpu_notice(s, &nt);
            if (!s->candidate_gpu)
                break;
        }
        if (nr < 0)
            return nr;
    }

    if (s->decoder) {
        int pr = gb_worker_progress(s->decoder);
        if (pr < 0)
            return pr;
        work += pr;
        struct gb_worker_notice nt = {};
        int nr;
        while ((nr = gb_worker_next(s->decoder, &nt)) > 0) {
            work += handle_decoder_notice(s, &nt);
            if (!s->decoder)
                break;
        }
        if (nr < 0)
            return nr;
    }

    if (s->runtime_error && !s->closing)
        return s->runtime_error;

    if (!s->closing) {
        if (s->shell && gb_shell_catalog_revision(s->shell) != s->catalog_revision)
            s->dirty = true;
        if (s->dirty || s->staged) {
            s->dirty = false;
            int rr = reconcile_outputs(s);
            if (rr < 0)
                return rr;
            int sg = advance_stage_gpu(s);
            if (sg < 0)
                return sg;
            work += sg;
            int dq = drive_decoder_queue(s);
            if (dq < 0)
                return dq;
            work += dq;
            int dg = drive_surfaces_and_gpu(s);
            if (dg < 0)
                return dg;
            work += dg;
        }
    }

    int reaped = reap_closed_outputs_and_workers(s);
    if (reaped < 0)
        return reaped;
    work += reaped;

    if (s->closing) {
        if (s->decoder && !s->decoder_stopping) {
            uint64_t now = 0, end = 0;
            if (s->decoder_ready && !s->decoder_busy && gb_sys_monotonic(&now) == 0 &&
                !ckd_add(&end, now, SHUTDOWN_TIMEOUT_NS) &&
                gb_worker_shutdown(s->decoder, end) == 0) {
                s->decoder_stopping = true;
                ++work;
            } else if (gb_worker_abort(s->decoder, 0) == 0) {
                s->decoder_stopping = true;
                ++work;
            }
        }
        if (s->gpu && !s->gpu_stopping && !s->outputs) {
            uint64_t now = 0, end = 0;
            if (s->gpu_ready && !s->gpu_busy && gb_sys_monotonic(&now) == 0 &&
                !ckd_add(&end, now, SHUTDOWN_TIMEOUT_NS) && gb_worker_shutdown(s->gpu, end) == 0) {
                s->gpu_stopping = true;
                ++work;
            } else if (gb_worker_abort(s->gpu, 0) == 0) {
                s->gpu_stopping = true;
                ++work;
            }
        }
    }

    return work;
}

bool gb_wall_preview_done(const struct gb_wall_service *s, int *exit_error)
{
    if (!s || !s->preview_capture || !s->preview_complete)
        return false;
    if (exit_error)
        *exit_error = s->preview_error;
    return true;
}

void gb_wall_close(struct gb_wall_service *s)
{
    if (!s || !s->initialized)
        return;
    if (s->staged)
        gb_wall_abort(s);
    s->closing = true;
    gb_wall_plan_destroy(&s->active_plan);
    gb_wall_portal_bus_stop(s->portal_bus);
    cancel_prewarm_child(s);
    disarm_gpu_idle(s);
    for (struct gb_wall_output_state *o = s->outputs; o; o = o->next)
        close_output_state(o);
    s->dirty = true;
}

bool gb_wall_closed(const struct gb_wall_service *s)
{
    if (!s || !s->initialized)
        return true;
    return !s->outputs && !s->gpu && !s->candidate_gpu && !s->retiring_gpu && !s->decoder &&
           !s->prewarm && !s->gpu_idle_ticket && !s->gpu_idle_cancel &&
           gb_wall_portal_bus_closed(s->portal_bus);
}

void gb_wall_destroy(struct gb_wall_service *s)
{
    if (!s || !s->initialized)
        return;
    gb_wall_portal_bus_destroy(&s->portal_bus);
    gb_gpu_capture_pool_release(s->capture_pool);
    s->capture_pool = nullptr;
    gb_wall_plan_destroy(&s->active_plan);
    gb_wall_plan_destroy(&s->staged_plan);
    clear_stage_resources(s);
    gb_wall_cache_finish(&s->cache);
    if (s->cache.directory >= 0) {
        close(s->cache.directory);
        s->cache.directory = -1;
    }
    if (s->preview_dir_fd >= 0) {
        close(s->preview_dir_fd);
        s->preview_dir_fd = -1;
    }
    s->initialized = false;
}

int gb_wall_next(struct gb_wall_service *s)
{
    if (!s || !s->initialized || !s->active_plan)
        return -ENODEV;
    bool any = false;
    for (struct gb_wall_output_state *o = s->outputs; o; o = o->next) {
        if (o->closing)
            continue;
        trigger_cycle(o);
        any = true;
    }
    s->dirty = true;
    return any ? 0 : -ENODEV;
}

const struct gb_wall_backdrop_frame *gb_wall_output_frame(const struct gb_wall_service *s,
                                                          uint64_t output)
{
    for (const struct gb_wall_output_state *o = s->outputs; o; o = o->next)
        if (!o->closing && o->shell_identity == output) {
            if (o->t_state == T_COMMIT_STEP)
                return &o->next_frame;
            return o->displayed_frame.revision && !o->displayed_frame.endpoint ? &o->displayed_frame
                                                                               : nullptr;
        }
    return nullptr;
}

void gb_wall_set_backdrop_hook(struct gb_wall_service *s, gb_wall_backdrop_fn fn,
                               gb_wall_region_fn region, void *context)
{
    if (!s)
        return;
    s->on_backdrop_change = fn;
    s->backdrop_region = region;
    s->backdrop_context = context;
}

bool gb_wall_output_backdrop(const struct gb_wall_service *s, uint64_t shell_identity,
                             struct gb_wall_backdrop_view *out)
{
    if (out)
        *out = (struct gb_wall_backdrop_view){.fd = -1};
    if (!s || !out || !shell_identity || s->closing)
        return false;
    for (const struct gb_wall_output_state *o = s->outputs; o; o = o->next) {
        if (o->closing || o->shell_identity != shell_identity)
            continue;
        if (o->current_source.fd < 0 || !o->backdrop_revision || o->current_source.width <= 0 ||
            o->current_source.height <= 0 || !o->backdrop_wl_w || !o->backdrop_wl_h ||
            !gb_scale_canonical(o->backdrop_scale))
            return false;
        const struct gb_wall_backdrop_frame *frame =
            o->t_state == T_COMMIT_STEP ? &o->next_frame : &o->displayed_frame;
        *out = (struct gb_wall_backdrop_view){
            .fd = frame->endpoint ? o->pending_source.fd : o->current_source.fd,
            .pixel_width = (uint32_t)o->current_source.width,
            .pixel_height = (uint32_t)o->current_source.height,
            .wl_width = o->backdrop_wl_w,
            .wl_height = o->backdrop_wl_h,
            .scale = o->backdrop_scale,
            .revision = frame->endpoint ? frame->revision : o->backdrop_revision,
        };
        return true;
    }
    return false;
}
