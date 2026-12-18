#ifndef GAYBAR_RENDER_VISUAL_H
#define GAYBAR_RENDER_VISUAL_H
#include "canvas_types.h"
#include "patch.h"
#include "scene.h"
#ifdef __cplusplus
extern "C" {
#endif
struct gb_visual;
/* Borrows the immutable paint frame through destruction. A complete plan
 * contains compositor-independent caret geometry as well as draw support.
 * The budget excludes storage already charged to previous. Reused assets
 * count once during preparation and stay charged to the new visual. */
int gb_visual_prepare(struct gb_renderer *renderer, const struct gb_text_geometry *target,
                      const struct gb_paint_frame *paint, struct gb_render_composition *ime,
                      const struct gb_visual *previous, size_t budget, struct gb_visual **out,
                      struct gb_damage *transition);
bool gb_visual_reusable(const struct gb_visual *visual, const struct gb_text_geometry *target,
                        const struct gb_paint_frame *paint,
                        const struct gb_render_composition *ime);
bool gb_visual_same_space(const struct gb_visual *visual, const struct gb_text_geometry *target);
uint32_t gb_visual_subpixel(const struct gb_visual *visual);
void gb_visual_metadata(const struct gb_visual *visual, struct gb_render_composition *ime,
                        uint32_t *unresolved);
void gb_visual_destroy(struct gb_visual **visual);
void gb_renderer_forget_layer(struct gb_renderer *renderer, struct gb_raster_layer **layer);
size_t gb_visual_bytes(const struct gb_visual *visual);
void gb_visual_extend_draw(const struct gb_visual *visual, struct gb_damage *draw);
int gb_visual_draw(struct gb_renderer *renderer, const struct gb_canvas *target,
                   const struct gb_visual *visual, const struct gb_damage *repair);
int gb_renderer_paint_patch(struct gb_renderer *renderer, int fd, uint64_t capacity,
                            const struct gb_text_geometry *target,
                            const struct gb_paint_frame *frame, uint64_t sequence,
                            uint32_t *unresolved, struct gb_render_composition *ime,
                            struct gb_render_patch *patch);
#ifdef __cplusplus
}
#endif
#endif
