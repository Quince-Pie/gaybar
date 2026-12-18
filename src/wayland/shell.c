#include "shell.h"
#include "color-management-v1-client.h"
#include "cursor-shape-v1-client.h"
#include "dmabuf.h"
#include "ext-background-effect-v1-client.h"
#include "fractional-scale-v1-client.h"
#include "gaybar-live-glass-v2-client.h"
#include "gpu/color_format.h"
#include "gpu/protocol.h"
#include "keyboard/composition.h"
#include "keyboard/seat.h"
#include "linux-dmabuf-v1-client.h"
#include "linux-drm-syncobj-v1-client.h"
#include "material/panel.h"
#include "presentation-time-client.h"
#include "protocol/material.h"
#include "protocol/material_clip.h"
#include "protocol/utf8.h"
#include "reactor/reactor.h"
#include "reactor/syscalls.h"
#include "render/arena_fd.h"
#include "render/text.h"
#include "tablet-unstable-v2-client.h"
#include "text-input-unstable-v3-client.h"
#include "viewporter-client.h"
#include "wlr-layer-shell-unstable-v1-client.h"
#include "xdg-activation-v1-client.h"
#include "xdg-output-unstable-v1-client.h"
#include "xdg-shell-client.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <stdckdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wayland-client-protocol.h>

static thread_local unsigned char owner_cookie;
enum kind {
    COMPOSITOR,
    LAYER,
    VIEWPORT,
    FRACTIONAL,
    SHM,
    CURSOR,
    TEXT_INPUT,
    DMABUF,
    SYNCOBJ,
    PRESENTATION,
    COLOR,
    ACTIVATION,
    OUTPUT_LAYOUT,
    POPUP_MANAGER,
    TABLET_MANAGER,
    DATA_DEVICE_MANAGER,
    BACKGROUND_EFFECT,
    LIVE_GLASS,
    OUTPUT,
    SEAT,
    KINDS
};
static const struct {
    const char *name;
    uint32_t minimum, maximum;
    const struct wl_interface *interface;
} interfaces[] = {
    {"wl_compositor", 6, 6, &wl_compositor_interface},
    {"zwlr_layer_shell_v1", 4, 5, &zwlr_layer_shell_v1_interface},
    {"wp_viewporter", 1, 1, &wp_viewporter_interface},
    {"wp_fractional_scale_manager_v1", 1, 1, &wp_fractional_scale_manager_v1_interface},
    {"wl_shm", 1, 2, &wl_shm_interface},
    {"wp_cursor_shape_manager_v1", 1, 2, &wp_cursor_shape_manager_v1_interface},
    {"zwp_text_input_manager_v3", 1, 2, &zwp_text_input_manager_v3_interface},
    {"zwp_linux_dmabuf_v1", 4, 6, &zwp_linux_dmabuf_v1_interface},
    {"wp_linux_drm_syncobj_manager_v1", 1, 1, &wp_linux_drm_syncobj_manager_v1_interface},
    {"wp_presentation", 1, 2, &wp_presentation_interface},
    {"wp_color_manager_v1", 1, 3, &wp_color_manager_v1_interface},
    {"xdg_activation_v1", 1, 1, &xdg_activation_v1_interface},
    {"zxdg_output_manager_v1", 3, 3, &zxdg_output_manager_v1_interface},
    {"xdg_wm_base", 3, 7, &xdg_wm_base_interface},
    {"zwp_tablet_manager_v2", 1, 1, &zwp_tablet_manager_v2_interface},
    {"wl_data_device_manager", 3, 3, &wl_data_device_manager_interface},
    {"ext_background_effect_manager_v1", 1, 1, &ext_background_effect_manager_v1_interface},
    {"gaybar_live_glass_manager_v2", 1, 1, &gaybar_live_glass_manager_v2_interface},
    {"wl_output", 4, 4, &wl_output_interface},
    {"wl_seat", 8, 11, &wl_seat_interface}};
struct pointer_memory;
struct pointer_seat;
struct clipboard_manager;
struct glass_parameters {
    uint32_t kind, tint, hover, press, flags, glow, spread;
    wl_fixed_t x, y, spacing;
    int32_t lift;
};
static_assert(sizeof(struct glass_parameters) == 44);
struct popup_glass {
    struct gaybar_live_glass_group_v2 *group;
    uint64_t geometry, revision, ticket;
    double radius;
    uint32_t manager, sent;
    struct glass_parameters parameters;
    bool applied;
};
struct popup_role {
    struct popup_glass glass;
    struct xdg_surface *xdg;
    struct xdg_popup *role;
    struct gb_surface *parent, *sibling, **sibling_link;
    struct pointer_seat *seat;
    struct gb_surface *seat_next, **seat_link;
    struct gb_popup_policy policy;
    struct gb_popup_rect sent, wanted;
    uint32_t token, inflight, sent_width, sent_height;
    int32_t x, y, width, height, committed_x, committed_y;
    bool geometry_seen, repositioned, keyboard_promoted;
};
struct output {
    struct output *next;
    struct gb_shell *shell;
    struct wl_output *proxy;
    struct zxdg_output_v1 *layout;
    uint32_t layout_manager, hint_views;
    struct gb_output_info current, pending;
    uint32_t name, references;
    bool changing, catalog_owned;
};
struct global {
    uint32_t name, version;
    enum kind kind;
};
struct manager {
    void *proxy;
    uint32_t name, version;
};
struct color_description {
    struct gb_shell *shell;
    enum gb_color_encoding encoding;
    struct wp_image_description_v1 *proxy;
    uint64_t identity;
    unsigned tried;
    bool failed;
};
struct color_catalog {
    uint64_t intents, features, transfers, primaries;
    struct color_description descriptions[GB_COLOR_ENCODINGS];
    unsigned policies;
    bool done, retry;
};
struct gb_shell {
    const void *owner;
    struct gb_wayland *connection;
    struct wl_registry *registry;
    struct wl_callback *bootstrap;
    struct global *globals;
    uint32_t count, capacity, active_outputs, pools;
    struct manager managers[OUTPUT];
    struct color_catalog colors;
    struct output *outputs;
    struct gb_surface *surfaces;
    struct gb_surface *control_head, *control_tail;
    struct pointer_memory *input;
    struct clipboard_manager *clipboard;
    struct gb_button_activation *activation_live, *activation_head, *activation_tail;
    struct gb_keyboards *keyboards;
    struct gb_composition_pool *composition_pool;
    uint64_t text_views, composition_wait_revision;
    uint64_t keyboard_views, cursor_views;
    uint64_t keyboard_wait_revision;
    uint64_t next_output, next_surface, catalog_revision;
    int error;
    uint32_t presentation_clock;
    bool enumerated, stopping, gpu_requested, presentation_requested, clock_known;
    bool activation_requested, layout_requested, all_outputs_layout;
    bool popups_requested;
    uint64_t popup_roles;
    uint32_t *pings;
    size_t ping_first, ping_count, ping_capacity;
};
struct region_box {
    int32_t x0, y0, x1, y1;
};
struct surface_region {
    struct region_box *desired, *committed;
    uint32_t desired_count, desired_cap;
    uint32_t committed_count, committed_cap;
    bool set, committed_is_region, pending_standalone;
};
struct surface_blur {
    struct ext_background_effect_surface_v1 *effect;
    struct wl_region *region;
    struct wm_panel_plan plan;
    struct gb_glass_lift lift;
    enum gb_material_kind kind;
    uint64_t geometry, revision, ticket;
    uint32_t manager, pane;
    int32_t row, col;
    bool enabled, interactive, complete, clear_pending, plan_valid;
};
struct gb_surface {
    struct popup_role *popup;
    struct gb_surface *popup_children;
    enum gb_color_policy color_policy;
    struct wp_color_management_surface_v1 *color;
    uint32_t color_encodings, color_intent, applied_encoding;
    struct gb_surface *next;
    struct gb_surface *control_next;
    struct gb_shell *shell;
    struct output *output;
    struct wl_surface *proxy;
    struct surface_blur blur;
    struct zwlr_layer_surface_v1 *layer;
    struct wp_viewport *viewport;
    struct wp_fractional_scale_v1 *fractional;
    struct wl_callback *frame_callback;
    struct wp_presentation_feedback *sw_feedback;
    struct gb_surface_presentation last_presentation;
    struct gb_dmabuf_import *render_import;
    struct gb_surface_buffer *render_buffer;
    struct gb_dmabuf_view *dmabuf;
    struct gb_surface_status status;
    struct gb_frame job;
    struct gb_pointer_source pointer_source;
    struct ime_seat *ime_focus;
    struct gb_cursor_rect caret;
    struct gb_text_target caret_target;
    uint64_t ime_generation;
    uint64_t identity, committed_geometry, next_ticket;
    gb_raster_scale raster_scale, ui_scale;
    uint32_t compositor_scale, wl_width, wl_height;
    int32_t source_width, source_height, committed_source_width, committed_source_height;
    uint32_t destination_width, destination_height;
    uint32_t anchors;
    int32_t margins[4], base_margins[4];
    int32_t configured_exclusive_zone, sent_exclusive_zone;
    struct surface_region input_region, opaque_region;
    uint64_t reveal_ns, hide_ns, autohide_deadline;
    uint8_t auto_exclusive_mode, input_region_mode, edge, autohide_state;
    uint8_t configured_keyboard_mode, sent_keyboard_mode;
    bool screen_hints, autohide_enabled, layer_state_dirty, has_presentation;
    uint32_t preferred_width, preferred_height, serial, buffers, popup_keyboard_children;
    bool ack_pending, control_queued, notifying, keyboard_input, requires_cursor, text_input;
    void (*notify)(void *, unsigned);
    void *notify_context;
};
struct gb_surface_buffer {
    struct gb_surface *surface;
    struct gb_shm_pool *pool;
    struct wl_buffer *proxy;
    uint32_t width, height;
    bool busy, rendering;
};
struct gb_shm_pool {
    struct gb_shell *shell;
    struct wl_shm_pool *proxy;
    uint32_t size, buffers;
};
static int owned(const struct gb_shell *s)
{
    return !s ? -EINVAL : s->owner == &owner_cookie ? 0 : -EXDEV;
}
static int credit(struct gb_shell *s, uint32_t bytes)
{
    return gb_wayland_reserve_output(s->connection, bytes);
}
static void changed(struct gb_surface *v, unsigned flags);
#include "color_private.h"
enum { AUTOHIDE_SHOWN = 0, AUTOHIDE_HIDE_WAIT = 1, AUTOHIDE_HIDDEN = 2, AUTOHIDE_REVEAL_WAIT = 3 };
enum region_wire_op : uint8_t { REGION_WIRE_NONE = 0, REGION_WIRE_NULL = 1, REGION_WIRE_SET = 2 };
struct prepared_regions {
    enum region_wire_op input_op, opaque_op;
    struct wl_region *input_reg, *opaque_reg;
};
static uint32_t sat_add_u32(uint32_t a, uint32_t b)
{
    uint32_t sum;
    return ckd_add(&sum, a, b) ? UINT32_MAX : sum;
}
/* Exact single-step fixed-point scaling (denom = 120 for logical px, 14400 for sp120)
 * under ui_scale with Euclidean floor (round_up = false) or ceil (round_up = true). */
static int32_t scale_fixed_to_i32_checked(int64_t val, int64_t denom, gb_raster_scale ui_scale,
                                          bool round_up, bool *overflow)
{
    if (!val)
        return 0;
    bool neg = val < 0;
    bool away = round_up == !neg;
    __uint128_t aval = neg ? (-(__uint128_t)val) : (__uint128_t)val;
    __uint128_t mag = 0;
    if (!(ui_scale & gb_scale_tag)) {
        uint64_t s = ui_scale ? (uint64_t)ui_scale : 120u;
        uint64_t d = (uint64_t)denom;
        __uint128_t prod = aval * (__uint128_t)s;
        mag = away ? (prod + (d - 1u)) / d : prod / d;
    } else {
        uint64_t bits = ui_scale ^ gb_scale_tag;
        unsigned exp_bits = (unsigned)((bits >> 52) & 0x7ffu);
        uint64_t mant = bits & UINT64_C(0x000fffffffffffff);
        int exp = exp_bits ? ((int)exp_bits - 1023 - 52) : (-1022 - 52);
        if (exp_bits)
            mant |= UINT64_C(1) << 52;
        uint64_t base_div = (uint64_t)(denom / 120);
        __uint128_t prod = aval * (__uint128_t)mant;
        if (exp >= 0) {
            if (exp >= 42) {
                if (overflow)
                    *overflow = true;
                return neg ? INT32_MIN : INT32_MAX;
            }
            prod <<= (unsigned)exp;
            mag = away ? (prod + (base_div - 1u)) / base_div : prod / base_div;
        } else {
            unsigned sh = (unsigned)(-exp);
            if (sh >= 90u) {
                mag = away ? 1u : 0u;
            } else {
                __uint128_t mask = ((__uint128_t)1 << sh) - 1u;
                __uint128_t q_b = away ? ((prod + mask) >> sh) : (prod >> sh);
                mag = away ? (q_b + (base_div - 1u)) / base_div : q_b / base_div;
            }
        }
    }
    if (!neg) {
        if (mag > (uint64_t)INT32_MAX) {
            if (overflow)
                *overflow = true;
            return INT32_MAX;
        }
        return (int32_t)mag;
    }
    if (mag > (uint64_t)INT32_MAX + 1u) {
        if (overflow)
            *overflow = true;
        return INT32_MIN;
    }
    return mag == (uint64_t)INT32_MAX + 1u ? INT32_MIN : -(int32_t)mag;
}
static int32_t scale_fixed_to_i32(int64_t val, int64_t denom, gb_raster_scale ui_scale,
                                  bool round_up)
{
    return scale_fixed_to_i32_checked(val, denom, ui_scale, round_up, nullptr);
}
static bool surface_hidden(const struct gb_surface *v)
{
    return !v->popup && v->autohide_enabled && v->autohide_state == AUTOHIDE_HIDDEN;
}
static bool clamp_region_box(struct region_box b, uint32_t wl_w, uint32_t wl_h,
                             struct region_box *out)
{
    int32_t max_w = wl_w > (uint32_t)INT32_MAX ? INT32_MAX : (int32_t)wl_w;
    int32_t max_h = wl_h > (uint32_t)INT32_MAX ? INT32_MAX : (int32_t)wl_h;
    int32_t x0 = b.x0 < 0 ? 0 : b.x0;
    int32_t y0 = b.y0 < 0 ? 0 : b.y0;
    int32_t x1 = b.x1 > max_w ? max_w : b.x1;
    int32_t y1 = b.y1 > max_h ? max_h : b.y1;
    if (x1 <= x0 || y1 <= y0)
        return false;
    *out = (struct region_box){x0, y0, x1, y1};
    return true;
}
static enum region_wire_op region_plan(const struct surface_region *r, bool active, bool force_null,
                                       bool empty_is_null, uint32_t wl_w, uint32_t wl_h,
                                       uint32_t *out_count)
{
    if (out_count)
        *out_count = 0;
    if (!active)
        return REGION_WIRE_NONE;
    if (force_null)
        return r->committed_is_region ? REGION_WIRE_NULL : REGION_WIRE_NONE;
    uint32_t eff = 0;
    bool same = r->committed_is_region;
    for (uint32_t i = 0; i < r->desired_count; ++i) {
        struct region_box box;
        if (!clamp_region_box(r->desired[i], wl_w, wl_h, &box))
            continue;
        if (same &&
            (eff >= r->committed_count || memcmp(&r->committed[eff], &box, sizeof(box)) != 0))
            same = false;
        ++eff;
    }
    if (empty_is_null && eff == 0)
        return r->committed_is_region ? REGION_WIRE_NULL : REGION_WIRE_NONE;
    if (same && eff == r->committed_count)
        return REGION_WIRE_NONE;
    if (out_count)
        *out_count = eff;
    return REGION_WIRE_SET;
}
static enum region_wire_op surface_input_plan(const struct gb_surface *v, uint32_t *out_count)
{
    bool hidden = surface_hidden(v);
    bool active = !v->popup && v->input_region_mode == 3 && (v->input_region.set || hidden);
    return region_plan(&v->input_region, active, hidden, false, v->wl_width, v->wl_height,
                       out_count);
}
static enum region_wire_op surface_opaque_plan(const struct gb_surface *v, uint32_t *out_count)
{
    bool hidden = surface_hidden(v);
    bool active = v->opaque_region.set || v->opaque_region.committed_is_region;
    return region_plan(&v->opaque_region, active, hidden, true, v->wl_width, v->wl_height,
                       out_count);
}
static uint32_t region_wire_bytes(enum region_wire_op op, uint32_t count)
{
    if (op == REGION_WIRE_NONE)
        return 0u;
    if (op == REGION_WIRE_NULL)
        return 12u;
    uint32_t rects_bytes;
    if (ckd_mul(&rects_bytes, count, 24u))
        return UINT32_MAX;
    return sat_add_u32(32u, rects_bytes);
}
static uint8_t desired_layer_keyboard_mode(const struct gb_surface *v)
{
    if (v->configured_keyboard_mode)
        return v->configured_keyboard_mode;
    return v->popup_keyboard_children ? 2u : 0u;
}
static uint32_t layer_state_bytes(const struct gb_surface *v)
{
    uint32_t bytes = (!v->popup && v->layer_state_dirty) ? 48u : 0u;
    uint32_t in_n = 0, op_n = 0;
    enum region_wire_op in_op = surface_input_plan(v, &in_n);
    enum region_wire_op op_op = surface_opaque_plan(v, &op_n);
    bytes = sat_add_u32(bytes, region_wire_bytes(in_op, in_n));
    bytes = sat_add_u32(bytes, region_wire_bytes(op_op, op_n));
    return bytes;
}
static int ui_scale_u32(gb_raster_scale ui, uint32_t design, uint32_t *out)
{
    if (!design) {
        *out = 0;
        return 0;
    }
    if (!ui || ui == 120u) {
        if (design > INT32_MAX)
            return -ERANGE;
        *out = design;
        return 0;
    }
    double scaled = (double)design * gb_scale_factor(ui);
    if (!isfinite(scaled) || scaled >= (double)INT32_MAX + 0.5)
        return -ERANGE;
    *out = scaled < 1.0 ? 1u : (uint32_t)(scaled + 0.5);
    return 0;
}
static int ui_scale_i32(gb_raster_scale ui, int32_t design, int32_t *out)
{
    if (!design || !ui || ui == 120u) {
        *out = design;
        return 0;
    }
    double scaled = (double)design * gb_scale_factor(ui);
    if (!isfinite(scaled) || scaled <= (double)INT32_MIN - 0.5 || scaled >= (double)INT32_MAX + 0.5)
        return -ERANGE;
    *out = (int32_t)(scaled + (scaled < 0 ? -0.5 : 0.5));
    return 0;
}
gb_raster_scale gb_output_resolve_ui_scale(const struct gb_output_info *o, gb_raster_scale policy,
                                           bool auto_ui)
{
    if (policy)
        return gb_scale_canonical(policy) ? policy : 120u;
    if (!auto_ui || !o || o->physical_width < 120 || o->physical_height < 70 ||
        o->physical_width > 1200 || o->physical_height > 1200 || o->mode_width <= 0 ||
        o->mode_height <= 0)
        return 120u;
    if (o->physical_width == 160 && (o->physical_height == 90 || o->physical_height == 100) &&
        o->mode_width >= 1920)
        return 120u;
    double in_w = (double)o->physical_width / 25.4;
    double in_h = (double)o->physical_height / 25.4;
    double native_ppi = sqrt(((double)o->mode_width / in_w) * ((double)o->mode_height / in_h));
    double comp = o->scale > 0 ? (double)o->scale : 1.0;
    if (o->logical_size && o->logical_width > 0 && o->logical_height > 0) {
        double mode_area = (double)o->mode_width * (double)o->mode_height;
        double logical_area = (double)o->logical_width * (double)o->logical_height;
        double xdg_comp = sqrt(mode_area / logical_area);
        if (isfinite(xdg_comp) && xdg_comp >= 0.75)
            comp = xdg_comp;
    }
    double logical_dpi = native_ppi / comp;
    if (!isfinite(logical_dpi) || logical_dpi <= 108.0 * 1.125)
        return 120u;
    double quarters = floor((logical_dpi / 108.0) * 4.0 + 0.5);
    if (quarters < 4.0)
        quarters = 4.0;
    if (quarters > 16.0)
        quarters = 16.0;
    return (uint64_t)quarters * 30u;
}
gb_raster_scale gb_surface_ui_scale(const struct gb_surface *v)
{
    return (!v || owned(v->shell) || !v->ui_scale) ? 120u : v->ui_scale;
}
static uint32_t frame_commit_bytes(const struct gb_surface *v)
{
    uint32_t fixed =
        64u + (v->popup && v->popup->glass.ticket ? (v->popup->glass.group ? 56u : 12u) : 0u) +
        (v->blur.region && v->blur.complete        ? 20u
         : v->blur.effect && v->blur.clear_pending ? 8u
                                                   : 0u) +
        (v->ack_pending ? 12u : 0u) +
        (v->destination_width != v->wl_width || v->destination_height != v->wl_height ? 16u : 0u) +
        (v->committed_source_width != v->source_width ||
                 v->committed_source_height != v->source_height
             ? 24u
             : 0u);
    return sat_add_u32(fixed, layer_state_bytes(v));
}
static void pointer_forget_surface(struct gb_surface *surface);
static int reserve_damage(struct gb_surface *v, const struct gb_frame *frame,
                          const struct gb_damage *requested, uint32_t extra,
                          struct gb_damage *damage)
{
    if (!gb_damage_valid(requested, frame->pixel_width, frame->pixel_height))
        return -EINVAL;
    if (requested && v->committed_geometry == frame->geometry)
        *damage = *requested;
    else
        damage->count = GB_DAMAGE_FULL;
    uint32_t requests = damage->count == GB_DAMAGE_FULL ? 1 : damage->count;
    uint32_t total_base = sat_add_u32(frame_commit_bytes(v), extra);
    uint32_t base = total_base == UINT32_MAX ? UINT32_MAX : total_base - 24u;
    uint32_t need = sat_add_u32(base, 24u * requests);
    int r = need == UINT32_MAX ? -EMSGSIZE : credit(v->shell, need);
    if (requests > 1 && (r == -EMSGSIZE || r == -EAGAIN)) {
        gb_damage_limit(damage, 1);
        need = sat_add_u32(base, 24u);
        r = need == UINT32_MAX ? -EMSGSIZE : credit(v->shell, need);
    }
    return r;
}
static void apply_damage(struct gb_surface *v, const struct gb_frame *frame,
                         const struct gb_damage *damage)
{
    if (damage->count == GB_DAMAGE_FULL)
        wl_surface_damage_buffer(v->proxy, 0, 0, (int32_t)frame->pixel_width,
                                 (int32_t)frame->pixel_height);
    else
        for (uint32_t i = 0; i < damage->count; ++i) {
            struct gb_damage_rect box = damage->rects[i];
            wl_surface_damage_buffer(v->proxy, box.l, box.t, box.r - box.l, box.b - box.t);
        }
}
static bool standalone_ack(const struct gb_surface *v)
{
    return !v->status.closed && v->ack_pending &&
           (v->status.error == -ERANGE ||
            (!v->status.error && !v->status.dirty && !v->status.rendering));
}
static bool standalone_layer_update(const struct gb_surface *v)
{
    if (v->status.closed || !v->status.configured || v->status.error || v->status.dirty ||
        v->status.rendering || v->ack_pending)
        return false;
    if (!v->popup && v->layer_state_dirty)
        return true;
    if (!v->popup && v->input_region.pending_standalone &&
        surface_input_plan(v, nullptr) != REGION_WIRE_NONE)
        return true;
    if (v->opaque_region.pending_standalone && surface_opaque_plan(v, nullptr) != REGION_WIRE_NONE)
        return true;
    return false;
}
static bool popup_move_due(const struct gb_surface *v)
{
    const struct popup_role *p = v->popup;
    return p && !v->status.closed && v->status.commits && !p->inflight &&
           (p->sent_width != p->policy.width || p->sent_height != p->policy.height ||
            memcmp(&p->wanted, &p->sent, sizeof(p->sent)));
}
static void destroy_prepared_regions(struct prepared_regions *p)
{
    if (p->input_reg) {
        wl_region_destroy(p->input_reg);
        p->input_reg = nullptr;
    }
    if (p->opaque_reg) {
        wl_region_destroy(p->opaque_reg);
        p->opaque_reg = nullptr;
    }
}
static int prepare_surface_regions(struct gb_surface *v, struct prepared_regions *out)
{
    *out = (struct prepared_regions){};
    out->input_op = surface_input_plan(v, nullptr);
    out->opaque_op = surface_opaque_plan(v, nullptr);
    if (out->input_op == REGION_WIRE_SET) {
        out->input_reg = wl_compositor_create_region(v->shell->managers[COMPOSITOR].proxy);
        if (!out->input_reg)
            return -ENOMEM;
    }
    if (out->opaque_op == REGION_WIRE_SET) {
        out->opaque_reg = wl_compositor_create_region(v->shell->managers[COMPOSITOR].proxy);
        if (!out->opaque_reg) {
            destroy_prepared_regions(out);
            return -ENOMEM;
        }
    }
    return 0;
}
static void apply_region_prepared(struct gb_surface *v, struct surface_region *r, bool is_opaque,
                                  enum region_wire_op op, struct wl_region *reg)
{
    if (op == REGION_WIRE_NULL) {
        if (is_opaque)
            wl_surface_set_opaque_region(v->proxy, nullptr);
        else
            wl_surface_set_input_region(v->proxy, nullptr);
        r->committed_is_region = false;
        r->committed_count = 0;
    } else if (op == REGION_WIRE_SET) {
        uint32_t eff = 0;
        for (uint32_t i = 0; i < r->desired_count; ++i) {
            struct region_box box;
            if (!clamp_region_box(r->desired[i], v->wl_width, v->wl_height, &box))
                continue;
            wl_region_add(reg, box.x0, box.y0, box.x1 - box.x0, box.y1 - box.y0);
            r->committed[eff++] = box;
        }
        if (is_opaque)
            wl_surface_set_opaque_region(v->proxy, reg);
        else
            wl_surface_set_input_region(v->proxy, reg);
        wl_region_destroy(reg);
        r->committed_is_region = true;
        r->committed_count = eff;
    }
    r->pending_standalone = false;
}
static void apply_layer_state_prepared(struct gb_surface *v, struct prepared_regions *prep)
{
    if (!v->popup) {
        apply_region_prepared(v, &v->input_region, false, prep->input_op, prep->input_reg);
        prep->input_reg = nullptr;
    }
    apply_region_prepared(v, &v->opaque_region, true, prep->opaque_op, prep->opaque_reg);
    prep->opaque_reg = nullptr;
    if (!v->popup && v->layer_state_dirty) {
        bool hidden = surface_hidden(v);
        int32_t desired[4] = {v->base_margins[0], v->base_margins[1], v->base_margins[2],
                              v->base_margins[3]};
        if (hidden) {
            uint32_t thick = (v->edge == 0 || v->edge == 2) ? v->wl_height : v->wl_width;
            desired[v->edge & 3u] = thick > 1 ? -(int32_t)(thick - 1) : 0;
        }
        if (memcmp(v->margins, desired, sizeof(v->margins))) {
            memcpy(v->margins, desired, sizeof(v->margins));
            zwlr_layer_surface_v1_set_margin(v->layer, v->margins[0], v->margins[1], v->margins[2],
                                             v->margins[3]);
        }
        int32_t ez = hidden ? 0 : v->configured_exclusive_zone;
        if (v->sent_exclusive_zone != ez) {
            v->sent_exclusive_zone = ez;
            zwlr_layer_surface_v1_set_exclusive_zone(v->layer, ez);
        }
        uint8_t kb = desired_layer_keyboard_mode(v);
        if (v->sent_keyboard_mode != kb) {
            v->sent_keyboard_mode = kb;
            zwlr_layer_surface_v1_set_keyboard_interactivity(v->layer, kb);
        }
        v->layer_state_dirty = false;
    }
}
static void role_ack(struct gb_surface *v)
{
    if (v->popup) {
        xdg_surface_ack_configure(v->popup->xdg, v->serial);
        v->popup->committed_x = v->popup->x;
        v->popup->committed_y = v->popup->y;
    } else
        zwlr_layer_surface_v1_ack_configure(v->layer, v->serial);
    v->ack_pending = false;
}
static void changed(struct gb_surface *v, unsigned flags)
{
    if (v->status.closed)
        pointer_forget_surface(v);
    if (!v->control_queued &&
        ((v->status.closed && v->proxy && !v->popup_children) || standalone_ack(v) ||
         standalone_layer_update(v) || popup_move_due(v))) {
        v->control_queued = true;
        v->control_next = nullptr;
        if (v->shell->control_tail)
            v->shell->control_tail->control_next = v;
        else
            v->shell->control_head = v;
        v->shell->control_tail = v;
    }
    if (v->notify && !v->notifying) {
        v->notifying = true;
        v->notify(v->notify_context, flags);
        v->notifying = false;
    }
}

static bool catalog_change(struct gb_shell *s)
{
    if (s->catalog_revision == UINT64_MAX) {
        s->error = -EOVERFLOW;
        return false;
    }
    ++s->catalog_revision;
    return true;
}
static uint32_t find_global(const struct gb_shell *s, uint32_t name)
{
    uint32_t low = 0, high = s->count;
    while (low < high) {
        uint32_t mid = low + (high - low) / 2;
        if (s->globals[mid].name < name)
            low = mid + 1;
        else
            high = mid;
    }
    return low;
}
static bool has_global(const struct gb_shell *s, uint32_t name)
{
    uint32_t at = find_global(s, name);
    return at < s->count && s->globals[at].name == name;
}
static void discard_pending(struct output *o)
{
    if (!o->changing)
        return;
    if (o->pending.name != o->current.name)
        free((void *)o->pending.name);
    if (o->pending.description != o->current.description)
        free((void *)o->pending.description);
    if (o->pending.make != o->current.make)
        free((void *)o->pending.make);
    if (o->pending.model != o->current.model)
        free((void *)o->pending.model);
    if (o->pending.layout_name != o->current.layout_name)
        free((void *)o->pending.layout_name);
    if (o->pending.layout_description != o->current.layout_description)
        free((void *)o->pending.layout_description);
    o->changing = false;
}
static void output_release(struct output *o)
{
    if (--o->references)
        return;
    struct output **link = &o->shell->outputs;
    while (*link != o)
        link = &(*link)->next;
    *link = o->next;
    discard_pending(o);
    free((void *)o->current.name);
    free((void *)o->current.description);
    free((void *)o->current.make);
    free((void *)o->current.model);
    free((void *)o->current.layout_name);
    free((void *)o->current.layout_description);
    free(o);
}
static struct gb_output_info *pending(struct output *o)
{
    if (!o->changing) {
        o->pending = o->current;
        o->pending.error = 0;
        o->changing = true;
    }
    return &o->pending;
}
static void string_set(struct output *o, const char **field, const char *old, const char *text)
{
    if (*field && !strcmp(*field, text))
        return;
    char *copy = strdup(text);
    if (!copy) {
        o->pending.error = -ENOMEM;
        return;
    }
    if (*field != old)
        free((void *)*field);
    *field = copy;
}
static void output_geometry(void *data, struct wl_output *proxy, int32_t x, int32_t y,
                            int32_t width, int32_t height, int32_t subpixel, const char *make,
                            const char *model, int32_t transform)
{
    (void)proxy;
    struct output *o = data;
    if (!o->current.active)
        return;
    struct gb_output_info *p = pending(o);
    if (subpixel < 0 || subpixel > 5 || transform < 0 || transform > 7) {
        p->error = -EPROTO;
        return;
    }
    p->x = x;
    p->y = y;
    /* Virtual outputs can lack a physical measurement on either axis. The
     * advertised mode, logical scale and output identity remain usable. */
    p->physical_width = width > 0 ? width : 0;
    p->physical_height = height > 0 ? height : 0;
    p->subpixel = subpixel;
    p->transform = transform;
    string_set(o, &p->make, o->current.make, make);
    string_set(o, &p->model, o->current.model, model);
}
static void output_mode(void *data, struct wl_output *proxy, uint32_t flags, int32_t width,
                        int32_t height, int32_t refresh)
{
    (void)proxy;
    struct output *o = data;
    if (!o->current.active || !(flags & WL_OUTPUT_MODE_CURRENT))
        return;
    struct gb_output_info *p = pending(o);
    if (width <= 0 || height <= 0 || refresh < 0) {
        p->error = -EPROTO;
        return;
    }
    p->mode_width = width;
    p->mode_height = height;
    p->refresh = refresh;
}
static void output_done(void *data, struct wl_output *proxy)
{
    (void)proxy;
    struct output *o = data;
    if (!o->current.active)
        return;
    struct gb_output_info *p = pending(o);
    if (!catalog_change(o->shell)) {
        discard_pending(o);
        return;
    }
    if (p->error || !p->name || !*p->name || p->revision == UINT64_MAX) {
        int error = p->error ? p->error : p->revision == UINT64_MAX ? -EOVERFLOW : -EPROTO;
        discard_pending(o);
        o->current.error = error;
        return;
    }
    struct gb_output_info old = o->current;
    o->current = *p;
    o->pending = old; /* Reuse the discard path to retire replaced strings. */
    discard_pending(o);
    o->current.ready = true;
    ++o->current.revision;
}
static void output_scale(void *data, struct wl_output *proxy, int32_t scale)
{
    (void)proxy;
    struct output *o = data;
    if (!o->current.active)
        return;
    struct gb_output_info *p = pending(o);
    if (scale <= 0)
        p->error = -EPROTO;
    else
        p->scale = scale;
}
static void output_name(void *data, struct wl_output *proxy, const char *name)
{
    (void)proxy;
    struct output *o = data;
    if (!o->current.active)
        return;
    struct gb_output_info *p = pending(o);
    string_set(o, &p->name, o->current.name, name);
}
static void output_description(void *data, struct wl_output *proxy, const char *text)
{
    (void)proxy;
    struct output *o = data;
    if (!o->current.active)
        return;
    struct gb_output_info *p = pending(o);
    string_set(o, &p->description, o->current.description, text);
}
static const struct wl_output_listener output_listener = {
    output_geometry, output_mode, output_done, output_scale, output_name, output_description};
static void layout_position(void *data, struct zxdg_output_v1 *proxy, int32_t x, int32_t y)
{
    struct output *o = data;
    if (!o->current.active || !o->layout_manager || proxy != o->layout)
        return;
    struct gb_output_info *p = pending(o);
    p->logical_x = x;
    p->logical_y = y;
    p->logical_position = true;
}
static void layout_size(void *data, struct zxdg_output_v1 *proxy, int32_t w, int32_t h)
{
    struct output *o = data;
    if (!o->current.active || !o->layout_manager || proxy != o->layout)
        return;
    struct gb_output_info *p = pending(o);
    p->logical_width = w;
    p->logical_height = h;
    p->logical_size = w > 0 && h > 0;
}
static void layout_done(void *data, struct zxdg_output_v1 *proxy)
{
    struct output *o = data;
    if (!o->current.active || !o->layout_manager || proxy != o->layout || !o->changing ||
        !o->current.ready)
        return;
    output_done(o, o->proxy);
}
static void layout_name(void *data, struct zxdg_output_v1 *proxy, const char *value)
{
    struct output *o = data;
    if (!o->current.active || !o->layout_manager || proxy != o->layout || !value)
        return;
    struct gb_output_info *p = pending(o);
    string_set(o, &p->layout_name, o->current.layout_name, value);
}
static void layout_description(void *data, struct zxdg_output_v1 *proxy, const char *value)
{
    struct output *o = data;
    if (!o->current.active || !o->layout_manager || proxy != o->layout || !value)
        return;
    struct gb_output_info *p = pending(o);
    string_set(o, &p->layout_description, o->current.layout_description, value);
}
static const struct zxdg_output_v1_listener layout_listener = {
    layout_position, layout_size, layout_done, layout_name, layout_description};
static void activation_revoke(struct gb_shell *, uint64_t surface, const struct pointer_seat *seat);
static void popup_revoke_seat(struct pointer_seat *);
static void configure(void *, struct zwlr_layer_surface_v1 *, uint32_t, uint32_t, uint32_t);
static void autohide_surface_activity(struct gb_surface *v);
// clang-format off
#include "pointer_private.h"
#include "activation_private.h" /* The request pins the seat of a validated pointer frame. */
#include "popup_private.h"
// clang-format on
static bool autohide_immediate_hold(const struct gb_surface *v)
{
    if (v->popup_children)
        return true;
    if (!v->shell->input)
        return false;
    for (const struct pointer_seat *seat = v->shell->input->seats; seat; seat = seat->next) {
        if (!seat->active || v->shell->input->closing)
            continue;
        if (seat->key_focus == v || (seat->ime && seat->ime->focus == v) ||
            touch_has_surface(seat, v))
            return true;
    }
    return false;
}
static bool autohide_should_hold(const struct gb_surface *v)
{
    if (autohide_immediate_hold(v))
        return true;
    if (!v->shell->input)
        return false;
    for (const struct pointer_seat *seat = v->shell->input->seats; seat; seat = seat->next) {
        if (!seat->active || v->shell->input->closing)
            continue;
        if (seat->focus == v || (seat->buttons_down && seat->button_surface == v) ||
            tablet_has_surface(seat, v))
            return true;
    }
    return false;
}
static void autohide_evaluate(struct gb_surface *v, uint64_t now)
{
    if (!v || v->popup || !v->autohide_enabled || v->status.closed || !v->status.configured)
        return;
    bool hold = autohide_should_hold(v);
    bool immediate = autohide_immediate_hold(v);
    uint64_t dl;
    switch (v->autohide_state) {
    case AUTOHIDE_SHOWN:
        if (!hold) {
            if (!v->hide_ns) {
                v->autohide_state = AUTOHIDE_HIDDEN;
                v->autohide_deadline = UINT64_MAX;
                v->layer_state_dirty = true;
                changed(v, GB_SURFACE_MAINTENANCE);
            } else {
                v->autohide_state = AUTOHIDE_HIDE_WAIT;
                v->autohide_deadline = ckd_add(&dl, now, v->hide_ns) ? UINT64_MAX - 1 : dl;
            }
        }
        break;
    case AUTOHIDE_HIDE_WAIT:
        if (hold) {
            v->autohide_state = AUTOHIDE_SHOWN;
            v->autohide_deadline = UINT64_MAX;
        } else if (now >= v->autohide_deadline) {
            v->autohide_state = AUTOHIDE_HIDDEN;
            v->autohide_deadline = UINT64_MAX;
            v->layer_state_dirty = true;
            changed(v, GB_SURFACE_MAINTENANCE);
        }
        break;
    case AUTOHIDE_HIDDEN:
        if (immediate || (hold && !v->reveal_ns)) {
            v->autohide_state = AUTOHIDE_SHOWN;
            v->autohide_deadline = UINT64_MAX;
            v->layer_state_dirty = true;
            changed(v, GB_SURFACE_MAINTENANCE);
        } else if (hold) {
            v->autohide_state = AUTOHIDE_REVEAL_WAIT;
            v->autohide_deadline = ckd_add(&dl, now, v->reveal_ns) ? UINT64_MAX - 1 : dl;
        }
        break;
    case AUTOHIDE_REVEAL_WAIT:
        if (!hold) {
            v->autohide_state = AUTOHIDE_HIDDEN;
            v->autohide_deadline = UINT64_MAX;
        } else if (immediate || now >= v->autohide_deadline) {
            v->autohide_state = AUTOHIDE_SHOWN;
            v->autohide_deadline = UINT64_MAX;
            v->layer_state_dirty = true;
            changed(v, GB_SURFACE_MAINTENANCE);
        }
        break;
    }
}
static void autohide_surface_activity(struct gb_surface *v)
{
    while (v && v->popup)
        v = v->popup->parent;
    if (!v || !v->autohide_enabled || v->status.closed || !v->status.configured)
        return;
    uint64_t now = 0;
    if (!gb_sys_monotonic(&now))
        autohide_evaluate(v, now);
}
uint64_t gb_shell_deadline(const struct gb_shell *s, uint64_t upper)
{
    if (owned(s) || s->stopping)
        return upper;
    for (const struct gb_surface *v = s->surfaces; v; v = v->next)
        if (!v->status.closed && v->autohide_enabled && v->autohide_deadline < upper)
            upper = v->autohide_deadline;
    return upper;
}
int gb_shell_attach_keyboards(struct gb_shell *s, struct gb_keyboards *k, size_t composition_bytes)
{
    int r = owned(s);
    if (r || !k || !s->input || s->stopping || s->keyboards)
        return r ? r : -EINVAL;
    struct gb_composition_pool *pool = nullptr;
    if (composition_bytes && (r = gb_composition_pool_create(&pool, composition_bytes))) {
        if (r != -ENOSPC)
            return r;
        fprintf(stderr, "gaybar: composition budget cannot admit the input-method pool (%d)\n", r);
    }
    gb_shell_adopt_keyboards(s, k, &pool);
    return 0;
}
void gb_shell_adopt_keyboards(struct gb_shell *s, struct gb_keyboards *k,
                              struct gb_composition_pool **pool)
{
    if (owned(s) || !s->input || !k || s->stopping || s->keyboards || s->composition_pool)
        abort();
    s->keyboards = k;
    s->composition_pool = *pool;
    *pool = nullptr;
    pointer_queue_all(s, false);
}
uint32_t gb_shell_input_requirements(const struct gb_shell *s)
{
    return s && s->cursor_views ? GB_SHELL_POINTER : 0;
}
int gb_shell_prepare_composition(struct gb_shell *s, size_t bytes, bool first,
                                 struct gb_composition_pool **fresh)
{
    *fresh = nullptr;
    if (first && (!s->input || s->stopping || s->keyboards))
        return -EINVAL;
    if ((!s->keyboards && !first) || !bytes)
        return 0;
    if (s->composition_pool)
        return bytes >= gb_composition_used(s->composition_pool) ? 0 : -ENOSPC;
    return gb_composition_pool_create(fresh, bytes);
}
void gb_shell_commit_composition(struct gb_shell *s, size_t bytes,
                                 struct gb_composition_pool **fresh)
{
    if (!s->keyboards)
        return;
    if (!bytes || *fresh) {
        struct gb_composition_pool *old = s->composition_pool;
        s->composition_pool = *fresh;
        *fresh = nullptr;
        gb_composition_pool_release(old);
    } else
        gb_composition_set_limit(s->composition_pool, bytes);
    pointer_queue_all(s, false);
}
static void global_add(void *data, struct wl_registry *registry, uint32_t name,
                       const char *interface, uint32_t version)
{
    (void)registry;
    struct gb_shell *s = data;
    if (s->stopping || s->error)
        return;
    enum kind kind;
    for (kind = 0; kind < KINDS; ++kind)
        if (!strcmp(interface, interfaces[kind].name))
            break;
    if (kind == KINDS)
        return;
    uint32_t at = find_global(s, name);
    if (at < s->count && s->globals[at].name == name) {
        s->error = -EPROTO;
        return;
    }
    if (s->count == s->capacity) {
        uint32_t capacity =
            s->capacity < UINT32_MAX / 2 ? (s->capacity ? s->capacity * 2 : 16) : UINT32_MAX;
        size_t bytes;
        if (capacity == s->count || ckd_mul(&bytes, capacity, sizeof(*s->globals))) {
            s->error = -EOVERFLOW;
            return;
        }
        void *grown = realloc(s->globals, bytes);
        if (!grown) {
            s->error = -ENOMEM;
            return;
        }
        s->globals = grown;
        s->capacity = capacity;
    }
    if (kind == OUTPUT && version >= interfaces[OUTPUT].minimum) {
        if (s->next_output == UINT64_MAX) {
            s->error = -EOVERFLOW;
            return;
        }
        struct output *o = calloc(1, sizeof(*o));
        if (!o) {
            s->error = -ENOMEM;
            return;
        }
        *o = (struct output){.shell = s,
                             .name = name,
                             .references = 1,
                             .catalog_owned = true,
                             .next = s->outputs,
                             .current = {.identity = ++s->next_output, .scale = 1, .active = true}};
        s->outputs = o;
        ++s->active_outputs;
    }
    if (kind == SEAT && s->input && version >= interfaces[SEAT].minimum) {
        int r = pointer_add_seat(s, name, version);
        if (r) {
            s->error = r;
            return;
        }
    }
    memmove(s->globals + at + 1, s->globals + at, (s->count - at) * sizeof(*s->globals));
    s->globals[at] = (struct global){name, version, kind};
    ++s->count;
    (void)catalog_change(s);
}
static void global_remove(void *data, struct wl_registry *registry, uint32_t name)
{
    (void)registry;
    struct gb_shell *s = data;
    uint32_t at = find_global(s, name);
    if (at == s->count || s->globals[at].name != name)
        return;
    pointer_remove_seat(s, name);
    if (s->globals[at].kind == CURSOR && s->managers[CURSOR].name == name)
        pointer_queue_all(s, true);
    if ((s->globals[at].kind == TABLET_MANAGER && s->managers[TABLET_MANAGER].name == name) ||
        (s->globals[at].kind == DATA_DEVICE_MANAGER &&
         s->managers[DATA_DEVICE_MANAGER].name == name))
        pointer_queue_all(s, false);
    if (s->globals[at].kind == TEXT_INPUT && s->managers[TEXT_INPUT].name == name)
        ime_manager_lost(s);
    if (s->globals[at].kind == POPUP_MANAGER && s->managers[POPUP_MANAGER].name == name)
        for (struct gb_surface *v = s->surfaces; v; v = v->next)
            if (v->popup)
                dismiss_surface(v);
    if (s->globals[at].kind == OUTPUT_LAYOUT)
        for (struct output *o = s->outputs; o; o = o->next)
            if (o->layout_manager == name) {
                o->layout_manager = 0;
                if (o->current.logical_position || o->current.logical_size ||
                    o->current.layout_name || o->current.layout_description) {
                    if (o->current.revision == UINT64_MAX)
                        s->error = -EOVERFLOW;
                    else
                        ++o->current.revision;
                    if (o->changing)
                        o->pending.revision = o->current.revision;
                }
                if (o->changing) {
                    if (o->pending.layout_name != o->current.layout_name)
                        free((void *)o->pending.layout_name);
                    if (o->pending.layout_description != o->current.layout_description)
                        free((void *)o->pending.layout_description);
                    o->pending.layout_name = o->pending.layout_description = nullptr;
                }
                free((void *)o->current.layout_name);
                free((void *)o->current.layout_description);
                o->current.layout_name = o->current.layout_description = nullptr;
                o->current.logical_position = o->current.logical_size = false;
                o->pending.logical_position = o->pending.logical_size = false;
            }
    for (struct output *o = s->outputs; o; o = o->next)
        if (o->name == name && o->current.active) {
            o->current.active = false;
            --s->active_outputs;
            for (struct gb_surface *v = s->surfaces; v; v = v->next)
                if (v->output == o) {
                    v->status.closed = true;
                    changed(v, GB_SURFACE_MAINTENANCE);
                }
        }
    memmove(s->globals + at, s->globals + at + 1, (s->count - at - 1) * sizeof(*s->globals));
    --s->count;
    (void)catalog_change(s);
}
static const struct wl_registry_listener registry_listener = {global_add, global_remove};
static void bootstrap_done(void *data, struct wl_callback *callback, uint32_t serial)
{
    (void)serial;
    struct gb_shell *s = data;
    s->enumerated = true;
    wl_callback_destroy(callback);
    s->bootstrap = nullptr;
}
static const struct wl_callback_listener bootstrap_listener = {bootstrap_done};
int gb_shell_create(struct gb_shell **out, struct gb_wayland *connection)
{
    if (!out)
        return -EINVAL;
    *out = nullptr;
    struct wl_display *display = gb_wayland_display(connection);
    if (!display)
        return -EINVAL;
    struct gb_shell *s = calloc(1, sizeof(*s));
    if (!s)
        return -ENOMEM;
    *s = (struct gb_shell){.owner = &owner_cookie, .connection = connection, .catalog_revision = 1};
    int result = credit(s, 24);
    if (result < 0) {
        free(s);
        return result;
    }
    s->registry = wl_display_get_registry(display);
    s->bootstrap = wl_display_sync(display);
    if (!s->registry || !s->bootstrap) {
        if (s->registry)
            wl_registry_destroy(s->registry);
        if (s->bootstrap)
            wl_callback_destroy(s->bootstrap);
        free(s);
        return -ENOMEM;
    }
    if (wl_registry_add_listener(s->registry, &registry_listener, s) ||
        wl_callback_add_listener(s->bootstrap, &bootstrap_listener, s))
        abort();
    *out = s;
    return 0;
}
static void manager_destroy(enum kind kind, void *proxy, uint32_t version)
{
    switch (kind) {
    case POPUP_MANAGER:
        xdg_wm_base_destroy(proxy);
        break;
    case ACTIVATION:
        xdg_activation_v1_destroy(proxy);
        break;
    case OUTPUT_LAYOUT:
        zxdg_output_manager_v1_destroy(proxy);
        break;
    case DMABUF:
        zwp_linux_dmabuf_v1_destroy(proxy);
        break;
    case SYNCOBJ:
        wp_linux_drm_syncobj_manager_v1_destroy(proxy);
        break;
    case PRESENTATION:
        wp_presentation_destroy(proxy);
        break;
    case COLOR:
        wp_color_manager_v1_destroy(proxy);
        break;
    case COMPOSITOR:
        wl_compositor_destroy(proxy);
        break;
    case LAYER:
        zwlr_layer_shell_v1_destroy(proxy);
        break;
    case VIEWPORT:
        wp_viewporter_destroy(proxy);
        break;
    case FRACTIONAL:
        wp_fractional_scale_manager_v1_destroy(proxy);
        break;
    case SHM:
        if (version >= 2)
            wl_shm_release(proxy);
        else
            wl_shm_destroy(proxy);
        break;
    case CURSOR:
        wp_cursor_shape_manager_v1_destroy(proxy);
        break;
    case TEXT_INPUT:
        zwp_text_input_manager_v3_destroy(proxy);
        break;
    case TABLET_MANAGER:
        zwp_tablet_manager_v2_destroy(proxy);
        break;
    case LIVE_GLASS:
        gaybar_live_glass_manager_v2_destroy(proxy);
        break;
    case BACKGROUND_EFFECT:
        ext_background_effect_manager_v1_destroy(proxy);
        break;
    case DATA_DEVICE_MANAGER:
        wl_data_device_manager_destroy(proxy);
        break;
    default:
        abort();
    }
}
static void shm_format(void *data, struct wl_shm *shm, uint32_t format)
{
    (void)data;
    (void)shm;
    (void)format;
}
static const struct wl_shm_listener shm_listener = {shm_format};
static void presentation_clock(void *data, struct wp_presentation *proxy, uint32_t id)
{
    (void)proxy;
    struct gb_shell *s = data;
    if (s->clock_known && s->presentation_clock != id) {
        s->error = -EPROTO;
        return;
    }
    s->presentation_clock = id;
    s->clock_known = true;
}
static const struct wp_presentation_listener presentation_listener = {presentation_clock};
static void wm_ping(void *data, struct xdg_wm_base *base, uint32_t serial)
{
    struct gb_shell *s = data;
    if (s->managers[POPUP_MANAGER].proxy != base || s->error)
        return;
    if (!s->ping_count) {
        int r = credit(s, 12);
        if (!r) {
            xdg_wm_base_pong(base, serial);
            return;
        }
        if (r != -EAGAIN) {
            s->error = r;
            return;
        }
    }
    if (s->ping_first + s->ping_count == s->ping_capacity) {
        if (s->ping_first) {
            memmove(s->pings, s->pings + s->ping_first, s->ping_count * sizeof(*s->pings));
            s->ping_first = 0;
        } else {
            size_t cap = s->ping_capacity ? s->ping_capacity : 4;
            if (s->ping_capacity && ckd_mul(&cap, cap, 2)) {
                s->error = -EOVERFLOW;
                return;
            }
            void *p = reallocarray(s->pings, cap, sizeof(*s->pings));
            if (!p) {
                s->error = -ENOMEM;
                return;
            }
            s->pings = p;
            s->ping_capacity = cap;
        }
    }
    s->pings[s->ping_first + s->ping_count++] = serial;
}
static const struct xdg_wm_base_listener wm_listener = {wm_ping};
static int close_proxies(struct gb_surface *v);
static bool same_frame(const struct gb_frame *a, const struct gb_frame *b)
{
    return a->ticket == b->ticket && a->geometry == b->geometry && a->content == b->content &&
           a->width == b->width && a->height == b->height && a->pixel_width == b->pixel_width &&
           a->pixel_height == b->pixel_height && a->scale == b->scale;
}

#include "background_effect_private.h"
#include "live_glass_private.h"

int gb_shell_progress(struct gb_shell *s, uint32_t budget)
{
    int result = owned(s);
    if (result < 0)
        return result;
    if (!budget)
        return -EINVAL;
    if (s->input && s->input->capturing)
        return -EDEADLK;
    uint32_t work = 0;
    if (!s->stopping) {
        uint64_t now = 0;
        bool have_now = false;
        for (struct gb_surface *v = s->surfaces; v; v = v->next)
            if (!v->status.closed && v->autohide_enabled && v->autohide_deadline != UINT64_MAX) {
                if (!have_now) {
                    if (gb_sys_monotonic(&now))
                        break;
                    have_now = true;
                }
                if (now >= v->autohide_deadline)
                    autohide_evaluate(v, now);
            }
    }
    while (s->control_head && work < budget) {
        struct gb_surface *v = s->control_head;
        if (v->status.closed && v->proxy && !v->popup_children) {
            result = close_proxies(v);
            if (result == -EAGAIN)
                return (int)work;
            if (result < 0)
                return result;
        } else if (standalone_ack(v)) {
            uint32_t extra = v->status.error ? 0u : layer_state_bytes(v);
            uint32_t req = sat_add_u32(v->status.error ? 12u : 20u, extra);
            result = req == UINT32_MAX ? -EMSGSIZE : credit(s, req);
            if (result == -EAGAIN)
                return (int)work;
            if (result < 0)
                return result;
            struct prepared_regions prep = {};
            if (!v->status.error) {
                result = prepare_surface_regions(v, &prep);
                if (result < 0)
                    return result;
            }
            role_ack(v);
            if (!v->status.error) {
                apply_layer_state_prepared(v, &prep);
                wl_surface_commit(v->proxy);
            }
        } else if (standalone_layer_update(v)) {
            uint32_t req = sat_add_u32(8u, layer_state_bytes(v));
            result = req == UINT32_MAX ? -EMSGSIZE : credit(s, req);
            if (result == -EAGAIN)
                return (int)work;
            if (result < 0)
                return result;
            struct prepared_regions prep = {};
            result = prepare_surface_regions(v, &prep);
            if (result < 0)
                return result;
            apply_layer_state_prepared(v, &prep);
            wl_surface_commit(v->proxy);
        } else if (popup_move_due(v)) {
            result = popup_move(v);
            if (result == -EAGAIN)
                return (int)work;
            if (result < 0) {
                v->status.error = result;
                dismiss_surface(v);
            }
        }
        s->control_head = v->control_next;
        if (!s->control_head)
            s->control_tail = nullptr;
        v->control_queued = false;
        v->control_next = nullptr;
        ++work;
        if (v->status.closed || standalone_layer_update(v) || popup_move_due(v))
            changed(v, GB_SURFACE_MAINTENANCE);
    }
    while (s->ping_count && work < budget) {
        result = credit(s, 12);
        if (result == -EAGAIN)
            return (int)work;
        if (result < 0)
            return result;
        xdg_wm_base_pong(s->managers[POPUP_MANAGER].proxy, s->pings[s->ping_first++]);
        if (!--s->ping_count)
            s->ping_first = 0;
        ++work;
    }
    if (s->stopping && work < budget) {
        result = color_release(s);
        if (result == -EAGAIN)
            return (int)work;
        if (result < 0)
            return result;
        work += (unsigned)result;
    }
    for (enum kind k = 0; k < OUTPUT && work < budget; ++k) {
        struct manager *m = &s->managers[k];
        if (m->proxy && (s->stopping || !has_global(s, m->name))) {
            if (k == POPUP_MANAGER && (s->popup_roles || s->ping_count))
                continue;
            if (k == TABLET_MANAGER && tablet_any_seat_busy(s))
                continue;
            if (k == DATA_DEVICE_MANAGER && clipboard_any_seat_busy(s))
                continue;
            result = credit(s, 8);
            if (result == -EAGAIN)
                return (int)work;
            if (result < 0)
                return result;
            manager_destroy(k, m->proxy, m->version);
            if (k == COLOR)
                color_rebind(&s->colors);
            *m = (struct manager){};
            ++work;
        }
        if (m->proxy || s->stopping || s->error || work == budget || (k == CURSOR && !s->input) ||
            (k == TABLET_MANAGER && !s->input) ||
            (k == DATA_DEVICE_MANAGER && (!s->input || !s->clipboard)) ||
            (k == ACTIVATION && !s->activation_requested) ||
            (k == OUTPUT_LAYOUT && !s->layout_requested) ||
            (k == POPUP_MANAGER && !s->popups_requested) ||
            (k == TEXT_INPUT && (!s->composition_pool || !s->text_views)) ||
            (k == COLOR && !s->colors.policies) ||
            ((k == DMABUF || k == SYNCOBJ) && !s->gpu_requested) ||
            (k == PRESENTATION && !s->presentation_requested))
            continue;
        for (uint32_t i = 0; i < s->count; ++i)
            if (s->globals[i].kind == k && s->globals[i].version >= interfaces[k].minimum) {
                uint32_t bytes = 24 + ((uint32_t)strlen(interfaces[k].name) + 4) / 4 * 4;
                result = credit(s, bytes);
                if (result == -EAGAIN)
                    return (int)work;
                if (result < 0)
                    return result;
                m->version = s->globals[i].version < interfaces[k].maximum ? s->globals[i].version
                                                                           : interfaces[k].maximum;
                m->name = s->globals[i].name;
                m->proxy =
                    wl_registry_bind(s->registry, m->name, interfaces[k].interface, m->version);
                if (!m->proxy)
                    return s->error = -ENOMEM;
                if (k == POPUP_MANAGER && xdg_wm_base_add_listener(m->proxy, &wm_listener, s))
                    abort();
                if (k == PRESENTATION &&
                    wp_presentation_add_listener(m->proxy, &presentation_listener, s))
                    abort();
                if (k == BACKGROUND_EFFECT &&
                    ext_background_effect_manager_v1_add_listener(m->proxy, &blur_listener, s))
                    abort();
                if (k == SHM && wl_shm_add_listener(m->proxy, &shm_listener, s))
                    abort();
                if (k == COLOR &&
                    wp_color_manager_v1_add_listener(m->proxy, &color_listener, &s->colors))
                    abort();
                if (k == CURSOR || k == TEXT_INPUT || k == TABLET_MANAGER ||
                    k == DATA_DEVICE_MANAGER)
                    pointer_queue_all(s, false);
                ++work;
                break;
            }
    }
    if (!s->stopping && work < budget && s->colors.retry && s->colors.done &&
        s->managers[COLOR].proxy) {
        result = color_resume(s);
        if (result < 0)
            return result;
        work += (unsigned)result;
    }
    if (work < budget) {
        if (s->keyboard_wait_revision &&
            s->keyboard_wait_revision != gb_keyboards_space_revision(s->keyboards)) {
            s->keyboard_wait_revision = 0;
            pointer_queue_all(s, false);
        }
        if (s->composition_wait_revision &&
            s->composition_wait_revision != gb_composition_space_revision(s->composition_pool)) {
            s->composition_wait_revision = 0;
            pointer_queue_all(s, false);
        }
        int input_work = pointer_progress(s, budget - work);
        if (input_work < 0)
            return s->error = input_work;
        work += (uint32_t)input_work;
    }
    for (struct output *o = s->outputs, *next; o && work < budget; o = next) {
        next = o->next;
        if (o->layout &&
            (!o->current.active || (!o->hint_views && !s->all_outputs_layout) ||
             !o->layout_manager || o->layout_manager != s->managers[OUTPUT_LAYOUT].name)) {
            result = credit(s, 8);
            if (result == -EAGAIN)
                return (int)work;
            if (result < 0)
                return result;
            zxdg_output_v1_destroy(o->layout);
            o->layout = nullptr;
            if (o->current.active && (o->current.logical_position || o->current.logical_size ||
                                      o->current.layout_name || o->current.layout_description)) {
                if (o->current.revision == UINT64_MAX || !catalog_change(s))
                    return s->error = -EOVERFLOW;
                ++o->current.revision;
                if (o->changing)
                    o->pending.revision = o->current.revision;
            }
            if (o->changing) {
                if (o->pending.layout_name != o->current.layout_name)
                    free((void *)o->pending.layout_name);
                if (o->pending.layout_description != o->current.layout_description)
                    free((void *)o->pending.layout_description);
                o->pending.layout_name = o->pending.layout_description = nullptr;
            }
            free((void *)o->current.layout_name);
            free((void *)o->current.layout_description);
            o->current.layout_name = o->current.layout_description = nullptr;
            o->layout_manager = 0;
            o->current.logical_position = o->current.logical_size = false;
            o->pending.logical_position = o->pending.logical_size = false;
            ++work;
            continue;
        }
        if (!o->current.active && o->catalog_owned) {
            if (o->proxy) {
                result = credit(s, 8);
                if (result == -EAGAIN)
                    return (int)work;
                if (result < 0)
                    return result;
                wl_output_release(o->proxy);
                o->proxy = nullptr;
                o->catalog_owned = false;
                output_release(o);
                ++work;
            } else {
                o->catalog_owned = false;
                output_release(o);
                ++work;
            }
        } else if (o->current.active && !o->proxy && !s->error) {
            result = credit(s, 36);
            if (result == -EAGAIN)
                return (int)work;
            if (result < 0)
                return result;
            o->proxy = wl_registry_bind(s->registry, o->name, &wl_output_interface, 4);
            if (!o->proxy)
                return s->error = -ENOMEM;
            if (wl_output_add_listener(o->proxy, &output_listener, o))
                abort();
            ++work;
        } else if (o->current.active && (o->hint_views || s->all_outputs_layout) && o->proxy &&
                   !o->layout && s->managers[OUTPUT_LAYOUT].proxy && !s->stopping) {
            result = credit(s, 16);
            if (result == -EAGAIN)
                return (int)work;
            if (result < 0)
                return result;
            o->layout =
                zxdg_output_manager_v1_get_xdg_output(s->managers[OUTPUT_LAYOUT].proxy, o->proxy);
            if (!o->layout)
                return s->error = -ENOMEM;
            o->layout_manager = s->managers[OUTPUT_LAYOUT].name;
            if (zxdg_output_v1_add_listener(o->layout, &layout_listener, o))
                abort();
            ++work;
        }
    }
    if (work < budget && s->activation_head) {
        result = activation_progress(s, budget - work);
        if (result < 0)
            return result;
        work += (uint32_t)result;
    }
    return s->error && !s->stopping ? s->error : (int)work;
}
int gb_shell_capabilities(struct gb_shell *s, uint32_t *caps, bool *enumerated)
{
    int result = owned(s);
    if (result < 0 || !caps || !enumerated)
        return result < 0 ? result : -EINVAL;
    *caps = 0;
    *enumerated = s->enumerated;
    for (unsigned i = 0; i < OUTPUT; ++i)
        if (s->managers[i].proxy && has_global(s, s->managers[i].name))
            *caps |= 1u << i;
    return s->error;
}
int gb_shell_require(struct gb_shell *s, uint32_t caps)
{
    uint32_t bound;
    bool enumerated;
    int result = gb_shell_capabilities(s, &bound, &enumerated);
    if (result < 0)
        return result;
    if (caps & ~(GB_SHELL_SOFTWARE | GB_SHELL_POINTER | GB_SHELL_TEXT_INPUT | GB_SHELL_DMABUF |
                 GB_SHELL_SYNCOBJ | GB_SHELL_PRESENTATION | GB_SHELL_COLOR | GB_SHELL_ACTIVATION |
                 GB_SHELL_OUTPUT_LAYOUT | GB_SHELL_POPUP | GB_SHELL_TABLET | GB_SHELL_DATA_DEVICE |
                 GB_SHELL_BACKGROUND_EFFECT | GB_SHELL_LIVE_GLASS))
        return -EINVAL;
    if ((caps & GB_SHELL_POINTER) && enumerated)
        for (uint32_t i = 0; i < s->count; ++i)
            if (s->globals[i].kind == SEAT && s->globals[i].version < interfaces[SEAT].minimum)
                return -ENOTSUP;
    if ((bound & caps) == caps)
        return 0;
    if (!enumerated)
        return -EAGAIN;
    for (unsigned kind = 0; kind < OUTPUT; ++kind)
        if ((caps & (1u << kind)) && !(bound & (1u << kind))) {
            bool available = false;
            for (uint32_t i = 0; i < s->count; ++i)
                if (s->globals[i].kind == (enum kind)kind &&
                    s->globals[i].version >= interfaces[kind].minimum) {
                    available = true;
                    break;
                }
            if (!available)
                return -ENOTSUP;
        }
    return -EAGAIN;
}
void gb_shell_request_output_layout(struct gb_shell *s)
{
    if (!owned(s)) {
        s->layout_requested = true;
        s->all_outputs_layout = true;
    }
}
int gb_shell_diagnose_missing(const struct gb_shell *s, uint32_t required, char *buf, size_t cap)
{
    if (!buf || !cap)
        return -EINVAL;
    buf[0] = '\0';
    if (!s || owned(s) < 0)
        return s ? -EXDEV : -EINVAL;
    size_t pos = 0;
    int items = 0;
    if ((required & GB_SHELL_POINTER) && s->enumerated) {
        for (uint32_t i = 0; i < s->count; ++i)
            if (s->globals[i].kind == SEAT && s->globals[i].version < interfaces[SEAT].minimum) {
                int w =
                    snprintf(buf + pos, cap - pos, "%swl_seat (advertised v%u, requires >= v%u)",
                             items ? "; " : "", s->globals[i].version, interfaces[SEAT].minimum);
                if (w > 0)
                    pos += (size_t)w < cap - pos ? (size_t)w : cap - pos - 1;
                ++items;
                break;
            }
    }
    for (unsigned kind = 0; kind < OUTPUT && pos + 1 < cap; ++kind) {
        if (!(required & (1u << kind)))
            continue;
        if (s->managers[kind].proxy && has_global(s, s->managers[kind].name))
            continue;
        bool seen = false;
        uint32_t max_ver = 0;
        for (uint32_t i = 0; i < s->count; ++i)
            if (s->globals[i].kind == (enum kind)kind) {
                seen = true;
                if (s->globals[i].version > max_ver)
                    max_ver = s->globals[i].version;
            }
        if (seen && max_ver >= interfaces[kind].minimum)
            continue;
        int w = 0;
        if (!seen)
            w = snprintf(buf + pos, cap - pos, "%smissing %s (requires >= v%u)%s",
                         items ? "; " : "", interfaces[kind].name, interfaces[kind].minimum,
                         kind == LAYER
                             ? " [compositors without wlr-layer-shell such as GNOME/Mutter are "
                               "unsupported]"
                             : "");
        else
            w = snprintf(buf + pos, cap - pos, "%s%s (advertised v%u, requires >= v%u)",
                         items ? "; " : "", interfaces[kind].name, max_ver,
                         interfaces[kind].minimum);
        if (w > 0)
            pos += (size_t)w < cap - pos ? (size_t)w : cap - pos - 1;
        ++items;
    }
    return items;
}
uint32_t gb_shell_output_count(const struct gb_shell *s)
{
    if (owned(s) < 0)
        return 0;
    return s->active_outputs;
}
uint64_t gb_shell_catalog_revision(const struct gb_shell *s)
{
    return owned(s) < 0 ? 0 : s->catalog_revision;
}
int gb_shell_outputs(struct gb_shell *s, struct gb_output_info *outputs, uint32_t capacity,
                     uint32_t *count, uint64_t *revision)
{
    int result = owned(s);
    if (result < 0 || !count || !revision)
        return result < 0 ? result : -EINVAL;
    *count = s->active_outputs;
    *revision = s->catalog_revision;
    if (capacity < *count)
        return -ENOSPC;
    if (*count && !outputs)
        return -EINVAL;
    uint32_t written = 0;
    for (struct output *o = s->outputs; o; o = o->next)
        if (o->current.active)
            outputs[written++] = o->current;
    return s->error;
}
int gb_shell_output(struct gb_shell *s, uint32_t index, struct gb_output_info *info)
{
    int result = owned(s);
    if (result < 0 || !info)
        return result < 0 ? result : -EINVAL;
    for (struct output *o = s->outputs; o; o = o->next)
        if (o->current.active) {
            if (!index--) {
                *info = o->current;
                return 0;
            }
        }
    return -ENOENT;
}
int gb_shell_stop(struct gb_shell *s)
{
    int result = owned(s);
    if (result < 0)
        return result;
    if (s->input && s->input->capturing)
        return -EDEADLK;
    s->stopping = true;
    activation_revoke(s, 0, nullptr);
    clipboard_stop(s);
    pointer_stop(s);
    if (s->bootstrap) {
        wl_callback_destroy(s->bootstrap);
        s->bootstrap = nullptr;
    }
    if (s->registry) {
        wl_registry_destroy(s->registry);
        s->registry = nullptr;
    }
    for (struct output *o = s->outputs; o; o = o->next)
        o->current.active = false;
    s->active_outputs = 0;
    (void)catalog_change(s);
    for (struct gb_surface *v = s->surfaces; v; v = v->next) {
        v->status.closed = true;
        changed(v, GB_SURFACE_MAINTENANCE);
    }
    return 0;
}
int gb_shell_destroy(struct gb_shell **handle)
{
    if (!handle)
        return -EINVAL;
    struct gb_shell *s = *handle;
    if (!s)
        return 0;
    int result = owned(s);
    if (result < 0)
        return result;
    if (!s->stopping || s->outputs || s->surfaces || s->pools || s->activation_live ||
        !pointer_stopped(s) || !clipboard_stopped(s) || !gb_keyboards_empty(s->keyboards))
        return -EBUSY;
    for (unsigned i = 0; i < GB_COLOR_ENCODINGS; ++i)
        if (s->colors.descriptions[i].proxy)
            return -EBUSY;
    for (unsigned i = 0; i < OUTPUT; ++i)
        if (s->managers[i].proxy)
            return -EBUSY;
    free(s->globals);
    free(s->pings);
    clipboard_destroy(s);
    pointer_memory_release(s->input);
    gb_composition_pool_release(s->composition_pool);
    free(s);
    *handle = nullptr;
    return 0;
}

static bool geometry(struct gb_surface *v, uint32_t wl_width, uint32_t wl_height)
{
    if (v->status.error && v->status.error != -ERANGE)
        return false;
    gb_raster_scale base_scale = v->raster_scale ? v->raster_scale : v->compositor_scale;
    gb_raster_scale eff_scale = gb_scale_combine(base_scale, v->ui_scale);
    struct gb_frame *g = &v->status.geometry;
    if (v->wl_width == wl_width && v->wl_height == wl_height && g->scale == eff_scale &&
        eff_scale != 0)
        return false;
    if (g->geometry == UINT64_MAX) {
        v->status.error = -EOVERFLOW;
        return true;
    }
    v->wl_width = wl_width;
    v->wl_height = wl_height;
    uint32_t target_pw = wl_width <= INT32_MAX ? gb_scale_extent(base_scale, wl_width) : 0;
    uint32_t target_ph = wl_height <= INT32_MAX ? gb_scale_extent(base_scale, wl_height) : 0;
    uint32_t dw = wl_width, dh = wl_height;
    if (v->ui_scale && v->ui_scale != 120u && eff_scale) {
        double u = gb_scale_factor(v->ui_scale);
        double raw_w = (double)wl_width / u, raw_h = (double)wl_height / u;
        dw = !(raw_w >= 1.0)              ? 1u
             : raw_w >= (double)INT32_MAX ? (uint32_t)INT32_MAX
                                          : (uint32_t)(raw_w + 0.5);
        dh = !(raw_h >= 1.0)              ? 1u
             : raw_h >= (double)INT32_MAX ? (uint32_t)INT32_MAX
                                          : (uint32_t)(raw_h + 0.5);
        if (target_pw) {
            uint32_t cand_pw = gb_scale_extent(eff_scale, dw);
            if (cand_pw && cand_pw < target_pw && dw < (uint32_t)INT32_MAX)
                ++dw;
        }
        if (target_ph) {
            uint32_t cand_ph = gb_scale_extent(eff_scale, dh);
            if (cand_ph && cand_ph < target_ph && dh < (uint32_t)INT32_MAX)
                ++dh;
        }
    }
    uint32_t pw = eff_scale && target_pw && dw <= INT32_MAX ? gb_scale_extent(eff_scale, dw) : 0;
    uint32_t ph = eff_scale && target_ph && dh <= INT32_MAX ? gb_scale_extent(eff_scale, dh) : 0;
    g->width = dw;
    g->height = dh;
    g->pixel_width = ph ? pw : 0;
    g->pixel_height = pw ? ph : 0;
    int32_t sw = gb_scale_source_extent(base_scale, wl_width, g->pixel_width);
    int32_t sh = gb_scale_source_extent(base_scale, wl_height, g->pixel_height);
    bool crop =
        sw && sh && ((uint32_t)sw != (uint64_t)pw * 256 || (uint32_t)sh != (uint64_t)ph * 256);
    v->source_width = crop ? sw : 0;
    v->source_height = crop ? sh : 0;
    g->scale = eff_scale ? eff_scale : base_scale;
    ++g->geometry;
    v->status.dirty = true;
    v->status.error = pw && ph ? 0 : -ERANGE;
    return true;
}
static void configure(void *data, struct zwlr_layer_surface_v1 *layer, uint32_t serial,
                      uint32_t width, uint32_t height)
{
    (void)layer;
    struct gb_surface *v = data;
    if (v->status.closed)
        return;
    v->serial = serial;
    v->ack_pending = true;
    bool first = !v->status.configured;
    v->status.configured = true;
    uint32_t rw = width ? width : v->preferred_width;
    uint32_t rh = height ? height : v->preferred_height;
    geometry(v, rw, rh);
    if (!v->popup && v->auto_exclusive_mode) {
        int32_t resolved = (int32_t)(v->auto_exclusive_mode == 1 ? rh : rw);
        if (v->configured_exclusive_zone != resolved) {
            v->configured_exclusive_zone = resolved;
            v->layer_state_dirty = true;
        }
    }
    if (!v->popup && v->autohide_enabled) {
        uint64_t now = 0;
        if (!gb_sys_monotonic(&now))
            autohide_evaluate(v, now);
        if (v->autohide_state == AUTOHIDE_HIDDEN)
            v->layer_state_dirty = true;
    }
    changed(v, GB_SURFACE_MAINTENANCE | (first ? GB_SURFACE_FIRST_CONFIGURE : 0));
}
static void layer_closed(void *data, struct zwlr_layer_surface_v1 *layer)
{
    (void)layer;
    dismiss_surface(data);
}
static const struct zwlr_layer_surface_v1_listener layer_listener = {configure, layer_closed};
static void preferred_scale(void *data, struct wp_fractional_scale_v1 *fractional, uint32_t scale)
{
    (void)fractional;
    struct gb_surface *v = data;
    if (v->status.closed || scale == v->compositor_scale)
        return;
    v->compositor_scale = scale;
    if (!v->raster_scale && geometry(v, v->wl_width, v->wl_height))
        changed(v, GB_SURFACE_MAINTENANCE);
}
static const struct wp_fractional_scale_v1_listener fractional_listener = {preferred_scale};
static void frame_done(void *data, struct wl_callback *callback, uint32_t time)
{
    (void)time;
    struct gb_surface *v = data;
    wl_callback_destroy(callback);
    v->frame_callback = nullptr;
    v->status.frame_pending = false;
    if (v->status.frames == UINT64_MAX)
        v->status.error = -EOVERFLOW;
    else
        ++v->status.frames;
    changed(v, GB_SURFACE_READY);
}
static const struct wl_callback_listener frame_listener = {frame_done};
static void surface_output(void *data, struct wl_surface *surface, struct wl_output *output)
{
    /* The layer is explicitly assigned to its output. Fractional preference,
     * not a potentially stale enter/leave object, controls its raster scale. */
    (void)data;
    (void)surface;
    (void)output;
}
static void surface_integer_scale(void *data, struct wl_surface *surface, int32_t scale)
{
    (void)data;
    (void)surface;
    (void)scale;
}
static void surface_transform(void *data, struct wl_surface *surface, uint32_t transform)
{
    /* Software buffers use the normal buffer transform. The compositor's
     * preference is an optimization hint, not a change to logical geometry. */
    (void)data;
    (void)surface;
    (void)transform;
}
static const struct wl_surface_listener surface_listener = {
    surface_output, surface_output, surface_integer_scale, surface_transform};
static int create_surface_role(struct gb_surface **out, struct gb_shell *s, uint64_t output,
                               const struct gb_surface_config *c, struct popup_role *popup,
                               uint32_t serial)
{
    if (!out)
        return -EINVAL;
    *out = nullptr;
    int result = owned(s);
    if (result < 0)
        return result;
    if (!c || !c->namespace || c->color_policy > GB_COLOR_AUTO ||
        (c->raster_scale && !gb_scale_canonical(c->raster_scale)) ||
        (c->ui_scale && !gb_scale_canonical(c->ui_scale)) || !c->preferred_width ||
        !c->preferred_height || c->width > INT32_MAX || c->height > INT32_MAX ||
        c->preferred_width > INT32_MAX || c->preferred_height > INT32_MAX || c->anchors & ~15u ||
        c->layer > 3 || c->keyboard_mode > 2 || (!c->width && (c->anchors & 12) != 12) ||
        (!c->height && (c->anchors & 3) != 3) ||
        (c->exclusive_edge &&
         ((c->exclusive_edge & (c->exclusive_edge - 1)) || !(c->exclusive_edge & c->anchors))))
        return -EINVAL;
    if (s->stopping)
        return -ESHUTDOWN;
    result = gb_shell_require(s, 15);
    if (result < 0)
        return result;
    if (c->exclusive_edge && s->managers[LAYER].version < 5)
        return -ENOTSUP;
    struct output *o;
    for (o = s->outputs; o; o = o->next)
        if (o->current.identity == output && o->current.active)
            break;
    if (!o)
        return -ESTALE;
    if (!o->proxy || !o->current.ready)
        return -EAGAIN;
    gb_raster_scale ui_scale =
        (popup && !c->ui_scale && !c->auto_ui_scale && popup->parent->ui_scale)
            ? popup->parent->ui_scale
            : gb_output_resolve_ui_scale(&o->current, c->ui_scale, c->auto_ui_scale);
    uint32_t wl_width = 0, wl_height = 0, wl_pref_w = 0, wl_pref_h = 0;
    int32_t wl_ez = c->exclusive_zone;
    int32_t wl_margins[4] = {c->margin_top, c->margin_right, c->margin_bottom, c->margin_left};
    if ((result = ui_scale_u32(ui_scale, c->width, &wl_width)) < 0 ||
        (result = ui_scale_u32(ui_scale, c->height, &wl_height)) < 0 ||
        (result = ui_scale_u32(ui_scale, c->preferred_width, &wl_pref_w)) < 0 ||
        (result = ui_scale_u32(ui_scale, c->preferred_height, &wl_pref_h)) < 0 ||
        (c->exclusive_zone != -1 &&
         (result = ui_scale_i32(ui_scale, c->exclusive_zone, &wl_ez)) < 0))
        return result;
    for (unsigned mi = 0; mi < 4; ++mi)
        if ((result = ui_scale_i32(ui_scale, wl_margins[mi], &wl_margins[mi])) < 0)
            return result;
    uint32_t encodings = 0, intent = 0;
    enum gb_color_policy effective_policy = c->color_policy;
    result = color_prepare(s, c->color_policy, &encodings, &intent, nullptr, &effective_policy);
    if (result == -ENOTSUP)
        return -ENOPROTOOPT;
    if (result)
        return result;
    size_t length = strnlen(c->namespace, 65504);
    if (length == 65504)
        return -EMSGSIZE;
    if (s->next_surface == UINT64_MAX)
        return -EOVERFLOW;
    bool want_keyboard =
        c->keyboard_mode && c->accepts_input && (!popup || (popup->policy.rules & GB_POPUP_GRAB));
    struct gb_surface *root = nullptr;
    bool promote_root_kb = false;
    if (popup && want_keyboard) {
        root = popup->parent;
        while (root->popup)
            root = root->popup->parent;
        if (root->status.closed || !root->status.configured || root->status.error)
            return -ESTALE;
        if (root->popup_keyboard_children == UINT32_MAX)
            return -EOVERFLOW;
        if (!root->sent_keyboard_mode) {
            if (root->ack_pending)
                return -EAGAIN;
            promote_root_kb = true;
        }
    }
    struct gb_surface *v = calloc(1, sizeof(*v));
    if (!v)
        return -ENOMEM;
    result = credit(s, (popup ? 384u : 256u) + (uint32_t)((length + 4) / 4 * 4) +
                           (effective_policy != GB_COLOR_COMPOSITOR_DEFAULT ? 16u : 0u) +
                           (promote_root_kb ? 20u : 0u));
    if (result < 0) {
        free(v);
        return result;
    }
    *v = (struct gb_surface){
        .shell = s,
        .blur.enabled = c->native_face,
        .blur.interactive = c->interactive_face,
        .popup = popup,
        .keyboard_input = want_keyboard,
        .text_input =
            c->text_input && c->accepts_input && (!popup || (popup->policy.rules & GB_POPUP_GRAB)),
        .requires_cursor = c->requires_cursor,
        .identity = ++s->next_surface,
        .color_encodings = encodings,
        .color_policy = effective_policy,
        .color_intent = intent,
        .applied_encoding = GB_COLOR_ENCODINGS,
        .raster_scale = c->raster_scale,
        .ui_scale = ui_scale,
        .compositor_scale = 120,
        .output = o,
        .anchors = c->anchors,
        .screen_hints = c->accepts_input && c->screen_hints,
        .margins = {wl_margins[0], wl_margins[1], wl_margins[2], wl_margins[3]},
        .base_margins = {wl_margins[0], wl_margins[1], wl_margins[2], wl_margins[3]},
        .configured_exclusive_zone = c->auto_exclusive_mode ? 0 : wl_ez,
        .sent_exclusive_zone = c->auto_exclusive_mode ? 0 : wl_ez,
        .auto_exclusive_mode = c->auto_exclusive_mode,
        .input_region_mode = c->input_region_mode,
        .edge = c->edge,
        .configured_keyboard_mode = popup ? 0u : (uint8_t)c->keyboard_mode,
        .sent_keyboard_mode = popup ? 0u : (uint8_t)c->keyboard_mode,
        .autohide_enabled = !popup && c->autohide,
        .autohide_state = AUTOHIDE_SHOWN,
        .reveal_ns = c->reveal_ns,
        .hide_ns = c->hide_ns,
        .autohide_deadline = UINT64_MAX,
        .preferred_width = wl_pref_w,
        .preferred_height = wl_pref_h};
    v->status.geometry.content = 1;
    geometry(v, wl_pref_w, wl_pref_h);
    struct wl_region *region = nullptr;
    if (!c->accepts_input) {
        region = wl_compositor_create_region(s->managers[COMPOSITOR].proxy);
        if (!region) {
            free(v);
            return -ENOMEM;
        }
    }
    v->proxy = wl_compositor_create_surface(s->managers[COMPOSITOR].proxy);
    if (v->proxy)
        v->viewport = wp_viewporter_get_viewport(s->managers[VIEWPORT].proxy, v->proxy);
    if (v->viewport)
        v->fractional = wp_fractional_scale_manager_v1_get_fractional_scale(
            s->managers[FRACTIONAL].proxy, v->proxy);
    if (v->fractional && effective_policy != GB_COLOR_COMPOSITOR_DEFAULT) {
        v->color = wp_color_manager_v1_get_surface(s->managers[COLOR].proxy, v->proxy);
        if (!v->color) {
            wp_fractional_scale_v1_destroy(v->fractional);
            v->fractional = nullptr;
        }
    }
    if (v->fractional && popup) {
        if (promote_root_kb) {
            zwlr_layer_surface_v1_set_keyboard_interactivity(root->layer, 2);
            wl_surface_commit(root->proxy);
            root->sent_keyboard_mode = 2;
        }
        result = popup_attach(v, serial);
    } else if (v->fractional)
        v->layer = zwlr_layer_shell_v1_get_layer_surface(s->managers[LAYER].proxy, v->proxy,
                                                         o->proxy, c->layer, c->namespace);
    if (popup ? !popup->role : !v->layer) {
        if (popup) {
            popup_destroy_role(popup);
            if (promote_root_kb && root->sent_keyboard_mode != desired_layer_keyboard_mode(root)) {
                root->layer_state_dirty = true;
                changed(root, GB_SURFACE_MAINTENANCE);
            }
        }
        if (v->color)
            wp_color_management_surface_v1_destroy(v->color);
        if (region)
            wl_region_destroy(region);
        if (v->fractional)
            wp_fractional_scale_v1_destroy(v->fractional);
        if (v->viewport)
            wp_viewport_destroy(v->viewport);
        if (v->proxy)
            wl_surface_destroy(v->proxy);
        free(v);
        return -ENOMEM;
    }
    if ((!popup && zwlr_layer_surface_v1_add_listener(v->layer, &layer_listener, v)) ||
        wp_fractional_scale_v1_add_listener(v->fractional, &fractional_listener, v) ||
        wl_surface_add_listener(v->proxy, &surface_listener, v))
        abort();
    if (!popup) {
        zwlr_layer_surface_v1_set_size(v->layer, wl_width, wl_height);
        zwlr_layer_surface_v1_set_anchor(v->layer, c->anchors);
        zwlr_layer_surface_v1_set_exclusive_zone(v->layer, v->sent_exclusive_zone);
        zwlr_layer_surface_v1_set_margin(v->layer, wl_margins[0], wl_margins[1], wl_margins[2],
                                         wl_margins[3]);
        zwlr_layer_surface_v1_set_keyboard_interactivity(v->layer, c->keyboard_mode);
        if (c->exclusive_edge)
            zwlr_layer_surface_v1_set_exclusive_edge(v->layer, c->exclusive_edge);
    }
    if (!c->accepts_input) {
        wl_surface_set_input_region(v->proxy, region);
        wl_region_destroy(region);
        v->input_region.committed_is_region = true;
    }
    wl_surface_set_buffer_scale(v->proxy, 1);
    wl_surface_set_buffer_transform(v->proxy, WL_OUTPUT_TRANSFORM_NORMAL);
    wl_surface_commit(v->proxy);
    ++o->references;
    if (popup)
        popup_link(v);
    o->hint_views += v->screen_hints;
    s->activation_requested |= c->accepts_input && c->activation_tokens;
    s->layout_requested |= v->screen_hints;
    s->popups_requested |= c->accepts_input && c->popup_actions;
    v->next = s->surfaces;
    s->surfaces = v;
    if (v->keyboard_input && !s->keyboard_views++)
        pointer_queue_all(s, false);
    if (v->requires_cursor)
        ++s->cursor_views;
    if (v->text_input && !s->text_views++)
        pointer_queue_all(s, false);
    *out = v;
    return 0;
}
int gb_surface_create(struct gb_surface **out, struct gb_shell *s, uint64_t output,
                      const struct gb_surface_config *c)
{
    return create_surface_role(out, s, output, c, nullptr, 0);
}
static int popup_check_common(struct gb_shell *s, struct gb_surface *parent,
                              const struct gb_popup_ticket *t, struct gb_popup_policy policy)
{
    int r = owned(s);
    if (r)
        return r;
    if (!parent || !t || parent->shell != s || t->memory != s->input || !t->seat ||
        t->surface != parent->identity || gesture_surface(t->seat, t->device, t->surface) != parent)
        return -ESTALE;
    if (!parent->status.commits || !parent->destination_width || !parent->destination_height)
        return -ESTALE;
    uint32_t a = policy.rules & 15, g = (policy.rules >> 4) & 15;
    if (!policy.width || !policy.height || policy.width > INT32_MAX || policy.height > INT32_MAX ||
        (a > 8 && a != GB_POPUP_AUTO_EDGE && a != GB_POPUP_POINTER) ||
        (g > 8 && g != GB_POPUP_AUTO_EDGE) || (policy.rules >> 20))
        return -EINVAL;
    return 0;
}
static int popup_check_tail(struct gb_shell *s, struct gb_surface *parent,
                            const struct gb_popup_ticket *t, struct gb_popup_policy policy)
{
    if ((policy.rules & GB_POPUP_GRAB) && parent->popup &&
        (!(parent->popup->policy.rules & GB_POPUP_GRAB) || parent->popup->seat != t->seat))
        return -EPERM;
    return gb_shell_require(s, GB_SHELL_POPUP);
}
int gb_surface_popup_check(struct gb_shell *s, struct gb_surface *parent,
                           const struct gb_popup_ticket *t, struct gb_popup_policy policy,
                           struct gb_sp120_rect anchor, struct gb_popup_rect *clipped)
{
    if (!clipped)
        return -EINVAL;
    int r = popup_check_common(s, parent, t, policy);
    if (r)
        return r;
    r = popup_rect(parent, anchor, clipped);
    if (r)
        return r;
    return popup_check_tail(s, parent, t, policy);
}
int gb_surface_popup_create(struct gb_surface **out, struct gb_shell *s, struct gb_surface *parent,
                            struct gb_popup_ticket *t, const struct gb_surface_config *c,
                            struct gb_popup_policy policy, struct gb_sp120_rect anchor)
{
    if (!out || !c)
        return -EINVAL;
    *out = nullptr;
    struct gb_popup_rect rect;
    int r = gb_surface_popup_check(s, parent, t, policy, anchor, &rect);
    if (r)
        return r;
    if (policy.rules & GB_POPUP_GRAB) {
        struct gb_surface *top = t->seat->popup_grab;
        if (top != parent && top) {
            /* Only this seat's previous grab can be displaced. Close the
             * child below the requested parent, or the unrelated root grab. */
            struct gb_surface *branch = top;
            while (branch->popup->parent->popup && branch->popup->parent != parent)
                branch = branch->popup->parent;
            if (parent->popup && branch->popup->parent != parent)
                return -ESTALE;
            dismiss_surface(branch);
            return -EAGAIN;
        }
        if (parent->popup && top != parent)
            return -ESTALE;
    }
    struct popup_role *p = calloc(1, sizeof(*p));
    if (!p)
        return -ENOMEM;
    p->parent = parent;
    p->seat = t->seat;
    p->policy = policy;
    p->wanted = rect;
    r = create_surface_role(out, s, parent->output->current.identity, c, p, t->serial);
    if (r)
        free(p);
    else
        t->seat = nullptr; /* Transfer the ticket's seat reference to the role. */
    return r;
}
int gb_surface_set_raster_scale(struct gb_surface *v, gb_raster_scale policy)
{
    if (!v || (policy && !gb_scale_canonical(policy)))
        return -EINVAL;
    int r = owned(v->shell);
    if (r || v->status.closed)
        return r ? r : -ESHUTDOWN;
    if (v->notifying || (v->shell->input && v->shell->input->capturing))
        return -EDEADLK;
    v->raster_scale = policy;
    if (geometry(v, v->wl_width, v->wl_height))
        changed(v, GB_SURFACE_MAINTENANCE);
    return 0;
}
int gb_surface_invalidate(struct gb_surface *v, uint64_t content)
{
    if (!v)
        return -EINVAL;
    int result = owned(v->shell);
    if (result < 0)
        return result;
    if (v->status.closed)
        return -ESHUTDOWN;
    if (!content || content < v->status.geometry.content)
        return -ESTALE;
    if (content != v->status.geometry.content) {
        v->status.geometry.content = content;
        v->status.dirty = true;
        changed(v, GB_SURFACE_READY);
    }
    return 0;
}
int gb_surface_repaint(struct gb_surface *v)
{
    if (!v)
        return -EINVAL;
    int r = owned(v->shell);
    if (r || v->status.closed)
        return r ? r : -ESHUTDOWN;
    if (!v->status.dirty) {
        v->status.dirty = true;
        changed(v, GB_SURFACE_READY);
    }
    return 0;
}
int gb_surface_observe(struct gb_surface *v, void (*notify)(void *, unsigned), void *context)
{
    if (!v)
        return -EINVAL;
    int result = owned(v->shell);
    if (result < 0)
        return result;
    if (v->notifying)
        return -EBUSY;
    v->notify = notify;
    v->notify_context = context;
    changed(v, GB_SURFACE_MAINTENANCE);
    return 0;
}
int gb_surface_begin_frame(struct gb_surface *v, struct gb_surface_buffer *buffer,
                           struct gb_frame *frame)
{
    if (!v || !frame)
        return -EINVAL;
    int result = owned(v->shell);
    if (result < 0)
        return result;
    if (v->dmabuf)
        return -EBUSY;
    if (v->status.closed)
        return -ESHUTDOWN;
    if (v->status.error)
        return v->status.error;
    if (!v->status.configured || !v->status.dirty || v->status.frame_pending || v->status.rendering)
        return -EAGAIN;
    if (!buffer || buffer->surface != v || buffer->width != v->status.geometry.pixel_width ||
        buffer->height != v->status.geometry.pixel_height)
        return -EINVAL;
    if (buffer->busy || buffer->rendering)
        return -EAGAIN;
    if (v->next_ticket == UINT64_MAX)
        return -EOVERFLOW;
    v->job = v->status.geometry;
    v->job.ticket = ++v->next_ticket;
    *frame = v->job;
    v->status.rendering = buffer->rendering = true;
    v->render_buffer = buffer;
    return 0;
}
int gb_surface_pace(struct gb_surface *v, uint64_t after)
{
    if (!v)
        return -EINVAL;
    int r = owned(v->shell);
    if (r)
        return r;
    if (v->notifying)
        return -EBUSY;
    if (v->shell->input && v->shell->input->capturing)
        return -EDEADLK;
    if (v->status.closed)
        return -ESHUTDOWN;
    if (v->status.error)
        return v->status.error;
    if (after > v->status.frames)
        return -ESTALE;
    if (after < v->status.frames)
        return 1;
    if (after == UINT64_MAX)
        return -EOVERFLOW;
    if (v->status.frame_pending)
        return 0;
    if (!v->status.configured || v->status.dirty || v->status.rendering)
        return -EINPROGRESS;
    r = credit(v->shell, 20 + (v->ack_pending ? 12 : 0));
    if (r)
        return r;
    struct wl_callback *callback = wl_surface_frame(v->proxy);
    if (!callback)
        return -ENOMEM;
    if (wl_callback_add_listener(callback, &frame_listener, v))
        abort();
    if (v->ack_pending) {
        role_ack(v);
    }
    v->frame_callback = callback;
    v->status.frame_pending = true;
    wl_surface_commit(v->proxy);
    changed(v, GB_SURFACE_READY);
    return 0;
}
static void sw_pres_output(void *data, struct wp_presentation_feedback *fb, struct wl_output *out)
{
    (void)data;
    (void)fb;
    (void)out;
}
static void sw_pres_presented(void *data, struct wp_presentation_feedback *fb, uint32_t hi,
                              uint32_t lo, uint32_t ns, uint32_t refresh, uint32_t shi,
                              uint32_t slo, uint32_t flags)
{
    struct gb_surface *v = data;
    if (v->sw_feedback == fb) {
        v->sw_feedback = nullptr;
        v->last_presentation =
            (struct gb_surface_presentation){.seconds = ((uint64_t)hi << 32) | lo,
                                             .sequence = ((uint64_t)shi << 32) | slo,
                                             .nanoseconds = ns,
                                             .refresh_ns = refresh,
                                             .flags = flags,
                                             .clock_id = v->shell->presentation_clock,
                                             .status = ns < 1000000000 ? 0 : -EPROTO};
        v->has_presentation = true;
    }
    wp_presentation_feedback_destroy(fb);
    changed(v, GB_SURFACE_PRESENTATION);
}
static void sw_pres_discarded(void *data, struct wp_presentation_feedback *fb)
{
    struct gb_surface *v = data;
    if (v->sw_feedback == fb) {
        v->sw_feedback = nullptr;
        v->last_presentation = (struct gb_surface_presentation){
            .clock_id = v->shell->presentation_clock, .status = -ENODATA};
        v->has_presentation = true;
    }
    wp_presentation_feedback_destroy(fb);
    changed(v, GB_SURFACE_PRESENTATION);
}
static const struct wp_presentation_feedback_listener sw_pres_listener = {
    sw_pres_output, sw_pres_presented, sw_pres_discarded};
void gb_shell_request_presentation(struct gb_shell *s)
{
    if (!owned(s))
        s->presentation_requested = true;
}
int gb_surface_take_presentation(struct gb_surface *v, struct gb_surface_presentation *out)
{
    if (!v || !out)
        return -EINVAL;
    int r = owned(v->shell);
    if (r)
        return r;
    if (!v->has_presentation)
        return 0;
    *out = v->last_presentation;
    v->has_presentation = false;
    return 1;
}
static int region_reserve(struct surface_region *r, uint32_t count)
{
    if (count > (UINT32_MAX - 64u) / 24u)
        return -EOVERFLOW;
    if (count > r->desired_cap) {
        size_t bytes;
        if (ckd_mul(&bytes, count, sizeof(*r->desired)))
            return -EOVERFLOW;
        struct region_box *grown = realloc(r->desired, bytes);
        if (!grown)
            return -ENOMEM;
        r->desired = grown;
        r->desired_cap = count;
    }
    if (count > r->committed_cap) {
        size_t bytes;
        if (ckd_mul(&bytes, count, sizeof(*r->committed)))
            return -EOVERFLOW;
        struct region_box *grown = realloc(r->committed, bytes);
        if (!grown)
            return -ENOMEM;
        r->committed = grown;
        r->committed_cap = count;
    }
    return 0;
}
static uint32_t fill_boxes_sp120(struct region_box *dst, const struct gb_sp120_rect *rects,
                                 uint32_t count, gb_raster_scale ui_scale, bool inward)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const struct gb_sp120_rect *rc = &rects[i];
        if (rc->u1 <= rc->u0 || rc->v1 <= rc->v0)
            continue;
        int32_t x0 = scale_fixed_to_i32(rc->u0, 14400, ui_scale, inward);
        int32_t y0 = scale_fixed_to_i32(rc->v0, 14400, ui_scale, inward);
        int32_t x1 = scale_fixed_to_i32(rc->u1, 14400, ui_scale, !inward);
        int32_t y1 = scale_fixed_to_i32(rc->v1, 14400, ui_scale, !inward);
        if (x1 > x0 && y1 > y0)
            dst[n++] = (struct region_box){x0, y0, x1, y1};
    }
    return n;
}
int gb_surface_set_input_rects(struct gb_surface *v, const struct gb_sp120_rect *rects,
                               uint32_t count)
{
    if (!v || (count && !rects))
        return -EINVAL;
    int r = owned(v->shell);
    if (r)
        return r;
    if (v->status.closed)
        return -ESHUTDOWN;
    if (v->popup || v->input_region_mode != 3)
        return 0;
    r = region_reserve(&v->input_region, count);
    if (r)
        return r;
    v->input_region.desired_count =
        fill_boxes_sp120(v->input_region.desired, rects, count, v->ui_scale, false);
    v->input_region.set = true;
    if (surface_input_plan(v, nullptr) != REGION_WIRE_NONE) {
        v->input_region.pending_standalone = true;
        changed(v, GB_SURFACE_MAINTENANCE);
    } else {
        v->input_region.pending_standalone = false;
    }
    return 0;
}
int gb_surface_set_opaque_rects(struct gb_surface *v, const struct gb_sp120_rect *rects,
                                uint32_t count)
{
    if (!v || (count && !rects))
        return -EINVAL;
    int r = owned(v->shell);
    if (r)
        return r;
    if (v->status.closed)
        return -ESHUTDOWN;
    r = region_reserve(&v->opaque_region, count);
    if (r)
        return r;
    v->opaque_region.desired_count =
        fill_boxes_sp120(v->opaque_region.desired, rects, count, v->ui_scale, true);
    v->opaque_region.set = true;
    if (surface_opaque_plan(v, nullptr) != REGION_WIRE_NONE) {
        v->opaque_region.pending_standalone = true;
        changed(v, GB_SURFACE_MAINTENANCE);
    } else {
        v->opaque_region.pending_standalone = false;
    }
    return 0;
}
int gb_surface_stage_frame_regions(struct gb_surface *v, const struct gb_sp120_rect *input_rects,
                                   uint32_t input_count, const struct gb_sp120_rect *opaque_rects,
                                   uint32_t opaque_count)
{
    if (!v || (input_count && !input_rects) || (opaque_count && !opaque_rects))
        return -EINVAL;
    int r = owned(v->shell);
    if (r)
        return r;
    if (v->status.closed)
        return -ESHUTDOWN;
    bool update_input = !v->popup && v->input_region_mode == 3;
    if (update_input) {
        r = region_reserve(&v->input_region, input_count);
        if (r)
            return r;
    }
    r = region_reserve(&v->opaque_region, opaque_count);
    if (r)
        return r;
    if (update_input) {
        v->input_region.desired_count =
            fill_boxes_sp120(v->input_region.desired, input_rects, input_count, v->ui_scale, false);
        v->input_region.set = true;
        v->input_region.pending_standalone = false;
    }
    v->opaque_region.desired_count =
        fill_boxes_sp120(v->opaque_region.desired, opaque_rects, opaque_count, v->ui_scale, true);
    v->opaque_region.set = true;
    v->opaque_region.pending_standalone = false;
    return 0;
}
uint32_t gb_output_effective_subpixel(const struct gb_output_info *info)
{
    if (!info || info->subpixel < 0 || info->subpixel > 5)
        return GB_SUBPIXEL_UNKNOWN;
    if (info->subpixel <= 1 || info->transform < 0 || info->transform > 7)
        return (uint32_t)info->subpixel;
    static constexpr uint8_t map[8][6] = {
        /* NORMAL      */ {0, 1, 2, 3, 4, 5},
        /* 90 CCW      */ {0, 1, 5, 4, 2, 3},
        /* 180         */ {0, 1, 3, 2, 5, 4},
        /* 270 CCW     */ {0, 1, 4, 5, 3, 2},
        /* FLIPPED     */ {0, 1, 3, 2, 4, 5},
        /* FLIPPED_90  */ {0, 1, 4, 5, 2, 3},
        /* FLIPPED_180 */ {0, 1, 2, 3, 5, 4},
        /* FLIPPED_270 */ {0, 1, 5, 4, 3, 2},
    };
    return map[info->transform][info->subpixel];
}
uint32_t gb_surface_subpixel(const struct gb_surface *v)
{
    if (!v || owned(v->shell) || !v->output)
        return GB_SUBPIXEL_UNKNOWN;
    return gb_output_effective_subpixel(&v->output->current);
}
static void apply_frame_geometry_prepared(struct gb_surface *v, const struct gb_frame *frame,
                                          struct prepared_regions *prep)
{
    if (v->popup)
        apply_live_glass(v, frame);
    if (v->blur.effect && v->blur.clear_pending && v->blur.ticket == frame->ticket) {
        ext_background_effect_surface_v1_destroy(v->blur.effect);
        v->blur.effect = nullptr;
        v->blur.clear_pending = false;
    } else if (v->blur.effect && v->blur.region && v->blur.complete &&
               v->blur.ticket == frame->ticket && v->blur.geometry == frame->geometry) {
        ext_background_effect_surface_v1_set_blur_region(v->blur.effect, v->blur.region);
        wl_region_destroy(v->blur.region);
        v->blur.region = nullptr;
    }
    if (v->ack_pending) {
        role_ack(v);
    }
    apply_layer_state_prepared(v, prep);
    if (v->committed_source_width != v->source_width ||
        v->committed_source_height != v->source_height) {
        if (v->source_width)
            wp_viewport_set_source(v->viewport, 0, 0, v->source_width, v->source_height);
        else {
            wl_fixed_t unset = wl_fixed_from_int(-1);
            wp_viewport_set_source(v->viewport, unset, unset, unset, unset);
        }
        v->committed_source_width = v->source_width;
        v->committed_source_height = v->source_height;
    }
    if (v->destination_width != v->wl_width || v->destination_height != v->wl_height) {
        wp_viewport_set_destination(v->viewport, (int32_t)v->wl_width, (int32_t)v->wl_height);
        v->destination_width = v->wl_width;
        v->destination_height = v->wl_height;
    }
}
int gb_surface_finish_frame(struct gb_surface *v, const struct gb_frame *frame,
                            struct gb_surface_buffer *buffer, int status)
{
    return gb_surface_finish_text_frame(v, frame, buffer, status, (struct gb_text_target){},
                                        (struct gb_cursor_rect){}, (struct gb_bytes){}, nullptr);
}
int gb_surface_finish_text_frame(struct gb_surface *v, const struct gb_frame *frame,
                                 struct gb_surface_buffer *buffer, int status,
                                 struct gb_text_target target, struct gb_cursor_rect base,
                                 struct gb_bytes positions, const struct gb_damage *requested)
{
    if (!v || !frame || status > 0 || !gb_cursor_rect_valid(base) || positions.length % 24 ||
        (positions.length && !positions.data))
        return -EINVAL;
    int result = owned(v->shell);
    if (result < 0)
        return result;
    if (v->shell->input && v->shell->input->capturing)
        return -EDEADLK;
    if (!v->status.rendering || !same_frame(frame, &v->job))
        return -ESTALE;
    if (!status && !live_glass_ready(v, frame))
        status = -ENOTSUP;
    if (v->status.frames == UINT64_MAX)
        v->status.error = -EOVERFLOW;
    if (status || v->status.closed || v->status.error ||
        frame->geometry != v->status.geometry.geometry ||
        frame->content < v->status.committed_content) {
        v->status.rendering = false;
        v->render_buffer->rendering = false;
        v->render_buffer = nullptr;
        changed(v, GB_SURFACE_MAINTENANCE);
        return status                                          ? status
               : v->status.error && v->status.error != -ERANGE ? v->status.error
                                                               : -ESTALE;
    }
    if (!buffer || buffer != v->render_buffer || buffer->surface != v ||
        buffer->width != frame->pixel_width || buffer->height != frame->pixel_height)
        return -EINVAL;
    if (buffer->busy || v->status.frame_pending)
        return -EBUSY;
    struct gb_damage damage;
    int color_bytes = color_request_bytes(v, GB_COLOR_SRGB);
    if (color_bytes < 0)
        return color_bytes;
    bool sample_pres = v->shell->presentation_requested && v->shell->managers[PRESENTATION].proxy &&
                       v->shell->clock_known && !v->sw_feedback;
    result = reserve_damage(v, frame, requested, (uint32_t)color_bytes + (sample_pres ? 16u : 0u),
                            &damage);
    if (result < 0)
        return result;
    struct prepared_regions prep = {};
    result = prepare_surface_regions(v, &prep);
    if (result < 0)
        return result;
    struct wp_presentation_feedback *pres =
        sample_pres ? wp_presentation_feedback(v->shell->managers[PRESENTATION].proxy, v->proxy)
                    : nullptr;
    struct wl_callback *callback = wl_surface_frame(v->proxy);
    if (!callback || (sample_pres && !pres)) {
        destroy_prepared_regions(&prep);
        if (pres)
            wp_presentation_feedback_destroy(pres);
        if (callback)
            wl_callback_destroy(callback);
        return -ENOMEM;
    }
    apply_frame_geometry_prepared(v, frame, &prep);
    if (pres) {
        v->sw_feedback = pres;
        if (wp_presentation_feedback_add_listener(pres, &sw_pres_listener, v))
            abort();
    }
    if (wl_callback_add_listener(callback, &frame_listener, v))
        abort();
    if (v->text_input)
        ime_frame_rects(v, target, base, positions);
    color_apply(v, GB_COLOR_SRGB);
    wl_surface_attach(v->proxy, buffer->proxy, 0, 0);
    apply_damage(v, frame, &damage);
    buffer->busy = true;
    ++v->status.attached_buffers;
    v->frame_callback = callback;
    v->status.frame_pending = true;
    wl_surface_commit(v->proxy);
    v->status.rendering = false;
    buffer->rendering = false;
    v->render_buffer = nullptr;
    v->status.committed_content = frame->content;
    v->committed_geometry = frame->geometry;
    v->status.dirty = frame->content != v->status.geometry.content;
    ++v->status.commits;
    changed(v, GB_SURFACE_READY);
    return 0;
}
int gb_surface_get_status(const struct gb_surface *v, struct gb_surface_status *status)
{
    if (!v || !status)
        return -EINVAL;
    int result = owned(v->shell);
    if (result < 0)
        return result;
    struct gb_wayland_stats io;
    result = gb_wayland_get_stats(v->shell->connection, &io);
    if (result)
        return result;
    *status = v->status;
    status->output_ready = !status->closed && io.output_credit >= frame_commit_bytes(v);
    return 0;
}
int gb_surface_close(struct gb_surface *v)
{
    if (!v)
        return -EINVAL;
    int result = owned(v->shell);
    if (result < 0)
        return result;
    if (v->shell->input && v->shell->input->capturing)
        return -EDEADLK;
    if (v->status.closed)
        return 0;
    dismiss_surface(v);
    return 0;
}
static int close_proxies(struct gb_surface *v)
{
    if (!v->proxy)
        return 0;
    if (v->popup_children)
        return -EBUSY;
    int result = credit(v->shell, (v->blur.region ? 8u : 0u) + (v->blur.effect ? 8u : 0u) +
                                      (v->popup && v->popup->glass.group ? 8u : 0u) +
                                      (v->popup ? 40u : 32u) + (v->color ? 8u : 0u));
    if (result < 0)
        return result;
    if (v->popup && v->popup->glass.group) {
        gaybar_live_glass_group_v2_destroy(v->popup->glass.group);
        v->popup->glass.group = nullptr;
    }
    if (v->blur.region) {
        wl_region_destroy(v->blur.region);
        v->blur.region = nullptr;
    }
    if (v->blur.effect) {
        ext_background_effect_surface_v1_destroy(v->blur.effect);
        v->blur.effect = nullptr;
    }
    if (v->frame_callback) {
        wl_callback_destroy(v->frame_callback);
        v->frame_callback = nullptr;
        v->status.frame_pending = false;
    }
    if (v->sw_feedback) {
        wp_presentation_feedback_destroy(v->sw_feedback);
        v->sw_feedback = nullptr;
    }
    if (v->color) {
        wp_color_management_surface_v1_destroy(v->color);
        v->color = nullptr;
    }
    if (v->popup)
        popup_unlink(v);
    else
        zwlr_layer_surface_v1_destroy(v->layer);
    wp_fractional_scale_v1_destroy(v->fractional);
    wp_viewport_destroy(v->viewport);
    wl_surface_destroy(v->proxy);
    v->proxy = nullptr;
    v->layer = nullptr;
    v->fractional = nullptr;
    v->viewport = nullptr;
    return 0;
}
int gb_surface_destroy(struct gb_surface **handle)
{
    if (!handle)
        return -EINVAL;
    struct gb_surface *v = *handle;
    if (!v)
        return 0;
    int result = owned(v->shell);
    if (result < 0)
        return result;
    if (v->shell->input && v->shell->input->capturing)
        return -EDEADLK;
    if (!v->status.closed || v->status.rendering || v->buffers || v->dmabuf || v->popup_children ||
        v->control_queued || v->notifying)
        return -EBUSY;
    result = close_proxies(v);
    if (result < 0)
        return result;
    struct gb_surface **link = &v->shell->surfaces;
    while (*link != v)
        link = &(*link)->next;
    *link = v->next;
    output_release(v->output);
    wm_panel_plan_free(&v->blur.plan);
    v->blur.plan_valid = false;
    free(v->input_region.desired);
    free(v->input_region.committed);
    free(v->opaque_region.desired);
    free(v->opaque_region.committed);
    free(v);
    *handle = nullptr;
    return 0;
}
static void buffer_release(void *data, struct wl_buffer *proxy)
{
    (void)proxy;
    struct gb_surface_buffer *b = data;
    if (!b->busy) {
        b->surface->status.error = -EPROTO;
        changed(b->surface, GB_SURFACE_MAINTENANCE);
        return;
    }
    b->busy = false;
    --b->surface->status.attached_buffers;
    ++b->surface->status.releases;
    struct gb_surface *v = b->surface;
    changed(v, GB_SURFACE_BUFFER_RELEASED |
                   (v->status.closed || b->width != v->status.geometry.pixel_width ||
                            b->height != v->status.geometry.pixel_height
                        ? GB_SURFACE_MAINTENANCE
                        : GB_SURFACE_READY));
}
static const struct wl_buffer_listener buffer_listener = {buffer_release};
int gb_shm_pool_create(struct gb_shm_pool **out, struct gb_shell *s, int fd)
{
    if (!out)
        return -EINVAL;
    *out = nullptr;
    int result = owned(s);
    if (result < 0)
        return result;
    if (fd < 0)
        return -EINVAL;
    if (s->stopping)
        return -ESHUTDOWN;
    if (s->pools == UINT32_MAX)
        return -EOVERFLOW;
    result = gb_shell_require(s, GB_SHELL_SHM);
    if (result < 0)
        return result;
    struct stat info;
    if (fstat(fd, &info) < 0)
        return -errno;
    int seals = fcntl(fd, F_GET_SEALS);
    if (seals < 0)
        return -errno;
    if ((seals & (F_SEAL_SHRINK | F_SEAL_GROW)) != (F_SEAL_SHRINK | F_SEAL_GROW))
        return -EPERM;
    if (!S_ISREG(info.st_mode) || info.st_size <= 0 || info.st_size > INT32_MAX)
        return -EINVAL;
    struct gb_shm_pool *pool = calloc(1, sizeof(*pool));
    if (!pool)
        return -ENOMEM;
    result = credit(s, 20);
    if (result < 0) {
        free(pool);
        return result;
    }
    pool->proxy = wl_shm_create_pool(s->managers[SHM].proxy, fd, (int32_t)info.st_size);
    if (!pool->proxy) {
        free(pool);
        return -ENOMEM;
    }
    pool->shell = s;
    pool->size = (uint32_t)info.st_size;
    ++s->pools;
    *out = pool;
    return 0;
}
int gb_shm_pool_destroy(struct gb_shm_pool **handle)
{
    if (!handle)
        return -EINVAL;
    struct gb_shm_pool *pool = *handle;
    if (!pool)
        return 0;
    int result = owned(pool->shell);
    if (result < 0)
        return result;
    if (pool->buffers)
        return -EBUSY;
    result = credit(pool->shell, 8);
    if (result < 0)
        return result;
    wl_shm_pool_destroy(pool->proxy);
    --pool->shell->pools;
    free(pool);
    *handle = nullptr;
    return 0;
}
int gb_surface_buffer_create(struct gb_surface_buffer **out, struct gb_surface *v,
                             struct gb_shm_pool *pool, uint64_t offset, uint32_t width,
                             uint32_t height, uint32_t stride)
{
    if (!out)
        return -EINVAL;
    *out = nullptr;
    if (!v || !pool || !width || !height || width > INT32_MAX || height > INT32_MAX ||
        stride > INT32_MAX || stride < (uint64_t)width * 4 || stride % 4 || offset > INT32_MAX ||
        offset % 4)
        return -EINVAL;
    int result = owned(v->shell);
    if (result < 0)
        return result;
    if (pool->shell != v->shell)
        return -EXDEV;
    if (v->status.closed)
        return -ESHUTDOWN;
    if (v->buffers == UINT32_MAX || pool->buffers == UINT32_MAX)
        return -EOVERFLOW;
    uint64_t end;
    if (ckd_mul(&end, stride, height) || ckd_add(&end, end, offset) || end > pool->size)
        return -EINVAL;
    struct gb_surface_buffer *b = calloc(1, sizeof(*b));
    if (!b)
        return -ENOMEM;
    result = credit(v->shell, 32);
    if (result < 0) {
        free(b);
        return result;
    }
    b->proxy = wl_shm_pool_create_buffer(pool->proxy, (int32_t)offset, (int32_t)width,
                                         (int32_t)height, (int32_t)stride, WL_SHM_FORMAT_ARGB8888);
    if (!b->proxy) {
        free(b);
        return -ENOMEM;
    }
    b->surface = v;
    b->pool = pool;
    b->width = width;
    b->height = height;
    if (wl_buffer_add_listener(b->proxy, &buffer_listener, b))
        abort();
    ++v->buffers;
    ++pool->buffers;
    *out = b;
    return 0;
}
bool gb_surface_buffer_writable(const struct gb_surface_buffer *b)
{
    return b && owned(b->surface->shell) == 0 && !b->busy && !b->rendering;
}
int gb_surface_buffer_destroy(struct gb_surface_buffer **handle)
{
    if (!handle)
        return -EINVAL;
    struct gb_surface_buffer *b = *handle;
    if (!b)
        return 0;
    int result = owned(b->surface->shell);
    if (result < 0)
        return result;
    if (b->busy || b->rendering)
        return -EBUSY;
    result = credit(b->surface->shell, 8);
    if (result < 0)
        return result;
    wl_buffer_destroy(b->proxy);
    --b->surface->buffers;
    --b->pool->buffers;
    free(b);
    *handle = nullptr;
    return 0;
}
#include "dmabuf_private.h"
