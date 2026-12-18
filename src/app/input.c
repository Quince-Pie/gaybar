#include "input.h"
#include "model/action_binding.h"
#include "protocol/key.h"
#include "reactor/syscalls.h"
#include "wayland/shell.h"
#include <errno.h>
#include <float.h>
#include <freebsd/tree.h>
#include <math.h>
#include <stdckdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct input_memory {
    size_t references, used, limit;
};
struct gb_input_snapshot {
    struct input_memory *memory;
    struct gb_presentation_snapshot *presentation;
    struct gb_hit_image *hits;
    uint64_t content, geometry;
    size_t references;
};
struct press {
    RB_ENTRY(press) link;
    struct gb_view_program *program;
    struct gb_popup_ticket *popup_ticket;
    uint64_t device, focus, surface, identity, epoch;
    uint64_t drag_identity, drag_ordinal;
    uint64_t scroll_identity, scroll_ordinal;
    double scroll_max_x, scroll_max_y;
    int32_t start_x, start_y, last_x, last_y;
    uint32_t button, action, scroll_axes;
    bool has_click, capture_drag, touch_scroll, touch_panning;
};
struct scroll_cache_entry {
    uint64_t surface, identity, revision;
    double x, y;
};
struct pointer_hover {
    uint64_t device, surface, hovered_identity, pressed_identity, seq;
    int32_t last_x, last_y;
    uint32_t pressed_count;
    bool inside, primary;
};
struct surface_pointer_state {
    uint64_t surface, hovered, active;
};
struct resize_metrics {
    double width, height;
    uint64_t columns, rows;
};
struct instance {
    RB_ENTRY(instance) link;
    struct instance *next;
    uint64_t identity;
    size_t pending;
    struct job *waiting, *waiting_tail;
    bool ready;
};
struct job {
    uint64_t on_open_popup, close_surface;
    uint32_t action;
    uint32_t extra_bytes;
    bool submitted, synthetic, text_commit, is_resize;
    enum : uint8_t { BUTTON_NONE, BUTTON_POSITION, BUTTON_TOKEN } button_extra;
    union {
        struct {
            struct job *next;
            struct gb_input_snapshot *snapshot;
            struct gb_action_image *prepared;
            struct gb_pointer_event event;
            uint64_t owner, seat, received;
        };
        struct {
            RB_ENTRY(job) link;
            struct gb_scope_action lease;
            struct gb_action_image *image;
            struct instance *instance;
        };
    };
};
RB_HEAD(presses, press);
RB_HEAD(instances, instance);
RB_HEAD(jobs, job);
struct button_position {
    int32_t x, y;
};
struct token_wait {
    struct button_position position;
    struct gb_input *input;
    struct activation_lane *lane;
    struct gb_button_activation *request;
    struct gb_bytes text;
    RB_ENTRY(token_wait) timer;
    uint64_t deadline;
    int error;
    bool timed, ready;
};
struct activation_lane {
    RB_ENTRY(activation_lane) link;
    struct activation_lane *next;
    uint64_t seat, surface, node, epoch;
    const struct gb_view_program *program;
    struct job *first, *last;
    bool ready;
};
RB_HEAD(activation_lanes, activation_lane);
RB_HEAD(token_deadlines, token_wait);
struct gb_input {
    struct input_memory *memory;
    struct gb_shell *shell;
    gb_popup_handler popup;
    void *popup_owner;
    gb_popup_lifecycle_fn popup_lifecycle;
    void *popup_lifecycle_owner;
    gb_scroll_handler scroll;
    void *scroll_owner;
    gb_pointer_state_handler pointer_state;
    void *pointer_state_owner;
    gb_pointer_position_handler pointer_position;
    void *pointer_position_owner;
    struct pointer_hover hover_tracks[16];
    struct surface_pointer_state surface_pointer[16];
    uint64_t hover_seq;
    struct scroll_cache_entry scroll_cache[16];
    unsigned scroll_cache_next;
    bool frame_has_v120[2];
    struct gb_dashboard *dashboard;
    struct gb_action_builder *builder, *close_builder;
    size_t argument_budget;
    struct gb_binding_source *sources;
    size_t source_capacity;
    struct presses presses;
    struct instances instances;
    struct jobs pending;
    struct activation_lanes activation_lanes;
    struct token_deadlines token_deadlines;
    struct token_wait *earliest;
    struct activation_lane *button_ready, *button_tail;
    struct instance *ready, *ready_tail;
    struct job *head, *tail, *building;
    struct gb_pointer_frame *frame;
    struct gb_pointer_cursor cursor;
    uint64_t cancel_device;
    struct gb_input_stats stats;
    unsigned next_lane;
    bool stopping;
};
static int press_order(const struct press *a, const struct press *b)
{
    if (a->device != b->device)
        return (a->device > b->device) - (a->device < b->device);
    return (a->button > b->button) - (a->button < b->button);
}
static int instance_order(const struct instance *a, const struct instance *b)
{
    return (a->identity > b->identity) - (a->identity < b->identity);
}
static int job_order(const struct job *a, const struct job *b)
{
    if (a->lease.handle.epoch != b->lease.handle.epoch)
        return (a->lease.handle.epoch > b->lease.handle.epoch) -
               (a->lease.handle.epoch < b->lease.handle.epoch);
    return (a->lease.handle.operation > b->lease.handle.operation) -
           (a->lease.handle.operation < b->lease.handle.operation);
}
RB_GENERATE_STATIC(presses, press, link, press_order)
RB_GENERATE_STATIC(instances, instance, link, instance_order)
RB_GENERATE_STATIC(jobs, job, link, job_order)
static void memory_release(struct input_memory *m)
{
    if (--m->references)
        return;
    if (m->used != sizeof(*m))
        abort();
    free(m);
}
static void *allocate(struct input_memory *m, size_t size)
{
    if (size > m->limit - m->used) {
        errno = ENOSPC;
        return nullptr;
    }
    void *p = calloc(1, size);
    if (p)
        m->used += size;
    return p;
}
static void release(struct input_memory *m, void *p, size_t size)
{
    if (!p)
        return;
    m->used -= size;
    free(p);
}
void gb_input_snapshot_acquire(void *owner)
{
    struct gb_input_snapshot *s = owner;
    if (s && s->references++ == SIZE_MAX)
        abort();
}
void gb_input_snapshot_release(void *owner)
{
    struct gb_input_snapshot *s = owner;
    if (!s || --s->references)
        return;
    struct input_memory *m = s->memory;
    gb_presentation_snapshot_release(s->presentation);
    gb_hit_image_release(s->hits);
    release(m, s, sizeof(*s));
    memory_release(m);
}
static int snapshot_create(struct input_memory *m, struct gb_presentation_snapshot *presentation,
                           struct gb_hit_image *hits, uint64_t content, uint64_t geometry,
                           struct gb_input_snapshot **out)
{
    if (!presentation || !gb_presentation_input(presentation) || !hits || !out)
        return -EINVAL;
    if (m->references == SIZE_MAX)
        return -EOVERFLOW;
    struct gb_input_snapshot *s = allocate(m, sizeof(*s));
    if (!s)
        return -errno;
    *s = (struct gb_input_snapshot){m, presentation, hits, content, geometry, 1};
    ++m->references;
    gb_presentation_snapshot_acquire(presentation);
    gb_hit_image_acquire(hits);
    *out = s;
    return 0;
}
int gb_input_snapshot_create(struct gb_input *input, struct gb_presentation_snapshot *presentation,
                             struct gb_hit_image *hits, uint64_t content, uint64_t geometry,
                             struct gb_input_snapshot **out)
{
    return !input ? -EINVAL
                  : snapshot_create(input->memory, presentation, hits, content, geometry, out);
}
int gb_input_snapshot_refresh(struct gb_input_snapshot *old, struct gb_presentation_snapshot *next,
                              struct gb_input_snapshot **out)
{
    if (!old || !next ||
        gb_presentation_revision(next) != gb_presentation_revision(old->presentation))
        return -ESTALE;
    return snapshot_create(old->memory, next, old->hits, old->content, old->geometry, out);
}
int gb_input_capture(void *owner, uint64_t content, uint64_t geometry,
                     struct gb_pointer_snapshot *out)
{
    struct gb_input_snapshot *s = *(struct gb_input_snapshot **)owner;
    if (!s) {
        *out = (struct gb_pointer_snapshot){};
        return 0;
    }
    if (s->content != content || s->geometry != geometry)
        return -ESTALE;
    *out = (struct gb_pointer_snapshot){s, gb_input_snapshot_acquire, gb_input_snapshot_release};
    return 0;
}
static void increment(uint64_t *value)
{
    if (*value != UINT64_MAX)
        ++*value;
}
static void failed(struct gb_input *input, uint32_t action, int error)
{
    increment(&input->stats.failed);
    fprintf(stderr, "gaybar: input action %u was not admitted (%d)\n", action, error);
}
void gb_input_popups(struct gb_input *input, gb_popup_handler handler, void *owner)
{
    if (input) {
        input->popup = handler;
        input->popup_owner = owner;
    }
}
void gb_input_popup_lifecycle(struct gb_input *input, gb_popup_lifecycle_fn handler, void *owner)
{
    if (input) {
        input->popup_lifecycle = handler;
        input->popup_lifecycle_owner = owner;
    }
}
void gb_input_scrolls(struct gb_input *input, gb_scroll_handler handler, void *owner)
{
    if (input) {
        input->scroll = handler;
        input->scroll_owner = owner;
    }
}
void gb_input_pointer_states(struct gb_input *input, gb_pointer_state_handler handler, void *owner)
{
    if (input) {
        input->pointer_state = handler;
        input->pointer_state_owner = owner;
    }
}
void gb_input_pointer_positions(struct gb_input *input, gb_pointer_position_handler handler,
                                void *owner)
{
    if (input) {
        input->pointer_position = handler;
        input->pointer_position_owner = owner;
    }
}
static int popup_anchor_target(struct gb_input_snapshot *s, struct gb_popup_launch *launch,
                               struct gb_hit_target *out_box)
{
    if (!s || !launch || !out_box)
        return -ESTALE;
    struct gb_view_snapshot *v = gb_presentation_input(s->presentation);
    if (gb_view_snapshot_program(v) != launch->program)
        return -ESTALE;
    int r = gb_view_snapshot_popup_node(v, launch->identity, &launch->ordinal);
    if (r)
        return r;
    struct gb_view_row row;
    r = gb_view_snapshot_popup_row(v, launch->ordinal, launch->action, &row);
    if (r || row.owner != launch->row.owner || row.id != launch->row.id ||
        row.source != launch->row.source)
        return -ESTALE;
    r = gb_hit_image_target(s->hits, gb_presentation_action_box(s->presentation, launch->ordinal),
                            out_box);
    if (r || out_box->geometry.flags & GB_GEOMETRY_HIDDEN)
        return -ESTALE;
    return 0;
}
static int32_t project_lpx_to_sp120(double v, bool round_up)
{
    if (!isfinite(v) || v <= 0.0)
        return 0;
    double s = v * 120.0;
    if (!isfinite(s) || s >= (double)INT32_MAX)
        return INT32_MAX;
    double near = nearbyint(s);
    double q = fabs(s - near) <= 8.0 * DBL_EPSILON * fmax(1.0, fabs(s))
                   ? near
                   : (round_up ? ceil(s) : floor(s));
    if (q <= 0.0)
        return 0;
    if (q >= (double)INT32_MAX)
        return INT32_MAX;
    return (int32_t)q;
}
static int32_t popup_pointer_point(int32_t fixed, int32_t low, int32_t high)
{
    /* One subpixel inside the live launcher, with 24.8 input converted to sp120. */
    int32_t point = (int32_t)((int64_t)fixed * 120 / 256);
    return point < low ? low : point >= high ? high - 1 : point;
}
int gb_input_popup_anchor(struct gb_input_snapshot *s, struct gb_popup_launch *launch,
                          struct gb_sp120_rect *out)
{
    if (!out)
        return -ESTALE;
    struct gb_hit_target box;
    int r = popup_anchor_target(s, launch, &box);
    if (r)
        return r;
    const struct gb_geometry_box *b = &box.geometry;
    if (!isfinite(b->x) || !isfinite(b->y) || !isfinite(b->width) || !isfinite(b->height) ||
        !isfinite(b->x + b->width) || !isfinite(b->y + b->height))
        return -ESTALE;
    int32_t u0 = project_lpx_to_sp120(b->x, false);
    int32_t v0 = project_lpx_to_sp120(b->y, false);
    int32_t u1 = project_lpx_to_sp120(b->x + b->width, true);
    int32_t v1 = project_lpx_to_sp120(b->y + b->height, true);
    if (u1 <= u0 || v1 <= v0)
        return -ESTALE;
    if ((launch->policy.rules & 15) == GB_POPUP_POINTER) {
        u0 = popup_pointer_point(launch->pointer_x, u0, u1);
        v0 = popup_pointer_point(launch->pointer_y, v0, v1);
        u1 = u0 + 1;
        v1 = v0 + 1;
    }
    *out = (struct gb_sp120_rect){u0, v0, u1, v1};
    return 0;
}
static void release_token_text(struct gb_input *input, struct job *job)
{
    if (job->button_extra == BUTTON_TOKEN) {
        struct token_wait *w = (void *)(job + 1);
        if (w->text.data)
            release(input->memory, (void *)w->text.data, w->text.length);
        w->text = (struct gb_bytes){};
        if (w->request || w->timed)
            abort();
    }
}
static void notify_on_open(struct gb_input *input, struct job *job, int outcome)
{
    uint64_t popup_id = job->on_open_popup;
    if (!popup_id)
        return;
    job->on_open_popup = 0;
    if (input->popup_lifecycle && !input->stopping)
        input->popup_lifecycle(input->popup_lifecycle_owner, popup_id, false, outcome);
}
static void job_release(struct gb_input *input, struct job *job)
{
    notify_on_open(input, job, -1);
    release_token_text(input, job);
    if (job->submitted)
        gb_action_image_release(job->image);
    else {
        gb_action_image_release(job->prepared);
        gb_input_snapshot_release(job->snapshot);
    }
    release(input->memory, job, sizeof(*job) + job->extra_bytes);
}
static void press_release(struct gb_input *input, struct press *press)
{
    RB_REMOVE(presses, &input->presses, press);
    gb_popup_ticket_release(&press->popup_ticket);
    gb_view_program_release(press->program);
    release(input->memory, press, sizeof(*press));
}
static void notify(void *owner, uint64_t instance)
{
    struct gb_input *input = owner;
    struct instance key = {.identity = instance},
                    *record = RB_FIND(instances, &input->instances, &key);
    if (!record || record->ready)
        return;
    record->ready = true;
    if (input->ready_tail)
        input->ready_tail->next = record;
    else
        input->ready = record;
    input->ready_tail = record;
}
int gb_input_create(struct gb_input **out, struct gb_shell *shell, struct gb_dashboard *dashboard,
                    size_t metadata, size_t arguments)
{
    if (!out || !shell || !dashboard)
        return -EINVAL;
    *out = nullptr;
    if (metadata < sizeof(struct input_memory) + sizeof(struct gb_input))
        return -ENOSPC;
    struct input_memory *m = malloc(sizeof(*m));
    struct gb_input *input = calloc(1, sizeof(*input));
    if (!m || !input) {
        free(m);
        free(input);
        return -ENOMEM;
    }
    *m = (struct input_memory){1, sizeof(*m) + sizeof(*input), metadata};
    input->memory = m;
    input->shell = shell;
    input->dashboard = dashboard;
    input->argument_budget = arguments;
    RB_INIT(&input->presses);
    RB_INIT(&input->instances);
    RB_INIT(&input->pending);
    int r = gb_action_builder_create(&input->builder, arguments);
    if (!r)
        r = gb_dashboard_observe_actions(dashboard, notify, input);
    if (r) {
        gb_action_builder_destroy(&input->builder);
        free(input);
        free(m);
        return r;
    }
    *out = input;
    return 0;
}
static int eval_cell_guard(const struct gb_view_snapshot *vs, uint64_t owner,
                           uint32_t carrier_action, uint32_t cell_index, bool negate,
                           bool *out_matched)
{
    *out_matched = false;
    struct gb_decl_action_program prog;
    uint32_t target;
    const uint32_t *slots;
    uint64_t row;
    int r = gb_view_snapshot_action(vs, owner, carrier_action, &prog, &target, &slots, &row);
    if (r)
        return r;
    if (cell_index >= prog.bindings.cell_count)
        return -EINVAL;
    const struct gb_binding_code_cell *cell = &prog.bindings.cells[cell_index];
    if (cell->source >= prog.bindings.source_count)
        return -EINVAL;
    struct gb_binding_source stack_sources[8];
    struct gb_binding_source *srcs = stack_sources;
    if (prog.bindings.source_count > 8) {
        size_t bytes;
        if (ckd_mul(&bytes, prog.bindings.source_count, sizeof(*srcs)))
            return -EOVERFLOW;
        srcs = calloc(1, bytes);
        if (!srcs)
            return -ENOMEM;
    }
    r = gb_view_snapshot_action_sources(vs, owner, carrier_action, srcs,
                                        prog.bindings.source_count);
    struct gb_binding_source src = !r ? srcs[cell->source] : (struct gb_binding_source){};
    if (srcs != stack_sources)
        free(srcs);
    if (r)
        return r;
    bool truthy = false;
    if (src.model && !src.stale) {
        uint32_t row_ord = 0;
        int rr = 0;
        if (cell->flags & GB_BIND_CURRENT_ROW) {
            if (src.current_row_known)
                row_ord = src.current_row;
            else
                rr = gb_model_find_row(src.model, row, &row_ord);
        } else
            rr = gb_model_find_row(src.model, cell->row, &row_ord);
        if (!rr) {
            if (!cell->column_length)
                truthy = true;
            else {
                struct gb_bytes col = {prog.bindings.strings.data + cell->column,
                                       cell->column_length};
                uint32_t col_idx = 0;
                struct gb_model_value val = {};
                if (!gb_model_find_column(src.model, col, &col_idx) &&
                    !gb_model_get(src.model, row_ord, col_idx, &val) && val.present) {
                    switch (val.kind) {
                    case GB_VALUE_BOOL:
                        truthy = val.boolean;
                        break;
                    case GB_VALUE_U64:
                        truthy = val.integer != 0;
                        break;
                    case GB_VALUE_F64:
                        truthy = isfinite(val.real) && val.real != 0.0;
                        break;
                    case GB_VALUE_TEXT:
                        truthy = val.text.length != 0;
                        break;
                    case GB_VALUE_IMAGE:
                        truthy = true;
                        break;
                    }
                }
            }
        }
    }
    *out_matched = negate ? !truthy : truthy;
    return 0;
}
static bool eval_close_popup(const struct gb_view_snapshot *vs, const struct gb_decl_action *decl,
                             uint64_t owner, uint32_t action)
{
    if (decl->action_flags & GB_ACTION_CLOSE_POPUP_ALWAYS)
        return true;
    if (!(decl->action_flags & GB_ACTION_CLOSE_POPUP_CELL))
        return false;
    bool should_close = false;
    if (eval_cell_guard(vs, owner, action, decl->close_cell,
                        (decl->action_flags & GB_ACTION_CLOSE_POPUP_NEGATE) != 0, &should_close))
        return false;
    return should_close;
}
static int eval_candidate_chain(const struct gb_view_snapshot *vs,
                                const struct gb_declarations *decls, bool popups_unsupported,
                                uint64_t owner, uint32_t head, uint32_t *out_action)
{
    for (uint32_t cand = head; cand != GB_SCHEMA_NONE;) {
        const struct gb_decl_action *decl = gb_declarations_action(decls, cand);
        if (!decl)
            return -EINVAL;
        bool is_popup = gb_action_is_popup(decl);
        if (!(is_popup && popups_unsupported)) {
            bool ok = true;
            if (decl->action_flags & GB_ACTION_WHEN_PRESENT) {
                uint32_t carrier = is_popup ? decl->when_ref : cand;
                uint32_t cell = is_popup ? 0u : decl->when_ref;
                int r = eval_cell_guard(vs, owner, carrier, cell,
                                        (decl->action_flags & GB_ACTION_WHEN_NEGATE) != 0, &ok);
                if (r)
                    return r;
            }
            if (ok) {
                *out_action = cand;
                return 1;
            }
        }
        cand = decl->next_candidate;
    }
    return 0;
}
static int match_snapshot(const struct gb_input *input, struct gb_input_snapshot *s, uint64_t node,
                          enum gb_action_trigger trigger, uint32_t code, uint64_t *out_owner,
                          uint32_t *out_action)
{
    struct gb_view_snapshot *vs = gb_presentation_input(s->presentation);
    const struct gb_declarations *decls =
        gb_view_program_declarations(gb_view_snapshot_program(vs));
    const struct gb_view_topology *topo = gb_view_snapshot_topology(vs);
    uint64_t count = gb_view_topology_count(topo);
    const struct gb_view_node *nodes = gb_view_topology_nodes(topo);
    bool popups_unsupported =
        input && input->shell && gb_shell_require(input->shell, GB_SHELL_POPUP) == -ENOTSUP;
    for (uint64_t cur = node;;) {
        uint64_t owner = 0;
        uint32_t head = GB_SCHEMA_NONE;
        int r = gb_view_snapshot_match_action(vs, cur, trigger, code, &owner, &head);
        if (r <= 0)
            return r;
        int cr = eval_candidate_chain(vs, decls, popups_unsupported, owner, head, out_action);
        if (cr < 0)
            return cr;
        if (cr > 0) {
            *out_owner = owner;
            return 1;
        }
        if (code != UINT32_MAX) {
            uint64_t any_owner = 0;
            uint32_t any_head = GB_SCHEMA_NONE;
            int ar = gb_view_snapshot_match_action(vs, owner, trigger, UINT32_MAX, &any_owner,
                                                   &any_head);
            if (ar < 0)
                return ar;
            if (ar > 0 && any_owner == owner && any_head != head) {
                cr = eval_candidate_chain(vs, decls, popups_unsupported, owner, any_head,
                                          out_action);
                if (cr < 0)
                    return cr;
                if (cr > 0) {
                    *out_owner = owner;
                    return 1;
                }
            }
        }
        if (owner >= count || !nodes[owner].parent_distance || nodes[owner].parent_distance > owner)
            return 0;
        cur = owner - nodes[owner].parent_distance;
    }
}
static void queue_owned_job(struct gb_input *input, struct job *job)
{
    job->next = nullptr;
    if (input->tail)
        input->tail->next = job;
    else
        input->head = job;
    input->tail = job;
}
static uint64_t target_epoch(struct gb_input_snapshot *s, uint64_t owner, uint32_t action);
#include "input_activation.h"
static int enqueue_action(struct gb_input *input, struct gb_input_snapshot *s, uint64_t owner,
                          uint32_t action, struct gb_pointer_item item,
                          struct gb_pointer_frame_info info, struct gb_popup_ticket **preset_ticket,
                          uint64_t on_open_popup_id, bool *out_popup_handled)
{
    struct gb_view_snapshot *captured = gb_presentation_input(s->presentation);
    const struct gb_view_program *vp = gb_view_snapshot_program(captured);
    const struct gb_declarations *decls = gb_view_program_declarations(vp);
    const struct gb_decl_action *decl = gb_declarations_action(decls, action);
    int r = 0;
    if (gb_action_is_popup(decl)) {
        struct gb_popup_launch launch = {
            .program = vp,
            .snapshot = s,
            .surface = item.origin->surface,
            .pointer_x = item.event->x,
            .pointer_y = item.event->y,
            .seat = info.seat,
            .identity = gb_view_topology_nodes(gb_view_snapshot_topology(captured))[owner].identity,
            .ordinal = owner,
            .action = action,
            .view = decl->provider & ~GB_ACTION_POPUP,
            .policy = gb_action_popup_policy(decl)};
        struct gb_popup_ticket *ticket = nullptr;
        if (preset_ticket && *preset_ticket) {
            ticket = *preset_ticket;
            *preset_ticket = nullptr;
        }
        r = gb_view_snapshot_popup_row(captured, owner, action, &launch.row);
        if (!r && !ticket)
            r = gb_shell_popup_ticket(input->shell, input->frame, item.origin_index,
                                      item.event_index, &ticket);
        if (!r)
            r = input->popup ? input->popup(input->popup_owner, &launch, &ticket) : -ENOTSUP;
        gb_popup_ticket_release(&ticket);
        if (r < 0)
            failed(input, action, r);
        else {
            increment(&input->stats.popups);
            if (out_popup_handled)
                *out_popup_handled = true;
            if (r > 0 && decl->popup_on_open != GB_SCHEMA_NONE)
                return enqueue_action(input, s, owner, decl->popup_on_open, item, info, nullptr,
                                      launch.opened_view, nullptr);
        }
        return 0;
    }
    bool should_close = eval_close_popup(captured, decl, owner, action);
    size_t extra = 0;
    uint64_t timeout = 0;
    if (item.event->kind == GB_POINTER_BUTTON) {
        struct gb_decl_action_program ap;
        r = gb_declarations_action_program(decls, action, &ap);
        if (r) {
            if (on_open_popup_id && input->popup_lifecycle && !input->stopping)
                input->popup_lifecycle(input->popup_lifecycle_owner, on_open_popup_id, false, -1);
            return r;
        }
        if (ap.events & (1u << GB_EVENT_ACTIVATION_TOKEN)) {
            extra = sizeof(struct token_wait);
            timeout = ap.activation_timeout_ns;
        } else if (ap.events & ((1u << GB_EVENT_SCREEN_X) | (1u << GB_EVENT_SCREEN_Y)))
            extra = sizeof(struct button_position);
        if ((ap.events & ((1u << GB_EVENT_SCREEN_X) | (1u << GB_EVENT_SCREEN_Y))) &&
            !item.screen_position) {
            failed(input, action, -ENODATA);
            if (on_open_popup_id && input->popup_lifecycle && !input->stopping)
                input->popup_lifecycle(input->popup_lifecycle_owner, on_open_popup_id, false, -1);
            return 0;
        }
    }
    struct job *job = allocate(input->memory, sizeof(*job) + extra);
    if (!job) {
        failed(input, action, -errno);
        if (on_open_popup_id && input->popup_lifecycle && !input->stopping)
            input->popup_lifecycle(input->popup_lifecycle_owner, on_open_popup_id, false, -1);
        return 0;
    }
    *job = (struct job){.on_open_popup = on_open_popup_id,
                        .close_surface = should_close && item.origin ? item.origin->surface : 0,
                        .snapshot = s,
                        .event = *item.event,
                        .owner = owner,
                        .seat = info.seat,
                        .received = info.received_ns,
                        .action = action,
                        .extra_bytes = (uint32_t)extra,
                        .button_extra = extra == sizeof(struct token_wait) ? BUTTON_TOKEN
                                        : extra                            ? BUTTON_POSITION
                                                                           : BUTTON_NONE};
    if (extra)
        *(struct button_position *)(void *)(job + 1) =
            (struct button_position){item.screen_x, item.screen_y};
    gb_input_snapshot_acquire(s);
    if (job->button_extra == BUTTON_TOKEN || !RB_EMPTY(&input->activation_lanes)) {
        r = activation_enqueue(input, job, item, timeout);
        if (r < 0) {
            failed(input, action, r);
            job_release(input, job);
            return 0;
        }
        if (r)
            return 0;
    }
    uint64_t close_surf = job->close_surface;
    job->close_surface = 0;
    queue_owned_job(input, job);
    if (close_surf && input->popup_lifecycle && !input->stopping)
        input->popup_lifecycle(input->popup_lifecycle_owner, close_surf, true, -1);
    return 0;
}
static int enqueue_trigger(struct gb_input *input, struct gb_input_snapshot *s, uint64_t node,
                           enum gb_action_trigger trigger, uint32_t code,
                           struct gb_pointer_item item, struct gb_pointer_frame_info info,
                           struct gb_popup_ticket **preset_ticket, bool *out_popup_handled)
{
    uint64_t owner;
    uint32_t action;
    int r = match_snapshot(input, s, node, trigger, code, &owner, &action);
    if (r <= 0)
        return r;
    return enqueue_action(input, s, owner, action, item, info, preset_ticket, 0, out_popup_handled);
}
static int enqueue(struct gb_input *input, struct gb_input_snapshot *s, uint64_t node,
                   enum gb_action_trigger trigger, uint32_t code, struct gb_pointer_item item,
                   struct gb_pointer_frame_info info)
{
    return enqueue_trigger(input, s, node, trigger, code, item, info, nullptr, nullptr);
}
int gb_input_key(void *context, const struct gb_key_event *e, const struct gb_key_result *result)
{
    struct gb_input *input = context;
    if (!input || input->stopping || !e || !result ||
        e->snapshot.acquire != gb_input_snapshot_acquire ||
        e->snapshot.release != gb_input_snapshot_release || !e->snapshot.owner || !e->surface)
        return -ESTALE;
    struct gb_input_snapshot *s = e->snapshot.owner;
    if (s->memory != input->memory)
        return -EXDEV;
    uint32_t action;
    uint64_t owner;
    int r = 0;
    if (e->text_commit) {
        struct gb_text_target target = gb_presentation_text_target(s->presentation, &owner);
        if (!target.epoch)
            return -ESTALE;
        action = target.action;
    } else {
        r = match_snapshot(input, s, 0, GB_TRIGGER_KEY, e->code, &owner, &action);
        if (r < 0)
            return r;
        if (!r) {
            if (e->state == GB_KEY_PRESS &&
                gb_presentation_text_target(s->presentation, &owner).epoch) {
                bool ctrl_v = (result->modifiers & GB_KEY_CTRL) &&
                              !(result->modifiers & (GB_KEY_ALT | GB_KEY_SUPER)) &&
                              (result->keysym == 0x0076 || result->keysym == 0x0056);
                bool shift_ins = (result->modifiers & (GB_KEY_SHIFT | GB_KEY_CTRL | GB_KEY_ALT |
                                                       GB_KEY_SUPER)) == GB_KEY_SHIFT &&
                                 result->keysym == 0xff63;
                if (ctrl_v || shift_ins) {
                    int pr = gb_shell_paste_selection(input->shell, e->seat);
                    return pr < 0 && pr != -ENOTSUP && pr != -ENODATA && pr != -ENOENT ? pr : 1;
                }
            }
            if (e->state == GB_KEY_PRESS && result->keysym == 0xff1b && input->popup_lifecycle) {
                input->popup_lifecycle(input->popup_lifecycle_owner, e->surface, true, -1);
                return 1;
            }
            return 0;
        }
    }
    struct gb_view_snapshot *vs = gb_presentation_input(s->presentation);
    const struct gb_declarations *decls =
        gb_view_program_declarations(gb_view_snapshot_program(vs));
    const struct gb_decl_action *decl = gb_declarations_action(decls, action);
    bool should_close = !e->text_commit && decl && eval_close_popup(vs, decl, owner, action);
    struct gb_decl_action_program arguments;
    r = gb_declarations_action_program(decls, action, &arguments);
    if (r)
        return r;
    uint32_t length = arguments.events & (1u << GB_EVENT_TEXT) ? result->text.length : 0;
    uint32_t extra;
    if (ckd_add(&extra, sizeof(struct gb_key_result), length))
        return -EOVERFLOW;
    struct job *job = allocate(input->memory, sizeof(*job) + extra);
    if (!job) {
        failed(input, action, -errno);
        return -ENOSPC;
    }
    *job = (struct job){.snapshot = s,
                        .owner = owner,
                        .seat = e->seat,
                        .received = e->received_ns,
                        .action = action,
                        .extra_bytes = extra,
                        .synthetic = e->synthetic,
                        .text_commit = e->text_commit,
                        .event = {.code = e->code,
                                  .value = (int32_t)e->state,
                                  .time_ms = e->time_ms,
                                  .serial = e->serial}};
    struct gb_key_result *key = (void *)(job + 1);
    *key = *result;
    key->text.length = length;
    key->text.data = (const uint8_t *)(key + 1);
    if (key->text.length)
        memcpy(key + 1, result->text.data, key->text.length);
    gb_input_snapshot_acquire(job->snapshot);
    queue_owned_job(input, job);
    if (should_close && input->popup_lifecycle)
        input->popup_lifecycle(input->popup_lifecycle_owner, e->surface, true, -1);
    return 1;
}
static uint64_t target_epoch(struct gb_input_snapshot *s, uint64_t owner, uint32_t action)
{
    struct gb_decl_action_program program;
    uint32_t target;
    const uint32_t *sources;
    uint64_t row;
    struct gb_view_snapshot *view = gb_presentation_input(s->presentation);
    if (gb_view_snapshot_action(view, owner, action, &program, &target, &sources, &row))
        return 0;
    if (target == GB_SCHEMA_NONE) {
        struct gb_view_row origin;
        return gb_view_snapshot_popup_row(view, owner, action, &origin) ? 0
               : origin.owner                                           ? origin.owner
                                                                        : UINT64_MAX;
    }
    return gb_view_snapshot_source_owner(view, target);
}
bool gb_input_same_key_target(void *previous, void *current, uint32_t code)
{
    struct gb_input_snapshot *p = previous, *c = current;
    struct gb_view_snapshot *pv = gb_presentation_input(p->presentation),
                            *cv = gb_presentation_input(c->presentation);
    if (gb_view_snapshot_program(pv) != gb_view_snapshot_program(cv))
        return false;
    uint64_t a, b;
    uint32_t i, j;
    if (match_snapshot(nullptr, p, 0, GB_TRIGGER_KEY, code, &a, &i) != 1 ||
        match_snapshot(nullptr, c, 0, GB_TRIGGER_KEY, code, &b, &j) != 1 || i != j ||
        gb_view_topology_nodes(gb_view_snapshot_topology(pv))[a].identity !=
            gb_view_topology_nodes(gb_view_snapshot_topology(cv))[b].identity)
        return false;
    uint64_t epoch = target_epoch(p, a, i);
    return epoch && epoch == target_epoch(c, b, j);
}
struct gb_text_target gb_input_text_target(void *owner)
{
    struct gb_input_snapshot *s = owner;
    return gb_presentation_text_target(s ? s->presentation : nullptr, nullptr);
}
static uint32_t cursor_shape_for_node(const struct gb_input *input, struct gb_input_snapshot *s,
                                      bool hit, uint64_t node)
{
    if (!s || !hit)
        return GB_CURSOR_SHAPE_DEFAULT;
    struct gb_view_snapshot *vs = gb_presentation_input(s->presentation);
    const struct gb_view_topology *topo = gb_view_snapshot_topology(vs);
    uint64_t count = gb_view_topology_count(topo);
    if (node >= count)
        return GB_CURSOR_SHAPE_DEFAULT;
    const struct gb_view_node *nodes = gb_view_topology_nodes(topo);
    const struct gb_declarations *decls =
        gb_view_program_declarations(gb_view_snapshot_program(vs));
    bool ime_node = false;
    for (uint64_t cur = node;;) {
        const struct gb_decl_node *dn =
            gb_declarations_node(decls, gb_view_node_definition(&nodes[cur]));
        if (dn && dn->cursor)
            return dn->cursor;
        if (dn && (dn->flags & (GB_NODE_IME_END | GB_NODE_IME_CELL | GB_NODE_IME_SPACES)))
            ime_node = true;
        if (!nodes[cur].parent_distance || nodes[cur].parent_distance > cur)
            break;
        cur -= nodes[cur].parent_distance;
    }
    uint64_t owner;
    uint32_t action;
    if (ime_node ||
        match_snapshot(input, s, node, GB_TRIGGER_TEXT_COMMIT, UINT32_MAX, &owner, &action) > 0)
        return GB_CURSOR_SHAPE_TEXT;
    static constexpr uint32_t buttons[] = {0x110, 0x111, 0x112};
    for (unsigned i = 0; i < 3; ++i)
        if (match_snapshot(input, s, node, GB_TRIGGER_CLICK, buttons[i], &owner, &action) > 0 ||
            match_snapshot(input, s, node, GB_TRIGGER_PRESS, buttons[i], &owner, &action) > 0 ||
            match_snapshot(input, s, node, GB_TRIGGER_RELEASE, buttons[i], &owner, &action) > 0)
            return GB_CURSOR_SHAPE_POINTER;
    if (match_snapshot(input, s, node, GB_TRIGGER_MOTION, UINT32_MAX, &owner, &action) > 0 ||
        match_snapshot(input, s, node, GB_TRIGGER_WHEEL, 0, &owner, &action) > 0 ||
        match_snapshot(input, s, node, GB_TRIGGER_WHEEL, 1, &owner, &action) > 0 ||
        match_snapshot(input, s, node, GB_TRIGGER_AXIS, 0, &owner, &action) > 0 ||
        match_snapshot(input, s, node, GB_TRIGGER_AXIS, 1, &owner, &action) > 0)
        return GB_CURSOR_SHAPE_POINTER;
    return GB_CURSOR_SHAPE_DEFAULT;
}
static bool find_drag_node(struct gb_input_snapshot *s, const struct gb_pointer_origin *origin,
                           struct press *p, uint64_t *out_node)
{
    if (!s || !origin || !p || !p->capture_drag || p->surface != origin->surface ||
        p->focus != origin->focus)
        return false;
    struct gb_view_snapshot *vs = gb_presentation_input(s->presentation);
    if (gb_view_snapshot_program(vs) != p->program)
        return false;
    const struct gb_view_topology *topo = gb_view_snapshot_topology(vs);
    uint64_t count = gb_view_topology_count(topo);
    const struct gb_view_node *nodes = gb_view_topology_nodes(topo);
    if (p->drag_ordinal < count && nodes[p->drag_ordinal].identity == p->drag_identity) {
        *out_node = p->drag_ordinal;
        return true;
    }
    for (uint64_t i = 0; i < count; ++i)
        if (nodes[i].identity == p->drag_identity) {
            p->drag_ordinal = i;
            *out_node = i;
            return true;
        }
    return false;
}
static bool find_scrollable_ancestor(struct gb_input_snapshot *s, uint64_t start_node,
                                     uint32_t want_axes, uint64_t *out_node,
                                     struct gb_hit_scroll *out_sc)
{
    if (!s || !s->hits || !s->presentation)
        return false;
    struct gb_view_snapshot *vs = gb_presentation_input(s->presentation);
    const struct gb_view_topology *topo = gb_view_snapshot_topology(vs);
    uint64_t count = gb_view_topology_count(topo);
    if (start_node >= count)
        return false;
    const struct gb_view_node *nodes = gb_view_topology_nodes(topo);
    for (uint64_t cur = start_node;;) {
        struct gb_hit_scroll sc = {};
        if (gb_hit_image_source_scroll(s->hits, cur, &sc) == 1 && (sc.axes & want_axes)) {
            *out_node = cur;
            *out_sc = sc;
            return true;
        }
        if (!nodes[cur].parent_distance || nodes[cur].parent_distance > cur)
            break;
        cur -= nodes[cur].parent_distance;
    }
    return false;
}
static void apply_scroll_delta(struct gb_input *input, struct gb_input_snapshot *s,
                               uint64_t surface, uint64_t snode, const struct gb_hit_scroll *sc,
                               double dx, double dy)
{
    if (!input->scroll || !s || !s->presentation)
        return;
    struct gb_view_snapshot *vs = gb_presentation_input(s->presentation);
    const struct gb_view_topology *topo = gb_view_snapshot_topology(vs);
    uint64_t count = gb_view_topology_count(topo);
    if (snode >= count)
        return;
    uint64_t ident = gb_view_topology_nodes(topo)[snode].identity;
    uint64_t rev = gb_presentation_revision(s->presentation);
    double sx = 0.0, sy = 0.0;
    struct scroll_cache_entry *ce = nullptr;
    for (unsigned i = 0; i < 16; ++i) {
        if (input->scroll_cache[i].surface == surface && input->scroll_cache[i].identity == ident &&
            input->scroll_cache[i].revision == rev) {
            ce = &input->scroll_cache[i];
            sx = ce->x;
            sy = ce->y;
            break;
        }
    }
    if (!ce)
        (void)gb_presentation_get_scroll(s->presentation, snode, &sx, &sy);
    double nx = (sc->axes & 1u) ? fmin(sc->max_x, fmax(0.0, sx + dx)) : sx;
    double ny = (sc->axes & 2u) ? fmin(sc->max_y, fmax(0.0, sy + dy)) : sy;
    if (!ce) {
        ce = &input->scroll_cache[input->scroll_cache_next];
        input->scroll_cache_next = (input->scroll_cache_next + 1u) & 15u;
    }
    *ce = (struct scroll_cache_entry){surface, ident, rev, nx, ny};
    if (fabs(nx - sx) >= 1e-6 || fabs(ny - sy) >= 1e-6)
        (void)input->scroll(input->scroll_owner, surface, snode, nx, ny);
}
static struct press *active_drag_press(struct gb_input *input, uint64_t device)
{
    struct press key = {.device = device};
    for (struct press *p = RB_NFIND(presses, &input->presses, &key); p && p->device == device;
         p = RB_NEXT(presses, &input->presses, p))
        if (p->capture_drag)
            return p;
    return nullptr;
}
static uint64_t hit_node_identity(struct gb_input_snapshot *s, int hit, uint64_t node)
{
    if (!s || hit <= 0 || !s->presentation)
        return 0;
    struct gb_view_snapshot *vs = gb_presentation_input(s->presentation);
    if (!vs)
        return 0;
    const struct gb_view_topology *topo = gb_view_snapshot_topology(vs);
    if (node >= gb_view_topology_count(topo))
        return 0;
    return gb_view_topology_nodes(topo)[node].identity;
}
static void sync_surface_pointer_state(struct gb_input *input, uint64_t surface)
{
    if (!input || !surface)
        return;
    uint64_t hovered = 0, hovered_seq = 0;
    uint64_t active = 0, active_seq = 0;
    const struct pointer_hover *point = nullptr;
    for (unsigned i = 0; i < 16; ++i) {
        const struct pointer_hover *t = &input->hover_tracks[i];
        if (t->surface != surface)
            continue;
        /* A held button retains the interaction across motion on another
         * seat. Otherwise use the most recent pointer still inside. */
        if (input->pointer_position && t->inside &&
            (!point || (t->primary != point->primary ? t->primary : t->seq > point->seq)))
            point = t;
        if (t->inside && t->hovered_identity && t->seq >= hovered_seq) {
            hovered = t->hovered_identity;
            hovered_seq = t->seq;
        }
        if (t->pressed_count > 0 && t->pressed_identity && t->seq >= active_seq) {
            active = t->pressed_identity;
            active_seq = t->seq;
        }
    }
    if (input->pointer_position && !input->stopping) {
        struct gb_pointer_position position = {};
        if (point)
            position = (struct gb_pointer_position){point->device, point->last_x, point->last_y,
                                                    point->primary};
        input->pointer_position(input->pointer_position_owner, surface,
                                point ? &position : nullptr);
    }
    struct surface_pointer_state *slot = nullptr, *empty = nullptr;
    for (unsigned i = 0; i < 16; ++i) {
        if (input->surface_pointer[i].surface == surface) {
            slot = &input->surface_pointer[i];
            break;
        }
        if (!empty && !input->surface_pointer[i].surface)
            empty = &input->surface_pointer[i];
    }
    if (!hovered && !active) {
        if (!slot)
            return;
        *slot = (struct surface_pointer_state){};
        if (input->pointer_state && !input->stopping)
            (void)input->pointer_state(input->pointer_state_owner, surface, 0, 0);
        return;
    }
    if (slot && slot->hovered == hovered && slot->active == active)
        return;
    if (!slot)
        slot = empty ? empty : &input->surface_pointer[0];
    *slot = (struct surface_pointer_state){surface, hovered, active};
    if (input->pointer_state && !input->stopping)
        (void)input->pointer_state(input->pointer_state_owner, surface, hovered, active);
}
static struct pointer_hover *hover_track_for_device(struct gb_input *input, uint64_t device)
{
    struct pointer_hover *free_slot = nullptr, *oldest = &input->hover_tracks[0];
    for (unsigned i = 0; i < 16; ++i) {
        struct pointer_hover *t = &input->hover_tracks[i];
        if (t->device == device && (t->device || t->inside || t->pressed_count))
            return t;
        if (!free_slot && !t->inside && !t->pressed_count && !t->surface)
            free_slot = t;
        if (t->seq < oldest->seq)
            oldest = t;
    }
    struct pointer_hover *picked = free_slot ? free_slot : oldest;
    if (picked->surface) {
        uint64_t prev = picked->surface;
        *picked = (struct pointer_hover){};
        sync_surface_pointer_state(input, prev);
    } else
        *picked = (struct pointer_hover){};
    picked->device = device;
    return picked;
}
static void update_pointer_hover(struct gb_input *input, struct gb_pointer_item item,
                                 struct gb_pointer_frame_info info, struct gb_input_snapshot *s,
                                 int hit, uint64_t node)
{
    const struct gb_pointer_event *e = item.event;
    uint64_t new_surface = item.origin ? item.origin->surface : 0;
    struct pointer_hover *t = hover_track_for_device(input, info.device);
    switch (e->kind) {
    case GB_POINTER_ENTER:
    case GB_POINTER_MOTION:
    case GB_POINTER_WARP:
        if (t->surface && t->surface != new_surface) {
            uint64_t prev = t->surface;
            t->surface = 0;
            t->inside = false;
            t->hovered_identity = 0;
            t->pressed_identity = 0;
            t->pressed_count = 0;
            t->primary = false;
            sync_surface_pointer_state(input, prev);
        }
        if (new_surface) {
            t->surface = new_surface;
            t->inside = true;
            t->last_x = e->x;
            t->last_y = e->y;
            t->hovered_identity = hit_node_identity(s, hit, node);
            t->seq = ++input->hover_seq;
            sync_surface_pointer_state(input, new_surface);
        }
        break;
    case GB_POINTER_BUTTON:
        if (e->value) {
            if (t->surface && t->surface != new_surface) {
                uint64_t prev = t->surface;
                t->surface = 0;
                t->inside = false;
                t->hovered_identity = 0;
                t->pressed_identity = 0;
                t->pressed_count = 0;
                t->primary = false;
                sync_surface_pointer_state(input, prev);
            }
            if (new_surface) {
                uint64_t id = hit_node_identity(s, hit, node);
                t->surface = new_surface;
                t->inside = true;
                t->last_x = e->x;
                t->last_y = e->y;
                t->hovered_identity = id;
                if (e->code == 0x110) {
                    /* One optical press per surface. Only a real press
                     * can take it over, never motion or another seat's
                     * release. Semantic grabs remain per device. */
                    for (size_t i = 0;
                         i < sizeof(input->hover_tracks) / sizeof(*input->hover_tracks); ++i)
                        if (input->hover_tracks[i].surface == new_surface)
                            input->hover_tracks[i].primary = false;
                    t->primary = true;
                }
                if (!t->pressed_count)
                    t->pressed_identity = id;
                if (t->pressed_count < UINT32_MAX)
                    ++t->pressed_count;
                t->seq = ++input->hover_seq;
                sync_surface_pointer_state(input, new_surface);
            }
        } else {
            uint64_t surf = new_surface ? new_surface : t->surface;
            if (t->surface && t->surface != surf) {
                uint64_t prev = t->surface;
                *t = (struct pointer_hover){.device = info.device};
                sync_surface_pointer_state(input, prev);
            }
            if (e->code == 0x110)
                t->primary = false;
            if (t->pressed_count)
                --t->pressed_count;
            if (!t->pressed_count)
                t->pressed_identity = 0;
            if (info.axis_source == GB_AXIS_SOURCE_TOUCH) {
                t->primary = false;
                t->inside = false;
                t->hovered_identity = 0;
                t->pressed_count = 0;
                t->pressed_identity = 0;
                t->surface = 0;
            } else if (new_surface) {
                t->surface = new_surface;
                t->last_x = e->x;
                t->last_y = e->y;
                t->hovered_identity = t->inside ? hit_node_identity(s, hit, node) : 0;
            }
            t->seq = ++input->hover_seq;
            if (surf)
                sync_surface_pointer_state(input, surf);
        }
        break;
    case GB_POINTER_LEAVE:
    case GB_POINTER_CANCEL: {
        uint64_t prev = t->surface;
        t->primary = false;
        t->surface = 0;
        t->inside = false;
        t->hovered_identity = 0;
        t->pressed_count = 0;
        t->pressed_identity = 0;
        t->seq = ++input->hover_seq;
        if (prev)
            sync_surface_pointer_state(input, prev);
        if (new_surface && new_surface != prev)
            sync_surface_pointer_state(input, new_surface);
        break;
    }
    default:
        break;
    }
}
void gb_input_refresh_position(struct gb_input *input, uint64_t surface)
{
    if (input && input->pointer_position && !input->stopping)
        sync_surface_pointer_state(input, surface);
}

void gb_input_surface_refreshed(struct gb_input *input, uint64_t surface,
                                struct gb_input_snapshot *s)
{
    if (!input || input->stopping || !surface)
        return;
    if (!s) {
        bool touched = false;
        for (unsigned i = 0; i < 16; ++i) {
            struct pointer_hover *t = &input->hover_tracks[i];
            if (t->surface == surface) {
                t->primary = false;
                t->surface = 0;
                t->inside = false;
                t->hovered_identity = 0;
                t->pressed_count = 0;
                t->pressed_identity = 0;
                touched = true;
            }
        }
        if (touched)
            sync_surface_pointer_state(input, surface);
        for (unsigned i = 0; i < 16; ++i)
            if (input->surface_pointer[i].surface == surface)
                sync_surface_pointer_state(input, surface);
        return;
    }
    bool any = false;
    for (unsigned i = 0; i < 16; ++i) {
        struct pointer_hover *t = &input->hover_tracks[i];
        if (t->surface != surface)
            continue;
        any = true;
        if (t->inside && s->hits) {
            uint64_t node = 0;
            int hit = gb_hit_image_query(s->hits, (double)t->last_x / 256.0,
                                         (double)t->last_y / 256.0, &node);
            if (hit >= 0)
                t->hovered_identity = hit_node_identity(s, hit, node);
        }
        if (t->pressed_count && t->pressed_identity && s->presentation) {
            if (gb_presentation_find_view(s->presentation, t->pressed_identity) == UINT64_MAX)
                t->pressed_identity = 0;
        }
    }
    if (any)
        sync_surface_pointer_state(input, surface);
}
static int event(struct gb_input *input, struct gb_pointer_item item,
                 struct gb_pointer_frame_info info)
{
    const struct gb_pointer_event *e = item.event;
    if (e->kind == GB_POINTER_CANCEL || e->kind == GB_POINTER_LEAVE)
        input->cancel_device = info.device;
    struct press key = {.device = info.device, .button = e->code}, *down = nullptr;
    if (e->kind == GB_POINTER_BUTTON)
        down = RB_FIND(presses, &input->presses, &key);
    struct gb_input_snapshot *s =
        item.origin && item.origin->snapshot.acquire == gb_input_snapshot_acquire &&
                item.origin->snapshot.release == gb_input_snapshot_release
            ? item.origin->snapshot.owner
            : nullptr;
    uint64_t node = 0;
    int hit = s ? gb_hit_image_query(s->hits, (double)e->x / 256, (double)e->y / 256, &node) : 0;
    if (hit < 0)
        return hit;
    update_pointer_hover(input, item, info, s, hit, node);
    if (item.origin &&
        (e->kind == GB_POINTER_ENTER || e->kind == GB_POINTER_MOTION ||
         e->kind == GB_POINTER_WARP || (e->kind == GB_POINTER_BUTTON && !e->value))) {
        struct press *drag =
            e->kind == GB_POINTER_BUTTON ? nullptr : active_drag_press(input, info.device);
        uint64_t cursor_node = node;
        bool cursor_hit = hit > 0;
        if (drag && find_drag_node(s, item.origin, drag, &cursor_node))
            cursor_hit = true;
        uint32_t shape = cursor_shape_for_node(input, s, cursor_hit, cursor_node);
        (void)gb_shell_pointer_cursor(input->shell, input->frame, item.origin_index, shape);
    }
    if (e->kind == GB_POINTER_BUTTON) {
        if (e->value) {
            if (down)
                press_release(input, down);
            if (!hit)
                return 0;
            uint64_t owner = 0, tmp_owner = 0;
            uint32_t action = 0, tmp_action = 0;
            int r = match_snapshot(input, s, node, GB_TRIGGER_CLICK, e->code, &owner, &action);
            if (r < 0)
                return r;
            bool has_click = r > 0;
            bool has_drag = match_snapshot(input, s, node, GB_TRIGGER_MOTION, UINT32_MAX,
                                           &tmp_owner, &tmp_action) > 0 ||
                            match_snapshot(input, s, node, GB_TRIGGER_RELEASE, e->code, &tmp_owner,
                                           &tmp_action) > 0;
            uint64_t scroll_node = 0;
            struct gb_hit_scroll touch_sc = {};
            bool has_touch_scroll = info.axis_source == GB_AXIS_SOURCE_TOUCH && e->code == 0x110 &&
                                    !has_drag && input->scroll != nullptr &&
                                    find_scrollable_ancestor(s, node, 3u, &scroll_node, &touch_sc);
            if (has_click || has_drag || has_touch_scroll) {
                down = allocate(input->memory, sizeof(*down));
                if (!down) {
                    if (has_click || has_drag)
                        failed(input, has_click ? action : tmp_action, -errno);
                } else {
                    struct gb_view_snapshot *view = gb_presentation_input(s->presentation);
                    const struct gb_view_node *nodes =
                        gb_view_topology_nodes(gb_view_snapshot_topology(view));
                    down->program = (struct gb_view_program *)gb_view_snapshot_program(view);
                    gb_view_program_acquire(down->program);
                    down->device = info.device;
                    down->focus = item.origin->focus;
                    down->surface = item.origin->surface;
                    down->button = e->code;
                    down->has_click = has_click;
                    down->capture_drag = has_drag;
                    down->drag_ordinal = node;
                    down->drag_identity = nodes[node].identity;
                    if (has_touch_scroll) {
                        down->touch_scroll = true;
                        down->scroll_ordinal = scroll_node;
                        down->scroll_identity = nodes[scroll_node].identity;
                        down->scroll_max_x = touch_sc.max_x;
                        down->scroll_max_y = touch_sc.max_y;
                        down->scroll_axes = touch_sc.axes;
                        down->start_x = down->last_x = e->x;
                        down->start_y = down->last_y = e->y;
                    }
                    if (has_click) {
                        down->action = action;
                        down->epoch = target_epoch(s, owner, action);
                        down->identity = nodes[owner].identity;
                        const struct gb_declarations *decls =
                            gb_view_program_declarations(down->program);
                        if (gb_action_is_popup(gb_declarations_action(decls, action)))
                            (void)gb_shell_popup_ticket(input->shell, input->frame,
                                                        item.origin_index, item.event_index,
                                                        &down->popup_ticket);
                    }
                    if (RB_INSERT(presses, &input->presses, down))
                        abort();
                }
            }
            bool press_popup = false;
            int pr = enqueue_trigger(input, s, node, GB_TRIGGER_PRESS, e->code, item, info, nullptr,
                                     &press_popup);
            if (press_popup && down) {
                down->has_click = false;
                gb_popup_ticket_release(&down->popup_ticket);
            }
            return pr;
        }
        uint64_t rel_node = node;
        bool has_rel_target = hit > 0;
        if (down && down->capture_drag && find_drag_node(s, item.origin, down, &rel_node))
            has_rel_target = true;
        int r = has_rel_target
                    ? enqueue(input, s, rel_node, GB_TRIGGER_RELEASE, e->code, item, info)
                    : 0;
        if (down) {
            if (down->has_click && hit && down->focus == item.origin->focus &&
                down->surface == item.origin->surface) {
                uint64_t owner;
                uint32_t action;
                int matched =
                    match_snapshot(input, s, node, GB_TRIGGER_CLICK, e->code, &owner, &action);
                struct gb_view_snapshot *view = gb_presentation_input(s->presentation);
                if (matched < 0)
                    r = matched;
                else if (matched && down->program == gb_view_snapshot_program(view) &&
                         down->action == action && down->epoch == target_epoch(s, owner, action) &&
                         down->identity ==
                             gb_view_topology_nodes(gb_view_snapshot_topology(view))[owner]
                                 .identity)
                    r = enqueue_action(input, s, owner, action, item, info, &down->popup_ticket, 0,
                                       nullptr);
            }
            press_release(input, down);
        }
        return r;
    }
    if (e->kind == GB_POINTER_MOTION && info.axis_source == GB_AXIS_SOURCE_TOUCH && s &&
        item.origin) {
        struct press tkey = {.device = info.device, .button = 0x110};
        struct press *tdown = RB_FIND(presses, &input->presses, &tkey);
        if (tdown && tdown->touch_scroll && tdown->surface == item.origin->surface) {
            if (!tdown->touch_panning) {
                double tot_dx = fabs((double)(e->x - tdown->start_x) / 256.0);
                double tot_dy = fabs((double)(e->y - tdown->start_y) / 256.0);
                if (((tdown->scroll_axes & 1u) && tot_dx >= 4.0) ||
                    ((tdown->scroll_axes & 2u) && tot_dy >= 4.0)) {
                    tdown->touch_panning = true;
                    tdown->has_click = false;
                    struct pointer_hover *th = hover_track_for_device(input, info.device);
                    th->hovered_identity = 0;
                    th->pressed_identity = 0;
                    th->inside = false;
                    th->primary = false;
                    sync_surface_pointer_state(input, item.origin->surface);
                }
            }
            if (tdown->touch_panning) {
                struct gb_view_snapshot *vs = gb_presentation_input(s->presentation);
                const struct gb_view_topology *topo = gb_view_snapshot_topology(vs);
                uint64_t count = gb_view_topology_count(topo);
                const struct gb_view_node *nodes = gb_view_topology_nodes(topo);
                uint64_t snode = UINT64_MAX;
                if (tdown->scroll_ordinal < count &&
                    nodes[tdown->scroll_ordinal].identity == tdown->scroll_identity)
                    snode = tdown->scroll_ordinal;
                else {
                    for (uint64_t i = 0; i < count; ++i)
                        if (nodes[i].identity == tdown->scroll_identity) {
                            tdown->scroll_ordinal = snode = i;
                            break;
                        }
                }
                if (snode != UINT64_MAX) {
                    struct gb_hit_scroll sc = {.max_x = tdown->scroll_max_x,
                                               .max_y = tdown->scroll_max_y,
                                               .axes = tdown->scroll_axes};
                    if (gb_hit_image_source_scroll(s->hits, snode, &sc) == 1) {
                        tdown->scroll_max_x = sc.max_x;
                        tdown->scroll_max_y = sc.max_y;
                        tdown->scroll_axes = sc.axes;
                    }
                    double dx = -(double)(e->x - tdown->last_x) / 256.0;
                    double dy = -(double)(e->y - tdown->last_y) / 256.0;
                    tdown->last_x = e->x;
                    tdown->last_y = e->y;
                    apply_scroll_delta(input, s, item.origin->surface, snode, &sc, dx, dy);
                    return 0;
                }
            }
            tdown->last_x = e->x;
            tdown->last_y = e->y;
        }
    }
    if (e->kind == GB_POINTER_MOTION || e->kind == GB_POINTER_WARP) {
        struct press *drag = active_drag_press(input, info.device);
        uint64_t drag_node = 0;
        if (drag && find_drag_node(s, item.origin, drag, &drag_node))
            return enqueue(input, s, drag_node, GB_TRIGGER_MOTION, UINT32_MAX, item, info);
    }
    if (!hit)
        return 0;
    switch (e->kind) {
    case GB_POINTER_ENTER:
        return enqueue(input, s, node, GB_TRIGGER_ENTER, UINT32_MAX, item, info);
    case GB_POINTER_LEAVE:
        return enqueue(input, s, node, GB_TRIGGER_LEAVE, UINT32_MAX, item, info);
    case GB_POINTER_MOTION:
    case GB_POINTER_WARP:
        return enqueue(input, s, node, GB_TRIGGER_MOTION, UINT32_MAX, item, info);
    case GB_POINTER_AXIS:
    case GB_POINTER_VALUE120: {
        if (e->kind == GB_POINTER_AXIS && e->code < 2 && input->frame_has_v120[e->code]) {
            uint64_t wowner = 0;
            uint32_t waction = 0;
            int wmatched =
                match_snapshot(input, s, node, GB_TRIGGER_WHEEL, e->code, &wowner, &waction);
            if (wmatched < 0)
                return wmatched;
            if (wmatched > 0)
                return 0;
        }
        enum gb_action_trigger trig =
            e->kind == GB_POINTER_VALUE120 ? GB_TRIGGER_WHEEL : GB_TRIGGER_AXIS;
        uint64_t owner = 0;
        uint32_t action = 0;
        int matched = match_snapshot(input, s, node, trig, e->code, &owner, &action);
        if (matched < 0)
            return matched;
        if (matched > 0)
            return enqueue_action(input, s, owner, action, item, info, nullptr, 0, nullptr);
        if (!input->scroll || !item.origin || e->code > 1)
            return 0;
        if (e->kind == GB_POINTER_AXIS && input->frame_has_v120[e->code])
            return 0;
        uint32_t want_axis = e->code == 0 ? 2u : 1u;
        uint64_t snode = 0;
        struct gb_hit_scroll sc = {};
        bool horiz_fallback = false;
        bool found = find_scrollable_ancestor(s, node, want_axis, &snode, &sc);
        if (!found && e->code == 0 && e->kind == GB_POINTER_VALUE120) {
            found = find_scrollable_ancestor(s, node, 1u, &snode, &sc);
            horiz_fallback = found;
        }
        if (found) {
            double step = e->kind == GB_POINTER_VALUE120 ? ((double)e->value / 120.0) * 36.0
                                                         : (double)e->value / 256.0;
            double dx = (e->code == 1 || horiz_fallback) ? step : 0.0;
            double dy = (e->code == 0 && !horiz_fallback) ? step : 0.0;
            apply_scroll_delta(input, s, item.origin->surface, snode, &sc, dx, dy);
        }
        return 0;
    }
    default:
        return 0;
    }
}
static void integer(struct gb_action_events *v, unsigned field, uint64_t n)
{
    v->values[field] = (struct gb_action_event_value){n, GB_CONFIG_U64, true};
}
static int real(struct gb_action_events *v, unsigned field, double n)
{
    if (!isfinite(n))
        return -ERANGE;
    v->values[field].kind = GB_CONFIG_F64;
    v->values[field].present = true;
    memcpy(&v->values[field].bits, &n, sizeof(n));
    return 0;
}
static int event_values(struct job *job, uint32_t mask, struct gb_action_events *out)
{
    *out = (struct gb_action_events){};
    if (job->is_resize) {
        const struct resize_metrics *rm = (const void *)(job + 1);
        integer(out, GB_EVENT_RECEIVED_NS, job->received);
        int r = real(out, GB_EVENT_SURFACE_X, 0.0);
        if (!r)
            r = real(out, GB_EVENT_SURFACE_Y, 0.0);
        if (!r)
            r = real(out, GB_EVENT_WIDTH, rm->width);
        if (!r)
            r = real(out, GB_EVENT_HEIGHT, rm->height);
        integer(out, GB_EVENT_COLUMNS, rm->columns);
        integer(out, GB_EVENT_ROWS, rm->rows);
        return r;
    }
    const struct gb_pointer_event *e = &job->event;
    if (job->extra_bytes && !job->button_extra) {
        const struct gb_key_result *key = (const void *)(job + 1);
        integer(out, GB_EVENT_SEAT, job->seat);
        integer(out, GB_EVENT_RECEIVED_NS, job->received);
        if (job->text_commit) {
            out->values[GB_EVENT_TEXT] = (struct gb_action_event_value){0, GB_CONFIG_STRING, true};
            out->text = key->text;
            return 0;
        }
        integer(out, GB_EVENT_TIME_MS, e->time_ms);
        if (!job->synthetic)
            integer(out, GB_EVENT_SERIAL, e->serial);
        integer(out, GB_EVENT_KEYCODE, e->code);
        integer(out, GB_EVENT_STATE, (uint32_t)e->value);
        integer(out, GB_EVENT_KEYSYM, key->keysym);
        integer(out, GB_EVENT_MODIFIERS, key->modifiers);
        integer(out, GB_EVENT_CONSUMED, key->consumed);
        integer(out, GB_EVENT_BASE_CODEPOINT, key->base);
        integer(out, GB_EVENT_COMPOSING, (key->flags & GB_KEY_COMPOSING) != 0);
        out->values[GB_EVENT_TEXT] = (struct gb_action_event_value){0, GB_CONFIG_STRING, true};
        out->text = key->text;
        return 0;
    }
    if (job->button_extra) {
        const struct button_position *position = (const void *)(job + 1);
        out->values[GB_EVENT_SCREEN_X] =
            (struct gb_action_event_value){(uint64_t)(int64_t)position->x, GB_CONFIG_I64, true};
        out->values[GB_EVENT_SCREEN_Y] =
            (struct gb_action_event_value){(uint64_t)(int64_t)position->y, GB_CONFIG_I64, true};
        if (job->button_extra == BUTTON_TOKEN) {
            const struct token_wait *w = (const void *)(job + 1);
            out->text = w->text;
            out->values[GB_EVENT_ACTIVATION_TOKEN] =
                (struct gb_action_event_value){0, GB_CONFIG_STRING, true};
        }
    }
    double x = (double)e->x / 256, y = (double)e->y / 256;
    int r = real(out, GB_EVENT_SURFACE_X, x);
    if (!r)
        r = real(out, GB_EVENT_SURFACE_Y, y);
    if (r)
        return r;
    if (mask & (((1u << (GB_EVENT_NORMALIZED_Y + 1)) - 1) & ~3u)) {
        uint64_t box = gb_presentation_action_box(job->snapshot->presentation, job->owner);
        struct gb_hit_target target;
        r = gb_hit_image_target(job->snapshot->hits, box, &target);
        if (r)
            return r;
        if (!(target.geometry.flags & GB_GEOMETRY_HIDDEN)) {
            const struct gb_geometry_box *g = &target.geometry;
            double local[4] = {(x - g->x) - g->padding[3], (y - g->y) - g->padding[0],
                               fmax(0, g->width - g->padding[1] - g->padding[3]),
                               fmax(0, g->height - g->padding[0] - g->padding[2])};
            for (unsigned i = 0; i < 4; ++i)
                if ((mask & (1u << (GB_EVENT_X + i))) && (r = real(out, GB_EVENT_X + i, local[i])))
                    return r;
            if (local[2] > 0 && (mask & (1u << GB_EVENT_NORMALIZED_X)) &&
                (r = real(out, GB_EVENT_NORMALIZED_X, local[0] / local[2])))
                return r;
            if (local[3] > 0 && (mask & (1u << GB_EVENT_NORMALIZED_Y)) &&
                (r = real(out, GB_EVENT_NORMALIZED_Y, local[1] / local[3])))
                return r;
        }
    }
    integer(out, GB_EVENT_SEAT, job->seat);
    integer(out, GB_EVENT_RECEIVED_NS, job->received);
    if (e->kind == GB_POINTER_BUTTON) {
        integer(out, GB_EVENT_BUTTON, e->code);
        integer(out, GB_EVENT_STATE, (uint64_t)e->value);
    }
    if (e->kind == GB_POINTER_BUTTON || e->kind == GB_POINTER_ENTER || e->kind == GB_POINTER_LEAVE)
        integer(out, GB_EVENT_SERIAL, e->serial);
    if (e->kind == GB_POINTER_BUTTON || e->kind == GB_POINTER_MOTION || e->kind == GB_POINTER_AXIS)
        integer(out, GB_EVENT_TIME_MS, e->time_ms);
    if (e->kind == GB_POINTER_AXIS || e->kind == GB_POINTER_VALUE120) {
        integer(out, GB_EVENT_AXIS, e->code);
        if (e->kind == GB_POINTER_AXIS)
            r = real(out, GB_EVENT_VALUE, (double)e->value / 256);
        else {
            int64_t value = e->value;
            out->values[GB_EVENT_VALUE] =
                (struct gb_action_event_value){.kind = GB_CONFIG_I64, .present = true};
            memcpy(&out->values[GB_EVENT_VALUE].bits, &value, sizeof(value));
        }
    }
    return r;
}
static int admit_or_park_job(struct gb_input *input, struct job *job);
static int start_job(struct gb_input *input)
{
    struct job *job = input->head;
    input->head = job->next;
    if (!input->head)
        input->tail = nullptr;
    job->next = nullptr;
    if (job->prepared)
        return admit_or_park_job(input, job);
    struct gb_view_snapshot *view = gb_presentation_input(job->snapshot->presentation);
    struct gb_decl_action_program program;
    uint32_t target;
    const uint32_t *slots;
    uint64_t row;
    int r = gb_view_snapshot_action(view, job->owner, job->action, &program, &target, &slots, &row);
    size_t bytes = 0;
    if (!r && ckd_mul(&bytes, program.bindings.source_count, sizeof(*input->sources)))
        r = -EOVERFLOW;
    if (!r && bytes > input->source_capacity) {
        if (bytes - input->source_capacity > input->memory->limit - input->memory->used)
            r = -ENOSPC;
        else {
            void *grown = realloc(input->sources, bytes);
            if (!grown)
                r = -ENOMEM;
            else {
                input->memory->used += bytes - input->source_capacity;
                input->sources = grown;
                input->source_capacity = bytes;
            }
        }
    }
    if (!r)
        r = gb_view_snapshot_action_sources(view, job->owner, job->action, input->sources,
                                            program.bindings.source_count);
    struct gb_action_events events;
    if (!r)
        r = event_values(job, program.events, &events);
    struct gb_declarations *d =
        (struct gb_declarations *)gb_view_program_declarations(gb_view_snapshot_program(view));
    const struct gb_decl_action *action = gb_declarations_action(d, job->action);
    const struct gb_decl_provider_plan *plan =
        action ? gb_declarations_provider_plan(d, action->provider) : nullptr;
    uint32_t overhead = GB_PROVIDER_HEADER + GB_PROVIDER_LIMITS_RECORD + GB_RECORD_HEADER;
    if (!r && (!plan || plan->limits.input_bytes <= overhead))
        r = -EMSGSIZE;
    if (!r)
        r = gb_action_builder_begin(input->builder, d, job->action, input->sources,
                                    program.bindings.source_count, program.bindings.requires_row,
                                    row, &events, plan->limits.input_bytes - overhead);
    if (r) {
        failed(input, job->action, r);
        job_release(input, job);
    } else {
        release_token_text(input, job);
        input->building = job;
    }
    return 1;
}
/* The provider borrows the prepared image only upon successful admission.
 * Saturation parks intent at its original instance, in order. A completion
 * on that instance makes a credit available without polling other targets. */
static int admit(struct gb_input *input, struct instance *instance, struct job *job)
{
    struct gb_scope_action lease = {};
    int r = gb_dashboard_action_submit(
        input->dashboard, gb_presentation_input(job->snapshot->presentation), job->owner,
        job->action, gb_action_image_view(job->prepared), &lease);
    if (r)
        return r;
    struct gb_action_image *image = job->prepared;
    gb_input_snapshot_release(job->snapshot);
    job->submitted = true;
    job->lease = lease;
    job->image = image;
    job->instance = instance;
    if (RB_INSERT(jobs, &input->pending, job))
        abort();
    ++instance->pending;
    increment(&input->stats.submitted);
    return 0;
}
static int admit_or_park_job(struct gb_input *input, struct job *job)
{
    int r = 0;
    uint64_t epoch = target_epoch(job->snapshot, job->owner, job->action);
    struct instance key = {.identity = epoch ? epoch - 1 : 0};
    struct instance *instance = epoch ? RB_FIND(instances, &input->instances, &key) : nullptr;
    bool created = false;
    if (!epoch)
        r = -EAGAIN;
    else if (!instance) {
        instance = allocate(input->memory, sizeof(*instance));
        if (!instance)
            r = -errno;
        else {
            instance->identity = key.identity;
            created = true;
            r = 0;
        }
    } else
        r = 0;
    if (!r)
        r = instance->waiting ? -EAGAIN : admit(input, instance, job);
    if (r == -EAGAIN && instance) {
        if (created && RB_INSERT(instances, &input->instances, instance))
            abort();
        job->next = nullptr;
        if (instance->waiting_tail)
            instance->waiting_tail->next = job;
        else
            instance->waiting = job;
        instance->waiting_tail = job;
    } else if (r) {
        if (created)
            release(input->memory, instance, sizeof(*instance));
        failed(input, job->action, r);
        job_release(input, job);
    } else if (created) {
        if (RB_INSERT(instances, &input->instances, instance))
            abort();
    }
    return 1;
}
static int submit_job(struct gb_input *input)
{
    struct job *job = input->building;
    int r = gb_action_builder_progress(input->builder, 64, 65536);
    if (!r)
        return 1;
    if (r < 0) {
        failed(input, job->action, r);
        job_release(input, job);
        input->building = nullptr;
        return 1;
    }
    if (gb_action_builder_take(input->builder, &job->prepared) != 1)
        abort();
    input->building = nullptr;
    return admit_or_park_job(input, job);
}
static int completion(struct gb_input *input)
{
    struct instance *instance = input->ready;
    struct gb_action_handle handle;
    struct gb_action_result result;
    int r = instance->pending
                ? gb_dashboard_action_next(input->dashboard, instance->identity, &handle, &result)
                : 0;
    if (r < 0)
        return r;
    bool keep_ready = false;
    if (r) {
        struct job key = {.lease.handle = handle}, *job = RB_FIND(jobs, &input->pending, &key);
        if (!job || job->instance != instance)
            return -EPROTO;
        r = gb_scopes_action_release(&job->lease);
        if (r)
            return r;
        RB_REMOVE(jobs, &input->pending, job);
        --instance->pending;
        increment(&input->stats.completed);
        if (result.outcome != GB_ACTION_SUCCEEDED) {
            increment(&input->stats.failed);
            fprintf(stderr, "gaybar: input action %u completed with outcome %u (%d)\n", job->action,
                    result.outcome, result.status);
        } else
            notify_on_open(input, job, 0);
        job_release(input, job);
        if (instance->pending)
            keep_ready = true;
    }
    if (instance->waiting) {
        struct job *job = instance->waiting, *next = job->next;
        int admission = input->stopping ? -ESHUTDOWN : admit(input, instance, job);
        if (admission != -EAGAIN) {
            instance->waiting = next;
            if (!next)
                instance->waiting_tail = nullptr;
            if (admission) {
                if (!input->stopping)
                    failed(input, job->action, admission);
                job_release(input, job);
            }
            if (instance->waiting)
                keep_ready = true;
        }
    }
    if (!keep_ready) {
        input->ready = instance->next;
        if (!input->ready)
            input->ready_tail = nullptr;
        instance->next = nullptr;
        instance->ready = false;
        if (!instance->pending && !instance->waiting) {
            RB_REMOVE(instances, &input->instances, instance);
            release(input->memory, instance, sizeof(*instance));
        }
    } else if (instance->next) {
        input->ready = instance->next;
        input->ready_tail->next = instance;
        input->ready_tail = instance;
        instance->next = nullptr;
    }
    return 1;
}
void gb_input_stop(struct gb_input *input)
{
    if (!input || input->stopping)
        return;
    input->stopping = true;
    struct instance *instance;
    RB_FOREACH(instance, instances, &input->instances)
    {
        if (instance->waiting && !instance->ready) {
            instance->ready = true;
            if (input->ready_tail)
                input->ready_tail->next = instance;
            else
                input->ready = instance;
            input->ready_tail = instance;
        }
    }
}
static int pointer_step(struct gb_input *input)
{
    if (input->cancel_device) {
        struct press key = {.device = input->cancel_device};
        struct press *press = RB_NFIND(presses, &input->presses, &key);
        if (press && press->device == input->cancel_device)
            press_release(input, press);
        else
            input->cancel_device = 0;
        return 1;
    }
    if (!input->frame) {
        int r = gb_shell_pointer_next(input->shell, &input->frame);
        if (r <= 0)
            return r;
        gb_pointer_frame_begin(&input->cursor);
        input->frame_has_v120[0] = input->frame_has_v120[1] = false;
        struct gb_pointer_cursor scan = {};
        struct gb_pointer_item sitem;
        gb_pointer_frame_begin(&scan);
        while (gb_pointer_frame_next(input->frame, &scan, &sitem) > 0) {
            if (sitem.event->kind == GB_POINTER_VALUE120 && sitem.event->code < 2)
                input->frame_has_v120[sitem.event->code] = true;
        }
    }
    struct gb_pointer_item item;
    int r = gb_pointer_frame_next(input->frame, &input->cursor, &item);
    if (r < 0)
        return r;
    if (!r) {
        gb_pointer_frame_release(input->frame);
        input->frame = nullptr;
    } else {
        r = event(input, item, gb_pointer_frame_info(input->frame));
        if (r < 0)
            return r;
    }
    return 1;
}
static int input_step(struct gb_input *input)
{
    enum { RESULTS, BUILD, POINTER, BUTTON, LANES };
    for (unsigned tried = 0; tried < LANES; ++tried) {
        unsigned lane = input->next_lane;
        input->next_lane = (lane + 1) % LANES;
        if (lane == RESULTS && input->ready)
            return completion(input);
        if (lane == BUTTON && input->button_ready) {
            button_job(input, input->button_ready);
            return 1;
        }
        if (lane == BUILD) {
            if (input->building)
                return submit_job(input);
            if (input->head)
                return start_job(input);
        }
        if (lane == POINTER) {
            int r = pointer_step(input);
            if (r)
                return r;
        }
    }
    return 0;
}
int gb_input_progress(struct gb_input *input, uint32_t steps)
{
    if (!input)
        return 0;
    if (!steps)
        return -EINVAL;
    uint32_t work = 0;
    if (!input->stopping && input->earliest) {
        uint64_t now;
        int r = gb_sys_monotonic(&now);
        if (r)
            return r;
        while (work < steps && input->earliest && now >= input->earliest->deadline) {
            struct token_wait *w = input->earliest;
            gb_button_activation_cancel(&w->request);
            button_delivered(w, -ETIMEDOUT, nullptr);
            ++work;
        }
    }
    while (work < steps) {
        if (!input->stopping || input->ready) {
            int r = input->stopping ? completion(input) : input_step(input);
            if (r < 0)
                return r;
            if (!r)
                break;
            ++work;
            continue;
        }
        if (input->building) {
            gb_action_builder_cancel(input->builder);
            job_release(input, input->building);
            input->building = nullptr;
        } else if (input->head) {
            struct job *job = input->head;
            input->head = job->next;
            if (!input->head)
                input->tail = nullptr;
            job_release(input, job);
        } else if (!RB_EMPTY(&input->activation_lanes))
            button_job(input, input->button_ready
                                  ? input->button_ready
                                  : RB_MIN(activation_lanes, &input->activation_lanes));
        else if (!RB_EMPTY(&input->presses))
            press_release(input, RB_MIN(presses, &input->presses));
        else if (input->frame) {
            gb_pointer_frame_release(input->frame);
            input->frame = nullptr;
        } else
            break;
        ++work;
    }
    return (int)work;
}
bool gb_input_closed(const struct gb_input *input)
{
    return !input || (input->stopping && !input->head && !input->building && !input->frame &&
                      RB_EMPTY(&input->activation_lanes) && RB_EMPTY(&input->presses) &&
                      RB_EMPTY(&input->pending) && RB_EMPTY(&input->instances));
}
int gb_input_destroy(struct gb_input **out)
{
    if (!out || !*out)
        return out ? 0 : -EINVAL;
    struct gb_input *input = *out;
    if (!gb_input_closed(input))
        return -EBUSY;
    int r = gb_dashboard_observe_actions(input->dashboard, nullptr, nullptr);
    if (r)
        return r;
    gb_action_builder_destroy(&input->close_builder);
    gb_action_builder_destroy(&input->builder);
    struct input_memory *m = input->memory;
    release(m, input->sources, input->source_capacity);
    release(m, input, sizeof(*input));
    memory_release(m);
    *out = nullptr;
    return 0;
}
struct gb_input_stats gb_input_stats(const struct gb_input *input)
{
    return input ? input->stats : (struct gb_input_stats){};
}
int gb_input_snapshot_interactive_rects(const struct gb_input_snapshot *s,
                                        struct gb_sp120_rect **out_rects, uint32_t *out_count)
{
    if (!out_rects || !out_count)
        return -EINVAL;
    *out_rects = nullptr;
    *out_count = 0;
    if (!s)
        return 0;
    struct gb_view_snapshot *vs = gb_presentation_input(s->presentation);
    const struct gb_view_topology *topo = gb_view_snapshot_topology(vs);
    uint64_t count = gb_view_topology_count(topo);
    const struct gb_view_node *nodes = gb_view_topology_nodes(topo);
    const struct gb_declarations *decls =
        gb_view_program_declarations(gb_view_snapshot_program(vs));
    struct gb_sp120_rect *rects = nullptr;
    uint32_t used = 0, cap = 0;
    for (uint64_t i = 0; i < count; ++i) {
        const struct gb_decl_node *dn =
            gb_declarations_node(decls, gb_view_node_definition(&nodes[i]));
        if (!dn)
            continue;
        bool interactive =
            dn->cursor != 0 ||
            (dn->flags & (GB_NODE_IME_END | GB_NODE_IME_CELL | GB_NODE_IME_SPACES)) != 0 ||
            dn->actions != GB_SCHEMA_NONE;
        if (!interactive)
            continue;
        uint64_t box = gb_presentation_action_box(s->presentation, i);
        struct gb_hit_target target;
        if (gb_hit_image_target(s->hits, box, &target) ||
            (target.geometry.flags & GB_GEOMETRY_HIDDEN))
            continue;
        const struct gb_geometry_box *b = &target.geometry;
        if (!isfinite(b->x) || !isfinite(b->y) || !isfinite(b->width) || !isfinite(b->height) ||
            !isfinite(b->x + b->width) || !isfinite(b->y + b->height))
            continue;
        int32_t u0 = project_lpx_to_sp120(b->x, false);
        int32_t v0 = project_lpx_to_sp120(b->y, false);
        int32_t u1 = project_lpx_to_sp120(b->x + b->width, true);
        int32_t v1 = project_lpx_to_sp120(b->y + b->height, true);
        if (u1 <= u0 || v1 <= v0)
            continue;
        if (used == cap) {
            uint32_t next_cap = cap ? cap * 2u : 8u;
            size_t bytes;
            if (next_cap <= cap || ckd_mul(&bytes, next_cap, sizeof(*rects))) {
                free(rects);
                return -EOVERFLOW;
            }
            struct gb_sp120_rect *grown = realloc(rects, bytes);
            if (!grown) {
                free(rects);
                return -ENOMEM;
            }
            rects = grown;
            cap = next_cap;
        }
        rects[used++] = (struct gb_sp120_rect){u0, v0, u1, v1};
    }
    *out_rects = rects;
    *out_count = used;
    return 0;
}
static bool config_positive_f64(const struct gb_config *cfg, uint32_t table, struct gb_bytes key,
                                double *out)
{
    uint32_t child;
    struct gb_config_value val;
    if (gb_config_find(cfg, table, key, &child) || gb_config_get(cfg, child, &val))
        return false;
    double d = 0.0;
    if (val.kind == GB_CONFIG_F64)
        memcpy(&d, &val.bits, sizeof(d));
    else if (val.kind == GB_CONFIG_U64)
        d = (double)val.bits;
    else if (val.kind == GB_CONFIG_I64) {
        int64_t s;
        memcpy(&s, &val.bits, sizeof(s));
        d = (double)s;
    } else
        return false;
    if (!isfinite(d) || d <= 0.0)
        return false;
    *out = d;
    return true;
}
static void widget_cell_metrics(const struct gb_declarations *decls, const struct gb_decl_node *dn,
                                double *out_cell_w, double *out_line_h)
{
    double font_size = 13.0, cell_w = 0.0, line_h = 0.0;
    const struct gb_config *cfg = gb_declarations_input(decls);
    if (cfg && dn && dn->kind == GB_VIEW_PROVIDER && dn->widget.config != GB_SCHEMA_NONE) {
        (void)config_positive_f64(cfg, dn->widget.config, GB_BYTES_LITERAL("font_size"),
                                  &font_size);
        (void)config_positive_f64(cfg, dn->widget.config, GB_BYTES_LITERAL("cell_width"), &cell_w);
        (void)config_positive_f64(cfg, dn->widget.config, GB_BYTES_LITERAL("line_height"), &line_h);
    }
    if (cell_w <= 0.0)
        cell_w = 0.6 * font_size;
    if (line_h <= 0.0)
        line_h = ceil(font_size * 1.38);
    *out_cell_w = cell_w;
    *out_line_h = line_h;
}
int gb_input_resize(struct gb_input *input, struct gb_input_snapshot *s, uint32_t width,
                    uint32_t height)
{
    if (!input || !s)
        return -EINVAL;
    if (input->stopping)
        return -ESHUTDOWN;
    if (s->memory != input->memory)
        return -EXDEV;
    uint64_t now;
    int r = gb_sys_monotonic(&now);
    if (r)
        return r;
    struct gb_view_snapshot *vs = gb_presentation_input(s->presentation);
    const struct gb_view_topology *topo = gb_view_snapshot_topology(vs);
    uint64_t count = gb_view_topology_count(topo);
    const struct gb_view_node *nodes = gb_view_topology_nodes(topo);
    const struct gb_declarations *decls =
        gb_view_program_declarations(gb_view_snapshot_program(vs));
    int enqueued = 0;
    for (uint64_t i = 0; i < count; ++i) {
        const struct gb_decl_node *dn =
            gb_declarations_node(decls, gb_view_node_definition(&nodes[i]));
        if (!dn || dn->actions == GB_SCHEMA_NONE)
            continue;
        uint64_t owner = 0;
        uint32_t action = 0;
        int m = match_snapshot(input, s, i, GB_TRIGGER_RESIZE, UINT32_MAX, &owner, &action);
        if (m < 0)
            return m;
        if (!m || owner != i)
            continue;
        uint64_t metric_node = i;
        const struct gb_decl_node *metric_dn = dn;
        if (metric_dn->kind != GB_VIEW_PROVIDER) {
            for (uint64_t j = i + 1; j < i + gb_view_node_size(&nodes[i]) && j < count; ++j) {
                const struct gb_decl_node *cdn =
                    gb_declarations_node(decls, gb_view_node_definition(&nodes[j]));
                if (cdn && cdn->kind == GB_VIEW_PROVIDER) {
                    metric_node = j;
                    metric_dn = cdn;
                    break;
                }
            }
        }
        double box_w = (double)width, box_h = (double)height;
        uint64_t box = gb_presentation_action_box(s->presentation, metric_node);
        struct gb_hit_target target;
        bool have_box = !gb_hit_image_target(s->hits, box, &target) &&
                        !(target.geometry.flags & GB_GEOMETRY_HIDDEN);
        if (!have_box && metric_node != i) {
            uint64_t owner_box = gb_presentation_action_box(s->presentation, i);
            have_box = !gb_hit_image_target(s->hits, owner_box, &target) &&
                       !(target.geometry.flags & GB_GEOMETRY_HIDDEN);
        }
        if (have_box) {
            const struct gb_geometry_box *g = &target.geometry;
            double cw = fmax(0.0, g->width - g->padding[1] - g->padding[3]);
            double ch = fmax(0.0, g->height - g->padding[0] - g->padding[2]);
            if (cw > 0.0 && ch > 0.0) {
                box_w = cw;
                box_h = ch;
            }
        }
        double cell_w = 7.8, line_h = 18.0;
        widget_cell_metrics(decls, metric_dn, &cell_w, &line_h);
        uint64_t cols = box_w >= cell_w ? (uint64_t)floor(box_w / cell_w) : 1u;
        uint64_t rows = box_h >= line_h ? (uint64_t)floor(box_h / line_h) : 1u;
        struct job *job = allocate(input->memory, sizeof(*job) + sizeof(struct resize_metrics));
        if (!job) {
            failed(input, action, -errno);
            return -ENOSPC;
        }
        *job = (struct job){.snapshot = s,
                            .owner = i,
                            .received = now,
                            .action = action,
                            .extra_bytes = sizeof(struct resize_metrics),
                            .is_resize = true};
        *(struct resize_metrics *)(void *)(job + 1) =
            (struct resize_metrics){.width = box_w, .height = box_h, .columns = cols, .rows = rows};
        gb_input_snapshot_acquire(s);
        queue_owned_job(input, job);
        ++enqueued;
    }
    return enqueued;
}
int gb_input_prepare_close(struct gb_input *input, struct gb_input_snapshot *s, uint64_t owner_node,
                           uint32_t action, struct gb_action_image **out_image)
{
    if (!out_image)
        return -EINVAL;
    *out_image = nullptr;
    if (!input || !s)
        return -EINVAL;
    if (input->stopping)
        return -ESHUTDOWN;
    if (s->memory != input->memory)
        return -EXDEV;
    if (!input->close_builder) {
        int cr = gb_action_builder_create(&input->close_builder, input->argument_budget);
        if (cr)
            return cr;
    } else
        gb_action_builder_cancel(input->close_builder);
    struct gb_view_snapshot *view = gb_presentation_input(s->presentation);
    struct gb_decl_action_program program;
    uint32_t target;
    const uint32_t *slots;
    uint64_t row;
    int r = gb_view_snapshot_action(view, owner_node, action, &program, &target, &slots, &row);
    if (r)
        return r;
    struct gb_binding_source stack_sources[8];
    struct gb_binding_source *srcs = stack_sources;
    if (program.bindings.source_count > 8) {
        size_t bytes;
        if (ckd_mul(&bytes, program.bindings.source_count, sizeof(*srcs)))
            return -EOVERFLOW;
        srcs = calloc(1, bytes);
        if (!srcs)
            return -ENOMEM;
    }
    r = gb_view_snapshot_action_sources(view, owner_node, action, srcs,
                                        program.bindings.source_count);
    struct gb_declarations *d =
        (struct gb_declarations *)gb_view_program_declarations(gb_view_snapshot_program(view));
    const struct gb_decl_action *decl = gb_declarations_action(d, action);
    const struct gb_decl_provider_plan *plan =
        decl ? gb_declarations_provider_plan(d, decl->provider) : nullptr;
    uint32_t overhead = GB_PROVIDER_HEADER + GB_PROVIDER_LIMITS_RECORD + GB_RECORD_HEADER;
    if (!r && (!plan || plan->limits.input_bytes <= overhead))
        r = -EMSGSIZE;
    struct gb_action_events empty_events = {};
    if (!r)
        r = gb_action_builder_begin(input->close_builder, d, action, srcs,
                                    program.bindings.source_count, program.bindings.requires_row,
                                    row, &empty_events, plan->limits.input_bytes - overhead);
    if (srcs != stack_sources)
        free(srcs);
    if (r)
        return r;
    for (;;) {
        r = gb_action_builder_progress(input->close_builder, UINT32_MAX, UINT32_MAX);
        if (r < 0) {
            gb_action_builder_cancel(input->close_builder);
            return r;
        }
        if (r > 0)
            break;
    }
    if (gb_action_builder_take(input->close_builder, out_image) != 1)
        abort();
    return 0;
}
void gb_input_discard_prepared(struct gb_action_image **image)
{
    if (!image || !*image)
        return;
    gb_action_image_release(*image);
    *image = nullptr;
}
void gb_input_submit_prepared(struct gb_input *input, struct gb_input_snapshot *s,
                              uint64_t owner_node, uint32_t action, struct gb_action_image **image)
{
    if (!image || !*image)
        return;
    if (!input || !s || input->stopping || s->memory != input->memory) {
        gb_input_discard_prepared(image);
        return;
    }
    struct job *job = allocate(input->memory, sizeof(*job));
    if (!job) {
        failed(input, action, -errno);
        gb_input_discard_prepared(image);
        return;
    }
    *job = (struct job){.snapshot = s, .prepared = *image, .owner = owner_node, .action = action};
    *image = nullptr;
    gb_input_snapshot_acquire(s);
    queue_owned_job(input, job);
}
int gb_input_popup_open_while(const struct gb_presentation_snapshot *parent_presentation,
                              uint64_t identity, uint32_t popup_action, bool *out_open)
{
    if (!out_open)
        return -EINVAL;
    *out_open = false;
    if (!parent_presentation)
        return -ESTALE;
    const struct gb_view_snapshot *vs = gb_presentation_input(parent_presentation);
    if (!vs)
        return -ESTALE;
    uint64_t ordinal = 0;
    int r = gb_view_snapshot_popup_node(vs, identity, &ordinal);
    if (r)
        return r;
    const struct gb_declarations *decls =
        gb_view_program_declarations(gb_view_snapshot_program(vs));
    const struct gb_decl_action *pdecl = gb_declarations_action(decls, popup_action);
    if (!pdecl || !gb_action_is_popup(pdecl))
        return -EINVAL;
    if (pdecl->popup_open_while == GB_SCHEMA_NONE)
        return 0;
    r = eval_cell_guard(vs, ordinal, pdecl->popup_open_while, 0,
                        (pdecl->action_flags & GB_ACTION_OPEN_WHILE_NEGATE) != 0, out_open);
    return r ? r : 1;
}
int gb_input_popup_ready_when(const struct gb_presentation_snapshot *parent_presentation,
                              uint64_t identity, uint32_t popup_action, bool *out_ready)
{
    if (!out_ready)
        return -EINVAL;
    *out_ready = false;
    if (!parent_presentation)
        return -ESTALE;
    const struct gb_view_snapshot *vs = gb_presentation_input(parent_presentation);
    if (!vs)
        return -ESTALE;
    uint64_t ordinal = 0;
    int r = gb_view_snapshot_popup_node(vs, identity, &ordinal);
    if (r)
        return r;
    const struct gb_declarations *decls =
        gb_view_program_declarations(gb_view_snapshot_program(vs));
    const struct gb_decl_action *pdecl = gb_declarations_action(decls, popup_action);
    if (!pdecl || !gb_action_is_popup(pdecl))
        return -EINVAL;
    if (pdecl->popup_ready_when == GB_SCHEMA_NONE) {
        *out_ready = true;
        return 0;
    }
    r = eval_cell_guard(vs, ordinal, pdecl->popup_ready_when, 0,
                        (pdecl->action_flags & GB_ACTION_READY_WHEN_NEGATE) != 0, out_ready);
    return r ? r : 1;
}
