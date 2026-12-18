/* Private cancellation path. Included after basis()/capacity()/weight().
 * A binary64 value is an integer multiple of 2^-1074 with at most 2098 bits.
 * A size_t-length sum adds at most sizeof(size_t)*CHAR_BIT bits. Products of
 * such a sum with one value need at most 4196 + that width. C23 _BitInt supplies
 * allocation-free exact operations when wide _BitInt is available; otherwise
 * (e.g. Clang on AArch64 where BITINT_MAXWIDTH == 128) a zero-heap fixed-limb
 * array provides the identical exact arithmetic and ties-to-even rounding. */
#include <stdckdint.h>
#include <string.h>

#ifndef GB_FLEX_INTEGER_BITS_DEFINED
#define GB_FLEX_INTEGER_BITS_DEFINED
#define GB_FLEX_INTEGER_BITS_PP (4196 + __SIZEOF_SIZE_T__ * CHAR_BIT)
enum {
    GB_FLEX_INTEGER_BITS = 4196 + sizeof(size_t) * CHAR_BIT,
    GB_FLEX_LIMBS = (GB_FLEX_INTEGER_BITS + 63) / 64 + 1
};
static_assert(GB_FLEX_INTEGER_BITS_PP == GB_FLEX_INTEGER_BITS);
static_assert(FLT_RADIX == 2 && DBL_MANT_DIG == 53 && DBL_MAX_EXP == 1024 && DBL_MIN_EXP == -1021);
static_assert(sizeof(double) == sizeof(uint64_t));
#endif

#ifndef GB_FLEX_FORCE_LIMBS
#if !defined(BITINT_MAXWIDTH) || BITINT_MAXWIDTH < GB_FLEX_INTEGER_BITS_PP
#define GB_FLEX_FORCE_LIMBS 1
#else
#define GB_FLEX_FORCE_LIMBS 0
#endif
#endif

#ifndef GB_FLEX_EXACT_NAME
#define GB_FLEX_EXACT_NAME(fn) fn
#endif
#define flex_integer_t GB_FLEX_EXACT_NAME(flex_integer)

#if GB_FLEX_FORCE_LIMBS

struct GB_FLEX_EXACT_NAME(flex_limbs) {
    uint64_t w[GB_FLEX_LIMBS];
};
typedef struct GB_FLEX_EXACT_NAME(flex_limbs) flex_integer_t;

static inline void GB_FLEX_EXACT_NAME(mul64_u64)(uint64_t a, uint64_t b, uint64_t *lo, uint64_t *hi)
{
#ifdef __SIZEOF_INT128__
    __extension__ typedef unsigned __int128 flex_u128;
    flex_u128 p = (flex_u128)a * (flex_u128)b;
    *lo = (uint64_t)p;
    *hi = (uint64_t)(p >> 64);
#else
    uint64_t al = a & UINT64_C(0xffffffff), ah = a >> 32;
    uint64_t bl = b & UINT64_C(0xffffffff), bh = b >> 32;
    uint64_t p0 = al * bl, p1 = al * bh, p2 = ah * bl, p3 = ah * bh;
    uint64_t mid = (p0 >> 32) + (p1 & UINT64_C(0xffffffff)) + (p2 & UINT64_C(0xffffffff));
    *lo = (p0 & UINT64_C(0xffffffff)) | (mid << 32);
    *hi = p3 + (p1 >> 32) + (p2 >> 32) + (mid >> 32);
#endif
}

static flex_integer_t GB_FLEX_EXACT_NAME(flex_zero)(void)
{
    flex_integer_t z = {{0}};
    return z;
}

static bool GB_FLEX_EXACT_NAME(limb_is_zero)(const flex_integer_t *a)
{
    for (unsigned i = 0; i < GB_FLEX_LIMBS; ++i)
        if (a->w[i])
            return false;
    return true;
}

static unsigned GB_FLEX_EXACT_NAME(limb_bitlen)(const flex_integer_t *a)
{
    for (unsigned i = GB_FLEX_LIMBS; i > 0; --i) {
        uint64_t v = a->w[i - 1];
        if (v)
            return (i - 1) * 64u + (64u - (unsigned)__builtin_clzll(v));
    }
    return 0;
}

static int GB_FLEX_EXACT_NAME(limb_cmp)(const flex_integer_t *a, const flex_integer_t *b)
{
    for (unsigned i = GB_FLEX_LIMBS; i > 0; --i) {
        if (a->w[i - 1] != b->w[i - 1])
            return a->w[i - 1] > b->w[i - 1] ? 1 : -1;
    }
    return 0;
}

static flex_integer_t GB_FLEX_EXACT_NAME(limb_add)(const flex_integer_t *a, const flex_integer_t *b)
{
    flex_integer_t out = {{0}};
    uint64_t carry = 0;
    for (unsigned i = 0; i < GB_FLEX_LIMBS; ++i) {
        uint64_t s1, s2;
        bool c1 = ckd_add(&s1, a->w[i], b->w[i]);
        bool c2 = ckd_add(&s2, s1, carry);
        out.w[i] = s2;
        carry = (uint64_t)(c1 || c2);
    }
    return out;
}

static flex_integer_t GB_FLEX_EXACT_NAME(limb_sub)(const flex_integer_t *a, const flex_integer_t *b)
{
    flex_integer_t out = {{0}};
    uint64_t borrow = 0;
    for (unsigned i = 0; i < GB_FLEX_LIMBS; ++i) {
        uint64_t d1, d2;
        bool b1 = ckd_sub(&d1, a->w[i], b->w[i]);
        bool b2 = ckd_sub(&d2, d1, borrow);
        out.w[i] = d2;
        borrow = (uint64_t)(b1 || b2);
    }
    return out;
}

static flex_integer_t GB_FLEX_EXACT_NAME(limb_mul)(const flex_integer_t *a, const flex_integer_t *b)
{
    flex_integer_t out = {{0}};
    unsigned ha = 0, hb = 0, la = GB_FLEX_LIMBS, lb = GB_FLEX_LIMBS;
    for (unsigned i = 0; i < GB_FLEX_LIMBS; ++i) {
        if (a->w[i]) {
            if (la == GB_FLEX_LIMBS)
                la = i;
            ha = i;
        }
        if (b->w[i]) {
            if (lb == GB_FLEX_LIMBS)
                lb = i;
            hb = i;
        }
    }
    if (la == GB_FLEX_LIMBS || lb == GB_FLEX_LIMBS)
        return out;
    for (unsigned i = la; i <= ha; ++i) {
        uint64_t ai = a->w[i];
        if (!ai)
            continue;
        unsigned jmax = hb;
        if (i + jmax >= GB_FLEX_LIMBS) {
            if (i >= GB_FLEX_LIMBS)
                break;
            jmax = GB_FLEX_LIMBS - 1u - i;
        }
        uint64_t carry = 0;
        for (unsigned j = lb; j <= jmax; ++j) {
            uint64_t lo, hi, s1, s2;
            GB_FLEX_EXACT_NAME(mul64_u64)(ai, b->w[j], &lo, &hi);
            bool c1 = ckd_add(&s1, out.w[i + j], lo);
            bool c2 = ckd_add(&s2, s1, carry);
            out.w[i + j] = s2;
            carry = hi + (uint64_t)c1 + (uint64_t)c2;
        }
        for (unsigned k = i + jmax + 1u; carry && k < GB_FLEX_LIMBS; ++k)
            carry = (uint64_t)ckd_add(&out.w[k], out.w[k], carry);
    }
    return out;
}

static flex_integer_t GB_FLEX_EXACT_NAME(limb_shl)(const flex_integer_t *a, unsigned shift)
{
    flex_integer_t out = {{0}};
    unsigned ws = shift / 64u, bs = shift % 64u;
    for (unsigned i = 0; i + ws < GB_FLEX_LIMBS; ++i) {
        uint64_t v = a->w[i];
        if (!v)
            continue;
        out.w[i + ws] |= v << bs;
        if (bs && i + ws + 1u < GB_FLEX_LIMBS)
            out.w[i + ws + 1u] |= v >> (64u - bs);
    }
    return out;
}

static void GB_FLEX_EXACT_NAME(limb_divmod)(const flex_integer_t *num, const flex_integer_t *den,
                                            flex_integer_t *q, flex_integer_t *r)
{
    unsigned nb = GB_FLEX_EXACT_NAME(limb_bitlen)(num);
    unsigned db = GB_FLEX_EXACT_NAME(limb_bitlen)(den);
    if (nb < db) {
        *q = GB_FLEX_EXACT_NAME(flex_zero)();
        *r = *num;
        return;
    }
    unsigned shift = nb - db;
    flex_integer_t rem = *num;
    flex_integer_t d = GB_FLEX_EXACT_NAME(limb_shl)(den, shift);
    flex_integer_t quot = {{0}};
    unsigned top = (nb + 63u) / 64u;
    for (;;) {
        bool ge = true;
        for (unsigned k = top; k > 0; --k) {
            if (rem.w[k - 1] != d.w[k - 1]) {
                ge = rem.w[k - 1] > d.w[k - 1];
                break;
            }
        }
        if (ge) {
            uint64_t borrow = 0;
            for (unsigned k = 0; k < top; ++k) {
                uint64_t d1, d2;
                bool b1 = ckd_sub(&d1, rem.w[k], d.w[k]);
                bool b2 = ckd_sub(&d2, d1, borrow);
                rem.w[k] = d2;
                borrow = (uint64_t)(b1 || b2);
            }
            quot.w[shift / 64u] |= UINT64_C(1) << (shift % 64u);
        }
        if (!shift)
            break;
        --shift;
        for (unsigned k = 0; k < top; ++k) {
            uint64_t next_lo = (k + 1u < top) ? (d.w[k + 1u] << 63) : 0;
            d.w[k] = (d.w[k] >> 1) | next_lo;
        }
        while (top > 1u && !rem.w[top - 1u] && !d.w[top - 1u])
            --top;
    }
    *q = quot;
    *r = rem;
}

static flex_integer_t GB_FLEX_EXACT_NAME(integer)(double value)
{
    flex_integer_t out = {{0}};
    uint64_t bits;
    memcpy(&bits, &value, sizeof(bits));
    unsigned exponent = (unsigned)((bits >> 52) & 2047u);
    uint64_t mantissa = bits & UINT64_C(0x000fffffffffffff);
    if (!exponent) {
        out.w[0] = mantissa;
        return out;
    }
    uint64_t m = mantissa | UINT64_C(0x0010000000000000);
    unsigned sh = exponent - 1u, ws = sh / 64u, bs = sh % 64u;
    out.w[ws] = m << bs;
    if (bs)
        out.w[ws + 1u] = m >> (64u - bs);
    return out;
}

static flex_integer_t GB_FLEX_EXACT_NAME(exact_capacity)(const struct gb_flex_item *item, bool grow)
{
    flex_integer_t b = GB_FLEX_EXACT_NAME(integer)(basis(item));
    if (grow) {
        flex_integer_t hi = GB_FLEX_EXACT_NAME(integer)(item->maximum);
        return GB_FLEX_EXACT_NAME(limb_sub)(&hi, &b);
    }
    flex_integer_t lo = GB_FLEX_EXACT_NAME(integer)(item->minimum);
    return GB_FLEX_EXACT_NAME(limb_sub)(&b, &lo);
}

static int GB_FLEX_EXACT_NAME(exact_compare)(const struct gb_flex_item *items, size_t a, size_t b,
                                             bool grow)
{
    if (grow && (isinf(items[a].maximum) || isinf(items[b].maximum)))
        return (int)isinf(items[a].maximum) - (int)isinf(items[b].maximum);
    flex_integer_t ca = GB_FLEX_EXACT_NAME(exact_capacity)(&items[a], grow);
    flex_integer_t wb = GB_FLEX_EXACT_NAME(integer)(weight(&items[b], grow));
    flex_integer_t cb = GB_FLEX_EXACT_NAME(exact_capacity)(&items[b], grow);
    flex_integer_t wa = GB_FLEX_EXACT_NAME(integer)(weight(&items[a], grow));
    flex_integer_t left = GB_FLEX_EXACT_NAME(limb_mul)(&ca, &wb);
    flex_integer_t right = GB_FLEX_EXACT_NAME(limb_mul)(&cb, &wa);
    return GB_FLEX_EXACT_NAME(limb_cmp)(&left, &right);
}

static double GB_FLEX_EXACT_NAME(quotient)(flex_integer_t numerator, flex_integer_t denominator)
{
    flex_integer_t q, r;
    GB_FLEX_EXACT_NAME(limb_divmod)(&numerator, &denominator, &q, &r);
    unsigned length = GB_FLEX_EXACT_NAME(limb_bitlen)(&q);
    unsigned shift = length > 53u ? length - 53u : 0u;
    unsigned ws = shift / 64u, bs = shift % 64u;
    uint64_t top =
        (q.w[ws] >> bs) | (bs && ws + 1u < GB_FLEX_LIMBS ? (q.w[ws + 1u] << (64u - bs)) : 0);
    bool up;
    if (shift) {
        unsigned hb = shift - 1u, hw = hb / 64u, hbit = hb % 64u;
        bool half_bit = ((q.w[hw] >> hbit) & 1u) != 0;
        bool sticky_low = (hbit && (q.w[hw] & ((UINT64_C(1) << hbit) - 1u))) != 0;
        for (unsigned k = 0; !sticky_low && k < hw; ++k)
            sticky_low = q.w[k] != 0;
        up = half_bit && (sticky_low || !GB_FLEX_EXACT_NAME(limb_is_zero)(&r) || (top & 1u));
    } else {
        flex_integer_t diff = GB_FLEX_EXACT_NAME(limb_sub)(&denominator, &r);
        int cmp = GB_FLEX_EXACT_NAME(limb_cmp)(&r, &diff);
        up = cmp > 0 || (cmp == 0 && (top & 1u));
    }
    top += up;
    if (top == UINT64_C(0x0020000000000000)) {
        top >>= 1;
        ++length;
    }
    uint64_t bits = top;
    if (top >= UINT64_C(0x0010000000000000)) {
        unsigned exponent = length > 52u ? length - 52u : 1u;
        bits = ((uint64_t)exponent << 52) | (top & UINT64_C(0x000fffffffffffff));
    }
    double result;
    memcpy(&result, &bits, sizeof(result));
    return result;
}

#else

typedef unsigned _BitInt(GB_FLEX_INTEGER_BITS) flex_integer_t;

static flex_integer_t GB_FLEX_EXACT_NAME(integer)(double value)
{
    uint64_t bits;
    memcpy(&bits, &value, sizeof(bits));
    unsigned exponent = (unsigned)((bits >> 52) & 2047);
    uint64_t mantissa = bits & UINT64_C(0x000fffffffffffff);
    if (!exponent)
        return mantissa;
    return (flex_integer_t)(mantissa | UINT64_C(0x0010000000000000)) << (exponent - 1);
}
static flex_integer_t GB_FLEX_EXACT_NAME(exact_capacity)(const struct gb_flex_item *item, bool grow)
{
    return grow ? GB_FLEX_EXACT_NAME(integer)(item->maximum) -
                      GB_FLEX_EXACT_NAME(integer)(basis(item))
                : GB_FLEX_EXACT_NAME(integer)(basis(item)) -
                      GB_FLEX_EXACT_NAME(integer)(item->minimum);
}

static int GB_FLEX_EXACT_NAME(exact_compare)(const struct gb_flex_item *items, size_t a, size_t b,
                                             bool grow)
{
    if (grow && (isinf(items[a].maximum) || isinf(items[b].maximum)))
        return (int)isinf(items[a].maximum) - (int)isinf(items[b].maximum);
    flex_integer_t left = GB_FLEX_EXACT_NAME(exact_capacity)(&items[a], grow) *
                          GB_FLEX_EXACT_NAME(integer)(weight(&items[b], grow));
    flex_integer_t right = GB_FLEX_EXACT_NAME(exact_capacity)(&items[b], grow) *
                           GB_FLEX_EXACT_NAME(integer)(weight(&items[a], grow));
    return (left > right) - (left < right);
}

/* Correctly round (numerator/denominator)*2^-1074 to binary64, including the
 * normal/subnormal boundary and halfway-to-even. Inputs imply a finite result. */
static double GB_FLEX_EXACT_NAME(quotient)(flex_integer_t numerator, flex_integer_t denominator)
{
    flex_integer_t q = numerator / denominator, r = numerator % denominator;
    unsigned length = 0;
    flex_integer_t scan = q;
    while (scan >> 64) {
        length += 64;
        scan >>= 64;
    }
    uint64_t high = (uint64_t)scan;
    length += high ? 64u - (unsigned)__builtin_clzll(high) : 0;
    unsigned shift = length > 53 ? length - 53 : 0;
    uint64_t top = (uint64_t)(q >> shift);
    bool up;
    if (shift) {
        flex_integer_t lost = q - ((flex_integer_t)top << shift);
        flex_integer_t half = (flex_integer_t)1 << (shift - 1);
        up = lost > half || (lost == half && (r || (top & 1)));
    } else {
        up = r > denominator - r || (r == denominator - r && (top & 1));
    }
    top += up;
    if (top == UINT64_C(0x0020000000000000)) {
        top >>= 1;
        ++length;
    }
    uint64_t bits = top;
    if (top >= UINT64_C(0x0010000000000000)) {
        unsigned exponent = length > 52 ? length - 52 : 1;
        bits = ((uint64_t)exponent << 52) | (top & UINT64_C(0x000fffffffffffff));
    }
    double result;
    memcpy(&result, &bits, sizeof(result));
    return result;
}

#endif

static void GB_FLEX_EXACT_NAME(exact_sift)(const struct gb_flex_item *items,
                                           struct gb_flex_scratch *scratch, size_t count,
                                           size_t root, bool grow)
{
    while (root < count / 2) {
        size_t child = root * 2 + 1;
        if (child + 1 < count && GB_FLEX_EXACT_NAME(exact_compare)(
                                     items, scratch[child].item, scratch[child + 1].item, grow) < 0)
            ++child;
        if (GB_FLEX_EXACT_NAME(exact_compare)(items, scratch[root].item, scratch[child].item,
                                              grow) >= 0)
            return;
        size_t item = scratch[root].item;
        scratch[root].item = scratch[child].item;
        scratch[child].item = item;
        root = child;
    }
}

/* Sort exact rational breakpoints, then freeze from the small end. Exact
 * subtractive sums preserve all surviving weights. O(n log n) comparisons,
 * fixed integer scratch on the native stack, and the caller's index array. */
[[gnu::cold, gnu::noinline]] static void
GB_FLEX_EXACT_NAME(exact_allocate)(const struct gb_flex_item *items, size_t count, double available,
                                   struct gb_flex_scratch *scratch, double *sizes)
{
#if GB_FLEX_FORCE_LIMBS
    flex_integer_t sum = {{0}};
    flex_integer_t target = GB_FLEX_EXACT_NAME(integer)(available);
    flex_integer_t slope = {{0}};
    for (size_t i = 0; i < count; ++i) {
        flex_integer_t bi = GB_FLEX_EXACT_NAME(integer)(basis(&items[i]));
        sum = GB_FLEX_EXACT_NAME(limb_add)(&sum, &bi);
    }
    bool grow = GB_FLEX_EXACT_NAME(limb_cmp)(&target, &sum) >= 0;
    flex_integer_t difference = grow ? GB_FLEX_EXACT_NAME(limb_sub)(&target, &sum)
                                     : GB_FLEX_EXACT_NAME(limb_sub)(&sum, &target);
    size_t active = 0;
    for (size_t i = 0; i < count; ++i) {
        sizes[i] = basis(&items[i]);
        if (weight(&items[i], grow) > 0 && capacity(&items[i], grow) > 0) {
            scratch[active++].item = i;
            flex_integer_t wi = GB_FLEX_EXACT_NAME(integer)(weight(&items[i], grow));
            slope = GB_FLEX_EXACT_NAME(limb_add)(&slope, &wi);
        }
    }
    for (size_t i = active / 2; i; --i)
        GB_FLEX_EXACT_NAME(exact_sift)(items, scratch, active, i - 1, grow);
    for (size_t i = active; i > 1; --i) {
        size_t item = scratch[0].item;
        scratch[0].item = scratch[i - 1].item;
        scratch[i - 1].item = item;
        GB_FLEX_EXACT_NAME(exact_sift)(items, scratch, i - 1, 0, grow);
    }
    size_t first = 0;
    for (; first < active; ++first) {
        size_t id = scratch[first].item;
        const struct gb_flex_item *item = &items[id];
        if (grow && isinf(item->maximum))
            break;
        flex_integer_t cap = GB_FLEX_EXACT_NAME(exact_capacity)(item, grow);
        flex_integer_t w = GB_FLEX_EXACT_NAME(integer)(weight(item, grow));
        flex_integer_t dw = GB_FLEX_EXACT_NAME(limb_mul)(&difference, &w);
        flex_integer_t cs = GB_FLEX_EXACT_NAME(limb_mul)(&cap, &slope);
        if (GB_FLEX_EXACT_NAME(limb_cmp)(&dw, &cs) <= 0)
            break;
        difference = GB_FLEX_EXACT_NAME(limb_sub)(&difference, &cap);
        slope = GB_FLEX_EXACT_NAME(limb_sub)(&slope, &w);
        sizes[id] = grow ? item->maximum : item->minimum;
    }
    for (size_t i = first; i < active; ++i) {
        size_t id = scratch[i].item;
        flex_integer_t bi = GB_FLEX_EXACT_NAME(integer)(basis(&items[id]));
        flex_integer_t wi = GB_FLEX_EXACT_NAME(integer)(weight(&items[id], grow));
        flex_integer_t b = GB_FLEX_EXACT_NAME(limb_mul)(&bi, &slope);
        flex_integer_t delta = GB_FLEX_EXACT_NAME(limb_mul)(&difference, &wi);
        flex_integer_t num = grow ? GB_FLEX_EXACT_NAME(limb_add)(&b, &delta)
                                  : GB_FLEX_EXACT_NAME(limb_sub)(&b, &delta);
        sizes[id] = GB_FLEX_EXACT_NAME(quotient)(num, slope);
    }
#else
    flex_integer_t sum = 0, target = GB_FLEX_EXACT_NAME(integer)(available), slope = 0;
    for (size_t i = 0; i < count; ++i)
        sum += GB_FLEX_EXACT_NAME(integer)(basis(&items[i]));
    bool grow = target >= sum;
    flex_integer_t difference = grow ? target - sum : sum - target;
    size_t active = 0;
    for (size_t i = 0; i < count; ++i) {
        sizes[i] = basis(&items[i]);
        if (weight(&items[i], grow) > 0 && capacity(&items[i], grow) > 0) {
            scratch[active++].item = i;
            slope += GB_FLEX_EXACT_NAME(integer)(weight(&items[i], grow));
        }
    }
    for (size_t i = active / 2; i; --i)
        GB_FLEX_EXACT_NAME(exact_sift)(items, scratch, active, i - 1, grow);
    for (size_t i = active; i > 1; --i) {
        size_t item = scratch[0].item;
        scratch[0].item = scratch[i - 1].item;
        scratch[i - 1].item = item;
        GB_FLEX_EXACT_NAME(exact_sift)(items, scratch, i - 1, 0, grow);
    }
    size_t first = 0;
    for (; first < active; ++first) {
        size_t id = scratch[first].item;
        const struct gb_flex_item *item = &items[id];
        if (grow && isinf(item->maximum))
            break;
        flex_integer_t cap = GB_FLEX_EXACT_NAME(exact_capacity)(item, grow),
                       w = GB_FLEX_EXACT_NAME(integer)(weight(item, grow));
        if (difference * w <= cap * slope)
            break;
        difference -= cap;
        slope -= w;
        sizes[id] = grow ? item->maximum : item->minimum;
    }
    for (size_t i = first; i < active; ++i) {
        size_t id = scratch[i].item;
        flex_integer_t b = GB_FLEX_EXACT_NAME(integer)(basis(&items[id])) * slope;
        flex_integer_t delta = difference * GB_FLEX_EXACT_NAME(integer)(weight(&items[id], grow));
        sizes[id] = GB_FLEX_EXACT_NAME(quotient)(grow ? b + delta : b - delta, slope);
    }
#endif
}
#undef flex_integer_t
