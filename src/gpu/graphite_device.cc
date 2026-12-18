#include "graphite_device.h"
#include "include/core/SkCanvas.h"
#include "include/core/SkColorSpace.h"
#include "include/core/SkImage.h"
#include "include/core/SkPaint.h"
#include "include/core/SkSurface.h"
#include "include/core/SkSurfaceProps.h"
#include "include/gpu/MutableTextureState.h"
#include "include/gpu/graphite/BackendSemaphore.h"
#include "include/gpu/graphite/BackendTexture.h"
#include "include/gpu/graphite/ContextOptions.h"
#include "include/gpu/graphite/Recording.h"
#include "include/gpu/graphite/Surface.h"
#include "include/gpu/graphite/vk/VulkanGraphiteContext.h"
#include "include/gpu/graphite/vk/VulkanGraphiteTypes.h"
#include "include/gpu/vk/VulkanBackendContext.h"
#include "include/gpu/vk/VulkanExtensions.h"
#include "include/gpu/vk/VulkanMemoryAllocator.h"
#include "include/gpu/vk/VulkanMutableTextureState.h"
#include "output_signal.h"
#include "render/physical_clip.h"
#include "src/gpu/GpuTypesPriv.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#define VMA_VULKAN_VERSION 1004000
#define VMA_STATIC_VULKAN_FUNCTIONS 0
#define VMA_DYNAMIC_VULKAN_FUNCTIONS 1
#define VMA_CALL_PRE static
#define VMA_IMPLEMENTATION
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wnullability-completeness"
#pragma clang diagnostic ignored "-Wunused-function"
#pragma clang diagnostic ignored "-Wunused-parameter"
#pragma clang diagnostic ignored "-Wmissing-field-initializers"
#include <vk_mem_alloc.h>
#pragma clang diagnostic pop

using namespace skgpu::graphite;

namespace
{
bool has_extension(const std::vector<VkExtensionProperties> &available, const char *name)
{
    return std::any_of(available.begin(), available.end(),
                       [&](const auto &e) { return std::strcmp(e.extensionName, name) == 0; });
}

class GaybarVulkanMemoryAllocator final : public skgpu::VulkanMemoryAllocator
{
  public:
    static sk_sp<skgpu::VulkanMemoryAllocator> Make(VkInstance instance, VkPhysicalDevice physical,
                                                    VkDevice device, PFN_vkGetInstanceProcAddr gipa,
                                                    PFN_vkGetDeviceProcAddr gdpa,
                                                    bool has_memory_budget,
                                                    bool has_memory_priority)
    {
        VkPhysicalDeviceMemoryProperties mem_props{};
        vkGetPhysicalDeviceMemoryProperties(physical, &mem_props);
        uint32_t pure_device_local = 0;
        for (uint32_t i = 0; i < mem_props.memoryTypeCount; ++i) {
            const auto flags = mem_props.memoryTypes[i].propertyFlags;
            if ((flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) &&
                !(flags &
                  (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT |
                   VK_MEMORY_PROPERTY_PROTECTED_BIT | VK_MEMORY_PROPERTY_DEVICE_COHERENT_BIT_AMD)))
                pure_device_local |= (UINT32_C(1) << i);
        }

        VmaVulkanFunctions funcs{};
        funcs.vkGetInstanceProcAddr = gipa;
        funcs.vkGetDeviceProcAddr = gdpa;

        VmaAllocatorCreateInfo info{};
        info.flags = VMA_ALLOCATOR_CREATE_EXTERNALLY_SYNCHRONIZED_BIT |
                     VMA_ALLOCATOR_CREATE_KHR_DEDICATED_ALLOCATION_BIT |
                     VMA_ALLOCATOR_CREATE_KHR_BIND_MEMORY2_BIT |
                     VMA_ALLOCATOR_CREATE_KHR_MAINTENANCE4_BIT |
                     VMA_ALLOCATOR_CREATE_KHR_MAINTENANCE5_BIT;
        if (has_memory_budget)
            info.flags |= VMA_ALLOCATOR_CREATE_EXT_MEMORY_BUDGET_BIT;
        if (has_memory_priority)
            info.flags |= VMA_ALLOCATOR_CREATE_EXT_MEMORY_PRIORITY_BIT;
        info.physicalDevice = physical;
        info.device = device;
        info.preferredLargeHeapBlockSize = 2u << 20;
        info.pVulkanFunctions = &funcs;
        info.instance = instance;
        info.vulkanApiVersion = VK_API_VERSION_1_4;

        VmaAllocator vma = VK_NULL_HANDLE;
        if (vmaCreateAllocator(&info, &vma) != VK_SUCCESS)
            return nullptr;
        return sk_sp<skgpu::VulkanMemoryAllocator>(
            new GaybarVulkanMemoryAllocator(vma, device, pure_device_local));
    }

    ~GaybarVulkanMemoryAllocator() override
    {
        if (allocator_)
            vmaDestroyAllocator(allocator_);
    }

    VkResult allocateImageMemory(VkImage image, uint32_t prop_flags,
                                 skgpu::VulkanBackendMemory *out) override
    {
        VkMemoryDedicatedRequirements dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS};
        VkMemoryRequirements2 req{VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2, &dedicated};
        VkImageMemoryRequirementsInfo2 req_info{VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2};
        req_info.image = image;
        vkGetImageMemoryRequirements2(device_, &req_info, &req);

        VmaAllocationCreateInfo info{};
        info.usage = VMA_MEMORY_USAGE_UNKNOWN;
        info.requiredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        info.priority = 1.0f;

        if ((kDedicatedAllocation_AllocationPropertyFlag & prop_flags) ||
            dedicated.prefersDedicatedAllocation || dedicated.requiresDedicatedAllocation ||
            req.memoryRequirements.size >= (128u << 10)) {
            info.flags |= VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
        }
        if (kLazyAllocation_AllocationPropertyFlag & prop_flags) {
            info.requiredFlags |= VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT;
        } else if ((req.memoryRequirements.memoryTypeBits & pure_device_local_mask_) != 0) {
            /* Force non-HOST_VISIBLE VRAM when valid so RADV GFX12 enables PTE.DCC. */
            info.memoryTypeBits = pure_device_local_mask_;
        }
        if (kProtected_AllocationPropertyFlag & prop_flags)
            info.requiredFlags |= VK_MEMORY_PROPERTY_PROTECTED_BIT;

        VmaAllocation alloc = VK_NULL_HANDLE;
        VkResult r = vmaAllocateMemoryForImage(allocator_, image, &info, &alloc, nullptr);
        if (r != VK_SUCCESS && info.memoryTypeBits != 0) {
            info.memoryTypeBits = 0;
            r = vmaAllocateMemoryForImage(allocator_, image, &info, &alloc, nullptr);
        }
        if (r != VK_SUCCESS && (info.requiredFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
            info.requiredFlags &= ~VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
            r = vmaAllocateMemoryForImage(allocator_, image, &info, &alloc, nullptr);
        }
        if (r == VK_SUCCESS)
            *out = reinterpret_cast<skgpu::VulkanBackendMemory>(alloc);
        return r;
    }

    VkResult allocateBufferMemory(VkBuffer buffer, BufferUsage usage, uint32_t prop_flags,
                                  skgpu::VulkanBackendMemory *out) override
    {
        VmaAllocationCreateInfo info{};
        info.usage = VMA_MEMORY_USAGE_UNKNOWN;
        info.priority = 0.5f;
        switch (usage) {
        case BufferUsage::kGpuOnly:
            info.requiredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
            info.priority = 0.75f;
            break;
        case BufferUsage::kCpuWritesGpuReads:
            info.requiredFlags =
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
            info.preferredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
            info.priority = 0.75f;
            break;
        case BufferUsage::kTransfersFromCpuToGpu:
            info.requiredFlags =
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
            break;
        case BufferUsage::kTransfersFromGpuToCpu:
            info.requiredFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
            info.preferredFlags = VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
            break;
        }
        if (kDedicatedAllocation_AllocationPropertyFlag & prop_flags)
            info.flags |= VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
        if ((kLazyAllocation_AllocationPropertyFlag & prop_flags) && usage == BufferUsage::kGpuOnly)
            info.preferredFlags |= VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT;
        if (kPersistentlyMapped_AllocationPropertyFlag & prop_flags)
            info.flags |= VMA_ALLOCATION_CREATE_MAPPED_BIT;
        if (kProtected_AllocationPropertyFlag & prop_flags)
            info.requiredFlags |= VK_MEMORY_PROPERTY_PROTECTED_BIT;

        VmaAllocation alloc = VK_NULL_HANDLE;
        VkResult r = vmaAllocateMemoryForBuffer(allocator_, buffer, &info, &alloc, nullptr);
        if (r == VK_SUCCESS)
            *out = reinterpret_cast<skgpu::VulkanBackendMemory>(alloc);
        return r;
    }

    void freeMemory(const skgpu::VulkanBackendMemory &handle) override
    {
        vmaFreeMemory(allocator_, reinterpret_cast<VmaAllocation>(handle));
    }

    void getAllocInfo(const skgpu::VulkanBackendMemory &handle,
                      skgpu::VulkanAlloc *alloc) const override
    {
        const auto vma_alloc = reinterpret_cast<VmaAllocation>(handle);
        VmaAllocationInfo vma_info{};
        vmaGetAllocationInfo(allocator_, vma_alloc, &vma_info);
        VkMemoryPropertyFlags mem_flags = 0;
        vmaGetMemoryTypeProperties(allocator_, vma_info.memoryType, &mem_flags);
        uint32_t flags = 0;
        if (mem_flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)
            flags |= skgpu::VulkanAlloc::kMappable_Flag;
        if (!(mem_flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
            flags |= skgpu::VulkanAlloc::kNoncoherent_Flag;
        if (mem_flags & VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT)
            flags |= skgpu::VulkanAlloc::kLazilyAllocated_Flag;
        alloc->fMemory = vma_info.deviceMemory;
        alloc->fOffset = vma_info.offset;
        alloc->fSize = vma_info.size;
        alloc->fFlags = flags;
        alloc->fBackendMemory = handle;
    }

    VkResult mapMemory(const skgpu::VulkanBackendMemory &handle, void **data) override
    {
        return vmaMapMemory(allocator_, reinterpret_cast<VmaAllocation>(handle), data);
    }

    void unmapMemory(const skgpu::VulkanBackendMemory &handle) override
    {
        vmaUnmapMemory(allocator_, reinterpret_cast<VmaAllocation>(handle));
    }

    VkResult flushMemory(const skgpu::VulkanBackendMemory &handle, VkDeviceSize offset,
                         VkDeviceSize size) override
    {
        return vmaFlushAllocation(allocator_, reinterpret_cast<VmaAllocation>(handle), offset,
                                  size);
    }

    VkResult invalidateMemory(const skgpu::VulkanBackendMemory &handle, VkDeviceSize offset,
                              VkDeviceSize size) override
    {
        return vmaInvalidateAllocation(allocator_, reinterpret_cast<VmaAllocation>(handle), offset,
                                       size);
    }

    std::pair<uint64_t, uint64_t> totalAllocatedAndUsedMemory() const override
    {
        const VkPhysicalDeviceMemoryProperties *props = nullptr;
        vmaGetMemoryProperties(allocator_, &props);
        std::array<VmaBudget, VK_MAX_MEMORY_HEAPS> budgets{};
        vmaGetHeapBudgets(allocator_, budgets.data());
        uint64_t total_alloc = 0, total_used = 0;
        for (uint32_t i = 0; i < props->memoryHeapCount; ++i) {
            total_alloc += budgets[i].statistics.blockBytes;
            total_used += budgets[i].statistics.allocationBytes;
        }
        if (total_used > total_alloc)
            total_used = total_alloc;
        return {total_alloc, total_used};
    }

  private:
    GaybarVulkanMemoryAllocator(VmaAllocator allocator, VkDevice device, uint32_t pure_mask)
        : allocator_(allocator), device_(device), pure_device_local_mask_(pure_mask)
    {
    }
    VmaAllocator allocator_ = VK_NULL_HANDLE;
    VkDevice device_ = VK_NULL_HANDLE;
    uint32_t pure_device_local_mask_ = 0;
};
} // namespace

void GaybarPipelineStorage::set_device(const VkPhysicalDeviceProperties &props)
{
    if (!path.empty())
        return;
    std::string base;
    if (const char *xdg = std::getenv("XDG_CACHE_HOME"); xdg && xdg[0] == '/')
        base = std::string(xdg) + "/gaybar";
    else if (const char *home = std::getenv("HOME"); home && home[0] == '/')
        base = std::string(home) + "/.cache/gaybar";
    if (base.empty())
        return;
    char name[128];
    int pos = std::snprintf(name, sizeof(name), "/graphite-vk-%04x-%04x-", props.vendorID,
                            props.deviceID);
    for (size_t i = 0; i < VK_UUID_SIZE && pos > 0 && static_cast<size_t>(pos + 2) < sizeof(name);
         ++i)
        pos += std::snprintf(name + pos, sizeof(name) - static_cast<size_t>(pos), "%02x",
                             props.pipelineCacheUUID[i]);
    std::snprintf(name + pos, sizeof(name) - static_cast<size_t>(pos), ".bin");
    path = base + name;
}

sk_sp<SkData> GaybarPipelineStorage::load()
{
    if (cached || disk_checked)
        return cached;
    disk_checked = true;
    if (path.empty())
        return nullptr;
    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return nullptr;
    struct stat st{};
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 &&
        st.st_size <= (32ll << 20)) {
        auto data = SkData::MakeUninitialized(static_cast<size_t>(st.st_size));
        auto *dst = static_cast<uint8_t *>(data->writable_data());
        size_t got = 0;
        while (got < data->size()) {
            ssize_t n = read(fd, dst + got, data->size() - got);
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0)
                break;
            got += static_cast<size_t>(n);
        }
        if (got == data->size())
            cached = std::move(data);
    }
    close(fd);
    return cached;
}

void GaybarPipelineStorage::store(const SkData &data)
{
    if (data.isEmpty() || data.size() > (32u << 20))
        return;
    if (cached && cached->size() == data.size() &&
        std::memcmp(cached->data(), data.data(), data.size()) == 0)
        return;
    cached = SkData::MakeWithCopy(data.data(), data.size());
    if (path.empty())
        return;
    auto slash = path.rfind('/');
    if (slash != std::string::npos) {
        std::string dir = path.substr(0, slash);
        (void)mkdir(dir.c_str(), 0700);
    }
    std::string tmp = path + ".tmp.XXXXXX";
    int fd = mkostemp(tmp.data(), O_CLOEXEC);
    if (fd < 0)
        return;
    const auto *src = static_cast<const uint8_t *>(data.data());
    size_t put = 0;
    while (put < data.size()) {
        ssize_t n = write(fd, src + put, data.size() - put);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        put += static_cast<size_t>(n);
    }
    close(fd);
    if (put == data.size()) {
        if (rename(tmp.c_str(), path.c_str()) == 0)
            return;
    }
    (void)unlink(tmp.c_str());
}

#if defined(__has_feature)
#if __has_feature(address_sanitizer) && defined(GB_SKIA_PACKAGE_ASAN) && !GB_SKIA_PACKAGE_ASAN
extern "C" void __sanitizer_annotate_contiguous_container(const void *beg, const void *end,
                                                          const void *old_mid, const void *new_mid);
#define GB_SYNC_UNINSTRUMENTED_STD_VECTOR_ASAN 1
#endif
#endif
#ifndef GB_SYNC_UNINSTRUMENTED_STD_VECTOR_ASAN
#define GB_SYNC_UNINSTRUMENTED_STD_VECTOR_ASAN 0
#endif

void GraphiteDevice::configure(VkPhysicalDevice physical,
                               const std::vector<VkExtensionProperties> &available)
{
    preferred.init(VK_API_VERSION_1_4);
    std::vector<const char *> instance;
    preferred.addToInstanceExtensions(nullptr, 0, instance);

    bool want_acquire_unmodified =
        has_extension(available, VK_EXT_EXTERNAL_MEMORY_ACQUIRE_UNMODIFIED_EXTENSION_NAME);
    has_memory_budget = has_extension(available, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
    if (has_extension(available, VK_EXT_MEMORY_PRIORITY_EXTENSION_NAME)) {
        memory_priority_features.pNext = features.pNext;
        features.pNext = &memory_priority_features;
    }
    bool want_fault = has_extension(available, VK_EXT_DEVICE_FAULT_EXTENSION_NAME);
    if (want_fault) {
        fault_features.pNext = features.pNext;
        features.pNext = &fault_features;
    }
    bool cand_pipe_bin = pipeline_storage && !pipeline_storage->path.empty() &&
                         has_extension(available, VK_KHR_PIPELINE_BINARY_EXTENSION_NAME);
    bool can_disable_internal_cache = false;
    if (cand_pipe_bin) {
        VkPhysicalDevicePipelineBinaryPropertiesKHR pb_props{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_BINARY_PROPERTIES_KHR};
        VkPhysicalDeviceProperties2 qp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &pb_props};
        vkGetPhysicalDeviceProperties2(physical, &qp);
        if (pb_props.pipelineBinaryInternalCacheControl) {
            can_disable_internal_cache = true;
            pipeline_binary_features.pNext = features.pNext;
            features.pNext = &pipeline_binary_features;
        }
    }

    preferred.addFeaturesToQuery(available.data(), available.size(), features);
    vkGetPhysicalDeviceFeatures2(physical, &features);

    /* Strip unused Vulkan 1.0 features (especially robustBufferAccess, which
     * injects per-descriptor bounds checks on every load across RADV/ANV). */
    const VkBool32 dual_src_blend = features.features.dualSrcBlend;
    const VkBool32 precise_occlusion = features.features.occlusionQueryPrecise;
    features.features = {};
    features.features.dualSrcBlend = dual_src_blend;
    features.features.occlusionQueryPrecise = precise_occlusion;

    extensions.shrink_to_fit();
    const char *const before_data = extensions.empty() ? nullptr : extensions.data()[0];
    (void)before_data;
    const auto *old_buf = extensions.data();
    preferred.addFeaturesToEnable(extensions, features);
#if GB_SYNC_UNINSTRUMENTED_STD_VECTOR_ASAN
    if (extensions.data() != old_buf && extensions.capacity() > extensions.size()) {
        __sanitizer_annotate_contiguous_container(
            extensions.data(), extensions.data() + extensions.capacity(),
            extensions.data() + extensions.capacity(), extensions.data() + extensions.size());
    }
#else
    (void)old_buf;
#endif

    auto push_unique = [&](const char *ext) {
        if (std::none_of(extensions.begin(), extensions.end(),
                         [&](const char *e) { return std::strcmp(e, ext) == 0; }))
            extensions.push_back(ext);
    };
    if (want_acquire_unmodified)
        push_unique(VK_EXT_EXTERNAL_MEMORY_ACQUIRE_UNMODIFIED_EXTENSION_NAME);
    if (has_memory_budget)
        push_unique(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
    if (memory_priority_features.memoryPriority) {
        push_unique(VK_EXT_MEMORY_PRIORITY_EXTENSION_NAME);
        has_memory_priority = true;
    }
    if (want_fault && fault_features.deviceFault) {
        fault_features.deviceFaultVendorBinary = VK_FALSE;
        push_unique(VK_EXT_DEVICE_FAULT_EXTENSION_NAME);
    }
    if (can_disable_internal_cache && pipeline_binary_features.pipelineBinaries) {
        push_unique(VK_KHR_PIPELINE_BINARY_EXTENSION_NAME);
        internal_cache_control.disableInternalCache = VK_TRUE;
        internal_cache_control.pNext = features.pNext;
        features.pNext = &internal_cache_control;
    }

    for (auto *cur = static_cast<VkBaseOutStructure *>(features.pNext); cur; cur = cur->pNext) {
        switch (cur->sType) {
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES: {
            auto *f12 = reinterpret_cast<VkPhysicalDeviceVulkan12Features *>(cur);
            f12->timelineSemaphore = VK_TRUE;
            f12->hostQueryReset = VK_TRUE;
            break;
        }
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES: {
            auto *f13 = reinterpret_cast<VkPhysicalDeviceVulkan13Features *>(cur);
            f13->maintenance4 = VK_TRUE;
            break;
        }
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES: {
            auto *f14 = reinterpret_cast<VkPhysicalDeviceVulkan14Features *>(cur);
            f14->maintenance5 = VK_TRUE;
            f14->maintenance6 = VK_TRUE;
            break;
        }
        default:
            break;
        }
    }
}

int GraphiteDevice::make_recorder()
{
    skgpu::graphite::RecorderOptions opts;
    images = sk_make_sp<GraphiteImages>(image_cache);
    opts.fImageProvider = images;
    if (gpu_budget)
        opts.fGpuBudgetInBytes = gpu_budget;
    opts.fRequireOrderedRecordings = true;
    recorder = context->makeRecorder(opts);
    return recorder ? 0 : -ENOMEM;
}

int GraphiteDevice::start(VkInstance instance, VkPhysicalDevice physical, VkDevice device,
                          VkQueue queue, uint32_t family, size_t budget)
{
    gpu_budget = budget;
    if (context)
        return recorder ? 0 : make_recorder();
    skgpu::VulkanBackendContext backend;
    backend.fInstance = instance;
    backend.fPhysicalDevice = physical;
    backend.fDevice = device;
    backend.fQueue = queue;
    backend.fGraphicsQueueIndex = family;
    backend.fDeviceLostContext = loss;
    backend.fDeviceLostProc =
        [](void *ctx, const std::string &, const std::vector<VkDeviceFaultAddressInfoEXT> &,
           const std::vector<VkDeviceFaultVendorInfoEXT> &,
           const std::vector<std::byte> &) { static_cast<DeviceLoss *>(ctx)->mark(); };
    backend.fMaxAPIVersion = VK_API_VERSION_1_4;
    backend.fGetProc = [](const char *name, VkInstance inst, VkDevice dev) {
        return dev ? vkGetDeviceProcAddr(dev, name) : vkGetInstanceProcAddr(inst, name);
    };
    skgpu::VulkanExtensions enabled;
    enabled.init(backend.fGetProc, instance, physical, 0, nullptr,
                 static_cast<uint32_t>(extensions.size()), extensions.data());
    backend.fVkExtensions = &enabled;
    backend.fDeviceFeatures2 = &features;
    backend.fMemoryAllocator = GaybarVulkanMemoryAllocator::Make(
        instance, physical, device, vkGetInstanceProcAddr, vkGetDeviceProcAddr, has_memory_budget,
        has_memory_priority);
    if (!backend.fMemoryAllocator)
        return -ENOMEM;
    ContextOptions options;
    options.fGpuBudgetInBytes = budget;
    options.fPersistentPipelineStorage = pipeline_storage;
    context = ContextFactory::MakeVulkan(backend, options);
    if (!context)
        return -ENOTSUP;
    return make_recorder();
}

static void diagnostic_pattern(SkCanvas *canvas, uint32_t width, uint32_t height,
                               SkColorSpace *color_space)
{
    /* Exercise linear-light compositing, transparent premultiplication and
     * antialiased geometry. Large constant interiors support pixel readback. */
    canvas->clear(SK_ColorTRANSPARENT);
    float w = static_cast<float>(width), h = static_cast<float>(height);
    SkPaint paint;
    paint.setColor(SK_ColorRED);
    canvas->drawRect(SkRect::MakeLTRB(0, 0, w * .75f, h), paint);
    paint.setColor4f({0, 1, 0, .5f}, color_space);
    canvas->drawRect(SkRect::MakeLTRB(w * .25f, 0, w, h), paint);
    paint.setColor(SK_ColorWHITE);
    paint.setAntiAlias(true);
    canvas->drawCircle(w * .5f, h * .5f, h * .15f, paint);
}

GraphiteDevice::~GraphiteDevice()
{
    if (targets)
        std::abort();
    invalidate(true);
}

void GraphiteDevice::invalidate(bool reset_context)
{
    for (auto *t = targets; t; t = t->next)
        t->output.reset();
    if (images)
        images->clear();
    recorder.reset();
    images.reset();
    if (reset_context && context) {
        if (pipeline_storage && (!loss || !loss->observed.load(std::memory_order_acquire)))
            context->syncPipelineData(16u << 20);
        context.reset();
    }
}

static sk_sp<SkColorSpace> output_space(gb_color_encoding encoding)
{
    switch (encoding) {
    case GB_COLOR_SRGB:
        return SkColorSpace::MakeSRGB();
    case GB_COLOR_LINEAR203:
        return SkColorSpace::MakeSRGBLinear();
    case GB_COLOR_SCRGB: {
        /* One source linear unit represents 203 cd/m². One encoded scRGB
         * unit represents 80. A linear gamut matrix preserves signed RGB. */
        static const auto scrgb = [] {
            auto xyz = SkNamedGamut::kSRGB;
            for (auto &row : xyz.vals)
                for (float &v : row)
                    v *= 80.0f / 203.0f;
            return SkColorSpace::MakeRGB(SkNamedTransferFn::kLinear, xyz);
        }();
        return scrgb;
    }
    case GB_COLOR_BT2100: {
        static const auto pq =
            SkColorSpace::MakeRGB(SkNamedTransferFn::kPQ, SkNamedGamut::kRec2020);
        return pq;
    }
    default:
        return nullptr;
    }
}

static SkPixelGeometry gpu_pixel_geometry(uint32_t subpixel)
{
    switch (subpixel) {
    case 2:
        return kRGB_H_SkPixelGeometry;
    case 3:
        return kBGR_H_SkPixelGeometry;
    case 4:
        return kRGB_V_SkPixelGeometry;
    case 5:
        return kBGR_V_SkPixelGeometry;
    default:
        return kUnknown_SkPixelGeometry;
    }
}

int GraphiteDevice::wrap(VkImage image, VkDeviceMemory memory, VkDeviceSize bytes, VkFormat format,
                         VkImageUsageFlags usage, uint32_t width, uint32_t height, uint32_t family,
                         bool recycled, GraphiteBorrow &borrow)
{
    if (borrow.output &&
        borrow.output->props().pixelGeometry() == gpu_pixel_geometry(borrow.subpixel))
        return 0;
    borrow.output.reset();
    if (borrow.textures == UINT64_MAX)
        return -EOVERFLOW;
    VulkanTextureInfo info(VK_SAMPLE_COUNT_1_BIT, skgpu::Mipmapped::kNo, 0, format,
                           VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT, usage,
                           VK_SHARING_MODE_EXCLUSIVE, VK_IMAGE_ASPECT_COLOR_BIT, {});
    skgpu::VulkanAlloc allocation;
    allocation.fMemory = memory;
    allocation.fSize = bytes;
    auto texture = BackendTextures::MakeVulkan(
        SkISize::Make(static_cast<int>(width), static_cast<int>(height)), info,
        recycled ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED,
        recycled ? VK_QUEUE_FAMILY_FOREIGN_EXT : family, image, allocation);
    auto space = output_space(borrow.encoding);
    if (!space)
        return -ENOTSUP;
    if (borrow.encoding != GB_COLOR_LINEAR203 && format != VK_FORMAT_R8G8B8A8_UNORM &&
        format != VK_FORMAT_B8G8R8A8_UNORM) {
        borrow.signal_effect = presentation_effect(borrow.encoding, format);
        if (!borrow.signal_effect)
            return -ENOTSUP;
    }
    ++borrow.textures;
    SkSurfaceProps out_props(0, gpu_pixel_geometry(borrow.subpixel));
    borrow.output = SkSurfaces::WrapBackendTexture(
        recorder.get(), texture, space, &out_props,
        [](void *p) { --static_cast<GraphiteBorrow *>(p)->textures; }, &borrow,
        "Gaybar exported surface");
    if (!borrow.output)
        return -ENOTSUP;
    if (image_cache)
        ++image_cache->wraps;
    if (!borrow.back) {
        borrow.next = targets;
        borrow.back = &targets;
        if (targets)
            targets->back = &borrow.next;
        targets = &borrow;
    }
    return 0;
}

int GraphiteDevice::paint(VkImage image, VkDeviceMemory memory, VkDeviceSize bytes, VkFormat format,
                          VkImageUsageFlags usage, uint32_t width, uint32_t height, uint32_t family,
                          GraphiteSubmission &job, bool recycled, bool wait_semaphore,
                          gb_gpu_draw_fn draw, void *owner, GraphiteBorrow &borrow,
                          gb_render_patch *patch)
{
    context->checkAsyncWorkCompletion();
    if (borrow.failed)
        return -EIO;
    if (borrow.textures == UINT64_MAX || borrow.submissions == UINT64_MAX)
        return -EOVERFLOW;
    int wrapped =
        wrap(image, memory, bytes, format, usage, width, height, family, recycled, borrow);
    if (wrapped)
        return wrapped;
    struct RecordingScope {
        GraphiteDevice *device;
        bool recorded = false, reset_context = false;
        ~RecordingScope()
        {
            if (!recorded)
                device->invalidate(reset_context);
        }
    } scope{this};
    auto output = borrow.output;
    auto srgb = SkColorSpace::MakeSRGB();
    bool partial = patch && patch->visual;
    bool direct = patch && gb_direct_color(borrow.encoding, patch->mode);
    uint64_t layer = partial && gb_scene_layer_mode(patch->mode) ? patch->scene : 0;
    gb_working_stamp prior{}, next{};
    bool rec2020 = borrow.encoding == GB_COLOR_BT2100;
    static const auto wide_linear =
        SkColorSpace::MakeRGB(SkNamedTransferFn::kLinear, SkNamedGamut::kRec2020);
    auto linear = direct ? output : images->working(width, height, layer, rec2020, &prior);
    SkSurfaceProps work_props(0, gpu_pixel_geometry(borrow.subpixel));
    if (!direct && linear && linear->props().pixelGeometry() != work_props.pixelGeometry()) {
        prior = {};
        linear.reset();
    }
    bool fresh = !linear;
    if (fresh)
        linear = SkSurfaces::RenderTarget(
            recorder.get(),
            SkImageInfo::Make(static_cast<int>(width), static_cast<int>(height),
                              kRGBA_F16_SkColorType, kPremul_SkAlphaType,
                              rec2020 ? wide_linear : SkColorSpace::MakeSRGBLinear()),
            skgpu::Mipmapped::kNo, &work_props);
    if (!linear)
        return -ENOMEM;
    if (fresh && image_cache)
        ++image_cache->scratch_builds;
    SkCanvas *canvas = linear->getCanvas();
    bool crop =
        linear->width() != static_cast<int>(width) || linear->height() != static_cast<int>(height);
    SkRect rect = SkRect::MakeWH(static_cast<float>(width), static_cast<float>(height));
    SkAutoCanvasRestore clipping(canvas, crop);
    if (crop)
        canvas->clipRect(rect);
    images->error = 0;
    gb_damage draw_area{.count = GB_DAMAGE_FULL};
    if (direct && partial)
        gb_damage_direct_output(patch, width, height, &draw_area);
    else if (partial)
        gb_damage_working(patch, width, height, &prior, &draw_area, &next);
    else if (direct)
        patch->copied_pixels = 0;
    const gb_canvas destination{
        canvas,
        this,
        [](void *owner, const SkImage *source, uint64_t bytes) {
            auto *d = static_cast<GraphiteDevice *>(owner);
            return d->images->asset(d->recorder.get(), source, bytes).release();
        },
        &draw_area,
        partial && patch->mode == GB_REDRAW_DRAW_RECTS,
        borrow.encoding,
        borrow.subpixel};
    int painted = draw ? draw(owner, &destination) : 0;
    if (painted)
        return painted;
    if (!draw)
        diagnostic_pattern(canvas, width, height, srgb.get());
    clipping.restore();
    sk_sp<SkImage> pixels;
    if (!direct) {
        pixels = SkSurfaces::AsImage(linear);
        if (!pixels)
            return -ENOTSUP;
        SkPaint paint;
        paint.setBlendMode(SkBlendMode::kSrc);
        paint.setColor(SK_ColorWHITE);
        if (borrow.signal_effect) {
            SkRuntimeShaderBuilder builder(borrow.signal_effect);
            builder.child("image") = pixels->makeRawShader(SkSamplingOptions());
            auto shader = builder.makeShader();
            if (!shader)
                return -ENOTSUP;
            paint.setShader(std::move(shader));
        }
        auto *out = output->getCanvas();
        bool clipped = partial && patch->repair.count != GB_DAMAGE_FULL;
        SkRegion region;
        if (clipped && !gb_physical_region(&region, &patch->repair))
            return -ERANGE;
        bool separate = clipped && (patch->mode == GB_REDRAW_COPY_RECTS ||
                                    patch->mode == GB_REDRAW_DRAW_RECTS || !region.isRect());
        SkAutoCanvasRestore out_clip(out, clipped && !separate);
        if (clipped) {
            if (separate) {
                for (SkRegion::Iterator i(region); !i.done(); i.next()) {
                    auto portion = SkRect::Make(i.rect());
                    if (borrow.signal_effect)
                        out->drawRect(portion, paint);
                    else
                        out->drawImageRect(pixels, portion, portion, SkSamplingOptions(), &paint,
                                           SkCanvas::kStrict_SrcRectConstraint);
                }
            } else
                out->clipRegion(region);
        }
        if (!separate && borrow.signal_effect)
            out->drawRect(rect, paint);
        else if (!separate && crop)
            out->drawImageRect(pixels, rect, rect, SkSamplingOptions(), &paint,
                               SkCanvas::kStrict_SrcRectConstraint);
        else if (!separate)
            out->drawImage(pixels, 0, 0, SkSamplingOptions(), &paint);
        out_clip.restore();
    }
    auto recording = recorder->snap();
    if (images->error)
        return images->error;
    if (!recording)
        return -EIO;
    scope.recorded = true;
    auto state = skgpu::MutableTextureStates::MakeVulkan(VK_IMAGE_LAYOUT_GENERAL,
                                                         VK_QUEUE_FAMILY_FOREIGN_EXT);
    BackendSemaphore signals[2];
    signals[0] =
        BackendSemaphores::MakeVulkanTimeline(job.signal, job.signal_value, job.signal_stage);
    size_t num_signals = 1;
    if (job.extra_signal != VK_NULL_HANDLE)
        signals[num_signals++] = BackendSemaphores::MakeVulkanTimeline(
            job.extra_signal, 0, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT);
    InsertRecordingInfo submit;
    BackendSemaphore before;
    if (wait_semaphore && job.wait != VK_NULL_HANDLE) {
        before = BackendSemaphores::MakeVulkanTimeline(job.wait, job.wait_value, job.wait_stage);
        submit.fNumWaitSemaphores = 1;
        submit.fWaitSemaphores = &before;
    }
    submit.fRecording = recording.get();
    submit.fTargetSurface = output.get();
    submit.fTargetTextureState = &state;
    submit.fNumSignalSemaphores = num_signals;
    submit.fSignalSemaphores = signals;
    job.target = &borrow;
    job.pending = true;
    submit.fFinishedContext = &job;
    submit.fFinishedProc = [](void *p, skgpu::CallbackResult result) {
        auto *holder = static_cast<GraphiteSubmission *>(p);
        holder->pending = false;
        auto *held = holder->target;
        --held->submissions;
        held->failed |= result != skgpu::CallbackResult::kSuccess;
    };
    ++borrow.submissions;
    if (!context->insertRecording(submit) || images->error || !context->submit()) {
        scope.recorded = false;
        scope.reset_context = true;
        return -EIO;
    }
    if (pipeline_storage)
        context->syncPipelineData(16u << 20);
    if (pixels)
        images->keep(linear, pixels->textureSize(), layer, rec2020, next);
    return borrow.failed ? -EIO : 0;
}

void GraphiteDevice::retire(GraphiteBorrow &borrow)
{
    if (borrow.back) {
        *borrow.back = borrow.next;
        if (borrow.next)
            borrow.next->back = borrow.back;
        borrow.back = nullptr;
        borrow.next = nullptr;
    }
    borrow.output.reset();
    if (!borrow.textures && !borrow.submissions)
        return;
    context->checkAsyncWorkCompletion();
    if (borrow.textures || borrow.submissions) {
        SubmitInfo wait;
        wait.fSync = SyncToCpu::kYes;
        (void)context->submit(wait);
    }
    if (borrow.textures || borrow.submissions) {
        /* Release any abandoned recording and its texture before destroying
         * borrowed Vulkan handles, including the failed-insertion path. */
        invalidate(true);
    }
    if (borrow.textures || borrow.submissions)
        std::abort();
}
