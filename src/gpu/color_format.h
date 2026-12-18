#ifndef GAYBAR_GPU_COLOR_FORMAT_H
#define GAYBAR_GPU_COLOR_FORMAT_H
#include "protocol/color.h"
#include <drm_fourcc.h>
/* These classes carry optical and alpha constraints independently of the
 * device's tiling, locality and memory requirements. */
enum gb_gpu_samples { GB_SAMPLES_U8, GB_SAMPLES_U10, GB_SAMPLES_U16, GB_SAMPLES_F16 };
static inline bool gb_gpu_format_class(uint32_t fourcc, enum gb_gpu_samples *samples, bool *opaque)
{
    *opaque = false;
    switch (fourcc) {
    case DRM_FORMAT_XRGB8888:
    case DRM_FORMAT_XBGR8888:
        *opaque = true;
        [[fallthrough]];
    case DRM_FORMAT_ARGB8888:
    case DRM_FORMAT_ABGR8888:
        *samples = GB_SAMPLES_U8;
        return true;
    case DRM_FORMAT_XRGB2101010:
    case DRM_FORMAT_XBGR2101010:
    case DRM_FORMAT_ARGB2101010:
    case DRM_FORMAT_ABGR2101010:
        /* Two alpha bits cannot carry the coverage of a transparent text edge. */
        *opaque = true;
        *samples = GB_SAMPLES_U10;
        return true;
    case DRM_FORMAT_XBGR16161616:
        *opaque = true;
        [[fallthrough]];
    case DRM_FORMAT_ABGR16161616:
        *samples = GB_SAMPLES_U16;
        return true;
    case DRM_FORMAT_XBGR16161616F:
        *opaque = true;
        [[fallthrough]];
    case DRM_FORMAT_ABGR16161616F:
        *samples = GB_SAMPLES_F16;
        return true;
    default:
        return false;
    }
}
static inline bool gb_gpu_select_encoding(uint32_t format, uint32_t allowed,
                                          enum gb_color_encoding *encoding, uint8_t *quality)
{
    enum gb_gpu_samples samples;
    bool opaque;
    if (!gb_color_target_valid(allowed) || !gb_gpu_format_class(format, &samples, &opaque) ||
        (opaque && !(allowed & GB_COLOR_TARGET_OPAQUE)))
        return false;
    if (allowed & gb_color_bit(GB_COLOR_SRGB)) {
        if ((allowed & GB_COLOR_TARGET_BYTE_SDR) && samples != GB_SAMPLES_U8)
            return false;
        *encoding = GB_COLOR_SRGB;
        *quality = (allowed & GB_COLOR_TARGET_BYTE_SDR) || samples == GB_SAMPLES_U16 ? 0
                   : samples == GB_SAMPLES_F16                                       ? 1
                   : samples == GB_SAMPLES_U10                                       ? 2
                                                                                     : 3;
        return true;
    }
    if (samples == GB_SAMPLES_F16) {
        if (allowed & gb_color_bit(GB_COLOR_LINEAR203)) {
            *encoding = GB_COLOR_LINEAR203;
            *quality = 0;
            return true;
        }
        if (allowed & gb_color_bit(GB_COLOR_SCRGB)) {
            *encoding = GB_COLOR_SCRGB;
            *quality = 0;
            return true;
        }
    }
    if (samples == GB_SAMPLES_U8 || !(allowed & gb_color_bit(GB_COLOR_BT2100)))
        return false;
    *encoding = GB_COLOR_BT2100;
    *quality = samples == GB_SAMPLES_U16 ? 1 : samples == GB_SAMPLES_F16 ? 2 : 3;
    return true;
}
#endif
