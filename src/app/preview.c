#include "preview.h"
#include "broker/files.h"
#include "cli/diag.h"
#include "config/load.h"
#include "configuration.h"
#include "dashboard.h"
#include "encoder.h"
#include "glass_backdrop.h"
#include "glass_feedback.h"
#include "gpu/capture.h"
#include "gpu/protocol.h"
#include "graphics.h"
#include "input.h"
#include "inspect.h"
#include "keyboard/composition.h"
#include "live.h"
#include "output.h"
#include "reactor/syscalls.h"
#include "render/api.h"
#include "render/arena.h"
#include "render/protocol.h"
#include "render/text.h"
#include "scene/image.h"
#include "system/paths.h"
#include "system/signals.h"
#include "wallpaper.h"
#include "wayland/shell.h"
#include "worker/supervisor.h"
#include "worker/wire.h"
#include <errno.h>
#include <poll.h>
#include <stdckdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <tracy/TracyC.h>
#include <unistd.h>

struct seat_record {
    struct seat_record *next;
    uint64_t seat_id, context;
    bool present;
};

struct preview_buffer {
    struct preview_buffer *next;
    struct preview_buffer **back;
    struct gb_pixel_slot *slot;
    struct gb_surface_buffer *buffer;
    uint64_t sequence;
};
struct task_link {
    struct view *next, *previous;
    bool queued;
};
struct task_queue {
    struct view *first, *last;
};
enum { BUILD_TASK, ENCODE_TASK, PACE_TASK, STORAGE_WAIT, TASK_COUNT };
struct monitor {
    struct monitor *next;
    uint64_t identity, revision, context, references;
    char *saved_name, *saved_desc, *saved_make, *saved_model;
    bool present, closed, recover, dormant;
    struct view **current;
    uint32_t count;
};
struct held_frame {
    struct gb_frame frame;
    struct preview_buffer *buffer;
    struct gb_graphics_slot *gpu;
    struct gb_input_snapshot *input;
    struct gb_presentation_snapshot *snapshot;
    struct gb_text_target target;
    struct gb_text_anchor anchor;
    struct gb_cursor_rect caret;
    struct gb_damage damage;
    uint64_t sequence, composition;
    uint32_t missing, length;
    uint32_t input_region_count, opaque_region_count;
    struct gb_sp120_rect *input_regions, *opaque_regions;
    bool animating, has_regions;
    uint8_t positions[];
};
struct popup_view {
    struct view *parent, *sibling, **sibling_link;
    struct gb_popup_launch launch;
    uint8_t material_layout[16];
    struct gb_popup_ticket *ticket;
    struct gb_input_snapshot *launch_snapshot;
    struct gb_action_image *on_close_image;
    struct gb_sp120_rect anchor;
    uint64_t measured_revision;
    uint32_t max_width, max_height;
    uint32_t on_close_action;
    bool dirty, waiting, seen_open, on_open_done, ready_seen, live_glass;
};
struct view {
    struct view *next;
    struct view *queue_next, *queue_prev;
    struct preview *app;
    struct monitor *monitor, *migrated_from;
    struct popup_view *popup;
    struct view *popup_children;
    struct gb_dashboard_view *dashboard;
    struct gb_output_effective effective;
    struct gb_surface_config config;
    struct gb_hit_image *frame_geometry, *glass_geometry;
    struct gb_presentation_snapshot *glass_snapshot;
    struct gb_glass_feedback frame_feedback;
    struct gb_bytes material_group;
    uint64_t material_geometry, material_revision;
    gb_raster_scale material_scale;
    struct gb_glass_motion glass_motion;
    bool material_wait, frame_used_wallpaper, frame_cached_sdf;
    struct gb_glass_backdrop_state backdrop;
    uint64_t frame_crop;
    bool crop_missed;
    struct gb_presentation_snapshot *latest;
    struct gb_presentation_snapshot *image_snapshot, *staged_snapshot, *active_snapshot;
    struct gb_scene_imports *image_imports, *staged_imports, *active_imports;
    struct gb_input_snapshot *committed_input;
    struct held_frame *held;
    union {
        struct {
            struct view *previous, *successor;
        };
        struct {
            struct view *configure_before, *configure_after;
        };
    };
    struct view **proposal;
    struct task_link tasks[TASK_COUNT];
    struct gb_surface *surface;
    struct gb_graphics_view *graphic;
    uint64_t gpu_revision, blocked_feedback;
    struct preview_buffer *buffers;
    uint64_t output, identity;
    union {
        uint64_t displayed;
        uint64_t configure_until;
        size_t configure_position; /* Before a proposed role can draw its first frame. */
    };
    uint64_t blocked_color_catalog;
    uint64_t captured, image_revision, admitted, staged, active, content;
    uint64_t failed_revision, failed_geometry, blocked_geometry;
    union {
        uint64_t configure_started; /* Before the role can request pixel storage. */
        uint64_t waiting_geometry;
    };
    struct gb_inspect_frame_window frame_window;
    uint64_t last_present_ns, render_started_ns, commit_started_ns;
    uint32_t last_resized_w, last_resized_h;
    int image_fd, reported;
    bool abort_stage, ime_dirty, animating, last_partial_damage;
    bool patch_pending, force_full_encode, last_frame_had_regions;
    bool present, ready, created, dropped, graphite, replace_gpu;
    unsigned queue;
};
#include "configure_wait.h"
struct reload_monitor {
    struct reload_monitor *next;
    struct monitor *monitor;
    struct view **slots;
    uint64_t revision;
};
struct reload {
    struct configure_queue configures;
    struct gb_config_load *load;
    struct gb_file_scan *files;
    struct gb_declarations *declarations;
    struct gb_bytes *bars;
    struct reload_monitor *monitors;
    char *preparer;
    uint64_t requested, started, catalog, next_req_id;
    struct {
        uint64_t req_id, target_gen;
    } waiters[GB_INSPECT_MAX_CLIENTS];
    size_t waiter_count;
    uint32_t bar_count, source, last_span_start, last_span_end;
    char last_error_msg[256];
    size_t frames_needed;
    int error;
    bool staged, unchanged, needs_keyboard;
};
struct render_channels {
    uint32_t input, output;
};
static struct render_channels channels_for(size_t composition, bool gpu)
{
    constexpr uint32_t header = GB_RENDER_FRAME_BYTES + GB_RENDER_FRAME_CROP_BYTES;
    uint32_t frame =
        composition >= UINT32_MAX - header ? UINT32_MAX : (uint32_t)composition + header;
    uint32_t reply = GB_RENDER_REPLY_BYTES + GB_DAMAGE_WIRE_MAX;
    if (gpu && reply < GB_GPU_REPLY_BYTES)
        reply = GB_GPU_REPLY_BYTES;
    return (struct render_channels){frame > (1u << 20) ? frame : (1u << 20),
                                    frame > reply ? frame : reply};
}
struct preview {
    struct gb_event_sink sink;
    struct gb_reactor *reactor;
    struct gb_wayland *connection;
    struct gb_shell *shell;
    struct gb_graphics *graphics;
    struct gb_graphics_slot *pending_gpu;
    struct gb_pixel_arena *arena;
    struct gb_shm_pool *pool;
    struct gb_worker *renderer;
    uint64_t control_sequence;
    struct render_channels channels, desired, sending;
    uint32_t control;
    int arena_error, renderer_error;
    bool hybrid, gpu_worker, arena_bound, auto_renderer, using_graphite, has_promoted_origin,
        promoted_active;
    char renderer_fallback[256];
    struct gb_config_origin promoted_origin;
    char *promoted_path;
    struct gb_live *live;
    struct gb_dashboard *dashboard;
    struct gb_inspect_server *inspect;
    struct gb_wall_service wallpaper;
    bool starting_wallpaper;
    char *inspect_socket;
    struct seat_record *seats;
    uint64_t seat_revision, clipboard_stamp, started_ns, reload_published, reload_failures;
    struct gb_declarations *configuration;
    struct reload reload;
    struct configure_queue popup_waits;
    struct gb_input *input;
    struct gb_keyboards *keyboards;
    struct gb_image_encoder *encoder;
    struct gb_scene_resources *resources;
    struct gb_epoch_allocator epochs;
    struct gb_glob_workspace *selectors;
    struct gb_bytes *bars;
    uint32_t bar_count;
    struct monitor *monitors;
    struct task_queue tasks[TASK_COUNT];
    struct view *encoding_view;
    struct gb_text_snapshot *text, *pending_text;
    struct gb_presentation_snapshot *pending_snapshot;
    struct gb_scene_imports *pending_imports;
    struct gb_input_snapshot *pending_input;
    struct gb_signals signals;
    gb_source signal_source;
    gb_ticket signal_poll, signal_cancel, duration, duration_cancel;
    struct view *views, *pending_view;
    struct preview_buffer *reaping;
    struct view *ready_head, *ready_tail, *credit_head, *credit_tail;
    struct preview_buffer *pending_buffer;
    struct gb_frame pending_frame;
    uint64_t pending_ime_generation;
    struct gb_text_target pending_ime_target;
    struct gb_text_anchor pending_anchor;
    struct gb_cursor_rect pending_caret;
    struct gb_bytes pending_positions;
    struct gb_damage pending_damage;
    struct gb_sp120_rect *region_input_buf, *region_opaque_buf;
    uint32_t region_input_cap, region_opaque_cap;
    uint32_t pending_region_input_count, pending_region_opaque_count;
    uint8_t *patch_buf;
    uint32_t patch_cap;
    uint64_t pending_sequence, next_view, catalog, deadline, jobs, commits, created;
    uint64_t evictions, reap_turns;
    uint64_t provider_drain_deadline;
    uint64_t pending_revision, pending_resource, pending_measure;
    struct gb_surface_backdrop pending_backdrop;
    int pending_fd;
    unsigned operation;
    struct gb_output_info *outputs;
    uint32_t output_capacity, pending_missing;
    bool render_ready, render_closed, result_ready, closing, renderer_stopped, shell_stopped,
        maintenance, pending_animating, pending_has_regions, clipboard_attached;
    int error, interrupted, render_status, input_status, output_failure;
    const struct gb_preview_options *options;
    uint64_t renderer_start_commits;
    bool retiring_renderer;
    struct gb_graphics_stats previous_graphics;
    struct gb_scene_resource_stats previous_images;
    uint8_t *job;
    uint32_t job_size;
    bool recover_outputs;
};
static_assert(offsetof(struct preview, sink) == 0);
enum {
    TEXT_FRAME,
    TEXT_DROP,
    SCENE_LOAD,
    SCENE_PATCH,
    SCENE_MEASURE,
    SCENE_BACKDROP,
    SCENE_FRAME,
    SCENE_ABORT,
    SCENE_DROP,
    PIXELS_LOAD,
    PIXELS_DROP
};
enum { RENDER_OWNER = 1, WAYLAND_OWNER = 2, SIGNAL_OWNER = 3, DURATION_OWNER = 4 };
enum { UNQUEUED, READY_QUEUE, CREDIT_QUEUE };
static void task_remove(struct view *v, unsigned kind)
{
    struct task_link *link = &v->tasks[kind];
    if (!link->queued)
        return;
    struct task_queue *queue = &v->app->tasks[kind];
    if (link->previous)
        link->previous->tasks[kind].next = link->next;
    else
        queue->first = link->next;
    if (link->next)
        link->next->tasks[kind].previous = link->previous;
    else
        queue->last = link->previous;
    *link = (struct task_link){0};
}
static void task_add(struct view *v, unsigned kind)
{
    struct task_link *link = &v->tasks[kind];
    if (link->queued)
        return;
    struct task_queue *queue = &v->app->tasks[kind];
    link->queued = true;
    link->previous = queue->last;
    if (queue->last)
        queue->last->tasks[kind].next = v;
    else
        queue->first = v;
    queue->last = v;
}
static void model_changed(void *owner)
{
    task_add(owner, BUILD_TASK);
}
static void unqueue(struct view *v)
{
    if (!v->queue)
        return;
    struct preview *p = v->app;
    struct view **head = v->queue == READY_QUEUE ? &p->ready_head : &p->credit_head;
    struct view **tail = v->queue == READY_QUEUE ? &p->ready_tail : &p->credit_tail;
    if (v->queue_prev)
        v->queue_prev->queue_next = v->queue_next;
    else
        *head = v->queue_next;
    if (v->queue_next)
        v->queue_next->queue_prev = v->queue_prev;
    else
        *tail = v->queue_prev;
    v->queue = UNQUEUED;
    v->queue_next = v->queue_prev = nullptr;
}
static void enqueue(struct view *v, unsigned queue)
{
    if (v->queue == queue)
        return;
    unqueue(v);
    struct preview *p = v->app;
    struct view **head = queue == READY_QUEUE ? &p->ready_head : &p->credit_head;
    struct view **tail = queue == READY_QUEUE ? &p->ready_tail : &p->credit_tail;
    v->queue = queue;
    v->queue_prev = *tail;
    if (*tail)
        (*tail)->queue_next = v;
    else
        *head = v;
    *tail = v;
}
static void arena_available(struct preview *p)
{
    if (p->reaping)
        return;
    while (p->tasks[STORAGE_WAIT].first) {
        struct view *v = p->tasks[STORAGE_WAIT].first;
        task_remove(v, STORAGE_WAIT);
        enqueue(v, READY_QUEUE);
    }
}
static void graphics_wake(void *ctx, bool space)
{
    struct view *v = ctx;
    v->app->maintenance = true;
    if (space)
        arena_available(v->app);
    if (v->dashboard)
        task_add(v, PACE_TASK);
    enqueue(v, READY_QUEUE);
}
static void desired_view_backdrop(const struct preview *p, const struct view *v,
                                  struct gb_surface_backdrop *out);
static enum gb_backdrop_step view_render_step(const struct view *v, uint64_t geometry,
                                              struct gb_surface_backdrop *desired)
{
    if (!v->present || (v->blocked_geometry == geometry &&
                        v->blocked_feedback == gb_graphics_generation(v->graphic)))
        return GB_BACKDROP_WAIT;
    if (!v->app->dashboard)
        return GB_BACKDROP_DRAW;
    uint64_t revision = v->staged ? v->staged : v->active;
    if (!revision)
        return GB_BACKDROP_WAIT;
    desired_view_backdrop(v->app, v, desired);
    bool failed = revision == v->failed_revision && geometry == v->failed_geometry;
    if (failed && v->frame_crop) {
        const struct gb_wall_backdrop_frame *crop =
            gb_wall_output_frame(&v->app->wallpaper, v->output);
        failed = crop && crop->revision == v->frame_crop;
    }
    return gb_glass_backdrop_next(&v->backdrop, desired, failed);
}
static bool view_can_render(void *ctx, uint64_t geometry)
{
    struct gb_surface_backdrop desired;
    return view_render_step(ctx, geometry, &desired) != GB_BACKDROP_WAIT;
}
static void record_surface_presentations(struct view *v)
{
    if (!v->surface)
        return;
    struct gb_surface_presentation pres;
    while (gb_surface_take_presentation(v->surface, &pres) > 0) {
        if (pres.status == 0) {
            uint64_t pres_ns = pres.seconds * UINT64_C(1000000000) + pres.nanoseconds;
            uint64_t latency = (pres.clock_id == CLOCK_MONOTONIC && v->commit_started_ns &&
                                pres_ns >= v->commit_started_ns)
                                   ? (pres_ns - v->commit_started_ns)
                                   : 0;
            uint64_t interval = (v->last_present_ns && pres_ns >= v->last_present_ns)
                                    ? (pres_ns - v->last_present_ns)
                                    : 0;
            uint64_t prep = (v->commit_started_ns && v->render_started_ns &&
                             v->commit_started_ns >= v->render_started_ns)
                                ? (v->commit_started_ns - v->render_started_ns)
                                : 0;
            v->last_present_ns = pres_ns;
            gb_inspect_frame_record(&v->frame_window, latency, interval, prep, pres.refresh_ns,
                                    pres.flags, pres.clock_id, v->last_partial_damage);
        } else {
            gb_inspect_frame_discard(&v->frame_window, false);
        }
    }
}
static void surface_changed(void *context, unsigned changes)
{
    struct view *v = context;
    if (changes & GB_SURFACE_PRESENTATION)
        record_surface_presentations(v);
    if (changes == GB_SURFACE_PRESENTATION)
        return;
    if (v->popup && v->popup->waiting && (changes & GB_SURFACE_FIRST_CONFIGURE)) {
        configure_remove(&v->app->popup_waits, v);
        v->popup->waiting = false;
    }
    if (v->proposal && (changes & GB_SURFACE_FIRST_CONFIGURE)) {
        if (v->configure_position)
            configure_remove(&v->app->reload.configures, v);
        v->configure_started = 0;
    }
    if ((changes & GB_SURFACE_COLOR) && v->graphic) {
        int r = gb_graphics_set_color(
            v->graphic, gb_surface_gpu_target(v->surface, v->app->options->background));
        if (r < 0) {
            v->app->error = r;
            v->app->closing = true;
            return;
        }
        if (r > 0) {
            v->blocked_geometry = 0;
            v->blocked_feedback = 0;
        }
    }
    if (changes & GB_SURFACE_BUFFER_RELEASED)
        arena_available(v->app);
    if (changes & GB_SURFACE_COMPOSITION) {
        v->ime_dirty = true;
        v->app->maintenance = true;
    }
    if (v->dashboard) {
        struct gb_surface_status status;
        int r = gb_surface_get_status(v->surface, &status);
        if (!r && v->proposal && v->configure_position && status.closed)
            configure_remove(&v->app->reload.configures, v);
        if (!r)
            r = gb_dashboard_view_output(v->dashboard, status.frames, false);
        if (r && r != -ESHUTDOWN) {
            if (!v->app->error)
                v->app->error = r;
            v->app->closing = true;
        }
        task_add(v, PACE_TASK);
    }
    if (changes & (GB_SURFACE_MAINTENANCE | GB_SURFACE_BUFFER_RELEASED))
        v->app->maintenance = true;
    enqueue(v, READY_QUEUE);
}
static int accept(void *context, const struct gb_io_event *event)
{
    struct preview *p = context;
    if (event->owner == SIGNAL_OWNER) {
        if (event->ticket == p->signal_cancel) {
            p->signal_cancel = 0;
            return gb_reactor_retire(p->reactor, SIGNAL_OWNER, event->ticket);
        }
        if (event->ticket != p->signal_poll)
            return -ESTALE;
        if (!(event->flags & IORING_CQE_F_MORE)) {
            p->signal_poll = 0;
            int r = gb_reactor_retire(p->reactor, SIGNAL_OWNER, event->ticket);
            if (r < 0)
                return r;
        }
        if (event->result == -ECANCELED)
            return 0;
        if (event->result < 0)
            return event->result;
        int number = 0;
        int r = gb_signals_read(&p->signals, &number);
        if (r > 0 && number == SIGHUP && !p->closing) {
            if (p->reload.requested == UINT64_MAX)
                return -EOVERFLOW;
            ++p->reload.requested;
        } else if (r > 0 && number != SIGHUP) {
            p->interrupted = number;
            p->closing = true;
        }
        if (!p->closing && r >= 0 && !p->signal_poll)
            r = gb_reactor_watch(p->reactor, SIGNAL_OWNER, p->signal_source, POLLIN, true, p,
                                 &p->signal_poll);
        return r < 0 ? r : 0;
    }
    if (event->owner != DURATION_OWNER)
        return -EPROTO;
    if (event->ticket == p->duration_cancel)
        p->duration_cancel = 0;
    else if (event->ticket == p->duration) {
        p->duration = 0;
        if (!event->result)
            p->closing = true;
    } else
        return -ESTALE;
    return gb_reactor_retire(p->reactor, DURATION_OWNER, event->ticket);
}
static int future(uint64_t *end)
{
    uint64_t now;
    int r = gb_sys_monotonic(&now);
    if (r < 0)
        return r;
    return ckd_add(end, now, 5'000'000'000) ? -EOVERFLOW : 0;
}
static void fail_command(struct preview *p, int error)
{
    /* An inaccessible transport cannot prove release of its leases. End this
     * command's process domain instead of freeing/reusing their memory. */
    if (p->renderer && !p->render_closed) {
        int r = gb_worker_abort(p->renderer, error);
        (void)r;
    }
    fprintf(stderr, "gaybar: preview transport/retirement failed: %d\n", error);
    fflush(stderr);
    _Exit(1);
}
static bool frame_operation(unsigned operation)
{
    return operation == TEXT_FRAME || operation == SCENE_FRAME;
}
static int invalidate_scene(struct view *v)
{
    if (v->content == UINT64_MAX)
        return -EOVERFLOW;
    ++v->content;
    if (!v->surface || !v->present)
        return 0;
    int r = gb_surface_invalidate(v->surface, v->content);
    return r == -ESHUTDOWN ? 0 : r;
}
static void snapshot_set(struct gb_presentation_snapshot **out,
                         struct gb_presentation_snapshot *snapshot)
{
    if (*out == snapshot)
        return;
    gb_presentation_snapshot_acquire(snapshot);
    gb_presentation_snapshot_release(*out);
    *out = snapshot;
}
static void discard_encoded(struct view *v)
{
    if (v->image_fd >= 0) {
        (void)close(v->image_fd);
        v->image_fd = -1;
    }
    snapshot_set(&v->image_snapshot, nullptr);
    gb_scene_imports_release(&v->image_imports);
}
static int make_keyboards(struct preview *p, const struct gb_keyboard_limits *limits,
                          struct gb_keyboards **keys)
{
    char *path = nullptr;
    int r = gb_bundle_path("gaybar-keyboard", &path);
    if (!r)
        r = gb_keyboards_create(keys, p->reactor, &p->epochs, path, limits, gb_input_key, p->input);
    free(path);
    return r;
}
static int open_popup(void *ctx, struct gb_popup_launch *launch, struct gb_popup_ticket **ticket);
static void popup_lifecycle_notify(void *ctx, uint64_t id, bool by_surface, int outcome);
static void popup_anchors_changed(struct view *parent)
{
    for (struct view *v = parent->popup_children; v; v = v->popup->sibling)
        if (v->present) {
            v->popup->dirty = true;
            parent->app->maintenance = true;
        }
}
static int on_view_scroll(void *ctx, uint64_t surface, uint64_t view_node, double sx, double sy)
{
    struct preview *p = ctx;
    for (struct view *v = p->views; v; v = v->next) {
        if (v->present && !v->proposal && v->surface && v->dashboard &&
            gb_surface_identity(v->surface) == surface)
            return gb_dashboard_view_scroll(v->dashboard, view_node, sx, sy);
    }
    return 0;
}
static int on_view_pointer_state(void *ctx, uint64_t surface, uint64_t hovered, uint64_t active)
{
    struct preview *p = ctx;
    for (struct view *v = p->views; v; v = v->next) {
        if (v->present && !v->proposal && v->surface && v->dashboard &&
            gb_surface_identity(v->surface) == surface)
            return gb_dashboard_view_pointer_state(v->dashboard, hovered, active);
    }
    return 0;
}
static void on_glass_pointer(void *ctx, uint64_t surface, const struct gb_pointer_position *point)
{
    struct preview *p = ctx;
    for (struct view *v = p->views; v; v = v->next) {
        if (!v->present || v->proposal || !v->surface || !v->effective.glass_interactive ||
            gb_surface_identity(v->surface) != surface)
            continue;
        struct gb_glass_motion *motion = &v->glass_motion;
        bool changed;
        if (!point) {
            changed = motion->hovered || motion->pressed;
            *motion = (struct gb_glass_motion){};
        } else {
            uint32_t w, h;
            gb_raster_scale backing;
            gb_surface_face_space(v->surface, &w, &h, &backing);
            double ui = gb_scale_factor(gb_surface_ui_scale(v->surface));
            double pixel = 1. / gb_scale_factor(backing);
            bool controls = gb_material_controls(v->effective.glass_elements);
            bool layout = controls || gb_material_view(v->effective.glass_elements);
            double radius = (double)v->effective.glass.radius;
            double dx = (double)point->x / 256., dy = (double)point->y / 256.;
            /* Use the exact position that can be carried on the frame
             * wire for both host classification and worker feedback. */
            double x = (double)(float)(dx * ui), y = (double)(float)(dy * ui), side = 0;
            uint64_t hit = 0;
            if (layout) {
                /* Read only committed geometry. A held or failed frame
                 * can already have replaced the blur staging group. */
                uint32_t count;
                const struct gb_material_box *boxes =
                    gb_hit_image_materials(v->glass_geometry, &count);
                if (controls) {
                    /* The bar's corner policy clips its controls, but
                     * doesn't determine their individual radii. */
                    if (!wm_panel_hit(x, y, w, h, radius))
                        count = 0;
                    radius = -1.;
                }
                while (count) {
                    const struct gb_material_box *box = &boxes[--count];
                    struct gb_material_rect b =
                        gb_glass_control_rect(gb_material_layout_rect(box, ui), pixel);
                    if (wm_panel_hit(x - b.x, y - b.y, b.width, b.height,
                                     gb_material_corner(b, radius * ui))) {
                        hit = gb_presentation_source_identity(v->glass_snapshot, box->source);
                        side = fmax(b.width, b.height);
                        break;
                    }
                }
            } else {
                hit = gb_glass_hit(v->effective.glass_elements, w, h, radius, pixel, x, y, &side);
            }
            uint64_t now = 0;
            if (motion->primary != point->primary || motion->device != point->device)
                (void)gb_sys_monotonic(&now);
            changed = gb_glass_point(motion, now, point->device, hit, side, (float)x, (float)y,
                                     point->primary);
        }
        /* Advance content even while a frame is in flight. Its completion
         * must not clear a newer pointer transition. */
        if (changed)
            (void)invalidate_scene(v);
        return;
    }
}
static int fallback_to_software(struct preview *p, const char *reason, int err)
{
    if (!p->auto_renderer || !p->using_graphite || p->commits != p->renderer_start_commits)
        return err;
    p->using_graphite = false;
    if (reason && reason[0])
        snprintf(p->renderer_fallback, sizeof(p->renderer_fallback), "%s (%d)", reason, err);
    else
        snprintf(p->renderer_fallback, sizeof(p->renderer_fallback), "%s (%d)",
                 err < 0 && err >= -4095 ? strerror(-err) : "GPU unavailable", err);
    if (p->options->verbose)
        gb_diag_note("renderer = \"auto\": falling back to software-sdr (%s)",
                     p->renderer_fallback);
    if (!p->arena) {
        int r = gb_pixel_arena_create(&p->arena, p->options->arena_bytes);
        if (r)
            return r;
    }
    for (struct view *v = p->views; v; v = v->next) {
        v->graphite = false;
        v->blocked_geometry = 0;
        v->waiting_geometry = 0;
        task_remove(v, STORAGE_WAIT);
        enqueue(v, READY_QUEUE);
    }
    p->maintenance = true;
    return 0;
}
static int input_start(struct preview *p, bool keys)
{
    int r = 0;
    if (!p->input) {
        r = gb_shell_pointer_start(p->shell, 1 << 20);
        if (!r)
            r = gb_input_create(&p->input, p->shell, p->dashboard, 1 << 20, 1 << 24);
        if (!r) {
            gb_input_popups(p->input, open_popup, p);
            gb_input_popup_lifecycle(p->input, popup_lifecycle_notify, p);
            gb_input_scrolls(p->input, on_view_scroll, p);
            gb_input_pointer_states(p->input, on_view_pointer_state, p);
        }
    }
    if (!r && keys && !p->keyboards) {
        const struct gb_decl_runtime *runtime = gb_declarations_runtime(p->configuration);
        r = make_keyboards(p, &runtime->keyboard, &p->keyboards);
        if (!r)
            r = gb_shell_attach_keyboards(p->shell, p->keyboards, runtime->composition_bytes);
    }
    return r;
}
static int refresh_input(struct gb_input_snapshot **owner,
                         struct gb_presentation_snapshot *snapshot)
{
    if (!*owner)
        return 0;
    struct gb_input_snapshot *next = nullptr;
    int r = gb_input_snapshot_refresh(*owner, snapshot, &next);
    if (r == -ESTALE)
        return 0;
    if (r)
        return r;
    gb_input_snapshot_release(*owner);
    *owner = next;
    return 1;
}
static int refresh_semantics(struct view *v)
{
    uint64_t visual = gb_presentation_revision(v->latest);
    bool changed_input = false;
    if (gb_surface_text_available(v->surface) && v->active_snapshot &&
        gb_presentation_revision(v->active_snapshot) == visual) {
        struct gb_text_anchor a = gb_presentation_anchor(v->active_snapshot),
                              b = gb_presentation_anchor(v->latest);
        changed_input =
            memcmp(&a, &b, sizeof(a)) ||
            !gb_text_target_equal(gb_presentation_text_target(v->active_snapshot, nullptr),
                                  gb_presentation_text_target(v->latest, nullptr));
    }
    struct gb_presentation_snapshot **slots[] = {&v->image_snapshot, &v->staged_snapshot,
                                                 &v->active_snapshot};
    for (unsigned i = 0; i < sizeof(slots) / sizeof(*slots); ++i)
        if (*slots[i] && gb_presentation_revision(*slots[i]) == visual)
            snapshot_set(slots[i], v->latest);
    struct preview *p = v->app;
    if (p->pending_view == v && p->pending_snapshot &&
        gb_presentation_revision(p->pending_snapshot) == visual) {
        snapshot_set(&p->pending_snapshot, v->latest);
        int pr = refresh_input(&p->pending_input, v->latest);
        if (pr < 0)
            return pr;
    }
    int refreshed = refresh_input(&v->committed_input, v->latest);
    if (refreshed < 0)
        return refreshed;
    if (refreshed > 0 && v->surface && v->present && v->app->input && v->committed_input)
        gb_input_surface_refreshed(v->app->input, gb_surface_identity(v->surface),
                                   v->committed_input);
    if (refreshed > 0 && !v->last_frame_had_regions && v->surface && v->present &&
        v->config.input_region_mode == GB_INPUT_REGION_INTERACTIVE && v->committed_input) {
        struct gb_sp120_rect *rects = nullptr;
        uint32_t rect_count = 0;
        if (!gb_input_snapshot_interactive_rects(v->committed_input, &rects, &rect_count)) {
            (void)gb_surface_set_input_rects(v->surface, rects, rect_count);
            free(rects);
        }
    }
    if (v->popup_children)
        popup_anchors_changed(v);
    int r = 0;
    if (changed_input) {
        v->failed_revision = 0;
        gb_surface_text_changed(v->surface);
        r = invalidate_scene(v);
    }
    return r;
}
static bool view_material_layout(const struct view *v)
{
    return gb_material_uses_view(v->effective.glass_elements) && v->effective.glass.kind;
}

/* Geometry and the input snapshot share an immutable frame resource. Keep the
 * optical group across content-only changes, even if the hit tree was rebuilt. */
static int receive_material(struct view *v, const struct gb_hit_image *image, uint64_t geometry)
{
    if (!gb_material_view(v->effective.glass_elements))
        return 0;
    gb_raster_scale ui = gb_surface_ui_scale(v->surface);
    if (v->material_group.data && v->material_geometry == geometry && v->material_scale == ui)
        return 0;
    uint32_t count, length;
    const struct gb_material_box *boxes = gb_hit_image_materials(image, &count);
    uint32_t stride = 32;
    for (uint32_t i = 0; i < count; ++i)
        if (boxes[i].radius >= 0) {
            stride = 40;
            break;
        }
    if (ckd_mul(&length, count, stride) || ckd_add(&length, length, 16u))
        return -EOVERFLOW;
    uint8_t *group = (uint8_t *)v->material_group.data;
    bool changed = length != v->material_group.length;
    if (changed) {
        uint8_t *grown = realloc(group, length);
        if (!grown)
            return -ENOMEM;
        group = grown;
    }
    double scale = gb_scale_factor(ui), spacing;
    memcpy(&spacing, v->effective.glass_elements.data + 8, 8);
    spacing *= scale;
    changed |= v->material_scale != ui;
    const char *encoding = stride == 40 ? "GGE2" : "GGE1";
    changed = changed || memcmp(group, encoding, 4) != 0;
    memcpy(group, encoding, 4);
    gb_put_u32(group + 4, count);
    memcpy(group + 8, &spacing, 8);
    for (uint32_t i = 0; i < count; ++i) {
        struct gb_material_rect rect = gb_material_layout_rect(&boxes[i], scale);
        uint8_t *dest = group + 16 + (size_t)i * stride;
        if (changed || memcmp(dest, &rect, stride)) {
            changed = true;
            memcpy(dest, &rect, stride);
        }
    }
    v->material_group = (struct gb_bytes){group, length};
    v->material_scale = ui;
    v->material_geometry = geometry;
    if (changed) {
        if (v->material_revision == UINT64_MAX)
            return -EOVERFLOW;
        ++v->material_revision;
    }
    return 0;
}
static void desired_view_backdrop(const struct preview *p, const struct view *v,
                                  struct gb_surface_backdrop *out)
{
    *out = (struct gb_surface_backdrop){.fd = -1};
    if (!p->dashboard || !v->surface || !v->config.native_face || v->popup ||
        v->effective.glass_backdrop == GB_GLASS_BACKDROP_COMPOSITOR)
        return;
    struct gb_wall_backdrop_view wall;
    if (!gb_wall_output_backdrop(&p->wallpaper, v->output, &wall))
        return;
    double wl_x = 0, wl_y = 0;
    bool docked = false;
    gb_surface_output_placement(v->surface, wall.wl_width, wall.wl_height, &wl_x, &wl_y, &docked);
    if (v->effective.glass_backdrop != GB_GLASS_BACKDROP_WALLPAPER && !docked)
        return;
    *out = (struct gb_surface_backdrop){
        .fd = wall.fd,
        .revision = wall.revision,
        .wall_px_w = wall.pixel_width,
        .wall_px_h = wall.pixel_height,
        .wall_wl_w = wall.wl_width,
        .wall_wl_h = wall.wl_height,
        .wall_scale = wall.scale,
        .bar_wl_x = wl_x,
        .bar_wl_y = wl_y,
    };
}
static struct wm_backdrop_rect wallpaper_region(void *context, uint64_t shell_identity)
{
    struct preview *p = context;
    struct wm_backdrop_rect area = {};
    for (const struct view *v = p->views; v; v = v->next) {
        if (!v->present || v->proposal || v->popup || v->output != shell_identity ||
            !v->config.native_face)
            continue;
        struct gb_surface_backdrop wall;
        desired_view_backdrop(p, v, &wall);
        if (!wall.revision)
            continue;
        struct gb_surface_status st;
        if (gb_surface_get_status(v->surface, &st) || st.closed || !st.configured)
            continue;
        if (v->crop_missed)
            return (struct wm_backdrop_rect){0, 0, wall.wall_px_w, wall.wall_px_h};
        struct gb_bytes group = v->effective.glass_elements;
        bool controls = gb_material_controls(group);
        if (controls)
            group = (struct gb_bytes){};
        else if (gb_material_view(group))
            group = v->material_group;
        uint32_t w, h;
        gb_raster_scale backing;
        gb_surface_face_space(v->surface, &w, &h, &backing);
        if (!w || !h || !backing || !st.geometry.pixel_width || !st.geometry.pixel_height)
            continue;
        struct wm_backdrop_rect b = gb_glass_backdrop_region(
            &wall, v->effective.glass, group, v->effective.glass_interactive && !controls, backing,
            w, h, st.geometry.pixel_width, st.geometry.pixel_height);
        if (b.x0 >= b.x1 || b.y0 >= b.y1)
            continue;
        if (!area.x1 || b.x0 < area.x0)
            area.x0 = b.x0;
        if (!area.y1 || b.y0 < area.y0)
            area.y0 = b.y0;
        if (b.x1 > area.x1)
            area.x1 = b.x1;
        if (b.y1 > area.y1)
            area.y1 = b.y1;
    }
    return area;
}

static bool backdrop_needs_sync(const struct preview *p, const struct view *v)
{
    struct gb_surface_backdrop desired;
    desired_view_backdrop(p, v, &desired);
    enum gb_backdrop_step step = gb_glass_backdrop_next(&v->backdrop, &desired, false);
    if (step == GB_BACKDROP_BIND || step == GB_BACKDROP_UPDATE)
        return true;
    const struct gb_wall_backdrop_frame *crop =
        desired.revision ? gb_wall_output_frame(&p->wallpaper, v->output) : nullptr;
    return (crop ? crop->revision : 0) != v->frame_crop;
}
static void on_wallpaper_backdrop_change(void *context, uint64_t shell_identity)
{
    struct preview *p = context;
    if (!p || p->closing)
        return;
    for (struct view *v = p->views; v; v = v->next) {
        if (!v->present || v->proposal || v->popup || v->output != shell_identity ||
            !v->config.native_face || !backdrop_needs_sync(p, v))
            continue;
        (void)invalidate_scene(v);
        enqueue(v, READY_QUEUE);
        p->maintenance = true;
    }
}
static int stage_view_material(struct view *v, const struct gb_frame *frame)
{
    if (v->config.native_face) {
        int r = 0;
        if (v->frame_used_wallpaper) {
            r = gb_surface_stage_clear_blur(v->surface, frame);
        } else {
            bool layout = gb_material_view(v->effective.glass_elements);
            bool controls = gb_material_controls(v->effective.glass_elements);
            double radius = (double)v->effective.glass.radius;
            if (layout && radius >= 0)
                radius *= gb_scale_factor(v->material_scale);
            struct gb_bytes group = layout     ? v->material_group
                                    : controls ? (struct gb_bytes){}
                                               : v->effective.glass_elements;
            struct gb_glass_lift lift = {};
            const struct gb_glass_feedback *f = &v->frame_feedback;
            bool live = v->popup && v->popup->live_glass;
            uint32_t hover = 0;
            if (!controls && (f->lift != 0.f || (live && (f->contact || f->glow > 0.f)))) {
                uint32_t w, h;
                gb_raster_scale backing;
                gb_surface_face_space(v->surface, &w, &h, &backing);
                double side = 0;
                if (live && f->contact)
                    hover = gb_glass_hit(group, w, h, radius, 1. / gb_scale_factor(backing),
                                         (double)f->x, (double)f->y, &side);
                uint32_t hit = gb_glass_hit(group, w, h, radius, 1. / gb_scale_factor(backing),
                                            (double)f->press_x, (double)f->press_y, &side);
                uint32_t count;
                const struct gb_material_box *boxes =
                    gb_hit_image_materials(v->frame_geometry, &count);
                if (hit && (!layout || (hit <= count && f->press_source &&
                                        boxes[hit - 1].source == f->press_source - 1))) {
                    lift.element = hit;
                    lift.zoom = gb_glass_zoom((float)side, f->lift);
                }
            }
            if (live)
                r = gb_surface_stage_glass(v->surface, frame, v->material_revision,
                                           v->effective.glass, radius, group, hover, lift.element,
                                           f, v->frame_cached_sdf);
            else
                r = gb_surface_stage_blur(v->surface, frame, v->material_revision,
                                          v->effective.glass.kind, radius, group, lift);
        }
        if (r == -EAGAIN) {
            enqueue(v, CREDIT_QUEUE);
            return 0;
        }
        return r ? r : 1;
    }
    return 1;
}
static int receive_input(struct preview *p, const struct gb_worker_notice *notice,
                         const struct gb_render_result *result)
{
    bool expected = p->operation == SCENE_FRAME && !result->error && p->pending_snapshot &&
                    gb_presentation_input(p->pending_snapshot);
    bool frame = p->operation == SCENE_FRAME && !result->error && p->pending_snapshot;
    if (notice->has_resource != ((result->flags & GB_RENDER_HIT_IMAGE) != 0) ||
        (notice->has_resource && !frame) || (expected && !notice->has_resource))
        return -EPROTO;
    if (!notice->has_resource) {
        if (!frame)
            return 0;
        gb_hit_image_release(p->pending_view->frame_geometry);
        p->pending_view->frame_geometry = nullptr;
        return receive_material(p->pending_view, nullptr, 0);
    }
    int fd = -1;
    int r = gb_worker_take_resource(p->renderer, notice->sequence, &fd);
    if (r)
        return r;
    struct gb_hit_context context = {.scene = result->scene,
                                     .geometry = result->hit_geometry,
                                     .sources = gb_presentation_source_count(p->pending_snapshot),
                                     .boxes = gb_presentation_box_count(p->pending_snapshot),
                                     .width = p->pending_frame.width,
                                     .height = p->pending_frame.height};
    r = gb_hit_image_refresh(&p->pending_view->frame_geometry, fd, &context,
                             p->options->cache_bytes);
    struct gb_hit_image *hits = p->pending_view->frame_geometry;
    (void)close(fd);
    if (!r && gb_hit_image_material_only(hits) == expected)
        r = -EPROTO;
    if (!r)
        r = receive_material(p->pending_view, hits, result->hit_geometry);
    if (!r && expected)
        r = gb_input_snapshot_create(p->input, p->pending_snapshot, hits, p->pending_frame.content,
                                     p->pending_frame.geometry, &p->pending_input);
    if (r == -ENOMEM || r == -ENOSPC) {
        p->input_status = r;
        return 0;
    }
    return r;
}
static void retire_view(struct view *v);
static int stage_frame_regions(struct view *v, bool has_regions,
                               const struct gb_sp120_rect *input_regions, uint32_t input_count,
                               const struct gb_sp120_rect *opaque_regions, uint32_t opaque_count,
                               const struct gb_input_snapshot *input_snapshot)
{
    if (has_regions)
        return gb_surface_stage_frame_regions(v->surface, input_regions, input_count,
                                              opaque_regions, opaque_count);
    if (v->config.input_region_mode == GB_INPUT_REGION_INTERACTIVE && input_snapshot) {
        struct gb_sp120_rect *rects = nullptr;
        uint32_t rect_count = 0;
        int rr = gb_input_snapshot_interactive_rects(input_snapshot, &rects, &rect_count);
        if (rr)
            return rr;
        int sr = gb_surface_stage_frame_regions(v->surface, rects, rect_count, nullptr, 0);
        free(rects);
        return sr;
    }
    return gb_surface_stage_frame_regions(v->surface, nullptr, 0, nullptr, 0);
}
static void sync_committed_view_input(struct view *v)
{
    if (!v->surface || !v->present || !v->committed_input)
        return;
    if (v->app->input)
        gb_input_surface_refreshed(v->app->input, gb_surface_identity(v->surface),
                                   v->committed_input);
    const struct gb_decl_view *dv =
        v->effective.owner ? gb_declarations_view(v->effective.owner, v->effective.view) : nullptr;
    if (dv && (dv->pointer_actions & GB_VIEW_RESIZE_ACTIONS) && v->app->input) {
        struct gb_surface_status st;
        if (!gb_surface_get_status(v->surface, &st) && st.geometry.width && st.geometry.height &&
            (st.geometry.width != v->last_resized_w || st.geometry.height != v->last_resized_h)) {
            v->last_resized_w = st.geometry.width;
            v->last_resized_h = st.geometry.height;
            (void)gb_input_resize(v->app->input, v->committed_input, st.geometry.width,
                                  st.geometry.height);
        }
    }
}
static void committed(struct view *v, uint64_t sequence, struct gb_input_snapshot **input,
                      uint32_t missing, bool animating, const struct gb_damage *damage,
                      bool has_regions)
{
    uint64_t now = 0;
    (void)gb_sys_monotonic(&now);
    v->commit_started_ns = now;
    v->last_partial_damage = damage && damage->count != GB_DAMAGE_FULL;
    v->last_frame_had_regions = has_regions;
    uint32_t caps = 0;
    bool enumerated = false;
    if (!v->graphite && !gb_shell_capabilities(v->app->shell, &caps, &enumerated) &&
        !(caps & GB_SHELL_PRESENTATION)) {
        uint64_t interval =
            (v->last_present_ns && now >= v->last_present_ns) ? (now - v->last_present_ns) : 0;
        uint64_t prep = (v->render_started_ns && now >= v->render_started_ns)
                            ? (now - v->render_started_ns)
                            : 0;
        v->last_present_ns = now;
        gb_inspect_frame_record(&v->frame_window, 0, interval, prep, 0, 0, CLOCK_MONOTONIC,
                                v->last_partial_damage);
    }
    v->displayed = sequence;
    v->app->renderer_error = 0;
    v->animating = animating;
    gb_input_snapshot_release(v->committed_input);
    v->committed_input = *input;
    *input = nullptr;
    if (v->effective.glass_interactive && view_material_layout(v)) {
        gb_hit_image_acquire(v->frame_geometry);
        gb_hit_image_release(v->glass_geometry);
        v->glass_geometry = v->frame_geometry;
        snapshot_set(&v->glass_snapshot, v->active_snapshot);
        if (v->glass_motion.pressed) {
            uint64_t source = gb_presentation_find_view(v->glass_snapshot, v->glass_motion.pressed);
            uint32_t count;
            const struct gb_material_box *boxes = gb_hit_image_materials(v->glass_geometry, &count);
            uint32_t i = 0;
            while (i < count && boxes[i].source != source)
                ++i;
            /* A hidden control may reappear with its old identity while
             * the button is still down. Only a new press may begin a lift. */
            if (i == count)
                v->glass_motion.pressed = 0;
        }
    }
    /* Even a single actionless capsule can move under a stationary
     * pointer when the compositor resizes its surface. */
    if (v->effective.glass_interactive && !v->committed_input)
        gb_input_refresh_position(v->app->input, gb_surface_identity(v->surface));
    sync_committed_view_input(v);
    if (v->popup_children)
        popup_anchors_changed(v);
    gb_surface_text_changed(v->surface);
    if (v->animating && v->surface && v->present)
        (void)gb_surface_repaint(v->surface);
    ++v->app->commits;
    if (missing)
        fprintf(stderr, "gaybar: preview frame has %u missing glyphs\n", missing);
    if (v->previous)
        retire_view(v->previous);
}
static int reserve_region_scratch(struct gb_sp120_rect **buf, uint32_t *cap, uint32_t needed)
{
    if (needed <= *cap)
        return 0;
    uint32_t next = *cap ? *cap : 16u;
    while (next < needed) {
        if (next > UINT32_MAX / 2u) {
            next = needed;
            break;
        }
        next *= 2u;
    }
    size_t bytes = 0;
    if (ckd_mul(&bytes, next, sizeof(**buf)))
        return -EOVERFLOW;
    struct gb_sp120_rect *grown = realloc(*buf, bytes);
    if (!grown)
        return -ENOMEM;
    *buf = grown;
    *cap = next;
    return 0;
}
static int decode_pending_regions(struct preview *p, const struct gb_render_result *result)
{
    p->pending_has_regions = false;
    p->pending_region_input_count = 0;
    p->pending_region_opaque_count = 0;
    if (!(result->flags & GB_RENDER_REGIONS))
        return 0;
    if (p->operation != SCENE_FRAME)
        return -EPROTO;
    bool input_overflow = (result->region_flags & GB_RENDER_REGIONS_INPUT_OVERFLOW) != 0;
    uint32_t in_count =
        input_overflow ? 1u : (result->input_regions.length / GB_RENDER_REGION_RECT_BYTES);
    uint32_t op_count = result->opaque_regions.length / GB_RENDER_REGION_RECT_BYTES;
    int r = reserve_region_scratch(&p->region_input_buf, &p->region_input_cap, in_count);
    if (!r)
        r = reserve_region_scratch(&p->region_opaque_buf, &p->region_opaque_cap, op_count);
    if (r)
        return r;
    if (input_overflow) {
        uint64_t u1 = (uint64_t)p->pending_frame.width * 120u;
        uint64_t v1 = (uint64_t)p->pending_frame.height * 120u;
        if (!u1 || !v1)
            return 0;
        p->region_input_buf[0] =
            (struct gb_sp120_rect){0, 0, u1 > (uint64_t)INT32_MAX ? INT32_MAX : (int32_t)u1,
                                   v1 > (uint64_t)INT32_MAX ? INT32_MAX : (int32_t)v1};
    } else {
        for (uint32_t i = 0; i < in_count; ++i) {
            struct gb_render_region_rect rr = gb_render_region_rect_read(
                result->input_regions.data + (size_t)i * GB_RENDER_REGION_RECT_BYTES);
            p->region_input_buf[i] = (struct gb_sp120_rect){rr.u0, rr.v0, rr.u1, rr.v1};
        }
    }
    for (uint32_t i = 0; i < op_count; ++i) {
        struct gb_render_region_rect rr = gb_render_region_rect_read(
            result->opaque_regions.data + (size_t)i * GB_RENDER_REGION_RECT_BYTES);
        p->region_opaque_buf[i] = (struct gb_sp120_rect){rr.u0, rr.v0, rr.u1, rr.v1};
    }
    p->pending_region_input_count = in_count;
    p->pending_region_opaque_count = op_count;
    p->pending_has_regions = true;
    return 0;
}
static int hold_frame(struct preview *p, struct view *v)
{
    size_t pos_aligned = 0, in_bytes = 0, op_bytes = 0, bytes = 0;
    if (ckd_add(&pos_aligned, (size_t)p->pending_positions.length, 7u))
        return -EOVERFLOW;
    pos_aligned &= ~(size_t)7u;
    if (p->pending_has_regions &&
        (ckd_mul(&in_bytes, p->pending_region_input_count, sizeof(struct gb_sp120_rect)) ||
         ckd_mul(&op_bytes, p->pending_region_opaque_count, sizeof(struct gb_sp120_rect))))
        return -EOVERFLOW;
    if (ckd_add(&bytes, sizeof(struct held_frame), pos_aligned) ||
        ckd_add(&bytes, bytes, in_bytes) || ckd_add(&bytes, bytes, op_bytes))
        return -EOVERFLOW;
    struct held_frame *h = malloc(bytes);
    if (!h)
        return -ENOMEM;
    *h = (struct held_frame){
        .frame = p->pending_frame,
        .buffer = p->pending_buffer,
        .gpu = p->pending_gpu,
        .input = p->pending_input,
        .snapshot = p->pending_snapshot,
        .target = p->pending_ime_target,
        .anchor = p->pending_anchor,
        .caret = p->pending_caret,
        .composition = p->pending_ime_generation,
        .damage = p->pending_damage,
        .sequence = p->pending_sequence,
        .missing = p->pending_missing,
        .animating = p->pending_animating,
        .has_regions = p->pending_has_regions,
        .input_region_count = p->pending_has_regions ? p->pending_region_input_count : 0,
        .opaque_region_count = p->pending_has_regions ? p->pending_region_opaque_count : 0,
        .length = p->pending_positions.length};
    if (h->length)
        memcpy(h->positions, p->pending_positions.data, h->length);
    uint8_t *tail = (uint8_t *)h + sizeof(struct held_frame) + pos_aligned;
    if (h->input_region_count) {
        h->input_regions = (struct gb_sp120_rect *)(void *)tail;
        memcpy(h->input_regions, p->region_input_buf, in_bytes);
        tail += in_bytes;
    }
    if (h->opaque_region_count) {
        h->opaque_regions = (struct gb_sp120_rect *)(void *)tail;
        memcpy(h->opaque_regions, p->region_opaque_buf, op_bytes);
    }
    p->pending_input = nullptr;
    p->pending_snapshot = nullptr;
    v->held = h;
    if (v->proposal && !v->material_wait) {
        if (!p->reload.frames_needed)
            abort();
        --p->reload.frames_needed;
    }
    return 0;
}
static bool held_text_current(const struct view *v)
{
    const struct held_frame *h = v->held;
    if (!v->config.text_input)
        return true;
    bool available = gb_surface_text_available(v->surface);
    struct gb_text_anchor anchor =
        available ? gb_presentation_anchor(h->snapshot) : (struct gb_text_anchor){};
    struct gb_text_target target =
        available ? gb_presentation_text_target(h->snapshot, nullptr) : (struct gb_text_target){};
    return h->composition == gb_surface_preedit_generation(v->surface) &&
           !memcmp(&h->anchor, &anchor, sizeof(anchor)) && gb_text_target_equal(h->target, target);
}
static int finish_held(struct view *v, int outcome)
{
    struct held_frame *h = v->held;
    if (!h)
        return 0;
    if (!outcome && !held_text_current(v))
        outcome = -ESTALE;
    if (!outcome) {
        int sr = stage_frame_regions(v, h->has_regions, h->input_regions, h->input_region_count,
                                     h->opaque_regions, h->opaque_region_count, h->input);
        if (sr)
            outcome = sr;
    }
    struct gb_bytes positions = {h->positions, h->length};
    int r = h->gpu ? gb_graphics_finish(h->gpu, &h->frame, h->sequence, outcome, h->target,
                                        h->caret, positions, &h->damage)
                   : gb_surface_finish_text_frame(v->surface, &h->frame, h->buffer->buffer, outcome,
                                                  h->target, h->caret, positions, &h->damage);
    if (r == -EAGAIN && !outcome)
        return r;
    v->held = nullptr;
    if (!r)
        committed(v, h->sequence, &h->input, h->missing, h->animating, &h->damage, h->has_regions);
    else if (r == -ESTALE)
        gb_inspect_frame_discard(&v->frame_window, true);
    gb_input_snapshot_release(h->input);
    gb_presentation_snapshot_release(h->snapshot);
    free(h);
    return r;
}
static void output_error(struct view *v, int error, uint32_t field, struct gb_bytes key);
static void popup_error(struct view *v, int r);
static bool live_popup_rejected(const struct view *v, int r)
{
    return v->popup && v->popup->live_glass && (r == -ENOTSUP || r == -ERANGE);
}
static void graphics_lost(void *owner, bool displayed, int error)
{
    struct view *v = owner;
    struct preview *p = v->app;
    if (!v->present || p->closing)
        return;
    if (v->popup && displayed) {
        if (p->input && v->surface)
            gb_input_surface_refreshed(p->input, gb_surface_identity(v->surface), nullptr);
        gb_input_snapshot_release(v->committed_input);
        v->committed_input = nullptr;
        int closed = gb_surface_close(v->surface);
        if (closed) {
            p->error = closed;
            p->closing = true;
        }
        retire_view(v);
        return;
    }
    if (v->proposal) {
        if (v->effective.winners[GB_WIN_RENDER_NODE] != GB_SCHEMA_NONE)
            output_error(v, error, GB_WIN_RENDER_NODE, GB_BYTES_LITERAL("render_node"));
        else
            output_error(v, error, GB_WIN_VIEW, GB_BYTES_LITERAL("view"));
    }
    v->failed_revision = v->failed_geometry = v->blocked_geometry = 0;
    if (displayed) {
        /* An exported lost-device image may have undefined pixels. Close
         * only its actual displaying role and keep external leases intact. */
        if (p->input && v->surface)
            gb_input_surface_refreshed(p->input, gb_surface_identity(v->surface), nullptr);
        gb_input_snapshot_release(v->committed_input);
        v->committed_input = nullptr;
        gb_surface_text_changed(v->surface);
        v->replace_gpu = true;
        v->monitor->recover = p->recover_outputs = true;
        int r = gb_surface_close(v->surface);
        if (r) {
            p->error = r;
            p->closing = true;
        }
    } else if (v->held && gb_graphics_slot_failed(v->held->gpu)) {
        int r = finish_held(v, -ESTALE);
        if (r != -ESTALE && r != -ECANCELED) {
            p->error = r ? r : -EPROTO;
            p->closing = true;
        }
        if (v->proposal && !v->material_wait)
            ++p->reload.frames_needed;
        v->material_wait = false;
    }
    graphics_wake(v, true);
}
static void renderer_failed(struct preview *p, int error)
{
    if (p->retiring_renderer || (p->closing && p->renderer_stopped && error == -ECANCELED))
        return;
    bool current = false, proposed = false;
    for (const struct view *v = p->views; v; v = v->next) {
        current |= v->present && !v->proposal && !v->popup;
        proposed |= v->present && v->proposal;
    }
    if (current && !p->wallpaper.active_plan && !p->starting_wallpaper) {
        if (!p->error)
            p->error = error;
        p->closing = true;
        return;
    }
    if (proposed && !p->reload.error)
        p->reload.error = error;
    if (current) {
        p->renderer_error = error;
        gb_diag_error("bar renderer failed: %s (%d)", strerror(-error), error);
        for (struct monitor *m = p->monitors; m; m = m->next) {
            for (uint32_t i = 0; i < m->count; ++i) {
                if (m->current[i])
                    retire_view(m->current[i]);
                m->current[i] = nullptr;
            }
        }
    }
    /* A withdrawn slot is reconsidered on its next output revision or reload.
     * The independently published wallpaper keeps its compositor and GPU leases. */
    p->render_ready = false;
    p->retiring_renderer = p->maintenance = true;
}
static int renderer_progress(struct preview *p)
{
    if (!p->renderer)
        return 0;
    int r = gb_worker_progress(p->renderer);
    if (r < 0)
        return r;
    struct gb_worker_notice notice;
    while ((r = gb_worker_next(p->renderer, &notice)) > 0) {
        if (notice.kind == GB_WORKER_NOTICE_GPU_LOSS) {
            if (!p->graphics || (!p->control && !p->pending_view && !p->pending_resource &&
                                 !gb_graphics_busy(p->graphics)))
                return -EPROTO;
            r = gb_graphics_device_lost(p->graphics, notice.loss.renderer, notice.loss.epoch);
            if (r)
                return r;
        } else if (notice.kind == GB_WORKER_NOTICE_READY) {
            if (notice.status || notice.length)
                renderer_failed(p, notice.status ? notice.status : -EPROTO);
            else
                p->render_ready = true;
        } else if (notice.kind == GB_WORKER_NOTICE_CLOSED) {
            p->render_closed = true;
            p->control = 0;
            gb_graphics_closed(p->graphics);
            p->maintenance = true;
            if ((p->pending_view || p->pending_resource) && !p->result_ready) {
                p->render_status = notice.status ? notice.status : -ECANCELED;
                p->result_ready = true;
            }
        } else if (notice.kind == GB_WORKER_NOTICE_FAILED) {
            renderer_failed(p, notice.status);
        } else if (p->control) {
            struct gb_render_result reply;
            if (notice.sequence != p->control_sequence || notice.status || notice.has_resource ||
                notice.records != 1 ||
                gb_render_result_read(notice.bytes, notice.length, notice.sequence, &reply) ||
                reply.scene || reply.revision || reply.flags)
                return -EPROTO;
            if (p->control == GB_RENDER_CHANNEL_LIMITS && !reply.error) {
                int updated =
                    gb_worker_renderer_channels(p->renderer, p->sending.input, p->sending.output);
                if (updated)
                    return updated;
                p->channels = p->sending;
            } else if (p->control == GB_RENDER_RASTER_ARENA) {
                p->arena_bound = !reply.error;
                p->arena_error = reply.error;
            }
            p->control = 0;
            if (reply.error && !p->reload.staged)
                return reply.error;
            if (reply.error)
                p->reload.error = reply.error;
            p->maintenance = true;
        } else if (gb_graphics_busy(p->graphics)) {
            int received = gb_graphics_reply(p->graphics, &notice);
            if (received)
                return received;
        } else {
            if ((!p->pending_view && !p->pending_resource) ||
                notice.sequence != p->pending_sequence)
                return -EPROTO;
            p->render_status = notice.status;
            if (!notice.status) {
                struct gb_render_result result;
                uint64_t identity = p->pending_resource ? p->pending_resource
                                    : p->dashboard      ? p->pending_view->identity
                                                        : 0;
                int decoded =
                    gb_render_result_read(notice.bytes, notice.length, notice.sequence, &result);
                if (notice.records != 1 || decoded || result.scene != identity ||
                    result.revision != (p->pending_resource ? 0 : p->pending_revision)) {
                    fprintf(stderr,
                            "gaybar: renderer reply rejected at sequence %llu (%u bytes, %u "
                            "records, decoder %d, flags %u)\n",
                            (unsigned long long)notice.sequence, notice.length, notice.records,
                            decoded, notice.length >= 48 ? gb_get_u32(notice.bytes + 44) : 0);
                    return -EPROTO;
                }
                bool cached_sdf = (result.flags & GB_RENDER_GLASS_CACHED_SDF) != 0;
                if (cached_sdf && (p->operation != SCENE_FRAME || !p->pending_view ||
                                   !p->pending_view->popup || !p->pending_view->popup->live_glass))
                    return -EPROTO;
                p->render_status = result.error;
                if (result.flags & GB_RENDER_FENCE_ERROR) {
                    if (p->operation != SCENE_FRAME || notice.has_resource)
                        return -EPROTO;
                    r = gb_graphics_bad_fence(p->pending_gpu, result.node, result.offset,
                                              result.error);
                    if (r)
                        return r;
                }
                if (!result.error && p->operation == SCENE_FRAME) {
                    p->pending_view->frame_cached_sdf = cached_sdf;
                    bool requested = p->pending_ime_target.epoch && p->pending_anchor.identity;
                    if (requested != ((result.flags & GB_RENDER_CARET) != 0))
                        return -EPROTO;
                    if (requested &&
                        p->pending_ime_generation ==
                            gb_surface_preedit_generation(p->pending_view->surface) &&
                        gb_surface_preedit_verify(p->pending_view->surface, p->pending_ime_target,
                                                  result.positions))
                        return -EPROTO;
                }
                p->pending_measure = result.node;
                p->pending_missing = result.unresolved;
                p->pending_caret = result.cursor;
                p->pending_positions = result.positions;
                p->pending_animating =
                    !result.error && p->operation == SCENE_FRAME &&
                    (p->pending_animating || (result.flags & GB_RENDER_ANIMATING));
                if ((result.flags & GB_RENDER_DAMAGE) &&
                    (p->operation != SCENE_FRAME ||
                     !gb_damage_valid(&result.damage, p->pending_frame.pixel_width,
                                      p->pending_frame.pixel_height)))
                    return -EPROTO;
                p->pending_damage = result.damage;
                int reg_result = decode_pending_regions(p, &result);
                if (reg_result)
                    return reg_result;
                int input_result = receive_input(p, &notice, &result);
                if (input_result) {
                    fprintf(stderr,
                            "gaybar: renderer hit-image admission failed at sequence %llu (%d)\n",
                            (unsigned long long)notice.sequence, input_result);
                    return input_result;
                }
            } else {
                p->pending_missing = 0;
                p->pending_animating = false;
                p->pending_has_regions = false;
                p->pending_region_input_count = 0;
                p->pending_region_opaque_count = 0;
            }
            if (!p->render_status && frame_operation(p->operation) && !p->pending_gpu) {
                struct gb_pixel_layout layout;
                r = gb_pixel_layout(p->pending_buffer->slot, &layout);
                if (r < 0)
                    return r;
                if (gb_render_observe(layout.control) != notice.sequence) {
                    fprintf(stderr, "gaybar: renderer slot publication mismatched sequence %llu\n",
                            (unsigned long long)notice.sequence);
                    return -EPROTO;
                }
                p->pending_buffer->sequence = notice.sequence;
            }
            p->result_ready = true;
        }
    }
    if (r < 0)
        return r;
    if (p->result_ready) {
        struct view *v = p->pending_view;
        if (v && v->proposal && p->operation != SCENE_PATCH &&
            (p->render_status || p->input_status))
            output_error(v, p->render_status ? p->render_status : p->input_status, GB_WIN_VIEW,
                         GB_BYTES_LITERAL("view"));
        if (p->pending_resource) {
            r = gb_scene_resources_complete(p->resources, p->pending_resource, p->render_status);
            if (r && v && v->proposal)
                p->reload.error = r;
            else if (r && !p->closing && !p->retiring_renderer) {
                p->error = r;
                p->closing = true;
            }
            if (v) {
                if (p->render_status && !p->closing && v->image_revision == p->pending_revision) {
                    fprintf(stderr,
                            "gaybar: scene %llu pixel resource %llu admission failed (%d)\n",
                            (unsigned long long)v->identity,
                            (unsigned long long)p->pending_resource, p->render_status);
                    discard_encoded(v);
                }
                enqueue(v, READY_QUEUE);
            }
        } else if (p->operation == TEXT_DROP || p->operation == SCENE_DROP) {
            if (p->render_status && !p->closing && !p->retiring_renderer)
                return p->render_status;
            v->dropped = true;
            p->maintenance = true;
        } else if (p->operation == SCENE_LOAD) {
            if (!p->render_status) {
                v->admitted = v->staged = p->pending_revision;
                snapshot_set(&v->staged_snapshot, p->pending_snapshot);
                gb_scene_imports_release(&v->staged_imports);
                v->staged_imports = p->pending_imports;
                p->pending_imports = nullptr;
                v->abort_stage = false;
                r = invalidate_scene(v);
                if (r)
                    return r;
            } else if (!p->closing)
                fprintf(stderr,
                        "gaybar: scene %llu revision %llu admission failed (%d); retaining active "
                        "scene\n",
                        (unsigned long long)v->identity, (unsigned long long)p->pending_revision,
                        p->render_status);
            enqueue(v, READY_QUEUE);
        } else if (p->operation == SCENE_PATCH) {
            if (!p->render_status) {
                v->admitted = v->active = p->pending_revision;
                snapshot_set(&v->active_snapshot,
                             v->latest && gb_presentation_revision(v->latest) == v->active
                                 ? v->latest
                                 : p->pending_snapshot);
                v->failed_revision = 0;
                r = invalidate_scene(v);
                if (r)
                    return r;
                if (v->present && v->latest && gb_presentation_revision(v->latest) != v->active &&
                    !v->tasks[ENCODE_TASK].queued && p->encoding_view != v && v->image_fd < 0 &&
                    !v->staged) {
                    if (gb_presentation_patch_eligible(v->active_snapshot, v->latest))
                        v->patch_pending = true;
                    else
                        task_add(v, ENCODE_TASK);
                }
            } else if (!p->closing && v->present && v->latest &&
                       gb_presentation_revision(v->latest) != v->active &&
                       !(v->image_fd >= 0 &&
                         v->image_revision == gb_presentation_revision(v->latest)) &&
                       !v->tasks[ENCODE_TASK].queued && p->encoding_view != v) {
                v->force_full_encode = true;
                task_add(v, ENCODE_TASK);
            }
            enqueue(v, READY_QUEUE);
        } else if (p->operation == SCENE_MEASURE) {
            if (!p->render_status && v && v->present && v->popup) {
                uint32_t mw = 0, mh = 0;
                gb_render_measure_unpack(p->pending_measure, &mw, &mh);
                uint32_t rules = v->popup->launch.policy.rules;
                uint32_t next_w = (rules & GB_POPUP_AUTO_WIDTH) ? mw : v->popup->max_width;
                uint32_t next_h = (rules & GB_POPUP_AUTO_HEIGHT) ? mh : v->popup->max_height;
                if (!next_w)
                    next_w = 1;
                else if (v->popup->max_width && next_w > v->popup->max_width)
                    next_w = v->popup->max_width;
                if (!next_h)
                    next_h = 1;
                else if (v->popup->max_height && next_h > v->popup->max_height)
                    next_h = v->popup->max_height;
                v->popup->measured_revision = p->pending_revision;
                v->popup->launch.policy.width = next_w;
                v->popup->launch.policy.height = next_h;
                if (v->effective.width != next_w || v->effective.height != next_h) {
                    v->effective.width = next_w;
                    v->effective.height = next_h;
                    int cr = gb_output_surface_config(&v->effective, &v->config);
                    if (cr)
                        popup_error(v, cr);
                }
                if (v->present) {
                    if (!v->surface) {
                        v->ready = true;
                        p->maintenance = true;
                    } else {
                        int rr =
                            gb_surface_popup_resize(v->surface, next_w, next_h, v->popup->anchor);
                        if (rr)
                            popup_error(v, rr);
                        else
                            enqueue(v, READY_QUEUE);
                    }
                }
            } else if (p->render_status && v && v->present && v->popup) {
                popup_error(v, p->render_status);
            }
        } else if (p->operation == SCENE_BACKDROP) {
            if (v) {
                v->backdrop.last = p->pending_backdrop;
                v->backdrop.rejected = p->render_status != 0;
                if (!v->backdrop.rejected)
                    v->failed_revision = 0;
                else if (!p->closing) {
                    if (v->proposal)
                        p->reload.error = p->render_status;
                    fprintf(stderr,
                            "gaybar: scene %llu backdrop %llu rejected (%d), retaining "
                            "displayed pixels\n",
                            (unsigned long long)v->identity,
                            (unsigned long long)p->pending_revision, p->render_status);
                }
                enqueue(v, READY_QUEUE);
            }
        } else if (p->operation == SCENE_ABORT) {
            if (p->render_status && !p->closing && !p->retiring_renderer)
                return p->render_status;
            v->staged = 0;
            snapshot_set(&v->staged_snapshot, nullptr);
            gb_scene_imports_release(&v->staged_imports);
            v->abort_stage = false;
            if (v->active && (r = invalidate_scene(v)))
                return r;
            enqueue(v, READY_QUEUE);
        } else {
            if (p->operation == SCENE_FRAME && !p->render_status) {
                /* A different crop can recover this very same scene and
                 * geometry. Further input must be able to reuse it. */
                if (v->failed_revision == p->pending_revision)
                    v->failed_revision = v->failed_geometry = 0;
                v->active = p->pending_revision;
                snapshot_set(&v->active_snapshot, p->pending_snapshot);
                if (v->staged == p->pending_revision) {
                    v->staged = 0;
                    snapshot_set(&v->staged_snapshot, nullptr);
                    gb_scene_imports_release(&v->active_imports);
                    v->active_imports = v->staged_imports;
                    v->staged_imports = nullptr;
                }
            }
            bool invalid = gb_graphics_slot_failed(p->pending_gpu);
            int outcome = p->closing || !v->present ? -ECANCELED
                          : invalid                 ? -ESTALE
                          : p->render_status        ? p->render_status
                                                    : p->input_status;
            if (!outcome && v->config.text_input && p->operation == SCENE_FRAME) {
                bool available = gb_surface_text_available(v->surface);
                struct gb_text_anchor now = available ? gb_presentation_anchor(p->pending_snapshot)
                                                      : (struct gb_text_anchor){};
                struct gb_text_target current =
                    available ? gb_presentation_text_target(p->pending_snapshot, nullptr)
                              : (struct gb_text_target){};
                if (p->pending_ime_generation != gb_surface_preedit_generation(v->surface) ||
                    memcmp(&now, &p->pending_anchor, sizeof(now)) ||
                    !gb_text_target_equal(p->pending_ime_target, current))
                    outcome = -ESTALE;
            }
            /* This turn queues the two matching surfaces before flushing
             * Wayland. A rejected wallpaper commit cannot publish its bar. */
            if (!outcome && p->wallpaper.reading_frame && !gb_wall_finish_frame(&p->wallpaper))
                outcome = -ESTALE;
            bool held = false;
            if (!outcome && p->operation == SCENE_FRAME &&
                (view_material_layout(v) || v->config.native_face)) {
                int stage = stage_view_material(v, &p->pending_frame);
                if (stage < 0)
                    outcome = stage;
                else
                    v->material_wait = !stage;
            }
            if (!outcome && (v->proposal || v->material_wait)) {
                outcome = hold_frame(p, v);
                held = !outcome;
            }
            if (!outcome && !held) {
                int sr = stage_frame_regions(v, p->pending_has_regions, p->region_input_buf,
                                             p->pending_region_input_count, p->region_opaque_buf,
                                             p->pending_region_opaque_count, p->pending_input);
                if (sr)
                    outcome = sr;
            }
            r = held ? 0
                : p->pending_gpu
                    ? gb_graphics_finish(p->pending_gpu, &p->pending_frame, p->pending_sequence,
                                         outcome, p->pending_ime_target, p->pending_caret,
                                         p->pending_positions, &p->pending_damage)
                    : gb_surface_finish_text_frame(v->surface, &p->pending_frame,
                                                   p->pending_buffer->buffer, outcome,
                                                   p->pending_ime_target, p->pending_caret,
                                                   p->pending_positions, &p->pending_damage);
            if (r == -EAGAIN)
                return 0;
            if (v->proposal && outcome && outcome != -ESTALE && outcome != -ECANCELED)
                p->reload.error = outcome;
            if (!r) {
                v->crop_missed = false;
                if (!held)
                    committed(v, p->pending_sequence, &p->pending_input, p->pending_missing,
                              p->pending_animating, &p->pending_damage, p->pending_has_regions);
            } else if (invalid) {
                gb_inspect_frame_discard(&v->frame_window, true);
                enqueue(v, READY_QUEUE);
            } else if (v->frame_crop && p->render_status == -ESTALE && !p->closing) {
                /* A layout change can move a lens past its previous bounds.
                 * Retry against a complete source, without rejecting the scene. */
                v->crop_missed = true;
                v->failed_revision = p->pending_revision;
                v->failed_geometry = p->pending_frame.geometry;
                enqueue(v, READY_QUEUE);
            } else if (p->operation == SCENE_FRAME && (p->render_status || p->input_status) &&
                       !p->closing) {
                v->failed_revision = p->pending_revision;
                v->failed_geometry = p->pending_frame.geometry;
                /* The first scene may lack a drawable predecessor. Keep
                 * its image for a subsequent wallpaper or geometry. */
                v->abort_stage = v->staged == p->pending_revision &&
                                 (v->active || !v->frame_used_wallpaper || v->proposal);
                fprintf(stderr,
                        "gaybar: scene %llu revision %llu frame failed (%d); retaining displayed "
                        "pixels\n",
                        (unsigned long long)v->identity, (unsigned long long)p->pending_revision,
                        outcome);
                enqueue(v, READY_QUEUE);
            } else if (live_popup_rejected(v, r)) {
                popup_error(v, r);
            } else if (v->proposal && r != -ESTALE && r != -ECANCELED)
                p->reload.error = r;
            else if (r != -ESTALE && r != -ECANCELED) {
                if (!p->error)
                    p->error = r;
                p->closing = true;
            }
            if (v->patch_pending && v->present && !p->closing)
                enqueue(v, READY_QUEUE);
        }
        p->wallpaper.reading_frame = 0;
        p->pending_view = nullptr;
        p->pending_resource = 0;
        gb_scene_imports_release(&p->pending_imports);
        p->pending_buffer = nullptr;
        p->pending_gpu = nullptr;
        if (gb_graphics_retry_idle(p->graphics))
            p->maintenance = true;
        if (p->pending_fd >= 0) {
            (void)close(p->pending_fd);
            p->pending_fd = -1;
        }
        gb_text_snapshot_release(p->pending_text);
        p->pending_text = nullptr;
        snapshot_set(&p->pending_snapshot, nullptr);
        gb_input_snapshot_release(p->pending_input);
        p->pending_input = nullptr;
        p->input_status = 0;
        p->pending_has_regions = false;
        p->pending_region_input_count = 0;
        p->pending_region_opaque_count = 0;
        p->result_ready = false;
        if (v && v->dashboard) {
            task_add(v, PACE_TASK);
            r = gb_dashboard_view_retry(v->dashboard);
            if (r)
                return r;
        }
        return 1;
    }
    return 0;
}
static int prepare_bars(struct preview *p)
{
    if (!p->configuration) {
        p->bar_count = 1;
        return 0;
    }
    return gb_output_bars(p->configuration, p->options->bar, &p->bars, &p->bar_count);
}
static void retire_single_view(struct view *v)
{
    if (v->popup && v->popup->waiting) {
        configure_remove(&v->app->popup_waits, v);
        v->popup->waiting = false;
    }
    if (v->popup && v->popup->on_close_image) {
        if (!v->app->closing && v->app->input && v->popup->launch_snapshot)
            gb_input_submit_prepared(v->app->input, v->popup->launch_snapshot,
                                     v->popup->launch.ordinal, v->popup->on_close_action,
                                     &v->popup->on_close_image);
        else
            gb_input_discard_prepared(&v->popup->on_close_image);
    }
    if (v->popup && v->popup->launch_snapshot) {
        gb_input_snapshot_release(v->popup->launch_snapshot);
        v->popup->launch_snapshot = nullptr;
    }
    if (v->proposal && v->configure_position)
        configure_remove(&v->app->reload.configures, v);
    if (v->successor)
        v->successor->previous = nullptr;
    if (v->previous)
        v->previous->successor = nullptr;
    v->previous = v->successor = nullptr;
    if (v->proposal) {
        if (!v->app->reload.error)
            v->app->reload.error = -ESTALE;
        *v->proposal = nullptr;
        v->proposal = nullptr;
    }
    int r = finish_held(v, -ECANCELED);
    if (r && r != -ECANCELED && r != -ESTALE) {
        v->app->error = r;
        v->app->closing = true;
    }
    v->present = false;
    v->patch_pending = false;
    v->force_full_encode = false;
    v->app->maintenance = true;
    task_remove(v, BUILD_TASK);
    task_remove(v, ENCODE_TASK);
}
static void retire_view(struct view *root)
{
    for (struct view *chain = root; chain;) {
        struct view *previous = chain->previous;
        struct view *v = chain;
        bool descend = true;
        for (;;) {
            if (descend)
                while (v->popup_children)
                    v = v->popup_children;
            retire_single_view(v);
            if (v == chain)
                break;
            struct view *sibling = v->popup->sibling;
            descend = sibling != nullptr;
            v = descend ? sibling : v->popup->parent;
        }
        chain = previous;
    }
}
static uint64_t find_seat_context(const struct preview *p, uint64_t seat_id)
{
    for (const struct seat_record *sr = p->seats; sr; sr = sr->next)
        if (sr->seat_id == seat_id)
            return sr->context;
    return p->seats ? p->seats->context : 0;
}
#include "popup_view.h"
/* Deliberate withdrawal during reconciliation does not fail the proposal. */
static void replace_slot(struct view *v, bool staged)
{
    if (v && staged && v->proposal) {
        if (v->configure_position)
            configure_remove(&v->app->reload.configures, v);
        *v->proposal = nullptr;
        v->proposal = nullptr;
    }
    retire_view(v);
}
static int retime_configure(struct view *v, uint64_t timeout)
{
    if (!v->proposal || !v->created || v->effective.configure_timeout_ns == timeout)
        return 0;
    struct gb_surface_status status;
    int r = gb_surface_get_status(v->surface, &status);
    if (r || status.configured || status.closed)
        return r;
    struct configure_queue *q = &v->app->reload.configures;
    if (v->configure_position)
        configure_remove(q, v);
    if (!timeout)
        return 0;
    if (q->count == q->planned && (r = configure_reserve(q, q->count + 1)))
        return r;
    return configure_insert(q, v, v->configure_started, timeout);
}
static void monitor_save_strings(struct monitor *m, const struct gb_output_info *o)
{
    const char *src[4] = {o->name, o->description, o->make, o->model};
    char **dst[4] = {&m->saved_name, &m->saved_desc, &m->saved_make, &m->saved_model};
    for (unsigned i = 0; i < 4; ++i) {
        if (!src[i])
            continue;
        if (*dst[i] && !strcmp(*dst[i], src[i]))
            continue;
        char *dup = strdup(src[i]);
        if (dup) {
            free(*dst[i]);
            *dst[i] = dup;
        }
    }
}
static void monitor_free_strings(struct monitor *m)
{
    free(m->saved_name);
    free(m->saved_desc);
    free(m->saved_make);
    free(m->saved_model);
    m->saved_name = m->saved_desc = m->saved_make = m->saved_model = nullptr;
}
static int fill_output_identity(struct preview *p, const struct gb_declarations *decl,
                                const struct gb_output_info *output,
                                struct gb_output_identity *identity)
{
    *identity = (struct gb_output_identity){};
    struct gb_bytes *fields[] = {&identity->name,        &identity->description,
                                 &identity->make,        &identity->model,
                                 &identity->layout_name, &identity->layout_description};
    const char *strings[] = {output->name,  output->description, output->make,
                             output->model, output->layout_name, output->layout_description};
    for (unsigned i = 0; i < 6; ++i) {
        size_t n = strings[i] ? strlen(strings[i]) : 0;
        if (n > UINT32_MAX)
            return -EOVERFLOW;
        *fields[i] = (struct gb_bytes){(const uint8_t *)strings[i], (uint32_t)n};
    }
    if (decl) {
        size_t wbudget = p->options->dashboard ? p->options->dashboard->view_bytes : (1u << 20);
        (void)gb_declarations_output_alias(decl, identity, &p->selectors, wbudget,
                                           &identity->alias);
    }
    return 0;
}
static const struct gb_output_info *find_output_info(const struct preview *p, uint64_t identity);
static int close_monitor(struct preview *p, struct monitor *m)
{
    if (m->closed)
        return 0;
    m->dormant = false;
    for (uint32_t i = 0; i < m->count; ++i) {
        retire_view(m->current[i]);
        m->current[i] = nullptr;
    }
    for (struct monitor *om = p->monitors; om; om = om->next) {
        if (om == m)
            continue;
        for (uint32_t i = 0; i < om->count; ++i)
            if (om->current[i] && om->current[i]->migrated_from == m) {
                retire_view(om->current[i]);
                om->current[i] = nullptr;
                om->recover = p->recover_outputs = true;
            }
    }
    int r = p->dashboard ? gb_dashboard_output_close(p->dashboard, m->context) : 0;
    if (!r)
        m->closed = true;
    return r;
}
static int migrate_or_close_monitor(struct preview *p, struct monitor *m)
{
    if (m->closed)
        return 0;
    if (p->closing || !p->dashboard || !p->configuration)
        return close_monitor(p, m);
    if (m->dormant) {
        bool any_hosted = false;
        for (struct monitor *om = p->monitors; om && !any_hosted; om = om->next)
            if (om != m && om->present && !om->closed)
                for (uint32_t i = 0; i < om->count; ++i)
                    if (om->current[i] && om->current[i]->present &&
                        om->current[i]->migrated_from == m) {
                        any_hosted = true;
                        break;
                    }
        return any_hosted ? 0 : close_monitor(p, m);
    }
    bool migrated_any = false;
    for (uint32_t bar = 0; bar < m->count; ++bar) {
        struct view *v = m->current[bar];
        if (!v || !v->present || v->migrated_from || v->effective.migration_mode == GB_MIGRATE_NONE)
            continue;
        struct monitor *dst = nullptr;
        for (struct monitor *cand = p->monitors; cand; cand = cand->next) {
            if (cand == m || !cand->present || cand->closed || cand->dormant ||
                bar >= cand->count || cand->current[bar])
                continue;
            const struct gb_output_info *co = find_output_info(p, cand->identity);
            if (!co || !co->ready || co->error)
                continue;
            if (v->effective.migration_mode == GB_MIGRATE_FALLBACK) {
                dst = cand;
                break;
            }
            struct gb_output_identity cid = {};
            if (fill_output_identity(p, p->configuration, co, &cid))
                continue;
            struct gb_bytes tgt = v->effective.migration_target;
            bool match_name = cid.name.length == tgt.length &&
                              (!tgt.length || !memcmp(cid.name.data, tgt.data, tgt.length));
            bool match_lname = cid.layout_name.length == tgt.length &&
                               (!tgt.length || !memcmp(cid.layout_name.data, tgt.data, tgt.length));
            bool match_alias = cid.alias.length == tgt.length &&
                               (!tgt.length || !memcmp(cid.alias.data, tgt.data, tgt.length));
            if (match_name || match_lname || match_alias) {
                dst = cand;
                break;
            }
        }
        if (!dst)
            continue;
        if (p->next_view == UINT64_MAX || dst->references == UINT64_MAX ||
            m->references == UINT64_MAX)
            return -EOVERFLOW;
        struct view *mv = calloc(1, sizeof(*mv));
        if (!mv)
            return -ENOMEM;
        struct gb_output_effective eff_copy = v->effective;
        eff_copy.styles = nullptr;
        eff_copy.style_count = eff_copy.style_capacity = 0;
        if (v->effective.style_count) {
            eff_copy.styles = calloc(v->effective.style_count, sizeof(*eff_copy.styles));
            if (!eff_copy.styles) {
                free(mv);
                return -ENOMEM;
            }
            memcpy(eff_copy.styles, v->effective.styles,
                   (size_t)v->effective.style_count * sizeof(*eff_copy.styles));
            eff_copy.style_count = eff_copy.style_capacity = v->effective.style_count;
        }
        const struct gb_decl_runtime *rt = gb_declarations_runtime(p->configuration);
        *mv = (struct view){.app = p,
                            .monitor = dst,
                            .migrated_from = m,
                            .output = dst->identity,
                            .identity = ++p->next_view,
                            .present = true,
                            .graphite = rt->renderer == GB_RENDERER_GRAPHITE_VULKAN ||
                                        (rt->renderer == GB_RENDERER_AUTO && p->using_graphite),
                            .ready = true,
                            .effective = eff_copy,
                            .config = v->config,
                            .image_fd = -1,
                            .content = 1};
        int cr = gb_dashboard_view_create(&mv->dashboard, p->dashboard, m->context, &mv->effective,
                                          model_changed, mv);
        if (!cr && p->seats)
            cr = gb_dashboard_view_set_seat(mv->dashboard, p->seats->context);
        if (cr) {
            (void)gb_dashboard_view_destroy(&mv->dashboard);
            gb_output_effective_destroy(&mv->effective);
            free(mv);
            continue;
        }
        retire_view(v);
        m->current[bar] = nullptr;
        dst->current[bar] = mv;
        ++dst->references;
        ++m->references;
        mv->next = p->views;
        p->views = mv;
        task_add(mv, BUILD_TASK);
        migrated_any = true;
    }
    for (uint32_t i = 0; i < m->count; ++i) {
        if (m->current[i]) {
            retire_view(m->current[i]);
            m->current[i] = nullptr;
        }
    }
    if (migrated_any) {
        m->dormant = true;
        return 0;
    }
    return close_monitor(p, m);
}
static int configure_slot(struct preview *p, struct monitor *m, const struct gb_output_info *output,
                          struct gb_declarations *declarations, struct gb_bytes name,
                          struct view **slot, bool staged)
{
    struct gb_output_effective effective = {0};
    struct gb_surface_config config = {.height = p->options->height,
                                       .preferred_width = 800,
                                       .preferred_height = p->options->height,
                                       .anchors = 13,
                                       .layer = 2,
                                       .namespace = "gaybar-preview"};
    struct view *old = *slot;
    int r = 0;
    if (p->dashboard) {
        struct gb_output_identity identity = {0};
        if ((r = fill_output_identity(p, declarations, output, &identity)) < 0)
            return r;
        /* A metadata change can arrive after a source-only publication. Keep
         * a continuing view's styles and borrowed strings in its own program.
         * A genuinely new view must be admitted from the current program. */
        const struct gb_declarations *comparison = declarations;
        if (!staged && old && !old->migrated_from && old->effective.owner != declarations &&
            gb_dashboard_view_continues(old->dashboard, declarations))
            comparison = old->effective.owner;
        r = gb_declarations_resolve(comparison, name, &identity, &p->selectors,
                                    p->options->dashboard->view_bytes, &effective);
        if (r == -ENOENT || (!r && !effective.visible)) {
            if (!staged && old && old->migrated_from) {
                gb_output_effective_destroy(&effective);
                return 0;
            }
            replace_slot(old, staged);
            *slot = nullptr;
            gb_output_effective_destroy(&effective);
            return 0;
        }
        if (r)
            return r;
        if (old && !old->replace_gpu && !old->migrated_from) {
            enum gb_output_change change = gb_output_compare(&old->effective, &effective);
            if (change != GB_OUTPUT_RECREATE && old->surface &&
                gb_surface_ui_scale(old->surface) !=
                    gb_output_resolve_ui_scale(output, effective.ui_scale, effective.ui_scale == 0))
                change = GB_OUTPUT_RECREATE;
            if (change != GB_OUTPUT_RECREATE) {
                if (change == GB_OUTPUT_UPDATE && old->surface &&
                    old->effective.scale != effective.scale)
                    r = gb_surface_set_raster_scale(old->surface, effective.scale);
                if (!r && change == GB_OUTPUT_UPDATE && old->graphic) {
                    r = gb_graphics_set_nodes(old->graphic, effective.node_paths);
                    if (r > 0) {
                        old->blocked_geometry = 0;
                        task_remove(old, STORAGE_WAIT);
                        r = (old->staged || old->active) ? invalidate_scene(old) : 0;
                    }
                }
                if (!r)
                    r = retime_configure(old, effective.configure_timeout_ns);
                if (r == -ESHUTDOWN) {
                    replace_slot(old, staged);
                    *slot = nullptr;
                    r = 0;
                } else if (!r) {
                    old->config.raster_scale = old->effective.scale = effective.scale;
                    old->effective.configure_timeout_ns = effective.configure_timeout_ns;
                    memcpy(old->effective.node_paths, effective.node_paths,
                           sizeof(effective.node_paths));
                    old->effective.present = effective.present;
                    memcpy(old->effective.winners, effective.winners, sizeof(effective.winners));
                    popup_anchors_changed(old);
                }
                gb_output_effective_destroy(&effective);
                return r;
            }
        }
        if (comparison != declarations) {
            gb_output_effective_destroy(&effective);
            r = gb_declarations_resolve(declarations, name, &identity, &p->selectors,
                                        p->options->dashboard->view_bytes, &effective);
            if (r)
                return r;
        }
        r = gb_output_surface_config(&effective, &config);
        if (r) {
            fprintf(
                stderr,
                "gaybar: output %s bar %.*s: unsupported or invalid surface configuration (%d)\n",
                output->name ? output->name : "(unnamed)", (int)name.length, name.data, r);
            gb_output_effective_destroy(&effective);
            return r;
        }
    } else if (old)
        return 0;
    if (p->next_view == UINT64_MAX || m->references == UINT64_MAX) {
        gb_output_effective_destroy(&effective);
        return -EOVERFLOW;
    }
    struct view *v = calloc(1, sizeof(*v));
    if (!v) {
        gb_output_effective_destroy(&effective);
        return -ENOMEM;
    }
    *v = (struct view){
        .app = p,
        .monitor = m,
        .output = m->identity,
        .identity = ++p->next_view,
        .present = true,
        .graphite =
            declarations &&
            (gb_declarations_runtime(declarations)->renderer == GB_RENDERER_GRAPHITE_VULKAN ||
             (gb_declarations_runtime(declarations)->renderer == GB_RENDERER_AUTO &&
              p->using_graphite)),
        .ready = true,
        .effective = effective,
        .config = config,
        .image_fd = -1,
        .proposal = staged ? slot : nullptr,
        .content = 1};
    if (p->dashboard) {
        r = gb_dashboard_view_create(&v->dashboard, p->dashboard, m->context, &v->effective,
                                     model_changed, v);
        if (!r && p->seats)
            r = gb_dashboard_view_set_seat(v->dashboard, p->seats->context);
    }
    if (r) {
        gb_output_effective_destroy(&v->effective);
        free(v);
        return r;
    }
    replace_slot(old, staged);
    *slot = v;
    ++m->references;
    v->next = p->views;
    p->views = v;
    if (v->dashboard)
        task_add(v, BUILD_TASK);
    return 0;
}
static struct monitor **monitor_position(struct monitor **at, uint64_t identity)
{
    while (*at && (*at)->identity > identity)
        at = &(*at)->next;
    return at;
}
static int catalog_progress(struct preview *p)
{
    uint64_t revision = gb_shell_catalog_revision(p->shell);
    if ((revision == p->catalog && !p->recover_outputs) || p->closing)
        return 0;
    uint32_t count = gb_shell_output_count(p->shell);
    if (count > p->output_capacity) {
        size_t bytes;
        if (ckd_mul(&bytes, count, sizeof(*p->outputs)))
            return -EOVERFLOW;
        void *grown = realloc(p->outputs, bytes);
        if (!grown)
            return -ENOMEM;
        p->outputs = grown;
        p->output_capacity = count;
    }
    int r = gb_shell_outputs(p->shell, p->outputs, p->output_capacity, &count, &revision);
    if (r < 0)
        return r;
    for (struct monitor *m = p->monitors; m; m = m->next)
        m->present = false;
    for (uint32_t i = 0; i < count; ++i) {
        const struct gb_output_info *o = &p->outputs[i];
        if (!o->ready || !o->name)
            continue;
        struct monitor **dm_link = &p->monitors;
        while (*dm_link) {
            struct monitor *dm = *dm_link;
            if (dm->dormant && !dm->closed && dm->saved_name && !strcmp(dm->saved_name, o->name)) {
                *dm_link = dm->next;
                for (struct monitor *om = p->monitors; om; om = om->next) {
                    for (uint32_t b = 0; b < om->count; ++b)
                        if (om->current[b] && om->current[b]->migrated_from == dm) {
                            retire_view(om->current[b]);
                            om->current[b] = nullptr;
                            om->recover = true;
                        }
                }
                dm->identity = o->identity;
                dm->dormant = false;
                dm->revision = 0;
                dm->recover = true;
                struct monitor **ins = monitor_position(&p->monitors, dm->identity);
                dm->next = *ins;
                *ins = dm;
                break;
            }
            dm_link = &dm->next;
        }
    }
    struct monitor **position = &p->monitors;
    for (uint32_t i = 0; i < count; ++i) {
        const struct gb_output_info *o = &p->outputs[i];
        if (p->options->output) {
            bool matched_filter = (o->name && !strcmp(p->options->output, o->name)) ||
                                  (o->layout_name && !strcmp(p->options->output, o->layout_name));
            if (!matched_filter && p->configuration && o->ready) {
                struct gb_output_identity oid = {};
                if (!fill_output_identity(p, p->configuration, o, &oid) &&
                    oid.alias.length == strlen(p->options->output) &&
                    !memcmp(oid.alias.data, p->options->output, oid.alias.length))
                    matched_filter = true;
            }
            if (!matched_filter)
                continue;
        }
        position = monitor_position(position, o->identity);
        struct monitor *m = *position;
        if (m && m->identity != o->identity)
            m = nullptr;
        if (!m) {
            size_t bytes;
            if (ckd_mul(&bytes, p->bar_count, sizeof(*m->current)))
                return -EOVERFLOW;
            m = calloc(1, sizeof(*m));
            if (!m)
                return -ENOMEM;
            m->current = bytes ? calloc(1, bytes) : nullptr;
            if (bytes && !m->current) {
                free(m);
                return -ENOMEM;
            }
            m->count = p->bar_count;
            m->identity = o->identity;
            if (p->dashboard) {
                r = gb_dashboard_output_open(p->dashboard, &m->context);
                if (r) {
                    free(m->current);
                    free(m);
                    return r;
                }
            }
            m->next = *position;
            *position = m;
        }
        m->present = true;
        if (o->ready && !o->error)
            monitor_save_strings(m, o);
        if (o->ready && !o->error && (m->revision != o->revision || m->recover)) {
            for (uint32_t bar = 0; bar < p->bar_count; ++bar) {
                r = configure_slot(p, m, o, p->configuration,
                                   p->bars ? p->bars[bar] : (struct gb_bytes){}, &m->current[bar],
                                   false);
                if (r)
                    return r;
            }
            m->revision = o->revision;
            m->recover = false;
        }
        position = &m->next;
    }
    for (struct monitor *m = p->monitors; m; m = m->next)
        if (!m->present && (r = migrate_or_close_monitor(p, m)))
            return r;
    p->catalog = revision;
    p->recover_outputs = false;
    p->maintenance = true;
    return 1;
}
static void unlink_buffer(struct preview_buffer *b)
{
    *b->back = b->next;
    if (b->next)
        b->next->back = b->back;
}
static void link_buffer(struct preview_buffer **head, struct preview_buffer *b)
{
    b->next = *head;
    b->back = head;
    if (b->next)
        b->next->back = &b->next;
    *head = b;
}
static int free_buffer(struct preview *p, struct preview_buffer *b)
{
    int r = gb_surface_buffer_destroy(&b->buffer);
    if (r < 0)
        return r;
    r = gb_pixel_free(&b->slot);
    if (r < 0 && b->slot)
        return r;
    unlink_buffer(b);
    free(b);
    arena_available(p);
    return r;
}
static int reap_buffers(struct preview *p)
{
    int work = 0;
    while (p->reaping && work < 4) {
        int r = free_buffer(p, p->reaping);
        if (r == -EAGAIN)
            break;
        if (r)
            return r;
        ++work;
        p->maintenance = true;
    }
    if (work && (ckd_add(&p->evictions, p->evictions, (unsigned)work) ||
                 ckd_add(&p->reap_turns, p->reap_turns, 1)))
        return -EOVERFLOW;
    return work;
}
static uint32_t setting_source(const struct gb_declarations *d, uint32_t parent,
                               struct gb_bytes key)
{
    uint32_t child;
    return parent != GB_SCHEMA_NONE &&
                   !gb_config_find(gb_declarations_input(d), parent, key, &child)
               ? child
               : parent;
}
static void output_error(struct view *v, int error, uint32_t field, struct gb_bytes key)
{
    struct reload *q = &v->app->reload;
    if (q->error)
        return;
    q->error = error;
    const struct gb_decl_output *rule =
        gb_declarations_output(q->declarations, v->effective.winners[field]);
    q->source = rule ? setting_source(q->declarations, rule->source, key) : GB_SCHEMA_NONE;
}
static void raster_error(struct view *v, const struct gb_frame *g, int error)
{
    if (v->proposal)
        output_error(v, error, GB_WIN_SCALE, GB_BYTES_LITERAL("scale"));
    else if (v->graphite && !v->app->output_failure)
        v->app->output_failure = error;
    if (v->blocked_geometry != g->geometry ||
        v->blocked_feedback != gb_graphics_generation(v->graphic)) {
        v->blocked_feedback = gb_graphics_generation(v->graphic);
        v->blocked_geometry = g->geometry;
        fprintf(stderr, "gaybar output %llu view %llu cannot rasterize %ux%u at scale %.17g (%d)\n",
                (unsigned long long)v->output, (unsigned long long)v->identity, g->width, g->height,
                gb_scale_factor(g->scale), error);
    }
}
#include "renderer_lifetime_private.h"

static int view_progress(struct preview *p)
{
    int expired = expire_popups(p);
    if (expired < 0)
        return expired;
    if (!p->maintenance && !p->closing)
        return 0;
    p->maintenance = false;
    int work = expired;
    if (p->closing)
        for (struct monitor *m = p->monitors; m; m = m->next) {
            int r = close_monitor(p, m);
            if (r)
                return r;
        }
    for (struct view **link = &p->views; *link;) {
        struct view *v = *link;
        if (v->popup && v->present && !p->closing) {
            int r = popup_refresh(v);
            if (r)
                popup_error(v, r);
        }
        if (v->ime_dirty && v->present && !p->closing) {
            v->ime_dirty = false;
            v->failed_revision = 0;
            int r = invalidate_scene(v);
            if (r)
                return r;
            ++work;
        }
        if (p->closing || !v->present) {
            v->patch_pending = false;
            v->force_full_encode = false;
            task_remove(v, STORAGE_WAIT);
            task_remove(v, BUILD_TASK);
            task_remove(v, ENCODE_TASK);
            task_remove(v, PACE_TASK);
            int r = gb_dashboard_view_destroy(&v->dashboard);
            if (r)
                return r;
            gb_presentation_snapshot_release(v->latest);
            v->latest = nullptr;
            discard_encoded(v);
            snapshot_set(&v->staged_snapshot, nullptr);
            snapshot_set(&v->active_snapshot, nullptr);
            gb_scene_imports_release(&v->staged_imports);
            gb_scene_imports_release(&v->active_imports);
            if (v->surface) {
                if (p->input)
                    gb_input_surface_refreshed(p->input, gb_surface_identity(v->surface), nullptr);
                r = gb_surface_close(v->surface);
                if (r < 0)
                    return r;
            }
            gb_input_snapshot_release(v->committed_input);
            v->committed_input = nullptr;
        } else if (!v->created && v->ready) {
            uint64_t catalog = gb_shell_catalog_revision(p->shell);
            if (v->blocked_color_catalog && v->blocked_color_catalog == catalog) {
                link = &v->next;
                continue;
            }
            if (p->retiring_renderer || (v->proposal && p->reload.error)) {
                link = &v->next;
                continue;
            }
            bool starting = !p->renderer;
            int r = prepare_view_renderer(p, v);
            if (r < 0 && r != -EAGAIN && starting) {
                renderer_failed(p, r);
                link = &v->next;
                continue;
            }
            if (!r && v->effective.popup_backdrop == GB_POPUP_BACKDROP_LIVE) {
                r = gb_shell_require(p->shell, GB_SHELL_LIVE_GLASS);
                if (r == -ENOTSUP) {
                    gb_diag_error("popup_backdrop=live requires gaybar_live_glass_manager_v2");
                    gb_diag_tip("run the niri-glass build or use popup_backdrop=compositor for "
                                "ordinary blur");
                    if (v->proposal)
                        output_error(v, r, GB_WIN_GLASS, GB_BYTES_LITERAL("glass"));
                }
            }
            if (!r && v->config.accepts_input)
                r = input_start(p, v->config.keyboard_mode != 0 && !v->proposal);
            if (!r && v->config.accepts_input && v->effective.glass_interactive)
                gb_input_pointer_positions(p->input, on_glass_pointer, p);
            if (r && v->proposal && r != -EAGAIN) {
                p->reload.error = r;
                link = &v->next;
                continue;
            }
            if (!r) {
                if (v->popup) {
                    struct popup_view *q = v->popup;
                    r = gb_surface_popup_create(&v->surface, p->shell, q->parent->surface,
                                                q->ticket, &v->config, q->launch.policy, q->anchor);
                    if (!r)
                        gb_popup_ticket_release(&q->ticket);
                } else
                    r = gb_surface_create(&v->surface, p->shell, v->output, &v->config);
            }
            if (r && r != -EAGAIN && v->popup) {
                popup_error(v, r);
                link = &v->next;
                continue;
            }
            if (r == -ENOPROTOOPT) {
                v->blocked_color_catalog = catalog;
                if (v->proposal)
                    output_error(v, r, GB_WIN_COLOR, GB_BYTES_LITERAL("color_policy"));
                else if (!p->output_failure)
                    p->output_failure = r;
                fprintf(stderr,
                        "gaybar: output %llu view %llu requires a ready %s image description from "
                        "wp_color_manager_v1 version 3\n",
                        (unsigned long long)v->output, (unsigned long long)v->identity,
                        v->config.color_policy == GB_COLOR_HDR_MANAGED ? "HDR" : "sRGB");
                link = &v->next;
                continue;
            }
            if (r == -EAGAIN) {
                p->maintenance = true;
                link = &v->next;
                continue;
            }
            if (r < 0) {
                if (!v->proposal)
                    return r;
                p->reload.error = r;
                link = &v->next;
                continue;
            }
            if (v->config.accepts_input) {
                struct gb_pointer_source source = {&v->committed_input, gb_input_capture,
                                                   gb_input_same_key_target, gb_input_text_target};
                r = gb_surface_pointer_source(v->surface, &source);
                if (r)
                    return r;
            }
            v->created = true;
            if (v->proposal) {
                r = gb_sys_monotonic(&v->configure_started);
                if (!r && v->effective.configure_timeout_ns)
                    r = configure_insert(&p->reload.configures, v, v->configure_started,
                                         v->effective.configure_timeout_ns);
                if (r)
                    p->reload.error = r;
            }
            ++p->created;
            ++work;
            r = gb_surface_observe(v->surface, surface_changed, v);
            if (r < 0)
                return r;
            if (p->text) {
                r = gb_surface_invalidate(v->surface, gb_text_snapshot_revision(p->text));
                if (r < 0)
                    return r;
            } else if (p->dashboard && v->content > 1) {
                r = gb_surface_invalidate(v->surface, v->content);
                if (r)
                    return r;
            }
        }
        struct gb_surface_status status = {.closed = p->closing || !v->present};
        if (v->surface) {
            int r = gb_surface_get_status(v->surface, &status);
            if (r < 0)
                return r;
        }
        if (status.error && !status.closed) {
            if (status.error == -ERANGE && status.configured)
                raster_error(v, &status.geometry, status.error);
            else if (v->popup)
                popup_error(v, status.error);
            else if (v->proposal)
                output_error(v, status.error, GB_WIN_VIEW, GB_BYTES_LITERAL("view"));
            else if (status.error != -ERANGE)
                return status.error;
        }
        if (status.closed && v->present) {
            retire_view(v);
            for (uint32_t i = 0; i < v->monitor->count; ++i)
                if (v->monitor->current[i] == v)
                    v->monitor->current[i] = nullptr;
        }
        if (v->graphite && v->surface && !status.closed && !v->graphic) {
            int r = gb_graphics_view_open(&v->graphic, p->graphics, v->surface, v->identity,
                                          p->options->background, graphics_wake, view_can_render,
                                          graphics_lost, v);
            if (r == -EAGAIN) {
                p->maintenance = true;
                link = &v->next;
                continue;
            }
            if (r) {
                if (v->popup) {
                    popup_error(v, r);
                    link = &v->next;
                    continue;
                }
                if (!v->proposal && !fallback_to_software(p, gb_graphics_refusal(p->graphics), r)) {
                    link = &v->next;
                    continue;
                }
                if (!v->proposal)
                    return r;
                p->reload.error = r;
                link = &v->next;
                continue;
            }
            gb_graphics_stage_view(v->graphic, v->proposal != nullptr);
            r = gb_graphics_set_nodes(v->graphic, v->effective.node_paths);
            if (r < 0) {
                if (v->popup) {
                    popup_error(v, r);
                    link = &v->next;
                    continue;
                }
                if (!v->proposal)
                    return r;
                output_error(v, r, GB_WIN_RENDER_NODE, GB_BYTES_LITERAL("render_node"));
                link = &v->next;
                continue;
            }
            ++work;
        }
        if (v->graphic) {
            bool idle = p->render_ready && !p->control && !p->renderer_stopped &&
                        !p->pending_view && !p->pending_resource;
            struct gb_surface_status mstatus = status;
            if (!v->graphite)
                mstatus.closed = true;
            int r = gb_graphics_maintain(&v->graphic, &mstatus, idle, p->closing);
            if (r == -EAGAIN) {
                p->maintenance = true;
                link = &v->next;
                continue;
            }
            if (r < 0) {
                if (!v->proposal && !fallback_to_software(p, gb_graphics_refusal(p->graphics), r)) {
                    link = &v->next;
                    continue;
                }
                if (!v->proposal)
                    return r;
                output_error(v, r, GB_WIN_VIEW, GB_BYTES_LITERAL("view"));
                link = &v->next;
                continue;
            }
            work += r;
            uint64_t revision = gb_graphics_revision(v->graphic);
            if (revision && revision != v->gpu_revision) {
                v->blocked_geometry = 0;
                if (v->gpu_revision && !status.closed && (v->staged || v->active)) {
                    r = invalidate_scene(v);
                    if (r)
                        return r;
                }
                v->gpu_revision = revision;
                task_remove(v, STORAGE_WAIT);
                if (v->dashboard)
                    task_add(v, PACE_TASK);
                enqueue(v, READY_QUEUE);
            }
        }
        for (struct preview_buffer **at = &v->buffers; *at;) {
            struct preview_buffer *b = *at;
            struct gb_pixel_layout layout;
            int r = gb_pixel_layout(b->slot, &layout);
            if (r < 0)
                return r;
            bool obsolete = status.closed || (status.geometry.pixel_width &&
                                              (layout.width != status.geometry.pixel_width ||
                                               layout.height != status.geometry.pixel_height));
            if (obsolete && b != p->pending_buffer &&
                (!b->buffer || gb_surface_buffer_writable(b->buffer))) {
                r = free_buffer(p, b);
                if (r == -EAGAIN) {
                    p->maintenance = true;
                    break;
                }
                if (r < 0)
                    return r;
                ++work;
            } else
                at = &b->next;
        }
        if (v->surface && status.closed && !v->buffers && !v->graphic && v != p->pending_view) {
            int r = gb_surface_destroy(&v->surface);
            if (r == -EAGAIN || r == -EBUSY) {
                if (r == -EAGAIN)
                    p->maintenance = true;
                link = &v->next;
                continue;
            }
            if (r < 0)
                return r;
            ++work;
        }
        bool retained = p->dashboard ? v->admitted != 0 : v->created;
        if (!v->surface && !v->present && retained && !v->dropped)
            enqueue(v, READY_QUEUE);
        if (!v->surface && !v->buffers && !v->popup_children && (p->closing || !v->present) &&
            v != p->pending_view && v != p->encoding_view &&
            (!retained || v->dropped || p->render_closed)) {
            *link = v->next;
            unqueue(v);
            v->patch_pending = false;
            v->force_full_encode = false;
            task_remove(v, BUILD_TASK);
            task_remove(v, ENCODE_TASK);
            int r = gb_dashboard_view_destroy(&v->dashboard);
            if (r)
                return r;
            gb_presentation_snapshot_release(v->latest);
            discard_encoded(v);
            snapshot_set(&v->staged_snapshot, nullptr);
            snapshot_set(&v->active_snapshot, nullptr);
            gb_scene_imports_release(&v->staged_imports);
            gb_scene_imports_release(&v->active_imports);
            if (v->popup) {
                if (v->popup->waiting)
                    configure_remove(&p->popup_waits, v);
                gb_input_discard_prepared(&v->popup->on_close_image);
                gb_input_snapshot_release(v->popup->launch_snapshot);
                v->popup->launch_snapshot = nullptr;
                gb_popup_ticket_release(&v->popup->ticket);
                *v->popup->sibling_link = v->popup->sibling;
                if (v->popup->sibling)
                    v->popup->sibling->popup->sibling_link = v->popup->sibling_link;
                v->effective.styles = nullptr;
                v->effective.style_capacity = 0;
                p->maintenance = true;
            }
            gb_hit_image_release(v->frame_geometry);
            gb_hit_image_release(v->glass_geometry);
            snapshot_set(&v->glass_snapshot, nullptr);
            free((void *)v->material_group.data);
            gb_output_effective_destroy(&v->effective);
            if (v->migrated_from)
                --v->migrated_from->references;
            --v->monitor->references;
            free(v);
            ++work;
        } else
            link = &v->next;
    }
    for (struct monitor **link = &p->monitors; *link;) {
        struct monitor *m = *link;
        if (m->closed && !m->references) {
            *link = m->next;
            monitor_free_strings(m);
            free(m->current);
            free(m);
        } else
            link = &m->next;
    }
    return work;
}
static bool cache_writable(void *context, void *owner)
{
    const struct preview *p = context;
    const struct preview_buffer *b = owner;
    return b != p->pending_buffer && (!b->buffer || gb_surface_buffer_writable(b->buffer));
}
static int make_buffer_room(struct preview *p, uint64_t need)
{
    struct gb_pixel_window plan;
    int r = gb_pixel_arena_plan(p->arena, need, cache_writable, p, &plan);
    if (r)
        return r;
    /* The failed allocation established that no empty gap fits. Ownership
     * of every chosen cache entry changes before the reactor can run again.
     * Only the bounded reaper changes arena topology and destroys proxies. */
    for (const struct gb_pixel_extent *e = plan.first; e != plan.after; e = e->next) {
        struct preview_buffer *b = e->cache;
        unlink_buffer(b);
        link_buffer(&p->reaping, b);
    }
    return p->reaping ? -EINPROGRESS : -EPROTO;
}
static int ensure_buffer(struct preview *p, struct view *v, const struct gb_frame *frame,
                         struct preview_buffer **out)
{
    *out = nullptr;
    uint32_t count = 0;
    for (struct preview_buffer *b = v->buffers; b; b = b->next) {
        struct gb_pixel_layout layout;
        int r = gb_pixel_layout(b->slot, &layout);
        if (r < 0)
            return r;
        if (layout.width != frame->pixel_width || layout.height != frame->pixel_height)
            continue;
        ++count;
        if (!b->buffer || gb_surface_buffer_writable(b->buffer)) {
            *out = b;
            break;
        }
    }
    if (!*out) {
        if (count >= p->options->buffers)
            return -EBUSY;
        if (p->reaping)
            return -EINPROGRESS;
        struct preview_buffer *b = calloc(1, sizeof(*b));
        if (!b)
            return -ENOMEM;
        uint64_t required;
        int r = gb_pixel_allocate_cached(p->arena, frame->pixel_width, frame->pixel_height, b,
                                         &b->slot, &required);
        if (r == -ENOSPC)
            r = make_buffer_room(p, required);
        if (r < 0) {
            free(b);
            return r;
        }
        link_buffer(&v->buffers, b);
        *out = b;
    }
    if (!(*out)->buffer) {
        struct gb_pixel_layout layout;
        int r = gb_pixel_layout((*out)->slot, &layout);
        if (r < 0)
            return r;
        if (!p->pool) {
            r = gb_shm_pool_create(&p->pool, p->shell, gb_pixel_arena_fd(p->arena));
            if (r < 0)
                return r;
        }
        r = gb_surface_buffer_create(&(*out)->buffer, v->surface, p->pool,
                                     layout.offset + GB_RENDER_CONTROL, layout.width, layout.height,
                                     layout.stride);
        if (r < 0)
            return r;
    }
    return 0;
}

static int pacing_outputs(struct preview *p)
{
    if (!p->dashboard || p->closing)
        return 0;
    int work = 0;
    for (unsigned i = 0; i < 32 && p->tasks[PACE_TASK].first; ++i) {
        struct view *v = p->tasks[PACE_TASK].first;
        task_remove(v, PACE_TASK);
        if (!v->present || !v->dashboard || !v->surface)
            continue;
        struct gb_surface_status status;
        int r = gb_surface_get_status(v->surface, &status);
        if (r)
            return r;
        bool hardware = status.configured && !status.closed && !status.error &&
                        v->blocked_geometry != status.geometry.geometry && !status.frame_pending &&
                        !status.rendering;
        bool buffer = false;
        uint32_t matching = 0;
        if (hardware) {
            if (v->graphite)
                buffer = gb_graphics_writable(v->graphic, &status.geometry);
            else {
                for (struct preview_buffer *b = v->buffers; b; b = b->next) {
                    struct gb_pixel_layout layout;
                    r = gb_pixel_layout(b->slot, &layout);
                    if (r)
                        return r;
                    if (layout.width != status.geometry.pixel_width ||
                        layout.height != status.geometry.pixel_height)
                        continue;
                    ++matching;
                    if (!b->buffer || gb_surface_buffer_writable(b->buffer)) {
                        buffer = true;
                        break;
                    }
                }
                buffer |= matching < p->options->buffers;
            }
        }
        r = gb_dashboard_view_output(v->dashboard, status.frames,
                                     hardware && buffer && status.output_ready);
        if (r)
            return r;
        if (hardware && buffer && !status.output_ready)
            enqueue(v, CREDIT_QUEUE);
        ++work;
    }
    return work;
}
static int pacing_probes(struct preview *p)
{
    if (!p->dashboard || p->closing)
        return 0;
    int work = 0;
    for (unsigned i = 0; i < 32; ++i) {
        void *owner;
        uint64_t after;
        int r = gb_dashboard_probe(p->dashboard, &owner, &after);
        if (r <= 0)
            return r < 0 ? r : work;
        struct view *v = owner;
        if (!v || !v->present || !v->dashboard || !v->surface)
            return -EPROTO;
        ++work;
        /* Sampling can precede pending drawing, but a callback-only commit must
         * wait for the known visual pipeline to settle. Its completion/credit
         * transitions explicitly retry this coalesced notification. */
        if (v->tasks[BUILD_TASK].queued || v->tasks[ENCODE_TASK].queued || v->patch_pending ||
            p->encoding_view == v || p->pending_view == v || v->animating || v->image_fd >= 0 ||
            v->staged || v->abort_stage || v->reported || !v->active ||
            gb_presentation_revision(v->latest) != v->active || gb_graphics_compacting(v->graphic))
            continue;
        r = gb_dashboard_view_probe(v->dashboard);
        if (r < 0)
            return r;
        if (!r)
            continue;
        r = gb_surface_pace(v->surface, after);
        /* A pending draw supplies the callback. Keep its render work runnable
         * even when the socket already has all the credit it will ever need. */
        if (r == -EINPROGRESS)
            enqueue(v, READY_QUEUE);
        else if (r == -EAGAIN)
            enqueue(v, CREDIT_QUEUE);
        else if (r < 0)
            return r;
    }
    return work;
}
static int presentation_progress(struct preview *p)
{
    int work = 0;
    for (unsigned i = 0; i < 32 && p->tasks[BUILD_TASK].first && !p->closing; ++i) {
        struct view *v = p->tasks[BUILD_TASK].first;
        task_remove(v, BUILD_TASK);
        if (!v->present || !v->dashboard)
            continue;
        int r = gb_dashboard_view_progress(v->dashboard, 512);
        struct gb_presentation_snapshot *snapshot = gb_dashboard_view_capture(v->dashboard);
        if (r < 0) {
            struct gb_style_error error = gb_dashboard_view_error(v->dashboard);
            if (v->proposal) {
                p->reload.error = r;
                p->reload.source = error.usage;
                gb_presentation_snapshot_release(snapshot);
                continue;
            }
            if (v->popup) {
                popup_error(v, r);
                gb_presentation_snapshot_release(snapshot);
                continue;
            }
            if (v->reported != r)
                fprintf(stderr,
                        "gaybar: scene %llu preparation failed (%d), source %u; retaining previous "
                        "scene\n",
                        (unsigned long long)v->identity, r, error.usage);
            v->reported = r;
            if (!snapshot)
                return r;
        } else {
            v->reported = 0;
            if (r)
                task_add(v, BUILD_TASK);
            else {
                task_add(v, PACE_TASK);
                int retry = gb_dashboard_view_retry(v->dashboard);
                if (retry)
                    return retry;
            }
        }
        uint64_t previous_visual = gb_presentation_revision(v->latest);
        if (snapshot && (gb_presentation_semantic_revision(snapshot) != v->captured ||
                         gb_presentation_revision(snapshot) != previous_visual)) {
            gb_presentation_snapshot_release(v->latest);
            v->latest = snapshot;
            v->captured = gb_presentation_semantic_revision(snapshot);
            int updated = refresh_semantics(v);
            if (updated)
                return updated;
            if (gb_presentation_revision(snapshot) != previous_visual) {
                bool can_patch =
                    !v->force_full_encode && v->active > 0 && !v->staged && v->image_fd < 0 &&
                    p->encoding_view != v && !v->tasks[ENCODE_TASK].queued &&
                    !(p->pending_view == v && p->operation == SCENE_LOAD) && v->active_snapshot &&
                    gb_presentation_revision(v->active_snapshot) == v->active &&
                    gb_presentation_revision(v->latest) > v->admitted &&
                    gb_presentation_patch_eligible(v->active_snapshot, v->latest);
                if (can_patch && p->pending_view == v && p->operation == SCENE_PATCH) {
                    if (!p->pending_snapshot ||
                        !gb_presentation_patch_eligible(p->pending_snapshot, v->latest)) {
                        v->patch_pending = false;
                        task_add(v, ENCODE_TASK);
                    }
                } else if (can_patch) {
                    v->patch_pending = true;
                    enqueue(v, READY_QUEUE);
                } else {
                    v->patch_pending = false;
                    task_add(v, ENCODE_TASK);
                }
            }
        } else
            gb_presentation_snapshot_release(snapshot);
        if (!v->surface && v->present && v->popup && v->popup->ready_seen &&
            !v->tasks[BUILD_TASK].queued && !v->tasks[ENCODE_TASK].queued &&
            (v->image_fd >= 0 || v->staged || v->active || v->patch_pending))
            enqueue(v, READY_QUEUE);
        ++work;
    }
    int r = gb_image_encoder_progress(p->encoder);
    if (r < 0)
        return r;
    work += r;
    if (!p->encoder)
        return work;
    if (p->closing || p->retiring_renderer) {
        if (p->encoding_view && !gb_image_encoder_busy(p->encoder)) {
            p->encoding_view = nullptr;
            p->maintenance = true;
            ++work;
        }
        return work;
    }
    struct gb_encoded_scene encoded;
    r = gb_image_encoder_take(p->encoder, &encoded);
    if (r < 0)
        return r;
    if (r) {
        struct view *v = p->encoding_view;
        if (!v || v->identity != encoded.scene)
            abort();
        p->encoding_view = nullptr;
        p->maintenance = true;
        if (v->dashboard)
            task_add(v, PACE_TASK);
        if (encoded.error || !v->present) {
            if (encoded.error && v->proposal)
                p->reload.error = encoded.error;
            if (encoded.error && v->present)
                fprintf(stderr, "gaybar: scene %llu encoding failed (%d), node %llu\n",
                        (unsigned long long)v->identity, encoded.error,
                        (unsigned long long)encoded.diagnostic.node);
            if (encoded.fd >= 0)
                (void)close(encoded.fd);
        } else {
            discard_encoded(v);
            v->image_fd = encoded.fd;
            v->image_revision = encoded.revision;
            v->image_imports = encoded.imports;
            encoded.imports = nullptr;
            snapshot_set(&v->image_snapshot, gb_presentation_revision(v->latest) == encoded.revision
                                                 ? v->latest
                                                 : encoded.snapshot);
            enqueue(v, READY_QUEUE);
        }
        gb_presentation_snapshot_release(encoded.snapshot);
        gb_scene_imports_release(&encoded.imports);
        ++work;
    }
    while (!gb_image_encoder_busy(p->encoder) && p->tasks[ENCODE_TASK].first) {
        struct view *v = p->tasks[ENCODE_TASK].first;
        task_remove(v, ENCODE_TASK);
        if (!v->present || !v->latest)
            continue;
        bool can_patch = !v->force_full_encode && v->active > 0 && !v->staged && v->image_fd < 0 &&
                         !(p->pending_view == v && p->operation == SCENE_LOAD) &&
                         v->active_snapshot &&
                         gb_presentation_revision(v->active_snapshot) == v->active &&
                         gb_presentation_revision(v->latest) > v->admitted &&
                         gb_presentation_patch_eligible(v->active_snapshot, v->latest);
        if (can_patch && p->pending_view == v && p->operation == SCENE_PATCH) {
            if (p->pending_snapshot &&
                gb_presentation_patch_eligible(p->pending_snapshot, v->latest)) {
                ++work;
                continue;
            }
            can_patch = false;
        }
        if (can_patch) {
            v->patch_pending = true;
            enqueue(v, READY_QUEUE);
            ++work;
            continue;
        }
        v->force_full_encode = false;
        struct gb_bytes elements = view_material_layout(v) || v->config.native_face
                                       ? v->effective.glass_elements
                                       : (struct gb_bytes){};
        r = gb_image_encoder_submit(p->encoder, v->identity, v->latest, 1 << 26, p->resources,
                                    elements);
        if (r)
            return r;
        p->encoding_view = v;
        ++work;
    }
    return work;
}
static int scene_backdrop_command(struct preview *p, struct view *v,
                                  const struct gb_surface_backdrop *desired, bool send_fd)
{
    uint8_t bytes[GB_RENDER_BACKDROP_BYTES];
    int r = gb_render_scene_backdrop(bytes, v->identity, desired);
    uint64_t end = 0;
    if (!r)
        r = future(&end);
    if (!r)
        r = send_fd
                ? gb_worker_invoke_resource(p->renderer, bytes, sizeof(bytes), desired->fd, end,
                                            &p->pending_sequence)
                : gb_worker_invoke(p->renderer, bytes, sizeof(bytes), end, &p->pending_sequence);
    if (r)
        return r;
    p->pending_view = v;
    p->pending_revision = desired->revision;
    p->pending_backdrop = *desired;
    p->pending_backdrop.fd = -1;
    p->operation = SCENE_BACKDROP;
    return 1;
}
static int scene_command(struct preview *p, struct view *v, unsigned operation)
{
    uint32_t code = operation == SCENE_LOAD    ? GB_RENDER_SCENE_LOAD
                    : operation == SCENE_ABORT ? GB_RENDER_SCENE_ABORT
                                               : GB_RENDER_SCENE_DROP;
    uint64_t revision = operation == SCENE_LOAD    ? v->image_revision
                        : operation == SCENE_ABORT ? v->staged
                                                   : v->admitted;
    uint8_t bytes[GB_RENDER_META_BYTES];
    int r = gb_render_scene_meta(bytes, code, v->identity, revision);
    uint64_t end;
    if (!r)
        r = future(&end);
    if (!r)
        r = operation == SCENE_LOAD
                ? gb_worker_invoke_resource(p->renderer, bytes, sizeof(bytes), v->image_fd, end,
                                            &p->pending_sequence)
                : gb_worker_invoke(p->renderer, bytes, sizeof(bytes), end, &p->pending_sequence);
    if (r)
        return r;
    if (operation == SCENE_LOAD) {
        p->pending_fd = v->image_fd;
        v->image_fd = -1;
        p->pending_snapshot = v->image_snapshot;
        v->image_snapshot = nullptr;
        p->pending_imports = v->image_imports;
        v->image_imports = nullptr;
    }
    p->pending_view = v;
    p->pending_revision = revision;
    p->pending_missing = 0;
    p->input_status = 0;
    p->operation = operation;
    return 1;
}
static int scene_patch_command(struct preview *p, struct view *v)
{
    v->patch_pending = false;
    if (!v->present || !v->latest)
        return 0;
    uint64_t next_rev = gb_presentation_revision(v->latest);
    if (next_rev == v->active)
        return 0;
    if (v->force_full_encode || !v->active || v->staged || v->image_fd >= 0 ||
        !v->active_snapshot || gb_presentation_revision(v->active_snapshot) != v->active ||
        next_rev <= v->admitted) {
        v->force_full_encode = true;
        task_add(v, ENCODE_TASK);
        return 0;
    }
    uint32_t patch_len = 0;
    int r = gb_image_encoder_try_patch(v->identity, v->active_snapshot, v->latest,
                                       p->channels.input, &p->patch_buf, &p->patch_cap, &patch_len);
    if (r < 0) {
        v->force_full_encode = true;
        task_add(v, ENCODE_TASK);
        return 0;
    }
    uint64_t end;
    r = future(&end);
    if (!r)
        r = gb_worker_invoke(p->renderer, p->patch_buf, patch_len, end, &p->pending_sequence);
    if (r == -EMSGSIZE || r == -ENOSPC) {
        v->force_full_encode = true;
        task_add(v, ENCODE_TASK);
        return 0;
    }
    if (r)
        return r;
    p->pending_view = v;
    p->pending_revision = next_rev;
    snapshot_set(&p->pending_snapshot, v->latest);
    p->pending_missing = 0;
    p->input_status = 0;
    p->pending_has_regions = false;
    p->pending_region_input_count = 0;
    p->pending_region_opaque_count = 0;
    p->operation = SCENE_PATCH;
    return 1;
}
static int pixel_command(struct preview *p, struct view *v, struct gb_pixel_transfer transfer)
{
    bool load = transfer.fd >= 0;
    uint8_t bytes[GB_RENDER_META_BYTES];
    int r = gb_render_pixels_meta(bytes, load ? GB_RENDER_PIXELS_LOAD : GB_RENDER_PIXELS_DROP,
                                  transfer.name);
    uint64_t end;
    if (!r)
        r = future(&end);
    if (!r)
        r = load ? gb_worker_invoke_resource(p->renderer, bytes, sizeof(bytes), transfer.fd, end,
                                             &p->pending_sequence)
                 : gb_worker_invoke(p->renderer, bytes, sizeof(bytes), end, &p->pending_sequence);
    if (r) {
        (void)gb_scene_resources_complete(p->resources, transfer.name, r);
        return r;
    }
    p->pending_view = v;
    p->pending_resource = transfer.name;
    p->pending_revision = v ? v->image_revision : 0;
    p->operation = load ? PIXELS_LOAD : PIXELS_DROP;
    return 1;
}
static int popup_measure_command(struct preview *p, struct view *v, uint64_t revision,
                                 const struct gb_surface_status *status)
{
    uint32_t max_w = v->popup->max_width ? v->popup->max_width : 480u;
    uint32_t max_h = v->popup->max_height ? v->popup->max_height : 480u;
    const struct gb_output_info *oi = find_output_info(p, v->output);
    gb_raster_scale ui_scale =
        v->surface
            ? gb_surface_ui_scale(v->surface)
            : (v->popup->parent && v->popup->parent->surface
                   ? gb_surface_ui_scale(v->popup->parent->surface)
                   : gb_output_resolve_ui_scale(oi, v->config.ui_scale, v->config.auto_ui_scale));
    double u = gb_scale_canonical(ui_scale) ? gb_scale_factor(ui_scale) : 1.0;
    if (oi && oi->logical_size && oi->logical_width > 0) {
        double lw = floor((double)oi->logical_width / u);
        uint32_t lim_w = lw < 1.0 ? 1u : lw >= (double)UINT32_MAX ? UINT32_MAX : (uint32_t)lw;
        if (lim_w < max_w)
            max_w = lim_w;
    }
    if (oi && oi->logical_size && oi->logical_height > 0) {
        double lh = floor((double)oi->logical_height / u);
        uint32_t lim_h = lh < 1.0 ? 1u : lh >= (double)UINT32_MAX ? UINT32_MAX : (uint32_t)lh;
        if (lim_h < max_h)
            max_h = lim_h;
    }
    gb_raster_scale scale = 0;
    if (status && status->configured && gb_scale_canonical(status->geometry.scale))
        scale = status->geometry.scale;
    else if (v->popup->parent && v->popup->parent->surface) {
        struct gb_surface_status pst = {};
        if (!gb_surface_get_status(v->popup->parent->surface, &pst) &&
            gb_scale_canonical(pst.geometry.scale))
            scale = pst.geometry.scale;
    } else if (gb_scale_canonical(v->effective.scale))
        scale = gb_scale_from_factor(gb_scale_factor(v->effective.scale) * u);
    if (!gb_scale_canonical(scale) && oi && oi->scale > 0)
        scale = gb_scale_from_factor((double)oi->scale * u);
    if (!gb_scale_canonical(scale))
        scale = gb_scale_canonical(ui_scale) ? ui_scale : 120u;
    uint8_t bytes[GB_RENDER_MEASURE_BYTES];
    int r = gb_render_scene_measure(bytes, v->identity, revision, max_w, max_h, scale);
    uint64_t end;
    if (!r)
        r = future(&end);
    if (!r)
        r = gb_worker_invoke(p->renderer, bytes, sizeof(bytes), end, &p->pending_sequence);
    if (r)
        return r;
    p->pending_view = v;
    p->pending_revision = revision;
    p->pending_measure = 0;
    p->pending_missing = 0;
    p->input_status = 0;
    p->operation = SCENE_MEASURE;
    return 1;
}
static int start_job(struct preview *p)
{
    if (p->closing || p->retiring_renderer || !p->render_ready || p->control || p->pending_view ||
        p->pending_resource || gb_graphics_busy(p->graphics) || (p->live && !p->text))
        return 0;
    if (p->channels.input != p->desired.input || p->channels.output != p->desired.output) {
        uint8_t bytes[16];
        gb_put_u32(bytes, GB_RENDER_CHANNEL_LIMITS);
        gb_put_u32(bytes + 4, sizeof(bytes));
        gb_put_u32(bytes + 8, p->desired.input);
        gb_put_u32(bytes + 12, p->desired.output);
        uint64_t end;
        int r = future(&end);
        if (!r)
            r = gb_worker_invoke(p->renderer, bytes, sizeof(bytes), end, &p->control_sequence);
        if (!r) {
            p->sending = p->desired;
            p->control = GB_RENDER_CHANNEL_LIMITS;
        }
        return r ? r : 1;
    }
    if (p->gpu_worker && p->arena && !p->arena_bound && !p->arena_error) {
        uint8_t bytes[16];
        gb_put_u32(bytes, GB_RENDER_RASTER_ARENA);
        gb_put_u32(bytes + 4, sizeof(bytes));
        gb_put_u64(bytes + 8, p->options->arena_bytes);
        uint64_t end;
        int r = future(&end);
        if (!r)
            r = gb_worker_invoke_resource(p->renderer, bytes, sizeof(bytes),
                                          gb_pixel_arena_fd(p->arena), end, &p->control_sequence);
        if (!r)
            p->control = GB_RENDER_RASTER_ARENA;
        return r ? r : 1;
    }
    struct gb_pixel_transfer transfer;
    if (p->resources) {
        int r = gb_scene_resources_drop(p->resources, &transfer);
        if (r)
            return r < 0 ? r : pixel_command(p, nullptr, transfer);
    }
    unsigned inspected = 0;
    while (p->ready_head && inspected++ < 32) {
        struct view *v = p->ready_head;
        unqueue(v);
        if (!v->present && !v->surface && (p->dashboard ? v->admitted != 0 : v->created) &&
            !v->dropped) {
            if (p->dashboard)
                return scene_command(p, v, SCENE_DROP);
            uint8_t bytes[16];
            gb_put_u32(bytes, GB_RENDER_DROP);
            gb_put_u32(bytes + 4, 16);
            gb_put_u64(bytes + 8, v->identity);
            uint64_t end;
            int r = future(&end);
            if (r < 0)
                return r;
            r = gb_worker_invoke(p->renderer, bytes, sizeof(bytes), end, &p->pending_sequence);
            if (r < 0)
                return r;
            p->pending_view = v;
            p->operation = TEXT_DROP;
            p->pending_revision = 0;
            return 1;
        }
        if (!v->present)
            continue;
        bool auto_popup = v->popup && (v->popup->launch.policy.rules &
                                       (GB_POPUP_AUTO_WIDTH | GB_POPUP_AUTO_HEIGHT)) != 0;
        if (!v->surface) {
            if (!auto_popup || !p->dashboard || !v->popup->ready_seen)
                continue;
            if (v->tasks[BUILD_TASK].queued || v->tasks[ENCODE_TASK].queued ||
                p->encoding_view == v)
                continue;
        }
        if (v->held) {
            if (v->material_wait) {
                struct gb_surface_status current;
                int status = gb_surface_get_status(v->surface, &current);
                if (status)
                    return status;
                int stage = current.geometry.geometry != v->held->frame.geometry
                                ? -ESTALE
                                : stage_view_material(v, &v->held->frame);
                if (!stage)
                    continue;
                v->material_wait = false;
                if (stage < 0) {
                    (void)finish_held(v, stage);
                    if (live_popup_rejected(v, stage)) {
                        popup_error(v, stage);
                        continue;
                    }
                    if (v->proposal && stage != -ESTALE)
                        output_error(v, stage, GB_WIN_GLASS, GB_BYTES_LITERAL("glass"));
                    else if (stage != -ESTALE)
                        return stage;
                    enqueue(v, READY_QUEUE);
                    continue;
                }
                if (v->proposal) {
                    --p->reload.frames_needed;
                    p->maintenance = true;
                }
            }
            if (v->proposal)
                continue;
            int r = finish_held(v, 0);
            if (live_popup_rejected(v, r))
                popup_error(v, r);
            else if (r == -EAGAIN)
                enqueue(v, CREDIT_QUEUE);
            else if (r == -ESTALE || r == -ECANCELED)
                enqueue(v, READY_QUEUE);
            else if (r)
                return r;
            continue;
        }
        struct gb_surface_status status = {};
        int r = 0;
        if (v->surface) {
            r = gb_surface_get_status(v->surface, &status);
            if (r < 0)
                return r;
        }
        bool drawable = v->surface && status.configured &&
                        (status.dirty || gb_graphics_compacting(v->graphic)) && !status.closed &&
                        !status.frame_pending && !status.rendering && !status.error;
        uint64_t revision = v->staged ? v->staged : v->active;
        if (p->dashboard) {
            if (v->abort_stage)
                return scene_command(p, v, SCENE_ABORT);
            if (v->patch_pending && !v->staged && v->image_fd < 0) {
                int pr = scene_patch_command(p, v);
                if (pr != 0)
                    return pr;
            }
            if (v->image_fd >= 0 && !v->staged) {
                r = gb_scene_imports_load(v->image_imports, 128, &transfer);
                if (!r)
                    return scene_command(p, v, SCENE_LOAD);
                if (r == 1)
                    return pixel_command(p, v, transfer);
                if (r < 0)
                    return r;
                enqueue(v, READY_QUEUE);
                return 1;
            }
            if (v->image_fd >= 0 && v->staged &&
                (!drawable || v->staged == v->failed_revision || v->backdrop.rejected ||
                 (auto_popup && v->popup->measured_revision != v->staged)))
                return scene_command(p, v, SCENE_ABORT);
            if (auto_popup && revision && v->popup->measured_revision != revision &&
                (!v->surface || !status.closed))
                return popup_measure_command(p, v, revision, v->surface ? &status : nullptr);
        }
        if (!drawable)
            continue;
        struct gb_surface_backdrop desired_backdrop;
        enum gb_backdrop_step next =
            view_render_step(v, status.geometry.geometry, &desired_backdrop);
        if (next == GB_BACKDROP_WAIT)
            continue;
        if (next != GB_BACKDROP_DRAW) {
            enqueue(v, READY_QUEUE);
            return scene_backdrop_command(p, v, &desired_backdrop, next == GB_BACKDROP_BIND);
        }
        if (v->tasks[STORAGE_WAIT].queued && v->waiting_geometry == status.geometry.geometry)
            continue;
        task_remove(v, STORAGE_WAIT);
        if ((v->graphite && !v->graphic) || (!v->graphite && v->graphic)) {
            if (!v->graphite && v->graphic)
                p->maintenance = true;
            continue;
        }
        struct preview_buffer *buffer = nullptr;
        struct gb_graphics_slot *gpu = nullptr;
        r = v->graphite ? gb_graphics_select(v->graphic, &status.geometry, &gpu)
                        : ensure_buffer(p, v, &status.geometry, &buffer);
        if (r > 0)
            return r;
        if (r == -EAGAIN) {
            enqueue(v, CREDIT_QUEUE);
            continue;
        }
        if (r == -EBUSY || r == -ENOBUFS || r == -EINPROGRESS) {
            if (r == -ENOBUFS && p->reload.staged && !p->reload.unchanged &&
                (!v->graphite || gb_graphics_short_of_storage(v->graphic))) {
                p->reload.error = r;
                return 1;
            }
            if (r != -EBUSY) {
                if (r == -ENOBUFS && v->waiting_geometry != status.geometry.geometry)
                    fprintf(stderr,
                            "gaybar output %llu view %llu waiting for released raster storage at "
                            "%ux%u\n",
                            (unsigned long long)v->output, (unsigned long long)v->identity,
                            status.geometry.pixel_width, status.geometry.pixel_height);
                v->waiting_geometry = status.geometry.geometry;
                task_add(v, STORAGE_WAIT);
            }
            if (r == -EINPROGRESS)
                return 1;
            continue;
        }
        if (v->graphite && r < 0 && !v->proposal &&
            !fallback_to_software(p, gb_graphics_refusal(p->graphics), r))
            continue;
        if (r == -EOVERFLOW || r == -ENOSPC ||
            (v->graphite && (r == -ENOTSUP || r == -ENODEV || r == -ENOENT || r == -EPROTO))) {
            if (v->graphite && !v->proposal && gb_graphics_refusal(p->graphics))
                gb_diag_vulkan_refusal(gb_graphics_refusal(p->graphics), r, !p->auto_renderer);
            raster_error(v, &status.geometry, r);
            continue;
        }
        if (r < 0)
            return r;
        v->waiting_geometry = 0;
        struct gb_frame frame;
        if (v->dashboard) {
            r = gb_dashboard_view_output(v->dashboard, status.frames, false);
            if (r)
                return r;
        }
        uint64_t slot_id = 0;
        r = gpu ? gb_graphics_begin(gpu, &frame, &slot_id)
                : gb_surface_begin_frame(v->surface, buffer->buffer, &frame);
        if (r < 0)
            return r;
        struct gb_pixel_layout layout = {};
        if (!gpu && (r = gb_pixel_layout(buffer->slot, &layout)))
            goto cancel_frame;
        uint8_t *job = p->job;
        struct gb_text_geometry place = {.offset = layout.offset,
                                         .identity = v->identity,
                                         .width = frame.width,
                                         .height = frame.height,
                                         .pixel_width = frame.pixel_width,
                                         .pixel_height = frame.pixel_height,
                                         .stride = layout.stride,
                                         .scale = frame.scale,
                                         .background = p->options->background,
                                         .padding = p->options->padding};
        bool glass_animating = false;
        if (v->config.native_face) {
            place.face.material = v->effective.glass;
            place.face.delegated = v->popup && v->popup->live_glass;
            place.face.layout = view_material_layout(v);
            place.face.interactive = v->effective.glass_interactive;
            if (place.face.layout)
                place.face.ui_scale = gb_surface_ui_scale(v->surface);
            gb_surface_face_space(v->surface, &place.face.width, &place.face.height,
                                  &place.face.backing);
            if (v->effective.glass_interactive) {
                uint64_t now = 0;
                if (v->glass_motion.pressed)
                    (void)gb_sys_monotonic(&now);
                struct gb_glass_motion *motion = &v->glass_motion;
                struct gb_glass_feedback *feedback = &place.face.feedback;
                glass_animating = gb_glass_sample(motion, now, feedback, nullptr);
                if (!glass_animating && !motion->primary)
                    motion->pressed = 0;
                if (motion->pressed && place.face.layout) {
                    const struct gb_presentation_snapshot *snapshot =
                        v->staged == revision ? v->staged_snapshot : v->active_snapshot;
                    uint64_t source = gb_presentation_find_view(snapshot, motion->pressed);
                    if (source != UINT64_MAX) {
                        feedback->press_source = source + 1;
                    } else {
                        /* Do not transfer a disappearing control's press to
                         * a different element under the same point. */
                        feedback->lift = feedback->glow = feedback->spread = 0;
                        if (feedback->contact == GB_GLASS_DOWN)
                            feedback->contact = GB_GLASS_HOVER;
                        glass_animating = false;
                    }
                }
            }
            v->frame_feedback = place.face.feedback;
            v->frame_used_wallpaper = v->backdrop.last.revision != 0;
        } else {
            v->frame_used_wallpaper = false;
        }
        const struct gb_wall_backdrop_frame *source =
            v->frame_used_wallpaper && !v->proposal ? gb_wall_output_frame(&p->wallpaper, v->output)
                                                    : nullptr;
        const struct gb_wall_backdrop_frame *crop = source && !source->endpoint ? source : nullptr;
        uint8_t scene[GB_RENDER_FRAME_BYTES];
        r = gpu            ? gb_render_gpu_frame(scene, &place, revision, slot_id)
            : p->dashboard ? gb_render_scene_frame(scene, &place, revision)
                           : gb_text_place(job, &place);
        if (r)
            goto cancel_frame;
        uint32_t subpixel = gb_surface_subpixel(v->surface);
        if (p->dashboard)
            (void)gb_render_frame_set_subpixel(scene, subpixel);
        else
            (void)gb_text_place_subpixel(job, subpixel);
        if (p->dashboard)
            gb_render_frame_bases(scene, gpu ? gb_graphics_buffer_sequence(gpu) : buffer->sequence,
                                  v->displayed);
        else if (!gpu)
            gb_render_publish(layout.control, 0);
        uint64_t end;
        r = future(&end);
        if (!r && p->dashboard) {
            struct gb_presentation_snapshot *snapshot =
                v->staged == revision ? v->staged_snapshot : v->active_snapshot;
            p->pending_ime_generation = gb_surface_preedit_generation(v->surface);
            bool text_input = gb_surface_text_available(v->surface);
            p->pending_ime_target = text_input ? gb_presentation_text_target(snapshot, nullptr)
                                               : (struct gb_text_target){};
            p->pending_anchor =
                text_input ? gb_presentation_anchor(snapshot) : (struct gb_text_anchor){};
            p->pending_caret = (struct gb_cursor_rect){};
            p->pending_positions = (struct gb_bytes){};
            uint32_t extra = 0, count = 0;
            uint32_t header = sizeof(scene) + (crop ? GB_RENDER_FRAME_CROP_BYTES : 0u);
            uint32_t total = header;
            if (p->pending_ime_target.epoch && p->pending_anchor.identity) {
                r = gb_surface_preedit_size(v->surface, p->pending_ime_target, &extra, &count);
                if (!r && ckd_add(&total, total, extra))
                    r = -EOVERFLOW;
                gb_render_frame_anchor(scene, p->pending_anchor, count);
            }
            gb_put_u32(scene + 4, total);
            if (!r && !extra && !crop)
                r = gb_worker_invoke(p->renderer, scene, sizeof(scene), end, &p->pending_sequence);
            else if (!r) {
                uint8_t *bytes;
                r = gb_worker_prepare_invoke(p->renderer, total, end, &bytes, &p->pending_sequence);
                if (!r) {
                    memcpy(bytes, scene, sizeof(scene));
                    if (crop)
                        gb_render_frame_crop(bytes, v->backdrop.last.revision, crop->revision,
                                             crop->rect, crop->dmabuf);
                    if (extra)
                        r = gb_surface_preedit_write(v->surface, p->pending_ime_target,
                                                     bytes + header, extra);
                    if (!r)
                        r = crop ? gb_worker_commit_resource(p->renderer, crop->fd)
                                 : gb_worker_commit_invoke(p->renderer);
                    else {
                        int aborted = gb_worker_abort_invoke(p->renderer);
                        (void)aborted;
                    }
                }
            }
        } else if (!r && p->live) {
            struct gb_bytes text = gb_text_snapshot_bytes(p->text);
            gb_put_u32(job + 4, p->job_size + text.length);
            gb_put_u32(job + 68, text.length);
            r = gb_worker_invoke_borrowed(p->renderer, job, p->job_size, text.data, text.length,
                                          end, &p->pending_sequence);
            if (!r) {
                p->pending_text = p->text;
                gb_text_snapshot_acquire(p->pending_text);
            }
        } else if (!r)
            r = p->job_size <= 4096
                    ? gb_worker_invoke(p->renderer, job, p->job_size, end, &p->pending_sequence)
                    : gb_worker_invoke_borrowed(p->renderer, nullptr, 0, job, p->job_size, end,
                                                &p->pending_sequence);
        if (r < 0) {
        cancel_frame:
            int completed =
                gpu ? gb_graphics_finish(gpu, &frame, 0, r, (struct gb_text_target){},
                                         (struct gb_cursor_rect){}, (struct gb_bytes){}, nullptr)
                    : gb_surface_finish_frame(v->surface, &frame, buffer->buffer, r);
            (void)completed;
            return r;
        }
        v->frame_crop = crop ? crop->revision : 0;
        if (source) {
            p->wallpaper.reading_output = v->output;
            p->wallpaper.reading_slot = source->slot;
            p->wallpaper.reading_frame = source->revision;
        }
        (void)gb_sys_monotonic(&v->render_started_ns);
        p->pending_view = v;
        p->pending_buffer = buffer;
        p->pending_gpu = gpu;
        p->pending_frame = frame;
        p->operation = p->dashboard ? SCENE_FRAME : TEXT_FRAME;
        p->pending_revision = p->dashboard ? revision : 0;
        if (p->dashboard)
            snapshot_set(&p->pending_snapshot,
                         v->staged == revision ? v->staged_snapshot : v->active_snapshot);
        p->pending_missing = 0;
        p->pending_animating = glass_animating;
        p->input_status = 0;
        p->pending_has_regions = false;
        p->pending_region_input_count = 0;
        p->pending_region_opaque_count = 0;
        ++p->jobs;
        return 1;
    }
    return inspected ? 1 : 0;
}
#include "reload_private.h"
static bool filter_matches(struct gb_bytes filter, const uint8_t *data, size_t len)
{
    return !filter.length || (filter.length == len && (!len || !memcmp(filter.data, data, len)));
}
static const struct gb_output_info *find_output_info(const struct preview *p, uint64_t identity)
{
    uint32_t count = gb_shell_output_count(p->shell);
    for (uint32_t i = 0; i < count && i < p->output_capacity; ++i)
        if (p->outputs[i].identity == identity)
            return &p->outputs[i];
    return nullptr;
}
static int inspect_request_reload(void *owner, uint64_t *out_req_id,
                                  struct gb_reload_report *immediate_out)
{
    struct preview *p = owner;
    if (!p || p->closing)
        return -ESHUTDOWN;
    const struct gb_config_origin *orig = active_reload_origin(p);
    if (!orig) {
        if (p->options->builtin_default) {
            *immediate_out = (struct gb_reload_report){
                .ok = true,
                .generation = p->reload_published,
                .config_path = "<builtin:default>",
                .message = "active <builtin:default> configuration unchanged"};
            return 0;
        }
        return -ENOTSUP;
    }
    if (p->reload.waiter_count >= GB_INSPECT_MAX_CLIENTS)
        return -EBUSY;
    if (p->reload.requested == UINT64_MAX || p->reload.next_req_id == UINT64_MAX)
        return -EOVERFLOW;
    ++p->reload.requested;
    uint64_t req_id = ++p->reload.next_req_id;
    p->reload.waiters[p->reload.waiter_count].req_id = req_id;
    p->reload.waiters[p->reload.waiter_count].target_gen = p->reload.requested;
    ++p->reload.waiter_count;
    *out_req_id = req_id;
    return 1;
}
static int inspect_collect(void *owner, uint32_t topics, struct gb_bytes bar_filter,
                           struct gb_bytes output_filter, struct gb_inspect_builder *builder)
{
    struct preview *p = owner;
    int r = 0;
    uint32_t active_bars = 0, active_popups = 0, active_providers = 0;
    for (const struct view *v = p->views; v; v = v->next) {
        if (!v->present || v->proposal)
            continue;
        if (v->popup)
            ++active_popups;
        else
            ++active_bars;
    }
    if ((topics & (GB_INSPECT_STATUS | GB_INSPECT_PROVIDERS)) && p->dashboard) {
        r = gb_dashboard_inspect_providers(p->dashboard, gb_inspect_emit_provider,
                                           (topics & GB_INSPECT_PROVIDERS) ? builder : nullptr,
                                           &active_providers);
        if (r)
            return r;
    }
    if (topics & GB_INSPECT_STATUS) {
        uint64_t now = 0;
        (void)gb_sys_monotonic(&now);
        const struct gb_decl_runtime *rt =
            p->configuration ? gb_declarations_runtime(p->configuration) : nullptr;
        const char *renderer = !p->renderer        ? "dormant"
                               : p->using_graphite ? "graphite-vulkan"
                                                   : "software-sdr";
        const char *policy =
            !rt || rt->renderer == GB_RENDERER_AUTO
                ? "auto"
                : (rt->renderer == GB_RENDERER_GRAPHITE_VULKAN ? "skia-graphite-vulkan"
                                                               : "skia-software-sdr");
        struct gb_inspect_status_entry st = {
            .config_path = active_reload_path(p),
            .renderer = renderer,
            .renderer_policy = policy,
            .renderer_fallback = p->renderer_fallback,
            .pid = (uint64_t)getpid(),
            .uptime_ns = (p->started_ns && now >= p->started_ns) ? (now - p->started_ns) : 0,
            .reload_generation = p->reload_published,
            .reload_failures = p->reload_failures,
            .active_outputs = gb_shell_output_count(p->shell),
            .active_bars = active_bars,
            .active_popups = active_popups,
            .active_providers = active_providers,
            .reload_pending = p->reload.load != nullptr || p->reload.files != nullptr ||
                              p->reload.staged || p->reload.started != p->reload.requested,
            .gpu_degraded = p->output_failure != 0 || p->renderer_error != 0};
        r = gb_inspect_emit_status(builder, &st);
        if (r)
            return r;
    }
    if (topics & (GB_INSPECT_OUTPUTS | GB_INSPECT_FRAMES | GB_INSPECT_SEMANTICS)) {
        for (struct view *v = p->views; v; v = v->next) {
            if (!v->present || v->proposal || v->popup)
                continue;
            const struct gb_output_info *oi = find_output_info(p, v->output);
            const char *oname = oi && oi->name ? oi->name : "";
            if (!filter_matches(output_filter, (const uint8_t *)oname, strlen(oname)))
                continue;
            if (!filter_matches(bar_filter, v->effective.bar.data, v->effective.bar.length))
                continue;
            if (topics & GB_INSPECT_OUTPUTS) {
                struct gb_surface_status sst = {};
                if (v->surface)
                    (void)gb_surface_get_status(v->surface, &sst);
                gb_raster_scale resolved_ui =
                    v->surface ? gb_surface_ui_scale(v->surface)
                               : gb_output_resolve_ui_scale(oi, v->config.ui_scale,
                                                            v->config.auto_ui_scale);
                struct gb_inspect_output_entry oe = {
                    .output_name = oname,
                    .description = oi && oi->description ? oi->description : "",
                    .make = oi && oi->make ? oi->make : "",
                    .model = oi && oi->model ? oi->model : "",
                    .config_path = active_reload_path(p),
                    .effective = &v->effective,
                    .ui_scale = gb_scale_factor(resolved_ui),
                    .pixel_width = sst.geometry.pixel_width,
                    .pixel_height = sst.geometry.pixel_height,
                    .attached_buffers = sst.attached_buffers,
                    .commits = sst.commits,
                    .frames = sst.frames,
                    .releases = sst.releases,
                    .configured = sst.configured,
                    .dirty = sst.dirty,
                    .rendering = sst.rendering,
                    .frame_pending = sst.frame_pending,
                    .graphite = v->graphite};
                r = gb_inspect_emit_output(builder, &oe);
                if (r)
                    return r;
            }
            if (topics & GB_INSPECT_FRAMES) {
                r = gb_inspect_emit_frames(builder, oname, v->effective.bar, &v->frame_window);
                if (r)
                    return r;
            }
            if (topics & GB_INSPECT_SEMANTICS) {
                struct gb_presentation_snapshot *snap =
                    v->active_snapshot ? v->active_snapshot : v->latest;
                bool emitted = false;
                if (snap) {
                    uint64_t srev = gb_presentation_semantic_revision(snap);
                    if (!srev)
                        srev = 1;
                    uint64_t scount = gb_presentation_semantic_count(snap);
                    struct gb_semantic_node *snodes =
                        scount ? calloc((size_t)scount, sizeof(*snodes)) : nullptr;
                    if (!scount || snodes) {
                        uint64_t actual = 0;
                        if (!gb_presentation_snapshot_extract_semantics(snap, snodes, scount,
                                                                        &actual)) {
                            r = gb_inspect_emit_semantics(builder, oname, v->effective.bar, srev,
                                                          snodes, (size_t)actual);
                            emitted = true;
                        }
                    }
                    free(snodes);
                    if (!emitted)
                        r = gb_inspect_emit_semantics(builder, oname, v->effective.bar, srev,
                                                      nullptr, 0);
                } else {
                    r = gb_inspect_emit_semantics(builder, oname, v->effective.bar, 0, nullptr, 0);
                }
                if (r)
                    return r;
            }
        }
    }
    return 0;
}
static int close_seats(struct preview *p)
{
    while (p->seats) {
        struct seat_record *sr = p->seats;
        p->seats = sr->next;
        int r = p->dashboard ? gb_dashboard_seat_close(p->dashboard, sr->context) : 0;
        free(sr);
        if (r)
            return r;
    }
    return 0;
}
static int seats_and_clipboard_progress(struct preview *p)
{
    if (!p->dashboard || p->closing)
        return 0;
    int work = 0;
    if (p->input && !p->clipboard_attached) {
        uint64_t clip_epoch = 0;
        int r = gb_epoch_reserve(&p->epochs, 16, &clip_epoch);
        if (r)
            return r;
        r = gb_shell_attach_clipboard(p->shell, p->reactor, clip_epoch);
        if (r)
            return r;
        p->clipboard_attached = true;
        ++work;
    }
    if (p->input) {
        uint64_t rev = gb_shell_seat_revision(p->shell);
        if (rev != p->seat_revision) {
            uint32_t count = 0;
            int r = gb_shell_seats(p->shell, nullptr, 0, &count);
            if (r < 0 && r != -ENOSPC)
                return r;
            struct gb_seat_info *list = count ? calloc(count, sizeof(*list)) : nullptr;
            if (count && !list)
                return -ENOMEM;
            r = gb_shell_seats(p->shell, list, count, &count);
            if (r < 0) {
                free(list);
                return r;
            }
            for (struct seat_record *sr = p->seats; sr; sr = sr->next)
                sr->present = false;
            for (uint32_t i = 0; i < count; ++i) {
                struct seat_record *sr = p->seats;
                while (sr && sr->seat_id != list[i].identity)
                    sr = sr->next;
                if (!sr) {
                    sr = calloc(1, sizeof(*sr));
                    if (!sr) {
                        free(list);
                        return -ENOMEM;
                    }
                    r = gb_dashboard_seat_open(p->dashboard, &sr->context);
                    if (r) {
                        free(sr);
                        free(list);
                        return r;
                    }
                    sr->seat_id = list[i].identity;
                    sr->next = p->seats;
                    p->seats = sr;
                }
                sr->present = true;
            }
            free(list);
            for (struct seat_record **link = &p->seats; *link;) {
                struct seat_record *sr = *link;
                if (!sr->present) {
                    *link = sr->next;
                    r = gb_dashboard_seat_close(p->dashboard, sr->context);
                    free(sr);
                    if (r)
                        return r;
                } else
                    link = &sr->next;
            }
            if (p->seats) {
                for (struct view *v = p->views; v; v = v->next)
                    if (v->present && v->dashboard && !v->popup &&
                        !gb_dashboard_view_seat(v->dashboard)) {
                        r = gb_dashboard_view_set_seat(v->dashboard, p->seats->context);
                        if (r)
                            return r;
                    }
            }
            p->seat_revision = rev;
            ++work;
        }
        uint8_t *clip_bytes = nullptr;
        uint32_t clip_len = 0;
        int cr =
            gb_dashboard_poll_clipboard(p->dashboard, &p->clipboard_stamp, &clip_bytes, &clip_len);
        if (cr < 0)
            return cr;
        if (cr > 0) {
            (void)gb_shell_set_selection(p->shell, 0, clip_bytes, clip_len);
            free(clip_bytes);
            ++work;
        }
    }
    return work;
}
static int progress(struct preview *p)
{
    if (p->closing) {
        gb_wall_close(&p->wallpaper);
        p->starting_wallpaper = false;
        gb_inspect_server_stop(p->inspect);
        gb_input_stop(p->input);
        gb_live_stop(p->live);
        for (struct monitor *m = p->monitors; m; m = m->next) {
            int closed = close_monitor(p, m);
            if (closed)
                return closed;
        }
        int seats_closed = close_seats(p);
        if (seats_closed)
            return seats_closed;
        int stopped = gb_dashboard_stop(p->dashboard);
        if (stopped)
            return stopped;
        gb_image_encoder_stop(p->encoder);
    }
    int work = gb_live_progress(p->live);
    if (work < 0)
        return work;
    int ir = p->inspect ? gb_inspect_server_progress(p->inspect) : 0;
    if (ir < 0)
        return ir;
    work += ir;
    if (p->live && !p->closing) {
        struct gb_text_snapshot *text = gb_live_snapshot(p->live);
        if (text != p->text) {
            gb_text_snapshot_release(p->text);
            p->text = text;
            uint64_t revision = gb_text_snapshot_revision(text);
            for (struct view *v = p->views; v; v = v->next) {
                if (!v->surface || !v->present)
                    continue;
                int invalidated = gb_surface_invalidate(v->surface, revision);
                if (invalidated < 0 && invalidated != -ESHUTDOWN)
                    return invalidated;
            }
        } else
            gb_text_snapshot_release(text);
    }
    int r = pacing_outputs(p);
    if (r < 0)
        return r;
    work += r;
    gb_dashboard_set_config_paths(p->dashboard, active_reload_path(p), candidate_reload_path(p));
    r = gb_dashboard_progress(p->dashboard);
    if (r < 0)
        return r;
    work += r;
    r = seats_and_clipboard_progress(p);
    if (r < 0)
        return r;
    work += r;
    r = gb_keyboards_progress(p->keyboards, 32);
    if (r < 0)
        return r;
    work += r;
    r = gb_input_progress(p->input, 64);
    if (r < 0)
        return r;
    work += r;
    r = renderer_progress(p);
    if (r < 0)
        return r;
    work += r;
    r = gb_graphics_recover_due(p->graphics);
    if (r < 0)
        return r;
    work += r;
    if (p->closing && !p->deadline) {
        r = future(&p->deadline);
        if (r < 0)
            return r;
    }
    if (p->closing && !p->renderer_stopped && p->renderer && !p->render_closed &&
        !gb_graphics_has_views(p->graphics) && !gb_graphics_busy(p->graphics)) {
        r = !p->render_ready || p->pending_view || p->pending_resource
                ? gb_worker_abort(p->renderer, -ECANCELED)
                : gb_worker_shutdown(p->renderer, p->deadline);
        if (r < 0 && r != -EBUSY)
            return r;
        if (!r) {
            p->renderer_stopped = true;
            ++work;
        }
    }
    if (p->closing && !p->shell_stopped) {
        r = gb_shell_stop(p->shell);
        if (r < 0)
            return r;
        p->shell_stopped = true;
        ++work;
    }
    r = gb_shell_progress(p->shell, 32);
    if (r < 0)
        return r;
    work += r;
    r = catalog_progress(p);
    if (r < 0)
        return r;
    work += r;
    r = gb_wall_progress(&p->wallpaper);
    if (r < 0)
        return r;
    work += r;
    int preview_err = 0;
    if (!p->closing && gb_wall_preview_done(&p->wallpaper, &preview_err)) {
        if (preview_err && !p->error)
            p->error = preview_err;
        p->closing = true;
        ++work;
    }
    if (p->starting_wallpaper) {
        r = gb_wall_ready(&p->wallpaper);
        if (r > 0) {
            int committed = gb_wall_commit(&p->wallpaper);
            if (committed)
                r = committed;
        }
        if (r < 0) {
            gb_diag_error("wallpaper startup failed: %s", strerror(-r));
            return r;
        }
        if (r) {
            p->starting_wallpaper = false;
            ++work;
        }
    }
    r = p->starting_wallpaper ? 0 : reload_progress(p);
    if (r < 0)
        return r;
    work += r;
    r = reap_buffers(p);
    if (r < 0)
        return r;
    work += r;
    r = view_progress(p);
    if (r < 0)
        return r;
    work += r;
    r = presentation_progress(p);
    if (r < 0)
        return r;
    work += r;
    work += gb_scene_resources_progress(p->resources, 128);
    r = start_job(p);
    if (r < 0)
        return r;
    work += r;
    uint64_t binding =
        p->pending_view && p->operation == SCENE_BACKDROP ? p->pending_backdrop.revision : 0;
    work += gb_wall_flush_frames(&p->wallpaper, binding);
    r = idle_renderer_progress(p);
    if (r < 0)
        return r;
    work += r;
    r = pacing_probes(p);
    return r < 0 ? r : work + r;
}
static int poll_turn(struct preview *p, bool work)
{
    struct gb_wayland_stats before, after;
    int r = gb_wayland_get_stats(p->connection, &before);
    if (r < 0)
        return r;
    int begin = gb_wayland_begin(p->connection, 64);
    if (begin < 0)
        return begin;
    r = gb_wayland_get_stats(p->connection, &after);
    if (r < 0)
        return r;
    if (after.output_credit > before.output_credit)
        while (p->credit_head) {
            struct view *v = p->credit_head;
            enqueue(v, READY_QUEUE);
            if (v->dashboard) {
                task_add(v, PACE_TASK);
                r = gb_dashboard_view_retry(v->dashboard);
                if (r)
                    return r;
            }
        }
    bool local = work || begin || after.dispatched != before.dispatched ||
                 after.output_credit > before.output_credit;
    uint64_t end = local ? 0
                   : p->closing
                       ? (p->provider_drain_deadline ? p->provider_drain_deadline : p->deadline)
                       : UINT64_MAX;
    uint64_t file_deadline = gb_file_scan_deadline(p->reload.files);
    if (file_deadline < end)
        end = file_deadline;
    uint64_t load_deadline = gb_config_load_deadline(p->reload.load);
    if (load_deadline < end)
        end = load_deadline;
    uint64_t configure_end = configure_deadline(&p->reload.configures);
    if (configure_end < end)
        end = configure_end;
    uint64_t popup_end = configure_deadline(&p->popup_waits);
    if (popup_end < end)
        end = popup_end;
    uint64_t recovery = gb_graphics_retry_deadline(p->graphics);
    if (recovery < end)
        end = recovery;
    uint64_t token_deadline = gb_input_deadline(p->input);
    if (token_deadline < end)
        end = token_deadline;
    r = gb_live_wait_deadline(p->live, end, &end);
    if (!r)
        r = gb_dashboard_wait_deadline(p->dashboard, end, &end);
    end = gb_keyboards_deadline(p->keyboards, end);
    end = gb_shell_deadline(p->shell, end);
    if (r < 0)
        return r;
    struct gb_io_event events[64];
    size_t count;
    r = gb_reactor_poll(p->reactor, events, 64, end, &count);
    for (size_t i = 0; i < count; ++i) {
        int accepted = gb_dashboard_dispatch(p->dashboard, &events[i]);
        if (accepted == -ENOENT)
            accepted = gb_event_dispatch(&events[i]);
        if (!r && accepted < 0)
            r = accepted;
    }
    int finished = gb_wayland_finish(p->connection);
    return r < 0 ? r : finished;
}
static int wallpaper_next(void *owner)
{
    struct preview *p = owner;
    return gb_wall_next(&p->wallpaper);
}

int gb_preview(const struct gb_preview_options *options)
{
    bool want_auto =
        options &&
        (options->auto_renderer ||
         (options->configuration &&
          gb_declarations_runtime(options->configuration)->renderer == GB_RENDERER_AUTO));
    if (!options || !options->buffers || !options->arena_bytes || !options->cache_bytes ||
        ((options->graphite || options->switch_renderer) &&
         (!options->configuration || !options->gpu_bytes)) ||
        (options->configuration && (!options->dashboard || options->live)))
        return -EINVAL;
    struct preview p = {.sink = {accept},
                        .hybrid = options->switch_renderer || want_auto,
                        .auto_renderer = want_auto,
                        .using_graphite = options->graphite || want_auto,
                        .options = options,
                        .configuration = options->configuration,
                        .pending_fd = -1};
    gb_epoch_init(&p.epochs, 10);
    (void)gb_sys_monotonic(&p.started_ns);
    int r = 0;
    if (!options->configuration) {
        uint64_t family_size = strlen(options->family), locale_size = strlen(options->locale);
        uint64_t text_size = options->live ? 0 : strlen(options->text);
        if (family_size + locale_size + text_size + GB_RENDER_HEADER + 15 > 1 << 20)
            return -EMSGSIZE;
        uint32_t family = (uint32_t)family_size;
        uint8_t *families = malloc((size_t)family + 4);
        if (!families)
            return -ENOMEM;
        gb_put_u32(families, family);
        memcpy(families + 4, options->family, family);
        const uint8_t figures[] = {0x6d, 0x75, 0x6e, 0x74, 1, 0, 0, 0}; // tnum=1
        struct gb_text_style style = gb_text_style_default();
        style.size = options->font_size;
        style.foreground = options->foreground;
        style.lines = 1;
        style.families = (struct gb_bytes){families, family + 4};
        style.locale = (struct gb_bytes){(const uint8_t *)options->locale, (uint32_t)locale_size};
        style.features = (struct gb_bytes){figures, sizeof(figures)};
        uint32_t prefix;
        r = gb_text_prefix_size(&style, &prefix);
        if (!r) {
            p.job_size = prefix + (uint32_t)text_size;
            p.job = malloc(p.job_size);
            if (!p.job)
                r = -ENOMEM;
        }
        if (!r)
            r = gb_text_prefix_write(&style, (uint32_t)text_size, p.job, p.job_size, &prefix);
        free_sized(families, (size_t)family + 4);
        if (r) {
            free(p.job);
            return r;
        }
        if (text_size)
            memcpy(p.job + prefix, options->text, (size_t)text_size);
    }
    r = prepare_bars(&p);
    if (r < 0) {
        free(p.bars);
        free(p.job);
        return r;
    }
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    r = gb_reactor_create(&p.reactor, &config, &diagnostic);
    if (r < 0) {
        gb_diag_ring_refusal("runtime reactor", &diagnostic);
        goto early;
    }
    if ((options->origin || options->builtin_default) &&
        (r = gb_bundle_path("gaybar-configure", &p.reload.preparer)))
        goto early;
    r = (options->origin || options->builtin_default) ? gb_signals_open_reload(&p.signals)
                                                      : gb_signals_open(&p.signals);
    if (r < 0)
        goto early;
    r = gb_reactor_source_duplicate(p.reactor, SIGNAL_OWNER, p.signals.fd, &p.signal_source);
    if (r < 0)
        goto early;
    r = gb_reactor_watch(p.reactor, SIGNAL_OWNER, p.signal_source, POLLIN, true, &p,
                         &p.signal_poll);
    if (r < 0)
        goto early;
    struct wl_display *display = wl_display_connect(nullptr);
    if (!display) {
        r = -errno;
        gb_diag_wayland_refusal("cannot connect to WAYLAND_DISPLAY", r);
        goto early;
    }
    r = gb_wayland_attach(&p.connection, p.reactor, WAYLAND_OWNER, display, 65536);
    if (r < 0) {
        wl_display_disconnect(display);
        goto early;
    }
    r = gb_shell_create(&p.shell, p.connection);
    if (r < 0)
        goto early;
    if (p.configuration && gb_declarations_alias_count(p.configuration) > 0)
        gb_shell_request_output_layout(p.shell);
    if (p.configuration)
        p.desired = channels_for(gb_declarations_runtime(p.configuration)->composition_bytes,
                                 options->graphite || p.hybrid);
    uint64_t end;
    if (options->configuration) {
        r = gb_wall_init(&p.wallpaper, p.reactor, p.shell, &p.epochs);
        if (!r)
            gb_wall_set_backdrop_hook(&p.wallpaper, on_wallpaper_backdrop_change, wallpaper_region,
                                      &p);
        if (!r)
            r = gb_dashboard_start(&p.dashboard, p.reactor, options->configuration, &p.epochs,
                                   options->dashboard);
        if (!r)
            gb_dashboard_set_config_paths(p.dashboard, active_reload_path(&p),
                                          candidate_reload_path(&p));
        if (!r) {
            uint64_t inspect_epoch = 0;
            r = gb_epoch_reserve(&p.epochs, 1 + GB_INSPECT_MAX_CLIENTS, &inspect_epoch);
            if (!r) {
                bool explicit_sock = getenv("GAYBAR_CONTROL_SOCKET") != nullptr;
                int sr = gb_inspect_default_socket_path(&p.inspect_socket);
                if (!sr) {
                    struct gb_inspect_source isrc = {p.reactor, &p, inspect_collect,
                                                     inspect_request_reload, wallpaper_next};
                    sr = gb_inspect_server_start(&p.inspect, p.reactor, inspect_epoch,
                                                 p.inspect_socket, &isrc);
                }
                if (sr < 0) {
                    if (explicit_sock)
                        r = sr;
                    else
                        gb_diag_warn("live control socket disabled (%s): %s",
                                     p.inspect_socket ? p.inspect_socket : "control.sock",
                                     strerror(-sr));
                }
            }
        }
        if (r < 0) {
            p.error = r;
            p.closing = true;
        }
    }
    if (!p.closing && gb_declarations_wallpaper(p.configuration).length) {
        r = gb_wall_stage(&p.wallpaper, p.reactor, (struct gb_bytes){},
                          gb_declarations_wallpaper(p.configuration),
                          options->dashboard->modules.config_directory);
        if (r) {
            p.error = r;
            p.closing = true;
        } else
            p.starting_wallpaper = true;
    }
    if (options->live) {
        struct gb_live_options live = {options->cpu_source, options->memory_source,
                                       options->interval_ns, (1 << 20) - p.job_size};
        r = gb_live_start(&p.live, p.reactor, 10, &live);
        if (r < 0) {
            p.error = r;
            p.closing = true;
        }
    }
    if (options->duration_ns) {
        uint64_t now;
        r = gb_sys_monotonic(&now);
        if (r < 0 || ckd_add(&end, now, options->duration_ns)) {
            r = r < 0 ? r : -EOVERFLOW;
            goto early;
        }
        r = gb_reactor_at(p.reactor, DURATION_OWNER, end, &p, &p.duration);
        if (r < 0)
            goto early;
    }
    uint64_t tracy_commits = p.commits;
    for (;;) {
        bool was_closing = p.closing;
        TracyCZoneN(z_progress, "bar_progress", true);
        r = progress(&p);
        TracyCZoneEnd(z_progress);
        if (p.commits != tracy_commits) {
            tracy_commits = p.commits;
            TracyCFrameMark;
        }
        if (r < 0) {
            if (!p.error)
                p.error = r;
            p.closing = true;
            if (!p.deadline) {
                int timed = future(&p.deadline);
                if (timed)
                    fail_command(&p, timed);
            }
        }
        uint32_t req_caps =
            (p.using_graphite
                 ? (GB_SHELL_COMPOSITOR | GB_SHELL_LAYER | GB_SHELL_VIEWPORT | GB_SHELL_FRACTIONAL |
                    GB_SHELL_DMABUF | GB_SHELL_SYNCOBJ | GB_SHELL_PRESENTATION)
                 : GB_SHELL_SOFTWARE) |
            gb_shell_input_requirements(p.shell);
        int capabilities = (!p.configuration ||
                            (p.renderer && !p.retiring_renderer && p.views && !p.reload.staged))
                               ? gb_shell_require(p.shell, req_caps)
                               : 0;
        if (!p.closing && capabilities < 0 && capabilities != -EAGAIN) {
            if (!p.reload.staged && p.auto_renderer && p.using_graphite &&
                p.commits == p.renderer_start_commits) {
                int sw_caps = gb_shell_require(p.shell, GB_SHELL_SOFTWARE |
                                                            gb_shell_input_requirements(p.shell));
                if (sw_caps == 0 || sw_caps == -EAGAIN) {
                    char missing[512];
                    (void)gb_shell_diagnose_missing(p.shell, req_caps, missing, sizeof(missing));
                    int fb = fallback_to_software(&p, missing, capabilities);
                    if (!fb)
                        capabilities = 0;
                    else
                        capabilities = fb;
                }
            }
            if (capabilities < 0 && capabilities != -EAGAIN) {
                if (p.reload.staged)
                    p.reload.error = capabilities;
                else {
                    char missing[512];
                    (void)gb_shell_diagnose_missing(p.shell, req_caps, missing, sizeof(missing));
                    gb_diag_wayland_refusal(
                        missing[0] ? missing : "required Wayland protocol globals unavailable",
                        capabilities);
                    p.error = capabilities;
                    p.closing = true;
                }
            }
        }
        if (p.closing && gb_wall_closed(&p.wallpaper) && !p.reload.load && !p.reload.files &&
            !p.views && !p.reaping && (!p.renderer || p.render_closed) && gb_live_closed(p.live) &&
            gb_inspect_server_closed(p.inspect) && gb_dashboard_closed(p.dashboard) &&
            gb_image_encoder_closed(p.encoder) && gb_input_closed(p.input)) {
            int destroyed = gb_shm_pool_destroy(&p.pool);
            if (!destroyed)
                destroyed = gb_shell_destroy(&p.shell);
            if (!destroyed)
                break;
            if (destroyed != -EBUSY && destroyed != -EAGAIN)
                fail_command(&p, destroyed);
        }
        if (p.deadline) {
            if (!p.views && (!p.renderer || p.render_closed) && gb_live_closed(p.live) &&
                gb_image_encoder_closed(p.encoder) && gb_input_closed(p.input) &&
                !gb_dashboard_closed(p.dashboard)) {
                uint64_t last = gb_dashboard_quiesce_deadline(p.dashboard), drain_end;
                if (last) {
                    if (ckd_add(&drain_end, last, UINT64_C(5000000000)))
                        drain_end = UINT64_MAX - 1;
                    if (drain_end > p.deadline && drain_end > p.provider_drain_deadline)
                        p.provider_drain_deadline = drain_end;
                }
            }
            uint64_t now;
            int clock = gb_sys_monotonic(&now);
            if (clock < 0 ||
                now >= (p.provider_drain_deadline ? p.provider_drain_deadline : p.deadline))
                fail_command(&p, clock < 0 ? clock : -ETIMEDOUT);
        }
        int polled = poll_turn(&p, r > 0 || (!was_closing && p.closing));
        if (polled < 0)
            fail_command(&p, polled);
    }
    r = gb_worker_destroy(&p.renderer);
    if (r < 0)
        fail_command(&p, r);
    r = gb_live_destroy(&p.live);
    if (!r)
        r = gb_inspect_server_destroy(&p.inspect);
    free(p.inspect_socket);
    p.inspect_socket = nullptr;
    if (r < 0)
        fail_command(&p, r);
    struct gb_input_stats input_stats = gb_input_stats(p.input);
    configure_clear(&p.popup_waits);
    struct gb_scene_resource_stats image_stats = all_image_stats(&p);
    r = gb_input_destroy(&p.input);
    if (!r)
        r = gb_keyboards_destroy(&p.keyboards);
    if (!r)
        r = gb_dashboard_destroy(&p.dashboard);
    if (!r)
        r = gb_image_encoder_destroy(&p.encoder);
    if (!r)
        r = gb_scene_resources_destroy(&p.resources);
    if (r < 0)
        fail_command(&p, r);
    r = gb_wayland_stop(p.connection);
    if (r < 0)
        fail_command(&p, r);
    if (p.duration) {
        r = gb_reactor_cancel(p.reactor, DURATION_OWNER, p.duration, &p, &p.duration_cancel);
        if (r < 0)
            fail_command(&p, r);
    }
    if (p.signal_poll) {
        r = gb_reactor_cancel(p.reactor, SIGNAL_OWNER, p.signal_poll, &p, &p.signal_cancel);
        if (r < 0)
            fail_command(&p, r);
    }
    uint64_t final_deadline = 0;
    int final_timed = future(&final_deadline);
    if (final_timed)
        fail_command(&p, final_timed);
    for (;;) {
        r = gb_wayland_destroy(&p.connection);
        if (r < 0 && r != -EBUSY)
            fail_command(&p, r);
        if (!p.connection && !p.duration && !p.duration_cancel && !p.signal_poll &&
            !p.signal_cancel)
            break;
        struct gb_io_event events[32];
        size_t count;
        r = gb_reactor_poll(p.reactor, events, 32, final_deadline, &count);
        if (r < 0)
            fail_command(&p, r);
        for (size_t i = 0; i < count; ++i) {
            r = gb_event_dispatch(&events[i]);
            if (r < 0)
                fail_command(&p, r);
        }
        uint64_t now;
        r = gb_sys_monotonic(&now);
        if (r < 0 || now >= final_deadline)
            fail_command(&p, r < 0 ? r : -ETIMEDOUT);
    }
    r = gb_reactor_source_release(p.reactor, SIGNAL_OWNER, p.signal_source);
    if (r < 0)
        fail_command(&p, r);
    r = gb_signals_close(&p.signals);
    if (r < 0)
        fail_command(&p, r);
    struct gb_graphics_stats graphics_stats = all_graphics_stats(&p);
    r = gb_graphics_destroy(&p.graphics);
    if (r)
        fail_command(&p, r);
    r = gb_pixel_arena_destroy(&p.arena);
    if (r < 0)
        fail_command(&p, r);
    gb_wall_destroy(&p.wallpaper);
    r = gb_reactor_destroy(&p.reactor);
    if (r < 0)
        fail_command(&p, r);
    printf("%s: surfaces=%llu renders=%llu commits=%llu actions=%llu completed=%llu failed=%llu",
           options->configuration ? "run" : "preview", (unsigned long long)p.created,
           (unsigned long long)p.jobs, (unsigned long long)p.commits,
           (unsigned long long)input_stats.submitted, (unsigned long long)input_stats.completed,
           (unsigned long long)input_stats.failed);
    if (input_stats.popups)
        printf(" popup_actions=%llu", (unsigned long long)input_stats.popups);
    if (options->graphite || graphics_stats.imports)
        printf(" gpu_imports=%llu gpu_reuses=%llu gpu_peak_bytes=%llu gpu_evictions=%llu "
               "presented=%llu discarded=%llu unsampled=%llu abandoned=%llu",
               (unsigned long long)graphics_stats.imports,
               (unsigned long long)graphics_stats.reuses, (unsigned long long)graphics_stats.peak,
               (unsigned long long)graphics_stats.evicted,
               (unsigned long long)graphics_stats.presented,
               (unsigned long long)graphics_stats.discarded,
               (unsigned long long)graphics_stats.unsampled,
               (unsigned long long)graphics_stats.abandoned);
    if (graphics_stats.producer_checks || graphics_stats.release_witnesses)
        printf(" producer_checks=%llu release_witnesses=%llu",
               (unsigned long long)graphics_stats.producer_checks,
               (unsigned long long)graphics_stats.release_witnesses);
    if (p.evictions)
        printf(" buffer_evictions=%llu reclaim_turns=%llu", (unsigned long long)p.evictions,
               (unsigned long long)p.reap_turns);
    if (image_stats.loads)
        printf(" pixel_loads=%llu pixel_bytes=%llu pixel_drops=%llu",
               (unsigned long long)image_stats.loads,
               (unsigned long long)image_stats.admitted_bytes,
               (unsigned long long)image_stats.drops);
    putchar('\n');
    free(p.outputs);
    free(p.bars);
    free(p.patch_buf);
    free(p.region_input_buf);
    free(p.region_opaque_buf);
    gb_glob_workspace_destroy(&p.selectors);
    free(p.reload.preparer);
    if (p.has_promoted_origin)
        gb_config_origin_close(&p.promoted_origin);
    free(p.promoted_path);
    if (p.configuration != options->configuration)
        gb_declarations_destroy(&p.configuration);
    free(p.job);
    gb_text_snapshot_release(p.text);
    return p.interrupted ? 128 + p.interrupted
           : p.error     ? p.error
           : !p.commits  ? p.output_failure
                         : 0;
early:
    fail_command(&p, r);
    return r;
}
