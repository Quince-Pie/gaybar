#ifndef GAYBAR_RENDER_SERVICE_H
#define GAYBAR_RENDER_SERVICE_H
#include "patch.h"
#include "protocol.h"
#include "scene.h"
#ifdef __cplusplus
extern "C" {
#endif
struct gb_render_service;
/* Borrow renderer through destruction. Budgets include service/directory/image
 * ownership and geometry/paint state respectively; external font caches and
 * allocator/kernel overhead are excluded. One synchronous native owner. */
int gb_render_service_create(struct gb_render_service **out, struct gb_renderer *renderer,
                             size_t scene_bytes, size_t workspace_bytes);
/* A frame commits its immutable scene and input geometry only after the
 * selected native target has accepted the complete draw and synchronization. */
struct gb_render_gpu_origin {
    void *slot;
    uint64_t previous, device, modifier, device_epoch;
    uint32_t format, encoding;
};
struct gb_render_gpu_target {
    void *owner;
    int (*resolve)(void *owner, uint64_t slot, const struct gb_text_geometry *target,
                   uint64_t sequence, struct gb_render_gpu_origin *destination);
    int (*paint)(void *owner, void *destination, struct gb_renderer *renderer,
                 const struct gb_text_geometry *geometry, const struct gb_paint_frame *paint,
                 uint64_t sequence, uint32_t *unresolved, struct gb_render_composition *composition,
                 struct gb_render_patch *patch);
};
struct gb_render_damage_metrics {
    uint64_t painted, copied, displayed, empty_repairs, frames;
};
void gb_render_service_damage_mode(struct gb_render_service *service, uint32_t mode);
void gb_render_service_set_time(struct gb_render_service *service, uint64_t monotonic_ns);
void gb_render_service_set_subpixel(struct gb_render_service *service, uint32_t subpixel);
bool gb_render_service_animating(const struct gb_render_service *service, uint64_t scene);
struct gb_layout_frame_stats gb_render_service_layout_stats(const struct gb_render_service *service,
                                                            uint64_t scene);
struct gb_render_damage_metrics gb_render_service_damage_metrics(const struct gb_render_service *s);
void gb_render_service_gpu_target(struct gb_render_service *service,
                                  struct gb_render_gpu_target target);
void gb_render_service_destroy(struct gb_render_service *service);
size_t gb_render_service_scene_bytes(const struct gb_render_service *service);
size_t gb_render_service_workspace_bytes(const struct gb_render_service *service);
uint64_t gb_render_service_layouts(const struct gb_render_service *service);
uint64_t gb_render_service_reclaims(const struct gb_render_service *service);
/* Last execute's successful hit-image resource, or -1. Borrowed through the
 * next execute/destroy; transfer/duplicate before then. Flags in its result
 * specify presence. The cached descriptor remains owned by the service. */
int gb_render_service_resource(const struct gb_render_service *service);
void gb_render_service_reply_limit(struct gb_render_service *s, uint32_t bytes);
struct gb_bytes gb_render_service_reply(struct gb_render_service *s,
                                        const struct gb_render_result *r,
                                        uint8_t ordinary[GB_RENDER_REPLY_BYTES]);
/* resource_fd is borrowed for this invocation, or -1 for inline commands.
 * LOAD stages a complete immutable revision. Its first successful FRAME swaps
 * it into the active slot; failed admission/layout/raster retains the old active
 * scene. DROP must name the latest admitted revision. Clients never reuse scene
 * identities within a worker epoch. Output always describes this invocation. */
void gb_render_service_execute(struct gb_render_service *service, int arena_fd,
                               uint64_t arena_bytes, const uint8_t *bytes, uint32_t length,
                               int resource_fd, uint64_t sequence, struct gb_render_result *result);
#ifdef __cplusplus
}
#endif
#endif
