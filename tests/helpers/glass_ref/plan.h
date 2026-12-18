#ifndef GAYBAR_GLASS_PLAN_H
#define GAYBAR_GLASS_PLAN_H
#include "raster.h"

/* Sealed renderer input. Little-endian GGL1 stores only draw geometry and
 * uniforms. No program, backdrop pixels, Apple binaries or machine pointers
 * cross the preparation boundary. The caller owns the bytes until retirement. */
struct gb_glass_record {
    uint32_t shader, count, scissor[4];
    float viewport[4];
    uint32_t vertices[2], indices[2], uniforms[5][2];
};
static_assert(sizeof(struct gb_glass_record) == 96);
struct gb_glass_plan {
    uint32_t width, height, capture_width, capture_height;
    VkExtent2D capture_extent, sdf_size, sdf_extent;
    struct gb_glass_pyramid pyramid;
    uint32_t capture_count, sdf_count, key_count, final_count, arena_size;
    const uint8_t *records, *arena;
};
int gb_glass_plan_open(struct gb_glass_plan *out, const void *source, size_t bytes);
void gb_glass_plan_record(const struct gb_glass_plan *p, uint32_t i, struct gb_glass_record *out);
#endif
