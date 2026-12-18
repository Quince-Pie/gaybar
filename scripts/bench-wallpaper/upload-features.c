#define _GNU_SOURCE
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <vulkan/vulkan.h>
int main(void)
{
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                             .apiVersion = VK_API_VERSION_1_4};
    VkInstanceCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
                               .pApplicationInfo = &app};
    VkInstance instance;
    if (vkCreateInstance(&ci, NULL, &instance))
        return 1;
    uint32_t n = 0;
    vkEnumeratePhysicalDevices(instance, &n, NULL);
    VkPhysicalDevice *g = calloc(n, sizeof(*g));
    if (!g || vkEnumeratePhysicalDevices(instance, &n, g))
        return 1;
    for (uint32_t i = 0; i < n; i++) {
        VkPhysicalDeviceVulkan14Features core = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES};
        VkPhysicalDeviceFeatures2 f = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
                                       .pNext = &core};
        vkGetPhysicalDeviceFeatures2(g[i], &f);
        VkPhysicalDeviceExternalMemoryHostPropertiesEXT h = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT};
        VkPhysicalDeviceProperties2 props = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &h};
        vkGetPhysicalDeviceProperties2(g[i], &props);
        printf("%u,%s,hostImageCopy=%u,alignment=%llu", i, props.properties.deviceName,
               core.hostImageCopy, (unsigned long long)h.minImportedHostPointerAlignment);
        VkFormatProperties3 fp = {.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3};
        VkFormatProperties2 fprops = {.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, .pNext = &fp};
        vkGetPhysicalDeviceFormatProperties2(g[i], VK_FORMAT_R8G8B8A8_UNORM, &fprops);
        printf(",optimal_host_transfer=%u,linear_host_transfer=%u",
               !!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_2_HOST_IMAGE_TRANSFER_BIT),
               !!(fp.linearTilingFeatures & VK_FORMAT_FEATURE_2_HOST_IMAGE_TRANSFER_BIT));
        VkPhysicalDeviceImageFormatInfo2 q = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
            .format = VK_FORMAT_R8G8B8A8_UNORM,
            .type = VK_IMAGE_TYPE_2D,
            .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_HOST_TRANSFER_BIT};
        VkHostImageCopyDevicePerformanceQuery perf = {
            .sType = VK_STRUCTURE_TYPE_HOST_IMAGE_COPY_DEVICE_PERFORMANCE_QUERY};
        VkImageFormatProperties2 p = {.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2,
                                      .pNext = &perf};
        VkResult res = vkGetPhysicalDeviceImageFormatProperties2(g[i], &q, &p);
        printf(",optimal_sampled_host_status=%d,optimalDeviceAccess=%d,identicalLayout=%d", res,
               perf.optimalDeviceAccess, perf.identicalMemoryLayout);
        uint32_t nc = 0;
        vkEnumerateDeviceExtensionProperties(g[i], NULL, &nc, NULL);
        VkExtensionProperties *ex = calloc(nc, sizeof(*ex));
        vkEnumerateDeviceExtensionProperties(g[i], NULL, &nc, ex);
        bool host = false;
        for (uint32_t k = 0; k < nc; k++)
            host |= !strcmp(ex[k].extensionName, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);
        free(ex);
        printf(",external_host=%d", host);
        for (unsigned j = 0; j < 2; j++) {
            VkExternalMemoryHandleTypeFlagBits kind =
                j ? VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_MAPPED_FOREIGN_MEMORY_BIT_EXT
                  : VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
            VkPhysicalDeviceExternalBufferInfo bi = {
                .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO,
                .handleType = kind,
                .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
            VkExternalBufferProperties bp = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES};
            vkGetPhysicalDeviceExternalBufferProperties(g[i], &bi, &bp);
            printf(",transfer_src_%s_features=%x,dedicated=%d", j ? "foreign" : "host",
                   bp.externalMemoryProperties.externalMemoryFeatures,
                   !!(bp.externalMemoryProperties.externalMemoryFeatures &
                      VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT));
        }
        putchar('\n');
    }
    free(g);
    vkDestroyInstance(instance, NULL);
    return 0;
}
