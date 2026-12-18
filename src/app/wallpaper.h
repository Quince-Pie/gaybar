#ifndef GAYBAR_APP_WALLPAPER_H
#define GAYBAR_APP_WALLPAPER_H

#include "material/optics.h"
#include "protocol/scale.h"
#include "protocol/value.h"
#include "reactor/dispatch.h"
#include "system/epoch.h"
#include "wallpaper/cache.h"
#include "wallpaper/rng.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct gb_shell;
struct gb_worker;
struct gb_gpu_capture_pool;
struct gb_wall_plan;
struct gb_wall_portal_bus;
struct gb_wall_output_state;
struct gb_wall_prewarm_watch;

struct gb_wall_backdrop_view {
    int fd;
    uint32_t pixel_width, pixel_height;
    uint32_t wl_width, wl_height;
    gb_raster_scale scale;
    uint64_t revision;
};

typedef void (*gb_wall_backdrop_fn)(void *context, uint64_t shell_identity);
typedef struct wm_backdrop_rect (*gb_wall_region_fn)(void *context, uint64_t shell_identity);

struct gb_wall_backdrop_frame {
    struct wm_backdrop_rect rect;
    uint64_t revision;
    int fd;
    uint8_t slot;
    bool dmabuf, endpoint;
};

struct gb_wall_service {
    struct gb_event_sink idle_sink;
    struct gb_reactor *reactor;
    struct gb_shell *shell;
    struct gb_epoch_allocator *epochs;
    struct gb_gpu_capture_pool *capture_pool;
    struct gb_wall_portal_bus *portal_bus;

    struct gb_worker *gpu;
    struct gb_worker *retiring_gpu;
    struct gb_worker *candidate_gpu;
    struct gb_worker *decoder;

    struct gb_wall_plan *active_plan;
    struct gb_wall_plan *staged_plan;
    struct gb_wall_output_state *outputs;
    struct gb_wall_prewarm_watch *prewarm;

    struct gb_wall_cache cache;
    struct gb_wall_rng rng;

    uint64_t owner;
    uint64_t bus_owner;
    uint64_t catalog_revision;
    uint64_t next_output_id;
    uint64_t gpu_seq;
    uint64_t candidate_gpu_seq;
    uint64_t decode_seq;
    uint64_t next_backdrop_revision;
    gb_wall_backdrop_fn on_backdrop_change;
    gb_wall_region_fn backdrop_region;
    void *backdrop_context;
    /* One bar render command may be reading a previous composition. */
    uint64_t reading_frame, reading_output;
    uint8_t reading_slot;
    bool pending_frames;
    gb_ticket gpu_idle_ticket;
    gb_ticket gpu_idle_cancel;

    uint32_t gpu_selected_index;
    uint32_t gpu_max_dim;
    uint32_t gpu_ready_materials;
    uint32_t disk_warm_materials;
    uint32_t warm_attempted_mask;
    uint32_t prewarm_failed_mask;
    uint32_t prewarm_wanted_mask;
    uint32_t reload_warm_mask;
    uint32_t candidate_selected_index;
    uint32_t candidate_max_dim;
    uint32_t candidate_ready_materials;

    int stage_dir_fd;
    int stage_error;
    int runtime_error;
    int preview_dir_fd;
    int preview_error;
    uint32_t preview_swaps;
    uint32_t preview_callbacks;
    uint8_t pending_gpu_kind;
    uint8_t pending_decode_kind;
    uint8_t pending_slot;
    uint64_t pending_gpu_output_id;
    uint64_t pending_decode_output_id;

    uint8_t *stage_raw_bytes;
    uint32_t stage_raw_len;

    bool initialized;
    bool dirty;
    bool staged;
    bool removing;
    bool stage_plan_sent;
    bool stage_plan_done;
    bool stage_gpu_init_sent;
    bool stage_gpu_ready;
    bool gpu_validated_once;
    bool gpu_idle_cancel_sent;
    bool gpu_ready;
    bool gpu_device_ready;
    bool gpu_busy;
    bool gpu_stopping;
    bool gpu_explicit_sync;
    bool gpu_has_cache_file;
    bool candidate_gpu_ready;
    bool candidate_gpu_busy;
    bool candidate_explicit_sync;
    bool candidate_has_cache_file;
    bool decoder_ready;
    bool decoder_busy;
    bool decoder_stopping;
    bool reload_warm_pending;
    bool gamemode_active;
    bool desktop_dark;
    bool preview_capture;
    bool preview_output_claimed;
    bool preview_complete;
    bool closing;
};
static_assert(offsetof(struct gb_wall_service, idle_sink) == 0);

int gb_wall_init(struct gb_wall_service *service, struct gb_reactor *reactor,
                 struct gb_shell *shell, struct gb_epoch_allocator *epochs);
int gb_wall_stage(struct gb_wall_service *service, struct gb_reactor *reactor,
                  struct gb_bytes prior, struct gb_bytes next, int directory);
int gb_wall_ready(const struct gb_wall_service *service);
int gb_wall_commit(struct gb_wall_service *service);
void gb_wall_abort(struct gb_wall_service *service);
int gb_wall_progress(struct gb_wall_service *service);
bool gb_wall_preview_done(const struct gb_wall_service *service, int *exit_error);
void gb_wall_close(struct gb_wall_service *service);
bool gb_wall_closed(const struct gb_wall_service *service);
void gb_wall_destroy(struct gb_wall_service *service);

void gb_wall_set_backdrop_hook(struct gb_wall_service *service, gb_wall_backdrop_fn fn,
                               gb_wall_region_fn region, void *context);
bool gb_wall_output_backdrop(const struct gb_wall_service *service, uint64_t shell_identity,
                             struct gb_wall_backdrop_view *out);
const struct gb_wall_backdrop_frame *gb_wall_output_frame(const struct gb_wall_service *,
                                                          uint64_t output);
/* Submit a paired wallpaper just before its bar. At the end of a turn
 * release any wallpaper whose bar could not start a draw. */
bool gb_wall_finish_frame(struct gb_wall_service *service);
int gb_wall_flush_frames(struct gb_wall_service *service, uint64_t binding);

/* Returns an owned pidfd for the sealed plan's source preflight helper. */
int gb_wall_probe_start(struct gb_bytes plan, int directory, bool allow_missing);
int gb_wall_next(struct gb_wall_service *service);
/* Wire helper retained for protocol transport unit verification. */
int gb_wall_receive_status(int fd);

#endif
