#ifndef GAYBAR_WAYLAND_SHELL_H
#define GAYBAR_WAYLAND_SHELL_H
#include "connection.h"
#include "pointer.h"
#include "protocol/caret.h"
#include "protocol/color.h"
#include "protocol/material.h"
#include "protocol/popup.h"
#include "protocol/scale.h"
#include "protocol/value.h"
#include "render/damage.h"

struct gb_shell;
struct gb_surface;
struct gb_surface_buffer;
struct gb_shm_pool;
struct gb_reactor;
struct gb_output_info {
    uint64_t identity, revision;
    const char *name, *description, *make, *model;
    const char *layout_name, *layout_description;
    /* Each physical extent is millimetres, or zero when unavailable. */
    int32_t x, y, physical_width, physical_height, mode_width, mode_height, refresh;
    int32_t scale, transform, subpixel;
    int32_t logical_x, logical_y, logical_width, logical_height;
    bool logical_position, logical_size;
    bool ready, active;
    int error;
};
enum gb_shell_capability : uint32_t {
    GB_SHELL_COMPOSITOR = 1,
    GB_SHELL_LAYER = 2,
    GB_SHELL_VIEWPORT = 4,
    GB_SHELL_FRACTIONAL = 8,
    GB_SHELL_SHM = 16,
    GB_SHELL_SOFTWARE = 31,
    GB_SHELL_POINTER = 32,
    GB_SHELL_TEXT_INPUT = 64,
    GB_SHELL_DMABUF = 128,
    GB_SHELL_SYNCOBJ = 256,
    GB_SHELL_PRESENTATION = 512,
    GB_SHELL_COLOR = 1024,
    GB_SHELL_ACTIVATION = 2048,
    GB_SHELL_OUTPUT_LAYOUT = 4096,
    GB_SHELL_POPUP = 8192,
    GB_SHELL_TABLET = 16384,
    GB_SHELL_DATA_DEVICE = 32768,
    GB_SHELL_BACKGROUND_EFFECT = 65536,
    GB_SHELL_LIVE_GLASS = 131072
};
/* Half-open rectangle in 1/120 design logical pixel coordinates (sp120). */
struct gb_sp120_rect {
    int32_t u0, v0, u1, v1;
};
struct gb_surface_presentation {
    uint64_t seconds, sequence;
    uint32_t nanoseconds, refresh_ns, flags, clock_id;
    int status;
};
struct gb_surface_config {
    gb_raster_scale raster_scale; /* Zero follows the compositor. */
    gb_raster_scale ui_scale;     /* Zero means 1.0 unless auto_ui_scale is set. */
    uint32_t width, height, preferred_width, preferred_height;
    uint32_t anchors, layer, keyboard_mode, exclusive_edge;
    enum gb_color_policy color_policy;
    bool native_face, interactive_face;
    int32_t exclusive_zone, margin_top, margin_right, margin_bottom, margin_left;
    uint8_t auto_exclusive_mode, input_region_mode, edge;
    bool accepts_input, requires_cursor, text_input, screen_hints, activation_tokens, popup_actions;
    bool autohide, auto_ui_scale;
    uint64_t reveal_ns, hide_ns;
    const char *namespace;
};
struct gb_frame {
    uint64_t ticket, geometry, content;
    uint32_t width, height, pixel_width, pixel_height;
    gb_raster_scale scale;
};
struct gb_surface_status {
    struct gb_frame geometry;
    /* frames is a nonwrapping completed-hint sequence for this surface lifetime,
     * not a presentation timestamp or a count of released buffers. */
    uint64_t commits, frames, releases, committed_content;
    uint32_t attached_buffers;
    int error;
    bool configured, dirty, rendering, frame_pending, closed;
    bool output_ready; /* Current marshalling credit for a frame commit and pending ACK. */
};

/* Borrows the connection. Its display/proxies stay on the same owner thread. */
[[nodiscard]] int gb_shell_create(struct gb_shell **out, struct gb_wayland *connection);
/* Bounded binding/retirement, called outside a prepared read. Positive means
 * work was performed. Zero may mean waiting for output credit or releases. */
[[nodiscard]] int gb_shell_progress(struct gb_shell *shell, uint32_t budget);
[[nodiscard]] int gb_shell_capabilities(struct gb_shell *shell, uint32_t *caps, bool *enumerated);
[[nodiscard]] int gb_shell_require(struct gb_shell *shell, uint32_t capabilities);
/* Formats a human-readable diagnostic naming the first missing or outdated
 * Wayland global in required (e.g., zwlr_layer_shell_v1 or wp_color_manager_v1 v3). */
int gb_shell_diagnose_missing(const struct gb_shell *shell, uint32_t required, char *buf,
                              size_t cap);
struct gb_keyboards;
/* The manager outlives the shell including device retirement. */
int gb_shell_attach_keyboards(struct gb_shell *shell, struct gb_keyboards *keyboards,
                              size_t composition_bytes);
/* Changes to the current committed target can enable/disable a focused field. */
void gb_surface_text_changed(struct gb_surface *surface);
bool gb_surface_text_available(const struct gb_surface *surface);
uint64_t gb_surface_preedit_generation(const struct gb_surface *surface);
int gb_surface_preedit_verify(const struct gb_surface *surface, struct gb_text_target target,
                              struct gb_bytes positions);
int gb_surface_preedit_size(const struct gb_surface *surface, struct gb_text_target target,
                            uint32_t *bytes, uint32_t *count);
int gb_surface_preedit_write(const struct gb_surface *surface, struct gb_text_target target,
                             uint8_t *out, uint32_t bytes);
uint32_t gb_shell_input_requirements(const struct gb_shell *shell);
uint32_t gb_shell_output_count(const struct gb_shell *shell);
uint64_t gb_shell_catalog_revision(const struct gb_shell *shell);
/* A single traversal in descending identity order for sequential consumers.
 * ENOSPC writes only count and
 * revision; it never publishes a partially filled snapshot. */
[[nodiscard]] int gb_shell_outputs(struct gb_shell *shell, struct gb_output_info *outputs,
                                   uint32_t capacity, uint32_t *count, uint64_t *revision);
/* Active outputs, including metadata still awaiting wl_output.done. Borrowed
 * strings last until the next Wayland dispatch or output removal. */
[[nodiscard]] int gb_shell_output(struct gb_shell *shell, uint32_t index,
                                  struct gb_output_info *info);
[[nodiscard]] int gb_shell_stop(struct gb_shell *shell);
[[nodiscard]] int gb_shell_destroy(struct gb_shell **shell);

struct gb_gpu_batch;

void gb_surface_face_space(const struct gb_surface *surface, uint32_t *width, uint32_t *height,
                           gb_raster_scale *backing);
void gb_surface_output_placement(const struct gb_surface *surface, uint32_t out_wl_w,
                                 uint32_t out_wl_h, double *wl_x_out, double *wl_y_out,
                                 bool *docked_out);
int gb_surface_stage_glass(struct gb_surface *surface, const struct gb_frame *frame,
                           uint64_t revision, struct gb_panel_material material, double radius,
                           struct gb_bytes elements, uint32_t hover, uint32_t press,
                           const struct gb_glass_feedback *feedback, bool cached_sdf);
int gb_surface_stage_blur(struct gb_surface *surface, const struct gb_frame *frame,
                          uint64_t revision, enum gb_material_kind kind, double radius,
                          struct gb_bytes elements, struct gb_glass_lift lift);
int gb_surface_stage_clear_blur(struct gb_surface *surface, const struct gb_frame *frame);
[[nodiscard]] int gb_surface_create(struct gb_surface **out, struct gb_shell *shell,
                                    uint64_t output, const struct gb_surface_config *config);
struct gb_popup_ticket;
/* Capture only the validated button provenance. The ticket retains the
 * native seat across a credit wait and can create at most one popup role. */
int gb_shell_popup_ticket(struct gb_shell *shell, const struct gb_pointer_frame *frame,
                          uint64_t origin, uint64_t event, struct gb_popup_ticket **out);
void gb_popup_ticket_release(struct gb_popup_ticket **ticket);
/* Exact single-step sp120 -> Wayland logical outward projection for popup anchors. */
int gb_surface_popup_anchor(const struct gb_surface *parent, struct gb_sp120_rect anchor,
                            struct gb_popup_rect *clipped);
int gb_surface_popup_check(struct gb_shell *shell, struct gb_surface *parent,
                           const struct gb_popup_ticket *ticket, struct gb_popup_policy policy,
                           struct gb_sp120_rect anchor, struct gb_popup_rect *clipped);
int gb_surface_popup_create(struct gb_surface **out, struct gb_shell *shell,
                            struct gb_surface *parent, struct gb_popup_ticket *ticket,
                            const struct gb_surface_config *config, struct gb_popup_policy policy,
                            struct gb_sp120_rect anchor);
int gb_surface_popup_reposition(struct gb_surface *popup, struct gb_sp120_rect anchor);
int gb_surface_popup_resize(struct gb_surface *popup, uint32_t width, uint32_t height,
                            struct gb_sp120_rect anchor);
uint32_t gb_surface_gpu_target(const struct gb_surface *surface, uint32_t background);
struct gb_composition_pool;
int gb_shell_prepare_composition(struct gb_shell *shell, size_t bytes, bool first_keyboard,
                                 struct gb_composition_pool **fresh);
void gb_shell_adopt_keyboards(struct gb_shell *shell, struct gb_keyboards *keys,
                              struct gb_composition_pool **pool);
void gb_shell_commit_composition(struct gb_shell *shell, size_t bytes,
                                 struct gb_composition_pool **fresh);
/* Changes the policy in place. Invalid tokens preserve the previous policy.
 * The latest compositor preference stays available even while overridden.
 * An unrepresentable current rectangle reports ERANGE in surface status;
 * logical size and scale remain current, with both physical extents zero.
 * A subsequent configure or policy change can restore drawable geometry. */
int gb_surface_set_raster_scale(struct gb_surface *surface, gb_raster_scale policy);
[[nodiscard]] int gb_surface_invalidate(struct gb_surface *surface, uint64_t content);
/* Request another buffer for the current content under the normal frame clock. */
[[nodiscard]] int gb_surface_repaint(struct gb_surface *surface);
enum gb_surface_change {
    GB_SURFACE_READY = 1,
    GB_SURFACE_MAINTENANCE = 2,
    GB_SURFACE_COMPOSITION = 4,
    GB_SURFACE_BUFFER_RELEASED = 8,
    GB_SURFACE_PRESENTATION = 16,
    GB_SURFACE_COLOR = 32,
    GB_SURFACE_FIRST_CONFIGURE = 64
};
/* Native observer only; mark queues in this callback, do not perform work or
 * destroy the surface reentrantly. Reads of the complete status are allowed. */
[[nodiscard]] int gb_surface_observe(struct gb_surface *surface, void (*notify)(void *, unsigned),
                                     void *context);
/* Ask for a compositor hint newer than an observed status.frames value.
 * 1 already has a newer hint; 0 waits on the single existing/new callback.
 * EAGAIN waits for socket credit. EINPROGRESS waits for configure or drawing.
 * A new request requires a configured, clean, non-rendering surface and makes
 * a callback-only commit: no attach, damage, raster, or buffer lease changes.
 * after from another surface/lifetime is not authority; the native caller owns
 * that identity separately. Callers must also settle their producer/view work
 * before requesting an idle hint. This API alone does not gate providers. */
[[nodiscard]] int gb_surface_pace(struct gb_surface *surface, uint64_t after);
[[nodiscard]] int gb_surface_begin_frame(struct gb_surface *surface,
                                         struct gb_surface_buffer *buffer, struct gb_frame *frame);
/* A failed/cancelled render still completes its ticket. An obsolete geometry
 * or closed view returns ESTALE without attaching. Completed content may be
 * older than the desired model, but never older than the last commit; it then
 * leaves the surface dirty, so continuous updates cannot starve presentation.
 * Frame callback and buffer release are
 * independent credits. Buffer consumption occurs only on successful commit. */
[[nodiscard]] int gb_surface_finish_frame(struct gb_surface *surface, const struct gb_frame *frame,
                                          struct gb_surface_buffer *buffer, int status);
/* Positions is the validated render result's increasing seat/rectangle list. */
int gb_surface_finish_text_frame(struct gb_surface *surface, const struct gb_frame *frame,
                                 struct gb_surface_buffer *buffer, int status,
                                 struct gb_text_target target, struct gb_cursor_rect base,
                                 struct gb_bytes positions, const struct gb_damage *damage);
[[nodiscard]] int gb_surface_get_status(const struct gb_surface *surface,
                                        struct gb_surface_status *status);
int gb_surface_set_input_rects(struct gb_surface *surface, const struct gb_sp120_rect *rects,
                               uint32_t count);
int gb_surface_set_opaque_rects(struct gb_surface *surface, const struct gb_sp120_rect *rects,
                                uint32_t count);
/* Stages exact sp120 input and opaque regions without triggering a standalone
 * wl_surface.commit. Both regions are projected once under ui_scale and emitted
 * atomically inside the next frame commit (gb_surface_finish_* /
 * gb_dmabuf_frame_finish) only when changed relative to last committed state. */
int gb_surface_stage_frame_regions(struct gb_surface *surface,
                                   const struct gb_sp120_rect *input_rects, uint32_t input_count,
                                   const struct gb_sp120_rect *opaque_rects, uint32_t opaque_count);
int gb_surface_take_presentation(struct gb_surface *surface, struct gb_surface_presentation *out);
void gb_shell_request_presentation(struct gb_shell *shell);
void gb_shell_request_output_layout(struct gb_shell *shell);
uint32_t gb_output_effective_subpixel(const struct gb_output_info *info);
uint32_t gb_surface_subpixel(const struct gb_surface *surface);
gb_raster_scale gb_output_resolve_ui_scale(const struct gb_output_info *info,
                                           gb_raster_scale policy, bool auto_ui_scale);
gb_raster_scale gb_surface_ui_scale(const struct gb_surface *surface);
uint64_t gb_shell_deadline(const struct gb_shell *shell, uint64_t upper);
int gb_shell_attach_clipboard(struct gb_shell *shell, struct gb_reactor *reactor,
                              uint64_t first_epoch);
int gb_shell_set_selection(struct gb_shell *shell, uint64_t seat_id, const uint8_t *bytes,
                           uint32_t length);
int gb_shell_paste_selection(struct gb_shell *shell, uint64_t seat_id);
[[nodiscard]] int gb_surface_close(struct gb_surface *surface);
[[nodiscard]] int gb_surface_destroy(struct gb_surface **surface);

/* One protocol pool per size-sealed arena. The file is borrowed only during
 * create; libwayland sends its own descriptor reference. The pool and shell
 * remain live until every buffer is destroyed. */
[[nodiscard]] int gb_shm_pool_create(struct gb_shm_pool **out, struct gb_shell *shell, int fd);
[[nodiscard]] int gb_shm_pool_destroy(struct gb_shm_pool **pool);
/* Creates an ARGB8888 buffer in the pool. Offset and stride are checked against
 * its sealed size and protocol integer range. Caller owns rendering/mapping;
 * no write is allowed until writable is true. */
[[nodiscard]] int gb_surface_buffer_create(struct gb_surface_buffer **out,
                                           struct gb_surface *surface, struct gb_shm_pool *pool,
                                           uint64_t offset, uint32_t width, uint32_t height,
                                           uint32_t stride);
bool gb_surface_buffer_writable(const struct gb_surface_buffer *buffer);
[[nodiscard]] int gb_surface_buffer_destroy(struct gb_surface_buffer **buffer);
#endif
