#include "glass_ref/recording.h"
#include "glass_vulkan.h"
#include <inttypes.h>

static struct gb_glass_spirv shader(const char *dir, const char *name)
{
    char *path;
    CHECK(asprintf(&path, "%s/%s.spv", dir, name) > 0);
    struct gb_glass_spirv bin = load_shader(path);
    free(path);
    return bin;
}
enum { WARMUP = 16, SAMPLES = 128, PAIRS = WARMUP + SAMPLES };

static int compare_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}
static void report_times(struct device *d, VkQueryPool pool, VkDeviceSize bytes)
{
    uint64_t timestamps[2 * PAIRS], samples[SAMPLES];
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(d->physical, &props);
    VK(vkGetQueryPoolResults(d->dev, pool, 0, 2 * PAIRS, sizeof(timestamps), timestamps,
                             sizeof(uint64_t), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
    uint32_t bits = d->timestamp_bits;
    uint64_t mask = bits == 64 ? UINT64_MAX : (UINT64_C(1) << bits) - 1;
    for (unsigned i = 0; i < SAMPLES; ++i) {
        unsigned j = (WARMUP + i) * 2;
        uint64_t ticks = (timestamps[j + 1] - timestamps[j]) & mask;
        samples[i] = (uint64_t)((double)ticks * (double)props.limits.timestampPeriod);
    }
    qsort(samples, SAMPLES, sizeof(*samples), compare_u64);
    printf("{\"mode\":\"full\",\"p50_ns\":%" PRIu64 ",\"p95_ns\":%" PRIu64 ",\"p99_ns\":%" PRIu64
           ",\"allocation_bytes\":%" PRIu64 "}\n",
           samples[SAMPLES / 2 - 1], samples[(95 * SAMPLES + 99) / 100 - 1], samples[SAMPLES - 2],
           bytes);
}
int main(int argc, char **argv)
{
    bool timings = argc > 1 && !strcmp(argv[argc - 1], "--timings");
    if (timings)
        --argc;
    if (argc != 6 && argc != 8) {
        fprintf(stderr,
                "usage: %s shader-dir mesh-plan background.bgra capture.rgba final.rgba "
                "[distance.f16 highlight.f16] [--timings]\n",
                argv[0]);
        return 2;
    }
    FILE *f = fopen(argv[2], "rb");
    CHECK(f && !fseek(f, 0, SEEK_END));
    long length = ftell(f);
    CHECK(length > 0 && !fseek(f, 0, SEEK_SET));
    uint8_t *packed = malloc((size_t)length);
    CHECK(packed && fread(packed, 1, (size_t)length, f) == (size_t)length && !fclose(f));
    struct gb_glass_plan p;
    CHECK(!gb_glass_plan_open(&p, packed, (size_t)length));
    uint32_t w = p.width, h = p.height, cw = p.capture_width, ch = p.capture_height;
    struct device d = {};
    open_device(&d, true);
    struct gb_glass_blur_device blur;
    struct gb_glass_spirv copy = shader(argv[1], "copy"), down = shader(argv[1], "down");
    VK(gb_glass_blur_create(&blur, d.dev, VK_NULL_HANDLE, copy, down));
    free((void *)copy.code);
    free((void *)down.code);
    struct gb_glass_raster draw;
    VK(gb_glass_raster_create(&draw, d.dev, VK_FORMAT_R8G8B8A8_UNORM));
    const char *const fragments[] = {
        "capture4",   "capture6", "capture8",     "copy_frag",  "glass",       "glass_no_bleed",
        "face",       "face_aa",  "key_corner",   "key_edge",   "glass_tex",   "glass_tex_no_bleed",
        "sdf_corner", "sdf_edge", "union_corner", "union_edge", "key_from_map"};
    for (uint32_t i = 0; i < p.capture_count + p.sdf_count + p.key_count + p.final_count; ++i) {
        struct gb_glass_record rec;
        gb_glass_plan_record(&p, i, &rec);
        unsigned id = rec.shader;
        CHECK(id < GB_GLASS_SHADER_COUNT);
        if (draw.pipes[id])
            continue;
        struct gb_glass_spirv vs =
            shader(argv[1], id < GB_GLASS_COPY ? "std_vert1"
                            : id == GB_GLASS_ANALYTIC || id == GB_GLASS_ANALYTIC_NO_BLEED
                                ? "sdf_filter_vert"
                            : id == GB_GLASS_TEXTURE || id == GB_GLASS_TEXTURE_NO_BLEED
                                ? "variable_blur_vert"
                                : "fixed_vert");
        struct gb_glass_spirv fs = shader(argv[1], fragments[id]);
        VK(gb_glass_raster_pipeline(&draw, VK_NULL_HANDLE, id, vs, fs));
        free((void *)vs.code);
        free((void *)fs.code);
    }
    struct texture target =
        texture(&d, w, h, 1, VK_FORMAT_R8G8B8A8_UNORM,
                VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT |
                    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                    VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    struct gb_glass_recording *recording = nullptr;
    VK(gb_glass_recording_create(&recording, d.physical, &draw, &blur, &p, target.image,
                                 target.views[0], UINT64_MAX, true, nullptr));
    free(packed);
    VkImageLayout init_layout = gb_glass_recording_initial_layout(recording);
    VkImageLayout end_layout = gb_glass_recording_final_layout(recording);

    size_t upload = 0, bg_bytes = (size_t)w * h * 4, cap_bytes = (size_t)cw * ch * 4,
           cap_out = bg_bytes, result_out = cap_out + cap_bytes, total = result_out + bg_bytes;
    unsigned outputs = argc == 8 ? 4u : 2u;
    CHECK(outputs == 2 || p.key_count);
    const size_t sizes_out[] = {
        cap_bytes, bg_bytes, (size_t)p.sdf_size.width * p.sdf_size.height * 8, (size_t)w * h * 8};
    const size_t offsets[] = {cap_out, result_out, total, total + sizes_out[2]};
    if (outputs == 4)
        total += sizes_out[2] + sizes_out[3];
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                             .size = total,
                             .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                      VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VkBuffer arena;
    VK(vkCreateBuffer(d.dev, &bi, nullptr, &arena));
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(d.dev, arena, &req);
    VkDeviceMemory mem = allocate(
        &d, req, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VK(vkBindBufferMemory(d.dev, arena, mem, 0));
    uint8_t *map;
    VK(vkMapMemory(d.dev, mem, 0, total, 0, (void **)&map));
    f = fopen(argv[3], "rb");
    CHECK(f && fread(map + upload, 1, bg_bytes, f) == bg_bytes && !fclose(f));
    for (size_t i = upload; i < upload + bg_bytes; i += 4) {
        uint8_t b = map[i];
        map[i] = map[i + 2];
        map[i + 2] = b;
    }
    VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                  .queueFamilyIndex = d.family};
    VkCommandPool cp;
    VK(vkCreateCommandPool(d.dev, &pi, nullptr, &cp));
    VkCommandBufferAllocateInfo ca = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                      .commandPool = cp,
                                      .commandBufferCount = 1};
    VkCommandBuffer cmd;
    VK(vkAllocateCommandBuffers(d.dev, &ca, &cmd));
    VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    VK(vkBeginCommandBuffer(cmd, &begin));
    VkBufferImageCopy upload_region = {.bufferOffset = upload,
                                       .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                       .imageExtent = {w, h, 1}};
    barrier2(cmd, target.image, 1, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
             VK_PIPELINE_STAGE_2_NONE, VK_PIPELINE_STAGE_2_COPY_BIT, 0,
             VK_ACCESS_2_TRANSFER_WRITE_BIT);
    vkCmdCopyBufferToImage(cmd, arena, target.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                           &upload_region);
    barrier2(cmd, target.image, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, init_layout,
             VK_PIPELINE_STAGE_2_COPY_BIT,
             VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                 VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
             VK_ACCESS_2_TRANSFER_WRITE_BIT,
             VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT |
                 VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT);
    gb_glass_recording_draw(recording, cmd);
    VkQueryPool queries = VK_NULL_HANDLE;
    if (timings) {
        CHECK(d.timestamp_bits > 0);
        const VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                                          .queryType = VK_QUERY_TYPE_TIMESTAMP,
                                          .queryCount = 2 * PAIRS};
        VK(vkCreateQueryPool(d.dev, &qi, nullptr, &queries));
        vkCmdResetQueryPool(cmd, queries, 0, 2 * PAIRS);
        for (unsigned i = 0; i < PAIRS; ++i) {
            barrier2(cmd, target.image, 1, end_layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                     VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_2_COPY_BIT,
                     VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                     VK_ACCESS_2_TRANSFER_WRITE_BIT);
            vkCmdCopyBufferToImage(cmd, arena, target.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                   1, &upload_region);
            barrier2(cmd, target.image, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, init_layout,
                     VK_PIPELINE_STAGE_2_COPY_BIT, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                     VK_ACCESS_2_TRANSFER_WRITE_BIT,
                     VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT |
                         VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
                         VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT);
            vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, queries, 2 * i);
            gb_glass_recording_draw(recording, cmd);
            vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, queries, 2 * i + 1);
        }
    }
    for (unsigned i = 0; i < outputs; ++i) {
        if (!sizes_out[i])
            continue;
        VkImage im = i == 1
                         ? target.image
                         : gb_glass_recording_image(recording, i == 0   ? GB_GLASS_CAPTURE_IMAGE
                                                               : i == 2 ? GB_GLASS_DISTANCE_IMAGE
                                                                        : GB_GLASS_HIGHLIGHT_IMAGE);
        VkImageLayout src_layout = i == 1 ? end_layout : VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL;
        barrier2(cmd, im, 1, src_layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                 VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_2_COPY_BIT,
                 VK_ACCESS_2_MEMORY_WRITE_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        VkBufferImageCopy reg = {.bufferOffset = offsets[i],
                                 .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                 .imageExtent = {i == 0   ? cw
                                                 : i == 2 ? p.sdf_size.width
                                                          : w,
                                                 i == 0   ? ch
                                                 : i == 2 ? p.sdf_size.height
                                                          : h,
                                                 1}};
        vkCmdCopyImageToBuffer(cmd, im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, arena, 1, &reg);
    }
    const VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                                 .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                                 .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                 .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
                                 .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT};
    const VkDependencyInfo dep = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
                                  .memoryBarrierCount = 1,
                                  .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(cmd, &dep);
    VK(vkEndCommandBuffer(cmd));
    const VkCommandBufferSubmitInfo cbs = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
                                           .commandBuffer = cmd};
    const VkSubmitInfo2 submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
                                  .commandBufferInfoCount = 1,
                                  .pCommandBufferInfos = &cbs};
    VK(vkQueueSubmit2(d.queue, 1, &submit, VK_NULL_HANDLE));
    VK(vkQueueWaitIdle(d.queue));
    for (unsigned i = 0; i < outputs; ++i) {
        f = fopen(argv[4 + i], "wb");
        CHECK(f && fwrite(map + offsets[i], 1, sizes_out[i], f) == sizes_out[i] && !fclose(f));
    }
    if (timings) {
        report_times(&d, queries, gb_glass_recording_bytes(recording));
        vkDestroyQueryPool(d.dev, queries, nullptr);
    }
    vkDestroyCommandPool(d.dev, cp, nullptr);
    gb_glass_recording_destroy(&recording);
    vkUnmapMemory(d.dev, mem);
    vkDestroyBuffer(d.dev, arena, nullptr);
    vkFreeMemory(d.dev, mem, nullptr);
    release(&d, target, 1);
    gb_glass_raster_destroy(&draw);
    gb_glass_blur_destroy(&blur);
    vkDestroyDevice(d.dev, nullptr);
    vkDestroyInstance(d.instance, nullptr);
    return 0;
}
