#ifndef GAYBAR_PROTOCOL_SCALE_H
#define GAYBAR_PROTOCOL_SCALE_H
#include <float.h>
#include <stdint.h>
#include <string.h>

/* A native preferred scale is an exact numerator over 120. Other positive
 * binary64 factors carry their bits with the high bit set. Zero means auto
 * only in declarations. Frame/paint/typography scales are always resolved. */
typedef uint64_t gb_raster_scale;
static_assert(sizeof(double) == sizeof(uint64_t) && DBL_MANT_DIG == 53 && DBL_MAX_EXP == 1024);
static constexpr uint64_t gb_scale_tag = UINT64_C(1) << 63;
static inline bool gb_scale_valid(gb_raster_scale s)
{
    return (s && s <= UINT32_MAX) ||
           (s > gb_scale_tag && s < (gb_scale_tag | UINT64_C(0x7ff0000000000000)));
}
static inline double gb_scale_factor(gb_raster_scale s)
{
    if (!(s & gb_scale_tag))
        return (double)s / 120.0;
    uint64_t bits = s ^ gb_scale_tag;
    double factor;
    memcpy(&factor, &bits, sizeof(factor));
    return factor;
}
/* The binary64 projection of a protocol density has one canonical identity.
 * Never snap a neighbouring floating-point value onto that density. */
static inline gb_raster_scale gb_scale_from_factor(double factor)
{
    uint64_t bits;
    memcpy(&bits, &factor, sizeof(bits));
    if (!bits || bits >= UINT64_C(0x7ff0000000000000))
        return 0;
    if (factor <= (double)UINT32_MAX / 120.0) {
        uint64_t n = (uint64_t)(factor * 120.0 + 0.5);
        if (n && (double)n / 120.0 == factor)
            return n;
    }
    return gb_scale_tag | bits;
}
static inline bool gb_scale_canonical(gb_raster_scale s)
{
    return gb_scale_valid(s) &&
           (!(s & gb_scale_tag) || gb_scale_from_factor(gb_scale_factor(s)) == s);
}
/* Compose the Wayland backing and UI scales once in each process.
 * If possible, keep the exact protocol numerator. The quotient of
 * two projected factors cannot reliably recover the original UI scale. */
static inline gb_raster_scale gb_scale_combine(gb_raster_scale backing, gb_raster_scale ui)
{
    if (!ui || ui == 120u)
        return backing;
    if (!(backing & gb_scale_tag) && !(ui & gb_scale_tag)) {
        uint64_t product = backing * ui;
        if (product % 120u == 0 && product / 120u > 0 && product / 120u <= UINT32_MAX)
            return product / 120u;
    }
    return gb_scale_from_factor(gb_scale_factor(backing) * gb_scale_factor(ui));
}
/* The exact significand product uses at most 85 bits. Shift before applying
 * the i32 limit, including when computing a 24.8 viewport extent. */
static inline uint32_t gb_scale_dyadic_extent(gb_raster_scale s, uint32_t logical,
                                              unsigned fractional)
{
    unsigned exponent = (unsigned)((s >> 52) & 2047u) + fractional;
    if (exponent < 1023 - 32)
        return 1;
    if (exponent >= 1023 + 31)
        return 0;
    uint64_t mantissa = (UINT64_C(1) << 52) | (s & UINT64_C(0x000fffffffffffff));
    unsigned shift = 1075 - exponent;
    __uint128_t product = (__uint128_t)logical * mantissa;
    uint64_t n = fractional ? (uint64_t)((product + ((__uint128_t)1 << (shift - 1))) >> shift)
                            : (uint64_t)(((product - 1) >> shift) + 1);
    if (!n)
        return 1;
    return n <= INT32_MAX ? (uint32_t)n : 0;
}
/* Exact outward rounding. Zero identifies a nonrepresentable buffer extent. */
static inline uint32_t gb_scale_extent(gb_raster_scale s, uint32_t logical)
{
    if (!logical || !gb_scale_valid(s))
        return 0;
    if (s & gb_scale_tag)
        return gb_scale_dyadic_extent(s, logical, 0);
    uint64_t n = ((uint64_t)logical * s + 119) / 120;
    return n <= INT32_MAX ? (uint32_t)n : 0;
}
/* Nearest positive Wayland 24.8 extent, ties upward. The caller supplies the
 * previously checked outward extent. Zero requests the implicit full-buffer
 * source for rectangles beyond the protocol's fixed-point coordinate range. */
static inline int32_t gb_scale_source_extent(gb_raster_scale s, uint32_t logical, uint32_t pixels)
{
    if (!pixels || pixels > ((uint32_t)INT32_MAX >> 8) + 1)
        return 0;
    if (s & gb_scale_tag)
        return (int32_t)gb_scale_dyadic_extent(s, logical, 8);
    uint64_t n = ((uint64_t)logical * s * 256 + 60) / 120;
    return n <= INT32_MAX ? (int32_t)(n ? n : 1) : 0;
}
#endif
