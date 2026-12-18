#ifndef GAYBAR_RENDER_SCENE_H
#define GAYBAR_RENDER_SCENE_H
#include "api.h"
#include "protocol/caret.h"
#include "scene/paint.h"
#include "text.h"
#ifdef __cplusplus
extern "C" {
#endif
/* Scene-local paragraph identities share preparation between geometry queries
 * and painting, without colliding with another scene or diagnostic text jobs. */
int gb_renderer_measure_scene(struct gb_renderer *renderer, uint64_t scene,
                              const struct gb_text_run *run, gb_raster_scale scale, double width,
                              struct gb_text_measurement *measurement);
int gb_renderer_scene_metrics(struct gb_renderer *renderer, uint64_t scene, uint64_t identity,
                              struct gb_paragraph_metrics *metrics);
void gb_renderer_drop_scene(struct gb_renderer *renderer, uint64_t scene);
/* Converted linear-light pixels share the renderer's bounded preparation cache
 * with paragraphs. Dropping an asset's cache entries does not revoke a source
 * lease or an already painted frame; a later use prepares it again. */
void gb_renderer_drop_pixels(struct gb_renderer *renderer, struct gb_pixel_asset *asset);
/* Evict one least-recently-used pixel preparation, releasing its source lease.
 * Aggregate resource owners use this before rejecting new mandatory storage.
 * Returns false only when no optional pixel preparations remain. */
bool gb_renderer_reclaim_pixels(struct gb_renderer *renderer);
struct gb_pixel_metrics {
    uint64_t conversions, hits, entries, retained_bytes;
};
int gb_renderer_pixel_metrics(struct gb_renderer *renderer, struct gb_pixel_metrics *out);
/* One F16 linear-sRGB composition and one final SDR conversion. target.identity
 * must equal the prepared scene; text is prepared at target.scale. The target
 * padding is zero: every content origin comes from prepared box geometry. The
 * caller owns an unpublished, exclusively writable arena slot. No pixel mapping
 * or publication occurs until every drawing operation succeeds. Output missing
 * glyph count is written only on success. Prepared leases stay caller-owned. */
int gb_renderer_paint(struct gb_renderer *renderer, int arena_fd, uint64_t arena_bytes,
                      const struct gb_text_geometry *target, const struct gb_paint_frame *frame,
                      uint64_t sequence, uint32_t *unresolved);
struct gb_render_composition {
    struct gb_text_anchor anchor;
    struct gb_bytes overlays;
    uint32_t count;
    size_t workspace;
    uint8_t *positions; /* Writable count * 24: seat u64, local rectangle. */
    struct gb_cursor_rect base;
};
int gb_renderer_paint_composition(struct gb_renderer *renderer, int fd, uint64_t bytes,
                                  const struct gb_text_geometry *target,
                                  const struct gb_paint_frame *frame, uint64_t sequence,
                                  uint32_t *unresolved, struct gb_render_composition *composition);
#ifdef __cplusplus
}
#endif
#endif
