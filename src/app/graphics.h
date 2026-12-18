#ifndef GAYBAR_APP_GRAPHICS_H
#define GAYBAR_APP_GRAPHICS_H
#include "wayland/dmabuf.h"
#include "worker/supervisor.h"
struct gb_graphics;
struct gb_graphics_view;
struct gb_graphics_slot;
struct gb_graphics_stats {
    uint64_t allocated, peak, imports, reuses, retired, evicted, presented, discarded, unsampled,
        abandoned;
    uint64_t producer_checks, release_witnesses;
};
int gb_graphics_create(struct gb_graphics **out, struct gb_reactor *r, struct gb_worker *worker,
                       uint64_t owner, uint64_t bytes, size_t metadata_bytes, uint32_t slots);
int gb_graphics_view_open(struct gb_graphics_view **out, struct gb_graphics *g,
                          struct gb_surface *surface, uint64_t identity, uint32_t background,
                          void (*wake)(void *, bool), bool (*can_render)(void *, uint64_t),
                          void (*lost)(void *, bool, int), void *ctx);
int gb_graphics_device_lost(struct gb_graphics *graphics, uint64_t renderer, uint64_t epoch);
int gb_graphics_recover_due(struct gb_graphics *graphics);
uint64_t gb_graphics_retry_deadline(const struct gb_graphics *graphics);
bool gb_graphics_slot_failed(const struct gb_graphics_slot *slot);
int gb_graphics_bad_fence(struct gb_graphics_slot *slot, uint64_t identity, uint64_t point,
                          int error);
bool gb_graphics_compacting(const struct gb_graphics_view *view);
void gb_graphics_stage_view(struct gb_graphics_view *view, bool staged);
bool gb_graphics_short_of_storage(const struct gb_graphics_view *view);
bool gb_graphics_writable(const struct gb_graphics_view *view, const struct gb_frame *frame);
int gb_graphics_set_nodes(struct gb_graphics_view *view, const struct gb_bytes nodes[2]);
int gb_graphics_set_color(struct gb_graphics_view *view, uint32_t target);
bool gb_graphics_retry_idle(struct gb_graphics *g);
bool gb_graphics_busy(const struct gb_graphics *g);
bool gb_graphics_has_views(const struct gb_graphics *g);
void gb_graphics_closed(struct gb_graphics *g);
int gb_graphics_reply(struct gb_graphics *g, const struct gb_worker_notice *notice);
int gb_graphics_maintain(struct gb_graphics_view **view, const struct gb_surface_status *status,
                         bool worker_available, bool shutdown);
uint64_t gb_graphics_generation(const struct gb_graphics_view *v);
uint64_t gb_graphics_revision(const struct gb_graphics_view *v);
int gb_graphics_select(struct gb_graphics_view *v, const struct gb_frame *frame,
                       struct gb_graphics_slot **out);
int gb_graphics_begin(struct gb_graphics_slot *slot, struct gb_frame *frame, uint64_t *id);
uint64_t gb_graphics_buffer_sequence(const struct gb_graphics_slot *slot);
bool gb_graphics_slot_current(const struct gb_graphics_slot *slot);
int gb_graphics_finish(struct gb_graphics_slot *slot, const struct gb_frame *frame, uint64_t point,
                       int outcome, struct gb_text_target text, struct gb_cursor_rect base,
                       struct gb_bytes positions, const struct gb_damage *damage);
struct gb_graphics_stats gb_graphics_stats(const struct gb_graphics *g);
const char *gb_graphics_refusal(const struct gb_graphics *g);
int gb_graphics_destroy(struct gb_graphics **p);
#endif
