/* Interpreter for the private protocol. The C ABI carries only immutable
 * lens descriptions and draw constants. All scene pixels stay on the GPU. */
#include "material/panel_uniforms.h"
#include "protocol/material.h"
#include <errno.h>
#include <limits.h>
#include <stdckdint.h>
#include <stdlib.h>

struct live_style {
    uint32_t kind, hover, press, flags;
    float tint, spacing, press_x, press_y, lift, glow, spread;
};

struct live_plan {
    struct wm_panel_plan panel;
    struct wm_panel_light light;
    bool cached_sdf, odd;
};

struct live_info {
    int32_t footprint[4], ink[4];
    uint32_t clusters;
};

struct live_grid {
    int32_t crop[4]; /* Bottom-up reduced capture in output space. */
    int32_t step, unorm, clamp_edges, skip_base;
    int32_t offset[2], atlas[2];
    uint32_t levels, half_float;
    float uv[4], mips[WM_PANEL_MAX_MIP_LEVELS][4];
    struct wm_optical_packet optics;
};

struct live_cluster {
    int32_t box[4];
    struct wm_panel_uniforms uniforms;
};

static_assert(sizeof(struct live_style) == 44);
static_assert(sizeof(struct live_info) == 36);
static_assert(sizeof(struct live_grid) == 552);
static_assert(sizeof(struct live_cluster) == 496);

void gb_live_plan_free(struct live_plan *plan)
{
    if (plan) {
        wm_panel_plan_free(&plan->panel);
        free_sized(plan, sizeof *plan);
    }
}

size_t gb_live_plan_peak(size_t count)
{
    size_t bytes;
    if (ckd_mul(&bytes, count, sizeof(struct wm_panel_elem)) ||
        ckd_add(&bytes, bytes, sizeof(struct live_plan)) ||
        ckd_add(&bytes, bytes, wm_panel_plan_peak_bytes(count)))
        return SIZE_MAX;
    return bytes;
}

struct live_plan *gb_live_plan_new(struct live_info *info, uint32_t w, uint32_t h, double scale,
                                   const struct live_style *style, const double (*lenses)[5],
                                   size_t count, size_t budget, uint64_t work, size_t *retained)
{
    *retained = 0;
    *info = (struct live_info){};
    if (!count || count > UINT32_MAX || !w || !h || w > INT32_MAX || h > INT32_MAX ||
        !isfinite(scale) || scale <= 0. || style->hover > count || style->press > count)
        return nullptr;
    if (gb_live_plan_peak(count) > budget)
        return nullptr;
    struct live_plan *result = calloc(1, sizeof(*result));
    if (!result)
        return nullptr;
    struct wm_panel_elem *elems = calloc(count, sizeof(*elems));
    if (!elems) {
        free_sized(result, sizeof *result);
        return nullptr;
    }
    for (size_t i = 0; i < count; ++i) {
        const double *r = lenses[i];
        elems[i] = (struct wm_panel_elem){r[0] * scale, r[1] * scale, r[2] * scale, r[3] * scale,
                                          r[4] < 0. ? -1. : r[4] * scale};
    }
    struct wm_panel_plan *panel = &result->panel;
    size_t input_bytes = count * sizeof *elems;
    int rc = wm_panel_plan_build_limited(panel, w, h, style->kind, scale, style->tint, elems, count,
                                         -1., (double)style->spacing * scale,
                                         budget - sizeof *result - input_bytes, work);
    free_sized(elems, input_bytes);
    if (rc) {
        gb_live_plan_free(result);
        return nullptr;
    }

    *retained = sizeof *result + panel->elem_cap_bytes + panel->cluster_cap_bytes;
    if (!panel->cluster_count)
        return result; /* Successful empty clip, distinct from a rejected plan. */
    struct wm_panel_light *light = &result->light;
    result->odd = (style->flags & 4) != 0;
    result->cached_sdf = (style->flags & 2) != 0;
    *light = (struct wm_panel_light){.press_x = style->press_x,
                                     .press_y = style->press_y,
                                     .glow = style->glow,
                                     .spread = style->spread,
                                     .down = (style->flags & 1) != 0,
                                     .zoom = 1.f};
    /* Damage tracking sees both the full source footprint and the ink.
     * The reduced crop rounds inward, so these outward bounds include
     * every source texel even at fractional scale and during a lift. */
    double left = panel->union_box[0], top = panel->union_box[1];
    double right = panel->union_box[2], bottom = panel->union_box[3];
    double pad = panel->u.margin + 2. * scale;
    for (uint32_t i = 0; i < panel->elem_count; ++i) {
        struct wm_panel_resolved_elem *e = panel->elems + i;
        if (e->ordinal + 1 == style->press) {
            const double *r = lenses[e->ordinal];
            light->pressed = e;
            light->longest = (float)fmax(r[2], r[3]);
            light->shortest = (float)fmin(r[2], r[3]);
            light->zoom = gb_glass_zoom(light->longest, style->lift);
            wm_panel_zoom(e, light->zoom);
        }
        if (e->ordinal + 1 == style->hover)
            light->hovered = e;
        left = fmin(left, (double)e->cx - (double)e->hw - pad);
        top = fmin(top, (double)e->cy - (double)e->hh - pad);
        right = fmax(right, (double)e->cx + (double)e->hw + pad);
        bottom = fmax(bottom, (double)e->cy + (double)e->hh + pad);
    }
    if (!isfinite(left) || !isfinite(top) || !isfinite(right) || !isfinite(bottom) ||
        floor(left) < INT32_MIN || floor(top) < INT32_MIN || ceil(right) > INT32_MAX ||
        ceil(bottom) > INT32_MAX || ceil(right) - floor(left) > INT32_MAX ||
        ceil(bottom) - floor(top) > INT32_MAX) {
        gb_live_plan_free(result);
        return nullptr;
    }
    *info = (struct live_info){
        .footprint = {(int32_t)floor(left), (int32_t)floor(top), (int32_t)ceil(right),
                      (int32_t)ceil(bottom)},
        .clusters = panel->cluster_count,
    };
    memcpy(info->ink, panel->union_box, sizeof(info->ink));
    return result;
}

int gb_live_grid(const struct live_plan *plan, uint32_t width, uint32_t height, int32_t x,
                 int32_t y, struct live_grid *out)
{
    struct wm_panel_capture capture;
    const struct wm_panel_plan *panel = &plan->panel;
    int rc = wm_panel_capture_prepare(&capture, panel, true, width, height, x, y, 1., 1.);
    if (rc || !capture.wall_w)
        return rc ? rc : 1; /* a fully clipped capture */
    struct wm_panel_grid grid;
    rc = wm_panel_grid_prepare(&grid, &capture);
    if (rc)
        return rc;
    *out = (struct live_grid){
        .step = (int32_t)lrintf(1.f / capture.scale),
        .unorm = !capture.active,
        .clamp_edges = grid.clamp_edges,
        .skip_base = grid.no_base,
        .offset = {grid.base_off[0], grid.base_off[1]},
        .atlas = {(int32_t)grid.atlas_w, (int32_t)grid.atlas_h},
        .levels = grid.levels,
        .half_float = grid.half_float,
        .uv = {grid.uv_scale[0], grid.uv_scale[1], grid.uv_bias[0], grid.uv_bias[1]},
    };
    memcpy(out->crop, capture.reduced, sizeof(out->crop));
    for (uint32_t i = 0; i < grid.levels; ++i) {
        out->mips[i][0] = (float)grid.w[i];
        out->mips[i][1] = (float)grid.h[i];
        out->mips[i][2] = (float)grid.y[i];
        out->mips[i][3] = (float)grid.x[i];
    }
    wm_glass_pack(&out->optics, &panel->u, (float)panel->backing_scale, grid.source_scale * 1.6f,
                  grid.w[0], grid.h[0]);
    return 0;
}

void gb_live_cluster(const struct live_plan *plan, uint32_t index, struct live_cluster *out)
{
    const struct wm_panel_plan *panel = &plan->panel;
    const struct wm_panel_cluster *c = &panel->clusters[index];
    *out = (struct live_cluster){.box = {c->x0, c->y0, c->x1, c->y1}};
    const struct wm_panel_resolved_elem *first = panel->elems + c->first;
    struct wm_panel_light light = plan->light;
    if (light.pressed && (light.pressed < first || light.pressed >= first + c->count))
        light.pressed = nullptr;
    if (light.hovered && (light.hovered < first || light.hovered >= first + c->count))
        light.hovered = nullptr;
    /* The output-aligned UV transform and LOD range arrive at capture. */
    wm_panel_pack_uniforms(&out->uniforms, panel, c, &light, 1, plan->cached_sdf);
    // The client rounds its buffer outwards, the compositor rounds its
    // viewport to nearest. Preserve the source derivative quad phase
    // when only a fraction of the last allocated row would be visible.
    out->uniforms.control[13][3] = plan->odd ? -1.f : 1.f;
}

size_t gb_live_field_bytes(const struct live_plan *plan, uint32_t index, const int32_t crop[4],
                           size_t *elements)
{
    if (index >= plan->panel.cluster_count)
        return SIZE_MAX;
    struct wm_panel_cluster c = plan->panel.clusters[index];
    if (crop[0] < c.x0 || crop[1] < c.y0 || crop[2] > c.x1 || crop[3] > c.y1 ||
        crop[0] >= crop[2] || crop[1] >= crop[3])
        return SIZE_MAX;
    *elements = c.count;
    c.x0 = crop[0];
    c.y0 = crop[1];
    c.x1 = crop[2];
    c.y1 = crop[3];
    struct wm_panel_plan panel = plan->panel;
    panel.clusters = &c;
    panel.cluster_count = 1;
    return wm_panel_field_bytes(&panel, 0);
}

int gb_live_field(const struct live_plan *plan, uint32_t index, const int32_t crop[4],
                  size_t budget, int32_t origin[2], uint32_t size[2], uint16_t **pixels,
                  size_t *bytes)
{
    if (index >= plan->panel.cluster_count)
        return -EINVAL;
    /* Only merged clusters above the inline threshold need a field.
     * Keep derivative and shadow guard texels outside the visible crop. */
    struct wm_panel_cluster c = plan->panel.clusters[index];
    c.x0 = crop[0];
    c.y0 = crop[1];
    c.x1 = crop[2];
    c.y1 = crop[3];
    if (c.x0 >= c.x1 || c.y0 >= c.y1)
        return -EINVAL;
    struct wm_panel_plan panel = plan->panel;
    panel.clusters = &c;
    panel.cluster_count = 1;
    return wm_panel_cluster_raster_sdf(&panel, 0, budget, nullptr, origin, size, pixels, bytes);
}

void gb_live_field_free(uint16_t *pixels, size_t bytes)
{
    free_sized(pixels, bytes);
}
