#ifndef GAYBAR_GPU_VULKAN_INTERNAL_H
#define GAYBAR_GPU_VULKAN_INTERNAL_H
#include "color_format.h"
#include "graphite_device.h"
#include "vulkan.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <drm_fourcc.h>
#include <forward_list>
#include <memory>
#include <memory_resource>
#include <new>
#include <string>
#include <sys/types.h>
#include <time.h>
#include <tuple>
#include <utility>
#include <vector>
#include <vulkan/vulkan.h>

namespace gb_vk_detail
{
inline int result(VkResult r)
{
    switch (r) {
    case VK_SUCCESS:
        return 0;
    case VK_ERROR_OUT_OF_HOST_MEMORY:
    case VK_ERROR_OUT_OF_DEVICE_MEMORY:
        return -ENOMEM;
    case VK_ERROR_TOO_MANY_OBJECTS:
        return -EMFILE;
    case VK_ERROR_DEVICE_LOST:
        return -ENODEV;
    case VK_ERROR_EXTENSION_NOT_PRESENT:
    case VK_ERROR_FEATURE_NOT_PRESENT:
    case VK_ERROR_FORMAT_NOT_SUPPORTED:
    case VK_ERROR_INCOMPATIBLE_DRIVER:
        return -ENOTSUP;
    default:
        return -EIO;
    }
}
inline constexpr const char *required[] = {
    VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME,     VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME,
    VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
    VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME,   VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME};
struct Format {
    uint32_t drm;
    uint8_t backing;
};
inline constexpr VkFormat backing_formats[] = {
    VK_FORMAT_B8G8R8A8_UNORM,           VK_FORMAT_R8G8B8A8_UNORM,
    VK_FORMAT_R16G16B16A16_SFLOAT,      VK_FORMAT_R16G16B16A16_UNORM,
    VK_FORMAT_A2R10G10B10_UNORM_PACK32, VK_FORMAT_A2B10G10R10_UNORM_PACK32};
inline constexpr Format formats[] = {
    {DRM_FORMAT_ARGB8888, 0},     {DRM_FORMAT_ABGR8888, 1},    {DRM_FORMAT_ABGR16161616F, 2},
    {DRM_FORMAT_ABGR16161616, 3}, {DRM_FORMAT_ARGB2101010, 4}, {DRM_FORMAT_ABGR2101010, 5},
    {DRM_FORMAT_XRGB8888, 0},     {DRM_FORMAT_XBGR8888, 1},    {DRM_FORMAT_XBGR16161616F, 2},
    {DRM_FORMAT_XBGR16161616, 3}, {DRM_FORMAT_XRGB2101010, 4}, {DRM_FORMAT_XBGR2101010, 5}};
inline constexpr VkImageUsageFlags usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                           VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT |
                                           VK_IMAGE_USAGE_SAMPLED_BIT;
struct Modifier {
    uint64_t value;
    uint32_t planes;
    uint32_t rank = 0;
    VkImageFormatProperties limits{};
    bool queried = false, exportable = false;
};
inline uint64_t clock_ns()
{
    timespec t;
    return clock_gettime(CLOCK_MONOTONIC, &t) ? 0 : uint64_t(t.tv_sec) * 1000000000 + t.tv_nsec;
}
struct Logical {
    DeviceLoss loss;
    std::unique_ptr<GraphiteDevice> graphite;
    uint64_t epoch = 0;
    bool announced = false, scheduled = false, drained = false;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    PFN_vkGetMemoryFdKHR memory_fd = nullptr;
    PFN_vkGetSemaphoreFdKHR semaphore_fd = nullptr;
    PFN_vkImportSemaphoreFdKHR import_semaphore = nullptr;
    PFN_vkGetImageDrmFormatModifierPropertiesEXT image_modifier = nullptr;
    int checked(VkResult r)
    {
        if (r == VK_ERROR_DEVICE_LOST)
            loss.mark();
        return loss.observed.load(std::memory_order_acquire) ? -EOWNERDEAD : result(r);
    }
    int checked_scene(int r) const
    {
        return loss.observed.load(std::memory_order_acquire) ? -EOWNERDEAD : r;
    }
    int drain()
    {
        if (!loss.observed.load(std::memory_order_acquire))
            return -ESTALE;
        if (drained)
            return 0;
        VkResult r = device ? vkDeviceWaitIdle(device) : VK_SUCCESS;
        if (r != VK_SUCCESS && r != VK_ERROR_DEVICE_LOST)
            return result(r);
        if (graphite)
            graphite->invalidate(true);
        drained = true;
        return 0;
    }
    ~Logical()
    {
        graphite.reset();
        if (device)
            vkDestroyDevice(device, nullptr);
    }
};
struct Card {
    VkInstance instance = VK_NULL_HANDLE;
    std::vector<VkExtensionProperties> available;
    std::shared_ptr<Logical> current;
    std::atomic<bool> *pending = nullptr;
    uint64_t epoch = 0, retry_at = 0, delay = 0;
    GaybarPipelineStorage pipeline_storage;
    GraphiteImageCache *image_cache = nullptr;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkPhysicalDeviceProperties props{};
    dev_t primary = 0, render = 0;
    uint32_t family = 0;
    uint32_t export_types[2]{};
    VkDeviceSize heap_size[VK_MAX_MEMORY_TYPES]{};
    bool timeline_opaque_fd = false;
    int unavailable = 0;
    std::string diag;
    std::array<std::vector<Modifier>, std::size(backing_formats)> modifiers;
    void defer_open()
    {
        uint64_t now = clock_ns();
        retry_at = now >= UINT64_MAX - delay ? UINT64_MAX - 1 : now + delay;
        if (!retry_at)
            retry_at = 1;
        delay = delay ? std::min<uint64_t>(delay * 2, 5000000000) : 50000000;
    }
    uint64_t loss_deadline()
    {
        if (!current->scheduled) {
            current->scheduled = true;
            defer_open();
        }
        return retry_at;
    }
    bool matches(dev_t target) const
    {
        return target && (target == primary || target == render);
    }
    int open();
};
struct BudgetExceeded {
};
class OfferMemory final : public std::pmr::memory_resource
{
  public:
    explicit OfferMemory(gb_gpu_offer *o) : offer(o)
    {
        gb_gpu_offer_acquire(o);
    }
    ~OfferMemory() override
    {
        gb_gpu_offer_release(offer);
    }
    gb_gpu_offer *offer;

  private:
    void *do_allocate(size_t n, size_t alignment) override
    {
        if (alignment > alignof(std::max_align_t))
            throw std::bad_alloc();
        void *p;
        int r = gb_gpu_offer_allocate(offer, n, &p);
        if (r == -ENOSPC)
            throw BudgetExceeded{};
        if (r)
            throw std::bad_alloc();
        return p;
    }
    void do_deallocate(void *p, size_t n, size_t) override
    {
        gb_gpu_offer_deallocate(offer, p, n);
    }
    bool do_is_equal(const std::pmr::memory_resource &other) const noexcept override
    {
        return this == &other;
    }
};
struct Choice {
    size_t allocation, sampling;
    uint32_t card, modifier;
    uint8_t format, locality, quality = 0;
    uint32_t attempted = 0;
    auto group() const
    {
        return std::tie(quality, allocation, locality, sampling, card, format);
    }
};
struct Group {
    uint32_t card = UINT32_MAX;
    size_t sampling = 0;
    size_t format = 0;
    std::pmr::vector<uint64_t> modifiers;
};
} // namespace gb_vk_detail

struct gb_vk_inventory {
    std::atomic<bool> pending_loss{false};
    GraphiteImageCache image_cache;
    VkInstance instance = VK_NULL_HANDLE;
    std::vector<std::unique_ptr<gb_vk_detail::Card>> cards;
    std::vector<std::pair<dev_t, dev_t>> drm_aliases;
    std::string diag;
    ~gb_vk_inventory()
    {
        cards.clear();
        if (instance)
            vkDestroyInstance(instance, nullptr);
    }
};
struct gb_vk_plan {
    explicit gb_vk_plan(gb_gpu_offer *o, gb_vk_inventory *i)
        : memory(o), catalog(i), choices(&memory),
          current{UINT32_MAX, 0, 0, std::pmr::vector<uint64_t>(&memory)}
    {
    }
    gb_vk_detail::OfferMemory memory;
    gb_vk_inventory *catalog;
    std::pmr::vector<gb_vk_detail::Choice> choices;
    gb_vk_detail::Group current;
    size_t at = 0;
    int unavailable = 0;
    uint32_t width, height, allowed;
    uint64_t budget, needed = 0, retry_at = 0;
    uint64_t preferred = UINT64_MAX;
    uint64_t excluded[4]{};
    size_t deferred = 0, next_deferred = 0;
    bool fallback = false;
    gb_gpu_attempts stats{};
    bool singles = false;
    bool active = false;
    uint64_t modifier = 0;
    uint32_t attempted_types = 0;
};
struct gb_vk_image {
    gb_vk_detail::Card *card = nullptr;
    std::shared_ptr<gb_vk_detail::Logical> owner;
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkCommandPool commands = VK_NULL_HANDLE;
    VkSemaphore semaphore = VK_NULL_HANDLE;
    VkSemaphore acquire_timeline = VK_NULL_HANDLE;
    VkSemaphore release_timeline = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    std::forward_list<GraphiteSubmission> recordings;
    GraphiteBorrow borrow;
    bool drawn = false;
    bool submitted = false;
    gb_gpu_image_info info{};
    VkFormat vk = VK_FORMAT_UNDEFINED;
    ~gb_vk_image()
    {
        if (!card)
            return;
        auto d = owner->device;
        if (owner->graphite)
            owner->graphite->retire(borrow);
        if (submitted)
            (void)owner->checked(vkWaitForFences(d, 1, &fence, VK_TRUE, UINT64_MAX));
        for (const auto &job : recordings) {
            if (job.pending)
                std::abort();
            if (job.wait && job.wait != release_timeline)
                vkDestroySemaphore(d, job.wait, nullptr);
            if (job.signal && job.signal != acquire_timeline)
                vkDestroySemaphore(d, job.signal, nullptr);
            if (job.trial_semaphore)
                vkDestroySemaphore(d, job.trial_semaphore, nullptr);
        }
        if (acquire_timeline)
            vkDestroySemaphore(d, acquire_timeline, nullptr);
        if (release_timeline)
            vkDestroySemaphore(d, release_timeline, nullptr);
        if (fence)
            vkDestroyFence(d, fence, nullptr);
        if (semaphore)
            vkDestroySemaphore(d, semaphore, nullptr);
        if (commands)
            vkDestroyCommandPool(d, commands, nullptr);
        if (view)
            vkDestroyImageView(d, view, nullptr);
        if (image)
            vkDestroyImage(d, image, nullptr);
        if (memory)
            vkFreeMemory(d, memory, nullptr);
    }
};

namespace gb_vk_detail
{
inline dev_t canonical_node(void *context, dev_t target)
{
    auto *inventory = static_cast<gb_vk_inventory *>(context);
    const auto &aliases = inventory->drm_aliases;
    auto entry = std::lower_bound(aliases.begin(), aliases.end(), target,
                                  [](const auto &pair, dev_t id) { return pair.first < id; });
    if (entry != aliases.end() && entry->first == target)
        return entry->second;
    for (const auto &card : inventory->cards)
        if (card->matches(target))
            return card->render;
    return target;
}
/* Restore equal-sized candidates in their original advertised/driver order.
 * The consumed directory prefix is the queue. Rotation merging permits a
 * full rejection history without a second directory or uncharged scratch. */
inline void merge_sizes(Choice *first, Choice *middle, Choice *last)
{
    if (first == middle || middle == last || middle[-1].allocation <= middle->allocation)
        return;
    if (last - first == 2) {
        std::iter_swap(first, middle);
        return;
    }
    Choice *left, *right;
    if (middle - first > last - middle) {
        left = first + (middle - first) / 2;
        right = std::lower_bound(middle, last, left->allocation,
                                 [](const Choice &a, size_t size) { return a.allocation < size; });
    } else {
        right = middle + (last - middle) / 2;
        left = std::upper_bound(first, middle, right->allocation,
                                [](size_t size, const Choice &a) { return size < a.allocation; });
    }
    Choice *cut = std::rotate(left, middle, right);
    merge_sizes(first, left, cut);
    merge_sizes(cut, right, last);
}
inline void sort_sizes(Choice *first, size_t count)
{
    for (size_t width = 1; width < count; width *= 2)
        for (size_t a = 0; a + width < count; a += 2 * width)
            merge_sizes(first + a, first + a + width, first + std::min(count, a + 2 * width));
}
} // namespace gb_vk_detail
#endif
