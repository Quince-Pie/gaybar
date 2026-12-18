#include "pyramid.h"
#include <string.h>

static_assert(sizeof(struct gb_glass_copy) == 32);
static_assert(offsetof(struct gb_glass_copy, no_base) == 28);
static_assert(sizeof(struct gb_glass_downsample) == 8);

void gb_glass_blur_destroy(struct gb_glass_blur_device *b)
{
    if (!b || !b->device)
        return;
    vkDestroyPipeline(b->device, b->downsample, nullptr);
    vkDestroyPipeline(b->device, b->copy, nullptr);
    vkDestroyPipelineLayout(b->device, b->layout, nullptr);
    vkDestroyDescriptorSetLayout(b->device, b->sets, nullptr);
    *b = (struct gb_glass_blur_device){};
}

VkResult gb_glass_blur_create_cached(struct gb_glass_blur_device *out, VkDevice device,
                                     VkPipelineCache cache, struct gb_glass_spirv copy,
                                     struct gb_glass_spirv downsample,
                                     PFN_vkGetShaderModuleIdentifierEXT get_id,
                                     struct gb_glass_spv_id *copy_id,
                                     struct gb_glass_spv_id *down_id, bool *cold_compiled)
{
    if (cold_compiled)
        *cold_compiled = false;
    struct gb_glass_blur_device b = {.device = device};
    const VkDescriptorSetLayoutBinding bindings[] = {
        {0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {49, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {50, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
    const VkDescriptorSetLayoutCreateInfo di = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT,
        .bindingCount = sizeof(bindings) / sizeof(*bindings),
        .pBindings = bindings};
    VkResult r = vkCreateDescriptorSetLayout(device, &di, nullptr, &b.sets);
    if (r == VK_SUCCESS) {
        const VkPushConstantRange range = {VK_SHADER_STAGE_COMPUTE_BIT, 0,
                                           sizeof(struct gb_glass_copy)};
        const VkPipelineLayoutCreateInfo li = {.sType =
                                                   VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                               .setLayoutCount = 1,
                                               .pSetLayouts = &b.sets,
                                               .pushConstantRangeCount = 1,
                                               .pPushConstantRanges = &range};
        r = vkCreatePipelineLayout(device, &li, nullptr, &b.layout);
    }
    if (r == VK_SUCCESS) {
        VkPipeline pipes[2] = {};
        bool done = false;
        if (get_id && cache && copy_id && down_id && copy_id->size > 0 &&
            copy_id->size <= VK_MAX_SHADER_MODULE_IDENTIFIER_SIZE_EXT && down_id->size > 0 &&
            down_id->size <= VK_MAX_SHADER_MODULE_IDENTIFIER_SIZE_EXT) {
            const VkPipelineShaderStageModuleIdentifierCreateInfoEXT ids[2] = {
                {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_MODULE_IDENTIFIER_CREATE_INFO_EXT,
                 .identifierSize = copy_id->size,
                 .pIdentifier = copy_id->bytes},
                {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_MODULE_IDENTIFIER_CREATE_INFO_EXT,
                 .identifierSize = down_id->size,
                 .pIdentifier = down_id->bytes}};
            const VkComputePipelineCreateInfo warm[2] = {
                {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                 .flags = VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT,
                 .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                           .pNext = &ids[0],
                           .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                           .pName = "main"},
                 .layout = b.layout},
                {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                 .flags = VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT,
                 .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                           .pNext = &ids[1],
                           .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                           .pName = "main"},
                 .layout = b.layout}};
            if (vkCreateComputePipelines(device, cache, 2, warm, nullptr, pipes) == VK_SUCCESS &&
                pipes[0] && pipes[1]) {
                done = true;
            } else {
                for (unsigned i = 0; i < 2; ++i) {
                    if (pipes[i])
                        vkDestroyPipeline(device, pipes[i], nullptr);
                    pipes[i] = VK_NULL_HANDLE;
                }
            }
        }
        if (!done) {
            if (cold_compiled)
                *cold_compiled = true;
            const VkShaderModuleCreateInfo smci[2] = {
                {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                 .codeSize = copy.bytes,
                 .pCode = copy.code},
                {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                 .codeSize = downsample.bytes,
                 .pCode = downsample.code}};
            if (get_id) {
                /* Populate via VkShaderModule so Mesa <= 26.1.8 hashes the
                 * BLAKE3 digest rather than raw inline maintenance5 SPIR-V. */
                VkShaderModule mods[2] = {};
                r = vkCreateShaderModule(device, &smci[0], nullptr, &mods[0]);
                if (r == VK_SUCCESS)
                    r = vkCreateShaderModule(device, &smci[1], nullptr, &mods[1]);
                if (r == VK_SUCCESS) {
                    struct gb_glass_spv_id *slots[2] = {copy_id, down_id};
                    for (unsigned i = 0; i < 2; ++i) {
                        if (!slots[i] || slots[i]->size)
                            continue;
                        VkShaderModuleIdentifierEXT ident = {
                            .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_IDENTIFIER_EXT};
                        get_id(device, mods[i], &ident);
                        if (ident.identifierSize > 0 &&
                            ident.identifierSize <= VK_MAX_SHADER_MODULE_IDENTIFIER_SIZE_EXT) {
                            slots[i]->size = ident.identifierSize;
                            memcpy(slots[i]->bytes, ident.identifier, ident.identifierSize);
                        }
                    }
                    const VkComputePipelineCreateInfo infos[2] = {
                        {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                         .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                   .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                                   .module = mods[0],
                                   .pName = "main"},
                         .layout = b.layout},
                        {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                         .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                   .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                                   .module = mods[1],
                                   .pName = "main"},
                         .layout = b.layout}};
                    r = vkCreateComputePipelines(device, cache, 2, infos, nullptr, pipes);
                }
                for (unsigned i = 0; i < 2; ++i)
                    if (mods[i])
                        vkDestroyShaderModule(device, mods[i], nullptr);
            } else {
                const VkComputePipelineCreateInfo infos[2] = {
                    {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                     .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                               .pNext = &smci[0],
                               .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                               .pName = "main"},
                     .layout = b.layout},
                    {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                     .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                               .pNext = &smci[1],
                               .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                               .pName = "main"},
                     .layout = b.layout}};
                r = vkCreateComputePipelines(device, cache, 2, infos, nullptr, pipes);
            }
        }
        b.copy = pipes[0];
        b.downsample = pipes[1];
    }
    if (r != VK_SUCCESS)
        gb_glass_blur_destroy(&b);
    else
        *out = b;
    return r;
}

VkResult gb_glass_blur_create(struct gb_glass_blur_device *out, VkDevice device,
                              VkPipelineCache cache, struct gb_glass_spirv copy,
                              struct gb_glass_spirv downsample)
{
    return gb_glass_blur_create_cached(out, device, cache, copy, downsample, nullptr, nullptr,
                                       nullptr, nullptr);
}

void gb_glass_blur_record_level(const struct gb_glass_blur_device *b, VkCommandBuffer cmd,
                                VkImageView source, VkImageLayout source_layout, VkImageView target,
                                struct gb_glass_downsample step)
{
    const VkDescriptorImageInfo images[2] = {
        {.imageView = source, .imageLayout = source_layout},
        {.imageView = target, .imageLayout = VK_IMAGE_LAYOUT_GENERAL}};
    const VkWriteDescriptorSet writes[2] = {{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                             .dstBinding = 0,
                                             .descriptorCount = 1,
                                             .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                                             .pImageInfo = &images[0]},
                                            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                             .dstBinding = 49,
                                             .descriptorCount = 1,
                                             .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                                             .pImageInfo = &images[1]}};
    vkCmdPushDescriptorSet(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, b->layout, 0, 2, writes);
    vkCmdPushConstants(cmd, b->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(step), &step);
    vkCmdDispatch(cmd, (step.width + 15u) / 16u, (step.height + 31u) / 32u, 1);
}

void gb_glass_blur_record(const struct gb_glass_blur_device *b, VkCommandBuffer cmd, VkImage image,
                          const struct gb_glass_pyramid *p, VkImageView capture,
                          VkImageLayout capture_layout, const VkImageView *mips)
{
    uint32_t first = p->copy.first_level;
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, b->copy);
    const VkDescriptorImageInfo copy_images[3] = {
        {.imageView = capture, .imageLayout = capture_layout},
        {.imageView = mips[0], .imageLayout = VK_IMAGE_LAYOUT_GENERAL},
        {.imageView = mips[first < p->levels ? first : 0], .imageLayout = VK_IMAGE_LAYOUT_GENERAL}};
    const VkWriteDescriptorSet copy_writes[3] = {
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
         .dstBinding = 0,
         .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
         .pImageInfo = &copy_images[0]},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
         .dstBinding = 49,
         .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
         .pImageInfo = &copy_images[1]},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
         .dstBinding = 50,
         .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
         .pImageInfo = &copy_images[2]}};
    vkCmdPushDescriptorSet(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, b->layout, 0, 3, copy_writes);
    struct gb_glass_copy copy = p->copy;
    if (copy.first_level >= p->levels)
        copy.first_level = UINT16_MAX;
    vkCmdPushConstants(cmd, b->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(copy), &copy);
    vkCmdDispatch(cmd, (p->copy.size[0] + 31u) / 32u, (p->copy.size[1] + 31u) / 32u, 1);

    uint16_t w = p->copy.half_size[0], h = p->copy.half_size[1];
    if (p->levels > first + 1)
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, b->downsample);
    for (uint32_t dst = first + 1; dst < p->levels; ++dst) {
        const VkImageMemoryBarrier2 read = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            .srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            .dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image,
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, dst - 1, 1, 0, 1}};
        const VkDependencyInfo dep = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
                                      .imageMemoryBarrierCount = 1,
                                      .pImageMemoryBarriers = &read};
        vkCmdPipelineBarrier2(cmd, &dep);
        uint16_t source_width = w, source_height = h;
        w = w > 3 ? (uint16_t)(w / 2) : 1;
        h = h > 3 ? (uint16_t)(h / 2) : 1;
        const struct gb_glass_downsample d = {
            .source_width = source_width, .source_height = source_height, .width = w, .height = h};
        gb_glass_blur_record_level(b, cmd, mips[dst - 1], VK_IMAGE_LAYOUT_GENERAL, mips[dst], d);
    }
}
