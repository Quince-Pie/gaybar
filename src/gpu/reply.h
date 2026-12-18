#ifndef GAYBAR_GPU_REPLY_H
#define GAYBAR_GPU_REPLY_H
#include "protocol.h"
#include "vulkan.h"
#include <errno.h>
#include <string.h>
struct gb_gpu_reply {
    uint32_t command, kind, devices;
    int status;
    uint64_t tranches, revision, retry_at;
    struct gb_gpu_attempts attempts;
    struct gb_gpu_image_info image;
};
static inline void gb_gpu_reply_write(uint8_t p[GB_GPU_REPLY_BYTES], const struct gb_gpu_reply *r)
{
    memset(p, 0, GB_GPU_REPLY_BYTES);
    gb_put_u32(p, GB_GPU_REPLY_BYTES - 4);
    gb_put_u32(p + 4, (uint32_t)r->status);
    gb_put_u32(p + 8, r->command);
    gb_put_u32(p + 12, r->kind);
    gb_put_u64(p + 16, r->attempts.property_queries);
    gb_put_u64(p + 24, r->attempts.groups);
    gb_put_u64(p + 32, r->attempts.allocations);
    gb_put_u64(p + 40, r->attempts.rejected);
    gb_put_u64(p + 48, r->attempts.over_budget);
    gb_put_u32(p + 56, (uint32_t)r->attempts.vk_result);
    gb_put_u32(p + 60, r->devices);
    gb_put_u64(p + 64, r->tranches);
    gb_put_u64(p + 72, r->revision);
    gb_put_u64(p + 80, r->image.modifier);
    gb_put_u64(p + 88, r->image.allocation_bytes);
    gb_put_u64(p + 96, r->image.renderer);
    gb_put_u64(p + 104, r->image.sampler);
    gb_put_u32(p + 112, r->image.format);
    gb_put_u32(p + 116, r->image.width);
    gb_put_u32(p + 120, r->image.height);
    gb_put_u32(p + 124, r->image.plane_count);
    gb_put_u32(p + 128, r->image.memory_type);
    for (unsigned k = 0; k < 4; ++k) {
        gb_put_u32(p + 132 + k * 8, r->image.planes[k].offset);
        gb_put_u32(p + 136 + k * 8, r->image.planes[k].stride);
    }
    memcpy(p + 164, r->image.device_name, 256);
    gb_put_u32(p + 420, r->image.encoding);
    gb_put_u64(p + 424, r->image.upgrade_bytes);
    gb_put_u64(p + 432, r->image.device_epoch);
    gb_put_u64(p + 440, r->retry_at);
}
static inline int gb_gpu_reply_read(const uint8_t *p, uint32_t len, uint32_t expected, bool fd,
                                    struct gb_gpu_reply *out)
{
    if (!p || !out || len != GB_GPU_REPLY_BYTES || gb_get_u32(p) != len - 4 ||
        gb_get_u32(p + 8) != expected || gb_get_u32(p + 420) >= GB_COLOR_ENCODINGS ||
        !memchr(p + 164, 0, 256))
        return -EPROTO;
    struct gb_gpu_reply r = {.command = expected,
                             .kind = gb_get_u32(p + 12),
                             .devices = gb_get_u32(p + 60),
                             .status = (int32_t)gb_get_u32(p + 4),
                             .tranches = gb_get_u64(p + 64),
                             .revision = gb_get_u64(p + 72),
                             .retry_at = gb_get_u64(p + 440)};
    bool choice = expected == GB_GPU_CHOOSE || expected == GB_GPU_NEXT ||
                  expected == GB_GPU_ALLOCATE || expected == GB_GPU_REJECT;
    bool exports_fd = expected == GB_GPU_ACQUIRE || expected == GB_GPU_RELEASE ||
                      expected == GB_GPU_RELEASE_EVENT || expected == GB_GPU_ACQUIRE_FD ||
                      expected == GB_GPU_RELEASE_FD || expected == GB_GPU_EVENT_FD ||
                      expected == GB_GPU_LOST_RELEASE_FD;
    if (r.status > 0 || r.kind != (uint32_t)(!r.status && choice) ||
        fd != (!r.status && (choice || exports_fd)))
        return -EPROTO;
    r.attempts = (struct gb_gpu_attempts){gb_get_u64(p + 16), gb_get_u64(p + 24),
                                          gb_get_u64(p + 32), gb_get_u64(p + 40),
                                          gb_get_u64(p + 48), (int32_t)gb_get_u32(p + 56)};
    if (r.retry_at && (!choice || r.status != -EAGAIN))
        return -EPROTO;
    r.image = (struct gb_gpu_image_info){.encoding = (enum gb_color_encoding)gb_get_u32(p + 420),
                                         .device_epoch = gb_get_u64(p + 432),
                                         .modifier = gb_get_u64(p + 80),
                                         .allocation_bytes = gb_get_u64(p + 88),
                                         .upgrade_bytes = gb_get_u64(p + 424),
                                         .renderer = gb_get_u64(p + 96),
                                         .sampler = gb_get_u64(p + 104),
                                         .format = gb_get_u32(p + 112),
                                         .width = gb_get_u32(p + 116),
                                         .height = gb_get_u32(p + 120),
                                         .plane_count = gb_get_u32(p + 124),
                                         .memory_type = gb_get_u32(p + 128)};
    if (!r.kind &&
        (r.image.encoding != GB_COLOR_SRGB || r.image.upgrade_bytes || r.image.device_epoch))
        return -EPROTO;
    if (r.kind &&
        (!r.image.renderer || !r.image.device_epoch || !r.image.width || !r.image.height ||
         !r.image.allocation_bytes || !r.image.plane_count || r.image.plane_count > 4))
        return -EPROTO;
    for (unsigned k = 0; k < 4; ++k)
        r.image.planes[k] =
            (struct gb_gpu_plane){gb_get_u32(p + 132 + k * 8), gb_get_u32(p + 136 + k * 8)};
    memcpy(r.image.device_name, p + 164, 256);
    *out = r;
    return 0;
}
#endif
