#ifndef GAYBAR_RENDER_ARENA_H
#define GAYBAR_RENDER_ARENA_H
#include <stddef.h>
#include <stdint.h>
struct gb_pixel_arena;
struct gb_pixel_slot;
struct gb_pixel_layout {
    uint64_t offset, bytes;
    uint32_t width, height, stride;
    void *control;
};
[[nodiscard]] int gb_pixel_arena_create(struct gb_pixel_arena **arena, uint64_t bytes);
int gb_pixel_arena_fd(const struct gb_pixel_arena *arena);
/* The arena owns a complete address-ordered extent directory. Links, positive
 * disjoint byte ranges and cache identities survive until allocation/free.
 * The callback inspects current leases and must not change them during the
 * call. The minimum-cost window contains only reclaimable owners. A normal
 * allocate without a cache owner is pinned. Consumption of the selected
 * half-open range must precede the next arena mutation. */
struct gb_pixel_extent {
    struct gb_pixel_extent *next;
    void *cache;
    uint32_t begin, end;
};
struct gb_pixel_window {
    const struct gb_pixel_extent *first, *after;
};
typedef bool (*gb_pixel_available_fn)(void *context, void *cache);
int gb_pixel_arena_plan(struct gb_pixel_arena *arena, uint64_t need,
                        gb_pixel_available_fn available, void *context,
                        struct gb_pixel_window *out);
/* When supplied, required_bytes receives the checked image footprint, including
 * the control prefix, before any capacity decision or storage mutation. */
int gb_pixel_allocate_cached(struct gb_pixel_arena *arena, uint32_t width, uint32_t height,
                             void *cache, struct gb_pixel_slot **out, uint64_t *required_bytes);
[[nodiscard]] int gb_pixel_allocate(struct gb_pixel_arena *arena, uint32_t width, uint32_t height,
                                    struct gb_pixel_slot **slot);
[[nodiscard]] int gb_pixel_layout(const struct gb_pixel_slot *slot, struct gb_pixel_layout *layout);
/* Caller must first end renderer and compositor leases. Mapping-release errors
 * retain the slot for retry. A backing-page reclamation error consumes it;
 * inspect the returned handle and never retry a consumed slot. */
[[nodiscard]] int gb_pixel_free(struct gb_pixel_slot **slot);
[[nodiscard]] int gb_pixel_arena_destroy(struct gb_pixel_arena **arena);
#endif
