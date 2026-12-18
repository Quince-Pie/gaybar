#ifndef GAYBAR_RENDER_CANVAS_H
#define GAYBAR_RENDER_CANVAS_H
#include "canvas_types.h"
#include "scene.h"
#ifdef __cplusplus
extern "C" {
#endif
/* Shared paint stream interpreter. The caller owns a physical-size F16
 * linear-sRGB canvas through return and handles the final target conversion. */
int gb_renderer_draw_scene(struct gb_renderer *renderer, const struct gb_canvas *destination,
                           const struct gb_text_geometry *target,
                           const struct gb_paint_frame *paint, uint32_t *unresolved,
                           struct gb_render_composition *ime);
#ifdef __cplusplus
}
#endif
#endif
