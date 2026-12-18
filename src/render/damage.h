#ifndef GAYBAR_RENDER_DAMAGE_H
#define GAYBAR_RENDER_DAMAGE_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Half-open physical pixel bounds. The bounded cover can overestimate area;
 * FULL covers the current target, and zero rectangles cover nothing. */
enum { GB_DAMAGE_RECTS = 8, GB_DAMAGE_WIRE_MAX = 4 + 16 * GB_DAMAGE_RECTS };
#define GB_DAMAGE_FULL UINT32_MAX
struct gb_damage_rect {
    int32_t l, t, r, b;
};
struct gb_damage {
    uint32_t count;
    struct gb_damage_rect rects[GB_DAMAGE_RECTS];
};
void gb_damage_add(struct gb_damage *area, struct gb_damage_rect rect);
void gb_damage_join(struct gb_damage *area, const struct gb_damage *other);
bool gb_damage_intersects(const struct gb_damage *area, struct gb_damage_rect rect);
bool gb_damage_valid(const struct gb_damage *area, uint32_t width, uint32_t height);
uint64_t gb_damage_pixels(const struct gb_damage *area, uint32_t width, uint32_t height);
void gb_damage_limit(struct gb_damage *area, uint32_t rectangles);
struct gb_damage_level;
struct gb_damage_history {
    struct gb_damage_level *levels;
    size_t bytes;
    unsigned used, capacity;
    uint64_t epoch, last, display;
};
/* A physical slot supplies its own published sequence. A surface can only
 * acknowledge the last submitted result or the already acknowledged commit.
 * Missing history requests full coverage. No history is required to render. */
void gb_damage_since(const struct gb_damage_history *h, uint64_t base,
                     const struct gb_damage *change, struct gb_damage *out);
bool gb_damage_display_base(const struct gb_damage_history *h, uint64_t base);
void gb_damage_advance(struct gb_damage_history *h, uint64_t seq, uint64_t display,
                       const struct gb_damage *change, size_t extra);
void gb_damage_history_free(struct gb_damage_history *h);
#ifdef __cplusplus
}
#endif
#endif
