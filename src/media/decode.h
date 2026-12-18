#ifndef GAYBAR_MEDIA_DECODE_H
#define GAYBAR_MEDIA_DECODE_H
#include "../protocol/pixel_format.h"
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* All borrows end at return. Dimensions describe the oriented output. The
 * initial writable plane has the same pixel count and receives tightly packed
 * the selected straight-alpha sample format in encoded row order. The owner can defer final file
 * allocation until the orientation step. Scratch is aligned for uint32_t.
 * A failed allocation permits a smaller request. Publication requires success. */
struct gb_media_plane {
    void *pixels;
    uint8_t *scratch;
    size_t decode_budget;
    /* After the codec releases its workspace, request either a new final
     * plane (the previous pixels remain readable), or the original plane with
     * a zero-or-more-byte permutation bitmap. Both borrows end at return. */
    int (*orient_plane)(void *owner, size_t bitmap_bytes, void **destination, uint8_t **bitmap);
};
typedef int (*gb_media_allocate)(void *owner, uint32_t width, uint32_t height,
                                 enum gb_pixel_order order, size_t scratch, bool defer_file,
                                 struct gb_media_plane *plane);
typedef int gb_media_decoder(const void *bytes, size_t length, gb_media_allocate allocate,
                             void *owner);
typedef int gb_media_sized_decoder(const void *bytes, size_t length, uint32_t target_width,
                                   uint32_t target_height, gb_media_allocate allocate, void *owner);
gb_media_decoder gb_media_decode;
gb_media_sized_decoder gb_media_decode_sized;
int gb_media_svg_probe(const void *bytes, size_t length, double *width, double *height);
int gb_media_svg_rasterize(const void *bytes, size_t length, uint32_t width, uint32_t height,
                           void *rgba_pixels, size_t row_bytes);
#ifdef __cplusplus
}
#endif
#endif
