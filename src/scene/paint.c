#include "paint.h"
#include "model/text.h"
#include "render/text.h"
#include "worker/wire.h"
#include <errno.h>
#include <float.h>
#include <limits.h>
#include <math.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>

enum { NO_RCLIP = UINT32_MAX };

struct gb_visual_style gb_visual_style_default(void)
{
    return (struct gb_visual_style){.opacity = 1.0f, .transition_mask = GB_TRANS_ALL};
}

bool gb_visual_style_is_plain(const struct gb_visual_style *s)
{
    if (!s)
        return true;
    if (s->opacity != 1.0f || s->flags || s->gradient_count || s->shadow_count ||
        s->transition_duration_ns || s->marquee_speed != 0.0f)
        return false;
    for (unsigned i = 0; i < 4; ++i)
        if (s->border_radius[i] != 0.0f || s->border_width[i] != 0.0f)
            return false;
    return true;
}

static bool valid_color(struct gb_linear_color c)
{
    return isfinite(c.r) && isfinite(c.g) && isfinite(c.b) && isfinite(c.a) && c.a >= 0.0f &&
           c.a <= 1.0f;
}

int gb_visual_style_validate(const struct gb_visual_style *s)
{
    if (!s)
        return -EINVAL;
    if (!isfinite(s->opacity) || s->opacity < 0.0f || s->opacity > 1.0f ||
        !isfinite(s->gradient_angle_rad) || s->pad0 || !isfinite(s->marquee_speed) ||
        s->marquee_speed < 0.0f || s->marquee_speed > 2000.0f || (s->flags & ~0xffu) ||
        (((s->flags & GB_VISUAL_HAS_MARQUEE) != 0) != (s->marquee_speed > 0.0f)) ||
        s->gradient_count > GB_MAX_GRADIENT_STOPS || s->shadow_count > GB_MAX_BOX_SHADOWS ||
        s->transition_easing > GB_EASE_CUBIC_BEZIER ||
        (s->transition_mask & ~(uint32_t)GB_TRANS_ALL))
        return -EINVAL;
    for (unsigned i = 0; i < 4; ++i) {
        if (!isfinite(s->border_radius[i]) || s->border_radius[i] < 0.0f ||
            !isfinite(s->border_width[i]) || s->border_width[i] < 0.0f ||
            !isfinite(s->transition_bezier[i]) || !valid_color(s->border_color[i]))
            return -EINVAL;
    }
    if (s->transition_easing == GB_EASE_CUBIC_BEZIER &&
        (s->transition_bezier[0] < 0.0f || s->transition_bezier[0] > 1.0f ||
         s->transition_bezier[2] < 0.0f || s->transition_bezier[2] > 1.0f))
        return -EINVAL;
    if (!valid_color(s->background_linear) || !valid_color(s->foreground_linear) ||
        !valid_color(s->decoration_linear))
        return -EINVAL;
    if ((s->flags & GB_VISUAL_HAS_GRADIENT) && s->gradient_count < 2)
        return -EINVAL;
    for (unsigned i = 0; i < s->gradient_count; ++i) {
        const struct gb_gradient_stop *st = &s->gradient_stops[i];
        if (!valid_color(st->color) || !isfinite(st->offset) || st->offset < 0.0f ||
            st->offset > 1.0f || st->pad || (i && st->offset < s->gradient_stops[i - 1].offset))
            return -EINVAL;
    }
    for (unsigned i = 0; i < s->shadow_count; ++i) {
        const struct gb_box_shadow_spec *sh = &s->shadows[i];
        if (!isfinite(sh->offset_x) || !isfinite(sh->offset_y) || !isfinite(sh->blur_radius) ||
            sh->blur_radius < 0.0f || !isfinite(sh->spread) || !valid_color(sh->color) ||
            sh->inset > 1u || sh->pad)
            return -EINVAL;
    }
    return 0;
}

static float read_f32_le(const uint8_t *p)
{
    uint32_t bits = gb_get_u32(p);
    float f;
    memcpy(&f, &bits, sizeof(f));
    return f;
}

static int validate_provider_commands(const uint8_t *bytes, const uint8_t *cp, uint32_t cmds,
                                      uint32_t nodes, struct gb_text_validator *text)
{
    for (uint32_t k = 0; k < cmds; ++k) {
        struct gb_provider_cmd c;
        memcpy(&c, cp + (size_t)k * sizeof(c), sizeof(c));
        uint32_t op = c.kind & GB_PROV_CMD_KIND_MASK;
        uint32_t sflags = c.kind & ~GB_PROV_CMD_KIND_MASK;
        if (c.node >= nodes || op < GB_PROV_CMD_RECT || op > GB_PROV_CMD_TEXT ||
            (sflags & ~GB_PROV_STYLE_ALL) != 0 || (op == GB_PROV_CMD_LINE && sflags != 0) ||
            (op == GB_PROV_CMD_RECT && (sflags & ~GB_PROV_STYLE_PIXEL_SNAP) != 0)) {
            return -EPROTO;
        }
        if (!isfinite(c.x) || !isfinite(c.y) || !isfinite(c.w) || !isfinite(c.h) ||
            !isfinite(c.radius) || c.radius < 0.0f || !isfinite(c.stroke_width) ||
            c.stroke_width < 0.0f || !valid_color(c.color)) {
            return -ERANGE;
        }
        if (op == GB_PROV_CMD_RECT && (c.w < 0.0f || c.h < 0.0f)) {
            return -ERANGE;
        }
        if (op == GB_PROV_CMD_TEXT) {
            if (c.w < 0.0f) {
                return -ERANGE;
            }
            if (c.text_offset > text->bytes || c.text_len > text->bytes - c.text_offset) {
                return -EPROTO;
            }
            uint32_t field = (uint32_t)((size_t)(cp - bytes) + (size_t)k * sizeof(c) +
                                        offsetof(struct gb_provider_cmd, text_offset));
            int r = gb_text_accept(text, c.text_offset, c.text_len, field);
            if (r)
                return r;
        } else if (c.text_offset || c.text_len) {
            return -EPROTO;
        }
    }
    uint32_t source_offset;
    return gb_text_finish(text, &source_offset);
}

int gb_provider_subtree_validate(struct gb_bytes blob)
{
    if (!blob.length)
        return 0;
    if (!blob.data || blob.length < GB_PROVIDER_SUBTREE_HEADER)
        return -EPROTO;
    uint32_t flags = gb_get_u32(blob.data + 4);
    if (gb_get_u32(blob.data) != GB_PROVIDER_SUBTREE_MAGIC ||
        (flags & ~(uint32_t)GB_PROVIDER_SUBTREE_HAS_CARET) || gb_get_u32(blob.data + 52) != 0)
        return -EPROTO;
    float min_w = read_f32_le(blob.data + 8), pref_w = read_f32_le(blob.data + 12),
          max_w = read_f32_le(blob.data + 16);
    float min_h = read_f32_le(blob.data + 20), pref_h = read_f32_le(blob.data + 24),
          max_h = read_f32_le(blob.data + 28);
    float bx = read_f32_le(blob.data + 32), by = read_f32_le(blob.data + 36);
    if (!isfinite(min_w) || min_w < 0.0f || !isfinite(pref_w) || pref_w < min_w ||
        !isfinite(max_w) || max_w < pref_w || !isfinite(min_h) || min_h < 0.0f ||
        !isfinite(pref_h) || pref_h < min_h || !isfinite(max_h) || max_h < pref_h ||
        !isfinite(bx) || !isfinite(by))
        return -ERANGE;
    uint32_t nodes = gb_get_u32(blob.data + 40), cmds = gb_get_u32(blob.data + 44),
             tbytes = gb_get_u32(blob.data + 48);
    if (cmds && !nodes)
        return -EPROTO;
    uint64_t node_bytes = (uint64_t)nodes * sizeof(struct gb_provider_node);
    uint64_t cmd_bytes = (uint64_t)cmds * sizeof(struct gb_provider_cmd);
    size_t caret_bytes = (flags & GB_PROVIDER_SUBTREE_HAS_CARET) ? 16u : 0u;
    uint64_t expected = GB_PROVIDER_SUBTREE_HEADER + node_bytes + cmd_bytes + tbytes + caret_bytes;
    if (blob.length != expected)
        return -EPROTO;
    if (caret_bytes) {
        const uint8_t *cp = blob.data + expected - 16u;
        float cx = read_f32_le(cp), cy = read_f32_le(cp + 4), cw = read_f32_le(cp + 8),
              ch = read_f32_le(cp + 12);
        if (!isfinite(cx) || !isfinite(cy) || !isfinite(cw) || cw < 0.0f || !isfinite(ch) ||
            ch < 0.0f)
            return -ERANGE;
    }
    const uint8_t *np = blob.data + GB_PROVIDER_SUBTREE_HEADER;
    /* Parent IDs decrease strictly. Even UINT32_MAX finite binary32 offsets
     * plus an extent cannot overflow binary64 (magnitude below 2^161). */
    static_assert(FLT_RADIX == 2 && DBL_MAX_EXP > FLT_MAX_EXP + 33);
    for (uint32_t i = 0; i < nodes; ++i) {
        struct gb_provider_node n;
        memcpy(&n, np + (size_t)i * sizeof(n), sizeof(n));
        if (i == 0) {
            if (n.parent != UINT32_MAX) {
                return -ELOOP;
            }
        } else if (n.parent >= i) {
            return -ELOOP;
        }
        if (!isfinite(n.x) || !isfinite(n.y) || !isfinite(n.width) || n.width < 0.0f ||
            !isfinite(n.height) || n.height < 0.0f || !isfinite(n.radius) || n.radius < 0.0f ||
            n.clip > 1u || n.reserved != 0) {
            return n.clip > 1u || n.reserved != 0 ? -EPROTO : -ERANGE;
        }
    }
    const uint8_t *cp = np + node_bytes;
    const uint8_t *tp = cp + cmd_bytes;
    struct gb_text_validator text = gb_text_begin(blob.data, tp, tbytes, cmds, nullptr);
    int r = validate_provider_commands(blob.data, cp, cmds, nodes, &text);
    free(text.workspace);
    return r;
}

void gb_provider_view_measure(struct gb_provider_view view, struct gb_geometry_measurement *out)
{
    struct gb_bytes blob = view.bytes;
    if (!blob.length) {
        *out = (struct gb_geometry_measurement){};
        return;
    }
    *out = (struct gb_geometry_measurement){
        .content = {{(double)read_f32_le(blob.data + 8), (double)read_f32_le(blob.data + 12),
                     (double)read_f32_le(blob.data + 16)},
                    {(double)read_f32_le(blob.data + 20), (double)read_f32_le(blob.data + 24),
                     (double)read_f32_le(blob.data + 28)}},
        .baseline = {(double)read_f32_le(blob.data + 32), (double)read_f32_le(blob.data + 36)}};
}
int gb_provider_subtree_measure(struct gb_bytes blob, struct gb_geometry_measurement *out)
{
    if (!out)
        return -EINVAL;
    int r = gb_provider_subtree_validate(blob);
    if (!r)
        gb_provider_view_measure((struct gb_provider_view){blob}, out);
    return r;
}
bool gb_provider_view_caret(struct gb_provider_view view, float rect[4])
{
    struct gb_bytes blob = view.bytes;
    if (!blob.length || !(gb_get_u32(blob.data + 4) & GB_PROVIDER_SUBTREE_HAS_CARET))
        return false;
    const uint8_t *p = blob.data + blob.length - 16;
    for (unsigned i = 0; i < 4; ++i)
        rect[i] = read_f32_le(p + i * 4);
    return true;
}
int gb_provider_subtree_caret(struct gb_bytes blob, float rect[4])
{
    if (!rect)
        return -EINVAL;
    int r = gb_provider_subtree_validate(blob);
    return r ? r : (int)gb_provider_view_caret((struct gb_provider_view){blob}, rect);
}

struct paint_box_override {
    uint64_t node;
    struct gb_layout_log_box sp120;
    struct gb_layout_phys_box phys;
};

struct paint_extras {
    struct gb_material_box *materials;
    uint32_t count, capacity;
    struct paint_box_override overrides[];
};
/* Command ranges share the allocation, leaving the first plane in
 * exactly the layout used by the hit image. No per-draw owner tag. */
static constexpr size_t material_bytes =
    sizeof(struct gb_material_box) + sizeof(struct gb_material_content);
static struct gb_material_content *material_ranges(struct paint_extras *e)
{
    return (struct gb_material_content *)(e->materials + e->capacity);
}
struct gb_paint_frame {
    struct gb_geometry_frame *geometry;
    void *owner;
    void (*release)(void *);
    uint64_t scene, generation, references;
    uint8_t *commands;
    size_t size, capacity;
    gb_raster_scale phys_scale;
    struct gb_layout_log_box *regions;
    struct paint_extras *extras;
    uint32_t draws, texts, clips;
    uint32_t hits : 29, hit_test : 1, has_phys : 1, scale_locked : 1;
    uint32_t input_count, opaque_count, regions_cap;
    uint32_t override_count;
};
static_assert(sizeof(struct gb_paint_frame) == 128);
struct rclip_spec {
    double rx, ry, rw, rh;
    float radii[4];
    uint32_t parent_rclip;
    struct gb_layout_log_box opaque_safe_sp120;
};
struct clip {
    double left, top, right, bottom;
    uint32_t rclip_id;
};
struct continuation {
    uint64_t at, end;
    double left, top, right, bottom;
    uint32_t rclip_id;
    uint8_t direct;
    uint8_t pop_layer;
    bool anc_opaque, close_material;
};
static_assert(sizeof(struct continuation) == 56);
struct builder {
    struct gb_paint_frame *frame;
    const struct gb_paint_source *source;
    struct continuation *stack;
    size_t depth, capacity, budget;
    struct rclip_spec *rclips;
    size_t rclip_count, rclip_cap;
    uint64_t *layer_nodes;
    size_t layer_nodes_len, layer_nodes_cap;
    struct clip current, emitted;
    uint32_t layer_depth, open_material;
    double viewport[2];
    struct gb_layout_log_box vp_sp120;
    bool anc_opaque;
    const struct gb_workspace_reclaimer *reclaimer;
    gb_raster_scale scale;
};

static inline int32_t paint_d_to_sp120(double lpx)
{
    if (!isfinite(lpx))
        return 0;
    double scaled = lpx * 120.0;
    if (scaled >= (double)INT32_MAX)
        return INT32_MAX;
    if (scaled <= (double)INT32_MIN)
        return INT32_MIN;
    return (int32_t)llround(scaled);
}

static inline int32_t paint_snap_sp120(int32_t u_sp, gb_raster_scale scale)
{
    if (!gb_scale_valid(scale))
        return gb_layout_ref_snap_sp120(u_sp, GB_LAYOUT_SCALE_1X);
    if ((scale & gb_scale_tag) == 0u && scale <= (uint64_t)INT32_MAX)
        return gb_layout_ref_snap_sp120(u_sp, (int32_t)scale);
    return gb_layout_ref_snap_f64(u_sp, gb_scale_factor(scale));
}

static inline struct gb_layout_phys_box paint_snap_box(struct gb_layout_log_box lb,
                                                       gb_raster_scale scale)
{
    int32_t x0 = paint_snap_sp120(lb.u0, scale);
    int32_t y0 = paint_snap_sp120(lb.v0, scale);
    int32_t x1 = paint_snap_sp120(lb.u1, scale);
    int32_t y1 = paint_snap_sp120(lb.v1, scale);
    return (struct gb_layout_phys_box){x0, y0, x1 > x0 ? x1 : x0, y1 > y0 ? y1 : y0};
}

static inline struct gb_layout_log_box paint_box_intersect(struct gb_layout_log_box a,
                                                           struct gb_layout_log_box b)
{
    int32_t u0 = a.u0 > b.u0 ? a.u0 : b.u0;
    int32_t v0 = a.v0 > b.v0 ? a.v0 : b.v0;
    int32_t u1 = a.u1 < b.u1 ? a.u1 : b.u1;
    int32_t v1 = a.v1 < b.v1 ? a.v1 : b.v1;
    return (struct gb_layout_log_box){u0, v0, u1 > u0 ? u1 : u0, v1 > v0 ? v1 : v0};
}

static inline bool paint_box_contains(struct gb_layout_log_box outer,
                                      struct gb_layout_log_box inner)
{
    return outer.u0 <= inner.u0 && outer.v0 <= inner.v0 && outer.u1 >= inner.u1 &&
           outer.v1 >= inner.v1;
}

static bool paint_bg_is_opaque(uint32_t background, const struct gb_visual_style *v)
{
    if (v && (v->flags & GB_VISUAL_HAS_GRADIENT) && v->gradient_count >= 2) {
        for (unsigned i = 0; i < v->gradient_count; ++i)
            if (v->gradient_stops[i].color.a < 1.0f)
                return false;
        return true;
    }
    if (v && (v->flags & GB_VISUAL_HAS_BG_LINEAR))
        return v->background_linear.a >= 1.0f;
    return (background >> 24) == 0xffu;
}

static size_t frame_extra_bytes(const struct gb_paint_frame *f)
{
    return (size_t)f->regions_cap * sizeof(*f->regions) +
           (f->extras ? sizeof(*f->extras) + (size_t)f->extras->capacity * material_bytes +
                            (size_t)f->override_count * sizeof(struct paint_box_override)
                      : 0);
}

static size_t builder_aux_bytes(const struct builder *b)
{
    return b->rclip_cap * sizeof(*b->rclips) + b->layer_nodes_cap * sizeof(*b->layer_nodes) +
           frame_extra_bytes(b->frame);
}

static int resize_commands(struct gb_paint_frame *f, size_t capacity)
{
    size_t hits = (size_t)f->hits * sizeof(struct gb_paint_hit), old = f->capacity;
    if (!capacity) {
        free(f->commands);
        f->commands = nullptr;
        f->capacity = 0;
        return 0;
    }
    if (hits && capacity < old)
        memmove(f->commands + capacity - hits, f->commands + old - hits, hits);
    uint8_t *grown = realloc(f->commands, capacity);
    if (!grown) {
        if (hits && capacity < old)
            memmove(f->commands + old - hits, f->commands + capacity - hits, hits);
        return -ENOMEM;
    }
    if (hits && capacity > old)
        memmove(grown + capacity - hits, grown + old - hits, hits);
    f->commands = grown;
    f->capacity = capacity;
    return 0;
}

static int compact_builder_slack(struct builder *b)
{
    size_t cmd_used = b->frame->size + (size_t)b->frame->hits * sizeof(struct gb_paint_hit);
    if (cmd_used < b->frame->capacity) {
        int r = resize_commands(b->frame, cmd_used);
        if (r)
            return r;
    }
    size_t stk_used = b->depth * sizeof(*b->stack);
    if (b->depth < b->capacity) {
        void *compact = nullptr;
        if (stk_used) {
            compact = realloc(b->stack, stk_used);
            if (!compact)
                return -ENOMEM;
        } else {
            free(b->stack);
        }
        b->stack = compact;
        b->capacity = b->depth;
    }
    return 0;
}

static inline int32_t paint_clamp_i32(int64_t v)
{
    return v < INT32_MIN ? INT32_MIN : (v > INT32_MAX ? INT32_MAX : (int32_t)v);
}

static int64_t paint_radius_inset_sp120(float r)
{
    if (!(r > 0.0f) || !isfinite(r))
        return 0;
    double c = ceil((double)r);
    /* Any inset >= 4.8e9 sp120 (> INT32_MAX - INT32_MIN) collapses every int32_t box to empty. */
    if (c >= 40000000.0)
        return INT64_C(4800000000);
    return (int64_t)c * INT64_C(120);
}

static size_t builder_live_bytes(const struct builder *b)
{
    return sizeof(*b->frame) + builder_aux_bytes(b) + b->frame->capacity +
           b->capacity * sizeof(*b->stack);
}
static int admit_extra(struct builder *b, size_t bytes)
{
    size_t need;
    if (ckd_add(&need, builder_live_bytes(b), bytes))
        return -EOVERFLOW;
    if (need <= b->budget)
        return 0;
    int r = compact_builder_slack(b);
    if (r)
        return r;
    return gb_workspace_grow(b->reclaimer, builder_live_bytes(b) + bytes, &b->budget);
}
static int append_material(struct builder *b, uint64_t source, double radius,
                           struct gb_layout_log_box rect)
{
    if (rect.u0 >= rect.u1 || rect.v0 >= rect.v1)
        return 0;
    struct gb_paint_frame *f = b->frame;
    if (!f->extras) {
        int r = admit_extra(b, sizeof(*f->extras));
        if (r)
            return r;
        f->extras = calloc(1, sizeof(*f->extras));
        if (!f->extras)
            return -ENOMEM;
    }
    struct paint_extras *e = f->extras;
    if (e->count == e->capacity) {
        if (e->count == UINT32_MAX)
            return -EOVERFLOW;
        uint32_t next = !e->count ? 1 : e->count <= UINT32_MAX / 2 ? e->count * 2 : UINT32_MAX;
        if ((size_t)(next - e->count) > (b->budget - builder_live_bytes(b)) / material_bytes)
            next = e->count + 1;
        int r = admit_extra(b, (size_t)(next - e->capacity) * material_bytes);
        if (r)
            return r;
        void *grown = realloc(e->materials, (size_t)next * material_bytes);
        if (!grown)
            return -ENOMEM;
        e->materials = grown;
        if (e->count)
            memmove(e->materials + next, material_ranges(e),
                    (size_t)e->count * sizeof(struct gb_material_content));
        e->capacity = next;
    }
    /* Until the subtree closes, the unused end points back to the
     * enclosing material. The continuation only needs a single bit. */
    material_ranges(e)[e->count] = (struct gb_material_content){f->size, b->open_material};
    e->materials[e->count++] = (struct gb_material_box){source, radius, rect};
    b->open_material = e->count;
    return 0;
}

static void close_material(struct builder *b)
{
    struct gb_material_content *range = &material_ranges(b->frame->extras)[b->open_material - 1u];
    b->open_material = (uint32_t)range->end;
    range->end = b->frame->size;
}

static int append_region_rect(struct builder *b, struct gb_layout_log_box rect, bool is_opaque)
{
    if (rect.u1 <= rect.u0 || rect.v1 <= rect.v0)
        return 0;
    struct gb_paint_frame *f = b->frame;
    if (is_opaque) {
        uint32_t cnt = f->opaque_count;
        if (cnt > 0u) {
            uint32_t scan = cnt < 16u ? cnt : 16u;
            const struct gb_layout_log_box *base = f->regions + (f->regions_cap - cnt);
            for (uint32_t i = 0; i < scan; ++i)
                if (paint_box_contains(base[i], rect))
                    return 0;
        }
    } else {
        uint32_t cnt = f->input_count;
        uint32_t start = cnt > 16u ? cnt - 16u : 0u;
        for (uint32_t i = start; i < cnt; ++i)
            if (paint_box_contains(f->regions[i], rect))
                return 0;
    }
    uint32_t total = f->input_count + f->opaque_count;
    if (total == UINT32_MAX)
        return -EOVERFLOW;
    if (total == f->regions_cap) {
        size_t old_cap = f->regions_cap;
        size_t next =
            old_cap ? (old_cap <= UINT32_MAX / 2u ? old_cap * 2u : (size_t)old_cap + 1u) : 2u;
        size_t add_bytes, cur_used, required;
        if (ckd_mul(&add_bytes, next - old_cap, sizeof(struct gb_layout_log_box)))
            return -EOVERFLOW;
        cur_used =
            sizeof(*f) + builder_aux_bytes(b) + f->capacity + b->capacity * sizeof(*b->stack);
        if (ckd_add(&required, cur_used, add_bytes))
            return -EOVERFLOW;
        if (required > b->budget) {
            /* Try exact +1 growth first, then compact stack/command slack before growing quota. */
            next = old_cap + 1u;
            add_bytes = sizeof(struct gb_layout_log_box);
            if (ckd_add(&required, cur_used, add_bytes))
                return -EOVERFLOW;
            if (required > b->budget) {
                int r = compact_builder_slack(b);
                if (r)
                    return r;
                cur_used = sizeof(*f) + builder_aux_bytes(b) + f->capacity +
                           b->capacity * sizeof(*b->stack);
                if (ckd_add(&required, cur_used, add_bytes))
                    return -EOVERFLOW;
                if (required > b->budget) {
                    r = gb_workspace_grow(b->reclaimer, required, &b->budget);
                    if (r)
                        return r;
                }
            }
        }
        size_t new_bytes;
        if (ckd_mul(&new_bytes, next, sizeof(struct gb_layout_log_box)))
            return -EOVERFLOW;
        struct gb_layout_log_box *grown = realloc(f->regions, new_bytes);
        if (!grown)
            return -ENOMEM;
        if (f->opaque_count > 0u) {
            memmove(grown + (next - f->opaque_count), grown + (old_cap - f->opaque_count),
                    (size_t)f->opaque_count * sizeof(struct gb_layout_log_box));
        }
        f->regions = grown;
        f->regions_cap = (uint32_t)next;
    }
    if (is_opaque) {
        ++f->opaque_count;
        f->regions[f->regions_cap - f->opaque_count] = rect;
    } else {
        f->regions[f->input_count++] = rect;
    }
    return 0;
}

static int append_box_override(struct builder *b, uint64_t node, struct gb_layout_log_box sp120,
                               struct gb_layout_phys_box phys)
{
    struct gb_paint_frame *f = b->frame;
    if (f->override_count == UINT32_MAX)
        return -EOVERFLOW;
    size_t add = sizeof(struct paint_box_override) + (f->extras ? 0 : sizeof(*f->extras));
    int r = admit_extra(b, add);
    if (r)
        return r;
    size_t bytes =
        sizeof(*f->extras) + ((size_t)f->override_count + 1) * sizeof(struct paint_box_override);
    bool fresh = !f->extras;
    struct paint_extras *grown = realloc(f->extras, bytes);
    if (!grown)
        return -ENOMEM;
    if (fresh)
        *grown = (struct paint_extras){};
    f->extras = grown;
    grown->overrides[f->override_count++] = (struct paint_box_override){node, sp120, phys};
    return 0;
}

static int reserve(struct builder *b, bool stack, size_t wanted)
{
    size_t unit = stack ? sizeof(*b->stack) : 1;
    size_t old = stack ? b->capacity : b->frame->capacity;
    if (wanted <= old)
        return 0;
    size_t aux = builder_aux_bytes(b);
    size_t other =
        sizeof(*b->frame) + aux + (stack ? b->frame->capacity : b->capacity * sizeof(*b->stack));
    if (other > b->budget || wanted > (b->budget - other) / unit) {
        size_t used = stack ? b->frame->size + (size_t)b->frame->hits * sizeof(struct gb_paint_hit)
                            : b->depth * sizeof(*b->stack);
        other = sizeof(*b->frame) + aux + used;
        size_t incoming, required;
        if (ckd_mul(&incoming, wanted, unit) || ckd_add(&required, other, incoming))
            return -EOVERFLOW;
        int r = gb_workspace_grow(b->reclaimer, required, &b->budget);
        if (r)
            return r;
        if (stack) {
            r = resize_commands(b->frame, used);
            if (r)
                return r;
        } else {
            void *compact = nullptr;
            if (used) {
                compact = realloc(b->stack, used);
                if (!compact)
                    return -ENOMEM;
            } else
                free(b->stack);
            b->stack = compact;
            b->capacity = b->depth;
        }
    }
    size_t limit = (b->budget - other) / unit;
    if (!stack)
        limit &= ~(size_t)7;
    size_t next = old ? (old <= limit / 2 ? old * 2 : limit) : (stack ? 8 : 1024);
    if (next < wanted)
        next = wanted;
    if (next > limit)
        next = limit;
    if (stack) {
        void *grown = realloc(b->stack, next * unit);
        if (!grown)
            return -ENOMEM;
        b->stack = grown;
        b->capacity = next;
    } else
        return resize_commands(b->frame, next);
    return 0;
}

static int push_rclip(struct builder *b, struct rclip_spec spec, uint32_t *out_id)
{
    if (b->rclip_count >= NO_RCLIP)
        return -EOVERFLOW;
    if (b->rclip_count == b->rclip_cap) {
        size_t next = b->rclip_cap ? b->rclip_cap * 2 : 4;
        size_t add_bytes, base_used, required;
        if (ckd_mul(&add_bytes, next - b->rclip_cap, sizeof(*b->rclips)))
            return -EOVERFLOW;
        base_used = sizeof(*b->frame) + builder_aux_bytes(b) + b->frame->capacity +
                    b->capacity * sizeof(*b->stack);
        if (ckd_add(&required, base_used, add_bytes))
            return -EOVERFLOW;
        if (required > b->budget) {
            int r = gb_workspace_grow(b->reclaimer, required, &b->budget);
            if (r)
                return r;
        }
        struct rclip_spec *grown = realloc(b->rclips, next * sizeof(*b->rclips));
        if (!grown)
            return -ENOMEM;
        b->rclips = grown;
        b->rclip_cap = next;
    }
    uint32_t id = (uint32_t)b->rclip_count++;
    b->rclips[id] = spec;
    *out_id = id;
    return 0;
}

static int push_layer_node(struct builder *b, uint64_t node)
{
    if (b->layer_nodes_len == b->layer_nodes_cap) {
        size_t next = b->layer_nodes_cap ? b->layer_nodes_cap * 2 : 4;
        size_t add_bytes, base_used, required;
        if (ckd_mul(&add_bytes, next - b->layer_nodes_cap, sizeof(*b->layer_nodes)))
            return -EOVERFLOW;
        base_used = sizeof(*b->frame) + builder_aux_bytes(b) + b->frame->capacity +
                    b->capacity * sizeof(*b->stack);
        if (ckd_add(&required, base_used, add_bytes))
            return -EOVERFLOW;
        if (required > b->budget) {
            int r = gb_workspace_grow(b->reclaimer, required, &b->budget);
            if (r)
                return r;
        }
        uint64_t *grown = realloc(b->layer_nodes, next * sizeof(*b->layer_nodes));
        if (!grown)
            return -ENOMEM;
        b->layer_nodes = grown;
        b->layer_nodes_cap = next;
    }
    b->layer_nodes[b->layer_nodes_len++] = node;
    return 0;
}

static int append(struct builder *b, const void *record, size_t size)
{
    size_t wanted;
    if (ckd_add(&wanted, b->frame->size, (size_t)b->frame->hits * sizeof(struct gb_paint_hit)) ||
        ckd_add(&wanted, wanted, size))
        return -EOVERFLOW;
    int r = reserve(b, false, wanted);
    if (r)
        return r;
    memcpy(b->frame->commands + b->frame->size, record, size);
    b->frame->size += size;
    return 0;
}

static int append_hit(struct builder *b, struct gb_paint_hit hit)
{
    struct gb_paint_frame *f = b->frame;
    size_t hits, wanted;
    if (f->hits >= (UINT32_C(1) << 29) - 1u || ckd_mul(&hits, (size_t)f->hits + 1u, sizeof(hit)) ||
        ckd_add(&wanted, f->size, hits))
        return -EOVERFLOW;
    int r = reserve(b, false, wanted);
    if (r)
        return r;
    memcpy(f->commands + f->capacity - hits, &hit, sizeof(hit));
    ++f->hits;
    return 0;
}

static bool same_clip(struct clip a, struct clip b)
{
    return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom &&
           a.rclip_id == b.rclip_id;
}

static int emit_clip_if_needed(struct builder *b, uint64_t node)
{
    if (same_clip(b->current, b->emitted))
        return 0;
    int r;
    if (isinf(b->current.left) && b->current.rclip_id == NO_RCLIP) {
        struct gb_paint_header state = {.node = node, .kind = GB_PAINT_RESET};
        r = append(b, &state, sizeof(state));
        if (r)
            return r;
    } else if (b->current.rclip_id != NO_RCLIP) {
        const struct rclip_spec *rc = &b->rclips[b->current.rclip_id];
        struct gb_paint_rclip state = {
            .header = {.node = node, .kind = GB_PAINT_RCLIP, .value = b->current.rclip_id},
            .x = b->current.left,
            .y = b->current.top,
            .width = b->current.right - b->current.left,
            .height = b->current.bottom - b->current.top,
            .rx = rc->rx,
            .ry = rc->ry,
            .rwidth = rc->rw,
            .rheight = rc->rh,
            .parent_rclip = rc->parent_rclip};
        memcpy(state.radii, rc->radii, sizeof(state.radii));
        r = append(b, &state, sizeof(state));
        if (r)
            return r;
        ++b->frame->clips;
    } else {
        struct gb_paint_rect state = {.header = {.node = node, .kind = GB_PAINT_CLIP},
                                      .x = b->current.left,
                                      .y = b->current.top,
                                      .width = b->current.right - b->current.left,
                                      .height = b->current.bottom - b->current.top};
        r = append(b, &state, sizeof(state));
        if (r)
            return r;
        ++b->frame->clips;
    }
    b->emitted = b->current;
    return 0;
}

static int draw(struct builder *b, uint64_t node, const void *record, size_t size)
{
    int r = emit_clip_if_needed(b, node);
    if (r)
        return r;
    r = append(b, record, size);
    if (!r) {
        struct gb_paint_header h;
        memcpy(&h, record, sizeof(h));
        if (b->layer_depth == 0) {
            ++b->frame->draws;
            b->frame->texts += (uint32_t)(h.kind == GB_PAINT_TEXT || h.kind == GB_PAINT_TEXT_EXT ||
                                          h.kind == GB_PAINT_PROVIDER);
        }
    }
    return r;
}

static long double sample_extent(double logical, gb_raster_scale scale)
{
    if (logical >= 0 && logical <= UINT32_MAX && (uint32_t)logical == logical) {
        uint32_t extent = gb_scale_extent(scale, (uint32_t)logical);
        if (extent || logical == 0.0)
            return extent;
    }
    double multiplier = scale & gb_scale_tag ? gb_scale_factor(scale) : (double)scale;
    unsigned divisor = scale & gb_scale_tag ? 1u : 120u;
    long double extent = (long double)logical * (long double)multiplier / (long double)divisor;
    long double rounded = ceill(extent);
    if (extent == rounded && rounded <= UINT32_MAX &&
        fma(logical, multiplier, -(double)rounded * divisor) > 0)
        return rounded + 1;
    return rounded;
}

static int select_pixels(const struct gb_pixel_family *family, double width, double height,
                         gb_raster_scale scale, uint32_t *selected)
{
    if (!family || !family->count)
        return -EINVAL;
    *selected = 0;
    if (family->count == 1)
        return 0;
    static_assert(LDBL_MAX_EXP > 4 * DBL_MAX_EXP + 32);
    long double w = sample_extent(width, scale), h = sample_extent(height, scale);
    long double w2 = w * w, h2 = h * h, best_samples = -1, best_fit = 0;
    uint64_t best_area = 0;
    for (uint32_t i = 0; i < family->count; ++i) {
        struct gb_pixel_representation p;
        int r = gb_pixels_at(family, i, &p);
        if (r)
            return r;
        uint64_t area = (uint64_t)p.width * p.height;
        long double aspect = (long double)p.width / p.height;
        long double fit = fminl(w2 / aspect, h2 * aspect);
        long double samples = fminl((long double)area, fit);
        if (samples > best_samples || (samples == best_samples &&
                                       (fit > best_fit || (fit == best_fit && area < best_area)))) {
            *selected = i;
            best_samples = samples;
            best_fit = fit;
            best_area = area;
        }
    }
    return 0;
}

static bool has_box_paint(uint32_t background, const struct gb_visual_style *v)
{
    if (!v)
        return (background >> 24) != 0;
    if ((background >> 24) != 0)
        return true;
    if ((v->flags & GB_VISUAL_HAS_BG_LINEAR) && v->background_linear.a > 0.0f)
        return true;
    if ((v->flags & GB_VISUAL_HAS_GRADIENT) && v->gradient_count >= 2)
        return true;
    if (v->flags & GB_VISUAL_HAS_BORDER) {
        for (unsigned i = 0; i < 4; ++i)
            if (v->border_width[i] > 0.0f && v->border_color[i].a > 0.0f)
                return true;
    }
    return false;
}

static bool needs_rich_box(const struct gb_visual_style *v)
{
    if (!v)
        return false;
    if (v->flags & (GB_VISUAL_HAS_BG_LINEAR | GB_VISUAL_HAS_GRADIENT | GB_VISUAL_HAS_BORDER |
                    GB_VISUAL_HAS_RADIUS))
        return true;
    for (unsigned i = 0; i < 4; ++i)
        if (v->border_radius[i] > 0.0f || v->border_width[i] > 0.0f)
            return true;
    return false;
}

static int close_layer(struct builder *b, uint64_t node)
{
    struct gb_paint_header pop = {.node = node, .kind = GB_PAINT_LAYER_POP};
    int r = append(b, &pop, sizeof(pop));
    if (r)
        return r;
    b->emitted = b->current;
    if (--b->layer_depth == 0) {
        ++b->frame->draws;
        ++b->frame->texts; /* One picture slot for the composited group. */
    }
    return 0;
}

static int visit(struct builder *b, uint64_t index, uint64_t *next)
{
    const struct gb_layout_input *input = gb_geometry_frame_input(b->frame->geometry);
    struct gb_geometry_box box;
    struct gb_layout_node node;
    int r = gb_geometry_frame_box(b->frame->geometry, index, &box);
    if (r || (box.flags & GB_GEOMETRY_HIDDEN))
        return r;
    r = gb_layout_input_node(input, index, &node);
    if (r)
        return r;
    if (node.kind != GB_VIEW_ROW && node.kind != GB_VIEW_COLUMN && node.kind != GB_VIEW_GRID &&
        node.kind != GB_VIEW_OVERLAY && node.kind != GB_VIEW_SCROLL &&
        node.kind != GB_VIEW_TRIBAND && node.kind != GB_VIEW_FITS && node.kind != GB_VIEW_TEXT &&
        node.kind != GB_VIEW_IMAGE && node.kind != GB_VIEW_PROVIDER)
        return -ENOTSUP;
    struct gb_paint_item item = {0};
    r = b->source->item(b->source->owner, index, node.source, &item);
    if (r)
        return r < 0 ? r : -EPROTO;
    if ((node.style->flags & GB_BOX_FOLLOWER) && b->source->follower)
        b->source->follower(b->source->owner, index, &item);
    if ((node.kind != GB_VIEW_TEXT && item.text) || (node.kind != GB_VIEW_IMAGE && item.image) ||
        (node.kind != GB_VIEW_PROVIDER && item.provider_subtree.length))
        return -EINVAL;
    const struct gb_visual_style *vis = item.visual;
    struct gb_visual_style merged_vis;
    const struct gb_box_ext *ext = gb_box_style_ext(node.style);
    bool any_ext_border = false;
    for (unsigned i = 0; i < 4; ++i)
        any_ext_border |= ext->border[i] > 0.0;
    if (vis && (r = gb_visual_style_validate(vis)))
        return r;
    if (any_ext_border) {
        merged_vis = vis ? *vis : gb_visual_style_default();
        for (unsigned i = 0; i < 4; ++i)
            merged_vis.border_width[i] = (float)ext->border[i];
        merged_vis.flags |= GB_VISUAL_HAS_BORDER;
        vis = &merged_vis;
    }
    if (vis && vis->opacity == 0.0f)
        return 0; /* Fully transparent subtree emits neither ink nor hit-targets. */

    /* Apply optional follower sp120/phys box override before hit/region/draw emission. */
    struct gb_layout_log_box node_sp;
    if (item.has_box_override) {
        node_sp = item.box_override_sp120;
        box.x = (double)node_sp.u0 / 120.0;
        box.y = (double)node_sp.v0 / 120.0;
        box.width = fmax(0.0, (double)((int64_t)node_sp.u1 - (int64_t)node_sp.u0) / 120.0);
        box.height = fmax(0.0, (double)((int64_t)node_sp.v1 - (int64_t)node_sp.v0) / 120.0);
        struct gb_layout_phys_box ovr_phys =
            item.has_box_override_phys ? item.box_override_phys : paint_snap_box(node_sp, b->scale);
        if ((r = append_box_override(b, index, node_sp, ovr_phys)))
            return r;
    } else if (gb_geometry_frame_has_phys(b->frame->geometry)) {
        node_sp = gb_geometry_frame_sp120(b->frame->geometry, index);
    } else {
        int32_t u0 = paint_d_to_sp120(box.x), v0 = paint_d_to_sp120(box.y);
        int32_t u1 = paint_d_to_sp120(box.x + box.width);
        int32_t v1 = paint_d_to_sp120(box.y + box.height);
        node_sp = (struct gb_layout_log_box){u0, v0, u1 > u0 ? u1 : u0, v1 > v0 ? v1 : v0};
    }

    /* Single-pass clipped outward input_rects_sp120 & inward corner-inset opaque_rects_sp120 */
    struct gb_layout_log_box clip_sp = b->vp_sp120;
    if (isfinite(b->current.left)) {
        struct gb_layout_log_box cur_sp = {
            paint_d_to_sp120(b->current.left), paint_d_to_sp120(b->current.top),
            paint_d_to_sp120(b->current.right), paint_d_to_sp120(b->current.bottom)};
        clip_sp = paint_box_intersect(clip_sp, cur_sp);
    }
    bool material = false;
    if (node.style->flags & GB_BOX_GLASS) {
        double radius = -1;
        if (node.style->flags & GB_BOX_GLASS_ROUNDED) {
            radius = vis ? (double)vis->border_radius[0] : 0;
            for (unsigned i = 1; vis && i < 4; ++i)
                if ((double)vis->border_radius[i] != radius)
                    return -ENOTSUP;
        }
        uint32_t outer = b->open_material;
        if ((r = append_material(b, node.source, radius, paint_box_intersect(node_sp, clip_sp))))
            return r;
        material = b->open_material != outer;
    }
    bool is_interactive = item.interactive == GB_PAINT_INTERACTIVE_YES ||
                          (item.interactive == GB_PAINT_INTERACTIVE_AUTO && b->frame->hit_test);
    if (is_interactive) {
        struct gb_layout_log_box in_sp = paint_box_intersect(node_sp, clip_sp);
        if (in_sp.u1 > in_sp.u0 && in_sp.v1 > in_sp.v0) {
            if ((r = append_region_rect(b, in_sp, false)))
                return r;
        }
    }
    bool saved_anc_opaque = b->anc_opaque;
    bool eff_opaque = saved_anc_opaque && !(vis && vis->opacity < 1.0f);
    if (eff_opaque && paint_bg_is_opaque(item.background, vis)) {
        float max_r = 0.0f;
        if (vis) {
            for (unsigned i = 0; i < 4; ++i)
                if (vis->border_radius[i] > max_r)
                    max_r = vis->border_radius[i];
        }
        int64_t inset_sp = paint_radius_inset_sp120(max_r);
        int64_t iu0 = (int64_t)node_sp.u0 + inset_sp;
        int64_t iv0 = (int64_t)node_sp.v0 + inset_sp;
        int64_t iu1 = (int64_t)node_sp.u1 - inset_sp;
        int64_t iv1 = (int64_t)node_sp.v1 - inset_sp;
        if (iu1 > iu0 && iv1 > iv0) {
            struct gb_layout_log_box op_sp = {paint_clamp_i32(iu0), paint_clamp_i32(iv0),
                                              paint_clamp_i32(iu1), paint_clamp_i32(iv1)};
            op_sp = paint_box_intersect(op_sp, clip_sp);
            if (b->current.rclip_id != NO_RCLIP)
                op_sp =
                    paint_box_intersect(op_sp, b->rclips[b->current.rclip_id].opaque_safe_sp120);
            if (op_sp.u1 > op_sp.u0 && op_sp.v1 > op_sp.v0) {
                if ((r = append_region_rect(b, op_sp, true)))
                    return r;
            }
        }
    }

    if (b->frame->hit_test) {
        double left = fmax(0, fmax(b->current.left, box.x));
        double top = fmax(0, fmax(b->current.top, box.y));
        double right = fmin(b->viewport[0], fmin(b->current.right, box.x + box.width));
        double bottom = fmin(b->viewport[1], fmin(b->current.bottom, box.y + box.height));
        if (left < right && top < bottom) {
            struct gb_paint_hit hit = {index, {left, top, right, bottom}};
            if ((r = append_hit(b, hit)))
                return r;
        }
    }
    bool pushed_layer = vis && vis->opacity < 1.0f;
    if (pushed_layer) {
        b->anc_opaque = false;
        if ((r = emit_clip_if_needed(b, index)))
            return r;
        struct gb_paint_layer layer = {.header = {.node = index, .kind = GB_PAINT_LAYER_PUSH},
                                       .x = box.x,
                                       .y = box.y,
                                       .width = box.width,
                                       .height = box.height,
                                       .opacity = vis->opacity};
        if ((r = append(b, &layer, sizeof(layer))))
            return r;
        ++b->layer_depth;
    }
    /* 1. Outer shadows (drawn under ancestor clip before box fill). */
    if (vis && vis->shadow_count) {
        for (unsigned si = 0; si < vis->shadow_count; ++si) {
            if (vis->shadows[si].inset || vis->shadows[si].color.a <= 0.0f)
                continue;
            struct gb_paint_box sh_cmd = {
                .header = {.node = index, .kind = GB_PAINT_SHADOW, .value = si},
                .x = box.x,
                .y = box.y,
                .width = box.width,
                .height = box.height,
                .background = item.background,
                .visual = *vis};
            if ((r = draw(b, index, &sh_cmd, sizeof(sh_cmd))))
                return r;
        }
    }
    /* 2. Box background / linear-gradient / border. */
    if (has_box_paint(item.background, vis)) {
        if (needs_rich_box(vis)) {
            struct gb_paint_box bcmd = {.header = {.node = index, .kind = GB_PAINT_BOX},
                                        .x = box.x,
                                        .y = box.y,
                                        .width = box.width,
                                        .height = box.height,
                                        .background = item.background,
                                        .visual = *vis};
            if ((r = draw(b, index, &bcmd, sizeof(bcmd))))
                return r;
        } else {
            struct gb_paint_rect rect = {
                .header = {.node = index, .kind = GB_PAINT_FILL, .value = item.background},
                .x = box.x,
                .y = box.y,
                .width = box.width,
                .height = box.height};
            if ((r = draw(b, index, &rect, sizeof(rect))))
                return r;
        }
    }
    /* 3. Inset shadows (drawn inside padding box). */
    if (vis && vis->shadow_count) {
        for (unsigned si = 0; si < vis->shadow_count; ++si) {
            if (!vis->shadows[si].inset || vis->shadows[si].color.a <= 0.0f)
                continue;
            struct gb_paint_box sh_cmd = {
                .header = {.node = index, .kind = GB_PAINT_SHADOW, .value = si},
                .x = box.x,
                .y = box.y,
                .width = box.width,
                .height = box.height,
                .background = item.background,
                .visual = *vis};
            if ((r = draw(b, index, &sh_cmd, sizeof(sh_cmd))))
                return r;
        }
    }
    struct clip saved = b->current;
    bool clips = node.kind == GB_VIEW_SCROLL || node.style->overflow == GB_BOX_CLIP ||
                 node.style->overflow == GB_BOX_SCROLL || node.style->overflow == GB_BOX_ELLIPSIS;
    if (clips) {
        double bw_t = vis ? (double)vis->border_width[0] : 0.0;
        double bw_r = vis ? (double)vis->border_width[1] : 0.0;
        double bw_b = vis ? (double)vis->border_width[2] : 0.0;
        double bw_l = vis ? (double)vis->border_width[3] : 0.0;
        double cl = box.x + bw_l, ct = box.y + bw_t;
        double cr = fmax(cl, box.x + box.width - bw_r);
        double cb = fmax(ct, box.y + box.height - bw_b);
        b->current.left = fmax(b->current.left, cl);
        b->current.top = fmax(b->current.top, ct);
        b->current.right = fmax(b->current.left, fmin(b->current.right, cr));
        b->current.bottom = fmax(b->current.top, fmin(b->current.bottom, cb));
        bool any_rad = vis && (vis->border_radius[0] > 0.0f || vis->border_radius[1] > 0.0f ||
                               vis->border_radius[2] > 0.0f || vis->border_radius[3] > 0.0f);
        if (any_rad) {
            float rads[4] = {(float)fmax(0.0, (double)vis->border_radius[0] - fmax(bw_t, bw_l)),
                             (float)fmax(0.0, (double)vis->border_radius[1] - fmax(bw_t, bw_r)),
                             (float)fmax(0.0, (double)vis->border_radius[2] - fmax(bw_b, bw_r)),
                             (float)fmax(0.0, (double)vis->border_radius[3] - fmax(bw_b, bw_l))};
            float max_rc = 0.0f;
            for (unsigned i = 0; i < 4; ++i)
                if (rads[i] > max_rc)
                    max_rc = rads[i];
            int64_t r_inset = paint_radius_inset_sp120(max_rc);
            int64_t su0 = (int64_t)paint_d_to_sp120(cl) + r_inset;
            int64_t sv0 = (int64_t)paint_d_to_sp120(ct) + r_inset;
            int64_t su1 = (int64_t)paint_d_to_sp120(cr) - r_inset;
            int64_t sv1 = (int64_t)paint_d_to_sp120(cb) - r_inset;
            struct gb_layout_log_box safe = {0};
            if (su1 > su0 && sv1 > sv0) {
                safe = (struct gb_layout_log_box){paint_clamp_i32(su0), paint_clamp_i32(sv0),
                                                  paint_clamp_i32(su1), paint_clamp_i32(sv1)};
                if (saved.rclip_id != NO_RCLIP)
                    safe = paint_box_intersect(safe, b->rclips[saved.rclip_id].opaque_safe_sp120);
            }
            struct rclip_spec rc = {.rx = cl,
                                    .ry = ct,
                                    .rw = cr - cl,
                                    .rh = cb - ct,
                                    .radii = {rads[0], rads[1], rads[2], rads[3]},
                                    .parent_rclip = saved.rclip_id,
                                    .opaque_safe_sp120 = safe};
            if ((r = push_rclip(b, rc, &b->current.rclip_id)))
                return r;
        }
    }
    if (node.kind == GB_VIEW_TEXT) {
        if ((r = gb_text_run_validate(item.text)))
            return r;
        double tx = box.x + box.padding[3], ty = box.y + box.padding[0];
        double tw = fmax(0, box.width - box.padding[1] - box.padding[3]);
        double th = fmax(0, box.height - box.padding[0] - box.padding[2]);
        if (!isfinite(tx) || !isfinite(ty))
            return -ERANGE;
        uint32_t tflags = 0;
        if (node.style->overflow == GB_BOX_ELLIPSIS)
            tflags |= GB_PAINT_TEXT_ELLIPSIS;
        if (vis && (vis->flags & GB_VISUAL_HAS_FG_LINEAR))
            tflags |= GB_PAINT_TEXT_LINEAR_FG;
        if (vis && (vis->flags & GB_VISUAL_HAS_DEC_LINEAR))
            tflags |= GB_PAINT_TEXT_LINEAR_DEC;
        if (item.marquee_cycle > 0.0) {
            if (!isfinite(item.marquee_offset) || item.marquee_offset < 0.0 ||
                !isfinite(item.marquee_cycle))
                return -ERANGE;
            tflags |= GB_PAINT_TEXT_MARQUEE;
        }
        if (tflags) {
            struct gb_paint_text_ext command = {
                .header = {.node = index, .kind = GB_PAINT_TEXT_EXT, .value = tflags},
                .x = tx,
                .y = ty,
                .width = tw,
                .height = th,
                .run = item.text,
                .fg_linear = vis ? vis->foreground_linear : (struct gb_linear_color){0},
                .dec_linear = vis ? vis->decoration_linear : (struct gb_linear_color){0},
                .marquee_offset = (tflags & GB_PAINT_TEXT_MARQUEE) ? item.marquee_offset : 0.0,
                .marquee_cycle = (tflags & GB_PAINT_TEXT_MARQUEE) ? item.marquee_cycle : 0.0};
            if ((r = draw(b, index, &command, sizeof(command))))
                return r;
        } else {
            struct gb_paint_text command = {.header = {.node = index, .kind = GB_PAINT_TEXT},
                                            .x = tx,
                                            .y = ty,
                                            .width = tw,
                                            .run = item.text};
            if ((r = draw(b, index, &command, sizeof(command))))
                return r;
        }
    } else if (node.kind == GB_VIEW_IMAGE && item.image) {
        const struct gb_pixel_family *family = gb_pixel_asset_family(item.image->asset);
        uint32_t representation = item.image->representation;
        if (!family || (representation != GB_PIXEL_AUTO && representation >= family->count))
            return -EINVAL;
        struct gb_paint_image command = {
            .header = {.node = index, .kind = GB_PAINT_IMAGE},
            .x = box.x + box.padding[3],
            .y = box.y + box.padding[0],
            .width = fmax(0, box.width - box.padding[1] - box.padding[3]),
            .height = fmax(0, box.height - box.padding[0] - box.padding[2]),
            .asset = item.image->asset};
        if (!isfinite(command.x) || !isfinite(command.y))
            return -ERANGE;
        if (command.width != 0.0 && command.height != 0.0) {
            if (representation == GB_PIXEL_AUTO) {
                r = select_pixels(family, command.width, command.height, b->scale, &representation);
                if (r)
                    return r;
                if (family->count > 1)
                    b->frame->scale_locked = 1u;
            }
            command.header.value = representation;
            if ((r = draw(b, index, &command, sizeof(command))))
                return r;
        }
    } else if (node.kind == GB_VIEW_PROVIDER && item.provider_subtree.length) {
        if (!item.provider_admitted && (r = gb_provider_subtree_validate(item.provider_subtree)))
            return r;
        double px = box.x + box.padding[3], py = box.y + box.padding[0];
        double pw = fmax(0, box.width - box.padding[1] - box.padding[3]);
        double ph = fmax(0, box.height - box.padding[0] - box.padding[2]);
        if (!isfinite(px) || !isfinite(py))
            return -ERANGE;
        if (pw > 0 && ph > 0) {
            struct clip prev_clip = b->current;
            b->current.left = fmax(b->current.left, px);
            b->current.top = fmax(b->current.top, py);
            b->current.right = fmax(b->current.left, fmin(b->current.right, px + pw));
            b->current.bottom = fmax(b->current.top, fmin(b->current.bottom, py + ph));
            struct gb_paint_provider pcmd = {.header = {.node = index, .kind = GB_PAINT_PROVIDER},
                                             .x = px,
                                             .y = py,
                                             .width = pw,
                                             .height = ph,
                                             .data = item.provider_subtree.data,
                                             .length = item.provider_subtree.length,
                                             .identity = item.provider_identity};
            r = draw(b, index, &pcmd, sizeof(pcmd));
            b->current = prev_clip;
            if (r)
                return r;
        }
    }
    if (node.children) {
        struct gb_layout_children cursor;
        gb_layout_input_children(input, index, &node, &cursor);
        *next = gb_layout_input_next(input, &cursor);
        if (!same_clip(saved, b->current) || node.children > 1 || pushed_layer || material) {
            if (b->depth == SIZE_MAX || (r = reserve(b, true, b->depth + 1)))
                return b->depth == SIZE_MAX ? -EOVERFLOW : r;
            if (pushed_layer && (r = push_layer_node(b, index)))
                return r;
            b->stack[b->depth++] = (struct continuation){.at = cursor.at,
                                                         .end = cursor.end,
                                                         .left = saved.left,
                                                         .top = saved.top,
                                                         .right = saved.right,
                                                         .bottom = saved.bottom,
                                                         .rclip_id = saved.rclip_id,
                                                         .direct = cursor.direct ? 1u : 0u,
                                                         .pop_layer = pushed_layer ? 1u : 0u,
                                                         .anc_opaque = saved_anc_opaque,
                                                         .close_material = material};
        }
        return 0;
    }
    b->current = saved;
    b->anc_opaque = saved_anc_opaque;
    if (pushed_layer && (r = close_layer(b, index)))
        return r;
    if (material)
        close_material(b);
    return 0;
}

int gb_paint_prepare_reclaim(struct gb_geometry_frame *geometry,
                             const struct gb_paint_source *source, uint64_t scene,
                             uint64_t generation, gb_raster_scale scale, size_t budget,
                             const struct gb_workspace_reclaimer *reclaimer,
                             struct gb_paint_frame **out, struct gb_geometry_error *error)
{
    if (!geometry || !source || !source->item || !source->acquire || !source->release || !scene ||
        !generation || !gb_scale_canonical(scale) || !out || !gb_geometry_frame_count(geometry))
        return -EINVAL;
    int admitted = gb_workspace_grow(reclaimer, sizeof(struct gb_paint_frame), &budget);
    if (admitted)
        return admitted;
    struct gb_paint_frame *frame = calloc(1, sizeof(*frame));
    if (!frame)
        return -ENOMEM;
    *frame = (struct gb_paint_frame){.geometry = geometry,
                                     .owner = source->owner,
                                     .release = source->release,
                                     .hit_test = source->hit_test ? 1u : 0u,
                                     .has_phys = 1u,
                                     .phys_scale = scale,
                                     .scene = scene,
                                     .generation = generation,
                                     .references = 1};
    gb_geometry_frame_acquire(geometry);
    source->acquire(source->owner);
    struct clip unbounded = {.left = -HUGE_VAL,
                             .top = -HUGE_VAL,
                             .right = HUGE_VAL,
                             .bottom = HUGE_VAL,
                             .rclip_id = NO_RCLIP};
    struct builder b = {.frame = frame,
                        .source = source,
                        .scale = scale,
                        .budget = budget,
                        .current = unbounded,
                        .emitted = unbounded,
                        .anc_opaque = true,
                        .reclaimer = reclaimer};
    gb_geometry_frame_viewport(geometry, b.viewport);
    b.vp_sp120 = (struct gb_layout_log_box){0, 0, paint_d_to_sp120(b.viewport[0]),
                                            paint_d_to_sp120(b.viewport[1])};
    if (b.vp_sp120.u1 < 0)
        b.vp_sp120.u1 = 0;
    if (b.vp_sp120.v1 < 0)
        b.vp_sp120.v1 = 0;
    const struct gb_layout_input *input = gb_geometry_frame_input(geometry);
    uint64_t node = 0;
    int r;
    for (;;) {
        uint64_t next = UINT64_MAX;
        r = visit(&b, node, &next);
        if (r)
            break;
        while (next == UINT64_MAX && b.depth) {
            struct continuation *c = &b.stack[b.depth - 1];
            struct gb_layout_children cur = {.at = c->at, .end = c->end, .direct = c->direct != 0};
            next = gb_layout_input_next(input, &cur);
            c->at = cur.at;
            c->end = cur.end;
            c->direct = cur.direct ? 1u : 0u;
            if (next == UINT64_MAX) {
                b.current = (struct clip){c->left, c->top, c->right, c->bottom, c->rclip_id};
                b.anc_opaque = c->anc_opaque;
                bool pop = c->pop_layer != 0;
                bool material = c->close_material;
                --b.depth;
                if (pop) {
                    uint64_t lnode = b.layer_nodes[--b.layer_nodes_len];
                    if ((r = close_layer(&b, lnode)))
                        break;
                }
                if (material)
                    close_material(&b);
            } else if (b.depth == 1 && !c->pop_layer && !c->close_material && cur.at >= cur.end) {
                /* Last child of root with no pending work. */
                --b.depth;
            }
        }
        if (r || next == UINT64_MAX)
            break;
        node = next;
    }
    free(b.rclips);
    free(b.layer_nodes);
    free(b.stack);
    if (r) {
        if (error) {
            struct gb_layout_node failed;
            *error = (struct gb_geometry_error){r, node, UINT64_MAX};
            if (!gb_layout_input_node(input, node, &failed))
                error->source = failed.source;
        }
        gb_paint_frame_release(frame);
    } else {
        struct gb_paint_frame *old = *out;
        *out = frame;
        gb_paint_frame_release(old);
        if (error)
            *error = (struct gb_geometry_error){0};
    }
    return r;
}

int gb_paint_prepare(struct gb_geometry_frame *geometry, const struct gb_paint_source *source,
                     uint64_t scene, uint64_t generation, size_t budget,
                     struct gb_paint_frame **out, struct gb_geometry_error *error)
{
    return gb_paint_prepare_reclaim(geometry, source, scene, generation, 120, budget, nullptr, out,
                                    error);
}

void gb_paint_frame_acquire(struct gb_paint_frame *frame)
{
    if (frame && frame->references++ == UINT64_MAX)
        abort();
}

void gb_paint_frame_release(struct gb_paint_frame *frame)
{
    if (!frame || --frame->references)
        return;
    frame->release(frame->owner);
    gb_geometry_frame_release(frame->geometry);
    if (frame->extras)
        free(frame->extras->materials);
    free(frame->regions);
    free(frame->extras);
    free(frame->commands);
    free(frame);
}

void gb_paint_frame_rebind_owner(struct gb_paint_frame *frame, void *owner,
                                 void (*acquire)(void *owner), void (*release)(void *owner))
{
    if (!frame || !acquire || !release)
        return;
    acquire(owner);
    frame->release(frame->owner);
    frame->owner = owner;
    frame->release = release;
}

const void *gb_paint_frame_commands(const struct gb_paint_frame *frame, size_t *bytes)
{
    if (bytes)
        *bytes = frame ? frame->size : 0;
    return frame ? frame->commands : nullptr;
}

uint64_t gb_paint_frame_scene(const struct gb_paint_frame *frame)
{
    return frame ? frame->scene : 0;
}

gb_raster_scale gb_paint_frame_scale(const struct gb_paint_frame *frame)
{
    return frame && frame->scale_locked ? frame->phys_scale : 0;
}

uint64_t gb_paint_frame_generation(const struct gb_paint_frame *frame)
{
    return frame ? frame->generation : 0;
}

const struct gb_geometry_frame *gb_paint_frame_geometry(const struct gb_paint_frame *frame)
{
    return frame ? frame->geometry : nullptr;
}

size_t gb_paint_frame_allocation(const struct gb_paint_frame *frame)
{
    return frame ? sizeof(*frame) + frame->capacity + frame_extra_bytes(frame) : 0;
}

uint64_t gb_paint_frame_hit_count(const struct gb_paint_frame *frame)
{
    return frame ? frame->hits : 0;
}

const struct gb_paint_hit *gb_paint_frame_hits(const struct gb_paint_frame *frame)
{
    return frame && frame->hits && frame->commands
               ? (const void *)(frame->commands + frame->capacity -
                                (size_t)frame->hits * sizeof(struct gb_paint_hit))
               : nullptr;
}

uint32_t gb_paint_material_count(const struct gb_paint_frame *f)
{
    return f && f->extras ? f->extras->count : 0;
}
const struct gb_material_box *gb_paint_material_boxes(const struct gb_paint_frame *f)
{
    return f && f->extras ? f->extras->materials : nullptr;
}
struct gb_material_content gb_paint_material_content(const struct gb_paint_frame *f,
                                                     uint32_t ordinal)
{
    if (ordinal >= gb_paint_material_count(f))
        return (struct gb_material_content){};
    return material_ranges(f->extras)[ordinal];
}
bool gb_paint_material_only(const struct gb_paint_frame *f)
{
    return gb_paint_material_count(f) && !f->hit_test;
}
bool gb_paint_frame_same_hits(const struct gb_paint_frame *a, const struct gb_paint_frame *b)
{
    if (!a || !b || a->scene != b->scene || a->hit_test != b->hit_test || a->hits != b->hits ||
        gb_paint_material_count(a) != gb_paint_material_count(b) ||
        (gb_paint_material_count(a) &&
         memcmp(a->extras->materials, b->extras->materials,
                (size_t)a->extras->count * sizeof(*a->extras->materials))))
        return false;
    if (gb_paint_material_only(a)) {
        double av[2], bv[2];
        gb_geometry_frame_viewport(a->geometry, av);
        gb_geometry_frame_viewport(b->geometry, bv);
        return gb_geometry_frame_count(a->geometry) == gb_geometry_frame_count(b->geometry) &&
               av[0] == bv[0] && av[1] == bv[1];
    }
    if (a->override_count != b->override_count)
        return false;
    for (uint32_t i = 0; i < a->override_count; ++i) {
        if (a->extras->overrides[i].node != b->extras->overrides[i].node ||
            a->extras->overrides[i].sp120.u0 != b->extras->overrides[i].sp120.u0 ||
            a->extras->overrides[i].sp120.v0 != b->extras->overrides[i].sp120.v0 ||
            a->extras->overrides[i].sp120.u1 != b->extras->overrides[i].sp120.u1 ||
            a->extras->overrides[i].sp120.v1 != b->extras->overrides[i].sp120.v1)
            return false;
    }
    const struct gb_paint_hit *ah = gb_paint_frame_hits(a), *bh = gb_paint_frame_hits(b);
    return gb_geometry_frame_same_coordinates(a->geometry, b->geometry) &&
           (!a->hits || (ah && bh && !memcmp(ah, bh, (size_t)a->hits * sizeof(*ah))));
}

struct gb_paint_counts gb_paint_frame_counts(const struct gb_paint_frame *f)
{
    return f ? (struct gb_paint_counts){f->draws, f->texts, f->clips} : (struct gb_paint_counts){};
}

bool gb_paint_frame_has_phys(const struct gb_paint_frame *frame)
{
    return frame && frame->has_phys;
}

gb_raster_scale gb_paint_frame_phys_scale(const struct gb_paint_frame *frame)
{
    return frame && frame->has_phys ? frame->phys_scale : 0;
}

static const struct paint_box_override *find_box_override(const struct gb_paint_frame *frame,
                                                          uint64_t node)
{
    for (uint32_t i = 0; i < frame->override_count; ++i)
        if (frame->extras->overrides[i].node == node)
            return &frame->extras->overrides[i];
    return nullptr;
}

bool gb_paint_frame_op_phys(const struct gb_paint_frame *frame, size_t cmd_offset,
                            struct gb_layout_phys_box *out_phys, int32_t *out_baseline_py)
{
    if (!frame || !frame->has_phys || !out_phys || (cmd_offset & 7u) != 0u ||
        cmd_offset + sizeof(struct gb_paint_header) > frame->size)
        return false;
    struct gb_paint_header h;
    memcpy(&h, frame->commands + cmd_offset, sizeof(h));
    if (out_baseline_py)
        *out_baseline_py = INT32_MIN;
    gb_raster_scale sc = frame->phys_scale;
    const struct paint_box_override *ovr = find_box_override(frame, h.node);
    switch (h.kind) {
    case GB_PAINT_FILL:
    case GB_PAINT_BOX:
    case GB_PAINT_SHADOW:
    case GB_PAINT_LAYER_PUSH:
        if (ovr) {
            *out_phys = ovr->phys;
            return true;
        }
        if (gb_geometry_frame_has_phys(frame->geometry)) {
            if (gb_geometry_frame_scale(frame->geometry) == sc)
                *out_phys = gb_geometry_frame_phys(frame->geometry, h.node);
            else
                *out_phys = paint_snap_box(gb_geometry_frame_sp120(frame->geometry, h.node), sc);
            return true;
        }
        if (cmd_offset + sizeof(struct gb_paint_rect) <= frame->size) {
            struct gb_paint_rect r;
            memcpy(&r, frame->commands + cmd_offset, sizeof(r));
            struct gb_layout_log_box lb = {paint_d_to_sp120(r.x), paint_d_to_sp120(r.y),
                                           paint_d_to_sp120(r.x + r.width),
                                           paint_d_to_sp120(r.y + r.height)};
            *out_phys = paint_snap_box(lb, sc);
            return true;
        }
        return false;
    case GB_PAINT_TEXT:
    case GB_PAINT_TEXT_EXT:
    case GB_PAINT_IMAGE:
    case GB_PAINT_PROVIDER: {
        struct gb_layout_log_box lb;
        if (ovr) {
            lb = ovr->sp120;
        } else if (gb_geometry_frame_has_phys(frame->geometry)) {
            lb = gb_geometry_frame_sp120(frame->geometry, h.node);
        } else {
            struct gb_geometry_box gbox;
            if (gb_geometry_frame_box(frame->geometry, h.node, &gbox) != 0)
                return false;
            lb = (struct gb_layout_log_box){paint_d_to_sp120(gbox.x), paint_d_to_sp120(gbox.y),
                                            paint_d_to_sp120(gbox.x + gbox.width),
                                            paint_d_to_sp120(gbox.y + gbox.height)};
        }
        struct gb_geometry_box gbox;
        if (gb_geometry_frame_box(frame->geometry, h.node, &gbox) == 0) {
            int64_t u0 = (int64_t)lb.u0 + (int64_t)paint_d_to_sp120(gbox.padding[3]);
            int64_t v0 = (int64_t)lb.v0 + (int64_t)paint_d_to_sp120(gbox.padding[0]);
            int64_t u1 = (int64_t)lb.u1 - (int64_t)paint_d_to_sp120(gbox.padding[1]);
            int64_t v1 = (int64_t)lb.v1 - (int64_t)paint_d_to_sp120(gbox.padding[2]);
            if (u1 < u0)
                u1 = u0;
            if (v1 < v0)
                v1 = v0;
            lb = (struct gb_layout_log_box){paint_clamp_i32(u0), paint_clamp_i32(v0),
                                            paint_clamp_i32(u1), paint_clamp_i32(v1)};
        }
        *out_phys = paint_snap_box(lb, sc);
        if (out_baseline_py && (h.kind == GB_PAINT_TEXT || h.kind == GB_PAINT_TEXT_EXT) && !ovr &&
            gb_geometry_frame_has_phys(frame->geometry) &&
            gb_geometry_frame_scale(frame->geometry) == sc) {
            *out_baseline_py = gb_geometry_frame_baseline_py(frame->geometry, h.node);
        }
        return true;
    }
    case GB_PAINT_CLIP: {
        if (cmd_offset + sizeof(struct gb_paint_rect) > frame->size)
            return false;
        struct gb_paint_rect r;
        memcpy(&r, frame->commands + cmd_offset, sizeof(r));
        struct gb_layout_log_box lb = {paint_d_to_sp120(r.x), paint_d_to_sp120(r.y),
                                       paint_d_to_sp120(r.x + r.width),
                                       paint_d_to_sp120(r.y + r.height)};
        *out_phys = paint_snap_box(lb, sc);
        return true;
    }
    case GB_PAINT_RCLIP: {
        if (cmd_offset + sizeof(struct gb_paint_rclip) > frame->size)
            return false;
        struct gb_paint_rclip r;
        memcpy(&r, frame->commands + cmd_offset, sizeof(r));
        struct gb_layout_log_box lb = {paint_d_to_sp120(r.x), paint_d_to_sp120(r.y),
                                       paint_d_to_sp120(r.x + r.width),
                                       paint_d_to_sp120(r.y + r.height)};
        *out_phys = paint_snap_box(lb, sc);
        return true;
    }
    case GB_PAINT_RESET:
    case GB_PAINT_LAYER_POP:
    default:
        return false;
    }
}

const struct gb_layout_log_box *gb_paint_frame_input_rects_sp120(const struct gb_paint_frame *frame,
                                                                 size_t *count)
{
    if (count)
        *count = frame ? frame->input_count : 0;
    return (frame && frame->input_count) ? frame->regions : nullptr;
}

const struct gb_layout_log_box *
gb_paint_frame_opaque_rects_sp120(const struct gb_paint_frame *frame, size_t *count)
{
    if (count)
        *count = frame ? frame->opaque_count : 0;
    return (frame && frame->opaque_count)
               ? (frame->regions + (frame->regions_cap - frame->opaque_count))
               : nullptr;
}

size_t gb_paint_frame_box_override_count(const struct gb_paint_frame *frame)
{
    return frame ? frame->override_count : 0;
}

bool gb_paint_frame_box_override_at(const struct gb_paint_frame *frame, size_t index,
                                    uint64_t *out_node, struct gb_layout_log_box *out_sp120)
{
    if (!frame || index >= frame->override_count)
        return false;
    if (out_node)
        *out_node = frame->extras->overrides[index].node;
    if (out_sp120)
        *out_sp120 = frame->extras->overrides[index].sp120;
    return true;
}
