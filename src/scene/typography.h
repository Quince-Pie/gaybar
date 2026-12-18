#ifndef GAYBAR_SCENE_TYPOGRAPHY_H
#define GAYBAR_SCENE_TYPOGRAPHY_H
#include "cascade.h"
#include "render/text.h"
#include "style_reader.h"
#ifdef __cplusplus
extern "C" {
#endif

#ifndef GAYBAR_LINEAR_COLOR_DEFINED
#define GAYBAR_LINEAR_COLOR_DEFINED
/* Unpremultiplied linear sRGB (D65, 1.0 = SDR diffuse white 203 cd/m²).
 * Signed channels preserve wide-gamut Display-P3 / Rec.2020 / OKLCH primaries
 * in F16 working surfaces; values > 1.0 preserve HDR headroom. */
struct gb_linear_color {
    float r, g, b, a;
};
#endif

struct gb_typography;
bool gb_typography_property(struct gb_bytes name);
/* Shared color syntax for native style domains: transparent, CSS hex
 * #RGB/#RGBA/#RRGGBB/#RRGGBBAA, rgb()/rgba(), oklch(), and color(srgb |
 * srgb-linear | display-p3 | rec2020 | rec2020-linear ...). */
int gb_style_color(struct gb_config_value value, uint32_t *color);
int gb_style_linear_color(struct gb_config_value value, struct gb_linear_color *linear,
                          uint32_t *srgb_argb, bool *wide_or_hdr);
void gb_typography_linear_colors(const struct gb_typography *typography,
                                 struct gb_linear_color *foreground,
                                 struct gb_linear_color *decoration, bool *foreground_wide,
                                 bool *decoration_wide);
enum gb_typography_field {
    GB_TYPO_BASELINE,
    GB_TYPO_DECORATION_COLOR,
    GB_TYPO_DECORATION_MODE,
    GB_TYPO_DECORATION_STYLE,
    GB_TYPO_DECORATION_THICKNESS,
    GB_TYPO_DECORATIONS,
    GB_TYPO_DIRECTION,
    GB_TYPO_ELLIPSIS,
    GB_TYPO_FEATURES,
    GB_TYPO_FALLBACK,
    GB_TYPO_FAMILY,
    GB_TYPO_HINTING,
    GB_TYPO_OPTICAL,
    GB_TYPO_PALETTE,
    GB_TYPO_SIZE,
    GB_TYPO_SLANT,
    GB_TYPO_SYNTHESIS,
    GB_TYPO_WEIGHT,
    GB_TYPO_WIDTH,
    GB_TYPO_FOREGROUND,
    GB_TYPO_LETTER_SPACING,
    GB_TYPO_LINE_HEIGHT,
    GB_TYPO_LOCALE,
    GB_TYPO_LINES,
    GB_TYPO_PALETTE_OVERRIDES,
    GB_TYPO_SOFT_HYPHENS,
    GB_TYPO_SUBPIXEL,
    GB_TYPO_ALIGN,
    GB_TYPO_EDGING,
    GB_TYPO_VARIATIONS,
    GB_TYPO_WORD_SPACING,
    GB_TYPO_COUNT
};
struct gb_typography_origin {
    uint32_t usage, value;
};
/* Compiles the typography domain of a prepared element cascade. Unknown
 * properties are exported for other preflight domains; they are not accepted
 * runtime effects. The caller must account for every unclaimed property before
 * publishing a renderer-ready scene. A parent contributes computed inherited
 * properties; its original variable scopes belong in tokens-only cascade layers.
 * Baseline shift, max-lines and ellipsis reset unless explicitly inherited.
 * {inherit=true}, {initial=true}, {unset=true} are unambiguous typed controls.
 * All strings/arrays in the result are owned. Failed construction leaves *out
 * unchanged. Quota includes temporary parsing arrays and owned capacities,
 * excluding shared declarations/cascade and allocator bookkeeping. The cascade
 * adapter resolves every winning property before domain classification. */
[[nodiscard]] int gb_typography_create(struct gb_typography **out, struct gb_style_cascade *cascade,
                                       const struct gb_typography *parent, size_t budget,
                                       struct gb_style_error *error);
/* Synchronous prepared-value reader. The result retains declarations only; no
 * reader/context/parent borrow survives the call. */
[[nodiscard]] int gb_typography_prepare(struct gb_typography **out,
                                        const struct gb_style_reader *reader,
                                        const struct gb_typography *parent, size_t budget,
                                        struct gb_style_error *error);
void gb_typography_destroy(struct gb_typography **typography);
const struct gb_text_style *gb_typography_style(const struct gb_typography *typography);
size_t gb_typography_allocation(const struct gb_typography *typography);
const uint32_t *gb_typography_unclaimed(const struct gb_typography *typography, uint32_t *count);
[[nodiscard]] int gb_typography_origin(const struct gb_typography *typography,
                                       enum gb_typography_field field,
                                       struct gb_typography_origin *origin);
#ifdef __cplusplus
}
#endif
#endif
