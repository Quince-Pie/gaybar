#ifndef GAYBAR_RENDER_PQ_H
#define GAYBAR_RENDER_PQ_H
#include <cstdint>
namespace gb_pq
{
inline uint16_t word(const uint8_t *p)
{
    return (uint16_t)(p[0] | (unsigned)p[1] << 8);
}
template <class T> struct Sample {
    T r, g, b, a;
};
using Linear = Sample<float>;
template <bool Rec2020, class T> inline Sample<T> to_working(T r, T g, T b, T a)
{
#if defined(__clang__)
#pragma clang fp contract(off)
#elif defined(__GNUC__)
#pragma GCC optimize("fp-contract=off")
#endif
    if constexpr (Rec2020)
        return {r * a, g * a, b * a, a};
    /* BT.2020/D65 to BT.709/D65. Taking differences from green makes
     * neutral gray invariant even after coefficient rounding. */
    T rg = r - g, gb = g - b;
    return {(g + T(1.6604910021084345) * rg + T(0.072849863319884883) * gb) * a,
            (g - T(0.12455047452159074) * rg + T(0.0083494226043694768) * gb) * a,
            (g - T(0.018150763354905303) * rg - T(1.1187296613629127) * gb) * a, a};
}
} // namespace gb_pq
#endif
