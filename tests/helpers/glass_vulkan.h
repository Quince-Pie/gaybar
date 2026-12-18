#ifndef GAYBAR_TEST_GLASS_VULKAN_H
#define GAYBAR_TEST_GLASS_VULKAN_H
#include "glass_ref/pyramid.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define VK(call)                                                                                   \
    do {                                                                                           \
        VkResult rc_ = (call);                                                                     \
        if (rc_ != VK_SUCCESS) {                                                                   \
            fprintf(stderr, "%s: %d\n", #call, rc_);                                               \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d %s\n", __FILE__, __LINE__, #x);                                 \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

struct device {
    VkInstance instance;
    VkPhysicalDevice physical;
    VkDevice dev;
    VkQueue queue;
    uint32_t family, timestamp_bits;
    VkPhysicalDeviceMemoryProperties memory;
};
struct texture {
    VkImage image;
    VkDeviceMemory memory;
    VkImageView views[16];
};
static int test_device_rank(VkPhysicalDeviceType type)
{
    switch (type) {
    case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:
        return 4;
    case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU:
        return 3;
    case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:
        return 2;
    case VK_PHYSICAL_DEVICE_TYPE_CPU:
        return 1;
    default:
        return 0;
    }
}
static void open_device(struct device *d, bool raster)
{
    const VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                                   .pApplicationName = "gaybar glass qualification",
                                   .apiVersion = VK_API_VERSION_1_4};
    const VkInstanceCreateInfo ic = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
                                     .pApplicationInfo = &app};
    VK(vkCreateInstance(&ic, nullptr, &d->instance));
    uint32_t n = 0;
    VK(vkEnumeratePhysicalDevices(d->instance, &n, nullptr));
    VkPhysicalDevice *devices = calloc(n, sizeof(*devices));
    CHECK(devices);
    VK(vkEnumeratePhysicalDevices(d->instance, &n, devices));
    VkPhysicalDeviceProperties chosen_prop = {};
    int best_rank = -1;
    for (uint32_t i = 0; i < n; ++i) {
        VkPhysicalDeviceVulkan14Properties p14 = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_PROPERTIES};
        VkPhysicalDeviceProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
                                          .pNext = &p14};
        vkGetPhysicalDeviceProperties2(devices[i], &p2);
        const VkPhysicalDeviceProperties *prop = &p2.properties;
        int rank = test_device_rank(prop->deviceType);
        if (prop->apiVersion < VK_API_VERSION_1_4 || rank <= best_rank ||
            prop->limits.maxComputeWorkGroupInvocations < 512 ||
            prop->limits.maxComputeWorkGroupSize[0] < 16 ||
            prop->limits.maxComputeWorkGroupSize[1] < 32 || p14.maxPushDescriptors < 6)
            continue;
        VkPhysicalDeviceVulkan14Features f14 = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES};
        VkPhysicalDeviceVulkan13Features f13 = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .pNext = &f14};
        VkPhysicalDeviceVulkan12Features f12 = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &f13};
        VkPhysicalDeviceVulkan11Features f11 = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, .pNext = &f12};
        VkPhysicalDeviceFeatures2 f = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
                                       .pNext = &f11};
        vkGetPhysicalDeviceFeatures2(devices[i], &f);
        if ((raster && (!f11.storageInputOutput16 || !f11.uniformAndStorageBuffer16BitAccess ||
                        !f.features.shaderStorageImageReadWithoutFormat ||
                        !f13.shaderDemoteToHelperInvocation || !f13.dynamicRendering ||
                        !f14.dynamicRenderingLocalRead)) ||
            !f.features.shaderInt16 || !f11.storagePushConstant16 || !f12.shaderFloat16 ||
            !f12.scalarBlockLayout || !f13.synchronization2 || !f13.maintenance4 ||
            !f14.maintenance5 || !f14.maintenance6 || !f14.pushDescriptor)
            continue;
        uint32_t nc = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &nc, nullptr);
        VkQueueFamilyProperties *q = calloc(nc, sizeof(*q));
        CHECK(q);
        vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &nc, q);
        for (uint32_t j = 0; j < nc; ++j)
            if ((q[j].queueFlags & VK_QUEUE_COMPUTE_BIT) &&
                (q[j].queueFlags & VK_QUEUE_GRAPHICS_BIT)) {
                d->physical = devices[i];
                d->family = j;
                d->timestamp_bits = q[j].timestampValidBits;
                chosen_prop = *prop;
                best_rank = rank;
                break;
            }
        free(q);
    }
    free(devices);
    CHECK(d->physical);
    fprintf(stderr, "%s (driver %u)\n", chosen_prop.deviceName, chosen_prop.driverVersion);
    const float priority = 1;
    const VkDeviceQueueCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                        .queueFamilyIndex = d->family,
                                        .queueCount = 1,
                                        .pQueuePriorities = &priority};
    VkPhysicalDeviceVulkan14Features f14 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES,
        .maintenance5 = true,
        .maintenance6 = true,
        .dynamicRenderingLocalRead = raster,
        .pushDescriptor = true};
    VkPhysicalDeviceVulkan13Features f13 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
        .pNext = &f14,
        .shaderDemoteToHelperInvocation = raster,
        .synchronization2 = true,
        .dynamicRendering = raster,
        .maintenance4 = true};
    VkPhysicalDeviceVulkan12Features f12 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
        .pNext = &f13,
        .shaderFloat16 = true,
        .scalarBlockLayout = true};
    VkPhysicalDeviceVulkan11Features f11 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES,
        .pNext = &f12,
        .storagePushConstant16 = true,
        .uniformAndStorageBuffer16BitAccess = raster,
        .storageInputOutput16 = raster};
    VkPhysicalDeviceFeatures f = {.shaderInt16 = true,
                                  .shaderStorageImageReadWithoutFormat = raster};
    const VkDeviceCreateInfo dc = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
                                   .pNext = &f11,
                                   .queueCreateInfoCount = 1,
                                   .pQueueCreateInfos = &qi,
                                   .pEnabledFeatures = &f};
    VK(vkCreateDevice(d->physical, &dc, nullptr, &d->dev));
    vkGetDeviceQueue(d->dev, d->family, 0, &d->queue);
    vkGetPhysicalDeviceMemoryProperties(d->physical, &d->memory);
}
static VkDeviceMemory allocate(const struct device *d, VkMemoryRequirements req,
                               VkMemoryPropertyFlags flags)
{
    uint32_t i = 0;
    for (; i < d->memory.memoryTypeCount; ++i)
        if ((req.memoryTypeBits & (1u << i)) &&
            (d->memory.memoryTypes[i].propertyFlags & flags) == flags)
            break;
    CHECK(i < d->memory.memoryTypeCount);
    const VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                     .allocationSize = req.size,
                                     .memoryTypeIndex = i};
    VkDeviceMemory mem;
    VK(vkAllocateMemory(d->dev, &ai, nullptr, &mem));
    return mem;
}
static struct texture texture(const struct device *d, uint32_t w, uint32_t h, uint32_t levels,
                              VkFormat format, VkImageUsageFlags usage)
{
    struct texture t = {};
    const VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                                  .imageType = VK_IMAGE_TYPE_2D,
                                  .format = format,
                                  .extent = {w, h, 1},
                                  .mipLevels = levels,
                                  .arrayLayers = 1,
                                  .samples = VK_SAMPLE_COUNT_1_BIT,
                                  .tiling = VK_IMAGE_TILING_OPTIMAL,
                                  .usage = usage,
                                  .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    VK(vkCreateImage(d->dev, &ci, nullptr, &t.image));
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(d->dev, t.image, &req);
    t.memory = allocate(d, req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VK(vkBindImageMemory(d->dev, t.image, t.memory, 0));
    for (uint32_t i = 0; i < levels; ++i) {
        const VkImageViewCreateInfo vi = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = t.image,
            .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = format,
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, i, 1, 0, 1}};
        VK(vkCreateImageView(d->dev, &vi, nullptr, &t.views[i]));
    }
    return t;
}
static void release(const struct device *d, struct texture t, uint32_t levels)
{
    for (uint32_t i = 0; i < levels; ++i)
        vkDestroyImageView(d->dev, t.views[i], nullptr);
    vkDestroyImage(d->dev, t.image, nullptr);
    vkFreeMemory(d->dev, t.memory, nullptr);
}
static void barrier2(VkCommandBuffer cmd, VkImage image, uint32_t levels, VkImageLayout old,
                     VkImageLayout next, VkPipelineStageFlags2 before, VkPipelineStageFlags2 after,
                     VkAccessFlags2 from, VkAccessFlags2 to)
{
    const VkImageMemoryBarrier2 b = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
        .srcStageMask = before,
        .srcAccessMask = from,
        .dstStageMask = after,
        .dstAccessMask = to,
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
static struct gb_glass_spirv load_shader(const char *path)
{
    FILE *f = fopen(path, "rb");
    CHECK(f && !fseek(f, 0, SEEK_END));
    long n = ftell(f);
    CHECK(n > 0 && n % 4 == 0 && !fseek(f, 0, SEEK_SET));
    uint32_t *s = malloc((size_t)n);
    CHECK(s && fread(s, 1, (size_t)n, f) == (size_t)n && !fclose(f));
    return (struct gb_glass_spirv){s, (size_t)n};
}

#endif
