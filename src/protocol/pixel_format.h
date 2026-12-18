#ifndef GAYBAR_PROTOCOL_PIXEL_FORMAT_H
#define GAYBAR_PROTOCOL_PIXEL_FORMAT_H
#include <stdint.h>
enum gb_pixel_order : uint32_t {
    GB_PIXELS_RGBA8 = 1,
    GB_PIXELS_ARGB8 = 2,
    GB_PIXELS_BT2100_PQ_RGBA16 = 3,
    GB_PIXELS_SRGB_RGBA16 = 4
};
static inline bool gb_pixel_canonical(enum gb_pixel_order order)
{
    return order == GB_PIXELS_RGBA8 || order == GB_PIXELS_BT2100_PQ_RGBA16 ||
           order == GB_PIXELS_SRGB_RGBA16;
}
static inline unsigned gb_pixel_size(enum gb_pixel_order order)
{
    return order == GB_PIXELS_BT2100_PQ_RGBA16 || order == GB_PIXELS_SRGB_RGBA16 ? 8u : 4u;
}
#endif
