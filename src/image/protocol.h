#ifndef GAYBAR_IMAGE_PROTOCOL_H
#define GAYBAR_IMAGE_PROTOCOL_H
#include <stdint.h>
/* Private installed-worker protocol. Commands are a 24-byte LE header:
 * magic, kind, handle, argument, followed only for APPEND by upload bytes.
 * CONFIG supplies the descriptor limit. Both BEGIN commands supply the total length.
 * Other arguments are zero. Worker epoch/sequence supplies request authority.
 * One response record: length=28, status i32, handle u64, image error offset u64,
 * representation u32, reserved=0. Only successful FINISH carries a descriptor. */
enum : uint32_t {
    GB_PIXEL_JOB_MAGIC = 0x314a5047,
    GB_PIXEL_JOB_HEADER = 24,
    GB_PIXEL_JOB_REPLY = 32,
    GB_ICON_QUERY_MAGIC = 0x51494247, /* GBIQ */
    GB_ICON_QUERY_HEADER = 16
};
enum gb_pixel_job : uint32_t {
    GB_PIXEL_CONFIG = 1,
    GB_PIXEL_BEGIN,
    GB_PIXEL_APPEND,
    GB_PIXEL_FINISH,
    GB_PIXEL_DROP,
    GB_PIXEL_BEGIN_ENCODED,
    GB_PIXEL_THEME_APPEND
};
static inline bool gb_pixel_job_is_begin(enum gb_pixel_job job)
{
    return job == GB_PIXEL_BEGIN || job == GB_PIXEL_BEGIN_ENCODED;
}
#endif
