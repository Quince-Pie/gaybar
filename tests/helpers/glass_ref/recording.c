#include "recording.h"
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>

struct gb_glass_recording {
    const struct gb_glass_raster *r;
    const struct gb_glass_blur_device *blur;
    struct gb_glass_pool *pool;
    VkImage target_image;
    VkImageView target_view;
    VkExtent2D target, capture_size, capture_extent, sdf_size, sdf_extent;
    struct gb_glass_pyramid pyramid;
    struct gb_glass_surface_image capture, mips, distance, highlight;
    struct gb_glass_arena_slot arena;
    VkDeviceSize bytes;
    uint32_t cap_n, sdf_n, key_n, final_n;
    struct gb_glass_mesh meshes[];
};

static void release_surface_image(VkDevice dev, struct gb_glass_surface_image *t)
{
    for (unsigned i = 0; i < 16; ++i)
        if (t->level[i] && t->level[i] != t->full)
            vkDestroyImageView(dev, t->level[i], nullptr);
    if (t->full)
        vkDestroyImageView(dev, t->full, nullptr);
    if (t->image)
        vkDestroyImage(dev, t->image, nullptr);
    if (t->memory)
        vkFreeMemory(dev, t->memory, nullptr);
    *t = (struct gb_glass_surface_image){};
}

static void release_arena_slot(VkDevice dev, struct gb_glass_arena_slot *a)
{
    if (a->mapped && a->memory)
        vkUnmapMemory(dev, a->memory);
    if (a->buffer)
        vkDestroyBuffer(dev, a->buffer, nullptr);
    if (a->memory)
        vkFreeMemory(dev, a->memory, nullptr);
    *a = (struct gb_glass_arena_slot){};
}

void gb_glass_pool_trim(VkDevice dev, struct gb_glass_pool *pool)
{
    if (!dev || !pool)
        return;
    release_surface_image(dev, &pool->distance);
    release_surface_image(dev, &pool->highlight);
    release_surface_image(dev, &pool->mips);
    release_surface_image(dev, &pool->capture);
    release_arena_slot(dev, &pool->arena);
}

static VkResult allocate_mem(VkDevice dev, struct gb_glass_recording *s,
                             const VkPhysicalDeviceMemoryProperties *props,
                             VkMemoryRequirements req, VkMemoryPropertyFlags need,
                             VkMemoryPropertyFlags prefer, bool avoid_host_visible,
                             VkImage dedicated_image, VkDeviceSize budget, VkDeviceMemory *out)
{
    if (req.size > budget - s->bytes)
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    int match = -1;
    int best_score = -1;
    for (uint32_t i = 0; i < props->memoryTypeCount; ++i) {
        VkMemoryPropertyFlags f = props->memoryTypes[i].propertyFlags;
        if (!(req.memoryTypeBits & (1u << i)) || (f & need) != need)
            continue;
        int score = 0;
        if ((f & prefer) == prefer)
            score += 4;
        if (avoid_host_visible && !(f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT))
            score += 2;
        if (!(f & VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT))
            score += 1;
        if (score > best_score) {
            best_score = score;
            match = (int)i;
        }
    }
    if (match < 0)
        return VK_ERROR_FEATURE_NOT_PRESENT;
    const VkMemoryDedicatedAllocateInfo ded = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .image = dedicated_image};
    const VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                     .pNext =
                                         (dedicated_image && req.size >= 65536u) ? &ded : nullptr,
                                     .allocationSize = req.size,
                                     .memoryTypeIndex = (uint32_t)match};
    VkResult rc = vkAllocateMemory(dev, &ai, nullptr, out);
    if (rc == VK_SUCCESS)
        s->bytes += req.size;
    return rc;
}

static VkResult acquire_texture(struct gb_glass_recording *s,
                                const VkPhysicalDeviceMemoryProperties *props, VkExtent2D size,
                                uint32_t levels, VkFormat fmt, VkImageUsageFlags usage,
                                VkDeviceSize budget, struct gb_glass_surface_image *pooled_slot,
                                struct gb_glass_surface_image *out)
{
    VkDevice dev = s->r->device;
    if (pooled_slot && pooled_slot->image) {
        if (pooled_slot->size.width == size.width && pooled_slot->size.height == size.height &&
            pooled_slot->levels == levels && pooled_slot->format == fmt &&
            pooled_slot->usage == usage && pooled_slot->alloc_bytes <= budget - s->bytes) {
            s->bytes += pooled_slot->alloc_bytes;
            *out = *pooled_slot;
            return VK_SUCCESS;
        }
        release_surface_image(dev, pooled_slot);
    }

    struct gb_glass_surface_image t = {
        .size = size, .levels = levels, .format = fmt, .usage = usage};
    const VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                                  .imageType = VK_IMAGE_TYPE_2D,
                                  .format = fmt,
                                  .extent = {size.width, size.height, 1},
                                  .mipLevels = levels,
                                  .arrayLayers = 1,
                                  .samples = VK_SAMPLE_COUNT_1_BIT,
                                  .tiling = VK_IMAGE_TILING_OPTIMAL,
                                  .usage = usage,
                                  .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    VkResult rc = vkCreateImage(dev, &ci, nullptr, &t.image);
    if (rc != VK_SUCCESS)
        return rc;
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(dev, t.image, &req);
    t.alloc_bytes = req.size;
    rc = allocate_mem(dev, s, props, req, 0, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, true, t.image,
                      budget, &t.memory);
    if (rc != VK_SUCCESS) {
        release_surface_image(dev, &t);
        return rc;
    }
    rc = vkBindImageMemory(dev, t.image, t.memory, 0);
    if (rc != VK_SUCCESS) {
        release_surface_image(dev, &t);
        return rc;
    }
    VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                                .image = t.image,
                                .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                .format = fmt,
                                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, levels, 0, 1}};
    rc = vkCreateImageView(dev, &vi, nullptr, &t.full);
    if (rc == VK_SUCCESS) {
        if (levels == 1) {
            t.level[0] = t.full;
        } else {
            vi.subresourceRange.levelCount = 1;
            for (uint32_t i = 0; i < levels && rc == VK_SUCCESS; ++i) {
                vi.subresourceRange.baseMipLevel = i;
                rc = vkCreateImageView(dev, &vi, nullptr, t.level + i);
            }
        }
    }
    if (rc != VK_SUCCESS) {
        release_surface_image(dev, &t);
        return rc;
    }
    if (pooled_slot)
        *pooled_slot = t;
    *out = t;
    return VK_SUCCESS;
}

static VkResult acquire_arena(struct gb_glass_recording *s,
                              const VkPhysicalDeviceMemoryProperties *props, const void *src,
                              VkDeviceSize arena_size, VkDeviceSize budget,
                              struct gb_glass_arena_slot *pooled_slot,
                              struct gb_glass_arena_slot *out)
{
    VkDevice dev = s->r->device;
    if (pooled_slot && pooled_slot->buffer) {
        if (pooled_slot->capacity >= arena_size && pooled_slot->alloc_bytes <= budget - s->bytes) {
            s->bytes += pooled_slot->alloc_bytes;
            memcpy(pooled_slot->mapped, src, arena_size);
            *out = *pooled_slot;
            return VK_SUCCESS;
        }
        release_arena_slot(dev, pooled_slot);
    }

    VkDeviceSize cap = arena_size;
    if (pooled_slot && cap < 65536u && 65536u <= budget - s->bytes)
        cap = 65536u;
    struct gb_glass_arena_slot a = {.capacity = cap};
    const VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                   .size = cap,
                                   .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                                            VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                            VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT};
    VkResult rc = vkCreateBuffer(dev, &bi, nullptr, &a.buffer);
    if (rc != VK_SUCCESS)
        return rc;
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(dev, a.buffer, &req);
    a.alloc_bytes = req.size;
    rc =
        allocate_mem(dev, s, props, req,
                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                     VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, false, VK_NULL_HANDLE, budget, &a.memory);
    if (rc != VK_SUCCESS) {
        release_arena_slot(dev, &a);
        return rc;
    }
    rc = vkBindBufferMemory(dev, a.buffer, a.memory, 0);
    if (rc != VK_SUCCESS) {
        release_arena_slot(dev, &a);
        return rc;
    }
    rc = vkMapMemory(dev, a.memory, 0, cap, 0, &a.mapped);
    if (rc != VK_SUCCESS) {
        release_arena_slot(dev, &a);
        return rc;
    }
    memcpy(a.mapped, src, arena_size);
    if (!pooled_slot) {
        vkUnmapMemory(dev, a.memory);
        a.mapped = nullptr;
    } else {
        *pooled_slot = a;
    }
    *out = a;
    return VK_SUCCESS;
}

static VkRect2D clip_scissor(const uint32_t sc[4], VkExtent2D limit)
{
    uint32_t x0 = sc[0] < limit.width ? sc[0] : limit.width;
    uint32_t y0 = sc[1] < limit.height ? sc[1] : limit.height;
    uint32_t max_w = limit.width - x0;
    uint32_t max_h = limit.height - y0;
    uint32_t w = sc[2] < max_w ? sc[2] : max_w;
    uint32_t h = sc[3] < max_h ? sc[3] : max_h;
    return (VkRect2D){{(int32_t)x0, (int32_t)y0}, {w, h}};
}

void gb_glass_recording_destroy(struct gb_glass_recording **handle)
{
    if (!handle || !*handle)
        return;
    struct gb_glass_recording *s = *handle;
    if (!s->pool) {
        VkDevice dev = s->r->device;
        release_arena_slot(dev, &s->arena);
        release_surface_image(dev, &s->distance);
        release_surface_image(dev, &s->highlight);
        release_surface_image(dev, &s->mips);
        release_surface_image(dev, &s->capture);
    }
    free(s);
    *handle = nullptr;
}

VkResult gb_glass_recording_create(struct gb_glass_recording **out, VkPhysicalDevice physical,
                                   const struct gb_glass_raster *r,
                                   const struct gb_glass_blur_device *blur,
                                   const struct gb_glass_plan *p, VkImage target_image,
                                   VkImageView target_view, VkDeviceSize budget, bool inspect,
                                   struct gb_glass_pool *pool)
{
    if (!out || *out || !p || !r || !target_image || !target_view ||
        (p->final_count && !p->arena_size) || (p->pyramid.levels && !blur))
        return VK_ERROR_INITIALIZATION_FAILED;
    uint32_t n = p->capture_count + p->final_count + p->sdf_count + p->key_count;
    size_t bytes;
    if (n > (UINT32_MAX - 16) / 5 || ckd_mul(&bytes, (size_t)n, sizeof(struct gb_glass_mesh)) ||
        ckd_add(&bytes, bytes, sizeof(struct gb_glass_recording)) || bytes > budget)
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    struct gb_glass_recording *s = calloc(1, bytes);
    if (!s)
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    s->bytes = bytes;
    s->r = r;
    s->blur = blur;
    s->pool = pool;
    s->target_image = target_image;
    s->target_view = target_view;
    s->target = (VkExtent2D){p->width, p->height};
    s->capture_size = (VkExtent2D){p->capture_width, p->capture_height};
    s->capture_extent = p->capture_extent;
    s->cap_n = p->capture_count;
    if (!p->final_count) {
        *out = s;
        return VK_SUCCESS;
    }
    s->final_n = p->final_count;
    s->sdf_n = p->sdf_count;
    s->key_n = p->key_count;
    s->sdf_size = p->sdf_size;
    s->sdf_extent = p->sdf_extent;
    s->pyramid = p->pyramid;

    VkPhysicalDeviceMemoryProperties props;
    vkGetPhysicalDeviceMemoryProperties(physical, &props);
    VkResult rc = VK_SUCCESS;
    if (s->cap_n) {
        rc = acquire_texture(s, &props, s->capture_size, 1, r->format,
                             VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                 (inspect ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0),
                             budget, pool ? &pool->capture : nullptr, &s->capture);
        if (rc != VK_SUCCESS)
            goto done;
    }
    if (s->pyramid.levels) {
        rc = acquire_texture(s, &props, (VkExtent2D){s->pyramid.width, s->pyramid.height},
                             s->pyramid.levels, VK_FORMAT_R8G8B8A8_UNORM,
                             VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT, budget,
                             pool ? &pool->mips : nullptr, &s->mips);
        if (rc != VK_SUCCESS)
            goto done;
    }
    const VkImageUsageFlags distance_usage =
        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT |
        VK_IMAGE_USAGE_SAMPLED_BIT | (inspect ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0);
    if (p->sdf_count) {
        rc =
            acquire_texture(s, &props, p->sdf_size, 1, VK_FORMAT_R16G16B16A16_SFLOAT,
                            distance_usage, budget, pool ? &pool->distance : nullptr, &s->distance);
        if (rc != VK_SUCCESS)
            goto done;
    }
    if (p->key_count) {
        rc = acquire_texture(s, &props, s->target, 1, VK_FORMAT_R16G16B16A16_SFLOAT, distance_usage,
                             budget, pool ? &pool->highlight : nullptr, &s->highlight);
        if (rc != VK_SUCCESS)
            goto done;
    }
    rc = acquire_arena(s, &props, p->arena, p->arena_size, budget, pool ? &pool->arena : nullptr,
                       &s->arena);
    if (rc != VK_SUCCESS)
        goto done;

    const uint32_t levels = s->pyramid.levels;
    for (uint32_t i = 0; i < n; ++i) {
        struct gb_glass_record v;
        gb_glass_plan_record(p, i, &v);
        if (!r->pipes[v.shader]) {
            rc = VK_ERROR_FEATURE_NOT_PRESENT;
            break;
        }
        bool cap = i < s->cap_n;
        bool in_sdf = i >= s->cap_n && i < s->cap_n + s->sdf_n;
        bool in_key = i >= s->cap_n + s->sdf_n && i < s->cap_n + s->sdf_n + s->key_n;
        uint32_t min_aux = cap ? 16u : 8u;
        if (v.uniforms[0][1] < 64u || v.uniforms[0][0] > p->arena_size - 64u ||
            v.uniforms[1][1] < 32u || v.uniforms[1][0] > p->arena_size - 32u ||
            v.uniforms[3][1] < min_aux || v.uniforms[3][0] > p->arena_size - min_aux ||
            v.uniforms[4][1] < 2u || v.uniforms[4][0] > p->arena_size - 2u) {
            rc = VK_ERROR_INITIALIZATION_FAILED;
            break;
        }
        struct gb_glass_mesh *m = s->meshes + i;
        m->index_count = v.count;
        m->shader = v.shader;
        m->vertices = v.vertices[0];
        m->indices = v.indices[0];
        m->viewport = (VkViewport){
            v.viewport[0], v.viewport[1] + v.viewport[3], v.viewport[2], -v.viewport[3], 0, 1};
        VkExtent2D clip_lim = cap ? s->capture_extent : in_sdf ? s->sdf_extent : s->target;
        m->scissor = clip_scissor(v.scissor, clip_lim);
        m->frag_ubo = (struct gb_glass_uniform){v.uniforms[2][0], v.uniforms[2][1]};

        memcpy(m->push.mvp, p->arena + v.uniforms[0][0], 64);
        memcpy(m->push.texmat, p->arena + v.uniforms[1][0], 32);
        uint32_t copy_aux = v.uniforms[3][1] >= 16u ? 16u : 8u;
        memcpy(m->push.aux, p->arena + v.uniforms[3][0], copy_aux);
        memcpy(&m->push.edr_scale, p->arena + v.uniforms[4][0], 2);

        VkImageView local = target_view, second = VK_NULL_HANDLE;
        if (in_sdf)
            local = s->distance.full;
        if (in_key)
            local = s->highlight.full;
        if (v.shader == GB_GLASS_TEXTURE || v.shader == GB_GLASS_TEXTURE_NO_BLEED)
            second = s->distance.full;
        if (v.shader == GB_GLASS_KEY_FROM_MAP)
            second = s->highlight.full;
        m->sampled = cap ? target_view : levels ? s->mips.full : s->capture.full;
        m->second = second;
        m->destination = gb_glass_local_read_shader(v.shader) ? local : VK_NULL_HANDLE;
        m->sampler = cap ? r->backdrop_sampler : levels ? r->pyramid_sampler : r->linear_sampler;
    }
done:
    if (rc != VK_SUCCESS)
        gb_glass_recording_destroy(&s);
    else
        *out = s;
    return rc;
}

VkDeviceSize gb_glass_recording_bytes(const struct gb_glass_recording *s)
{
    return s->bytes;
}

VkImageLayout gb_glass_recording_initial_layout(const struct gb_glass_recording *s)
{
    return (s && s->cap_n) ? VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL
                           : VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ;
}

VkImageLayout gb_glass_recording_final_layout(const struct gb_glass_recording *s)
{
    return (s && s->final_n) ? VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ
                             : gb_glass_recording_initial_layout(s);
}

VkImage gb_glass_recording_image(const struct gb_glass_recording *s, enum gb_glass_plane plane)
{
    switch (plane) {
    case GB_GLASS_CAPTURE_IMAGE:
        return s->capture.image;
    case GB_GLASS_DISTANCE_IMAGE:
        return s->distance.image;
    case GB_GLASS_HIGHLIGHT_IMAGE:
        return s->highlight.image;
    }
    return VK_NULL_HANDLE;
}

static void image_barrier2(VkCommandBuffer cmd, VkImage image, uint32_t levels, VkImageLayout old,
                           VkImageLayout next, VkPipelineStageFlags2 src_stage,
                           VkAccessFlags2 src_access, VkPipelineStageFlags2 dst_stage,
                           VkAccessFlags2 dst_access)
{
    const VkImageMemoryBarrier2 b = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
        .srcStageMask = src_stage,
        .srcAccessMask = src_access,
        .dstStageMask = dst_stage,
        .dstAccessMask = dst_access,
        .oldLayout = old,
        .newLayout = next,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, levels, 0, 1}};
    const VkDependencyInfo dep = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
                                  .imageMemoryBarrierCount = 1,
                                  .pImageMemoryBarriers = &b};
    vkCmdPipelineBarrier2(cmd, &dep);
}

void gb_glass_recording_draw(const struct gb_glass_recording *s, VkCommandBuffer cmd)
{
    if (!s->final_n)
        return;
    if (s->cap_n) {
        image_barrier2(cmd, s->capture.image, 1, VK_IMAGE_LAYOUT_UNDEFINED,
                       VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_NONE, 0,
                       VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                       VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        gb_glass_draw(s->r, cmd, s->capture.image, s->capture.full, s->capture_size,
                      GB_GLASS_CAPTURE_PASS, s->arena.buffer, s->meshes, s->cap_n);
        image_barrier2(
            cmd, s->capture.image, 1, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        if (s->pyramid.levels) {
            image_barrier2(cmd, s->mips.image, s->pyramid.levels, VK_IMAGE_LAYOUT_UNDEFINED,
                           VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_NONE, 0,
                           VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                           VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
            gb_glass_blur_record(s->blur, cmd, s->mips.image, &s->pyramid, s->capture.full,
                                 VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL, s->mips.level);
            image_barrier2(
                cmd, s->mips.image, s->pyramid.levels, VK_IMAGE_LAYOUT_GENERAL,
                VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        }
        /* Transition target from sampled backdrop source to local-read attachment. */
        image_barrier2(cmd, s->target_image, 1, VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL,
                       VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ,
                       VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                       VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT |
                           VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                       VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT |
                           VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
                           VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT);
    }

    const struct gb_glass_mesh *geometry = s->meshes + s->cap_n;
    if (s->sdf_n) {
        image_barrier2(cmd, s->distance.image, 1, VK_IMAGE_LAYOUT_UNDEFINED,
                       VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ, VK_PIPELINE_STAGE_2_NONE, 0,
                       VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT |
                           VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                       VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT |
                           VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
                           VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT);
        gb_glass_draw(s->r, cmd, s->distance.image, s->distance.full, s->sdf_size,
                      GB_GLASS_DISTANCE_PASS, s->arena.buffer, geometry, s->sdf_n);
        image_barrier2(
            cmd, s->distance.image, 1, VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ,
            VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    }
    if (s->key_n) {
        image_barrier2(cmd, s->highlight.image, 1, VK_IMAGE_LAYOUT_UNDEFINED,
                       VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ, VK_PIPELINE_STAGE_2_NONE, 0,
                       VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT |
                           VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                       VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT |
                           VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
                           VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT);
        gb_glass_draw(s->r, cmd, s->highlight.image, s->highlight.full, s->target,
                      GB_GLASS_DISTANCE_PASS, s->arena.buffer, geometry + s->sdf_n, s->key_n);
        image_barrier2(
            cmd, s->highlight.image, 1, VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ,
            VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    }
    gb_glass_draw(s->r, cmd, s->target_image, s->target_view, s->target, GB_GLASS_FINAL_PASS,
                  s->arena.buffer, geometry + s->sdf_n + s->key_n, s->final_n);
}
