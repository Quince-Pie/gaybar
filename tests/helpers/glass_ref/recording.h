#ifndef GAYBAR_GLASS_RECORDING_H
#define GAYBAR_GLASS_RECORDING_H
#include "plan.h"

struct gb_glass_surface_image {
    VkImage image;
    VkDeviceMemory memory;
    VkImageView full, level[16];
    VkExtent2D size;
    uint32_t levels;
    VkFormat format;
    VkImageUsageFlags usage;
    VkDeviceSize alloc_bytes;
};

struct gb_glass_arena_slot {
    VkBuffer buffer;
    VkDeviceMemory memory;
    void *mapped;
    VkDeviceSize capacity, alloc_bytes;
};

struct gb_glass_pool {
    struct gb_glass_surface_image capture, mips, distance, highlight;
    struct gb_glass_arena_slot arena;
};

void gb_glass_pool_trim(VkDevice dev, struct gb_glass_pool *pool);

struct gb_glass_recording;
/* target_image/target_view is an initialized single-sample sampled + input/color
 * attachment. Enter gb_glass_recording_draw in gb_glass_recording_initial_layout();
 * on return target_image is in VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ and any
 * inspectable intermediate planes are in VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL. */
VkResult gb_glass_recording_create(struct gb_glass_recording **out, VkPhysicalDevice physical,
                                   const struct gb_glass_raster *raster,
                                   const struct gb_glass_blur_device *blur,
                                   const struct gb_glass_plan *plan, VkImage target_image,
                                   VkImageView target_view, VkDeviceSize budget, bool inspect,
                                   struct gb_glass_pool *pool);
void gb_glass_recording_destroy(struct gb_glass_recording **recording);
VkDeviceSize gb_glass_recording_bytes(const struct gb_glass_recording *recording);
VkImageLayout gb_glass_recording_initial_layout(const struct gb_glass_recording *recording);
VkImageLayout gb_glass_recording_final_layout(const struct gb_glass_recording *recording);
enum gb_glass_plane { GB_GLASS_CAPTURE_IMAGE, GB_GLASS_DISTANCE_IMAGE, GB_GLASS_HIGHLIGHT_IMAGE };
VkImage gb_glass_recording_image(const struct gb_glass_recording *recording,
                                 enum gb_glass_plane plane);
void gb_glass_recording_draw(const struct gb_glass_recording *recording, VkCommandBuffer cmd);
#endif
