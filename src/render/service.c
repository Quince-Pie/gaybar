#include "service.h"
#include "api.h"
#include "material/panel.h"
#include "material/sdf_cache.h"
#include "protocol/utf8.h"
#include "scene/hit.h"
#include "scene/image.h"
#include "visual.h"
#include <errno.h>
#include <fcntl.h>
#include <freebsd/tree.h>
#include <math.h>
#include <stdbit.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

enum {
    GB_SERVICE_SMALL_REGION_RECTS = 32,
    GB_SERVICE_SMALL_REPLY_BYTES = GB_RENDER_REPLY_BYTES + 16 + 24 + GB_DAMAGE_WIRE_MAX +
                                   GB_RENDER_REGIONS_FOOTER_BYTES +
                                   GB_SERVICE_SMALL_REGION_RECTS * GB_RENDER_REGION_RECT_BYTES
};

struct patch_text_entry {
    uint64_t node, content_revision;
    struct gb_text_run run;
};
struct patch_visual_entry {
    uint64_t node;
    uint32_t background;
    bool has_visual;
    /* Staging may reference byte-aligned wire data. Published styles live in aligned storage. */
    const void *visual;
};
struct patch_scroll_entry {
    uint64_t node;
    double x, y;
};
struct overlay_leaf {
    size_t bytes;
    uint64_t refs;
    uint64_t occupied;
    uint32_t count;
};
struct overlay_slot {
    uint64_t key;
    struct overlay_leaf *leaf;
};
struct overlay_head {
    size_t bytes;
    uint64_t refs;
    uint32_t count, records;
    bool dense;
    struct overlay_slot slots[];
};
struct patch_state {
    struct gb_render_service *service;
    struct gb_scene_image *image;
    uint64_t references;
    size_t own_bytes;
    uint64_t storage_refs;
    union {
        struct overlay_head *head;
        struct patch_state *owner;
    } domains[3];
    uint32_t text_count, visual_count, scroll_count;
    uint32_t packed_styles;
    uint8_t packed_mask, owned_mask, text_shift;
    bool wide_visual;
};

struct scene;
struct scene_follower {
    uint64_t box, target;
    uint32_t tau;
    int32_t geometry;
};
struct follower_identity {
    uint64_t id;
    int32_t incoming;
    bool initialized;
    struct gb_layout_log_box position;
};
struct asset {
    struct scene *owner;
    struct scene_follower *followers;
    struct follower_identity *origins;
    uint32_t origin_capacity, origin_count;
    struct gb_scene_image *image;
    struct patch_state *patch;
    uint64_t patched_revision, marquee_candidates;
    struct gb_paint_frame *paint;
    struct gb_visual *visual;
    uint32_t width, height;
    gb_raster_scale scale;
    int hit_fd; /* Owned exactly when hit_bytes is nonzero, including fd zero. */
    size_t hit_bytes;
    uint64_t hit_geometry;
    bool animated;
    struct asset *p_previous, *p_next;
};
struct node_transition {
    uint64_t source_id;
    uint64_t start_ns, duration_ns;
    uint32_t prop_mask;
    uint8_t easing;
    bool patch_source;
    float bezier[4];
    struct gb_visual_style from, to;
};
enum : uint64_t { GB_MARQUEE_DWELL_NS = UINT64_C(350000000) };
static const double GB_MARQUEE_GAP_PX = 48.0;

struct node_marquee {
    uint64_t source_id;
    uint64_t start_ns;
    uint64_t node, content_revision;
    float speed;
    double content_w;
    double offset;
    double cycle;
    bool seen;
};
struct glass_history {
    struct wm_sdf_stability age;
    gb_raster_scale backing;
    double width_px, height_px;
};
struct scene {
    RB_ENTRY(scene) link;
    uint64_t identity, admitted;
    struct gb_damage_history history;
    struct gb_raster_layer *layer;
    uint64_t device, modifier, device_epoch;
    uint32_t format, encoding;
    struct gb_geometry_state *geometry;
    const struct gb_scene_image *g_bound_image;
    uint64_t g_revision;
    uint32_t g_width, g_height;
    gb_raster_scale g_scale;
    bool g_patches_dirty;
    struct scene *g_previous, *g_next;
    uint64_t *dirty_text_nodes;
    uint32_t dirty_text_count, dirty_text_cap;
    struct asset *follower_asset;
    uint64_t last_follower_step_ns;
    bool followers_dirty;
    struct node_transition *transitions;
    size_t trans_count, trans_cap;
    struct node_marquee *marquees;
    size_t marquee_count, marquee_cap;
    uint64_t marquee_revision, marquee_fonts;
    uint32_t marquee_width, marquee_height;
    gb_raster_scale marquee_scale;
    struct gb_surface_backdrop backdrop;
    struct glass_history glass;
    struct asset active, pending;
};
RB_HEAD(scenes, scene);
struct pixels {
    RB_ENTRY(pixels) link;
    uint64_t identity;
    struct gb_pixel_asset *asset;
};
RB_HEAD(pixel_resources, pixels);
struct gb_render_service {
    struct gb_render_gpu_target gpu;
    struct gb_renderer *renderer;
    struct scenes scenes;
    struct pixel_resources pixels;
    struct gb_pixel_pool *pixel_pool;
    struct scene *g_first, *g_last;
    struct asset *p_first, *p_last;
    size_t scene_limit, work_limit, scene_used, work_used;
    uint64_t layouts, reclaims;
    struct gb_render_damage_metrics damage;
    uint64_t now_ns;
    bool has_clock;
    uint32_t mode;
    int reply_resource;
    uint32_t reply_limit;
    size_t reply_capacity;
    uint8_t *reply, small_reply[GB_SERVICE_SMALL_REPLY_BYTES];
};
struct reclaim {
    struct gb_render_service *service;
    struct scene *scene;
    size_t baseline, pixels;
    bool geometry;
};

static uint64_t service_clock_ns(const struct gb_render_service *s)
{
    if (s->has_clock)
        return s->now_ns;
    struct timespec ts;
    return clock_gettime(CLOCK_MONOTONIC, &ts)
               ? 0
               : (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

static uint32_t follower_tau_usec(double tau_ms)
{
    if (!isfinite(tau_ms) || tau_ms <= 0.0)
        return 45000u;
    double us = tau_ms * 1000.0;
    if (!isfinite(us) || us >= (double)UINT32_MAX)
        return UINT32_MAX;
    uint64_t rounded = (uint64_t)llround(us);
    return rounded ? (uint32_t)rounded : 1u;
}

static int order(const struct scene *a, const struct scene *b)
{
    return (a->identity > b->identity) - (a->identity < b->identity);
}
RB_GENERATE_STATIC(scenes, scene, link, order)
static int pixel_order(const struct pixels *a, const struct pixels *b)
{
    return (a->identity > b->identity) - (a->identity < b->identity);
}
RB_GENERATE_STATIC(pixel_resources, pixels, link, pixel_order)
static size_t scene_bytes(const struct gb_render_service *s)
{
    return s->scene_used + gb_pixel_pool_usage(s->pixel_pool).bytes;
}

#include "patch_overlay_private.h"
static uint64_t asset_revision(const struct asset *a)
{
    if (!a || !a->image)
        return 0;
    return a->patched_revision ? a->patched_revision : gb_scene_image_revision(a->image);
}

static const struct gb_text_run *asset_text_version(const struct asset *a, uint64_t node,
                                                    uint64_t *revision)
{
    if (!a || !a->image)
        return nullptr;
    const struct patch_text_entry *te = patch_find_text(a->patch, node);
    if (revision)
        *revision = te ? te->content_revision : gb_scene_image_revision(a->image);
    return te ? &te->run : gb_scene_image_text(a->image, node);
}
static const struct gb_text_run *asset_text(const struct asset *a, uint64_t node)
{
    return asset_text_version(a, node, nullptr);
}
static bool same_bytes(struct gb_bytes a, struct gb_bytes b)
{
    return a.length == b.length &&
           (!a.length || a.data == b.data || !memcmp(a.data, b.data, a.length));
}

struct asset_appearance {
    uint32_t background;
    const struct gb_visual_style *visual;
};
static struct asset_appearance asset_appearance(const struct asset *a, uint64_t node)
{
    if (!a || !a->image)
        return (struct asset_appearance){};
    struct patch_visual_entry value;
    bool found = patch_read_visual(a->patch, node, &value);
    return (struct asset_appearance){
        found ? value.background : gb_scene_image_background(a->image, node),
        found && value.has_visual
            ? (gb_visual_style_is_plain(value.visual) ? nullptr : value.visual)
            : gb_scene_image_visual(a->image, node)};
}
static inline uint32_t asset_background(const struct asset *a, uint64_t node)
{
    if (!a || !a->image)
        return 0;
    struct patch_visual_entry value;
    return patch_read_visual(a->patch, node, &value) ? value.background
                                                     : gb_scene_image_background(a->image, node);
}
static const struct gb_visual_style *asset_visual(const struct asset *a, uint64_t node)
{
    if (!a || !a->image)
        return nullptr;
    struct patch_visual_entry value;
    if (patch_read_visual(a->patch, node, &value) && value.has_visual)
        return gb_visual_style_is_plain(value.visual) ? nullptr : value.visual;
    return gb_scene_image_visual(a->image, node);
}

static void discard_transitions(struct gb_render_service *s, struct scene *scene)
{
    if (scene->transitions) {
        s->scene_used -= scene->trans_cap * sizeof(*scene->transitions);
        free(scene->transitions);
        scene->transitions = nullptr;
    }
    scene->trans_count = scene->trans_cap = 0;
}

static void discard_marquees(struct gb_render_service *s, struct scene *scene)
{
    if (scene->marquees) {
        s->scene_used -= scene->marquee_cap * sizeof(*scene->marquees);
        free(scene->marquees);
        scene->marquees = nullptr;
    }
    scene->marquee_count = scene->marquee_cap = 0;
    scene->marquee_revision = 0;
}

static void discard_dirty_texts(struct gb_render_service *s, struct scene *scene)
{
    if (scene->dirty_text_nodes) {
        s->scene_used -= (size_t)scene->dirty_text_cap * sizeof(*scene->dirty_text_nodes);
        free(scene->dirty_text_nodes);
        scene->dirty_text_nodes = nullptr;
    }
    scene->dirty_text_count = scene->dirty_text_cap = 0;
}

static void discard_backdrop(struct scene *scene)
{
    if (scene->backdrop.fd >= 0)
        (void)close(scene->backdrop.fd);
    scene->backdrop = (struct gb_surface_backdrop){.fd = -1};
}

static uint64_t hash_u64(uint64_t x)
{
    x ^= x >> 30;
    x *= UINT64_C(0xbf58476d1ce4e5b9);
    x ^= x >> 27;
    x *= UINT64_C(0x94d049bb133111eb);
    return x ^ (x >> 31);
}

static bool marquee_enabled(const struct gb_visual_style *v)
{
    return v && (v->flags & GB_VISUAL_HAS_MARQUEE) && v->marquee_speed > 0.0f;
}
static float srgb_byte_to_linear(uint8_t c)
{
    double u = (double)c / 255.0;
    return (float)(u <= 0.04045 ? u / 12.92 : pow((u + 0.055) / 1.055, 2.4));
}

static uint8_t linear_to_srgb_byte(float v)
{
    double x = v <= 0.0f ? 0.0 : (v >= 1.0f ? 1.0 : (double)v);
    double s = x <= 0.0031308 ? x * 12.92 : 1.055 * pow(x, 1.0 / 2.4) - 0.055;
    long q = lround(s * 255.0);
    return (uint8_t)(q < 0 ? 0 : (q > 255 ? 255 : q));
}

static uint32_t linear_to_argb(struct gb_linear_color c)
{
    float a = c.a <= 0.0f ? 0.0f : (c.a >= 1.0f ? 1.0f : c.a);
    long qa = lround((double)a * 255.0);
    return ((uint32_t)qa << 24) | ((uint32_t)linear_to_srgb_byte(c.r) << 16) |
           ((uint32_t)linear_to_srgb_byte(c.g) << 8) | (uint32_t)linear_to_srgb_byte(c.b);
}

static struct gb_linear_color argb_to_linear(uint32_t argb)
{
    return (struct gb_linear_color){.r = srgb_byte_to_linear((uint8_t)((argb >> 16) & 0xffu)),
                                    .g = srgb_byte_to_linear((uint8_t)((argb >> 8) & 0xffu)),
                                    .b = srgb_byte_to_linear((uint8_t)(argb & 0xffu)),
                                    .a = (float)((double)((argb >> 24) & 0xffu) / 255.0)};
}

static void effective_visual_parts(const struct gb_scene_image *img, uint64_t node, uint32_t bg,
                                   const struct gb_visual_style *v, struct gb_visual_style *out)
{
    *out = v ? *v : gb_visual_style_default();
    if (!(out->flags & GB_VISUAL_HAS_BG_LINEAR) && !(out->flags & GB_VISUAL_HAS_GRADIENT))
        out->background_linear = argb_to_linear(bg);
    const struct gb_layout_input *in = gb_scene_image_layout(img);
    struct gb_layout_node ln;
    if (!gb_layout_input_node(in, node, &ln)) {
        const struct gb_box_ext *ext = gb_box_style_ext(ln.style);
        for (unsigned i = 0; i < 4; ++i)
            if (ext->border[i] > 0.0) {
                out->border_width[i] = (float)ext->border[i];
                out->flags |= GB_VISUAL_HAS_BORDER;
            }
    }
}

static void effective_asset_visual(const struct asset *a, uint64_t node,
                                   struct gb_visual_style *out)
{
    struct asset_appearance appearance = asset_appearance(a, node);
    effective_visual_parts(a->image, node, appearance.background, appearance.visual, out);
}

static double cubic_sample(double a1, double a2, double t)
{
    double u = 1.0 - t;
    return 3.0 * u * u * t * a1 + 3.0 * u * t * t * a2 + t * t * t;
}

static double cubic_slope(double a1, double a2, double t)
{
    double u = 1.0 - t;
    return 3.0 * u * u * a1 + 6.0 * u * t * (a2 - a1) + 3.0 * t * t * (1.0 - a2);
}

static float eval_bezier(double x1, double y1, double x2, double y2, double x)
{
    if (x <= 0.0)
        return 0.0f;
    if (x >= 1.0)
        return 1.0f;
    double t = x;
    for (unsigned i = 0; i < 8; ++i) {
        double dx = cubic_sample(x1, x2, t) - x;
        if (fabs(dx) < 1e-7)
            return (float)cubic_sample(y1, y2, t);
        double d = cubic_slope(x1, x2, t);
        if (fabs(d) < 1e-6)
            break;
        t -= dx / d;
        if (t < 0.0 || t > 1.0)
            break;
    }
    double lo = 0.0, hi = 1.0;
    t = x;
    for (unsigned i = 0; i < 16; ++i) {
        double mid = 0.5 * (lo + hi);
        if (cubic_sample(x1, x2, mid) < x)
            lo = mid;
        else
            hi = mid;
        t = mid;
    }
    return (float)cubic_sample(y1, y2, t);
}

static float eval_transition_t(const struct node_transition *tr, uint64_t now_ns)
{
    if (now_ns <= tr->start_ns)
        return 0.0f;
    uint64_t elapsed = now_ns - tr->start_ns;
    if (elapsed >= tr->duration_ns || !tr->duration_ns)
        return 1.0f;
    double u = (double)elapsed / (double)tr->duration_ns;
    switch (tr->easing) {
    case GB_EASE_LINEAR:
        return (float)u;
    case GB_EASE_IN:
        return eval_bezier(0.42, 0.0, 1.0, 1.0, u);
    case GB_EASE_OUT:
        return eval_bezier(0.0, 0.0, 0.58, 1.0, u);
    case GB_EASE_IN_OUT:
        return eval_bezier(0.42, 0.0, 0.58, 1.0, u);
    case GB_EASE_CUBIC_BEZIER:
        return eval_bezier((double)tr->bezier[0], (double)tr->bezier[1], (double)tr->bezier[2],
                           (double)tr->bezier[3], u);
    default:
        return eval_bezier(0.25, 0.1, 0.25, 1.0, u);
    }
}

static float lerp_f(float a, float b, float t)
{
    return a + (b - a) * t;
}

static struct gb_linear_color lerp_color(struct gb_linear_color a, struct gb_linear_color b,
                                         float t)
{
    /* Interpolate in premultiplied linear space for smooth translucent fades. */
    float aa = a.a, ba = b.a;
    float oa = fminf(1.0f, fmaxf(0.0f, lerp_f(aa, ba, t)));
    if (oa <= 1e-6f)
        return (struct gb_linear_color){0, 0, 0, 0};
    float pr = lerp_f(a.r * aa, b.r * ba, t);
    float pg = lerp_f(a.g * aa, b.g * ba, t);
    float pb = lerp_f(a.b * aa, b.b * ba, t);
    return (struct gb_linear_color){pr / oa, pg / oa, pb / oa, oa};
}

static bool same_linear_color(struct gb_linear_color a, struct gb_linear_color b)
{
    return a.r == b.r && a.g == b.g && a.b == b.b && a.a == b.a;
}

static void eval_transition_style(const struct node_transition *tr, uint64_t now_ns,
                                  struct gb_visual_style *out)
{
    float t = eval_transition_t(tr, now_ns);
    *out = tr->to;
    if (tr->prop_mask & GB_TRANS_BACKGROUND) {
        if ((tr->from.flags & GB_VISUAL_HAS_GRADIENT) && (tr->to.flags & GB_VISUAL_HAS_GRADIENT) &&
            tr->from.gradient_count == tr->to.gradient_count) {
            out->gradient_angle_rad =
                lerp_f(tr->from.gradient_angle_rad, tr->to.gradient_angle_rad, t);
            for (unsigned i = 0; i < out->gradient_count; ++i) {
                out->gradient_stops[i].offset =
                    lerp_f(tr->from.gradient_stops[i].offset, tr->to.gradient_stops[i].offset, t);
                out->gradient_stops[i].color =
                    lerp_color(tr->from.gradient_stops[i].color, tr->to.gradient_stops[i].color, t);
            }
        } else if (!(tr->to.flags & GB_VISUAL_HAS_GRADIENT)) {
            out->background_linear =
                lerp_color(tr->from.background_linear, tr->to.background_linear, t);
            out->flags |= GB_VISUAL_HAS_BG_LINEAR;
        }
    }
    if (tr->prop_mask & GB_TRANS_OPACITY)
        out->opacity = fminf(1.0f, fmaxf(0.0f, lerp_f(tr->from.opacity, tr->to.opacity, t)));
    if (tr->prop_mask & GB_TRANS_BORDER_COLOR) {
        for (unsigned i = 0; i < 4; ++i)
            out->border_color[i] = lerp_color(tr->from.border_color[i], tr->to.border_color[i], t);
    }
    if (tr->prop_mask & GB_TRANS_BORDER_RADIUS) {
        bool any_r = false;
        for (unsigned i = 0; i < 4; ++i) {
            out->border_radius[i] =
                fmaxf(0.0f, lerp_f(tr->from.border_radius[i], tr->to.border_radius[i], t));
            any_r |= out->border_radius[i] > 0.0f;
        }
        if (any_r)
            out->flags |= GB_VISUAL_HAS_RADIUS;
    }
    if (tr->prop_mask & GB_TRANS_BOX_SHADOW) {
        uint8_t n = tr->from.shadow_count > tr->to.shadow_count ? tr->from.shadow_count
                                                                : tr->to.shadow_count;
        out->shadow_count = n;
        for (uint8_t i = 0; i < n; ++i) {
            struct gb_box_shadow_spec zero = {0};
            struct gb_box_shadow_spec sa = i < tr->from.shadow_count ? tr->from.shadows[i] : zero;
            struct gb_box_shadow_spec sb = i < tr->to.shadow_count ? tr->to.shadows[i] : zero;
            if (i >= tr->from.shadow_count)
                sa.inset = sb.inset;
            if (i >= tr->to.shadow_count)
                sb.inset = sa.inset;
            if (sa.inset == sb.inset) {
                out->shadows[i] = (struct gb_box_shadow_spec){
                    .offset_x = lerp_f(sa.offset_x, sb.offset_x, t),
                    .offset_y = lerp_f(sa.offset_y, sb.offset_y, t),
                    .blur_radius = fmaxf(0.0f, lerp_f(sa.blur_radius, sb.blur_radius, t)),
                    .spread = lerp_f(sa.spread, sb.spread, t),
                    .color = lerp_color(sa.color, sb.color, t),
                    .inset = sb.inset};
            }
        }
        if (n)
            out->flags |= GB_VISUAL_HAS_SHADOW;
    }
    if (tr->prop_mask & GB_TRANS_FOREGROUND) {
        out->foreground_linear =
            lerp_color(tr->from.foreground_linear, tr->to.foreground_linear, t);
        out->flags |= GB_VISUAL_HAS_FG_LINEAR;
    }
}

static uint32_t diff_visual_props(const struct gb_visual_style *a, const struct gb_visual_style *b)
{
    uint32_t mask = 0;
    if (!same_linear_color(a->background_linear, b->background_linear) ||
        ((a->flags ^ b->flags) & GB_VISUAL_HAS_GRADIENT) ||
        ((a->flags & GB_VISUAL_HAS_GRADIENT) &&
         (a->gradient_count != b->gradient_count ||
          a->gradient_angle_rad != b->gradient_angle_rad ||
          memcmp(a->gradient_stops, b->gradient_stops,
                 a->gradient_count * sizeof(*a->gradient_stops)))))
        mask |= GB_TRANS_BACKGROUND;
    if (a->opacity != b->opacity)
        mask |= GB_TRANS_OPACITY;
    for (unsigned i = 0; i < 4; ++i) {
        if (!same_linear_color(a->border_color[i], b->border_color[i]))
            mask |= GB_TRANS_BORDER_COLOR;
        if (a->border_radius[i] != b->border_radius[i])
            mask |= GB_TRANS_BORDER_RADIUS;
    }
    if (a->shadow_count != b->shadow_count ||
        (a->shadow_count && memcmp(a->shadows, b->shadows, a->shadow_count * sizeof(*a->shadows))))
        mask |= GB_TRANS_BOX_SHADOW;
    if (!same_linear_color(a->foreground_linear, b->foreground_linear))
        mask |= GB_TRANS_FOREGROUND;
    return mask;
}

static uint64_t node_source_id(const struct gb_layout_input *in, uint64_t i)
{
    return in->wide ? ((const uint64_t *)in->sources)[i] : ((const uint32_t *)in->sources)[i];
}

static void prune_transitions(struct scene *scene, uint64_t now_ns)
{
    size_t write = 0;
    for (size_t i = 0; i < scene->trans_count; ++i) {
        const struct node_transition *tr = &scene->transitions[i];
        if (now_ns < tr->start_ns || now_ns - tr->start_ns < tr->duration_ns)
            scene->transitions[write++] = *tr;
    }
    scene->trans_count = write;
}

static size_t upsert_transition(struct scene *scene, uint64_t src, uint64_t now_ns,
                                const struct gb_visual_style *from,
                                const struct gb_visual_style *to, size_t existing_slot,
                                size_t available, bool patch_source)
{
    uint32_t changed = diff_visual_props(from, to) & to->transition_mask;
    if (!changed)
        return 0;
    struct node_transition next_tr = {.source_id = src,
                                      .patch_source = patch_source,
                                      .start_ns = now_ns,
                                      .duration_ns = to->transition_duration_ns,
                                      .prop_mask = changed,
                                      .easing = to->transition_easing,
                                      .from = *from,
                                      .to = *to};
    memcpy(next_tr.bezier, to->transition_bezier, sizeof(next_tr.bezier));
    if (existing_slot != SIZE_MAX) {
        scene->transitions[existing_slot] = next_tr;
        return 0;
    }
    size_t growth = 0;
    if (scene->trans_count == scene->trans_cap) {
        size_t ncap = scene->trans_cap ? scene->trans_cap * 2 : 4;
        size_t add_bytes = (ncap - scene->trans_cap) * sizeof(*scene->transitions);
        if (add_bytes > available)
            return 0;
        struct node_transition *grown =
            realloc(scene->transitions, ncap * sizeof(*scene->transitions));
        if (!grown)
            return 0;
        scene->transitions = grown;
        scene->trans_cap = ncap;
        growth = add_bytes;
    }
    scene->transitions[scene->trans_count++] = next_tr;
    return growth;
}

struct src_index_slot {
    uint64_t source_id;
    uint64_t node_idx;
    bool occupied;
};

static void start_scene_transitions(struct gb_render_service *s, struct scene *scene,
                                    uint64_t now_ns)
{
    const struct gb_scene_image *old_img = scene->active.image;
    const struct gb_scene_image *new_img = scene->pending.image;
    if (!old_img || !new_img)
        return;
    prune_transitions(scene, now_ns);
    const struct gb_layout_input *old_in = gb_scene_image_layout(old_img);
    const struct gb_layout_input *new_in = gb_scene_image_layout(new_img);
    bool any_trans = false;
    for (uint64_t i = 0; i < new_in->count; ++i) {
        const struct gb_visual_style *v = gb_scene_image_visual(new_img, i);
        if (v && v->transition_duration_ns && v->transition_mask) {
            any_trans = true;
            break;
        }
    }
    if (!any_trans)
        return;

    /* O(1) lookup of old_in by source_id: use persistent gb_geometry_state's
     * src_map only when bound to old_img AND active (CSS-extended paths have no
     * live layout src_map, so probe node 0 in O(1) before trusting it). */
    bool use_geom_map =
        scene->geometry && scene->g_bound_image == old_img && old_in->count > 0 &&
        gb_geometry_state_find_source(scene->geometry, node_source_id(old_in, 0), nullptr, nullptr);
    struct src_index_slot *old_map = nullptr;
    size_t old_mask = 0;
    if (!use_geom_map && old_in->count > 0) {
        size_t cap = 16;
        while (cap * 6 < (size_t)old_in->count * 10 && cap <= SIZE_MAX / 2)
            cap *= 2;
        old_map = calloc(cap, sizeof(*old_map));
        if (old_map) {
            old_mask = cap - 1;
            for (uint64_t j = 0; j < old_in->count; ++j) {
                uint64_t src = node_source_id(old_in, j);
                size_t pos = (size_t)hash_u64(src) & old_mask;
                while (old_map[pos].occupied && old_map[pos].source_id != src)
                    pos = (pos + 1) & old_mask;
                if (!old_map[pos].occupied)
                    old_map[pos] = (struct src_index_slot){src, j, true};
            }
        }
    }

    for (uint64_t i = 0; i < new_in->count; ++i) {
        struct gb_visual_style to;
        effective_asset_visual(&scene->pending, i, &to);
        if (!to.transition_duration_ns || !to.transition_mask)
            continue;
        uint64_t src = node_source_id(new_in, i);
        struct gb_visual_style from;
        bool found_from = false;
        size_t existing_slot = SIZE_MAX;
        for (size_t k = 0; k < scene->trans_count; ++k) {
            if (scene->transitions[k].source_id == src) {
                eval_transition_style(&scene->transitions[k], now_ns, &from);
                found_from = true;
                existing_slot = k;
                break;
            }
        }
        if (!found_from) {
            uint64_t old_j = UINT64_MAX;
            if (use_geom_map) {
                if (!gb_geometry_state_find_source(scene->geometry, src, &old_j, nullptr))
                    old_j = UINT64_MAX;
            }
            if (old_j == UINT64_MAX && old_map) {
                size_t pos = (size_t)hash_u64(src) & old_mask;
                while (old_map[pos].occupied) {
                    if (old_map[pos].source_id == src) {
                        old_j = old_map[pos].node_idx;
                        break;
                    }
                    pos = (pos + 1) & old_mask;
                }
            } else if (old_j == UINT64_MAX && !use_geom_map) {
                for (uint64_t j = 0; j < old_in->count; ++j) {
                    if (node_source_id(old_in, j) == src) {
                        old_j = j;
                        break;
                    }
                }
            }
            if (old_j < old_in->count) {
                effective_asset_visual(&scene->active, old_j, &from);
                found_from = true;
            }
        }
        if (!found_from)
            continue;
        s->scene_used += upsert_transition(scene, src, now_ns, &from, &to, existing_slot,
                                           s->scene_limit - scene_bytes(s), false);
    }
    free(old_map);
}

static size_t apply_patch_transitions(struct scene *scene, const struct overlay_packet *packet,
                                      const struct asset *next, uint64_t now, size_t available)
{
    prune_transitions(scene, now);
    size_t original = scene->trans_count, spent = 0;
    for (size_t i = 0; i < original; i++)
        scene->transitions[i].patch_source = false;
    const struct gb_layout_input *in = gb_scene_image_layout(next->image);
    struct delta_groups touched = {.packet = packet, .domain = VISUAL_ROWS};
    uint64_t node;
    while (next_touched(&touched, &node)) {
        const struct gb_visual_style *style = asset_visual(next, node);
        if (!style || !style->transition_duration_ns || !style->transition_mask)
            continue;
        uint64_t src = node_source_id(in, node);
        size_t slot = 0;
        while (slot < scene->trans_count && scene->transitions[slot].source_id != src)
            slot++;
        struct gb_visual_style from, to;
        if (slot < original) {
            if (scene->transitions[slot].patch_source)
                from = scene->transitions[slot].from;
            else
                eval_transition_style(&scene->transitions[slot], now, &from);
        } else
            effective_asset_visual(&scene->active, node, &from);
        effective_asset_visual(next, node, &to);
        spent += upsert_transition(scene, src, now, &from, &to,
                                   slot == scene->trans_count ? SIZE_MAX : slot, available - spent,
                                   true);
    }
    return spent;
}

static int cmp_marquee(const void *left, const void *right)
{
    uint64_t a = ((const struct node_marquee *)left)->source_id;
    uint64_t b = ((const struct node_marquee *)right)->source_id;
    return (a > b) - (a < b);
}
static size_t marquee_slot(const struct node_marquee *entries, size_t count, uint64_t source)
{
    size_t lo = 0, hi = count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (entries[mid].source_id < source)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo < count && entries[lo].source_id == source ? lo : SIZE_MAX;
}
static double marquee_offset(uint64_t now, uint64_t start, float speed, double cycle)
{
    uint64_t elapsed = now > start ? now - start : 0;
    if (elapsed <= GB_MARQUEE_DWELL_NS)
        return 0;
    double offset = fmod((double)(elapsed - GB_MARQUEE_DWELL_NS) * 1e-9 * (double)speed, cycle);
    return offset >= 0 && offset < cycle ? offset : 0;
}
static void update_scene_marquees(struct gb_render_service *s, struct scene *scene,
                                  const struct asset *a, const struct gb_geometry_frame *gframe,
                                  const struct gb_text_geometry *target, uint64_t scene_id,
                                  uint64_t now_ns)
{
    bool complete = true, sorted = true;
    const size_t previous = scene->marquee_count;
    uint64_t fonts = gb_renderer_font_reloads(s->renderer);
    for (size_t k = 0; k < scene->marquee_count; ++k)
        scene->marquees[k].seen = false;
    const struct gb_layout_input *in = gb_scene_image_layout(a->image);
    for (uint64_t i = 0; i < in->count; ++i) {
        if ((in->kinds[i] & GB_LAYOUT_KIND_MASK) != GB_VIEW_TEXT)
            continue;
        const struct gb_visual_style *vis = asset_visual(a, i);
        if (!vis || !(vis->flags & GB_VISUAL_HAS_MARQUEE) || vis->marquee_speed <= 0.0f)
            continue;
        uint64_t version = 0;
        const struct gb_text_run *run = asset_text_version(a, i, &version);
        if (!run || !run->text.length)
            continue;
        struct gb_geometry_box box = {0};
        if (gb_geometry_frame_box(gframe, i, &box))
            continue;
        double visible_w = fmax(0.0, box.width - box.padding[1] - box.padding[3]);
        if (visible_w <= 0.5)
            continue;
        uint64_t src = node_source_id(in, i);
        size_t slot = marquee_slot(scene->marquees, previous, src);
        bool reused = false;
        if (slot != SIZE_MAX && fonts == scene->marquee_fonts &&
            target->scale == scene->marquee_scale) {
            const struct node_marquee *old = scene->marquees + slot;
            reused = old->content_revision == version;
            /* An entirely new snapshot can retain a scrolling label. Its
             * predecessor owns the exact byte spans until this frame commits. */
            if (!reused && a != &scene->active && scene->active.image) {
                const struct gb_layout_input *before = gb_scene_image_layout(scene->active.image);
                if (old->node < before->count && node_source_id(before, old->node) == src) {
                    uint64_t old_version = 0;
                    const struct gb_text_run *prior =
                        asset_text_version(&scene->active, old->node, &old_version);
                    reused = prior && old_version == old->content_revision &&
                             same_bytes(prior->text, run->text) &&
                             same_bytes(prior->profile, run->profile);
                }
            }
        }
        double content_w = 0.0;
        if (reused) {
            content_w = scene->marquees[slot].content_w;
        } else {
            struct gb_text_measurement measured = {0};
            if (gb_renderer_measure_scene(s->renderer, scene_id, run, target->scale,
                                          (double)INFINITY, &measured)) {
                complete = false;
                continue;
            }
            content_w = measured.maximum;
        }
        if (!(content_w > visible_w + 0.5))
            continue;
        double cycle = content_w + GB_MARQUEE_GAP_PX;
        if (!isfinite(cycle) || cycle <= 0.0)
            continue;
        uint64_t start_ns = reused ? scene->marquees[slot].start_ns : now_ns;
        double offset = marquee_offset(now_ns, start_ns, vis->marquee_speed, cycle);
        struct node_marquee entry = {.source_id = src,
                                     .start_ns = start_ns,
                                     .node = i,
                                     .content_revision = version,
                                     .speed = vis->marquee_speed,
                                     .content_w = content_w,
                                     .offset = offset,
                                     .cycle = cycle,
                                     .seen = true};
        if (slot != SIZE_MAX) {
            scene->marquees[slot] = entry;
            continue;
        }
        if (scene->marquee_count == scene->marquee_cap) {
            size_t ncap = scene->marquee_cap ? scene->marquee_cap * 2 : 4;
            size_t add_bytes = (ncap - scene->marquee_cap) * sizeof(*scene->marquees);
            size_t used = scene_bytes(s);
            if (used >= s->scene_limit || add_bytes > s->scene_limit - used) {
                complete = false;
                continue;
            }
            struct node_marquee *grown = realloc(scene->marquees, ncap * sizeof(*scene->marquees));
            if (!grown) {
                complete = false;
                continue;
            }
            scene->marquees = grown;
            scene->marquee_cap = ncap;
            s->scene_used += add_bytes;
        }
        if (scene->marquee_count && scene->marquees[scene->marquee_count - 1].source_id > src)
            sorted = false;
        scene->marquees[scene->marquee_count++] = entry;
    }
    size_t write = 0;
    for (size_t k = 0; k < scene->marquee_count; ++k)
        if (scene->marquees[k].seen)
            scene->marquees[write++] = scene->marquees[k];
    scene->marquee_count = write;
    if (!sorted && write > 1)
        qsort(scene->marquees, write, sizeof(*scene->marquees), cmp_marquee);
    scene->marquee_revision = complete ? asset_revision(a) : 0;
    scene->marquee_fonts = fonts;
    scene->marquee_width = target->width;
    scene->marquee_height = target->height;
    scene->marquee_scale = target->scale;
}

static int load_pixels(struct gb_render_service *s, uint64_t identity, int fd,
                       struct gb_render_result *result)
{
    struct pixels key = {.identity = identity};
    if (RB_FIND(pixel_resources, &s->pixels, &key))
        return -EEXIST;
    while (sizeof(struct pixels) > s->scene_limit - scene_bytes(s))
        if (!gb_renderer_reclaim_pixels(s->renderer))
            return -ENOSPC;
    int r = gb_pixel_pool_set_limit(s->pixel_pool,
                                    s->scene_limit - s->scene_used - sizeof(struct pixels));
    if (r)
        return r;
    struct gb_pixel_asset *asset = nullptr;
    struct gb_pixel_error error;
    do {
        r = gb_pixel_asset_map(s->pixel_pool, fd, &asset, &error);
    } while (r == -ENOSPC && gb_renderer_reclaim_pixels(s->renderer));
    if (r) {
        result->offset = error.offset;
        return r;
    }
    struct pixels *entry = malloc(sizeof(*entry));
    if (!entry) {
        gb_pixel_asset_release(asset);
        return -ENOMEM;
    }
    *entry = (struct pixels){.identity = identity, .asset = asset};
    if (RB_INSERT(pixel_resources, &s->pixels, entry))
        abort();
    s->scene_used += sizeof(*entry);
    return 0;
}
static int drop_pixels(struct gb_render_service *s, uint64_t identity)
{
    struct pixels key = {.identity = identity};
    struct pixels *entry = RB_FIND(pixel_resources, &s->pixels, &key);
    if (!entry)
        return -ENOENT;
    RB_REMOVE(pixel_resources, &s->pixels, entry);
    gb_renderer_drop_pixels(s->renderer, entry->asset);
    gb_pixel_asset_release(entry->asset);
    free(entry);
    s->scene_used -= sizeof(*entry);
    return 0;
}

static size_t asset_paint_work(const struct gb_geometry_state *geom, const struct asset *a)
{
    const struct gb_geometry_frame *frame = gb_paint_frame_geometry(a->paint);
    size_t bytes = gb_paint_frame_allocation(a->paint) + a->hit_bytes + gb_visual_bytes(a->visual);
    if (frame && !gb_geometry_owns_frame(geom, frame))
        bytes += gb_geometry_frame_allocation(frame);
    return bytes;
}
static size_t scene_work(const struct scene *scene)
{
    return gb_geometry_allocation(scene->geometry) +
           asset_paint_work(scene->geometry, &scene->active) +
           asset_paint_work(scene->geometry, &scene->pending);
}
static void account_scene(struct gb_render_service *s, struct scene *scene, size_t before)
{
    size_t after = scene_work(scene);
    if (before > s->work_used || after > s->work_limit - (s->work_used - before))
        abort();
    s->work_used = s->work_used - before + after;
}
static void unlink_geometry(struct gb_render_service *s, struct scene *scene)
{
    if (scene->g_previous)
        scene->g_previous->g_next = scene->g_next;
    else
        s->g_first = scene->g_next;
    if (scene->g_next)
        scene->g_next->g_previous = scene->g_previous;
    else
        s->g_last = scene->g_previous;
    scene->g_previous = scene->g_next = nullptr;
}
static void link_geometry(struct gb_render_service *s, struct scene *scene)
{
    scene->g_next = s->g_first;
    if (s->g_first)
        s->g_first->g_previous = scene;
    else
        s->g_last = scene;
    s->g_first = scene;
}
static void unlink_paint(struct gb_render_service *s, struct asset *a)
{
    if (a->p_previous)
        a->p_previous->p_next = a->p_next;
    else
        s->p_first = a->p_next;
    if (a->p_next)
        a->p_next->p_previous = a->p_previous;
    else
        s->p_last = a->p_previous;
    a->p_previous = a->p_next = nullptr;
}
static void link_paint(struct gb_render_service *s, struct asset *a)
{
    a->p_next = s->p_first;
    if (s->p_first)
        s->p_first->p_previous = a;
    else
        s->p_last = a;
    s->p_first = a;
}
static void discard_scene_geometry(struct gb_render_service *s, struct scene *scene)
{
    if (!scene->geometry)
        return;
    size_t before = scene_work(scene);
    unlink_geometry(s, scene);
    gb_geometry_state_destroy(&scene->geometry);
    scene->g_bound_image = nullptr;
    scene->g_revision = 0;
    scene->g_width = scene->g_height = 0;
    scene->g_scale = 0;
    scene->g_patches_dirty = false;
    if (scene->follower_asset) {
        struct asset *bound = scene->follower_asset;
        for (uint32_t i = 0; i < gb_scene_image_followers(bound->image); ++i)
            bound->followers[i].geometry = -1;
        scene->follower_asset = nullptr;
    }
    account_scene(s, scene, before);
}
static void discard_hit(struct asset *a)
{
    if (a->hit_bytes) {
        (void)close(a->hit_fd);
        a->hit_bytes = 0;
    }
}
static void discard_paint(struct gb_render_service *s, struct asset *a, struct reclaim *request)
{
    if (!a->paint)
        return;
    struct scene *scene = a->owner;
    size_t before = scene_work(scene);
    unlink_paint(s, a);
    discard_hit(a);
    gb_visual_destroy(&a->visual);
    gb_paint_frame_release(a->paint);
    a->paint = nullptr;
    a->animated = false;
    if (!request || !request->geometry || scene != request->scene)
        account_scene(s, scene, before);
}
static void discard_history(struct gb_render_service *s, struct scene *scene)
{
    s->work_used -= scene->history.bytes;
    gb_damage_history_free(&scene->history);
}
static bool reclaim_one(struct gb_render_service *s, struct scene *avoid_geometry,
                        struct reclaim *request)
{
    struct scene *victim = s->g_last;
    if (victim && victim == avoid_geometry)
        victim = victim->g_previous;
    if (victim)
        discard_scene_geometry(s, victim);
    else if (s->p_last)
        discard_paint(s, s->p_last, request);
    else {
        struct scene *scene;
        RB_FOREACH(scene, scenes, &s->scenes)
        if (scene->history.bytes)
            break;
        if (!scene)
            return false;
        discard_history(s, scene);
    }
    if (s->reclaims != UINT64_MAX)
        ++s->reclaims;
    return true;
}
static int reserve(void *owner, size_t required, size_t *budget)
{
    struct reclaim *request = owner;
    struct gb_render_service *s = request->service;
    size_t ceiling = s->work_limit - request->pixels;
    for (;;) {
        size_t other = s->work_used;
        if (request->geometry && request->scene) {
            size_t current = scene_work(request->scene);
            size_t geom = gb_geometry_allocation(request->scene->geometry);
            if (request->baseline > other || geom > current)
                abort();
            other = other - request->baseline + current - geom;
        }
        if (other <= ceiling && required <= ceiling - other) {
            *budget = ceiling - other;
            return 0;
        }
        if (!reclaim_one(s, request->scene, request))
            return -ENOSPC;
    }
}
static void discard_asset(struct gb_render_service *s, struct asset *a)
{
    struct scene *owner = a->owner;
    discard_paint(s, a, nullptr);
    if (a->patch) {
        patch_state_release(a->patch);
        a->patch = nullptr;
    }
    if (a->image) {
        uint32_t n = gb_scene_image_followers(a->image);
        if (owner->follower_asset == a) {
            for (uint32_t i = 0; i < n; ++i)
                if (a->followers[i].geometry >= 0)
                    gb_geometry_detach_follower(owner->geometry, a->followers[i].geometry);
            owner->follower_asset = nullptr;
        }
        free(a->origins);
        s->scene_used -= (size_t)a->origin_capacity * sizeof(*a->origins);
        free(a->followers);
        s->scene_used -= (size_t)n * sizeof(*a->followers) + gb_scene_image_allocation(a->image);
        gb_scene_image_release(a->image);
    }
    *a = (struct asset){.owner = owner};
}
int gb_render_service_create(struct gb_render_service **out, struct gb_renderer *renderer,
                             size_t scene_bytes, size_t workspace_bytes)
{
    if (!out || !renderer || !workspace_bytes)
        return -EINVAL;
    if (scene_bytes < sizeof(struct gb_render_service))
        return -ENOSPC;
    struct gb_render_service *s = calloc(1, sizeof(*s));
    if (!s)
        return -ENOMEM;
    *s = (struct gb_render_service){.renderer = renderer,
                                    .mode = GB_REDRAW_LAYER,
                                    .scene_limit = scene_bytes,
                                    .work_limit = workspace_bytes,
                                    .reply_limit = UINT32_MAX,
                                    .reply_resource = -1,
                                    .scene_used = sizeof(*s)};
    RB_INIT(&s->scenes);
    RB_INIT(&s->pixels);
    int r = gb_pixel_pool_create(&s->pixel_pool, scene_bytes - sizeof(*s), UINT32_MAX);
    if (r) {
        free(s);
        return r;
    }
    *out = s;
    return 0;
}
void gb_render_service_gpu_target(struct gb_render_service *s, struct gb_render_gpu_target target)
{
    s->gpu = target;
    s->mode = target.paint ? GB_REDRAW_ADAPTIVE : GB_REDRAW_LAYER;
}
void gb_render_service_damage_mode(struct gb_render_service *s, uint32_t mode)
{
    if (s && mode < GB_REDRAW_MODE_COUNT)
        s->mode = mode;
}
void gb_render_service_set_time(struct gb_render_service *s, uint64_t monotonic_ns)
{
    if (s) {
        s->now_ns = monotonic_ns;
        s->has_clock = true;
    }
}
void gb_render_service_set_subpixel(struct gb_render_service *s, uint32_t subpixel)
{
    if (s)
        gb_renderer_set_subpixel(s->renderer, subpixel);
}
bool gb_render_service_animating(const struct gb_render_service *s, uint64_t scene_id)
{
    if (!s || !scene_id)
        return false;
    struct scene key = {.identity = scene_id};
    const struct scene *found = RB_FIND(scenes, (struct scenes *)&s->scenes, &key);
    if (!found)
        return false;
    if (found->marquee_count > 0 || gb_geometry_followers_animating(found->geometry))
        return true;
    if (!found->trans_count)
        return false;
    uint64_t now = service_clock_ns(s);
    for (size_t i = 0; i < found->trans_count; ++i) {
        const struct node_transition *tr = &found->transitions[i];
        if (now < tr->start_ns || now - tr->start_ns < tr->duration_ns)
            return true;
    }
    return false;
}
struct gb_layout_frame_stats gb_render_service_layout_stats(const struct gb_render_service *s,
                                                            uint64_t scene_id)
{
    if (!s || !scene_id)
        return (struct gb_layout_frame_stats){0};
    struct scene key = {.identity = scene_id};
    const struct scene *found = RB_FIND(scenes, (struct scenes *)&s->scenes, &key);
    return found ? gb_geometry_state_last_stats(found->geometry)
                 : (struct gb_layout_frame_stats){0};
}
struct gb_render_damage_metrics gb_render_service_damage_metrics(const struct gb_render_service *s)
{
    return s ? s->damage : (struct gb_render_damage_metrics){};
}
void gb_render_service_destroy(struct gb_render_service *s)
{
    if (!s)
        return;
    struct scene *scene;
    while ((scene = RB_MIN(scenes, &s->scenes))) {
        RB_REMOVE(scenes, &s->scenes, scene);
        gb_renderer_forget_layer(s->renderer, &scene->layer);
        discard_history(s, scene);
        discard_transitions(s, scene);
        discard_marquees(s, scene);
        discard_dirty_texts(s, scene);
        discard_backdrop(scene);
        discard_asset(s, &scene->active);
        discard_asset(s, &scene->pending);
        discard_scene_geometry(s, scene);
        gb_renderer_drop_scene(s->renderer, scene->identity);
        free(scene);
        s->scene_used -= sizeof(*scene);
    }
    struct pixels *pixel;
    while ((pixel = RB_MIN(pixel_resources, &s->pixels)))
        if (drop_pixels(s, pixel->identity))
            abort();
    while (gb_renderer_reclaim_pixels(s->renderer)) {
    }
    if (s->work_used != s->reply_capacity || s->scene_used != sizeof(*s) || s->g_first ||
        s->p_first)
        abort();
    if (gb_pixel_pool_usage(s->pixel_pool).files)
        abort();
    gb_pixel_pool_release(s->pixel_pool);
    free(s->reply);
    free(s);
}
size_t gb_render_service_scene_bytes(const struct gb_render_service *s)
{
    return s ? scene_bytes(s) : 0;
}
size_t gb_render_service_workspace_bytes(const struct gb_render_service *s)
{
    return s ? s->work_used : 0;
}
uint64_t gb_render_service_layouts(const struct gb_render_service *s)
{
    return s ? s->layouts : 0;
}
uint64_t gb_render_service_reclaims(const struct gb_render_service *s)
{
    return s ? s->reclaims : 0;
}
static int stage(struct gb_render_service *s, struct scene *existing, int fd,
                 struct gb_render_result *result)
{
    if (existing && result->revision <= existing->admitted)
        return -ESTALE;
    (void)gb_renderer_revalidate_fonts(s->renderer);
    struct gb_scene_image *image = nullptr;
    struct gb_scene_image_error error;
    int r;
    for (;;) {
        size_t free_bytes = s->scene_limit - scene_bytes(s);
        size_t directory = existing ? 0 : sizeof(*existing);
        if (directory > free_bytes) {
            r = -ENOSPC;
            error = (struct gb_scene_image_error){r, UINT64_MAX, UINT64_MAX};
        } else
            r = gb_scene_image_map(&image, fd, free_bytes - directory, &error);
        if (r != -ENOSPC || !gb_renderer_reclaim_pixels(s->renderer))
            break;
    }
    if (r) {
        result->node = error.node;
        result->offset = error.offset;
        return r;
    }
    if (gb_scene_image_id(image) != result->scene ||
        gb_scene_image_revision(image) != result->revision) {
        gb_scene_image_release(image);
        return -ESTALE;
    }
    for (uint64_t i = 0; i < gb_scene_image_pixel_count(image); ++i) {
        struct gb_scene_pixel_reference reference;
        r = gb_scene_image_pixel_reference(image, i, &reference);
        if (r)
            abort();
        struct pixels key = {.identity = reference.resource};
        struct pixels *pixel =
            reference.resource ? RB_FIND(pixel_resources, &s->pixels, &key) : nullptr;
        r = pixel || !reference.resource
                ? gb_scene_image_bind_pixel(image, i, pixel ? pixel->asset : nullptr)
                : -ENOENT;
        if (r) {
            gb_scene_image_release(image);
            return r;
        }
    }
    const struct gb_layout_input *input = gb_scene_image_layout(image);
    for (uint64_t i = 0; i < input->count; ++i) {
        struct gb_layout_node node;
        r = gb_layout_input_node(input, i, &node);
        if (r) {
            result->node = i;
            gb_scene_image_release(image);
            return r;
        }
    }
    uint32_t follows = gb_scene_image_followers(image);
    size_t follower_bytes = (size_t)follows * sizeof(struct scene_follower);
    size_t available = s->scene_limit - scene_bytes(s) - (existing ? 0 : sizeof(*existing)) -
                       gb_scene_image_allocation(image);
    while (follower_bytes > available && gb_renderer_reclaim_pixels(s->renderer))
        available = s->scene_limit - scene_bytes(s) - (existing ? 0 : sizeof(*existing)) -
                    gb_scene_image_allocation(image);
    if (follower_bytes > available) {
        gb_scene_image_release(image);
        return -ENOSPC;
    }
    struct scene_follower *rows = follows ? malloc(follower_bytes) : nullptr;
    if (follows && !rows) {
        gb_scene_image_release(image);
        return -ENOMEM;
    }
    for (uint32_t i = 0; i < follows; ++i) {
        struct gb_scene_follower binding = gb_scene_image_follower(image, i);
        struct gb_layout_node node;
        if (gb_layout_input_node(input, binding.box, &node))
            abort();
        rows[i] = (struct scene_follower){.box = binding.box,
                                          .geometry = -1,
                                          .target = binding.target,
                                          .tau = follower_tau_usec(node.style->follower_tau)};
    }
    if (!existing) {
        existing = calloc(1, sizeof(*existing));
        if (!existing) {
            free(rows);
            gb_scene_image_release(image);
            return -ENOMEM;
        }
        existing->identity = result->scene;
        existing->backdrop.fd = -1;
        existing->active.owner = existing;
        existing->pending.owner = existing;
        if (RB_INSERT(scenes, &s->scenes, existing))
            abort();
        s->scene_used += sizeof(*existing);
    }
    discard_asset(s, &existing->pending);
    existing->pending.image = image;
    existing->pending.followers = rows;
    s->scene_used += follower_bytes;
    existing->pending.marquee_candidates = gb_scene_image_marquee_nodes(image);
    existing->admitted = result->revision;
    s->scene_used += gb_scene_image_allocation(image);
    return 0;
}

static int measure_leaf_node(struct gb_render_service *s, const struct asset *a, uint64_t scene_id,
                             uint64_t node, gb_raster_scale scale, double query_width,
                             struct gb_geometry_measurement *answer)
{
    const struct gb_layout_input *in = gb_scene_image_layout(a->image);
    const struct gb_text_run *run = asset_text(a, node);
    const struct gb_image_run *image_run = gb_scene_image_pixels(a->image, node);
    struct gb_layout_node lnode = {0};
    (void)gb_layout_input_node(in, node, &lnode);
    *answer = (struct gb_geometry_measurement){};
    if (run) {
        struct gb_text_measurement measured;
        int r =
            gb_renderer_measure_scene(s->renderer, scene_id, run, scale, query_width, &measured);
        if (!r)
            *answer = (struct gb_geometry_measurement){
                .content = {{measured.minimum, measured.maximum, measured.maximum},
                            {measured.height, measured.height, measured.height}},
                .baseline = {0, measured.alphabetic}};
        return r;
    }
    if (image_run && !image_run->asset)
        return 0;
    if (image_run) {
        struct gb_pixel_representation representation;
        uint32_t reference =
            image_run->representation == GB_PIXEL_AUTO ? 0 : image_run->representation;
        int r = gb_pixels_at(gb_pixel_asset_family(image_run->asset), reference, &representation);
        if (!r)
            *answer = (struct gb_geometry_measurement){
                .content = {{0, representation.width, representation.width},
                            {0, representation.height, representation.height}}};
        return r;
    }
    if (lnode.kind == GB_VIEW_PROVIDER) {
        gb_provider_view_measure((struct gb_provider_view){gb_scene_image_provider(a->image, node)},
                                 answer);
        return 0;
    }
    return -ENOTSUP;
}

static uint32_t follower_position(const struct asset *a, uint64_t box)
{
    uint32_t lo = 0, hi = gb_scene_image_followers(a->image);
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (a->followers[mid].box < box)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}
static int compare_follower_id(const void *a, const void *b)
{
    uint64_t x = ((const struct follower_identity *)a)->id,
             y = ((const struct follower_identity *)b)->id;
    return (x > y) - (x < y);
}
static int apply_follower(struct gb_geometry_state *geometry, struct scene_follower *f,
                          bool from_base)
{
    if (f->target == UINT64_MAX) {
        if (f->geometry >= 0)
            gb_geometry_detach_follower(geometry, f->geometry);
        f->geometry = -1;
    } else if (f->geometry >= 0) {
        return gb_geometry_set_box_follower(geometry, f->geometry, f->target, f->tau);
    } else {
        f->geometry = gb_geometry_attach_box_follower(geometry, from_base ? f->box : f->target,
                                                      f->tau, nullptr);
        if (f->geometry < 0)
            return -ENOENT;
        if (from_base && f->target != f->box)
            return gb_geometry_set_box_follower(geometry, f->geometry, f->target, f->tau);
    }
    return 0;
}
/* Capture logical position while the old layout still owns its target. Its
 * node and even its layout arena may disappear during the replacement solve. */
static int prepare_follower_origins(struct gb_render_service *s, struct scene *scene,
                                    struct asset *a)
{
    struct asset *old = scene->follower_asset;
    uint32_t count = gb_scene_image_followers(a->image);
    if (!old || old == a || !count || a->origins)
        return 0;
    uint32_t n = gb_scene_image_followers(old->image);
    if (!n)
        return 0;
    bool outgoing = false, incoming = false;
    uint32_t identities = 0;
    for (uint32_t i = 0; i < n; ++i) {
        if (gb_scene_image_follower(old->image, i).identity) {
            ++identities;
            outgoing |= old->followers[i].geometry >= 0;
        }
    }
    if (!outgoing)
        return 0;
    for (uint32_t i = 0; i < count && !incoming; ++i)
        incoming =
            a->followers[i].target != UINT64_MAX && gb_scene_image_follower(a->image, i).identity;
    if (!incoming)
        return 0;
    size_t bytes = (size_t)identities * sizeof(*a->origins);
    if (bytes > s->scene_limit - scene_bytes(s))
        return -ENOSPC;
    struct follower_identity *ids = malloc(bytes);
    if (!ids)
        return -ENOMEM;
    uint32_t used = 0;
    for (uint32_t i = 0; i < n; ++i) {
        uint64_t id = gb_scene_image_follower(old->image, i).identity;
        if (!id)
            continue;
        struct follower_identity *f = &ids[used++];
        *f = (struct follower_identity){.id = id, .incoming = -1};
        f->initialized = gb_geometry_get_follower_boxes(scene->geometry, old->followers[i].geometry,
                                                        &f->position, nullptr);
    }
    qsort(ids, used, sizeof(*ids), compare_follower_id);
    for (uint32_t i = 0; i < count; ++i) {
        struct follower_identity key = {.id = gb_scene_image_follower(a->image, i).identity};
        if (!key.id)
            continue;
        struct follower_identity *m = bsearch(&key, ids, used, sizeof(*ids), compare_follower_id);
        if (m && (m == ids || m[-1].id != key.id) && (m + 1 == ids + used || m[1].id != key.id))
            m->incoming = m->incoming == -1 ? (int32_t)i : -2;
    }
    a->origins = ids;
    a->origin_count = used;
    a->origin_capacity = identities;
    s->scene_used += bytes;
    return 0;
}

static int sync_scene_followers(struct gb_render_service *s, struct scene *scene, struct asset *a)
{
    uint32_t count = gb_scene_image_followers(a->image);
    int r = count ? gb_geometry_reserve_followers(scene->geometry, count) : 0;
    if (r)
        return r;
    struct asset *old = scene->follower_asset;
    if (old && old != a) {
        uint32_t n = gb_scene_image_followers(old->image);
        for (uint32_t i = 0; i < n; ++i) {
            if (old->followers[i].geometry >= 0)
                gb_geometry_detach_follower(scene->geometry, old->followers[i].geometry);
            old->followers[i].geometry = -1;
        }
    }
    for (uint32_t i = 0; i < a->origin_count; ++i) {
        const struct follower_identity *m = a->origins + i;
        if (m->incoming < 0 || !m->initialized)
            continue;
        struct scene_follower *f = a->followers + m->incoming;
        if (f->target != UINT64_MAX)
            f->geometry =
                gb_geometry_attach_box_follower(scene->geometry, f->target, f->tau, &m->position);
    }
    free(a->origins);
    a->origins = nullptr;
    s->scene_used -= (size_t)a->origin_capacity * sizeof(*a->origins);
    a->origin_capacity = a->origin_count = 0;
    scene->follower_asset = a;
    for (uint32_t i = 0; i < count; ++i)
        if ((r = apply_follower(scene->geometry, a->followers + i, false)))
            return r;
    return 0;
}

static int run_geometry_solve(struct gb_render_service *s, struct gb_geometry_state *gstate,
                              const struct asset *a, const struct gb_layout_input *new_input,
                              const struct gb_text_geometry *target,
                              struct gb_render_result *result)
{
    if (s->layouts != UINT64_MAX)
        ++s->layouts;
    int r = gb_geometry_begin(gstate, new_input, target->width, target->height, target->scale);
    while (!r || r == 1) {
        struct gb_geometry_query query;
        r = gb_geometry_progress(gstate, 256, &query);
        if (r != 1)
            continue;
        struct gb_geometry_measurement answer;
        int measured_result =
            measure_leaf_node(s, a, result->scene, query.node, target->scale, query.width, &answer);
        if (measured_result) {
            r = gb_geometry_reject(gstate, &query, measured_result);
            break;
        }
        r = gb_geometry_answer(gstate, &query, &answer);
        if (r)
            result->node = query.node;
    }
    if (r != 2) {
        uint64_t node = gb_geometry_state_error(gstate).node;
        if (node != UINT64_MAX)
            result->node = node;
        gb_geometry_cancel(gstate);
        return r;
    }
    return 0;
}

static int geometry(struct gb_render_service *s, struct scene *scene, struct asset *a,
                    const struct gb_text_geometry *target, size_t pixels,
                    struct gb_render_result *result)
{
    bool created = false;
    if (!scene->geometry) {
        for (;;) {
            size_t available = s->work_limit - pixels - s->work_used;
            int r = gb_geometry_state_create(&scene->geometry, gb_scene_image_layout(a->image),
                                             available);
            if (!r)
                break;
            if (r != -ENOSPC || !reclaim_one(s, scene, nullptr))
                return r;
        }
        scene->g_bound_image = a->image;
        s->work_used += gb_geometry_allocation(scene->geometry);
        link_geometry(s, scene);
        created = true;
    } else {
        unlink_geometry(s, scene);
        link_geometry(s, scene);
    }
    size_t baseline = scene_work(scene), owned = gb_geometry_allocation(scene->geometry);
    size_t budget = s->work_limit - pixels - (s->work_used - owned);
    int r = gb_geometry_set_budget(scene->geometry, budget);
    if (r)
        return r;
    struct reclaim request = {s, scene, baseline, pixels, true};
    const struct gb_workspace_reclaimer reclaimer = {&request, reserve};
    r = gb_geometry_set_reclaimer(scene->geometry, &reclaimer);
    if (r)
        return r;
    const struct gb_layout_input *next_in =
        (created || scene->g_bound_image == a->image) ? nullptr : gb_scene_image_layout(a->image);
    r = prepare_follower_origins(s, scene, a);
    if (!r)
        r = run_geometry_solve(s, scene->geometry, a, next_in, target, result);
    if (!r) {
        scene->g_bound_image = a->image;
        scene->g_revision = asset_revision(a);
        scene->g_width = target->width;
        scene->g_height = target->height;
        scene->g_scale = target->scale;
        scene->g_patches_dirty = false;
        scene->dirty_text_count = 0;
        if (a->patch && a->patch->scroll_count) {
            const struct gb_layout_input *in = gb_scene_image_layout(a->image);
            bool any_applied = false;
            bool packed = is_packed(a->patch, SCROLL_ROWS);
            const struct overlay_head *head =
                packed ? nullptr : a->patch->domains[SCROLL_ROWS].head;
            uint32_t groups = packed ? 1u : head->count;
            for (uint32_t g = 0; g < groups; g++) {
                const struct patch_scroll_entry *rows =
                    packed ? (const void *)packed_rows(a->patch, SCROLL_ROWS)
                           : (const void *)(head->slots[g].leaf + 1);
                uint32_t count = packed ? a->patch->scroll_count : head->slots[g].leaf->count;
                for (uint32_t i = 0; i < count; i++) {
                    const struct patch_scroll_entry *v = rows + i;
                    uint64_t src = node_source_id(in, v->node);
                    if (!gb_geometry_patch_scroll(scene->geometry, src, v->x, v->y))
                        any_applied = true;
                }
            }
            if (any_applied) {
                int cr = gb_geometry_commit_patches(scene->geometry, target->width, target->height,
                                                    target->scale);
                if (cr && cr != -ENOENT)
                    r = cr;
            }
        }
        if (!r)
            r = sync_scene_followers(s, scene, a);
    } else {
        /* If gb_geometry_begin switched s->input before failing, clear g_bound_image. */
        scene->g_bound_image = nullptr;
        scene->g_revision = 0;
        scene->g_width = scene->g_height = 0;
        scene->g_scale = 0;
    }
    int cleared = gb_geometry_set_reclaimer(scene->geometry, nullptr);
    if (cleared)
        abort();
    account_scene(s, scene, baseline);
    return r;
}

static int commit_geometry_patches(struct gb_render_service *s, struct scene *scene,
                                   struct asset *a, const struct gb_text_geometry *target,
                                   size_t pixels, struct gb_render_result *result,
                                   bool *need_full_solve)
{
    *need_full_solve = false;
    if (!scene->geometry || scene->g_bound_image != a->image || scene->g_width != target->width ||
        scene->g_height != target->height || scene->g_scale != target->scale) {
        *need_full_solve = true;
        return 0;
    }
    unlink_geometry(s, scene);
    link_geometry(s, scene);

    const struct gb_layout_input *in = gb_scene_image_layout(a->image);
    bool any_wrapping = false;
    for (uint32_t i = 0; i < scene->dirty_text_count; ++i) {
        uint64_t nid = scene->dirty_text_nodes[i];
        struct gb_geometry_measurement answer;
        int mr =
            measure_leaf_node(s, a, result->scene, nid, target->scale, (double)INFINITY, &answer);
        if (mr) {
            result->node = nid;
            return mr;
        }
        if (answer.content[0].minimum < answer.content[0].preferred)
            any_wrapping = true;
        int pr =
            gb_geometry_patch_leaf_invalidate(scene->geometry, node_source_id(in, nid), &answer);
        if (pr == -ENOENT) {
            *need_full_solve = true;
            return 0;
        }
        if (pr) {
            result->node = nid;
            return pr;
        }
    }

    size_t baseline = scene_work(scene), owned = gb_geometry_allocation(scene->geometry);
    size_t budget = s->work_limit - pixels - (s->work_used - owned);
    int r = gb_geometry_set_budget(scene->geometry, budget);
    if (r)
        return r;
    struct reclaim request = {s, scene, baseline, pixels, true};
    const struct gb_workspace_reclaimer reclaimer = {&request, reserve};
    r = gb_geometry_set_reclaimer(scene->geometry, &reclaimer);
    if (r)
        return r;
    int cr =
        gb_geometry_commit_patches(scene->geometry, target->width, target->height, target->scale);
    int cleared = gb_geometry_set_reclaimer(scene->geometry, nullptr);
    if (cleared)
        abort();
    account_scene(s, scene, baseline);
    if (cr == -ENOENT) {
        *need_full_solve = true;
        return 0;
    }
    if (cr)
        return cr;

    if (any_wrapping) {
        struct gb_geometry_frame *gf = gb_geometry_snapshot(scene->geometry);
        if (gf) {
            for (uint32_t i = 0; i < scene->dirty_text_count; ++i) {
                uint64_t nid = scene->dirty_text_nodes[i];
                struct gb_geometry_box box = {0};
                const struct gb_text_run *run = asset_text(a, nid);
                if (run && !gb_geometry_frame_box(gf, nid, &box)) {
                    struct gb_text_measurement m = {0};
                    double inner_w = fmax(0.0, box.width - box.padding[1] - box.padding[3]);
                    if (!gb_renderer_measure_scene(s->renderer, result->scene, run, target->scale,
                                                   (double)INFINITY, &m) &&
                        m.minimum < m.maximum && inner_w < m.maximum - 0.5) {
                        *need_full_solve = true;
                        break;
                    }
                }
            }
            gb_geometry_frame_release(gf);
        }
        if (*need_full_solve)
            return 0;
    }

    scene->g_revision = asset_revision(a);
    scene->g_width = target->width;
    scene->g_height = target->height;
    scene->g_scale = target->scale;
    scene->g_patches_dirty = false;
    scene->dirty_text_count = 0;
    return 0;
}

static int measure_scene(struct gb_render_service *s, struct scene *scene,
                         const struct gb_text_geometry *target, struct gb_render_result *result)
{
    struct asset *a = asset_revision(&scene->pending) == result->revision  ? &scene->pending
                      : asset_revision(&scene->active) == result->revision ? &scene->active
                                                                           : nullptr;
    if (!a)
        return -ESTALE;

    /* Fast path: reuse already-solved active geometry snapshot at identical dimensions/scale
     * without mutating live persistent struct gb_layout_ctx state. */
    if (a == &scene->active && scene->geometry && !scene->g_patches_dirty &&
        scene->g_bound_image == a->image && scene->g_revision == result->revision &&
        scene->g_width == target->width && scene->g_height == target->height &&
        scene->g_scale == target->scale) {
        struct gb_geometry_frame *gframe = gb_geometry_snapshot(scene->geometry);
        if (gframe) {
            struct gb_geometry_box root_box = {0};
            int r = gb_geometry_frame_box(gframe, 0, &root_box);
            gb_geometry_frame_release(gframe);
            if (r)
                return r;
            double cw = ceil(root_box.width), ch = ceil(root_box.height);
            uint32_t w = !(cw > 1.0)                   ? 1u
                         : cw >= (double)target->width ? target->width
                                                       : (uint32_t)cw;
            uint32_t h = !(ch > 1.0)                    ? 1u
                         : ch >= (double)target->height ? target->height
                                                        : (uint32_t)ch;
            result->node = ((uint64_t)w << 32) | (uint64_t)h;
            result->offset = 0;
            return 0;
        }
    }

    /* Non-destructive sizing query: always solve in an isolated scratch gb_geometry_state
     * so live persistent firewall watermarks, hysteresis variants, and followers on
     * scene->geometry are never disturbed by uncommitted/sizing queries. */
    struct gb_geometry_state *scratch = nullptr;
    for (;;) {
        size_t available = s->work_limit - s->work_used;
        int r = gb_geometry_state_create(&scratch, gb_scene_image_layout(a->image), available);
        if (!r)
            break;
        if (r != -ENOSPC || !reclaim_one(s, scene, nullptr))
            return r;
    }
    struct reclaim request = {s, scene, 0, 0, false};
    const struct gb_workspace_reclaimer reclaimer = {&request, reserve};
    int r = gb_geometry_set_reclaimer(scratch, &reclaimer);
    if (!r)
        r = run_geometry_solve(s, scratch, a, nullptr, target, result);
    int cleared = gb_geometry_set_reclaimer(scratch, nullptr);
    if (cleared)
        abort();
    if (r) {
        result->unresolved = 0;
        gb_geometry_state_destroy(&scratch);
        return r;
    }
    struct gb_geometry_frame *gframe = gb_geometry_snapshot(scratch);
    struct gb_geometry_box root_box = {0};
    r = gframe ? gb_geometry_frame_box(gframe, 0, &root_box) : -ENOENT;
    gb_geometry_frame_release(gframe);
    gb_geometry_state_destroy(&scratch);
    if (r)
        return r;
    double cw = ceil(root_box.width), ch = ceil(root_box.height);
    uint32_t w = !(cw > 1.0) ? 1u : cw >= (double)target->width ? target->width : (uint32_t)cw;
    uint32_t h = !(ch > 1.0) ? 1u : ch >= (double)target->height ? target->height : (uint32_t)ch;
    result->node = ((uint64_t)w << 32) | (uint64_t)h;
    result->offset = 0;
    return 0;
}

static int patch_scene(struct gb_render_service *s, struct scene *scene, const uint8_t *bytes,
                       uint32_t length, const struct gb_render_patch_header *hdr,
                       struct gb_render_result *result)
{
    if (!scene->active.image || scene->pending.image ||
        hdr->base_revision != asset_revision(&scene->active) || hdr->revision <= scene->admitted)
        return -ESTALE;

    struct asset *a = &scene->active;
    const struct gb_scene_image *img = a->image;
    const struct gb_layout_input *in = gb_scene_image_layout(img);
    const struct patch_state *old_p = a->patch;

    /* Phase 1: Zero-mutation full validation and staging of the next immutable patch_state. */
    int r = 0;
    struct patch_state *np = nullptr;
    enum { STACK_REFS = 32 };
    struct incoming inline_refs[STACK_REFS], *allocated_refs = nullptr;
    struct overlay_packet packet = {.bytes = bytes, .length = length};
    uint64_t wire_text_bytes = 0;
    bool followers = false;
    uint64_t previous[DOMAIN_COUNT] = {};
    uint32_t new_dirty_text_n = 0;
    for (uint32_t at = GB_RENDER_PATCH_BYTES; at < length;) {
        struct gb_render_patch_op value;
        uint32_t step;
        r = gb_render_patch_op_read(bytes + at, length - at, &value, &step);
        if (r)
            goto fail;
        at += step;
        const struct gb_render_patch_op *op = &value;
        unsigned domain = op_domain(op->kind);
        if (domain < DOMAIN_COUNT) {
            packet.unordered[domain] |= packet.counts[domain] && previous[domain] > op->node;
            previous[domain] = op->node;
        }
        switch (op->kind) {
        case GB_PATCH_TEXT:
            if (op->node >= in->count ||
                (in->kinds[op->node] & GB_LAYOUT_KIND_MASK) != GB_VIEW_TEXT ||
                !gb_scene_image_text(img, op->node)) {
                result->node = op->node;
                r = -EINVAL;
                goto fail;
            }
            if (op->text.length &&
                gb_utf8_portable_prefix(op->text.data, op->text.length) != op->text.length) {
                result->node = op->node;
                r = -EILSEQ;
                goto fail;
            }
            ++packet.counts[TEXT_ROWS];
            wire_text_bytes += op->text.length;
            break;
        case GB_PATCH_BG:
            if (op->node >= in->count) {
                result->node = op->node;
                r = -EINVAL;
                goto fail;
            }
            ++packet.counts[VISUAL_ROWS];
            break;
        case GB_PATCH_VISUAL: {
            if (op->node >= in->count) {
                result->node = op->node;
                r = -EINVAL;
                goto fail;
            }
            struct gb_visual_style vs;
            memcpy(&vs, op->visual.data, sizeof(vs));
            r = gb_visual_style_validate(&vs);
            if (r) {
                result->node = op->node;
                goto fail;
            }
            ++packet.counts[VISUAL_ROWS];
            break;
        }
        case GB_PATCH_SCROLL: {
            if (op->node >= in->count) {
                result->node = op->node;
                r = -EINVAL;
                goto fail;
            }
            struct gb_layout_node ln;
            if (gb_layout_input_node(in, op->node, &ln) ||
                (ln.kind != GB_VIEW_SCROLL && ln.style->overflow != GB_BOX_SCROLL)) {
                result->node = op->node;
                r = -EINVAL;
                goto fail;
            }
            ++packet.counts[SCROLL_ROWS];
            break;
        }
        case GB_PATCH_FOLLOWER: {
            struct gb_layout_node fln;
            if (op->node >= in->count || gb_layout_input_node(in, op->node, &fln) ||
                !(fln.style->flags & GB_BOX_FOLLOWER)) {
                result->node = op->node;
                r = -EINVAL;
                goto fail;
            }
            if (op->follower.target_box != UINT64_MAX && op->follower.target_box >= in->count) {
                result->node = op->follower.target_box;
                r = -ENOENT;
                goto fail;
            }
            followers = true;
            break;
        }
        default:
            r = -EPROTO;
            goto fail;
        }
    }

    /* An existing text directory keeps its key partition across immutable versions. */
    packet.text_shift =
        old_p && old_p->text_count ? old_p->text_shift
        : packet.counts[TEXT_ROWS] &&
                wire_text_bytes >= (uint64_t)packet.counts[TEXT_ROWS] * GB_LARGE_TEXT_BYTES
            ? GB_LARGE_TEXT_SHIFT
            : GB_OVERLAY_SHIFT;
    size_t n = (size_t)packet.counts[0] + packet.counts[1] + packet.counts[2], np_alloc = 0,
           old_credit = 0;
    bool need_overlay = n != 0;
    /* Small updates need no heap index. A constrained workspace can always replay the
     * immutable input by occupied 64-node ranges. */
    size_t work = s->work_limit - s->work_used;
    bool use_index = n > 1 && (n <= STACK_REFS || n <= work / sizeof(struct incoming));
    struct incoming *refs = use_index && n <= STACK_REFS ? inline_refs : nullptr;
    if (use_index && !refs) {
        allocated_refs = malloc(n * sizeof(*refs));
        refs = allocated_refs;
        if (refs)
            work -= n * sizeof(*refs);
    }
    if (refs) {
        packet.refs[0] = refs;
        packet.refs[1] = refs + packet.counts[0];
        packet.refs[2] = packet.refs[1] + packet.counts[1];
        uint32_t index[DOMAIN_COUNT] = {};
        for (uint32_t at = GB_RENDER_PATCH_BYTES; at < length;) {
            uint32_t start = at;
            struct gb_render_patch_op op = validated_op(&packet, at, &at);
            unsigned d = op_domain(op.kind);
            if (d < DOMAIN_COUNT)
                packet.refs[d][index[d]++] = (struct incoming){op.node, start};
        }
        for (unsigned d = 0; d < DOMAIN_COUNT; d++)
            if (packet.unordered[d])
                order_refs(packet.refs[d], packet.counts[d], work);
    }
    size_t dirty_grow_bytes = 0, dirty_minimum = 0;
    uint32_t dirty_next_cap = scene->dirty_text_cap;
    if (packet.counts[TEXT_ROWS]) {
        struct delta_groups text = {.packet = &packet, .domain = TEXT_ROWS};
        uint32_t k = 0;
        uint64_t id;
        while (next_touched(&text, &id)) {
            while (k < scene->dirty_text_count && scene->dirty_text_nodes[k] < id)
                k++;
            if (k == scene->dirty_text_count || scene->dirty_text_nodes[k] != id)
                new_dirty_text_n++;
        }
        if (new_dirty_text_n > UINT32_MAX - scene->dirty_text_count) {
            r = -EOVERFLOW;
            goto fail;
        }
        uint32_t need_dirty = scene->dirty_text_count + new_dirty_text_n;
        if (need_dirty > dirty_next_cap) {
            if (ckd_mul(&dirty_minimum, (size_t)(need_dirty - scene->dirty_text_cap),
                        sizeof(*scene->dirty_text_nodes))) {
                r = -EOVERFLOW;
                goto fail;
            }
            dirty_next_cap = dirty_next_cap ? dirty_next_cap : 4u;
            while (dirty_next_cap < need_dirty) {
                if (dirty_next_cap > UINT32_MAX / 2u) {
                    dirty_next_cap = need_dirty;
                    break;
                }
                dirty_next_cap *= 2u;
            }
            if (ckd_mul(&dirty_grow_bytes, (size_t)(dirty_next_cap - scene->dirty_text_cap),
                        sizeof(*scene->dirty_text_nodes))) {
                r = -EOVERFLOW;
                goto fail;
            }
        }
    }

    if (need_overlay) {
        r = plan_and_stage(s, old_p, &packet, a->image, hdr->revision, &dirty_grow_bytes,
                           dirty_minimum, &np, &np_alloc, &old_credit);
        if (r)
            goto fail;
    }
    if (dirty_grow_bytes == dirty_minimum && dirty_minimum)
        dirty_next_cap = scene->dirty_text_count + new_dirty_text_n;
    /* Allocate final persistent buffers while still in Phase 1 (fallible, zero mutation). */
    uint64_t *grown_dirty = nullptr;
    if (dirty_grow_bytes) {
        size_t total_dirty_bytes;
        if (ckd_mul(&total_dirty_bytes, dirty_next_cap, sizeof(*grown_dirty))) {
            r = -EOVERFLOW;
            goto fail;
        }
        grown_dirty = malloc(total_dirty_bytes);
        if (!grown_dirty) {
            r = -ENOMEM;
            goto fail;
        }
    }
    /* All required allocations have succeeded. Existing transition sources still belong to
     * the old asset. Grow optional transitions only from the exact final scene headroom. */
    uint64_t now_ns = service_clock_ns(s);
    size_t transition_growth = 0;
    if (packet.counts[VISUAL_ROWS]) {
        struct asset projected = *a;
        projected.patch = np;
        size_t available =
            s->scene_limit - (scene_bytes(s) - old_credit + np_alloc + dirty_grow_bytes);
        transition_growth = apply_patch_transitions(scene, &packet, &projected, now_ns, available);
    }
    if (grown_dirty) {
        if (scene->dirty_text_count)
            memcpy(grown_dirty, scene->dirty_text_nodes,
                   (size_t)scene->dirty_text_count * sizeof(*grown_dirty));
        free(scene->dirty_text_nodes);
        scene->dirty_text_nodes = grown_dirty;
        scene->dirty_text_cap = dirty_next_cap;
        s->scene_used += dirty_grow_bytes;
    }
    if (new_dirty_text_n) {
        uint32_t count = scene->dirty_text_count, to = 0, from = 0;
        struct delta_groups text = {.packet = &packet, .domain = TEXT_ROWS};
        uint64_t id;
        uint64_t *nodes = scene->dirty_text_nodes;
        if (count)
            memmove(nodes + new_dirty_text_n, nodes, (size_t)count * sizeof(*nodes));
        uint64_t *prior = nodes + new_dirty_text_n;
        while (next_touched(&text, &id)) {
            while (from < count && prior[from] < id)
                nodes[to++] = prior[from++];
            if (from < count && prior[from] == id)
                from++;
            nodes[to++] = id;
        }
        if (from < count)
            memmove(nodes + to, prior + from, (size_t)(count - from) * sizeof(*nodes));
        scene->dirty_text_count = count + new_dirty_text_n;
    }
    if (need_overlay) {
        struct delta_groups visual = {.packet = &packet, .domain = VISUAL_ROWS};
        uint64_t id;
        while (next_touched(&visual, &id)) {
            if ((in->kinds[id] & GB_LAYOUT_KIND_MASK) != GB_VIEW_TEXT)
                continue;
            struct patch_visual_entry before, after;
            const struct gb_visual_style *base = gb_scene_image_visual(img, id);
            a->marquee_candidates -= marquee_enabled(
                patch_read_visual(old_p, id, &before) && before.has_visual ? before.visual : base);
            a->marquee_candidates += marquee_enabled(
                patch_read_visual(np, id, &after) && after.has_visual ? after.visual : base);
        }
        if (a->patch)
            patch_state_release(a->patch);
        a->patch = np;
        s->scene_used += np_alloc;
        np = NULL;
    }

    s->scene_used += transition_growth;

    bool geom_ready = scene->geometry && scene->g_bound_image == img;
    if (need_overlay)
        scene->g_patches_dirty = true;
    else if (geom_ready && !scene->g_patches_dirty)
        scene->g_revision = result->revision;
    if (geom_ready) {
        for (uint32_t off = GB_RENDER_PATCH_BYTES; off < length;) {
            struct gb_render_patch_op op = validated_op(&packet, off, &off);
            if (op.kind == GB_PATCH_SCROLL)
                (void)gb_geometry_patch_scroll(scene->geometry, node_source_id(in, op.node),
                                               op.scroll.x, op.scroll.y);
            else if (op.kind == GB_PATCH_BG || op.kind == GB_PATCH_VISUAL)
                (void)gb_geometry_patch_paint_dirty(scene->geometry, node_source_id(in, op.node));
        }
    }
    if (followers)
        for (uint32_t off = GB_RENDER_PATCH_BYTES; off < length;) {
            struct gb_render_patch_op op = validated_op(&packet, off, &off);
            if (op.kind != GB_PATCH_FOLLOWER)
                continue;
            struct gb_layout_node ln;
            (void)gb_layout_input_node(in, op.node, &ln);
            struct scene_follower *sf = a->followers + follower_position(a, op.node);
            sf->target = op.follower.target_box;
            sf->tau = op.follower.tau_usec ? op.follower.tau_usec
                                           : follower_tau_usec(ln.style->follower_tau);
            if (geom_ready && apply_follower(scene->geometry, sf, true))
                abort();
            scene->last_follower_step_ns = now_ns;
            scene->followers_dirty = true;
        }

    a->patched_revision = scene->admitted = result->revision;
    r = 0;

fail:
    if (np)
        patch_state_free_unaccounted(np);
    free(allocated_refs);
    return r;
}

static void retain_damage(struct gb_render_service *s, struct gb_render_result *result,
                          struct gb_damage damage, size_t available)
{
    if (damage.count == GB_DAMAGE_FULL)
        return;
    uint32_t base = GB_RENDER_REPLY_BYTES;
    if (result->flags & GB_RENDER_CARET)
        base += 16 + result->positions.length;
    if (s->reply_limit < base || s->reply_limit - base < 4)
        return;
    gb_damage_limit(&damage, (s->reply_limit - base - 4) / 16);
    if (damage.count == GB_DAMAGE_FULL)
        return;
    uint32_t need = base + 4 + 16 * damage.count;
    size_t cap = s->reply ? s->reply_capacity : sizeof(s->small_reply);
    if (need > cap && need - s->reply_capacity <= available) {
        bool small = s->reply == nullptr;
        uint8_t *p = realloc(s->reply, need);
        if (p) {
            if (small)
                memcpy(p, s->small_reply, base);
            s->work_used += need - s->reply_capacity;
            s->reply_capacity = cap = need;
            s->reply = p;
            if (result->flags & GB_RENDER_CARET)
                result->positions.data = p + GB_RENDER_REPLY_BYTES + 16;
        }
    }
    if (cap < base + UINT64_C(4))
        return;
    gb_damage_limit(&damage, (uint32_t)((cap - base - 4) / 16));
    if (damage.count != GB_DAMAGE_FULL) {
        result->damage = damage;
        result->flags |= GB_RENDER_DAMAGE;
    }
}

static void retain_regions(struct gb_render_service *s, struct gb_render_result *result,
                           const struct gb_paint_frame *prepared, size_t available,
                           bool moving_content)
{
    uint32_t base = GB_RENDER_REPLY_BYTES;
    if (result->flags & GB_RENDER_CARET)
        base += 16u + result->positions.length;
    if (result->flags & GB_RENDER_DAMAGE)
        base += 4u + 16u * result->damage.count;
    if (s->reply_limit < base || s->reply_limit - base < GB_RENDER_REGIONS_FOOTER_BYTES)
        return;

    size_t in_n = 0, op_n = 0;
    const struct gb_layout_log_box *in_rects = gb_paint_frame_input_rects_sp120(prepared, &in_n);
    const struct gb_layout_log_box *op_rects = gb_paint_frame_opaque_rects_sp120(prepared, &op_n);
    /* A lifted background can uncover pixels at its old bounds. The
     * input region remains in the resting layout throughout the spring. */
    if (moving_content)
        op_n = 0;

    uint32_t limit_rects =
        (s->reply_limit - base - GB_RENDER_REGIONS_FOOTER_BYTES) / GB_RENDER_REGION_RECT_BYTES;
    uint64_t total_wanted = (uint64_t)in_n + (uint64_t)op_n;
    uint32_t want_rects = total_wanted > limit_rects ? limit_rects : (uint32_t)total_wanted;
    uint32_t want_need =
        base + GB_RENDER_REGIONS_FOOTER_BYTES + want_rects * GB_RENDER_REGION_RECT_BYTES;

    size_t cap = s->reply ? s->reply_capacity : sizeof(s->small_reply);
    if (want_need > cap) {
        size_t max_grow =
            s->reply_capacity > SIZE_MAX - available ? SIZE_MAX : s->reply_capacity + available;
        size_t grow_to = want_need <= max_grow ? want_need : max_grow;
        if (grow_to > cap && grow_to >= (size_t)base + GB_RENDER_REGIONS_FOOTER_BYTES) {
            bool small = s->reply == nullptr;
            uint8_t *p = realloc(s->reply, grow_to);
            if (p) {
                if (small)
                    memcpy(p, s->small_reply, base);
                s->work_used += grow_to - s->reply_capacity;
                s->reply_capacity = cap = grow_to;
                s->reply = p;
                if (result->flags & GB_RENDER_CARET)
                    result->positions.data = p + GB_RENDER_REPLY_BYTES + 16;
            }
        }
    }

    size_t usable = cap < s->reply_limit ? cap : s->reply_limit;
    if (usable < (size_t)base + GB_RENDER_REGIONS_FOOTER_BYTES)
        return;
    uint32_t max_rects =
        (uint32_t)((usable - base - GB_RENDER_REGIONS_FOOTER_BYTES) / GB_RENDER_REGION_RECT_BYTES);

    uint32_t emit_in = 0, emit_op = 0, rflags = 0;
    struct gb_render_region_rect in_union = {INT32_MAX, INT32_MAX, INT32_MIN, INT32_MIN};
    bool use_in_union = false;
    if (in_n <= max_rects) {
        emit_in = (uint32_t)in_n;
    } else if (max_rects >= 1u) {
        for (size_t i = 0; i < in_n; ++i) {
            if (in_rects[i].u0 < in_union.u0)
                in_union.u0 = in_rects[i].u0;
            if (in_rects[i].v0 < in_union.v0)
                in_union.v0 = in_rects[i].v0;
            if (in_rects[i].u1 > in_union.u1)
                in_union.u1 = in_rects[i].u1;
            if (in_rects[i].v1 > in_union.v1)
                in_union.v1 = in_rects[i].v1;
        }
        emit_in = 1u;
        use_in_union = true;
        rflags |= GB_RENDER_REGIONS_INPUT_OVERFLOW;
    } else {
        /* Never turn an interactive surface click-through when 0 rects fit. */
        return;
    }

    uint32_t rem = max_rects - emit_in;
    if (op_n <= rem) {
        emit_op = (uint32_t)op_n;
    } else {
        emit_op = rem;
        rflags |= GB_RENDER_REGIONS_OPAQUE_OVERFLOW;
    }

    uint8_t *dst = (s->reply ? s->reply : s->small_reply) + base;
    uint8_t *p = dst;
    if (use_in_union) {
        gb_render_region_rect_write(p, in_union);
        p += GB_RENDER_REGION_RECT_BYTES;
    } else {
        for (uint32_t i = 0; i < emit_in; ++i) {
            gb_render_region_rect_write(
                p, (struct gb_render_region_rect){in_rects[i].u0, in_rects[i].v0, in_rects[i].u1,
                                                  in_rects[i].v1});
            p += GB_RENDER_REGION_RECT_BYTES;
        }
    }
    for (uint32_t i = 0; i < emit_op; ++i) {
        gb_render_region_rect_write(p,
                                    (struct gb_render_region_rect){op_rects[i].u0, op_rects[i].v0,
                                                                   op_rects[i].u1, op_rects[i].v1});
        p += GB_RENDER_REGION_RECT_BYTES;
    }
    gb_put_u32(p, emit_in);
    gb_put_u32(p + 4, emit_op);
    gb_put_u32(p + 8, rflags);

    uint32_t in_bytes = emit_in * GB_RENDER_REGION_RECT_BYTES;
    uint32_t op_bytes = emit_op * GB_RENDER_REGION_RECT_BYTES;
    result->flags |= GB_RENDER_REGIONS;
    result->region_flags = rflags;
    result->input_regions = (struct gb_bytes){in_bytes ? dst : nullptr, in_bytes};
    result->opaque_regions = (struct gb_bytes){op_bytes ? dst + in_bytes : nullptr, op_bytes};
}

struct eval_trans_entry {
    uint64_t source_id;
    uint32_t bg;
    struct gb_visual_style vis;
};

struct frame_paint_ctx {
    struct asset *asset;
    const struct eval_trans_entry *trans;
    size_t trans_count;
    const struct node_marquee *marquees;
    size_t marquee_count;
    uint32_t next_follower;
};

static int cmp_eval_trans(const void *a, const void *b)
{
    uint64_t va = ((const struct eval_trans_entry *)a)->source_id;
    uint64_t vb = ((const struct eval_trans_entry *)b)->source_id;
    return (va > vb) - (va < vb);
}
static void frame_paint_acquire(void *owner)
{
    struct frame_paint_ctx *ctx = owner;
    gb_scene_image_acquire(ctx->asset->image);
}
static void frame_paint_release(void *owner)
{
    struct frame_paint_ctx *ctx = owner;
    gb_scene_image_release(ctx->asset->image);
}
static int frame_paint_item(const void *owner, uint64_t node, uint64_t source,
                            struct gb_paint_item *out)
{
    const struct frame_paint_ctx *ctx = owner;
    const struct asset *a = ctx->asset;
    const struct gb_scene_image *img = a->image;
    const struct gb_layout_input *in = gb_scene_image_layout(img);
    if (!out || node >= in->count)
        return -EINVAL;
    const struct gb_image_run *pixels = gb_scene_image_pixels(img, node);
    struct asset_appearance appearance = asset_appearance(a, node);
    *out = (struct gb_paint_item){.background = appearance.background,
                                  .text = asset_text(a, node),
                                  .image = pixels && pixels->asset ? pixels : nullptr,
                                  .visual = appearance.visual,
                                  .provider_subtree = gb_scene_image_provider(img, node),
                                  .provider_admitted = true,
                                  .provider_identity = gb_scene_image_provider_id(img, node)};

    if (ctx->trans_count) {
        size_t lo = 0, hi = ctx->trans_count;
        while (lo < hi) {
            size_t mid = lo + (hi - lo) / 2u;
            if (ctx->trans[mid].source_id < source)
                lo = mid + 1u;
            else
                hi = mid;
        }
        if (lo < ctx->trans_count && ctx->trans[lo].source_id == source) {
            out->background = ctx->trans[lo].bg;
            out->visual =
                gb_visual_style_is_plain(&ctx->trans[lo].vis) ? nullptr : &ctx->trans[lo].vis;
        }
    }
    if (ctx->marquee_count && (in->kinds[node] & GB_LAYOUT_KIND_MASK) == GB_VIEW_TEXT) {
        size_t lo = marquee_slot(ctx->marquees, ctx->marquee_count, source);
        if (lo != SIZE_MAX) {
            out->marquee_offset = ctx->marquees[lo].offset;
            out->marquee_cycle = ctx->marquees[lo].cycle;
        }
    }
    return 0;
}

static void frame_follower(void *owner, uint64_t node, struct gb_paint_item *item)
{
    struct frame_paint_ctx *ctx = owner;
    const struct asset *a = ctx->asset;
    uint32_t end = gb_scene_image_followers(a->image), f;
    if (gb_scene_image_layout(a->image)->implicit) {
        f = ctx->next_follower;
        while (f < end && a->followers[f].box < node)
            ++f;
        ctx->next_follower = f;
    } else
        f = follower_position(a, node);
    if (f < end && a->followers[f].box == node &&
        gb_geometry_get_follower_boxes(a->owner->geometry, a->followers[f].geometry,
                                       &item->box_override_sp120, &item->box_override_phys))
        item->has_box_override = item->has_box_override_phys = true;
}
/* A group always uses the merged field. For one element, analytic and
 * cached passes differ at the outer fringe and along corner boundaries.
 * Use the same clock as other presentation properties. No extra frames
 * are scheduled just to populate a cache. */
static bool advance_glass(struct glass_history *state, const struct gb_text_geometry *t,
                          const struct gb_paint_frame *paint, uint64_t time_ns)
{
    const struct gb_surface_face *f = &t->face;
    if (!f->material.kind) {
        *state = (struct glass_history){};
        return false;
    }
    bool controls = gb_material_controls(f->elements);
    uint32_t count = controls             ? 1u
                     : f->layout          ? gb_paint_material_count(paint)
                     : f->elements.length ? gb_material_rect_count(f->elements)
                                          : 1u;
    if (count != 1u) {
        *state = (struct glass_history){};
        return count > 1u;
    }
    double px = gb_scale_factor(f->backing);
    double scale = f->layout ? gb_scale_factor(f->ui_scale) : 1.;
    const struct gb_material_box *box =
        !controls && f->layout ? gb_paint_material_boxes(paint) : nullptr;
    struct gb_material_rect b = controls ? (struct gb_material_rect){0, 0, f->width, f->height, -1}
                                         : gb_material_source_rect(f, box, 0, scale);
    const struct gb_glass_feedback *g = &f->feedback;
    if (!controls && g->lift != 0 &&
        (!box || (g->press_source && box->source == g->press_source - 1)) &&
        wm_panel_hit((double)g->press_x - b.x, (double)g->press_y - b.y, b.width, b.height,
                     gb_material_corner(b, (double)f->material.radius * scale))) {
        double zoom = (double)gb_glass_zoom((float)fmax(b.width, b.height), g->lift);
        b.width *= zoom;
        b.height *= zoom;
    }
    double w = ceil(b.width * px), h = ceil(b.height * px);
    bool changed = state->backing != f->backing;
    if (changed || fabs(state->width_px - w) >= 2. || fabs(state->height_px - h) >= 2.) {
        state->backing = f->backing;
        state->width_px = w;
        state->height_px = h;
        changed = true;
    }
    return wm_sdf_stable(&state->age, (double)time_ns * 1e-9, b.width, b.height, &changed);
}

static int frame(struct gb_render_service *s, struct scene *scene,
                 struct gb_render_composition *ime, struct gb_text_geometry *target, int fd,
                 uint64_t capacity, uint64_t slot, uint64_t buffer, uint64_t displayed,
                 struct gb_render_result *result)
{
    struct asset *a = asset_revision(&scene->pending) == result->revision  ? &scene->pending
                      : asset_revision(&scene->active) == result->revision ? &scene->active
                                                                           : nullptr;
    if (!a)
        return -ESTALE;
    if (target->face.material.kind) {
        target->face.elements = gb_scene_image_surface_elements(a->image);
        if (target->face.layout != gb_material_uses_view(target->face.elements) ||
            (gb_material_controls(target->face.elements) && !target->face.interactive))
            return -EINVAL;
        /* The scene may retain an idle binding while changing material
         * ownership. Never give a foreground-only draw a backdrop. */
        if (target->face.delegated)
            target->face.backdrop = (struct gb_surface_backdrop){.fd = -1};
        else if (!target->face.crop.rect.x1)
            target->face.backdrop = scene->backdrop;
    }
    struct gb_render_gpu_origin origin = {};
    if (result->sequence <= scene->history.last)
        return -ESTALE;
    if (slot) {
        int r = s->gpu.resolve(s->gpu.owner, slot, target, result->sequence, &origin);
        if (r)
            return r;
        if (origin.previous != buffer)
            buffer = 0;
    }
    uint64_t samples = (uint64_t)target->pixel_width * target->pixel_height;
    if (samples > SIZE_MAX / 8)
        return -EOVERFLOW;
    if (!slot) {
        uint64_t span = (uint64_t)target->stride * target->pixel_height + GB_RENDER_CONTROL;
        long page = sysconf(_SC_PAGESIZE);
        if (page <= 0 || target->offset % (uint64_t)page || target->offset > capacity ||
            span > capacity - target->offset)
            return -EINVAL;
    }
    size_t pixels = slot && gb_direct_color(origin.encoding, s->mode) ? 0 : (size_t)samples * 8;
    if (pixels > s->work_limit)
        return -ENOSPC;
    size_t reply = 0;
    if (ime) {
        uint64_t need = GB_RENDER_REPLY_BYTES + 16 + (uint64_t)ime->count * 24;
        if (need > s->reply_limit)
            return -EMSGSIZE;
        if (need > sizeof(s->small_reply))
            reply = (size_t)need;
    }
    if (reply > s->work_limit - pixels)
        return -ENOSPC;
    while (s->work_used > s->work_limit - pixels - reply)
        if (!reclaim_one(s, nullptr, nullptr))
            return -ENOSPC;
    if (reply) {
        s->reply = malloc(reply);
        if (!s->reply)
            return -ENOMEM;
        s->reply_capacity = reply;
        s->work_used += reply;
    }
    uint64_t now_ns = service_clock_ns(s);
    if (a == &scene->pending)
        start_scene_transitions(s, scene, now_ns);
    prune_transitions(scene, now_ns);
    bool has_trans = scene->trans_count > 0;
    bool has_mq_cand = a->marquee_candidates != 0;
    bool marquee_prepared = has_mq_cand && scene->marquee_revision == asset_revision(a) &&
                            scene->marquee_fonts == gb_renderer_font_reloads(s->renderer) &&
                            !scene->g_patches_dirty && scene->marquee_width == target->width &&
                            scene->marquee_height == target->height &&
                            scene->marquee_scale == target->scale;
    if (!has_mq_cand)
        scene->marquee_count = 0;
    bool followers_anim = gb_geometry_followers_animating(scene->geometry);
    bool was_followers_anim = followers_anim;
    bool animating = has_trans || followers_anim;

    struct eval_trans_entry *trans_eval = nullptr;
    uint32_t follower_count = gb_scene_image_followers(a->image);
    struct gb_paint_frame *candidate = nullptr;
    struct gb_visual *new_visual = nullptr;
    int hit_fd = -1;
    size_t hit_bytes = 0;
    uint64_t hit_geometry = 0;
    struct asset *hit_source = nullptr;
    uint64_t cur_rev = asset_revision(a);
    bool paint_matches = a->paint && gb_paint_frame_generation(a->paint) == cur_rev &&
                         a->width == target->width && a->height == target->height &&
                         a->scale == target->scale;
    bool cached = !has_trans && (!has_mq_cand || (marquee_prepared && !scene->marquee_count)) &&
                  !followers_anim && !scene->followers_dirty && !scene->g_patches_dirty &&
                  !a->animated && paint_matches;
    int r = 0;
    if (!cached) {
        bool geom_matches = scene->geometry && scene->g_bound_image == a->image &&
                            scene->g_revision == cur_rev && scene->g_width == target->width &&
                            scene->g_height == target->height && scene->g_scale == target->scale &&
                            !scene->g_patches_dirty;
        if (!geom_matches) {
            bool need_full = true;
            if (a == &scene->active && scene->g_patches_dirty && scene->geometry &&
                scene->g_bound_image == a->image && scene->g_width == target->width &&
                scene->g_height == target->height && scene->g_scale == target->scale) {
                r = commit_geometry_patches(s, scene, a, target, pixels, result, &need_full);
                if (r)
                    goto done;
            }
            if (need_full) {
                r = geometry(s, scene, a, target, pixels, result);
                if (r)
                    goto done;
            }
        }
        /* Re-check followers after geometry solve/reconcile (scene may have declared new ones). */
        if (follower_count && scene->geometry) {
            uint32_t dt_usec = 0;
            if ((was_followers_anim || scene->followers_dirty) && scene->last_follower_step_ns &&
                now_ns > scene->last_follower_step_ns) {
                uint64_t delta_us = (now_ns - scene->last_follower_step_ns) / 1000u;
                dt_usec = delta_us > UINT32_MAX ? UINT32_MAX : (uint32_t)delta_us;
            }
            scene->last_follower_step_ns = now_ns;
            (void)gb_geometry_step_followers(scene->geometry, dt_usec, target->scale, nullptr, 0,
                                             nullptr);
            followers_anim = gb_geometry_followers_animating(scene->geometry);
        } else {
            followers_anim = false;
        }
        struct gb_geometry_frame *geometry_frame = gb_geometry_snapshot(scene->geometry);
        if (marquee_prepared && geom_matches) {
            for (size_t k = 0; k < scene->marquee_count; ++k) {
                struct node_marquee *m = scene->marquees + k;
                m->offset = marquee_offset(now_ns, m->start_ns, m->speed, m->cycle);
            }
        } else if (has_mq_cand)
            update_scene_marquees(s, scene, a, geometry_frame, target, result->scene, now_ns);
        bool has_mq = scene->marquee_count > 0;
        animating = has_trans || has_mq || followers_anim;
        if (!animating && !a->animated && !scene->followers_dirty && paint_matches) {
            gb_geometry_frame_release(geometry_frame);
            cached = true;
        } else {
            size_t trans_eval_count = 0;
            if (has_trans) {
                trans_eval = malloc(scene->trans_count * sizeof(*trans_eval));
                if (trans_eval) {
                    for (size_t k = 0; k < scene->trans_count; ++k) {
                        trans_eval[k].source_id = scene->transitions[k].source_id;
                        eval_transition_style(&scene->transitions[k], now_ns, &trans_eval[k].vis);
                        trans_eval[k].bg = !(trans_eval[k].vis.flags & GB_VISUAL_HAS_GRADIENT)
                                               ? linear_to_argb(trans_eval[k].vis.background_linear)
                                               : 0;
                    }
                    trans_eval_count = scene->trans_count;
                    if (trans_eval_count > 1)
                        qsort(trans_eval, trans_eval_count, sizeof(*trans_eval), cmp_eval_trans);
                } else {
                    has_trans = false;
                }
            }
            animating = has_trans || has_mq || followers_anim;
            bool use_custom = animating || a->patch != nullptr || follower_count > 0;
            struct frame_paint_ctx pctx = {.asset = a,
                                           .trans = trans_eval,
                                           .trans_count = trans_eval_count,
                                           .marquees = scene->marquees,
                                           .marquee_count = scene->marquee_count};
            struct gb_paint_source base_source = gb_scene_image_paint(a->image);
            struct gb_paint_source source =
                use_custom ? (struct gb_paint_source){&pctx,
                                                      frame_paint_acquire,
                                                      frame_paint_release,
                                                      frame_paint_item,
                                                      base_source.hit_test,
                                                      follower_count ? frame_follower : nullptr}
                           : base_source;
            struct reclaim request = {s, scene, 0, pixels, false};
            const struct gb_workspace_reclaimer reclaimer = {&request, reserve};
            struct gb_geometry_error error = {.node = UINT64_MAX, .source = UINT64_MAX};
            r = gb_paint_prepare_reclaim(geometry_frame, &source, result->scene, result->revision,
                                         target->scale, s->work_limit - pixels - s->work_used,
                                         &reclaimer, &candidate, &error);
            gb_geometry_frame_release(geometry_frame);
            if (r) {
                result->node = error.node;
                goto done;
            }
            if (use_custom) {
                if (a->patch)
                    gb_paint_frame_rebind_owner(candidate, a->patch, patch_state_acquire,
                                                patch_state_release);
                else
                    gb_scene_image_rebind_paint(candidate, a->image);
            }
            if (source.hit_test || gb_paint_material_count(candidate)) {
                if (a->hit_bytes && gb_paint_frame_same_hits(a->paint, candidate))
                    hit_source = a;
                else if (a != &scene->active && scene->active.hit_bytes &&
                         gb_paint_frame_same_hits(scene->active.paint, candidate))
                    hit_source = &scene->active;
                if (hit_source) {
                    hit_bytes = hit_source->hit_bytes;
                    hit_geometry = hit_source->hit_geometry;
                } else {
                    size_t required, available;
                    r = gb_hit_image_required(candidate, GB_HIT_ORDERED, &hit_bytes);
                    if (r || ckd_add(&required, gb_paint_frame_allocation(candidate), hit_bytes)) {
                        r = r ? r : -EOVERFLOW;
                        goto done;
                    }
                    r = reserve(&request, required, &available);
                    if (!r)
                        r = gb_hit_image_prepare(&hit_fd, candidate, result->sequence,
                                                 GB_HIT_ORDERED,
                                                 available - gb_paint_frame_allocation(candidate));
                    if (r)
                        goto done;
                    hit_geometry = result->sequence;
                }
            }
        }
    }
    size_t available = s->work_limit - pixels - s->work_used;
    size_t paint_bytes = gb_paint_frame_allocation(candidate);
    if (paint_bytes > available || (!hit_source && hit_bytes > available - paint_bytes)) {
        r = -ENOSPC;
        goto done;
    }
    available -= paint_bytes + (hit_source ? 0 : hit_bytes);
    if (ime) {
        ime->positions = (reply ? s->reply : s->small_reply) + GB_RENDER_REPLY_BYTES + 16;
        ime->workspace = available;
    }
    const struct gb_paint_frame *prepared = cached ? a->paint : candidate;
    struct glass_history glass = scene->glass;
    target->face.cached_sdf = advance_glass(&glass, target, prepared, now_ns);
    target->face.budget = available;
    struct gb_render_patch patch = {.scene = result->scene,
                                    .layer = &scene->layer,
                                    .extend_draw = gb_visual_extend_draw,
                                    .sequence = result->sequence,
                                    .base = buffer,
                                    .mode = s->mode,
                                    .history = &scene->history,
                                    .change.count = GB_DAMAGE_FULL,
                                    .repair.count = GB_DAMAGE_FULL,
                                    .copied_pixels = samples,
                                    .painted_pixels = samples};
    struct gb_damage display = {.count = GB_DAMAGE_FULL};
    if (s->mode != GB_REDRAW_FULL) {
        const struct gb_visual *old =
            origin.device == scene->device && origin.device_epoch == scene->device_epoch &&
                    origin.format == scene->format && origin.encoding == scene->encoding &&
                    origin.modifier == scene->modifier
                ? scene->active.visual
                : nullptr;
        if (gb_visual_reusable(old, target, prepared, ime) &&
            gb_visual_subpixel(old) == gb_renderer_subpixel(s->renderer)) {
            patch.visual = old;
            patch.change.count = 0;
        } else {
            r = gb_visual_prepare(s->renderer, target, prepared, ime, old, available, &new_visual,
                                  &patch.change);
            if (r == -ENOBUFS && target->face.material.kind && scene->active.visual) {
                /* A retained face may fit alone but leave too little
                 * workspace for its successor. Keep paint, geometry,
                 * input and the bound wallpaper. Evict only the visual
                 * cache and retry with a full damage witness. */
                size_t released = gb_visual_bytes(scene->active.visual);
                gb_visual_destroy(&scene->active.visual);
                s->work_used -= released;
                available += released;
                target->face.budget = available;
                if (ime)
                    ime->workspace = available;
                patch.change.count = GB_DAMAGE_FULL;
                r = gb_visual_prepare(s->renderer, target, prepared, ime, nullptr, available,
                                      &new_visual, &patch.change);
            }
            if (r && r != -ENOBUFS)
                goto done;
            patch.visual = new_visual;
        }
        if (patch.visual) {
            gb_visual_metadata(patch.visual, ime, &result->unresolved);
            if (s->mode == GB_REDRAW_TILES)
                gb_damage_tiles(&patch.change, target->pixel_width, target->pixel_height);
            gb_damage_since(&scene->history, buffer, &patch.change, &patch.repair);
            if (gb_damage_display_base(&scene->history, displayed))
                gb_damage_since(&scene->history, displayed, &patch.change, &display);
            if (s->mode == GB_REDRAW_BOX) {
                gb_damage_limit(&patch.repair, 1);
                gb_damage_limit(&display, 1);
            }
        }
    }
    r = slot ? s->gpu.paint(s->gpu.owner, origin.slot, s->renderer, target, prepared,
                            result->sequence, &result->unresolved, ime, &patch)
             : gb_renderer_paint_patch(s->renderer, fd, capacity, target, prepared,
                                       result->sequence, &result->unresolved, ime, &patch);
    if (r)
        goto done;
    scene->glass = glass;
    if (animating)
        result->flags |= GB_RENDER_ANIMATING;
    if (ime) {
        result->flags |= GB_RENDER_CARET;
        result->cursor = ime->base;
        result->positions = (struct gb_bytes){ime->positions, ime->count * 24};
    }
    {
        if (hit_source) {
            size_t h_before = scene_work(scene);
            hit_fd = hit_source->hit_fd;
            hit_source->hit_fd = -1;
            hit_source->hit_bytes = 0;
            hit_source->hit_geometry = 0;
            account_scene(s, scene, h_before);
        }
        if (a == &scene->pending) {
            /* Promote pending -> active while preserving persistent scene->geometry! */
            discard_asset(s, &scene->active);
            if (scene->follower_asset == a)
                scene->follower_asset = &scene->active;
            scene->active = *a;
            scene->active.owner = scene;
            *a = (struct asset){.owner = scene};
            a = &scene->active;
            scene->dirty_text_count = 0;
            scene->g_patches_dirty = false;
        }
        size_t before_scene = scene_work(scene);
        if (new_visual || !patch.visual)
            gb_visual_destroy(&a->visual);
        if (candidate) {
            if (a->paint) {
                unlink_paint(s, a);
                discard_hit(a);
                gb_paint_frame_release(a->paint);
            }
            a->paint = candidate;
            a->hit_fd = hit_fd;
            a->hit_bytes = hit_bytes;
            a->hit_geometry = hit_geometry;
            a->animated = animating;
            hit_fd = -1;
            candidate = nullptr;
            a->width = target->width;
            a->height = target->height;
            a->scale = target->scale;
            link_paint(s, a);
        } else {
            unlink_paint(s, a);
            link_paint(s, a);
        }
        if (new_visual) {
            a->visual = new_visual;
            new_visual = nullptr;
        }
        account_scene(s, scene, before_scene);
    }
    scene->followers_dirty = false;
    if (a->hit_bytes) {
        s->reply_resource = a->hit_fd;
        result->flags |= GB_RENDER_HIT_IMAGE;
        result->hit_geometry = a->hit_geometry;
    }
    if (target->face.delegated && target->face.cached_sdf)
        result->flags |= GB_RENDER_GLASS_CACHED_SDF;
    scene->device = origin.device;
    scene->device_epoch = origin.device_epoch;
    scene->modifier = origin.modifier;
    scene->format = origin.format;
    scene->encoding = origin.encoding;
    retain_damage(s, result, display, s->work_limit - pixels - s->work_used);
    retain_regions(s, result, a->paint, s->work_limit - pixels - s->work_used,
                   target->face.interactive && target->face.feedback.lift != 0.f &&
                       (target->face.layout || !target->face.elements.length));
    size_t before = scene->history.bytes;
    gb_damage_advance(&scene->history, result->sequence, displayed, &patch.change,
                      s->work_limit - pixels - s->work_used);
    s->work_used += scene->history.bytes - before;
    ++s->damage.frames;
    s->damage.painted += patch.painted_pixels;
    s->damage.copied += patch.copied_pixels;
    s->damage.empty_repairs += patch.repair.count == 0;
    s->damage.displayed +=
        gb_damage_pixels(result->flags & GB_RENDER_DAMAGE ? &result->damage : nullptr,
                         target->pixel_width, target->pixel_height);
done:
    free(trans_eval);
    gb_visual_destroy(&new_visual);
    if (hit_fd >= 0)
        (void)close(hit_fd);
    gb_paint_frame_release(candidate);
    if (r) {
        result->unresolved = 0;
        if (r == -ENOSPC || r == -ENOMEM || !scene->g_bound_image ||
            scene->g_bound_image != scene->active.image)
            discard_scene_geometry(s, scene);
    }
    return r;
}
void gb_render_service_execute(struct gb_render_service *s, int arena_fd, uint64_t arena_bytes,
                               const uint8_t *bytes, uint32_t length, int resource_fd,
                               uint64_t sequence, struct gb_render_result *result)
{
    if (s && s->reply) {
        s->work_used -= s->reply_capacity;
        free(s->reply);
        s->reply = nullptr;
        s->reply_capacity = 0;
    }
    if (s)
        s->reply_resource = -1;
    if (!result)
        return;
    *result = (struct gb_render_result){.sequence = sequence,
                                        .node = UINT64_MAX,
                                        .offset = UINT64_MAX,
                                        .error = -EPROTO,
                                        .damage.count = GB_DAMAGE_FULL};
    if (!s || !bytes || length < 8 || !sequence || gb_get_u32(bytes + 4) != length)
        return;
    uint32_t operation = gb_get_u32(bytes);
    if (operation == GB_RENDER_PIXELS_LOAD || operation == GB_RENDER_PIXELS_DROP) {
        if (length != GB_RENDER_META_BYTES || !gb_get_u64(bytes + 8) || gb_get_u64(bytes + 16) ||
            ((operation == GB_RENDER_PIXELS_LOAD) != (resource_fd >= 0)))
            return;
        result->scene = gb_get_u64(bytes + 8);
        result->revision = 0;
        result->error = operation == GB_RENDER_PIXELS_LOAD
                            ? load_pixels(s, result->scene, resource_fd, result)
                            : drop_pixels(s, result->scene);
        return;
    }
    if (operation == GB_RENDER_SCENE_BACKDROP) {
        uint64_t scene_id = 0;
        struct gb_surface_backdrop next = {.fd = -1};
        int r = gb_render_decode_backdrop(bytes, length, &scene_id, &next);
        if (r == -EPROTO)
            return;
        result->scene = scene_id;
        result->revision = next.revision;
        if (r) {
            if (resource_fd >= 0)
                return;
            result->error = r;
            return;
        }
        struct scene key = {.identity = scene_id};
        struct scene *scene = RB_FIND(scenes, &s->scenes, &key);
        if (!scene) {
            result->error = -ENOENT;
            return;
        }
        if (!next.revision) {
            if (resource_fd >= 0)
                return;
            discard_backdrop(scene);
            result->error = 0;
            return;
        }
        if (resource_fd >= 0) {
            uint64_t pixels = 0, req_bytes = 0;
            if (ckd_mul(&pixels, (uint64_t)next.wall_px_w, (uint64_t)next.wall_px_h) ||
                ckd_mul(&req_bytes, pixels, 4u)) {
                result->error = -EOVERFLOW;
                return;
            }
            struct stat st;
            if (fstat(resource_fd, &st) < 0) {
                result->error = -errno;
                return;
            }
            if (!S_ISREG(st.st_mode) || st.st_size < 0 || (uint64_t)st.st_size < req_bytes) {
                result->error = -EINVAL;
                return;
            }
            int dup_fd = fcntl(resource_fd, F_DUPFD_CLOEXEC, 0);
            if (dup_fd < 0) {
                result->error = -errno;
                return;
            }
            discard_backdrop(scene);
            next.fd = dup_fd;
            scene->backdrop = next;
            result->error = 0;
            return;
        }
        if (scene->backdrop.fd < 0 || scene->backdrop.revision != next.revision ||
            scene->backdrop.wall_px_w != next.wall_px_w ||
            scene->backdrop.wall_px_h != next.wall_px_h) {
            result->error = -ESTALE;
            return;
        }
        next.fd = scene->backdrop.fd;
        scene->backdrop = next;
        result->error = 0;
        return;
    }
    bool gpu_frame = operation == GB_RENDER_GRAPHITE_FRAME;
    bool draw = gpu_frame || operation == GB_RENDER_SCENE_FRAME;
    bool patch = operation == GB_RENDER_SCENE_PATCH;
    bool measure = operation == GB_RENDER_SCENE_MEASURE;
    bool scene_command = operation == GB_RENDER_SCENE_LOAD || draw || patch || measure ||
                         operation == GB_RENDER_SCENE_DROP || operation == GB_RENDER_SCENE_ABORT;
    if (!scene_command) {
        if (resource_fd >= 0 || s->gpu.paint)
            return;
        result->error = gb_renderer_execute(s->renderer, arena_fd, arena_bytes, bytes, length,
                                            sequence, &result->unresolved);
        if (result->error)
            result->unresolved = 0;
        return;
    }
    if (draw    ? length < GB_RENDER_FRAME_BYTES
        : patch ? length < GB_RENDER_PATCH_BYTES
                : length != (measure ? GB_RENDER_MEASURE_BYTES : GB_RENDER_META_BYTES))
        return;
    result->scene = gb_get_u64(bytes + 8);
    result->revision = gb_get_u64(bytes + 16);
    uint32_t flags = draw ? gb_render_frame_flags(bytes) : 0;
    bool cropped = (flags & GB_RENDER_FRAME_CROP) != 0;
    bool dma = (flags & GB_RENDER_FRAME_CROP_DMA) != 0;
    if (!result->scene || !result->revision ||
        ((operation == GB_RENDER_SCENE_LOAD || cropped) != (resource_fd >= 0)))
        return;
    struct scene key = {.identity = result->scene};
    struct scene *scene = RB_FIND(scenes, &s->scenes, &key);
    if (operation == GB_RENDER_SCENE_LOAD)
        result->error = stage(s, scene, resource_fd, result);
    else if (patch) {
        struct gb_render_patch_header phdr;
        if (gb_render_patch_validate(bytes, length, &phdr))
            return;
        result->error = scene ? patch_scene(s, scene, bytes, length, &phdr, result) : -ENOENT;
    } else if (!scene)
        result->error = -ENOENT;
    else if (measure) {
        uint32_t max_w = gb_get_u32(bytes + 24), max_h = gb_get_u32(bytes + 28);
        gb_raster_scale scale = gb_get_u64(bytes + 32);
        if (!max_w || !max_h || !gb_scale_canonical(scale) || !gb_scale_extent(scale, max_w) ||
            !gb_scale_extent(scale, max_h)) {
            result->error = -EINVAL;
            return;
        }
        struct gb_text_geometry measure_target = {.identity = result->scene,
                                                  .width = max_w,
                                                  .height = max_h,
                                                  .pixel_width = gb_scale_extent(scale, max_w),
                                                  .pixel_height = gb_scale_extent(scale, max_h),
                                                  .scale = scale};
        result->error = measure_scene(s, scene, &measure_target, result);
    } else if (draw) {
        if (gpu_frame ? !s->gpu.paint || !gb_get_u64(bytes + 24) : arena_fd < 0 || !arena_bytes)
            return;
        uint32_t header = GB_RENDER_FRAME_BYTES + (cropped ? GB_RENDER_FRAME_CROP_BYTES : 0);
        if (bytes[75] > GB_SUBPIXEL_VERTICAL_BGR + 1u || length < header ||
            (flags & ~(uint32_t)(GB_RENDER_FRAME_CROP | GB_RENDER_FRAME_CROP_DMA)) ||
            (dma && !cropped))
            return;
        struct gb_render_composition ime = {
            .anchor = {gb_get_u64(bytes + 56), gb_get_u32(bytes + 64), gb_get_u32(bytes + 68)},
            .count = gb_get_u32(bytes + 72) & 0x00ffffffu,
            .overlays = {bytes + header, length - header}};
        if ((!ime.anchor.identity &&
             (ime.anchor.byte || ime.anchor.spaces || ime.count || ime.overlays.length)) ||
            (uint64_t)ime.count * (8 + 32 + 12 + 1) > ime.overlays.length ||
            (!ime.count && ime.overlays.length))
            return;
        struct gb_text_geometry target;
        if (gb_render_frame_target(bytes, &target)) {
            result->error = -EINVAL;
            return;
        }
        if (cropped) {
            const uint8_t *p = bytes + GB_RENDER_FRAME_BYTES;
            struct gb_surface_backdrop wall = scene->backdrop;
            if (!wall.revision || gb_get_u64(p) != wall.revision) {
                result->error = -ESTALE;
                return;
            }
            struct wm_backdrop_rect full = {0, 0, wall.wall_px_w, wall.wall_px_h};
            struct wm_backdrop_rect rect = {gb_get_u32(p + 16), gb_get_u32(p + 20),
                                            gb_get_u32(p + 24), gb_get_u32(p + 28)};
            uint64_t revision = gb_get_u64(p + 8);
            if (!target.face.material.kind || revision <= wall.revision ||
                !wm_backdrop_contains(full, rect)) {
                result->error = -EINVAL;
                return;
            }
            /* The panel builder validates the file size before mapping. It
             * copies every retained texel before the worker releases the fd. */
            wall.revision = revision;
            wall.fd = resource_fd;
            target.face.backdrop = wall;
            target.face.crop = (struct wm_backdrop_crop){rect, dma};
        }
        uint32_t frame_subpixel = 0;
        if (gb_render_frame_has_subpixel(bytes, &frame_subpixel))
            gb_render_service_set_subpixel(s, frame_subpixel);
        result->error = frame(s, scene, ime.anchor.identity ? &ime : nullptr, &target, arena_fd,
                              arena_bytes, gpu_frame ? gb_get_u64(bytes + 24) : 0,
                              gb_get_u64(bytes + 76), gb_get_u64(bytes + 84), result);
    } else if (operation == GB_RENDER_SCENE_ABORT) {
        if (gb_scene_image_revision(scene->pending.image) != result->revision)
            result->error = -ESTALE;
        else {
            discard_asset(s, &scene->pending);
            result->error = 0;
        }
    } else if (scene->admitted != result->revision)
        result->error = -ESTALE;
    else {
        RB_REMOVE(scenes, &s->scenes, scene);
        gb_renderer_forget_layer(s->renderer, &scene->layer);
        discard_history(s, scene);
        discard_transitions(s, scene);
        discard_marquees(s, scene);
        discard_dirty_texts(s, scene);
        discard_backdrop(scene);
        discard_asset(s, &scene->active);
        discard_asset(s, &scene->pending);
        discard_scene_geometry(s, scene);
        gb_renderer_drop_scene(s->renderer, scene->identity);
        free(scene);
        s->scene_used -= sizeof(*scene);
        result->error = 0;
    }
}
int gb_render_service_resource(const struct gb_render_service *s)
{
    return s ? s->reply_resource : -1;
}
void gb_render_service_reply_limit(struct gb_render_service *s, uint32_t limit)
{
    if (s)
        s->reply_limit = limit;
}
struct gb_bytes gb_render_service_reply(struct gb_render_service *s,
                                        const struct gb_render_result *r,
                                        uint8_t ordinary[GB_RENDER_REPLY_BYTES])
{
    if (!(r->flags & (GB_RENDER_CARET | GB_RENDER_DAMAGE | GB_RENDER_REGIONS))) {
        gb_render_result_write(ordinary, r);
        return (struct gb_bytes){ordinary, GB_RENDER_REPLY_BYTES};
    }
    uint8_t *p = s->reply ? s->reply : s->small_reply;
    uint32_t size = GB_RENDER_REPLY_BYTES;
    gb_render_result_write(p, r);
    if (r->flags & GB_RENDER_CARET) {
        gb_cursor_rect_write(p + size, r->cursor);
        size += 16 + r->positions.length;
    }
    if (r->flags & GB_RENDER_DAMAGE) {
        for (uint32_t i = 0; i < r->damage.count; ++i) {
            struct gb_damage_rect v = r->damage.rects[i];
            gb_put_u32(p + size, (uint32_t)v.l);
            gb_put_u32(p + size + 4, (uint32_t)v.t);
            gb_put_u32(p + size + 8, (uint32_t)v.r);
            gb_put_u32(p + size + 12, (uint32_t)v.b);
            size += 16;
        }
        gb_put_u32(p + size, r->damage.count);
        size += 4;
    }
    if (r->flags & GB_RENDER_REGIONS)
        size += r->input_regions.length + r->opaque_regions.length + GB_RENDER_REGIONS_FOOTER_BYTES;
    gb_put_u32(p, size - 4);
    return (struct gb_bytes){p, size};
}
