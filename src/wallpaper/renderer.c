
#include "renderer.h"

#include <assert.h>
#include <drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <linux/dma-buf.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdckdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#include <xf86drm.h>

#include "gpu/feedback.h"
#include "gpu/vk_icd_scope.h"
#include <vulkan/vulkan.h>

#if defined(GAYBAR_TRACY)
#include <tracy/TracyC.h>
#endif

constexpr VkFormat GB_WALL_VK_PRESENT_FORMAT = VK_FORMAT_B8G8R8A8_UNORM;
constexpr VkFormat GB_WALL_VK_WALLPAPER_FORMAT = VK_FORMAT_R8G8B8A8_UNORM;
constexpr uint32_t GB_WALL_VK_REQUIRED_API_VERSION = VK_API_VERSION_1_4;
/* Exact identity gate for the extracted fixed ramp and coordinate parameters.
 * Sampling uses the bound ramp texture; these bytes are never a GPU buffer. */
static const uint8_t native_tint_ramp[] = {
#embed "native_tint_ramp.rgba16f"
};
static const uint8_t native_tint_gradient[] = {
#embed "native_tint_gradient.bin"
};
static_assert(sizeof native_tint_ramp == 2048);
static_assert(sizeof native_tint_gradient == 24);
#if defined(GB_WALL_STAGE_READBACK)
constexpr VkImageUsageFlags STAGE_READBACK_USAGE = VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
#else
constexpr VkImageUsageFlags STAGE_READBACK_USAGE = 0;
#endif
constexpr VkImageUsageFlags PRESENT_BASE_USAGE =
    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
enum auxiliary_role : uint8_t {
    AUXILIARY_NONE,
    AUXILIARY_DISCARD,
};
/* Isolated qualification candidate. Only unread/unwritten/discarded native
 * attachment1 is optional. Define this to 1 for the retained-state control. */
#ifndef GB_WALL_RETAIN_DISCARD_ATTACHMENT
#define GB_WALL_RETAIN_DISCARD_ATTACHMENT 0
#endif
constexpr bool RETAIN_DISCARD_ATTACHMENT = GB_WALL_RETAIN_DISCARD_ATTACHMENT != 0;
static enum auxiliary_role retained_auxiliary_role(enum auxiliary_role role)
{
    return !RETAIN_DISCARD_ATTACHMENT && role == AUXILIARY_DISCARD ? AUXILIARY_NONE : role;
}

enum {
    PIPE_WALLPAPER = GB_WALL_VK_PASS_COUNT,
    PIPE_REGULAR_CACHED,
    PIPE_CLEAR_CACHED,
    PIPE_MASK_CACHED,
    PIPE_HIGHLIGHT_CACHED,
    PIPE_COUNT,
    LAYOUT_GRAPHICS = 0,
    LAYOUT_CAPTURE = 1,
    LAYOUT_COMPUTE = 2,
    LAYOUT_COUNT = 3
};

enum wall_spv_id : uint8_t {
    WALL_SPV_glassVertex = 0,
    WALL_SPV_effectsVertex,
    WALL_SPV_revealFragment_local,
    WALL_SPV_regularFragment_local,
    WALL_SPV_clearFragment_local,
    WALL_SPV_faceFragment_local,
    WALL_SPV_tintMaskFragment,
    WALL_SPV_tintGradientFragment_local,
    WALL_SPV_tintCompositeFragment_local,
    WALL_SPV_tintApplyMaskFragment_local,
    WALL_SPV_highlightFragment_local,
    WALL_SPV_wallpaperFragment,
    WALL_SPV_sdfCacheFragment,
    WALL_SPV_regularCachedFragment_local,
    WALL_SPV_clearCachedFragment_local,
    WALL_SPV_tintMaskCachedFragment,
    WALL_SPV_highlightCachedFragment_local,
    WALL_SPV_captureCopyFragment,
    WALL_SPV_captureVertex,
    WALL_SPV_capture4Fragment,
    WALL_SPV_capture6Fragment,
    WALL_SPV_capture8Fragment,
    WALL_SPV_lg_blur_copy_base_mip,
    WALL_SPV_lg_blur_downsample_agx2,
    WALL_SPV_lg_blur_fused_capture_base_mip,
    WALL_SPV_wallBackdrop,
    WALL_SPV_COUNT
};

struct wall_spv_id_entry {
    uint32_t size;
    uint8_t bytes[VK_MAX_SHADER_MODULE_IDENTIFIER_SIZE_EXT];
};

struct wall_spv_id_disk {
    uint32_t magic;
    uint32_t version;
    uint8_t spirv_digest[8];
    uint8_t pipeline_cache_uuid[VK_UUID_SIZE];
    uint8_t algorithm_uuid[VK_UUID_SIZE];
    struct wall_spv_id_entry entries[WALL_SPV_COUNT];
};
constexpr uint32_t WALL_SPV_ID_MAGIC = 0x47575349u;
constexpr uint32_t WALL_SPV_ID_VERSION = 3u;
#define GB_WALL_SPIRV_BLOB __attribute__((section(".rodata.spirv"), aligned(4)))

#if __has_embed("spirv_digest.bin")
static const uint8_t wall_spirv_digest_embedded[8] = {
#embed "spirv_digest.bin"
};
static_assert(sizeof wall_spirv_digest_embedded == 8);
#endif

#define GB_WALL_ASSERT_SPV(sym) static_assert(sizeof(sym) > 0 && (sizeof(sym) % 4u) == 0u)

GB_WALL_SPIRV_BLOB static const uint8_t spv_glassVertex[] = {
#embed "glassVertex.spv"
};
GB_WALL_ASSERT_SPV(spv_glassVertex);
GB_WALL_SPIRV_BLOB static const uint8_t spv_effectsVertex[] = {
#embed "effectsVertex.spv"
};
GB_WALL_ASSERT_SPV(spv_effectsVertex);
GB_WALL_SPIRV_BLOB static const uint8_t spv_revealFragment_local[] = {
#embed "revealFragment_local.spv"
};
GB_WALL_ASSERT_SPV(spv_revealFragment_local);
GB_WALL_SPIRV_BLOB static const uint8_t spv_regularFragment_local[] = {
#embed "regularFragment_local.spv"
};
GB_WALL_ASSERT_SPV(spv_regularFragment_local);
GB_WALL_SPIRV_BLOB static const uint8_t spv_clearFragment_local[] = {
#embed "clearFragment_local.spv"
};
GB_WALL_ASSERT_SPV(spv_clearFragment_local);
GB_WALL_SPIRV_BLOB static const uint8_t spv_faceFragment_local[] = {
#embed "faceFragment_local.spv"
};
GB_WALL_ASSERT_SPV(spv_faceFragment_local);
GB_WALL_SPIRV_BLOB static const uint8_t spv_tintMaskFragment[] = {
#embed "tintMaskFragment.spv"
};
GB_WALL_ASSERT_SPV(spv_tintMaskFragment);
GB_WALL_SPIRV_BLOB static const uint8_t spv_tintGradientFragment_local[] = {
#embed "tintGradientFragment_local.spv"
};
GB_WALL_ASSERT_SPV(spv_tintGradientFragment_local);
GB_WALL_SPIRV_BLOB static const uint8_t spv_tintCompositeFragment_local[] = {
#embed "tintCompositeFragment_local.spv"
};
GB_WALL_ASSERT_SPV(spv_tintCompositeFragment_local);
GB_WALL_SPIRV_BLOB static const uint8_t spv_tintApplyMaskFragment_local[] = {
#embed "tintApplyMaskFragment_local.spv"
};
GB_WALL_ASSERT_SPV(spv_tintApplyMaskFragment_local);
GB_WALL_SPIRV_BLOB static const uint8_t spv_highlightFragment_local[] = {
#embed "highlightFragment_local.spv"
};
GB_WALL_ASSERT_SPV(spv_highlightFragment_local);
GB_WALL_SPIRV_BLOB static const uint8_t spv_wallpaperFragment[] = {
#embed "wallpaperFragment.spv"
};
GB_WALL_ASSERT_SPV(spv_wallpaperFragment);
GB_WALL_SPIRV_BLOB static const uint8_t spv_sdfCacheFragment[] = {
#embed "sdfCacheFragment.spv"
};
GB_WALL_ASSERT_SPV(spv_sdfCacheFragment);
GB_WALL_SPIRV_BLOB static const uint8_t spv_regularCachedFragment_local[] = {
#embed "regularCachedFragment_local.spv"
};
GB_WALL_ASSERT_SPV(spv_regularCachedFragment_local);
GB_WALL_SPIRV_BLOB static const uint8_t spv_clearCachedFragment_local[] = {
#embed "clearCachedFragment_local.spv"
};
GB_WALL_ASSERT_SPV(spv_clearCachedFragment_local);
GB_WALL_SPIRV_BLOB static const uint8_t spv_tintMaskCachedFragment[] = {
#embed "tintMaskCachedFragment.spv"
};
GB_WALL_ASSERT_SPV(spv_tintMaskCachedFragment);
GB_WALL_SPIRV_BLOB static const uint8_t spv_highlightCachedFragment_local[] = {
#embed "highlightCachedFragment_local.spv"
};
GB_WALL_ASSERT_SPV(spv_highlightCachedFragment_local);
GB_WALL_SPIRV_BLOB static const uint8_t spv_captureCopyFragment[] = {
#embed "captureCopyFragment.spv"
};
GB_WALL_ASSERT_SPV(spv_captureCopyFragment);
GB_WALL_SPIRV_BLOB static const uint8_t spv_captureVertex[] = {
#embed "captureVertex.spv"
};
GB_WALL_ASSERT_SPV(spv_captureVertex);
GB_WALL_SPIRV_BLOB static const uint8_t spv_capture4Fragment[] = {
#embed "capture4Fragment.spv"
};
GB_WALL_ASSERT_SPV(spv_capture4Fragment);
GB_WALL_SPIRV_BLOB static const uint8_t spv_capture6Fragment[] = {
#embed "capture6Fragment.spv"
};
GB_WALL_ASSERT_SPV(spv_capture6Fragment);
GB_WALL_SPIRV_BLOB static const uint8_t spv_capture8Fragment[] = {
#embed "capture8Fragment.spv"
};
GB_WALL_ASSERT_SPV(spv_capture8Fragment);
GB_WALL_SPIRV_BLOB static const uint8_t spv_lg_blur_copy_base_mip[] = {
#embed "lg_blur_copy_base_mip.spv"
};
GB_WALL_ASSERT_SPV(spv_lg_blur_copy_base_mip);
GB_WALL_SPIRV_BLOB static const uint8_t spv_lg_blur_downsample_agx2[] = {
#embed "lg_blur_downsample_agx2.spv"
};
GB_WALL_ASSERT_SPV(spv_lg_blur_downsample_agx2);
GB_WALL_SPIRV_BLOB static const uint8_t spv_lg_blur_fused_capture_base_mip[] = {
#embed "lg_blur_fused_capture_base_mip.spv"
};
GB_WALL_ASSERT_SPV(spv_lg_blur_fused_capture_base_mip);
GB_WALL_SPIRV_BLOB static const uint8_t spv_wallBackdrop[] = {
#embed "wallBackdrop.spv"
};
GB_WALL_ASSERT_SPV(spv_wallBackdrop);

struct gb_wall_vk_memory {
    VkDeviceMemory handle;
    VkDeviceSize size;
    VkMemoryPropertyFlags properties;
    void *mapped;
    struct gb_wall_vk_renderer *owner;
};

struct gb_wall_vk_buffer {
    VkBuffer handle;
    struct gb_wall_vk_memory memory;
    VkDeviceSize capacity;
};

struct backdrop_slot {
    struct gb_wall_vk_buffer buffer;
    /* A mappable DMA-BUF needs no CPU staging. Otherwise publish a
     * size-sealed shared mapping after the submission fence. */
    void *staging;
    int fd;
};

struct gb_wall_vk_image {
    VkImage handle;
    VkImageView view;
    struct gb_wall_vk_memory memory;
    uint64_t arena_generation;
    VkDeviceSize arena_offset;
    VkDeviceSize arena_size;
    uint32_t width;
    uint32_t height;
    VkFormat format;
    uint32_t mip_count;
    VkImageView mip_views[32];
};

struct gb_wall_vk_transient_arena {
    struct gb_wall_vk_memory memory;
    uint32_t memory_type_index;
    uint64_t generation;
};

struct gb_wall_vk_output;

struct present_candidate {
    uint64_t modifier;
    VkDeviceSize bytes; /* allocation for this output's extent; UINT64_MAX if not creatable */
    dev_t device;
    size_t preference, sampling;
    uint32_t format, planes, order;
    uint32_t family; /* driver order of the first layout in the same family */
    bool has_device, sampleable, can_copy, can_transfer_dst, blend;
};

struct gb_wall_vk_present_image {
    struct gb_wall_vk_output *output;
    struct gb_wall_vk_image image;
    struct gb_gpu_image_info info;
    VkSemaphore acquire_sem, release_sem;
    uint32_t acquire_syncobj, release_syncobj;
    int event_fd;
    uint64_t point;
    size_t choice, tries;
    bool exhausted, confirmed, can_transfer_dst;
    VkImageLayout layout;
    bool busy;
    bool foreign_owned;
    bool base_current;
    VkRect2D effects;
    int dmabuf_fd;
    bool has_dmabuf_fd;
};

struct gb_wall_vk_exec_slot {
    VkCommandBuffer command_buffer;
    VkFence fence;
    struct gb_wall_vk_buffer frame_buffer;
    VkDeviceSize cursor;
    VkQueryPool timestamp_pool;
    bool pending, timing_pending, pending_built_backdrop;
    uint64_t timed_frame_id;
    uint64_t serial; /* frames recorded into this slot; names one submission */
    VkBuffer written_crop;
};

/* The outgoing image is an aligned grid of independently encoded, independently
 * owned blocks. A block the reveal has retired is released as soon as the last
 * frame that sampled it has left the GPU, and is re-encoded from the retained
 * layer descriptor if a later frame samples it again. Block edges are multiples
 * of the 8-pixel tile, so every tile belongs to exactly one block and decodes
 * to the same pixels as in one whole-image buffer.
 *
 * 512 pixels is the measured knee on 5120x2880 + 2560x2880: within 1 MiB of the
 * best peak reduction of any grid for the sweep, 1 to 2 MiB behind 256-pixel
 * blocks for the lens at a quarter of the buffers, and 0.26 MiB of page
 * rounding in total. */
constexpr uint32_t OUTGOING_BLOCK = 512;
static_assert(OUTGOING_BLOCK % 8u == 0);

struct outgoing_block {
    struct gb_wall_vk_buffer buffer; /* no handle while released */
    uint32_t tiles_x;                /* header stride of this block */
    uint64_t used_serial[2];         /* per exec slot: serial of its last frame that
                                        sampled the block; 0 before any use */
    bool needed;                     /* sampled by the frame being recorded */
};

struct outgoing_source {
    struct outgoing_block *blocks; /* columns * rows, row-major; nullptr unless block-backed */
    uint32_t *restore;             /* scratch: indices of blocks to re-encode this frame */
    uint32_t columns, rows, width, height;
    size_t offset; /* first pixel byte in fd */
    int fd;        /* retained decoded RGBA8 layer; -1 forbids release */
};

struct gb_wall_vk_active_pass {
    VkImage image;
    VkImageView view;
    VkImageLayout layout;
    uint32_t width, height;
    bool offscreen;
};

struct gb_wall_vk_renderer {
    char *device_selector;
    VkInstance instance;
    VkDebugUtilsMessengerEXT debug_messenger;
    VkPhysicalDevice physical_device;
    VkPhysicalDeviceProperties properties;
    VkPhysicalDeviceMemoryProperties memory_properties;
    VkPhysicalDeviceVulkan14Properties properties14;
    VkDevice device;
    uint32_t queue_family, dma_queue_family, selected_index;
    VkQueue queue, dma_queue;
    PFN_vkGetMemoryFdKHR get_memory_fd;
    PFN_vkGetImageDrmFormatModifierPropertiesEXT get_image_drm_format_modifier_properties;
    PFN_vkGetSemaphoreFdKHR get_semaphore_fd;
    PFN_vkImportSemaphoreFdKHR import_semaphore_fd;
    PFN_vkGetShaderModuleIdentifierEXT get_shader_module_id;
    VkPipelineCache pipeline_cache;
    char *pipeline_cache_path;
    uint8_t shader_id_algo_uuid[VK_UUID_SIZE];
    struct wall_spv_id_entry spv_ids[WALL_SPV_COUNT];
    atomic_bool spv_id_ready[WALL_SPV_COUNT];
    atomic_bool cache_dirty, spirv_faulted;
    VkDescriptorSetLayout set_layout[LAYOUT_COUNT];
    VkPipelineLayout pipeline_layout[LAYOUT_COUNT];
    VkPipeline pipelines[PIPE_COUNT], alternate[PIPE_COUNT], capture_pipelines[4],
        compute_pipelines[4];
    VkSampler linear_sampler, nearest_sampler, linear_level0_sampler;
    struct gb_wall_vk_image dummy_black;
    struct gb_wall_vk_buffer dummy_ssbo;
    VkCommandPool upload_command_pool, dma_command_pool;
    VkCommandBuffer upload_command_buffer, dma_command_buffers[2];
    VkFence upload_fence, dma_fences[2];
    atomic_uint_fast64_t validation_error_count;
    struct gb_wall_vk_memory_stats memory_stats;
    struct gb_wall_vk_transient_arena transient;
    struct gb_wall_vk_output *outputs;
    uint32_t active_transitions;
    struct gb_gpu_offer *offer;
    dev_t primary_dev, render_dev;
    int drm_fd;
    atomic_uint material_ready;
    atomic_bool cancel_material;
    bool dmabuf_mode, has_primary_dev, has_render_dev;
    bool native_half_fma, hardware_source_over, timeline_opaque_fd, has_acquire_unmodified;
    bool has_shader_id, has_dma_queue, dma_ready;
    bool upload_pending, dma_pending[2], validation_enabled, device_ready, fatal, icd_scoped;
};

struct gb_wall_vk_output {
    struct gb_wall_vk_renderer *renderer;
    struct gb_wall_vk_output *next_output;
    struct gb_gpu_offer *offer;
    VkExtent2D extent;
    struct gb_wall_vk_present_image present_images[2];
    VkRect2D frame_effects, previous_effects;
    bool damage_valid;
    uint32_t next_present_image, last_present_image, idle_present_image;
    struct present_candidate *candidates;
    size_t candidate_count, preferred;
    const VkPipeline *draw_pipelines;
    uint8_t material_groups;
    VkImageUsageFlags present_usage;
    bool compact_present, dmabuf_mode, explicit_sync;
    VkCommandPool command_pool;
    struct gb_wall_vk_exec_slot slots[2];
    uint32_t active_slot, next_slot;
    VkCommandBuffer command_buffer;
    bool frame_pending, composition_readback_enabled;
    bool transition_active, transient_no_alias;
    VkSemaphore acquire_semaphore, render_semaphore;
    /* current is the outgoing image's texture form, used only when it could not
     * be encoded; otherwise outgoing holds it as blocks. */
    struct gb_wall_vk_image current, incoming, capture, pyramid, blur_scratch, tint, mask, ramp;
    struct outgoing_source outgoing;
    struct gb_wall_vk_buffer incoming_buf0, incoming_buf1;
    uint32_t incoming_meta[4];
    bool incoming_opaque; /* encoded and free of alpha: a full-coverage reveal hides what it covers
                           */
    struct gb_wall_vk_image scene_copy;
    struct gb_wall_vk_image sdf;
    struct gb_wall_vk_image auxiliary;
    struct gb_wall_vk_surface_plan tint_mask_plan, tint_group_plan;
    struct gb_wall_vk_surface_plan sdf_plan;
    bool sdf_ready;
    bool sdf_replan;
    struct wm_capture_plan capture_plan;
    struct wm_pyramid_plan pyramid_plan;
    bool ramp_ready;
    bool ramp_native;
    uint8_t ramp_bytes[2048];
    struct gb_wall_vk_buffer readback_buffer;
    struct backdrop_slot backdrops[GB_WALL_BACKDROP_SLOTS];
    uint32_t timestamp_bits;
    bool timing_enabled;
    uint64_t next_timed_frame_id;
    struct gb_wall_vk_diagnostics last_timing;
    struct gb_wall_vk_active_pass active_pass;
    VkImageLayout present_frame_layout;
    bool present_needs_barrier;
    bool tint_alias_synced;
};

struct shader_blob {
    const uint8_t *data;
    size_t size;
    const char *entry;
    enum wall_spv_id id;
};
#define SHADER(n, e) {spv_##n, sizeof spv_##n, e, WALL_SPV_##n}
#define SHADER_VAL(n, e) ((struct shader_blob)SHADER(n, e))

struct glass_push {
    float resolution[2], edr;
    uint32_t mode;
    float material_opacity;
    uint32_t native_ramp;
    float projection_offset[2];
    int32_t origin[2];
    uint32_t src_meta[4];
    float aux_params[4];
};
static_assert(sizeof(struct glass_push) == 72);
static_assert(offsetof(struct glass_push, native_ramp) == 20);
static_assert(offsetof(struct glass_push, projection_offset) == 24);
static_assert(offsetof(struct glass_push, origin) == 32);
static_assert(offsetof(struct glass_push, src_meta) == 40);
static_assert(offsetof(struct glass_push, aux_params) == 56);

static bool device_candidate(struct gb_wall_vk_renderer *, VkPhysicalDevice, uint32_t *,
                             VkPhysicalDeviceProperties2 *, VkPhysicalDeviceVulkan14Properties *);
static bool create_descriptor_layouts(struct gb_wall_vk_renderer *);
static bool create_pipeline_layouts(struct gb_wall_vk_renderer *);
static bool create_effect_pipeline(struct gb_wall_vk_renderer *, bool, VkPipeline *, unsigned,
                                   bool);
static bool collect_slot_timing(struct gb_wall_vk_output *, struct gb_wall_vk_exec_slot *);
static bool wait_all_slots(struct gb_wall_vk_output *);
static bool wait_submission(struct gb_wall_vk_renderer *, VkFence, bool *);
static bool begin_upload_command(struct gb_wall_vk_renderer *, VkCommandBuffer, VkFence, bool *);
static bool submit_command(struct gb_wall_vk_renderer *, VkCommandBuffer, VkFence, bool *);

static int ensure_renderer_drm_fd(struct gb_wall_vk_renderer *r)
{
    if (r->drm_fd >= 0)
        return r->drm_fd;
    if (!r->has_render_dev)
        return -1;
    drmDevicePtr dev = nullptr;
    if (drmGetDeviceFromDevId(r->render_dev, 0, &dev) != 0 || !dev)
        return -1;
    int fd = -1;
    if (dev->available_nodes & (1 << DRM_NODE_RENDER))
        fd = open(dev->nodes[DRM_NODE_RENDER], O_RDWR | O_CLOEXEC);
    drmFreeDevice(&dev);
    if (fd < 0)
        return -1;
    struct stat st = {};
    if (fstat(fd, &st) < 0 || !S_ISCHR(st.st_mode) || st.st_rdev != r->render_dev ||
        drmGetNodeTypeFromFd(fd) != DRM_NODE_RENDER) {
        close(fd);
        return -1;
    }
    r->drm_fd = fd;
    return fd;
}

static const char *vk_result_name(VkResult result)
{
    switch (result) {
    case VK_SUCCESS:
        return "VK_SUCCESS";
    case VK_NOT_READY:
        return "VK_NOT_READY";
    case VK_TIMEOUT:
        return "VK_TIMEOUT";
    case VK_EVENT_SET:
        return "VK_EVENT_SET";
    case VK_EVENT_RESET:
        return "VK_EVENT_RESET";
    case VK_INCOMPLETE:
        return "VK_INCOMPLETE";
    case VK_ERROR_OUT_OF_HOST_MEMORY:
        return "VK_ERROR_OUT_OF_HOST_MEMORY";
    case VK_ERROR_OUT_OF_DEVICE_MEMORY:
        return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
    case VK_ERROR_INITIALIZATION_FAILED:
        return "VK_ERROR_INITIALIZATION_FAILED";
    case VK_ERROR_DEVICE_LOST:
        return "VK_ERROR_DEVICE_LOST";
    case VK_ERROR_MEMORY_MAP_FAILED:
        return "VK_ERROR_MEMORY_MAP_FAILED";
    case VK_ERROR_LAYER_NOT_PRESENT:
        return "VK_ERROR_LAYER_NOT_PRESENT";
    case VK_ERROR_EXTENSION_NOT_PRESENT:
        return "VK_ERROR_EXTENSION_NOT_PRESENT";
    case VK_ERROR_FEATURE_NOT_PRESENT:
        return "VK_ERROR_FEATURE_NOT_PRESENT";
    case VK_ERROR_INCOMPATIBLE_DRIVER:
        return "VK_ERROR_INCOMPATIBLE_DRIVER";
    case VK_ERROR_TOO_MANY_OBJECTS:
        return "VK_ERROR_TOO_MANY_OBJECTS";
    case VK_ERROR_FORMAT_NOT_SUPPORTED:
        return "VK_ERROR_FORMAT_NOT_SUPPORTED";
    case VK_ERROR_SURFACE_LOST_KHR:
        return "VK_ERROR_SURFACE_LOST_KHR";
    case VK_ERROR_NATIVE_WINDOW_IN_USE_KHR:
        return "VK_ERROR_NATIVE_WINDOW_IN_USE_KHR";
    case VK_SUBOPTIMAL_KHR:
        return "VK_SUBOPTIMAL_KHR";
    case VK_ERROR_OUT_OF_DATE_KHR:
        return "VK_ERROR_OUT_OF_DATE_KHR";
    default:
        return "unknown VkResult";
    }
}

static bool vk_check(VkResult result, const char *operation)
{
    if (result == VK_SUCCESS)
        return true;
    fprintf(stderr, "[Vulkan] %s failed: %s (%d)\n", operation, vk_result_name(result), result);
    return false;
}

static VKAPI_ATTR VkBool32 VKAPI_CALL debug_callback(
    VkDebugUtilsMessageSeverityFlagBitsEXT severity, VkDebugUtilsMessageTypeFlagsEXT type,
    const VkDebugUtilsMessengerCallbackDataEXT *data, void *user_data)
{
    (void)type;
    struct gb_wall_vk_renderer *renderer = user_data;
    if (renderer && (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT))
        atomic_fetch_add_explicit(&renderer->validation_error_count, 1, memory_order_relaxed);
    const char *level = severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT     ? "ERROR"
                        : severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT ? "WARN"
                                                                                     : "INFO";
    fprintf(stderr, "[Vulkan %s] %s\n", level,
            data && data->pMessage ? data->pMessage : "validation message without text");
    return VK_FALSE;
}

static bool instance_extension_available(const char *name)
{
    uint32_t count = 0;
    if (vkEnumerateInstanceExtensionProperties(nullptr, &count, nullptr) != VK_SUCCESS)
        return false;
    VkExtensionProperties *properties = calloc(count, sizeof *properties);
    if (!properties)
        return false;
    bool available =
        vkEnumerateInstanceExtensionProperties(nullptr, &count, properties) == VK_SUCCESS;
    for (uint32_t index = 0; available && index < count; ++index) {
        if (strcmp(properties[index].extensionName, name) == 0) {
            free(properties);
            return true;
        }
    }
    free(properties);
    return false;
}

static bool instance_layer_available(const char *name)
{
    uint32_t count = 0;
    if (vkEnumerateInstanceLayerProperties(&count, nullptr) != VK_SUCCESS)
        return false;
    VkLayerProperties *properties = calloc(count, sizeof *properties);
    if (!properties)
        return false;
    bool available = vkEnumerateInstanceLayerProperties(&count, properties) == VK_SUCCESS;
    for (uint32_t index = 0; available && index < count; ++index) {
        if (strcmp(properties[index].layerName, name) == 0) {
            free(properties);
            return true;
        }
    }
    free(properties);
    return false;
}

static bool device_extension_available(VkPhysicalDevice physical_device, const char *name)
{
    uint32_t count = 0;
    if (vkEnumerateDeviceExtensionProperties(physical_device, nullptr, &count, nullptr) !=
        VK_SUCCESS)
        return false;
    VkExtensionProperties *properties = calloc(count, sizeof *properties);
    if (!properties)
        return false;
    bool available = vkEnumerateDeviceExtensionProperties(physical_device, nullptr, &count,
                                                          properties) == VK_SUCCESS;
    for (uint32_t index = 0; available && index < count; ++index) {
        if (strcmp(properties[index].extensionName, name) == 0) {
            free(properties);
            return true;
        }
    }
    free(properties);
    return false;
}

static bool track_memory(struct gb_wall_vk_renderer *renderer, struct gb_wall_vk_memory *memory)
{
    uint64_t total;
    if (ckd_add(&total, renderer->memory_stats.allocated_bytes, memory->size) ||
        renderer->memory_stats.allocation_count == UINT32_MAX)
        return false;
    memory->owner = renderer;
    renderer->memory_stats.allocated_bytes = total;
    renderer->memory_stats.allocation_count++;
    if (total > renderer->memory_stats.peak_bytes)
        renderer->memory_stats.peak_bytes = total;
    if (renderer->memory_stats.allocation_count > renderer->memory_stats.peak_allocation_count)
        renderer->memory_stats.peak_allocation_count = renderer->memory_stats.allocation_count;
#if defined(GAYBAR_TRACY)
    TracyCAllocN((const void *)(uintptr_t)memory->handle, (size_t)memory->size, "Vulkan VRAM");
#endif
    return true;
}
static void destroy_memory(VkDevice device, struct gb_wall_vk_memory *memory)
{
    if (memory->mapped)
        vkUnmapMemory(device, memory->handle);
    if (memory->handle) {
        if (memory->owner) {
#if defined(GAYBAR_TRACY)
            TracyCFreeN((const void *)(uintptr_t)memory->handle, "Vulkan VRAM");
#endif
            assert(memory->owner->memory_stats.allocated_bytes >= memory->size);
            assert(memory->owner->memory_stats.allocation_count != 0);
            memory->owner->memory_stats.allocated_bytes -= memory->size;
            memory->owner->memory_stats.allocation_count--;
        }
        vkFreeMemory(device, memory->handle, nullptr);
    }
    *memory = (struct gb_wall_vk_memory){};
}

static void destroy_buffer(VkDevice device, struct gb_wall_vk_buffer *buffer)
{
    if (buffer->handle)
        vkDestroyBuffer(device, buffer->handle, nullptr);
    destroy_memory(device, &buffer->memory);
    *buffer = (struct gb_wall_vk_buffer){};
}

static void destroy_image(VkDevice device, struct gb_wall_vk_image *image)
{
    for (uint32_t i = 0; i < image->mip_count; ++i)
        if (image->mip_views[i])
            vkDestroyImageView(device, image->mip_views[i], nullptr);
    if (image->view)
        vkDestroyImageView(device, image->view, nullptr);
    if (image->handle)
        vkDestroyImage(device, image->handle, nullptr);
    destroy_memory(device, &image->memory);
    *image = (struct gb_wall_vk_image){};
}

static void destroy_output_image(struct gb_wall_vk_output *o, struct gb_wall_vk_image *image)
{
    if (!image->handle)
        return;
    if (o->frame_pending)
        (void)wait_all_slots(o);
    destroy_image(o->renderer->device, image);
}

static bool find_memory_type_ex(const struct gb_wall_vk_renderer *renderer, uint32_t type_bits,
                                VkMemoryPropertyFlags required, VkMemoryPropertyFlags preferred,
                                VkMemoryPropertyFlags avoid, uint32_t *result)
{
    int best_score = -1000;
    uint32_t best = UINT32_MAX;
    for (uint32_t index = 0; index < renderer->memory_properties.memoryTypeCount; ++index) {
        VkMemoryPropertyFlags flags = renderer->memory_properties.memoryTypes[index].propertyFlags;
        if ((type_bits & (1u << index)) == 0 || (flags & required) != required)
            continue;
        int score = (int)__builtin_popcount(flags & preferred) * 4 -
                    (int)__builtin_popcount(flags & avoid) * 8;
        if (score > best_score) {
            best_score = score;
            best = index;
        }
    }
    if (best == UINT32_MAX)
        return false;
    *result = best;
    return true;
}

static bool find_memory_type(const struct gb_wall_vk_renderer *renderer, uint32_t type_bits,
                             VkMemoryPropertyFlags required, VkMemoryPropertyFlags preferred,
                             uint32_t *result)
{
    return find_memory_type_ex(renderer, type_bits, required, preferred, 0, result);
}

static bool resource_check(struct gb_wall_vk_renderer *renderer, VkResult result,
                           const char *operation)
{
    if (result == VK_ERROR_DEVICE_LOST)
        renderer->fatal = true;
    return vk_check(result, operation);
}

static bool allocate_memory_ex(struct gb_wall_vk_renderer *renderer,
                               const VkMemoryRequirements *requirements,
                               VkMemoryPropertyFlags required, VkMemoryPropertyFlags preferred,
                               VkMemoryPropertyFlags avoid, bool map, VkImage dedicated_image,
                               struct gb_wall_vk_memory *result)
{
    uint32_t type_index;
    if (!find_memory_type_ex(renderer, requirements->memoryTypeBits, required, preferred, avoid,
                             &type_index))
        return false;

    VkMemoryDedicatedAllocateInfo dedicated = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
        .image = dedicated_image,
    };
    VkMemoryAllocateInfo allocate_info = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = dedicated_image != VK_NULL_HANDLE ? &dedicated : nullptr,
        .allocationSize = requirements->size,
        .memoryTypeIndex = type_index,
    };
    struct gb_wall_vk_memory memory = {
        .size = requirements->size,
        .properties = renderer->memory_properties.memoryTypes[type_index].propertyFlags,
    };
    if (!resource_check(renderer,
                        vkAllocateMemory(renderer->device, &allocate_info, nullptr, &memory.handle),
                        "vkAllocateMemory"))
        return false;
    if (!track_memory(renderer, &memory)) {
        destroy_memory(renderer->device, &memory);
        return false;
    }
    if (map && !resource_check(
                   renderer,
                   vkMapMemory(renderer->device, memory.handle, 0, memory.size, 0, &memory.mapped),
                   "vkMapMemory")) {
        destroy_memory(renderer->device, &memory);
        return false;
    }
    *result = memory;
    return true;
}

static bool allocate_memory(struct gb_wall_vk_renderer *renderer,
                            const VkMemoryRequirements *requirements,
                            VkMemoryPropertyFlags required, VkMemoryPropertyFlags preferred,
                            bool map, struct gb_wall_vk_memory *result)
{
    return allocate_memory_ex(renderer, requirements, required, preferred, 0, map, VK_NULL_HANDLE,
                              result);
}

static bool allocate_transient_memory(struct gb_wall_vk_renderer *renderer,
                                      const VkMemoryRequirements *requirements,
                                      VkImage dedicated_image, struct gb_wall_vk_memory *result)
{
    uint32_t lazy_type;
    if (find_memory_type(renderer, requirements->memoryTypeBits,
                         VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT,
                         VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &lazy_type)) {
        VkMemoryRequirements lazy = *requirements;
        lazy.memoryTypeBits = UINT32_C(1) << lazy_type;
        if (allocate_memory_ex(renderer, &lazy, VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT,
                               VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0, false, dedicated_image,
                               result))
            return true;
        if (renderer->fatal)
            return false;
    }
    VkMemoryRequirements fallback = *requirements;
    for (uint32_t i = 0; i < renderer->memory_properties.memoryTypeCount; ++i)
        if (renderer->memory_properties.memoryTypes[i].propertyFlags &
            VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT)
            fallback.memoryTypeBits &= ~(UINT32_C(1) << i);
    return allocate_memory_ex(renderer, &fallback, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                              VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                              VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                  VK_MEMORY_PROPERTY_DEVICE_COHERENT_BIT_AMD,
                              false, dedicated_image, result);
}

static bool create_buffer(struct gb_wall_vk_renderer *renderer, VkDeviceSize size,
                          VkBufferUsageFlags usage, VkMemoryPropertyFlags required,
                          VkMemoryPropertyFlags preferred, bool map,
                          struct gb_wall_vk_buffer *result)
{
    if (size == 0)
        return false;
    VkBufferCreateInfo create_info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = size,
        .usage = usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    struct gb_wall_vk_buffer buffer = {.capacity = size};
    if (!vk_check(vkCreateBuffer(renderer->device, &create_info, nullptr, &buffer.handle),
                  "vkCreateBuffer"))
        return false;

    VkMemoryRequirements requirements;
    vkGetBufferMemoryRequirements(renderer->device, buffer.handle, &requirements);
    if (!allocate_memory(renderer, &requirements, required, preferred, map, &buffer.memory) ||
        !vk_check(vkBindBufferMemory(renderer->device, buffer.handle, buffer.memory.handle, 0),
                  "vkBindBufferMemory")) {
        destroy_buffer(renderer->device, &buffer);
        return false;
    }
    *result = buffer;
    return true;
}

static bool image_extent_valid(const struct gb_wall_vk_renderer *renderer, uint32_t width,
                               uint32_t height)
{
    return width && height && width <= renderer->properties.limits.maxImageDimension2D &&
           height <= renderer->properties.limits.maxImageDimension2D;
}
static bool graphics_extent_valid(const struct gb_wall_vk_renderer *renderer, uint32_t width,
                                  uint32_t height)
{
    const VkPhysicalDeviceLimits *limits = &renderer->properties.limits;
    double viewport_width = (double)(float)width;
    double viewport_height = (double)(float)height;
    double minimum = (double)limits->viewportBoundsRange[0];
    double maximum = (double)limits->viewportBoundsRange[1];
    return image_extent_valid(renderer, width, height) && width <= limits->maxFramebufferWidth &&
           height <= limits->maxFramebufferHeight &&
           viewport_width <= (double)limits->maxViewportDimensions[0] &&
           viewport_height <= (double)limits->maxViewportDimensions[1] && !isnan(minimum) &&
           !isnan(maximum) && minimum <= 0 && maximum >= 0 && viewport_width <= maximum &&
           viewport_height <= maximum;
}
static bool create_image(struct gb_wall_vk_renderer *renderer, uint32_t width, uint32_t height,
                         VkFormat format, VkImageUsageFlags usage, struct gb_wall_vk_image *result)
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
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    struct gb_wall_vk_image image = {.width = width, .height = height, .format = format};
    if (!resource_check(renderer,
                        vkCreateImage(renderer->device, &create_info, nullptr, &image.handle),
                        "vkCreateImage"))
        return false;

    VkMemoryRequirements requirements;
    vkGetImageMemoryRequirements(renderer->device, image.handle, &requirements);
    /* Chain dedicated image allocation and prefer pure non-HOST_VISIBLE VRAM so
     * RADV GFX12 enables hardware PTE.DCC write compression on large textures. */
    VkImage dedicated = requirements.size >= (64u << 10) ? image.handle : VK_NULL_HANDLE;
    bool allocated =
        (usage & VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT)
            ? allocate_transient_memory(renderer, &requirements, dedicated, &image.memory)
            : allocate_memory_ex(renderer, &requirements, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                                 VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                     VK_MEMORY_PROPERTY_DEVICE_COHERENT_BIT_AMD,
                                 false, dedicated, &image.memory);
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

static bool present_format_extent(const VkImageFormatProperties *properties, VkExtent2D extent)
{
    VkDeviceSize bytes;
    return extent.width && extent.height && extent.width <= properties->maxExtent.width &&
           extent.height <= properties->maxExtent.height && properties->maxExtent.depth >= 1 &&
           properties->maxMipLevels >= 1 && properties->maxArrayLayers >= 1 &&
           (properties->sampleCounts & VK_SAMPLE_COUNT_1_BIT) &&
           !ckd_mul(&bytes, (VkDeviceSize)extent.width, (VkDeviceSize)extent.height) &&
           !ckd_mul(&bytes, bytes, (VkDeviceSize)4) && bytes <= properties->maxResourceSize;
}

static bool present_modifier_exportable(struct gb_wall_vk_renderer *renderer, uint64_t modifier,
                                        VkImageUsageFlags usage, VkExtent2D extent)
{
    VkPhysicalDeviceExternalImageFormatInfo external = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
    };
    VkPhysicalDeviceImageDrmFormatModifierInfoEXT drm = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT,
        .pNext = &external,
        .drmFormatModifier = modifier,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
    };
    VkPhysicalDeviceImageFormatInfo2 info = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
        .pNext = &drm,
        .format = GB_WALL_VK_PRESENT_FORMAT,
        .type = VK_IMAGE_TYPE_2D,
        .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
        .usage = usage,
    };
    VkExternalImageFormatProperties external_properties = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES,
    };
    VkImageFormatProperties2 properties = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2,
        .pNext = &external_properties,
    };
    return vkGetPhysicalDeviceImageFormatProperties2(renderer->physical_device, &info,
                                                     &properties) == VK_SUCCESS &&
           present_format_extent(&properties.imageFormatProperties, extent) &&
           (external_properties.externalMemoryProperties.externalMemoryFeatures &
            VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT) != 0;
}

/* Layouts that differ only in a field their definition makes allocation
 * granularity form one family; within a family the smallest allocation for
 * the output extent is preferred. The AMD GFX12 4K, 64K and 256K 2D swizzles
 * qualify. Mesa ac_surface.c (ac_get_supported_modifiers, GFX12): chip
 * properties no longer affect tiling and every mode is displayable, and the
 * KMS primary plane accepts each. On Navi 48 a full transition took the same
 * GPU time with 4K and 64K blocks at 5120x2880, 3840x2160 and 1920x1080, and so
 * did the pass that samples the whole buffer, as a compositor does. The block
 * size therefore only decides padding: 64K rounds a 5120x2880 image up by
 * 1.25 MiB, 4K by nothing. The 256B swizzle stays out: it pads least but that
 * sampling pass ran 0.7 to 1.5% slower at every one of those extents. DCC
 * settings stay those of the driver's own first choice. Every other modifier
 * is a family of one and keeps the driver's order. */
static uint64_t present_layout_family(uint64_t modifier)
{
    if (!IS_AMD_FMT_MOD(modifier) ||
        AMD_FMT_MOD_GET(TILE_VERSION, modifier) != AMD_FMT_MOD_TILE_VER_GFX12)
        return modifier;
    switch (AMD_FMT_MOD_GET(TILE, modifier)) {
    case AMD_FMT_MOD_TILE_GFX12_4K_2D:
    case AMD_FMT_MOD_TILE_GFX12_64K_2D:
    case AMD_FMT_MOD_TILE_GFX12_256K_2D:
        return modifier & AMD_FMT_MOD_CLEAR(TILE);
    default:
        return modifier;
    }
}

/* Compositor tranche first, then XRGB, then the driver's order of families,
 * then allocation size inside a family, then the driver's order again. Every
 * key is a fixed property of the candidate, so the order is total. */
static int candidate_order(const void *left, const void *right)
{
    const struct present_candidate *a = left, *b = right;
    if (a->preference != b->preference)
        return a->preference < b->preference ? -1 : 1;
    if (a->format != b->format)
        return a->format == DRM_FORMAT_XRGB8888 ? -1 : 1;
    if (a->family != b->family)
        return a->family < b->family ? -1 : 1;
    if (a->bytes != b->bytes)
        return a->bytes < b->bytes ? -1 : 1;
    if (a->order != b->order)
        return a->order < b->order ? -1 : 1;
    return (a->sampling > b->sampling) - (a->sampling < b->sampling);
}
static bool add_present_candidate(struct gb_wall_vk_output *o, size_t *capacity,
                                  struct present_candidate candidate)
{
    if (o->candidate_count == *capacity) {
        size_t next = *capacity ? *capacity * 2 : 8;
        if (next <= *capacity || next > SIZE_MAX / 2)
            return false;
        void *p = reallocarray(o->candidates, next, sizeof(*o->candidates));
        if (!p)
            return false;
        o->candidates = p;
        *capacity = next;
    }
    o->candidates[o->candidate_count++] = candidate;
    return true;
}
static VkImageUsageFlags output_present_usage(const struct gb_wall_vk_output *o, bool sampled)
{
    VkImageUsageFlags usage = PRESENT_BASE_USAGE;
    if (sampled)
        usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
    if (!sampled || o->composition_readback_enabled)
        usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    return usage;
}

static VkResult create_present_handle(struct gb_wall_vk_renderer *renderer, VkExtent2D extent,
                                      uint64_t modifier, VkImageUsageFlags usage, VkImage *handle)
{
    VkExternalMemoryImageCreateInfo external = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
    };
    VkImageDrmFormatModifierListCreateInfoEXT modifiers = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT,
        .pNext = &external,
        .drmFormatModifierCount = 1,
        .pDrmFormatModifiers = &modifier,
    };
    VkImageCreateInfo create_info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = &modifiers,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = GB_WALL_VK_PRESENT_FORMAT,
        .extent = {.width = extent.width, .height = extent.height, .depth = 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
        .usage = usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    return vkCreateImage(renderer->device, &create_info, nullptr, handle);
}

/* Bytes the driver allocates for one presentation image of this layout at the
 * output extent, or UINT64_MAX when it cannot be created for presentation.
 * The layout is fixed by the modifier; no memory is bound. */
static VkDeviceSize present_layout_bytes(struct gb_wall_vk_output *o, uint64_t modifier,
                                         bool sampleable)
{
    struct gb_wall_vk_renderer *r = o->renderer;
    VkImageUsageFlags usage = output_present_usage(o, sampleable);
    if (!graphics_extent_valid(r, o->extent.width, o->extent.height) ||
        !present_modifier_exportable(r, modifier, usage, o->extent))
        return UINT64_MAX;
    VkImage image = VK_NULL_HANDLE;
    if (!resource_check(r, create_present_handle(r, o->extent, modifier, usage, &image),
                        "vkCreateImage(dma-buf layout size)"))
        return UINT64_MAX;
    VkMemoryRequirements requirements;
    vkGetImageMemoryRequirements(r->device, image, &requirements);
    vkDestroyImage(r->device, image, nullptr);
    return requirements.size;
}

static bool prepare_present_candidates(struct gb_wall_vk_output *o)
{
    const struct gb_gpu_offer *offer = o->offer ? o->offer : o->renderer->offer;
    if (!offer)
        return false;
    free(o->candidates);
    o->candidates = nullptr;
    o->candidate_count = o->preferred = 0;
    size_t tranches = gb_gpu_offer_tranches(offer), capacity = 0;
    bool legacy = gb_gpu_offer_main_device(offer, nullptr);
    VkDrmFormatModifierPropertiesList2EXT list = {
        .sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_2_EXT};
    VkFormatProperties2 properties = {.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2,
                                      .pNext = &list};
    VkPhysicalDevice physical = o->renderer->physical_device;
    vkGetPhysicalDeviceFormatProperties2(physical, GB_WALL_VK_PRESENT_FORMAT, &properties);
    if (!list.drmFormatModifierCount)
        return false;
    list.pDrmFormatModifierProperties =
        calloc(list.drmFormatModifierCount, sizeof(*list.pDrmFormatModifierProperties));
    if (!list.pDrmFormatModifierProperties)
        return false;
    vkGetPhysicalDeviceFormatProperties2(physical, GB_WALL_VK_PRESENT_FORMAT, &properties);
    bool ok = true;
    const VkFormatFeatureFlags2 required =
        VK_FORMAT_FEATURE_2_COLOR_ATTACHMENT_BIT |
        (o->composition_readback_enabled ? VK_FORMAT_FEATURE_2_TRANSFER_SRC_BIT : 0);
    const VkFormatFeatureFlags2 sampled =
        VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    for (uint32_t i = 0; i < list.drmFormatModifierCount && ok; ++i) {
        const VkDrmFormatModifierProperties2EXT *p = list.pDrmFormatModifierProperties + i;
        VkFormatFeatureFlags2 features = p->drmFormatModifierTilingFeatures;
        bool sampleable = (features & sampled) == sampled;
        bool can_copy = (features & VK_FORMAT_FEATURE_2_TRANSFER_SRC_BIT) != 0;
        bool can_transfer_dst = (features & VK_FORMAT_FEATURE_2_TRANSFER_DST_BIT) != 0;
        if (p->drmFormatModifier == DRM_FORMAT_MOD_INVALID || (features & required) != required ||
            (!sampleable && !can_copy) || !p->drmFormatModifierPlaneCount ||
            p->drmFormatModifierPlaneCount > 4)
            continue;
        /* Size only orders layouts inside a family the driver lists more than once. */
        uint64_t family_key = present_layout_family(p->drmFormatModifier);
        uint32_t family = i;
        bool shared = false;
        for (uint32_t j = 0; j < list.drmFormatModifierCount; ++j) {
            if (j == i || present_layout_family(
                              list.pDrmFormatModifierProperties[j].drmFormatModifier) != family_key)
                continue;
            shared = true;
            if (j < family)
                family = j;
        }
        VkDeviceSize bytes = shared ? present_layout_bytes(o, p->drmFormatModifier, sampleable) : 0;
        if (o->renderer->fatal)
            ok = false;
        for (unsigned pass = 0; pass < 2 && ok; ++pass) {
            struct present_candidate c = {
                .modifier = p->drmFormatModifier,
                .bytes = bytes,
                .planes = p->drmFormatModifierPlaneCount,
                .format = pass ? DRM_FORMAT_ARGB8888 : DRM_FORMAT_XRGB8888,
                .order = i,
                .family = family,
                .preference = SIZE_MAX,
                .sampleable = sampleable,
                .can_copy = can_copy,
                .can_transfer_dst = can_transfer_dst,
                .blend = (features & VK_FORMAT_FEATURE_2_COLOR_ATTACHMENT_BLEND_BIT) != 0};
            size_t first = o->candidate_count;
            for (size_t t = 0; t < tranches && ok; ++t) {
                if (!gb_gpu_offer_contains(offer, t, c.format, c.modifier))
                    continue;
                if (c.preference == SIZE_MAX)
                    c.preference = t;
                const struct gb_gpu_tranche *tr = gb_gpu_offer_tranche(offer, t);
                if (legacy || !(tr->flags & GB_GPU_SAMPLING))
                    continue;
                c.device = tr->target;
                bool duplicate = false;
                for (size_t j = first; j < o->candidate_count; ++j)
                    duplicate |= o->candidates[j].device == c.device;
                if (!duplicate) {
                    c.has_device = true;
                    c.sampling = t;
                    ok = add_present_candidate(o, &capacity, c);
                }
            }
            if (ok && o->candidate_count == first && !legacy) {
                /* Direct-scanout-only modifier tranche without a sampling tranche. */
                for (size_t t = 0; t < tranches && ok; ++t) {
                    if (!gb_gpu_offer_contains(offer, t, c.format, c.modifier))
                        continue;
                    const struct gb_gpu_tranche *tr = gb_gpu_offer_tranche(offer, t);
                    if (!(tr->flags & GB_GPU_SCANOUT))
                        continue;
                    c.device = tr->target;
                    c.has_device = true;
                    c.sampling = t;
                    ok = add_present_candidate(o, &capacity, c);
                    break;
                }
            }
            if (ok && c.preference != SIZE_MAX) {
                c.has_device = false;
                c.sampling = SIZE_MAX;
                ok = add_present_candidate(o, &capacity, c);
            }
        }
    }
    free(list.pDrmFormatModifierProperties);
    if (ok && o->candidate_count) {
        qsort(o->candidates, o->candidate_count, sizeof(*o->candidates), candidate_order);
        return true;
    }
    return false;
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

static void destroy_present_image(VkDevice device, struct gb_wall_vk_present_image *image);
static bool try_present_slot(struct gb_wall_vk_output *, unsigned, size_t, size_t);

static void destroy_present_image(VkDevice device, struct gb_wall_vk_present_image *image)
{
    struct gb_wall_vk_renderer *r = image->output ? image->output->renderer : nullptr;
    if (image->output && image->output->frame_pending)
        (void)wait_all_slots(image->output);
    if (image->acquire_sem)
        vkDestroySemaphore(device, image->acquire_sem, nullptr);
    if (image->release_sem)
        vkDestroySemaphore(device, image->release_sem, nullptr);
    if (image->event_fd >= 0)
        close(image->event_fd);
    if (r && r->drm_fd >= 0) {
        if (image->acquire_syncobj)
            (void)drmSyncobjDestroy(r->drm_fd, image->acquire_syncobj);
        if (image->release_syncobj)
            (void)drmSyncobjDestroy(r->drm_fd, image->release_syncobj);
    }
    if (image->has_dmabuf_fd && image->dmabuf_fd >= 0)
        close(image->dmabuf_fd);
    destroy_image(device, &image->image);
    *image = (struct gb_wall_vk_present_image){.event_fd = -1, .dmabuf_fd = -1};
}

static bool init_present_slot_syncobjs(struct gb_wall_vk_renderer *r,
                                       struct gb_wall_vk_present_image *slot)
{
    int drm_fd = ensure_renderer_drm_fd(r);
    if (drm_fd < 0)
        return false;
    if (drmSyncobjCreate(drm_fd, 0, &slot->acquire_syncobj) != 0)
        return false;
    if (drmSyncobjCreate(drm_fd, 0, &slot->release_syncobj) != 0)
        return false;
    int acq_fd = -1, rel_fd = -1;
    if (drmSyncobjHandleToFD(drm_fd, slot->acquire_syncobj, &acq_fd) != 0 || acq_fd < 0)
        return false;
    if (drmSyncobjHandleToFD(drm_fd, slot->release_syncobj, &rel_fd) != 0 || rel_fd < 0) {
        close(acq_fd);
        return false;
    }
    VkSemaphoreTypeCreateInfo ti = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
        .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
        .initialValue = 0,
    };
    VkSemaphoreCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
        .pNext = &ti,
    };
    if (!vk_check(vkCreateSemaphore(r->device, &ci, nullptr, &slot->acquire_sem),
                  "vkCreateSemaphore(slot acquire timeline)") ||
        !vk_check(vkCreateSemaphore(r->device, &ci, nullptr, &slot->release_sem),
                  "vkCreateSemaphore(slot release timeline)")) {
        close(acq_fd);
        close(rel_fd);
        return false;
    }
    VkImportSemaphoreFdInfoKHR imp = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR,
        .semaphore = slot->acquire_sem,
        .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT,
        .fd = acq_fd,
    };
    if (!vk_check(r->import_semaphore_fd(r->device, &imp), "vkImportSemaphoreFdKHR(slot acq)")) {
        close(acq_fd);
        close(rel_fd);
        return false;
    }
    imp.semaphore = slot->release_sem;
    imp.fd = rel_fd;
    if (!vk_check(r->import_semaphore_fd(r->device, &imp), "vkImportSemaphoreFdKHR(slot rel)")) {
        close(rel_fd);
        return false;
    }
    return true;
}

static bool create_present_image(struct gb_wall_vk_output *output,
                                 const struct present_candidate *candidate, VkImageUsageFlags usage,
                                 struct gb_wall_vk_present_image *result)
{
    uint32_t drm_format = candidate->format, plane_count = candidate->planes;
    uint64_t modifier = candidate->modifier;
    struct gb_wall_vk_renderer *renderer = output->renderer;
    if (!graphics_extent_valid(renderer, output->extent.width, output->extent.height))
        return false;
    *result = (struct gb_wall_vk_present_image){
        .output = output,
        .event_fd = -1,
        .dmabuf_fd = -1,
    };
    result->image.width = output->extent.width;
    result->image.height = output->extent.height;
    result->image.format = GB_WALL_VK_PRESENT_FORMAT;
    if (!resource_check(
            renderer,
            create_present_handle(renderer, output->extent, modifier, usage, &result->image.handle),
            "vkCreateImage(dma-buf present)"))
        return false;

    VkMemoryRequirements requirements;
    vkGetImageMemoryRequirements(renderer->device, result->image.handle, &requirements);
    uint32_t memory_type;
    if (!find_memory_type_ex(
            renderer, requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_DEVICE_COHERENT_BIT_AMD,
            &memory_type))
        goto failed;
    VkExportMemoryAllocateInfo export_info = {
        .sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
    };
    VkMemoryDedicatedAllocateInfo dedicated = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
        .pNext = &export_info,
        .image = result->image.handle,
    };
    VkMemoryAllocateInfo allocation = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &dedicated,
        .allocationSize = requirements.size,
        .memoryTypeIndex = memory_type,
    };
    result->image.memory.size = requirements.size;
    result->image.memory.properties =
        renderer->memory_properties.memoryTypes[memory_type].propertyFlags;
    if (!resource_check(
            renderer,
            vkAllocateMemory(renderer->device, &allocation, nullptr, &result->image.memory.handle),
            "vkAllocateMemory(dma-buf present)"))
        goto failed;
    if (!track_memory(renderer, &result->image.memory) ||
        !resource_check(renderer,
                        vkBindImageMemory(renderer->device, result->image.handle,
                                          result->image.memory.handle, 0),
                        "vkBindImageMemory(dma-buf present)"))
        goto failed;

    VkImageViewCreateInfo view_info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = result->image.handle,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = GB_WALL_VK_PRESENT_FORMAT,
        .subresourceRange =
            {
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .levelCount = 1,
                .layerCount = 1,
            },
    };
    if (!resource_check(
            renderer, vkCreateImageView(renderer->device, &view_info, nullptr, &result->image.view),
            "vkCreateImageView(dma-buf present)"))
        goto failed;

    VkImageDrmFormatModifierPropertiesEXT modifier_properties = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_PROPERTIES_EXT,
    };
    if (!resource_check(renderer,
                        renderer->get_image_drm_format_modifier_properties(
                            renderer->device, result->image.handle, &modifier_properties),
                        "vkGetImageDrmFormatModifierPropertiesEXT") ||
        modifier_properties.drmFormatModifier != modifier)
        goto failed;
    VkMemoryGetFdInfoKHR fd_info = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR,
        .memory = result->image.memory.handle,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
    };
    int memory_fd = -1;
    if (!resource_check(renderer, renderer->get_memory_fd(renderer->device, &fd_info, &memory_fd),
                        "vkGetMemoryFdKHR") ||
        memory_fd < 0)
        goto failed;
    result->dmabuf_fd = memory_fd;
    result->has_dmabuf_fd = true;

    dev_t render_node = renderer->has_render_dev    ? renderer->render_dev
                        : renderer->has_primary_dev ? renderer->primary_dev
                                                    : 0;
    result->info = (struct gb_gpu_image_info){
        .encoding = GB_COLOR_SRGB,
        .device_epoch = 1,
        .modifier = modifier,
        .allocation_bytes = requirements.size,
        .renderer = render_node,
        .sampler = candidate->has_device ? candidate->device : render_node,
        .format = drm_format,
        .width = output->extent.width,
        .height = output->extent.height,
        .plane_count = plane_count,
        .memory_type = memory_type,
    };
    snprintf(result->info.device_name, sizeof(result->info.device_name), "%s",
             renderer->properties.deviceName);
    for (uint32_t plane = 0; plane < plane_count; ++plane) {
        VkImageSubresource subresource = {
            .aspectMask = memory_plane_aspect(plane),
        };
        VkSubresourceLayout layout;
        vkGetImageSubresourceLayout(renderer->device, result->image.handle, &subresource, &layout);
        if (subresource.aspectMask == 0 || layout.offset > UINT32_MAX ||
            layout.rowPitch > UINT32_MAX)
            goto failed;
        result->info.planes[plane] = (struct gb_gpu_plane){
            .offset = (uint32_t)layout.offset,
            .stride = (uint32_t)layout.rowPitch,
        };
    }
    if (output->explicit_sync && !init_present_slot_syncobjs(renderer, result))
        goto failed;
    return true;

failed:
    destroy_present_image(renderer->device, result);
    return false;
}

static bool try_present_slot(struct gb_wall_vk_output *o, unsigned index, size_t next, size_t tried)
{
    struct gb_wall_vk_present_image *slot = o->present_images + index;
    struct gb_wall_vk_renderer *r = o->renderer;
    if (!o->dmabuf_mode) {
        *slot = (struct gb_wall_vk_present_image){
            .output = o,
            .event_fd = -1,
            .dmabuf_fd = -1,
        };
        return create_image(r, o->extent.width, o->extent.height, GB_WALL_VK_PRESENT_FORMAT,
                            o->present_usage, &slot->image);
    }
    size_t n = o->candidate_count, total = 2 * n;
    if (!n)
        return false;
    while (tried < total) {
        size_t choice = next % total;
        next = choice + 1;
        ++tried;
        const struct present_candidate *c = o->candidates + choice % n;
        bool sampled = choice < n;
#ifdef GB_WALL_FORCE_CAPTURE_COPY
        if (sampled)
            continue;
#endif
        if ((sampled && !c->sampleable) || (!sampled && !c->can_copy))
            continue;
        VkImageUsageFlags usage = output_present_usage(o, sampled);
        bool transfer_dst = c->can_transfer_dst &&
                            present_modifier_exportable(
                                r, c->modifier, usage | VK_IMAGE_USAGE_TRANSFER_DST_BIT, o->extent);
        if (transfer_dst)
            usage |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        else if (!present_modifier_exportable(r, c->modifier, usage, o->extent))
            continue;
        if (create_present_image(o, c, usage, slot)) {
            slot->choice = choice;
            slot->tries = tried;
            slot->can_transfer_dst = transfer_dst;
            return true;
        }
        if (r->fatal)
            break;
    }
    slot->exhausted = true;
    return false;
}

static bool initialize_present_images(struct gb_wall_vk_output *o)
{
    struct gb_wall_vk_renderer *r = o->renderer;
    o->draw_pipelines = r->pipelines;
    if (o->dmabuf_mode)
        return prepare_present_candidates(o);
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
#ifdef GB_WALL_FORCE_CAPTURE_COPY
        if (!attempt)
            continue;
#endif
        o->present_usage = output_present_usage(o, !attempt);
        VkImageFormatProperties properties;
        if (vkGetPhysicalDeviceImageFormatProperties(
                r->physical_device, GB_WALL_VK_PRESENT_FORMAT, VK_IMAGE_TYPE_2D,
                VK_IMAGE_TILING_OPTIMAL, o->present_usage, 0, &properties) == VK_SUCCESS &&
            present_format_extent(&properties, o->extent) && try_present_slot(o, 0, 0, 0))
            return true;
    }
    return false;
}

static void image_barrier_queues_ex(VkCommandBuffer command_buffer, VkImage image,
                                    VkPipelineStageFlags2 source_stage,
                                    VkAccessFlags2 source_access,
                                    VkPipelineStageFlags2 destination_stage,
                                    VkAccessFlags2 destination_access, VkImageLayout old_layout,
                                    VkImageLayout new_layout, uint32_t source_queue,
                                    uint32_t destination_queue, bool acquire_unmodified)
{
    VkExternalMemoryAcquireUnmodifiedEXT unmod = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_ACQUIRE_UNMODIFIED_EXT,
        .acquireUnmodifiedMemory = VK_TRUE,
    };
    VkImageMemoryBarrier2 barrier = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
        .pNext = acquire_unmodified ? &unmod : nullptr,
        .srcStageMask = source_stage,
        .srcAccessMask = source_access,
        .dstStageMask = destination_stage,
        .dstAccessMask = destination_access,
        .oldLayout = old_layout,
        .newLayout = new_layout,
        .srcQueueFamilyIndex = source_queue,
        .dstQueueFamilyIndex = destination_queue,
        .image = image,
        .subresourceRange =
            {
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
    };
    VkDependencyInfo dependency = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .imageMemoryBarrierCount = 1,
        .pImageMemoryBarriers = &barrier,
    };
    vkCmdPipelineBarrier2(command_buffer, &dependency);
}

static void image_barrier_queues(VkCommandBuffer command_buffer, VkImage image,
                                 VkPipelineStageFlags2 source_stage, VkAccessFlags2 source_access,
                                 VkPipelineStageFlags2 destination_stage,
                                 VkAccessFlags2 destination_access, VkImageLayout old_layout,
                                 VkImageLayout new_layout, uint32_t source_queue,
                                 uint32_t destination_queue)
{
    image_barrier_queues_ex(command_buffer, image, source_stage, source_access, destination_stage,
                            destination_access, old_layout, new_layout, source_queue,
                            destination_queue, false);
}

static void image_barrier(VkCommandBuffer command_buffer, VkImage image,
                          VkPipelineStageFlags2 source_stage, VkAccessFlags2 source_access,
                          VkPipelineStageFlags2 destination_stage,
                          VkAccessFlags2 destination_access, VkImageLayout old_layout,
                          VkImageLayout new_layout)
{
    image_barrier_queues(command_buffer, image, source_stage, source_access, destination_stage,
                         destination_access, old_layout, new_layout, VK_QUEUE_FAMILY_IGNORED,
                         VK_QUEUE_FAMILY_IGNORED);
}

static void buffer_barrier(VkCommandBuffer command_buffer, VkPipelineStageFlags2 source_stage,
                           VkAccessFlags2 source_access, VkPipelineStageFlags2 destination_stage,
                           VkAccessFlags2 destination_access)
{
    VkMemoryBarrier2 barrier = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = source_stage,
        .srcAccessMask = source_access,
        .dstStageMask = destination_stage,
        .dstAccessMask = destination_access,
    };
    VkDependencyInfo dependency = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .memoryBarrierCount = 1,
        .pMemoryBarriers = &barrier,
    };
    vkCmdPipelineBarrier2(command_buffer, &dependency);
}

static bool string_is_true(const char *value)
{
    return value && (strcmp(value, "1") == 0 || strcasecmp(value, "true") == 0 ||
                     strcasecmp(value, "yes") == 0);
}

static bool create_debug_messenger(struct gb_wall_vk_renderer *renderer)
{
    PFN_vkCreateDebugUtilsMessengerEXT create_messenger =
        (PFN_vkCreateDebugUtilsMessengerEXT)vkGetInstanceProcAddr(renderer->instance,
                                                                  "vkCreateDebugUtilsMessengerEXT");
    if (!create_messenger)
        return false;
    VkDebugUtilsMessengerCreateInfoEXT create_info = {
        .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT,
        .messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
                           VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT,
        .messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                       VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                       VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT,
        .pfnUserCallback = debug_callback,
        .pUserData = renderer,
    };
    return vk_check(
        create_messenger(renderer->instance, &create_info, nullptr, &renderer->debug_messenger),
        "vkCreateDebugUtilsMessengerEXT");
}

static void destroy_debug_messenger(struct gb_wall_vk_renderer *renderer)
{
    if (!renderer->debug_messenger)
        return;
    PFN_vkDestroyDebugUtilsMessengerEXT destroy_messenger =
        (PFN_vkDestroyDebugUtilsMessengerEXT)vkGetInstanceProcAddr(
            renderer->instance, "vkDestroyDebugUtilsMessengerEXT");
    if (destroy_messenger)
        destroy_messenger(renderer->instance, renderer->debug_messenger, nullptr);
    renderer->debug_messenger = VK_NULL_HANDLE;
}

static bool create_instance(struct gb_wall_vk_renderer *renderer, bool allow_icd_scope)
{
    uint32_t loader_version = VK_API_VERSION_1_0;
    if (!vk_check(vkEnumerateInstanceVersion(&loader_version), "vkEnumerateInstanceVersion") ||
        loader_version < GB_WALL_VK_REQUIRED_API_VERSION) {
        fprintf(stderr, "FATAL: gaybar-wallpaper requires Vulkan 1.4; loader exposes %u.%u.%u.\n",
                VK_API_VERSION_MAJOR(loader_version), VK_API_VERSION_MINOR(loader_version),
                VK_API_VERSION_PATCH(loader_version));
        return false;
    }

    struct gb_vk_mesa_cache_scope mesa_scope = {};
    gb_vk_mesa_cache_scope_begin(&mesa_scope);
    struct gb_vk_icd_scope icd_scope = {};
    renderer->icd_scoped =
        allow_icd_scope && gb_vk_icd_scope_begin(&icd_scope, renderer->device_selector);

    const char *extensions[1];
    uint32_t extension_count = 0;

#if defined(NDEBUG)
    bool validation_requested = string_is_true(getenv("GAYBAR_WALLPAPER_VALIDATION"));
#else
    bool validation_requested = !getenv("GAYBAR_WALLPAPER_VALIDATION") ||
                                string_is_true(getenv("GAYBAR_WALLPAPER_VALIDATION"));
#endif
    const char *layers[] = {"VK_LAYER_KHRONOS_validation"};
    if (validation_requested && instance_layer_available(layers[0]) &&
        instance_extension_available(VK_EXT_DEBUG_UTILS_EXTENSION_NAME)) {
        extensions[extension_count++] = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
        renderer->validation_enabled = true;
    } else if (validation_requested) {
        fprintf(
            stderr,
            "[Vulkan] Validation was requested but VK_LAYER_KHRONOS_validation is unavailable.\n");
        if (string_is_true(getenv("GAYBAR_WALLPAPER_VALIDATION"))) {
            gb_vk_icd_scope_end(&icd_scope);
            gb_vk_mesa_cache_scope_end(&mesa_scope);
            return false;
        }
    }

    VkApplicationInfo application_info = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "gaybar-wallpaper",
        .applicationVersion = VK_MAKE_API_VERSION(0, 0, 0, 1),
        .pEngineName = "gaybar-wallpaper-vulkan",
        .engineVersion = VK_MAKE_API_VERSION(0, 0, 0, 1),
        .apiVersion = GB_WALL_VK_REQUIRED_API_VERSION,
    };
    VkDebugUtilsMessengerCreateInfoEXT creation_debug = {
        .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT,
        .messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
                           VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT,
        .messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                       VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                       VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT,
        .pfnUserCallback = debug_callback,
        .pUserData = renderer,
    };
    VkInstanceCreateInfo create_info = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pNext = renderer->validation_enabled ? &creation_debug : nullptr,
        .pApplicationInfo = &application_info,
        .enabledLayerCount = renderer->validation_enabled ? 1u : 0u,
        .enabledExtensionCount = extension_count,
        .ppEnabledLayerNames = renderer->validation_enabled ? layers : nullptr,
        .ppEnabledExtensionNames = extensions,
    };
    bool created =
        vk_check(vkCreateInstance(&create_info, nullptr, &renderer->instance), "vkCreateInstance");
    gb_vk_icd_scope_end(&icd_scope);
    gb_vk_mesa_cache_scope_end(&mesa_scope);
    if (!created)
        return false;
    if (renderer->validation_enabled && !create_debug_messenger(renderer))
        return false;
    return true;
}

static bool format_supports(VkPhysicalDevice physical_device, VkFormat format,
                            VkFormatFeatureFlags2 required)
{
    VkFormatProperties3 properties3 = {.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3};
    VkFormatProperties2 properties2 = {
        .sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2,
        .pNext = &properties3,
    };
    vkGetPhysicalDeviceFormatProperties2(physical_device, format, &properties2);
    return (properties3.optimalTilingFeatures & required) == required;
}

static uint32_t wallpaper_device_preference(VkPhysicalDeviceType type)
{
    switch (type) {
    case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:
        return 5;
    case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU:
        return 4;
    case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:
        return 3;
    case VK_PHYSICAL_DEVICE_TYPE_OTHER:
        return 2;
    case VK_PHYSICAL_DEVICE_TYPE_CPU:
        return 0;
    default:
        return 0;
    }
}

static const char *physical_device_type_name(VkPhysicalDeviceType type)
{
    switch (type) {
    case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:
        return "discrete";
    case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU:
        return "integrated";
    case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:
        return "virtual";
    case VK_PHYSICAL_DEVICE_TYPE_CPU:
        return "cpu";
    case VK_PHYSICAL_DEVICE_TYPE_OTHER:
    default:
        return "other";
    }
}

static bool parse_device_index(const char *selector, uint32_t *result)
{
    if (!selector || !*selector)
        return false;
    errno = 0;
    char *end = nullptr;
    unsigned long index = strtoul(selector, &end, 10);
    if (errno || end == selector || *end || index > UINT32_MAX)
        return false;
    *result = (uint32_t)index;
    return true;
}

static bool device_selector_matches(const char *selector, uint32_t index,
                                    const VkPhysicalDeviceProperties *properties)
{
    if (!selector || !*selector || strcasecmp(selector, "auto") == 0)
        return properties->deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU;

    uint32_t requested_index;
    if (parse_device_index(selector, &requested_index))
        return requested_index == index;

    const char *type = physical_device_type_name(properties->deviceType);
    if (strcasecmp(selector, "discrete") == 0 || strcasecmp(selector, "integrated") == 0 ||
        strcasecmp(selector, "virtual") == 0 || strcasecmp(selector, "cpu") == 0 ||
        strcasecmp(selector, "other") == 0)
        return strcasecmp(selector, type) == 0;

    return strcasestr(properties->deviceName, selector) != nullptr;
}

static bool write_atomic_cache_file(const char *path, const void *bytes, size_t size)
{
    char *tmp = nullptr;
    if (asprintf(&tmp, "%s.tmp.XXXXXX", path) <= 0 || !tmp)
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

static void wall_spirv_digest(uint8_t out[8])
{
#if __has_embed("spirv_digest.bin")
    memcpy(out, wall_spirv_digest_embedded, 8);
#else
    static constexpr size_t sizes[WALL_SPV_COUNT] = {
        sizeof spv_glassVertex,
        sizeof spv_effectsVertex,
        sizeof spv_revealFragment_local,
        sizeof spv_regularFragment_local,
        sizeof spv_clearFragment_local,
        sizeof spv_faceFragment_local,
        sizeof spv_tintMaskFragment,
        sizeof spv_tintGradientFragment_local,
        sizeof spv_tintCompositeFragment_local,
        sizeof spv_tintApplyMaskFragment_local,
        sizeof spv_highlightFragment_local,
        sizeof spv_wallpaperFragment,
        sizeof spv_sdfCacheFragment,
        sizeof spv_regularCachedFragment_local,
        sizeof spv_clearCachedFragment_local,
        sizeof spv_tintMaskCachedFragment,
        sizeof spv_highlightCachedFragment_local,
        sizeof spv_captureCopyFragment,
        sizeof spv_captureVertex,
        sizeof spv_capture4Fragment,
        sizeof spv_capture6Fragment,
        sizeof spv_capture8Fragment,
        sizeof spv_lg_blur_copy_base_mip,
        sizeof spv_lg_blur_downsample_agx2,
        sizeof spv_lg_blur_fused_capture_base_mip,
        sizeof spv_wallBackdrop,
    };
    uint64_t h = UINT64_C(0xcbf29ce484222325);
    for (unsigned i = 0; i < WALL_SPV_COUNT; ++i) {
        h ^= (uint64_t)sizes[i];
        h *= UINT64_C(0x100000001b3);
    }
    memcpy(out, &h, 8);
#endif
}

static bool load_spv_id_sidecar(struct gb_wall_vk_renderer *r)
{
    if (!r->has_shader_id || !r->pipeline_cache_path)
        return false;
    char *ids_path = nullptr;
    if (asprintf(&ids_path, "%s.ids", r->pipeline_cache_path) <= 0 || !ids_path)
        return false;
    bool loaded = false;
    int fd = open(ids_path, O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        struct wall_spv_id_disk disk = {};
        size_t got = 0;
        while (got < sizeof disk) {
            ssize_t n = read(fd, (uint8_t *)&disk + got, sizeof disk - got);
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0)
                break;
            got += (size_t)n;
        }
        close(fd);
        uint8_t expected_digest[8];
        wall_spirv_digest(expected_digest);
        if (got == sizeof disk && disk.magic == WALL_SPV_ID_MAGIC &&
            disk.version == WALL_SPV_ID_VERSION &&
            !memcmp(disk.spirv_digest, expected_digest, sizeof expected_digest) &&
            !memcmp(disk.pipeline_cache_uuid, r->properties.pipelineCacheUUID, VK_UUID_SIZE) &&
            !memcmp(disk.algorithm_uuid, r->shader_id_algo_uuid, VK_UUID_SIZE)) {
            for (unsigned i = 0; i < WALL_SPV_COUNT; ++i) {
                if (disk.entries[i].size > 0 &&
                    disk.entries[i].size <= VK_MAX_SHADER_MODULE_IDENTIFIER_SIZE_EXT) {
                    r->spv_ids[i] = disk.entries[i];
                    atomic_store_explicit(&r->spv_id_ready[i], true, memory_order_release);
                }
            }
            loaded = true;
        }
    }
    free(ids_path);
    return loaded;
}

static uint8_t *read_cache_blob(const char *path, size_t *size_out)
{
    *size_out = 0;
    if (!path)
        return nullptr;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return nullptr;
    uint8_t *data = nullptr;
    struct stat st;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 &&
        st.st_size <= (32ll << 20)) {
        data = malloc((size_t)st.st_size);
        if (data) {
            size_t got = 0;
            while (got < (size_t)st.st_size) {
                ssize_t n = read(fd, data + got, (size_t)st.st_size - got);
                if (n < 0 && errno == EINTR)
                    continue;
                if (n <= 0)
                    break;
                got += (size_t)n;
            }
            if (got == (size_t)st.st_size)
                *size_out = got;
            else {
                free(data);
                data = nullptr;
            }
        }
    }
    close(fd);
    return data;
}

static void init_pipeline_cache(struct gb_wall_vk_renderer *r)
{
    const char *xdg = getenv("XDG_CACHE_HOME");
    const char *home = getenv("HOME");
    char dir[PATH_MAX];
    int dn = -1;
    if (xdg && xdg[0] == '/')
        dn = snprintf(dir, sizeof dir, "%s/gaybar", xdg);
    else if (home && home[0] == '/')
        dn = snprintf(dir, sizeof dir, "%s/.cache/gaybar", home);
    uint8_t *initial_data = nullptr;
    size_t initial_size = 0;
    if (dn > 0 && (size_t)dn < sizeof dir) {
        (void)mkdir(dir, 0700);
        char uuid_hex[VK_UUID_SIZE * 2 + 1];
        for (size_t i = 0; i < VK_UUID_SIZE; ++i)
            snprintf(uuid_hex + i * 2, 3, "%02x", r->properties.pipelineCacheUUID[i]);
        if (asprintf(&r->pipeline_cache_path, "%s/wallpaper-vk-%04x-%04x-%s.bin", dir,
                     r->properties.vendorID, r->properties.deviceID, uuid_hex) < 0)
            r->pipeline_cache_path = nullptr;
        initial_data = read_cache_blob(r->pipeline_cache_path, &initial_size);
    }
    VkPipelineCacheCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO,
        .initialDataSize = initial_size,
        .pInitialData = initial_data,
    };
    bool warm = initial_size > 0;
    if (vkCreatePipelineCache(r->device, &ci, nullptr, &r->pipeline_cache) != VK_SUCCESS &&
        initial_data) {
        warm = false;
        ci.initialDataSize = 0;
        ci.pInitialData = nullptr;
        (void)vkCreatePipelineCache(r->device, &ci, nullptr, &r->pipeline_cache);
    }
    free(initial_data);
    if (warm)
        (void)load_spv_id_sidecar(r);
}

void gb_wall_vk_renderer_reload_cache(struct gb_wall_vk_renderer *r)
{
    if (!r || !r->device || !r->pipeline_cache || !r->pipeline_cache_path)
        return;
    size_t size = 0;
    uint8_t *data = read_cache_blob(r->pipeline_cache_path, &size);
    if (!data || !size) {
        free(data);
        return;
    }
    VkPipelineCacheCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO,
        .initialDataSize = size,
        .pInitialData = data,
    };
    VkPipelineCache fresh = VK_NULL_HANDLE;
    if (vkCreatePipelineCache(r->device, &ci, nullptr, &fresh) == VK_SUCCESS && fresh) {
        if (vkMergePipelineCaches(r->device, r->pipeline_cache, 1, &fresh) == VK_SUCCESS)
            (void)load_spv_id_sidecar(r);
        vkDestroyPipelineCache(r->device, fresh, nullptr);
    }
    free(data);
}

static void save_pipeline_cache(struct gb_wall_vk_renderer *r)
{
    if (!r->pipeline_cache || !r->pipeline_cache_path ||
        !atomic_load_explicit(&r->cache_dirty, memory_order_acquire))
        return;
    size_t size = 0;
    if (vkGetPipelineCacheData(r->device, r->pipeline_cache, &size, nullptr) != VK_SUCCESS ||
        !size || size > (32u << 20))
        return;
    uint8_t *data = malloc(size);
    if (!data)
        return;
    if (vkGetPipelineCacheData(r->device, r->pipeline_cache, &size, data) == VK_SUCCESS && size &&
        write_atomic_cache_file(r->pipeline_cache_path, data, size)) {
        atomic_store_explicit(&r->cache_dirty, false, memory_order_release);
        if (r->has_shader_id) {
            char *ids_path = nullptr;
            if (asprintf(&ids_path, "%s.ids", r->pipeline_cache_path) > 0 && ids_path) {
                struct wall_spv_id_disk disk = {
                    .magic = WALL_SPV_ID_MAGIC,
                    .version = WALL_SPV_ID_VERSION,
                };
                wall_spirv_digest(disk.spirv_digest);
                memcpy(disk.pipeline_cache_uuid, r->properties.pipelineCacheUUID, VK_UUID_SIZE);
                memcpy(disk.algorithm_uuid, r->shader_id_algo_uuid, VK_UUID_SIZE);
                memcpy(disk.entries, r->spv_ids, sizeof disk.entries);
                (void)write_atomic_cache_file(ids_path, &disk, sizeof disk);
                free(ids_path);
            }
        }
    }
    free(data);
}

static bool create_global_resources(struct gb_wall_vk_renderer *renderer)
{
    VkSamplerCreateInfo sampler_info = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = VK_FILTER_LINEAR,
        .minFilter = VK_FILTER_LINEAR,
        .mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .maxLod = VK_LOD_CLAMP_NONE,
    };
    if (!vk_check(
            vkCreateSampler(renderer->device, &sampler_info, nullptr, &renderer->linear_sampler),
            "vkCreateSampler"))
        return false;
    sampler_info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sampler_info.magFilter = sampler_info.minFilter = VK_FILTER_NEAREST;
    if (!vk_check(
            vkCreateSampler(renderer->device, &sampler_info, nullptr, &renderer->nearest_sampler),
            "vkCreateSampler(nearest)"))
        return false;
    sampler_info.magFilter = sampler_info.minFilter = VK_FILTER_LINEAR;
    sampler_info.maxLod = 0.0f;
    if (!vk_check(vkCreateSampler(renderer->device, &sampler_info, nullptr,
                                  &renderer->linear_level0_sampler),
                  "vkCreateSampler(linear level0)"))
        return false;

    init_pipeline_cache(renderer);

    VkCommandPoolCreateInfo pool_info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags =
            VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT | VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
        .queueFamilyIndex = renderer->queue_family,
    };
    if (!vk_check(vkCreateCommandPool(renderer->device, &pool_info, nullptr,
                                      &renderer->upload_command_pool),
                  "vkCreateCommandPool(upload)"))
        return false;
    VkCommandBufferAllocateInfo allocate_info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = renderer->upload_command_pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    if (!vk_check(vkAllocateCommandBuffers(renderer->device, &allocate_info,
                                           &renderer->upload_command_buffer),
                  "vkAllocateCommandBuffers(upload)"))
        return false;
    VkFenceCreateInfo fence_info = {
        .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
        .flags = VK_FENCE_CREATE_SIGNALED_BIT,
    };
    if (!vk_check(vkCreateFence(renderer->device, &fence_info, nullptr, &renderer->upload_fence),
                  "vkCreateFence(upload)"))
        return false;

    if (!create_buffer(renderer, 64,
                       VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                           VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                       VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                       VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, true, &renderer->dummy_ssbo))
        return false;
    memset(renderer->dummy_ssbo.memory.mapped, 0, 64);

    if (!create_image(renderer, 1, 1, GB_WALL_VK_WALLPAPER_FORMAT,
                      VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                      &renderer->dummy_black))
        return false;
    if (!begin_upload_command(renderer, renderer->upload_command_buffer, renderer->upload_fence,
                              &renderer->upload_pending))
        return false;
    image_barrier(renderer->upload_command_buffer, renderer->dummy_black.handle,
                  VK_PIPELINE_STAGE_2_NONE, 0, VK_PIPELINE_STAGE_2_COPY_BIT,
                  VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkBufferImageCopy zcp = {
        .imageSubresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = 1},
        .imageExtent = {1, 1, 1},
    };
    vkCmdCopyBufferToImage(renderer->upload_command_buffer, renderer->dummy_ssbo.handle,
                           renderer->dummy_black.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                           &zcp);
    image_barrier(renderer->upload_command_buffer, renderer->dummy_black.handle,
                  VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                  VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                  VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                  VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL);
    if (!submit_command(renderer, renderer->upload_command_buffer, renderer->upload_fence,
                        &renderer->upload_pending) ||
        !wait_submission(renderer, renderer->upload_fence, &renderer->upload_pending))
        return false;

    return true;
}

/* Standards-based Vulkan 1.4 + VK_KHR_shader_fma qualification (plus Mesa
 * hardware drivers proven in /tmp/mesa to set nir_float_muladd_support_has_ffma
 * on binary16) for single-instruction IEEE-754 binary16 fused multiply-add with
 * preserved subnormals, signed zero, Inf/NaN, and round-to-nearest-even. */
static bool mesa_driver_has_native_ffma16(VkDriverId driver_id)
{
    switch (driver_id) {
    case VK_DRIVER_ID_MESA_RADV:
    case VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA:
    case VK_DRIVER_ID_MESA_NVK:
    case VK_DRIVER_ID_MESA_HONEYKRISP:
    case VK_DRIVER_ID_MESA_PANVK:
    case VK_DRIVER_ID_MESA_KOSMICKRISP:
        return true;
    default:
        return false;
    }
}

static bool native_half_fma_profile(bool has_shader_fma_f16,
                                    const VkPhysicalDeviceVulkan12Properties *p12)
{
    const char *portable = getenv("GAYBAR_WALLPAPER_PORTABLE_HALF_FMA");
    if (portable && portable[0] == '1')
        return false;
    return (has_shader_fma_f16 || mesa_driver_has_native_ffma16(p12->driverID)) &&
           p12->shaderDenormPreserveFloat16 && p12->shaderRoundingModeRTEFloat16 &&
           p12->shaderSignedZeroInfNanPreserveFloat16;
}

static size_t sampling_preference(struct gb_wall_vk_renderer *renderer, VkPhysicalDevice dev)
{
    const struct gb_gpu_offer *offer = renderer->offer;
    if (!offer || !device_extension_available(dev, VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME))
        return SIZE_MAX;
    VkPhysicalDeviceDrmPropertiesEXT drm = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT};
    VkPhysicalDeviceProperties2 properties = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &drm};
    vkGetPhysicalDeviceProperties2(dev, &properties);
    dev_t main;
    bool legacy = gb_gpu_offer_main_device(offer, &main);
    for (size_t t = 0; t < gb_gpu_offer_tranches(offer); ++t) {
        const struct gb_gpu_tranche *tr = gb_gpu_offer_tranche(offer, t);
        if (!legacy && !(tr->flags & GB_GPU_SAMPLING))
            continue;
        dev_t target = legacy ? main : tr->target;
        if ((drm.hasPrimary && target == makedev(drm.primaryMajor, drm.primaryMinor)) ||
            (drm.hasRender && target == makedev(drm.renderMajor, drm.renderMinor)))
            return t;
        if (legacy)
            break;
    }
    return SIZE_MAX;
}

bool gb_wall_vk_renderer_prepare_device(struct gb_wall_vk_renderer *renderer)
{
    if (renderer->fatal || (renderer->device && !renderer->device_ready)) {
        renderer->fatal = true;
        return false;
    }
    if (renderer->device_ready)
        return true;

    VkPhysicalDevice selected = VK_NULL_HANDLE;
    VkPhysicalDeviceProperties2 selected_properties = {};
    VkPhysicalDeviceVulkan14Properties selected_properties14 = {};
    uint32_t selected_queue = UINT32_MAX;
    uint32_t selected_preference = 0;
    size_t selected_sampling = SIZE_MAX;
    uint32_t selected_index = UINT32_MAX;
    const char *requested = renderer->device_selector;
    bool automatic = !requested || !*requested || strcasecmp(requested, "auto") == 0;

    struct gb_vk_mesa_cache_scope mesa_scope = {};
    gb_vk_mesa_cache_scope_begin(&mesa_scope);
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        uint32_t count = 0;
        VkResult enum_rc = vkEnumeratePhysicalDevices(renderer->instance, &count, nullptr);
        if (enum_rc == VK_SUCCESS && count > 0) {
            VkPhysicalDevice *devices = calloc(count, sizeof *devices);
            if (!devices) {
                gb_vk_mesa_cache_scope_end(&mesa_scope);
                return false;
            }
            if (!vk_check(vkEnumeratePhysicalDevices(renderer->instance, &count, devices),
                          "vkEnumeratePhysicalDevices(list)")) {
                free(devices);
                gb_vk_mesa_cache_scope_end(&mesa_scope);
                return false;
            }
            for (uint32_t index = 0; index < count; ++index) {
                VkPhysicalDeviceProperties2 properties2;
                VkPhysicalDeviceVulkan14Properties properties14;
                uint32_t queue_family;
                if (!device_candidate(renderer, devices[index], &queue_family, &properties2,
                                      &properties14))
                    continue;
                fprintf(stderr, "[Vulkan] Device %u: %s [%s], API %u.%u.%u.\n", index,
                        properties2.properties.deviceName,
                        physical_device_type_name(properties2.properties.deviceType),
                        VK_API_VERSION_MAJOR(properties2.properties.apiVersion),
                        VK_API_VERSION_MINOR(properties2.properties.apiVersion),
                        VK_API_VERSION_PATCH(properties2.properties.apiVersion));
                if (!device_selector_matches(requested, index, &properties2.properties))
                    continue;
                uint32_t preference =
                    wallpaper_device_preference(properties2.properties.deviceType);
                if (!automatic)
                    preference = 1;
                size_t sampling = automatic ? sampling_preference(renderer, devices[index]) : 0;
                if (selected &&
                    (sampling > selected_sampling ||
                     (sampling == selected_sampling && preference <= selected_preference)))
                    continue;
                selected_sampling = sampling;
                selected = devices[index];
                selected_properties = properties2;
                selected_properties14 = properties14;
                selected_queue = queue_family;
                selected_preference = preference;
                selected_index = index;
            }
            free(devices);
        } else if (enum_rc != VK_SUCCESS && !renderer->icd_scoped) {
            (void)vk_check(enum_rc, "vkEnumeratePhysicalDevices");
            gb_vk_mesa_cache_scope_end(&mesa_scope);
            return false;
        }
        if (selected || !renderer->icd_scoped)
            break;
        destroy_debug_messenger(renderer);
        if (renderer->instance) {
            vkDestroyInstance(renderer->instance, nullptr);
            renderer->instance = VK_NULL_HANDLE;
        }
        renderer->validation_enabled = false;
        renderer->icd_scoped = false;
        if (!create_instance(renderer, false) || gb_wall_vk_renderer_validation_errors(renderer)) {
            gb_vk_mesa_cache_scope_end(&mesa_scope);
            return false;
        }
    }
    gb_vk_mesa_cache_scope_end(&mesa_scope);
    if (!selected) {
        fprintf(stderr,
                "FATAL: no Vulkan 1.4 Wayland device supports Gaybar’s wallpaper material%s%s.\n",
                automatic ? "" : " matching selector ", automatic ? "" : requested);
        return false;
    }

    bool want_shader_fma = device_extension_available(selected, VK_KHR_SHADER_FMA_EXTENSION_NAME);
    VkPhysicalDeviceShaderFmaFeaturesKHR fma_features = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FMA_FEATURES_KHR,
    };
    if (want_shader_fma) {
        VkPhysicalDeviceFeatures2 fma_query = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
            .pNext = &fma_features,
        };
        vkGetPhysicalDeviceFeatures2(selected, &fma_query);
        want_shader_fma = fma_features.shaderFmaFloat16 == VK_TRUE;
        fma_features.shaderFmaFloat32 = VK_FALSE;
        fma_features.shaderFmaFloat64 = VK_FALSE;
    }
    bool cand_shader_id =
        device_extension_available(selected, VK_EXT_SHADER_MODULE_IDENTIFIER_EXTENSION_NAME);
    bool cand_pipe_bin =
        gb_vk_has_cache_dir() &&
        device_extension_available(selected, VK_KHR_PIPELINE_BINARY_EXTENSION_NAME);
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
        vkGetPhysicalDeviceFeatures2(selected, &qf);

        VkPhysicalDevicePipelineBinaryPropertiesKHR pb_props = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_BINARY_PROPERTIES_KHR};
        VkPhysicalDeviceShaderModuleIdentifierPropertiesEXT smi_props = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_MODULE_IDENTIFIER_PROPERTIES_EXT,
            .pNext = cand_pipe_bin ? &pb_props : nullptr};
        if (cand_shader_id || cand_pipe_bin) {
            VkPhysicalDeviceProperties2 qp = {
                .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
                .pNext = cand_shader_id ? (void *)&smi_props : (void *)&pb_props};
            vkGetPhysicalDeviceProperties2(selected, &qp);
        }
        if (cand_shader_id && smi_feat.shaderModuleIdentifier && q13.pipelineCreationCacheControl) {
            want_shader_id = true;
            memcpy(renderer->shader_id_algo_uuid, smi_props.shaderModuleIdentifierAlgorithmUUID,
                   VK_UUID_SIZE);
        }
        if (cand_pipe_bin && pb_feat.pipelineBinaries &&
            pb_props.pipelineBinaryInternalCacheControl)
            want_disable_internal_cache = true;
    }
    bool want_acquire_unmodified =
        renderer->dmabuf_mode &&
        device_extension_available(selected,
                                   VK_EXT_EXTERNAL_MEMORY_ACQUIRE_UNMODIFIED_EXTENSION_NAME);
    bool want_drm_props =
        renderer->dmabuf_mode &&
        device_extension_available(selected, VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME);

    float priority = 1.0f;
    uint32_t dma_qf = UINT32_MAX;
    if (renderer->dmabuf_mode) {
        uint32_t qf_count = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(selected, &qf_count, nullptr);
        if (qf_count > 1u && qf_count <= 32u) {
            VkQueueFamilyProperties qfs[32];
            vkGetPhysicalDeviceQueueFamilyProperties(selected, &qf_count, qfs);
            for (uint32_t q = 0; q < qf_count; ++q) {
                if (q == selected_queue)
                    continue;
                VkQueueFlags f = qfs[q].queueFlags;
                if (!(f & VK_QUEUE_GRAPHICS_BIT) &&
                    (f & (VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT)) ==
                        (VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT) &&
                    qfs[q].queueCount > 0) {
                    dma_qf = q;
                    break;
                }
            }
        }
    }
    VkDeviceQueueCreateInfo queue_infos[2] = {
        {
            .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            .queueFamilyIndex = selected_queue,
            .queueCount = 1,
            .pQueuePriorities = &priority,
        },
        {
            .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            .queueFamilyIndex = dma_qf,
            .queueCount = 1,
            .pQueuePriorities = &priority,
        },
    };
    VkDevicePipelineBinaryInternalCacheControlKHR internal_cache_ctrl = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_PIPELINE_BINARY_INTERNAL_CACHE_CONTROL_KHR,
        .disableInternalCache = VK_TRUE,
    };
    VkPhysicalDevicePipelineBinaryFeaturesKHR pb_enable = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_BINARY_FEATURES_KHR,
        .pNext = &internal_cache_ctrl,
        .pipelineBinaries = VK_TRUE,
    };
    VkPhysicalDeviceShaderModuleIdentifierFeaturesEXT smi_enable = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_MODULE_IDENTIFIER_FEATURES_EXT,
        .pNext = want_disable_internal_cache ? &pb_enable : nullptr,
        .shaderModuleIdentifier = VK_TRUE,
    };
    void *tail_chain = want_shader_id                ? (void *)&smi_enable
                       : want_disable_internal_cache ? (void *)&pb_enable
                                                     : nullptr;
    fma_features.pNext = tail_chain;
    VkPhysicalDeviceVulkan14Features features14 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES,
        .pNext = want_shader_fma ? (void *)&fma_features : tail_chain,
        .maintenance5 = VK_TRUE,
        .maintenance6 = VK_TRUE,
        .dynamicRenderingLocalRead = VK_TRUE,
        .shaderFloatControls2 = VK_TRUE,
        .pushDescriptor = VK_TRUE,
    };
    VkPhysicalDeviceVulkan13Features features13 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
        .pNext = &features14,
        .pipelineCreationCacheControl = want_shader_id ? VK_TRUE : VK_FALSE,
        .synchronization2 = VK_TRUE,
        .dynamicRendering = VK_TRUE,
        .shaderDemoteToHelperInvocation = VK_TRUE,
        .maintenance4 = VK_TRUE,
    };
    VkPhysicalDeviceVulkan12Features features12 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
        .pNext = &features13,
        .vulkanMemoryModel = VK_TRUE,
        .vulkanMemoryModelDeviceScope = VK_TRUE,
        .shaderFloat16 = VK_TRUE,
        .scalarBlockLayout = VK_TRUE,
        .timelineSemaphore = VK_TRUE,
        .hostQueryReset = VK_TRUE,
    };
    VkPhysicalDeviceVulkan11Features features11 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES,
        .pNext = &features12,
        .shaderDrawParameters = VK_TRUE,
        .uniformAndStorageBuffer16BitAccess = VK_TRUE,
        .storageBuffer16BitAccess = VK_TRUE,
    };
    VkPhysicalDeviceFeatures features = {
        .shaderStorageImageExtendedFormats = VK_TRUE,
        .independentBlend = VK_TRUE,
    };
    const char *extensions[11];
    uint32_t ext_count = 0;
    if (renderer->dmabuf_mode) {
        extensions[ext_count++] = VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME;
        extensions[ext_count++] = VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME;
        extensions[ext_count++] = VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME;
        extensions[ext_count++] = VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME;
        extensions[ext_count++] = VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME;
        if (want_acquire_unmodified)
            extensions[ext_count++] = VK_EXT_EXTERNAL_MEMORY_ACQUIRE_UNMODIFIED_EXTENSION_NAME;
        if (want_drm_props)
            extensions[ext_count++] = VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME;
    }
    if (want_shader_fma)
        extensions[ext_count++] = VK_KHR_SHADER_FMA_EXTENSION_NAME;
    if (want_shader_id)
        extensions[ext_count++] = VK_EXT_SHADER_MODULE_IDENTIFIER_EXTENSION_NAME;
    if (want_disable_internal_cache)
        extensions[ext_count++] = VK_KHR_PIPELINE_BINARY_EXTENSION_NAME;

    VkDeviceCreateInfo create_info = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = &features11,
        .queueCreateInfoCount = dma_qf != UINT32_MAX ? 2u : 1u,
        .pQueueCreateInfos = queue_infos,
        .enabledExtensionCount = ext_count,
        .ppEnabledExtensionNames = ext_count ? extensions : nullptr,
        .pEnabledFeatures = &features,
    };
    if (!vk_check(vkCreateDevice(selected, &create_info, nullptr, &renderer->device),
                  "vkCreateDevice"))
        return false;

    renderer->fatal = true;
    renderer->has_acquire_unmodified = want_acquire_unmodified;
    if (want_shader_id) {
        renderer->get_shader_module_id = (PFN_vkGetShaderModuleIdentifierEXT)vkGetDeviceProcAddr(
            renderer->device, "vkGetShaderModuleIdentifierEXT");
        renderer->has_shader_id = renderer->get_shader_module_id != nullptr;
    }

    renderer->get_memory_fd =
        (PFN_vkGetMemoryFdKHR)vkGetDeviceProcAddr(renderer->device, "vkGetMemoryFdKHR");
    renderer->get_image_drm_format_modifier_properties =
        (PFN_vkGetImageDrmFormatModifierPropertiesEXT)vkGetDeviceProcAddr(
            renderer->device, "vkGetImageDrmFormatModifierPropertiesEXT");
    if (renderer->dmabuf_mode &&
        (!renderer->get_memory_fd || !renderer->get_image_drm_format_modifier_properties)) {
        fprintf(stderr, "FATAL: Vulkan dma-buf export entry points are unavailable.\n");
        return false;
    }

    renderer->get_semaphore_fd =
        (PFN_vkGetSemaphoreFdKHR)vkGetDeviceProcAddr(renderer->device, "vkGetSemaphoreFdKHR");
    renderer->import_semaphore_fd =
        (PFN_vkImportSemaphoreFdKHR)vkGetDeviceProcAddr(renderer->device, "vkImportSemaphoreFdKHR");
    if (renderer->dmabuf_mode && (!renderer->get_semaphore_fd || !renderer->import_semaphore_fd))
        return false;
    renderer->physical_device = selected;
    renderer->properties = selected_properties.properties;
    renderer->properties14 = selected_properties14;
    renderer->queue_family = selected_queue;
    renderer->selected_index = selected_index;

    if (want_drm_props) {
        VkPhysicalDeviceDrmPropertiesEXT drm_props = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT};
        VkPhysicalDeviceProperties2 qdrm = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
                                            .pNext = &drm_props};
        vkGetPhysicalDeviceProperties2(selected, &qdrm);
        if (drm_props.hasPrimary) {
            renderer->has_primary_dev = true;
            renderer->primary_dev =
                makedev((unsigned)drm_props.primaryMajor, (unsigned)drm_props.primaryMinor);
        }
        if (drm_props.hasRender) {
            renderer->has_render_dev = true;
            renderer->render_dev =
                makedev((unsigned)drm_props.renderMajor, (unsigned)drm_props.renderMinor);
        }
    }

    if (renderer->dmabuf_mode) {
        VkSemaphoreTypeCreateInfo ti = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
            .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
        };
        VkPhysicalDeviceExternalSemaphoreInfo tsi = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO,
            .pNext = &ti,
            .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT,
        };
        VkExternalSemaphoreProperties tsp = {
            .sType = VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES,
        };
        vkGetPhysicalDeviceExternalSemaphoreProperties(selected, &tsi, &tsp);
        constexpr VkExternalSemaphoreFeatureFlags req_sem =
            VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT |
            VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT;
        renderer->timeline_opaque_fd =
            renderer->has_render_dev && (tsp.externalSemaphoreFeatures & req_sem) == req_sem;
    }

    VkPhysicalDeviceVulkan12Properties arithmetic_properties = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES};
    VkPhysicalDeviceProperties2 arithmetic_query = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &arithmetic_properties};
    vkGetPhysicalDeviceProperties2(selected, &arithmetic_query);
    renderer->native_half_fma = native_half_fma_profile(want_shader_fma, &arithmetic_properties);
    renderer->hardware_source_over = format_supports(
        selected, GB_WALL_VK_PRESENT_FORMAT, VK_FORMAT_FEATURE_2_COLOR_ATTACHMENT_BLEND_BIT);
    vkGetDeviceQueue(renderer->device, selected_queue, 0, &renderer->queue);
    if (dma_qf != UINT32_MAX) {
        vkGetDeviceQueue(renderer->device, dma_qf, 0, &renderer->dma_queue);
        if (renderer->dma_queue) {
            renderer->dma_queue_family = dma_qf;
            renderer->has_dma_queue = true;
        }
    }
    vkGetPhysicalDeviceMemoryProperties(selected, &renderer->memory_properties);

    if (renderer->properties.limits.maxPushConstantsSize < 56 ||
        renderer->properties.limits.maxColorAttachments < 2 ||
        renderer->properties.limits.maxComputeWorkGroupInvocations < 512 ||
        renderer->properties.limits.maxComputeWorkGroupSize[0] < 16 ||
        renderer->properties.limits.maxComputeWorkGroupSize[1] < 32 ||
        renderer->properties14.maxPushDescriptors < 9) {
        fprintf(stderr,
                "FATAL: Vulkan device limits are below gaybar-wallpaper's exact renderer floor.\n");
        return false;
    }

    if (!create_global_resources(renderer) || !create_descriptor_layouts(renderer) ||
        !create_pipeline_layouts(renderer) ||
        !create_effect_pipeline(renderer, renderer->hardware_source_over, renderer->pipelines,
                                PIPE_WALLPAPER, false))
        return false;
    renderer->device_ready = true;
    if ((!renderer->dmabuf_mode &&
         gb_wall_vk_renderer_compile_material(renderer, GB_WALL_VK_ALL_MATERIALS, 1) != 0) ||
        gb_wall_vk_renderer_validation_errors(renderer)) {
        renderer->device_ready = false;
        return false;
    }
    renderer->fatal = false;
    fprintf(stderr,
            "[Vulkan] Selected device %u: %s [%s], API %u.%u.%u, SPIR-V 1.6, dynamic "
            "rendering, push descriptors, native_half_fma=%s, syncobj=%s.\n",
            selected_index, renderer->properties.deviceName,
            physical_device_type_name(renderer->properties.deviceType),
            VK_API_VERSION_MAJOR(renderer->properties.apiVersion),
            VK_API_VERSION_MINOR(renderer->properties.apiVersion),
            VK_API_VERSION_PATCH(renderer->properties.apiVersion),
            renderer->native_half_fma ? "true" : "false",
            renderer->timeline_opaque_fd ? "true" : "false");
    return true;
}

static bool create_renderer_internal(bool dmabuf_mode, const char *device_selector,
                                     struct gb_wall_vk_renderer **result)
{
    if (!result)
        return false;
    *result = nullptr;
    struct gb_wall_vk_renderer *renderer = calloc(1, sizeof *renderer);
    if (!renderer)
        return false;
    renderer->drm_fd = -1;
    renderer->selected_index = UINT32_MAX;
    atomic_init(&renderer->validation_error_count, 0);
    atomic_init(&renderer->material_ready, 0);
    atomic_init(&renderer->cancel_material, false);
    atomic_init(&renderer->cache_dirty, false);
    atomic_init(&renderer->spirv_faulted, false);
    for (unsigned i = 0; i < WALL_SPV_COUNT; ++i)
        atomic_init(&renderer->spv_id_ready[i], false);
    renderer->dmabuf_mode = dmabuf_mode;
    renderer->device_selector =
        strdup(device_selector && *device_selector ? device_selector : "auto");
    if (!renderer->device_selector) {
        free(renderer);
        return false;
    }
    if (!create_instance(renderer, true) || gb_wall_vk_renderer_validation_errors(renderer)) {
        gb_wall_vk_renderer_destroy(renderer);
        return false;
    }
    *result = renderer;
    return true;
}

bool gb_wall_vk_renderer_create_dmabuf(const char *device_selector,
                                       struct gb_wall_vk_renderer **result)
{
    return create_renderer_internal(true, device_selector, result);
}

void gb_wall_vk_renderer_set_offer(struct gb_wall_vk_renderer *renderer, struct gb_gpu_offer *offer)
{
    if (!renderer || renderer->offer == offer)
        return;
    if (offer)
        gb_gpu_offer_acquire(offer);
    gb_gpu_offer_release(renderer->offer);
    renderer->offer = offer;
}

bool gb_wall_vk_renderer_timeline_sync_supported(const struct gb_wall_vk_renderer *renderer)
{
    return renderer && renderer->device_ready && renderer->timeline_opaque_fd;
}

uint32_t gb_wall_vk_renderer_selected_index(const struct gb_wall_vk_renderer *renderer)
{
    return renderer && renderer->device_ready ? renderer->selected_index : UINT32_MAX;
}

bool gb_wall_vk_renderer_has_cache_file(const struct gb_wall_vk_renderer *renderer)
{
    return renderer && renderer->device_ready && renderer->has_shader_id &&
           renderer->pipeline_cache_path != nullptr;
}

uint32_t gb_wall_vk_renderer_max_image_dimension(const struct gb_wall_vk_renderer *renderer)
{
    return renderer && renderer->device_ready ? renderer->properties.limits.maxImageDimension2D
                                              : UINT32_MAX;
}

static void destroy_present_images(struct gb_wall_vk_output *output)
{
    for (size_t index = 0; index < 2; ++index)
        destroy_present_image(output->renderer->device, &output->present_images[index]);
    free(output->candidates);
    output->candidates = nullptr;
    output->candidate_count = output->preferred = 0;
    output->next_present_image = 0;
    output->last_present_image = 0;
    output->idle_present_image = 0;
    output->compact_present = false;
}

static void compact_present_images(struct gb_wall_vk_output *output)
{
    output->idle_present_image = output->last_present_image;
    output->compact_present = true;
    for (uint32_t index = 0; index < 2; ++index) {
        if (index != output->idle_present_image && output->present_images[index].image.handle &&
            !output->present_images[index].busy)
            destroy_present_image(output->renderer->device, &output->present_images[index]);
    }
}

static bool create_output_command_resources(struct gb_wall_vk_output *output)
{
    struct gb_wall_vk_renderer *renderer = output->renderer;
    VkCommandPoolCreateInfo pool_info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = renderer->queue_family,
    };
    if (!vk_check(vkCreateCommandPool(renderer->device, &pool_info, nullptr, &output->command_pool),
                  "vkCreateCommandPool(output)"))
        return false;
    VkCommandBuffer bufs[2] = {};
    VkCommandBufferAllocateInfo allocate_info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = output->command_pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 2,
    };
    if (!vk_check(vkAllocateCommandBuffers(renderer->device, &allocate_info, bufs),
                  "vkAllocateCommandBuffers(output)"))
        return false;
    VkFenceCreateInfo fence_info = {
        .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
        .flags = VK_FENCE_CREATE_SIGNALED_BIT,
    };
    for (unsigned s = 0; s < 2; ++s) {
        output->slots[s].command_buffer = bufs[s];
        if (!vk_check(
                vkCreateFence(renderer->device, &fence_info, nullptr, &output->slots[s].fence),
                "vkCreateFence(frame slot)"))
            return false;
    }
    output->command_buffer = output->slots[0].command_buffer;
    if (!output->dmabuf_mode)
        return true;
    if (output->explicit_sync &&
        (!renderer->timeline_opaque_fd || ensure_renderer_drm_fd(renderer) < 0))
        output->explicit_sync = false;
    VkSemaphoreCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    if (!output->explicit_sync &&
        !vk_check(vkCreateSemaphore(renderer->device, &si, nullptr, &output->acquire_semaphore),
                  "vkCreateSemaphore(acquire)"))
        return false;
    VkExportSemaphoreCreateInfo ex = {.sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO,
                                      .handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT};
    si.pNext = &ex;
    return vk_check(vkCreateSemaphore(renderer->device, &si, nullptr, &output->render_semaphore),
                    "vkCreateSemaphore(render done)");
}

static bool create_output_internal(struct gb_wall_vk_renderer *renderer, struct gb_gpu_offer *offer,
                                   bool dmabuf_mode, uint32_t width, uint32_t height,
                                   bool explicit_sync, bool enable_composition_readback,
                                   struct gb_wall_vk_output **result)
{
    if (!renderer || !renderer->instance || !result || width == 0 || height == 0 ||
        renderer->dmabuf_mode != dmabuf_mode)
        return false;
    *result = nullptr;
    if (renderer->fatal)
        return false;
    if (dmabuf_mode && !offer && !renderer->offer)
        return false;
    if (dmabuf_mode && offer && !renderer->offer)
        gb_wall_vk_renderer_set_offer(renderer, offer);
    if (renderer->device_ready && !graphics_extent_valid(renderer, width, height))
        return false;
    struct gb_wall_vk_output *output = calloc(1, sizeof *output);
    if (!output)
        return false;
    output->renderer = renderer;
    output->outgoing.fd = -1;
    output->next_output = renderer->outputs;
    renderer->outputs = output;
    output->dmabuf_mode = dmabuf_mode;
    output->explicit_sync = dmabuf_mode && explicit_sync;
    output->extent = (VkExtent2D){.width = width, .height = height};
    output->composition_readback_enabled = enable_composition_readback;
    for (unsigned i = 0; i < 2; ++i) {
        output->present_images[i].event_fd = -1;
        output->present_images[i].dmabuf_fd = -1;
    }
    if (offer) {
        gb_gpu_offer_acquire(offer);
        output->offer = offer;
    }
    bool success = gb_wall_vk_renderer_prepare_device(renderer) &&
                   graphics_extent_valid(renderer, width, height) &&
                   create_output_command_resources(output) && initialize_present_images(output);
    if (!success) {
        gb_wall_vk_output_destroy(output);
        return false;
    }
    *result = output;
    return true;
}

bool gb_wall_vk_output_create_dmabuf(struct gb_wall_vk_renderer *renderer,
                                     struct gb_gpu_offer *offer, uint32_t width, uint32_t height,
                                     bool explicit_sync, bool enable_composition_readback,
                                     struct gb_wall_vk_output **result)
{
    return create_output_internal(renderer, offer, true, width, height, explicit_sync,
                                  enable_composition_readback, result);
}

bool gb_wall_vk_output_set_offer(struct gb_wall_vk_output *output, struct gb_gpu_offer *offer)
{
    if (!output || !output->dmabuf_mode || !offer)
        return false;
    if (output->offer == offer)
        return true;
    gb_gpu_offer_acquire(offer);
    gb_gpu_offer_release(output->offer);
    output->offer = offer;
    return prepare_present_candidates(output);
}

bool gb_wall_vk_output_explicit_sync(const struct gb_wall_vk_output *output)
{
    return output && output->explicit_sync;
}

bool gb_wall_vk_output_allocate_slot(struct gb_wall_vk_output *o, uint32_t slot,
                                     struct gb_gpu_image_info *info_out, int *dmabuf_fd_out)
{
    if (!o || !o->dmabuf_mode || slot >= 2 || !info_out || !dmabuf_fd_out || o->renderer->fatal)
        return false;
    *dmabuf_fd_out = -1;
    struct gb_wall_vk_present_image *img = &o->present_images[slot];
    if (img->image.handle)
        destroy_present_image(o->renderer->device, img);
    o->compact_present = false;
    if (!try_present_slot(o, slot, o->preferred, 0))
        return false;
    int out_fd = -1;
    if (o->explicit_sync) {
        out_fd = img->dmabuf_fd;
        img->dmabuf_fd = -1;
        img->has_dmabuf_fd = false;
    } else {
        out_fd = fcntl(img->dmabuf_fd, F_DUPFD_CLOEXEC, 0);
        if (out_fd < 0) {
            destroy_present_image(o->renderer->device, img);
            return false;
        }
    }
    *info_out = img->info;
    *dmabuf_fd_out = out_fd;
    return true;
}

bool gb_wall_vk_output_reject_slot(struct gb_wall_vk_output *o, uint32_t slot,
                                   struct gb_gpu_image_info *info_out, int *dmabuf_fd_out)
{
    if (!o || !o->dmabuf_mode || slot >= 2 || !info_out || !dmabuf_fd_out || o->renderer->fatal)
        return false;
    *dmabuf_fd_out = -1;
    struct gb_wall_vk_present_image *img = &o->present_images[slot];
    if (!img->image.handle || img->confirmed || img->point)
        return false;
    size_t next = img->choice + 1, tried = img->tries;
    destroy_present_image(o->renderer->device, img);
    if (!try_present_slot(o, slot, next, tried))
        return false;
    int out_fd = -1;
    if (o->explicit_sync) {
        out_fd = img->dmabuf_fd;
        img->dmabuf_fd = -1;
        img->has_dmabuf_fd = false;
    } else {
        out_fd = fcntl(img->dmabuf_fd, F_DUPFD_CLOEXEC, 0);
        if (out_fd < 0) {
            destroy_present_image(o->renderer->device, img);
            return false;
        }
    }
    *info_out = img->info;
    *dmabuf_fd_out = out_fd;
    return true;
}

void gb_wall_vk_output_confirm_slot(struct gb_wall_vk_output *o, uint32_t slot)
{
    if (!o || !o->dmabuf_mode || slot >= 2)
        return;
    struct gb_wall_vk_present_image *img = &o->present_images[slot];
    if (!img->image.handle)
        return;
    img->confirmed = true;
    o->preferred = img->choice;
}

bool gb_wall_vk_output_export_slot_sync(struct gb_wall_vk_output *o, uint32_t slot,
                                        enum gb_wall_vk_sync_fd_kind kind, int *fd_out)
{
    if (!o || !o->dmabuf_mode || !o->explicit_sync || slot >= 2 || !fd_out ||
        o->renderer->drm_fd < 0)
        return false;
    *fd_out = -1;
    struct gb_wall_vk_present_image *img = &o->present_images[slot];
    if (!img->image.handle || !img->acquire_syncobj || !img->release_syncobj)
        return false;
    if (kind == GB_WALL_VK_SYNC_ACQUIRE_FD)
        return drmSyncobjHandleToFD(o->renderer->drm_fd, img->acquire_syncobj, fd_out) == 0 &&
               *fd_out >= 0;
    if (kind == GB_WALL_VK_SYNC_RELEASE_FD)
        return drmSyncobjHandleToFD(o->renderer->drm_fd, img->release_syncobj, fd_out) == 0 &&
               *fd_out >= 0;
    if (kind == GB_WALL_VK_SYNC_EVENT_FD) {
        if (img->event_fd >= 0)
            return false;
        int efd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        if (efd < 0)
            return false;
        int dup_efd = fcntl(efd, F_DUPFD_CLOEXEC, 0);
        if (dup_efd < 0) {
            close(efd);
            return false;
        }
        img->event_fd = efd;
        *fd_out = dup_efd;
        return true;
    }
    return false;
}

void gb_wall_vk_output_drop_slot(struct gb_wall_vk_output *o, uint32_t slot)
{
    if (!o || !o->dmabuf_mode || slot >= 2 || !o->renderer->device)
        return;
    destroy_present_image(o->renderer->device, &o->present_images[slot]);
}

static bool read_layer_exact(int fd, const struct gb_wall_vk_image_layer *layer, void *destination)
{
    size_t done = 0;
    while (done < layer->size) {
        if (layer->offset > (size_t)INT64_MAX || done > (size_t)INT64_MAX - layer->offset)
            return false;
        ssize_t count = pread(fd, (uint8_t *)destination + done, layer->size - done,
                              (off_t)(layer->offset + done));
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            return false;
        done += (size_t)count;
    }
    return true;
}

static bool layer_valid(const struct gb_wall_vk_renderer *renderer,
                        const struct gb_wall_vk_image_layer *layer)
{
    size_t pixel_count;
    size_t byte_count;
    return layer && layer->width > 0 && layer->height > 0 &&
           (uint32_t)layer->width <= renderer->properties.limits.maxImageDimension2D &&
           (uint32_t)layer->height <= renderer->properties.limits.maxImageDimension2D &&
           !ckd_mul(&pixel_count, (size_t)layer->width, (size_t)layer->height) &&
           !ckd_mul(&byte_count, pixel_count, 4u) && layer->size == byte_count;
}

static enum gb_wall_vk_frame_status take_present_image(struct gb_wall_vk_output *o,
                                                       uint32_t *result)
{
    if (o->dmabuf_mode)
        return GB_WALL_VK_FRAME_FATAL;
    for (unsigned offset = 0; offset < 2; ++offset) {
        unsigned index = (o->next_present_image + offset) % 2;
        struct gb_wall_vk_present_image *slot = o->present_images + index;
        if (slot->image.handle && !slot->busy) {
            *result = index;
            o->next_present_image = (index + 1) % 2;
            return GB_WALL_VK_FRAME_OK;
        }
    }
    for (unsigned i = 0; i < 2; ++i) {
        struct gb_wall_vk_present_image *slot = o->present_images + i;
        if (slot->image.handle || slot->exhausted)
            continue;
        o->compact_present = false;
        if (try_present_slot(o, i, o->preferred, 0)) {
            *result = i;
            o->next_present_image = (i + 1) % 2;
            return GB_WALL_VK_FRAME_OK;
        }
        break;
    }
    return GB_WALL_VK_FRAME_FATAL;
}

static bool device_candidate(struct gb_wall_vk_renderer *r, VkPhysicalDevice dev,
                             uint32_t *queue_family, VkPhysicalDeviceProperties2 *p,
                             VkPhysicalDeviceVulkan14Properties *p14)
{
    *p14 = (VkPhysicalDeviceVulkan14Properties){
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_PROPERTIES};
    *p = (VkPhysicalDeviceProperties2){.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
                                       .pNext = p14};
    vkGetPhysicalDeviceProperties2(dev, p);
    if (p->properties.apiVersion < GB_WALL_VK_REQUIRED_API_VERSION)
        return false;
    if (r->dmabuf_mode &&
        (!device_extension_available(dev, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME) ||
         !device_extension_available(dev, VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME) ||
         !device_extension_available(dev, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME) ||
         !device_extension_available(dev, VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME) ||
         !device_extension_available(dev, VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME)))
        return false;
    if (r->dmabuf_mode) {
        VkPhysicalDeviceExternalSemaphoreInfo si = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO,
            .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT};
        VkExternalSemaphoreProperties sp = {.sType =
                                                VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES};
        vkGetPhysicalDeviceExternalSemaphoreProperties(dev, &si, &sp);
        if ((sp.externalSemaphoreFeatures & (VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT |
                                             VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT)) !=
            (VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT |
             VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT))
            return false;
    }
    uint32_t count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(dev, &count, nullptr);
    VkQueueFamilyProperties *queues = calloc(count, sizeof *queues);
    if (!queues)
        return false;
    vkGetPhysicalDeviceQueueFamilyProperties(dev, &count, queues);
    bool found = false;
    for (uint32_t i = 0; i < count; i++) {
        if ((queues[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) ==
            (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) {
            *queue_family = i;
            found = true;
            break;
        }
    }
    free(queues);
    if (!found)
        return false;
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
    vkGetPhysicalDeviceFeatures2(dev, &f);
    return f14.dynamicRenderingLocalRead && f14.shaderFloatControls2 && f14.maintenance5 &&
           f14.maintenance6 && f14.pushDescriptor && p14->maxPushDescriptors >= 12 &&
           f13.dynamicRendering && f13.synchronization2 && f13.shaderDemoteToHelperInvocation &&
           f13.maintenance4 && f12.shaderFloat16 && f12.scalarBlockLayout &&
           f12.vulkanMemoryModel && f12.vulkanMemoryModelDeviceScope && f12.timelineSemaphore &&
           f12.hostQueryReset && f11.uniformAndStorageBuffer16BitAccess &&
           f11.storageBuffer16BitAccess && f11.shaderDrawParameters &&
           f.features.shaderStorageImageExtendedFormats && f.features.independentBlend &&
           format_supports(dev, GB_WALL_VK_WALLPAPER_FORMAT,
                           VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_BIT |
                               VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
                               VK_FORMAT_FEATURE_2_COLOR_ATTACHMENT_BIT |
                               VK_FORMAT_FEATURE_2_STORAGE_IMAGE_BIT |
                               VK_FORMAT_FEATURE_2_TRANSFER_DST_BIT) &&
           format_supports(dev, VK_FORMAT_R16G16B16A16_SFLOAT,
                           VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_BIT |
                               VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
                               VK_FORMAT_FEATURE_2_COLOR_ATTACHMENT_BIT |
                               VK_FORMAT_FEATURE_2_TRANSFER_DST_BIT) &&
           format_supports(dev, VK_FORMAT_R8_UNORM,
                           VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_BIT |
                               VK_FORMAT_FEATURE_2_COLOR_ATTACHMENT_BIT) &&
           format_supports(dev, VK_FORMAT_R16_SFLOAT,
                           VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_BIT |
                               VK_FORMAT_FEATURE_2_COLOR_ATTACHMENT_BIT) &&
           format_supports(dev, GB_WALL_VK_PRESENT_FORMAT,
                           VK_FORMAT_FEATURE_2_COLOR_ATTACHMENT_BIT);
}

static bool wait_submission(struct gb_wall_vk_renderer *r, VkFence fence, bool *pending)
{
    if (!*pending)
        return true;
    VkResult status = vkWaitForFences(r->device, 1, &fence, VK_TRUE, UINT64_MAX);
    bool ok = vk_check(status, "vkWaitForFences(submitted work)");
    if (!ok)
        r->fatal = true;
    while (status != VK_SUCCESS && status != VK_ERROR_DEVICE_LOST) {
        status = vkDeviceWaitIdle(r->device);
        if (status == VK_SUCCESS || status == VK_ERROR_DEVICE_LOST)
            break;
        status = vkGetFenceStatus(r->device, fence);
        if (status == VK_SUCCESS || status == VK_ERROR_DEVICE_LOST)
            break;
        const struct timespec backoff = {.tv_nsec = 1000000};
        nanosleep(&backoff, nullptr);
        status = vkWaitForFences(r->device, 1, &fence, VK_TRUE, UINT64_MAX);
    }
    *pending = false;
    return ok;
}

static bool wait_all_slots(struct gb_wall_vk_output *o)
{
    bool ok = true;
    for (unsigned s = 0; s < 2; ++s) {
        if (!wait_submission(o->renderer, o->slots[s].fence, &o->slots[s].pending))
            ok = false;
        if (!collect_slot_timing(o, &o->slots[s]))
            ok = false;
    }
    o->frame_pending = o->slots[0].pending || o->slots[1].pending;
    return ok;
}

static bool begin_upload_command(struct gb_wall_vk_renderer *renderer, VkCommandBuffer command,
                                 VkFence fence, bool *pending)
{
    if (!wait_submission(renderer, fence, pending) ||
        !vk_check(vkResetCommandBuffer(command, 0), "vkResetCommandBuffer(upload)"))
        return false;
    VkCommandBufferBeginInfo b = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                  .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    return vk_check(vkBeginCommandBuffer(command, &b), "vkBeginCommandBuffer(upload)");
}

static bool submit_command(struct gb_wall_vk_renderer *r, VkCommandBuffer cmd, VkFence fence,
                           bool *pending)
{
    if (*pending || !vk_check(vkEndCommandBuffer(cmd), "vkEndCommandBuffer") ||
        !vk_check(vkResetFences(r->device, 1, &fence), "vkResetFences(before submit)"))
        return false;
    VkCommandBufferSubmitInfo c = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
                                   .commandBuffer = cmd};
    VkSubmitInfo2 s = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
                       .commandBufferInfoCount = 1,
                       .pCommandBufferInfos = &c};
    if (!vk_check(vkQueueSubmit2(r->queue, 1, &s, fence), "vkQueueSubmit2")) {
        r->fatal = true;
        return false;
    }
    *pending = true;
    return true;
}

static bool create_descriptor_layouts(struct gb_wall_vk_renderer *r)
{
    const VkDescriptorType types[] = {
        VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        VK_DESCRIPTOR_TYPE_SAMPLER,        VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT,
        VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        VK_DESCRIPTOR_TYPE_SAMPLER,        VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,  VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER};
    VkDescriptorSetLayoutBinding bindings[12] = {};
    for (uint32_t i = 0; i < 12; i++)
        bindings[i] = (VkDescriptorSetLayoutBinding){
            .binding = i,
            .descriptorType = types[i],
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
            .pImmutableSamplers = i == 6 ? &r->linear_level0_sampler : nullptr,
        };
    VkDescriptorSetLayoutCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT,
        .bindingCount = 12,
        .pBindings = bindings};
    if (!vk_check(
            vkCreateDescriptorSetLayout(r->device, &ci, nullptr, &r->set_layout[LAYOUT_GRAPHICS]),
            "vkCreateDescriptorSetLayout(graphics)"))
        return false;

    VkDescriptorSetLayoutBinding cap_bindings[3] = {
        {.binding = 0,
         .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
         .descriptorCount = 1,
         .stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT},
        {.binding = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
         .descriptorCount = 1,
         .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT},
        {.binding = 2,
         .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER,
         .descriptorCount = 1,
         .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
         .pImmutableSamplers = &r->linear_sampler},
    };
    ci.bindingCount = 3;
    ci.pBindings = cap_bindings;
    if (!vk_check(
            vkCreateDescriptorSetLayout(r->device, &ci, nullptr, &r->set_layout[LAYOUT_CAPTURE]),
            "vkCreateDescriptorSetLayout(capture)"))
        return false;

    VkDescriptorSetLayoutBinding comp_bindings[6] = {
        {.binding = 0,
         .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
         .descriptorCount = 1,
         .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT},
        {.binding = 16,
         .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
         .descriptorCount = 1,
         .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT},
        {.binding = 33,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
         .descriptorCount = 1,
         .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT},
        {.binding = 34,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
         .descriptorCount = 1,
         .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT},
        {.binding = 35,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
         .descriptorCount = 1,
         .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT},
        {.binding = 48,
         .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER,
         .descriptorCount = 1,
         .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
         .pImmutableSamplers = &r->linear_sampler},
    };
    ci.bindingCount = 6;
    ci.pBindings = comp_bindings;
    return vk_check(
        vkCreateDescriptorSetLayout(r->device, &ci, nullptr, &r->set_layout[LAYOUT_COMPUTE]),
        "vkCreateDescriptorSetLayout(compute)");
}

static bool create_pipeline_layouts(struct gb_wall_vk_renderer *r)
{
    for (uint32_t i = 0; i < LAYOUT_COUNT; i++) {
        VkPushConstantRange push = {
            .stageFlags = i == LAYOUT_COMPUTE
                              ? VK_SHADER_STAGE_COMPUTE_BIT
                              : (VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT),
            .size = i == LAYOUT_GRAPHICS  ? (uint32_t)sizeof(struct glass_push)
                    : i == LAYOUT_COMPUTE ? 56u
                                          : 16u,
        };
        VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                         .setLayoutCount = 1,
                                         .pSetLayouts = &r->set_layout[i],
                                         .pushConstantRangeCount = 1u,
                                         .pPushConstantRanges = &push};
        if (!vk_check(vkCreatePipelineLayout(r->device, &ci, nullptr, &r->pipeline_layout[i]),
                      "vkCreatePipelineLayout"))
            return false;
    }
    return true;
}

static bool valid_shader_blob(struct shader_blob blob)
{
    return blob.size > 4 && blob.size % 4 == 0 && blob.id < WALL_SPV_COUNT;
}

static void reclaim_blob_pages(const uint8_t *data, size_t size)
{
    long ps = sysconf(_SC_PAGESIZE);
    if (ps <= 0)
        return;
    size_t page = (size_t)ps;
    uintptr_t start = ((uintptr_t)data + page - 1u) & ~(page - 1u);
    uintptr_t end = ((uintptr_t)data + size) & ~(page - 1u);
    if (end > start)
        (void)madvise((void *)start, end - start, MADV_DONTNEED);
}

static void reclaim_all_spirv_pages(struct gb_wall_vk_renderer *r)
{
    if (!atomic_exchange_explicit(&r->spirv_faulted, false, memory_order_acq_rel))
        return;
    static const struct {
        const uint8_t *data;
        size_t size;
    } blobs[] = {
        {spv_glassVertex, sizeof spv_glassVertex},
        {spv_effectsVertex, sizeof spv_effectsVertex},
        {spv_revealFragment_local, sizeof spv_revealFragment_local},
        {spv_regularFragment_local, sizeof spv_regularFragment_local},
        {spv_clearFragment_local, sizeof spv_clearFragment_local},
        {spv_faceFragment_local, sizeof spv_faceFragment_local},
        {spv_tintMaskFragment, sizeof spv_tintMaskFragment},
        {spv_tintGradientFragment_local, sizeof spv_tintGradientFragment_local},
        {spv_tintCompositeFragment_local, sizeof spv_tintCompositeFragment_local},
        {spv_tintApplyMaskFragment_local, sizeof spv_tintApplyMaskFragment_local},
        {spv_highlightFragment_local, sizeof spv_highlightFragment_local},
        {spv_wallpaperFragment, sizeof spv_wallpaperFragment},
        {spv_sdfCacheFragment, sizeof spv_sdfCacheFragment},
        {spv_regularCachedFragment_local, sizeof spv_regularCachedFragment_local},
        {spv_clearCachedFragment_local, sizeof spv_clearCachedFragment_local},
        {spv_tintMaskCachedFragment, sizeof spv_tintMaskCachedFragment},
        {spv_highlightCachedFragment_local, sizeof spv_highlightCachedFragment_local},
        {spv_captureCopyFragment, sizeof spv_captureCopyFragment},
        {spv_captureVertex, sizeof spv_captureVertex},
        {spv_capture4Fragment, sizeof spv_capture4Fragment},
        {spv_capture6Fragment, sizeof spv_capture6Fragment},
        {spv_capture8Fragment, sizeof spv_capture8Fragment},
        {spv_lg_blur_copy_base_mip, sizeof spv_lg_blur_copy_base_mip},
        {spv_lg_blur_downsample_agx2, sizeof spv_lg_blur_downsample_agx2},
        {spv_lg_blur_fused_capture_base_mip, sizeof spv_lg_blur_fused_capture_base_mip},
        {spv_wallBackdrop, sizeof spv_wallBackdrop},
    };
    static_assert(sizeof blobs / sizeof *blobs == WALL_SPV_COUNT);
    for (size_t i = 0; i < WALL_SPV_COUNT; ++i)
        reclaim_blob_pages(blobs[i].data, blobs[i].size);
}

static bool create_cold_shader_module(struct gb_wall_vk_renderer *r, struct shader_blob blob,
                                      VkShaderModule *out)
{
    atomic_store_explicit(&r->spirv_faulted, true, memory_order_release);
    const VkShaderModuleCreateInfo smci = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = blob.size,
        .pCode = (const uint32_t *)blob.data,
    };
    VkShaderModule mod = VK_NULL_HANDLE;
    if (!vk_check(vkCreateShaderModule(r->device, &smci, nullptr, &mod), "vkCreateShaderModule"))
        return false;
    if (r->has_shader_id &&
        !atomic_load_explicit(&r->spv_id_ready[blob.id], memory_order_acquire)) {
        VkShaderModuleIdentifierEXT ident = {.sType =
                                                 VK_STRUCTURE_TYPE_SHADER_MODULE_IDENTIFIER_EXT};
        r->get_shader_module_id(r->device, mod, &ident);
        if (ident.identifierSize > 0 &&
            ident.identifierSize <= VK_MAX_SHADER_MODULE_IDENTIFIER_SIZE_EXT) {
            r->spv_ids[blob.id].size = ident.identifierSize;
            memcpy(r->spv_ids[blob.id].bytes, ident.identifier, ident.identifierSize);
            atomic_store_explicit(&r->spv_id_ready[blob.id], true, memory_order_release);
        }
    }
    *out = mod;
    return true;
}

static bool create_graphics_pipeline(struct gb_wall_vk_renderer *r, struct shader_blob vs,
                                     struct shader_blob fs, uint32_t layout, unsigned blend,
                                     bool local, enum auxiliary_role auxiliary, VkFormat format,
                                     bool warm_only, VkPipeline *out)
{
    auxiliary = retained_auxiliary_role(auxiliary);
    if (!valid_shader_blob(vs) || !valid_shader_blob(fs))
        return false;
    const VkBool32 specialization_values[2] = {
        r->native_half_fma ? VK_TRUE : VK_FALSE,
        blend == 1 ? VK_TRUE : VK_FALSE,
    };
    const VkSpecializationMapEntry specialization_entries[2] = {
        {.constantID = 100, .offset = 0, .size = sizeof(VkBool32)},
        {.constantID = 101, .offset = sizeof(VkBool32), .size = sizeof(VkBool32)},
    };
    const VkSpecializationInfo arithmetic_specialization = {
        .mapEntryCount = 2,
        .pMapEntries = specialization_entries,
        .dataSize = sizeof specialization_values,
        .pData = specialization_values,
    };
    VkVertexInputBindingDescription vb = {.binding = 0,
                                          .stride = sizeof(struct gb_wall_vk_vertex),
                                          .inputRate = VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription va[3] = {
        {.location = 0, .binding = 0, .format = VK_FORMAT_R32G32_SFLOAT, .offset = 0},
        {.location = 1, .binding = 0, .format = VK_FORMAT_R32G32_SFLOAT, .offset = 8},
        {.location = 2, .binding = 0, .format = VK_FORMAT_R32G32_SFLOAT, .offset = 16},
    };
    if (layout == LAYOUT_CAPTURE)
        va[1] = va[2];
    VkPipelineVertexInputStateCreateInfo vi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = 1,
        .pVertexBindingDescriptions = &vb,
        .vertexAttributeDescriptionCount = layout == LAYOUT_CAPTURE ? 2u : 3u,
        .pVertexAttributeDescriptions = va};
    VkPipelineInputAssemblyStateCreateInfo ia = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vp = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1,
        .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL,
        .cullMode = VK_CULL_MODE_NONE,
        .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE,
        .lineWidth = 1.f};
    VkPipelineMultisampleStateCreateInfo ms = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState ba[2] = {
        {.blendEnable = blend != 0,
         .srcColorBlendFactor = blend == 2 ? VK_BLEND_FACTOR_ZERO : VK_BLEND_FACTOR_ONE,
         .dstColorBlendFactor =
             blend == 2 ? VK_BLEND_FACTOR_SRC_ALPHA : VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
         .colorBlendOp = VK_BLEND_OP_ADD,
         .srcAlphaBlendFactor = blend == 2 ? VK_BLEND_FACTOR_ZERO : VK_BLEND_FACTOR_ONE,
         .dstAlphaBlendFactor =
             blend == 2 ? VK_BLEND_FACTOR_SRC_ALPHA : VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
         .alphaBlendOp = VK_BLEND_OP_ADD,
         .colorWriteMask = 15},
        {.colorWriteMask = 0}};
    VkPipelineColorBlendStateCreateInfo bs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = auxiliary != AUXILIARY_NONE ? 2u : 1u,
        .pAttachments = ba};
    VkDynamicState states[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo ds = {.sType =
                                               VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                           .dynamicStateCount = 2,
                                           .pDynamicStates = states};
    uint32_t locations[2] = {0, VK_ATTACHMENT_UNUSED},
             inputs[2] = {local ? 0 : VK_ATTACHMENT_UNUSED, VK_ATTACHMENT_UNUSED};
    VkRenderingInputAttachmentIndexInfo ii = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_INPUT_ATTACHMENT_INDEX_INFO,
        .colorAttachmentCount = 2u,
        .pColorAttachmentInputIndices = inputs};
    VkRenderingAttachmentLocationInfo li = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_LOCATION_INFO,
        .pNext = &ii,
        .colorAttachmentCount = 2u,
        .pColorAttachmentLocations = locations};
    VkFormat formats[] = {format, VK_FORMAT_R16G16B16A16_SFLOAT};
    VkPipelineRenderingCreateInfo rendering = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
        .pNext = auxiliary != AUXILIARY_NONE ? &li : nullptr,
        .colorAttachmentCount = auxiliary != AUXILIARY_NONE ? 2u : 1u,
        .pColorAttachmentFormats = formats};

    if (r->has_shader_id && r->pipeline_cache &&
        atomic_load_explicit(&r->spv_id_ready[vs.id], memory_order_acquire) &&
        atomic_load_explicit(&r->spv_id_ready[fs.id], memory_order_acquire)) {
        const VkPipelineShaderStageModuleIdentifierCreateInfoEXT id_ci[2] = {
            {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_MODULE_IDENTIFIER_CREATE_INFO_EXT,
             .identifierSize = r->spv_ids[vs.id].size,
             .pIdentifier = r->spv_ids[vs.id].bytes},
            {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_MODULE_IDENTIFIER_CREATE_INFO_EXT,
             .identifierSize = r->spv_ids[fs.id].size,
             .pIdentifier = r->spv_ids[fs.id].bytes}};
        const VkPipelineShaderStageCreateInfo warm_stages[2] = {
            {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
             .pNext = &id_ci[0],
             .stage = VK_SHADER_STAGE_VERTEX_BIT,
             .pName = vs.entry},
            {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
             .pNext = &id_ci[1],
             .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
             .pName = fs.entry,
             .pSpecializationInfo = &arithmetic_specialization}};
        const VkGraphicsPipelineCreateInfo warm_ci = {
            .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
            .pNext = &rendering,
            .flags = VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT,
            .stageCount = 2,
            .pStages = warm_stages,
            .pVertexInputState = &vi,
            .pInputAssemblyState = &ia,
            .pViewportState = &vp,
            .pRasterizationState = &rs,
            .pMultisampleState = &ms,
            .pColorBlendState = &bs,
            .pDynamicState = &ds,
            .layout = r->pipeline_layout[layout]};
        VkPipeline warm_pipe = VK_NULL_HANDLE;
        if (vkCreateGraphicsPipelines(r->device, r->pipeline_cache, 1, &warm_ci, nullptr,
                                      &warm_pipe) == VK_SUCCESS &&
            warm_pipe != VK_NULL_HANDLE) {
            *out = warm_pipe;
            return true;
        }
        if (warm_pipe)
            vkDestroyPipeline(r->device, warm_pipe, nullptr);
    }
    if (warm_only)
        return false;

    atomic_store_explicit(&r->cache_dirty, true, memory_order_release);
    if (r->has_shader_id) {
        VkShaderModule vs_mod = VK_NULL_HANDLE, fs_mod = VK_NULL_HANDLE;
        if (!create_cold_shader_module(r, vs, &vs_mod))
            return false;
        if (!create_cold_shader_module(r, fs, &fs_mod)) {
            vkDestroyShaderModule(r->device, vs_mod, nullptr);
            return false;
        }
        const VkPipelineShaderStageCreateInfo stages[2] = {
            {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
             .stage = VK_SHADER_STAGE_VERTEX_BIT,
             .module = vs_mod,
             .pName = vs.entry},
            {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
             .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
             .module = fs_mod,
             .pName = fs.entry,
             .pSpecializationInfo = &arithmetic_specialization}};
        const VkGraphicsPipelineCreateInfo ci = {
            .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
            .pNext = &rendering,
            .stageCount = 2,
            .pStages = stages,
            .pVertexInputState = &vi,
            .pInputAssemblyState = &ia,
            .pViewportState = &vp,
            .pRasterizationState = &rs,
            .pMultisampleState = &ms,
            .pColorBlendState = &bs,
            .pDynamicState = &ds,
            .layout = r->pipeline_layout[layout]};
        bool ok =
            vk_check(vkCreateGraphicsPipelines(r->device, r->pipeline_cache, 1, &ci, nullptr, out),
                     fs.entry);
        vkDestroyShaderModule(r->device, fs_mod, nullptr);
        vkDestroyShaderModule(r->device, vs_mod, nullptr);
        return ok;
    }

    atomic_store_explicit(&r->spirv_faulted, true, memory_order_release);
    VkShaderModuleCreateInfo vs_mod = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                       .codeSize = vs.size,
                                       .pCode = (const uint32_t *)vs.data};
    VkShaderModuleCreateInfo fs_mod = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                       .codeSize = fs.size,
                                       .pCode = (const uint32_t *)fs.data};
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
         .pNext = &vs_mod,
         .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .pName = vs.entry},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
         .pNext = &fs_mod,
         .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .pName = fs.entry,
         .pSpecializationInfo = &arithmetic_specialization},
    };
    VkGraphicsPipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
                                       .pNext = &rendering,
                                       .stageCount = 2,
                                       .pStages = stages,
                                       .pVertexInputState = &vi,
                                       .pInputAssemblyState = &ia,
                                       .pViewportState = &vp,
                                       .pRasterizationState = &rs,
                                       .pMultisampleState = &ms,
                                       .pColorBlendState = &bs,
                                       .pDynamicState = &ds,
                                       .layout = r->pipeline_layout[layout]};
    return vk_check(vkCreateGraphicsPipelines(r->device, r->pipeline_cache, 1, &ci, nullptr, out),
                    fs.entry);
}

static bool plain_source_over_pipeline(unsigned pipeline)
{
    return pipeline == GB_WALL_VK_REVEAL || pipeline == GB_WALL_VK_GLASS_REGULAR ||
           pipeline == GB_WALL_VK_GLASS_CLEAR || pipeline == PIPE_REGULAR_CACHED ||
           pipeline == PIPE_CLEAR_CACHED || pipeline == GB_WALL_VK_TINT_COMPOSITE;
}

static const struct shader_blob fragments[PIPE_COUNT] = {
    SHADER(revealFragment_local, "revealFragment"),
    SHADER(regularFragment_local, "regularFragment"),
    SHADER(clearFragment_local, "clearFragment"),
    SHADER(faceFragment_local, "faceFragment"),
    SHADER(tintMaskFragment, "tintMaskFragment"),
    SHADER(tintGradientFragment_local, "tintGradientFragment"),
    SHADER(tintCompositeFragment_local, "tintCompositeFragment"),
    SHADER(highlightFragment_local, "highlightFragment"),
    SHADER(tintApplyMaskFragment_local, "tintApplyMaskFragment"),
    SHADER(sdfCacheFragment, "sdfCacheFragment"),
    SHADER(wallpaperFragment, "wallpaperFragment"),
    SHADER(regularCachedFragment_local, "regularCachedFragment"),
    SHADER(clearCachedFragment_local, "clearCachedFragment"),
    SHADER(tintMaskCachedFragment, "tintMaskCachedFragment"),
    SHADER(highlightCachedFragment_local, "highlightCachedFragment")};
static const struct shader_blob caps[] = {SHADER(capture4Fragment, "capture4Fragment"),
                                          SHADER(capture6Fragment, "capture6Fragment"),
                                          SHADER(capture8Fragment, "capture8Fragment"),
                                          SHADER(captureCopyFragment, "captureCopyFragment")};
static const struct shader_blob computes[] = {
    SHADER(lg_blur_copy_base_mip, "lg_blur_copy_base_mip"),
    SHADER(lg_blur_downsample_agx2, "lg_blur_downsample_agx2"),
    SHADER(lg_blur_fused_capture_base_mip, "lg_blur_fused_capture_base_mip"),
    SHADER(wallBackdrop, "wallBackdrop")};

static unsigned program_group(unsigned i)
{
    switch (i) {
    case GB_WALL_VK_GLASS_REGULAR:
    case PIPE_REGULAR_CACHED:
        return GB_WALL_VK_REGULAR_MATERIAL;
    case GB_WALL_VK_GLASS_CLEAR:
    case PIPE_CLEAR_CACHED:
        return GB_WALL_VK_CLEAR_MATERIAL;
    case GB_WALL_VK_TINT_MASK:
    case GB_WALL_VK_TINT_GRADIENT:
    case GB_WALL_VK_TINT_APPLY_MASK:
    case GB_WALL_VK_TINT_COMPOSITE:
    case PIPE_MASK_CACHED:
        return GB_WALL_VK_TINTED_MATERIAL;
    default:
        return GB_WALL_VK_COMMON_MATERIAL;
    }
}

static bool create_effect_pipeline(struct gb_wall_vk_renderer *r, bool source_over, VkPipeline *out,
                                   unsigned i, bool warm_only)
{
    bool plain = plain_source_over_pipeline(i);
    if (out != r->pipelines && !plain)
        out[i] = r->pipelines[i];
    if (out[i])
        return true;
    unsigned blend = source_over && plain ? 1u : 0u;
    bool local = i == GB_WALL_VK_FACE || i == GB_WALL_VK_HIGHLIGHT ||
                 i == GB_WALL_VK_TINT_APPLY_MASK || i == GB_WALL_VK_TINT_COMPOSITE ||
                 i == PIPE_HIGHLIGHT_CACHED || (!source_over && plain);
    VkFormat format = (i == GB_WALL_VK_TINT_MASK || i == PIPE_MASK_CACHED)
                          ? VK_FORMAT_R8_UNORM
                          : (i == GB_WALL_VK_TINT_GRADIENT
                                 ? VK_FORMAT_R16_SFLOAT
                                 : (i == GB_WALL_VK_TINT_APPLY_MASK
                                        ? GB_WALL_VK_WALLPAPER_FORMAT
                                        : (i == GB_WALL_VK_SDF_CACHE ? VK_FORMAT_R16G16B16A16_SFLOAT
                                                                     : GB_WALL_VK_PRESENT_FORMAT)));
    bool glass_vertex = i == GB_WALL_VK_GLASS_REGULAR || i == GB_WALL_VK_GLASS_CLEAR ||
                        i == PIPE_REGULAR_CACHED || i == PIPE_CLEAR_CACHED;
    return create_graphics_pipeline(r,
                                    glass_vertex ? SHADER_VAL(glassVertex, "glassVertex")
                                                 : SHADER_VAL(effectsVertex, "effectsVertex"),
                                    fragments[i], LAYOUT_GRAPHICS, blend, local, AUXILIARY_DISCARD,
                                    format, warm_only, &out[i]);
}

enum {
    CAPTURE_COUNT = sizeof caps / sizeof *caps,
    COMPUTE_COUNT = sizeof computes / sizeof *computes,
    PROGRAM_COUNT = PIPE_COUNT + CAPTURE_COUNT + COMPUTE_COUNT,
    ALTERNATE_SHIFT = 4
};

static bool create_aux_program(struct gb_wall_vk_renderer *r, unsigned i, bool warm_only)
{
    if (i < CAPTURE_COUNT) {
        if (r->capture_pipelines[i])
            return true;
        return create_graphics_pipeline(
            r, SHADER_VAL(captureVertex, "captureVertex"), caps[i], LAYOUT_CAPTURE, false, false,
            AUXILIARY_DISCARD, VK_FORMAT_R16G16B16A16_SFLOAT, warm_only, &r->capture_pipelines[i]);
    }
    i -= CAPTURE_COUNT;
    if (r->compute_pipelines[i])
        return true;
    if (!valid_shader_blob(computes[i]))
        return false;
    const VkBool32 native_half_fma = r->native_half_fma ? VK_TRUE : VK_FALSE;
    const VkSpecializationMapEntry native_half_fma_entry = {
        .constantID = 100, .offset = 0, .size = sizeof native_half_fma};
    const VkSpecializationInfo arithmetic_specialization = {
        .mapEntryCount = 1,
        .pMapEntries = &native_half_fma_entry,
        .dataSize = sizeof native_half_fma,
        .pData = &native_half_fma,
    };
    struct shader_blob cs = computes[i];
    if (r->has_shader_id && r->pipeline_cache &&
        atomic_load_explicit(&r->spv_id_ready[cs.id], memory_order_acquire)) {
        const VkPipelineShaderStageModuleIdentifierCreateInfoEXT id_ci = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_MODULE_IDENTIFIER_CREATE_INFO_EXT,
            .identifierSize = r->spv_ids[cs.id].size,
            .pIdentifier = r->spv_ids[cs.id].bytes};
        const VkComputePipelineCreateInfo warm_ci = {
            .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
            .flags = VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT,
            .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                      .pNext = &id_ci,
                      .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                      .pName = cs.entry,
                      .pSpecializationInfo = &arithmetic_specialization},
            .layout = r->pipeline_layout[LAYOUT_COMPUTE]};
        VkPipeline warm_pipe = VK_NULL_HANDLE;
        if (vkCreateComputePipelines(r->device, r->pipeline_cache, 1, &warm_ci, nullptr,
                                     &warm_pipe) == VK_SUCCESS &&
            warm_pipe != VK_NULL_HANDLE) {
            r->compute_pipelines[i] = warm_pipe;
            return true;
        }
        if (warm_pipe)
            vkDestroyPipeline(r->device, warm_pipe, nullptr);
    }
    if (warm_only)
        return false;
    atomic_store_explicit(&r->cache_dirty, true, memory_order_release);
    if (r->has_shader_id) {
        VkShaderModule cs_mod = VK_NULL_HANDLE;
        if (!create_cold_shader_module(r, cs, &cs_mod))
            return false;
        VkComputePipelineCreateInfo ci = {
            .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
            .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                      .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                      .module = cs_mod,
                      .pName = cs.entry,
                      .pSpecializationInfo = &arithmetic_specialization},
            .layout = r->pipeline_layout[LAYOUT_COMPUTE]};
        bool ok = vk_check(vkCreateComputePipelines(r->device, r->pipeline_cache, 1, &ci, nullptr,
                                                    &r->compute_pipelines[i]),
                           cs.entry);
        vkDestroyShaderModule(r->device, cs_mod, nullptr);
        return ok;
    }
    atomic_store_explicit(&r->spirv_faulted, true, memory_order_release);
    VkShaderModuleCreateInfo cs_mod = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                       .codeSize = cs.size,
                                       .pCode = (const uint32_t *)cs.data};
    VkComputePipelineCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                  .pNext = &cs_mod,
                  .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                  .pName = cs.entry,
                  .pSpecializationInfo = &arithmetic_specialization},
        .layout = r->pipeline_layout[LAYOUT_COMPUTE]};
    return vk_check(vkCreateComputePipelines(r->device, r->pipeline_cache, 1, &ci, nullptr,
                                             &r->compute_pipelines[i]),
                    cs.entry);
}

static_assert(PROGRAM_COUNT <= UINT8_MAX);

static size_t program_size(unsigned i)
{
    if (i < PIPE_COUNT)
        return fragments[i].size;
    i -= PIPE_COUNT;
    return i < CAPTURE_COUNT ? caps[i].size : computes[i - CAPTURE_COUNT].size;
}

static unsigned build_material_programs(struct gb_wall_vk_renderer *r, unsigned requested,
                                        bool warm_only)
{
    if (!r || !r->device_ready)
        return requested;
    unsigned missing = requested & ~gb_wall_vk_renderer_material_ready(r);
    if (!missing)
        return 0;
    if (warm_only && !r->has_shader_id)
        return missing;
    uint8_t ordered[PROGRAM_COUNT];
    unsigned count = 0;
    for (unsigned i = 0; i < PROGRAM_COUNT; ++i) {
        unsigned group = program_group(i);
        if (i < PIPE_COUNT)
            group |= group << ALTERNATE_SHIFT;
        if (!(missing & group))
            continue;
        unsigned n = count++;
        while (n && program_size(ordered[n - 1]) < program_size(i)) {
            ordered[n] = ordered[n - 1];
            --n;
        }
        ordered[n] = (uint8_t)i;
    }
    unsigned failed = 0;
    for (unsigned n = 0; n < count; ++n) {
        if (atomic_load_explicit(&r->cancel_material, memory_order_relaxed)) {
            failed |= missing;
            break;
        }
        unsigned i = ordered[n], group = program_group(i), alt = group << ALTERNATE_SHIFT;
        bool primary = true;
        if (missing & group) {
            primary = i >= PIPE_COUNT ? create_aux_program(r, i - PIPE_COUNT, warm_only)
                                      : create_effect_pipeline(r, r->hardware_source_over,
                                                               r->pipelines, i, warm_only);
            if (!primary)
                failed |= group;
        }
        if (i < PIPE_COUNT && (missing & alt) &&
            (!primary ||
             !create_effect_pipeline(r, !r->hardware_source_over, r->alternate, i, warm_only)))
            failed |= alt;
    }
    failed |= (failed & GB_WALL_VK_ALL_MATERIALS) << ALTERNATE_SHIFT;
    atomic_fetch_or_explicit(&r->material_ready, missing & ~failed, memory_order_release);
    if (!warm_only) {
        if (count && !failed)
            save_pipeline_cache(r);
        reclaim_all_spirv_pages(r);
    }
    return missing & failed;
}

void gb_wall_vk_output_expect_material(struct gb_wall_vk_output *o, unsigned groups)
{
    o->material_groups = (uint8_t)groups;
}
unsigned gb_wall_vk_output_material_group(const struct gb_wall_vk_output *o)
{
    unsigned mask = o->material_groups ? o->material_groups : GB_WALL_VK_ALL_MATERIALS;
    return o->draw_pipelines == o->renderer->alternate ? mask | (mask << ALTERNATE_SHIFT) : mask;
}
unsigned gb_wall_vk_renderer_material_ready(const struct gb_wall_vk_renderer *r)
{
    return atomic_load_explicit(&r->material_ready, memory_order_acquire);
}
void gb_wall_vk_renderer_cancel_material(struct gb_wall_vk_renderer *r)
{
    if (r)
        atomic_store_explicit(&r->cancel_material, true, memory_order_relaxed);
}

unsigned gb_wall_vk_renderer_load_warm_material(struct gb_wall_vk_renderer *r, unsigned requested)
{
    return build_material_programs(r, requested, true);
}

unsigned gb_wall_vk_renderer_compile_material(struct gb_wall_vk_renderer *r, unsigned requested,
                                              unsigned lanes)
{
    (void)lanes;
    return build_material_programs(r, requested, false);
}

static bool align_vk_size(VkDeviceSize value, VkDeviceSize alignment, VkDeviceSize *out)
{
    if (!alignment)
        alignment = 1;
    VkDeviceSize rem = value % alignment;
    if (!rem) {
        *out = value;
        return true;
    }
    return !ckd_add(out, value, alignment - rem);
}

static void transient_aliasing_barrier(VkCommandBuffer cmd)
{
    VkMemoryBarrier2 mb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask =
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT |
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_COPY_BIT,
        .srcAccessMask =
            VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT |
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT |
                        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
        .dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT |
                         VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
                         VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
    };
    VkDependencyInfo di = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .memoryBarrierCount = 1,
        .pMemoryBarriers = &mb,
    };
    vkCmdPipelineBarrier2(cmd, &di);
}

static void wait_all_transient_users(struct gb_wall_vk_renderer *r)
{
    for (struct gb_wall_vk_output *it = r->outputs; it; it = it->next_output)
        if (it->frame_pending)
            (void)wait_all_slots(it);
}

static void destroy_output_transient_images(struct gb_wall_vk_output *o)
{
    VkDevice d = o->renderer->device;
    destroy_image(d, &o->capture);
    destroy_image(d, &o->pyramid);
    destroy_image(d, &o->blur_scratch);
    destroy_image(d, &o->tint);
    destroy_image(d, &o->mask);
}

static void destroy_transient_arena(struct gb_wall_vk_renderer *r)
{
    if (!r || !r->device)
        return;
    wait_all_transient_users(r);
    for (struct gb_wall_vk_output *it = r->outputs; it; it = it->next_output)
        destroy_output_transient_images(it);
    destroy_memory(r->device, &r->transient.memory);
    r->transient.memory_type_index = 0;
    ++r->transient.generation;
}

static void mark_transition_active(struct gb_wall_vk_output *o)
{
    if (!o->transition_active) {
        o->transition_active = true;
        o->renderer->active_transitions++;
    }
}

static void clear_transition_active(struct gb_wall_vk_output *o)
{
    if (!o->transition_active)
        return;
    o->transition_active = false;
    if (o->renderer->active_transitions > 0)
        o->renderer->active_transitions--;
    if (o->renderer->active_transitions == 0)
        destroy_transient_arena(o->renderer);
}

static void mip_range_barrier(VkCommandBuffer cmd, struct gb_wall_vk_image *image,
                              uint32_t base_mip, uint32_t level_count, VkPipelineStageFlags2 src,
                              VkAccessFlags2 sa, VkPipelineStageFlags2 dst, VkAccessFlags2 da,
                              VkImageLayout old, VkImageLayout next)
{
    VkImageMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                               .srcStageMask = src,
                               .srcAccessMask = sa,
                               .dstStageMask = dst,
                               .dstAccessMask = da,
                               .oldLayout = old,
                               .newLayout = next,
                               .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                               .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                               .image = image->handle,
                               .subresourceRange = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                                                    .baseMipLevel = base_mip,
                                                    .levelCount = level_count,
                                                    .layerCount = 1}};
    VkDependencyInfo d = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
                          .imageMemoryBarrierCount = 1,
                          .pImageMemoryBarriers = &b};
    vkCmdPipelineBarrier2(cmd, &d);
}

static void mip_barrier(VkCommandBuffer cmd, struct gb_wall_vk_image *image,
                        VkPipelineStageFlags2 src, VkAccessFlags2 sa, VkPipelineStageFlags2 dst,
                        VkAccessFlags2 da, VkImageLayout old, VkImageLayout next)
{
    mip_range_barrier(cmd, image, 0, image->mip_count ? image->mip_count : 1, src, sa, dst, da, old,
                      next);
}

static void destroy_backdrop_slot(VkDevice device, struct backdrop_slot *slot)
{
    if (!slot->buffer.handle)
        return;
    if (slot->staging)
        (void)munmap(slot->staging, slot->buffer.capacity);
    close(slot->fd);
    destroy_buffer(device, &slot->buffer);
    *slot = (struct backdrop_slot){};
}

static void destroy_transition_resources(struct gb_wall_vk_output *o)
{
    VkDevice d = o->renderer->device;
    if (o->frame_pending)
        (void)wait_all_slots(o);
    destroy_output_transient_images(o);
    destroy_image(d, &o->ramp);
    destroy_image(d, &o->scene_copy);
    destroy_image(d, &o->sdf);
    destroy_image(d, &o->auxiliary);
    o->sdf_ready = false;
    for (unsigned s = 0; s < 2; ++s) {
        destroy_buffer(d, &o->slots[s].frame_buffer);
        o->slots[s].cursor = 0;
    }
    destroy_buffer(d, &o->readback_buffer);
    for (unsigned i = 0; i < GB_WALL_BACKDROP_SLOTS; ++i)
        destroy_backdrop_slot(d, &o->backdrops[i]);
    o->ramp_ready = false;
    o->ramp_native = false;
    clear_transition_active(o);
}

struct upload_slot {
    struct gb_wall_vk_buffer staging;
    VkCommandBuffer command;
    VkFence fence;
    bool *pending;
};

static bool upload_stripe(struct gb_wall_vk_renderer *renderer, struct upload_slot *slot,
                          const struct gb_wall_vk_image_layer *layer,
                          struct gb_wall_vk_image *image, uint32_t y, uint32_t rows)
{
    size_t row_bytes = (size_t)image->width * 4;
    if (!begin_upload_command(renderer, slot->command, slot->fence, slot->pending))
        return false;
    struct gb_wall_vk_image_layer stripe = {
        .fd = layer->fd,
        .offset = layer->offset + (size_t)y * row_bytes,
        .size = (size_t)rows * row_bytes,
    };
    if (!read_layer_exact(layer->fd, &stripe, slot->staging.memory.mapped))
        return false;
    if (!y)
        image_barrier(slot->command, image->handle, VK_PIPELINE_STAGE_2_NONE, 0,
                      VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                      VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkBufferImageCopy copy = {
        .imageSubresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = 1},
        .imageOffset = {0, (int32_t)y, 0},
        .imageExtent = {image->width, rows, 1},
    };
    vkCmdCopyBufferToImage(slot->command, slot->staging.handle, image->handle,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    if (rows == image->height - y)
        image_barrier(slot->command, image->handle, VK_PIPELINE_STAGE_2_COPY_BIT,
                      VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                      VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                      VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL);
    return submit_command(renderer, slot->command, slot->fence, slot->pending);
}

static bool upload_sampled_images(struct gb_wall_vk_output *output,
                                  const struct gb_wall_vk_image_layer *const sources[],
                                  unsigned count, struct gb_wall_vk_image images[])
{
    struct gb_wall_vk_renderer *renderer = output->renderer;
    struct upload_slot slots[] = {
        {.command = renderer->upload_command_buffer,
         .fence = renderer->upload_fence,
         .pending = &renderer->upload_pending},
        {.command = output->slots[0].command_buffer,
         .fence = output->slots[0].fence,
         .pending = &output->slots[0].pending},
    };
    const uint32_t width = (uint32_t)sources[0]->width, height = (uint32_t)sources[0]->height;
    const size_t target_bytes =
        renderer->properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 4u * 1024u * 1024u
                                                                                : 1024u * 1024u;
    uint32_t capacity_rows = (uint32_t)(target_bytes / ((size_t)width * 4));
    if (!capacity_rows)
        capacity_rows = 1;
    if (capacity_rows > height)
        capacity_rows = height;
    for (unsigned i = 0; i < count; ++i)
        if (!create_image(renderer, width, height, GB_WALL_VK_WALLPAPER_FORMAT,
                          VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, &images[i]))
            return false;

    unsigned next = 0, lanes = 2;
    bool ok = true;
    for (unsigned i = 0; i < count && ok; ++i) {
        for (uint32_t y = 0; y < height && ok;) {
            uint32_t rows = height - y < capacity_rows ? height - y : capacity_rows;
            if (!slots[next].staging.handle &&
                !create_buffer(
                    renderer, (size_t)capacity_rows * width * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                    VK_MEMORY_PROPERTY_HOST_CACHED_BIT, true, &slots[next].staging)) {
                if (!next && !renderer->fatal && capacity_rows > 1) {
                    capacity_rows = (capacity_rows + 1u) / 2u;
                    continue;
                }
                if (!next || renderer->fatal) {
                    ok = false;
                    break;
                }
                lanes = 1;
                next = 0;
            }
            ok = upload_stripe(renderer, &slots[next], sources[i], &images[i], y, rows);
            next = lanes == 2 ? next ^ 1u : 0;
            y += rows;
        }
    }
    for (size_t i = 0; i < sizeof(slots) / sizeof(*slots); ++i) {
        if (!wait_submission(renderer, slots[i].fence, slots[i].pending))
            ok = false;
        destroy_buffer(renderer->device, &slots[i].staging);
    }
    output->frame_pending = output->slots[0].pending || output->slots[1].pending;
    return ok;
}

static bool create_device_ssbo_from_bytes(struct gb_wall_vk_renderer *r, const void *data,
                                          size_t size, struct gb_wall_vk_buffer *out)
{
    *out = (struct gb_wall_vk_buffer){};
    if (!size)
        return true;
    VkBufferUsageFlags usage =
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    /* Fast path: ReBAR/SAM DEVICE_LOCAL | HOST_VISIBLE | HOST_COHERENT VRAM: zero staging BO! */
    VkBufferCreateInfo bci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = size,
        .usage = usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    struct gb_wall_vk_buffer buf = {.capacity = size};
    if (!vk_check(vkCreateBuffer(r->device, &bci, nullptr, &buf.handle), "vkCreateBuffer(ssbo)"))
        return false;
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(r->device, buf.handle, &req);
    uint32_t rebar_type = 0;
    if (find_memory_type_ex(
            r, req.memoryTypeBits,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
            VK_MEMORY_PROPERTY_DEVICE_COHERENT_BIT_AMD, &rebar_type)) {
        VkMemoryRequirements rreq = req;
        rreq.memoryTypeBits = UINT32_C(1) << rebar_type;
        if (allocate_memory_ex(
                r, &rreq,
                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                    VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                0, VK_MEMORY_PROPERTY_DEVICE_COHERENT_BIT_AMD, true, VK_NULL_HANDLE, &buf.memory) &&
            vk_check(vkBindBufferMemory(r->device, buf.handle, buf.memory.handle, 0),
                     "vkBindBufferMemory(ssbo rebar)")) {
            memcpy(buf.memory.mapped, data, size);
            vkUnmapMemory(r->device, buf.memory.handle);
            buf.memory.mapped = nullptr;
            *out = buf;
            return true;
        }
        destroy_buffer(r->device, &buf);
        buf = (struct gb_wall_vk_buffer){.capacity = size};
        if (!vk_check(vkCreateBuffer(r->device, &bci, nullptr, &buf.handle),
                      "vkCreateBuffer(ssbo2)"))
            return false;
        vkGetBufferMemoryRequirements(r->device, buf.handle, &req);
    }
    /* Portable fallback: pure DEVICE_LOCAL + staged copy (chunks of 1 MiB). */
    if (!allocate_memory_ex(
            r, &req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_DEVICE_COHERENT_BIT_AMD, false,
            VK_NULL_HANDLE, &buf.memory) ||
        !vk_check(vkBindBufferMemory(r->device, buf.handle, buf.memory.handle, 0),
                  "vkBindBufferMemory(ssbo dev)")) {
        destroy_buffer(r->device, &buf);
        return false;
    }
    size_t chunk = size < (1u << 20) ? size : (1u << 20);
    struct gb_wall_vk_buffer stg = {};
    if (!create_buffer(r, chunk, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                       VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                       VK_MEMORY_PROPERTY_HOST_CACHED_BIT, true, &stg)) {
        destroy_buffer(r->device, &buf);
        return false;
    }
    bool ok = true;
    for (size_t off = 0; off < size && ok; off += chunk) {
        size_t n = size - off < chunk ? size - off : chunk;
        if (!begin_upload_command(r, r->upload_command_buffer, r->upload_fence,
                                  &r->upload_pending)) {
            ok = false;
            break;
        }
        memcpy(stg.memory.mapped, (const uint8_t *)data + off, n);
        VkBufferCopy cp = {.srcOffset = 0, .dstOffset = off, .size = n};
        vkCmdCopyBuffer(r->upload_command_buffer, stg.handle, buf.handle, 1, &cp);
        if (off + n == size) {
            buffer_barrier(r->upload_command_buffer, VK_PIPELINE_STAGE_2_COPY_BIT,
                           VK_ACCESS_2_TRANSFER_WRITE_BIT,
                           VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                               VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                           VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
        }
        if (!submit_command(r, r->upload_command_buffer, r->upload_fence, &r->upload_pending) ||
            !wait_submission(r, r->upload_fence, &r->upload_pending))
            ok = false;
    }
    destroy_buffer(r->device, &stg);
    if (!ok) {
        destroy_buffer(r->device, &buf);
        return false;
    }
    *out = buf;
    return true;
}

/* No submission may still read the blocks: callers wait for the output's slots. */
static void destroy_outgoing(VkDevice device, struct outgoing_source *source)
{
    if (source->blocks) {
        size_t count = (size_t)source->columns * source->rows;
        for (size_t i = 0; i < count; ++i)
            destroy_buffer(device, &source->blocks[i].buffer);
        if (source->fd >= 0)
            close(source->fd);
    }
    free(source->blocks);
    free(source->restore);
    *source = (struct outgoing_source){.fd = -1};
}

static void destroy_output_sources(struct gb_wall_vk_output *o)
{
    VkDevice d = o->renderer->device;
    destroy_image(d, &o->current);
    destroy_image(d, &o->incoming);
    destroy_outgoing(d, &o->outgoing);
    destroy_buffer(d, &o->incoming_buf0);
    destroy_buffer(d, &o->incoming_buf1);
    memset(o->incoming_meta, 0, sizeof o->incoming_meta);
    o->incoming_opaque = false;
}

static uint64_t output_source_bytes(const struct gb_wall_vk_output *o)
{
    uint64_t bytes = o->current.memory.size + o->incoming.memory.size +
                     o->incoming_buf0.memory.size + o->incoming_buf1.memory.size;
    if (o->outgoing.blocks) {
        size_t count = (size_t)o->outgoing.columns * o->outgoing.rows;
        for (size_t i = 0; i < count; ++i)
            bytes += o->outgoing.blocks[i].buffer.memory.size;
    }
    return bytes;
}

static bool output_has_incoming(const struct gb_wall_vk_output *o)
{
    return o->incoming.handle != VK_NULL_HANDLE || o->incoming_buf0.handle != VK_NULL_HANDLE;
}

/* A block-backed outgoing image stays prepared while its blocks are released. */
static bool output_has_current(const struct gb_wall_vk_output *o)
{
    return o->current.handle != VK_NULL_HANDLE || o->outgoing.blocks != nullptr;
}

enum tile_codec_mode {
    TMODE_CONSTANT = 0,
    TMODE_PALETTE_1BIT = 1,
    TMODE_PALETTE_2BIT = 2,
    TMODE_DELTA_8X8 = 3,
    TMODE_DELTA_4X4 = 4,
    TMODE_PLANAR_8X8 = 5,
    TMODE_SPLIT_2 = 6,
    TMODE_RAW = 7,
};

struct encoded_source {
    struct gb_wall_vk_buffer buf0;
    struct gb_wall_vk_buffer buf1;
    uint32_t meta[4];
    bool opaque; /* no pixel has alpha below 255 */
};

/* One rectangle of tiles encoded by one thread. Tile coordinates are those of
 * the whole image, whose extent also bounds edge replication. Headers go to a
 * destination table that may cover only part of the image; payload offsets in
 * them are relative to this task's own words until the buffer is assembled. */
struct tile_enc_task {
    const uint8_t *raw;
    uint32_t width;
    uint32_t height;
    uint32_t tx_begin, tx_end;
    uint32_t ty_begin, ty_end;
    uint32_t *hdrs;
    uint32_t hdr_stride;     /* destination tiles per row */
    uint32_t hdr_tx, hdr_ty; /* image tile stored at destination index 0 */
    uint32_t *words;
    size_t word_count;
    bool ok;
    bool opaque; /* every encoded pixel has alpha 255 */
};

static inline void min_delta_u8_3ch(const uint8_t *g, const uint8_t *dr, const uint8_t *db,
                                    uint32_t n, uint8_t *mg_out, uint32_t *bg_out, uint8_t *mdr_out,
                                    uint32_t *bdr_out, uint8_t *mdb_out, uint32_t *bdb_out)
{
    uint8_t ug0 = 255, ug1 = 0, ur0 = 255, ur1 = 0, ub0 = 255, ub1 = 0;
    int8_t sg0 = 127, sg1 = -128, sr0 = 127, sr1 = -128, sb0 = 127, sb1 = -128;
    for (uint32_t i = 0; i < n; ++i) {
        uint8_t vg = g[i], vr = dr[i], vb = db[i];
        int8_t svg = (int8_t)vg, svr = (int8_t)vr, svb = (int8_t)vb;
        if (vg < ug0)
            ug0 = vg;
        if (vg > ug1)
            ug1 = vg;
        if (svg < sg0)
            sg0 = svg;
        if (svg > sg1)
            sg1 = svg;
        if (vr < ur0)
            ur0 = vr;
        if (vr > ur1)
            ur1 = vr;
        if (svr < sr0)
            sr0 = svr;
        if (svr > sr1)
            sr1 = svr;
        if (vb < ub0)
            ub0 = vb;
        if (vb > ub1)
            ub1 = vb;
        if (svb < sb0)
            sb0 = svb;
        if (svb > sb1)
            sb1 = svb;
    }
    uint32_t us, ss, sp;
    us = (uint32_t)ug1 - ug0;
    ss = (uint32_t)((int32_t)sg1 - sg0);
    sp = ss < us ? ss : us;
    *mg_out = ss < us ? (uint8_t)sg0 : ug0;
    *bg_out = sp ? (32u - (uint32_t)__builtin_clz(sp)) : 0u;
    us = (uint32_t)ur1 - ur0;
    ss = (uint32_t)((int32_t)sr1 - sr0);
    sp = ss < us ? ss : us;
    *mdr_out = ss < us ? (uint8_t)sr0 : ur0;
    *bdr_out = sp ? (32u - (uint32_t)__builtin_clz(sp)) : 0u;
    us = (uint32_t)ub1 - ub0;
    ss = (uint32_t)((int32_t)sb1 - sb0);
    sp = ss < us ? ss : us;
    *mdb_out = ss < us ? (uint8_t)sb0 : ub0;
    *bdb_out = sp ? (32u - (uint32_t)__builtin_clz(sp)) : 0u;
}

static inline size_t pack_delta_stream(uint32_t *dst, const uint8_t *g_arr, const uint8_t *dr_arr,
                                       const uint8_t *db_arr, uint32_t n, uint8_t min_g,
                                       uint8_t min_dr, uint8_t min_db, uint32_t bg, uint32_t bdr,
                                       uint32_t bdb)
{
    uint32_t bpp = bg + bdr + bdb;
    if (!bpp)
        return 0;
    uint32_t sh_db = bg + bdr;
    uint64_t acc = 0;
    uint32_t nbits = 0;
    size_t w = 0;
    for (uint32_t i = 0; i < n; ++i) {
        uint32_t dg = (uint8_t)(g_arr[i] - min_g);
        uint32_t ddr = (uint8_t)(dr_arr[i] - min_dr);
        uint32_t ddb = (uint8_t)(db_arr[i] - min_db);
        uint64_t packed = (uint64_t)(dg | (ddr << bg) | (ddb << sh_db));
        acc |= packed << nbits;
        nbits += bpp;
        if (nbits >= 32u) {
            dst[w++] = (uint32_t)acc;
            acc >>= 32;
            nbits -= 32u;
        }
    }
    if (nbits > 0)
        dst[w++] = (uint32_t)acc;
    return w;
}

static inline void pack_bits_at(uint32_t *base, uint32_t bit_start, uint32_t val, uint32_t nbits)
{
    if (!nbits)
        return;
    uint32_t w = bit_start >> 5u;
    uint32_t sh = bit_start & 31u;
    base[w] |= val << sh;
    if (sh + nbits > 32u)
        base[w + 1u] |= val >> (32u - sh);
}

static inline void planar_fit_channel(const uint8_t *arr, bool unwrap, bool refine,
                                      int32_t min_slope, int32_t max_slope, int32_t *dx_out,
                                      int32_t *dy_out, uint8_t *res_out, uint8_t *min_out,
                                      uint32_t *bits_out)
{
    int32_t sum_x = 0, sum_y = 0;
    uint8_t base0 = arr[0];
    static const int32_t w[8] = {-7, -5, -3, -1, 1, 3, 5, 7};
    for (uint32_t ly = 0; ly < 8; ++ly) {
        int32_t row_sum = 0;
        const uint8_t *r = arr + (ly << 3);
        for (uint32_t lx = 0; lx < 8; ++lx) {
            int32_t v = unwrap ? (int32_t)(int8_t)(r[lx] - base0) : (int32_t)r[lx];
            sum_x += w[lx] * v;
            row_sum += v;
        }
        sum_y += w[ly] * row_sum;
    }
    int32_t dx0 = (sum_x + (sum_x >= 0 ? 84 : -84)) / 168;
    int32_t dy0 = (sum_y + (sum_y >= 0 ? 84 : -84)) / 168;
    if (dx0 < min_slope)
        dx0 = min_slope;
    if (dx0 > max_slope)
        dx0 = max_slope;
    if (dy0 < min_slope)
        dy0 = min_slope;
    if (dy0 > max_slope)
        dy0 = max_slope;

    static const int32_t offs[5][2] = {{0, 0}, {-1, 0}, {1, 0}, {0, -1}, {0, 1}};
    uint32_t best_bits = 99u;
    uint8_t best_min = 0;
    int32_t best_dx = dx0, best_dy = dy0;
    int nprobes = refine ? 5 : 1;
    for (int k = 0; k < nprobes; ++k) {
        int32_t dx = dx0 + offs[k][0];
        int32_t dy = dy0 + offs[k][1];
        if (dx < min_slope || dx > max_slope || dy < min_slope || dy > max_slope)
            continue;
        uint8_t umin = 255, umax = 0;
        int8_t smin = 127, smax = -128;
        for (uint32_t ly = 0; ly < 8; ++ly) {
            int32_t py = dy * (int32_t)ly + 2;
            const uint8_t *r = arr + (ly << 3);
            for (uint32_t lx = 0; lx < 8; ++lx) {
                uint8_t v = (uint8_t)(r[lx] - (uint8_t)((dx * (int32_t)lx + py) >> 2));
                int8_t sv = (int8_t)v;
                if (v < umin)
                    umin = v;
                if (v > umax)
                    umax = v;
                if (sv < smin)
                    smin = sv;
                if (sv > smax)
                    smax = sv;
            }
        }
        uint32_t uspan = (uint32_t)umax - (uint32_t)umin;
        uint32_t sspan = (uint32_t)((int32_t)smax - (int32_t)smin);
        uint32_t span = sspan < uspan ? sspan : uspan;
        uint32_t b = span ? (32u - (uint32_t)__builtin_clz(span)) : 0u;
        if (b < best_bits) {
            best_bits = b;
            best_min = sspan < uspan ? (uint8_t)smin : umin;
            best_dx = dx;
            best_dy = dy;
            if (b <= 1u)
                break;
        }
    }
    for (uint32_t ly = 0; ly < 8; ++ly) {
        int32_t py = best_dy * (int32_t)ly + 2;
        const uint8_t *r = arr + (ly << 3);
        uint8_t *o = res_out + (ly << 3);
        for (uint32_t lx = 0; lx < 8; ++lx)
            o[lx] = (uint8_t)(r[lx] - (uint8_t)((best_dx * (int32_t)lx + py) >> 2));
    }
    *dx_out = best_dx;
    *dy_out = best_dy;
    *min_out = best_min;
    *bits_out = best_bits;
}

static void encode_tile_task(struct tile_enc_task *task)
{
    const uint32_t width = task->width, height = task->height;
    const size_t tile_count =
        (size_t)(task->ty_end - task->ty_begin) * (task->tx_end - task->tx_begin);
    uint32_t *words = malloc((tile_count * 64u + 16u) * sizeof(uint32_t));
    if (!words) {
        task->ok = false;
        return;
    }
    size_t wpos = 0;
    bool all_opaque = true;

    for (uint32_t ty = task->ty_begin; ty < task->ty_end; ++ty) {
        uint32_t y0 = ty << 3;
        bool full_y = (y0 + 8u <= height);
        for (uint32_t tx = task->tx_begin; tx < task->tx_end; ++tx) {
            uint32_t x0 = tx << 3;
            uint32_t px[64];
            uint8_t g_arr[64], dr_arr[64], db_arr[64];
            bool opaque = true;
            if (full_y && x0 + 8u <= width) {
                for (uint32_t ly = 0; ly < 8; ++ly) {
                    const uint8_t *p = task->raw + (((size_t)(y0 + ly) * width + x0) * 4u);
                    for (uint32_t lx = 0; lx < 8; ++lx, p += 4) {
                        uint8_t r = p[0], g = p[1], b = p[2], a = p[3];
                        uint32_t idx = (ly << 3) | lx;
                        px[idx] = (uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)b << 16) |
                                  ((uint32_t)a << 24);
                        g_arr[idx] = g;
                        dr_arr[idx] = (uint8_t)(r - g);
                        db_arr[idx] = (uint8_t)(b - g);
                        if (a != 255u)
                            opaque = false;
                    }
                }
            } else {
                for (uint32_t ly = 0; ly < 8; ++ly) {
                    uint32_t sy = y0 + ly;
                    if (sy >= height)
                        sy = height - 1;
                    const uint8_t *row = task->raw + ((size_t)sy * width) * 4u;
                    for (uint32_t lx = 0; lx < 8; ++lx) {
                        uint32_t sx = x0 + lx;
                        if (sx >= width)
                            sx = width - 1;
                        const uint8_t *p = row + sx * 4u;
                        uint8_t r = p[0], g = p[1], b = p[2], a = p[3];
                        uint32_t idx = (ly << 3) | lx;
                        px[idx] = (uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)b << 16) |
                                  ((uint32_t)a << 24);
                        g_arr[idx] = g;
                        dr_arr[idx] = (uint8_t)(r - g);
                        db_arr[idx] = (uint8_t)(b - g);
                        if (a != 255u)
                            opaque = false;
                    }
                }
            }

            all_opaque = all_opaque && opaque;
            size_t tile_idx = (size_t)(ty - task->hdr_ty) * task->hdr_stride + (tx - task->hdr_tx);
            uint32_t *hdr = &task->hdrs[tile_idx * 2u];

            uint32_t pal[4];
            uint32_t pal_cnt = 1;
            pal[0] = px[0];
            for (uint32_t i = 1; i < 64; ++i) {
                uint32_t c = px[i];
                if (c == pal[0])
                    continue;
                if (pal_cnt >= 2 && c == pal[1])
                    continue;
                if (pal_cnt >= 3 && c == pal[2])
                    continue;
                if (pal_cnt >= 4 && c == pal[3])
                    continue;
                if (pal_cnt == 4) {
                    pal_cnt = 5;
                    break;
                }
                pal[pal_cnt++] = c;
            }

            if (pal_cnt == 1) {
                hdr[0] = TMODE_CONSTANT;
                hdr[1] = pal[0];
                continue;
            }
            if (pal_cnt == 2) {
                hdr[0] = TMODE_PALETTE_1BIT | ((uint32_t)wpos << 6);
                hdr[1] = pal[0];
                words[wpos] = pal[1];
                uint32_t m0 = 0, m1 = 0;
                for (uint32_t i = 0; i < 32; ++i) {
                    if (px[i] == pal[1])
                        m0 |= (1u << i);
                    if (px[32 + i] == pal[1])
                        m1 |= (1u << i);
                }
                words[wpos + 1] = m0;
                words[wpos + 2] = m1;
                wpos += 3;
                continue;
            }
            if (pal_cnt <= 4) {
                hdr[0] = TMODE_PALETTE_2BIT | ((uint32_t)wpos << 6);
                hdr[1] = pal[0];
                words[wpos + 0] = pal[1];
                words[wpos + 1] = pal[2];
                words[wpos + 2] = (pal_cnt == 4) ? pal[3] : 0u;
                for (uint32_t w = 0; w < 4; ++w) {
                    uint32_t v = 0;
                    for (uint32_t i = 0; i < 16; ++i) {
                        uint32_t c = px[w * 16 + i];
                        uint32_t ci = (c == pal[0])   ? 0u
                                      : (c == pal[1]) ? 1u
                                      : (c == pal[2]) ? 2u
                                                      : 3u;
                        v |= ci << (i * 2u);
                    }
                    words[wpos + 3 + w] = v;
                }
                wpos += 7;
                continue;
            }
            if (!opaque) {
                hdr[0] = TMODE_RAW | (1u << 3) | ((uint32_t)wpos << 6);
                hdr[1] = 0;
                memcpy(words + wpos, px, 64 * sizeof(uint32_t));
                wpos += 64;
                continue;
            }

            // Candidate 1: DELTA_8X8
            uint8_t min_g8 = 0, min_dr8 = 0, min_db8 = 0;
            uint32_t bg8 = 0, bdr8 = 0, bdb8 = 0;
            min_delta_u8_3ch(g_arr, dr_arr, db_arr, 64, &min_g8, &bg8, &min_dr8, &bdr8, &min_db8,
                             &bdb8);
            uint32_t bpp8 = bg8 + bdr8 + bdb8;
            size_t words_8x8 = (bdb8 <= 7u) ? ((64u * bpp8 + 31u) >> 5) : 999u;

            // Candidate 2: PLANAR_8X8 (with 5-point L_inf refinement)
            uint8_t pg_arr[64], pdr_arr[64], pdb_arr[64];
            uint8_t min_pg = 0, min_pdr = 0, min_pdb = 0;
            uint32_t bp_g = 0, bp_dr = 0, bp_db = 0;
            uint32_t slope_word = 0;
            size_t words_planar = 999u;
            if (words_8x8 > 2u) {
                int32_t dx_g, dy_g, dx_dr, dy_dr, dx_db, dy_db;
                planar_fit_channel(g_arr, false, true, -32, 31, &dx_g, &dy_g, pg_arr, &min_pg,
                                   &bp_g);
                planar_fit_channel(dr_arr, true, true, -16, 15, &dx_dr, &dy_dr, pdr_arr, &min_pdr,
                                   &bp_dr);
                planar_fit_channel(db_arr, true, true, -16, 15, &dx_db, &dy_db, pdb_arr, &min_pdb,
                                   &bp_db);
                uint32_t bpp_p = bp_g + bp_dr + bp_db;
                if (bp_db <= 7u) {
                    words_planar = 1u + ((64u * bpp_p + 31u) >> 5);
                    slope_word = ((uint32_t)dx_g & 63u) | (((uint32_t)dy_g & 63u) << 6) |
                                 (((uint32_t)dx_dr & 31u) << 12) | (((uint32_t)dy_dr & 31u) << 17) |
                                 (((uint32_t)dx_db & 31u) << 22) | (((uint32_t)dy_db & 31u) << 27);
                }
            }

            size_t best_words = words_8x8;
            uint32_t best_mode = TMODE_DELTA_8X8;
            if (words_planar < best_words) {
                best_words = words_planar;
                best_mode = TMODE_PLANAR_8X8;
            }

            // Candidate 3: SPLIT_2 (8x4 horizontal or 4x8 vertical, 32px per half = exact words!)
            uint32_t sp_dir = 0;
            uint8_t sp_mg[2], sp_mdr[2], sp_mdb[2];
            uint32_t sp_bg[2], sp_bdr[2], sp_bdb[2];
            size_t words_split2 = 999u;
            if (best_words > 3u) {
                // Horizontal 8x4 (contiguous 32-byte halves!)
                uint8_t mg[2], mdr[2], mdb[2];
                uint32_t bg[2], bdr[2], bdb[2];
                for (int h = 0; h < 2; ++h) {
                    min_delta_u8_3ch(g_arr + h * 32, dr_arr + h * 32, db_arr + h * 32, 32, &mg[h],
                                     &bg[h], &mdr[h], &bdr[h], &mdb[h], &bdb[h]);
                }
                if (bg[0] <= 7u && bdr[0] <= 7u && bdb[0] <= 7u && bg[1] <= 7u && bdr[1] <= 7u &&
                    bdb[1] <= 7u) {
                    size_t w2 = 1u + (bg[0] + bdr[0] + bdb[0]) + (bg[1] + bdr[1] + bdb[1]);
                    words_split2 = w2;
                    sp_dir = 0;
                    memcpy(sp_mg, mg, 2);
                    memcpy(sp_mdr, mdr, 2);
                    memcpy(sp_mdb, mdb, 2);
                    memcpy(sp_bg, bg, 8);
                    memcpy(sp_bdr, bdr, 8);
                    memcpy(sp_bdb, bdb, 8);
                }
                // Vertical 4x8 (strided 4-byte rows)
                for (int h = 0; h < 2; ++h) {
                    uint8_t ug0 = 255, ug1 = 0, ur0 = 255, ur1 = 0, ub0 = 255, ub1 = 0;
                    int8_t sg0 = 127, sg1 = -128, sr0 = 127, sr1 = -128, sb0 = 127, sb1 = -128;
                    for (uint32_t ly = 0; ly < 8; ++ly) {
                        uint32_t off = (ly << 3) + (uint32_t)(h << 2);
                        for (uint32_t lx = 0; lx < 4; ++lx) {
                            uint8_t vg = g_arr[off + lx], vr = dr_arr[off + lx],
                                    vb = db_arr[off + lx];
                            if (vg < ug0)
                                ug0 = vg;
                            if (vg > ug1)
                                ug1 = vg;
                            if ((int8_t)vg < sg0)
                                sg0 = (int8_t)vg;
                            if ((int8_t)vg > sg1)
                                sg1 = (int8_t)vg;
                            if (vr < ur0)
                                ur0 = vr;
                            if (vr > ur1)
                                ur1 = vr;
                            if ((int8_t)vr < sr0)
                                sr0 = (int8_t)vr;
                            if ((int8_t)vr > sr1)
                                sr1 = (int8_t)vr;
                            if (vb < ub0)
                                ub0 = vb;
                            if (vb > ub1)
                                ub1 = vb;
                            if ((int8_t)vb < sb0)
                                sb0 = (int8_t)vb;
                            if ((int8_t)vb > sb1)
                                sb1 = (int8_t)vb;
                        }
                    }
                    uint32_t us, ss, sp;
                    us = (uint32_t)ug1 - ug0;
                    ss = (uint32_t)((int32_t)sg1 - sg0);
                    sp = ss < us ? ss : us;
                    mg[h] = ss < us ? (uint8_t)sg0 : ug0;
                    bg[h] = sp ? (32u - (uint32_t)__builtin_clz(sp)) : 0u;
                    us = (uint32_t)ur1 - ur0;
                    ss = (uint32_t)((int32_t)sr1 - sr0);
                    sp = ss < us ? ss : us;
                    mdr[h] = ss < us ? (uint8_t)sr0 : ur0;
                    bdr[h] = sp ? (32u - (uint32_t)__builtin_clz(sp)) : 0u;
                    us = (uint32_t)ub1 - ub0;
                    ss = (uint32_t)((int32_t)sb1 - sb0);
                    sp = ss < us ? ss : us;
                    mdb[h] = ss < us ? (uint8_t)sb0 : ub0;
                    bdb[h] = sp ? (32u - (uint32_t)__builtin_clz(sp)) : 0u;
                }
                if (bg[0] <= 7u && bdr[0] <= 7u && bdb[0] <= 7u && bg[1] <= 7u && bdr[1] <= 7u &&
                    bdb[1] <= 7u) {
                    size_t w2 = 1u + (bg[0] + bdr[0] + bdb[0]) + (bg[1] + bdr[1] + bdb[1]);
                    if (w2 < words_split2) {
                        words_split2 = w2;
                        sp_dir = 1;
                        memcpy(sp_mg, mg, 2);
                        memcpy(sp_mdr, mdr, 2);
                        memcpy(sp_mdb, mdb, 2);
                        memcpy(sp_bg, bg, 8);
                        memcpy(sp_bdr, bdr, 8);
                        memcpy(sp_bdb, bdb, 8);
                    }
                }
                if (words_split2 < best_words) {
                    best_words = words_split2;
                    best_mode = TMODE_SPLIT_2;
                }
            }

            // Candidate 4: Half-word aligned DELTA_4X4 (zero 16-bit padding waste!)
            uint8_t sg[4][16], sdr[4][16], sdb[4][16];
            uint8_t smin_g[4], smin_dr[4], smin_db[4];
            uint32_t sbg[4], sbdr[4], sbdb[4], sb_hw[4];
            size_t words_4x4 = 999u;
            if (best_words > 4u) {
                uint32_t total_hw = 0;
                for (uint32_t sb = 0; sb < 4; ++sb) {
                    uint32_t sy0 = (sb >> 1) << 2;
                    uint32_t sx0 = (sb & 1u) << 2;
                    for (uint32_t j = 0; j < 16; ++j) {
                        uint32_t idx = ((sy0 + (j >> 2)) << 3) | (sx0 + (j & 3u));
                        sg[sb][j] = g_arr[idx];
                        sdr[sb][j] = dr_arr[idx];
                        sdb[sb][j] = db_arr[idx];
                    }
                    min_delta_u8_3ch(sg[sb], sdr[sb], sdb[sb], 16, &smin_g[sb], &sbg[sb],
                                     &smin_dr[sb], &sbdr[sb], &smin_db[sb], &sbdb[sb]);
                    uint32_t sbpp = sbg[sb] + sbdr[sb] + sbdb[sb];
                    sb_hw[sb] = 2u + sbpp;
                    total_hw += sb_hw[sb];
                }
                words_4x4 = (total_hw + 1u) >> 1u;
                if (words_4x4 < best_words) {
                    best_words = words_4x4;
                    best_mode = TMODE_DELTA_4X4;
                }
            }

            if (best_words >= 48u) {
                hdr[0] = TMODE_RAW | ((uint32_t)wpos << 6);
                hdr[1] = 0;
                uint32_t *dst = words + wpos;
                for (uint32_t i = 0; i < 64; i += 4) {
                    uint32_t c0 = px[i] & 0x00ffffffu;
                    uint32_t c1 = px[i + 1] & 0x00ffffffu;
                    uint32_t c2 = px[i + 2] & 0x00ffffffu;
                    uint32_t c3 = px[i + 3] & 0x00ffffffu;
                    dst[0] = c0 | (c1 << 24);
                    dst[1] = (c1 >> 8) | (c2 << 16);
                    dst[2] = (c2 >> 16) | (c3 << 8);
                    dst += 3;
                }
                wpos += 48u;
            } else if (best_mode == TMODE_DELTA_8X8) {
                hdr[0] = TMODE_DELTA_8X8 | (bdb8 << 3) | ((uint32_t)wpos << 6);
                hdr[1] = (uint32_t)min_g8 | ((uint32_t)min_dr8 << 8) | ((uint32_t)min_db8 << 16) |
                         (bg8 << 24) | (bdr8 << 28);
                pack_delta_stream(words + wpos, g_arr, dr_arr, db_arr, 64, min_g8, min_dr8, min_db8,
                                  bg8, bdr8, bdb8);
                wpos += words_8x8;
            } else if (best_mode == TMODE_PLANAR_8X8) {
                hdr[0] = TMODE_PLANAR_8X8 | (bp_db << 3) | ((uint32_t)wpos << 6);
                hdr[1] = (uint32_t)min_pg | ((uint32_t)min_pdr << 8) | ((uint32_t)min_pdb << 16) |
                         (bp_g << 24) | (bp_dr << 28);
                words[wpos] = slope_word;
                pack_delta_stream(words + wpos + 1, pg_arr, pdr_arr, pdb_arr, 64, min_pg, min_pdr,
                                  min_pdb, bp_g, bp_dr, bp_db);
                wpos += words_planar;
            } else if (best_mode == TMODE_SPLIT_2) {
                hdr[0] = TMODE_SPLIT_2 | (sp_bdb[0] << 3) | ((uint32_t)wpos << 6);
                hdr[1] = (uint32_t)sp_mg[0] | ((uint32_t)sp_mdr[0] << 8) |
                         ((uint32_t)sp_mdb[0] << 16) | (sp_bg[0] << 24) | (sp_bdr[0] << 27) |
                         ((sp_bdb[1] & 3u) << 30);
                words[wpos] = (uint32_t)sp_mg[1] | ((uint32_t)sp_mdr[1] << 8) |
                              ((uint32_t)sp_mdb[1] << 16) | (sp_bg[1] << 24) | (sp_bdr[1] << 27) |
                              (((sp_bdb[1] >> 2) & 1u) << 30) | (sp_dir << 31);
                if (sp_dir == 0u) {
                    size_t w0 =
                        pack_delta_stream(words + wpos + 1, g_arr, dr_arr, db_arr, 32, sp_mg[0],
                                          sp_mdr[0], sp_mdb[0], sp_bg[0], sp_bdr[0], sp_bdb[0]);
                    pack_delta_stream(words + wpos + 1 + w0, g_arr + 32, dr_arr + 32, db_arr + 32,
                                      32, sp_mg[1], sp_mdr[1], sp_mdb[1], sp_bg[1], sp_bdr[1],
                                      sp_bdb[1]);
                } else {
                    uint8_t tg[2][32], tdr[2][32], tdb[2][32];
                    for (uint32_t ly = 0; ly < 8; ++ly) {
                        uint32_t r0 = ly << 3, d0 = ly << 2;
                        for (uint32_t lx = 0; lx < 4; ++lx) {
                            tg[0][d0 + lx] = g_arr[r0 + lx];
                            tdr[0][d0 + lx] = dr_arr[r0 + lx];
                            tdb[0][d0 + lx] = db_arr[r0 + lx];
                            tg[1][d0 + lx] = g_arr[r0 + 4 + lx];
                            tdr[1][d0 + lx] = dr_arr[r0 + 4 + lx];
                            tdb[1][d0 + lx] = db_arr[r0 + 4 + lx];
                        }
                    }
                    size_t w0 =
                        pack_delta_stream(words + wpos + 1, tg[0], tdr[0], tdb[0], 32, sp_mg[0],
                                          sp_mdr[0], sp_mdb[0], sp_bg[0], sp_bdr[0], sp_bdb[0]);
                    pack_delta_stream(words + wpos + 1 + w0, tg[1], tdr[1], tdb[1], 32, sp_mg[1],
                                      sp_mdr[1], sp_mdb[1], sp_bg[1], sp_bdr[1], sp_bdb[1]);
                }
                wpos += words_split2;
            } else {
                uint32_t off1 = sb_hw[0];
                uint32_t off2 = off1 + sb_hw[1];
                uint32_t off3 = off2 + sb_hw[2];
                hdr[0] = TMODE_DELTA_4X4 | ((off1 >> 2u) << 3u) | ((uint32_t)wpos << 6);
                hdr[1] = (off1 & 3u) | (off2 << 2u) | (off3 << 8u) | (sbdb[0] << 15u) |
                         (sbdb[1] << 19u) | (sbdb[2] << 23u) | (sbdb[3] << 27u);
                uint32_t *base = words + wpos;
                memset(base, 0, words_4x4 * sizeof(uint32_t));
                uint32_t hw = 0;
                for (uint32_t sb = 0; sb < 4; ++sb) {
                    uint32_t sub_hdr = (uint32_t)smin_g[sb] | ((uint32_t)smin_dr[sb] << 8) |
                                       ((uint32_t)smin_db[sb] << 16) | (sbg[sb] << 24) |
                                       (sbdr[sb] << 28);
                    pack_bits_at(base, hw * 16u, sub_hdr, 32u);
                    uint32_t bpp = sbg[sb] + sbdr[sb] + sbdb[sb];
                    if (bpp) {
                        uint32_t sh_db = sbg[sb] + sbdr[sb];
                        uint32_t bit_pos = (hw + 2u) * 16u;
                        for (uint32_t j = 0; j < 16; ++j) {
                            uint32_t dg = (uint8_t)(sg[sb][j] - smin_g[sb]);
                            uint32_t ddr = (uint8_t)(sdr[sb][j] - smin_dr[sb]);
                            uint32_t ddb = (uint8_t)(sdb[sb][j] - smin_db[sb]);
                            uint32_t v = dg | (ddr << sbg[sb]) | (ddb << sh_db);
                            pack_bits_at(base, bit_pos, v, bpp);
                            bit_pos += bpp;
                        }
                    }
                    hw += sb_hw[sb];
                }
                wpos += words_4x4;
            }
        }
    }

    task->words = words;
    task->word_count = wpos;
    task->opaque = all_opaque;
    task->ok = true;
}

constexpr uint32_t ENCODE_THREADS = 16;

struct tile_enc_job {
    struct tile_enc_task *tasks;
    uint32_t count;
    atomic_uint next;
};

static void *tile_enc_job_thread(void *arg)
{
    struct tile_enc_job *job = arg;
    for (;;) {
        uint32_t index = atomic_fetch_add_explicit(&job->next, 1u, memory_order_relaxed);
        if (index >= job->count)
            return nullptr;
        encode_tile_task(&job->tasks[index]);
    }
}

/* Encodes every task on up to `threads` threads, the caller's included. Tasks
 * are claimed from one counter, so a thread that cannot be started only costs
 * speed. Each task is written by exactly one thread and read after the joins.
 * False when any task ran out of memory. */
static bool run_tile_enc_tasks(struct tile_enc_task *tasks, uint32_t count, uint32_t threads)
{
    struct tile_enc_job job = {.tasks = tasks, .count = count};
    atomic_init(&job.next, 0u);
    pthread_t helpers[ENCODE_THREADS - 1u];
    uint32_t started = 0;
    for (uint32_t t = 1; t < threads && t < ENCODE_THREADS; ++t)
        if (pthread_create(&helpers[started], nullptr, tile_enc_job_thread, &job) == 0)
            ++started;
    (void)tile_enc_job_thread(&job);
    for (uint32_t t = 0; t < started; ++t)
        pthread_join(helpers[t], nullptr);
    bool ok = true;
    for (uint32_t i = 0; i < count; ++i)
        ok = ok && tasks[i].ok;
    return ok;
}

/* [headers | every task's payload, in task order | one zero guard word]. The
 * tasks together cover every tile of the header table exactly once; their
 * payload offsets become absolute words of the assembled buffer. The format
 * holds 26 bits of word offset (256 MiB per buffer). nullptr on failure. */
static uint32_t *assemble_tile_buffer(uint32_t *hdrs, size_t tile_count,
                                      const struct tile_enc_task *tasks, uint32_t task_count,
                                      size_t *bytes_out)
{
    const size_t hdr_words = tile_count * 2u;
    size_t total = hdr_words + 1u;
    for (uint32_t i = 0; i < task_count; ++i)
        total += tasks[i].word_count;
    if (total >= (UINT64_C(1) << 26))
        return nullptr;
    uint32_t *assembled = malloc(total * sizeof(uint32_t));
    if (!assembled)
        return nullptr;
    size_t base = hdr_words;
    for (uint32_t i = 0; i < task_count; ++i) {
        const struct tile_enc_task *task = &tasks[i];
        const uint32_t add = (uint32_t)(base << 6);
        const uint32_t columns = task->tx_end - task->tx_begin;
        for (uint32_t ty = task->ty_begin; ty < task->ty_end; ++ty) {
            uint32_t *hdr = hdrs + ((size_t)(ty - task->hdr_ty) * task->hdr_stride +
                                    (task->tx_begin - task->hdr_tx)) *
                                       2u;
            for (uint32_t n = 0; n < columns; ++n, hdr += 2)
                if ((hdr[0] & 7u) != TMODE_CONSTANT)
                    hdr[0] += add;
        }
        if (task->word_count)
            memcpy(assembled + base, task->words, task->word_count * sizeof(uint32_t));
        base += task->word_count;
    }
    memcpy(assembled, hdrs, hdr_words * sizeof(uint32_t));
    assembled[total - 1u] = 0u;
    *bytes_out = total * sizeof(uint32_t);
    return assembled;
}

/* A layer's opaque RGBA8 bytes: mapped when the descriptor allows it, read
 * into owned memory otherwise. */
struct layer_pixels {
    const uint8_t *raw;
    void *mapped;
    size_t map_len;
    uint8_t *owned;
};

static bool open_layer_pixels(int fd, size_t offset, uint32_t width, uint32_t height,
                              struct layer_pixels *out)
{
    const size_t bytes = (size_t)width * height * 4u;
    *out = (struct layer_pixels){.mapped = MAP_FAILED};
    long page_sz = sysconf(_SC_PAGESIZE);
    struct stat st = {};
    if (page_sz > 0 && offset <= (uint64_t)INT64_MAX && fstat(fd, &st) == 0 &&
        S_ISREG(st.st_mode) && st.st_size >= 0 && (uint64_t)st.st_size >= offset + bytes) {
        off_t page_mask = ~(off_t)(page_sz - 1);
        off_t map_off = (off_t)offset & page_mask;
        size_t delta = (size_t)((off_t)offset - map_off);
        out->map_len = bytes + delta;
        out->mapped = mmap(nullptr, out->map_len, PROT_READ, MAP_PRIVATE, fd, map_off);
        if (out->mapped != MAP_FAILED) {
            out->raw = (const uint8_t *)out->mapped + delta;
            return true;
        }
    }
    out->owned = malloc(bytes);
    if (!out->owned)
        return false;
    struct gb_wall_vk_image_layer full = {.fd = fd, .offset = offset, .size = bytes};
    if (!read_layer_exact(fd, &full, out->owned)) {
        free(out->owned);
        *out = (struct layer_pixels){.mapped = MAP_FAILED};
        return false;
    }
    out->raw = out->owned;
    return true;
}

static void close_layer_pixels(struct layer_pixels *pixels)
{
    if (pixels->mapped != MAP_FAILED)
        munmap(pixels->mapped, pixels->map_len);
    free(pixels->owned);
    *pixels = (struct layer_pixels){.mapped = MAP_FAILED};
}

/* One buffer for the whole image: the incoming image's form. Rows of tiles are
 * split evenly between the encoding threads. */
static bool encode_and_upload_source(struct gb_wall_vk_renderer *renderer,
                                     const struct gb_wall_vk_image_layer *layer,
                                     struct encoded_source *out)
{
    const uint32_t width = (uint32_t)layer->width, height = (uint32_t)layer->height;
    struct layer_pixels pixels;
    if (!open_layer_pixels(layer->fd, layer->offset, width, height, &pixels))
        return false;

    const uint32_t tiles_x = (width + 7u) >> 3;
    const uint32_t tiles_y = (height + 7u) >> 3;
    const size_t total_tiles = (size_t)tiles_x * tiles_y;
    uint32_t count = tiles_y < ENCODE_THREADS ? tiles_y : ENCODE_THREADS;
    if (total_tiles < 1024u)
        count = 1u;

    struct tile_enc_task tasks[ENCODE_THREADS] = {};
    uint32_t *hdrs = malloc(total_tiles * 2u * sizeof(uint32_t));
    bool ok = hdrs != nullptr;
    if (ok) {
        for (uint32_t t = 0; t < count; ++t)
            tasks[t] = (struct tile_enc_task){
                .raw = pixels.raw,
                .width = width,
                .height = height,
                .tx_end = tiles_x,
                .ty_begin = (uint32_t)(((uint64_t)t * tiles_y) / count),
                .ty_end = (uint32_t)(((uint64_t)(t + 1u) * tiles_y) / count),
                .hdrs = hdrs,
                .hdr_stride = tiles_x,
            };
        ok = run_tile_enc_tasks(tasks, count, count);
    }
    close_layer_pixels(&pixels);

    size_t bytes = 0;
    uint32_t *assembled =
        ok ? assemble_tile_buffer(hdrs, total_tiles, tasks, count, &bytes) : nullptr;
    out->opaque = ok;
    for (uint32_t t = 0; t < count; ++t) {
        out->opaque = out->opaque && tasks[t].opaque;
        free(tasks[t].words);
    }
    free(hdrs);
    ok = assembled && create_device_ssbo_from_bytes(renderer, assembled, bytes, &out->buf0);
    free(assembled);

    if (!ok) {
        destroy_buffer(renderer->device, &out->buf0);
        destroy_buffer(renderer->device, &out->buf1);
        return false;
    }
    out->meta[0] = 1u;
    out->meta[1] = width;
    out->meta[2] = height;
    out->meta[3] = tiles_x;
    return true;
}

static VkRect2D outgoing_block_rect(const struct outgoing_source *source, uint32_t index)
{
    uint32_t x = (index % source->columns) * OUTGOING_BLOCK;
    uint32_t y = (index / source->columns) * OUTGOING_BLOCK;
    uint32_t w = source->width - x < OUTGOING_BLOCK ? source->width - x : OUTGOING_BLOCK;
    uint32_t h = source->height - y < OUTGOING_BLOCK ? source->height - y : OUTGOING_BLOCK;
    return (VkRect2D){{(int32_t)x, (int32_t)y}, {w, h}};
}

/* Encodes the listed blocks from the layer behind `fd`, one block per task, and
 * uploads each into its own buffer. The listed blocks hold no buffer on entry
 * and hold none after a failure. */
static bool upload_outgoing_blocks(struct gb_wall_vk_renderer *renderer,
                                   struct outgoing_source *source, int fd, const uint32_t *indices,
                                   uint32_t count)
{
    if (!count)
        return true;
    struct layer_pixels pixels;
    if (!open_layer_pixels(fd, source->offset, source->width, source->height, &pixels))
        return false;
    struct tile_enc_task *tasks = calloc(count, sizeof *tasks);
    bool ok = tasks != nullptr;
    size_t tiles = 0;
    for (uint32_t i = 0; ok && i < count; ++i) {
        VkRect2D rect = outgoing_block_rect(source, indices[i]);
        uint32_t tx = (uint32_t)rect.offset.x >> 3, ty = (uint32_t)rect.offset.y >> 3;
        uint32_t tiles_x = (rect.extent.width + 7u) >> 3;
        uint32_t tiles_y = (rect.extent.height + 7u) >> 3;
        tasks[i] = (struct tile_enc_task){
            .raw = pixels.raw,
            .width = source->width,
            .height = source->height,
            .tx_begin = tx,
            .tx_end = tx + tiles_x,
            .ty_begin = ty,
            .ty_end = ty + tiles_y,
            .hdrs = malloc((size_t)tiles_x * tiles_y * 2u * sizeof(uint32_t)),
            .hdr_stride = tiles_x,
            .hdr_tx = tx,
            .hdr_ty = ty,
        };
        ok = tasks[i].hdrs != nullptr;
        tiles += (size_t)tiles_x * tiles_y;
    }
    if (ok) {
        uint32_t threads = count < ENCODE_THREADS ? count : ENCODE_THREADS;
        ok = run_tile_enc_tasks(tasks, count, tiles < 1024u ? 1u : threads);
    }
    close_layer_pixels(&pixels);

    for (uint32_t i = 0; ok && i < count; ++i) {
        struct outgoing_block *block = &source->blocks[indices[i]];
        const struct tile_enc_task *task = &tasks[i];
        size_t block_tiles =
            (size_t)(task->tx_end - task->tx_begin) * (task->ty_end - task->ty_begin);
        size_t bytes = 0;
        uint32_t *assembled = assemble_tile_buffer(task->hdrs, block_tiles, task, 1, &bytes);
        ok = assembled && create_device_ssbo_from_bytes(renderer, assembled, bytes, &block->buffer);
        free(assembled);
        block->tiles_x = task->hdr_stride;
        block->used_serial[0] = block->used_serial[1] = 0;
    }
    for (uint32_t i = 0; i < count; ++i) {
        if (!ok)
            destroy_buffer(renderer->device, &source->blocks[indices[i]].buffer);
        if (tasks) {
            free(tasks[i].words);
            free(tasks[i].hdrs);
        }
    }
    free(tasks);
    return ok;
}

/* Builds the block grid for a layer and uploads every block. The descriptor is
 * duplicated so released blocks can be restored after the caller closes its
 * own; without a duplicate the blocks are simply never released. Failure
 * leaves `out` empty. */
static bool prepare_outgoing(struct gb_wall_vk_renderer *renderer,
                             const struct gb_wall_vk_image_layer *layer,
                             struct outgoing_source *out)
{
    struct outgoing_source source = {
        .columns = ((uint32_t)layer->width + OUTGOING_BLOCK - 1u) / OUTGOING_BLOCK,
        .rows = ((uint32_t)layer->height + OUTGOING_BLOCK - 1u) / OUTGOING_BLOCK,
        .width = (uint32_t)layer->width,
        .height = (uint32_t)layer->height,
        .offset = layer->offset,
        .fd = -1,
    };
    const uint32_t count = source.columns * source.rows;
    source.blocks = calloc(count, sizeof *source.blocks);
    source.restore = malloc(count * sizeof *source.restore);
    if (!source.blocks || !source.restore) {
        free(source.blocks);
        free(source.restore);
        return false;
    }
    for (uint32_t i = 0; i < count; ++i)
        source.restore[i] = i;
    if (!upload_outgoing_blocks(renderer, &source, layer->fd, source.restore, count)) {
        destroy_outgoing(renderer->device, &source);
        return false;
    }
    source.fd = fcntl(layer->fd, F_DUPFD_CLOEXEC, 0);
    *out = source;
    return true;
}

/* The incoming image, or the outgoing image in its texture form. A block-backed
 * outgoing image is bound block by block in record_wallpaper instead. */
static void get_source_binding(struct gb_wall_vk_output *o, bool use_incoming,
                               VkImageView *tex_view, VkBuffer *buf0, VkDeviceSize *sz0,
                               VkBuffer *buf1, VkDeviceSize *sz1, uint32_t meta_out[4])
{
    auto r = o->renderer;
    static const struct gb_wall_vk_buffer none = {};
    static const uint32_t texture_meta[4] = {};
    const struct gb_wall_vk_image *img = use_incoming ? &o->incoming : &o->current;
    const struct gb_wall_vk_buffer *b0 = use_incoming ? &o->incoming_buf0 : &none;
    const struct gb_wall_vk_buffer *b1 = use_incoming ? &o->incoming_buf1 : &none;
    const uint32_t *meta = use_incoming ? o->incoming_meta : texture_meta;
    *tex_view = img->handle ? img->view : r->dummy_black.view;
    *buf0 = b0->handle ? b0->handle : r->dummy_ssbo.handle;
    *sz0 = b0->handle ? b0->capacity : 64u;
    if (b1->handle) {
        *buf1 = b1->handle;
        *sz1 = b1->capacity;
    } else if (b0->handle) {
        *buf1 = b0->handle;
        *sz1 = b0->capacity;
    } else {
        *buf1 = r->dummy_ssbo.handle;
        *sz1 = 64u;
    }
    memcpy(meta_out, meta, 4 * sizeof(uint32_t));
}

bool gb_wall_vk_output_prepare(struct gb_wall_vk_output *output,
                               const struct gb_wall_vk_image_layer *incoming,
                               const struct gb_wall_vk_image_layer *current)
{
    if (!output || !incoming || output->renderer->fatal)
        return false;
#if defined(GAYBAR_TRACY)
    TracyCZoneN(z_prepare, "vk_output_prepare", true);
#endif
    bool ok = false;
    struct gb_wall_vk_renderer *renderer = output->renderer;
    if (!wait_all_slots(output))
        goto out;

    const bool need_outgoing = current && !output_has_current(output);
    const struct gb_wall_vk_image_layer *sources[2];
    unsigned count = 0;
    if (need_outgoing)
        sources[count++] = current;
    sources[count++] = incoming;
    for (unsigned i = 0; i < count; ++i) {
        const struct gb_wall_vk_image_layer *layer = sources[i];
        if (layer->fd < 0 || !layer_valid(renderer, layer) ||
            (uint32_t)layer->width != output->extent.width ||
            (uint32_t)layer->height != output->extent.height || layer->offset > INT64_MAX ||
            layer->size > (uint64_t)INT64_MAX - layer->offset)
            goto out;
    }

    /* Both images are complete before either replaces what the output holds.
     * An image that cannot be encoded falls back to a sampled texture. */
    struct outgoing_source staged_outgoing = {.fd = -1};
    struct gb_wall_vk_image staged_current = {};
    struct encoded_source staged_incoming = {};
    struct gb_wall_vk_image staged_incoming_image = {};
    bool staged = !need_outgoing || prepare_outgoing(renderer, current, &staged_outgoing) ||
                  upload_sampled_images(output, &current, 1, &staged_current);
    staged = staged && (encode_and_upload_source(renderer, incoming, &staged_incoming) ||
                        upload_sampled_images(output, &incoming, 1, &staged_incoming_image));
    if (!staged) {
        destroy_outgoing(renderer->device, &staged_outgoing);
        destroy_image(renderer->device, &staged_current);
        destroy_image(renderer->device, &staged_incoming_image);
        goto out;
    }
    if (need_outgoing || !current) {
        destroy_image(renderer->device, &output->current);
        destroy_outgoing(renderer->device, &output->outgoing);
    }
    if (need_outgoing) {
        output->current = staged_current;
        output->outgoing = staged_outgoing;
    }
    destroy_image(renderer->device, &output->incoming);
    destroy_buffer(renderer->device, &output->incoming_buf0);
    destroy_buffer(renderer->device, &output->incoming_buf1);
    output->incoming = staged_incoming_image;
    output->incoming_buf0 = staged_incoming.buf0;
    output->incoming_buf1 = staged_incoming.buf1;
    memcpy(output->incoming_meta, staged_incoming.meta, sizeof output->incoming_meta);
    output->incoming_opaque =
        staged_incoming.buf0.handle != VK_NULL_HANDLE && staged_incoming.opaque;
    output->damage_valid = false;
    for (size_t i = 0; i < sizeof(output->present_images) / sizeof(*output->present_images); ++i)
        output->present_images[i].base_current = false;
    destroy_output_transient_images(output);
    if (current)
        mark_transition_active(output);
    ok = true;
out:
#if defined(GAYBAR_TRACY)
    TracyCZoneEnd(z_prepare);
#endif
    return ok;
}

static bool ensure_buffer(struct gb_wall_vk_renderer *r, struct gb_wall_vk_buffer *b,
                          VkDeviceSize size, VkBufferUsageFlags usage)
{
    if (b->capacity >= size)
        return true;
    destroy_buffer(r->device, b);
    return create_buffer(r, size, usage,
                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                         VK_MEMORY_PROPERTY_HOST_CACHED_BIT, true, b);
}

static VkDeviceSize stage_bytes(struct gb_wall_vk_output *o, const void *data, VkDeviceSize size,
                                VkDeviceSize alignment)
{
    struct gb_wall_vk_exec_slot *slot = &o->slots[o->active_slot];
    VkDeviceSize offset = slot->cursor;
    if (alignment > 1) {
        VkDeviceSize rem = offset % alignment;
        if (rem)
            offset += alignment - rem;
    }
    if (offset > slot->frame_buffer.capacity || size > slot->frame_buffer.capacity - offset)
        return UINT64_MAX;
    if (data)
        memcpy((uint8_t *)slot->frame_buffer.memory.mapped + offset, data, (size_t)size);
    else
        memset((uint8_t *)slot->frame_buffer.memory.mapped + offset, 0, (size_t)size);
    slot->cursor = offset + size;
    return offset;
}

static VkWriteDescriptorSet push_desc_image(uint32_t binding, VkDescriptorType type,
                                            VkDescriptorImageInfo *info, VkImageView view,
                                            VkImageLayout layout, VkSampler sampler)
{
    *info = (VkDescriptorImageInfo){.sampler = sampler, .imageView = view, .imageLayout = layout};
    return (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                  .dstSet = VK_NULL_HANDLE,
                                  .dstBinding = binding,
                                  .descriptorCount = 1,
                                  .descriptorType = type,
                                  .pImageInfo = info};
}

static VkWriteDescriptorSet push_desc_uniform(struct gb_wall_vk_output *o, uint32_t binding,
                                              VkDescriptorBufferInfo *info, VkDeviceSize offset,
                                              VkDeviceSize size)
{
    *info = (VkDescriptorBufferInfo){
        .buffer = o->slots[o->active_slot].frame_buffer.handle, .offset = offset, .range = size};
    return (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                  .dstSet = VK_NULL_HANDLE,
                                  .dstBinding = binding,
                                  .descriptorCount = 1,
                                  .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                                  .pBufferInfo = info};
}

static void set_viewport(VkCommandBuffer cmd, uint32_t w, uint32_t h, VkRect2D scissor)
{
    VkViewport vp = {.x = 0,
                     .y = (float)h,
                     .width = (float)w,
                     .height = -(float)h,
                     .minDepth = 0,
                     .maxDepth = 1};
    vkCmdSetViewport(cmd, 0, 1, &vp);
    vkCmdSetScissor(cmd, 0, 1, &scissor);
}

static void discard_auxiliary_contents(struct gb_wall_vk_output *output)
{
    if (!RETAIN_DISCARD_ATTACHMENT)
        return;
    assert(output->auxiliary.handle && output->auxiliary.view);
    image_barrier(
        output->command_buffer, output->auxiliary.handle,
        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
        VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
}

static void begin_render_area(VkCommandBuffer cmd, VkImageView target, VkImageLayout target_layout,
                              VkImageView secondary, VkRect2D area, VkAttachmentLoadOp load_op,
                              bool local, enum auxiliary_role auxiliary)
{
    auxiliary = retained_auxiliary_role(auxiliary);
    VkRenderingAttachmentInfo ai[2] = {{.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
                                        .imageView = target,
                                        .imageLayout = target_layout,
                                        .loadOp = load_op,
                                        .storeOp = VK_ATTACHMENT_STORE_OP_STORE},
                                       {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
                                        .imageView = secondary,
                                        .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                        .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                        .storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE}};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
                          .renderArea = area,
                          .layerCount = 1,
                          .colorAttachmentCount = auxiliary != AUXILIARY_NONE ? 2u : 1u,
                          .pColorAttachments = ai};
    vkCmdBeginRendering(cmd, &ri);
    if (auxiliary != AUXILIARY_NONE) {
        uint32_t locations[2] = {0, VK_ATTACHMENT_UNUSED},
                 indices[2] = {local ? 0 : VK_ATTACHMENT_UNUSED, VK_ATTACHMENT_UNUSED};
        VkRenderingAttachmentLocationInfo li = {
            .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_LOCATION_INFO,
            .colorAttachmentCount = 2u,
            .pColorAttachmentLocations = locations};
        VkRenderingInputAttachmentIndexInfo ii = {
            .sType = VK_STRUCTURE_TYPE_RENDERING_INPUT_ATTACHMENT_INDEX_INFO,
            .colorAttachmentCount = 2u,
            .pColorAttachmentInputIndices = indices};
        vkCmdSetRenderingAttachmentLocations(cmd, &li);
        vkCmdSetRenderingInputAttachmentIndices(cmd, &ii);
    }
}

static void end_active_pass(struct gb_wall_vk_output *o)
{
    if (!o->active_pass.view)
        return;
    vkCmdEndRendering(o->command_buffer);
    if (o->active_pass.offscreen) {
        image_barrier(o->command_buffer, o->active_pass.image,
                      VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                      VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                      VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                          VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                      VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT |
                          VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                      o->active_pass.layout, VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL);
    } else {
        o->present_needs_barrier = true;
    }
    o->active_pass = (struct gb_wall_vk_active_pass){};
}

static void ensure_active_pass(struct gb_wall_vk_output *o, VkImage image, VkImageView view,
                               VkImageLayout layout, uint32_t width, uint32_t height, bool clear,
                               bool offscreen, bool local)
{
    if (!clear && o->active_pass.view == view && o->active_pass.layout == layout &&
        o->active_pass.width == width && o->active_pass.height == height)
        return;
    end_active_pass(o);
    if (offscreen) {
        image_barrier(
            o->command_buffer, image,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT |
                (local ? VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT : 0),
            VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
                (local ? VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT : 0),
            clear ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL, layout);
    } else if (o->present_needs_barrier || o->present_frame_layout != layout) {
        VkPipelineStageFlags2 src_stage =
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT |
            (o->present_frame_layout == VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ
                 ? VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT
                 : 0);
        VkAccessFlags2 src_access = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
                                    (o->present_frame_layout == VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ
                                         ? VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT
                                         : 0);
        image_barrier(o->command_buffer, image, src_stage, src_access,
                      VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT |
                          (local ? VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT : 0),
                      VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT |
                          VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
                          (local ? VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT : 0),
                      o->present_frame_layout, layout);
        o->present_frame_layout = layout;
        o->present_needs_barrier = false;
    }
    discard_auxiliary_contents(o);
    begin_render_area(
        o->command_buffer, view, layout, o->auxiliary.view, (VkRect2D){{0, 0}, {width, height}},
        clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD, local, AUXILIARY_DISCARD);
    o->active_pass = (struct gb_wall_vk_active_pass){
        .image = image,
        .view = view,
        .layout = layout,
        .width = width,
        .height = height,
        .offscreen = offscreen,
    };
}

/* Targeted BY_REGION image barrier inside vkCmdBeginRendering for true
 * SubpassLoad() feedback draws only; preserves RADV image_is_coherent = true
 * and avoids global GL2_INV | GL2_WB cache flushes. */
static void local_read_image_barrier(VkCommandBuffer cmd, VkImage image, VkImageLayout layout)
{
    VkImageMemoryBarrier2 b = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
        .srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
        .dstAccessMask = VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT |
                         VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT |
                         VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
        .oldLayout = layout,
        .newLayout = layout,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image,
        .subresourceRange = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                             .levelCount = 1,
                             .layerCount = 1},
    };
    VkDependencyInfo di = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT,
        .imageMemoryBarrierCount = 1,
        .pImageMemoryBarriers = &b,
    };
    vkCmdPipelineBarrier2(cmd, &di);
}

static VkRect2D cover(VkRect2D a, VkRect2D b)
{
    if (!a.extent.width || !a.extent.height)
        return b;
    if (!b.extent.width || !b.extent.height)
        return a;
    int32_t x = a.offset.x < b.offset.x ? a.offset.x : b.offset.x;
    int32_t y = a.offset.y < b.offset.y ? a.offset.y : b.offset.y;
    uint32_t ax = (uint32_t)a.offset.x + a.extent.width;
    uint32_t bx = (uint32_t)b.offset.x + b.extent.width;
    uint32_t ay = (uint32_t)a.offset.y + a.extent.height;
    uint32_t by = (uint32_t)b.offset.y + b.extent.height;
    return (VkRect2D){{x, y},
                      {(ax > bx ? ax : bx) - (uint32_t)x, (ay > by ? ay : by) - (uint32_t)y}};
}

static void quad_vertices(struct gb_wall_vk_vertex v[4], const float p[4], const float uv[4])
{
    v[0] = (struct gb_wall_vk_vertex){.position = {p[0], p[1]}, .source_uv = {uv[0], uv[1]}};
    v[1] = (struct gb_wall_vk_vertex){.position = {p[2], p[1]}, .source_uv = {uv[2], uv[1]}};
    v[2] = (struct gb_wall_vk_vertex){.position = {p[2], p[3]}, .source_uv = {uv[2], uv[3]}};
    v[3] = (struct gb_wall_vk_vertex){.position = {p[0], p[3]}, .source_uv = {uv[0], uv[3]}};
}

static bool issue_geometry(struct gb_wall_vk_output *o, VkPipelineLayout layout,
                           const struct gb_wall_vk_vertex *vertices, size_t nv,
                           const uint32_t *indices, size_t ni, const void *push, uint32_t push_size)
{
    VkDeviceSize vo = stage_bytes(o, vertices, nv * sizeof *vertices, 4),
                 io = stage_bytes(o, indices, ni * sizeof *indices, 4);
    if (vo == UINT64_MAX || io == UINT64_MAX)
        return false;
    VkBuffer buf = o->slots[o->active_slot].frame_buffer.handle;
    vkCmdBindVertexBuffers(o->command_buffer, 0, 1, &buf, &vo);
    vkCmdBindIndexBuffer(o->command_buffer, buf, io, VK_INDEX_TYPE_UINT32);
    vkCmdPushConstants(o->command_buffer, layout,
                       VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, push_size,
                       push);
    vkCmdDrawIndexed(o->command_buffer, (uint32_t)ni, 1, 0, 0, 0);
    return true;
}

static bool backdrop_plan_valid(struct gb_wall_vk_renderer *r, const struct wm_capture_plan *c,
                                const struct wm_pyramid_plan *p, bool *need_scratch)
{
    if (!c || !p || !graphics_extent_valid(r, c->texture[0], c->texture[1]) || c->quad_count > 9 ||
        c->extent[0] > c->texture[0] || c->extent[1] > c->texture[1] ||
        (c->tap_count != 0 && c->tap_count != 4 && c->tap_count != 6 && c->tap_count != 8) ||
        p->mip_count > 32 || p->down_count > 32 || !c->extent[0] || !c->extent[1])
        return false;
    bool scratch = p->mip_count && p->dst1_level >= p->mip_count;
    if (p->mip_count &&
        (!p->groups[0] || !p->groups[1] || !image_extent_valid(r, p->texture[0], p->texture[1])))
        return false;
    if (scratch && (p->mip_count != 1 || p->dst1_level != 1 || p->no_base || !p->dst1[0] ||
                    !p->dst1[1] || !image_extent_valid(r, p->dst1[0], p->dst1[1])))
        return false;
    for (uint32_t i = 0; i < p->down_count; ++i)
        if (p->down[i].src_level >= p->mip_count || p->down[i].dst_level >= p->mip_count ||
            !p->down[i].groups_x || !p->down[i].groups_y)
            return false;
    *need_scratch = scratch;
    return true;
}

static bool ensure_scene_copy(struct gb_wall_vk_output *o)
{
    if (o->present_usage & VK_IMAGE_USAGE_SAMPLED_BIT)
        return true;
    if (o->scene_copy.handle && o->scene_copy.width == o->extent.width &&
        o->scene_copy.height == o->extent.height)
        return true;
    struct gb_wall_vk_image copy = {};
    if (!create_image(o->renderer, o->extent.width, o->extent.height, GB_WALL_VK_WALLPAPER_FORMAT,
                      VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, &copy))
        return false;
    VkImageView view = VK_NULL_HANDLE;
    VkImageViewCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = copy.handle,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = GB_WALL_VK_WALLPAPER_FORMAT,
        .components = {VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_R,
                       VK_COMPONENT_SWIZZLE_A},
        .subresourceRange = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                             .levelCount = 1,
                             .layerCount = 1},
    };
    if (!vk_check(vkCreateImageView(o->renderer->device, &info, nullptr, &view),
                  "vkCreateImageView(pre-glass copy)")) {
        destroy_image(o->renderer->device, &copy);
        return false;
    }
    vkDestroyImageView(o->renderer->device, copy.view, nullptr);
    copy.view = view;
    destroy_output_image(o, &o->scene_copy);
    o->scene_copy = copy;
    return true;
}

static VkImageView begin_scene_capture(struct gb_wall_vk_output *o,
                                       struct gb_wall_vk_present_image *present)
{
    end_active_pass(o);
    o->present_needs_barrier = false;
    auto cmd = o->command_buffer;
    VkPipelineStageFlags2 src_stage =
        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT |
        (o->present_frame_layout == VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ
             ? VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT
             : 0);
    VkAccessFlags2 src_access = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
                                (o->present_frame_layout == VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ
                                     ? VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT
                                     : 0);
    if (o->present_usage & VK_IMAGE_USAGE_SAMPLED_BIT) {
        image_barrier(cmd, present->image.handle, src_stage, src_access,
                      VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                          VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                      VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, o->present_frame_layout,
                      VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL);
        o->present_frame_layout = VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL;
        return present->image.view;
    }
    image_barrier(cmd, present->image.handle, src_stage, src_access, VK_PIPELINE_STAGE_2_COPY_BIT,
                  VK_ACCESS_2_TRANSFER_READ_BIT, o->present_frame_layout,
                  VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    o->present_frame_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    image_barrier(cmd, o->scene_copy.handle, VK_PIPELINE_STAGE_2_NONE, 0,
                  VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                  VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageCopy copy = {
        .srcSubresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = 1},
        .dstSubresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = 1},
        .extent = {o->extent.width, o->extent.height, 1},
    };
    vkCmdCopyImage(cmd, present->image.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   o->scene_copy.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    image_barrier(cmd, o->scene_copy.handle, VK_PIPELINE_STAGE_2_COPY_BIT,
                  VK_ACCESS_2_TRANSFER_WRITE_BIT,
                  VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                  VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                  VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL);
    return o->scene_copy.view;
}

static void end_scene_capture(struct gb_wall_vk_output *o, struct gb_wall_vk_present_image *present)
{
    end_active_pass(o);
    bool direct = (o->present_usage & VK_IMAGE_USAGE_SAMPLED_BIT) != 0;
    image_barrier(
        o->command_buffer, present->image.handle,
        direct ? (VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT)
               : VK_PIPELINE_STAGE_2_COPY_BIT,
        direct ? VK_ACCESS_2_SHADER_SAMPLED_READ_BIT : VK_ACCESS_2_TRANSFER_READ_BIT,
        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
        VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
        o->present_frame_layout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    o->present_frame_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    o->present_needs_barrier = false;
}

static bool record_backdrop(struct gb_wall_vk_output *o, VkImageView source)
{
    end_active_pass(o);
    auto r = o->renderer;
    auto cmd = o->command_buffer;
    auto c = &o->capture_plan;
    auto p = &o->pyramid_plan;
    bool fused = !o->capture.handle && p->mip_count > 0;
    if (!o->capture.handle && !fused)
        return true;

    if (!fused) {
        uint8_t uniforms[160] = {};
        memcpy(uniforms, c->taps, sizeof c->taps);
        const uint16_t weights[] = {0x3400, 0x3400, 0x3400, 0x3400, 0, 0, 0, 0};
        memcpy(uniforms + 64, weights, sizeof weights);
        memcpy(uniforms + 80, c->projection, sizeof c->projection);
        memcpy(uniforms + 144, c->texture_matrix, sizeof c->texture_matrix);
        VkDeviceSize u = stage_bytes(o, uniforms, sizeof uniforms,
                                     r->properties.limits.minUniformBufferOffsetAlignment);
        if (u == UINT64_MAX)
            return false;
        image_barrier(cmd, o->capture.handle, VK_PIPELINE_STAGE_2_NONE, 0,
                      VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                      VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                      VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        discard_auxiliary_contents(o);
        // Clear the full allocation. The geometry still uses the exact
        // capture scissor. Diagnostic readbacks include the rounded padding.
        begin_render_area(cmd, o->capture.view, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                          o->auxiliary.view, (VkRect2D){{0, 0}, {c->texture[0], c->texture[1]}},
                          VK_ATTACHMENT_LOAD_OP_CLEAR, false, AUXILIARY_DISCARD);
        uint32_t ci = c->tap_count == 0 ? 3 : c->tap_count == 8 ? 2 : c->tap_count == 6 ? 1 : 0;
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, r->capture_pipelines[ci]);
        {
            VkDescriptorBufferInfo cbi;
            VkDescriptorImageInfo cii;
            VkWriteDescriptorSet cw[2] = {
                push_desc_uniform(o, 0, &cbi, u, sizeof uniforms),
                push_desc_image(1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &cii, source,
                                VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL, VK_NULL_HANDLE),
            };
            vkCmdPushDescriptorSet(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                   r->pipeline_layout[LAYOUT_CAPTURE], 0, 2, cw);
        }
        set_viewport(cmd, c->texture[0], c->texture[1],
                     (VkRect2D){{0, 0}, {c->extent[0], c->extent[1]}});
        struct gb_wall_vk_vertex vertices[36];
        uint32_t indices[54];
        const uint32_t quad_indices[] = {0, 1, 2, 0, 2, 3};
        for (uint32_t q = 0; q < c->quad_count; q++) {
            quad_vertices(vertices + 4 * q, c->quads[q].position, c->quads[q].texcoord);
            for (uint32_t j = 0; j < 6; j++)
                indices[6 * q + j] = 4 * q + quad_indices[j];
        }
        struct {
            float resolution[2], edr;
            uint32_t unorm_capture;
        } cap_push = {.resolution = {(float)c->texture[0], (float)c->texture[1]},
                      .edr = 1,
                      .unorm_capture = p->unorm_capture};
        bool ok = !c->quad_count ||
                  issue_geometry(o, r->pipeline_layout[LAYOUT_CAPTURE], vertices, 4 * c->quad_count,
                                 indices, 6 * c->quad_count, &cap_push, 16);
        vkCmdEndRendering(cmd);
        if (!ok)
            return false;
        image_barrier(cmd, o->capture.handle, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                      VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                      VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT |
                          VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                      VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                      VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL);
    }
    if (!p->mip_count)
        return true;
    mip_barrier(cmd, &o->pyramid, VK_PIPELINE_STAGE_2_NONE, 0,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    if (o->blur_scratch.handle)
        image_barrier(cmd, o->blur_scratch.handle, VK_PIPELINE_STAGE_2_NONE, 0,
                      VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                      VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    struct {
        int32_t base[2], mirror, reserved, clamp[4];
        uint32_t dst0[2], dst1[2], level, no_base;
    } base = {};
    static_assert(sizeof base == 56);
    memcpy(base.base, p->coordinate_base, sizeof base.base);
    memcpy(base.clamp, p->coordinate_clamp, sizeof base.clamp);
    memcpy(base.dst0, p->dst0, sizeof base.dst0);
    memcpy(base.dst1, p->dst1, sizeof base.dst1);
    base.level = p->dst1_level;
    base.no_base = p->no_base;
    base.mirror = p->mirror_edges;
    if (fused) {
        struct {
            float taps[16];
            uint16_t weights[8];
            float tex_mat[4];
            int32_t surface[2];
            uint32_t extent[2];
            uint32_t tap_count, quad_count, unorm_capture, pad;
            struct {
                float pos[4];
                float uv[4];
            } quads[9];
        } cap_ubo = {};
        static_assert(sizeof cap_ubo == 416);
        memcpy(cap_ubo.taps, c->taps, sizeof c->taps);
        const uint16_t weights[] = {0x3400, 0x3400, 0x3400, 0x3400, 0, 0, 0, 0};
        memcpy(cap_ubo.weights, weights, sizeof weights);
        memcpy(cap_ubo.tex_mat, c->texture_matrix, sizeof c->texture_matrix);
        cap_ubo.surface[0] = c->surface[0];
        cap_ubo.surface[1] = c->surface[1];
        cap_ubo.extent[0] = c->extent[0];
        cap_ubo.extent[1] = c->extent[1];
        cap_ubo.tap_count = c->tap_count;
        cap_ubo.quad_count = c->quad_count;
        cap_ubo.unorm_capture = p->unorm_capture;
        for (uint32_t q = 0; q < c->quad_count && q < 9; ++q) {
            memcpy(cap_ubo.quads[q].pos, c->quads[q].position, 16);
            memcpy(cap_ubo.quads[q].uv, c->quads[q].texcoord, 16);
        }
        VkDeviceSize cu = stage_bytes(o, &cap_ubo, sizeof cap_ubo,
                                      r->properties.limits.minUniformBufferOffsetAlignment);
        if (cu == UINT64_MAX)
            return false;
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, r->compute_pipelines[2]);
        VkDescriptorBufferInfo cbi;
        VkDescriptorImageInfo bii[3];
        VkWriteDescriptorSet bw[4] = {
            push_desc_uniform(o, 0, &cbi, cu, sizeof cap_ubo),
            push_desc_image(16, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &bii[0], source,
                            VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL, VK_NULL_HANDLE),
            push_desc_image(33, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &bii[1], o->pyramid.mip_views[0],
                            VK_IMAGE_LAYOUT_GENERAL, VK_NULL_HANDLE),
            push_desc_image(34, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &bii[2],
                            o->blur_scratch.handle ? o->blur_scratch.view
                                                   : o->pyramid.mip_views[p->dst1_level],
                            VK_IMAGE_LAYOUT_GENERAL, VK_NULL_HANDLE),
        };
        vkCmdPushDescriptorSet(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                               r->pipeline_layout[LAYOUT_COMPUTE], 0, 4, bw);
    } else {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, r->compute_pipelines[0]);
        VkDescriptorImageInfo bii[3];
        VkWriteDescriptorSet bw[3] = {
            push_desc_image(16, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &bii[0], o->capture.view,
                            VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL, VK_NULL_HANDLE),
            push_desc_image(33, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &bii[1], o->pyramid.mip_views[0],
                            VK_IMAGE_LAYOUT_GENERAL, VK_NULL_HANDLE),
            push_desc_image(34, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &bii[2],
                            o->blur_scratch.handle ? o->blur_scratch.view
                                                   : o->pyramid.mip_views[p->dst1_level],
                            VK_IMAGE_LAYOUT_GENERAL, VK_NULL_HANDLE),
        };
        vkCmdPushDescriptorSet(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                               r->pipeline_layout[LAYOUT_COMPUTE], 0, 3, bw);
    }
    vkCmdPushConstants(cmd, r->pipeline_layout[LAYOUT_COMPUTE], VK_SHADER_STAGE_COMPUTE_BIT, 0,
                       sizeof base, &base);
    vkCmdDispatch(cmd, p->groups[0], p->groups[1], 1);
    if (p->down_count)
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, r->compute_pipelines[1]);
    for (uint32_t i = 0; i < p->down_count; i++) {
        auto down = &p->down[i];
        mip_range_barrier(
            cmd, &o->pyramid, down->src_level, 1, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
        struct {
            uint32_t src, dst, w, h;
            float dx, dy;
        } du = {down->src_level, down->dst_level, down->width, down->height, down->dx, down->dy};
        static_assert(sizeof du == 24);
        VkDescriptorImageInfo dii[2];
        VkWriteDescriptorSet dw[2] = {
            push_desc_image(16, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &dii[0], o->pyramid.view,
                            VK_IMAGE_LAYOUT_GENERAL, VK_NULL_HANDLE),
            push_desc_image(33, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &dii[1],
                            o->pyramid.mip_views[down->dst_level], VK_IMAGE_LAYOUT_GENERAL,
                            VK_NULL_HANDLE),
        };
        vkCmdPushDescriptorSet(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                               r->pipeline_layout[LAYOUT_COMPUTE], 0, 2, dw);
        vkCmdPushConstants(cmd, r->pipeline_layout[LAYOUT_COMPUTE], VK_SHADER_STAGE_COMPUTE_BIT, 0,
                           sizeof du, &du);
        vkCmdDispatch(cmd, down->groups_x, down->groups_y, 1);
    }
    mip_barrier(cmd, &o->pyramid, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, VK_IMAGE_LAYOUT_GENERAL,
                VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL);
    return true;
}

static bool surface_plan_valid(struct gb_wall_vk_output *o, const struct gb_wall_vk_surface_plan *p)
{
    if (!p || p->rect[0] < 0 || p->rect[1] < 0 || p->rect[2] <= 0 || p->rect[3] <= 0 ||
        (int64_t)p->rect[0] + p->rect[2] > o->extent.width ||
        (int64_t)p->rect[1] + p->rect[3] > o->extent.height ||
        !graphics_extent_valid(o->renderer, p->texture[0], p->texture[1]))
        return false;
    for (unsigned i = 0; i < 2; ++i)
        if (p->extent[i] < (uint32_t)p->rect[i + 2] || p->extent[i] > p->texture[i])
            return false;
    return true;
}
static bool ensure_sized_image(struct gb_wall_vk_output *o, struct gb_wall_vk_image *image,
                               const uint32_t size[2], VkFormat format, VkImageUsageFlags usage)
{
    if (image->handle && image->width == size[0] && image->height == size[1])
        return true;
    destroy_output_image(o, image);
    return create_image(o->renderer, size[0], size[1], format, usage, image);
}

enum transient_slot {
    TSLOT_CAP = 0,
    TSLOT_PYR,
    TSLOT_SCRATCH,
    TSLOT_TINT,
    TSLOT_MASK,
    TSLOT_COUNT,
};

struct transient_spec {
    bool needed;
    uint32_t w, h, mips;
    VkFormat format;
    VkImageUsageFlags usage;
};

static void fixed_transient_extent(struct gb_wall_vk_renderer *r, VkExtent2D out_extent,
                                   const uint32_t req[2], uint32_t *w_out, uint32_t *h_out)
{
    uint64_t rw = ((uint64_t)out_extent.width + 63u) & ~UINT64_C(63);
    uint64_t rh = ((uint64_t)out_extent.height + 63u) & ~UINT64_C(63);
    if (rw < req[0])
        rw = req[0];
    if (rh < req[1])
        rh = req[1];
    if (rw <= UINT32_MAX && rh <= UINT32_MAX &&
        graphics_extent_valid(r, (uint32_t)rw, (uint32_t)rh)) {
        *w_out = (uint32_t)rw;
        *h_out = (uint32_t)rh;
    } else {
        *w_out = req[0];
        *h_out = req[1];
    }
}

static bool create_aliased_handle(struct gb_wall_vk_renderer *r, const struct transient_spec *s,
                                  VkImage *handle_out, VkMemoryRequirements *req_out)
{
    VkImageCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .flags = VK_IMAGE_CREATE_ALIAS_BIT,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = s->format,
        .extent = {s->w, s->h, 1},
        .mipLevels = s->mips ? s->mips : 1u,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = s->usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    if (!resource_check(r, vkCreateImage(r->device, &ci, nullptr, handle_out),
                        "vkCreateImage(transient)"))
        return false;
    vkGetImageMemoryRequirements(r->device, *handle_out, req_out);
    return true;
}

static bool bind_aliased_image(struct gb_wall_vk_renderer *r, VkImage handle,
                               const struct transient_spec *s, VkDeviceSize offset,
                               VkDeviceSize size, bool with_mip_views, struct gb_wall_vk_image *out)
{
    uint32_t levels = s->mips ? s->mips : 1u;
    struct gb_wall_vk_image img = {
        .handle = handle,
        .arena_generation = r->transient.generation,
        .arena_offset = offset,
        .arena_size = size,
        .width = s->w,
        .height = s->h,
        .format = s->format,
        .mip_count = with_mip_views ? levels : 0u,
    };
    if (!resource_check(
            r, vkBindImageMemory(r->device, img.handle, r->transient.memory.handle, offset),
            "vkBindImageMemory(transient)")) {
        destroy_image(r->device, &img);
        return false;
    }
    VkImageViewCreateInfo vi = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = img.handle,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = s->format,
        .subresourceRange = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                             .baseMipLevel = 0,
                             .levelCount = levels,
                             .layerCount = 1},
    };
    if (!resource_check(r, vkCreateImageView(r->device, &vi, nullptr, &img.view),
                        "vkCreateImageView(transient)")) {
        destroy_image(r->device, &img);
        return false;
    }
    if (with_mip_views) {
        vi.subresourceRange.levelCount = 1;
        for (uint32_t m = 0; m < levels; ++m) {
            vi.subresourceRange.baseMipLevel = m;
            if (!resource_check(r, vkCreateImageView(r->device, &vi, nullptr, &img.mip_views[m]),
                                "vkCreateImageView(transient mip)")) {
                destroy_image(r->device, &img);
                return false;
            }
        }
    }
    *out = img;
    return true;
}

static bool ensure_frame_transient_images(struct gb_wall_vk_output *o,
                                          const struct gb_wall_vk_frame *frame, bool backdrop,
                                          bool tint, bool tint_mask, bool no_alias_stage_readback)
{
    auto r = o->renderer;
    bool need_scratch = false;
    if (backdrop && !backdrop_plan_valid(r, frame->capture, frame->pyramid, &need_scratch))
        return false;
    if (tint && (!frame->tint_ramp_rgba16f || !surface_plan_valid(o, frame->tint_mask_surface) ||
                 !surface_plan_valid(o, frame->tint_group_surface)))
        return false;

    struct transient_spec specs[TSLOT_COUNT] = {};
    if (backdrop) {
        bool fused_cap = frame->pyramid->mip_count > 0 && frame->capture->quad_count > 0;
#if defined(GB_WALL_STAGE_READBACK)
        // Observing only the pyramid must exercise the production
        // dispatch. Only the separate capture requires an attachment.
        if (frame->capture_readback)
            fused_cap = false;
#endif
        bool need_cap = !fused_cap && (frame->capture->quad_count != 0 ||
                                       frame->pyramid->mip_count != 0 || no_alias_stage_readback);
        if (need_cap) {
            specs[TSLOT_CAP] = (struct transient_spec){
                .needed = true,
                .w = frame->capture->texture[0],
                .h = frame->capture->texture[1],
                .mips = 1,
                .format = VK_FORMAT_R16G16B16A16_SFLOAT,
                .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                         STAGE_READBACK_USAGE,
            };
        }
        if (frame->pyramid->mip_count) {
            specs[TSLOT_PYR] = (struct transient_spec){
                .needed = true,
                .w = frame->pyramid->texture[0],
                .h = frame->pyramid->texture[1],
                .mips = frame->pyramid->mip_count,
                .format = GB_WALL_VK_WALLPAPER_FORMAT,
                .usage =
                    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | STAGE_READBACK_USAGE,
            };
        }
        if (need_scratch) {
            specs[TSLOT_SCRATCH] = (struct transient_spec){
                .needed = true,
                .w = frame->pyramid->dst1[0],
                .h = frame->pyramid->dst1[1],
                .mips = 1,
                .format = GB_WALL_VK_WALLPAPER_FORMAT,
                .usage = VK_IMAGE_USAGE_STORAGE_BIT,
            };
        }
    }
    if (tint) {
        uint32_t tw, th;
        fixed_transient_extent(r, o->extent, frame->tint_group_surface->texture, &tw, &th);
        specs[TSLOT_TINT] = (struct transient_spec){
            .needed = true,
            .w = tw,
            .h = th,
            .mips = 1,
            .format = VK_FORMAT_R16_SFLOAT,
            .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        };
        if (tint_mask) {
            specs[TSLOT_MASK] = (struct transient_spec){
                .needed = true,
                .w = frame->tint_mask_surface->texture[0],
                .h = frame->tint_mask_surface->texture[1],
                .mips = 1,
                .format = VK_FORMAT_R8_UNORM,
                .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
            };
        }
    }

    struct gb_wall_vk_image *slots[TSLOT_COUNT] = {
        &o->capture, &o->pyramid, &o->blur_scratch, &o->tint, &o->mask,
    };

    /* Fast path: every requested image is already bound to the live arena with
     * matching dimensions and aliasing mode. Zero Vulkan calls, zero waits. */
    bool fast_ok = (o->transient_no_alias == no_alias_stage_readback);
    for (unsigned i = 0; i < TSLOT_COUNT && fast_ok; ++i) {
        struct gb_wall_vk_image *img = slots[i];
        if (!specs[i].needed) {
            if (img->handle)
                fast_ok = false;
            continue;
        }
        uint32_t cur_mips = img->mip_count ? img->mip_count : 1u;
        if (!img->handle || !r->transient.memory.handle ||
            img->arena_generation != r->transient.generation || img->width != specs[i].w ||
            img->height != specs[i].h || cur_mips != specs[i].mips ||
            img->format != specs[i].format)
            fast_ok = false;
    }
    if (fast_ok) {
        if (backdrop) {
            o->capture_plan = *frame->capture;
            o->pyramid_plan = *frame->pyramid;
        }
        if (tint) {
            o->tint_mask_plan = *frame->tint_mask_surface;
            o->tint_group_plan = *frame->tint_group_surface;
        }
        return true;
    }

    VkImage pending_handles[TSLOT_COUNT] = {};
    VkMemoryRequirements reqs[TSLOT_COUNT] = {};
    bool reusable[TSLOT_COUNT] = {};
    uint32_t common_bits = UINT32_MAX;
    VkDeviceSize max_align = 1;

    for (unsigned i = 0; i < TSLOT_COUNT; ++i) {
        if (!specs[i].needed)
            continue;
        struct gb_wall_vk_image *img = slots[i];
        uint32_t cur_mips = img->mip_count ? img->mip_count : 1u;
        if (img->handle && r->transient.memory.handle &&
            img->arena_generation == r->transient.generation && img->width == specs[i].w &&
            img->height == specs[i].h && cur_mips == specs[i].mips &&
            img->format == specs[i].format) {
            reusable[i] = true;
            vkGetImageMemoryRequirements(r->device, img->handle, &reqs[i]);
        } else {
            if (!create_aliased_handle(r, &specs[i], &pending_handles[i], &reqs[i]))
                goto fail;
        }
        common_bits &= reqs[i].memoryTypeBits;
        if (reqs[i].alignment > max_align)
            max_align = reqs[i].alignment;
    }

    VkDeviceSize offsets[TSLOT_COUNT] = {};
    /* Phase 1: backdrop (capture, pyramid, blur_scratch). */
    VkDeviceSize p1 = 0;
    for (unsigned i = TSLOT_CAP; i <= TSLOT_SCRATCH; ++i) {
        if (!specs[i].needed)
            continue;
        if (!align_vk_size(p1, reqs[i].alignment, &offsets[i]) ||
            ckd_add(&p1, offsets[i], reqs[i].size))
            goto fail;
    }

    /* Phase 2: tint (R16F gradient + optional R8 mask), memory-aliased over
     * Phase 1 unless end-of-frame stage readback needs capture/pyramid intact. */
    VkDeviceSize p2 = no_alias_stage_readback ? p1 : 0;
    for (unsigned i = TSLOT_TINT; i <= TSLOT_MASK; ++i) {
        if (!specs[i].needed)
            continue;
        if (!align_vk_size(p2, reqs[i].alignment, &offsets[i]) ||
            ckd_add(&p2, offsets[i], reqs[i].size))
            goto fail;
    }

    VkDeviceSize total_needed = p1 > p2 ? p1 : p2;
    bool need_alloc = total_needed > 0 &&
                      (!r->transient.memory.handle || total_needed > r->transient.memory.size ||
                       (common_bits & (UINT32_C(1) << r->transient.memory_type_index)) == 0);

    if (need_alloc) {
        uint32_t mem_type = 0;
        if (!find_memory_type_ex(r, common_bits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                                 VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                     VK_MEMORY_PROPERTY_DEVICE_COHERENT_BIT_AMD,
                                 &mem_type))
            goto fail;
        VkDeviceSize round_step = total_needed >= (2u << 20) ? (512u << 10) : max_align;
        if (round_step < max_align)
            round_step = max_align;
        VkDeviceSize alloc_size = 0;
        if (!align_vk_size(total_needed, round_step, &alloc_size))
            alloc_size = total_needed;

        /* All existing handles on all outputs must be unbound before freeing
         * the old arena BO. Recreate handles for any previously reusable slots. */
        destroy_transient_arena(r);
        for (unsigned i = 0; i < TSLOT_COUNT; ++i) {
            if (reusable[i]) {
                reusable[i] = false;
                VkMemoryRequirements check_req;
                if (!create_aliased_handle(r, &specs[i], &pending_handles[i], &check_req))
                    goto fail;
            }
        }
        VkMemoryRequirements arena_req = {
            .size = alloc_size,
            .alignment = max_align,
            .memoryTypeBits = UINT32_C(1) << mem_type,
        };
        /* Non-dedicated pure DEVICE_LOCAL allocation: verified in Mesa RADV
         * radv_device_memory.c:171-222 to preserve GFX12 PTE.DCC while allowing
         * zero-ioctl suballocation and aliasing across all transient images. */
        if (!allocate_memory_ex(r, &arena_req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                    VK_MEMORY_PROPERTY_DEVICE_COHERENT_BIT_AMD,
                                false, VK_NULL_HANDLE, &r->transient.memory))
            goto fail;
        r->transient.memory_type_index = mem_type;
    } else {
        /* Fits inside existing arena. If a reusable slot shifted offset (e.g.
         * capture appeared or disappeared), recreate its handle so it can
         * be bound at the new offset. */
        bool any_replace = false;
        for (unsigned i = 0; i < TSLOT_COUNT; ++i) {
            if (reusable[i] && slots[i]->arena_offset != offsets[i]) {
                reusable[i] = false;
                VkMemoryRequirements check_req;
                if (!create_aliased_handle(r, &specs[i], &pending_handles[i], &check_req))
                    goto fail;
            }
            if (pending_handles[i] != VK_NULL_HANDLE || (!specs[i].needed && slots[i]->handle))
                any_replace = true;
        }
        if (any_replace && o->frame_pending && !wait_all_slots(o))
            goto fail;
        for (unsigned i = 0; i < TSLOT_COUNT; ++i) {
            if (pending_handles[i] != VK_NULL_HANDLE || (!specs[i].needed && slots[i]->handle))
                destroy_image(r->device, slots[i]);
        }
    }

    for (unsigned i = 0; i < TSLOT_COUNT; ++i) {
        if (!pending_handles[i])
            continue;
        VkImage h = pending_handles[i];
        pending_handles[i] = VK_NULL_HANDLE;
        if (!bind_aliased_image(r, h, &specs[i], offsets[i], reqs[i].size, i == TSLOT_PYR,
                                slots[i]))
            goto fail;
    }

    o->transient_no_alias = no_alias_stage_readback;
    if (backdrop) {
        o->capture_plan = *frame->capture;
        o->pyramid_plan = *frame->pyramid;
    }
    if (tint) {
        o->tint_mask_plan = *frame->tint_mask_surface;
        o->tint_group_plan = *frame->tint_group_surface;
    }
    return true;
fail:
    for (unsigned i = 0; i < TSLOT_COUNT; ++i)
        if (pending_handles[i])
            vkDestroyImage(r->device, pending_handles[i], nullptr);
    return false;
}
static bool sdf_plan_metadata_valid(const struct gb_wall_vk_surface_plan *p)
{
    if (!p || p->rect[2] <= 0 || p->rect[3] <= 0 || p->texture[0] > INT32_MAX ||
        p->texture[1] > INT32_MAX || p->texture[0] != (uint32_t)p->rect[2] ||
        p->texture[1] != (uint32_t)p->rect[3] || p->extent[0] != p->texture[0] ||
        p->extent[1] != p->texture[1])
        return false;
    return true;
}
static bool reject_sdf_resource(struct gb_wall_vk_output *o)
{
    destroy_output_image(o, &o->sdf);
    o->sdf_ready = false;
    o->sdf_replan = !o->renderer->fatal;
    return false;
}
static bool ensure_sdf(struct gb_wall_vk_output *o, const struct gb_wall_vk_frame *frame)
{
    const struct gb_wall_vk_surface_plan *p = frame->sdf_surface;
    if (!sdf_plan_metadata_valid(p))
        return false;
    if (!frame->sdf_redraw)
        return o->sdf_ready && o->sdf.handle &&
               memcmp(p->rect, o->sdf_plan.rect, sizeof p->rect) == 0 &&
               o->sdf.width == p->texture[0] && o->sdf.height == p->texture[1];
    if (!frame->sdf_retain)
        return reject_sdf_resource(o);
    if (!gb_wall_vk_sdf_fits(o->extent.width, o->extent.height, p->texture))
        return reject_sdf_resource(o);
    constexpr VkImageUsageFlags usage =
        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | STAGE_READBACK_USAGE;
    if (!graphics_extent_valid(o->renderer, p->texture[0], p->texture[1]) ||
        !ensure_sized_image(o, &o->sdf, p->texture, VK_FORMAT_R16G16B16A16_SFLOAT, usage))
        return reject_sdf_resource(o);
    o->sdf_plan = *p;
    o->sdf_ready = false;
    return true;
}

static bool create_auxiliary_image(struct gb_wall_vk_renderer *r, uint32_t width, uint32_t height,
                                   struct gb_wall_vk_image *out)
{
    constexpr VkImageUsageFlags usage =
        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT;
    if (!graphics_extent_valid(r, width, height))
        return false;
    VkImageFormatProperties p;
    if (!resource_check(r,
                        vkGetPhysicalDeviceImageFormatProperties(
                            r->physical_device, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_TYPE_2D,
                            VK_IMAGE_TILING_OPTIMAL, usage, 0, &p),
                        "vkGetPhysicalDeviceImageFormatProperties(auxiliary)"))
        return false;
    VkDeviceSize bytes;
    if (width > p.maxExtent.width || height > p.maxExtent.height || p.maxExtent.depth < 1 ||
        p.maxMipLevels < 1 || p.maxArrayLayers < 1 || !(p.sampleCounts & VK_SAMPLE_COUNT_1_BIT) ||
        ckd_mul(&bytes, (VkDeviceSize)width, (VkDeviceSize)height) ||
        ckd_mul(&bytes, bytes, (VkDeviceSize)8) || bytes > p.maxResourceSize)
        return false;
    return create_image(r, width, height, VK_FORMAT_R16G16B16A16_SFLOAT, usage, out);
}

static bool ensure_auxiliary(struct gb_wall_vk_output *o, uint32_t width, uint32_t height)
{
    if (!width || !height)
        return false;
    if (o->auxiliary.handle && o->auxiliary.width >= width && o->auxiliary.height >= height)
        return true;
    uint32_t grown_width = width > o->auxiliary.width ? width : o->auxiliary.width;
    uint32_t grown_height = height > o->auxiliary.height ? height : o->auxiliary.height;
    struct gb_wall_vk_image next = {};
    if (!create_auxiliary_image(o->renderer, grown_width, grown_height, &next)) {
        if (o->renderer->fatal || (grown_width == width && grown_height == height) ||
            !create_auxiliary_image(o->renderer, width, height, &next))
            return false;
    }
    destroy_output_image(o, &o->auxiliary);
    o->auxiliary = next;
    return true;
}

static void cover_extent(uint32_t current[2], const uint32_t required[2])
{
    for (unsigned i = 0; i < 2; ++i)
        if (required[i] > current[i])
            current[i] = required[i];
}

static bool record_ramp(struct gb_wall_vk_output *o, const uint8_t *bytes)
{
    if (!bytes)
        return true;
    if (o->ramp_ready && !memcmp(o->ramp_bytes, bytes, 2048))
        return true;
    end_active_pass(o);
    if (!o->ramp.handle &&
        !create_image(o->renderer, 256, 1, VK_FORMAT_R16G16B16A16_SFLOAT,
                      VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, &o->ramp))
        return false;
    VkDeviceSize offset = stage_bytes(o, bytes, 2048, 8);
    if (offset == UINT64_MAX)
        return false;
    image_barrier(o->command_buffer, o->ramp.handle,
                  o->ramp_ready ? VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT
                                : VK_PIPELINE_STAGE_2_NONE,
                  o->ramp_ready ? VK_ACCESS_2_SHADER_SAMPLED_READ_BIT : 0,
                  VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                  o->ramp_ready ? VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkBufferImageCopy cp = {
        .bufferOffset = offset,
        .imageSubresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = 1},
        .imageExtent = {256, 1, 1}};
    vkCmdCopyBufferToImage(o->command_buffer, o->slots[o->active_slot].frame_buffer.handle,
                           o->ramp.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
    image_barrier(o->command_buffer, o->ramp.handle, VK_PIPELINE_STAGE_2_COPY_BIT,
                  VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                  VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                  VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL);
    memcpy(o->ramp_bytes, bytes, 2048);
    o->ramp_native = memcmp(bytes, native_tint_ramp, sizeof native_tint_ramp) == 0;
    return true;
}

static bool native_ramp_draw(const struct gb_wall_vk_output *o, const struct gb_wall_vk_draw *draw)
{
    return o->ramp_native &&
           (draw->pass == GB_WALL_VK_TINT_GRADIENT ||
            (draw->pass == GB_WALL_VK_TINT_COMPOSITE && !o->tint.handle)) &&
           memcmp(draw->effect + 136, native_tint_gradient, 8) == 0 &&
           memcmp(draw->effect + 148, native_tint_gradient + 12, 4) == 0;
}

static bool push_graphics_descriptors(struct gb_wall_vk_output *o,
                                      const struct gb_wall_vk_draw *draw, VkImageView source,
                                      VkImageView input_attachment, bool has_input_attachment,
                                      VkBuffer sb0, VkDeviceSize sz0, VkBuffer sb1,
                                      VkDeviceSize sz1, const void *extra_ubo,
                                      VkDeviceSize extra_size)
{
    auto r = o->renderer;
    VkDeviceSize alignment = r->properties.limits.minUniformBufferOffsetAlignment;
    VkDeviceSize gu = stage_bytes(o, draw ? draw->glass : nullptr, 272, alignment),
                 eu = stage_bytes(o, draw ? draw->effect : nullptr, 184, alignment);
    if (gu == UINT64_MAX || eu == UINT64_MAX)
        return false;
    VkDeviceSize xu = UINT64_MAX;
    if (extra_ubo && extra_size > 0) {
        xu = stage_bytes(o, extra_ubo, extra_size, alignment);
        if (xu == UINT64_MAX)
            return false;
    }
    bool nearest =
        (draw && (draw->pass == GB_WALL_VK_TINT_APPLY_MASK ||
                  draw->pass == GB_WALL_VK_TINT_COMPOSITE || draw->pass == GB_WALL_VK_REVEAL ||
                  (draw->cached_sdf &&
                   (draw->pass == GB_WALL_VK_TINT_MASK || draw->pass == GB_WALL_VK_HIGHLIGHT))));
    VkImageView fallback_view = r->dummy_black.view;
    VkImageView mask_view = draw && draw->pass == GB_WALL_VK_TINT_COMPOSITE && o->mask.handle
                                ? o->mask.view
                                : fallback_view;
    VkDescriptorBufferInfo bi[5];
    VkDescriptorImageInfo ii[6];
    VkWriteDescriptorSet writes[11];
    uint32_t count = 0;
    writes[count++] = push_desc_uniform(o, 0, &bi[0], gu, 272);
    writes[count++] = push_desc_uniform(o, 4, &bi[1], eu, 184);
    writes[count++] = push_desc_image(1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &ii[0],
                                      source ? source : fallback_view,
                                      VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL, VK_NULL_HANDLE);
    writes[count++] = push_desc_image(2, VK_DESCRIPTOR_TYPE_SAMPLER, &ii[1], VK_NULL_HANDLE,
                                      VK_IMAGE_LAYOUT_UNDEFINED,
                                      nearest ? r->nearest_sampler : r->linear_sampler);
    if (has_input_attachment)
        writes[count++] =
            push_desc_image(3, VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, &ii[2], input_attachment,
                            VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ, VK_NULL_HANDLE);
    writes[count++] = push_desc_image(5, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &ii[3],
                                      o->ramp.handle ? o->ramp.view : fallback_view,
                                      VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL, VK_NULL_HANDLE);
    writes[count++] = push_desc_image(7, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &ii[4], mask_view,
                                      VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL, VK_NULL_HANDLE);
    writes[count++] = push_desc_image(8, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &ii[5],
                                      o->sdf.handle ? o->sdf.view : fallback_view,
                                      VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL, VK_NULL_HANDLE);
    bi[2] = (VkDescriptorBufferInfo){
        .buffer = sb0 ? sb0 : r->dummy_ssbo.handle, .offset = 0, .range = sb0 ? sz0 : 64u};
    writes[count++] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                             .dstBinding = 9,
                                             .descriptorCount = 1,
                                             .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                             .pBufferInfo = &bi[2]};
    bi[3] = (VkDescriptorBufferInfo){
        .buffer = sb1 ? sb1 : r->dummy_ssbo.handle, .offset = 0, .range = sb1 ? sz1 : 64u};
    writes[count++] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                             .dstBinding = 10,
                                             .descriptorCount = 1,
                                             .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                             .pBufferInfo = &bi[3]};
    if (xu != UINT64_MAX) {
        writes[count++] = push_desc_uniform(o, 11, &bi[4], xu, extra_size);
    } else {
        bi[4] = (VkDescriptorBufferInfo){.buffer = r->dummy_ssbo.handle, .offset = 0, .range = 64u};
        writes[count++] =
            (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                   .dstBinding = 11,
                                   .descriptorCount = 1,
                                   .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                                   .pBufferInfo = &bi[4]};
    }
    vkCmdPushDescriptorSet(o->command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS,
                           r->pipeline_layout[LAYOUT_GRAPHICS], 0, count, writes);
    return true;
}

static struct glass_push graphics_push(uint32_t width, uint32_t height, int32_t x, int32_t y)
{
    float left = (float)x, top = (float)y;
    float right = (float)((double)x + width), bottom = (float)((double)y + height);
    float ix = 1.f / (right - left), iy = 1.f / (bottom - top);
    return (struct glass_push){.resolution = {ix + ix, iy * -2.f},
                               .edr = 1,
                               .projection_offset = {-((right + left) * ix), (bottom + top) * iy},
                               .origin = {x, y}};
}

/* Qualification control: define to 1 to ignore outgoing retirement, so every
 * frame restores from, and keeps, the whole outgoing image. Frames must match
 * the default build byte for byte. */
#ifndef GB_WALL_RETAIN_OUTGOING
#define GB_WALL_RETAIN_OUTGOING 0
#endif
constexpr bool RETAIN_OUTGOING = GB_WALL_RETAIN_OUTGOING != 0;

static bool rect_intersection(VkRect2D a, VkRect2D b, VkRect2D *out)
{
    int64_t x0 = a.offset.x > b.offset.x ? a.offset.x : b.offset.x;
    int64_t y0 = a.offset.y > b.offset.y ? a.offset.y : b.offset.y;
    int64_t ax = (int64_t)a.offset.x + a.extent.width, bx = (int64_t)b.offset.x + b.extent.width;
    int64_t ay = (int64_t)a.offset.y + a.extent.height, by = (int64_t)b.offset.y + b.extent.height;
    int64_t x1 = ax < bx ? ax : bx, y1 = ay < by ? ay : by;
    if (x1 <= x0 || y1 <= y0)
        return false;
    *out = (VkRect2D){{(int32_t)x0, (int32_t)y0}, {(uint32_t)(x1 - x0), (uint32_t)(y1 - y0)}};
    return true;
}

/* A rectangle lies in an open disc exactly when its four corners do. A disc
 * that is not finite contains nothing. */
static bool rect_inside_disc(VkRect2D rect, const double disc[3])
{
    const double limit = disc[2] * disc[2];
    for (unsigned corner = 0; corner < 4; ++corner) {
        double x = (double)rect.offset.x + ((corner & 1u) ? (double)rect.extent.width : 0.0);
        double y = (double)rect.offset.y + ((corner & 2u) ? (double)rect.extent.height : 0.0);
        double dx = x - disc[0], dy = y - disc[1];
        if (!(dx * dx + dy * dy < limit))
            return false;
    }
    return true;
}

/* No submission still reads the block. For each exec slot, the last frame that
 * sampled the block has left the GPU once that slot's fence was seen signalled
 * or the slot has been recorded again, which only happens after that. Each slot
 * is judged by its own fence; nothing is assumed about order between slots. */
static bool outgoing_block_idle(const struct gb_wall_vk_output *o,
                                const struct outgoing_block *block)
{
    for (unsigned s = 0; s < 2; ++s)
        if (block->used_serial[s] && o->slots[s].pending &&
            o->slots[s].serial == block->used_serial[s])
            return false;
    return true;
}

/* Decides which outgoing blocks the frame samples: those `repair` touches that
 * the frame does not retire. Released blocks among them are re-encoded first.
 * Retired blocks no submission still reads are released; the retirement is
 * this frame's only, so nothing here depends on later frames keeping it. */
static bool plan_outgoing_blocks(struct gb_wall_vk_output *o, const struct gb_wall_vk_frame *frame,
                                 VkRect2D repair)
{
    struct outgoing_source *source = &o->outgoing;
    if (!source->blocks)
        return true;
    /* Retirement presumes the reveal's source alpha is its coverage alone. That
     * holds for the opaque images the contract requires; an incoming image
     * carrying alpha would let the outgoing one show through, so it retires
     * nothing. */
    const double *disc = frame->outgoing_retired;
    const bool retiring = !RETAIN_OUTGOING && o->incoming_opaque && isfinite(disc[0]) &&
                          isfinite(disc[1]) && isfinite(disc[2]) && disc[2] > 0;
    const uint32_t count = source->columns * source->rows;
    uint32_t restore = 0;
    for (uint32_t i = 0; i < count; ++i) {
        struct outgoing_block *block = &source->blocks[i];
        VkRect2D rect = outgoing_block_rect(source, i), overlap;
        bool retired = retiring && rect_inside_disc(rect, disc);
        block->needed = !retired && rect_intersection(rect, repair, &overlap);
        if (block->needed && !block->buffer.handle)
            source->restore[restore++] = i;
        else if (retired && block->buffer.handle && source->fd >= 0 &&
                 outgoing_block_idle(o, block))
            destroy_buffer(o->renderer->device, &block->buffer);
    }
    return upload_outgoing_blocks(o->renderer, source, source->fd, source->restore, restore);
}

static void push_source_buffer(struct gb_wall_vk_output *o, VkBuffer buffer, VkDeviceSize size)
{
    VkDescriptorBufferInfo info = {.buffer = buffer, .offset = 0, .range = size};
    VkWriteDescriptorSet writes[2];
    for (uint32_t i = 0; i < 2; ++i)
        writes[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                           .dstBinding = 9u + i,
                                           .descriptorCount = 1,
                                           .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                           .pBufferInfo = &info};
    vkCmdPushDescriptorSet(o->command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS,
                           o->renderer->pipeline_layout[LAYOUT_GRAPHICS], 0, 2, writes);
}

/* Rewrites `repair` with exact source pixels: the incoming image, or the
 * outgoing image. A block-backed outgoing image is drawn one scissored block
 * at a time, only where plan_outgoing_blocks found the frame needs it; the
 * frame's reveal overwrites the rest of `repair` at full coverage. */
static bool record_wallpaper(struct gb_wall_vk_output *o, struct gb_wall_vk_present_image *present,
                             bool use_incoming, VkRect2D repair)
{
    if (!repair.extent.width || !repair.extent.height)
        return true;
    struct outgoing_source *blocks = !use_incoming && o->outgoing.blocks ? &o->outgoing : nullptr;
    const uint32_t block_count = blocks ? blocks->columns * blocks->rows : 0;
    bool partial = false;
    if (blocks) {
        uint32_t sampled = 0;
        for (uint32_t i = 0; i < block_count; ++i) {
            VkRect2D overlap;
            if (blocks->blocks[i].needed)
                ++sampled;
            else if (rect_intersection(outgoing_block_rect(blocks, i), repair, &overlap))
                partial = true;
        }
        if (!sampled)
            return true;
    }
    end_active_pass(o);
    if (o->present_needs_barrier ||
        o->present_frame_layout != VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) {
        VkPipelineStageFlags2 src_stage =
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT |
            (o->present_frame_layout == VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ
                 ? VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT
                 : 0);
        VkAccessFlags2 src_access = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
                                    (o->present_frame_layout == VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ
                                         ? VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT
                                         : 0);
        image_barrier(o->command_buffer, present->image.handle, src_stage, src_access,
                      VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                      VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT |
                          VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                      o->present_frame_layout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        o->present_frame_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        o->present_needs_barrier = false;
    }
    discard_auxiliary_contents(o);
    /* The previous contents may be dropped only when this pass writes them all. */
    bool full_area = !partial && repair.offset.x == 0 && repair.offset.y == 0 &&
                     repair.extent.width == o->extent.width &&
                     repair.extent.height == o->extent.height;
    begin_render_area(o->command_buffer, present->image.view,
                      VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, o->auxiliary.view,
                      (VkRect2D){{0, 0}, o->extent},
                      full_area ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_LOAD,
                      false, AUXILIARY_DISCARD);
    o->active_pass = (struct gb_wall_vk_active_pass){
        .image = present->image.handle,
        .view = present->image.view,
        .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        .width = o->extent.width,
        .height = o->extent.height,
        .offscreen = false,
    };
    auto cmd = o->command_buffer;
    VkPipelineLayout layout = o->renderer->pipeline_layout[LAYOUT_GRAPHICS];
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, o->renderer->pipelines[PIPE_WALLPAPER]);
    struct gb_wall_vk_vertex v[4];
    const float p[] = {0, 0, (float)o->extent.width, (float)o->extent.height}, uv[] = {0, 0, 1, 1};
    quad_vertices(v, p, uv);
    const uint32_t indices[] = {0, 1, 2, 0, 2, 3};
    struct glass_push push = graphics_push(o->extent.width, o->extent.height, 0, 0);
    if (!blocks) {
        VkImageView src_view = VK_NULL_HANDLE;
        VkBuffer sb0 = VK_NULL_HANDLE, sb1 = VK_NULL_HANDLE;
        VkDeviceSize sz0 = 0, sz1 = 0;
        uint32_t meta[4] = {};
        get_source_binding(o, use_incoming, &src_view, &sb0, &sz0, &sb1, &sz1, meta);
        if (!push_graphics_descriptors(o, nullptr, src_view, present->image.view, false, sb0, sz0,
                                       sb1, sz1, nullptr, 0)) {
            end_active_pass(o);
            return false;
        }
        set_viewport(cmd, o->extent.width, o->extent.height, repair);
        memcpy(push.src_meta, meta, sizeof meta);
        return issue_geometry(o, layout, v, 4, indices, 6, &push, sizeof push);
    }

    /* One full-output quad and one descriptor set for the pass; each block only
     * swaps the source buffer, the scissor and its origin. */
    struct gb_wall_vk_exec_slot *slot = &o->slots[o->active_slot];
    VkDeviceSize vo = stage_bytes(o, v, sizeof v, 4),
                 io = stage_bytes(o, indices, sizeof indices, 4);
    bool bound = false;
    for (uint32_t i = 0; i < block_count && vo != UINT64_MAX && io != UINT64_MAX; ++i) {
        struct outgoing_block *block = &blocks->blocks[i];
        VkRect2D rect = outgoing_block_rect(blocks, i), scissor;
        if (!block->needed || !rect_intersection(rect, repair, &scissor))
            continue;
        if (!bound) {
            if (!push_graphics_descriptors(o, nullptr, VK_NULL_HANDLE, present->image.view, false,
                                           block->buffer.handle, block->buffer.capacity,
                                           block->buffer.handle, block->buffer.capacity, nullptr,
                                           0))
                break;
            vkCmdBindVertexBuffers(cmd, 0, 1, &slot->frame_buffer.handle, &vo);
            vkCmdBindIndexBuffer(cmd, slot->frame_buffer.handle, io, VK_INDEX_TYPE_UINT32);
            set_viewport(cmd, o->extent.width, o->extent.height, scissor);
            bound = true;
        } else {
            push_source_buffer(o, block->buffer.handle, block->buffer.capacity);
            vkCmdSetScissor(cmd, 0, 1, &scissor);
        }
        push.origin[0] = rect.offset.x;
        push.origin[1] = rect.offset.y;
        push.src_meta[0] = 1u;
        push.src_meta[1] = rect.extent.width;
        push.src_meta[2] = rect.extent.height;
        push.src_meta[3] = block->tiles_x;
        vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                           0, sizeof push, &push);
        vkCmdDrawIndexed(cmd, 6, 1, 0, 0, 0);
        block->used_serial[o->active_slot] = slot->serial;
    }
    if (!bound) {
        end_active_pass(o);
        return false;
    }
    return true;
}

static bool record_draw(struct gb_wall_vk_output *o, struct gb_wall_vk_present_image *present,
                        const struct gb_wall_vk_draw *draw, float material_opacity,
                        bool clear_target)
{
    auto r = o->renderer;
    auto cmd = o->command_buffer;
    bool tint = draw->pass == GB_WALL_VK_TINT_GRADIENT;
    bool mask = draw->pass == GB_WALL_VK_TINT_MASK;
    bool apply_mask = draw->pass == GB_WALL_VK_TINT_APPLY_MASK;
    bool sdf = draw->pass == GB_WALL_VK_SDF_CACHE;

    const struct gb_wall_vk_surface_plan *plan = sdf                    ? &o->sdf_plan
                                                 : mask                 ? &o->tint_mask_plan
                                                 : (tint || apply_mask) ? &o->tint_group_plan
                                                                        : nullptr;
    unsigned pipeline = draw->pass;
    if (draw->cached_sdf) {
        switch (draw->pass) {
        case GB_WALL_VK_GLASS_REGULAR:
            pipeline = PIPE_REGULAR_CACHED;
            break;
        case GB_WALL_VK_GLASS_CLEAR:
            pipeline = PIPE_CLEAR_CACHED;
            break;
        case GB_WALL_VK_TINT_MASK:
            pipeline = PIPE_MASK_CACHED;
            break;
        case GB_WALL_VK_HIGHLIGHT:
            pipeline = PIPE_HIGHLIGHT_CACHED;
            break;
        case GB_WALL_VK_TINT_COMPOSITE:
            pipeline = GB_WALL_VK_TINT_COMPOSITE;
            break;
        default:
            return false;
        }
    }
    bool uses_hardware_blend = (o->draw_pipelines == r->pipelines) == r->hardware_source_over;
    bool software_blend = !uses_hardware_blend && plain_source_over_pipeline(pipeline);
    bool reads_subpass = draw->pass == GB_WALL_VK_FACE || draw->pass == GB_WALL_VK_HIGHLIGHT ||
                         draw->pass == GB_WALL_VK_TINT_COMPOSITE ||
                         (apply_mask && draw->shape_mode != 0) || software_blend;

    VkImageView source = VK_NULL_HANDLE;
    VkBuffer sb0 = VK_NULL_HANDLE, sb1 = VK_NULL_HANDLE;
    VkDeviceSize sz0 = 0, sz1 = 0;
    uint32_t meta[4] = {};
    get_source_binding(o, true, &source, &sb0, &sz0, &sb1, &sz1, meta);
    bool glass = draw->pass == GB_WALL_VK_GLASS_REGULAR || draw->pass == GB_WALL_VK_GLASS_CLEAR;
    if (glass)
        source = o->pyramid.handle ? o->pyramid.view
                                   : (o->capture.handle ? o->capture.view : r->dummy_black.view);
    if (apply_mask)
        source = o->mask.view;
    if (draw->pass == GB_WALL_VK_TINT_COMPOSITE && o->tint.handle)
        source = o->tint.view;

    struct gb_wall_vk_image *target_obj = sdf                    ? &o->sdf
                                          : (tint || apply_mask) ? &o->tint
                                          : mask                 ? &o->mask
                                                                 : &present->image;
    VkImageLayout target_layout = (target_obj == &present->image)
                                      ? VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ
                                      : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    uint32_t width = plan ? plan->texture[0] : o->extent.width;
    uint32_t height = plan ? plan->texture[1] : o->extent.height;
    uint32_t pass_width = plan ? plan->extent[0] : width;
    uint32_t pass_height = plan ? plan->extent[1] : height;
    int32_t origin_x = plan ? plan->rect[0] : 0, origin_y = plan ? plan->rect[1] : 0;
    bool clear = (tint || mask || sdf) && clear_target;

    if ((tint || mask) && !o->tint_alias_synced) {
        end_active_pass(o);
        transient_aliasing_barrier(cmd);
        o->tint_alias_synced = true;
    }

    int64_t x0 = (int64_t)draw->scissor[0] - origin_x;
    int64_t y0 = (int64_t)draw->scissor[1] - origin_y;
    int64_t x1 = x0 + draw->scissor[2], y1 = y0 + draw->scissor[3];
    if (x0 < 0)
        x0 = 0;
    if (y0 < 0)
        y0 = 0;
    uint32_t clip_width = plan ? (uint32_t)plan->rect[2] : width;
    uint32_t clip_height = plan ? (uint32_t)plan->rect[3] : height;
    if (x1 > clip_width)
        x1 = clip_width;
    if (y1 > clip_height)
        y1 = clip_height;

    ensure_active_pass(o, target_obj->handle, target_obj->view, target_layout, pass_width,
                       pass_height, clear, plan != nullptr,
                       target_layout == VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ);

    if (x1 <= x0 || y1 <= y0)
        return true;

    if (reads_subpass)
        local_read_image_barrier(cmd, target_obj->handle, target_layout);

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, o->draw_pipelines[pipeline]);
    const void *extra_ubo = nullptr;
    VkDeviceSize extra_size = 0;
    if (draw->pass == GB_WALL_VK_TINT_COMPOSITE && !o->tint.handle) {
        extra_ubo = draw->glass;
        extra_size = 256;
    }
    if (!push_graphics_descriptors(o, draw, source, target_obj->view,
                                   target_layout == VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ, sb0, sz0,
                                   sb1, sz1, extra_ubo, extra_size))
        return false;

    VkRect2D scissor = {{(int32_t)x0, (int32_t)y0}, {(uint32_t)(x1 - x0), (uint32_t)(y1 - y0)}};
    if (!plan)
        o->frame_effects = cover(o->frame_effects, scissor);
    uint32_t vp_w = width, vp_h = height;
    int32_t vp_x = origin_x, vp_y = origin_y;
    bool use_subvp = false;
    if (!plan && draw->pass == GB_WALL_VK_TINT_COMPOSITE && !o->tint.handle) {
        int32_t mx[2];
        uint32_t mt[2];
        memcpy(mx, draw->glass, 8);
        memcpy(mt, draw->glass + 32, 8);
        if (mt[0] > 0 && mt[1] > 0 && mt[0] <= r->properties.limits.maxViewportDimensions[0] &&
            mt[1] <= r->properties.limits.maxViewportDimensions[1]) {
            vp_x = mx[0];
            vp_y = mx[1];
            vp_w = mt[0];
            vp_h = mt[1];
            use_subvp = true;
        }
    }
    if (use_subvp) {
        VkViewport vp = {
            (float)vp_x, (float)(vp_y + (int32_t)vp_h), (float)vp_w, -(float)vp_h, 0, 1};
        vkCmdSetViewport(cmd, 0, 1, &vp);
        vkCmdSetScissor(cmd, 0, 1, &scissor);
    } else {
        set_viewport(cmd, width, height, scissor);
    }
    struct glass_push push = graphics_push(vp_w, vp_h, vp_x, vp_y);
    if (!plan) {
        if (glass && !o->pyramid.handle && o->capture.handle) {
            /* Fractional clips resolve from the last real texel, before
             * the edge-replication band and aligned texture padding. */
            const struct wm_capture_plan *capture = &o->capture_plan;
            for (unsigned i = 0; i < 2; ++i) {
                float inv = 1.f / (float)capture->texture[i];
                push.aux_params[i] = .5f * inv;
                push.aux_params[2 + i] = ((float)capture->surface[2 + i] - .5f) * inv;
            }
        } else if (draw->pass == GB_WALL_VK_TINT_COMPOSITE) {
            push.origin[0] = o->tint_group_plan.rect[0];
            push.origin[1] = o->tint_group_plan.rect[1];
        }
    }
    push.edr = draw->edr_scale;
    push.mode = draw->shape_mode;
    push.material_opacity = material_opacity;
    push.native_ramp = native_ramp_draw(o, draw);
    memcpy(push.src_meta, meta, sizeof meta);
    return issue_geometry(o, r->pipeline_layout[LAYOUT_GRAPHICS], draw->vertices,
                          draw->vertex_count, draw->indices, draw->index_count, &push, sizeof push);
}

static int retry_ioctl(int fd, unsigned long operation, void *argument)
{
    int rc;
    do {
        rc = ioctl(fd, operation, argument);
    } while (rc < 0 && errno == EINTR);
    return rc;
}

/* The CPU capture builder in the bar worker consumes encoded RGBA8. Export
 * linear storage, never the compositor-owned (possibly tiled) scanout image.
 * Requiring cached, coherent memory avoids turning the bar's repeated taps
 * into reads from a write-combined PCIe mapping. */
static bool export_backdrop(struct gb_wall_vk_renderer *r, struct backdrop_slot *slot,
                            VkDeviceSize bytes)
{
    constexpr VkExternalMemoryHandleTypeFlagBits type =
        VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    VkPhysicalDeviceExternalBufferInfo query = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO,
        .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
        .handleType = type};
    VkExternalBufferProperties props = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES};
    vkGetPhysicalDeviceExternalBufferProperties(r->physical_device, &query, &props);
    if (!(props.externalMemoryProperties.externalMemoryFeatures &
          VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT))
        return false;
    VkExternalMemoryBufferCreateInfo external = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, .handleTypes = type};
    VkBufferCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                             .pNext = &external,
                             .size = bytes,
                             .usage = query.usage,
                             .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    struct gb_wall_vk_buffer buf = {.capacity = bytes};
    if (!resource_check(r, vkCreateBuffer(r->device, &ci, nullptr, &buf.handle),
                        "vkCreateBuffer(bar)"))
        return false;
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(r->device, buf.handle, &req);
    uint32_t index;
    if (!find_memory_type_ex(r, req.memoryTypeBits,
                             VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                 VK_MEMORY_PROPERTY_HOST_CACHED_BIT |
                                 VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                             0, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &index))
        goto fail;
    VkExportMemoryAllocateInfo export = {.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO,
                                         .handleTypes = type};
    VkMemoryDedicatedAllocateInfo dedicated = {.sType =
                                                   VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
                                               .pNext = &export,
                                               .buffer = buf.handle};
    VkMemoryAllocateInfo alloc = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                  .pNext = &dedicated,
                                  .allocationSize = req.size,
                                  .memoryTypeIndex = index};
    buf.memory.size = req.size;
    buf.memory.properties = r->memory_properties.memoryTypes[index].propertyFlags;
    if (!resource_check(r, vkAllocateMemory(r->device, &alloc, nullptr, &buf.memory.handle),
                        "vkAllocateMemory(bar)") ||
        !track_memory(r, &buf.memory) ||
        !resource_check(r, vkBindBufferMemory(r->device, buf.handle, buf.memory.handle, 0),
                        "vkBindBufferMemory(bar)"))
        goto fail;
    VkMemoryGetFdInfoKHR info = {.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR,
                                 .memory = buf.memory.handle,
                                 .handleType = type};
    int fd = -1;
    if (!resource_check(r, r->get_memory_fd(r->device, &info, &fd), "vkGetMemoryFdKHR(bar)"))
        goto fail;
    void *probe = mmap(nullptr, bytes, PROT_READ, MAP_SHARED, fd, 0);
    if (probe == MAP_FAILED) {
        close(fd);
        goto fail;
    }
    (void)munmap(probe, bytes);
    *slot = (struct backdrop_slot){.buffer = buf, .fd = fd};
    return true;
fail:
    destroy_buffer(r->device, &buf);
    return false;
}

static bool prepare_backdrop(struct gb_wall_vk_output *o, struct backdrop_slot *slot, size_t bytes,
                             bool sampled)
{
    struct gb_wall_vk_renderer *r = o->renderer;
    if (slot->buffer.capacity >= bytes && (sampled || slot->staging))
        return true;
    if (slot->buffer.handle) {
        for (unsigned i = 0; i < 2; ++i) {
            struct gb_wall_vk_exec_slot *writer = &o->slots[i];
            if (writer->pending && writer->written_crop == slot->buffer.handle &&
                !wait_submission(r, writer->fence, &writer->pending))
                return false;
        }
        destroy_backdrop_slot(r->device, slot);
    }
    if (sampled && o->dmabuf_mode && export_backdrop(r, slot, bytes))
        return true;
    if (r->fatal)
        return false;
    /* Transfer-only modifiers and devices without CPU-readable exported
     * storage still use the identical final image, through a local buffer. */
    int fd = memfd_create("gaybar-wallpaper-crop", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (fd < 0)
        return false;
    if (ftruncate(fd, (off_t)bytes) ||
        fcntl(fd, F_ADD_SEALS, F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL) < 0) {
        close(fd);
        return false;
    }
    void *map = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED ||
        !ensure_buffer(r, &slot->buffer, bytes,
                       VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT)) {
        if (map != MAP_FAILED)
            (void)munmap(map, bytes);
        close(fd);
        return false;
    }
    slot->fd = fd;
    slot->staging = map;
    return true;
}

static void pack_backdrop(struct gb_wall_vk_output *o, VkImageView view, VkBuffer buffer,
                          struct wm_backdrop_rect rect)
{
    auto r = o->renderer;
    auto cmd = o->command_buffer;
    auto layout = r->pipeline_layout[LAYOUT_COMPUTE];
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, r->compute_pipelines[3]);
    uint32_t w = rect.x1 - rect.x0;
    VkDeviceSize stride = (VkDeviceSize)w * 4;
    const VkPhysicalDeviceLimits *limits = &r->properties.limits;
    VkDeviceSize alignment = limits->minStorageBufferOffsetAlignment;
    /* Whole rows in the common case. Split both axes at the device's
     * dispatch and storage descriptor limits without changing the pitch. */
    VkDeviceSize max_x = (VkDeviceSize)limits->maxComputeWorkGroupCount[0] * 16u;
    VkDeviceSize max_y = (VkDeviceSize)limits->maxComputeWorkGroupCount[1] * 8u;
    VkDeviceSize limit = limits->maxStorageBufferRange;
    for (uint32_t y = rect.y0; y < rect.y1;) {
        VkDeviceSize row = stride * (y - rect.y0);
        VkDeviceSize capacity = (limit - row % alignment) / stride;
        uint32_t rows = rect.y1 - y;
        if (rows > capacity)
            rows = capacity ? (uint32_t)capacity : 1u;
        if (rows > max_y)
            rows = (uint32_t)max_y;
        for (uint32_t x = rect.x0; x < rect.x1;) {
            VkDeviceSize start = row + (VkDeviceSize)(x - rect.x0) * 4u, lead = start % alignment;
            VkDeviceSize available = (limit - lead - stride * (rows - 1u)) / 4u;
            uint32_t cols = rect.x1 - x;
            if (cols > available)
                cols = (uint32_t)available;
            if (cols > max_x)
                cols = (uint32_t)max_x;
            VkDescriptorImageInfo ii;
            VkDescriptorBufferInfo bi = {buffer, start - lead,
                                         lead + stride * (rows - 1u) + (VkDeviceSize)cols * 4u};
            VkWriteDescriptorSet writes[] = {
                push_desc_image(16, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &ii, view,
                                VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL, VK_NULL_HANDLE),
                {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 .dstBinding = 35,
                 .descriptorCount = 1,
                 .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                 .pBufferInfo = &bi}};
            vkCmdPushDescriptorSet(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 2, writes);
            uint32_t args[] = {x, y, cols, rows, (uint32_t)(lead / 4), w};
            vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof args, args);
            vkCmdDispatch(cmd, (cols + 15u) / 16u, (rows + 7u) / 8u, 1);
            x += cols;
        }
        y += rows;
    }
}

static void publish_backdrop_copy(struct backdrop_slot *slot, size_t bytes, bool sampled)
{
    const uint32_t *restrict src = slot->buffer.memory.mapped;
    uint32_t *restrict dst = slot->staging;
    if (sampled) {
        memcpy(dst, src, bytes);
        return;
    }
    for (size_t i = 0; i < bytes / 4u; ++i) {
        uint32_t v = src[i];
        dst[i] = (v & 0xff00ff00u) | ((v & 0xffu) << 16) | ((v >> 16) & 0xffu);
    }
}

/* Export the submission once. Explicit-sync presentation uses its timeline
 * as usual. Its independent CPU reader and any implicit-sync presentation
 * image carry the same write fence in their respective reservation objects. */
static bool publish_frame_fence(struct gb_wall_vk_output *o, struct gb_wall_vk_exec_slot *slot,
                                int present_fd, int crop_fd)
{
    auto r = o->renderer;
    VkSemaphoreGetFdInfoKHR info = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR,
                                    .semaphore = o->render_semaphore,
                                    .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT};
    struct dma_buf_import_sync_file in = {.flags = DMA_BUF_SYNC_WRITE, .fd = -1};
    if (!vk_check(r->get_semaphore_fd(r->device, &info, &in.fd),
                  "vkGetSemaphoreFdKHR(render done)"))
        return false;
    if (in.fd < 0)
        return true;
    bool ok = present_fd < 0 || !retry_ioctl(present_fd, DMA_BUF_IOCTL_IMPORT_SYNC_FILE, &in);
    if (!ok)
        perror("DMA_BUF_IOCTL_IMPORT_SYNC_FILE");
    /* Some drivers can export the mapping but not import a sync file.
     * In that case finish the write locally before passing the descriptor. */
    if (ok && crop_fd >= 0 && retry_ioctl(crop_fd, DMA_BUF_IOCTL_IMPORT_SYNC_FILE, &in))
        ok = wait_submission(r, slot->fence, &slot->pending);
    close(in.fd);
    return ok;
}

static bool submit_frame(struct gb_wall_vk_output *o, struct gb_wall_vk_present_image *present,
                         struct gb_wall_vk_exec_slot *slot, int crop_fd)
{
    auto r = o->renderer;
    if (slot->pending ||
        !vk_check(vkEndCommandBuffer(slot->command_buffer), "vkEndCommandBuffer(frame)"))
        return false;
    if (o->dmabuf_mode && o->explicit_sync && present->acquire_sem && present->release_sem) {
        if (!vk_check(vkResetFences(r->device, 1, &slot->fence),
                      "vkResetFences(frame before submit)"))
            return false;
        uint64_t wait_point = present->point;
        uint64_t signal_point = wait_point + 1;
        VkCommandBufferSubmitInfo cmd = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
            .commandBuffer = slot->command_buffer,
        };
        VkSemaphoreSubmitInfo wait = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
            .semaphore = present->release_sem,
            .value = wait_point,
            .stageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT |
                         VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
        };
        VkSemaphoreSubmitInfo signals[] = {{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
                                            .semaphore = present->acquire_sem,
                                            .value = signal_point,
                                            .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT},
                                           {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
                                            .semaphore = o->render_semaphore,
                                            .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT}};
        VkSubmitInfo2 si = {
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
            .waitSemaphoreInfoCount = wait_point > 0 ? 1u : 0u,
            .pWaitSemaphoreInfos = &wait,
            .commandBufferInfoCount = 1u,
            .pCommandBufferInfos = &cmd,
            .signalSemaphoreInfoCount = crop_fd >= 0 ? 2u : 1u,
            .pSignalSemaphoreInfos = signals,
        };
        if (!vk_check(vkQueueSubmit2(r->queue, 1, &si, slot->fence),
                      "vkQueueSubmit2(frame syncobj)"))
            return false;
        slot->pending = true;
        o->frame_pending = true;
        if (present->event_fd >= 0 && r->drm_fd >= 0) {
            int r1, r2;
            do {
                r1 = drmSyncobjEventfd(r->drm_fd, present->acquire_syncobj, signal_point,
                                       present->event_fd, 0);
            } while (r1 < 0 && errno == EINTR);
            do {
                r2 = drmSyncobjEventfd(r->drm_fd, present->release_syncobj, signal_point,
                                       present->event_fd, 0);
            } while (r2 < 0 && errno == EINTR);
            if (r1 != 0 || r2 != 0)
                return false;
        }
        present->point = signal_point;
        return crop_fd < 0 || publish_frame_fence(o, slot, -1, crop_fd);
    }
    bool wait_acquire = false;
    if (o->dmabuf_mode) {
        struct dma_buf_export_sync_file ex = {.flags = DMA_BUF_SYNC_WRITE, .fd = -1};
        if (retry_ioctl(present->dmabuf_fd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &ex) < 0) {
            perror("DMA_BUF_IOCTL_EXPORT_SYNC_FILE");
            return false;
        }
        if (ex.fd >= 0) {
            VkImportSemaphoreFdInfoKHR in = {
                .sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR,
                .semaphore = o->acquire_semaphore,
                .flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT,
                .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
                .fd = ex.fd};
            if (!vk_check(r->import_semaphore_fd(r->device, &in),
                          "vkImportSemaphoreFdKHR(acquire)")) {
                close(ex.fd);
                return false;
            }
            wait_acquire = true;
        }
    }
    if (!vk_check(vkResetFences(r->device, 1, &slot->fence), "vkResetFences(frame before submit)"))
        return false;
    VkCommandBufferSubmitInfo cmd = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
                                     .commandBuffer = slot->command_buffer};
    VkSemaphoreSubmitInfo wait = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
                                  .semaphore = o->acquire_semaphore,
                                  .stageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT |
                                               VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT};
    VkSemaphoreSubmitInfo signal = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
                                    .semaphore = o->render_semaphore,
                                    .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT};
    VkSubmitInfo2 si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
                        .waitSemaphoreInfoCount = wait_acquire ? 1u : 0u,
                        .pWaitSemaphoreInfos = &wait,
                        .commandBufferInfoCount = 1,
                        .pCommandBufferInfos = &cmd,
                        .signalSemaphoreInfoCount = o->dmabuf_mode ? 1u : 0u,
                        .pSignalSemaphoreInfos = &signal};
    if (!vk_check(vkQueueSubmit2(r->queue, 1, &si, slot->fence), "vkQueueSubmit2(frame)"))
        return false;
    slot->pending = true;
    o->frame_pending = true;
    if (o->dmabuf_mode) {
        if (!publish_frame_fence(o, slot, present->dmabuf_fd, crop_fd))
            return false;
        ++present->point;
    }
    return true;
}

static bool frame_resources(struct gb_wall_vk_output *o, const struct gb_wall_vk_frame *frame,
                            VkDeviceSize readback_size, bool no_alias_stage_readback)
{
    if (frame->draw_count > 4096 || (frame->draw_count && !frame->draws))
        return false;
    VkDeviceSize alignment = o->renderer->properties.limits.minUniformBufferOffsetAlignment;
    VkDeviceSize bytes = (frame->draw_count + 8) * (alignment * 3 + 768) + 16384;
    bool backdrop = false, tint = false, tint_mask = false, sdf = false, sdf_draw = false;
    for (size_t i = 0; i < frame->draw_count; i++) {
        auto d = &frame->draws[i];
        if (d->cached_sdf && d->pass != GB_WALL_VK_GLASS_REGULAR &&
            d->pass != GB_WALL_VK_GLASS_CLEAR && d->pass != GB_WALL_VK_TINT_MASK &&
            d->pass != GB_WALL_VK_HIGHLIGHT && d->pass != GB_WALL_VK_TINT_COMPOSITE)
            return false;
        VkDeviceSize vb, ib;
        if (d->pass >= GB_WALL_VK_PASS_COUNT || !isfinite(d->edr_scale) || d->edr_scale <= 0 ||
            !d->vertices || !d->indices || !d->vertex_count || !d->index_count ||
            d->vertex_count > UINT32_MAX || d->index_count > UINT32_MAX || d->index_count % 3 ||
            d->scissor[2] < 0 || d->scissor[3] < 0 ||
            ckd_mul(&vb, (VkDeviceSize)d->vertex_count, (VkDeviceSize)sizeof *d->vertices) ||
            ckd_mul(&ib, (VkDeviceSize)d->index_count, (VkDeviceSize)sizeof *d->indices) ||
            ckd_add(&bytes, bytes, vb) || ckd_add(&bytes, bytes, ib))
            return false;
        for (size_t v = 0; v < d->vertex_count; v++)
            for (unsigned a = 0; a < 2; a++)
                if (!isfinite(d->vertices[v].position[a]) || !isfinite(d->vertices[v].local[a]) ||
                    !isfinite(d->vertices[v].source_uv[a]))
                    return false;
        for (size_t j = 0; j < d->index_count; j++)
            if (d->indices[j] >= d->vertex_count)
                return false;
        backdrop |= d->pass == GB_WALL_VK_GLASS_REGULAR || d->pass == GB_WALL_VK_GLASS_CLEAR;
        sdf |= d->cached_sdf || d->pass == GB_WALL_VK_SDF_CACHE;
        sdf_draw |= d->pass == GB_WALL_VK_SDF_CACHE;
        tint_mask |= d->pass == GB_WALL_VK_TINT_MASK;
        tint |= d->pass == GB_WALL_VK_TINT_MASK || d->pass == GB_WALL_VK_TINT_GRADIENT ||
                d->pass == GB_WALL_VK_TINT_APPLY_MASK ||
                (d->pass == GB_WALL_VK_TINT_COMPOSITE && frame->tint_group_surface != nullptr);
    }
    if (sdf && (sdf_draw != frame->sdf_redraw || !sdf_plan_metadata_valid(frame->sdf_surface)))
        return false;
    if (sdf && !ensure_sdf(o, frame))
        return false;
    if (!sdf && !o->sdf_ready)
        destroy_output_image(o, &o->sdf);
    if (!ensure_frame_transient_images(o, frame, backdrop, tint, tint_mask,
                                       no_alias_stage_readback))
        return false;
    if (backdrop && !ensure_scene_copy(o))
        return false;
    uint32_t required[2] = {o->extent.width, o->extent.height};
    if (backdrop && o->capture.handle)
        cover_extent(required, o->capture_plan.texture);
    if (tint && o->tint.handle) {
        if (tint_mask && o->mask.handle)
            cover_extent(required, o->tint_mask_plan.texture);
        cover_extent(required, o->tint_group_plan.texture);
    }
    if (RETAIN_DISCARD_ATTACHMENT && !ensure_auxiliary(o, required[0], required[1]))
        return false;
    if (RETAIN_DISCARD_ATTACHMENT && sdf_draw) {
        cover_extent(required, o->sdf_plan.texture);
        if (!ensure_auxiliary(o, required[0], required[1]))
            return reject_sdf_resource(o);
    }
    struct gb_wall_vk_exec_slot *slot = &o->slots[o->active_slot];
    if (!ensure_buffer(o->renderer, &slot->frame_buffer, bytes,
                       VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                           VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT))
        return false;
    if (readback_size) {
        if (o->frame_pending && o->readback_buffer.capacity < readback_size && !wait_all_slots(o))
            return false;
        if (!ensure_buffer(o->renderer, &o->readback_buffer, readback_size,
                           VK_BUFFER_USAGE_TRANSFER_DST_BIT))
            return false;
    }
    slot->cursor = 0;
    return true;
}

#if defined(GB_WALL_STAGE_READBACK)
static bool record_stage_readback(struct gb_wall_vk_output *o, struct gb_wall_vk_image *image,
                                  VkDeviceSize offset)
{
    if (!image->handle)
        return false;
    mip_barrier(o->command_buffer, image, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                VK_ACCESS_2_MEMORY_WRITE_BIT | VK_ACCESS_2_MEMORY_READ_BIT,
                VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
                VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy copies[32] = {};
    uint32_t levels = image->mip_count ? image->mip_count : 1;
    for (uint32_t i = 0; i < levels; ++i) {
        uint32_t w = image->width >> i, h = image->height >> i;
        if (!w)
            w = 1;
        if (!h)
            h = 1;
        copies[i] =
            (VkBufferImageCopy){.bufferOffset = offset,
                                .imageSubresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                                                     .mipLevel = i,
                                                     .layerCount = 1},
                                .imageExtent = {w, h, 1}};
        uint32_t pixel_bytes = image->format == VK_FORMAT_R16G16B16A16_SFLOAT ? 8u : 4u;
        offset += (VkDeviceSize)w * h * pixel_bytes;
    }
    vkCmdCopyImageToBuffer(o->command_buffer, image->handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           o->readback_buffer.handle, levels, copies);
    mip_barrier(o->command_buffer, image, VK_PIPELINE_STAGE_2_COPY_BIT,
                VK_ACCESS_2_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL);
    return true;
}
#endif

static bool poll_retired_slots(struct gb_wall_vk_output *o)
{
    auto r = o->renderer;
    for (unsigned i = 0; i < 2; ++i) {
        unsigned s = (o->next_slot + i) & 1u;
        struct gb_wall_vk_exec_slot *slot = &o->slots[s];
        if (slot->pending) {
            VkResult status = vkGetFenceStatus(r->device, slot->fence);
            if (status == VK_SUCCESS)
                slot->pending = false;
            else if (status != VK_NOT_READY) {
                (void)vk_check(status, "vkGetFenceStatus(frame)");
                r->fatal = true;
                return false;
            }
        }
        if (!slot->pending && !collect_slot_timing(o, slot)) {
            r->fatal = true;
            return false;
        }
    }
    o->frame_pending = o->slots[0].pending || o->slots[1].pending;
    return true;
}

static enum gb_wall_vk_frame_status output_render_inner(struct gb_wall_vk_output *o,
                                                        bool explicit_slot, uint32_t chosen_slot,
                                                        const struct gb_wall_vk_frame *frame,
                                                        struct gb_wall_vk_slot_render *slot_out)
{
    if (slot_out)
        *slot_out = (struct gb_wall_vk_slot_render){};
    if (!o || !frame || o->renderer->fatal || !output_has_incoming(o) ||
        (!frame->plain_incoming && !output_has_current(o)) || !isfinite(frame->material_opacity) ||
        (o->dmabuf_mode != explicit_slot))
        return GB_WALL_VK_FRAME_FATAL;
    auto r = o->renderer;
    struct gb_wall_vk_backdrop *crop = frame->backdrop;
    if (crop) {
        crop->fd = -1;
        crop->dmabuf = false;
        struct wm_backdrop_rect full_image = {0, 0, o->extent.width, o->extent.height};
        if (crop->slot >= GB_WALL_BACKDROP_SLOTS || frame->plain_incoming ||
            !wm_backdrop_contains(full_image, crop->rect))
            return GB_WALL_VK_FRAME_FATAL;
    }
    if (gb_wall_vk_renderer_validation_errors(r)) {
        r->fatal = true;
        return GB_WALL_VK_FRAME_FATAL;
    }
    if (!poll_retired_slots(o))
        return GB_WALL_VK_FRAME_FATAL;

    uint32_t slot_idx = o->next_slot & 1u;
    if (o->slots[slot_idx].pending) {
        slot_idx ^= 1u;
        if (o->slots[slot_idx].pending)
            return GB_WALL_VK_FRAME_RETRY;
    }

    VkDeviceSize rb = 0;
    if (frame->composition_readback) {
        if (!o->composition_readback_enabled ||
            ckd_mul(&rb, (VkDeviceSize)o->extent.width, (VkDeviceSize)o->extent.height) ||
            ckd_mul(&rb, rb, (VkDeviceSize)4) || frame->composition_readback_size != rb)
            return GB_WALL_VK_FRAME_FATAL;
    }
    VkDeviceSize composition_bytes = rb;
#if defined(GB_WALL_STAGE_READBACK)
    VkDeviceSize capture_offset = rb, pyramid_offset = rb, sdf_offset = rb;
    if (frame->capture_readback) {
        if (!frame->capture || frame->plain_incoming || !align_vk_size(rb, 8u, &capture_offset))
            return GB_WALL_VK_FRAME_FATAL;
        VkDeviceSize bytes;
        if (ckd_mul(&bytes, (VkDeviceSize)frame->capture->texture[0],
                    (VkDeviceSize)frame->capture->texture[1]) ||
            ckd_mul(&bytes, bytes, (VkDeviceSize)8) ||
            (bytes != frame->capture_readback_size && bytes / 2 != frame->capture_readback_size) ||
            ckd_add(&rb, capture_offset, bytes))
            return GB_WALL_VK_FRAME_FATAL;
    }
    pyramid_offset = rb;
    if (frame->pyramid_readback) {
        if (!frame->pyramid || !frame->pyramid->mip_count || frame->pyramid->mip_count > 32 ||
            frame->plain_incoming)
            return GB_WALL_VK_FRAME_FATAL;
        VkDeviceSize total = 0;
        for (uint32_t i = 0; i < frame->pyramid->mip_count; ++i) {
            uint32_t w = frame->pyramid->texture[0] >> i, h = frame->pyramid->texture[1] >> i;
            if (!w)
                w = 1;
            if (!h)
                h = 1;
            VkDeviceSize bytes;
            if (ckd_mul(&bytes, (VkDeviceSize)w, (VkDeviceSize)h) ||
                ckd_mul(&bytes, bytes, (VkDeviceSize)4) || ckd_add(&total, total, bytes))
                return GB_WALL_VK_FRAME_FATAL;
        }
        if (total != frame->pyramid_readback_size || ckd_add(&rb, rb, total))
            return GB_WALL_VK_FRAME_FATAL;
    }
    if (frame->sdf_readback) {
        if (!frame->sdf_surface || frame->plain_incoming || ckd_add(&rb, rb, (VkDeviceSize)7))
            return GB_WALL_VK_FRAME_FATAL;
        rb &= ~(VkDeviceSize)7;
        sdf_offset = rb;
        VkDeviceSize bytes;
        if (ckd_mul(&bytes, (VkDeviceSize)frame->sdf_surface->texture[0],
                    (VkDeviceSize)frame->sdf_surface->texture[1]) ||
            ckd_mul(&bytes, bytes, (VkDeviceSize)8) || bytes != frame->sdf_readback_size ||
            ckd_add(&rb, rb, bytes))
            return GB_WALL_VK_FRAME_FATAL;
    }
#endif
    if (o->dmabuf_mode && o->damage_valid && !frame->hold_presentation && !frame->plain_incoming &&
        !o->previous_effects.extent.width && !frame->draw_count && !frame->sdf_surface &&
        !frame->tint_ramp_rgba16f && !rb) {
        if (slot_out)
            slot_out->noop = true;
        return GB_WALL_VK_FRAME_OK;
    }

    uint32_t index = chosen_slot;
    if (explicit_slot) {
        if (index >= 2 || !o->present_images[index].image.handle ||
            !o->present_images[index].confirmed || !o->candidate_count)
            return GB_WALL_VK_FRAME_FATAL;
        const struct gb_wall_vk_present_image *slot = &o->present_images[index];
        const struct present_candidate *c = o->candidates + slot->choice % o->candidate_count;
        o->present_usage = output_present_usage(o, slot->choice < o->candidate_count);
        o->draw_pipelines = c->blend == r->hardware_source_over ? r->pipelines : r->alternate;
    } else {
        enum gb_wall_vk_frame_status acquired = take_present_image(o, &index);
        if (acquired != GB_WALL_VK_FRAME_OK)
            return acquired;
    }
    if (!frame->plain_incoming &&
        (gb_wall_vk_output_material_group(o) & ~gb_wall_vk_renderer_material_ready(r)))
        return GB_WALL_VK_FRAME_WAIT_MATERIAL;

    o->active_slot = slot_idx;
    struct gb_wall_vk_exec_slot *s = &o->slots[slot_idx];
    ++s->serial;
    o->command_buffer = s->command_buffer;
    o->active_pass = (struct gb_wall_vk_active_pass){};
    o->tint_alias_synced = false;
    o->sdf_replan = false;
    if (!frame->plain_incoming)
        mark_transition_active(o);

    bool no_alias_stage_readback = false;
#if defined(GB_WALL_STAGE_READBACK)
    no_alias_stage_readback =
        frame->capture_readback != nullptr || frame->pyramid_readback != nullptr;
#endif
    if (!frame_resources(o, frame, rb, no_alias_stage_readback))
        return o->sdf_replan ? GB_WALL_VK_FRAME_REPLAN : GB_WALL_VK_FRAME_FATAL;
    /* The part of the target rewritten from the outgoing image: everything the
     * first time a buffer is drawn in a transition, afterwards only where its
     * own previous frame drew effects. */
    struct gb_wall_vk_present_image *present = &o->present_images[index];
    const VkRect2D full = {{0, 0}, o->extent};
    const VkRect2D repair =
        frame->plain_incoming || !present->base_current ? full : present->effects;
    if (!frame->plain_incoming && !plan_outgoing_blocks(o, frame, repair))
        return GB_WALL_VK_FRAME_FATAL;
    if (!vk_check(vkResetCommandBuffer(o->command_buffer, 0), "vkResetCommandBuffer(frame)"))
        goto fail;
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                   .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    if (!vk_check(vkBeginCommandBuffer(o->command_buffer, &bi), "vkBeginCommandBuffer(frame)"))
        goto fail;
    if (s->timestamp_pool) {
        vkResetQueryPool(r->device, s->timestamp_pool, 0, 5);
        vkCmdWriteTimestamp2(o->command_buffer, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT,
                             s->timestamp_pool, 0);
    }
    if (!frame->plain_incoming && r->transient.memory.handle)
        transient_aliasing_barrier(o->command_buffer);

    size_t first_glass = frame->draw_count;
    if (!frame->plain_incoming)
        for (size_t i = 0; i < frame->draw_count; ++i)
            if (frame->draws[i].pass == GB_WALL_VK_GLASS_REGULAR ||
                frame->draws[i].pass == GB_WALL_VK_GLASS_CLEAR) {
                first_glass = i;
                break;
            }
    bool build_backdrop = !frame->plain_incoming && first_glass < frame->draw_count;
    if (!record_ramp(o, frame->tint_ramp_rgba16f))
        goto fail;

    o->present_frame_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    image_barrier_queues_ex(
        o->command_buffer, present->image.handle, VK_PIPELINE_STAGE_2_NONE, 0,
        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
        VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
        present->layout, o->present_frame_layout,
        present->foreign_owned ? VK_QUEUE_FAMILY_FOREIGN_EXT : VK_QUEUE_FAMILY_IGNORED,
        present->foreign_owned ? r->queue_family : VK_QUEUE_FAMILY_IGNORED,
        present->foreign_owned && r->has_acquire_unmodified &&
            present->layout != VK_IMAGE_LAYOUT_UNDEFINED);
    o->present_needs_barrier = false;

    o->frame_effects = (VkRect2D){};
    if (!record_wallpaper(o, present, frame->plain_incoming, repair))
        goto fail;
    if (!frame->plain_incoming)
        for (size_t i = 0; i < first_glass; i++)
            if (!record_draw(o, present, &frame->draws[i], frame->material_opacity,
                             i == 0 || frame->draws[i - 1].pass != frame->draws[i].pass))
                goto fail;
    end_active_pass(o);

    if (s->timestamp_pool)
        vkCmdWriteTimestamp2(o->command_buffer, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                             s->timestamp_pool, 1);
    if (build_backdrop) {
        bool samples_scene = o->capture_plan.quad_count != 0;
        VkImageView source = samples_scene
                                 ? begin_scene_capture(o, present)
                                 : (o->incoming.handle ? o->incoming.view : r->dummy_black.view);
        if (!record_backdrop(o, source))
            goto fail;
        if (samples_scene)
            end_scene_capture(o, present);
    }
    if (s->timestamp_pool)
        vkCmdWriteTimestamp2(o->command_buffer, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                             s->timestamp_pool, 2);

    if (!frame->plain_incoming)
        for (size_t i = first_glass; i < frame->draw_count; ++i)
            if (!record_draw(o, present, &frame->draws[i], frame->material_opacity,
                             i == 0 || frame->draws[i - 1].pass != frame->draws[i].pass))
                goto fail;
    end_active_pass(o);

    if (s->timestamp_pool)
        vkCmdWriteTimestamp2(o->command_buffer, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                             s->timestamp_pool, 3);
    VkImageLayout layout = o->present_frame_layout;
    VkPipelineStageFlags2 stage =
        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT |
        (layout == VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ ? VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT
                                                        : 0);
    VkAccessFlags2 access =
        VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
        (layout == VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ ? VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT
                                                        : 0);
    o->present_needs_barrier = false;
    /* This is the only point that has the finished reveal, refraction,
     * optional tint and highlight, before foreign release. */
    struct backdrop_slot *dst = nullptr;
    s->written_crop = VK_NULL_HANDLE;
    size_t crop_bytes = 0;
    bool sampled = (o->present_usage & VK_IMAGE_USAGE_SAMPLED_BIT) != 0;
    if (crop) {
        struct wm_backdrop_rect box = crop->rect;
        VkRect2D changed = cover(o->previous_effects, o->frame_effects);
        uint32_t x = (uint32_t)changed.offset.x, y = (uint32_t)changed.offset.y;
        bool dirty = !o->damage_valid || (x < box.x1 && x + changed.extent.width > box.x0 &&
                                          y < box.y1 && y + changed.extent.height > box.y0);
        uint32_t w = box.x1 - box.x0, h = box.y1 - box.y0;
        /* An optional capture allocation must not invalidate a usable
         * wallpaper. The next frame can retry while the last crop survives. */
        if (dirty && !ckd_mul(&crop_bytes, (size_t)w, h) && !ckd_mul(&crop_bytes, crop_bytes, 4u) &&
            prepare_backdrop(o, &o->backdrops[crop->slot], crop_bytes, sampled)) {
            dst = &o->backdrops[crop->slot];
            VkPipelineStageFlags2 next =
                sampled ? VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT : VK_PIPELINE_STAGE_2_COPY_BIT;
            VkAccessFlags2 write =
                sampled ? VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT : VK_ACCESS_2_TRANSFER_WRITE_BIT;
            /* A refused commit or a lost reply fd can leave a GPU writer
             * without a reader. Order reuse even if no one polled its fence. */
            s->written_crop = dst->buffer.handle;
            const struct gb_wall_vk_exec_slot *prior = &o->slots[slot_idx ^ 1u];
            if (prior->pending && prior->written_crop == s->written_crop)
                buffer_barrier(
                    o->command_buffer,
                    VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_COPY_BIT,
                    VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT, next,
                    write);
            VkAccessFlags2 read =
                sampled ? VK_ACCESS_2_SHADER_SAMPLED_READ_BIT : VK_ACCESS_2_TRANSFER_READ_BIT;
            VkImageLayout src_layout =
                sampled ? VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            image_barrier(o->command_buffer, present->image.handle, stage, access, next, read,
                          layout, src_layout);
            if (sampled) {
                pack_backdrop(o, present->image.view, dst->buffer.handle, box);
            } else {
                VkBufferImageCopy cp = {
                    .imageSubresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = 1},
                    .imageOffset = {(int32_t)box.x0, (int32_t)box.y0, 0},
                    .imageExtent = {w, h, 1}};
                vkCmdCopyImageToBuffer(o->command_buffer, present->image.handle, src_layout,
                                       dst->buffer.handle, 1, &cp);
            }
            buffer_barrier(o->command_buffer, next, write, VK_PIPELINE_STAGE_2_HOST_BIT,
                           VK_ACCESS_2_HOST_READ_BIT);
            stage = next;
            access = read;
            layout = src_layout;
        } else if (r->fatal) {
            goto fail;
        }
    }
    if (composition_bytes) {
        image_barrier(o->command_buffer, present->image.handle, stage, access,
                      VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT, layout,
                      VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy cp = {
            .imageSubresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = 1},
            .imageExtent = {o->extent.width, o->extent.height, 1}};
        vkCmdCopyImageToBuffer(o->command_buffer, present->image.handle,
                               VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, o->readback_buffer.handle, 1,
                               &cp);
        buffer_barrier(o->command_buffer, VK_PIPELINE_STAGE_2_COPY_BIT,
                       VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_HOST_BIT,
                       VK_ACCESS_2_HOST_READ_BIT);
        layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        stage = VK_PIPELINE_STAGE_2_COPY_BIT;
        access = VK_ACCESS_2_TRANSFER_READ_BIT;
    }
#if defined(GB_WALL_STAGE_READBACK)
    if ((frame->capture_readback && !record_stage_readback(o, &o->capture, capture_offset)) ||
        (frame->pyramid_readback && !record_stage_readback(o, &o->pyramid, pyramid_offset)) ||
        (frame->sdf_readback && !record_stage_readback(o, &o->sdf, sdf_offset)))
        goto fail;
    if (frame->capture_readback || frame->pyramid_readback || frame->sdf_readback)
        buffer_barrier(o->command_buffer, VK_PIPELINE_STAGE_2_COPY_BIT,
                       VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_HOST_BIT,
                       VK_ACCESS_2_HOST_READ_BIT);
#endif
    image_barrier_queues(o->command_buffer, present->image.handle, stage, access,
                         VK_PIPELINE_STAGE_2_NONE, 0, layout, VK_IMAGE_LAYOUT_GENERAL,
                         o->dmabuf_mode ? r->queue_family : VK_QUEUE_FAMILY_IGNORED,
                         o->dmabuf_mode ? VK_QUEUE_FAMILY_FOREIGN_EXT : VK_QUEUE_FAMILY_IGNORED);
    if (s->timestamp_pool)
        vkCmdWriteTimestamp2(o->command_buffer, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                             s->timestamp_pool, 4);
    int crop_fd = dst && !dst->staging ? dst->fd : -1;
    if (gb_wall_vk_renderer_validation_errors(r) || !submit_frame(o, present, s, crop_fd) ||
        gb_wall_vk_renderer_validation_errors(r))
        goto fail;

    o->next_slot = slot_idx ^ 1u;
    if (s->timestamp_pool) {
        s->timing_pending = true;
        s->pending_built_backdrop = build_backdrop;
        s->timed_frame_id = ++o->next_timed_frame_id;
    }
    present->layout = VK_IMAGE_LAYOUT_GENERAL;
    present->foreign_owned = o->dmabuf_mode;
    if (frame->tint_ramp_rgba16f)
        o->ramp_ready = true;
    if (frame->sdf_surface)
        o->sdf_ready = frame->sdf_retain;
    if (rb || (dst && dst->staging)) {
        if (!wait_submission(r, s->fence, &s->pending))
            goto fail;
        o->frame_pending = o->slots[0].pending || o->slots[1].pending;
        if (!collect_slot_timing(o, s))
            goto fail;
        if (dst && dst->staging)
            publish_backdrop_copy(dst, crop_bytes, sampled);
        if (composition_bytes)
            memcpy(frame->composition_readback, o->readback_buffer.memory.mapped,
                   (size_t)composition_bytes);
#if defined(GB_WALL_STAGE_READBACK)
        const uint8_t *data = o->readback_buffer.memory.mapped;
        if (frame->capture_readback) {
            size_t n = frame->capture_readback_size;
            if (n == pyramid_offset - capture_offset) {
                memcpy(frame->capture_readback, data + capture_offset, n);
            } else {
                /* Preserve the byte readback contract of the test harness. */
                for (size_t i = 0; i < n; ++i) {
                    _Float16 sample;
                    memcpy(&sample, data + capture_offset + 2 * i, sizeof(sample));
                    float v = fminf(1.f, fmaxf(0.f, (float)sample));
                    frame->capture_readback[i] = (uint8_t)(v * 255.f + 0.5f);
                }
            }
        }
        if (frame->pyramid_readback)
            memcpy(frame->pyramid_readback, data + pyramid_offset, frame->pyramid_readback_size);
        if (frame->sdf_readback)
            memcpy(frame->sdf_readback, data + sdf_offset, frame->sdf_readback_size);
#endif
    }
    if (dst) {
        crop->fd = dst->fd;
        crop->dmabuf = !dst->staging;
    }
    if (o->dmabuf_mode && slot_out) {
        VkRect2D damage = !o->damage_valid || frame->plain_incoming
                              ? full
                              : cover(o->previous_effects, o->frame_effects);
        slot_out->acquire_point = o->explicit_sync ? present->point : 0;
        slot_out->release_point = o->explicit_sync ? present->point : 0;
        slot_out->damage[0] = damage.offset.x;
        slot_out->damage[1] = damage.offset.y;
        slot_out->damage[2] = (int32_t)damage.extent.width;
        slot_out->damage[3] = (int32_t)damage.extent.height;
    }
    present->base_current = !frame->plain_incoming;
    present->effects = o->frame_effects;
    o->previous_effects = o->frame_effects;
    o->damage_valid = true;
    o->last_present_image = index;
    if (gb_wall_vk_renderer_validation_errors(r))
        goto fail;
    return GB_WALL_VK_FRAME_OK;
fail:
    end_active_pass(o);
    r->fatal = true;
    return GB_WALL_VK_FRAME_FATAL;
}

enum gb_wall_vk_frame_status gb_wall_vk_output_render(struct gb_wall_vk_output *o,
                                                      const struct gb_wall_vk_frame *frame)
{
#if defined(GAYBAR_TRACY)
    TracyCZoneN(z_render, "vk_output_render", true);
#endif
    enum gb_wall_vk_frame_status status = output_render_inner(o, false, 0, frame, nullptr);
#if defined(GAYBAR_TRACY)
    TracyCZoneEnd(z_render);
    if (status == GB_WALL_VK_FRAME_OK)
        TracyCFrameMark;
#endif
    return status;
}

enum gb_wall_vk_frame_status gb_wall_vk_output_render_slot(struct gb_wall_vk_output *o,
                                                           uint32_t slot,
                                                           const struct gb_wall_vk_frame *frame,
                                                           struct gb_wall_vk_slot_render *result)
{
#if defined(GAYBAR_TRACY)
    TracyCZoneN(z_render, "vk_output_render_slot", true);
#endif
    enum gb_wall_vk_frame_status status = output_render_inner(o, true, slot, frame, result);
#if defined(GAYBAR_TRACY)
    TracyCZoneEnd(z_render);
    if (status == GB_WALL_VK_FRAME_OK)
        TracyCFrameMark;
#endif
    return status;
}

static void swizzle_rgba_to_bgra(void *buf, size_t pixel_count)
{
    uint32_t *px = buf;
    for (size_t i = 0; i < pixel_count; ++i) {
        uint32_t v = px[i];
        px[i] = (v & 0xff00ff00u) | ((v & 0x000000ffu) << 16) | ((v & 0x00ff0000u) >> 16);
    }
}

static bool ensure_dma_upload_resources(struct gb_wall_vk_renderer *r)
{
    if (!r->has_dma_queue || !r->dma_queue)
        return false;
    if (r->dma_ready)
        return true;
    VkCommandPoolCreateInfo pool_info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags =
            VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT | VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
        .queueFamilyIndex = r->dma_queue_family,
    };
    if (!vk_check(vkCreateCommandPool(r->device, &pool_info, nullptr, &r->dma_command_pool),
                  "vkCreateCommandPool(dma)"))
        return false;
    VkCommandBufferAllocateInfo alloc = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = r->dma_command_pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 2,
    };
    if (!vk_check(vkAllocateCommandBuffers(r->device, &alloc, r->dma_command_buffers),
                  "vkAllocateCommandBuffers(dma)")) {
        vkDestroyCommandPool(r->device, r->dma_command_pool, nullptr);
        r->dma_command_pool = VK_NULL_HANDLE;
        return false;
    }
    VkFenceCreateInfo fi = {
        .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
        .flags = VK_FENCE_CREATE_SIGNALED_BIT,
    };
    for (unsigned i = 0; i < 2; ++i) {
        if (!vk_check(vkCreateFence(r->device, &fi, nullptr, &r->dma_fences[i]),
                      "vkCreateFence(dma)")) {
            for (unsigned k = 0; k < i; ++k) {
                vkDestroyFence(r->device, r->dma_fences[k], nullptr);
                r->dma_fences[k] = VK_NULL_HANDLE;
            }
            vkDestroyCommandPool(r->device, r->dma_command_pool, nullptr);
            r->dma_command_pool = VK_NULL_HANDLE;
            return false;
        }
    }
    r->dma_ready = true;
    return true;
}

static bool submit_queue_command(struct gb_wall_vk_renderer *r, VkQueue q, VkCommandBuffer cmd,
                                 VkFence fence, bool *pending)
{
    if (*pending || !vk_check(vkEndCommandBuffer(cmd), "vkEndCommandBuffer(static)") ||
        !vk_check(vkResetFences(r->device, 1, &fence), "vkResetFences(static)"))
        return false;
    VkCommandBufferSubmitInfo c = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
                                   .commandBuffer = cmd};
    VkSubmitInfo2 s = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
                       .commandBufferInfoCount = 1,
                       .pCommandBufferInfos = &c};
    if (!vk_check(vkQueueSubmit2(q, 1, &s, fence), "vkQueueSubmit2(static)"))
        return false;
    *pending = true;
    return true;
}

static bool submit_static_final(struct gb_wall_vk_output *o,
                                struct gb_wall_vk_present_image *present, VkQueue q,
                                VkCommandBuffer cmd_buf, VkFence fence, bool *pending,
                                bool wait_release)
{
    auto r = o->renderer;
    if (*pending || !vk_check(vkEndCommandBuffer(cmd_buf), "vkEndCommandBuffer(static final)"))
        return false;
    if (o->explicit_sync && present->acquire_sem && present->release_sem) {
        if (!vk_check(vkResetFences(r->device, 1, &fence), "vkResetFences(static syncobj)"))
            return false;
        uint64_t wait_point = present->point;
        uint64_t signal_point = wait_point + 1u;
        VkCommandBufferSubmitInfo cmd = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
            .commandBuffer = cmd_buf,
        };
        VkSemaphoreSubmitInfo wait = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
            .semaphore = present->release_sem,
            .value = wait_point,
            .stageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
        };
        VkSemaphoreSubmitInfo signal = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
            .semaphore = present->acquire_sem,
            .value = signal_point,
            .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
        };
        VkSubmitInfo2 si = {
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
            .waitSemaphoreInfoCount = (wait_release && wait_point > 0) ? 1u : 0u,
            .pWaitSemaphoreInfos = &wait,
            .commandBufferInfoCount = 1u,
            .pCommandBufferInfos = &cmd,
            .signalSemaphoreInfoCount = 1u,
            .pSignalSemaphoreInfos = &signal,
        };
        if (!vk_check(vkQueueSubmit2(q, 1, &si, fence), "vkQueueSubmit2(static syncobj)"))
            return false;
        *pending = true;
        if (present->event_fd >= 0 && r->drm_fd >= 0) {
            int r1, r2;
            do {
                r1 = drmSyncobjEventfd(r->drm_fd, present->acquire_syncobj, signal_point,
                                       present->event_fd, 0);
            } while (r1 < 0 && errno == EINTR);
            do {
                r2 = drmSyncobjEventfd(r->drm_fd, present->release_syncobj, signal_point,
                                       present->event_fd, 0);
            } while (r2 < 0 && errno == EINTR);
            if (r1 != 0 || r2 != 0)
                return false;
        }
        present->point = signal_point;
        return true;
    }

    bool wait_acquire = false;
    if (wait_release) {
        struct dma_buf_export_sync_file ex = {.flags = DMA_BUF_SYNC_WRITE, .fd = -1};
        if (retry_ioctl(present->dmabuf_fd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &ex) < 0)
            return false;
        if (ex.fd >= 0) {
            VkImportSemaphoreFdInfoKHR in = {
                .sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR,
                .semaphore = o->acquire_semaphore,
                .flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT,
                .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
                .fd = ex.fd,
            };
            if (!vk_check(r->import_semaphore_fd(r->device, &in),
                          "vkImportSemaphoreFdKHR(static acquire)")) {
                close(ex.fd);
                return false;
            }
            wait_acquire = true;
        }
    }
    if (!vk_check(vkResetFences(r->device, 1, &fence), "vkResetFences(static implicit)"))
        return false;
    VkCommandBufferSubmitInfo cmd = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
        .commandBuffer = cmd_buf,
    };
    VkSemaphoreSubmitInfo wait = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
        .semaphore = o->acquire_semaphore,
        .stageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
    };
    VkSemaphoreSubmitInfo signal = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
        .semaphore = o->render_semaphore,
        .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
    };
    VkSubmitInfo2 si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
        .waitSemaphoreInfoCount = wait_acquire ? 1u : 0u,
        .pWaitSemaphoreInfos = &wait,
        .commandBufferInfoCount = 1u,
        .pCommandBufferInfos = &cmd,
        .signalSemaphoreInfoCount = 1u,
        .pSignalSemaphoreInfos = &signal,
    };
    if (!vk_check(vkQueueSubmit2(q, 1, &si, fence), "vkQueueSubmit2(static implicit)"))
        return false;
    *pending = true;
    VkSemaphoreGetFdInfoKHR info = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR,
        .semaphore = o->render_semaphore,
        .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
    };
    int fd = -1;
    if (!vk_check(r->get_semaphore_fd(r->device, &info, &fd), "vkGetSemaphoreFdKHR(static done)"))
        return false;
    if (fd >= 0) {
        struct dma_buf_import_sync_file in = {.flags = DMA_BUF_SYNC_WRITE, .fd = fd};
        int rc = retry_ioctl(present->dmabuf_fd, DMA_BUF_IOCTL_IMPORT_SYNC_FILE, &in);
        close(fd);
        if (rc < 0)
            return false;
    }
    ++present->point;
    return true;
}

static bool submit_static_first_acquire(struct gb_wall_vk_output *o,
                                        struct gb_wall_vk_present_image *present, VkQueue q,
                                        VkCommandBuffer cmd_buf, VkFence fence, bool *pending)
{
    auto r = o->renderer;
    if (*pending || !vk_check(vkEndCommandBuffer(cmd_buf), "vkEndCommandBuffer(static acq)"))
        return false;
    if (o->explicit_sync && present->release_sem) {
        if (!vk_check(vkResetFences(r->device, 1, &fence), "vkResetFences(static acq)"))
            return false;
        VkCommandBufferSubmitInfo cmd = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
            .commandBuffer = cmd_buf,
        };
        VkSemaphoreSubmitInfo wait = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
            .semaphore = present->release_sem,
            .value = present->point,
            .stageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
        };
        VkSubmitInfo2 si = {
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
            .waitSemaphoreInfoCount = present->point > 0 ? 1u : 0u,
            .pWaitSemaphoreInfos = &wait,
            .commandBufferInfoCount = 1u,
            .pCommandBufferInfos = &cmd,
        };
        if (!vk_check(vkQueueSubmit2(q, 1, &si, fence), "vkQueueSubmit2(static acq)"))
            return false;
        *pending = true;
        return true;
    }
    bool wait_acquire = false;
    struct dma_buf_export_sync_file ex = {.flags = DMA_BUF_SYNC_WRITE, .fd = -1};
    if (retry_ioctl(present->dmabuf_fd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &ex) < 0)
        return false;
    if (ex.fd >= 0) {
        VkImportSemaphoreFdInfoKHR in = {
            .sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR,
            .semaphore = o->acquire_semaphore,
            .flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT,
            .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
            .fd = ex.fd,
        };
        if (!vk_check(r->import_semaphore_fd(r->device, &in),
                      "vkImportSemaphoreFdKHR(static acq)")) {
            close(ex.fd);
            return false;
        }
        wait_acquire = true;
    }
    if (!vk_check(vkResetFences(r->device, 1, &fence), "vkResetFences(static acq implicit)"))
        return false;
    VkCommandBufferSubmitInfo cmd = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
        .commandBuffer = cmd_buf,
    };
    VkSemaphoreSubmitInfo wait = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
        .semaphore = o->acquire_semaphore,
        .stageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
    };
    VkSubmitInfo2 si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
        .waitSemaphoreInfoCount = wait_acquire ? 1u : 0u,
        .pWaitSemaphoreInfos = &wait,
        .commandBufferInfoCount = 1u,
        .pCommandBufferInfos = &cmd,
    };
    if (!vk_check(vkQueueSubmit2(q, 1, &si, fence), "vkQueueSubmit2(static acq implicit)"))
        return false;
    *pending = true;
    return true;
}

enum gb_wall_vk_frame_status
gb_wall_vk_output_present_static_slot(struct gb_wall_vk_output *o, uint32_t slot_idx,
                                      const struct gb_wall_vk_image_layer *incoming,
                                      struct gb_wall_vk_slot_render *slot_out)
{
    if (slot_out)
        *slot_out = (struct gb_wall_vk_slot_render){};
    if (!o || !o->dmabuf_mode || slot_idx >= 2 || !incoming || o->renderer->fatal)
        return GB_WALL_VK_FRAME_FATAL;
    auto r = o->renderer;
    if (gb_wall_vk_renderer_validation_errors(r) || !wait_all_slots(o)) {
        r->fatal = true;
        return GB_WALL_VK_FRAME_FATAL;
    }
    struct gb_wall_vk_present_image *present = &o->present_images[slot_idx];
    if (!present->image.handle || !present->confirmed || !o->candidate_count || incoming->fd < 0 ||
        !layer_valid(r, incoming) || (uint32_t)incoming->width != o->extent.width ||
        (uint32_t)incoming->height != o->extent.height || incoming->offset > INT64_MAX ||
        incoming->size > (uint64_t)INT64_MAX - incoming->offset)
        return GB_WALL_VK_FRAME_FATAL;

    if (!present->can_transfer_dst) {
        if (!gb_wall_vk_output_prepare(o, incoming, nullptr))
            return GB_WALL_VK_FRAME_FATAL;
        struct gb_wall_vk_frame frame = {.plain_incoming = true, .material_opacity = 1.0f};
        enum gb_wall_vk_frame_status st =
            gb_wall_vk_output_render_slot(o, slot_idx, &frame, slot_out);
        if (st == GB_WALL_VK_FRAME_OK)
            gb_wall_vk_output_promote_slot(o, slot_idx);
        return st;
    }

    destroy_output_sources(o);
    destroy_transition_resources(o);

    bool use_dma_q = r->has_dma_queue && ensure_dma_upload_resources(r);
    VkQueue q = use_dma_q ? r->dma_queue : r->queue;
    uint32_t qf = use_dma_q ? r->dma_queue_family : r->queue_family;

    struct upload_slot slots[2] = {
        {
            .command = use_dma_q ? r->dma_command_buffers[0] : r->upload_command_buffer,
            .fence = use_dma_q ? r->dma_fences[0] : r->upload_fence,
            .pending = use_dma_q ? &r->dma_pending[0] : &r->upload_pending,
        },
        {
            .command = use_dma_q ? r->dma_command_buffers[1] : o->slots[0].command_buffer,
            .fence = use_dma_q ? r->dma_fences[1] : o->slots[0].fence,
            .pending = use_dma_q ? &r->dma_pending[1] : &o->slots[0].pending,
        },
    };

    const uint32_t width = o->extent.width, height = o->extent.height;
    const size_t row_bytes = (size_t)width * 4u;
    const size_t target_bytes = r->properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU
                                    ? 4u * 1024u * 1024u
                                    : 1024u * 1024u;
    uint32_t capacity_rows = (uint32_t)(target_bytes / row_bytes);
    if (!capacity_rows)
        capacity_rows = 1u;
    if (capacity_rows > height)
        capacity_rows = height;

    unsigned next = 0, lanes = 2;
    bool ok = true;
    for (uint32_t y = 0; y < height && ok;) {
        uint32_t rows = height - y < capacity_rows ? height - y : capacity_rows;
        if (!slots[next].staging.handle &&
            !create_buffer(r, (size_t)capacity_rows * row_bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                           VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                               VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                           VK_MEMORY_PROPERTY_HOST_CACHED_BIT, true, &slots[next].staging)) {
            if (!next && !r->fatal && capacity_rows > 1u) {
                capacity_rows = (capacity_rows + 1u) / 2u;
                continue;
            }
            if (!next || r->fatal) {
                ok = false;
                break;
            }
            lanes = 1u;
            next = 0;
        }
        bool is_first = (y == 0);
        bool is_last = (y + rows == height);
        if (!begin_upload_command(r, slots[next].command, slots[next].fence, slots[next].pending)) {
            ok = false;
            break;
        }
        struct gb_wall_vk_image_layer stripe = {
            .fd = incoming->fd,
            .offset = incoming->offset + (size_t)y * row_bytes,
            .size = (size_t)rows * row_bytes,
        };
        if (!read_layer_exact(incoming->fd, &stripe, slots[next].staging.memory.mapped)) {
            ok = false;
            break;
        }
        swizzle_rgba_to_bgra(slots[next].staging.memory.mapped, (size_t)rows * (size_t)width);

        if (is_first) {
            image_barrier_queues_ex(
                slots[next].command, present->image.handle, VK_PIPELINE_STAGE_2_NONE, 0,
                VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, present->layout,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                present->foreign_owned ? VK_QUEUE_FAMILY_FOREIGN_EXT : VK_QUEUE_FAMILY_IGNORED,
                present->foreign_owned ? qf : VK_QUEUE_FAMILY_IGNORED,
                present->foreign_owned && r->has_acquire_unmodified &&
                    present->layout != VK_IMAGE_LAYOUT_UNDEFINED);
        }
        VkBufferImageCopy copy = {
            .imageSubresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = 1},
            .imageOffset = {0, (int32_t)y, 0},
            .imageExtent = {width, rows, 1},
        };
        vkCmdCopyBufferToImage(slots[next].command, slots[next].staging.handle,
                               present->image.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                               &copy);
        if (is_last) {
            if (!is_first && lanes == 2u) {
                unsigned other = next ^ 1u;
                if (!wait_submission(r, slots[other].fence, slots[other].pending)) {
                    ok = false;
                    break;
                }
            }
            image_barrier_queues(slots[next].command, present->image.handle,
                                 VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                 VK_PIPELINE_STAGE_2_NONE, 0, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                 VK_IMAGE_LAYOUT_GENERAL, qf, VK_QUEUE_FAMILY_FOREIGN_EXT);
            ok = submit_static_final(o, present, q, slots[next].command, slots[next].fence,
                                     slots[next].pending, is_first && present->foreign_owned);
        } else if (is_first && present->foreign_owned) {
            ok = submit_static_first_acquire(o, present, q, slots[next].command, slots[next].fence,
                                             slots[next].pending);
        } else {
            ok = submit_queue_command(r, q, slots[next].command, slots[next].fence,
                                      slots[next].pending);
        }
        next = lanes == 2u ? next ^ 1u : 0u;
        y += rows;
    }

    for (unsigned i = 0; i < 2u; ++i) {
        if (!wait_submission(r, slots[i].fence, slots[i].pending))
            ok = false;
        destroy_buffer(r->device, &slots[i].staging);
    }
    o->frame_pending = o->slots[0].pending || o->slots[1].pending;
    if (!ok || gb_wall_vk_renderer_validation_errors(r)) {
        r->fatal = true;
        return GB_WALL_VK_FRAME_FATAL;
    }

    present->layout = VK_IMAGE_LAYOUT_GENERAL;
    present->foreign_owned = true;
    present->base_current = false;
    present->effects = (VkRect2D){};
    o->previous_effects = (VkRect2D){};
    o->damage_valid = true;
    o->last_present_image = slot_idx;
    if (slot_out) {
        slot_out->acquire_point = o->explicit_sync ? present->point : 0;
        slot_out->release_point = o->explicit_sync ? present->point : 0;
        slot_out->damage[0] = 0;
        slot_out->damage[1] = 0;
        slot_out->damage[2] = (int32_t)width;
        slot_out->damage[3] = (int32_t)height;
    }
    return GB_WALL_VK_FRAME_OK;
}

bool gb_wall_vk_renderer_create_offscreen(const char *selector, struct gb_wall_vk_renderer **result)
{
    return create_renderer_internal(false, selector && *selector ? selector : "cpu", result);
}
bool gb_wall_vk_output_create_offscreen(struct gb_wall_vk_renderer *r, uint32_t w, uint32_t h,
                                        struct gb_wall_vk_output **result)
{
    if (!r || r->dmabuf_mode)
        return false;
    return create_output_internal(r, nullptr, false, w, h, false, true, result);
}
void gb_wall_vk_output_promote_slot(struct gb_wall_vk_output *o, uint32_t active_slot)
{
    if (!o || !o->renderer->device)
        return;
    if (!wait_all_slots(o))
        return;
    destroy_output_sources(o);
    destroy_transition_resources(o);
    if (active_slot < 2)
        o->last_present_image = active_slot;
    if (!o->dmabuf_mode)
        compact_present_images(o);
}
void gb_wall_vk_output_promote(struct gb_wall_vk_output *o)
{
    if (!o)
        return;
    gb_wall_vk_output_promote_slot(o, o->last_present_image);
}
void gb_wall_vk_output_abort_transition(struct gb_wall_vk_output *o)
{
    gb_wall_vk_output_promote(o);
}
bool gb_wall_vk_output_resize(struct gb_wall_vk_output *o, uint32_t w, uint32_t h)
{
    if (!o || o->renderer->fatal || !graphics_extent_valid(o->renderer, w, h))
        return false;
    if (o->extent.width == w && o->extent.height == h)
        return true;
    if (!wait_all_slots(o))
        return false;
    gb_wall_vk_output_abort_transition(o);
    destroy_present_images(o);
    o->damage_valid = false;
    o->previous_effects = (VkRect2D){};
    o->extent = (VkExtent2D){w, h};
    return initialize_present_images(o);
}
void gb_wall_vk_output_destroy(struct gb_wall_vk_output *o)
{
    if (!o)
        return;
    auto r = o->renderer;
    if (r) {
        for (struct gb_wall_vk_output **link = &r->outputs; *link; link = &(*link)->next_output) {
            if (*link == o) {
                *link = o->next_output;
                break;
            }
        }
        o->next_output = nullptr;
    }
    if (r && r->device) {
        (void)wait_all_slots(o);
        destroy_output_sources(o);
        destroy_transition_resources(o);
        for (unsigned s = 0; s < 2; ++s) {
            if (o->slots[s].timestamp_pool)
                vkDestroyQueryPool(r->device, o->slots[s].timestamp_pool, nullptr);
            if (o->slots[s].fence)
                vkDestroyFence(r->device, o->slots[s].fence, nullptr);
        }
        if (o->acquire_semaphore)
            vkDestroySemaphore(r->device, o->acquire_semaphore, nullptr);
        if (o->render_semaphore)
            vkDestroySemaphore(r->device, o->render_semaphore, nullptr);
        if (o->command_pool)
            vkDestroyCommandPool(r->device, o->command_pool, nullptr);
        destroy_present_images(o);
    } else {
        free(o->candidates);
    }
    gb_gpu_offer_release(o->offer);
    free(o);
}
uint64_t gb_wall_vk_renderer_destroy_report(struct gb_wall_vk_renderer *r,
                                            struct gb_wall_vk_memory_stats *memory)
{
    if (memory)
        *memory = (struct gb_wall_vk_memory_stats){};
    if (!r)
        return 0;
    if (r->device) {
        destroy_transient_arena(r);
        (void)wait_submission(r, r->upload_fence, &r->upload_pending);
        for (unsigned i = 0; i < 2u; ++i)
            if (r->dma_fences[i])
                (void)wait_submission(r, r->dma_fences[i], &r->dma_pending[i]);
        save_pipeline_cache(r);
        if (r->pipeline_cache)
            vkDestroyPipelineCache(r->device, r->pipeline_cache, nullptr);
        if (r->upload_fence)
            vkDestroyFence(r->device, r->upload_fence, nullptr);
        if (r->upload_command_pool)
            vkDestroyCommandPool(r->device, r->upload_command_pool, nullptr);
        for (unsigned i = 0; i < 2u; ++i)
            if (r->dma_fences[i])
                vkDestroyFence(r->device, r->dma_fences[i], nullptr);
        if (r->dma_command_pool)
            vkDestroyCommandPool(r->device, r->dma_command_pool, nullptr);
        for (uint32_t i = 0; i < PIPE_COUNT; i++) {
            if (r->alternate[i] && r->alternate[i] != r->pipelines[i])
                vkDestroyPipeline(r->device, r->alternate[i], nullptr);
            if (r->pipelines[i])
                vkDestroyPipeline(r->device, r->pipelines[i], nullptr);
        }
        for (uint32_t i = 0; i < 4; i++)
            if (r->capture_pipelines[i])
                vkDestroyPipeline(r->device, r->capture_pipelines[i], nullptr);
        for (uint32_t i = 0; i < COMPUTE_COUNT; i++)
            if (r->compute_pipelines[i])
                vkDestroyPipeline(r->device, r->compute_pipelines[i], nullptr);
        for (uint32_t i = 0; i < LAYOUT_COUNT; i++) {
            if (r->pipeline_layout[i])
                vkDestroyPipelineLayout(r->device, r->pipeline_layout[i], nullptr);
            if (r->set_layout[i])
                vkDestroyDescriptorSetLayout(r->device, r->set_layout[i], nullptr);
        }
        destroy_image(r->device, &r->dummy_black);
        destroy_buffer(r->device, &r->dummy_ssbo);
        if (r->linear_sampler)
            vkDestroySampler(r->device, r->linear_sampler, nullptr);
        if (r->linear_level0_sampler)
            vkDestroySampler(r->device, r->linear_level0_sampler, nullptr);
        if (r->nearest_sampler)
            vkDestroySampler(r->device, r->nearest_sampler, nullptr);
        vkDestroyDevice(r->device, nullptr);
    }
    if (r->drm_fd >= 0)
        close(r->drm_fd);
    gb_gpu_offer_release(r->offer);
    destroy_debug_messenger(r);
    if (r->instance)
        vkDestroyInstance(r->instance, nullptr);
    uint64_t validation_errors = gb_wall_vk_renderer_validation_errors(r);
    if (memory)
        *memory = r->memory_stats;
    free(r->pipeline_cache_path);
    free(r->device_selector);
    free(r);
    return validation_errors;
}

uint64_t gb_wall_vk_renderer_destroy_checked(struct gb_wall_vk_renderer *renderer)
{
    return gb_wall_vk_renderer_destroy_report(renderer, nullptr);
}

void gb_wall_vk_renderer_destroy(struct gb_wall_vk_renderer *renderer)
{
    uint64_t errors = gb_wall_vk_renderer_destroy_checked(renderer);
    (void)errors;
}
uint64_t gb_wall_vk_renderer_validation_errors(const struct gb_wall_vk_renderer *renderer)
{
    return renderer && renderer->validation_enabled
               ? atomic_load_explicit(&renderer->validation_error_count, memory_order_relaxed)
               : 0;
}
bool gb_wall_vk_renderer_validation_active(const struct gb_wall_vk_renderer *renderer)
{
    return renderer && renderer->validation_enabled;
}

static bool collect_slot_timing(struct gb_wall_vk_output *output, struct gb_wall_vk_exec_slot *slot)
{
    if (!slot->timestamp_pool || !slot->timing_pending || slot->pending)
        return true;
    uint64_t ticks[5];
    if (!vk_check(vkGetQueryPoolResults(output->renderer->device, slot->timestamp_pool, 0, 5,
                                        sizeof ticks, ticks, sizeof ticks[0],
                                        VK_QUERY_RESULT_64_BIT),
                  "vkGetQueryPoolResults(completed frame)"))
        return false;
    uint64_t mask =
        output->timestamp_bits == 64 ? UINT64_MAX : (UINT64_C(1) << output->timestamp_bits) - 1;
    double period = (double)output->renderer->properties.limits.timestampPeriod;
    if (slot->timed_frame_id >= output->last_timing.timed_frame_id) {
        output->last_timing = (struct gb_wall_vk_diagnostics){
            .timing_enabled = true,
            .timing_available = true,
            .built_backdrop = slot->pending_built_backdrop,
            .timed_frame_id = slot->timed_frame_id,
            .gpu_scene_ns = (double)((ticks[1] - ticks[0]) & mask) * period,
            .gpu_capture_ns = (double)((ticks[2] - ticks[1]) & mask) * period,
            .gpu_draw_ns = (double)((ticks[3] - ticks[2]) & mask) * period,
            .gpu_frame_ns = (double)((ticks[3] - ticks[0]) & mask) * period,
            .gpu_tail_ns = (double)((ticks[4] - ticks[3]) & mask) * period,
            .gpu_total_ns = (double)((ticks[4] - ticks[0]) & mask) * period,
        };
    }
    slot->timing_pending = false;
    return true;
}

bool gb_wall_vk_output_enable_timing(struct gb_wall_vk_output *output, bool enabled)
{
    if (!output || !output->renderer->device || output->renderer->fatal)
        return false;
    if (output->timing_enabled == enabled)
        return true;
    if (!wait_all_slots(output))
        return false;
    if (!enabled) {
        for (unsigned s = 0; s < 2; ++s) {
            if (output->slots[s].timestamp_pool)
                vkDestroyQueryPool(output->renderer->device, output->slots[s].timestamp_pool,
                                   nullptr);
            output->slots[s].timestamp_pool = VK_NULL_HANDLE;
            output->slots[s].timing_pending = false;
        }
        output->timing_enabled = false;
        return true;
    }
    auto renderer = output->renderer;
    if (!renderer->properties.limits.timestampComputeAndGraphics ||
        !(renderer->properties.limits.timestampPeriod > 0))
        return false;
    uint32_t count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(renderer->physical_device, &count, nullptr);
    VkQueueFamilyProperties *families = calloc(count, sizeof *families);
    if (!families)
        return false;
    vkGetPhysicalDeviceQueueFamilyProperties(renderer->physical_device, &count, families);
    uint32_t bits =
        renderer->queue_family < count ? families[renderer->queue_family].timestampValidBits : 0;
    free(families);
    if (!bits || bits > 64)
        return false;
    VkQueryPoolCreateInfo create = {
        .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
        .queryType = VK_QUERY_TYPE_TIMESTAMP,
        .queryCount = 5,
    };
    for (unsigned s = 0; s < 2; ++s) {
        if (!vk_check(vkCreateQueryPool(renderer->device, &create, nullptr,
                                        &output->slots[s].timestamp_pool),
                      "vkCreateQueryPool(frame diagnostics)")) {
            if (s == 1 && output->slots[0].timestamp_pool) {
                vkDestroyQueryPool(renderer->device, output->slots[0].timestamp_pool, nullptr);
                output->slots[0].timestamp_pool = VK_NULL_HANDLE;
            }
            return false;
        }
    }
    output->timestamp_bits = bits;
    output->timing_enabled = true;
    output->last_timing = (struct gb_wall_vk_diagnostics){};
    return true;
}

void gb_wall_vk_renderer_memory_stats(const struct gb_wall_vk_renderer *renderer,
                                      struct gb_wall_vk_memory_stats *result)
{
    if (result)
        *result = renderer ? renderer->memory_stats : (struct gb_wall_vk_memory_stats){};
}

bool gb_wall_vk_output_diagnostics(struct gb_wall_vk_output *output, bool wait,
                                   struct gb_wall_vk_diagnostics *result)
{
    if (!output || !result)
        return false;
    if (output->timing_enabled &&
        (output->slots[0].timing_pending || output->slots[1].timing_pending)) {
        if (wait) {
            if (!wait_all_slots(output))
                return false;
        } else {
            if (!poll_retired_slots(output))
                return false;
        }
    }
    *result = output->last_timing;
    result->timing_enabled = output->timing_enabled;
    result->timing_pending = output->slots[0].timing_pending || output->slots[1].timing_pending;
    result->renderer_memory = output->renderer->memory_stats;
    result->shared_math_bytes = 0;
    result->shared_math_memory_flags = 0;
    result->auxiliary_bytes = output->auxiliary.memory.size;
    result->auxiliary_memory_flags = output->auxiliary.memory.properties;
    result->auxiliary_width = output->auxiliary.width;
    result->auxiliary_height = output->auxiliary.height;
    result->source_bytes = output_source_bytes(output);
    uint64_t arena_bytes = output->transition_active ? output->renderer->transient.memory.size : 0;
    uint64_t phase1_bytes = output->capture.arena_size + output->pyramid.arena_size;
    result->backdrop_bytes = phase1_bytes < arena_bytes ? phase1_bytes : arena_bytes;
    result->scratch_bytes = output->scene_copy.memory.size;
    result->effect_bytes =
        (arena_bytes > result->backdrop_bytes ? arena_bytes - result->backdrop_bytes : 0) +
        output->ramp.memory.size + output->sdf.memory.size;
    result->frame_buffer_bytes =
        output->slots[0].frame_buffer.memory.size + output->slots[1].frame_buffer.memory.size;
    result->readback_bytes = output->readback_buffer.memory.size;
    for (unsigned i = 0; i < GB_WALL_BACKDROP_SLOTS; ++i)
        result->readback_bytes += output->backdrops[i].buffer.memory.size;
    for (uint32_t i = 0; i < 2; ++i) {
        if (output->present_images[i].image.memory.handle) {
            result->present_bytes += output->present_images[i].image.memory.size;
            result->present_image_count++;
        }
    }
    result->output_bytes = result->source_bytes + result->backdrop_bytes + result->scratch_bytes +
                           result->effect_bytes + result->frame_buffer_bytes +
                           result->readback_bytes + result->present_bytes + result->auxiliary_bytes;
    return true;
}
