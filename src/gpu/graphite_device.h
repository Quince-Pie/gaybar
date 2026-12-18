#ifndef GAYBAR_GPU_GRAPHITE_DEVICE_H
#define GAYBAR_GPU_GRAPHITE_DEVICE_H
#include "images.h"
#include "include/core/SkData.h"
#include "include/effects/SkRuntimeEffect.h"
#include "include/gpu/graphite/Context.h"
#include "include/gpu/graphite/PersistentPipelineStorage.h"
#include "include/gpu/graphite/Recorder.h"
#include "include/gpu/vk/VulkanPreferredFeatures.h"
#include "vulkan.h"
#include <atomic>
#include <string>
#include <vector>
#include <vulkan/vulkan.h>

/* The single native graphics owner keeps feature-chain addresses stable
 * through device and Graphite initialization. */
struct GaybarPipelineStorage final : skgpu::graphite::PersistentPipelineStorage {
    std::string path;
    sk_sp<SkData> cached;
    bool disk_checked = false;
    void set_device(const VkPhysicalDeviceProperties &props);
    sk_sp<SkData> load() override;
    void store(const SkData &data) override;
};
struct GraphiteBorrow {
    gb_color_encoding encoding = GB_COLOR_SRGB;
    uint32_t subpixel = 0;
    uint64_t textures = 0, submissions = 0;
    bool failed = false;
    sk_sp<SkSurface> output;
    sk_sp<SkRuntimeEffect> signal_effect;
    GraphiteBorrow *next = nullptr, **back = nullptr;
};
/* A returned DRM timeline point and the host lifetime of a Vulkan semaphore
 * are distinct. Only the native recording completion releases this pair for
 * another temporary payload import. */
struct GraphiteSubmission {
    GraphiteBorrow *target = nullptr;
    VkSemaphore signal = VK_NULL_HANDLE, wait = VK_NULL_HANDLE;
    VkSemaphore trial_semaphore = VK_NULL_HANDLE, extra_signal = VK_NULL_HANDLE;
    uint64_t wait_value = 0, signal_value = 0;
    VkPipelineStageFlags2 wait_stage = 0, signal_stage = 0;
    bool pending = false;
};
/* Skia may observe loss on a driver/pipeline thread. The graphics owner
 * alone replaces devices and drains the notification; callbacks only latch. */
struct DeviceLoss {
    std::atomic<bool> observed{false};
    std::atomic<bool> *pending = nullptr;
    void mark()
    {
        if (!observed.exchange(true, std::memory_order_acq_rel))
            pending->store(true, std::memory_order_release);
    }
};
struct GraphiteDevice {
    ~GraphiteDevice();
    skgpu::VulkanPreferredFeatures preferred;
    VkPhysicalDeviceMemoryPriorityFeaturesEXT memory_priority_features{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PRIORITY_FEATURES_EXT};
    VkPhysicalDeviceFaultFeaturesEXT fault_features{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT};
    VkPhysicalDevicePipelineBinaryFeaturesKHR pipeline_binary_features{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_BINARY_FEATURES_KHR};
    VkDevicePipelineBinaryInternalCacheControlKHR internal_cache_control{
        VK_STRUCTURE_TYPE_DEVICE_PIPELINE_BINARY_INTERNAL_CACHE_CONTROL_KHR};
    VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    std::vector<const char *> extensions;
    bool has_memory_budget = false, has_memory_priority = false;
    std::unique_ptr<skgpu::graphite::Context> context;
    GaybarPipelineStorage *pipeline_storage = nullptr;
    GraphiteImageCache *image_cache = nullptr;
    DeviceLoss *loss = nullptr;
    sk_sp<GraphiteImages> images;
    std::unique_ptr<skgpu::graphite::Recorder> recorder;
    size_t gpu_budget = 0;
    GraphiteBorrow *targets = nullptr;
    int make_recorder();
    void invalidate(bool reset_context);
    int wrap(VkImage image, VkDeviceMemory memory, VkDeviceSize bytes, VkFormat format,
             VkImageUsageFlags usage, uint32_t width, uint32_t height, uint32_t family,
             bool recycled, GraphiteBorrow &borrow);
    void configure(VkPhysicalDevice physical, const std::vector<VkExtensionProperties> &available);
    int start(VkInstance instance, VkPhysicalDevice physical, VkDevice device, VkQueue queue,
              uint32_t family, size_t budget);
    int paint(VkImage image, VkDeviceMemory memory, VkDeviceSize bytes, VkFormat format,
              VkImageUsageFlags usage, uint32_t width, uint32_t height, uint32_t family,
              GraphiteSubmission &job, bool recycled, bool wait_semaphore, gb_gpu_draw_fn draw,
              void *owner, GraphiteBorrow &borrow, gb_render_patch *patch);
    void retire(GraphiteBorrow &borrow);
};
#endif
