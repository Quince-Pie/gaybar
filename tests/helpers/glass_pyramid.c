/* Execute the production dispatches on a real Vulkan device. The capture and
 * packed Metal uniforms come from the independent reference host's frame plan. */
#include "glass_vulkan.h"

int main(int argc, char **argv)
{
    if (argc != 7) {
        fprintf(stderr,
                "usage: %s copy.spv down.spv dimensions copy-uniforms|--downsample input.bgra "
                "result.rgba\n",
                argv[0]);
        return 2;
    }
    struct gb_glass_pyramid p = {};
    unsigned cw, ch;
    FILE *f = fopen(argv[3], "r");
    CHECK(f && fscanf(f, "%u %u %u %u %u", &cw, &ch, &p.width, &p.height, &p.levels) == 5 &&
          !fclose(f));
    CHECK(cw && ch && p.width && p.height && p.levels && p.levels <= 16);
    bool single_level = !strcmp(argv[4], "--downsample");
    if (single_level) {
        CHECK(cw <= UINT16_MAX && ch <= UINT16_MAX && p.levels == 1 &&
              p.width == (cw > 1 ? cw / 2 : 1) && p.height == (ch > 1 ? ch / 2 : 1));
    } else {
        f = fopen(argv[4], "rb");
        CHECK(f && fread(&p.copy, 1, 26, f) == 26);
        int no_base = fgetc(f);
        CHECK(no_base == 0 || no_base == 1);
        p.copy.no_base = (uint32_t)no_base;
        CHECK(!fclose(f));
    }
    struct device d = {};
    open_device(&d, false);
    struct gb_glass_spirv copy = load_shader(argv[1]), down = load_shader(argv[2]);
    struct gb_glass_blur_device blur;
    VK(gb_glass_blur_create(&blur, d.dev, VK_NULL_HANDLE, copy, down));
    free((void *)copy.code);
    free((void *)down.code);
    struct texture capture = texture(&d, cw, ch, 1, VK_FORMAT_B8G8R8A8_UNORM,
                                     VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    struct texture pyramid = texture(&d, p.width, p.height, p.levels, VK_FORMAT_R8G8B8A8_UNORM,
                                     VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
                                         VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    size_t cb = (size_t)cw * ch * 4, bytes = cb;
    VkBufferImageCopy regions[16];
    for (uint32_t i = 0; i < p.levels; ++i) {
        uint32_t w = p.width >> i, h = p.height >> i;
        if (!w)
            w = 1;
        if (!h)
            h = 1;
        regions[i] = (VkBufferImageCopy){.bufferOffset = bytes,
                                         .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, i, 0, 1},
                                         .imageExtent = {w, h, 1}};
        bytes += (size_t)w * h * 4;
    }
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                             .size = bytes,
                             .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                      VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VkBuffer staging;
    VK(vkCreateBuffer(d.dev, &bi, nullptr, &staging));
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(d.dev, staging, &req);
    VkDeviceMemory mem = allocate(
        &d, req, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VK(vkBindBufferMemory(d.dev, staging, mem, 0));
    uint8_t *map;
    VK(vkMapMemory(d.dev, mem, 0, bytes, 0, (void **)&map));
    f = fopen(argv[5], "rb");
    CHECK(f && fread(map, 1, cb, f) == cb && !fclose(f));
    VkCommandPoolCreateInfo pci = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                   .queueFamilyIndex = d.family};
    VkCommandPool cp;
    VK(vkCreateCommandPool(d.dev, &pci, nullptr, &cp));
    VkCommandBufferAllocateInfo cai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                       .commandPool = cp,
                                       .commandBufferCount = 1};
    VkCommandBuffer cmd;
    VK(vkAllocateCommandBuffers(d.dev, &cai, &cmd));
    VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                      .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    VK(vkBeginCommandBuffer(cmd, &begin));
    barrier2(cmd, capture.image, 1, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
             VK_PIPELINE_STAGE_2_NONE, VK_PIPELINE_STAGE_2_COPY_BIT, 0,
             VK_ACCESS_2_TRANSFER_WRITE_BIT);
    VkBufferImageCopy upload = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                .imageExtent = {cw, ch, 1}};
    vkCmdCopyBufferToImage(cmd, staging, capture.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                           &upload);
    barrier2(cmd, capture.image, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
             VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_COPY_BIT,
             VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
             VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    barrier2(cmd, pyramid.image, p.levels, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
             VK_PIPELINE_STAGE_2_NONE, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, 0,
             VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    if (single_level) {
        const struct gb_glass_downsample step = {.source_width = (uint16_t)cw,
                                                 .source_height = (uint16_t)ch,
                                                 .width = (uint16_t)p.width,
                                                 .height = (uint16_t)p.height};
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, blur.downsample);
        gb_glass_blur_record_level(&blur, cmd, capture.views[0], VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL,
                                   pyramid.views[0], step);
    } else {
        gb_glass_blur_record(&blur, cmd, pyramid.image, &p, capture.views[0],
                             VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL, pyramid.views);
    }
    barrier2(cmd, pyramid.image, p.levels, VK_IMAGE_LAYOUT_GENERAL,
             VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
             VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
             VK_ACCESS_2_TRANSFER_READ_BIT);
    vkCmdCopyImageToBuffer(cmd, pyramid.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, staging,
                           p.levels, regions);
    const VkMemoryBarrier2 host = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                                   .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                                   .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                   .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
                                   .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT};
    const VkDependencyInfo dep = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
                                  .memoryBarrierCount = 1,
                                  .pMemoryBarriers = &host};
    vkCmdPipelineBarrier2(cmd, &dep);
    VK(vkEndCommandBuffer(cmd));
    const VkCommandBufferSubmitInfo cbs = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
                                           .commandBuffer = cmd};
    const VkSubmitInfo2 submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
                                  .commandBufferInfoCount = 1,
                                  .pCommandBufferInfos = &cbs};
    VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence;
    VK(vkCreateFence(d.dev, &fi, nullptr, &fence));
    VK(vkQueueSubmit2(d.queue, 1, &submit, fence));
    VK(vkWaitForFences(d.dev, 1, &fence, true, UINT64_MAX));
    f = fopen(argv[6], "wb");
    CHECK(f && fwrite(map + cb, 1, bytes - cb, f) == bytes - cb && !fclose(f));
    vkDestroyFence(d.dev, fence, nullptr);
    vkDestroyCommandPool(d.dev, cp, nullptr);
    vkUnmapMemory(d.dev, mem);
    vkDestroyBuffer(d.dev, staging, nullptr);
    vkFreeMemory(d.dev, mem, nullptr);
    release(&d, pyramid, p.levels);
    release(&d, capture, 1);
    gb_glass_blur_destroy(&blur);
    vkDestroyDevice(d.dev, nullptr);
    vkDestroyInstance(d.instance, nullptr);
    return 0;
}
