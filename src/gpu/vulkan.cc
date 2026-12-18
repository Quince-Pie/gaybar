#include "vulkan.h"
#include "vk_icd_scope.h"
#include "vulkan_internal.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <drm_fourcc.h>
#include <fcntl.h>
#include <forward_list>
#include <limits>
#include <memory>
#include <memory_resource>
#include <new>
#include <string>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <tuple>
#include <unistd.h>
#include <vector>
#include <vulkan/vulkan.h>
#include <xf86drm.h>

using namespace gb_vk_detail;

namespace
{
thread_local char last_vk_diag[256] = {};
__attribute__((format(printf, 2, 3))) void set_vk_diag(std::string *slot, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(last_vk_diag, sizeof(last_vk_diag), fmt, ap);
    va_end(ap);
    last_vk_diag[sizeof(last_vk_diag) - 1] = 0;
    if (slot)
        *slot = last_vk_diag;
}
template <class T, class F> int enumerate(std::vector<T> &values, F query)
{
    for (;;) {
        uint32_t n = 0;
        VkResult r = query(&n, nullptr);
        if (r != VK_SUCCESS)
            return result(r);
        values.resize(n);
        if (!n)
            return 0;
        r = query(&n, values.data());
        if (r == VK_INCOMPLETE)
            continue;
        if (r != VK_SUCCESS)
            return result(r);
        values.resize(n);
        return 0;
    }
}
} // namespace

int Card::open()
{
    if (unavailable)
        return unavailable;
    if (current) {
        if (!current->loss.observed.load(std::memory_order_acquire))
            return 0;
        uint64_t due = loss_deadline();
        if (!current->announced || clock_ns() < due)
            return -EAGAIN;
    }
    if (epoch == UINT64_MAX)
        return -EOVERFLOW;
    auto fresh = std::make_shared<Logical>();
    fresh->epoch = ++epoch;
    fresh->loss.pending = pending;
    float priority = 1;
    VkDeviceQueueCreateInfo q{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    q.queueFamilyIndex = family;
    q.queueCount = 1;
    q.pQueuePriorities = &priority;
    auto &graphite = fresh->graphite;
    graphite = std::make_unique<GraphiteDevice>();
    pipeline_storage.set_device(props);
    graphite->pipeline_storage = &pipeline_storage;
    graphite->loss = &fresh->loss;
    graphite->image_cache = image_cache;
    graphite->extensions.assign(std::begin(required), std::end(required));
    graphite->configure(physical, available);
    VkDeviceCreateInfo create{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    create.pNext = &graphite->features;
    create.queueCreateInfoCount = 1;
    create.pQueueCreateInfos = &q;
    create.enabledExtensionCount = static_cast<uint32_t>(graphite->extensions.size());
    create.ppEnabledExtensionNames = graphite->extensions.data();
    VkDevice device = VK_NULL_HANDLE;
    VkResult r = vkCreateDevice(physical, &create, nullptr, &device);
    if (r != VK_SUCCESS) {
        if (r == VK_ERROR_DEVICE_LOST)
            current = fresh;
        else if (current &&
                 (r == VK_ERROR_INITIALIZATION_FAILED || r == VK_ERROR_UNKNOWN ||
                  r == VK_ERROR_OUT_OF_DEVICE_MEMORY || r == VK_ERROR_OUT_OF_HOST_MEMORY)) {
            defer_open();
            return -EAGAIN;
        }
        return fresh->checked(r);
    }
    fresh->device = device;
    vkGetDeviceQueue(device, family, 0, &fresh->queue);
    fresh->memory_fd =
        reinterpret_cast<PFN_vkGetMemoryFdKHR>(vkGetDeviceProcAddr(device, "vkGetMemoryFdKHR"));
    fresh->semaphore_fd = reinterpret_cast<PFN_vkGetSemaphoreFdKHR>(
        vkGetDeviceProcAddr(device, "vkGetSemaphoreFdKHR"));
    fresh->image_modifier = reinterpret_cast<PFN_vkGetImageDrmFormatModifierPropertiesEXT>(
        vkGetDeviceProcAddr(device, "vkGetImageDrmFormatModifierPropertiesEXT"));
    fresh->import_semaphore = reinterpret_cast<PFN_vkImportSemaphoreFdKHR>(
        vkGetDeviceProcAddr(device, "vkImportSemaphoreFdKHR"));
    if (!fresh->memory_fd || !fresh->semaphore_fd || !fresh->import_semaphore ||
        !fresh->image_modifier) {
        set_vk_diag(&diag,
                    "GPU '%s': missing external memory/semaphore/modifier device entrypoints",
                    props.deviceName);
        return -ENOTSUP;
    }
    VkPhysicalDeviceMemoryProperties memory;
    vkGetPhysicalDeviceMemoryProperties(physical, &memory);
    export_types[0] = export_types[1] = 0;
    std::fill(std::begin(heap_size), std::end(heap_size), 0);
    for (uint32_t t = 0; t < memory.memoryTypeCount; ++t) {
        const auto &type = memory.memoryTypes[t];
        const auto &heap = memory.memoryHeaps[type.heapIndex];
        if ((type.propertyFlags &
             (VK_MEMORY_PROPERTY_PROTECTED_BIT | VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT |
              VK_MEMORY_PROPERTY_DEVICE_COHERENT_BIT_AMD)) ||
            (heap.flags & VK_MEMORY_HEAP_TILE_MEMORY_BIT_QCOM))
            continue;
        heap_size[t] = heap.size;
        export_types[(type.propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) ? 0 : 1] |=
            UINT32_C(1) << t;
    }
    current = std::move(fresh);
    retry_at = 0;
    return 0;
}

namespace
{
int card_info(Card &c, VkPhysicalDevice device)
{
    c.physical = device;
    VkPhysicalDeviceDrmPropertiesEXT drm{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT};
    VkPhysicalDeviceProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &drm};
    vkGetPhysicalDeviceProperties2(device, &props);
    c.props = props.properties;
    const char *dname = c.props.deviceName[0] ? c.props.deviceName : "unknown";
    if (c.props.apiVersion < VK_API_VERSION_1_4) {
        set_vk_diag(&c.diag, "GPU '%s': Vulkan API %u.%u < required 1.4", dname,
                    VK_API_VERSION_MAJOR(c.props.apiVersion),
                    VK_API_VERSION_MINOR(c.props.apiVersion));
        return -ENOTSUP;
    }
    std::vector<VkExtensionProperties> extensions;
    int r = enumerate(extensions, [&](uint32_t *n, VkExtensionProperties *p) {
        return vkEnumerateDeviceExtensionProperties(device, nullptr, n, p);
    });
    if (r)
        return r;
    for (auto *name : required)
        if (std::none_of(extensions.begin(), extensions.end(),
                         [&](auto &e) { return !std::strcmp(e.extensionName, name); })) {
            set_vk_diag(&c.diag, "GPU '%s': missing required Vulkan extension %s", dname, name);
            return -ENOTSUP;
        }
    if (!drm.hasRender) {
        set_vk_diag(&c.diag, "GPU '%s': physical device exposes no DRM render node", dname);
        return -ENOTSUP;
    }
    c.render = makedev(drm.renderMajor, drm.renderMinor);
    if (drm.hasPrimary)
        c.primary = makedev(drm.primaryMajor, drm.primaryMinor);
    VkPhysicalDeviceVulkan14Features f14{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES};
    VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
                                         &f14};
    VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
                                         &f13};
    VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f12};
    vkGetPhysicalDeviceFeatures2(device, &f2);
    if (!f12.timelineSemaphore || !f12.hostQueryReset || !f13.synchronization2 ||
        !f13.dynamicRendering || !f13.maintenance4 || !f14.maintenance5 || !f14.maintenance6) {
        set_vk_diag(&c.diag, "GPU '%s': missing required Vulkan 1.4 core feature", dname);
        return -ENOTSUP;
    }
    VkPhysicalDeviceExternalSemaphoreInfo sem{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO};
    sem.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
    VkExternalSemaphoreProperties sp{VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES};
    vkGetPhysicalDeviceExternalSemaphoreProperties(device, &sem, &sp);
    constexpr auto sem_flags =
        VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT | VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT;
    if ((sp.externalSemaphoreFeatures & sem_flags) != sem_flags) {
        set_vk_diag(&c.diag, "GPU '%s': missing SYNC_FD external semaphore import/export", dname);
        return -ENOTSUP;
    }
    VkSemaphoreTypeCreateInfo timeline_type{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
    timeline_type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    VkPhysicalDeviceExternalSemaphoreInfo tsem{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO, &timeline_type};
    tsem.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT;
    VkExternalSemaphoreProperties tsp{VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES};
    vkGetPhysicalDeviceExternalSemaphoreProperties(device, &tsem, &tsp);
    c.timeline_opaque_fd = (tsp.externalSemaphoreFeatures & sem_flags) == sem_flags;
    uint32_t count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(device, &count, nullptr);
    std::vector<VkQueueFamilyProperties> families(count);
    vkGetPhysicalDeviceQueueFamilyProperties(device, &count, families.data());
    auto q = std::find_if(families.begin(), families.begin() + count, [](auto &v) {
        return v.queueCount && (v.queueFlags & VK_QUEUE_GRAPHICS_BIT);
    });
    if (q == families.begin() + count) {
        set_vk_diag(&c.diag, "GPU '%s': no graphics queue family", dname);
        return -ENOTSUP;
    }
    c.family = static_cast<uint32_t>(q - families.begin());
    for (size_t i = 0; i < std::size(backing_formats); ++i) {
        VkDrmFormatModifierPropertiesList2EXT list{
            VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_2_EXT};
        VkFormatProperties2 p{VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, &list};
        vkGetPhysicalDeviceFormatProperties2(device, backing_formats[i], &p);
        std::vector<VkDrmFormatModifierProperties2EXT> entries(list.drmFormatModifierCount);
        if (entries.empty())
            continue;
        list.pDrmFormatModifierProperties = entries.data();
        vkGetPhysicalDeviceFormatProperties2(device, backing_formats[i], &p);
        constexpr auto needed = VK_FORMAT_FEATURE_2_COLOR_ATTACHMENT_BIT |
                                VK_FORMAT_FEATURE_2_COLOR_ATTACHMENT_BLEND_BIT |
                                VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_BIT;
        for (uint32_t j = 0; j < list.drmFormatModifierCount; ++j) {
            auto &m = entries[j];
            if (m.drmFormatModifier != DRM_FORMAT_MOD_INVALID &&
                m.drmFormatModifierPlaneCount >= 1 && m.drmFormatModifierPlaneCount <= 4 &&
                (m.drmFormatModifierTilingFeatures & needed) == needed)
                c.modifiers[i].push_back({m.drmFormatModifier, m.drmFormatModifierPlaneCount, j});
        }
        std::sort(c.modifiers[i].begin(), c.modifiers[i].end(),
                  [](auto &a, auto &b) { return a.value < b.value; });
    }
    c.available = std::move(extensions);
    return 0;
}
int export_support(Card &c, size_t fi, Modifier &m, uint64_t &queries)
{
    if (m.queried)
        return 0;
    VkPhysicalDeviceImageDrmFormatModifierInfoEXT mod{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT};
    mod.drmFormatModifier = m.value;
    mod.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkPhysicalDeviceExternalImageFormatInfo external{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO, &mod};
    external.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    VkPhysicalDeviceImageFormatInfo2 request{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
                                             &external};
    request.format = backing_formats[formats[fi].backing];
    request.type = VK_IMAGE_TYPE_2D;
    request.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
    request.usage = usage;
    VkExternalImageFormatProperties ep{VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};
    VkImageFormatProperties2 props{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, &ep};
    ++queries;
    VkResult r = vkGetPhysicalDeviceImageFormatProperties2(c.physical, &request, &props);
    if (r != VK_SUCCESS && r != VK_ERROR_FORMAT_NOT_SUPPORTED)
        return result(r);
    m.queried = true;
    if (r == VK_SUCCESS) {
        m.limits = props.imageFormatProperties;
        const auto &p = ep.externalMemoryProperties;
        m.exportable = (p.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT) &&
                       (p.compatibleHandleTypes & VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT) &&
                       (m.limits.sampleCounts & VK_SAMPLE_COUNT_1_BIT) && m.limits.maxMipLevels &&
                       m.limits.maxArrayLayers;
    }
    return 0;
}
} // namespace
/* A sampling target need not be a Vulkan producer. Normalize the primary,
 * control or render identity of every identifiable DRM device. Keep the
 * original target on the wire, including unknown remote device identities. */
static void collect_drm_aliases(gb_vk_inventory &inventory)
{
    int count = drmGetDevices2(0, nullptr, 0);
    if (count <= 0)
        return;
    struct Nodes {
        std::vector<drmDevicePtr> devices;
        int count = 0;
        ~Nodes()
        {
            if (count > 0)
                drmFreeDevices(devices.data(), count);
        }
    } nodes;
    nodes.devices.resize(static_cast<size_t>(count));
    nodes.count = drmGetDevices2(0, nodes.devices.data(), count);
    for (int i = 0; i < nodes.count; ++i) {
        auto *dev = nodes.devices[static_cast<size_t>(i)];
        std::array<dev_t, DRM_NODE_MAX> ids{};
        for (unsigned k = 0; k < ids.size(); ++k) {
            struct stat st;
            if ((dev->available_nodes & (1 << k)) && !stat(dev->nodes[k], &st) &&
                S_ISCHR(st.st_mode))
                ids[k] = st.st_rdev;
        }
        dev_t canonical = ids[DRM_NODE_RENDER] ? ids[DRM_NODE_RENDER] : ids[DRM_NODE_PRIMARY];
        for (dev_t id : ids)
            if (id && canonical)
                inventory.drm_aliases.emplace_back(id, canonical);
    }
    std::sort(inventory.drm_aliases.begin(), inventory.drm_aliases.end());
}
extern "C" int gb_vk_inventory_create(gb_vk_inventory **out)
{
    if (!out)
        return -EINVAL;
    last_vk_diag[0] = 0;
    try {
        auto cg = std::make_unique<gb_vk_inventory>();
        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.pApplicationName = "Gaybar";
        app.apiVersion = VK_API_VERSION_1_4;
        VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        info.pApplicationInfo = &app;

        struct MesaScopeGuard {
            gb_vk_mesa_cache_scope scope{};
            MesaScopeGuard()
            {
                gb_vk_mesa_cache_scope_begin(&scope);
            }
            ~MesaScopeGuard()
            {
                gb_vk_mesa_cache_scope_end(&scope);
            }
        } mesa_guard;

        std::string first_rejection;
        int last_err = 0;
        for (unsigned attempt = 0; attempt < 2; ++attempt) {
            gb_vk_icd_scope icd_scope{};
            bool scoped = (attempt == 0) && gb_vk_icd_scope_begin(&icd_scope, "auto");
            VkResult vr = vkCreateInstance(&info, nullptr, &cg->instance);
            gb_vk_icd_scope_end(&icd_scope);
            if (vr != VK_SUCCESS) {
                if (scoped)
                    continue;
                set_vk_diag(nullptr, "vkCreateInstance(Vulkan 1.4) failed (VkResult=%d)", int(vr));
                return result(vr);
            }
            std::vector<VkPhysicalDevice> devices;
            int r = enumerate(devices, [&](uint32_t *n, VkPhysicalDevice *p) {
                return vkEnumeratePhysicalDevices(cg->instance, n, p);
            });
            if (r) {
                if (scoped) {
                    vkDestroyInstance(cg->instance, nullptr);
                    cg->instance = VK_NULL_HANDLE;
                    continue;
                }
                set_vk_diag(nullptr, "vkEnumeratePhysicalDevices failed (%d)", r);
                return r;
            }
            for (auto device : devices) {
                auto c = std::make_unique<Card>();
                c->instance = cg->instance;
                c->image_cache = &cg->image_cache;
                c->pending = &cg->pending_loss;
                r = card_info(*c, device);
                if (r == -ENOTSUP) {
                    if (first_rejection.empty() && !c->diag.empty())
                        first_rejection = c->diag;
                    continue;
                }
                if (r) {
                    last_err = r;
                    break;
                }
                cg->cards.push_back(std::move(c));
            }
            if (last_err)
                return last_err;
            if (!cg->cards.empty() || !scoped) {
                if (devices.empty() && cg->cards.empty()) {
                    set_vk_diag(nullptr, "no Vulkan physical devices available");
                    return -ENODEV;
                }
                break;
            }
            first_rejection.clear();
            vkDestroyInstance(cg->instance, nullptr);
            cg->instance = VK_NULL_HANDLE;
        }
        if (cg->cards.empty()) {
            if (!first_rejection.empty())
                set_vk_diag(nullptr, "%s", first_rejection.c_str());
            else
                set_vk_diag(nullptr, "no Vulkan 1.4 GPU with DRM render node and DMA-BUF support");
            return -ENODEV;
        }
        last_vk_diag[0] = 0;
        collect_drm_aliases(*cg);
        *out = cg.release();
        return 0;
    } catch (const std::bad_alloc &) {
        return -ENOMEM;
    } catch (...) {
        return -EOVERFLOW;
    }
}
extern "C" void gb_vk_inventory_cache_limit(gb_vk_inventory *i, size_t bytes)
{
    if (i)
        i->image_cache.limit(bytes);
}
extern "C" bool gb_vk_inventory_take_loss(gb_vk_inventory *i, gb_gpu_loss *out)
{
    if (!i || !out || !i->pending_loss.load(std::memory_order_acquire) ||
        !i->pending_loss.exchange(false, std::memory_order_acq_rel))
        return false;
    for (const auto &card : i->cards) {
        auto *device = card->current.get();
        if (!device || device->announced || !device->loss.observed.load(std::memory_order_acquire))
            continue;
        device->announced = true;
        card->loss_deadline();
        /* Release only this recorder's textures and working surfaces. Old
         * images keep their original VkDevice through actual retirement. */
        (void)device->drain();
        *out = {uint64_t(card->render), device->epoch};
        i->pending_loss.store(true, std::memory_order_release);
        return true;
    }
    return false;
}
extern "C" bool gb_vk_image_lost(const gb_vk_image *im)
{
    return im && im->owner->loss.observed.load(std::memory_order_acquire);
}
extern "C" int gb_vk_image_drain_lost(gb_vk_image *im)
{
    return im ? im->owner->drain() : -ESTALE;
}
extern "C" void gb_vk_image_confirmed(gb_vk_image *im)
{
    if (im && im->drawn && im->card->current == im->owner && !gb_vk_image_lost(im))
        im->card->delay = 0;
}
extern "C" uint64_t gb_vk_plan_retry_at(const gb_vk_plan *p)
{
    return p ? p->retry_at : 0;
}
extern "C" gb_gpu_cache_metrics gb_vk_inventory_cache_metrics(const gb_vk_inventory *i)
{
    return i ? i->image_cache.metrics() : gb_gpu_cache_metrics{};
}
extern "C" void gb_vk_inventory_drop_layer(gb_vk_inventory *i, uint64_t scene)
{
    if (i)
        for (auto &c : i->cards)
            if (c->current && c->current->graphite && c->current->graphite->images)
                c->current->graphite->images->drop_layer(scene);
}
extern "C" void gb_vk_inventory_destroy(gb_vk_inventory **p)
{
    if (p) {
        delete *p;
        *p = nullptr;
    }
}
extern "C" size_t gb_vk_inventory_count(const gb_vk_inventory *p)
{
    return p ? p->cards.size() : 0;
}
static void dispose_plan(gb_vk_plan *p)
{
    if (!p)
        return;
    auto *offer = p->memory.offer;
    gb_gpu_offer_acquire(offer);
    p->~gb_vk_plan();
    gb_gpu_offer_deallocate(offer, p, sizeof(*p));
    gb_gpu_offer_release(offer);
}
extern "C" int gb_vk_plan_create(gb_vk_plan **out, gb_vk_inventory *catalog, gb_gpu_offer *offer,
                                 uint32_t width, uint32_t height, dev_t render_node,
                                 dev_t sample_node, uint64_t budget)
{
    return gb_vk_plan_color(out, catalog, offer, width, height, render_node, sample_node, budget,
                            gb_color_bit(GB_COLOR_SRGB) | GB_COLOR_TARGET_BYTE_SDR);
}
extern "C" int gb_vk_plan_color(gb_vk_plan **out, gb_vk_inventory *catalog, gb_gpu_offer *offer,
                                uint32_t width, uint32_t height, dev_t render_node,
                                dev_t sample_node, uint64_t budget, uint32_t allowed)
{
    if (!gb_color_target_valid(allowed))
        return -EINVAL;
    if (!out || !catalog || !offer || !width || !height || width > INT32_MAX ||
        height > INT32_MAX || !budget)
        return -EINVAL;
    for (size_t t = 0; t < gb_gpu_offer_tranches(offer); ++t) {
        dev_t target = gb_gpu_offer_tranche(offer, t)->target;
        if (target != canonical_node(catalog, target)) {
            int r = gb_gpu_offer_validate_devices(offer, canonical_node, catalog, nullptr);
            if (r)
                return r;
            break;
        }
    }
    try {
        void *storage;
        int reserved = gb_gpu_offer_allocate(offer, sizeof(gb_vk_plan), &storage);
        if (reserved)
            return reserved;
        std::unique_ptr<gb_vk_plan, decltype(&dispose_plan)> plan(
            new (storage) gb_vk_plan(offer, catalog), dispose_plan);
        plan->width = width;
        plan->height = height;
        plan->budget = budget;
        /* For a given pair the highest advertising allocation tranche is
         * independent of the sampling target. For each sampling device only
         * its first sampling tranche for that pair can win. Establish those
         * two ranks while walking each matching row once per producer. */
        struct Match {
            dev_t sampler;
            size_t tranche;
            uint32_t modifier;
        };
        struct Target {
            dev_t canonical;
        };
        std::pmr::vector<Target> targets(&plan->memory);
        size_t nt = gb_gpu_offer_tranches(offer);
        targets.reserve(nt);
        for (size_t t = 0; t < nt; ++t)
            targets.push_back({canonical_node(catalog, gb_gpu_offer_tranche(offer, t)->target)});
        dev_t sampling_pin = sample_node ? canonical_node(catalog, sample_node) : 0;
        std::pmr::vector<size_t> first(&plan->memory);
        std::pmr::vector<Match> sampling(&plan->memory);
        for (size_t di = 0; di < catalog->cards.size(); ++di) {
            Card &card = *catalog->cards[di];
            if (render_node && card.render != render_node)
                continue;
            for (uint8_t fi = 0; fi < std::size(formats); ++fi) {
                gb_color_encoding encoding;
                uint8_t quality;
                if (!gb_gpu_select_encoding(formats[fi].drm, allowed, &encoding, &quality))
                    continue;
                const auto &mods = card.modifiers[formats[fi].backing];
                if (mods.empty())
                    continue;
                first.assign(mods.size(), SIZE_MAX);
                sampling.clear();
                for (size_t t = 0; t < nt; ++t) {
                    const auto *tranche = gb_gpu_offer_tranche(offer, t);
                    if (!(tranche->flags & (GB_GPU_SAMPLING | GB_GPU_SCANOUT)))
                        continue;
                    size_t count = 0;
                    const auto *pairs = gb_gpu_offer_pairs(offer, t, &count);
                    if (!count)
                        continue;
                    auto pair =
                        std::lower_bound(pairs, pairs + count, formats[fi].drm,
                                         [](const auto &p, uint32_t f) { return p.format < f; });
                    size_t m = 0;
                    while (pair != pairs + count && pair->format == formats[fi].drm &&
                           m < mods.size()) {
                        uint64_t key = gb_gpu_modifier(*pair);
                        if (key < mods[m].value) {
                            ++pair;
                            continue;
                        }
                        if (key > mods[m].value) {
                            ++m;
                            continue;
                        }
                        if (first[m] == SIZE_MAX)
                            first[m] = t;
                        if ((tranche->flags & GB_GPU_SAMPLING) &&
                            (!sampling_pin || targets[t].canonical == sampling_pin))
                            sampling.push_back({targets[t].canonical, t, static_cast<uint32_t>(m)});
                        ++pair;
                        ++m;
                    }
                }
                std::sort(sampling.begin(), sampling.end(), [](auto &a, auto &b) {
                    return std::tie(a.modifier, a.sampler, a.tranche) <
                           std::tie(b.modifier, b.sampler, b.tranche);
                });
                for (size_t k = 0; k < sampling.size(); ++k) {
                    auto x = sampling[k];
                    if (k && sampling[k - 1].modifier == x.modifier &&
                        sampling[k - 1].sampler == x.sampler)
                        continue;
                    size_t allocation = first[x.modifier];
                    unsigned local =
                        (card.render == targets[allocation].canonical) + (card.render == x.sampler);
                    plan->choices.push_back({allocation, x.tranche, static_cast<uint32_t>(di),
                                             x.modifier, fi, static_cast<uint8_t>(2 - local),
                                             quality});
                }
            }
        }
        std::sort(plan->choices.begin(), plan->choices.end(), [](const Choice &a, const Choice &b) {
            return a.group() != b.group() ? a.group() < b.group() : a.modifier < b.modifier;
        });
        if (plan->choices.empty()) {
            bool matched_node = !render_node;
            for (const auto &c : catalog->cards)
                matched_node |= (c->render == render_node);
            if (!matched_node)
                set_vk_diag(&catalog->diag,
                            "configured DRM render_node (%u:%u) matches no Vulkan 1.4 GPU",
                            major(render_node), minor(render_node));
            else
                set_vk_diag(&catalog->diag,
                            "GPU '%s': no DRM format/modifier intersection with compositor "
                            "linux-dmabuf-v1 feedback",
                            catalog->cards[0]->props.deviceName);
        }
        plan->allowed = allowed;
        *out = plan.release();
        return 0;
    } catch (const BudgetExceeded &) {
        return -ENOSPC;
    } catch (const std::bad_alloc &) {
        return -ENOMEM;
    } catch (...) {
        return -EOVERFLOW;
    }
}
extern "C" void gb_vk_plan_destroy(gb_vk_plan **p)
{
    if (p) {
        dispose_plan(*p);
        *p = nullptr;
    }
}
extern "C" gb_gpu_attempts gb_vk_plan_stats(const gb_vk_plan *p)
{
    return p ? p->stats : gb_gpu_attempts{};
}
extern "C" const gb_gpu_image_info *gb_vk_image_info(const gb_vk_image *p)
{
    return p ? &p->info : nullptr;
}
extern "C" void gb_vk_image_destroy(gb_vk_image **p)
{
    if (p) {
        delete *p;
        *p = nullptr;
    }
}

namespace
{
static void next_size(gb_vk_plan &p)
{
    auto first = p.choices.data(), last = first + p.deferred;
    if (!p.next_deferred) {
        auto minimum = std::min_element(first, last, [](const Choice &a, const Choice &b) {
            return a.allocation < b.allocation;
        });
        std::rotate(first, minimum, minimum + 1);
    } else if (p.next_deferred == 1)
        sort_sizes(first + 1, p.deferred - 1);
    Choice c = first[p.next_deferred++];
    p.current.card = c.card;
    p.current.format = c.format;
    p.current.sampling = c.sampling;
    const auto &m = p.catalog->cards[c.card]->modifiers[formats[c.format].backing][c.modifier];
    p.modifier = m.value;
    p.attempted_types = c.attempted;
    p.active = p.fallback = true;
}
/* Returns one export, zero to continue the cursor, or a terminal error. */
int allocate_next(gb_vk_plan &p, gb_vk_image **out, int *fd)
{
    Group &g = p.current;
    if (!p.active && g.modifiers.empty() && p.at == p.choices.size() &&
        p.next_deferred < p.deferred)
        next_size(p);
    if (!p.active && g.modifiers.empty()) {
        if (p.at == p.choices.size())
            return 0;
        const Choice key = p.choices[p.at];
        g.card = key.card;
        g.format = key.format;
        g.sampling = key.sampling;
        p.singles = false;
        do {
            auto &card = *p.catalog->cards[g.card];
            auto &m = card.modifiers[formats[g.format].backing][p.choices[p.at++].modifier];
            int r = export_support(card, g.format, m, p.stats.property_queries);
            if (r)
                return r;
            if (m.exportable && p.width <= m.limits.maxExtent.width &&
                p.height <= m.limits.maxExtent.height)
                g.modifiers.push_back(m.value);
        } while (p.at < p.choices.size() && p.choices[p.at].group() == key.group());
        if (g.modifiers.empty())
            return 0;
        const auto &group_mods = p.catalog->cards[g.card]->modifiers[formats[g.format].backing];
        auto mod_rank = [&group_mods](uint64_t val) {
            auto it = std::lower_bound(group_mods.begin(), group_mods.end(), val,
                                       [](const Modifier &a, uint64_t v) { return a.value < v; });
            return it != group_mods.end() && it->value == val ? it->rank : UINT32_MAX;
        };
        std::sort(g.modifiers.begin(), g.modifiers.end(), [&](uint64_t a, uint64_t b) {
            uint32_t ra = mod_rank(a), rb = mod_rank(b);
            return ra != rb ? ra < rb : a < b;
        });
        ++p.stats.groups;
    }
    Card &card = *p.catalog->cards[g.card];
    int r = card.open();
    if (r) {
        if (r == -EAGAIN || r == -EOWNERDEAD) {
            uint64_t due = card.loss_deadline();
            if (!p.retry_at || due < p.retry_at)
                p.retry_at = due;
        } else if (r == -ENOTSUP || r == -ENODEV)
            p.unavailable = card.unavailable = r;
        else
            return r;
        g.modifiers.clear();
        p.active = false;
        return 0;
    }
    Logical &c = *card.current;
    auto image = std::make_unique<gb_vk_image>();
    image->card = &card;
    image->owner = card.current;
    image->info.device_epoch = c.epoch;
    VkImageDrmFormatModifierListCreateInfoEXT list{
        VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT};
    list.drmFormatModifierCount =
        p.active || p.singles ? 1 : static_cast<uint32_t>(g.modifiers.size());
    list.pDrmFormatModifiers = p.active ? &p.modifier : g.modifiers.data();
    VkExternalMemoryImageCreateInfo ext{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, &list};
    ext.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &ext};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = backing_formats[formats[g.format].backing];
    ci.extent = {p.width, p.height, 1};
    ci.mipLevels = ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
    ci.usage = usage;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkResult vr = vkCreateImage(c.device, &ci, nullptr, &image->image);
    if (vr != VK_SUCCESS) {
        p.stats.vk_result = vr;
        if (vr != VK_ERROR_FORMAT_NOT_SUPPORTED && vr != VK_ERROR_OUT_OF_DEVICE_MEMORY &&
            vr != VK_ERROR_INVALID_DRM_FORMAT_MODIFIER_PLANE_LAYOUT_EXT)
            return c.checked(vr);
        if (p.active)
            p.active = false;
        else if (list.drmFormatModifierCount > 1)
            p.singles = true;
        else
            g.modifiers.erase(g.modifiers.begin());
        return 0;
    }
    VkImageDrmFormatModifierPropertiesEXT mp{
        VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_PROPERTIES_EXT};
    vr = c.image_modifier(c.device, image->image, &mp);
    if (vr != VK_SUCCESS) {
        p.stats.vk_result = vr;
        return c.checked(vr);
    }
    if (!p.active) {
        auto m = std::find(g.modifiers.begin(), g.modifiers.end(), mp.drmFormatModifier);
        if (m == g.modifiers.end())
            return -EPROTO;
        g.modifiers.erase(m);
        p.modifier = mp.drmFormatModifier;
        p.attempted_types = 0;
        p.active = true;
    } else if (p.modifier != mp.drmFormatModifier)
        return -EPROTO;
    auto &mods = card.modifiers[formats[g.format].backing];
    auto m = std::lower_bound(mods.begin(), mods.end(), p.modifier,
                              [](auto &a, uint64_t v) { return a.value < v; });
    if (m == mods.end() || m->value != p.modifier)
        return -EPROTO;
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(c.device, image->image, &req);
    uint32_t types =
        req.memoryTypeBits & (card.export_types[0] | card.export_types[1]) & ~p.attempted_types;
    for (uint32_t check = types; check; check &= check - 1) {
        unsigned t = std::countr_zero(check);
        if (req.size > card.heap_size[t])
            types &= ~(UINT32_C(1) << t);
    }
    if (!types) {
        p.active = false;
        return 0;
    }
    auto &i = image->info;
    i.format = formats[g.format].drm;
    uint8_t quality;
    if (!gb_gpu_select_encoding(i.format, p.allowed, &i.encoding, &quality))
        abort();
    if (req.size > p.budget || (!p.fallback && req.size > p.preferred)) {
        uint64_t &charge = p.excluded[quality];
        if (!charge || req.size < charge)
            charge = req.size;
    }
    if (req.size > p.budget) {
        if (!p.needed || req.size < p.needed)
            p.needed = req.size;
        ++p.stats.over_budget;
        p.active = false;
        return 0;
    }
    if (!p.fallback && req.size > p.preferred) {
        /* Each selected modifier consumes one member of a group already
         * taken from the directory. The prefix can hold every deferral. */
        if (p.deferred >= p.at)
            abort();
        p.choices[p.deferred++] = {.allocation = (size_t)req.size,
                                   .sampling = g.sampling,
                                   .card = g.card,
                                   .modifier = (uint32_t)(m - mods.begin()),
                                   .format = (uint8_t)g.format,
                                   .locality = 0,
                                   .attempted = p.attempted_types};
        p.active = false;
        return 0;
    }
    i.modifier = p.modifier;
    i.allocation_bytes = req.size;
    i.renderer = card.render;
    i.sampler = gb_gpu_offer_tranche(p.memory.offer, g.sampling)->target;
    for (unsigned tier = 0; tier < quality; ++tier)
        if (p.excluded[tier] && (!i.upgrade_bytes || p.excluded[tier] < i.upgrade_bytes))
            i.upgrade_bytes = p.excluded[tier];
    image->vk = ci.format;
    image->borrow.encoding = i.encoding;
    i.width = p.width;
    i.height = p.height;
    i.plane_count = m->planes;
    std::memcpy(i.device_name, card.props.deviceName, sizeof(i.device_name));
    i.device_name[sizeof(i.device_name) - 1] = 0;
    for (uint32_t k = 0; k < i.plane_count; ++k) {
        VkImageSubresource plane{
            static_cast<VkImageAspectFlags>(VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT) << k, 0, 0};
        VkSubresourceLayout layout;
        vkGetImageSubresourceLayout(c.device, image->image, &plane, &layout);
        if (layout.offset > UINT32_MAX || layout.rowPitch > UINT32_MAX) {
            p.active = false;
            return 0;
        }
        i.planes[k] = {static_cast<uint32_t>(layout.offset),
                       static_cast<uint32_t>(layout.rowPitch)};
    }
    VkMemoryDedicatedAllocateInfo dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    dedicated.image = image->image;
    VkExportMemoryAllocateInfo exportable{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO,
                                          &dedicated};
    exportable.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &exportable};
    alloc.allocationSize = req.size;
    for (uint32_t mask : card.export_types)
        for (uint32_t left = types & mask; left; left &= left - 1) {
            uint32_t t = std::countr_zero(left);
            uint32_t bit = UINT32_C(1) << t;
            p.attempted_types |= bit;
            alloc.memoryTypeIndex = t;
            ++p.stats.allocations;
            vr = vkAllocateMemory(c.device, &alloc, nullptr, &image->memory);
            if (vr != VK_SUCCESS) {
                p.stats.vk_result = vr;
                if (vr == VK_ERROR_OUT_OF_DEVICE_MEMORY || vr == VK_ERROR_INVALID_EXTERNAL_HANDLE)
                    continue;
                return c.checked(vr);
            }
            vr = vkBindImageMemory(c.device, image->image, image->memory, 0);
            if (vr != VK_SUCCESS) {
                p.stats.vk_result = vr;
                return c.checked(vr);
            }
            VkMemoryGetFdInfoKHR get{VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR};
            get.memory = image->memory;
            get.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
            int exported = -1;
            vr = c.memory_fd(c.device, &get, &exported);
            if (vr != VK_SUCCESS) {
                p.stats.vk_result = vr;
                return vr == VK_ERROR_INVALID_EXTERNAL_HANDLE ? 0 : c.checked(vr);
            }
            if (exported < 0)
                return -EPROTO;
            i.memory_type = t;
            *out = image.release();
            *fd = exported;
            return 1;
        }
    p.active = false;
    return 0;
}
} // namespace
extern "C" int gb_vk_plan_next(gb_vk_plan *p, gb_vk_image **out, int *fd)
{
    if (!p || !out || !fd)
        return -EINVAL;
    try {
        /* The preceding candidate may have failed during Graphite wrapping,
         * after allocate_next had already transferred its image. */
        if (p->current.card != UINT32_MAX) {
            auto &card = *p->catalog->cards[p->current.card];
            if (card.current && card.current->loss.observed.load(std::memory_order_acquire)) {
                uint64_t due = card.loss_deadline();
                if (!p->retry_at || due < p->retry_at)
                    p->retry_at = due;
            }
        }
        while (p->at < p->choices.size() || !p->current.modifiers.empty() || p->active ||
               p->next_deferred < p->deferred) {
            int r = allocate_next(*p, out, fd);
            if (r == -EOWNERDEAD && p->current.card != UINT32_MAX) {
                uint64_t due = p->catalog->cards[p->current.card]->loss_deadline();
                if (!p->retry_at || due < p->retry_at)
                    p->retry_at = due;
                p->current.modifiers.clear();
                p->active = false;
                continue;
            }
            if (r == -ENODEV && p->current.card != UINT32_MAX) {
                p->catalog->cards[p->current.card]->unavailable = r;
                p->unavailable = r;
                p->current.modifiers.clear();
                p->active = false;
                continue;
            }
            if (r)
                return r;
        }
        int fin = p->retry_at ? -EAGAIN : p->unavailable;
        if (!fin && p->catalog && p->catalog->diag.empty() && !p->catalog->cards.empty())
            set_vk_diag(&p->catalog->diag,
                        "GPU '%s': no exportable DMA-BUF modifier candidate satisfied image "
                        "limits/budget",
                        p->catalog->cards[0]->props.deviceName);
        return fin;
    } catch (const BudgetExceeded &) {
        return -ENOSPC;
    } catch (const std::bad_alloc &) {
        return -ENOMEM;
    } catch (...) {
        return -EOVERFLOW;
    }
}
extern "C" int gb_vk_image_clear(gb_vk_image *im, const float rgba[4], int *sync_file)
{
    if (!im || !rgba || !sync_file || im->commands || im->view || im->submitted)
        return -EINVAL;
    Logical &c = *im->owner;
    if (gb_vk_image_lost(im))
        return -EOWNERDEAD;
    VkDevice d = c.device;
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = im->image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = im->vk;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkResult r = vkCreateImageView(d, &vi, nullptr, &im->view);
    if (r != VK_SUCCESS)
        return c.checked(r);
    VkCommandPoolCreateInfo pool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pool.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    pool.queueFamilyIndex = im->card->family;
    r = vkCreateCommandPool(d, &pool, nullptr, &im->commands);
    if (r != VK_SUCCESS)
        return c.checked(r);
    VkCommandBufferAllocateInfo alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    alloc.commandPool = im->commands;
    alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    alloc.commandBufferCount = 1;
    VkCommandBuffer cmd;
    r = vkAllocateCommandBuffers(d, &alloc, &cmd);
    if (r != VK_SUCCESS)
        return c.checked(r);
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    r = vkBeginCommandBuffer(cmd, &begin);
    if (r != VK_SUCCESS)
        return c.checked(r);
    VkImageMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    barrier.image = im->image;
    barrier.subresourceRange = vi.subresourceRange;
    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    barrier.dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
    barrier.dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
    VkDependencyInfo dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dependency.imageMemoryBarrierCount = 1;
    dependency.pImageMemoryBarriers = &barrier;
    vkCmdPipelineBarrier2(cmd, &dependency);
    VkRenderingAttachmentInfo attachment{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    attachment.imageView = im->view;
    attachment.imageLayout = barrier.newLayout;
    attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    std::memcpy(attachment.clearValue.color.float32, rgba, 4 * sizeof(float));
    VkRenderingInfo rendering{VK_STRUCTURE_TYPE_RENDERING_INFO};
    rendering.renderArea.extent = {im->info.width, im->info.height};
    rendering.layerCount = 1;
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachments = &attachment;
    vkCmdBeginRendering(cmd, &rendering);
    vkCmdEndRendering(cmd);
    barrier.srcStageMask = barrier.dstStageMask;
    barrier.srcAccessMask = barrier.dstAccessMask;
    barrier.dstStageMask = VK_PIPELINE_STAGE_2_NONE;
    barrier.dstAccessMask = 0;
    barrier.oldLayout = barrier.newLayout;
    barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    barrier.srcQueueFamilyIndex = im->card->family;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT;
    vkCmdPipelineBarrier2(cmd, &dependency);
    r = vkEndCommandBuffer(cmd);
    if (r != VK_SUCCESS)
        return c.checked(r);
    VkExportSemaphoreCreateInfo se{VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO};
    se.handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
    VkSemaphoreCreateInfo sc{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &se};
    r = vkCreateSemaphore(d, &sc, nullptr, &im->semaphore);
    if (r != VK_SUCCESS)
        return c.checked(r);
    VkFenceCreateInfo fc{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    r = vkCreateFence(d, &fc, nullptr, &im->fence);
    if (r != VK_SUCCESS)
        return c.checked(r);
    VkCommandBufferSubmitInfo cb{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cb.commandBuffer = cmd;
    VkSemaphoreSubmitInfo signal{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    signal.semaphore = im->semaphore;
    signal.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    VkSubmitInfo2 submit{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    submit.commandBufferInfoCount = 1;
    submit.pCommandBufferInfos = &cb;
    submit.signalSemaphoreInfoCount = 1;
    submit.pSignalSemaphoreInfos = &signal;
    r = vkQueueSubmit2(c.queue, 1, &submit, im->fence);
    if (r != VK_SUCCESS)
        return c.checked(r);
    im->submitted = true;
    VkSemaphoreGetFdInfoKHR get{VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR};
    get.semaphore = im->semaphore;
    get.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
    int fd;
    r = c.semaphore_fd(d, &get, &fd);
    if (r != VK_SUCCESS)
        return c.checked(r);
    *sync_file = fd;
    return 0;
}
extern "C" void gb_vk_plan_budget(gb_vk_plan *p, uint64_t available)
{
    if (p)
        p->budget = available;
}
extern "C" void gb_vk_plan_preference(gb_vk_plan *p, uint64_t preferred)
{
    if (p)
        p->preferred = preferred;
}
extern "C" uint64_t gb_vk_plan_needed(const gb_vk_plan *p)
{
    return p ? p->needed : 0;
}
extern "C" void gb_vk_image_set_subpixel(gb_vk_image *im, uint32_t subpixel)
{
    if (im && subpixel <= 5)
        im->borrow.subpixel = subpixel;
}
extern "C" const char *gb_vk_last_diagnostic(void)
{
    return last_vk_diag;
}
extern "C" const char *gb_vk_inventory_diagnostic(const gb_vk_inventory *i)
{
    if (i && !i->diag.empty())
        return i->diag.c_str();
    return last_vk_diag;
}
extern "C" int gb_vk_image_prepare(gb_vk_image *im, size_t budget)
{
    if (!im || !budget || im->drawn || im->submitted)
        return -EINVAL;
    if (im->info.encoding != GB_COLOR_LINEAR203 &&
        uint64_t(im->info.width) * im->info.height > budget / 8)
        return -ENOSPC;
    try {
        Logical &c = *im->owner;
        if (gb_vk_image_lost(im))
            return -EOWNERDEAD;
        int r = c.graphite->start(im->card->instance, im->card->physical, c.device, c.queue,
                                  im->card->family, budget);
        if (!r)
            r = c.graphite->wrap(im->image, im->memory, im->info.allocation_bytes, im->vk, usage,
                                 im->info.width, im->info.height, im->card->family, false,
                                 im->borrow);
        return c.checked_scene(r);
    } catch (const std::bad_alloc &) {
        return -ENOMEM;
    } catch (...) {
        return -EIO;
    }
}
extern "C" int gb_vk_image_bind_timelines(gb_vk_image *im, int acquire_fd, int release_fd)
{
    if (!im || acquire_fd < 0 || release_fd < 0 || im->submitted || im->acquire_timeline ||
        im->release_timeline)
        return -EINVAL;
    if (gb_vk_image_lost(im))
        return -EOWNERDEAD;
    if (!im->card->timeline_opaque_fd)
        return -ENOTSUP;
    Logical &c = *im->owner;
    int dup_acq = fcntl(acquire_fd, F_DUPFD_CLOEXEC, 0);
    if (dup_acq < 0)
        return -errno;
    int dup_rel = fcntl(release_fd, F_DUPFD_CLOEXEC, 0);
    if (dup_rel < 0) {
        close(dup_acq);
        return -errno;
    }
    VkSemaphoreTypeCreateInfo type_info{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
    type_info.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    type_info.initialValue = 0;
    VkSemaphoreCreateInfo sc{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &type_info};
    VkSemaphore acq = VK_NULL_HANDLE, rel = VK_NULL_HANDLE;
    VkResult vr = vkCreateSemaphore(c.device, &sc, nullptr, &acq);
    if (vr == VK_SUCCESS)
        vr = vkCreateSemaphore(c.device, &sc, nullptr, &rel);
    if (vr != VK_SUCCESS) {
        if (acq)
            vkDestroySemaphore(c.device, acq, nullptr);
        close(dup_acq);
        close(dup_rel);
        return c.checked(vr);
    }
    VkImportSemaphoreFdInfoKHR imp{VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR};
    imp.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT;
    imp.semaphore = acq;
    imp.fd = dup_acq;
    vr = c.import_semaphore(c.device, &imp);
    if (vr != VK_SUCCESS) {
        close(dup_acq);
        close(dup_rel);
        vkDestroySemaphore(c.device, acq, nullptr);
        vkDestroySemaphore(c.device, rel, nullptr);
        return c.checked(vr);
    }
    imp.semaphore = rel;
    imp.fd = dup_rel;
    vr = c.import_semaphore(c.device, &imp);
    if (vr != VK_SUCCESS) {
        close(dup_rel);
        vkDestroySemaphore(c.device, acq, nullptr);
        vkDestroySemaphore(c.device, rel, nullptr);
        return c.checked(vr);
    }
    im->acquire_timeline = acq;
    im->release_timeline = rel;
    return 0;
}
extern "C" int gb_vk_image_render_timeline(gb_vk_image *im, size_t budget, uint64_t wait_point,
                                           uint64_t signal_point, gb_gpu_draw_fn draw, void *owner,
                                           gb_render_patch *patch, int *trial_sync_file)
{
    if (!im || !budget || !signal_point || im->submitted || !im->acquire_timeline ||
        !im->release_timeline)
        return -EINVAL;
    if (trial_sync_file)
        *trial_sync_file = -1;
    if ((!patch || !gb_direct_color(im->info.encoding, patch->mode)) &&
        static_cast<uint64_t>(im->info.width) * im->info.height > budget / 8)
        return -ENOSPC;
    try {
        Logical &c = *im->owner;
        if (gb_vk_image_lost(im))
            return -EOWNERDEAD;
        int r = c.graphite->start(im->card->instance, im->card->physical, c.device, c.queue,
                                  im->card->family, budget);
        if ((r = c.checked_scene(r)))
            return r;
        c.graphite->context->checkAsyncWorkCompletion();
        if (gb_vk_image_lost(im))
            return -EOWNERDEAD;
        auto it = std::find_if(im->recordings.begin(), im->recordings.end(),
                               [](const auto &job) { return !job.pending; });
        auto &job = it == im->recordings.end() ? im->recordings.emplace_front() : *it;
        if (trial_sync_file && !job.trial_semaphore) {
            VkExportSemaphoreCreateInfo external{VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO};
            external.handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
            VkSemaphoreCreateInfo create{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &external};
            VkResult vr = vkCreateSemaphore(c.device, &create, nullptr, &job.trial_semaphore);
            if (vr != VK_SUCCESS)
                return c.checked(vr);
        }
        job.wait = wait_point ? im->release_timeline : VK_NULL_HANDLE;
        job.wait_value = wait_point;
        job.wait_stage =
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT;
        job.signal = im->acquire_timeline;
        job.signal_value = signal_point;
        job.signal_stage = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        job.extra_signal = trial_sync_file ? job.trial_semaphore : VK_NULL_HANDLE;
        r = c.graphite->paint(im->image, im->memory, im->info.allocation_bytes, im->vk, usage,
                              im->info.width, im->info.height, im->card->family, job, im->drawn,
                              wait_point != 0, draw, owner, im->borrow, patch);
        if ((r = c.checked_scene(r)))
            return r;
        im->drawn = true;
        if (trial_sync_file) {
            VkSemaphoreGetFdInfoKHR get{VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR};
            get.semaphore = job.trial_semaphore;
            get.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
            return c.checked(c.semaphore_fd(c.device, &get, trial_sync_file));
        }
        return 0;
    } catch (const std::bad_alloc &) {
        return -ENOMEM;
    } catch (...) {
        return -EIO;
    }
}
extern "C" int gb_vk_image_render(gb_vk_image *im, size_t budget, bool recycle, int prior,
                                  gb_gpu_draw_fn draw, void *owner, int *sync_file)
{
    return gb_vk_image_render_patch(im, budget, recycle, prior, draw, owner, nullptr, sync_file);
}
extern "C" int gb_vk_image_render_patch(gb_vk_image *im, size_t budget, bool recycle, int prior,
                                        gb_gpu_draw_fn draw, void *owner, gb_render_patch *patch,
                                        int *sync_file)
{
    if (!im || !sync_file || !budget || im->submitted || (!recycle && prior != -1) || prior < -1 ||
        recycle != im->drawn)
        return -EINVAL;
    if ((!patch || !gb_direct_color(im->info.encoding, patch->mode)) &&
        static_cast<uint64_t>(im->info.width) * im->info.height > budget / 8)
        return -ENOSPC;
    try {
        Logical &c = *im->owner;
        if (gb_vk_image_lost(im))
            return -EOWNERDEAD;
        int r = c.graphite->start(im->card->instance, im->card->physical, c.device, c.queue,
                                  im->card->family, budget);
        if ((r = c.checked_scene(r)))
            return r;
        c.graphite->context->checkAsyncWorkCompletion();
        if (gb_vk_image_lost(im))
            return -EOWNERDEAD;
        auto it = std::find_if(im->recordings.begin(), im->recordings.end(),
                               [](const auto &job) { return !job.pending; });
        auto &job = it == im->recordings.end() ? im->recordings.emplace_front() : *it;
        VkExportSemaphoreCreateInfo external{VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO};
        external.handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
        VkSemaphoreCreateInfo create{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &external};
        if (!job.signal || job.signal == im->acquire_timeline) {
            job.signal = VK_NULL_HANDLE;
            VkResult vr = vkCreateSemaphore(c.device, &create, nullptr, &job.signal);
            if (vr != VK_SUCCESS)
                return c.checked(vr);
        }
        if (recycle) {
            if (!job.wait || job.wait == im->release_timeline) {
                job.wait = VK_NULL_HANDLE;
                VkSemaphoreCreateInfo local{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
                VkResult vr = vkCreateSemaphore(c.device, &local, nullptr, &job.wait);
                if (vr != VK_SUCCESS)
                    return c.checked(vr);
            }
            int owned = prior < 0 ? -1 : fcntl(prior, F_DUPFD_CLOEXEC, 0);
            if (prior >= 0 && owned < 0)
                return -errno;
            VkImportSemaphoreFdInfoKHR import{VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR};
            import.semaphore = job.wait;
            import.flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT;
            import.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
            import.fd = owned;
            VkResult vr = c.import_semaphore(c.device, &import);
            if (vr != VK_SUCCESS) {
                if (owned >= 0)
                    close(owned);
                return c.checked(vr);
            }
        }
        job.wait_value = 0;
        job.signal_value = 0;
        job.wait_stage =
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT;
        job.signal_stage = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        job.extra_signal = VK_NULL_HANDLE;
        r = c.graphite->paint(im->image, im->memory, im->info.allocation_bytes, im->vk, usage,
                              im->info.width, im->info.height, im->card->family, job, recycle,
                              recycle, draw, owner, im->borrow, patch);
        if ((r = c.checked_scene(r)))
            return r;
        VkSemaphoreGetFdInfoKHR get{VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR};
        get.semaphore = job.signal;
        get.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
        im->drawn = true;
        return c.checked(c.semaphore_fd(c.device, &get, sync_file));
    } catch (const std::bad_alloc &) {
        return -ENOMEM;
    } catch (...) {
        return -EIO;
    }
}

extern "C" int gb_vk_image_render_probe(gb_vk_image *im, size_t budget, int *sync_file)
{
    return gb_vk_image_render(im, budget, false, -1, nullptr, nullptr, sync_file);
}
