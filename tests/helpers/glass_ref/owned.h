#ifndef GAYBAR_GLASS_OWNED_H
#define GAYBAR_GLASS_OWNED_H
#include <stddef.h>
#include <stdint.h>

struct gb_glass_device;
struct gb_gpu_offer;

struct gb_glass_dmabuf_plane {
    uint32_t offset, stride;
};

struct gb_glass_dmabuf_info {
    uint64_t sampler_dev;
    uint64_t modifier;
    uint32_t format, plane_count;
    struct gb_glass_dmabuf_plane planes[4];
};
static_assert(sizeof(struct gb_glass_dmabuf_info) == 56);

/* One serial worker owns the device and lazily compiled pipelines across jobs.
 * Per-image resources and the memory budget belong to the individual render. */
int gb_glass_owned_render(struct gb_glass_device **device, const void *program, size_t program_size,
                          const uint8_t *backdrop, uint8_t *out, size_t pixel_bytes,
                          uint64_t budget);

int gb_glass_owned_render_strided(struct gb_glass_device **device, const void *program,
                                  size_t program_size, uint8_t *base, size_t base_bytes,
                                  uint32_t row_pixels, uint32_t x, uint32_t y, uint64_t budget);

int gb_glass_owned_render_dmabuf(struct gb_glass_device **device, const void *program,
                                 size_t program_size, const uint8_t *pixels, uint32_t full_w,
                                 uint32_t full_h, uint32_t x, uint32_t y, uint64_t budget,
                                 const struct gb_gpu_offer *offer, int *dmabuf_fd_out,
                                 struct gb_glass_dmabuf_info *info_out);

/* Return an owned, size-sealed wl_shm pool on success or a negative errno. */
int gb_glass_owned_pool(struct gb_glass_device **device, const void *program, size_t program_size,
                        const uint8_t *backdrop, size_t pixel_bytes, uint64_t budget);
void gb_glass_owned_close(struct gb_glass_device **device);
#endif
