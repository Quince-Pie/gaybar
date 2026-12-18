#ifndef GAYBAR_GLASS_DEVICE_H
#define GAYBAR_GLASS_DEVICE_H
#include "recording.h"
#include <sys/types.h>

enum { GB_GLASS_SPV_ID_SLOTS = 2 + 4 + GB_GLASS_SHADER_COUNT };

struct gb_glass_device {
    VkInstance instance;
    VkPhysicalDevice physical;
    VkDevice device;
    VkQueue queue;
    uint32_t family;
    VkPhysicalDeviceProperties properties;
    VkPhysicalDeviceMemoryProperties mem_props;
    struct gb_glass_raster raster;
    struct gb_glass_blur_device blur;
    struct gb_glass_pool pool;
    struct gb_glass_surface_image target_cache;
    struct gb_glass_arena_slot staging_cache;
    VkPipelineCache pipelines;
    char *pipeline_cache_path;
    VkCommandPool cmd_pool;
    VkCommandBuffer cmd;
    VkFence fence;
    VkSemaphore export_sem;
    PFN_vkGetMemoryHostPointerPropertiesEXT get_host_ptr_props;
    PFN_vkGetMemoryFdKHR get_memory_fd;
    PFN_vkGetImageDrmFormatModifierPropertiesEXT get_image_modifier_props;
    PFN_vkGetSemaphoreFdKHR get_semaphore_fd;
    PFN_vkGetShaderModuleIdentifierEXT get_shader_module_id;
    uint8_t shader_id_algo_uuid[VK_UUID_SIZE];
    struct gb_glass_spv_id spv_ids[GB_GLASS_SPV_ID_SLOTS];
    VkDeviceSize host_ptr_align;
    dev_t primary_dev, render_dev;
    uint32_t reclaimed_mask;
    bool has_ext_host_mem, has_host_image_copy, has_drm_dev, has_dmabuf_export;
    bool has_primary_dev, has_render_dev, has_shader_id, cache_dirty;
};
VkResult gb_glass_device_open(struct gb_glass_device *out);
VkResult gb_glass_device_open_for_drm(struct gb_glass_device *out, bool has_preferred,
                                      dev_t preferred);
VkResult gb_glass_device_prepare(struct gb_glass_device *d, const struct gb_glass_plan *plan);
void gb_glass_device_trim(struct gb_glass_device *d);
void gb_glass_device_close(struct gb_glass_device *d);
#endif
