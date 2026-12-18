#ifndef GAYBAR_GLASS_PYRAMID_H
#define GAYBAR_GLASS_PYRAMID_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <vulkan/vulkan.h>

/* The planner takes the unclipped, initialized capture bounds in texels.
 * No-base captures write the first blurred level at mip zero. The padded
 * allocation and unpadded sample origin have distinct roles in the glass draw. */
struct gb_glass_copy {
    int16_t base[2], padding[2], clamp[4];
    uint16_t size[2], half_size[2], first_level, reserved;
    uint32_t no_base;
};
struct gb_glass_downsample {
    uint16_t source_width, source_height, width, height;
};
struct gb_glass_pyramid {
    int32_t x, y;
    uint32_t width, height, levels;
    float sample_scale;
    struct gb_glass_copy copy;
};
struct gb_glass_blur_device {
    VkDevice device;
    VkDescriptorSetLayout sets;
    VkPipelineLayout layout;
    VkPipeline copy, downsample;
};
struct gb_glass_spirv {
    const uint32_t *code;
    size_t bytes;
};
struct gb_glass_spv_id {
    uint32_t size;
    uint8_t bytes[VK_MAX_SHADER_MODULE_IDENTIFIER_SIZE_EXT];
};
/* Vulkan 1.4 compute pyramid: push descriptors + VK_EXT_shader_module_identifier
 * zero-fault warm cache (with VkShaderModule cold fallback) + [16,16,1] base-mip
 * and single-barrier [16,32,1] AGX2 downsample kernels. */
VkResult gb_glass_blur_create(struct gb_glass_blur_device *out, VkDevice device,
                              VkPipelineCache cache, struct gb_glass_spirv copy,
                              struct gb_glass_spirv downsample);
VkResult gb_glass_blur_create_cached(struct gb_glass_blur_device *out, VkDevice device,
                                     VkPipelineCache cache, struct gb_glass_spirv copy,
                                     struct gb_glass_spirv downsample,
                                     PFN_vkGetShaderModuleIdentifierEXT get_id,
                                     struct gb_glass_spv_id *copy_id,
                                     struct gb_glass_spv_id *down_id, bool *cold_compiled);
void gb_glass_blur_destroy(struct gb_glass_blur_device *blur);
void gb_glass_blur_record_level(const struct gb_glass_blur_device *blur, VkCommandBuffer cmd,
                                VkImageView source, VkImageLayout source_layout, VkImageView target,
                                struct gb_glass_downsample step);
void gb_glass_blur_record(const struct gb_glass_blur_device *blur, VkCommandBuffer cmd,
                          VkImage pyramid, const struct gb_glass_pyramid *p, VkImageView capture,
                          VkImageLayout capture_layout, const VkImageView *mips);
#endif
