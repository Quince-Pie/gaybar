#define _GNU_SOURCE
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <time.h>
#include <vulkan/vulkan.h>

/* The production device enables only its real presentation requirements. The
 * experiment asks for external host import solely when the driver offers it. */
static VkResult bench_create_device(VkPhysicalDevice gpu, const VkDeviceCreateInfo *info,
                                    const VkAllocationCallbacks *alloc, VkDevice *out)
{
    uint32_t count = 0;
    vkEnumerateDeviceExtensionProperties(gpu, NULL, &count, NULL);
    VkExtensionProperties *features = calloc(count, sizeof(*features));
    if (!features)
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    bool host = false;
    if (vkEnumerateDeviceExtensionProperties(gpu, NULL, &count, features) == VK_SUCCESS)
        for (uint32_t i = 0; i < count; ++i)
            host |= !strcmp(features[i].extensionName, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);
    free(features);
    if (!host)
        return vkCreateDevice(gpu, info, alloc, out);
    for (uint32_t i = 0; i < info->enabledExtensionCount; ++i)
        if (!strcmp(info->ppEnabledExtensionNames[i], VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME))
            return vkCreateDevice(gpu, info, alloc, out);
    size_t count_with_host = (size_t)info->enabledExtensionCount + 1;
    if (count_with_host > UINT32_MAX || count_with_host > SIZE_MAX / sizeof(char *))
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    const char **extensions = calloc(count_with_host, sizeof(*extensions));
    if (!extensions)
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    for (uint32_t i = 0; i < info->enabledExtensionCount; ++i)
        extensions[i] = info->ppEnabledExtensionNames[i];
    extensions[info->enabledExtensionCount] = VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME;
    VkDeviceCreateInfo copy = *info;
    ++copy.enabledExtensionCount;
    copy.ppEnabledExtensionNames = extensions;
    VkResult result = vkCreateDevice(gpu, &copy, alloc, out);
    free(extensions);
    return result;
}

/* An explicitly requested byte oracle copies results back after all measured
 * operations. Ordinary timing uses the unmodified presentation usage flags. */
static bool readback;
static VkResult bench_create_image(VkDevice device, const VkImageCreateInfo *info,
                                   const VkAllocationCallbacks *alloc, VkImage *out)
{
    VkImageCreateInfo copy = *info;
    if (readback && info->format == VK_FORMAT_R8G8B8A8_UNORM &&
        (info->usage & VK_IMAGE_USAGE_SAMPLED_BIT))
        copy.usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    return vkCreateImage(device, &copy, alloc, out);
}
/* The pressure test rejects only a staging allocation identified by its
 * transfer-source buffer. Destination images and command resources are real. */
static bool stage_allocation;
static unsigned stage_index, fail_stage, denied;
static size_t stage_limit;
static VkResult bench_create_buffer(VkDevice device, const VkBufferCreateInfo *info,
                                    const VkAllocationCallbacks *alloc, VkBuffer *out)
{
    stage_allocation = info->usage == VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    return vkCreateBuffer(device, info, alloc, out);
}
static VkResult bench_allocate_memory(VkDevice device, const VkMemoryAllocateInfo *info,
                                      const VkAllocationCallbacks *alloc, VkDeviceMemory *out)
{
    if (stage_allocation) {
        stage_allocation = false;
        ++stage_index;
        if ((stage_limit && info->allocationSize > stage_limit) || stage_index == fail_stage) {
            ++denied;
            return VK_ERROR_OUT_OF_DEVICE_MEMORY;
        }
    }
    return vkAllocateMemory(device, info, alloc, out);
}
/* Replay a failed wait and failed device-idle query while a buffer is
 * submitted. Destruction is legal only after a terminal observation. */
static bool inject_wait, failed_idle, checked_pending, early_destroy;
static VkFence unsettled;
static VkResult bench_wait_fences(VkDevice device, uint32_t n, const VkFence *fences, VkBool32 all,
                                  uint64_t timeout)
{
    if (inject_wait && !unsettled && !failed_idle) {
        unsettled = fences[0];
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    VkResult result = vkWaitForFences(device, n, fences, all, timeout);
    if (unsettled == fences[0] && (result == VK_SUCCESS || result == VK_ERROR_DEVICE_LOST))
        unsettled = VK_NULL_HANDLE;
    return result;
}
static VkResult bench_wait_device(VkDevice device)
{
    if (unsettled && !failed_idle) {
        failed_idle = true;
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    VkResult result = vkDeviceWaitIdle(device);
    if (result == VK_SUCCESS || result == VK_ERROR_DEVICE_LOST)
        unsettled = VK_NULL_HANDLE;
    return result;
}
static VkResult bench_fence_status(VkDevice device, VkFence fence)
{
    if (fence == unsettled && !checked_pending) {
        checked_pending = true;
        return VK_NOT_READY;
    }
    VkResult result = vkGetFenceStatus(device, fence);
    if (fence == unsettled && (result == VK_SUCCESS || result == VK_ERROR_DEVICE_LOST))
        unsettled = VK_NULL_HANDLE;
    return result;
}
static void bench_destroy_buffer(VkDevice device, VkBuffer buffer,
                                 const VkAllocationCallbacks *alloc)
{
    if (unsettled && buffer)
        early_destroy = true;
    vkDestroyBuffer(device, buffer, alloc);
}
#define vkWaitForFences bench_wait_fences
#define vkDeviceWaitIdle bench_wait_device
#define vkGetFenceStatus bench_fence_status
#define vkDestroyBuffer bench_destroy_buffer
#define vkCreateBuffer bench_create_buffer
#define vkAllocateMemory bench_allocate_memory
#define vkCreateDevice bench_create_device
#define vkCreateImage bench_create_image
#include "renderer.c"
#undef vkCreateDevice
#undef vkCreateImage
#undef vkCreateBuffer
#undef vkAllocateMemory
#undef vkWaitForFences
#undef vkDeviceWaitIdle
#undef vkGetFenceStatus
#undef vkDestroyBuffer

static bool begin_upload(struct gb_wall_vk_renderer *r)
{
    return begin_upload_command(r, r->upload_command_buffer, r->upload_fence, &r->upload_pending);
}
static bool end_upload(struct gb_wall_vk_renderer *r)
{
    return submit_command(r, r->upload_command_buffer, r->upload_fence, &r->upload_pending) &&
           wait_submission(r, r->upload_fence, &r->upload_pending);
}
static void record_copy(VkCommandBuffer command, const struct gb_wall_vk_image *image,
                        const struct gb_wall_vk_buffer *staging, VkDeviceSize offset)
{
    image_barrier(command, image->handle, VK_PIPELINE_STAGE_2_NONE, 0, VK_PIPELINE_STAGE_2_COPY_BIT,
                  VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkBufferImageCopy cp = {
        .bufferOffset = offset,
        .imageSubresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = 1},
        .imageExtent = {image->width, image->height, 1}};
    vkCmdCopyBufferToImage(command, staging->handle, image->handle,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
    image_barrier(command, image->handle, VK_PIPELINE_STAGE_2_COPY_BIT,
                  VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                  VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                  VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL);
}

static bool create_linear(struct gb_wall_vk_renderer *renderer, uint32_t width, uint32_t height,
                          VkFormat format, VkImageUsageFlags usage, struct gb_wall_vk_image *result,
                          bool local)
{
    constexpr VkImageUsageFlags attachment_usage =
        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
        VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT;
    if (!image_extent_valid(renderer, width, height) ||
        ((usage & attachment_usage) && !graphics_extent_valid(renderer, width, height)))
        return false;
    VkImageCreateInfo create_info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = format,
        .extent = {.width = width, .height = height, .depth = 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_LINEAR,
        .usage = usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_PREINITIALIZED,
    };
    struct gb_wall_vk_image image = {.width = width, .height = height, .format = format};
    if (!resource_check(renderer,
                        vkCreateImage(renderer->device, &create_info, nullptr, &image.handle),
                        "vkCreateImage"))
        return false;

    VkMemoryRequirements requirements;
    vkGetImageMemoryRequirements(renderer->device, image.handle, &requirements);
    VkMemoryPropertyFlags required =
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    if (local)
        required |= VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    bool allocated = allocate_memory(renderer, &requirements, required,
                                     VK_MEMORY_PROPERTY_HOST_CACHED_BIT, true, &image.memory);
    if (!allocated ||
        !resource_check(renderer,
                        vkBindImageMemory(renderer->device, image.handle, image.memory.handle, 0),
                        "vkBindImageMemory")) {
        destroy_image(renderer->device, &image);
        return false;
    }

    VkImageViewCreateInfo view_info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = image.handle,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = format,
        .components =
            {
                VK_COMPONENT_SWIZZLE_IDENTITY,
                VK_COMPONENT_SWIZZLE_IDENTITY,
                VK_COMPONENT_SWIZZLE_IDENTITY,
                VK_COMPONENT_SWIZZLE_IDENTITY,
            },
        .subresourceRange =
            {
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
    };
    if (!resource_check(renderer,
                        vkCreateImageView(renderer->device, &view_info, nullptr, &image.view),
                        "vkCreateImageView")) {
        destroy_image(renderer->device, &image);
        return false;
    }
    *result = image;
    return true;
}
static bool preload_linear(struct gb_wall_vk_renderer *r, int fd,
                           const struct gb_wall_vk_image_layer *layer, struct gb_wall_vk_image *img)
{
    VkImageSubresource sub = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT};
    VkSubresourceLayout layout;
    vkGetImageSubresourceLayout(r->device, img->handle, &sub, &layout);
    size_t row = (size_t)img->width * 4;
    if (layout.offset > img->memory.size || layout.rowPitch < row ||
        (uint64_t)(img->height - 1) * layout.rowPitch + row > img->memory.size - layout.offset)
        return false;
    unsigned char *start = (unsigned char *)img->memory.mapped + layout.offset;
    if (layout.rowPitch == row)
        return read_layer_exact(fd, layer, start);
    size_t y = 0;
    while (y < img->height) {
        struct iovec iov[64];
        size_t n = img->height - y;
        if (n > 64)
            n = 64;
        for (size_t i = 0; i < n; i++)
            iov[i] = (struct iovec){start + (y + i) * layout.rowPitch, row};
        size_t wanted = n * row, done = 0, idx = 0;
        while (done < wanted) {
            ssize_t got =
                preadv(fd, iov + idx, (int)(n - idx), (off_t)(layer->offset + y * row + done));
            if (got < 0 && errno == EINTR)
                continue;
            if (got <= 0)
                return false;
            done += (size_t)got;
            while (idx < n && (size_t)got >= iov[idx].iov_len) {
                got -= (ssize_t)iov[idx].iov_len;
                ++idx;
            }
            if (got && idx < n) {
                iov[idx].iov_base = (char *)iov[idx].iov_base + got;
                iov[idx].iov_len -= (size_t)got;
            }
        }
        y += n;
    }
    return true;
}

#include "transition.h"
static uint64_t bench_now(void)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC_RAW, &t))
        abort();
    return (uint64_t)t.tv_sec * UINT64_C(1000000000) + (uint64_t)t.tv_nsec;
}
struct bench_sample {
    uint64_t build_ns, render_ns, retry_wait_ns, completion_ns, total_ns;
    unsigned retries;
    bool required_backdrop;
    struct gb_wall_vk_diagnostics gpu;
};
static bool bench_frame(struct gb_wall_vk_output *output, struct gb_wall_transition *transition,
                        double progress, double scene_time, bool timed, struct bench_sample *sample)
{
    *sample = (struct bench_sample){};
    uint64_t start = bench_now();
    const struct gb_wall_vk_frame *frame;
    if (!gb_wall_transition_build(transition, progress, scene_time, false, &frame) ||
        frame->composition_readback)
        return false;
    for (size_t i = 0; i < frame->draw_count; ++i)
        sample->required_backdrop |= frame->draws[i].pass == GB_WALL_VK_GLASS_REGULAR ||
                                     frame->draws[i].pass == GB_WALL_VK_GLASS_CLEAR;
    sample->build_ns = bench_now() - start;
    enum gb_wall_vk_frame_status status;
    do {
        uint64_t before = bench_now();
        status = gb_wall_vk_output_render(output, frame);
        sample->render_ns += bench_now() - before;
        if (status == GB_WALL_VK_FRAME_REPLAN) {
            before = bench_now();
            if (!gb_wall_transition_recover_analytic(transition, &frame))
                return false;
            sample->build_ns += bench_now() - before;
            continue;
        }
        if (status == GB_WALL_VK_FRAME_RETRY) {
            sample->retries++;
            before = bench_now();
            struct timespec delay = {.tv_nsec = 100000};
            while (nanosleep(&delay, &delay) && errno == EINTR) {
            }
            sample->retry_wait_ns += bench_now() - before;
        }
        if (bench_now() - start > UINT64_C(30000000000))
            return false;
    } while (status == GB_WALL_VK_FRAME_RETRY || status == GB_WALL_VK_FRAME_REPLAN);
    if (status != GB_WALL_VK_FRAME_OK)
        return false;
    gb_wall_transition_commit(transition);
    uint64_t before = bench_now();
    if (timed && !gb_wall_vk_output_diagnostics(output, true, &sample->gpu))
        return false;
    sample->completion_ns = bench_now() - before;
    sample->total_ns = bench_now() - start;
    return !timed || (sample->gpu.timing_available && !sample->gpu.timing_pending &&
                      sample->gpu.gpu_total_ns > 0 &&
                      sample->gpu.built_backdrop == sample->required_backdrop);
}

enum method {
    original,
    pooled,
    batched,
    host_read,
    host_cow,
    host_pair,
    host_write,
    host_anon,
    pipeline,
    linear_local,
    linear_cached,
    pooled_local,
    stripe1,
    stripe4,
    stripe16,
    stripe_local4,
    delivered
};
static const char *methods[] = {
    "original",   "pooled",    "batched",  "host-read",     "host-cow",      "host-pair",
    "host-write", "host-anon", "pipeline", "linear-local",  "linear-cached", "pooled-local",
    "stripe1",    "stripe4",   "stripe16", "stripe-local4", "delivered"};
struct source_buffer {
    struct gb_wall_vk_buffer b;
    void *map;
    size_t length;
    VkDeviceSize delta;
};
static unsigned alloc_errors;
static uint64_t stamp(void)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC_RAW, &t))
        abort();
    return (uint64_t)t.tv_sec * UINT64_C(1000000000) + t.tv_nsec;
}
static void free_source(struct gb_wall_vk_renderer *r, struct source_buffer *s)
{
    destroy_buffer(r->device, &s->b);
    if (s->map)
        munmap(s->map, s->length);
    *s = (struct source_buffer){};
}
static bool import_source(struct gb_wall_vk_renderer *r, int fd,
                          const struct gb_wall_vk_image_layer *layer, enum method method,
                          struct source_buffer *out)
{
    VkPhysicalDeviceExternalMemoryHostPropertiesEXT host = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT};
    VkPhysicalDeviceProperties2 props = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
                                         .pNext = &host};
    vkGetPhysicalDeviceProperties2(r->physical_device, &props);
    VkDeviceSize align = host.minImportedHostPointerAlignment;
    long pagesize = sysconf(_SC_PAGESIZE);
    if (!align || !pagesize || align > (VkDeviceSize)pagesize)
        return false;
    struct stat st;
    if (fstat(fd, &st) || st.st_size < 0 || layer->offset > (size_t)st.st_size ||
        layer->size > (size_t)st.st_size - layer->offset)
        return false;
    VkDeviceSize base = layer->offset / (uint64_t)pagesize * (uint64_t)pagesize;
    VkDeviceSize skip = layer->offset - base;
    if (skip % 4)
        return false;
    VkExternalMemoryBufferCreateInfo external = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT};
    VkBufferCreateInfo info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                               .pNext = &external,
                               .size = layer->size + skip,
                               .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                               .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    struct source_buffer source = {.delta = skip};
    if (vkCreateBuffer(r->device, &info, NULL, &source.b.handle) != VK_SUCCESS)
        return false;
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(r->device, source.b.handle, &req);
    VkDeviceSize size = req.size + (align - req.size % align) % align;
    size_t allowed = (size_t)st.st_size - (size_t)base;
    size_t tail = ((size_t)pagesize - allowed % (size_t)pagesize) % (size_t)pagesize;
    if (size > SIZE_MAX || size > allowed + tail)
        goto fail;
    bool cow = method == host_cow;
    int prot = PROT_READ | ((cow || method == host_write) ? PROT_WRITE : 0);
    source.map =
        method == host_anon
            ? mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0)
            : mmap(NULL, (size_t)size, prot, cow ? MAP_PRIVATE : MAP_SHARED, fd, (off_t)base);
    if (source.map == MAP_FAILED) {
        source.map = NULL;
        goto fail;
    }
    source.length = size;
    if (method == host_anon && !read_layer_exact(fd, layer, (uint8_t *)source.map + skip))
        goto fail;
    PFN_vkGetMemoryHostPointerPropertiesEXT get =
        (PFN_vkGetMemoryHostPointerPropertiesEXT)vkGetDeviceProcAddr(
            r->device, "vkGetMemoryHostPointerPropertiesEXT");
    VkMemoryHostPointerPropertiesEXT p = {.sType =
                                              VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    uint32_t type;
    if (!get ||
        get(r->device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, source.map, &p) !=
            VK_SUCCESS ||
        !find_memory_type(r, req.memoryTypeBits & p.memoryTypeBits,
                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                              VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                          VK_MEMORY_PROPERTY_HOST_CACHED_BIT, &type))
        goto fail;
    VkImportMemoryHostPointerInfoEXT import = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
        .pHostPointer = source.map};
    VkMemoryAllocateInfo alloc = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                  .pNext = &import,
                                  .allocationSize = size,
                                  .memoryTypeIndex = type};
    VkResult rv = vkAllocateMemory(r->device, &alloc, NULL, &source.b.memory.handle);
    if (rv != VK_SUCCESS) {
        if (alloc_errors++ < 1)
            fprintf(stderr, "vkAllocateMemory(host import)=%d\n", rv);
        goto fail;
    }
    source.b.memory.size = size;
    source.b.memory.properties = r->memory_properties.memoryTypes[type].propertyFlags;
    if (!track_memory(r, &source.b.memory) ||
        vkBindBufferMemory(r->device, source.b.handle, source.b.memory.handle, 0) != VK_SUCCESS)
        goto fail;
    *out = source;
    return true;
fail:
    free_source(r, &source);
    return false;
}
static bool setup_stage(struct gb_wall_vk_renderer *r, int fd,
                        const struct gb_wall_vk_image_layer *layer, enum method m,
                        struct source_buffer *s)
{
    if (m >= host_read && m <= host_anon)
        return import_source(r, fd, layer, m, s);
    return (s->b.handle ||
            create_buffer(r, layer->size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                              VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                              (m == pooled_local ? VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT : 0),
                          VK_MEMORY_PROPERTY_HOST_CACHED_BIT, true, &s->b)) &&
           read_layer_exact(fd, layer, s->b.memory.mapped);
}
static bool upload_stripes(struct gb_wall_vk_output *o, const int fds[2], unsigned n,
                           const struct gb_wall_vk_image_layer *layer, bool verify,
                           struct gb_wall_vk_image img[2], unsigned megabytes, bool local)
{
    struct gb_wall_vk_renderer *r = o->renderer;
    size_t row = (size_t)layer->width * 4;
    unsigned rows = (unsigned)((size_t)megabytes * 1024 * 1024 / row);
    if (!rows)
        rows = 1;
    if (rows > (unsigned)layer->height)
        rows = layer->height;
    struct gb_wall_vk_buffer stages[2] = {};
    VkCommandBuffer cmds[2] = {r->upload_command_buffer, o->slots[0].command_buffer};
    VkFence fences[2] = {r->upload_fence, o->slots[0].fence};
    bool *pending[2] = {&r->upload_pending, &o->slots[0].pending};
    uint32_t turn = 0;
    bool ok = true;
    for (unsigned i = 0; i < n && ok; i++) {
        ok = create_image(r, (uint32_t)layer->width, (uint32_t)layer->height,
                          GB_WALL_VK_WALLPAPER_FORMAT,
                          VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                              (verify ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0),
                          img + i);
        for (unsigned y = 0; ok && y < (unsigned)layer->height; y += rows) {
            unsigned slot = turn++ % 2, remaining = (unsigned)layer->height - y,
                     lines = rows < remaining ? rows : remaining;
            ok = wait_submission(r, fences[slot], pending[slot]);
            if (ok && !stages[slot].handle) {
                VkMemoryPropertyFlags required =
                    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
                if (local)
                    required |= VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
                ok =
                    create_buffer(r, (size_t)rows * row, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, required,
                                  VK_MEMORY_PROPERTY_HOST_CACHED_BIT, true, stages + slot);
            }
            struct gb_wall_vk_image_layer slice = {.offset = layer->offset + (size_t)y * row,
                                                   .size = (size_t)lines * row};
            VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                              .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
            if (!ok || !read_layer_exact(fds[i], &slice, stages[slot].memory.mapped) ||
                vkResetCommandBuffer(cmds[slot], 0) != VK_SUCCESS ||
                vkBeginCommandBuffer(cmds[slot], &begin) != VK_SUCCESS) {
                ok = false;
                break;
            }
            if (!y)
                image_barrier(cmds[slot], img[i].handle, VK_PIPELINE_STAGE_2_NONE, 0,
                              VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                              VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkBufferImageCopy copy = {
                .imageSubresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = 1},
                .imageOffset = {0, (int32_t)y, 0},
                .imageExtent = {(uint32_t)layer->width, lines, 1}};
            vkCmdCopyBufferToImage(cmds[slot], stages[slot].handle, img[i].handle,
                                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
            if (lines == remaining)
                image_barrier(
                    cmds[slot], img[i].handle, VK_PIPELINE_STAGE_2_COPY_BIT,
                    VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                    VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL);
            ok = submit_command(r, cmds[slot], fences[slot], pending[slot]);
        }
    }
    for (unsigned j = 0; j < 2; j++) {
        if (!wait_submission(r, fences[j], pending[j]))
            ok = false;
        destroy_buffer(r->device, stages + j);
    }
    return ok;
}

static bool upload_group(struct gb_wall_vk_output *o, enum method m, const int fds[2], unsigned n,
                         const struct gb_wall_vk_image_layer *layer, bool verify,
                         struct gb_wall_vk_image img[2])
{
    struct gb_wall_vk_renderer *r = o->renderer;
    if (m == delivered) {
        struct gb_wall_vk_image_layer incoming = *layer, current = *layer;
        incoming.fd = fds[n - 1];
        current.fd = fds[0];
        if (!gb_wall_vk_output_prepare(o, &incoming, n == 1 ? NULL : &current))
            return false;
        if (n == 2) {
            img[0] = o->current;
            o->current = (struct gb_wall_vk_image){};
        }
        img[n - 1] = o->incoming;
        o->incoming = (struct gb_wall_vk_image){};
        return true;
    }
    if (m >= stripe1)
        return upload_stripes(o, fds, n, layer, verify, img,
                              m == stripe1    ? 1
                              : m == stripe16 ? 16
                                              : 4,
                              m == stripe_local4);
    bool overlap = m == pipeline && n > 1;
    bool batch = (m == batched || m == host_pair) && n > 1, ok = true;
    struct source_buffer sources[2] = {};
    for (unsigned i = 0; i < n && ok; i++) {
        if (m == linear_local || m == linear_cached) {
            ok = create_linear(r, layer->width, layer->height, GB_WALL_VK_WALLPAPER_FORMAT,
                               VK_IMAGE_USAGE_SAMPLED_BIT |
                                   (verify ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0),
                               img + i, m == linear_local) &&
                 preload_linear(r, fds[i], layer, img + i);
            if (ok && i == 0)
                ok = begin_upload(r);
            if (ok)
                image_barrier(r->upload_command_buffer, img[i].handle, VK_PIPELINE_STAGE_2_HOST_BIT,
                              VK_ACCESS_2_HOST_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                              VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, VK_IMAGE_LAYOUT_PREINITIALIZED,
                              VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL);
            if (ok && i + 1 == n)
                ok = end_upload(r);
            continue;
        }
        unsigned si = (batch || overlap ? i : 0);
        ok = create_image(r, layer->width, layer->height, GB_WALL_VK_WALLPAPER_FORMAT,
                          VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                              (verify ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0),
                          img + i) &&
             setup_stage(r, fds[i], layer, m, sources + si);
        VkCommandBuffer command = r->upload_command_buffer;
        if (ok && overlap && !i) {
            command = o->slots[0].command_buffer;
            VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                              .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
            ok = wait_submission(r, o->slots[0].fence, &o->slots[0].pending) &&
                 vkResetCommandBuffer(command, 0) == VK_SUCCESS &&
                 vkBeginCommandBuffer(command, &begin) == VK_SUCCESS;
        } else if (ok && !(batch && i))
            ok = begin_upload(r);
        if (!ok)
            break;
        record_copy(command, img + i, &sources[si].b, sources[si].delta);
        if (overlap && !i)
            ok = submit_command(r, command, o->slots[0].fence, &o->slots[0].pending);
        else if (!batch || i + 1 == n)
            ok = end_upload(r);
        if (!batch && !overlap && m != pooled && m != pooled_local)
            free_source(r, sources + si);
    }
    if (r->upload_pending) {
        if (vkDeviceWaitIdle(r->device) != VK_SUCCESS)
            r->fatal = true;
        r->upload_pending = false;
    }
    if (overlap && !wait_submission(r, o->slots[0].fence, &o->slots[0].pending))
        ok = false;
    free_source(r, sources + 0);
    free_source(r, sources + 1);
    return ok;
}
static bool verify_image(struct gb_wall_vk_renderer *r, const struct gb_wall_vk_image_layer *layer,
                         int fd, struct gb_wall_vk_image *img)
{
    struct gb_wall_vk_buffer read = {};
    bool ok =
        create_buffer(r, layer->size, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                      VK_MEMORY_PROPERTY_HOST_CACHED_BIT, true, &read) &&
        begin_upload(r);
    if (ok) {
        image_barrier(r->upload_command_buffer, img->handle, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                      VK_ACCESS_2_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_2_COPY_BIT,
                      VK_ACCESS_2_TRANSFER_READ_BIT, VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL,
                      VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy cp = {
            .imageSubresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = 1},
            .imageExtent = {img->width, img->height, 1}};
        vkCmdCopyImageToBuffer(r->upload_command_buffer, img->handle,
                               VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, read.handle, 1, &cp);
        ok = end_upload(r);
    }
    uint8_t expected[32768];
    for (size_t pos = 0; ok && pos < layer->size;) {
        size_t n = layer->size - pos;
        if (n > sizeof(expected))
            n = sizeof(expected);
        struct gb_wall_vk_image_layer slice = {.size = n, .offset = layer->offset + pos};
        ok = read_layer_exact(fd, &slice, expected) &&
             !memcmp(expected, (const char *)read.memory.mapped + pos, n);
        pos += n;
    }
    destroy_buffer(r->device, &read);
    return ok;
}
static bool check_pressure(struct gb_wall_vk_output *output, const int fds[2],
                           struct gb_wall_vk_image_layer layer)
{
    struct gb_wall_vk_renderer *renderer = output->renderer;
    struct gb_wall_vk_image_layer incoming = layer, current = layer;
    current.fd = fds[0];
    incoming.fd = fds[1];
    for (unsigned run = 0; run < 2; ++run) {
        stage_index = denied = 0;
        stage_limit = run == 0 ? 65536 : 0;
        fail_stage = run == 1 ? 2 : 0;
        bool ok = gb_wall_vk_output_prepare(output, &incoming, &current);
        fail_stage = 0;
        stage_limit = 0;
        if (!ok || !denied || !verify_image(renderer, &current, current.fd, &output->current) ||
            !verify_image(renderer, &incoming, incoming.fd, &output->incoming))
            return false;
        destroy_image(renderer->device, &output->current);
        destroy_image(renderer->device, &output->incoming);
    }
    if (!gb_wall_vk_output_prepare(output, &current, NULL))
        return false;
    const VkImage old = output->incoming.handle;
    const uint64_t previous = renderer->memory_stats.allocated_bytes;
    int short_fd = memfd_create("gaybar-transaction-short", MFD_CLOEXEC);
    if (short_fd < 0 || ftruncate(short_fd, (off_t)(layer.size + layer.offset - 1)))
        return false;
    incoming.fd = short_fd;
    bool rejected = !gb_wall_vk_output_prepare(output, &incoming, &current) &&
                    output->incoming.handle == old && !output->current.handle &&
                    renderer->memory_stats.allocated_bytes == previous && !output->frame_pending &&
                    !renderer->upload_pending &&
                    verify_image(renderer, &current, current.fd, &output->incoming);
    close(short_fd);
    destroy_image(renderer->device, &output->incoming);
    return rejected;
}
int main(int argc, char **argv)
{
    if (argc < 8 || argc > 9)
        return 2;
    unsigned m = 0;
    for (; m < sizeof(methods) / sizeof(*methods); ++m)
        if (!strcmp(argv[2], methods[m]))
            break;
    if (m >= sizeof(methods) / sizeof(*methods))
        return 2;
    unsigned w = strtoul(argv[3], NULL, 10), h = strtoul(argv[4], NULL, 10),
             runs = strtoul(argv[7], NULL, 10);
    bool verify = argc == 9;
    readback = verify;
    int oflags = m == host_write ? O_RDWR : O_RDONLY;
    int fds[] = {open(argv[5], oflags | O_CLOEXEC), open(argv[6], oflags | O_CLOEXEC)};
    if (fds[0] < 0 || fds[1] < 0)
        return 2;
    uint64_t start = stamp();
    struct gb_wall_vk_renderer *r = NULL;
    struct gb_wall_vk_output *o = NULL;
    if (!gb_wall_vk_renderer_create_offscreen(argv[1], &r) ||
        !gb_wall_vk_output_create_offscreen(r, w, h, &o))
        return 2;
    uint64_t init = stamp() - start;
    struct gb_wall_vk_image_layer layer = {.size = (size_t)w * h * 4, .width = w, .height = h};
    if (getenv("UPLOAD_OFFSET"))
        layer.offset = strtoul(getenv("UPLOAD_OFFSET"), NULL, 10);
    if (argc == 9 && !strcmp(argv[8], "wait-error")) {
        struct gb_wall_vk_image_layer incoming = layer, current = layer;
        incoming.fd = fds[1];
        current.fd = fds[0];
        inject_wait = true;
        bool rejected = !gb_wall_vk_output_prepare(o, &incoming, &current);
        bool safe = rejected && r->fatal && failed_idle && checked_pending && !unsettled &&
                    !early_destroy && !r->upload_pending && !o->frame_pending;
        fprintf(stderr,
                "wait-oom rejected=%d fallback-oom=%d pending-observed=%d freed-before-terminal=%d "
                "live-fence=%d\n",
                rejected, failed_idle, checked_pending, early_destroy, unsettled != VK_NULL_HANDLE);
        gb_wall_vk_output_destroy(o);
        struct gb_wall_vk_memory_stats final = {};
        uint64_t errors = gb_wall_vk_renderer_destroy_report(r, &final);
        close(fds[0]);
        close(fds[1]);
        return safe && !errors && !final.allocated_bytes ? 0 : 5;
    }
    if (argc == 9 && !strcmp(argv[8], "fail-retry") && m == delivered && layer.size >= 131072 &&
        !check_pressure(o, fds, layer)) {
        fprintf(stderr, "retained source or quota invariant failed\n");
        return 4;
    }
    if (argc == 9 && !strcmp(argv[8], "fail-retry")) {
        int bad = memfd_create("gaybar-upload-short", MFD_CLOEXEC);
        if (bad < 0 || ftruncate(bad, (off_t)(layer.offset + layer.size - 1)))
            abort();
        int fault[] = {fds[0], bad};
        struct gb_wall_vk_image provisional[2] = {};
        bool rejected = !upload_group(o, m, fault, 2, &layer, false, provisional);
        destroy_image(r->device, provisional);
        destroy_image(r->device, provisional + 1);
        close(bad);
        if (!rejected || r->fatal || r->upload_pending || o->frame_pending) {
            fprintf(stderr, "failed to drain failed second image\n");
            return 4;
        }
        fputs("failed second image drained, retry follows\n", stderr);
    }
    printf("init,%s,%s,%u,%u,%llu,%llu\n", argv[1], methods[m], w, h, (unsigned long long)init,
           (unsigned long long)r->memory_stats.allocated_bytes);
    bool ok = true;
    for (unsigned i = 0; i <= runs && ok; i++) {
        unsigned n = i && !getenv("UPLOAD_PLAIN") ? 2 : 1;
        struct gb_wall_vk_image img[2] = {};
        struct rusage before, after;
        getrusage(RUSAGE_SELF, &before);
        uint64_t t = stamp();
        ok = upload_group(o, m, fds, n, &layer, verify, img);
        uint64_t delta = stamp() - t;
        getrusage(RUSAGE_SELF, &after);
        printf("%s,%s,%s,%u,%u,%u,%llu,%u,%llu,%llu,%ld,%ld,%ld\n",
               i ? (n == 2 ? "pair" : "plain") : "first", argv[1], methods[m], w, h, i,
               (unsigned long long)delta, ok, (unsigned long long)r->memory_stats.allocated_bytes,
               (unsigned long long)r->memory_stats.peak_bytes, after.ru_minflt - before.ru_minflt,
               after.ru_majflt - before.ru_majflt, after.ru_maxrss);
        fflush(stdout);
        if (n == 2 && ok && getenv("UPLOAD_CONSUME")) {
            struct gb_wall_transition_options opts = {.style = WM_REGULAR,
                                                      .tint_amount = 0.5f,
                                                      .motion = GB_WALL_TRANSITION_SWEEP,
                                                      .dark = false,
                                                      .active = true,
                                                      .origin = {.5, .5},
                                                      .direction = {1, 0}};
            struct gb_wall_transition *tr = NULL;
            o->current = img[0];
            o->incoming = img[1];
            ok = gb_wall_transition_create(w, h, 1, &opts, &tr) &&
                 gb_wall_vk_output_enable_timing(o, true);
            for (unsigned j = 0; ok && j < 3; j++) {
                struct bench_sample frame;
                double progress = .40 + (double)j * .1;
                ok = bench_frame(o, tr, progress, (double)start * 1e-9 + progress * 2.4, true,
                                 &frame);
                if (ok)
                    printf("sample,%s,%s,%u,%u,%u,%u,%llu,%llu\n", argv[1], methods[m], w, h, i, j,
                           (unsigned long long)frame.total_ns,
                           (unsigned long long)frame.gpu.gpu_total_ns);
            }
            gb_wall_transition_destroy(tr);
            o->current = (struct gb_wall_vk_image){};
            o->incoming = (struct gb_wall_vk_image){};
        }
        for (unsigned k = 0; k < n; k++) {
            if (ok && verify)
                ok = verify_image(r, &layer, fds[k], img + k);
            destroy_image(r->device, img + k);
        }
    }
    gb_wall_vk_output_destroy(o);
    struct gb_wall_vk_memory_stats leak = {};
    uint64_t errors = gb_wall_vk_renderer_destroy_report(r, &leak);
    if (errors)
        ok = false;
    close(fds[0]);
    close(fds[1]);
    if (leak.allocated_bytes || leak.allocation_count)
        ok = false;
    return ok ? 0 : 3;
}
