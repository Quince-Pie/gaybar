#ifndef GAYBAR_PROTOCOL_CARET_H
#define GAYBAR_PROTOCOL_CARET_H
#include "worker/wire.h"
#include <stdint.h>
/* Stable text-run identity, a UTF-8 insertion boundary and explicitly
 * requested trailing blank cells. Identity zero means no visible anchor. */
struct gb_text_anchor {
    uint64_t identity;
    uint32_t byte, spaces;
};
struct gb_cursor_rect {
    int32_t x, y, width, height;
};
static inline void gb_cursor_rect_write(uint8_t *p, struct gb_cursor_rect r)
{
    gb_put_u32(p, (uint32_t)r.x);
    gb_put_u32(p + 4, (uint32_t)r.y);
    gb_put_u32(p + 8, (uint32_t)r.width);
    gb_put_u32(p + 12, (uint32_t)r.height);
}
static inline struct gb_cursor_rect gb_cursor_rect_read(const uint8_t *p)
{
    struct gb_cursor_rect r = {(int32_t)gb_get_u32(p), (int32_t)gb_get_u32(p + 4),
                               (int32_t)gb_get_u32(p + 8), (int32_t)gb_get_u32(p + 12)};
    return r;
}
static inline bool gb_cursor_rect_valid(struct gb_cursor_rect r)
{
    return (r.width > 0 && r.height > 0) || (!r.x && !r.y && !r.width && !r.height);
}
#endif
