#ifndef GAYBAR_PROTOCOL_MATERIAL_H
#define GAYBAR_PROTOCOL_MATERIAL_H
#include "value.h"
#include <math.h>
#include <stdint.h>
#include <string.h>

enum gb_material_kind : uint32_t {
    GB_MATERIAL_NONE,
    GB_MATERIAL_REGULAR_LIGHT,
    GB_MATERIAL_REGULAR_DARK,
    GB_MATERIAL_CLEAR_LIGHT,
    GB_MATERIAL_CLEAR_DARK,
    GB_MATERIAL_REGULAR_LIGHT_INACTIVE,
    GB_MATERIAL_REGULAR_DARK_INACTIVE,
    GB_MATERIAL_CLEAR_LIGHT_INACTIVE,
    GB_MATERIAL_CLEAR_DARK_INACTIVE
};
enum gb_glass_backdrop : uint8_t {
    GB_GLASS_BACKDROP_AUTO = 0,
    GB_GLASS_BACKDROP_WALLPAPER = 1,
    GB_GLASS_BACKDROP_COMPOSITOR = 2
};
struct gb_panel_material {
    enum gb_material_kind kind;
    float radius, tint_amount;
};
static_assert(sizeof(struct gb_panel_material) == 12);
enum gb_glass_contact : uint32_t {
    GB_GLASS_IDLE,
    GB_GLASS_HOVER,
    GB_GLASS_DOWN,
};
/* Surface coordinates, in Wayland logical units. A release may still have
 * displacement and light at the original press point. */
struct gb_glass_feedback {
    enum gb_glass_contact contact;
    float x, y, press_x, press_y;
    float lift, glow, spread;
    uint64_t press_source; /* Current scene source + 1, zero for surface-owned rectangles. */
};
static_assert(sizeof(struct gb_glass_feedback) == 40);

/* AppKit's long-side response, measured in points. The spring amplitude
 * is normalized, so the same value moves the logical blur and pixel lens. */
static inline float gb_glass_zoom(float long_side, float lift)
{
    float extent = long_side < 120.f ? 2.5f : 2.25f;
    return 1.f + lift * fminf(0.1f, extent / fmaxf(long_side, 0.001f));
}
struct gb_glass_lift {
    uint32_t element; /* One-based index in the surface material group. */
    float zoom;
};
/* GGE records are little endian and may start at any byte alignment. */
struct gb_material_rect {
    double x, y, width, height, radius;
};
static_assert(sizeof(struct gb_material_rect) == 40);

/* AppKit's glass button rounds the local size to its backing grid while
 * leaving the layer's top-left origin intact. Preserve the expression in
 * points: adding half a pixel before division resolves half-pixel ties
 * differently from rounding length * scale. A plain glass view uses its
 * full fractional bounds. Keep a nonempty subpixel control addressable. */
static inline double gb_glass_extent(double length, double pixel)
{
    double size = floor((length + 0.5 * pixel) / pixel) * pixel;
    return size > 0. && isfinite(size) ? size : length;
}
static inline struct gb_material_rect gb_glass_control_rect(struct gb_material_rect b, double pixel)
{
    if (pixel > 0. && isfinite(pixel)) {
        b.width = gb_glass_extent(b.width, pixel);
        b.height = gb_glass_extent(b.height, pixel);
    }
    return b;
}
static inline uint32_t gb_material_rect_count(struct gb_bytes group)
{
    uint32_t count;
    memcpy(&count, group.data + 4, 4);
    return count;
}
static inline struct gb_material_rect gb_material_rect_at(struct gb_bytes group, uint32_t i)
{
    struct gb_material_rect rect = {0, 0, 0, 0, -1};
    size_t stride = group.data[3] == '2' ? 40 : 32;
    memcpy(&rect, group.data + 16 + (size_t)i * stride, stride);
    return rect;
}
static inline double gb_material_spacing(struct gb_bytes group)
{
    double spacing = 0;
    if (group.data && group.length >= 16)
        memcpy(&spacing, group.data + 8, sizeof(spacing));
    return spacing;
}
/* Both tags request the paint stream's marked boxes. GBV1 uses them
 * as the lenses. GGH1 uses them only as controls on a single lens. */
static inline bool gb_material_view(struct gb_bytes group)
{
    return group.data && group.length == 16 && !memcmp(group.data, "GBV1", 4);
}
static inline bool gb_material_controls(struct gb_bytes group)
{
    return group.data && group.length == 16 && !memcmp(group.data, "GGH1", 4);
}
static inline bool gb_material_uses_view(struct gb_bytes group)
{
    return gb_material_view(group) || gb_material_controls(group);
}
static inline bool gb_material_group_valid(struct gb_bytes group)
{
    if (!group.data || group.length < 16)
        return false;
    uint32_t count = gb_material_rect_count(group);
    double spacing = gb_material_spacing(group);
    if (!isfinite(spacing) || spacing < 0)
        return false;
    if (gb_material_controls(group))
        return !count && spacing == 0;
    if (gb_material_view(group))
        return !count;
    if (memcmp(group.data, "GGE1", 4) && memcmp(group.data, "GGE2", 4))
        return false;
    if (16 + (uint64_t)count * (group.data[3] == '2' ? 40u : 32u) != group.length)
        return false;
    for (uint32_t i = 0; i < count; ++i) {
        struct gb_material_rect b = gb_material_rect_at(group, i);
        if (!isfinite(b.x) || !isfinite(b.y) || !isfinite(b.width) || !isfinite(b.height) ||
            b.width <= 0 || b.height <= 0 || !isfinite(b.radius) ||
            (b.radius < 0 && b.radius != -1))
            return false;
    }
    return true;
}
static inline double gb_material_corner(struct gb_material_rect b, double policy)
{
    double limit = 0.5 * fmin(b.width, b.height);
    double radius = b.radius < 0 ? policy : b.radius;
    return radius < 0 ? limit : fmin(radius, limit);
}
#endif
