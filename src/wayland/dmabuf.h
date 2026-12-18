#ifndef GAYBAR_WAYLAND_DMABUF_H
#define GAYBAR_WAYLAND_DMABUF_H
#include "gpu/capture.h"
#include "gpu/vulkan.h"
#include "shell.h"
struct gb_dmabuf_view;
struct gb_dmabuf_import;
void gb_shell_request_gpu(struct gb_shell *shell, bool presentation);
/* A v6 feedback object and a v1 explicit-sync surface, scoped to this exact
 * layer surface. The optional protocol managers are bound only on demand. */
int gb_dmabuf_view_create(struct gb_dmabuf_view **out, struct gb_surface *surface,
                          struct gb_gpu_capture_pool *pool, uint32_t packet_bytes);
/* Wallpaper view: requires zwp_linux_dmabuf_v1 and uses wp_linux_drm_syncobj_v1
 * when advertised by the compositor, falling back to DMA-BUF fence + wl_buffer.release
 * on compositors without explicit-sync protocol (such as Niri 26.04). */
int gb_dmabuf_wallpaper_view_create(struct gb_dmabuf_view **out, struct gb_surface *surface,
                                    struct gb_gpu_capture_pool *pool, uint32_t packet_bytes,
                                    bool *explicit_sync);
int gb_dmabuf_wallpaper_view_disable_explicit(struct gb_dmabuf_view *view);
int gb_dmabuf_wallpaper_import_arm_implicit(struct gb_dmabuf_import *import,
                                            void (*available)(void *), void *ctx);
int gb_dmabuf_wallpaper_begin(struct gb_dmabuf_import *import);
void gb_dmabuf_wallpaper_cancel(struct gb_dmabuf_import *import);
int gb_dmabuf_wallpaper_commit(struct gb_dmabuf_import *import, const struct gb_frame *frame,
                               uint64_t generation, uint64_t acquire_point, uint64_t release_point,
                               bool request_frame, const struct gb_damage *damage);
const char *gb_dmabuf_output_name(const struct gb_dmabuf_view *v);
const struct gb_gpu_capture *gb_dmabuf_view_feedback(const struct gb_dmabuf_view *view);
int gb_dmabuf_view_destroy(struct gb_dmabuf_view **view);
/* Asynchronous create. fd is borrowed through return. A compositor 'failed'
 * is a candidate-local rejection. Every plane references the same dedicated
 * allocation with its exact reported offset, stride and modifier. */
int gb_dmabuf_import_create(struct gb_dmabuf_import **out, struct gb_dmabuf_view *view,
                            const struct gb_gpu_image_info *info, int fd);
int gb_dmabuf_import_status(const struct gb_dmabuf_import *import);
int gb_dmabuf_import_timeline(struct gb_dmabuf_import *import, bool acquire, int fd);
struct gb_gpu_presentation {
    uint64_t seconds, sequence;
    uint32_t nanoseconds, refresh_ns, flags, clock_id;
    int status;
    bool output_reported, requested_output, released;
};
/* Attach this initialized image once, with independent acquire/release DRM
 * timelines. release_event is a borrowed nonblocking DRM eventfd armed on
 * exactly release_point. A retained one-shot raw-ring watch owns the import
 * through positive observation. Presentation feedback is tracked separately. */
int gb_dmabuf_import_present(struct gb_dmabuf_import *image, const struct gb_frame *geometry,
                             uint64_t feedback_generation, uint64_t acquire_point,
                             uint64_t release_point, struct gb_reactor *reactor, uint64_t owner,
                             int release_event);
struct gb_gpu_display_stats {
    uint64_t presented, discarded, unsampled, abandoned;
};
struct gb_gpu_display_stats gb_dmabuf_view_stats(const struct gb_dmabuf_view *v);
/* A slot owns one persistent multishot ring read on a nonblocking eventfd. Every submitted
 * frame contributes exactly one GPU and one compositor timeline signal. */
int gb_dmabuf_import_completion(struct gb_dmabuf_import *image, struct gb_reactor *reactor,
                                uint64_t owner, int fd, void (*available)(void *), void *ctx);
bool gb_dmabuf_import_writable(const struct gb_dmabuf_import *image);
/* After producer retirement, observe the exact compositor release independently
 * of its producer's fence. The import remains charged and can never be reused. */
int gb_dmabuf_import_loss_release(struct gb_dmabuf_import *image, uint64_t point, int eventfd);
bool gb_dmabuf_import_needs_loss_release(const struct gb_dmabuf_import *image);
void gb_dmabuf_import_check_credit(struct gb_dmabuf_import *image);
bool gb_dmabuf_import_check_due(const struct gb_dmabuf_import *image, bool both);
int gb_dmabuf_frame_begin(struct gb_dmabuf_import *image, uint64_t generation,
                          struct gb_frame *frame);
int gb_dmabuf_frame_finish(struct gb_dmabuf_import *image, const struct gb_frame *frame,
                           uint64_t generation, uint64_t point, int outcome,
                           struct gb_text_target text, struct gb_cursor_rect base,
                           struct gb_bytes positions, const struct gb_damage *damage);
int gb_dmabuf_import_receipt(const struct gb_dmabuf_import *image,
                             struct gb_gpu_presentation *receipt);
int gb_dmabuf_import_destroy(struct gb_dmabuf_import **import);
#endif
