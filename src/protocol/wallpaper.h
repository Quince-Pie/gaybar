#ifndef GAYBAR_PROTOCOL_WALLPAPER_H
#define GAYBAR_PROTOCOL_WALLPAPER_H
#include "value.h"
#include <math.h>
#include <string.h>

/* The native wallpaper worker and config compiler share this little-endian
 * sealed format. All lengths include the final NUL. Records may be unaligned. */
enum { GB_WALLPAPER_MAGIC = 0x32505747 };
enum {
    GB_WALL_PREPARE = 1,
    GB_WALL_COMMIT,
    GB_WALL_ABORT,
    GB_WALL_NEXT,
    GB_WALL_REPLACE,
    GB_WALL_PRESENT
};
enum { GB_WALL_SHUFFLE = 1, GB_WALL_GAME = 2, GB_WALL_TRANSITION = 4, GB_WALL_TINT = 8 };
struct gb_wall_header {
    uint32_t magic, bytes, outputs, device_bytes;
};
struct gb_wall_output {
    uint64_t interval_ns, duration_ns;
    uint32_t name_bytes, images;
    uint8_t tint[4], flags, style, appearance, motion;
    float tint_amount;
    uint32_t reserved;
};
struct gb_wall_image {
    uint32_t path_bytes;
    uint8_t fit, crop, reserved[2];
};
static_assert(sizeof(struct gb_wall_header) == 16 && sizeof(struct gb_wall_output) == 40 &&
              sizeof(struct gb_wall_image) == 8);
static inline bool gb_wall_take(struct gb_bytes *cursor, void *out, size_t n)
{
    if (n > cursor->length)
        return false;
    memcpy(out, cursor->data, n);
    cursor->data += n;
    cursor->length -= (uint32_t)n;
    return true;
}
static inline const char *gb_wall_string(struct gb_bytes *cursor, uint32_t n)
{
    if (n < 2 || n > cursor->length || cursor->data[n - 1] || memchr(cursor->data, 0, n - 1))
        return nullptr;
    const char *out = (const char *)cursor->data;
    cursor->data += n;
    cursor->length -= n;
    return out;
}
static inline bool gb_wall_valid(struct gb_bytes bytes)
{
    struct gb_wall_header h;
    uint32_t length = bytes.length;
    if (!gb_wall_take(&bytes, &h, sizeof(h)) || h.magic != GB_WALLPAPER_MAGIC ||
        h.bytes != length || !h.outputs || !gb_wall_string(&bytes, h.device_bytes))
        return false;
    for (uint32_t i = 0; i < h.outputs; ++i) {
        struct gb_wall_output o;
        if (!gb_wall_take(&bytes, &o, sizeof(o)) || !o.images || !o.duration_ns || o.flags > 15 ||
            o.style > 1 || o.appearance > 2 || o.motion > 1 || o.reserved ||
            !isfinite(o.tint_amount) || o.tint_amount < 0.f || o.tint_amount > 1.f ||
            !gb_wall_string(&bytes, o.name_bytes))
            return false;
        for (uint32_t k = 0; k < o.images; ++k) {
            struct gb_wall_image im;
            if (!gb_wall_take(&bytes, &im, sizeof(im)) || im.fit > 2 || im.crop > 4 ||
                (im.fit && im.crop) || im.reserved[0] || im.reserved[1] ||
                !gb_wall_string(&bytes, im.path_bytes))
                return false;
        }
    }
    return !bytes.length;
}
#endif
