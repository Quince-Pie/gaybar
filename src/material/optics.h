#ifndef GB_MATERIAL_OPTICS_H
#define GB_MATERIAL_OPTICS_H
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Half-open texel bounds in the top-left coordinate system of the output.
 * A packed source changes the row stride, never the optical coordinate space. */
struct wm_backdrop_rect {
    uint32_t x0, y0, x1, y1;
};
static_assert(sizeof(struct wm_backdrop_rect) == 16);
struct wm_backdrop_crop {
    struct wm_backdrop_rect rect;
    bool dmabuf;
};

static inline bool wm_backdrop_contains(struct wm_backdrop_rect outer,
                                        struct wm_backdrop_rect inner)
{
    return inner.x0 < inner.x1 && inner.y0 < inner.y1 && outer.x0 <= inner.x0 &&
           outer.y0 <= inner.y0 && outer.x1 >= inner.x1 && outer.y1 >= inner.y1;
}

struct wm_glass_parameters {
    float inner_amount, inner_inv_height;
    float outer_amount, outer_inv_height;
    float blur_radius_base, bleed_blur_base, fill_blur_base;
    float bleed_amount, bleed_opacity;
    float shadow_offset_y, shadow_inv_radius;
    float shadow_opacity, shadow_reach, ring_opacity;
    float face_cm[3][4], bleed_cm[3][4];
    float blur_alpha[3], blur_dist0, blur_dist1;
    float fill_lighten, fill_darken, fill_normal;
    float refraction_opacity, max_luma_complement, clamp_limit;
    float edge_spread, edge_amount, edge_bias;
    float highlight_spread, diffuse_spread;
    float live_gray, live_alpha;
    float smoothness, ovalization;
    float backdrop_scale, blur_min, blur_max, margin;
    bool highlight_enabled, dark;
};

/* The shared inner kernel reads fourteen float4s. A wallpaper glass
 * draw can carry all of them in the existing 224 bytes following its SDF. */
struct wm_optical_packet {
    float rows[14][4];
};
static_assert(sizeof(struct wm_optical_packet) == 224);

/* Dimensions and spacing are in units of the consuming distance field.
 * panel fields use device pixels, wallpaper transitions use local points. */
void wm_glass_resolve(struct wm_glass_parameters *out, bool clear, bool dark, bool active,
                      float tint, double units_per_point, double smallest, double largest,
                      double spacing);
void wm_glass_pack(struct wm_optical_packet *out, const struct wm_glass_parameters *u,
                   float units_per_point, float texels_per_unit, uint32_t width, uint32_t height);
/* The capture grid is aligned in output space, before reduction. */
float wm_glass_alignment(uint32_t levels, float capture_scale);
extern const float wm_glass_highlight_rows[2][3][4];

#ifdef __cplusplus
}
#endif
#endif
