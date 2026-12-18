#ifndef GAYBAR_MEDIA_PQ_ENCODE_H
#define GAYBAR_MEDIA_PQ_ENCODE_H
#include <bit>
#include <cstddef>
#include <cstdint>
namespace absolute_color
{
#include "pq-inverse.inc"
inline uint16_t encode(double nits)
{
    if (nits <= thresholds[0])
        return 0;
    if (nits >= 10000)
        return 65535;
    auto bits = std::bit_cast<uint64_t>(nits);
    size_t bin = (bits >> shift) - first;
    unsigned lo = bounds[bin], hi = bounds[bin + 1];
    double f = (double)(bits & ((UINT64_C(1) << shift) - 1)) * 0x1p-47;
    unsigned c = lo + (unsigned)((hi - lo) * f + .5);
    while (c > lo && nits <= thresholds[c - 1])
        --c;
    while (c < hi && nits > thresholds[c])
        ++c;
    if (c < 65535 && nits == thresholds[c] && (c & 1))
        ++c;
    return (uint16_t)c;
}
} // namespace absolute_color
#endif
