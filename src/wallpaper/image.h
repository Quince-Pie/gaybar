#ifndef GAYBAR_WALLPAPER_IMAGE_H
#define GAYBAR_WALLPAPER_IMAGE_H

#include <stddef.h>
#include <stdint.h>

enum gb_image_fit : uint8_t {
    GB_IMAGE_FILL = 0,
    GB_IMAGE_FIT = 1,
    GB_IMAGE_STRETCH = 2,
};

enum gb_image_crop : uint8_t {
    GB_IMAGE_CROP_CENTRE = 0,
    GB_IMAGE_CROP_ATTENTION = 1,
    GB_IMAGE_CROP_ENTROPY = 2,
    GB_IMAGE_CROP_LOW = 3,
    GB_IMAGE_CROP_HIGH = 4,
};

enum gb_image_output_format : uint8_t {
    /* Matte straight alpha over black in linear light, export sRGB RGBA8 (A=255). */
    GB_IMAGE_OUT_OPAQUE_RGBA8 = 0,
    /* Resample premultiplied linear RGBA, export premultiplied sRGB BGRA8 (Wayland ARGB8888). */
    GB_IMAGE_OUT_PREMUL_BGRA8 = 1,
};

struct gb_image_request {
    int fd;
    uint64_t file_size;
    uint32_t width;
    uint32_t height;
    enum gb_image_fit fit;
    enum gb_image_crop crop;
    enum gb_image_output_format format;
    unsigned threads;
    uint64_t memory_budget;
};

/* Zero-warning header validation on a prefix buffer or open file descriptor.
 * Sets *need_fd = true when the prefix is a valid container start whose frame
 * header lies past `available` bytes (e.g. >4 KiB EXIF/COM/tEXt/IFD offset). */
bool gb_image_probe_prefix(const uint8_t *bytes, size_t available, uint64_t file_size,
                           bool *need_fd);
bool gb_image_probe_fd(int fd, uint64_t file_size);

/* Streaming linear-light decode, ICC import, Lanczos3/Catmull-Rom resize,
 * EXIF auto-orient, and fixed/entropy/attention crop into `dst` (4 * width * height bytes).
 * Consumes 100% of source scanlines even on fixed crops so truncated tails fail with < 0.
 * Returns 0 on success or negative errno (-EBADMSG, -ENOMEM, -EFBIG, -EINVAL, -EIO). */
int gb_image_prepare(const struct gb_image_request *req, uint8_t *dst, char err_buf[static 128]);

#endif
