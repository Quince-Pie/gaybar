#ifndef GAYBAR_WALLPAPER_RENDERER_H
#define GAYBAR_WALLPAPER_RENDERER_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "gpu/vulkan.h"
#include "material/capture.h"
#include "material/optics.h"

struct gb_wall_vk_renderer;
struct gb_wall_vk_output;

/* Input bytes are opaque, encoded sRGB RGBA8, one full output-sized image. */
struct gb_wall_vk_image_layer {
    size_t offset, size;
    int32_t width, height;
    int fd;
};
struct gb_wall_vk_vertex {
    float position[2], local[2], source_uv[2];
};
static_assert(sizeof(struct gb_wall_vk_vertex) == 24);

enum gb_wall_vk_pass : uint8_t {
    GB_WALL_VK_REVEAL,
    GB_WALL_VK_GLASS_REGULAR,
    GB_WALL_VK_GLASS_CLEAR,
    GB_WALL_VK_FACE,
    GB_WALL_VK_TINT_MASK,
    GB_WALL_VK_TINT_GRADIENT,
    GB_WALL_VK_TINT_COMPOSITE,
    GB_WALL_VK_HIGHLIGHT,
    GB_WALL_VK_TINT_APPLY_MASK,
    GB_WALL_VK_SDF_CACHE,
    GB_WALL_VK_PASS_COUNT
};

/* Native integer offscreen geometry: global target-pixel bounds, rounded
 * allocation and actual render extent. Projection maps global vertices into
 * that allocation; the logical rectangle is not an allocation size. */
struct gb_wall_vk_surface_plan {
    int32_t rect[4];
    uint32_t texture[2], extent[2];
};

/* An RGBA16F field must fit the byte budget of one BGRA8 output.
 * Both products fit in uint64_t even before device-limit validation. */
static inline bool gb_wall_vk_sdf_fits(uint32_t w, uint32_t h, const uint32_t texture[2])
{
    return (uint64_t)texture[0] * texture[1] <= (uint64_t)w * h / 2u;
}

/* All spans are borrowed until render returns, and copied before GPU use.
 * Consecutive tint-mask or tint-gradient draws form one target pass: its first
 * draw clears that target, subsequent draws preserve the accumulated target.
 * Vertices and indices retain caller order. Scissor is x,y,width,height in
 * top-left output pixels. The caller owns source geometry and material rules.
 */
struct gb_wall_vk_draw {
    enum gb_wall_vk_pass pass;
    const struct gb_wall_vk_vertex *vertices;
    size_t vertex_count;
    const uint32_t *indices;
    size_t index_count;
    int32_t scissor[4];
    uint32_t shape_mode;
    float edr_scale;
    bool cached_sdf; /* GB, tint fill and highlight only. */
    uint8_t glass[272];
    uint8_t effect[184];
};
/* One published crop, at most one older draw in flight and one writer.
 * The parent selects a free slot. The returned fd is borrowed until that
 * slot is reused or the transition ends. DMA-BUFs carry their write fence. */
enum { GB_WALL_BACKDROP_SLOTS = 3 };
struct gb_wall_vk_backdrop {
    struct wm_backdrop_rect rect;
    uint32_t slot;
    int fd;
    bool dmabuf;
};
struct gb_wall_vk_frame {
    const struct gb_wall_vk_draw *draws;
    size_t draw_count;
    const struct wm_capture_plan *capture;
    const struct wm_pyramid_plan *pyramid;
    const uint8_t *tint_ramp_rgba16f; /* 256 * 4 binary16 values, or nullptr */
    const struct gb_wall_vk_surface_plan *tint_mask_surface, *tint_group_surface;
    /* Creation-coordinate bounds; unlike group surfaces, may be offscreen.
     * Cached draws carry current translated sampling coordinates separately.
     * A retained image can be reused only after a successful prior frame. */
    const struct gb_wall_vk_surface_plan *sdf_surface;
    bool sdf_redraw, sdf_retain;
    float material_opacity; /* Native backdrop-layer opacity, independent of the reveal. */
    /* Outgoing-image retirement for this frame: {centre x, centre y, radius} in
     * top-left target pixels. Every pixel strictly inside the disc is replaced
     * by the incoming image at full coverage before any pass reads the scene,
     * so the outgoing image cannot reach the output there. A radius that is not
     * positive retires nothing. The renderer does not restore the outgoing
     * image inside the disc and may release its storage there; a later frame
     * that needs it again gets it restored from the prepared layer. */
    double outgoing_retired[3];
    bool hold_presentation;
    bool plain_incoming;           /* first boot / completed transition: exact B copy */
    uint8_t *composition_readback; /* optional BGRA8, top-left rows */
    size_t composition_readback_size;
    struct gb_wall_vk_backdrop *backdrop; /* Optional, tightly packed RGBA8. */
#if defined(GB_WALL_STAGE_READBACK)
    /* Test-only stage observation. The capture accepts either 8 bytes per
     * pixel (native RGBA16F) or 4 (converted RGBA8). */
    uint8_t *capture_readback, *pyramid_readback, *sdf_readback;
    size_t capture_readback_size, pyramid_readback_size, sdf_readback_size;
#endif
};
enum gb_wall_vk_frame_status : uint8_t {
    GB_WALL_VK_FRAME_OK,
    GB_WALL_VK_FRAME_RETRY,
    GB_WALL_VK_FRAME_WAIT_BUFFER,
    GB_WALL_VK_FRAME_WAIT_MATERIAL,
    GB_WALL_VK_FRAME_REPLAN,
    GB_WALL_VK_FRAME_FATAL
};
/* REPLAN records no GPU frame and commits no history. The owner rebuilds
 * that same scene/time with the extracted analytic path, at most once. */
enum gb_wall_vk_material_group {
    GB_WALL_VK_COMMON_MATERIAL = 1u,
    GB_WALL_VK_REGULAR_MATERIAL = 2u,
    GB_WALL_VK_CLEAR_MATERIAL = 4u,
    GB_WALL_VK_TINTED_MATERIAL = 8u,
    GB_WALL_VK_ALL_MATERIALS = 15u
};

enum gb_wall_vk_sync_fd_kind : uint8_t {
    GB_WALL_VK_SYNC_ACQUIRE_FD = 0,
    GB_WALL_VK_SYNC_RELEASE_FD = 1,
    GB_WALL_VK_SYNC_EVENT_FD = 2,
};

struct gb_wall_vk_slot_render {
    uint64_t acquire_point, release_point;
    int32_t damage[4]; /* x, y, width, height in top-left buffer pixels */
    bool noop;
};

void gb_wall_vk_output_expect_material(struct gb_wall_vk_output *, unsigned groups);
[[nodiscard]] unsigned gb_wall_vk_output_material_group(const struct gb_wall_vk_output *);
[[nodiscard]] unsigned gb_wall_vk_renderer_material_ready(const struct gb_wall_vk_renderer *);
/* Warm-only lookup via VK_EXT_shader_module_identifier without SPIR-V page faults
 * or cold NIR/ACO compilation. Returns bitmask of groups still requiring prewarm. */
[[nodiscard]] unsigned gb_wall_vk_renderer_load_warm_material(struct gb_wall_vk_renderer *,
                                                              unsigned requested);
void gb_wall_vk_renderer_reload_cache(struct gb_wall_vk_renderer *);
/* Single-threaded cold/warm compilation for offscreen tests and --prewarm child.
 * Returns the failed groups, including dependent blend variants. */
[[nodiscard]] unsigned gb_wall_vk_renderer_compile_material(struct gb_wall_vk_renderer *,
                                                            unsigned groups, unsigned lanes);
void gb_wall_vk_renderer_cancel_material(struct gb_wall_vk_renderer *);
[[nodiscard]]
bool gb_wall_vk_renderer_prepare_device(struct gb_wall_vk_renderer *renderer);
[[nodiscard]]
uint32_t gb_wall_vk_renderer_selected_index(const struct gb_wall_vk_renderer *renderer);
[[nodiscard]]
bool gb_wall_vk_renderer_has_cache_file(const struct gb_wall_vk_renderer *renderer);
[[nodiscard]]
bool gb_wall_vk_renderer_create_dmabuf(const char *device_selector,
                                       struct gb_wall_vk_renderer **result);
/* Same device, shaders and frame recorder; no DMA-BUF export image. */
[[nodiscard]]
bool gb_wall_vk_renderer_create_offscreen(const char *, struct gb_wall_vk_renderer **);
void gb_wall_vk_renderer_set_offer(struct gb_wall_vk_renderer *, struct gb_gpu_offer *);
[[nodiscard]]
bool gb_wall_vk_renderer_timeline_sync_supported(const struct gb_wall_vk_renderer *);
/* Validation callbacks can occur on Vulkan implementation threads. The count
 * is atomic and includes ERROR severity only; warnings remain nonfatal. */
[[nodiscard]]
uint64_t gb_wall_vk_renderer_validation_errors(const struct gb_wall_vk_renderer *);
[[nodiscard]]
bool gb_wall_vk_renderer_validation_active(const struct gb_wall_vk_renderer *);
/* Returns the final validation count, including errors emitted during teardown. */
[[nodiscard]]
uint64_t gb_wall_vk_renderer_destroy_checked(struct gb_wall_vk_renderer *);
void gb_wall_vk_renderer_destroy(struct gb_wall_vk_renderer *);
/* Image ceiling only, not complete graphics admission. Output creation/resize
 * additionally check per-axis framebuffer and viewport limits before allocation.
 * UINT32_MAX before selection means unknown, not guaranteed support. */
[[nodiscard]]
uint32_t gb_wall_vk_renderer_max_image_dimension(const struct gb_wall_vk_renderer *);
[[nodiscard]]
bool gb_wall_vk_output_create_dmabuf(struct gb_wall_vk_renderer *, struct gb_gpu_offer *,
                                     uint32_t width, uint32_t height, bool explicit_sync,
                                     bool enable_composition_readback, struct gb_wall_vk_output **);
[[nodiscard]]
bool gb_wall_vk_output_create_offscreen(struct gb_wall_vk_renderer *, uint32_t, uint32_t,
                                        struct gb_wall_vk_output **);
[[nodiscard]]
bool gb_wall_vk_output_set_offer(struct gb_wall_vk_output *, struct gb_gpu_offer *);
[[nodiscard]]
bool gb_wall_vk_output_explicit_sync(const struct gb_wall_vk_output *);
[[nodiscard]]
bool gb_wall_vk_output_resize(struct gb_wall_vk_output *, uint32_t, uint32_t);
[[nodiscard]]
bool gb_wall_vk_output_allocate_slot(struct gb_wall_vk_output *, uint32_t slot,
                                     struct gb_gpu_image_info *info_out, int *dmabuf_fd_out);
[[nodiscard]]
bool gb_wall_vk_output_reject_slot(struct gb_wall_vk_output *, uint32_t slot,
                                   struct gb_gpu_image_info *info_out, int *dmabuf_fd_out);
void gb_wall_vk_output_confirm_slot(struct gb_wall_vk_output *, uint32_t slot);
[[nodiscard]]
bool gb_wall_vk_output_export_slot_sync(struct gb_wall_vk_output *, uint32_t slot,
                                        enum gb_wall_vk_sync_fd_kind kind, int *fd_out);
void gb_wall_vk_output_drop_slot(struct gb_wall_vk_output *, uint32_t slot);
/* A plain frame needs only incoming. An animated frame also samples current;
 * any missing texture is prepared before either replacement is published.
 * The current layer's descriptor is duplicated and held until the transition is
 * promoted, aborted or replaced: its storage is released behind the reveal
 * (gb_wall_vk_frame.outgoing_retired) and re-read from that descriptor if a
 * later frame samples it again, so the bytes behind it must not change. */
[[nodiscard]]
bool gb_wall_vk_output_prepare(struct gb_wall_vk_output *,
                               const struct gb_wall_vk_image_layer *incoming,
                               const struct gb_wall_vk_image_layer *current);
[[nodiscard]]
enum gb_wall_vk_frame_status gb_wall_vk_output_render(struct gb_wall_vk_output *,
                                                      const struct gb_wall_vk_frame *);
[[nodiscard]]
enum gb_wall_vk_frame_status
gb_wall_vk_output_render_slot(struct gb_wall_vk_output *, uint32_t slot,
                              const struct gb_wall_vk_frame *, struct gb_wall_vk_slot_render *);
/* Direct RGBA8->BGRA8 streaming DMA upload straight into present_images[slot]
 * without allocating o->incoming or touching graphics pipelines/ge_rings_bo. */
[[nodiscard]]
enum gb_wall_vk_frame_status
gb_wall_vk_output_present_static_slot(struct gb_wall_vk_output *, uint32_t slot,
                                      const struct gb_wall_vk_image_layer *incoming,
                                      struct gb_wall_vk_slot_render *);
/* Counts only VkDeviceMemory allocations owned by this backend, using actual
 * allocation sizes; driver-internal pipeline/descriptor/query memory is excluded. */
struct gb_wall_vk_memory_stats {
    uint64_t allocated_bytes, peak_bytes;
    uint32_t allocation_count, peak_allocation_count;
};
/* Full renderer teardown, with final owned-memory counters. Outputs must have
 * been destroyed first. Includes validation errors raised during teardown. */
[[nodiscard]]
uint64_t gb_wall_vk_renderer_destroy_report(struct gb_wall_vk_renderer *,
                                            struct gb_wall_vk_memory_stats *);
struct gb_wall_vk_diagnostics {
    struct gb_wall_vk_memory_stats renderer_memory;
    uint64_t shared_math_bytes; /* All shared native function data, including ramp response. */
    uint32_t shared_math_memory_flags;
    /* Transient native target1 allocation, private to this output. Lazy
     * memory reports its VkDeviceMemory allocation size, not committed bytes. */
    uint64_t auxiliary_bytes;
    uint32_t auxiliary_memory_flags, auxiliary_width, auxiliary_height;
    uint64_t output_bytes, source_bytes, backdrop_bytes, scratch_bytes;
    uint64_t effect_bytes, frame_buffer_bytes, readback_bytes, present_bytes;
    uint32_t present_image_count;
    bool timing_enabled, timing_available, timing_pending, built_backdrop;
    uint64_t timed_frame_id;
    double gpu_scene_ns, gpu_capture_ns, gpu_draw_ns, gpu_frame_ns, gpu_tail_ns, gpu_total_ns;
};
/* Timing is off by default. Explicit enabling creates five timestamp queries.
 * Scene measures the wallpaper/reveal and resource prelude; capture measures
 * the following capture/pyramid, and draw measures the remaining material
 * passes. The frame interval includes all three, excludes readback/release.
 * The tail reports optional readback and final ownership release separately;
 * gpu_total_ns includes that tail.
 * Timestamp pool reuse occurs only after the owning submission completes. */
[[nodiscard]]
bool gb_wall_vk_output_enable_timing(struct gb_wall_vk_output *, bool enabled);
/* wait=false never blocks. Timing availability describes the latest completed
 * instrumented frame. Memory counters always describe the current allocation state.
 * With timing disabled this call makes no Vulkan query/fence calls. */
[[nodiscard]]
bool gb_wall_vk_output_diagnostics(struct gb_wall_vk_output *, bool wait,
                                   struct gb_wall_vk_diagnostics *);
void gb_wall_vk_renderer_memory_stats(const struct gb_wall_vk_renderer *,
                                      struct gb_wall_vk_memory_stats *);

/* Keep the last presentation buffer, release both sampled images and all
 * transition allocations. The app retains its CPU source for later restore. */
void gb_wall_vk_output_promote(struct gb_wall_vk_output *);
void gb_wall_vk_output_promote_slot(struct gb_wall_vk_output *, uint32_t active_slot);
void gb_wall_vk_output_abort_transition(struct gb_wall_vk_output *);
void gb_wall_vk_output_destroy(struct gb_wall_vk_output *);
#endif
