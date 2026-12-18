#ifndef GAYBAR_GPU_LIVE_H
#define GAYBAR_GPU_LIVE_H
#include "render/service.h"
#include "reply.h"
struct gb_gpu_live;
bool gb_gpu_live_take_loss(struct gb_gpu_live *live, struct gb_gpu_loss *out);
struct gb_gpu_repaint_metrics {
    uint64_t full, rects, samples, unavailable;
};
struct gb_gpu_repaint_metrics gb_gpu_live_repaint_metrics(const struct gb_gpu_live *live);
void gb_gpu_live_damage_mode(struct gb_gpu_live *live, uint32_t mode);
void gb_gpu_live_set_time(struct gb_gpu_live *live, uint64_t monotonic_ns);
void gb_gpu_live_set_subpixel(struct gb_gpu_live *live, uint32_t subpixel);
bool gb_gpu_live_animating(const struct gb_gpu_live *live, uint64_t scene);
void gb_gpu_live_reply_limit(struct gb_gpu_live *live, uint32_t bytes);
struct gb_render_damage_metrics gb_gpu_live_damage_metrics(const struct gb_gpu_live *live);
int gb_gpu_live_create(struct gb_gpu_live **out, const struct gb_native_limits *limits,
                       uint32_t reply_limit);
struct gb_gpu_cache_metrics gb_gpu_live_metrics(const struct gb_gpu_live *live);
void gb_gpu_live_destroy(struct gb_gpu_live *live);
/* Input FD is privately received. Each successful response FD from this
 * operation is borrowed until the next command. */
struct gb_bytes gb_gpu_live_invoke(struct gb_gpu_live *live, const uint8_t *p, uint32_t length,
                                   int *input, uint64_t sequence, int *resource,
                                   uint8_t ordinary[GB_GPU_REPLY_BYTES]);
#endif
