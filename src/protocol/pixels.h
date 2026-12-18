#ifndef GAYBAR_PROTOCOL_PIXELS_H
#define GAYBAR_PROTOCOL_PIXELS_H
#include "pixel_format.h"
#include "value.h"
#ifdef __cplusplus
extern "C" {
#endif

/* One current immutable raster-family format. Metadata is little-endian.
 * RGBA8, ARGB8 and SRGB_RGBA16 use straight-alpha sRGB. Each 16-bit
 * channel is little-endian. BT2100_PQ_RGBA16 stores four
 * little-endian unassociated uint16 channels, BT.2020/D65 RGB with absolute
 * ST 2084 transfer, and linear coverage alpha. Every channel code is defined.
 * ARGB8 is accepted as an upload source for SNI pixmaps.
 * No host word order, pointers, theme authority or frame timing is implied. */
enum : uint32_t { GB_PIXELS_MAGIC = 0x31495047, GB_PIXELS_HEADER = 24, GB_PIXELS_RECORD = 20 };
/* Presentation selection only. A u32 count cannot contain this index. */
enum : uint32_t { GB_PIXEL_AUTO = UINT32_MAX };
struct gb_pixel_representation {
    const uint8_t *pixels;
    uint64_t bytes;
    uint32_t width, height, ordinal;
};
struct gb_pixel_family {
    const uint8_t *data;
    size_t length;
    uint32_t count;
    enum gb_pixel_order order;
};
struct gb_pixel_error {
    int error;
    uint64_t offset;
    uint32_t representation;
};
/* Establishes the complete directory: positive dimensions, exact contiguous
 * disjoint spans, strict source-ordinal order, final coverage and supported
 * format. Duplicate dimensions remain separate representations. Failure
 * preserves *out; success borrows immutable input for the view's lifetime. */
int gb_pixels_open(struct gb_pixel_family *out, const void *data, size_t length,
                   struct gb_pixel_error *error);
int gb_pixels_at(const struct gb_pixel_family *family, uint32_t index,
                 struct gb_pixel_representation *out);

struct gb_pixel_source {
    const void *owner;
    uint32_t count;
    enum gb_pixel_order order;
    /* Immutable, non-reentrant source through the encoder's final consume.
     * Entries retain original ordinals even if invalid source entries were
     * filtered upstream. This callback must not allocate or change the source. */
    int (*at)(const void *owner, uint32_t index, struct gb_pixel_representation *out);
};
struct gb_pixel_encoder {
    struct gb_pixel_source source;
    struct gb_pixel_representation current;
    uint64_t length, position, pixel_offset;
    uint32_t entry, pixel, used, offered;
    uint8_t metadata[GB_PIXELS_HEADER];
    bool loaded;
};
/* Validates source geometry once before any output; no pixel read/allocation.
 * Each later next/consume is bounded by one metadata record or pixel span.
 * Metadata and source spans are borrowed until consume. Repeated next before
 * consume returns the same bytes; zero max_bytes is invalid. Returns 1 span,
 * 0 complete, negative error. consume accepts only the exact last offer.
 * The encoded family may exceed a single provider invocation or 4 GiB. */
int gb_pixels_encode_begin(struct gb_pixel_encoder *out, const struct gb_pixel_source *source);
int gb_pixels_encode_next(struct gb_pixel_encoder *encoder, uint32_t max_bytes,
                          struct gb_bytes *out);
int gb_pixels_encode_consume(struct gb_pixel_encoder *encoder, uint32_t bytes);
/* End physical borrows between chunks. No span may be outstanding. Before the
 * next offer the source owner must supply the identical logical sequence,
 * including dimensions, payloads and ordinals, from its current storage. */
int gb_pixels_encode_detach(struct gb_pixel_encoder *encoder);
#ifdef __cplusplus
}
#endif
#endif
