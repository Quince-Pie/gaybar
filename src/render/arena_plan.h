#ifndef GAYBAR_RENDER_ARENA_PLAN_H
#define GAYBAR_RENDER_ARENA_PLAN_H
#include "arena.h"
#include <errno.h>
/* All occupied spans are in address order. A window includes the free gaps
 * up to its adjacent surviving slots. Once a left boundary fits, extending
 * its right boundary only increases cost. A pinned span closes that region.
 * Rank by charged bytes, then buffer count, then lowest address. */
static inline int gb_pixel_extent_plan(const struct gb_pixel_extent *first, uint32_t capacity,
                                       uint64_t need, gb_pixel_available_fn available,
                                       void *context, struct gb_pixel_window *out)
{
    if (need > capacity)
        return -ENOSPC;
    const struct gb_pixel_extent *left = first;
    uint32_t begin = 0, bytes = 0, count = 0, best_bytes = UINT32_MAX, best_count = 0;
    struct gb_pixel_window best = {};
    for (const struct gb_pixel_extent *right = first;; right = right->next) {
        uint32_t end = right ? right->begin : capacity;
        while (end - begin >= need) {
            if (bytes < best_bytes || (bytes == best_bytes && count < best_count)) {
                best = (struct gb_pixel_window){left, right};
                best_bytes = bytes;
                best_count = count;
            }
            if (left == right) {
                *out = best;
                return 0;
            }
            bytes -= left->end - left->begin;
            --count;
            begin = left->end;
            left = left->next;
        }
        if (!right)
            break;
        if (right->cache && available(context, right->cache)) {
            bytes += right->end - right->begin;
            ++count;
        } else {
            left = right->next;
            begin = right->end;
            bytes = count = 0;
        }
    }
    if (best_bytes == UINT32_MAX)
        return -ENOBUFS;
    *out = best;
    return 0;
}
#endif
