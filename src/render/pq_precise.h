#ifndef GAYBAR_RENDER_PQ_PRECISE_H
#define GAYBAR_RENDER_PQ_PRECISE_H
#include "pq.h"
#include <bit>
#include <cstring>
#include <iterator>
#if defined(__x86_64__)
#include <cpuid.h>
#include <immintrin.h>
#elif defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif
namespace gb_pq
{
#if defined(__x86_64__)
inline bool f16c_available()
{
    static const bool present = [] {
        unsigned a, b, c, d;
        return __builtin_cpu_supports("avx") && __get_cpuid(1, &a, &b, &c, &d) && (c & bit_F16C);
    }();
    return present;
}
#endif

#if defined(__GNUC__) || defined(__clang__)
#define GB_PQ_LUT_SECTION __attribute__((section(".rodata.pq_lut"), aligned(4096)))
#else
#define GB_PQ_LUT_SECTION alignas(64)
#endif

GB_PQ_LUT_SECTION inline constexpr double linear64[] = {
#include "pq-f64.inc"
};
static_assert(std::size(linear64) == 65536);
template <bool Wide> inline Sample<double> precise(const uint8_t *p)
{
    return to_working<Wide>(linear64[word(p)], linear64[word(p + 2)], linear64[word(p + 4)],
                            (double)word(p + 6) / 65535.0);
}
/* Round the finite physical value directly from binary64, ties to even.
 * A single rounding also handles signed and subnormal output channels. */
inline uint16_t half_code(double x)
{
    uint64_t bits = std::bit_cast<uint64_t>(x);
    uint16_t sign = (uint16_t)((bits >> 48) & 0x8000);
    uint64_t magnitude = bits & UINT64_C(0x7fffffffffffffff);
    unsigned e = (unsigned)(magnitude >> 52);
    if (e < 998)
        return sign;
    if (e > 1038)
        return sign | UINT16_C(0x7c00);
    if (e >= 1009) {
        uint64_t v = (magnitude + (UINT64_C(1) << 41) - 1 + ((magnitude >> 42) & 1)) >> 42;
        return sign | (uint16_t)(v - (1008u << 10));
    }
    unsigned shift = 1051 - e;
    uint64_t significand = (magnitude & UINT64_C(0xfffffffffffff)) | (UINT64_C(1) << 52);
    return sign | (uint16_t)((significand + (UINT64_C(1) << (shift - 1)) - 1 +
                              ((significand >> shift) & 1)) >>
                             shift);
}
template <bool Wide> inline void precise_scalar(const uint8_t *src, uint8_t *dst, size_t n)
{
    for (size_t i = 0; i < n; ++i) {
        auto v = precise<Wide>(src + 8 * i);
        const uint16_t h[] = {half_code(v.r), half_code(v.g), half_code(v.b), half_code(v.a)};
        std::memcpy(dst + 8 * i, h, sizeof(h));
    }
}
#if defined(__x86_64__)
__attribute__((target("avx2,f16c"))) inline __m128i round_four(__m256d v)
{
    __m128 f = _mm256_cvtpd_ps(v);
    __m128i h = _mm_cvtps_ph(f, _MM_FROUND_TO_NEAREST_INT | _MM_FROUND_NO_EXC);
    auto mag = _mm_and_si128(_mm_castps_si128(f), _mm_set1_epi32(0x7fffffff));
    auto midpoint = _mm_cmpeq_epi32(_mm_and_si128(mag, _mm_set1_epi32(8191)), _mm_set1_epi32(4096));
    auto subnormal = _mm_and_si128(_mm_cmpgt_epi32(_mm_set1_epi32(0x38800000), mag),
                                   _mm_cmpgt_epi32(mag, _mm_set1_epi32(0x32ffffff)));
    unsigned mask = (unsigned)_mm_movemask_ps(_mm_castsi128_ps(_mm_or_si128(midpoint, subnormal)));
    if (mask) {
        /* Only a binary32 midpoint can change the final normal half. At
         * subnormal magnitudes test the original value directly. */
        double values[4];
        uint16_t words[8];
        std::memcpy(values, &v, sizeof(values));
        std::memcpy(words, &h, sizeof(words));
        do {
            unsigned lane = (unsigned)std::countr_zero(mask);
            words[lane] = half_code(values[lane]);
            mask &= mask - 1;
        } while (mask);
        std::memcpy(&h, words, sizeof(h));
    }
    return h;
}
template <bool Wide>
__attribute__((target("avx2,f16c"))) inline void precise_grouped(const uint8_t *src, uint8_t *dst,
                                                                 size_t n)
{
    size_t i = 0;
    for (; n - i >= 4; i += 4) {
        __m256i raw;
        std::memcpy(&raw, src + 8 * i, 32);
        auto ordered = _mm256_permutevar8x32_epi32(raw, _mm256_setr_epi32(0, 2, 4, 6, 1, 3, 5, 7));
        auto rg = _mm256_castsi256_si128(ordered), ba = _mm256_extracti128_si256(ordered, 1);
        auto mask = _mm_set1_epi32(65535);
        auto r = _mm256_i32gather_pd(linear64, _mm_and_si128(rg, mask), 8);
        auto g = _mm256_i32gather_pd(linear64, _mm_srli_epi32(rg, 16), 8);
        auto b = _mm256_i32gather_pd(linear64, _mm_and_si128(ba, mask), 8);
        auto a = _mm256_div_pd(_mm256_cvtepi32_pd(_mm_srli_epi32(ba, 16)), _mm256_set1_pd(65535));
        if constexpr (!Wide) {
            auto x = _mm256_sub_pd(r, g), y = _mm256_sub_pd(g, b);
            r = _mm256_add_pd(
                _mm256_add_pd(g, _mm256_mul_pd(_mm256_set1_pd(1.6604910021084345), x)),
                _mm256_mul_pd(_mm256_set1_pd(0.072849863319884883), y));
            b = _mm256_sub_pd(
                _mm256_sub_pd(g, _mm256_mul_pd(_mm256_set1_pd(0.018150763354905303), x)),
                _mm256_mul_pd(_mm256_set1_pd(1.1187296613629127), y));
            g = _mm256_add_pd(
                _mm256_sub_pd(g, _mm256_mul_pd(_mm256_set1_pd(0.12455047452159074), x)),
                _mm256_mul_pd(_mm256_set1_pd(0.0083494226043694768), y));
        }
        auto rg16 =
            _mm_unpacklo_epi16(round_four(_mm256_mul_pd(r, a)), round_four(_mm256_mul_pd(g, a)));
        auto ba16 = _mm_unpacklo_epi16(round_four(_mm256_mul_pd(b, a)), round_four(a));
        const __m128i pixels[] = {_mm_unpacklo_epi32(rg16, ba16), _mm_unpackhi_epi32(rg16, ba16)};
        std::memcpy(dst + 8 * i, pixels, sizeof(pixels));
    }
    precise_scalar<Wide>(src + 8 * i, dst + 8 * i, n - i);
}
#elif defined(__aarch64__) && defined(__ARM_NEON) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
/* ARMv8.0-A FCVTXN/FCVTXN2 (round-to-odd f64 -> f32) followed by FCVTN
 * (round-to-nearest-even f32 -> f16) avoids double rounding and matches
 * half_code(double) bit-for-bit across all normal, subnormal, and tie inputs. */
inline uint16x4_t round_four(float64x2_t lo, float64x2_t hi)
{
    float32x2_t f_lo = vcvtx_f32_f64(lo);
    float32x4_t f = vcvtx_high_f32_f64(f_lo, hi);
    return vreinterpret_u16_f16(vcvt_f16_f32(f));
}
template <bool Wide> inline void precise_grouped(const uint8_t *src, uint8_t *dst, size_t n)
{
#if defined(__clang__)
#pragma clang fp contract(off)
#elif defined(__GNUC__)
#pragma GCC optimize("fp-contract=off")
#endif
    size_t i = 0;
    const float64x2_t inv65535 = vdupq_n_f64(65535.0);
    for (; n - i >= 4; i += 4) {
        uint16_t raw_words[16];
        std::memcpy(raw_words, src + 8 * i, sizeof(raw_words));
        uint16x4x4_t ch = vld4_u16(raw_words);
        uint16_t r_idx[4], g_idx[4], b_idx[4];
        vst1_u16(r_idx, ch.val[0]);
        vst1_u16(g_idx, ch.val[1]);
        vst1_u16(b_idx, ch.val[2]);
        float64x2_t r0 = {linear64[r_idx[0]], linear64[r_idx[1]]};
        float64x2_t r1 = {linear64[r_idx[2]], linear64[r_idx[3]]};
        float64x2_t g0 = {linear64[g_idx[0]], linear64[g_idx[1]]};
        float64x2_t g1 = {linear64[g_idx[2]], linear64[g_idx[3]]};
        float64x2_t b0 = {linear64[b_idx[0]], linear64[b_idx[1]]};
        float64x2_t b1 = {linear64[b_idx[2]], linear64[b_idx[3]]};
        uint32x4_t a32 = vmovl_u16(ch.val[3]);
        float64x2_t a0 = vdivq_f64(vcvtq_f64_u64(vmovl_u32(vget_low_u32(a32))), inv65535);
        float64x2_t a1 = vdivq_f64(vcvtq_f64_u64(vmovl_u32(vget_high_u32(a32))), inv65535);
        if constexpr (!Wide) {
            float64x2_t x0 = vsubq_f64(r0, g0), y0 = vsubq_f64(g0, b0);
            float64x2_t x1 = vsubq_f64(r1, g1), y1 = vsubq_f64(g1, b1);
            r0 = vaddq_f64(vaddq_f64(g0, vmulq_n_f64(x0, 1.6604910021084345)),
                           vmulq_n_f64(y0, 0.072849863319884883));
            r1 = vaddq_f64(vaddq_f64(g1, vmulq_n_f64(x1, 1.6604910021084345)),
                           vmulq_n_f64(y1, 0.072849863319884883));
            b0 = vsubq_f64(vsubq_f64(g0, vmulq_n_f64(x0, 0.018150763354905303)),
                           vmulq_n_f64(y0, 1.1187296613629127));
            b1 = vsubq_f64(vsubq_f64(g1, vmulq_n_f64(x1, 0.018150763354905303)),
                           vmulq_n_f64(y1, 1.1187296613629127));
            g0 = vaddq_f64(vsubq_f64(g0, vmulq_n_f64(x0, 0.12455047452159074)),
                           vmulq_n_f64(y0, 0.0083494226043694768));
            g1 = vaddq_f64(vsubq_f64(g1, vmulq_n_f64(x1, 0.12455047452159074)),
                           vmulq_n_f64(y1, 0.0083494226043694768));
        }
        uint16x4x4_t out_ch;
        out_ch.val[0] = round_four(vmulq_f64(r0, a0), vmulq_f64(r1, a1));
        out_ch.val[1] = round_four(vmulq_f64(g0, a0), vmulq_f64(g1, a1));
        out_ch.val[2] = round_four(vmulq_f64(b0, a0), vmulq_f64(b1, a1));
        out_ch.val[3] = round_four(a0, a1);
        uint16_t out_words[16];
        vst4_u16(out_words, out_ch);
        std::memcpy(dst + 8 * i, out_words, sizeof(out_words));
    }
    precise_scalar<Wide>(src + 8 * i, dst + 8 * i, n - i);
}
#endif
template <bool Wide> inline void precise_plane(const uint8_t *src, uint8_t *dst, size_t n)
{
#if defined(__x86_64__)
    if (f16c_available() && __builtin_cpu_supports("avx2"))
        return precise_grouped<Wide>(src, dst, n);
#elif defined(__aarch64__) && defined(__ARM_NEON) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    return precise_grouped<Wide>(src, dst, n);
#endif
    precise_scalar<Wide>(src, dst, n);
}
} // namespace gb_pq
#endif
