#ifndef GAYBAR_MEDIA_ABSOLUTE_COLOR_H
#define GAYBAR_MEDIA_ABSOLUTE_COLOR_H
#include "../protocol/pq_math.h"
#include "include/core/SkColorSpace.h"
#include "pq_encode.h"
#include <algorithm>
#include <bit>
#include <cerrno>
#include <cmath>
#include <cstdint>

namespace absolute_color
{
inline double relative(const skcms_TransferFunction &tf, double x)
{
    return x < tf.d ? tf.c * x + tf.f
                    : std::pow(std::max((double)tf.a * x + tf.b, 0.0), tf.g) + tf.e;
}
inline int convert(void *data, size_t count, const SkColorSpace &source, const SkColorSpace &dest)
{
    skcms_TransferFunction tf;
    source.transferFn(&tf);
    auto type = skcms_TransferFunction_getType(&tf);
    skcms_Matrix3x3 m;
    source.gamutTransformTo(&dest, &m);
    bool same = SkColorSpace::Equals(source.makeLinearGamma().get(), dest.makeLinearGamma().get());
    bool linear = source.gammaIsLinear();
    auto *p = static_cast<uint8_t *>(data);
    for (size_t at = 0; at < count; ++at, p += 8) {
        double light[3];
        for (unsigned i = 0; i < 3; ++i) {
            unsigned code = p[2 * i] + 256u * p[2 * i + 1];
            double x = (double)code / 65535;
            if (linear)
                light[i] = 203 * x;
            else if (type == skcms_TFType_HLG) {
                constexpr double a = .17883277, b = 1 - 4 * a;
                const double c = .5 - a * std::log(4 * a);
                light[i] = x <= .5 ? x * x / 3 : (std::exp((x - c) / a) + b) / 12;
            } else if (type == skcms_TFType_PQ)
                light[i] = gb_pq_code_nits(code);
            else if (type == skcms_TFType_sRGBish)
                light[i] = 203 * relative(tf, x);
            else
                light[i] = 203 * (double)skcms_TransferFunction_eval(&tf, (float)x);
        }
        double v[3];
        for (unsigned i = 0; i < 3; ++i)
            v[i] =
                same ? light[i]
                     : m.vals[i][0] * light[0] + m.vals[i][1] * light[1] + m.vals[i][2] * light[2];
        if (type == skcms_TFType_HLG) {
            /* BT.2100's OOTF scales all channels by the same scene
             * luminance factor. These coefficients are for the destination
             * BT.2020 basis, after the linear primaries transform. */
            double y = std::max(0.0, .2627002120 * v[0] + .6779980715 * v[1] + .0593017165 * v[2]);
            double gain = (double)tf.b * std::pow(y, (double)tf.c - 1);
            for (double &x : v)
                x *= gain;
        }
        for (unsigned i = 0; i < 3; ++i) {
            if (!std::isfinite(v[i]))
                return -ERANGE;
            uint16_t code = encode(v[i]);
            p[2 * i] = (uint8_t)code;
            p[2 * i + 1] = (uint8_t)(code >> 8);
        }
    }
    return 0;
}
} // namespace absolute_color
#endif
