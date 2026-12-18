#ifndef GAYBAR_RENDER_PATCH_H
#define GAYBAR_RENDER_PATCH_H
#include "damage.h"
#include "protocol/color.h"
struct gb_visual;
struct gb_raster_layer;
struct gb_working_stamp {
    uint64_t scene, sequence;
    struct gb_damage missing;
};
struct gb_render_patch {
    const struct gb_visual *visual;
    struct gb_raster_layer **layer;
    void (*extend_draw)(const struct gb_visual *, struct gb_damage *);
    const struct gb_damage_history *history;
    uint64_t scene, sequence, base;
    struct gb_damage change, repair;
    uint64_t painted_pixels, copied_pixels;
    uint32_t mode;
};
/* Modes are matched native implementation controls. The shipped mode is
 * selected in the renderer service. Width and height are physical pixels. */
enum {
    GB_REDRAW_FULL,
    GB_REDRAW_BOX,
    GB_REDRAW_DIRECT,
    GB_REDRAW_LAYER,
    GB_REDRAW_HYBRID,
    GB_REDRAW_TILES,
    GB_REDRAW_PRESENT_FULL,
    GB_REDRAW_PRESENT_LAYER,
    GB_REDRAW_COPY_RECTS,
    GB_REDRAW_DRAW_RECTS,
    GB_REDRAW_ADAPTIVE,
    GB_REDRAW_MODE_COUNT
};
static inline bool gb_scene_layer_mode(uint32_t mode)
{
    return mode == GB_REDRAW_LAYER || mode >= GB_REDRAW_PRESENT_FULL;
}
static inline bool gb_direct_color(uint32_t encoding, uint32_t mode)
{
    return encoding == GB_COLOR_LINEAR203 &&
           (mode == GB_REDRAW_DIRECT || mode == GB_REDRAW_PRESENT_FULL ||
            mode == GB_REDRAW_DRAW_RECTS || mode == GB_REDRAW_ADAPTIVE);
}
#ifdef __cplusplus
extern "C" {
#endif
void gb_damage_working(struct gb_render_patch *patch, uint32_t width, uint32_t height,
                       const struct gb_working_stamp *prior, struct gb_damage *draw,
                       struct gb_working_stamp *next);
void gb_damage_tiles(struct gb_damage *area, uint32_t w, uint32_t h);
void gb_damage_direct_output(struct gb_render_patch *patch, uint32_t w, uint32_t h,
                             struct gb_damage *draw);
#ifdef __cplusplus
}
#endif
#endif
