#include "device.h"
#include "gpu/vk_icd_scope.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#define GB_SPIRV_BLOB __attribute__((section(".rodata.spirv"), aligned(4)))

GB_SPIRV_BLOB static const unsigned char spv_copy[] = {
#embed "copy.spv"
};
GB_SPIRV_BLOB static const unsigned char spv_down[] = {
#embed "down.spv"
};
GB_SPIRV_BLOB static const unsigned char spv_std_vert1[] = {
#embed "std_vert1.spv"
};
GB_SPIRV_BLOB static const unsigned char spv_sdf_filter_vert[] = {
#embed "sdf_filter_vert.spv"
};
GB_SPIRV_BLOB static const unsigned char spv_fixed_vert[] = {
#embed "fixed_vert.spv"
};
GB_SPIRV_BLOB static const unsigned char spv_capture4[] = {
#embed "capture4.spv"
};
GB_SPIRV_BLOB static const unsigned char spv_capture6[] = {
#embed "capture6.spv"
};
GB_SPIRV_BLOB static const unsigned char spv_capture8[] = {
#embed "capture8.spv"
};
GB_SPIRV_BLOB static const unsigned char spv_copy_frag[] = {
#embed "copy_frag.spv"
};
GB_SPIRV_BLOB static const unsigned char spv_glass[] = {
#embed "glass.spv"
};
GB_SPIRV_BLOB static const unsigned char spv_glass_no_bleed[] = {
#embed "glass_no_bleed.spv"
};
GB_SPIRV_BLOB static const unsigned char spv_face[] = {
#embed "face.spv"
};
GB_SPIRV_BLOB static const unsigned char spv_face_aa[] = {
#embed "face_aa.spv"
};
GB_SPIRV_BLOB static const unsigned char spv_key_corner[] = {
#embed "key_corner.spv"
};
GB_SPIRV_BLOB static const unsigned char spv_key_edge[] = {
#embed "key_edge.spv"
};
GB_SPIRV_BLOB static const unsigned char spv_variable_blur_vert[] = {
#embed "variable_blur_vert.spv"
};
GB_SPIRV_BLOB static const unsigned char spv_glass_tex[] = {
#embed "glass_tex.spv"
};
GB_SPIRV_BLOB static const unsigned char spv_glass_tex_no_bleed[] = {
#embed "glass_tex_no_bleed.spv"
};
GB_SPIRV_BLOB static const unsigned char spv_sdf_corner[] = {
#embed "sdf_corner.spv"
};
GB_SPIRV_BLOB static const unsigned char spv_sdf_edge[] = {
#embed "sdf_edge.spv"
};
GB_SPIRV_BLOB static const unsigned char spv_union_corner[] = {
#embed "union_corner.spv"
};
GB_SPIRV_BLOB static const unsigned char spv_union_edge[] = {
#embed "union_edge.spv"
};
GB_SPIRV_BLOB static const unsigned char spv_key_from_map[] = {
#embed "key_from_map.spv"
};

static void reclaim_spirv_pages(struct gb_glass_spirv s)
{
    long ps = sysconf(_SC_PAGESIZE);
    if (ps <= 0)
        return;
    size_t page = (size_t)ps;
    uintptr_t start = ((uintptr_t)s.code + page - 1u) & ~(page - 1u);
    uintptr_t end = ((uintptr_t)s.code + s.bytes) & ~(page - 1u);
    if (end > start)
        (void)madvise((void *)start, end - start, MADV_DONTNEED);
}

#define SPV(name) {(const uint32_t *)(const void *)spv_##name, sizeof(spv_##name)}

static bool has_ext(const VkExtensionProperties *exts, uint32_t count, const char *name)
{
    for (uint32_t i = 0; i < count; ++i)
        if (!strcmp(exts[i].extensionName, name))
            return true;
    return false;
}

static int device_rank(VkPhysicalDeviceType type)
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

struct gb_glass_spv_id_disk {
    uint32_t magic;
    uint32_t version;
    uint8_t pipeline_cache_uuid[VK_UUID_SIZE];
    uint8_t algorithm_uuid[VK_UUID_SIZE];
    struct gb_glass_spv_id entries[GB_GLASS_SPV_ID_SLOTS];
};
constexpr uint32_t GB_GLASS_SPV_ID_MAGIC = 0x47425349u;
constexpr uint32_t GB_GLASS_SPV_ID_VERSION = 1u;

static void init_pipeline_cache(struct gb_glass_device *d)
{
    const char *xdg = getenv("XDG_CACHE_HOME");
    const char *home = getenv("HOME");
    char dir[PATH_MAX];
    int dn = -1;
    if (xdg && xdg[0] == '/')
        dn = snprintf(dir, sizeof(dir), "%s/gaybar", xdg);
    else if (home && home[0] == '/')
        dn = snprintf(dir, sizeof(dir), "%s/.cache/gaybar", home);
    uint8_t *initial_data = nullptr;
    size_t initial_size = 0;
    if (dn > 0 && (size_t)dn < sizeof(dir)) {
        (void)mkdir(dir, 0700);
        char uuid_hex[VK_UUID_SIZE * 2 + 1];
        for (size_t i = 0; i < VK_UUID_SIZE; ++i)
            snprintf(uuid_hex + i * 2, 3, "%02x", d->properties.pipelineCacheUUID[i]);
        if (asprintf(&d->pipeline_cache_path, "%s/glass-vk-%04x-%04x-%s.bin", dir,
                     d->properties.vendorID, d->properties.deviceID, uuid_hex) < 0)
            d->pipeline_cache_path = nullptr;
        if (d->pipeline_cache_path) {
            int fd = open(d->pipeline_cache_path, O_RDONLY | O_CLOEXEC);
            if (fd >= 0) {
                struct stat st;
                if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 &&
                    st.st_size <= (32ll << 20)) {
                    initial_data = malloc((size_t)st.st_size);
                    if (initial_data) {
                        size_t got = 0;
                        while (got < (size_t)st.st_size) {
                            ssize_t n = read(fd, initial_data + got, (size_t)st.st_size - got);
                            if (n < 0 && errno == EINTR)
                                continue;
                            if (n <= 0)
                                break;
                            got += (size_t)n;
                        }
                        if (got == (size_t)st.st_size)
                            initial_size = got;
                        else {
                            free(initial_data);
                            initial_data = nullptr;
                        }
                    }
                }
                close(fd);
            }
        }
    }
    VkPipelineCacheCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO,
                                    .initialDataSize = initial_size,
                                    .pInitialData = initial_data};
    bool warm = initial_size > 0;
    if (vkCreatePipelineCache(d->device, &ci, nullptr, &d->pipelines) != VK_SUCCESS &&
        initial_data) {
        warm = false;
        ci.initialDataSize = 0;
        ci.pInitialData = nullptr;
        (void)vkCreatePipelineCache(d->device, &ci, nullptr, &d->pipelines);
    }
    free(initial_data);
    if (warm && d->has_shader_id && d->pipeline_cache_path) {
        char *ids_path = nullptr;
        if (asprintf(&ids_path, "%s.ids", d->pipeline_cache_path) > 0 && ids_path) {
            int fd = open(ids_path, O_RDONLY | O_CLOEXEC);
            if (fd >= 0) {
                struct gb_glass_spv_id_disk disk = {};
                size_t got = 0;
                while (got < sizeof(disk)) {
                    ssize_t n = read(fd, (uint8_t *)&disk + got, sizeof(disk) - got);
                    if (n < 0 && errno == EINTR)
                        continue;
                    if (n <= 0)
                        break;
                    got += (size_t)n;
                }
                close(fd);
                if (got == sizeof(disk) && disk.magic == GB_GLASS_SPV_ID_MAGIC &&
                    disk.version == GB_GLASS_SPV_ID_VERSION &&
                    !memcmp(disk.pipeline_cache_uuid, d->properties.pipelineCacheUUID,
                            VK_UUID_SIZE) &&
                    !memcmp(disk.algorithm_uuid, d->shader_id_algo_uuid, VK_UUID_SIZE)) {
                    memcpy(d->spv_ids, disk.entries, sizeof(d->spv_ids));
                }
            }
            free(ids_path);
        }
    }
}

static bool write_atomic_file(const char *path, const void *bytes, size_t size)
{
    char *tmp = nullptr;
    if (asprintf(&tmp, "%s.tmp.XXXXXX", path) < 0 || !tmp)
        return false;
    int fd = mkostemp(tmp, O_CLOEXEC);
    if (fd < 0) {
        free(tmp);
        return false;
    }
    size_t put = 0;
    while (put < size) {
        ssize_t n = write(fd, (const uint8_t *)bytes + put, size - put);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        put += (size_t)n;
    }
    close(fd);
    bool ok = put == size && rename(tmp, path) == 0;
    if (!ok)
        (void)unlink(tmp);
    free(tmp);
    return ok;
}

static void save_pipeline_cache(struct gb_glass_device *d)
{
    if (!d->cache_dirty || !d->pipelines || !d->pipeline_cache_path)
        return;
    size_t size = 0;
    if (vkGetPipelineCacheData(d->device, d->pipelines, &size, nullptr) != VK_SUCCESS || !size ||
        size > (32u << 20))
        return;
    uint8_t *data = malloc(size);
    if (!data)
        return;
    if (vkGetPipelineCacheData(d->device, d->pipelines, &size, data) == VK_SUCCESS && size &&
        write_atomic_file(d->pipeline_cache_path, data, size)) {
        d->cache_dirty = false;
        if (d->has_shader_id) {
            char *ids_path = nullptr;
            if (asprintf(&ids_path, "%s.ids", d->pipeline_cache_path) > 0 && ids_path) {
                struct gb_glass_spv_id_disk disk = {
                    .magic = GB_GLASS_SPV_ID_MAGIC,
                    .version = GB_GLASS_SPV_ID_VERSION,
                };
                memcpy(disk.pipeline_cache_uuid, d->properties.pipelineCacheUUID, VK_UUID_SIZE);
                memcpy(disk.algorithm_uuid, d->shader_id_algo_uuid, VK_UUID_SIZE);
                memcpy(disk.entries, d->spv_ids, sizeof(disk.entries));
                (void)write_atomic_file(ids_path, &disk, sizeof(disk));
                free(ids_path);
            }
        }
    }
    free(data);
}

static VkResult select_device(struct gb_glass_device *d, bool has_preferred, dev_t preferred)
{
    uint32_t n = 0;
    VkResult rc = vkEnumeratePhysicalDevices(d->instance, &n, nullptr);
    if (rc != VK_SUCCESS)
        return rc;
    if (!n)
        return VK_ERROR_FEATURE_NOT_PRESENT;
    VkPhysicalDevice *devices = calloc(n, sizeof(*devices));
    if (!devices)
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    rc = vkEnumeratePhysicalDevices(d->instance, &n, devices);
    if (rc != VK_SUCCESS) {
        free(devices);
        return rc;
    }
    rc = VK_ERROR_FEATURE_NOT_PRESENT;
    int best_rank = -1;
    for (uint32_t i = 0; i < n; ++i) {
        VkPhysicalDeviceDrmPropertiesEXT drm = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT};
        VkPhysicalDeviceVulkan14Properties p14 = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_PROPERTIES, .pNext = &drm};
        VkPhysicalDeviceProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
                                          .pNext = &p14};
        vkGetPhysicalDeviceProperties2(devices[i], &p2);
        const VkPhysicalDeviceProperties *props = &p2.properties;
        const VkPhysicalDeviceLimits *l = &props->limits;
        if (props->apiVersion < VK_API_VERSION_1_4 || l->maxComputeWorkGroupInvocations < 512 ||
            l->maxComputeWorkGroupSize[0] < 16 || l->maxComputeWorkGroupSize[1] < 32 ||
            l->maxPushConstantsSize < sizeof(struct gb_glass_push) || p14.maxPushDescriptors < 6)
            continue;
        int rank = device_rank(props->deviceType);
        if (has_preferred && ((drm.hasRender && makedev((unsigned)drm.renderMajor,
                                                        (unsigned)drm.renderMinor) == preferred) ||
                              (drm.hasPrimary && makedev((unsigned)drm.primaryMajor,
                                                         (unsigned)drm.primaryMinor) == preferred)))
            rank += 10;
        if (rank <= best_rank)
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
        if (!f.features.shaderInt16 || !f.features.shaderStorageImageReadWithoutFormat ||
            !f11.storageInputOutput16 || !f11.storagePushConstant16 ||
            !f11.uniformAndStorageBuffer16BitAccess || !f12.shaderFloat16 ||
            !f12.scalarBlockLayout || !f13.shaderDemoteToHelperInvocation ||
            !f13.synchronization2 || !f13.dynamicRendering || !f13.maintenance4 ||
            !f14.maintenance5 || !f14.maintenance6 || !f14.dynamicRenderingLocalRead ||
            !f14.pushDescriptor)
            continue;

        uint32_t count = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &count, nullptr);
        if (!count)
            continue;
        VkQueueFamilyProperties *q = calloc(count, sizeof(*q));
        if (!q) {
            rc = VK_ERROR_OUT_OF_HOST_MEMORY;
            break;
        }
        vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &count, q);
        const VkQueueFlags needed = VK_QUEUE_COMPUTE_BIT | VK_QUEUE_GRAPHICS_BIT;
        for (uint32_t j = 0; j < count; ++j)
            if ((q[j].queueFlags & needed) == needed) {
                d->physical = devices[i];
                d->family = j;
                d->properties = *props;
                d->has_host_image_copy = f14.hostImageCopy == VK_TRUE;
                best_rank = rank;
                rc = VK_SUCCESS;
                break;
            }
        free(q);
    }
    free(devices);
    return rc;
}

void gb_glass_device_trim(struct gb_glass_device *d)
{
    if (!d || !d->device)
        return;
    gb_glass_pool_trim(d->device, &d->pool);
    if (d->target_cache.full)
        vkDestroyImageView(d->device, d->target_cache.full, nullptr);
    if (d->target_cache.image)
        vkDestroyImage(d->device, d->target_cache.image, nullptr);
    if (d->target_cache.memory)
        vkFreeMemory(d->device, d->target_cache.memory, nullptr);
    d->target_cache = (struct gb_glass_surface_image){};

    if (d->staging_cache.mapped && d->staging_cache.memory)
        vkUnmapMemory(d->device, d->staging_cache.memory);
    if (d->staging_cache.buffer)
        vkDestroyBuffer(d->device, d->staging_cache.buffer, nullptr);
    if (d->staging_cache.memory)
        vkFreeMemory(d->device, d->staging_cache.memory, nullptr);
    d->staging_cache = (struct gb_glass_arena_slot){};
}

void gb_glass_device_close(struct gb_glass_device *d)
{
    if (!d)
        return;
    if (d->device) {
        save_pipeline_cache(d);
        gb_glass_device_trim(d);
        if (d->export_sem)
            vkDestroySemaphore(d->device, d->export_sem, nullptr);
        vkDestroyFence(d->device, d->fence, nullptr);
        vkDestroyCommandPool(d->device, d->cmd_pool, nullptr);
        gb_glass_raster_destroy(&d->raster);
        gb_glass_blur_destroy(&d->blur);
        vkDestroyPipelineCache(d->device, d->pipelines, nullptr);
        vkDestroyDevice(d->device, nullptr);
    }
    free(d->pipeline_cache_path);
    if (d->instance)
        vkDestroyInstance(d->instance, nullptr);
    *d = (struct gb_glass_device){};
}

VkResult gb_glass_device_open_for_drm(struct gb_glass_device *out, bool has_preferred,
                                      dev_t preferred)
{
    struct gb_glass_device d = {};
    const VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                                   .pApplicationName = "Gaybar material renderer",
                                   .apiVersion = VK_API_VERSION_1_4};
    const VkInstanceCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
                                     .pApplicationInfo = &app};
    struct gb_vk_mesa_cache_scope mesa_scope = {};
    gb_vk_mesa_cache_scope_begin(&mesa_scope);
    struct gb_vk_icd_scope icd_scope = {};
    bool scoped = gb_vk_icd_scope_begin(&icd_scope, "auto");
    VkResult rc = vkCreateInstance(&ci, nullptr, &d.instance);
    gb_vk_icd_scope_end(&icd_scope);
    if (rc == VK_SUCCESS)
        rc = select_device(&d, has_preferred, preferred);
    if (scoped && rc != VK_SUCCESS) {
        if (d.instance) {
            vkDestroyInstance(d.instance, nullptr);
            d.instance = VK_NULL_HANDLE;
        }
        rc = vkCreateInstance(&ci, nullptr, &d.instance);
        if (rc != VK_SUCCESS) {
            gb_vk_mesa_cache_scope_end(&mesa_scope);
            return rc;
        }
        rc = select_device(&d, has_preferred, preferred);
    }
    gb_vk_mesa_cache_scope_end(&mesa_scope);
    if (rc != VK_SUCCESS)
        goto done;

    vkGetPhysicalDeviceMemoryProperties(d.physical, &d.mem_props);

    uint32_t ext_n = 0;
    (void)vkEnumerateDeviceExtensionProperties(d.physical, nullptr, &ext_n, nullptr);
    VkExtensionProperties *avail = ext_n ? calloc(ext_n, sizeof(*avail)) : nullptr;
    if (avail)
        (void)vkEnumerateDeviceExtensionProperties(d.physical, nullptr, &ext_n, avail);

    const char *enabled_exts[10];
    uint32_t enabled_ext_n = 0;
    bool cand_shader_id =
        avail && has_ext(avail, ext_n, VK_EXT_SHADER_MODULE_IDENTIFIER_EXTENSION_NAME);
    bool cand_pipe_bin = gb_vk_has_cache_dir() && avail &&
                         has_ext(avail, ext_n, VK_KHR_PIPELINE_BINARY_EXTENSION_NAME);
    if (avail && has_ext(avail, ext_n, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME)) {
        enabled_exts[enabled_ext_n++] = VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME;
        d.has_ext_host_mem = true;
    }
    if (avail && has_ext(avail, ext_n, VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME)) {
        enabled_exts[enabled_ext_n++] = VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME;
        d.has_drm_dev = true;
    }
    if (avail && d.has_drm_dev && has_ext(avail, ext_n, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME) &&
        has_ext(avail, ext_n, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME) &&
        has_ext(avail, ext_n, VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME) &&
        has_ext(avail, ext_n, VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME) &&
        has_ext(avail, ext_n, VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME)) {
        enabled_exts[enabled_ext_n++] = VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME;
        enabled_exts[enabled_ext_n++] = VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME;
        enabled_exts[enabled_ext_n++] = VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME;
        enabled_exts[enabled_ext_n++] = VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME;
        enabled_exts[enabled_ext_n++] = VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME;
        d.has_dmabuf_export = true;
    }
    free(avail);

    bool want_shader_id = false;
    bool want_disable_internal_cache = false;
    {
        VkPhysicalDevicePipelineBinaryFeaturesKHR pb_feat = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_BINARY_FEATURES_KHR};
        VkPhysicalDeviceShaderModuleIdentifierFeaturesEXT smi_feat = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_MODULE_IDENTIFIER_FEATURES_EXT,
            .pNext = cand_pipe_bin ? &pb_feat : nullptr};
        VkPhysicalDeviceVulkan13Features q13 = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
            .pNext =
                cand_shader_id ? (void *)&smi_feat : (cand_pipe_bin ? (void *)&pb_feat : nullptr)};
        VkPhysicalDeviceFeatures2 qf = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
                                        .pNext = &q13};
        vkGetPhysicalDeviceFeatures2(d.physical, &qf);

        VkPhysicalDevicePipelineBinaryPropertiesKHR pb_props = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_BINARY_PROPERTIES_KHR};
        VkPhysicalDeviceShaderModuleIdentifierPropertiesEXT smi_props = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_MODULE_IDENTIFIER_PROPERTIES_EXT,
            .pNext = cand_pipe_bin ? &pb_props : nullptr};
        if (cand_shader_id || cand_pipe_bin) {
            VkPhysicalDeviceProperties2 qp = {
                .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
                .pNext = cand_shader_id ? (void *)&smi_props : (void *)&pb_props};
            vkGetPhysicalDeviceProperties2(d.physical, &qp);
        }
        if (cand_shader_id && smi_feat.shaderModuleIdentifier && q13.pipelineCreationCacheControl) {
            want_shader_id = true;
            enabled_exts[enabled_ext_n++] = VK_EXT_SHADER_MODULE_IDENTIFIER_EXTENSION_NAME;
            memcpy(d.shader_id_algo_uuid, smi_props.shaderModuleIdentifierAlgorithmUUID,
                   VK_UUID_SIZE);
        }
        if (cand_pipe_bin && pb_feat.pipelineBinaries &&
            pb_props.pipelineBinaryInternalCacheControl) {
            want_disable_internal_cache = true;
            enabled_exts[enabled_ext_n++] = VK_KHR_PIPELINE_BINARY_EXTENSION_NAME;
        }
    }

    VkPhysicalDeviceExternalMemoryHostPropertiesEXT host_props = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT};
    VkPhysicalDeviceDrmPropertiesEXT drm_props = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT,
        .pNext = d.has_ext_host_mem ? &host_props : nullptr};
    if (d.has_drm_dev || d.has_ext_host_mem) {
        VkPhysicalDeviceProperties2 q2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
                                          .pNext = d.has_drm_dev ? (void *)&drm_props
                                                                 : (void *)&host_props};
        vkGetPhysicalDeviceProperties2(d.physical, &q2);
        if (d.has_ext_host_mem)
            d.host_ptr_align = host_props.minImportedHostPointerAlignment;
        if (d.has_drm_dev) {
            if (drm_props.hasPrimary) {
                d.has_primary_dev = true;
                d.primary_dev =
                    makedev((unsigned)drm_props.primaryMajor, (unsigned)drm_props.primaryMinor);
            }
            if (drm_props.hasRender) {
                d.has_render_dev = true;
                d.render_dev =
                    makedev((unsigned)drm_props.renderMajor, (unsigned)drm_props.renderMinor);
            }
        }
    }

    float priority = 1.0f;
    const VkDeviceQueueCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                        .queueFamilyIndex = d.family,
                                        .queueCount = 1,
                                        .pQueuePriorities = &priority};
    VkDevicePipelineBinaryInternalCacheControlKHR internal_cache_ctrl = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_PIPELINE_BINARY_INTERNAL_CACHE_CONTROL_KHR,
        .disableInternalCache = VK_TRUE};
    VkPhysicalDevicePipelineBinaryFeaturesKHR pb_enable = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_BINARY_FEATURES_KHR,
        .pNext = &internal_cache_ctrl,
        .pipelineBinaries = VK_TRUE};
    VkPhysicalDeviceShaderModuleIdentifierFeaturesEXT smi_enable = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_MODULE_IDENTIFIER_FEATURES_EXT,
        .pNext = want_disable_internal_cache ? &pb_enable : nullptr,
        .shaderModuleIdentifier = VK_TRUE};
    void *ext_chain = want_shader_id                ? (void *)&smi_enable
                      : want_disable_internal_cache ? (void *)&pb_enable
                                                    : nullptr;
    VkPhysicalDeviceVulkan14Features f14 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES,
        .pNext = ext_chain,
        .maintenance5 = VK_TRUE,
        .maintenance6 = VK_TRUE,
        .dynamicRenderingLocalRead = VK_TRUE,
        .pushDescriptor = VK_TRUE,
        .hostImageCopy = d.has_host_image_copy ? VK_TRUE : VK_FALSE};
    VkPhysicalDeviceVulkan13Features f13 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
        .pNext = &f14,
        .pipelineCreationCacheControl = want_shader_id ? VK_TRUE : VK_FALSE,
        .shaderDemoteToHelperInvocation = VK_TRUE,
        .synchronization2 = VK_TRUE,
        .dynamicRendering = VK_TRUE,
        .maintenance4 = VK_TRUE};
    VkPhysicalDeviceVulkan12Features f12 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
        .pNext = &f13,
        .shaderFloat16 = VK_TRUE,
        .scalarBlockLayout = VK_TRUE};
    VkPhysicalDeviceVulkan11Features f11 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES,
        .pNext = &f12,
        .storageInputOutput16 = VK_TRUE,
        .storagePushConstant16 = VK_TRUE,
        .uniformAndStorageBuffer16BitAccess = VK_TRUE};
    VkPhysicalDeviceFeatures f = {.shaderInt16 = VK_TRUE,
                                  .shaderStorageImageReadWithoutFormat = VK_TRUE};
    const VkDeviceCreateInfo dc = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
                                   .pNext = &f11,
                                   .queueCreateInfoCount = 1,
                                   .pQueueCreateInfos = &qi,
                                   .enabledExtensionCount = enabled_ext_n,
                                   .ppEnabledExtensionNames =
                                       enabled_ext_n ? enabled_exts : nullptr,
                                   .pEnabledFeatures = &f};
    rc = vkCreateDevice(d.physical, &dc, nullptr, &d.device);
    if (rc != VK_SUCCESS)
        goto done;
    vkGetDeviceQueue(d.device, d.family, 0, &d.queue);

    if (want_shader_id) {
        d.get_shader_module_id = (PFN_vkGetShaderModuleIdentifierEXT)vkGetDeviceProcAddr(
            d.device, "vkGetShaderModuleIdentifierEXT");
        d.has_shader_id = d.get_shader_module_id != nullptr;
    }
    if (d.has_ext_host_mem) {
        d.get_host_ptr_props = (PFN_vkGetMemoryHostPointerPropertiesEXT)vkGetDeviceProcAddr(
            d.device, "vkGetMemoryHostPointerPropertiesEXT");
        if (!d.get_host_ptr_props || !d.host_ptr_align)
            d.has_ext_host_mem = false;
    }
    if (d.has_dmabuf_export) {
        d.get_memory_fd = (PFN_vkGetMemoryFdKHR)vkGetDeviceProcAddr(d.device, "vkGetMemoryFdKHR");
        d.get_image_modifier_props =
            (PFN_vkGetImageDrmFormatModifierPropertiesEXT)vkGetDeviceProcAddr(
                d.device, "vkGetImageDrmFormatModifierPropertiesEXT");
        d.get_semaphore_fd =
            (PFN_vkGetSemaphoreFdKHR)vkGetDeviceProcAddr(d.device, "vkGetSemaphoreFdKHR");
        VkPhysicalDeviceExternalSemaphoreInfo esi = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO,
            .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT};
        VkExternalSemaphoreProperties esp = {.sType =
                                                 VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES};
        vkGetPhysicalDeviceExternalSemaphoreProperties(d.physical, &esi, &esp);
        if (!d.get_memory_fd || !d.get_image_modifier_props || !d.get_semaphore_fd ||
            !(esp.externalSemaphoreFeatures & VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT)) {
            d.has_dmabuf_export = false;
        } else {
            const VkExportSemaphoreCreateInfo esci = {
                .sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO,
                .handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT};
            const VkSemaphoreCreateInfo sci = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
                                               .pNext = &esci};
            if (vkCreateSemaphore(d.device, &sci, nullptr, &d.export_sem) != VK_SUCCESS)
                d.has_dmabuf_export = false;
        }
    }

    init_pipeline_cache(&d);
    rc = gb_glass_raster_create(&d.raster, d.device, VK_FORMAT_B8G8R8A8_UNORM);
    if (rc == VK_SUCCESS) {
        const VkCommandPoolCreateInfo pi = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
            .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
            .queueFamilyIndex = d.family,
        };
        rc = vkCreateCommandPool(d.device, &pi, nullptr, &d.cmd_pool);
    }
    if (rc == VK_SUCCESS) {
        const VkCommandBufferAllocateInfo ca = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .commandPool = d.cmd_pool,
            .commandBufferCount = 1,
        };
        rc = vkAllocateCommandBuffers(d.device, &ca, &d.cmd);
    }
    if (rc == VK_SUCCESS) {
        const VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        rc = vkCreateFence(d.device, &fi, nullptr, &d.fence);
    }
done:
    if (rc != VK_SUCCESS)
        gb_glass_device_close(&d);
    else
        *out = d;
    return rc;
}

VkResult gb_glass_device_open(struct gb_glass_device *out)
{
    return gb_glass_device_open_for_drm(out, false, 0);
}

VkResult gb_glass_device_prepare(struct gb_glass_device *d, const struct gb_glass_plan *p)
{
    static const struct gb_glass_spirv copy = SPV(copy), down = SPV(down), capture = SPV(std_vert1),
                                       sdf = SPV(sdf_filter_vert), fixed = SPV(fixed_vert),
                                       variable = SPV(variable_blur_vert);
    static const struct gb_glass_spirv fragments[] = {
        SPV(capture4),    SPV(capture6),       SPV(capture8),     SPV(copy_frag),
        SPV(glass),       SPV(glass_no_bleed), SPV(face),         SPV(face_aa),
        SPV(key_corner),  SPV(key_edge),       SPV(glass_tex),    SPV(glass_tex_no_bleed),
        SPV(sdf_corner),  SPV(sdf_edge),       SPV(union_corner), SPV(union_edge),
        SPV(key_from_map)};
    static_assert(sizeof(fragments) / sizeof(*fragments) == GB_GLASS_SHADER_COUNT);

    const VkPhysicalDeviceLimits *limits = &d->properties.limits;
    const VkExtent2D attachments[] = {
        {p->width, p->height}, {p->capture_width, p->capture_height}, p->sdf_size};
    for (size_t i = 0; i < sizeof(attachments) / sizeof(*attachments); ++i) {
        VkExtent2D size = attachments[i];
        if (size.width > limits->maxImageDimension2D || size.height > limits->maxImageDimension2D ||
            size.width > limits->maxFramebufferWidth || size.height > limits->maxFramebufferHeight)
            return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }
    if (p->pyramid.width > limits->maxImageDimension2D ||
        p->pyramid.height > limits->maxImageDimension2D)
        return VK_ERROR_FORMAT_NOT_SUPPORTED;

    constexpr uint32_t BLUR_RECLAIM_BIT = 1u << 30;
    if (p->pyramid.levels && !d->blur.device) {
        bool cold = false;
        VkResult rc =
            gb_glass_blur_create_cached(&d->blur, d->device, d->pipelines, copy, down,
                                        d->has_shader_id ? d->get_shader_module_id : nullptr,
                                        &d->spv_ids[0], &d->spv_ids[1], &cold);
        if (rc != VK_SUCCESS)
            return rc;
        if (cold) {
            d->cache_dirty = true;
            if (!(d->reclaimed_mask & BLUR_RECLAIM_BIT)) {
                reclaim_spirv_pages(copy);
                reclaim_spirv_pages(down);
                d->reclaimed_mask |= BLUR_RECLAIM_BIT;
            }
        }
    }

    struct gb_glass_pipe_spec missing[GB_GLASS_SHADER_COUNT];
    uint32_t missing_n = 0;
    uint32_t queued_mask = 0;
    uint32_t total = p->capture_count + p->final_count + p->sdf_count + p->key_count;
    for (uint32_t i = 0; i < total; ++i) {
        struct gb_glass_record record;
        gb_glass_plan_record(p, i, &record);
        for (unsigned axis = 0; axis < 2; ++axis)
            if (record.viewport[axis + 2] > limits->maxViewportDimensions[axis] ||
                record.viewport[axis] < limits->viewportBoundsRange[0] ||
                record.viewport[axis] + record.viewport[axis + 2] > limits->viewportBoundsRange[1])
                return VK_ERROR_FORMAT_NOT_SUPPORTED;
        unsigned id = record.shader;
        if (d->raster.pipes[id] || (queued_mask & (1u << id)))
            continue;
        queued_mask |= 1u << id;
        unsigned vslot = id < GB_GLASS_COPY                                            ? 2u
                         : id == GB_GLASS_ANALYTIC || id == GB_GLASS_ANALYTIC_NO_BLEED ? 3u
                         : id == GB_GLASS_TEXTURE || id == GB_GLASS_TEXTURE_NO_BLEED   ? 5u
                                                                                       : 4u;
        struct gb_glass_spirv v = vslot == 2u   ? capture
                                  : vslot == 3u ? sdf
                                  : vslot == 5u ? variable
                                                : fixed;
        missing[missing_n++] = (struct gb_glass_pipe_spec){
            .shader = id,
            .vertex = v,
            .fragment = fragments[id],
            .vertex_id = &d->spv_ids[vslot],
            .fragment_id = &d->spv_ids[6u + id],
        };
    }
    if (missing_n) {
        uint32_t cold_mask = 0;
        VkResult rc = gb_glass_raster_pipelines_cached(
            &d->raster, d->pipelines, missing, missing_n,
            d->has_shader_id ? d->get_shader_module_id : nullptr, &cold_mask);
        if (rc != VK_SUCCESS)
            return rc;
        if (cold_mask) {
            d->cache_dirty = true;
            for (uint32_t i = 0; i < missing_n; ++i) {
                unsigned id = missing[i].shader;
                if ((cold_mask & (1u << id)) && !(d->reclaimed_mask & (1u << id))) {
                    reclaim_spirv_pages(fragments[id]);
                    d->reclaimed_mask |= 1u << id;
                }
            }
        }
    }
    if (d->cache_dirty)
        save_pipeline_cache(d);
    constexpr uint32_t ALL_FRAG_MASK = (1u << GB_GLASS_SHADER_COUNT) - 1u;
    constexpr uint32_t VERT_RECLAIM_BIT = 1u << 31;
    if ((d->reclaimed_mask & ALL_FRAG_MASK) == ALL_FRAG_MASK &&
        !(d->reclaimed_mask & VERT_RECLAIM_BIT)) {
        reclaim_spirv_pages(capture);
        reclaim_spirv_pages(sdf);
        reclaim_spirv_pages(fixed);
        reclaim_spirv_pages(variable);
        d->reclaimed_mask |= VERT_RECLAIM_BIT;
    }
    return VK_SUCCESS;
}
