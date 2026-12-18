#include "owned.h"
#include "device.h"
#include "gpu/feedback.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <linux/memfd.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#ifdef GAYBAR_TRACY
#include <tracy/TracyC.h>
#endif

#ifndef DMA_BUF_IOCTL_IMPORT_SYNC_FILE
#error "Linux 6.0+ <linux/dma-buf.h> with DMA_BUF_IOCTL_IMPORT_SYNC_FILE is required"
#endif

static constexpr uint32_t DRM_FOURCC_ARGB8888 = UINT32_C(0x34325241);
static constexpr uint64_t DRM_MOD_INVALID = UINT64_C(0x00ffffffffffffff);

static int vk_to_errno(VkResult rc)
{
    return rc == VK_SUCCESS                      ? 0
           : rc == VK_ERROR_OUT_OF_HOST_MEMORY   ? -ENOMEM
           : rc == VK_ERROR_OUT_OF_DEVICE_MEMORY ? -ENOSPC
           : rc == VK_ERROR_FORMAT_NOT_SUPPORTED ? -ENOTSUP
                                                 : -EIO;
}

static VkResult select_memory_type(const VkPhysicalDeviceMemoryProperties *props, uint32_t bits,
                                   VkMemoryPropertyFlags need, VkMemoryPropertyFlags prefer,
                                   VkMemoryPropertyFlags avoid, uint32_t *out_type)
{
    int match = -1;
    int match_score = -1;
    for (uint32_t i = 0; i < props->memoryTypeCount; ++i) {
        VkMemoryPropertyFlags f = props->memoryTypes[i].propertyFlags;
        if (!(bits & (1u << i)) || (f & need) != need)
            continue;
        int score = ((f & prefer) == prefer ? 2 : 0) + (!(f & avoid) ? 1 : 0);
        if (score > match_score) {
            match = (int)i;
            match_score = score;
        }
    }
    if (match < 0)
        return VK_ERROR_FEATURE_NOT_PRESENT;
    *out_type = (uint32_t)match;
    return VK_SUCCESS;
}

static void destroy_target_slot(VkDevice dev, struct gb_glass_surface_image *slot)
{
    if (slot->full)
        vkDestroyImageView(dev, slot->full, nullptr);
    if (slot->image)
        vkDestroyImage(dev, slot->image, nullptr);
    if (slot->memory)
        vkFreeMemory(dev, slot->memory, nullptr);
    *slot = (struct gb_glass_surface_image){};
}

static void destroy_staging_slot(VkDevice dev, struct gb_glass_arena_slot *slot)
{
    if (slot->mapped && slot->memory)
        vkUnmapMemory(dev, slot->memory);
    if (slot->buffer)
        vkDestroyBuffer(dev, slot->buffer, nullptr);
    if (slot->memory)
        vkFreeMemory(dev, slot->memory, nullptr);
    *slot = (struct gb_glass_arena_slot){};
}

static VkResult ensure_target_cache(struct gb_glass_device *d, uint32_t width, uint32_t height,
                                    uint64_t *budget)
{
    const VkImageUsageFlags usage =
        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT |
        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
        VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    struct gb_glass_surface_image *s = &d->target_cache;
    if (s->image && s->size.width == width && s->size.height == height &&
        s->format == d->raster.format && s->usage == usage && s->alloc_bytes <= *budget) {
        *budget -= s->alloc_bytes;
        return VK_SUCCESS;
    }
    destroy_target_slot(d->device, s);

    const VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                                  .imageType = VK_IMAGE_TYPE_2D,
                                  .format = d->raster.format,
                                  .extent = {width, height, 1},
                                  .mipLevels = 1,
                                  .arrayLayers = 1,
                                  .samples = VK_SAMPLE_COUNT_1_BIT,
                                  .tiling = VK_IMAGE_TILING_OPTIMAL,
                                  .usage = usage};
    VkResult rc = vkCreateImage(d->device, &ii, nullptr, &s->image);
    if (rc != VK_SUCCESS)
        return rc;

    VkMemoryDedicatedRequirements ded_req = {.sType =
                                                 VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS};
    VkMemoryRequirements2 req2 = {.sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2,
                                  .pNext = &ded_req};
    const VkImageMemoryRequirementsInfo2 req_info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2, .image = s->image};
    vkGetImageMemoryRequirements2(d->device, &req_info, &req2);
    const VkMemoryRequirements req = req2.memoryRequirements;
    if (req.size > *budget) {
        destroy_target_slot(d->device, s);
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }

    uint32_t mem_type = 0;
    rc = select_memory_type(&d->mem_props, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, &mem_type);
    if (rc != VK_SUCCESS) {
        destroy_target_slot(d->device, s);
        return rc;
    }

    const bool use_dedicated = ded_req.prefersDedicatedAllocation ||
                               ded_req.requiresDedicatedAllocation || req.size >= UINT64_C(65536);
    const VkMemoryDedicatedAllocateInfo ded_ai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .image = s->image};
    const VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                     .pNext = use_dedicated ? &ded_ai : nullptr,
                                     .allocationSize = req.size,
                                     .memoryTypeIndex = mem_type};
    rc = vkAllocateMemory(d->device, &ai, nullptr, &s->memory);
    if (rc != VK_SUCCESS) {
        destroy_target_slot(d->device, s);
        return rc;
    }
    rc = vkBindImageMemory(d->device, s->image, s->memory, 0);
    if (rc != VK_SUCCESS) {
        destroy_target_slot(d->device, s);
        return rc;
    }
    const VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                                      .image = s->image,
                                      .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                      .format = ii.format,
                                      .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    rc = vkCreateImageView(d->device, &vi, nullptr, &s->full);
    if (rc != VK_SUCCESS) {
        destroy_target_slot(d->device, s);
        return rc;
    }
    s->size = (VkExtent2D){width, height};
    s->levels = 1;
    s->format = ii.format;
    s->usage = usage;
    s->alloc_bytes = req.size;
    *budget -= req.size;
    return VK_SUCCESS;
}

static VkResult ensure_staging_cache(struct gb_glass_device *d, VkDeviceSize bytes,
                                     uint64_t *budget)
{
    struct gb_glass_arena_slot *s = &d->staging_cache;
    if (s->buffer && s->mapped && s->capacity >= bytes && s->alloc_bytes <= *budget) {
        *budget -= s->alloc_bytes;
        return VK_SUCCESS;
    }
    destroy_staging_slot(d->device, s);

    VkDeviceSize cap = bytes < 65536u ? 65536u : bytes;
    if (cap > *budget)
        cap = bytes;
    const VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                   .size = cap,
                                   .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                            VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VkResult rc = vkCreateBuffer(d->device, &bi, nullptr, &s->buffer);
    if (rc != VK_SUCCESS)
        return rc;
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(d->device, s->buffer, &req);
    if (req.size > *budget) {
        destroy_staging_slot(d->device, s);
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    uint32_t mem_type = 0;
    rc = select_memory_type(&d->mem_props, req.memoryTypeBits,
                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                            VK_MEMORY_PROPERTY_HOST_CACHED_BIT, 0, &mem_type);
    if (rc != VK_SUCCESS) {
        destroy_staging_slot(d->device, s);
        return rc;
    }
    const VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                     .allocationSize = req.size,
                                     .memoryTypeIndex = mem_type};
    rc = vkAllocateMemory(d->device, &ai, nullptr, &s->memory);
    if (rc != VK_SUCCESS) {
        destroy_staging_slot(d->device, s);
        return rc;
    }
    rc = vkBindBufferMemory(d->device, s->buffer, s->memory, 0);
    if (rc == VK_SUCCESS)
        rc = vkMapMemory(d->device, s->memory, 0, cap, 0, &s->mapped);
    if (rc != VK_SUCCESS) {
        destroy_staging_slot(d->device, s);
        return rc;
    }
    s->capacity = cap;
    s->alloc_bytes = req.size;
    *budget -= req.size;
    return VK_SUCCESS;
}

static bool try_import_host_buffer(struct gb_glass_device *d, void *ptr, size_t bytes,
                                   uint64_t *budget, VkBuffer *buf_out, VkDeviceMemory *mem_out)
{
    if (!d->has_ext_host_mem || !d->host_ptr_align || ((uintptr_t)ptr % d->host_ptr_align) != 0 ||
        (bytes % d->host_ptr_align) != 0 || bytes > *budget)
        return false;

    VkMemoryHostPointerPropertiesEXT hp = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    if (d->get_host_ptr_props(d->device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                              ptr, &hp) != VK_SUCCESS ||
        !hp.memoryTypeBits)
        return false;

    const VkExternalMemoryBufferCreateInfo ext_bi = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT};
    const VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                   .pNext = &ext_bi,
                                   .size = bytes,
                                   .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                            VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VkBuffer buf = VK_NULL_HANDLE;
    if (vkCreateBuffer(d->device, &bi, nullptr, &buf) != VK_SUCCESS)
        return false;

    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(d->device, buf, &req);
    uint32_t bits = req.memoryTypeBits & hp.memoryTypeBits;
    uint32_t mem_type = 0;
    if (!bits || req.size > bytes || req.size > *budget ||
        select_memory_type(&d->mem_props, bits,
                           VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                               VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                           VK_MEMORY_PROPERTY_HOST_CACHED_BIT, 0, &mem_type) != VK_SUCCESS) {
        vkDestroyBuffer(d->device, buf, nullptr);
        return false;
    }

    VkImportMemoryHostPointerInfoEXT imp = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
        .pHostPointer = ptr};
    const VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                     .pNext = &imp,
                                     .allocationSize = bytes,
                                     .memoryTypeIndex = mem_type};
    VkDeviceMemory mem = VK_NULL_HANDLE;
    if (vkAllocateMemory(d->device, &ai, nullptr, &mem) != VK_SUCCESS) {
        vkDestroyBuffer(d->device, buf, nullptr);
        return false;
    }
    if (vkBindBufferMemory(d->device, buf, mem, 0) != VK_SUCCESS) {
        vkFreeMemory(d->device, mem, nullptr);
        vkDestroyBuffer(d->device, buf, nullptr);
        return false;
    }
    *budget -= bytes;
    *buf_out = buf;
    *mem_out = mem;
    return true;
}

static void image_barrier2(VkCommandBuffer cmd, VkImage im, VkImageLayout old_layout,
                           VkImageLayout new_layout, VkPipelineStageFlags2 src_stage,
                           VkAccessFlags2 src_access, VkPipelineStageFlags2 dst_stage,
                           VkAccessFlags2 dst_access, uint32_t src_family, uint32_t dst_family)
{
    const VkImageMemoryBarrier2 b = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
        .srcStageMask = src_stage,
        .srcAccessMask = src_access,
        .dstStageMask = dst_stage,
        .dstAccessMask = dst_access,
        .oldLayout = old_layout,
        .newLayout = new_layout,
        .srcQueueFamilyIndex = src_family,
        .dstQueueFamilyIndex = dst_family,
        .image = im,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    const VkDependencyInfo dep = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .imageMemoryBarrierCount = 1,
        .pImageMemoryBarriers = &b,
    };
    vkCmdPipelineBarrier2(cmd, &dep);
}

static VkAccessFlags2 initial_target_access(VkImageLayout layout)
{
    return layout == VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL
               ? VK_ACCESS_2_SHADER_SAMPLED_READ_BIT
               : (VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT |
                  VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
}

static VkPipelineStageFlags2 initial_target_stage(VkImageLayout layout)
{
    return layout == VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL
               ? VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT
               : (VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                  VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT);
}

static int ensure_device(struct gb_glass_device **device, bool has_preferred, dev_t preferred)
{
    if (*device)
        return 0;
    struct gb_glass_device *d = calloc(1, sizeof(*d));
    if (!d)
        return -ENOMEM;
    if (gb_glass_device_open_for_drm(d, has_preferred, preferred) != VK_SUCCESS) {
        free(d);
        return -ENOTSUP;
    }
    *device = d;
    return 0;
}

static int render_host_impl(struct gb_glass_device **device, const struct gb_glass_plan *p,
                            const uint8_t *source, uint8_t *out, size_t host_bytes,
                            uint32_t row_pixels, uint32_t x, uint32_t y, uint64_t budget)
{
    int dev_rc = ensure_device(device, false, 0);
    if (dev_rc)
        return dev_rc;
    struct gb_glass_device *d = *device;

#ifdef GAYBAR_TRACY
    TracyCZoneN(tctx_render, "gb_glass_owned_render", true);
#endif
    uint64_t rem = budget;
    VkResult rc = gb_glass_device_prepare(d, p);
    if (rc != VK_SUCCESS)
        goto out_err;

    VkBuffer ext_buf = VK_NULL_HANDLE;
    VkDeviceMemory ext_mem = VK_NULL_HANDLE;
    struct gb_glass_recording *recording = nullptr;

    rc = ensure_target_cache(d, p->width, p->height, &rem);
    if (rc == VK_ERROR_OUT_OF_DEVICE_MEMORY) {
        gb_glass_pool_trim(d->device, &d->pool);
        destroy_staging_slot(d->device, &d->staging_cache);
        rem = budget;
        rc = ensure_target_cache(d, p->width, p->height, &rem);
    }
    if (rc != VK_SUCCESS)
        goto done;

    size_t crop_bytes = (size_t)p->width * p->height * 4u;
    bool in_place = (source == out);
    bool imported =
        in_place && try_import_host_buffer(d, out, host_bytes, &rem, &ext_buf, &ext_mem);
    VkBuffer xfer_buf = ext_buf;
    VkDeviceSize xfer_offset = ((VkDeviceSize)y * row_pixels + x) * 4u;
    uint32_t xfer_row_len = row_pixels;

    if (!imported) {
        rc = ensure_staging_cache(d, crop_bytes, &rem);
        if (rc == VK_ERROR_OUT_OF_DEVICE_MEMORY) {
            gb_glass_pool_trim(d->device, &d->pool);
            rc = ensure_staging_cache(d, crop_bytes, &rem);
        }
        if (rc != VK_SUCCESS)
            goto done;
        xfer_buf = d->staging_cache.buffer;
        xfer_offset = 0;
        xfer_row_len = 0;

        uint8_t *dst = d->staging_cache.mapped;
        size_t src_stride = (size_t)row_pixels * 4u;
        size_t sub_stride = (size_t)p->width * 4u;
        if (x == 0u && y == 0u && row_pixels == p->width) {
            memcpy(dst, source, crop_bytes);
        } else {
            for (uint32_t row = 0; row < p->height; ++row)
                memcpy(dst + (size_t)row * sub_stride,
                       source + (size_t)(y + row) * src_stride + (size_t)x * 4u, sub_stride);
        }
    }

    rc = gb_glass_recording_create(&recording, d->physical, &d->raster, &d->blur, p,
                                   d->target_cache.image, d->target_cache.full, rem, false,
                                   &d->pool);
    if (rc != VK_SUCCESS)
        goto done;

    rc = vkResetCommandPool(d->device, d->cmd_pool, 0);
    if (rc != VK_SUCCESS)
        goto done;
    rc = vkResetFences(d->device, 1, &d->fence);
    if (rc != VK_SUCCESS)
        goto done;

    VkCommandBuffer cmd = d->cmd;
    const VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                            .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    rc = vkBeginCommandBuffer(cmd, &begin);
    if (rc != VK_SUCCESS)
        goto done;

    const VkBufferImageCopy2 region = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_IMAGE_COPY_2,
        .bufferOffset = xfer_offset,
        .bufferRowLength = xfer_row_len,
        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .imageExtent = {p->width, p->height, 1},
    };
    image_barrier2(cmd, d->target_cache.image, VK_IMAGE_LAYOUT_UNDEFINED,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_NONE, 0,
                   VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                   VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED);
    const VkCopyBufferToImageInfo2 upload = {
        .sType = VK_STRUCTURE_TYPE_COPY_BUFFER_TO_IMAGE_INFO_2,
        .srcBuffer = xfer_buf,
        .dstImage = d->target_cache.image,
        .dstImageLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .regionCount = 1,
        .pRegions = &region,
    };
    vkCmdCopyBufferToImage2(cmd, &upload);

    VkImageLayout init_layout = gb_glass_recording_initial_layout(recording);
    image_barrier2(cmd, d->target_cache.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, init_layout,
                   VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                   initial_target_stage(init_layout), initial_target_access(init_layout),
                   VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED);

    gb_glass_recording_draw(recording, cmd);

    image_barrier2(cmd, d->target_cache.image, gb_glass_recording_final_layout(recording),
                   VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                   VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_COPY_BIT,
                   VK_ACCESS_2_TRANSFER_READ_BIT, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED);
    const VkCopyImageToBufferInfo2 readback = {
        .sType = VK_STRUCTURE_TYPE_COPY_IMAGE_TO_BUFFER_INFO_2,
        .srcImage = d->target_cache.image,
        .srcImageLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        .dstBuffer = xfer_buf,
        .regionCount = 1,
        .pRegions = &region,
    };
    vkCmdCopyImageToBuffer2(cmd, &readback);

    const VkMemoryBarrier2 mb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
        .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
        .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT,
    };
    const VkDependencyInfo dep = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .memoryBarrierCount = 1,
        .pMemoryBarriers = &mb,
    };
    vkCmdPipelineBarrier2(cmd, &dep);

    rc = vkEndCommandBuffer(cmd);
    if (rc != VK_SUCCESS)
        goto done;

    const VkCommandBufferSubmitInfo cmd_si = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
                                              .commandBuffer = cmd};
    const VkSubmitInfo2 submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
                                  .commandBufferInfoCount = 1,
                                  .pCommandBufferInfos = &cmd_si};
    rc = vkQueueSubmit2(d->queue, 1, &submit, d->fence);
    if (rc != VK_SUCCESS)
        goto done;

    rc = vkWaitForFences(d->device, 1, &d->fence, VK_TRUE, UINT64_MAX);
    if (rc == VK_SUCCESS && !imported) {
        const uint8_t *src = d->staging_cache.mapped;
        size_t dst_stride = (size_t)row_pixels * 4u;
        size_t sub_stride = (size_t)p->width * 4u;
        if (x == 0u && y == 0u && row_pixels == p->width) {
            memcpy(out, src, crop_bytes);
        } else {
            for (uint32_t row = 0; row < p->height; ++row)
                memcpy(out + (size_t)(y + row) * dst_stride + (size_t)x * 4u,
                       src + (size_t)row * sub_stride, sub_stride);
        }
    }

done:
    gb_glass_recording_destroy(&recording);
    if (ext_buf)
        vkDestroyBuffer(d->device, ext_buf, nullptr);
    if (ext_mem)
        vkFreeMemory(d->device, ext_mem, nullptr);
out_err:
    if (rc == VK_ERROR_DEVICE_LOST)
        gb_glass_owned_close(device);
#ifdef GAYBAR_TRACY
    TracyCZoneEnd(tctx_render);
#endif
    return vk_to_errno(rc);
}

int gb_glass_owned_render(struct gb_glass_device **device, const void *program, size_t program_size,
                          const uint8_t *source, uint8_t *out, size_t pixel_bytes, uint64_t budget)
{
    struct gb_glass_plan p;
    int r = gb_glass_plan_open(&p, program, program_size);
    if (r)
        return r;
    size_t pixels, bytes;
    if (!device || !source || !out || ckd_mul(&pixels, (size_t)p.width, p.height) ||
        ckd_mul(&bytes, pixels, 4u) || bytes != pixel_bytes)
        return -EINVAL;
    if (!p.final_count) {
        memmove(out, source, bytes);
        return 0;
    }
    return render_host_impl(device, &p, source, out, bytes, p.width, 0, 0, budget);
}

int gb_glass_owned_render_strided(struct gb_glass_device **device, const void *program,
                                  size_t program_size, uint8_t *base, size_t base_bytes,
                                  uint32_t row_pixels, uint32_t x, uint32_t y, uint64_t budget)
{
    struct gb_glass_plan p;
    int r = gb_glass_plan_open(&p, program, program_size);
    if (r)
        return r;
    size_t end_x, end_y, min_rows_bytes;
    if (!device || !base || ckd_add(&end_x, (size_t)x, p.width) || end_x > row_pixels ||
        ckd_add(&end_y, (size_t)y, p.height) ||
        ckd_mul(&min_rows_bytes, end_y - 1u, (size_t)row_pixels * 4u) ||
        ckd_add(&min_rows_bytes, min_rows_bytes, end_x * 4u) || min_rows_bytes > base_bytes)
        return -EINVAL;
    if (!p.final_count)
        return 0;
    return render_host_impl(device, &p, base, base, base_bytes, row_pixels, x, y, budget);
}

static VkImageAspectFlagBits memory_plane_aspect(uint32_t plane)
{
    switch (plane) {
    case 0:
        return VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT;
    case 1:
        return VK_IMAGE_ASPECT_MEMORY_PLANE_1_BIT_EXT;
    case 2:
        return VK_IMAGE_ASPECT_MEMORY_PLANE_2_BIT_EXT;
    case 3:
        return VK_IMAGE_ASPECT_MEMORY_PLANE_3_BIT_EXT;
    default:
        return 0;
    }
}

static bool modifier_exportable(VkPhysicalDevice physical, VkFormat format, uint64_t modifier,
                                VkImageUsageFlags usage, uint32_t width, uint32_t height)
{
    VkPhysicalDeviceImageDrmFormatModifierInfoEXT mod_info = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT,
        .drmFormatModifier = modifier,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    VkPhysicalDeviceExternalImageFormatInfo ext_info = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO,
        .pNext = &mod_info,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
    };
    VkPhysicalDeviceImageFormatInfo2 fmt_info = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
        .pNext = &ext_info,
        .format = format,
        .type = VK_IMAGE_TYPE_2D,
        .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
        .usage = usage,
    };
    VkExternalImageFormatProperties ext_props = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};
    VkImageFormatProperties2 props2 = {.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2,
                                       .pNext = &ext_props};
    if (vkGetPhysicalDeviceImageFormatProperties2(physical, &fmt_info, &props2) != VK_SUCCESS)
        return false;
    return (ext_props.externalMemoryProperties.externalMemoryFeatures &
            VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT) != 0 &&
           props2.imageFormatProperties.maxExtent.width >= width &&
           props2.imageFormatProperties.maxExtent.height >= height;
}

int gb_glass_owned_render_dmabuf(struct gb_glass_device **device, const void *program,
                                 size_t program_size, const uint8_t *pixels, uint32_t full_w,
                                 uint32_t full_h, uint32_t x, uint32_t y, uint64_t budget,
                                 const struct gb_gpu_offer *offer, int *dmabuf_fd_out,
                                 struct gb_glass_dmabuf_info *info_out)
{
    if (!device || !pixels || !offer || !dmabuf_fd_out || !info_out || !full_w || !full_h)
        return -EINVAL;
    *dmabuf_fd_out = -1;
    *info_out = (struct gb_glass_dmabuf_info){};

    struct gb_glass_plan p = {};
    bool has_plan = program != nullptr && program_size > 0;
    if (has_plan) {
        int r = gb_glass_plan_open(&p, program, program_size);
        if (r)
            return r;
        size_t ex, ey;
        if (ckd_add(&ex, (size_t)x, p.width) || ex > full_w || ckd_add(&ey, (size_t)y, p.height) ||
            ey > full_h)
            return -EINVAL;
    }

    size_t full_pixels, full_bytes;
    if (ckd_mul(&full_pixels, (size_t)full_w, full_h) || ckd_mul(&full_bytes, full_pixels, 4u) ||
        full_bytes > budget)
        return -ENOSPC;

    dev_t pref_dev = 0;
    bool have_pref = false;
    size_t tranche_count = gb_gpu_offer_tranches(offer);
    for (size_t t = 0; t < tranche_count; ++t) {
        const struct gb_gpu_tranche *tr = gb_gpu_offer_tranche(offer, t);
        if (tr && (tr->flags & GB_GPU_SAMPLING)) {
            pref_dev = tr->target;
            have_pref = true;
            break;
        }
    }
    if (!have_pref)
        return -EOPNOTSUPP;

    int dev_rc = ensure_device(device, true, pref_dev);
    if (dev_rc)
        return dev_rc;
    struct gb_glass_device *d = *device;
    if (!d->has_dmabuf_export)
        return -EOPNOTSUPP;

    VkDrmFormatModifierPropertiesListEXT mod_list = {
        .sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT};
    VkFormatProperties2 fp2 = {.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, .pNext = &mod_list};
    vkGetPhysicalDeviceFormatProperties2(d->physical, d->raster.format, &fp2);
    if (!mod_list.drmFormatModifierCount)
        return -EOPNOTSUPP;

    VkDrmFormatModifierPropertiesEXT *vk_mods =
        calloc(mod_list.drmFormatModifierCount, sizeof(*vk_mods));
    if (!vk_mods)
        return -ENOMEM;
    mod_list.pDrmFormatModifierProperties = vk_mods;
    vkGetPhysicalDeviceFormatProperties2(d->physical, d->raster.format, &fp2);

    uint64_t chosen_mods[64];
    uint32_t chosen_count = 0;
    dev_t sampler_dev = 0;
    bool full_frame = has_plan && p.final_count > 0 && x == 0u && y == 0u && p.width == full_w &&
                      p.height == full_h;
    bool can_direct_render = full_frame;

    const VkImageUsageFlags base_usage =
        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    const VkImageUsageFlags direct_usage =
        base_usage | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;

    for (size_t t = 0; t < tranche_count && !chosen_count; ++t) {
        const struct gb_gpu_tranche *tr = gb_gpu_offer_tranche(offer, t);
        if (!tr || !(tr->flags & GB_GPU_SAMPLING))
            continue;
        bool matches_dev = (d->has_render_dev && tr->target == d->render_dev) ||
                           (d->has_primary_dev && tr->target == d->primary_dev);
        if (!matches_dev)
            continue;
        size_t pair_n = 0;
        const struct gb_gpu_pair *pairs = gb_gpu_offer_pairs(offer, t, &pair_n);
        for (size_t k = 0; k < pair_n && chosen_count < 64u; ++k) {
            if (pairs[k].format != DRM_FOURCC_ARGB8888)
                continue;
            uint64_t mod = gb_gpu_modifier(pairs[k]);
            if (mod == DRM_MOD_INVALID)
                continue;
            for (uint32_t m = 0; m < mod_list.drmFormatModifierCount; ++m) {
                if (vk_mods[m].drmFormatModifier != mod)
                    continue;
                uint32_t pc = vk_mods[m].drmFormatModifierPlaneCount;
                VkFormatFeatureFlags feat = vk_mods[m].drmFormatModifierTilingFeatures;
                const VkFormatFeatureFlags req_feat =
                    VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
                if (pc < 1u || pc > 4u || (feat & req_feat) != req_feat)
                    break;
                if (!modifier_exportable(d->physical, d->raster.format, mod, base_usage, full_w,
                                         full_h))
                    break;
                const VkFormatFeatureFlags direct_feat =
                    VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
                    VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT;
                bool mod_direct = full_frame && pc == 1u && (feat & direct_feat) == direct_feat &&
                                  modifier_exportable(d->physical, d->raster.format, mod,
                                                      direct_usage, full_w, full_h);
                if (!mod_direct)
                    can_direct_render = false;
                chosen_mods[chosen_count++] = mod;
                sampler_dev = tr->target;
                break;
            }
        }
    }
    free(vk_mods);
    if (!chosen_count)
        return -EOPNOTSUPP;

#ifdef GAYBAR_TRACY
    TracyCZoneN(tctx_dmabuf, "gb_glass_owned_render_dmabuf", true);
#endif
    uint64_t rem = budget;
    VkResult rc = VK_SUCCESS;
    if (has_plan && p.final_count > 0) {
        rc = gb_glass_device_prepare(d, &p);
        if (rc != VK_SUCCESS)
            goto out_err;
    }

    VkImage dmabuf_im = VK_NULL_HANDLE;
    VkImageView dmabuf_view = VK_NULL_HANDLE;
    VkDeviceMemory dmabuf_mem = VK_NULL_HANDLE;
    struct gb_glass_recording *recording = nullptr;
    int dmabuf_fd = -1;

    const VkImageDrmFormatModifierListCreateInfoEXT mod_ci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT,
        .drmFormatModifierCount = chosen_count,
        .pDrmFormatModifiers = chosen_mods,
    };
    const VkExternalMemoryImageCreateInfo ext_ci = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
        .pNext = &mod_ci,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
    };
    const VkImageCreateInfo ii = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = &ext_ci,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = d->raster.format,
        .extent = {full_w, full_h, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
        .usage = can_direct_render ? direct_usage : base_usage,
    };
    rc = vkCreateImage(d->device, &ii, nullptr, &dmabuf_im);
    if (rc != VK_SUCCESS)
        goto done;

    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(d->device, dmabuf_im, &req);
    if (req.size > rem) {
        gb_glass_pool_trim(d->device, &d->pool);
        destroy_staging_slot(d->device, &d->staging_cache);
        if (!can_direct_render)
            destroy_target_slot(d->device, &d->target_cache);
    }
    if (req.size > rem) {
        rc = VK_ERROR_OUT_OF_DEVICE_MEMORY;
        goto done;
    }
    uint32_t mem_type = 0;
    rc = select_memory_type(&d->mem_props, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, &mem_type);
    if (rc != VK_SUCCESS)
        goto done;

    const VkMemoryDedicatedAllocateInfo ded_ai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .image = dmabuf_im};
    const VkExportMemoryAllocateInfo exp_ai = {
        .sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO,
        .pNext = &ded_ai,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
    };
    const VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                     .pNext = &exp_ai,
                                     .allocationSize = req.size,
                                     .memoryTypeIndex = mem_type};
    rc = vkAllocateMemory(d->device, &ai, nullptr, &dmabuf_mem);
    if (rc != VK_SUCCESS)
        goto done;
    rem -= req.size;
    rc = vkBindImageMemory(d->device, dmabuf_im, dmabuf_mem, 0);
    if (rc != VK_SUCCESS)
        goto done;

    rc = ensure_staging_cache(d, full_bytes, &rem);
    if (rc != VK_SUCCESS)
        goto done;
    memcpy(d->staging_cache.mapped, pixels, full_bytes);

    bool run_glass = has_plan && p.final_count > 0;
    if (run_glass) {
        if (can_direct_render) {
            const VkImageViewCreateInfo vi = {
                .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                .image = dmabuf_im,
                .viewType = VK_IMAGE_VIEW_TYPE_2D,
                .format = d->raster.format,
                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
            };
            rc = vkCreateImageView(d->device, &vi, nullptr, &dmabuf_view);
            if (rc != VK_SUCCESS)
                goto done;
            rc = gb_glass_recording_create(&recording, d->physical, &d->raster, &d->blur, &p,
                                           dmabuf_im, dmabuf_view, rem, false, &d->pool);
        } else {
            rc = ensure_target_cache(d, p.width, p.height, &rem);
            if (rc == VK_SUCCESS)
                rc = gb_glass_recording_create(&recording, d->physical, &d->raster, &d->blur, &p,
                                               d->target_cache.image, d->target_cache.full, rem,
                                               false, &d->pool);
        }
        if (rc != VK_SUCCESS)
            goto done;
    }

    rc = vkResetCommandPool(d->device, d->cmd_pool, 0);
    if (rc == VK_SUCCESS)
        rc = vkResetFences(d->device, 1, &d->fence);
    if (rc != VK_SUCCESS)
        goto done;

    VkCommandBuffer cmd = d->cmd;
    const VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                            .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    rc = vkBeginCommandBuffer(cmd, &begin);
    if (rc != VK_SUCCESS)
        goto done;

    image_barrier2(cmd, dmabuf_im, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   VK_PIPELINE_STAGE_2_NONE, 0, VK_PIPELINE_STAGE_2_COPY_BIT,
                   VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_QUEUE_FAMILY_IGNORED,
                   VK_QUEUE_FAMILY_IGNORED);
    const VkBufferImageCopy2 full_region = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_IMAGE_COPY_2,
        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .imageExtent = {full_w, full_h, 1},
    };
    const VkCopyBufferToImageInfo2 upload_full = {
        .sType = VK_STRUCTURE_TYPE_COPY_BUFFER_TO_IMAGE_INFO_2,
        .srcBuffer = d->staging_cache.buffer,
        .dstImage = dmabuf_im,
        .dstImageLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .regionCount = 1,
        .pRegions = &full_region,
    };
    vkCmdCopyBufferToImage2(cmd, &upload_full);

    VkImageLayout dmabuf_pre_release = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    VkPipelineStageFlags2 release_stage = VK_PIPELINE_STAGE_2_COPY_BIT;
    VkAccessFlags2 release_access = VK_ACCESS_2_TRANSFER_WRITE_BIT;

    if (run_glass && can_direct_render) {
        VkImageLayout init_layout = gb_glass_recording_initial_layout(recording);
        image_barrier2(cmd, dmabuf_im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, init_layout,
                       VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                       initial_target_stage(init_layout), initial_target_access(init_layout),
                       VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED);
        gb_glass_recording_draw(recording, cmd);
        dmabuf_pre_release = gb_glass_recording_final_layout(recording);
        release_stage = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        release_access = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
    } else if (run_glass) {
        image_barrier2(cmd, d->target_cache.image, VK_IMAGE_LAYOUT_UNDEFINED,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_NONE, 0,
                       VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                       VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED);
        const VkBufferImageCopy2 crop_region = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_IMAGE_COPY_2,
            .bufferOffset = ((VkDeviceSize)y * full_w + x) * 4u,
            .bufferRowLength = full_w,
            .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
            .imageExtent = {p.width, p.height, 1},
        };
        const VkCopyBufferToImageInfo2 upload_crop = {
            .sType = VK_STRUCTURE_TYPE_COPY_BUFFER_TO_IMAGE_INFO_2,
            .srcBuffer = d->staging_cache.buffer,
            .dstImage = d->target_cache.image,
            .dstImageLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .regionCount = 1,
            .pRegions = &crop_region,
        };
        vkCmdCopyBufferToImage2(cmd, &upload_crop);

        VkImageLayout init_layout = gb_glass_recording_initial_layout(recording);
        image_barrier2(cmd, d->target_cache.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       init_layout, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                       initial_target_stage(init_layout), initial_target_access(init_layout),
                       VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED);
        gb_glass_recording_draw(recording, cmd);

        const VkImageMemoryBarrier2 copy_barriers[2] = {
            {
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                .srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                .srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT,
                .oldLayout = gb_glass_recording_final_layout(recording),
                .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = d->target_cache.image,
                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
            },
            {
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                .dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = dmabuf_im,
                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
            },
        };
        const VkDependencyInfo copy_dep = {
            .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
            .imageMemoryBarrierCount = 2,
            .pImageMemoryBarriers = copy_barriers,
        };
        vkCmdPipelineBarrier2(cmd, &copy_dep);

        const VkImageCopy2 blit_back = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_COPY_2,
            .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
            .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
            .dstOffset = {(int32_t)x, (int32_t)y, 0},
            .extent = {p.width, p.height, 1},
        };
        const VkCopyImageInfo2 copy_info = {
            .sType = VK_STRUCTURE_TYPE_COPY_IMAGE_INFO_2,
            .srcImage = d->target_cache.image,
            .srcImageLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            .dstImage = dmabuf_im,
            .dstImageLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .regionCount = 1,
            .pRegions = &blit_back,
        };
        vkCmdCopyImage2(cmd, &copy_info);
    }

    image_barrier2(cmd, dmabuf_im, dmabuf_pre_release, VK_IMAGE_LAYOUT_GENERAL, release_stage,
                   release_access, VK_PIPELINE_STAGE_2_NONE, 0, d->family,
                   VK_QUEUE_FAMILY_FOREIGN_EXT);

    rc = vkEndCommandBuffer(cmd);
    if (rc != VK_SUCCESS)
        goto done;

    const VkCommandBufferSubmitInfo cmd_si = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
                                              .commandBuffer = cmd};
    const VkSemaphoreSubmitInfo sig_si = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
        .semaphore = d->export_sem,
        .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
    };
    const VkSubmitInfo2 submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
                                  .commandBufferInfoCount = 1,
                                  .pCommandBufferInfos = &cmd_si,
                                  .signalSemaphoreInfoCount = 1,
                                  .pSignalSemaphoreInfos = &sig_si};
    rc = vkQueueSubmit2(d->queue, 1, &submit, d->fence);
    if (rc != VK_SUCCESS)
        goto done;

    int sync_fd = -1;
    const VkSemaphoreGetFdInfoKHR sem_fd_info = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR,
        .semaphore = d->export_sem,
        .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
    };
    if (d->get_semaphore_fd(d->device, &sem_fd_info, &sync_fd) != VK_SUCCESS)
        sync_fd = -1;

    const VkMemoryGetFdInfoKHR mem_fd_info = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR,
        .memory = dmabuf_mem,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
    };
    rc = d->get_memory_fd(d->device, &mem_fd_info, &dmabuf_fd);
    if (sync_fd >= 0) {
        if (rc == VK_SUCCESS && dmabuf_fd >= 0) {
            struct dma_buf_import_sync_file imp = {.flags = DMA_BUF_SYNC_WRITE, .fd = sync_fd};
            (void)ioctl(dmabuf_fd, DMA_BUF_IOCTL_IMPORT_SYNC_FILE, &imp);
        }
        close(sync_fd);
    }
    VkResult wait_rc = vkWaitForFences(d->device, 1, &d->fence, VK_TRUE, UINT64_MAX);
    if (rc == VK_SUCCESS)
        rc = wait_rc;
    if (rc != VK_SUCCESS)
        goto done;

    VkImageDrmFormatModifierPropertiesEXT mod_props = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_PROPERTIES_EXT};
    rc = d->get_image_modifier_props(d->device, dmabuf_im, &mod_props);
    if (rc != VK_SUCCESS)
        goto done;

    VkDrmFormatModifierPropertiesListEXT query_list = {
        .sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT};
    VkFormatProperties2 qfp2 = {.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2,
                                .pNext = &query_list};
    vkGetPhysicalDeviceFormatProperties2(d->physical, d->raster.format, &qfp2);
    uint32_t plane_count = 1;
    if (query_list.drmFormatModifierCount) {
        VkDrmFormatModifierPropertiesEXT *qmods =
            calloc(query_list.drmFormatModifierCount, sizeof(*qmods));
        if (qmods) {
            query_list.pDrmFormatModifierProperties = qmods;
            vkGetPhysicalDeviceFormatProperties2(d->physical, d->raster.format, &qfp2);
            for (uint32_t m = 0; m < query_list.drmFormatModifierCount; ++m) {
                if (qmods[m].drmFormatModifier == mod_props.drmFormatModifier) {
                    plane_count = qmods[m].drmFormatModifierPlaneCount;
                    break;
                }
            }
            free(qmods);
        }
    }
    if (plane_count < 1u || plane_count > 4u) {
        rc = VK_ERROR_FORMAT_NOT_SUPPORTED;
        goto done;
    }

    struct gb_glass_dmabuf_info info = {
        .sampler_dev = (uint64_t)sampler_dev,
        .modifier = mod_props.drmFormatModifier,
        .format = DRM_FOURCC_ARGB8888,
        .plane_count = plane_count,
    };
    for (uint32_t pl = 0; pl < plane_count; ++pl) {
        const VkImageSubresource sub = {.aspectMask = memory_plane_aspect(pl)};
        VkSubresourceLayout layout = {};
        vkGetImageSubresourceLayout(d->device, dmabuf_im, &sub, &layout);
        if (layout.offset > UINT32_MAX || layout.rowPitch > UINT32_MAX) {
            rc = VK_ERROR_FORMAT_NOT_SUPPORTED;
            goto done;
        }
        info.planes[pl].offset = (uint32_t)layout.offset;
        info.planes[pl].stride = (uint32_t)layout.rowPitch;
    }

    *dmabuf_fd_out = dmabuf_fd;
    *info_out = info;
    dmabuf_fd = -1;

done:
    if (dmabuf_fd >= 0)
        close(dmabuf_fd);
    gb_glass_recording_destroy(&recording);
    if (dmabuf_view)
        vkDestroyImageView(d->device, dmabuf_view, nullptr);
    if (dmabuf_im)
        vkDestroyImage(d->device, dmabuf_im, nullptr);
    if (dmabuf_mem)
        vkFreeMemory(d->device, dmabuf_mem, nullptr);
out_err:
    if (rc == VK_ERROR_DEVICE_LOST)
        gb_glass_owned_close(device);
#ifdef GAYBAR_TRACY
    TracyCZoneEnd(tctx_dmabuf);
#endif
    return vk_to_errno(rc);
}

int gb_glass_owned_pool(struct gb_glass_device **device, const void *program, size_t program_size,
                        const uint8_t *backdrop, size_t bytes, uint64_t budget)
{
    if (!bytes || bytes > INT32_MAX || bytes > budget)
        return -ENOSPC;
    int fd = memfd_create("gaybar-owned-glass", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
    if (fd < 0)
        return -errno;
    int r;
    if (ftruncate(fd, (off_t)bytes) < 0 ||
        fcntl(fd, F_ADD_SEALS, F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL) < 0) {
        r = -errno;
    } else {
        /* wl_shm implementations map pools shared, read/write. The producer
         * releases its only writable mapping before transferring the pool. */
        void *out = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (out == MAP_FAILED)
            r = -errno;
        else {
            r = gb_glass_owned_render(device, program, program_size, backdrop, out, bytes, budget);
            munmap(out, bytes);
        }
    }
    if (!r)
        return fd;
    close(fd);
    return r;
}

void gb_glass_owned_close(struct gb_glass_device **device)
{
    if (device && *device) {
        gb_glass_device_close(*device);
        free(*device);
        *device = nullptr;
    }
}
