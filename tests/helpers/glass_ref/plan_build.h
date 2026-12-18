#ifndef GAYBAR_GLASS_PLAN_BUILD_H
#define GAYBAR_GLASS_PLAN_BUILD_H

#include <stddef.h>
#include <stdint.h>

struct gb_glass_element {
    double x, y, w, h, radius;
};

struct gb_glass_build_draw;

struct gb_glass_build {
    uint32_t width, height;
    bool empty;
    bool has_capture, has_pyramid, has_sdf, has_key;
    uint32_t cap_tex_w, cap_tex_h, cap_ext_w, cap_ext_h;
    uint32_t pyr_w, pyr_h, pyr_mips;
    uint8_t pyr_copy[28];
    uint32_t sdf_tex_w, sdf_tex_h, sdf_ext_w, sdf_ext_h;
    struct gb_glass_build_draw *draws;
    uint32_t draw_count, draw_cap;
};

void gb_glass_build_free(struct gb_glass_build *plan);

int gb_glass_build_element(struct gb_glass_build *out, uint32_t width, uint32_t height,
                           const double frame[4], double radius, uint8_t style, bool dark,
                           bool active, double backing_scale);

int gb_glass_build_group(struct gb_glass_build *out, uint32_t width, uint32_t height,
                         const struct gb_glass_element *elements, size_t count, double radius,
                         uint8_t style, bool dark, bool active, double spacing,
                         double backing_scale);

int gb_glass_build_configured(struct gb_glass_build *out, uint32_t width, uint32_t height,
                              const double frame[4], double radius, uint32_t kind,
                              const void *encoded, size_t encoded_len, double scale);

/* Shrinks the plan to its observable footprint on (width, height), preserving
 * 2x2 quad lane alignment. Writes {x, y, rw, rh} to crop_out; if invisible,
 * clears draws and sets crop_out to {0, 0, 0, 0}. */
void gb_glass_build_crop(struct gb_glass_build *plan, uint32_t crop_out[4]);

/* Packs the compiled plan into a newly malloc'd GGL1 v3 byte buffer. */
int gb_glass_build_pack(const struct gb_glass_build *plan, uint8_t **bytes_out, size_t *size_out);

#endif
