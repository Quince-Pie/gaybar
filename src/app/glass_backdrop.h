#ifndef GAYBAR_APP_GLASS_BACKDROP_H
#define GAYBAR_APP_GLASS_BACKDROP_H

#include "material/panel.h"
#include "render/text.h"

/* Bound the next capture before the compositor has supplied the next
 * pointer sample. The original texels lie within the bar. The reduced
 * capture can reach outside it, including via unclipped element bounds.
 * The resolver's margin is monotone in the short side of the largest
 * element. Taking the maximum short side also covers culled groups. */
static inline struct wm_backdrop_rect
gb_glass_backdrop_region(const struct gb_surface_backdrop *wall, struct gb_panel_material material,
                         struct gb_bytes group, bool interactive, gb_raster_scale backing,
                         uint32_t w, uint32_t h, uint32_t pw, uint32_t ph)
{
    struct gb_backdrop_transform t = gb_backdrop_map(wall, backing, w, h, pw, ph);
    double scale = gb_scale_factor(backing);
    double left = 0., top = 0., right = pw, bottom = ph, largest = 0.;
    uint32_t count = group.length ? gb_material_rect_count(group) : 1u;
    for (uint32_t i = 0; i < count; ++i) {
        struct gb_material_rect b = group.length ? gb_material_rect_at(group, i)
                                                 : (struct gb_material_rect){0, 0, w, h, -1};
        if (interactive)
            b = gb_glass_control_rect(b, 1. / scale);
        largest = fmax(largest, fmin(b.width, b.height) * scale);
        struct wm_panel_resolved_elem e =
            wm_panel_control(b.x, b.y, b.width, b.height, b.radius, scale, i);
        if (interactive)
            wm_panel_zoom(&e, gb_glass_zoom((float)fmax(b.width, b.height), 1.5f));
        left = fmin(left, (double)e.cx - (double)e.hw);
        top = fmin(top, (double)e.cy - (double)e.hh);
        right = fmax(right, (double)e.cx + (double)e.hw);
        bottom = fmax(bottom, (double)e.cy + (double)e.hh);
    }
    if (!count)
        return (struct wm_backdrop_rect){};
    struct wm_glass_parameters u;
    unsigned kind = material.kind;
    wm_glass_resolve(&u, ((kind - 1u) & 2u) != 0, !(kind & 1u), kind <= 4u, material.tint_amount,
                     scale, largest, largest, 0.);
    double margin = (double)u.margin + 2. * scale;
    /* The reduced rectangle rounds inward. Include bilinear neighbors
     * and one outward guard for the inverse viewport transform. */
    return (struct wm_backdrop_rect){
        (uint32_t)fmin(wall->wall_px_w, fmax(0., floor(t.x + (left - margin) * t.sx) - 2.)),
        (uint32_t)fmin(wall->wall_px_h, fmax(0., floor(t.y + (top - margin) * t.sy) - 2.)),
        (uint32_t)fmin(wall->wall_px_w, fmax(0., ceil(t.x + (right + margin) * t.sx) + 2.)),
        (uint32_t)fmin(wall->wall_px_h, fmax(0., ceil(t.y + (bottom + margin) * t.sy) + 2.))};
}

/* The frame queue has one outstanding command. Record its exact descriptor
 * on completion, even if a different wallpaper was promoted in the meantime.
 * A failed bind preserves the worker's old image. Re-send the resource on
 * the next change so we need not retain a second descriptor or borrow an fd. */
struct gb_glass_backdrop_state {
    struct gb_surface_backdrop last;
    bool rejected;
};

enum gb_backdrop_step { GB_BACKDROP_WAIT, GB_BACKDROP_DRAW, GB_BACKDROP_UPDATE, GB_BACKDROP_BIND };

static inline enum gb_backdrop_step
gb_glass_backdrop_next(const struct gb_glass_backdrop_state *state,
                       const struct gb_surface_backdrop *desired, bool failed_frame)
{
    const struct gb_surface_backdrop *last = &state->last;
    bool resource = last->revision != desired->revision || last->wall_px_w != desired->wall_px_w ||
                    last->wall_px_h != desired->wall_px_h;
    bool changed = resource || last->wall_wl_w != desired->wall_wl_w ||
                   last->wall_wl_h != desired->wall_wl_h ||
                   last->wall_scale != desired->wall_scale || last->bar_wl_x != desired->bar_wl_x ||
                   last->bar_wl_y != desired->bar_wl_y;
    if (changed)
        return desired->revision && (resource || state->rejected) ? GB_BACKDROP_BIND
                                                                  : GB_BACKDROP_UPDATE;
    return state->rejected || failed_frame ? GB_BACKDROP_WAIT : GB_BACKDROP_DRAW;
}

#endif
