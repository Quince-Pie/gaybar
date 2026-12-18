#ifndef GAYBAR_GPU_VULKAN_H
#define GAYBAR_GPU_VULKAN_H
#include "feedback.h"
#include "protocol/color.h"
#include "render/canvas_types.h"
#ifdef __cplusplus
extern "C" {
#endif
struct gb_vk_inventory;
struct gb_vk_plan;
struct gb_vk_image;
struct gb_gpu_plane {
    uint32_t offset, stride;
};
/* One dedicated, non-disjoint Vulkan allocation, exported once. Each
 * advertised DRM memory plane uses that fd with its own byte layout. */
struct gb_gpu_image_info {
    enum gb_color_encoding encoding;
    uint64_t device_epoch;
    uint64_t modifier, allocation_bytes, upgrade_bytes;
    dev_t renderer, sampler;
    uint32_t format, width, height, plane_count, memory_type;
    struct gb_gpu_plane planes[4];
    char device_name[256];
};
struct gb_gpu_loss {
    uint64_t renderer, epoch;
};
/* One notification per lost logical device. Notifications belong to the
 * inventory, including devices that failed while being created. */
bool gb_vk_inventory_take_loss(struct gb_vk_inventory *inventory, struct gb_gpu_loss *out);
bool gb_vk_image_lost(const struct gb_vk_image *image);
int gb_vk_image_drain_lost(struct gb_vk_image *image);
void gb_vk_image_confirmed(struct gb_vk_image *image);
uint64_t gb_vk_plan_retry_at(const struct gb_vk_plan *plan);
struct gb_gpu_attempts {
    uint64_t property_queries, groups, allocations, rejected, over_budget;
    int32_t vk_result;
};
int gb_vk_inventory_create(struct gb_vk_inventory **out);
void gb_vk_inventory_destroy(struct gb_vk_inventory **inventory);
size_t gb_vk_inventory_count(const struct gb_vk_inventory *inventory);
/* The inventory outlives the plan and every image. A nonzero render_node
 * pins production to that DRM render node. The compositor sampling target
 * remains the original dev_t from its v6 feedback. budget bounds the
 * dedicated image allocation. The caller owns one returned image at a time. */
int gb_vk_plan_create(struct gb_vk_plan **out, struct gb_vk_inventory *inventory,
                      struct gb_gpu_offer *offer, uint32_t width, uint32_t height,
                      dev_t render_node, dev_t sample_node, uint64_t budget);
int gb_vk_plan_color(struct gb_vk_plan **out, struct gb_vk_inventory *inventory,
                     struct gb_gpu_offer *offer, uint32_t width, uint32_t height, dev_t render_node,
                     dev_t sample_node, uint64_t budget, uint32_t allowed);
void gb_vk_plan_destroy(struct gb_vk_plan **plan);
/* 1 returns a new candidate; zero exhausts the intersection. A subsequent
 * call never retries a previously returned device/format/modifier/sampler
 * and memory-type combination.
 * Output image and fd are transferred only together on success. */
int gb_vk_plan_next(struct gb_vk_plan *plan, struct gb_vk_image **image, int *dmabuf);
struct gb_gpu_attempts gb_vk_plan_stats(const struct gb_vk_plan *plan);
const struct gb_gpu_image_info *gb_vk_image_info(const struct gb_vk_image *image);
void gb_vk_image_destroy(struct gb_vk_image **image);
/* Submit an opaque diagnostic clear and a release to FOREIGN/GENERAL.
 * The sync_file covers the complete submission. Each image supports an
 * initial write only here; recycle requires a distinct release dependency.
 * Destruction waits in this native owner when work is still outstanding. */
/* Draw an F16 linear scene, color-convert to the wrapped exported image,
 * transfer ownership to FOREIGN and asynchronously export its completion. */
typedef int (*gb_gpu_draw_fn)(void *owner, const struct gb_canvas *canvas);
struct gb_render_patch;
void gb_vk_inventory_cache_limit(struct gb_vk_inventory *inventory, size_t bytes);
void gb_vk_inventory_drop_layer(struct gb_vk_inventory *inventory, uint64_t scene);
struct gb_gpu_cache_metrics {
    uint64_t uploads, hits, wraps, scratch_builds, scratch_hits, retained, peak;
};
struct gb_gpu_cache_metrics gb_vk_inventory_cache_metrics(const struct gb_vk_inventory *inventory);
/* previous is a borrowed sync-file for the prior compositor release, or
 * -1 for an already signaled release. Initial writes require previous=-1.
 * The producer verifies the previous GPU and compositor timeline points
 * before issuing a recycle. No CPU staging or CPU wait during submission. */
void gb_vk_image_set_subpixel(struct gb_vk_image *image, uint32_t subpixel);
const char *gb_vk_last_diagnostic(void);
const char *gb_vk_inventory_diagnostic(const struct gb_vk_inventory *inventory);
int gb_vk_image_prepare(struct gb_vk_image *image, size_t workspace_bytes);
int gb_vk_image_bind_timelines(struct gb_vk_image *image, int acquire_fd, int release_fd);
int gb_vk_image_render_timeline(struct gb_vk_image *image, size_t workspace_bytes,
                                uint64_t wait_point, uint64_t signal_point, gb_gpu_draw_fn draw,
                                void *owner, struct gb_render_patch *patch, int *trial_sync_file);
int gb_vk_image_render(struct gb_vk_image *image, size_t workspace_bytes, bool recycle,
                       int previous, gb_gpu_draw_fn draw, void *owner, int *completion);
int gb_vk_image_render_patch(struct gb_vk_image *image, size_t workspace_bytes, bool recycle,
                             int previous, gb_gpu_draw_fn draw, void *owner,
                             struct gb_render_patch *patch, int *completion);
void gb_vk_plan_budget(struct gb_vk_plan *plan, uint64_t available);
void gb_vk_plan_preference(struct gb_vk_plan *plan, uint64_t preferred_bytes);
uint64_t gb_vk_plan_needed(const struct gb_vk_plan *plan);
int gb_vk_image_render_probe(struct gb_vk_image *image, size_t workspace_bytes, int *sync_file);
int gb_vk_image_clear(struct gb_vk_image *image, const float rgba[4], int *sync_file);
#ifdef __cplusplus
}
#endif
#endif
