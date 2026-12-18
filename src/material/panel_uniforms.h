#ifndef GB_PANEL_UNIFORMS_H
#define GB_PANEL_UNIFORMS_H
#include "panel.h"
#include <math.h>

/* The same 30 float4s are consumed by the software, SkSL and compositor
 * GLES shaders. The caller zero-initializes these and supplies texture
 * coordinates for the samplers it owns (rows 2 and 4). */
struct wm_panel_uniforms {
    float control[14][4], boxes[8][4], shapes[8][4];
};

struct wm_panel_light {
    const struct wm_panel_resolved_elem *hovered, *pressed;
    float press_x, press_y, glow, spread, longest, shortest, zoom;
    bool down, controls;
};

static inline double wm_panel_snap(double x)
{
    return nearbyint(x * 256.) / 256.;
}

static inline void wm_panel_pack_element(const struct wm_panel_resolved_elem *e, float box[4],
                                         float shape[4])
{
    box[0] = e->cx;
    box[1] = e->cy;
    box[2] = e->hw;
    box[3] = e->hh;
    shape[0] = e->corner_radius;
    shape[1] = e->circular_x;
    shape[2] = e->circular_y;
    shape[3] = e->circular_x == 1.f && e->circular_y == 1.f ? 1.f : 0.f;
}

// The highlight mesh has straight bands and four curved corner patches.
// Metal rasterizes positions on an eight-bit subpixel grid, but interpolates
// the original point coordinates. Reconstruct that piecewise affine map
// once for a single control, reusing otherwise unused inline element slots.
static inline void wm_panel_pack_highlight_grid(const struct wm_panel_resolved_elem *e, float px,
                                                float boxes[8][4])
{
    double radius = e->corner_radius;
    double extent = (e->circular_x == 1.f && e->circular_y == 1.f) ? radius : radius * 1.528665;
    for (unsigned axis = 0; axis < 2; ++axis) {
        double c = axis ? e->cy : e->cx, h = axis ? e->hh : e->hw;
        double split = fmax(0., h - extent), outer = h + 9. * px;
        double a = c - outer, b = c - split, d = c + split, f = c + outer;
        double left = wm_panel_snap(a), lo = wm_panel_snap(b), hi = wm_panel_snap(d),
               right = wm_panel_snap(f);
        double l = b - lo, r = d - hi;
        boxes[1][axis] = (float)lo;
        boxes[1][axis + 2] = (float)hi;
        boxes[2][axis] = (float)l;
        boxes[2][axis + 2] = (float)r;
        boxes[3][axis] = lo > left ? (float)((l - (a - left)) / (lo - left)) : 0.f;
        boxes[3][axis + 2] = right > hi ? (float)(((f - right) - r) / (right - hi)) : 0.f;
        boxes[4][axis] = hi > lo ? (float)((r - l) / (hi - lo)) : 0.f;
        // The refracting pass extends just one point beyond the shape.
        double oa = c - (h + px), ob = c + (h + px);
        double sa = wm_panel_snap(oa), sb = wm_panel_snap(ob);
        boxes[5][axis] = lo > sa ? (float)((l - (oa - sa)) / (lo - sa)) : 0.f;
        boxes[5][axis + 2] = sb > hi ? (float)(((ob - sb) - r) / (sb - hi)) : 0.f;
        boxes[6][axis] = (float)sa;
        boxes[6][axis + 2] = (float)sb;
    }
}

static inline void wm_panel_pack_uniforms(struct wm_panel_uniforms *out,
                                          const struct wm_panel_plan *panel,
                                          const struct wm_panel_cluster *cluster,
                                          const struct wm_panel_light *light, uint32_t levels,
                                          bool cached_sdf)
{
    float px = (float)panel->backing_scale;
    const struct wm_glass_parameters *u = &panel->u;
    uint32_t inline_n = cluster->count <= WM_PANEL_MAX_INLINE_ELEMS ? cluster->count : 0;
    for (uint32_t ei = 0; ei < inline_n; ++ei)
        wm_panel_pack_element(panel->elems + cluster->first + ei, out->boxes[ei], out->shapes[ei]);
    if (inline_n == 1)
        wm_panel_pack_highlight_grid(panel->elems + cluster->first, px, out->boxes);

    float (*p)[4] = out->control;
    p[13][2] = cached_sdf ? 1.f : 0.f;
    p[13][3] = panel->target_h % 2u ? -1.f : 1.f;
    p[0][0] = levels ? 1.f : 0.f;
    p[0][1] = !inline_n ? 1.f : 0.f;
    p[0][2] = (float)inline_n;
    p[0][3] = levels ? (float)(levels - 1u) : 0.f;
    p[1][0] = u->smoothness;
    p[1][1] = u->ovalization;
    p[1][2] = px;
    p[1][3] = u->highlight_enabled ? 1.f : 0.f;
    p[3][0] = u->edge_spread;
    p[3][1] = u->edge_amount;
    p[3][2] = u->edge_bias;
    memcpy(p[5], wm_glass_highlight_rows[((panel->kind - 1u) & 2u) != 0u], 3 * 16);
    if (light->hovered) {
        bool down = light->down && light->pressed == light->hovered;
        p[3][3] = u->dark ? 0.08f : (down ? -0.08f : -0.04f);
        wm_panel_pack_element(light->hovered, p[8], p[9]);
    }
    /* Controls clipped by a separate stationary lens use the spare shape lane. */
    p[9][3] = light->controls ? 1.f : 0.f;
    if (light->pressed && light->glow > 0) {
        float longest = light->longest, shortest = light->shortest, zoom = light->zoom;
        wm_panel_pack_element(light->pressed, p[10], p[11]);
        float wide = longest < 120.f ? 0.75f : fmaxf(0.f, (160.f - longest) * 0.009375f);
        float spot = longest < 120.f ? 0.2625f : 0.0375f + wide * 0.95f;
        // The light is a child of the lifting control. Its center
        // and radius follow the same transform as the rounded mask.
        float radius = fminf(80.f, 0.75f * shortest) * px * light->spread * zoom;
        const struct wm_panel_resolved_elem *e = light->pressed;
        p[12][0] = e->cx + (light->press_x * px - e->cx) * zoom;
        p[12][1] = e->cy + (light->press_y * px - e->cy) * zoom;
        p[12][2] = 1.f / fmaxf(0.0001f, radius);
        p[12][3] = (101.f / 255.f) * roundf(255.f * spot * light->glow) / 255.f;
        p[13][0] = roundf(255.f * wide * light->glow) / 255.f;
        p[13][1] = u->dark ? 1.f : 1.f / 2.4f;
    }
}

#endif
