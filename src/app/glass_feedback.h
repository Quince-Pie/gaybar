#ifndef GAYBAR_APP_GLASS_FEEDBACK_H
#define GAYBAR_APP_GLASS_FEEDBACK_H

#include "material/panel.h"
#include "protocol/material.h"
#include <math.h>

/* The material has its own input geometry. In particular a capsule can
 * surround several controls, or have no semantic hit node at all. */
struct gb_glass_motion {
    uint64_t device, start_ns;
    uint64_t hovered, pressed;
    float x, y, press_x, press_y;
    float lift, velocity, glow, damping;
    bool primary;
};

static inline uint32_t gb_glass_hit(struct gb_bytes group, double w, double h, double policy,
                                    double pixel, double x, double y, double *long_side)
{
    uint32_t count = group.length ? gb_material_rect_count(group) : 1;
    /* Later elements are drawn above earlier ones. Do not give the liquid
     * bridge or a shadow ownership of either neighboring control. */
    while (count) {
        struct gb_material_rect b = group.length ? gb_material_rect_at(group, count - 1)
                                                 : (struct gb_material_rect){0, 0, w, h, -1};
        b = gb_glass_control_rect(b, pixel);
        if (wm_panel_hit(x - b.x, y - b.y, b.width, b.height, gb_material_corner(b, policy))) {
            *long_side = fmax(b.width, b.height);
            return count;
        }
        --count;
    }
    return 0;
}

/* Fit to the press and release traces of NSGlassEffectView on 27.3. Evaluate
 * from the transition timestamp, independently of frame cadence. Retargeting
 * carries both displacement and velocity through interrupted springs. */
static inline bool gb_glass_sample(const struct gb_glass_motion *m, uint64_t now,
                                   struct gb_glass_feedback *f, float *velocity)
{
    *f = (struct gb_glass_feedback){};
    if (velocity)
        *velocity = 0.f;
    if (m->hovered) {
        f->contact = m->pressed == m->hovered && m->primary ? GB_GLASS_DOWN : GB_GLASS_HOVER;
        f->x = m->x;
        f->y = m->y;
    }
    if (!m->pressed)
        return false;
    float t = now > m->start_ns ? (float)(now - m->start_ns) * 1.e-9f : 0.f;
    if (!m->primary && t >= 1.f)
        return false;
    f->press_x = m->press_x;
    f->press_y = m->press_y;
    if (m->primary && t >= 0.8f) {
        f->lift = f->glow = f->spread = 1.f;
        return false;
    }
    float goal = m->primary ? 1.f : 0.f;
    float a = m->damping;
    float b = sqrtf(17.5f * 17.5f - a * a);
    float e = expf(-a * t), c = cosf(b * t), s = sinf(b * t);
    float u = m->lift - goal, v = (m->velocity + a * u) / b;
    float delta = e * (u * c + v * s);
    if (velocity)
        *velocity = e * b * (v * c - u * s) - a * delta;
    f->lift = fminf(1.5f, fmaxf(-0.25f, goal + delta));
    float g = (m->primary ? 30.f : 8.5f) * t;
    float decay = (1.f + g) * expf(-g);
    f->glow = fminf(1.f, fmaxf(0.f, goal + (m->glow - goal) * decay));
    f->spread = m->primary ? 1.f : 4.f - 3.f * decay;
    return true;
}

static inline bool gb_glass_point(struct gb_glass_motion *m, uint64_t now, uint64_t device,
                                  uint64_t hovered, double long_side, float x, float y,
                                  bool primary)
{
    bool changed = m->hovered != hovered;
    if (m->device != device) {
        changed |= m->hovered || m->pressed;
        *m = (struct gb_glass_motion){};
    }
    m->device = device;
    m->x = x;
    m->y = y;
    m->hovered = hovered;
    if (m->primary == primary)
        return changed;
    if (!primary && !m->pressed) {
        m->primary = false;
        return changed;
    }

    struct gb_glass_feedback f;
    float velocity;
    (void)gb_glass_sample(m, now, &f, &velocity);
    if (primary) {
        if (!hovered || hovered != m->pressed) {
            f = (struct gb_glass_feedback){};
            velocity = 0.f;
        }
        m->pressed = hovered;
        m->press_x = x;
        m->press_y = y;
        // Use the same point precision as the zoom and light. At 1.3x,
        // 156 backing pixels can project just below 120 in binary64.
        float side = (float)long_side;
        m->damping = side < 120.f ? 11.25f : 8.75f + 2.25f * fminf(1.f, (side - 120.f) / 40.f);
    }
    m->primary = primary;
    m->lift = f.lift;
    m->velocity = velocity;
    m->glow = f.glow;
    m->start_ns = now;
    return changed || m->pressed;
}

#endif
