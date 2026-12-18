#ifndef GAYBAR_RENDER_TEXT_H
#define GAYBAR_RENDER_TEXT_H
#include "material/optics.h"
#include "protocol/material.h"
#include "protocol/scale.h"
#include "protocol/value.h"
#ifdef __cplusplus
extern "C" {
#endif

enum {
    GB_TEXT_RTL = 1,
    GB_TEXT_SUBPIXEL = 2,
    GB_TEXT_DECORATION_FOREGROUND = 4,
    GB_TEXT_DECORATION_THROUGH = 8,
    GB_TEXT_FALLBACK = 16,
    GB_TEXT_SYNTHESIS = 32,
    GB_TEXT_SOFT_HYPHENS = 64,
    GB_TEXT_FLAGS = 127
};
enum { GB_TEXT_EDGING_NONE = 0, GB_TEXT_EDGING_GRAYSCALE = 1, GB_TEXT_EDGING_SUBPIXEL = 2 };
enum gb_subpixel_layout : uint32_t {
    GB_SUBPIXEL_UNKNOWN = 0,
    GB_SUBPIXEL_NONE = 1,
    GB_SUBPIXEL_HORIZONTAL_RGB = 2,
    GB_SUBPIXEL_HORIZONTAL_BGR = 3,
    GB_SUBPIXEL_VERTICAL_RGB = 4,
    GB_SUBPIXEL_VERTICAL_BGR = 5
};
/* Library-native scalar precision. Variable values are canonical encoded spans:
 * families = repeated LE u32 byte length + UTF-8; features = sorted unique
 * (OpenType tag u32, value u32), variations = (tag u32, f32 bits), and palette
 * overrides = (entry u32, sRGB ARGB u32). Tags use the OpenType big-endian numeric
 * value, encoded LE on transport. These spans are borrowed, never native structs
 * on the wire. Locale/ellipsis are UTF-8; an empty ellipsis disables it. */
struct gb_text_style {
    float size, letter_spacing, word_spacing, line_height, baseline_shift, decoration_thickness;
    uint32_t foreground, decoration_color, weight, width, slant, hinting, edging, align;
    uint32_t flags, lines, decoration, decoration_style, palette, optical_sizing;
    struct gb_bytes families, locale, ellipsis, features, variations, palette_overrides;
};
struct gb_surface_backdrop {
    int fd;
    uint64_t revision;
    uint32_t wall_px_w, wall_px_h;
    uint32_t wall_wl_w, wall_wl_h;
    gb_raster_scale wall_scale;
    double bar_wl_x, bar_wl_y;
};
/* Both the producer's crop and the renderer's taps use the actual 24.8
 * viewport extents, including the implicit full-buffer source. */
struct gb_backdrop_transform {
    double x, y, sx, sy;
};
static inline double gb_backdrop_extent(gb_raster_scale scale, uint32_t wl, uint32_t px)
{
    int32_t source = gb_scale_source_extent(scale, wl, px);
    return source ? (double)source / 256. : (double)px;
}
static inline struct gb_backdrop_transform gb_backdrop_map(const struct gb_surface_backdrop *b,
                                                           gb_raster_scale backing, uint32_t w,
                                                           uint32_t h, uint32_t pw, uint32_t ph)
{
    double dx = gb_backdrop_extent(b->wall_scale, b->wall_wl_w, b->wall_px_w) / b->wall_wl_w;
    double dy = gb_backdrop_extent(b->wall_scale, b->wall_wl_h, b->wall_px_h) / b->wall_wl_h;
    struct gb_backdrop_transform t = {b->bar_wl_x * dx, b->bar_wl_y * dy,
                                      (w / gb_backdrop_extent(backing, w, pw)) * dx,
                                      (h / gb_backdrop_extent(backing, h, ph)) * dy};
    return t;
}
struct gb_surface_face {
    struct gb_panel_material material;
    struct gb_glass_feedback feedback;
    gb_raster_scale backing, ui_scale;
    uint32_t width, height;
    bool layout, interactive, delegated,
        cached_sdf;           /* Cache phase is resolved locally by the worker. */
    size_t budget;            /* Worker-side transient allowance. */
    struct gb_bytes elements; /* Admitted, immutable static group from the scene image. */
    struct gb_surface_backdrop backdrop; /* Worker-side bound output wallpaper backdrop. */
    struct wm_backdrop_crop crop;        /* Packed frame-local source, zero for a full snapshot. */
};
struct gb_text_geometry {
    uint64_t offset, identity;
    uint32_t width, height, pixel_width, pixel_height, stride;
    gb_raster_scale scale;
    uint32_t background;
    float padding;
    struct gb_surface_face face;
};
struct gb_text_style gb_text_style_default(void);
/* Native scene text: a shared canonical style profile, a separate UTF-8 span,
 * and a run identity. The scene owner retains the descriptor and both spans. */
struct gb_text_run {
    struct gb_bytes profile, text;
    uint64_t identity;
};
enum { GB_TEXT_PROFILE = 0x31505447, GB_TEXT_PROFILE_HEADER = 112 }; /* GTP1 */
int gb_text_geometry_validate(const struct gb_text_geometry *geometry);
/* Wire admission derives both physical dimensions and checks the complete
 * target. Failure preserves the caller's dimensions. */
int gb_text_geometry_resolve(struct gb_text_geometry *geometry);
/* Checked once when building a retained style prefix. Failure leaves output and
 * length unchanged. Encoded storage must be disjoint from all borrowed spans.
 * Text itself is appended/borrowed separately; the renderer validates it. */
int gb_text_prefix_size(const struct gb_text_style *style, uint32_t *length);
int gb_text_prefix_write(const struct gb_text_style *style, uint32_t text_bytes, uint8_t *output,
                         uint32_t capacity, uint32_t *length);
/* GTP1 contains typography only: no arena geometry, identity, scale or text.
 * Its canonical variable spans have the same order as the paragraph encoder. */
int gb_text_profile_size(const struct gb_text_style *style, uint32_t *length);
int gb_text_profile_write(const struct gb_text_style *style, uint8_t *output, uint32_t capacity,
                          uint32_t *length);
int gb_text_run_validate(const struct gb_text_run *run);
/* Scalar/boundary decoding only, like gb_text_decode; canonical variable data
 * is validated by gb_text_prefix_size or gb_text_run_validate on admission. */
int gb_text_profile_decode(struct gb_bytes profile, struct gb_text_style *style);
/* Geometry is supplied per output. This validates the exact raster extents
 * before changing the header. */
int gb_text_place(uint8_t *header, const struct gb_text_geometry *geometry);
int gb_text_place_subpixel(uint8_t *header, uint32_t subpixel);
bool gb_text_header_subpixel(const uint8_t *header, uint32_t *out);
/* Decode scalar fields and byte boundaries. This is not a Unicode/canonical
 * variable-data validator: call gb_text_prefix_size on the decoded style before
 * admitting a new style, and validate text before shaping. Cache equality can
 * reuse those established facts. Outputs must be separate from each other and
 * the input image; decoded spans borrow that image. */
int gb_text_decode(const uint8_t *bytes, uint32_t length, struct gb_text_style *style,
                   struct gb_text_geometry *geometry, struct gb_bytes *text);

#ifdef __cplusplus
}
#endif
#endif
