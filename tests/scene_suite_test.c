#include "app/dashboard.h"
#include "app/encoder.h"
#include "app/scene_resources.h"
#include "broker/files.h"
#include "broker/scopes.h"
#include "config/prepared.h"
#include "config/schema.h"
#include "model/action_binding.h"
#include "model/model.h"
#include "module/model_writer.h"
#include "paint_fixture.h"
#include "reactor/dispatch.h"
#include "render/api.h"
#include "render/text.h"
#include "scene/box_style.h"
#include "scene/box_tree.h"
#include "scene/cascade.h"
#include "scene/flex.h"
#include "scene/flow.h"
#include "scene/geometry.h"
#include "scene/hit.h"
#include "scene/image.h"
#include "scene/paint.h"
#include "scene/presentation.h"
#include "scene/styles.h"
#include "scene/typography.h"
#include "scene/view.h"
#include "scene_image_fixture.h"
#include "scene_pixel_fixture.h"
#include "style_fixture.h"
#include "support.h"
#include "worker/wire.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <float.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

/* ---- 1. flex_exact_test + flex_exact.h limbs/BitInt instantiations ------- */
static double fe_item_basis(const struct gb_flex_item *it)
{
    return it->preferred < it->minimum   ? it->minimum
           : it->preferred > it->maximum ? it->maximum
                                         : it->preferred;
}
static long double fe_item_capacity(const struct gb_flex_item *it, bool grow)
{
    return grow ? (long double)it->maximum - (long double)fe_item_basis(it)
                : (long double)fe_item_basis(it) - (long double)it->minimum;
}
static double fe_item_weight(const struct gb_flex_item *it, bool grow)
{
    return grow ? it->grow : it->shrink;
}

#define basis fe_item_basis
#define capacity fe_item_capacity
#define weight fe_item_weight

#define GB_FLEX_FORCE_LIMBS 1
#define GB_FLEX_EXACT_NAME(fn) limbs_##fn
#include "scene/flex_exact.h"
#undef GB_FLEX_EXACT_NAME
#undef GB_FLEX_FORCE_LIMBS

#if defined(BITINT_MAXWIDTH) && BITINT_MAXWIDTH >= GB_FLEX_INTEGER_BITS_PP
#define GB_FLEX_HAS_NATIVE_BITINT 1
#define GB_FLEX_FORCE_LIMBS 0
#define GB_FLEX_EXACT_NAME(fn) bitint_##fn
#include "scene/flex_exact.h"
#undef GB_FLEX_EXACT_NAME
#undef GB_FLEX_FORCE_LIMBS
#else
#define GB_FLEX_HAS_NATIVE_BITINT 0
#endif

#undef weight
#undef capacity
#undef basis

static limbs_flex_integer fe_limb_u64(uint64_t v)
{
    limbs_flex_integer out = {{0}};
    out.w[0] = v;
    return out;
}

static void test_flex_exact(void)
{
    uint64_t state = 0x19844d5abb34235c;
    limbs_flex_integer one_l = limbs_integer(1.0);
    for (unsigned i = 0; i < 3000; ++i) {
        state = state * UINT64_C(6364136223846793005) + 1;
        double a = (double)(state & UINT64_C(0x001fffffffffffff));
        state = state * UINT64_C(6364136223846793005) + 1;
        double b = 1 + (double)(state & UINT64_C(0x000fffffffffffff));
        limbs_flex_integer ia = limbs_integer(a), ib = limbs_integer(b);
        CHECK(limbs_quotient(limbs_limb_mul(&ia, &one_l), ib) == a / b);
#if GB_FLEX_HAS_NATIVE_BITINT
        CHECK(bitint_quotient(bitint_integer(a) * bitint_integer(1.0), bitint_integer(b)) == a / b);
#endif
    }
    CHECK(limbs_quotient(fe_limb_u64(0), fe_limb_u64(1)) == 0);
    CHECK(limbs_quotient(fe_limb_u64(1), fe_limb_u64(2)) == 0);
    CHECK(limbs_quotient(fe_limb_u64(3), fe_limb_u64(2)) == 2 * DBL_TRUE_MIN);
    CHECK(limbs_quotient(fe_limb_u64(5), fe_limb_u64(2)) == 2 * DBL_TRUE_MIN);
    CHECK(limbs_quotient(fe_limb_u64(7), fe_limb_u64(2)) == 4 * DBL_TRUE_MIN);
    CHECK(limbs_quotient(fe_limb_u64((UINT64_C(1) << 53) - 1), fe_limb_u64(2)) == DBL_MIN);
    CHECK(limbs_quotient(fe_limb_u64((UINT64_C(1) << 54) - 1), fe_limb_u64(2)) == 2 * DBL_MIN);
    CHECK(limbs_quotient(limbs_integer(DBL_MAX), fe_limb_u64(1)) == DBL_MAX);
    CHECK(limbs_quotient(limbs_integer(DBL_MIN), fe_limb_u64(1)) == DBL_MIN);
#if GB_FLEX_HAS_NATIVE_BITINT
    CHECK(bitint_quotient(0, 1) == 0);
    CHECK(bitint_quotient(1, 2) == 0);
    CHECK(bitint_quotient(3, 2) == 2 * DBL_TRUE_MIN);
    CHECK(bitint_quotient(5, 2) == 2 * DBL_TRUE_MIN);
    CHECK(bitint_quotient(7, 2) == 4 * DBL_TRUE_MIN);
    CHECK(bitint_quotient(((bitint_flex_integer)1 << 53) - 1, 2) == DBL_MIN);
    CHECK(bitint_quotient(((bitint_flex_integer)1 << 54) - 1, 2) == 2 * DBL_MIN);
    CHECK(bitint_quotient(bitint_integer(DBL_MAX), 1) == DBL_MAX);
    CHECK(bitint_quotient(bitint_integer(DBL_MIN), 1) == DBL_MIN);
#endif

    for (unsigned impl = 0; impl < (GB_FLEX_HAS_NATIVE_BITINT ? 2u : 1u); ++impl) {
        struct gb_flex_item items[] = {{0, DBL_MAX, DBL_MAX, 1, 1},
                                       {0, DBL_MAX, DBL_MAX, 1, 3},
                                       {0, 1, 1, 1, DBL_TRUE_MIN},
                                       {0, 0, (double)INFINITY, DBL_TRUE_MIN, 1}};
        struct gb_flex_scratch scratch[4];
        double sizes[4];
#if GB_FLEX_HAS_NATIVE_BITINT
        if (impl)
            bitint_exact_allocate(items, 2, 1, scratch, sizes);
        else
#endif
            limbs_exact_allocate(items, 2, 1, scratch, sizes);
        CHECK(sizes[0] == 1 && sizes[1] == 0);
#if GB_FLEX_HAS_NATIVE_BITINT
        if (impl)
            bitint_exact_allocate(items, 3, 1, scratch, sizes);
        else
#endif
            limbs_exact_allocate(items, 3, 1, scratch, sizes);
        CHECK(sizes[0] == DBL_MAX * DBL_TRUE_MIN && sizes[1] == 0 &&
              sizes[2] == 1 - DBL_MAX * DBL_TRUE_MIN);
        items[0] = (struct gb_flex_item){0, 0, 1, DBL_MAX, 0};
#if GB_FLEX_HAS_NATIVE_BITINT
        if (impl)
            bitint_exact_allocate(items, 4, DBL_MAX, scratch, sizes);
        else
#endif
            limbs_exact_allocate(items, 4, DBL_MAX, scratch, sizes);
        for (size_t i = 0; i < 4; ++i)
            CHECK(isfinite(sizes[i]) && sizes[i] >= items[i].minimum &&
                  sizes[i] <= items[i].maximum);
        items[1] = items[3];
#if GB_FLEX_HAS_NATIVE_BITINT
        if (impl)
            bitint_exact_allocate(items, 2, 7, scratch, sizes);
        else
#endif
            limbs_exact_allocate(items, 2, 7, scratch, sizes);
        CHECK(sizes[0] == 1 && sizes[1] == 6);
    }
}

/* ---- 2. flex_test -------------------------------------------------------- */
static double fx_base(struct gb_flex_item item)
{
    return item.preferred < item.minimum   ? item.minimum
           : item.preferred > item.maximum ? item.maximum
                                           : item.preferred;
}
static long double fx_magnitude(long double value)
{
    return value < 0 ? -value : value;
}
static void fx_oracle(const struct gb_flex_item *items, size_t count, double available,
                      double *sizes)
{
    long double sum = 0;
    for (size_t i = 0; i < count; ++i)
        sum += (long double)fx_base(items[i]);
    bool grow = (long double)available >= sum;
    long double target = fx_magnitude((long double)available - sum), cap_sum = 0;
    double least = DBL_MAX;
    for (size_t i = 0; i < count; ++i) {
        double w = grow ? items[i].grow : items[i].shrink;
        if (w > 0) {
            long double cap = grow ? (long double)items[i].maximum - (long double)fx_base(items[i])
                                   : (long double)fx_base(items[i]) - (long double)items[i].minimum;
            cap_sum += cap;
            if (cap > 0 && w < least)
                least = w;
        }
    }
    long double low = 0, high = target / (long double)least;
    if (cap_sum <= target)
        low = high = (long double)INFINITY;
    while (low < high) {
        long double mid = (low + high) / 2;
        if (mid == low || mid == high)
            break;
        long double used = 0;
        for (size_t i = 0; i < count; ++i) {
            double w = grow ? items[i].grow : items[i].shrink;
            long double cap = grow ? (long double)items[i].maximum - (long double)fx_base(items[i])
                                   : (long double)fx_base(items[i]) - (long double)items[i].minimum;
            long double part = mid * (long double)w;
            used += part < cap ? part : cap;
        }
        if (used < target)
            low = mid;
        else
            high = mid;
    }
    for (size_t i = 0; i < count; ++i) {
        double b = fx_base(items[i]), w = grow ? items[i].grow : items[i].shrink;
        long double cap = grow ? (long double)items[i].maximum - (long double)b
                               : (long double)b - (long double)items[i].minimum;
        long double delta = w > 0 ? high * (long double)w : 0;
        sizes[i] = delta >= cap ? (grow ? items[i].maximum : items[i].minimum)
                                : (double)(grow ? (long double)b + delta : (long double)b - delta);
    }
}
static void fx_verify(const struct gb_flex_item *items, size_t count, double available)
{
    struct gb_flex_scratch *scratch = malloc(count * sizeof(*scratch));
    double *sizes = malloc(count * sizeof(*sizes)), *expected = malloc(count * sizeof(*expected));
    CHECK(!count || (scratch && sizes && expected));
    struct gb_flex_result result;
    CHECK(gb_flex_allocate(items, count, available, scratch, sizes, &result) == 0);
    fx_oracle(items, count, available, expected);
    long double sum = 0, scale = (long double)available;
    for (size_t i = 0; i < count; ++i)
        scale += (long double)fx_base(items[i]);
    for (size_t i = 0; i < count; ++i) {
        CHECK(isfinite(sizes[i]) && sizes[i] >= items[i].minimum && sizes[i] <= items[i].maximum);
        if (fx_magnitude((long double)sizes[i] - (long double)expected[i]) >
            8 * (long double)DBL_EPSILON * scale + 4 * (long double)DBL_TRUE_MIN) {
            fprintf(stderr, "item %zu/%zu available=%a actual=%a expected=%a scale=%La\n", i, count,
                    available, sizes[i], expected[i], scale);
            abort();
        }
        sum += (long double)sizes[i];
    }
    CHECK(fx_magnitude(result.occupied - sum) <= 8 * LDBL_EPSILON * sum);
    CHECK(result.remaining == (long double)available - result.occupied);
    free_sized(expected, count * sizeof(*expected));
    free_sized(sizes, count * sizeof(*sizes));
    free_sized(scratch, count * sizeof(*scratch));
}
static uint64_t fx_rng_state = 0x51e9fb0a314f2d6d;
static uint64_t fx_random64(void)
{
    fx_rng_state ^= fx_rng_state >> 12;
    fx_rng_state ^= fx_rng_state << 25;
    fx_rng_state ^= fx_rng_state >> 27;
    return fx_rng_state * UINT64_C(2685821657736338717);
}
static void test_flex(void)
{
    struct gb_flex_item valid = {1, 2, 3, 4, 5};
    struct gb_flex_scratch one_scratch;
    double one_size = 12;
    struct gb_flex_result one_res = {17, 19};
    struct gb_flex_item cases[] = {{(double)NAN, 2, 3, 4, 5},
                                   {-1, 2, 3, 4, 5},
                                   {(double)INFINITY, 2, 3, 4, 5},
                                   {1, (double)NAN, 3, 4, 5},
                                   {1, (double)INFINITY, 3, 4, 5},
                                   {1, -1, 3, 4, 5},
                                   {1, 2, (double)NAN, 4, 5},
                                   {1, 2, -(double)INFINITY, 4, 5},
                                   {1, 2, 0, 4, 5},
                                   {1, 2, 3, -1, 5},
                                   {1, 2, 3, (double)INFINITY, 5},
                                   {1, 2, 3, (double)NAN, 5},
                                   {1, 2, 3, 4, (double)NAN},
                                   {1, 2, 3, 4, -1},
                                   {1, 2, 3, 4, (double)INFINITY}};
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); ++i)
        CHECK(gb_flex_allocate(&cases[i], 1, 10, &one_scratch, &one_size, &one_res) == -EINVAL &&
              one_size == 12 && one_res.occupied == 17 && one_res.remaining == 19);
    double limits[] = {(double)NAN, (double)INFINITY, -(double)INFINITY, -1};
    for (size_t i = 0; i < sizeof(limits) / sizeof(*limits); ++i)
        CHECK(gb_flex_allocate(&valid, 1, limits[i], &one_scratch, &one_size, &one_res) ==
                  -EINVAL &&
              one_size == 12 && one_res.occupied == 17 && one_res.remaining == 19);
    CHECK(gb_flex_allocate(&valid, SIZE_MAX, 1, &one_scratch, &one_size, &one_res) == -EOVERFLOW &&
          one_size == 12 && one_res.occupied == 17 && one_res.remaining == 19);
    CHECK(gb_flex_allocate(nullptr, 1, 1, &one_scratch, &one_size, &one_res) == -EINVAL);
    CHECK(gb_flex_allocate(&valid, 1, 1, nullptr, &one_size, &one_res) == -EINVAL);
    CHECK(gb_flex_allocate(&valid, 1, 1, &one_scratch, nullptr, &one_res) == -EINVAL);
    CHECK(gb_flex_allocate(&valid, 1, 1, &one_scratch, &one_size, nullptr) == -EINVAL);
    struct gb_flex_item pair[] = {valid, cases[0]};
    double pair_sizes[] = {11, 12};
    struct gb_flex_scratch pair_scratch[2];
    memset(pair_scratch, 0xa5, sizeof(pair_scratch));
    unsigned char before[sizeof(pair_scratch)];
    memcpy(before, pair_scratch, sizeof(before));
    CHECK(gb_flex_allocate(pair, 2, 1, pair_scratch, pair_sizes, &one_res) == -EINVAL &&
          pair_sizes[0] == 11 && pair_sizes[1] == 12 &&
          memcmp(before, pair_scratch, sizeof(before)) == 0);

    struct gb_flex_item exact_items[] = {{10, 20, 25, 1, 1}, {10, 20, 100, 3, 1}, {3, 9, 90, 0, 0}};
    struct gb_flex_scratch scratch[3];
    double sizes[3];
    struct gb_flex_result result;
    CHECK(gb_flex_allocate(exact_items, 3, 89, scratch, sizes, &result) == 0 && sizes[0] == 25 &&
          sizes[1] == 55 && sizes[2] == 9 && result.remaining == 0);
    CHECK(gb_flex_allocate(exact_items, 3, 29, scratch, sizes, &result) == 0 && sizes[0] == 10 &&
          sizes[1] == 10 && sizes[2] == 9 && result.remaining == 0);
    CHECK(gb_flex_allocate(exact_items, 3, 4, scratch, sizes, &result) == 0 &&
          result.remaining == -25);
    CHECK(gb_flex_allocate(exact_items, 3, 200, scratch, sizes, &result) == 0 && sizes[0] == 25 &&
          sizes[1] == 100 && sizes[2] == 9 && result.remaining == 66);
    CHECK(gb_flex_allocate(nullptr, 0, 23, nullptr, nullptr, &result) == 0 &&
          result.occupied == 0 && result.remaining == 23);
    struct gb_flex_item extremes[] = {{0, 0, 1, DBL_MAX, 0},
                                      {0, 0, (double)INFINITY, DBL_TRUE_MIN, 0}};
    CHECK(gb_flex_allocate(extremes, 2, 7, scratch, sizes, &result) == 0 && sizes[0] == 1 &&
          sizes[1] == 6 && result.remaining == 0);
    struct gb_flex_item wide[] = {{0, DBL_MAX, DBL_MAX, 1, 1}, {0, DBL_MAX, DBL_MAX, 1, 1}};
    CHECK(gb_flex_allocate(wide, 2, DBL_MAX, scratch, sizes, &result) == 0 &&
          sizes[0] == DBL_MAX / 2 && sizes[1] == DBL_MAX / 2 && result.remaining == 0);
    wide[0].shrink = wide[1].shrink = 0;
    CHECK(gb_flex_allocate(wide, 2, 0, scratch, sizes, &result) == 0 &&
          result.occupied == 2 * (long double)DBL_MAX && isfinite(result.remaining));
    wide[0].shrink = wide[1].shrink = 1;
    CHECK(gb_flex_allocate(wide, 1, 1, scratch, sizes, &result) == 0 && sizes[0] == 1 &&
          result.remaining == 0);
    CHECK(gb_flex_allocate(wide, 2, 1, scratch, sizes, &result) == 0 && sizes[0] == 0.5 &&
          sizes[1] == 0.5 && result.remaining == 0);
    CHECK(gb_flex_allocate(wide, 2, DBL_MIN, scratch, sizes, &result) == 0 &&
          sizes[0] == DBL_MIN / 2 && sizes[1] == DBL_MIN / 2 && result.remaining == 0);
    CHECK(gb_flex_allocate(wide, 1, DBL_TRUE_MIN, scratch, sizes, &result) == 0 &&
          sizes[0] == DBL_TRUE_MIN && result.remaining == 0);
    CHECK(gb_flex_allocate(wide, 2, DBL_TRUE_MIN, scratch, sizes, &result) == 0 && sizes[0] == 0 &&
          sizes[1] == 0 && result.remaining == (long double)DBL_TRUE_MIN);
    CHECK(gb_flex_allocate(wide, 2, 3 * DBL_TRUE_MIN, scratch, sizes, &result) == 0 &&
          sizes[0] == 2 * DBL_TRUE_MIN && sizes[1] == 2 * DBL_TRUE_MIN &&
          result.remaining == -(long double)DBL_TRUE_MIN);

    struct gb_flex_item items[37];
    for (unsigned code = 0; code < 4096; ++code) {
        unsigned value = code;
        for (size_t i = 0; i < 3; ++i) {
            items[i] =
                (struct gb_flex_item){(double)(i % 2), (value % 4) * 2, 1 + (value / 4 % 4) * 3,
                                      value / 16 % 3, value / 48 % 3};
            value = value / 16 + 17;
        }
        fx_verify(items, 3, code % 33);
    }
    for (unsigned trial = 0; trial < 4000; ++trial) {
        size_t count = 1 + fx_random64() % 37;
        for (size_t i = 0; i < count; ++i) {
            double minimum = (double)(fx_random64() % 100) / 8;
            double maximum = minimum + (double)(fx_random64() % 800) / 8;
            if (fx_random64() % 4 == 0)
                maximum = (double)INFINITY;
            items[i] = (struct gb_flex_item){minimum, (double)(fx_random64() % 600) / 8, maximum,
                                             (double)(fx_random64() % 31) / 8,
                                             (double)(fx_random64() % 31) / 8};
        }
        double available = (double)(fx_random64() % (count * 100));
        fx_verify(items, count, available);
        for (size_t i = 0; i < count / 2; ++i) {
            struct gb_flex_item tmp = items[i];
            items[i] = items[count - 1 - i];
            items[count - 1 - i] = tmp;
        }
        fx_verify(items, count, available);
    }
    double values[] = {0, DBL_TRUE_MIN, DBL_MIN, 0x1p-900, 0x1p-100, 1, 0x1p100, 0x1p900, DBL_MAX};
    for (unsigned trial = 0; trial < 500; ++trial) {
        size_t count = 1 + fx_random64() % 37;
        for (size_t i = 0; i < count; ++i) {
            double a = values[fx_random64() % 9], b = values[fx_random64() % 9];
            items[i] =
                (struct gb_flex_item){a < b ? a : b, values[fx_random64() % 9], a > b ? a : b,
                                      values[fx_random64() % 9], values[fx_random64() % 9]};
        }
        fx_verify(items, count, values[fx_random64() % 9]);
    }
    size_t large_count = 8193;
    struct gb_flex_item *large = malloc(large_count * sizeof(*large));
    CHECK(large != nullptr);
    for (size_t i = 0; i < large_count; ++i) {
        uint64_t bits = ((uint64_t)(1 + i % 2046)) << 52;
        double w;
        memcpy(&w, &bits, sizeof(w));
        large[i] = (struct gb_flex_item){0, 0, 1, w, 1};
    }
    fx_verify(large, large_count, (double)large_count / 2);
    free_sized(large, large_count * sizeof(*large));
}

/* ---- 3. flow_test -------------------------------------------------------- */
struct fl_measures {
    const double *height, *baseline;
    size_t calls, fail;
    bool invalid;
    const double *maximum;
};
static int fl_measure(void *opaque, size_t idx, double main_sz, double cross_sz,
                      struct gb_flow_measurement *out)
{
    struct fl_measures *m = opaque;
    CHECK(isfinite(main_sz) && main_sz >= 0 && !isnan(cross_sz) && cross_sz >= 0);
    if (m->calls++ == m->fail)
        return -EIO;
    *out = (struct gb_flow_measurement){isfinite(cross_sz) ? cross_sz : m->height[idx],
                                        m->baseline ? m->baseline[idx] : m->height[idx] * 0.75, 0,
                                        m->maximum ? m->maximum[idx] : HUGE_VAL};
    if (m->invalid)
        out->baseline = (double)NAN;
    return 0;
}
static struct gb_flow_item fl_item(double minimum, double preferred, double maximum,
                                   enum gb_flow_align align)
{
    return (struct gb_flow_item){
        .main = {minimum, preferred, maximum, 1, 1}, .align = align, .elidable = true};
}
static struct gb_flow_result fl_run_bounded(const struct gb_flow_item *items, size_t count,
                                            struct gb_flow_options options, const double *height,
                                            const double *baseline, const double *maximum,
                                            struct gb_flow_box *boxes)
{
    size_t bytes;
    CHECK(gb_flow_scratch_size(count, &bytes) == 0);
    void *scratch = bytes ? malloc(bytes) : nullptr;
    CHECK(!bytes || scratch);
    struct fl_measures m = {height, baseline, 0, SIZE_MAX, false, maximum};
    struct gb_flow_result result;
    CHECK(gb_flow_allocate(items, count, &options, fl_measure, &m, scratch, bytes, boxes,
                           &result) == 0);
    free_sized(scratch, bytes);
    return result;
}
static struct gb_flow_result fl_run(const struct gb_flow_item *items, size_t count,
                                    struct gb_flow_options options, const double *height,
                                    const double *baseline, struct gb_flow_box *boxes)
{
    return fl_run_bounded(items, count, options, height, baseline, nullptr, boxes);
}
static bool fl_close(double actual, double expected)
{
    return fabs(actual - expected) <= 1e-10 * fmax(1, fabs(expected));
}
static int fl_dependent_measure(void *opaque, size_t id, double main_sz, double cross_sz,
                                struct gb_flow_measurement *out)
{
    (void)id;
    bool *change = opaque;
    *out = (struct gb_flow_measurement){isfinite(cross_sz) ? cross_sz : 1, 1, main_sz / 4,
                                        main_sz / 2};
    if (*change && isfinite(cross_sz))
        out->maximum += 1;
    return 0;
}
static uint64_t fl_rng = UINT64_C(0x219e846a27d21573);
static unsigned fl_random(unsigned limit)
{
    fl_rng ^= fl_rng >> 12;
    fl_rng ^= fl_rng << 25;
    fl_rng ^= fl_rng >> 27;
    return (unsigned)((fl_rng * UINT64_C(2685821657736338717)) % limit);
}
static void test_flow(void)
{
    {
        struct gb_flow_item items[] = {fl_item(0, 20, HUGE_VAL, GB_FLOW_START),
                                       fl_item(0, 30, HUGE_VAL, GB_FLOW_CENTER),
                                       fl_item(0, 40, HUGE_VAL, GB_FLOW_END)};
        const double heights[] = {10, 20, 30};
        struct gb_flow_box boxes[3];
        struct gb_flow_options o = {.main = 130, .cross = 40, .gap = 5};
        struct gb_flow_result r = fl_run(items, 3, o, heights, nullptr, boxes);
        CHECK(r.lines == 1 && r.visible == 3 && r.main == 130 && r.cross == 40);
        CHECK(boxes[0].main_size == 30 && boxes[1].main_size == 40 && boxes[2].main_size == 50 &&
              boxes[0].main == 0 && boxes[1].main == 35 && boxes[2].main == 80 &&
              boxes[0].cross == 0 && boxes[1].cross == 10 && boxes[2].cross == 10 &&
              r.max_main == 130);
        o.main = 70;
        r = fl_run(items, 3, o, heights, nullptr, boxes);
        CHECK(boxes[0].main_size == 10 && boxes[1].main_size == 20 && boxes[2].main_size == 30 &&
              r.max_main == 70);
        o = (struct gb_flow_options){
            .main = 55, .cross = HUGE_VAL, .gap = 5, .line_gap = 7, .wrap = true};
        r = fl_run(items, 3, o, heights, nullptr, boxes);
        CHECK(r.lines == 2 && r.cross == 57 && boxes[0].main_size == 20 &&
              boxes[1].main_size == 30 && boxes[2].main_size == 55 && boxes[1].cross == 0 &&
              boxes[2].cross == 27);
        o.cross = 100;
        o.align_content = GB_FLOW_PACK_BETWEEN;
        r = fl_run(items, 3, o, heights, nullptr, boxes);
        CHECK(r.cross == 100 && boxes[2].cross == 70);
        o.align_content = GB_FLOW_PACK_STRETCH;
        items[0].align = items[1].align = items[2].align = GB_FLOW_STRETCH;
        items[0].cross_before = 2;
        items[0].cross_after = 3;
        const double maxima[] = {15, HUGE_VAL, HUGE_VAL};
        r = fl_run_bounded(items, 3, o, heights, nullptr, maxima, boxes);
        CHECK(r.lines == 2 && boxes[0].cross == 2 && boxes[0].cross_size == 15 &&
              boxes[1].cross_size == 41.5 && boxes[2].cross == 48.5 && boxes[2].cross_size == 51.5);

        struct gb_flow_item baseline_items[] = {fl_item(0, 10, 10, GB_FLOW_BASELINE),
                                                fl_item(0, 10, 10, GB_FLOW_BASELINE)};
        const double baselines[] = {8, 12};
        r = fl_run(baseline_items, 2, (struct gb_flow_options){.main = HUGE_VAL, .cross = HUGE_VAL},
                   heights, baselines, boxes);
        CHECK(r.main == 20 && r.cross == 20 && boxes[0].cross == 4 && boxes[1].cross == 0 &&
              boxes[0].cross + baselines[0] == boxes[1].cross + baselines[1]);
        const double outside[] = {-2, 12};
        r = fl_run(baseline_items, 2, (struct gb_flow_options){.main = HUGE_VAL, .cross = HUGE_VAL},
                   heights, outside, boxes);
        CHECK(r.cross == 24 && boxes[0].cross == 14 && boxes[1].cross == 0);

        for (size_t i = 0; i < 3; ++i) {
            items[i] = fl_item(20, 20, 20, GB_FLOW_START);
            items[i].main.grow = items[i].main.shrink = 0;
        }
        items[0].main_before = -15;
        o = (struct gb_flow_options){.main = 50, .cross = 30, .gap = 5};
        r = fl_run(items, 3, o, heights, nullptr, boxes);
        CHECK(boxes[0].main == -15 && boxes[1].main == 10 && boxes[2].main == 35 &&
              r.min_main == -15 && r.max_main == 55);
        o.main = 80;
        o.justify = GB_FLOW_PACK_BETWEEN;
        r = fl_run(items, 3, o, heights, nullptr, boxes);
        CHECK(boxes[1].main == 22.5 && boxes[2].main == 60 && r.max_main == 80);
        o.justify = GB_FLOW_PACK_EVENLY;
        r = fl_run(items, 3, o, heights, nullptr, boxes);
        CHECK(boxes[0].main == -8.75 && boxes[1].main == 22.5 && boxes[2].main == 53.75);
    }
    {
        struct gb_flow_item items[] = {fl_item(40, 60, 80, GB_FLOW_START),
                                       fl_item(40, 60, 80, GB_FLOW_START),
                                       fl_item(40, 60, 80, GB_FLOW_START)};
        items[0].priority = INT64_MAX;
        items[0].elidable = false;
        items[1].priority = items[2].priority = INT64_MIN;
        const double heights[] = {10, 10, 10};
        struct gb_flow_box boxes[3];
        struct gb_flow_options o = {.main = 85, .cross = 20, .gap = 5, .elide = true};
        struct gb_flow_result r = fl_run(items, 3, o, heights, nullptr, boxes);
        CHECK(r.visible == 2 && r.lines == 1 && !boxes[0].flags && !boxes[1].flags &&
              boxes[2].flags == GB_FLOW_HIDDEN && boxes[0].main_size == 40 &&
              boxes[1].main_size == 40 && r.max_main == 85);
        o.main = 31;
        r = fl_run(items, 3, o, heights, nullptr, boxes);
        CHECK(r.visible == 1 && r.max_main == 40 && boxes[1].flags && boxes[2].flags);
        o.wrap = true;
        r = fl_run(items, 3, o, heights, nullptr, boxes);
        CHECK(r.visible == 1 && r.max_main == 40);
        items[0].elidable = true;
        r = fl_run(items, 3, o, heights, nullptr, boxes);
        CHECK(r.visible == 0 && r.lines == 0 && r.min_main == 0 && r.max_main == 0);
        o.elide = false;
        r = fl_run(items, 3, o, heights, nullptr, boxes);
        CHECK(r.visible == 3 && r.lines == 3 && r.max_main == 40 && r.max_cross == 30);
    }
    {
        struct gb_flow_item items[] = {fl_item(0, 20, 100, GB_FLOW_STRETCH),
                                       fl_item(0, 20, 100, GB_FLOW_STRETCH)};
        double heights[] = {10, 10};
        struct gb_flow_options o = {.main = 60, .cross = 30};
        size_t bytes;
        CHECK(gb_flow_scratch_size(2, &bytes) == 0);
        void *scratch = malloc(bytes);
        CHECK(scratch != nullptr);
        struct gb_flow_box boxes[2], before[2];
        struct gb_flow_result result, old;
        memset(boxes, 0x5a, sizeof(boxes));
        memcpy(before, boxes, sizeof(boxes));
        memset(&result, 0xa5, sizeof(result));
        memcpy(&old, &result, sizeof(result));
        for (size_t fail = 0; fail < 4; ++fail) {
            struct fl_measures m = {heights, nullptr, 0, fail, false, nullptr};
            CHECK(gb_flow_allocate(items, 2, &o, fl_measure, &m, scratch, bytes, boxes, &result) ==
                      -EIO &&
                  !memcmp(boxes, before, sizeof(boxes)) && !memcmp(&result, &old, sizeof(result)));
        }
        struct fl_measures m = {heights, nullptr, 0, SIZE_MAX, true, nullptr};
        CHECK(gb_flow_allocate(items, 2, &o, fl_measure, &m, scratch, bytes, boxes, &result) ==
              -ERANGE);
        m.invalid = false;
        CHECK(gb_flow_allocate(items, 2, &o, fl_measure, &m, scratch, bytes - 1, boxes, &result) ==
              -EINVAL);
        CHECK(gb_flow_allocate(items, 2, &o, fl_measure, &m, scratch, bytes,
                               (struct gb_flow_box *)scratch, &result) == -EINVAL);
        items[0].main.minimum = (double)NAN;
        CHECK(gb_flow_allocate(items, 2, &o, fl_measure, &m, scratch, bytes, boxes, &result) ==
              -EINVAL);
        items[0] = fl_item(DBL_MAX, DBL_MAX, DBL_MAX, GB_FLOW_START);
        items[1] = items[0];
        o.main = HUGE_VAL;
        CHECK(gb_flow_allocate(items, 2, &o, fl_measure, &m, scratch, bytes, boxes, &result) ==
                  -EOVERFLOW &&
              !memcmp(boxes, before, sizeof(boxes)) && !memcmp(&result, &old, sizeof(result)));
        size_t untouched = 17;
        CHECK(gb_flow_scratch_size(SIZE_MAX, &untouched) == -EOVERFLOW && untouched == 17);
        o = (struct gb_flow_options){.main = 50, .cross = HUGE_VAL};
        CHECK(gb_flow_allocate(nullptr, 0, &o, nullptr, nullptr, scratch, bytes, nullptr,
                               &result) == 0 &&
              result.main == 50 && result.cross == 0 && result.visible == 0);
        free_sized(scratch, bytes);
    }
    for (unsigned trial = 0; trial < 4096; ++trial) {
        struct gb_flow_item items[32];
        struct gb_flow_box boxes[32];
        double heights[32], sum = 0;
        size_t count = fl_random(32) + 1;
        for (size_t i = 0; i < count; ++i) {
            double preferred = 20 + fl_random(21);
            items[i] = fl_item(0, preferred, HUGE_VAL, GB_FLOW_CENTER);
            sum += preferred;
            heights[i] = fl_random(31);
        }
        double gap = fl_random(9), available = sum * (0.7 + fl_random(81) / 100.0);
        struct gb_flow_options o = {
            .main = available + (double)(count - 1) * gap, .cross = 40, .gap = gap};
        struct gb_flow_result r = fl_run(items, count, o, heights, nullptr, boxes);
        double adjustment = (available - sum) / (double)count, position = 0;
        CHECK(r.lines == 1 && r.visible == count);
        for (size_t i = 0; i < count; ++i) {
            double expected = items[i].main.preferred + adjustment;
            CHECK(fl_close(boxes[i].main_size, expected) && fl_close(boxes[i].main, position) &&
                  boxes[i].cross == (40 - heights[i]) / 2 && !boxes[i].flags);
            position += expected + gap;
        }
        CHECK(fl_close(r.max_main, o.main));
    }
    {
        enum { DEPTH = 20000 };
        struct fl_frame {
            struct gb_flow_cursor *cursor;
            struct gb_flow_query query;
            struct gb_flow_box box;
            struct gb_flow_result result;
        };
        size_t bytes;
        CHECK(gb_flow_scratch_size(1, &bytes) == 0);
        size_t stride = (bytes + alignof(max_align_t) - 1) & ~(alignof(max_align_t) - 1);
        uint8_t *scratch = malloc(stride * DEPTH);
        struct fl_frame *frames = calloc(DEPTH, sizeof(*frames));
        CHECK(scratch && frames);
        struct gb_flow_item child = fl_item(0, 1, HUGE_VAL, GB_FLOW_START);
        struct gb_flow_options options = {.main = 100, .cross = HUGE_VAL};
        for (size_t i = 0; i < DEPTH; ++i) {
            frames[i].result.lines = 777;
            frames[i].box.main = 12345;
            CHECK(gb_flow_begin(&child, 1, &options, scratch + i * stride, bytes, &frames[i].box,
                                &frames[i].result, &frames[i].cursor) == 0);
        }
        size_t depth = 0, requests = 0;
        for (;;) {
            struct fl_frame *f = &frames[depth];
            int r = gb_flow_next(f->cursor, &f->query);
            CHECK(r == 1 || r == 2);
            if (r == 1) {
                CHECK(frames[0].box.main == 12345 && frames[0].result.lines == 777);
                struct gb_flow_query repeated;
                CHECK(gb_flow_next(f->cursor, &repeated) == 1 && repeated.owner == f->cursor &&
                      repeated.item == f->query.item && repeated.serial == f->query.serial &&
                      repeated.main == f->query.main && repeated.cross == f->query.cross);
                struct gb_flow_measurement value = {7, 5, 0, HUGE_VAL};
                struct gb_flow_query wrong = repeated;
                wrong.owner = frames[(depth + 1) % DEPTH].cursor;
                CHECK(gb_flow_answer(f->cursor, &wrong, &value) == -EINVAL);
                wrong = repeated;
                ++wrong.serial;
                CHECK(gb_flow_answer(f->cursor, &wrong, &value) == -EINVAL);
                wrong = repeated;
                wrong.main += 1;
                CHECK(gb_flow_answer(f->cursor, &wrong, &value) == -EINVAL);
                ++requests;
                if (depth + 1 < DEPTH)
                    ++depth;
                else
                    CHECK(gb_flow_answer(f->cursor, &f->query, &value) == 0);
            } else {
                CHECK(f->result.main == 100 && f->result.cross == 7 && f->box.main_size == 100 &&
                      f->box.cross_size == 7 && f->result.lines == 1);
                struct gb_flow_measurement value = {f->result.cross, 5, 0, HUGE_VAL};
                CHECK(gb_flow_answer(f->cursor, &f->query, &value) == -EINVAL);
                if (!depth)
                    break;
                struct fl_frame *parent = &frames[--depth];
                CHECK(gb_flow_answer(parent->cursor, &parent->query, &value) == 0);
            }
        }
        CHECK(requests == DEPTH);
        free_sized(frames, DEPTH * sizeof(*frames));
        free_sized(scratch, stride * DEPTH);
    }
    {
        struct gb_flow_item items[] = {fl_item(0, 10, HUGE_VAL, GB_FLOW_STRETCH),
                                       fl_item(0, 10, HUGE_VAL, GB_FLOW_STRETCH)};
        size_t bytes;
        CHECK(gb_flow_scratch_size(2, &bytes) == 0);
        void *scratch = malloc(bytes);
        CHECK(scratch != nullptr);
        struct gb_flow_options options = {.main = 80, .cross = 50};
        struct gb_flow_box boxes[2];
        struct gb_flow_result result;
        bool change = false;
        CHECK(gb_flow_allocate(items, 2, &options, fl_dependent_measure, &change, scratch, bytes,
                               boxes, &result) == 0 &&
              boxes[0].main_size == 40 && boxes[0].cross_size == 20 && boxes[1].cross_size == 20);
        options.main = 40;
        CHECK(gb_flow_allocate(items, 2, &options, fl_dependent_measure, &change, scratch, bytes,
                               boxes, &result) == 0 &&
              boxes[0].main_size == 20 && boxes[0].cross_size == 10 && boxes[1].cross_size == 10);
        struct gb_flow_box before[2];
        memcpy(before, boxes, sizeof(boxes));
        struct gb_flow_result previous = result;
        change = true;
        CHECK(gb_flow_allocate(items, 2, &options, fl_dependent_measure, &change, scratch, bytes,
                               boxes, &result) == -EPROTO &&
              !memcmp(boxes, before, sizeof(boxes)) && !memcmp(&result, &previous, sizeof(result)));
        free_sized(scratch, bytes);
    }
}

/* ---- 4. box_test --------------------------------------------------------- */
static uint64_t bx_text_node(const struct gb_declarations *d,
                             const struct gb_view_topology *topology, const char *text)
{
    const struct gb_view_node *nodes = gb_view_topology_nodes(topology);
    for (uint64_t i = 0; i < gb_view_topology_count(topology); ++i) {
        const struct gb_decl_node *node =
            gb_declarations_node(d, gb_view_node_definition(&nodes[i]));
        if (node->kind != GB_VIEW_TEXT)
            continue;
        struct gb_config_value v;
        CHECK(gb_config_get(gb_declarations_input(d), node->literal.source, &v) == 0);
        if (v.text.length == strlen(text) && !memcmp(v.text.data, text, strlen(text)))
            return i;
    }
    CHECK(false);
    return 0;
}
static void bx_length_is(const struct gb_box_style *style, enum gb_box_length_slot slot,
                         enum gb_box_unit unit, double value)
{
    struct gb_box_length length = gb_box_length_get(style, slot);
    CHECK(length.unit == unit && length.value == value);
}
static void bx_set_length(struct gb_box_style *style, enum gb_box_length_slot slot,
                          enum gb_box_unit unit, double value)
{
    unsigned shift = slot * 3;
    style->units = (style->units & ~(UINT64_C(7) << shift)) | ((uint64_t)unit << shift);
    style->lengths[slot] = value;
}
static void test_box(void)
{
    {
        static const char text[] =
            "schema 1\n"
            "theme font_size=12 padding_left=19 margin_left=10 { padding 3 4 }\n"
            "view main layout=row {\n"
            "    style padding_right=11 min_width=\"25%\" max_width=\"75%\" width=\"${width}\" "
            "flex=2.5 flex_shrink=3 flex_basis=max-content align=center "
            "align_content=space-between justify=space-around wrap=#true overflow=elide "
            "elidable=#false priority=-5 column_gap=13 {\n"
            "        padding 7 8\n"
            "        margin -1 2 3 4\n"
            "        height px=40\n"
            "        tokens width=\"50%\"\n"
            "    }\n"
            "    text inherit {\n"
            "        style align_self=end max_width=none font_size=20 {\n"
            "            padding inherit=#true\n"
            "            width inherit=#true\n"
            "            flex inherit=#true\n"
            "            margin initial=#true\n"
            "            min_width unset=#true\n"
            "            tokens width=\"90%\"\n"
            "        }\n"
            "    }\n"
            "    use template { style padding=9 margin_left=-5 column_gap=7 { width percent=33 } "
            "}\n"
            "    text plain { style font_size=15 }\n"
            "    text paint { style background=\"#abcdef\" }\n"
            "}\n"
            "view template layout=column {\n"
            "    style padding_left=99 { padding 4 3 }\n"
            "    text inside\n"
            "}\n"
            "view bad type=text text=bad { style min_width=20 max_width=\"0%\" }\n"
            "output view=main { style padding_left=22 { gap 2 9 } }\n";
        struct gb_declarations *d = style_compile(text);
        struct gb_view_snapshot *snapshot = style_snapshot(d, "main");
        uint32_t base[] = {style_member(d, 0, "theme"), gb_declarations_output(d, 0)->style};
        struct gb_style_engine *engine;
        CHECK(gb_style_engine_create(&engine, d, base, 2, 1 << 26) == 0);
        struct gb_style_sheet *sheet = nullptr;
        struct gb_style_error error;
        CHECK(gb_style_sheet_prepare(engine, snapshot, &sheet, &error) == 0);
        const struct gb_box_profile *root = gb_style_sheet_box(sheet, 0);
        CHECK(root != nullptr);
        bx_length_is(&root->style, GB_BOX_PADDING_TOP, GB_BOX_PX, 7);
        bx_length_is(&root->style, GB_BOX_PADDING_RIGHT, GB_BOX_PX, 11);
        bx_length_is(&root->style, GB_BOX_PADDING_BOTTOM, GB_BOX_PX, 7);
        bx_length_is(&root->style, GB_BOX_PADDING_LEFT, GB_BOX_PX, 8);
        bx_length_is(&root->style, GB_BOX_MARGIN_TOP, GB_BOX_PX, -1);
        bx_length_is(&root->style, GB_BOX_MARGIN_RIGHT, GB_BOX_PX, 2);
        bx_length_is(&root->style, GB_BOX_MARGIN_BOTTOM, GB_BOX_PX, 3);
        bx_length_is(&root->style, GB_BOX_MARGIN_LEFT, GB_BOX_PX, 4);
        bx_length_is(&root->style, GB_BOX_WIDTH, GB_BOX_PERCENT, 50);
        bx_length_is(&root->style, GB_BOX_HEIGHT, GB_BOX_PX, 40);
        bx_length_is(&root->style, GB_BOX_MIN_WIDTH, GB_BOX_PERCENT, 25);
        bx_length_is(&root->style, GB_BOX_MAX_WIDTH, GB_BOX_PERCENT, 75);
        bx_length_is(&root->style, GB_BOX_BASIS, GB_BOX_MAX_CONTENT, 0);
        bx_length_is(&root->style, GB_BOX_COLUMN_GAP, GB_BOX_PX, 13);
        bx_length_is(&root->style, GB_BOX_ROW_GAP, GB_BOX_PX, 2);
        CHECK(root->style.grow == 2.5 && root->style.shrink == 3 && root->style.priority == -5 &&
              root->style.align == GB_FLOW_CENTER && root->style.justify == GB_FLOW_PACK_AROUND &&
              root->style.align_content == GB_FLOW_PACK_BETWEEN &&
              root->style.overflow == GB_BOX_ELIDE && root->style.flags == GB_BOX_WRAP &&
              !root->style.ext_tag);
        uint32_t st =
            style_member(d, style_member(d, style_member(d, 0, "views"), "main"), "style");
        CHECK(root->origins[GB_BOX_PADDING_LEFT].usage == style_member(d, st, "padding") &&
              root->origins[GB_BOX_PADDING_RIGHT].usage == style_member(d, st, "padding_right"));
        const struct gb_view_topology *topology = gb_style_sheet_topology(sheet);
        uint64_t inherit = bx_text_node(d, topology, "inherit");
        const struct gb_box_profile *child = gb_style_sheet_box(sheet, inherit);
        bx_length_is(&child->style, GB_BOX_WIDTH, GB_BOX_PERCENT, 50);
        bx_length_is(&child->style, GB_BOX_PADDING_RIGHT, GB_BOX_PX, 11);
        bx_length_is(&child->style, GB_BOX_MIN_WIDTH, GB_BOX_AUTO, 0);
        bx_length_is(&child->style, GB_BOX_MAX_WIDTH, GB_BOX_NONE, 0);
        bx_length_is(&child->style, GB_BOX_MARGIN_LEFT, GB_BOX_PX, 0);
        CHECK(child->style.grow == 2.5 && child->style.shrink == 1 && child->style.priority == 0 &&
              child->style.align_self == GB_FLOW_END && child->style.flags == GB_BOX_ELIDABLE);
        uint64_t inside = bx_text_node(d, topology, "inside");
        const struct gb_view_node *nodes = gb_view_topology_nodes(topology);
        uint64_t reference_root = inside - nodes[inside].parent_distance;
        const struct gb_box_profile *reference = gb_style_sheet_box(sheet, reference_root);
        for (unsigned i = GB_BOX_PADDING_TOP; i <= GB_BOX_PADDING_LEFT; ++i)
            bx_length_is(&reference->style, (enum gb_box_length_slot)i, GB_BOX_PX, 9);
        bx_length_is(&reference->style, GB_BOX_WIDTH, GB_BOX_PERCENT, 33);
        CHECK(gb_style_sheet_box(sheet, reference_root - 1) == reference);
        const struct gb_box_profile *plain =
            gb_style_sheet_box(sheet, bx_text_node(d, topology, "plain"));
        CHECK(plain == gb_style_sheet_box(sheet, inside) &&
              plain == gb_style_sheet_box(sheet, bx_text_node(d, topology, "paint")));
        CHECK(!gb_box_property(GB_BYTES_LITERAL("background")) &&
              gb_box_property(GB_BYTES_LITERAL("margin_left")));
        struct gb_box_profile defaults = gb_box_profile_default();
        CHECK(!memcmp(plain, &defaults, sizeof(defaults)));
        struct gb_view_snapshot *bad = style_snapshot(d, "bad");
        struct gb_style_sheet *old = sheet;
        size_t allocated = gb_style_engine_allocation(engine);
        CHECK(gb_style_sheet_prepare(engine, bad, &sheet, &error) == -EINVAL && sheet == old &&
              gb_style_engine_allocation(engine) == allocated && error.usage != GB_SCHEMA_NONE &&
              error.value != GB_SCHEMA_NONE);
        gb_view_snapshot_release(bad);
        gb_view_snapshot_release(snapshot);
        gb_declarations_destroy(&d);
        gb_style_engine_destroy(&engine);
        bx_length_is(&reference->style, GB_BOX_MARGIN_LEFT, GB_BOX_PX, -5);
        gb_style_sheet_release(sheet);
    }
    {
        struct gb_box_style s = gb_box_style_default();
        double out = 17, missing = (double)NAN;
        bx_set_length(&s, GB_BOX_WIDTH, GB_BOX_PERCENT, 50);
        CHECK(gb_box_length_resolve(&s, GB_BOX_WIDTH, 200, missing, missing, missing, &out) == 0 &&
              out == 100);
        CHECK(gb_box_length_resolve(&s, GB_BOX_WIDTH, missing, 12, 1, 20, &out) == -EAGAIN &&
              out == 100);
        CHECK(gb_box_length_resolve(&s, GB_BOX_WIDTH, HUGE_VAL, 12, 1, 20, &out) == -EAGAIN &&
              out == 100);
        CHECK(gb_box_length_resolve(&s, GB_BOX_WIDTH, -1, 12, 1, 20, &out) == -EINVAL &&
              out == 100);
        bx_set_length(&s, GB_BOX_WIDTH, GB_BOX_PERCENT, 0);
        CHECK(gb_box_length_resolve(&s, GB_BOX_WIDTH, missing, missing, missing, missing, &out) ==
                  0 &&
              out == 0);
        bx_set_length(&s, GB_BOX_WIDTH, GB_BOX_PERCENT, 100);
        CHECK(gb_box_length_resolve(&s, GB_BOX_WIDTH, DBL_TRUE_MIN, missing, missing, missing,
                                    &out) == 0 &&
              out == DBL_TRUE_MIN);
        bx_set_length(&s, GB_BOX_WIDTH, GB_BOX_PERCENT, 50);
        CHECK(gb_box_length_resolve(&s, GB_BOX_WIDTH, DBL_TRUE_MIN, missing, missing, missing,
                                    &out) == -ERANGE &&
              out == DBL_TRUE_MIN);
        bx_set_length(&s, GB_BOX_WIDTH, GB_BOX_PERCENT, DBL_MAX);
        CHECK(gb_box_length_resolve(&s, GB_BOX_WIDTH, 100, missing, missing, missing, &out) == 0 &&
              out == DBL_MAX);
        CHECK(gb_box_length_resolve(&s, GB_BOX_WIDTH, DBL_MAX, missing, missing, missing, &out) ==
                  -ERANGE &&
              out == DBL_MAX);
        bx_set_length(&s, GB_BOX_MARGIN_LEFT, GB_BOX_PX, -7);
        CHECK(gb_box_length_resolve(&s, GB_BOX_MARGIN_LEFT, missing, missing, missing, missing,
                                    &out) == 0 &&
              out == -7);
        bx_set_length(&s, GB_BOX_WIDTH, GB_BOX_AUTO, 0);
        CHECK(gb_box_length_resolve(&s, GB_BOX_WIDTH, missing, 9, missing, missing, &out) == 0 &&
              out == 9);
        CHECK(gb_box_length_resolve(&s, GB_BOX_WIDTH, 20, missing, 3, 8, &out) == -EAGAIN &&
              out == 9);
        bx_set_length(&s, GB_BOX_WIDTH, GB_BOX_MIN_CONTENT, 0);
        CHECK(gb_box_length_resolve(&s, GB_BOX_WIDTH, missing, missing, 3, missing, &out) == 0 &&
              out == 3);
        bx_set_length(&s, GB_BOX_WIDTH, GB_BOX_MAX_CONTENT, 0);
        CHECK(gb_box_length_resolve(&s, GB_BOX_WIDTH, missing, missing, missing, 8, &out) == 0 &&
              out == 8);
        CHECK(gb_box_length_resolve(&s, GB_BOX_MAX_WIDTH, missing, missing, missing, missing,
                                    &out) == 0 &&
              isinf(out));
    }
    {
        const char *styles[] = {"padding=-1",
                                "{ padding 1 2 3 4 5 }",
                                "{ padding 1 2 bad 4 }",
                                "width=none",
                                "width=\"1,2%\"",
                                "width=\"1e99999%\"",
                                "width=\"1e-99999%\"",
                                "width=\"NaN%\"",
                                "{ width percent=x }",
                                "min_width=2 max_width=1",
                                "padding=3 max_width=5",
                                "min_width=1 max_width=\"0%\"",
                                "flex=-1",
                                "priority=0.5",
                                "align=bad",
                                "justify=stretch",
                                "elidable=1",
                                "wrap=\"true\"",
                                "overflow=hidden",
                                "{ padding inherit=#false }",
                                "padding=1e+308",
                                "margin=auto",
                                "column_gap=min-content"};
        for (size_t i = 0; i < sizeof(styles) / sizeof(*styles); ++i) {
            char *text;
            CHECK(asprintf(&text,
                           "schema 1\n"
                           "view main type=text text=x { style %s }\n"
                           "output view=main\n",
                           styles[i]) > 0);
            struct gb_declarations *d = style_compile(text);
            free(text);
            struct gb_view_snapshot *snapshot = style_snapshot(d, "main");
            struct gb_style_engine *engine;
            CHECK(gb_style_engine_create(&engine, d, nullptr, 0, 1 << 24) == 0);
            size_t initial = gb_style_engine_allocation(engine);
            struct gb_style_sheet *sheet = nullptr;
            struct gb_style_error error;
            CHECK(gb_style_sheet_prepare(engine, snapshot, &sheet, &error) < 0 && !sheet &&
                  error.usage != GB_SCHEMA_NONE && error.value != GB_SCHEMA_NONE &&
                  gb_style_engine_allocation(engine) == initial);
            if (i == 2) {
                struct gb_config_value array;
                uint32_t st =
                    style_member(d, style_member(d, style_member(d, 0, "views"), "main"), "style");
                CHECK(gb_config_get(gb_declarations_input(d), style_member(d, st, "padding"),
                                    &array) == 0);
                CHECK(error.value == array.children.first + 2);
            }
            gb_style_engine_destroy(&engine);
            gb_view_snapshot_release(snapshot);
            gb_declarations_destroy(&d);
        }
    }
    {
        struct gb_declarations *d = style_compile(
            "schema 1\n"
            "view main type=text text=x { style min_width=\"80%\" max_width=\"60%\" }\n"
            "output view=main\n");
        struct gb_view_snapshot *snapshot = style_snapshot(d, "main");
        struct gb_style_engine *engine;
        struct gb_style_sheet *sheet = nullptr;
        CHECK(gb_style_engine_create(&engine, d, nullptr, 0, 1 << 24) == 0 &&
              gb_style_sheet_prepare(engine, snapshot, &sheet, nullptr) == 0);
        const struct gb_box_style *style = &gb_style_sheet_box(sheet, 0)->style;
        struct gb_box_style parent = gb_box_style_default();
        double basis_arr[] = {0, 10};
        struct gb_box_spacing spacing;
        struct gb_flow_item item;
        CHECK(gb_box_spacing_resolve(style, basis_arr, &spacing) == 0 &&
              gb_box_flow_item_prepare(style, &parent, false, basis_arr, &spacing,
                                       (struct gb_box_content){0, 0, 0}, &item) == 0 &&
              item.main.minimum == 0 && item.main.maximum == 0);
        basis_arr[0] = DBL_TRUE_MIN;
        CHECK(gb_box_flow_item_prepare(style, &parent, false, basis_arr, &spacing,
                                       (struct gb_box_content){0, 0, 0}, &item) == 0 &&
              item.main.minimum == DBL_TRUE_MIN && item.main.maximum == DBL_TRUE_MIN);
        struct gb_flow_item old = item;
        basis_arr[0] = 100;
        CHECK(gb_box_flow_item_prepare(style, &parent, false, basis_arr, &spacing,
                                       (struct gb_box_content){0, 0, 0}, &item) == -EINVAL &&
              !memcmp(&item, &old, sizeof(item)));
        gb_style_sheet_release(sheet);
        gb_style_engine_destroy(&engine);
        gb_view_snapshot_release(snapshot);
        gb_declarations_destroy(&d);
    }
}

/* ---- 5. box_tree_test ---------------------------------------------------- */
static struct gb_model *bt_rows(uint32_t count, uint64_t source, uint64_t version)
{
    struct gb_column_spec column = {GB_BYTES_LITERAL("value"), {}, GB_VALUE_U64, false};
    uint32_t size;
    CHECK(gb_model_size(&column, 1, count, 0, &size) == 0);
    uint8_t *bytes = malloc(size);
    CHECK(bytes != nullptr);
    struct gb_model_writer writer;
    struct gb_write_column written;
    CHECK(gb_model_write_begin(&writer, bytes, size, &column, &written, 1, count, 0, version,
                               source) == 0);
    for (uint32_t i = 0; i < count; ++i)
        CHECK(gb_model_write_id(&writer, i, i + 1) == 0 &&
              gb_model_write_u64(&writer, i, 0, version + i) == 0);
    struct gb_model *model;
    struct gb_model_error error;
    CHECK(gb_model_prepare(&model, bytes, size, &error) == 0);
    free_sized(bytes, size);
    return model;
}
static uint32_t bt_named_view(const struct gb_declarations *d, const char *name)
{
    uint32_t source = style_member(d, style_member(d, 0, "views"), name);
    for (uint32_t i = 0; i < gb_declarations_view_count(d); ++i)
        if (gb_declarations_view(d, i)->source == source)
            return i;
    CHECK(false);
    return 0;
}
static struct gb_view_snapshot *bt_publish(struct gb_view_state *state,
                                           const struct gb_view_input *inputs, uint32_t count)
{
    CHECK(gb_view_state_begin(state, inputs, count) == 0);
    int r;
    do {
        r = gb_view_state_progress(state, 1000);
    } while (!r);
    CHECK(r == 1);
    return gb_view_state_snapshot(state);
}
static void bt_verify(const struct gb_box_tree *tree)
{
    const struct gb_style_sheet *sheet = gb_box_tree_styles(tree);
    const struct gb_view_topology *topology = gb_style_sheet_topology(sheet);
    const struct gb_view_node *views = gb_view_topology_nodes(topology);
    uint64_t count = gb_view_topology_count(topology), boxes = gb_box_tree_count(tree), root = 0;
    while (gb_view_node_kind(&views[root]) == GB_VIEW_REFERENCE)
        ++root;
    uint64_t *inverse = malloc((size_t)count * sizeof(*inverse));
    uint64_t *parents = malloc((size_t)boxes * sizeof(*parents)),
             *ranks = malloc((size_t)boxes * sizeof(*ranks));
    CHECK(inverse && parents && ranks);
    uint64_t emitted = 0;
    for (uint64_t i = 0; i < count; ++i) {
        enum gb_view_kind kind = gb_view_node_kind(&views[i]);
        inverse[i] = kind == GB_VIEW_REFERENCE || (kind == GB_VIEW_REPEAT && i != root) ? UINT64_MAX
                                                                                        : emitted++;
    }
    CHECK(emitted == boxes);
    for (uint64_t i = 0; i < count; ++i) {
        if (inverse[i] == UINT64_MAX)
            continue;
        uint64_t ancestor = i;
        do {
            if (!views[ancestor].parent_distance) {
                ancestor = UINT64_MAX;
                break;
            }
            ancestor -= views[ancestor].parent_distance;
        } while (inverse[ancestor] == UINT64_MAX);
        uint64_t parent = ancestor == UINT64_MAX ? UINT64_MAX : inverse[ancestor];
        parents[inverse[i]] = parent;
        struct gb_box_node node;
        CHECK(gb_box_tree_node(tree, inverse[i], &node) == 0 && node.view == i &&
              node.parent == parent && node.profile == gb_style_sheet_box_index(sheet, i) &&
              node.kind == (gb_view_node_kind(&views[i]) == GB_VIEW_REPEAT
                                ? GB_VIEW_ROW
                                : gb_view_node_kind(&views[i])));
    }
    for (uint64_t i = 0; i < count; ++i) {
        uint64_t target = i;
        while (gb_view_node_kind(&views[target]) == GB_VIEW_REFERENCE)
            ++target;
        if (inverse[target] == UINT64_MAX) {
            target = i;
            while (inverse[target] == UINT64_MAX) {
                CHECK(views[target].parent_distance);
                target -= views[target].parent_distance;
            }
        }
        CHECK(gb_box_tree_owner(tree, i) == inverse[target]);
    }
    for (uint64_t i = 0; i < boxes; ++i) {
        struct gb_box_node node;
        CHECK(gb_box_tree_node(tree, i, &node) == 0);
        struct gb_box_children iterator;
        CHECK(gb_box_tree_children(tree, i, &iterator) == 0);
        uint64_t children = 0;
        bool direct = true;
        for (uint64_t child = i + 1; child < boxes; ++child)
            if (parents[child] == i) {
                direct &= child == i + 1 + children;
                CHECK(gb_box_tree_child(tree, i, children++) == child);
                CHECK(gb_box_tree_next_child(&iterator) == child);
            }
        CHECK(node.children == children && gb_box_tree_child(tree, i, children) == UINT64_MAX);
        CHECK(node.direct_children == direct);
        CHECK(gb_box_tree_next_child(&iterator) == UINT64_MAX);
        ranks[i] = UINT64_MAX;
    }
    for (uint64_t i = 0; i < boxes; ++i) {
        uint64_t node = gb_box_tree_reduction(tree, i);
        CHECK(node < boxes && ranks[node] == UINT64_MAX);
        ranks[node] = i;
    }
    for (uint64_t i = 1; i < boxes; ++i)
        CHECK(ranks[i] < ranks[parents[i]]);
    CHECK(gb_box_tree_reduction(tree, boxes) == UINT64_MAX &&
          gb_box_tree_owner(tree, count) == UINT64_MAX);
    free_sized(inverse, (size_t)count * sizeof(*inverse));
    free_sized(parents, (size_t)boxes * sizeof(*parents));
    free_sized(ranks, (size_t)boxes * sizeof(*ranks));
}
static void test_box_tree(void)
{
    {
        static const char text[] = "schema 1\n"
                                   "provider p module=p.wasm\n"
                                   "view main layout=row {\n"
                                   "    style gap=3 padding=2\n"
                                   "    text before\n"
                                   "    repeat {\n"
                                   "        source provider=p table=items\n"
                                   "        use alias\n"
                                   "    }\n"
                                   "    text after\n"
                                   "}\n"
                                   "view alias use=item\n"
                                   "view item layout=column {\n"
                                   "    style padding=1\n"
                                   "    text item\n"
                                   "    repeat {\n"
                                   "        source provider=p table=inner\n"
                                   "        text inner\n"
                                   "    }\n"
                                   "}\n"
                                   "view bad layout=row {\n"
                                   "    repeat {\n"
                                   "        style padding=1\n"
                                   "        source provider=p table=items\n"
                                   "        text bad\n"
                                   "    }\n"
                                   "}\n"
                                   "view root-repeat type=repeat {\n"
                                   "    style gap=4\n"
                                   "    source provider=p table=items\n"
                                   "    use alias\n"
                                   "}\n"
                                   "output view=main\n";
        struct gb_declarations *d = style_compile(text);
        struct gb_view_program *program;
        CHECK(gb_view_program_create(&program, d, 1 << 26, nullptr) == 0);
        CHECK(gb_view_program_sources(program) == 2);
        struct gb_view_input inputs[2];
        uint32_t outer = 0;
        for (uint32_t i = 0; i < 2; ++i) {
            struct gb_view_source_info info;
            CHECK(gb_view_program_source(program, i, &info) == 0 && info.repeated);
            struct gb_bytes name = info.name;
            bool items = name.length == 5 && !memcmp(name.data, "items", 5);
            inputs[i] = (struct gb_view_input){bt_rows(items ? 2 : 3, i + 1, 1), 88, false};
            if (items)
                outer = i;
        }
        struct gb_epoch_allocator epochs;
        gb_epoch_init(&epochs, 1);
        struct gb_view_state *state;
        CHECK(gb_view_state_create(&state, program, bt_named_view(d, "main"), &epochs, 1 << 26) ==
              0);
        struct gb_view_snapshot *snapshot = bt_publish(state, inputs, 2);
        struct gb_style_engine *engine;
        CHECK(gb_style_engine_create(&engine, d, nullptr, 0, 1 << 26) == 0);
        struct gb_style_sheet *sheet = nullptr;
        struct gb_box_tree *tree = nullptr;
        CHECK(gb_style_sheet_prepare(engine, snapshot, &sheet, nullptr) == 0 &&
              gb_box_tree_prepare(sheet, 1 << 26, &tree, nullptr) == 0 &&
              gb_box_tree_count(tree) == 13);
        bt_verify(tree);
        gb_view_snapshot_release(snapshot);
        struct gb_box_tree *old = tree;
        size_t size = gb_box_tree_allocation(tree);
        CHECK(gb_box_tree_prepare(sheet, size, &tree, nullptr) == 0 && tree == old);
        CHECK(gb_box_tree_prepare(sheet, size - 1, &tree, nullptr) == -ENOSPC && tree == old);
        gb_model_release(inputs[outer].model);
        inputs[outer].model = bt_rows(2, outer + 1, 2);
        snapshot = bt_publish(state, inputs, 2);
        CHECK(gb_style_sheet_prepare(engine, snapshot, &sheet, nullptr) == 0 &&
              gb_box_tree_prepare(sheet, size, &tree, nullptr) == 0 && tree == old);
        gb_view_snapshot_release(snapshot);
        gb_box_tree_acquire(old);
        gb_model_release(inputs[outer].model);
        inputs[outer].model = bt_rows(3, outer + 1, 3);
        snapshot = bt_publish(state, inputs, 2);
        CHECK(gb_style_sheet_prepare(engine, snapshot, &sheet, nullptr) == 0 &&
              gb_box_tree_prepare(sheet, 1 << 26, &tree, nullptr) == 0 && tree != old &&
              gb_box_tree_count(tree) == 18);
        bt_verify(old);
        bt_verify(tree);
        gb_view_snapshot_release(snapshot);
        gb_view_state_destroy(&state);
        CHECK(gb_view_state_create(&state, program, bt_named_view(d, "bad"), &epochs, 1 << 26) ==
              0);
        snapshot = bt_publish(state, inputs, 2);
        CHECK(gb_style_sheet_prepare(engine, snapshot, &sheet, nullptr) == 0);
        struct gb_box_tree *preserved = tree;
        struct gb_style_error error;
        CHECK(gb_box_tree_prepare(sheet, 1 << 26, &tree, &error) == -EINVAL && tree == preserved &&
              error.usage != GB_SCHEMA_NONE);
        gb_view_snapshot_release(snapshot);
        gb_view_state_destroy(&state);
        CHECK(gb_view_state_create(&state, program, bt_named_view(d, "root-repeat"), &epochs,
                                   1 << 26) == 0);
        snapshot = bt_publish(state, inputs, 2);
        CHECK(gb_style_sheet_prepare(engine, snapshot, &sheet, nullptr) == 0 &&
              gb_box_tree_prepare(sheet, 1 << 26, &tree, nullptr) == 0 &&
              gb_box_tree_count(tree) == 16);
        bt_verify(tree);
        gb_view_snapshot_release(snapshot);
        gb_view_state_destroy(&state);
        gb_view_program_release(program);
        gb_style_sheet_release(sheet);
        gb_style_engine_destroy(&engine);
        gb_declarations_destroy(&d);
        for (unsigned i = 0; i < 2; ++i)
            gb_model_release(inputs[i].model);
        bt_verify(tree);
        bt_verify(old);
        gb_box_tree_release(tree);
        gb_box_tree_release(old);
    }
    {
        char *text;
        size_t length;
        FILE *f = open_memstream(&text, &length);
        CHECK(f != nullptr);
        fputs("schema 1\n", f);
        for (unsigned i = 0; i < 20000; ++i)
            fprintf(f, "view \"a%u\" use=\"a%u\"\n", i, i + 1);
        fputs("view a20000 layout=overlay {\n"
              "    grid { (array)children }\n"
              "    scroll { (array)children }\n"
              "    popup { (array)children }\n"
              "}\n"
              "output view=a0\n",
              f);
        CHECK(fclose(f) == 0);
        struct gb_declarations *d = style_compile(text);
        free(text);
        struct gb_view_snapshot *snapshot = style_snapshot(d, "a0");
        struct gb_style_engine *engine;
        struct gb_style_sheet *sheet = nullptr;
        struct gb_box_tree *tree = nullptr;
        CHECK(gb_style_engine_create(&engine, d, nullptr, 0, 1 << 26) == 0 &&
              gb_style_sheet_prepare(engine, snapshot, &sheet, nullptr) == 0 &&
              gb_box_tree_prepare(sheet, 1 << 26, &tree, nullptr) == 0 &&
              gb_box_tree_count(tree) == 4);
        struct gb_box_node root;
        CHECK(gb_box_tree_node(tree, 0, &root) == 0 && root.kind == GB_VIEW_OVERLAY &&
              root.children == 3);
        const enum gb_view_kind expected[] = {GB_VIEW_GRID, GB_VIEW_SCROLL, GB_VIEW_POPUP};
        for (uint64_t i = 1; i < 4; ++i) {
            struct gb_box_node child;
            CHECK(gb_box_tree_child(tree, 0, i - 1) == i &&
                  gb_box_tree_node(tree, i, &child) == 0 && child.parent == 0 &&
                  child.view == 20000 + i && child.kind == expected[i - 1] && !child.children);
        }
        CHECK(gb_box_tree_reduction(tree, 3) == 0);
        for (unsigned i = 0; i < 20000; ++i)
            CHECK(gb_box_tree_owner(tree, i) == 0);
        gb_box_tree_release(tree);
        gb_style_sheet_release(sheet);
        gb_style_engine_destroy(&engine);
        gb_view_snapshot_release(snapshot);
        gb_declarations_destroy(&d);
    }
}

/* ---- 6. cascade_graph_test ----------------------------------------------- */
static uint64_t cg_rng = UINT64_C(0x30d45e91ab2f78c7);
static uint32_t cg_random32(void)
{
    cg_rng ^= cg_rng >> 12;
    cg_rng ^= cg_rng << 25;
    cg_rng ^= cg_rng >> 27;
    return (uint32_t)(cg_rng * UINT64_C(2685821657736338717));
}
static uint32_t cg_member(const struct gb_config *c, uint32_t parent, const char *key)
{
    uint32_t id;
    CHECK(gb_config_find(c, parent, (struct gb_bytes){(const uint8_t *)key, (uint32_t)strlen(key)},
                         &id) == 0);
    return id;
}
static void test_cascade_graph(void)
{
    enum { N = 32 };
    for (unsigned trial = 0; trial < 160; ++trial) {
        int target[N];
        char *source;
        size_t length;
        FILE *f = open_memstream(&source, &length);
        CHECK(f != nullptr);
        fputs("schema 1\n"
              "theme {\n",
              f);
        for (unsigned i = 0; i < N; ++i)
            fprintf(f, "q%u \"${v%u}\"\n", i, i);
        fputs("tokens {\n", f);
        for (unsigned i = 0; i < N; ++i) {
            target[i] = (int)(cg_random32() % (N + 5)) - 5;
            fprintf(f, "v%u ", i);
            if (target[i] >= 0)
                fprintf(f, "\"${v%d}\"\n", target[i]);
            else if (target[i] == -1)
                fprintf(f, "%u\n", 10 + i);
            else if (target[i] == -2)
                fputs("\"${missing}\"\n", f);
            else if (target[i] == -3)
                fputs("\"${}\"\n", f);
            else if (target[i] == -4)
                fputs("\"$${literal}\"\n", f);
            else
                fputs("{ value 4 }\n", f);
        }
        fputs("}}\nview main type=text text=x\n"
              "output view=main\n",
              f);
        CHECK(fclose(f) == 0 && length <= UINT32_MAX);
        int fd;
        struct gb_schema_error error;
        CHECK(gb_declarations_prepare_file(
                  &fd, (struct gb_bytes){(const uint8_t *)source, (uint32_t)length}, 1 << 24,
                  &error) == 0);
        free(source);
        struct gb_declarations *d;
        CHECK(gb_declarations_map_trusted(&d, fd, 1 << 24) == 0 && close(fd) == 0);
        const struct gb_config *input = gb_declarations_input(d);
        uint32_t theme = cg_member(input, 0, "theme"), tokens = cg_member(input, theme, "tokens"),
                 ids[N], queries[N];
        for (unsigned i = 0; i < N; ++i) {
            char name[20];
            CHECK(snprintf(name, sizeof(name), "v%u", i) > 0);
            ids[i] = cg_member(input, tokens, name);
            CHECK(snprintf(name, sizeof(name), "q%u", i) > 0);
            queries[i] = cg_member(input, theme, name);
        }
        struct gb_style_layer layer = {theme, false};
        struct gb_style_cascade *c;
        CHECK(gb_style_cascade_create(&c, d, &layer, 1, 1 << 20, nullptr) == 0);
        for (unsigned pass = 0; pass < 3; ++pass) {
            for (unsigned j = 0; j < N; ++j) {
                unsigned root = pass == 0 ? j : pass == 1 ? N - 1 - j : (j * 13) % N, at = root;
                uint64_t visited = 0, cycle = 0;
                int expected = 0;
                while (target[at] >= 0) {
                    if (visited & (UINT64_C(1) << at)) {
                        expected = -ELOOP;
                        unsigned next = at;
                        do {
                            cycle |= UINT64_C(1) << next;
                            next = (unsigned)target[next];
                        } while (next != at);
                        break;
                    }
                    visited |= UINT64_C(1) << at;
                    at = (unsigned)target[at];
                }
                if (!expected && target[at] == -2)
                    expected = -ENOENT;
                if (!expected && target[at] == -3)
                    expected = -EINVAL;
                struct gb_config_value value = {.bits = UINT64_MAX};
                uint8_t original[sizeof(value)];
                memcpy(original, &value, sizeof(value));
                uint32_t resolved = UINT32_MAX;
                struct gb_style_error diagnostic;
                int r = gb_style_cascade_resolve(c, queries[root], &value, &resolved, &diagnostic);
                CHECK(r == expected);
                if (r) {
                    CHECK(resolved == UINT32_MAX && !memcmp(original, &value, sizeof(value)) &&
                          diagnostic.usage == queries[root]);
                    if (r == -ELOOP) {
                        bool is_member = false;
                        for (unsigned k = 0; k < N; ++k)
                            is_member |= (cycle & (UINT64_C(1) << k)) && diagnostic.value == ids[k];
                        CHECK(is_member);
                    } else
                        CHECK(diagnostic.value == ids[at]);
                } else {
                    CHECK(resolved == ids[at]);
                    if (target[at] == -1)
                        CHECK(value.kind == GB_CONFIG_I64 && value.bits == 10 + at);
                    else if (target[at] == -4)
                        CHECK(value.kind == GB_CONFIG_STRING && value.text.length == 10 &&
                              !memcmp(value.text.data, "${literal}", 10));
                    else
                        CHECK(value.kind == GB_CONFIG_TABLE && value.children.count == 1);
                }
            }
        }
        gb_style_cascade_release(c);
        gb_declarations_destroy(&d);
    }
}

/* ---- 7. styles_test + 8. styles_graph_test (public API, 0 .c includes) --- */
static struct gb_style_value st_property(struct gb_style_reader reader, const char *name)
{
    for (uint32_t i = 0; i < reader.properties; ++i) {
        struct gb_style_value v;
        CHECK(reader.property(reader.context, i, &v, nullptr) == 0);
        if (v.value.key.length == strlen(name) && !memcmp(v.value.key.data, name, strlen(name)))
            return v;
    }
    CHECK(false);
    return (struct gb_style_value){};
}
static uint64_t st_literal(const struct gb_declarations *d, const struct gb_view_topology *t,
                           const char *name)
{
    const struct gb_view_node *nodes = gb_view_topology_nodes(t);
    for (uint64_t i = 0; i < gb_view_topology_count(t); ++i) {
        const struct gb_decl_node *n = gb_declarations_node(d, gb_view_node_definition(&nodes[i]));
        if (n->kind != GB_VIEW_TEXT)
            continue;
        struct gb_config_value v;
        CHECK(gb_config_get(gb_declarations_input(d), n->literal.source, &v) == 0);
        if (v.text.length == strlen(name) && !memcmp(v.text.data, name, strlen(name)))
            return i;
    }
    CHECK(false);
    return 0;
}
static void test_styles(void)
{
    static const char fixture_src[] =
        "schema 1\n"
        "theme font_size=\"${alias}\" max_lines=3 { tokens base=12 alias=\"${base}\" other=33 "
        "bad=\"${cycle}\" cycle=\"${bad}\" { list { - amount=\"${alias}\" text=\"$${escaped}\" } } "
        "}\n"
        "view main layout=row {\n"
        "    text inherited { style { tokens base=20 } }\n"
        "    column {\n"
        "        style font_size=\"${alias}\" { tokens base=21 }\n"
        "        text local { style { extra a=\"${list}\" b=\"${list}\" } }\n"
        "        text redirect { style font_size=\"${alias}\" { tokens base=\"${other}\" } }\n"
        "        text restored { style font_size=\"${alias}\" }\n"
        "    }\n"
        "    text sibling { style font_size=\"${alias}\" { max_lines inherit=#true } }\n"
        "    use outer { style font_size=30 { tokens base=44 } }\n"
        "}\n"
        "view outer use=inner { style font_size=28 }\n"
        "view inner layout=column {\n"
        "    style font_size=26\n"
        "    text reference\n"
        "    text reference-token { style font_size=\"${alias}\" }\n"
        "}\n"
        "view cycle type=text text=x { style extra=\"${bad}\" }\n"
        "view container-cycle type=text text=x { style extra=\"${a}\" { tokens { (array)a \"${a}\" "
        "} } }\n"
        "view missing type=text text=x { style extra=\"${a}\" { tokens a=\"${missing}\" } }\n"
        "view invalid type=text text=x { style extra=\"${broken\" }\n"
        "output view=main { style font_weight=600 }\n";
    {
        struct gb_declarations *d = style_compile(fixture_src);
        struct gb_view_snapshot *snapshot = style_snapshot(d, "main");
        uint32_t base[] = {style_member(d, 0, "theme"), gb_declarations_output(d, 0)->style};
        struct gb_style_engine *engine;
        CHECK(gb_style_engine_create(&engine, d, base, 2, 1 << 26) == 0);
        struct gb_style_sheet *sheet = nullptr;
        struct gb_style_error error;
        CHECK(gb_style_sheet_prepare(engine, snapshot, &sheet, &error) == 0);
        const struct gb_view_topology *t = gb_style_sheet_topology(sheet);
        struct {
            const char *name;
            float size;
            uint32_t lines;
        } expected[] = {{"inherited", 12, 0},      {"local", 21, 0},   {"redirect", 33, 0},
                        {"restored", 21, 0},       {"sibling", 12, 3}, {"reference", 30, 0},
                        {"reference-token", 44, 0}};
        for (size_t i = 0; i < sizeof(expected) / sizeof(*expected); ++i) {
            uint64_t n = st_literal(d, t, expected[i].name);
            const struct gb_text_style *s =
                gb_typography_style(gb_style_sheet_typography(sheet, n));
            CHECK(s && s->size == expected[i].size && s->lines == expected[i].lines &&
                  s->weight == 600);
        }
        const struct gb_view_node *nodes = gb_view_topology_nodes(t);
        for (uint64_t i = 0; i < gb_view_topology_count(t); ++i)
            if (gb_view_node_kind(&nodes[i]) == GB_VIEW_REFERENCE)
                CHECK(gb_style_sheet_typography(sheet, i) ==
                      gb_style_sheet_typography(sheet, i + 1));
        struct gb_style_reader reader;
        CHECK(gb_style_sheet_reader(sheet, st_literal(d, t, "local"), &reader) == 0);
        struct gb_style_value extra = st_property(reader, "extra"), a, b, elem, amount, text;
        CHECK(extra.value.kind == GB_CONFIG_TABLE && extra.value.children.count == 2);
        CHECK(reader.get(reader.context, extra.value.children.first, &a, nullptr) == 0);
        CHECK(reader.get(reader.context, extra.value.children.first + 1, &b, nullptr) == 0);
        CHECK(a.usage != b.usage && a.resolved == b.resolved &&
              a.value.children.first == b.value.children.first);
        CHECK(reader.get(reader.context, a.value.children.first, &elem, nullptr) == 0);
        CHECK(reader.get(reader.context, elem.value.children.first, &amount, nullptr) == 0);
        CHECK(reader.get(reader.context, elem.value.children.first + 1, &text, nullptr) == 0);
        CHECK(amount.value.bits == 21 && text.value.text.length == 10 &&
              !memcmp(text.value.text.data, "${escaped}", 10));
        size_t bytes = gb_style_engine_allocation(engine);
        uint64_t contexts = gb_style_engine_contexts(engine);
        struct gb_style_sheet *old = sheet;
        CHECK(gb_style_sheet_prepare(engine, snapshot, &sheet, nullptr) == 0 && sheet == old &&
              gb_style_engine_allocation(engine) == bytes);
        const char *bad[] = {"cycle", "container-cycle", "missing", "invalid"};
        const int errors[] = {-ELOOP, -ELOOP, -ENOENT, -EINVAL};
        for (unsigned i = 0; i < 4; ++i) {
            struct gb_view_snapshot *candidate = style_snapshot(d, bad[i]);
            CHECK(gb_style_sheet_prepare(engine, candidate, &sheet, &error) == errors[i] &&
                  error.error == errors[i] && error.usage != GB_SCHEMA_NONE &&
                  error.value != GB_SCHEMA_NONE && sheet == old &&
                  gb_style_engine_allocation(engine) == bytes &&
                  gb_style_engine_contexts(engine) == contexts);
            if (i == 2) {
                uint32_t st = style_member(
                    d, style_member(d, style_member(d, 0, "views"), "missing"), "style");
                CHECK(error.value == style_member(d, style_member(d, st, "tokens"), "a"));
            }
            gb_view_snapshot_release(candidate);
        }
        struct gb_view_snapshot *again = style_snapshot(d, "main");
        gb_style_sheet_acquire(old);
        CHECK(gb_style_sheet_prepare(engine, again, &sheet, nullptr) == 0 && sheet != old &&
              gb_style_engine_contexts(engine) == contexts);
        CHECK(gb_style_sheet_typography(sheet, 0) == gb_style_sheet_typography(old, 0));
        gb_style_sheet_release(old);
        gb_view_snapshot_release(snapshot);
        gb_view_snapshot_release(again);
        gb_declarations_destroy(&d);
        gb_style_engine_destroy(&engine);
        CHECK(gb_typography_style(gb_style_sheet_typography(sheet, 0))->size == 12);
        CHECK(reader.get(reader.context, elem.value.children.first, &amount, nullptr) == 0 &&
              amount.value.bits == 21);
        gb_style_sheet_release(sheet);
    }
    {
        char *text;
        size_t length;
        FILE *f = open_memstream(&text, &length);
        CHECK(f != nullptr);
        fputs("schema 1\n"
              "theme font_size=16 { tokens {\n",
              f);
        for (unsigned i = 0; i < 4096; ++i)
            fprintf(f, "a%u \"${a%u}\"\n", i, i + 1);
        fputs("a4096 18\n", f);
        for (unsigned i = 0; i < 64; ++i)
            fprintf(f, "v%u \"${v%u}\" \"${v%u}\"\n", i, i + 1, i + 1);
        fputs("(array)v64 \"${a0}\"\n"
              "}}\n"
              "view main layout=row {\n",
              f);
        for (unsigned i = 0; i < 128; ++i)
            fprintf(f, "%suse deep0\n", i ? "" : "");
        fputs("}\n", f);
        for (unsigned i = 0; i < 256; ++i)
            fprintf(f, "view \"deep%u\" layout=column { use \"deep%u\" }\n", i, i + 1);
        fputs("view deep256 type=text text=end { style font_size=\"${a0}\" extra=\"${v0}\" }\n"
              "output view=main\n",
              f);
        CHECK(fclose(f) == 0);
        struct gb_declarations *d = style_compile(text);
        free(text);
        struct gb_view_snapshot *snapshot = style_snapshot(d, "main");
        uint32_t theme = style_member(d, 0, "theme");
        struct gb_style_engine *engine;
        CHECK(gb_style_engine_create(&engine, d, &theme, 1, 1 << 26) == 0);
        struct gb_style_sheet *sheet = nullptr;
        CHECK(gb_style_sheet_prepare(engine, snapshot, &sheet, nullptr) == 0);
        CHECK(gb_view_topology_count(gb_style_sheet_topology(sheet)) > 65000 &&
              gb_style_engine_contexts(engine) == 3);
        uint64_t n = st_literal(d, gb_style_sheet_topology(sheet), "end");
        CHECK(gb_typography_style(gb_style_sheet_typography(sheet, n))->size == 18);
        struct gb_style_reader reader;
        CHECK(gb_style_sheet_reader(sheet, n, &reader) == 0);
        struct gb_style_value value = st_property(reader, "extra");
        for (unsigned i = 0; i < 64; ++i) {
            struct gb_style_value a, b;
            CHECK(value.value.children.count == 2 &&
                  reader.get(reader.context, value.value.children.first, &a, nullptr) == 0 &&
                  reader.get(reader.context, value.value.children.first + 1, &b, nullptr) == 0 &&
                  a.resolved == b.resolved && a.value.children.first == b.value.children.first);
            value = a;
        }
        CHECK(value.value.children.count == 1 &&
              reader.get(reader.context, value.value.children.first, &value, nullptr) == 0 &&
              value.value.bits == 18);
        gb_style_sheet_release(sheet);
        gb_style_engine_destroy(&engine);
        gb_view_snapshot_release(snapshot);
        gb_declarations_destroy(&d);
    }
    {
        const char base_src[] =
            "schema 1\n"
            "theme background=\"#11151fd9\" foreground=\"#e6edf3\" accent=\"#8ab4f8\" { tokens "
            "hover_bg=\"#ffffff18\" }\n"
            "view main layout=row {\n"
            "    text day { style foreground=\"${foreground}\" background=\"${background}\" { "
            "hover background=\"${hover_bg}\" } }\n"
            "    text scoped { style foreground=\"${foreground}\" { tokens foreground=\"#123456\" "
            "} }\n"
            "    text after { style foreground=\"${foreground}\" }\n"
            "}\n"
            "output view=main\n";
        struct gb_declarations *d = style_compile(base_src);
        struct gb_view_snapshot *s = style_snapshot(d, "main");
        uint32_t theme = gb_declarations_runtime(d)->theme;
        struct gb_style_engine *e = nullptr;
        CHECK(gb_style_engine_create(&e, d, &theme, 1, 1 << 22) == 0);
        struct gb_style_sheet *sheet = nullptr;
        struct gb_style_error err;
        CHECK(gb_style_sheet_prepare(e, s, &sheet, &err) == 0);
        const struct gb_view_topology *t = gb_style_sheet_topology(sheet);
        CHECK(gb_typography_style(gb_style_sheet_typography(sheet, 0))->foreground == 0xffe6edf3);
        uint64_t day = st_literal(d, t, "day"), scoped = st_literal(d, t, "scoped"),
                 after = st_literal(d, t, "after");
        CHECK(
            gb_typography_style(gb_style_sheet_typography(sheet, day))->foreground == 0xffe6edf3 &&
            gb_typography_style(gb_style_sheet_typography(sheet, scoped))->foreground ==
                0xff123456 &&
            gb_typography_style(gb_style_sheet_typography(sheet, after))->foreground == 0xffe6edf3);
        struct gb_style_reader rdr;
        CHECK(gb_style_sheet_reader(sheet, day, &rdr) == 0);
        struct gb_style_value bg = st_property(rdr, "background");
        CHECK(bg.value.kind == GB_CONFIG_STRING && bg.value.text.length == 9 &&
              !memcmp(bg.value.text.data, "#11151fd9", 9));
        gb_style_sheet_release(sheet);
        gb_style_engine_destroy(&e);
        gb_view_snapshot_release(s);
        gb_declarations_destroy(&d);

        const char override_src[] =
            "schema 1\n"
            "theme background=\"#11151f\" foreground=\"#e6edf3\" accent=\"#8ab4f8\" { tokens "
            "foreground=\"#ffeedd\" background=\"#223344\" accent=\"#00ffaa\" }\n"
            "view main layout=row { text tok { style foreground=\"${foreground}\" "
            "background=\"${background}\" border_color=\"${accent}\" } }\n"
            "output view=main\n";
        d = style_compile(override_src);
        s = style_snapshot(d, "main");
        theme = gb_declarations_runtime(d)->theme;
        CHECK(gb_style_engine_create(&e, d, &theme, 1, 1 << 22) == 0);
        sheet = nullptr;
        CHECK(gb_style_sheet_prepare(e, s, &sheet, &err) == 0);
        t = gb_style_sheet_topology(sheet);
        CHECK(gb_typography_style(gb_style_sheet_typography(sheet, 0))->foreground == 0xffe6edf3);
        uint64_t tok = st_literal(d, t, "tok");
        CHECK(gb_typography_style(gb_style_sheet_typography(sheet, tok))->foreground == 0xffffeedd);
        CHECK(gb_style_sheet_reader(sheet, tok, &rdr) == 0);
        bg = st_property(rdr, "background");
        struct gb_style_value bc = st_property(rdr, "border_color");
        CHECK(bg.value.text.length == 7 && !memcmp(bg.value.text.data, "#223344", 7) &&
              bc.value.text.length == 7 && !memcmp(bc.value.text.data, "#00ffaa", 7));
        gb_style_sheet_release(sheet);
        gb_style_engine_destroy(&e);
        gb_view_snapshot_release(s);
        gb_declarations_destroy(&d);
    }
}

static uint64_t sg_rng = 0x37a21c39b584e6d1;
static unsigned sg_rand(unsigned bound)
{
    sg_rng ^= sg_rng >> 12;
    sg_rng ^= sg_rng << 25;
    sg_rng ^= sg_rng >> 27;
    return (unsigned)((sg_rng * UINT64_C(2685821657736338717)) % bound);
}
static void test_styles_graph(void)
{
    /* Public-API lexical symbol graph oracle exercising alias, terminal, missing, malformed,
     * cycle, same-target source replacement (parent & child scopes binding t_m='${t_k}' via
     * distinct declaration nodes), and scope unwind across nested/sibling views. */
    enum { N = 16, TRIALS = 96, KINDS = N + 3, NUMBER = N, MISSING = N + 1, MALFORMED = N + 2 };
    int choices[TRIALS][N];
    bool dup_scope[TRIALS][N];
    unsigned query_root[TRIALS];
    char *text = nullptr;
    size_t length = 0;
    FILE *f = open_memstream(&text, &length);
    CHECK(f != nullptr);
    fputs("schema 1\n"
          "view main type=text text=ok { style { tokens {\n",
          f);
    for (unsigned i = 0; i < N; ++i)
        fprintf(f, "%st%u 42\n", i ? "" : "", i);
    fputs("}\n"
          "(array)extra ",
          f);
    for (unsigned i = 0; i < N; ++i)
        fprintf(f, "%s\"${t%u}\" ", i ? "" : "", i);
    fputs("\n"
          "}}\n",
          f);
    for (unsigned tr = 0; tr < TRIALS; ++tr) {
        query_root[tr] = sg_rand(N);
        /* Outer scope binds every alias/missing/malformed/number; inner scope re-binds selected
         * tokens to the SAME target via a fresh declaration source node! */
        fprintf(f, "view tr%u layout=column { style { tokens {\n", tr);
        bool comma = false;
        for (unsigned i = 0; i < N; ++i) {
            choices[tr][i] = (int)sg_rand(KINDS);
            dup_scope[tr][i] = (choices[tr][i] < N) && (sg_rand(2) != 0);
            if (choices[tr][i] == MISSING)
                continue;
            fprintf(f, "%st%u ", comma ? "\n" : "", i);
            comma = true;
            if (choices[tr][i] < N)
                fprintf(f, "\"${t%d}\"", choices[tr][i]);
            else if (choices[tr][i] == NUMBER)
                fputs("42", f);
            else
                fputs("\"${bad\"", f);
        }
        fputs("\n"
              "}}\n"
              "row { style { tokens {\n",
              f);
        comma = false;
        for (unsigned i = 0; i < N; ++i) {
            if (!dup_scope[tr][i])
                continue;
            fprintf(f, "%st%u \"${t%d}\"\n", comma ? "" : "", i, choices[tr][i]);
            comma = true;
        }
        fprintf(f,
                "}}\n"
                "text leaf { style extra=\"${t%u}\" }\n"
                "}}\n",
                query_root[tr]);
    }
    fputs("output view=main\n", f);
    CHECK(fclose(f) == 0);

    struct gb_declarations *d = style_compile(text);
    free(text);
    struct gb_style_engine *e = nullptr;
    CHECK(gb_style_engine_create(&e, d, nullptr, 0, 1 << 25) == 0);
    struct gb_view_snapshot *base_snap = style_snapshot(d, "main");
    struct gb_style_sheet *sheet = nullptr;
    CHECK(gb_style_sheet_prepare(e, base_snap, &sheet, nullptr) == 0);
    uint32_t views_tbl = style_member(d, 0, "views");

    for (unsigned tr = 0; tr < TRIALS; ++tr) {
        char vname[32];
        CHECK(snprintf(vname, sizeof(vname), "tr%u", tr) > 0);
        uint32_t vnode = style_member(d, views_tbl, vname);
        uint32_t outer_tok = style_member(d, style_member(d, vnode, "style"), "tokens");
        struct gb_config_value outer_children;
        CHECK(gb_config_get(gb_declarations_input(d), style_member(d, vnode, "children"),
                            &outer_children) == 0);
        uint32_t row_node = outer_children.children.first;
        uint32_t inner_tok = style_member(d, style_member(d, row_node, "style"), "tokens");
        struct gb_config_value inner_children;
        CHECK(gb_config_get(gb_declarations_input(d), style_member(d, row_node, "children"),
                            &inner_children) == 0);
        uint32_t leaf_node = inner_children.children.first;
        uint32_t leaf_extra = style_member(d, style_member(d, leaf_node, "style"), "extra");

        uint32_t sources[N];
        for (unsigned i = 0; i < N; ++i) {
            if (choices[tr][i] == MISSING) {
                sources[i] = UINT32_MAX;
            } else {
                char tname[16];
                CHECK(snprintf(tname, sizeof(tname), "t%u", i) > 0);
                sources[i] = style_member(d, dup_scope[tr][i] ? inner_tok : outer_tok, tname);
            }
        }

        bool seen[N] = {};
        unsigned cur = query_root[tr], last = N;
        while (choices[tr][cur] < N && !seen[cur]) {
            seen[cur] = true;
            last = cur;
            cur = (unsigned)choices[tr][cur];
        }
        int expected = seen[cur]                       ? -ELOOP
                       : choices[tr][cur] == MISSING   ? -ENOENT
                       : choices[tr][cur] == MALFORMED ? -EINVAL
                                                       : 0;

        struct gb_view_snapshot *cand = style_snapshot(d, vname);
        struct gb_style_sheet *prev = sheet;
        struct gb_style_error err = {};
        int r = gb_style_sheet_prepare(e, cand, &sheet, &err);
        CHECK(r == expected);
        if (!r) {
            struct gb_style_reader rdr;
            CHECK(gb_style_sheet_reader(sheet, 2, &rdr) == 0);
            struct gb_style_value val = st_property(rdr, "extra");
            CHECK(val.usage == leaf_extra && val.resolved == sources[cur] && val.value.bits == 42);
        } else {
            CHECK(sheet == prev && err.error == expected && err.usage == leaf_extra);
            if (r == -ENOENT)
                CHECK(err.value == (last == N ? leaf_extra : sources[last]));
            else if (r == -EINVAL)
                CHECK(err.value == sources[cur]);
            else if (r == -ELOOP) {
                unsigned start = cur;
                bool found = false;
                do {
                    found |= (err.value == sources[cur]);
                    cur = (unsigned)choices[tr][cur];
                } while (cur != start);
                CHECK(found);
            }
            /* Verify complete unwind: preparing base_snap succeeds immediately after failure. */
            CHECK(gb_style_sheet_prepare(e, base_snap, &sheet, nullptr) == 0);
        }
        gb_view_snapshot_release(cand);
    }
    gb_style_sheet_release(sheet);
    gb_view_snapshot_release(base_snap);
    gb_style_engine_destroy(&e);
    gb_declarations_destroy(&d);
}

/* ---- 9. typography_test -------------------------------------------------- */
static struct gb_style_cascade *ty_cascade(struct gb_declarations *d,
                                           const struct gb_style_layer *layers, uint32_t count)
{
    struct gb_style_cascade *c;
    struct gb_style_error error;
    CHECK(gb_style_cascade_create(&c, d, layers, count, 1 << 25, &error) == 0);
    return c;
}
static uint32_t ty_property(struct gb_style_cascade *c, const char *name)
{
    uint32_t id;
    CHECK(gb_style_cascade_find(c, (struct gb_bytes){(const uint8_t *)name, (uint32_t)strlen(name)},
                                &id) == 0);
    return id;
}
static void ty_wire(const struct gb_text_style *s)
{
    uint32_t size, prefix;
    CHECK(gb_text_prefix_size(s, &size) == 0);
    uint8_t *bytes = malloc((size_t)size + 3);
    CHECK(bytes != nullptr);
    CHECK(gb_text_prefix_write(s, 3, bytes, size, &prefix) == 0 && prefix == size);
    memcpy(bytes + size, "abc", 3);
    struct gb_text_geometry place = {.identity = 9,
                                     .width = 241,
                                     .height = 31,
                                     .pixel_width = 302,
                                     .pixel_height = 39,
                                     .stride = 1216,
                                     .scale = 150,
                                     .background = 0xff123456,
                                     .padding = 2.5f};
    CHECK(gb_text_place(bytes, &place) == 0);
    struct gb_text_style decoded;
    struct gb_text_geometry geometry;
    struct gb_bytes text;
    CHECK(gb_text_decode(bytes, size + 3, &decoded, &geometry, &text) == 0);
    CHECK(geometry.scale == 150 && geometry.pixel_height == 39 && decoded.size == s->size &&
          decoded.flags == s->flags && decoded.weight == s->weight &&
          decoded.foreground == s->foreground && text.length == 3 && !memcmp(text.data, "abc", 3));
    CHECK(gb_text_prefix_size(&decoded, &prefix) == 0 && prefix == size);
    uint8_t *again = malloc(size);
    CHECK(again && gb_text_prefix_write(&decoded, 3, again, size, &prefix) == 0 &&
          gb_text_place(again, &place) == 0);
    CHECK(!memcmp(bytes, again, size));
    free_sized(again, size);
    free_sized(bytes, (size_t)size + 3);
}
static void test_typography(void)
{
    {
        const char text[] =
            "schema 1\n"
            "theme font_size=\"${base}\" foreground=\"${accent}\" accent=\"#abc8\" gap=10 {\n"
            "    font_family \"Noto Sans\" \"Noto Serif\"\n"
            "    tokens base=13.25 alias=\"${base}\" locale=en-US escaped=\"$${literal}\" "
            "cycle1=\"${cycle2}\" cycle2=\"${cycle1}\" {\n"
            "        fset tnum \"-liga\" \"liga=1\" \"ss01=2\"\n"
            "        axis wght=540.5 wdth=95\n"
            "        pal \"0\"=\"#ff0000\" \"2\"=\"#00ff0080\"\n"
            "    }\n"
            "}\n"
            "view main type=text text=x { style font_size=\"${alias}\" features=\"${fset}\" "
            "variations=\"${axis}\" font_palette=1 palette_overrides=\"${pal}\" max_lines=2 "
            "ellipsis=\"..\" font_style=italic line_height=1.3 font_weight=550 "
            "decoration_color=currentColor decoration_style=wavy decoration_thickness=1.2 "
            "letter_spacing=0.25 word_spacing=1.5 baseline_shift=-1 font_hinting=normal "
            "text_antialiasing=none text_align=end direction=rtl subpixel_position=#false "
            "font_fallback=#false font_synthesis=#true font_optical_sizing=auto "
            "soft_hyphens=#false locale=\"${locale}\" font_width=4 { decorations underline "
            "line-through } }\n"
            "view child type=text text=c {\n"
            "    style ellipsis=inherit {\n"
            "        font_weight inherit=#true\n"
            "        max_lines inherit=#true\n"
            "        baseline_shift initial=#true\n"
            "        tokens base=22\n"
            "        font_size unset=#true\n"
            "    }\n"
            "}\n"
            "view broken type=text text=b { style font_size=\"${cycle1}\" }\n"
            "output view=main { style foreground=\"#102030\" { tokens base=14.5 } }\n";
        struct gb_declarations *d = style_compile(text);
        uint32_t theme = style_member(d, 0, "theme"),
                 main_style =
                     style_member(d, style_member(d, style_member(d, 0, "views"), "main"), "style"),
                 child_style = style_member(
                     d, style_member(d, style_member(d, 0, "views"), "child"), "style"),
                 broken_style = style_member(
                     d, style_member(d, style_member(d, 0, "views"), "broken"), "style");
        struct gb_style_layer layers[] = {
            {theme, false}, {gb_declarations_output(d, 0)->style, false}, {main_style, false}};
        struct gb_style_cascade *base = ty_cascade(d, layers, 1), *c = ty_cascade(d, layers, 3);
        struct gb_typography *root = nullptr, *t = nullptr;
        struct gb_style_error error;
        CHECK(gb_typography_create(&root, base, nullptr, 1 << 20, &error) == 0);
        CHECK(gb_typography_style(root)->size == 13.25f &&
              gb_typography_style(root)->foreground == 0x88aabbcc);
        CHECK(gb_typography_create(&t, c, nullptr, 1 << 20, &error) == 0);
        const struct gb_text_style *s = gb_typography_style(t);
        CHECK(s->size == 14.5f && s->weight == 550 && s->width == 4 && s->slant == 1 &&
              s->hinting == 2 && s->edging == 0 && s->align == 5 && s->line_height == 1.3f &&
              s->decoration == 5 && s->decoration_style == 4 && s->decoration_thickness == 1.2f &&
              s->letter_spacing == 0.25f && s->word_spacing == 1.5f && s->baseline_shift == -1 &&
              s->foreground == 0xff102030 && s->lines == 2 && s->palette == 1 &&
              s->optical_sizing == 1);
        CHECK(s->flags == (GB_TEXT_RTL | GB_TEXT_DECORATION_FOREGROUND | GB_TEXT_SYNTHESIS));
        CHECK(s->features.length == 24 && gb_get_u32(s->features.data) == 0x6c696761 &&
              gb_get_u32(s->features.data + 4) == 1 &&
              gb_get_u32(s->features.data + 8) == 0x73733031 &&
              gb_get_u32(s->features.data + 12) == 2 &&
              gb_get_u32(s->features.data + 16) == 0x746e756d);
        CHECK(s->variations.length == 16 && gb_get_u32(s->variations.data) == 0x77647468 &&
              gb_get_u32(s->variations.data + 8) == 0x77676874);
        CHECK(s->palette_overrides.length == 16 &&
              gb_get_u32(s->palette_overrides.data + 4) == 0xffff0000 &&
              gb_get_u32(s->palette_overrides.data + 12) == 0x8000ff00);
        uint32_t unclaimed;
        const uint32_t *unknown = gb_typography_unclaimed(t, &unclaimed);
        CHECK(unclaimed == 1 && unknown[0] == style_member(d, theme, "gap"));
        struct gb_typography_origin origin;
        CHECK(gb_typography_origin(t, GB_TYPO_SIZE, &origin) == 0 &&
              origin.usage == style_member(d, main_style, "font_size"));
        CHECK(origin.value == style_member(d, style_member(d, layers[1].table, "tokens"), "base"));
        ty_wire(s);
        struct gb_config_value escaped;
        uint32_t resolved;
        uint32_t escaped_id = style_member(d, style_member(d, theme, "tokens"), "escaped");
        CHECK(gb_style_cascade_resolve(c, escaped_id, &escaped, &resolved, &error) == 0 &&
              escaped.text.length == 10 && !memcmp(escaped.text.data, "${literal}", 10));
        struct gb_style_layer child_layers[] = {
            {theme, true}, {layers[1].table, true}, {child_style, false}};
        struct gb_style_cascade *child_cascade = ty_cascade(d, child_layers, 3);
        struct gb_typography *child = nullptr;
        CHECK(gb_typography_create(&child, child_cascade, t, 1 << 20, &error) == 0);
        CHECK(gb_typography_style(child)->size == 14.5f && gb_typography_style(child)->lines == 2 &&
              gb_typography_style(child)->baseline_shift == 0 &&
              gb_typography_style(child)->ellipsis.length == 7 &&
              !memcmp(gb_typography_style(child)->ellipsis.data, "inherit", 7));
        gb_typography_destroy(&t);
        gb_style_cascade_release(c);
        gb_style_cascade_release(base);
        ty_wire(gb_typography_style(child));
        struct gb_style_layer broken_layers[] = {{theme, false}, {broken_style, false}};
        struct gb_style_cascade *broken = ty_cascade(d, broken_layers, 2);
        struct gb_typography *unchanged = child;
        CHECK(gb_typography_create(&unchanged, broken, nullptr, 1 << 20, &error) == -ELOOP &&
              unchanged == child && error.usage == ty_property(broken, "font_size"));
        gb_style_cascade_release(broken);
        gb_typography_destroy(&root);
        gb_style_cascade_release(child_cascade);
        gb_declarations_destroy(&d);
        ty_wire(gb_typography_style(child));
        gb_typography_destroy(&child);
    }
    {
        const char *bad[] = {"font_size=0",
                             "font_size=#nan",
                             "font_size=1e+300",
                             "font_weight=1001",
                             "font_width=0",
                             "{ (array)features abc }",
                             "{ (array)features \"tnum=2147483648\" }",
                             "{ variations toolong=1 }",
                             "{ (array)font_family \"\" }",
                             "font_palette=65535",
                             "{ palette_overrides \"01\"=\"#fff\" \"1\"=\"#000\" }",
                             "foreground=\"#ggg\"",
                             "line_height=-1",
                             "text_antialiasing=lcd",
                             "locale=\"${missing}\""};
        for (unsigned i = 0; i < sizeof(bad) / sizeof(*bad); ++i) {
            char source[1024];
            CHECK(snprintf(source, sizeof(source),
                           "schema 1\n"
                           "theme %s\n"
                           "view main type=text text=x\n"
                           "output view=main\n",
                           bad[i]) > 0);
            struct gb_declarations *d = style_compile(source);
            struct gb_style_layer layer = {style_member(d, 0, "theme"), false};
            struct gb_style_cascade *c = ty_cascade(d, &layer, 1);
            struct gb_typography *t = nullptr;
            struct gb_style_error error;
            CHECK(gb_typography_create(&t, c, nullptr, 1 << 20, &error) < 0 && !t &&
                  error.error < 0);
            gb_style_cascade_release(c);
            gb_declarations_destroy(&d);
        }
    }
    {
        char *source;
        size_t length;
        FILE *file = open_memstream(&source, &length);
        CHECK(file != nullptr);
        fputs("schema 1\n"
              "theme font_size=\"${v0}\" { tokens {\n",
              file);
        for (unsigned i = 0; i < 20000; ++i)
            fprintf(file, "v%u \"${v%u}\"\n", i, i + 1);
        fputs("v20000 17 }}\n"
              "view main type=text text=x\n"
              "output view=main\n",
              file);
        CHECK(fclose(file) == 0);
        struct gb_declarations *d = style_compile(source);
        free(source);
        struct gb_style_layer layer = {style_member(d, 0, "theme"), false};
        struct gb_style_cascade *c = ty_cascade(d, &layer, 1);
        struct gb_typography *t = nullptr;
        CHECK(gb_typography_create(&t, c, nullptr, 1 << 20, nullptr) == 0 &&
              gb_typography_style(t)->size == 17);
        gb_declarations_destroy(&d);
        gb_style_cascade_release(c);
        ty_wire(gb_typography_style(t));
        gb_typography_destroy(&t);
    }
}

/* ---- 10. geometry_test --------------------------------------------------- */
struct gm_fixture {
    struct gb_declarations *declarations;
    struct gb_view_snapshot *view;
    struct gb_style_engine *styles;
    struct gb_style_sheet *sheet;
    struct gb_box_tree *tree;
    struct gb_geometry_state *geometry;
};
static struct gm_fixture gm_make(const char *source, size_t budget)
{
    struct gm_fixture f = {};
    f.declarations = style_compile(source);
    f.view = style_snapshot(f.declarations, "main");
    CHECK(gb_style_engine_create(&f.styles, f.declarations, nullptr, 0, 1 << 27) == 0 &&
          gb_style_sheet_prepare(f.styles, f.view, &f.sheet, nullptr) == 0 &&
          gb_box_tree_prepare(f.sheet, 1 << 27, &f.tree, nullptr) == 0);
    struct gb_layout_input input;
    CHECK(gb_box_tree_input(f.tree, &input) == 0 &&
          gb_geometry_state_create(&f.geometry, &input, budget) == 0);
    return f;
}
static void gm_destroy(struct gm_fixture *f)
{
    gb_geometry_state_destroy(&f->geometry);
    gb_box_tree_release(f->tree);
    gb_style_sheet_release(f->sheet);
    gb_style_engine_destroy(&f->styles);
    gb_view_snapshot_release(f->view);
    gb_declarations_destroy(&f->declarations);
}
static struct gb_geometry_measurement gm_measure(struct gm_fixture *f,
                                                 const struct gb_geometry_query *query)
{
    const struct gb_view_node *nodes = gb_view_topology_nodes(gb_style_sheet_topology(f->sheet));
    const struct gb_decl_node *node =
        gb_declarations_node(f->declarations, gb_view_node_definition(&nodes[query->source]));
    struct gb_config_value value;
    CHECK(node->kind == GB_VIEW_TEXT &&
          gb_config_get(gb_declarations_input(f->declarations), node->literal.source, &value) == 0);
    double maximum = value.text.length * 4.0, minimum = maximum > 4 ? 4 : maximum;
    double height = maximum != 0
                        ? 10 * (isfinite(query->width) ? ceil(maximum / fmax(1, query->width)) : 1)
                        : 10;
    return (struct gb_geometry_measurement){
        .content = {{minimum, maximum, maximum}, {height, height, height}}, .baseline = {0, 8}};
}
static void gm_verify_storage(const struct gb_geometry_frame *frame)
{
    struct gb_geometry_storage storage = gb_geometry_frame_storage(frame);
    CHECK(storage.count == gb_geometry_frame_count(frame) &&
          storage.padding_count <= storage.count);
    for (uint64_t i = 0; i < storage.padding_count; ++i)
        for (unsigned j = 0; j < 4; ++j)
            CHECK(isfinite(storage.padding[i][j]) && storage.padding[i][j] >= 0);
    for (uint64_t i = 0; i < storage.count; ++i) {
        const struct gb_geometry_record *box = &storage.boxes[i];
        CHECK(isfinite(box->x) && isfinite(box->y) && isfinite(box->width) &&
              isfinite(box->height) && box->width >= 0 && box->height >= 0 &&
              (box->meta >> 1) <= storage.padding_count);
        if (box->meta & GB_GEOMETRY_HIDDEN)
            CHECK(box->meta == GB_GEOMETRY_HIDDEN && box->x == 0 && box->y == 0 &&
                  box->width == 0 && box->height == 0);
    }
}
static struct gb_geometry_frame *gm_run(struct gm_fixture *f, double width, double height)
{
    CHECK(gb_geometry_begin(f->geometry, nullptr, width, height, GB_LAYOUT_SCALE_1X) == 0);
    struct gb_geometry_frame *old = gb_geometry_snapshot(f->geometry);
    unsigned turns = 0;
    for (;;) {
        struct gb_geometry_query query;
        int r = gb_geometry_progress(f->geometry, 7, &query);
        CHECK(r >= 0 && ++turns < 10000000);
        if (r == 2)
            break;
        struct gb_geometry_frame *current = gb_geometry_snapshot(f->geometry);
        CHECK(current == old);
        gb_geometry_frame_release(current);
        if (r == 1) {
            struct gb_geometry_query repeated;
            CHECK(gb_geometry_progress(f->geometry, 0, &repeated) == 1 &&
                  repeated.serial == query.serial && repeated.node == query.node &&
                  repeated.width == query.width && repeated.height == query.height);
            struct gb_geometry_measurement measured = gm_measure(f, &query);
            struct gb_geometry_query stale = query;
            --stale.serial;
            CHECK(gb_geometry_answer(f->geometry, &stale, &measured) == -EINVAL);
            CHECK(gb_geometry_answer(f->geometry, &query, &measured) == 0);
            CHECK(gb_geometry_answer(f->geometry, &query, &measured) == -EINVAL);
        }
    }
    gb_geometry_frame_release(old);
    struct gb_geometry_frame *published = gb_geometry_snapshot(f->geometry);
    gm_verify_storage(published);
    return published;
}
static void test_geometry(void)
{
    {
        struct gm_fixture f =
            gm_make("schema 1\n"
                    "view main layout=row {\n"
                    "    style padding=1 gap=2\n"
                    "    column {\n"
                    "        style width=40 flex_shrink=0 padding=1 gap=1 align_self=start\n"
                    "        text aaaa\n"
                    "        text bbbb\n"
                    "    }\n"
                    "    text cccccccccc { style flex=1 }\n"
                    "}\n"
                    "output view=main\n",
                    1 << 25);
        struct gb_geometry_frame *frame = gm_run(&f, 100, 40);
        CHECK(gb_geometry_frame_count(frame) == 5);
        struct gb_geometry_box boxes[5];
        for (uint64_t i = 0; i < 5; ++i)
            CHECK(gb_geometry_frame_box(frame, i, &boxes[i]) == 0 && !boxes[i].flags);
        CHECK(boxes[0].width == 100 && boxes[0].height == 40 && boxes[0].padding[0] == 1);
        CHECK(boxes[1].x == 1 && boxes[1].y == 1 && boxes[1].width == 40 && boxes[1].height == 23);
        CHECK(boxes[2].x == 2 && boxes[2].y == 2 && boxes[2].width == 38 && boxes[2].height == 10);
        CHECK(boxes[3].x == 2 && boxes[3].y == 13 && boxes[3].width == 38 && boxes[3].height == 10);
        CHECK(boxes[4].x == 43 && boxes[4].y == 1 && boxes[4].width == 56 && boxes[4].height == 38);
        CHECK(gb_geometry_cache_hits(f.geometry) > 0);
        struct gb_geometry_frame *wider = gm_run(&f, 140, 40);
        struct gb_geometry_box box;
        CHECK(gb_geometry_frame_box(wider, 4, &box) == 0 && box.width == 96 &&
              gb_geometry_frame_box(frame, 4, &box) == 0 && box.width == 56);
        CHECK(gb_geometry_begin(f.geometry, nullptr, 80, 30, GB_LAYOUT_SCALE_1X) == 0);
        struct gb_geometry_query pending;
        int r;
        do {
            r = gb_geometry_progress(f.geometry, 10, &pending);
        } while (!r);
        CHECK(r == 1 && gb_geometry_reject(f.geometry, &pending, -EIO) == -EIO);
        struct gb_geometry_frame *held = gb_geometry_snapshot(f.geometry);
        CHECK(held == wider);
        gb_geometry_frame_release(held);
        CHECK(gb_geometry_begin(f.geometry, nullptr, 80, 30, GB_LAYOUT_SCALE_1X) == 0);
        do {
            r = gb_geometry_progress(f.geometry, 10, &pending);
        } while (!r);
        CHECK(r == 1);
        gb_geometry_cancel(f.geometry);
        struct gb_geometry_measurement measured = gm_measure(&f, &pending);
        CHECK(gb_geometry_answer(f.geometry, &pending, &measured) == -EINVAL);
        gm_destroy(&f);
        CHECK(gb_geometry_frame_box(frame, 1, &box) == 0 && box.height == 23);
        struct gb_layout_node retained;
        CHECK(gb_layout_input_node(gb_geometry_frame_input(frame), 1, &retained) == 0 &&
              retained.kind == GB_VIEW_COLUMN);
        gb_geometry_frame_release(frame);
        gb_geometry_frame_release(wider);
    }
    {
        struct gm_fixture f = gm_make("schema 1\n"
                                      "view main layout=column {\n"
                                      "    style padding=2 gap=3\n"
                                      "    row {\n"
                                      "        style wrap=#true gap=2 align_self=stretch\n"
                                      "        text aaaaaaaaaa { style width=40 flex_shrink=0 }\n"
                                      "        text bbbbbbbbbb { style width=40 flex_shrink=0 }\n"
                                      "        text cccccccccc { style width=40 flex_shrink=0 }\n"
                                      "    }\n"
                                      "    text tail { style height=\"50%\" min_height=10 }\n"
                                      "}\n"
                                      "output view=main\n",
                                      1 << 26);
        struct gb_geometry_frame *frame = gm_run(&f, 90, 100);
        struct gb_geometry_box row, a, b, c, tail;
        CHECK(gb_geometry_frame_box(frame, 1, &row) == 0 && row.width == 86 && row.height == 22);
        CHECK(gb_geometry_frame_box(frame, 2, &a) == 0 &&
              gb_geometry_frame_box(frame, 3, &b) == 0 &&
              gb_geometry_frame_box(frame, 4, &c) == 0 &&
              gb_geometry_frame_box(frame, 5, &tail) == 0);
        CHECK(a.x == 2 && b.x == 44 && a.y == 2 && b.y == 2 && c.x == 2 && c.y == 14);
        CHECK(tail.y == 27 && tail.height == 48 && tail.width == 86);
        gb_geometry_frame_release(frame);
        gm_destroy(&f);
    }
    {
        struct gm_fixture f = gm_make(
            "schema 1\n"
            "view main layout=row {\n"
            "    style gap=2 overflow=elide\n"
            "    column {\n"
            "        style width=\"50%\" min_width=\"50%\" priority=10 elidable=#false\n"
            "        text \"12345678901234567890\" { style width=\"50%\" min_height=min-content }\n"
            "    }\n"
            "    column {\n"
            "        style min_width=80 priority=0\n"
            "        text hidden\n"
            "    }\n"
            "}\n"
            "output view=main\n",
            1 << 26);
        struct gb_geometry_frame *frame = gm_run(&f, 100, 80);
        struct gb_geometry_box parent, child, hidden, descendant;
        CHECK(gb_geometry_frame_box(frame, 1, &parent) == 0 && parent.width == 50 &&
              parent.height == 80);
        CHECK(gb_geometry_frame_box(frame, 2, &child) == 0 && child.width == 25 &&
              child.height == 40);
        CHECK(gb_geometry_frame_box(frame, 3, &hidden) == 0 &&
              gb_geometry_frame_box(frame, 4, &descendant) == 0 &&
              hidden.flags == GB_GEOMETRY_HIDDEN && descendant.flags == GB_GEOMETRY_HIDDEN);
        gb_geometry_frame_release(frame);
        gm_destroy(&f);
    }
    {
        struct gm_fixture f = gm_make("schema 1\n"
                                      "view main layout=row {\n"
                                      "    style margin_left=-3 justify=end align=start\n"
                                      "    column {\n"
                                      "        style height=25 wrap=#true gap=2\n"
                                      "        text aaaaaaaaaa { style width=40 }\n"
                                      "        text bbbbbbbbbb { style width=40 }\n"
                                      "        text cccccccccc { style width=40 }\n"
                                      "    }\n"
                                      "}\n"
                                      "output view=main\n",
                                      1 << 26);
        struct gb_geometry_frame *frame = gm_run(&f, 200, 50);
        struct gb_geometry_box root, column, a, b, c;
        CHECK(gb_geometry_frame_box(frame, 0, &root) == 0 && root.x == -3 && root.width == 203);
        CHECK(gb_geometry_frame_box(frame, 1, &column) == 0 && column.x == 118 &&
              column.width == 82 && column.height == 25);
        CHECK(gb_geometry_frame_box(frame, 2, &a) == 0 &&
              gb_geometry_frame_box(frame, 3, &b) == 0 && gb_geometry_frame_box(frame, 4, &c) == 0);
        CHECK(a.x == 118 && a.y == 0 && b.x == 118 && b.y == 12 && c.x == 160 && c.y == 0);
        gb_geometry_frame_release(frame);
        gm_destroy(&f);

        f = gm_make("schema 1\n"
                    "view main layout=row {\n"
                    "    style width=max-content height=20\n"
                    "    text \"1234567890123456\" { style width=\"50%\" padding_left=\"10%\" "
                    "min_height=min-content }\n"
                    "}\n"
                    "output view=main\n",
                    1 << 26);
        frame = gm_run(&f, 200, 100);
        CHECK(gb_geometry_frame_box(frame, 0, &root) == 0 && root.width == 64 && root.height == 20);
        CHECK(gb_geometry_frame_box(frame, 1, &a) == 0 && a.width == 32 && a.height == 30 &&
              fabs(a.padding[3] - 6.4) < 1e-12);
        gb_geometry_frame_release(frame);
        gm_destroy(&f);
    }
    {
        enum { DEPTH = 2000 };
        char *text;
        size_t length;
        FILE *stream = open_memstream(&text, &length);
        CHECK(stream != nullptr);
        fputs("schema 1\n"
              "view main use=v0\n",
              stream);
        for (unsigned i = 0; i < DEPTH; ++i)
            fprintf(stream,
                    "view \"v%u\" layout=\"%s\" {\n"
                    "    style flex=1\n"
                    "    use \"v%u\"\n"
                    "}\n",
                    i, i % 2 ? "column" : "row", i + 1);
        fprintf(stream,
                "view \"v%u\" type=text text=deep { style flex=1 }\n"
                "output view=main\n",
                DEPTH);
        CHECK(fclose(stream) == 0);
        struct gm_fixture f = gm_make(text, 1 << 28);
        free(text);
        struct gb_geometry_frame *frame = gm_run(&f, 100, 40);
        CHECK(gb_geometry_frame_count(frame) == DEPTH + 1);
        for (uint64_t i = 0; i <= DEPTH; ++i) {
            struct gb_geometry_box box;
            CHECK(gb_geometry_frame_box(frame, i, &box) == 0 && box.x == 0 && box.y == 0 &&
                  box.width == 100 && box.height == 40 && !box.flags);
        }
        gb_geometry_frame_release(frame);
        gm_destroy(&f);
    }
    {
        const char source[] = "schema 1\n"
                              "view main type=text text=owned\n"
                              "output view=main\n";
        struct gm_fixture a = gm_make(source, 1 << 24), b = gm_make(source, 1 << 24);
        CHECK(gb_geometry_begin(a.geometry, nullptr, 100, 30, GB_LAYOUT_SCALE_1X) == 0 &&
              gb_geometry_begin(b.geometry, nullptr, 100, 30, GB_LAYOUT_SCALE_1X) == 0);
        struct gb_geometry_query qa, qb, fresh;
        int r;
        do {
            r = gb_geometry_progress(a.geometry, 100, &qa);
        } while (!r);
        CHECK(r == 1);
        do {
            r = gb_geometry_progress(b.geometry, 100, &qb);
        } while (!r);
        CHECK(r == 1 && qa.serial == qb.serial && qa.node == qb.node && qa.width == qb.width);
        struct gb_geometry_measurement value = gm_measure(&a, &qa);
        CHECK(gb_geometry_answer(b.geometry, &qa, &value) == -EINVAL &&
              gb_geometry_reject(b.geometry, &qa, -EIO) == -EINVAL);
        gb_geometry_cancel(a.geometry);
        CHECK(gb_geometry_begin(a.geometry, nullptr, 100, 30, GB_LAYOUT_SCALE_1X) == 0);
        do {
            r = gb_geometry_progress(a.geometry, 100, &fresh);
        } while (!r);
        CHECK(r == 1 && fresh.serial > qa.serial &&
              gb_geometry_answer(a.geometry, &qa, &value) == -EINVAL);
        value.content[0].maximum = (double)NAN;
        CHECK(gb_geometry_answer(a.geometry, &fresh, &value) == -ERANGE &&
              gb_geometry_state_error(a.geometry).node == fresh.node &&
              !gb_geometry_snapshot(a.geometry));
        gm_destroy(&a);
        gm_destroy(&b);

        struct gm_fixture unsupported =
            gm_make("schema 1\n"
                    "view main layout=row { popup { (array)children } }\n"
                    "output view=main\n",
                    1 << 24);
        CHECK(gb_geometry_begin(unsupported.geometry, nullptr, 100, 30, GB_LAYOUT_SCALE_1X) == 0);
        do {
            r = gb_geometry_progress(unsupported.geometry, 100, &fresh);
        } while (!r);
        CHECK(r == -ENOTSUP && gb_geometry_state_error(unsupported.geometry).node == 1);
        gm_destroy(&unsupported);

        struct gm_fixture ovf = gm_make("schema 1\n"
                                        "view main layout=row {\n"
                                        "    style width=1e+308 margin_left=1e+308\n"
                                        "    (array)children\n"
                                        "}\n"
                                        "output view=main\n",
                                        1 << 24);
        CHECK(gb_geometry_begin(ovf.geometry, nullptr, 100, 30, GB_LAYOUT_SCALE_1X) == 0);
        do {
            r = gb_geometry_progress(ovf.geometry, 100, &fresh);
        } while (!r);
        CHECK(r == -ERANGE && gb_geometry_state_error(ovf.geometry).node == 0 &&
              !gb_geometry_snapshot(ovf.geometry));
        gm_destroy(&ovf);
    }
    {
        struct gm_fixture discord =
            gm_make("schema 1\n"
                    "view main layout=scroll {\n"
                    "    style width=max-content height=max-content min_width=152 max_width=320 "
                    "max_height=380 border_width=1 { padding 5 5 }\n"
                    "    column {\n"
                    "        row {\n"
                    "            style height=26 { padding 0 6 }\n"
                    "            text \"1234567890123456\"\n"
                    "        }\n"
                    "    }\n"
                    "    column {\n"
                    "        row {\n"
                    "            style height=26 { padding 0 6 }\n"
                    "            text \"12345678\"\n"
                    "        }\n"
                    "    }\n"
                    "    column {\n"
                    "        row {\n"
                    "            style height=26 { padding 0 6 }\n"
                    "            text \"123456789012\"\n"
                    "        }\n"
                    "    }\n"
                    "    column {\n"
                    "        row {\n"
                    "            style height=26 { padding 0 6 }\n"
                    "            text \"1234567890\"\n"
                    "        }\n"
                    "    }\n"
                    "}\n"
                    "output view=main\n",
                    1 << 25);
        struct gb_geometry_frame *df = gm_run(&discord, 480, 480);
        struct gb_geometry_box droot, drow0;
        struct gb_geometry_scroll dsc;
        CHECK(gb_geometry_frame_box(df, 0, &droot) == 0 && droot.width == 152 &&
              droot.height == 116);
        CHECK(gb_geometry_frame_box(df, 2, &drow0) == 0 && drow0.width == 140 &&
              drow0.height == 26);
        CHECK(gb_geometry_frame_scroll(df, 0, &dsc) == 1 && dsc.max_x == 0 && dsc.max_y == 0);
        gb_geometry_frame_release(df);
        gm_destroy(&discord);

        struct gm_fixture steam =
            gm_make("schema 1\n"
                    "view main layout=scroll {\n"
                    "    style width=max-content height=max-content min_width=152 max_width=320 "
                    "max_height=380 border_width=1 { padding 5 5 }\n"
                    "    row {\n"
                    "        style height=28 { padding 0 6 }\n"
                    "        text \"12345678901234567890123456789012345678901234567890\"\n"
                    "    }\n"
                    "    row {\n"
                    "        style height=28 { padding 0 6 }\n"
                    "        text short\n"
                    "    }\n"
                    "    row {\n"
                    "        style height=28 { padding 0 6 }\n"
                    "        text short\n"
                    "    }\n"
                    "    row {\n"
                    "        style height=28 { padding 0 6 }\n"
                    "        text short\n"
                    "    }\n"
                    "    row {\n"
                    "        style height=28 { padding 0 6 }\n"
                    "        text short\n"
                    "    }\n"
                    "    row {\n"
                    "        style height=28 { padding 0 6 }\n"
                    "        text short\n"
                    "    }\n"
                    "    row {\n"
                    "        style height=28 { padding 0 6 }\n"
                    "        text short\n"
                    "    }\n"
                    "    row {\n"
                    "        style height=28 { padding 0 6 }\n"
                    "        text short\n"
                    "    }\n"
                    "}\n"
                    "output view=main\n",
                    1 << 25);
        struct gb_geometry_frame *sf = gm_run(&steam, 480, 480);
        struct gb_geometry_box sroot;
        CHECK(gb_geometry_frame_box(sf, 0, &sroot) == 0 && sroot.width == 224 &&
              sroot.height == 236 && sroot.width > droot.width && sroot.height > droot.height);
        gb_geometry_frame_release(sf);
        gm_destroy(&steam);

        struct gm_fixture tall =
            gm_make("schema 1\n"
                    "view main layout=scroll {\n"
                    "    style width=max-content height=max-content min_width=152 max_width=320 "
                    "max_height=380 border_width=1 justify=center { padding 5 5 }\n"
                    "    row {\n"
                    "        style width=360 height=160\n"
                    "        (array)children\n"
                    "    }\n"
                    "    row {\n"
                    "        style width=200 height=160\n"
                    "        (array)children\n"
                    "    }\n"
                    "    row {\n"
                    "        style width=200 height=160\n"
                    "        (array)children\n"
                    "    }\n"
                    "}\n"
                    "output view=main\n",
                    1 << 25);
        struct gb_geometry_frame *tf = gm_run(&tall, 480, 480);
        struct gb_geometry_box troot, tc0;
        struct gb_geometry_scroll tsc;
        CHECK(gb_geometry_frame_box(tf, 0, &troot) == 0 && troot.width == 320 &&
              troot.height == 380);
        CHECK(gb_geometry_frame_box(tf, 1, &tc0) == 0 && tc0.y == 6 && tc0.height == 160);
        CHECK(gb_geometry_frame_scroll(tf, 0, &tsc) == 1 && fabs(tsc.max_x - 52.0) < 1e-9 &&
              fabs(tsc.max_y - 112.0) < 1e-9);
        gb_geometry_frame_release(tf);
        gm_destroy(&tall);
    }
}

/* ---- 11. view_test + 12. popup_anchors (saved-exp/popups/anchors.c) ------ */
static uint32_t vw_view_id(const struct gb_declarations *d, const char *name)
{
    for (uint32_t i = 0; i < gb_declarations_view_count(d); ++i) {
        struct gb_config_value value;
        CHECK(gb_config_get(gb_declarations_input(d), gb_declarations_view(d, i)->source, &value) ==
              0);
        if (value.key.length == strlen(name) && !memcmp(value.key.data, name, value.key.length))
            return i;
    }
    CHECK(false);
    return 0;
}
static struct gb_model *vw_model_order(const uint64_t *ids, uint32_t count, uint64_t source,
                                       uint64_t base, const uint32_t *order)
{
    const struct gb_column_spec schema = {GB_BYTES_LITERAL("value"), {}, GB_VALUE_U64, false};
    uint32_t length;
    CHECK(gb_model_size(&schema, 1, count, 0, &length) == 0);
    uint32_t prefix = length;
    if (order)
        CHECK(!gb_model_indexed_size(prefix, count, &length));
    uint8_t *wire = malloc(length);
    CHECK(wire != nullptr);
    struct gb_write_column column;
    struct gb_model_writer writer;
    CHECK(gb_model_write_begin(&writer, wire, prefix, &schema, &column, 1, count, 0, base,
                               source) == 0);
    for (uint32_t i = 0; i < count; ++i)
        CHECK(gb_model_write_id(&writer, i, ids[i]) == 0 &&
              gb_model_write_u64(&writer, i, 0, base + i) == 0);
    if (order) {
        uint8_t *rank = gb_model_write_rank_plane(wire, prefix);
        for (uint32_t i = 0; i < count; ++i)
            gb_put_u32(rank + 4 * i, order[i]);
    }
    struct gb_model *m;
    struct gb_model_error error;
    CHECK(gb_model_prepare(&m, wire, length, &error) == 0);
    free_sized(wire, length);
    return m;
}
static struct gb_model *vw_model(const uint64_t *ids, uint32_t count, uint64_t source,
                                 uint64_t base)
{
    return vw_model_order(ids, count, source, base, nullptr);
}
static uint32_t vw_source_slot(const struct gb_view_program *p, const char *name)
{
    for (uint32_t i = 0; i < gb_view_program_sources(p); ++i) {
        struct gb_view_source_info info;
        CHECK(gb_view_program_source(p, i, &info) == 0);
        if (info.name.length == strlen(name) && !memcmp(info.name.data, name, info.name.length))
            return i;
    }
    CHECK(false);
    return 0;
}
static struct gb_view_snapshot *vw_publish(struct gb_view_state *s,
                                           const struct gb_view_input *sources, uint32_t count,
                                           uint32_t steps)
{
    CHECK(gb_view_state_begin(s, sources, count) == 0);
    struct gb_view_snapshot *before = gb_view_state_snapshot(s);
    unsigned turns = 0;
    int r;
    do {
        struct gb_view_snapshot *held = gb_view_state_snapshot(s);
        CHECK(held == before);
        gb_view_snapshot_release(held);
        r = gb_view_state_progress(s, steps);
        CHECK(++turns < 1000000);
    } while (!r);
    CHECK(r == 1 && !gb_view_state_busy(s));
    gb_view_snapshot_release(before);
    return gb_view_state_snapshot(s);
}
static int vw_identity_order(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}
static uint32_t vw_expected_source(const struct gb_view_program *p, uint32_t provider,
                                   uint32_t table)
{
    struct gb_config_value name;
    CHECK(gb_config_get(gb_declarations_input(gb_view_program_declarations(p)), table, &name) == 0);
    for (uint32_t i = 0; i < gb_view_program_sources(p); ++i) {
        struct gb_view_source_info info;
        CHECK(gb_view_program_source(p, i, &info) == 0);
        if (info.model && info.provider == provider && info.name.length == name.text.length &&
            !memcmp(info.name.data, name.text.data, info.name.length))
            return i;
    }
    CHECK(false);
    return 0;
}
static bool vw_expected_when(const struct gb_view_program *p,
                             const struct gb_view_snapshot *snapshot, uint32_t definition,
                             uint64_t row_ctx)
{
    struct gb_decl_node_when when;
    int wr = gb_declarations_node_when(gb_view_program_declarations(p), definition, &when);
    CHECK(wr >= 0);
    if (!wr)
        return true;
    uint32_t slot = vw_expected_source(p, when.source.provider, when.source.table);
    struct gb_model *model = gb_view_snapshot_sources(snapshot)[slot].model;
    bool truthy = false;
    if (model) {
        uint32_t row_ord = 0, col_ord = 0;
        int r;
        if (when.cell.flags & GB_BIND_CURRENT_ROW) {
            CHECK(row_ctx != UINT64_MAX);
            uint32_t origin = (uint32_t)(row_ctx >> 32), ordinal = (uint32_t)row_ctx;
            if (origin == slot) {
                row_ord = ordinal;
                r = ordinal < gb_model_rows(model) ? 0 : -ENOENT;
            } else {
                r = gb_model_find_row(
                    model,
                    gb_model_row_id(gb_view_snapshot_sources(snapshot)[origin].model, ordinal),
                    &row_ord);
            }
        } else {
            r = gb_model_find_row(model, when.cell.row, &row_ord);
        }
        if (!r)
            r = gb_model_find_column(model, when.column, &col_ord);
        if (!r) {
            struct gb_model_value val;
            r = gb_model_get(model, row_ord, col_ord, &val);
            if (!r && val.present) {
                switch (val.kind) {
                case GB_VALUE_BOOL:
                    truthy = val.boolean;
                    break;
                case GB_VALUE_U64:
                    truthy = val.integer != 0;
                    break;
                case GB_VALUE_F64:
                    truthy = val.real != 0.0 && !isnan(val.real);
                    break;
                case GB_VALUE_TEXT:
                    truthy = val.text.length != 0;
                    break;
                case GB_VALUE_IMAGE:
                    truthy = true;
                    break;
                }
            }
        }
        CHECK(!r || r == -ENOENT);
    }
    return when.negate ? !truthy : truthy;
}
static void vw_invariants(const struct gb_view_snapshot *snapshot)
{
    const struct gb_view_topology *t = gb_view_snapshot_topology(snapshot);
    const struct gb_view_program *p = gb_view_snapshot_program(snapshot);
    const struct gb_view_node *nodes = gb_view_topology_nodes(t);
    const uint64_t *order = gb_view_topology_reduction(t);
    uint64_t count = gb_view_topology_count(t);
    CHECK(count && !nodes[0].parent_distance && gb_view_node_size(&nodes[0]) == count);
    uint64_t *rank = malloc((size_t)count * sizeof(*rank));
    uint64_t *contexts = malloc((size_t)count * sizeof(*contexts));
    uint8_t *seen = calloc((size_t)count, 1);
    CHECK(rank && seen && contexts);
    for (uint64_t i = 0; i < count; ++i)
        contexts[i] = UINT64_MAX;
    for (uint64_t i = 0; i < count; ++i) {
        CHECK(order[i] < count && !seen[order[i]]);
        seen[order[i]] = 1;
        rank[order[i]] = i;
    }
    for (uint64_t i = 0; i < count; ++i) {
        const struct gb_view_node *n = &nodes[i];
        CHECK(n->identity && gb_view_node_size(n) <= count - i);
        const struct gb_decl_node *d =
            gb_declarations_node(gb_view_program_declarations(p), gb_view_node_definition(n));
        CHECK(d && d->kind == gb_view_node_kind(n));
        if (i) {
            CHECK(n->parent_distance && n->parent_distance <= i);
            uint64_t parent = i - n->parent_distance;
            CHECK(i < parent + gb_view_node_size(&nodes[parent]) && rank[i] < rank[parent]);
        }
        uint64_t next = i + 1, end = i + gb_view_node_size(n);
        uint32_t expected_children = 0, repeat_slot = 0;
        if (!i && !vw_expected_when(p, snapshot, gb_view_node_definition(n), contexts[0]))
            expected_children = 0;
        else if (d->kind <= GB_VIEW_POPUP)
            expected_children = d->children.count;
        else if (d->kind == GB_VIEW_REFERENCE)
            expected_children = 1;
        else if (d->kind == GB_VIEW_REPEAT) {
            repeat_slot = vw_expected_source(p, d->repeat.provider, d->repeat.table);
            struct gb_model *model = gb_view_snapshot_sources(snapshot)[repeat_slot].model;
            expected_children = model ? gb_model_rows(model) : 0;
        }
        for (uint32_t children = 0; children < expected_children; ++children) {
            uint32_t definition;
            if (d->kind <= GB_VIEW_POPUP)
                CHECK(gb_declarations_child(gb_view_program_declarations(p),
                                            gb_view_node_definition(n), children,
                                            &definition) == 0);
            else if (d->kind == GB_VIEW_REFERENCE)
                definition =
                    gb_declarations_view(gb_view_program_declarations(p), d->reference.view)->root;
            else
                definition = d->repeat.child;
            uint64_t child_ctx =
                d->kind == GB_VIEW_REPEAT ? ((uint64_t)repeat_slot << 32) | children : contexts[i];
            if (!vw_expected_when(p, snapshot, definition, child_ctx))
                continue;
            CHECK(next < end && nodes[next].parent_distance == next - i);
            CHECK(gb_view_node_definition(&nodes[next]) == definition);
            contexts[next] = child_ctx;
            next += gb_view_node_size(&nodes[next]);
        }
        CHECK(next == end);
        bool leaf =
            d->kind == GB_VIEW_TEXT || d->kind == GB_VIEW_IMAGE || d->kind == GB_VIEW_PROVIDER;
        if (leaf || !i || i + 2 == count || contexts[i] != contexts[i - n->parent_distance]) {
            uint32_t actual_source, ordinal;
            int r = gb_view_snapshot_row_position(snapshot, i, &actual_source, &ordinal);
            if (contexts[i] == UINT64_MAX)
                CHECK(r == -ENODATA);
            else
                CHECK(r == 0 && actual_source == (uint32_t)(contexts[i] >> 32) &&
                      ordinal == (uint32_t)contexts[i]);
        }
    }
    uint64_t texts;
    const uint64_t *indices = gb_view_topology_contents(t, &texts);
    for (uint64_t i = 0; i < texts; ++i) {
        CHECK(indices[i] < count &&
              (gb_view_node_kind(&nodes[indices[i]]) == GB_VIEW_TEXT ||
               gb_view_node_kind(&nodes[indices[i]]) == GB_VIEW_IMAGE) &&
              (!i || indices[i] > indices[i - 1]));
        struct gb_decl_content_program program;
        const uint32_t *sources;
        uint64_t row;
        int r = gb_view_snapshot_binding(snapshot, indices[i], &program, &sources, &row);
        CHECK(!r || r == -ENODATA);
        if (!r)
            for (uint32_t j = 0; j < program.program.source_count; ++j)
                CHECK(sources[j] ==
                      vw_expected_source(p, program.sources[j].provider, program.sources[j].table));
        if (!r && program.program.requires_row) {
            uint32_t source;
            uint64_t context;
            CHECK(gb_view_snapshot_row(snapshot, indices[i], &source, &context) == 0 &&
                  context == row);
        }
    }
    for (uint32_t source = 0; source < gb_view_program_sources(p); ++source) {
        const uint64_t *users;
        uint64_t users_count, at = 0;
        CHECK(gb_view_topology_consumers(t, source, &users, &users_count) == 0);
        for (uint64_t i = 0; i < texts; ++i) {
            struct gb_decl_content_program program;
            const uint32_t *sources;
            uint64_t row;
            int r = gb_view_snapshot_binding(snapshot, indices[i], &program, &sources, &row);
            if (r == -ENODATA)
                continue;
            CHECK(r == 0);
            for (uint32_t j = 0; j < program.program.source_count; ++j)
                if (sources[j] == source)
                    CHECK(at < users_count && users[at++] == i);
        }
        CHECK(at == users_count);
    }
    for (uint64_t i = 0; i < count; ++i)
        rank[i] = nodes[i].identity;
    qsort(rank, (size_t)count, sizeof(*rank), vw_identity_order);
    for (uint64_t i = 1; i < count; ++i)
        CHECK(rank[i] != rank[i - 1]);
    free_sized(seen, (size_t)count);
    free_sized(rank, (size_t)count * sizeof(*rank));
    free_sized(contexts, (size_t)count * sizeof(*contexts));
}
static uint64_t vw_row_text(const struct gb_view_snapshot *s, const char *table, uint64_t row,
                            uint64_t *identity)
{
    const struct gb_view_program *p = gb_view_snapshot_program(s);
    uint32_t wanted = vw_source_slot(p, table);
    uint64_t count;
    const struct gb_view_topology *t = gb_view_snapshot_topology(s);
    const uint64_t *texts = gb_view_topology_contents(t, &count);
    for (uint64_t i = 0; i < count; ++i) {
        uint32_t source;
        uint64_t id;
        if (!gb_view_snapshot_row(s, texts[i], &source, &id) && source == wanted && id == row) {
            *identity = gb_view_topology_nodes(t)[texts[i]].identity;
            return texts[i];
        }
    }
    CHECK(false);
    return 0;
}
static void vw_binding(const struct gb_view_snapshot *s, uint64_t node, const char *expected)
{
    struct gb_decl_content_program p;
    const uint32_t *slots;
    uint64_t row;
    CHECK(gb_view_snapshot_binding(s, node, &p, &slots, &row) == 0);
    struct gb_binding *b;
    CHECK(gb_binding_from_prepared(&b, &p.program, p.program.requires_row, row, 4096) == 0);
    struct gb_binding_source *sources = malloc((size_t)p.program.source_count * sizeof(*sources));
    CHECK(sources || !p.program.source_count);
    CHECK(gb_view_snapshot_binding_sources(s, node, sources, p.program.source_count) == 0);
    CHECK(gb_binding_begin(b, sources, p.program.source_count) == 0);
    int r;
    do {
        r = gb_binding_progress(b);
    } while (!r);
    CHECK(r == 2);
    struct gb_text_snapshot *text = gb_binding_snapshot(b);
    struct gb_bytes bytes = gb_text_snapshot_bytes(text);
    CHECK(bytes.length == strlen(expected) && !memcmp(bytes.data, expected, bytes.length));
    gb_text_snapshot_release(text);
    gb_binding_destroy(&b);
    free_sized(sources, (size_t)p.program.source_count * sizeof(*sources));
}
static uint64_t vw_nested_text(const struct gb_view_snapshot *s, uint64_t outer, uint64_t inner,
                               uint64_t *identity)
{
    const struct gb_view_topology *t = gb_view_snapshot_topology(s);
    const struct gb_view_node *nodes = gb_view_topology_nodes(t);
    uint32_t outer_slot = vw_source_slot(gb_view_snapshot_program(s), "items");
    uint32_t inner_slot = vw_source_slot(gb_view_snapshot_program(s), "inner");
    uint64_t count;
    const uint64_t *texts = gb_view_topology_contents(t, &count);
    for (uint64_t i = 0; i < count; ++i) {
        uint32_t source;
        uint64_t row;
        if (gb_view_snapshot_row(s, texts[i], &source, &row) || source != inner_slot ||
            row != inner)
            continue;
        uint64_t at = texts[i];
        while (nodes[at].parent_distance) {
            at -= nodes[at].parent_distance;
            if (!gb_view_snapshot_row(s, at, &source, &row) && source == outer_slot &&
                row == outer) {
                *identity = nodes[texts[i]].identity;
                return texts[i];
            }
        }
    }
    CHECK(false);
    return 0;
}
struct vw_when_row_spec {
    uint64_t id;
    bool sep, inter, dis;
    const char *label;
};
static struct gb_model *vw_when_hdr_model(bool icons, uint64_t seq)
{
    const struct gb_column_spec col = {GB_BYTES_LITERAL("icons"), {}, GB_VALUE_BOOL, false};
    uint32_t len = 0;
    CHECK(gb_model_size(&col, 1, 1, 0, &len) == 0);
    uint8_t *buf = malloc(len);
    CHECK(buf != nullptr);
    struct gb_write_column wc;
    struct gb_model_writer mw;
    CHECK(gb_model_write_begin(&mw, buf, len, &col, &wc, 1, 1, 0, seq, 50) == 0 &&
          gb_model_write_id(&mw, 0, 0) == 0 && gb_model_write_bool(&mw, 0, 0, icons) == 0);
    struct gb_model *m = nullptr;
    struct gb_model_error merr;
    CHECK(gb_model_prepare(&m, buf, len, &merr) == 0);
    free_sized(buf, len);
    return m;
}
static struct gb_model *vw_when_rows_model(const struct vw_when_row_spec *rows, uint32_t count,
                                           uint64_t seq)
{
    const struct gb_column_spec cols[] = {
        {GB_BYTES_LITERAL("is_sep"), {}, GB_VALUE_BOOL, false},
        {GB_BYTES_LITERAL("interactive"), {}, GB_VALUE_BOOL, false},
        {GB_BYTES_LITERAL("disabled"), {}, GB_VALUE_BOOL, false},
        {GB_BYTES_LITERAL("label"), {}, GB_VALUE_TEXT, false},
    };
    uint32_t tbytes = 0, len = 0;
    for (uint32_t i = 0; i < count; ++i)
        tbytes += (uint32_t)strlen(rows[i].label);
    CHECK(gb_model_size(cols, 4, count, tbytes, &len) == 0);
    uint8_t *buf = malloc(len);
    CHECK(buf != nullptr);
    struct gb_write_column wc[4];
    struct gb_model_writer mw;
    CHECK(gb_model_write_begin(&mw, buf, len, cols, wc, 4, count, tbytes, seq, 51) == 0);
    for (uint32_t i = 0; i < count; ++i) {
        struct gb_bytes lbl = {(const uint8_t *)rows[i].label, (uint32_t)strlen(rows[i].label)};
        CHECK(gb_model_write_id(&mw, i, rows[i].id) == 0 &&
              gb_model_write_bool(&mw, i, 0, rows[i].sep) == 0 &&
              gb_model_write_bool(&mw, i, 1, rows[i].inter) == 0 &&
              gb_model_write_bool(&mw, i, 2, rows[i].dis) == 0 &&
              gb_model_write_text(&mw, i, 3, lbl) == 0);
    }
    struct gb_model *m = nullptr;
    struct gb_model_error merr;
    CHECK(gb_model_prepare(&m, buf, len, &merr) == 0);
    free_sized(buf, len);
    return m;
}
static void test_view(void)
{
    static const char view_src[] =
        "schema 1\n"
        "provider p module=p.wasm\n"
        "view item type=text format=\"{value}\" { source provider=p table=items row=current }\n"
        "view inner type=text format=\"{value}\" { source provider=p table=inner row=current }\n"
        "view main layout=row {\n"
        "    text before\n"
        "    repeat {\n"
        "        source provider=p table=items\n"
        "        column {\n"
        "            use item\n"
        "            repeat {\n"
        "                source provider=p table=inner\n"
        "                use inner\n"
        "            }\n"
        "        }\n"
        "    }\n"
        "    text format=\"{value}\" { source provider=p table=other row=0 }\n"
        "    grid {\n"
        "        overlay { (array)children }\n"
        "        scroll { (array)children }\n"
        "        popup { (array)children }\n"
        "        image { config name=a }\n"
        "        provider p\n"
        "    }\n"
        "}\n"
        "view unused type=repeat {\n"
        "    source provider=p table=unused\n"
        "    text unused\n"
        "}\n"
        "output view=main\n";
    struct gb_declarations *d = style_compile(view_src);
    uint32_t main_view = vw_view_id(d, "main"), item_view = vw_view_id(d, "item");
    struct gb_view_program *p;
    struct gb_view_error error;
    CHECK(gb_view_program_create(&p, d, 1 << 20, &error) == 0 && gb_view_program_sources(p) == 4);
    struct gb_epoch_allocator epochs;
    gb_epoch_init(&epochs, 1);
    struct gb_view_state *s;
    CHECK(gb_view_state_create(&s, p, item_view, &epochs, 1 << 24) == -EINVAL);
    CHECK(gb_view_state_create(&s, p, main_view, &epochs, 1 << 24) == 0);
    struct gb_view_input inputs[4] = {};
    uint32_t items = vw_source_slot(p, "items"), inner = vw_source_slot(p, "inner"),
             other = vw_source_slot(p, "other"), unused = vw_source_slot(p, "unused");
    const uint64_t outer_ids[] = {0, 7, UINT64_MAX}, inner_ids[] = {7, 8}, other_ids[] = {0};
    inputs[items].model = vw_model(outer_ids, 3, 11, 100);
    inputs[inner].model = vw_model(inner_ids, 2, 12, 200);
    inputs[other].model = vw_model(other_ids, 1, 13, 300);
    for (unsigned i = 0; i < 4; ++i)
        inputs[i].owner = 77;
    struct gb_view_snapshot *first = vw_publish(s, inputs, 4, 1);
    vw_invariants(first);
    struct gb_view_state *peer;
    CHECK(gb_view_state_create(&peer, p, main_view, &epochs, 1 << 24) == 0);
    struct gb_view_snapshot *peer_frame = vw_publish(peer, inputs, 4, 1);
    CHECK(gb_view_topology_nodes(gb_view_snapshot_topology(peer_frame))[0].identity !=
          gb_view_topology_nodes(gb_view_snapshot_topology(first))[0].identity);
    CHECK(gb_view_snapshot_topology(peer_frame) != gb_view_snapshot_topology(first));
    uint64_t identity, ignored;
    uint64_t node = vw_row_text(first, "items", UINT64_MAX, &identity);
    vw_binding(first, node, "102");
    CHECK(gb_view_state_begin(s, inputs, 4) == 1);

    gb_model_release(inputs[items].model);
    inputs[items].model = vw_model(outer_ids, 3, 11, 400);
    struct gb_view_snapshot *values = vw_publish(s, inputs, 4, 1);
    CHECK(gb_view_snapshot_topology(values) == gb_view_snapshot_topology(first));
    node = vw_row_text(values, "items", UINT64_MAX, &ignored);
    CHECK(ignored == identity);
    vw_binding(values, node, "402");
    vw_binding(first, node, "102");
    inputs[unused].model = vw_model(outer_ids, 3, 31, 900);
    struct gb_view_snapshot *irrelevant = vw_publish(s, inputs, 4, 1);
    CHECK(gb_view_snapshot_topology(irrelevant) == gb_view_snapshot_topology(first) &&
          !gb_view_topology_repeats_source(gb_view_snapshot_topology(first), unused));

    const uint64_t added_ids[] = {1, 7, 9, UINT64_MAX};
    gb_model_release(inputs[items].model);
    inputs[items].model = vw_model(added_ids, 4, 11, 500);
    struct gb_view_snapshot *added = vw_publish(s, inputs, 4, 1);
    CHECK(gb_view_snapshot_topology(added) != gb_view_snapshot_topology(first));
    vw_invariants(added);
    node = vw_row_text(added, "items", UINT64_MAX, &ignored);
    CHECK(ignored == identity);
    vw_binding(added, node, "503");
    uint64_t seven;
    vw_row_text(added, "items", 7, &seven);
    uint64_t nested_id, retained;
    vw_nested_text(added, UINT64_MAX, 8, &nested_id);
    const uint64_t permuted[] = {UINT64_MAX, 7};
    const uint32_t order[] = {1, 0};
    gb_model_release(inputs[items].model);
    inputs[items].model = vw_model_order(permuted, 2, 11, 580, order);
    struct gb_view_snapshot *sorted = vw_publish(s, inputs, 4, 1);
    vw_invariants(sorted);
    node = vw_row_text(sorted, "items", UINT64_MAX, &retained);
    CHECK(retained == identity);
    vw_binding(sorted, node, "580");
    vw_row_text(sorted, "items", 7, &retained);
    CHECK(retained == seven);
    vw_nested_text(sorted, UINT64_MAX, 8, &retained);
    CHECK(retained == nested_id);
    gb_view_snapshot_release(sorted);
    const uint64_t removed_ids[] = {UINT64_MAX};
    gb_model_release(inputs[items].model);
    inputs[items].model = vw_model(removed_ids, 1, 11, 600);
    struct gb_view_snapshot *removed = vw_publish(s, inputs, 4, 1);
    vw_invariants(removed);
    gb_model_release(inputs[items].model);
    inputs[items].model = vw_model(added_ids, 4, 11, 700);
    struct gb_view_snapshot *returned = vw_publish(s, inputs, 4, 1);
    vw_row_text(returned, "items", 7, &ignored);
    CHECK(ignored != seven);
    vw_row_text(returned, "items", UINT64_MAX, &ignored);
    CHECK(ignored == identity);

    gb_model_release(inputs[items].model);
    inputs[items].model = vw_model(added_ids, 4, 99, 800);
    struct gb_view_snapshot *replacement = vw_publish(s, inputs, 4, 1);
    vw_invariants(replacement);
    vw_row_text(replacement, "items", UINT64_MAX, &ignored);
    CHECK(ignored != identity);
    uint64_t replaced_identity = ignored;
    inputs[items].stale = true;
    struct gb_view_snapshot *stale = vw_publish(s, inputs, 4, 64);
    CHECK(gb_view_snapshot_topology(stale) == gb_view_snapshot_topology(replacement));
    uint32_t changes;
    const uint32_t *changed = gb_view_snapshot_changes(stale, &changes);
    CHECK(changes == 1 && changed[0] == items);

    uint64_t nested_identity;
    node = vw_nested_text(stale, UINT64_MAX, 8, &nested_identity);
    vw_binding(stale, node, "201");
    const uint64_t inner_added[] = {2, 3, 8, 55};
    gb_model_release(inputs[inner].model);
    inputs[inner].model = vw_model(inner_added, 4, 12, 900);
    struct gb_view_snapshot *nested = vw_publish(s, inputs, 4, 1);
    vw_invariants(nested);
    node = vw_nested_text(nested, UINT64_MAX, 8, &ignored);
    CHECK(ignored == nested_identity);
    vw_binding(nested, node, "902");
    gb_model_release(inputs[inner].model);
    inputs[inner].model = vw_model(inner_added, 4, 123, 1000);
    struct gb_view_snapshot *nested_reset = vw_publish(s, inputs, 4, 1);
    node = vw_nested_text(nested_reset, UINT64_MAX, 8, &ignored);
    CHECK(ignored != nested_identity);
    vw_binding(nested_reset, node, "1002");
    vw_row_text(nested_reset, "items", UINT64_MAX, &ignored);
    CHECK(ignored == replaced_identity);

    inputs[items].owner = 0;
    CHECK(gb_view_state_begin(s, inputs, 4) == -EINVAL);
    inputs[items].owner = 78;
    CHECK(gb_view_state_begin(s, inputs, 4) == -EINVAL);
    for (unsigned i = 0; i < 4; ++i)
        inputs[i].owner = 78;
    struct gb_view_snapshot *native_reset = vw_publish(s, inputs, 4, 1);
    vw_row_text(native_reset, "items", UINT64_MAX, &ignored);
    CHECK(ignored != replaced_identity && gb_view_snapshot_source_owner(native_reset, items) == 78);
    replaced_identity = ignored;
    vw_invariants(native_reset);

    struct gb_view_input saved = inputs[items];
    inputs[items] = (struct gb_view_input){};
    CHECK(gb_view_state_begin(s, inputs, 4) == 0 && gb_view_state_begin(s, inputs, 4) == -EBUSY);
    CHECK(gb_view_state_progress(s, 3) == 0);
    gb_view_state_cancel(s);
    inputs[items] = saved;
    CHECK(gb_view_state_begin(s, inputs, 4) == 1);
    struct gb_view_snapshot *held = gb_view_state_snapshot(s);
    vw_row_text(held, "items", UINT64_MAX, &ignored);
    CHECK(ignored == replaced_identity);

    gb_view_state_destroy(&s);
    gb_view_program_release(p);
    gb_declarations_destroy(&d);
    for (unsigned i = 0; i < 4; ++i)
        gb_model_release(inputs[i].model);
    vw_invariants(first);
    vw_binding(first, vw_row_text(first, "items", UINT64_MAX, &ignored), "102");
    struct gb_view_snapshot *peer_current = gb_view_state_snapshot(peer);
    CHECK(peer_current == peer_frame && gb_view_snapshot_source_owner(peer_current, items) == 77);
    vw_binding(peer_current, vw_row_text(peer_current, "items", UINT64_MAX, &ignored), "102");
    gb_view_snapshot_release(peer_current);
    gb_view_state_destroy(&peer);
    vw_invariants(peer_frame);
    gb_view_snapshot_release(peer_frame);
    gb_view_snapshot_release(held);
    gb_view_snapshot_release(native_reset);
    gb_view_snapshot_release(nested_reset);
    gb_view_snapshot_release(nested);
    gb_view_snapshot_release(stale);
    gb_view_snapshot_release(replacement);
    gb_view_snapshot_release(returned);
    gb_view_snapshot_release(removed);
    gb_view_snapshot_release(added);
    gb_view_snapshot_release(irrelevant);
    gb_view_snapshot_release(values);
    gb_view_snapshot_release(first);

    /* deep */
    {
        char *source = nullptr;
        size_t length;
        FILE *f = open_memstream(&source, &length);
        CHECK(f != nullptr);
        fputs("schema 1\n"
              "view main layout=row {\n",
              f);
        for (unsigned i = 0; i < 20000; ++i)
            fputs("column {", f);
        fputs("use alias0", f);
        for (unsigned i = 0; i < 20000; ++i)
            fputs("}", f);
        fputs("}\n", f);
        for (unsigned i = 0; i < 20000; ++i)
            fprintf(f, "view \"alias%u\" use=\"alias%u\"\n", i, i + 1);
        fputs("view alias20000 type=text text=deep\n"
              "output view=main\n",
              f);
        CHECK(fclose(f) == 0);
        struct gb_declarations *dd = style_compile(source);
        free(source);
        struct gb_view_program *dp;
        CHECK(gb_view_program_create(&dp, dd, 1 << 25, nullptr) == 0);
        gb_epoch_init(&epochs, 1);
        struct gb_view_state *ds;
        CHECK(gb_view_state_create(&ds, dp, vw_view_id(dd, "main"), &epochs, 1 << 26) == 0);
        struct gb_view_snapshot *snapshot = vw_publish(ds, nullptr, 0, 1);
        CHECK(gb_view_topology_count(gb_view_snapshot_topology(snapshot)) == 40003);
        vw_invariants(snapshot);
        gb_view_state_destroy(&ds);
        gb_view_program_release(dp);
        gb_declarations_destroy(&dd);
        vw_invariants(snapshot);
        gb_view_snapshot_release(snapshot);
    }
    /* pressure */
    {
        struct gb_declarations *pd = style_compile("schema 1\n"
                                                   "provider p module=p\n"
                                                   "view main type=repeat {\n"
                                                   "    source provider=p table=items\n"
                                                   "    text x\n"
                                                   "}\n"
                                                   "output view=main\n");
        struct gb_view_program *pp;
        CHECK(gb_view_program_create(&pp, pd, 1 << 20, nullptr) == 0);
        gb_epoch_init(&epochs, 1);
        struct gb_view_state *ps;
        CHECK(gb_view_state_create(&ps, pp, 0, &epochs, 1 << 15) == 0);
        struct gb_view_input input = {};
        struct gb_view_snapshot *empty = vw_publish(ps, &input, 1, 1);
        uint64_t ids[4000];
        for (unsigned i = 0; i < 4000; ++i)
            ids[i] = i;
        input.model = vw_model(ids, 4000, 1, 0);
        input.owner = 77;
        CHECK(gb_view_state_begin(ps, &input, 1) == 0);
        int r;
        do {
            r = gb_view_state_progress(ps, 1);
        } while (!r);
        CHECK(r == -ENOSPC && gb_view_state_error(ps).error == -ENOSPC && !gb_view_state_busy(ps));
        struct gb_view_snapshot *pheld = gb_view_state_snapshot(ps);
        CHECK(pheld == empty);
        gb_view_snapshot_release(pheld);
        gb_model_release(input.model);
        input.model = vw_model(ids, 1, 1, 9);
        input.owner = 77;
        struct gb_view_snapshot *small = vw_publish(ps, &input, 1, 1);
        vw_invariants(small);
        CHECK(gb_view_topology_count(gb_view_snapshot_topology(small)) == 2);
        gb_view_state_destroy(&ps);
        gb_view_snapshot_release(small);
        gb_view_snapshot_release(empty);
        gb_model_release(input.model);

        struct gb_epoch_allocator last;
        gb_epoch_init(&last, UINT64_MAX - 3);
        CHECK(gb_view_state_create(&ps, pp, 0, &last, 1 << 20) == 0);
        input = (struct gb_view_input){};
        empty = vw_publish(ps, &input, 1, 1);
        input.model = vw_model(ids, 1, 1, 9);
        input.owner = 77;
        small = vw_publish(ps, &input, 1, 1);
        CHECK(gb_view_topology_nodes(gb_view_snapshot_topology(small))[1].identity == UINT64_MAX);
        input.stale = true;
        CHECK(gb_view_state_begin(ps, &input, 1) == -EOVERFLOW);
        pheld = gb_view_state_snapshot(ps);
        CHECK(pheld == small);
        gb_view_snapshot_release(pheld);
        gb_view_state_destroy(&ps);
        gb_view_snapshot_release(small);
        gb_view_snapshot_release(empty);
        gb_model_release(input.model);
        gb_view_program_release(pp);
        gb_declarations_destroy(&pd);
    }
    /* conditional_when */
    {
        const char wsrc[] =
            "schema 1\n"
            "provider p module=p.wasm\n"
            "view main layout=scroll {\n"
            "    repeat {\n"
            "        source provider=p table=rows\n"
            "        column {\n"
            "            row when=is_sep { text \"---\" }\n"
            "            row when=interactive {\n"
            "                actions {\n"
            "                    click provider=p action=act {\n"
            "                        source provider=p table=rows row=current\n"
            "                        args { id @cell=label }\n"
            "                    }\n"
            "                }\n"
            "                text \"*\" { when field=icons { source provider=p table=hdr row=0 } "
            "}\n"
            "                text format=\"{label}\" { source provider=p table=rows row=current }\n"
            "                text plain { when field=icons negate=#true { source provider=p "
            "table=hdr row=0 } }\n"
            "            }\n"
            "            row when=disabled { text format=\"{label}\" { source provider=p "
            "table=rows row=current } }\n"
            "        }\n"
            "    }\n"
            "}\n"
            "output view=main\n";
        struct gb_declarations *wd = style_compile(wsrc);
        struct gb_view_program *wp = nullptr;
        CHECK(gb_view_program_create(&wp, wd, 1 << 20, nullptr) == 0);
        uint32_t nsrc = gb_view_program_sources(wp);
        uint32_t s_rows = vw_source_slot(wp, "rows"), s_hdr = vw_source_slot(wp, "hdr");
        struct gb_view_source_info hi;
        CHECK(gb_view_program_source(wp, s_hdr, &hi) == 0 && hi.repeated == true);

        gb_epoch_init(&epochs, 1);
        struct gb_view_state *ws = nullptr;
        CHECK(gb_view_state_create(&ws, wp, vw_view_id(wd, "main"), &epochs, 1 << 22) == 0);
        struct gb_view_input in[4] = {};
        CHECK(nsrc <= 4);
        for (uint32_t i = 0; i < nsrc; ++i)
            in[i].owner = 77;
        const struct vw_when_row_spec r1[] = {
            {10, false, true, false, "Open"},
            {20, true, false, false, ""},
            {30, false, false, true, "Muted"},
        };
        in[s_rows].model = vw_when_rows_model(r1, 3, 1);
        in[s_hdr].model = vw_when_hdr_model(false, 1);
        struct gb_view_snapshot *s1 = vw_publish(ws, in, nsrc, 1);
        vw_invariants(s1);
        const struct gb_view_topology *t1 = gb_view_snapshot_topology(s1);
        CHECK(gb_view_topology_repeats_source(t1, s_hdr) == true &&
              gb_view_topology_count(t1) == 12);
        const struct gb_view_node *n1 = gb_view_topology_nodes(t1);
        uint64_t row10_col_id = n1[2].identity, row10_lbl_id = n1[4].identity,
                 row30_col_id = n1[9].identity;

        const struct vw_when_row_spec r2[] = {
            {10, false, true, false, "Open Discord"},
            {20, true, false, false, ""},
            {30, false, false, true, "Muted"},
        };
        gb_model_release(in[s_rows].model);
        in[s_rows].model = vw_when_rows_model(r2, 3, 2);
        struct gb_view_snapshot *s2 = vw_publish(ws, in, nsrc, 1);
        CHECK(gb_view_snapshot_topology(s2) == t1);

        gb_model_release(in[s_hdr].model);
        in[s_hdr].model = vw_when_hdr_model(true, 2);
        struct gb_view_snapshot *s3 = vw_publish(ws, in, nsrc, 1);
        vw_invariants(s3);
        const struct gb_view_topology *t3 = gb_view_snapshot_topology(s3);
        CHECK(t3 != t1 && gb_view_topology_count(t3) == 12);
        const struct gb_view_node *n3 = gb_view_topology_nodes(t3);
        CHECK(n3[2].identity == row10_col_id && n3[5].identity == row10_lbl_id &&
              n3[9].identity == row30_col_id);

        const struct vw_when_row_spec r4[] = {
            {10, false, false, true, "Open Discord"},
            {20, true, false, false, ""},
            {30, false, false, true, "Muted"},
        };
        gb_model_release(in[s_rows].model);
        in[s_rows].model = vw_when_rows_model(r4, 3, 3);
        struct gb_view_snapshot *s4 = vw_publish(ws, in, nsrc, 1);
        vw_invariants(s4);
        const struct gb_view_topology *t4 = gb_view_snapshot_topology(s4);
        CHECK(gb_view_topology_count(t4) == 11);
        const struct gb_view_node *n4 = gb_view_topology_nodes(t4);
        CHECK(n4[2].identity == row10_col_id && n4[8].identity == row30_col_id);
        uint64_t owner = 0;
        uint32_t act = 0;
        CHECK(gb_view_snapshot_match_action(s4, 4, GB_TRIGGER_CLICK, 272, &owner, &act) == 0);

        gb_view_snapshot_release(s4);
        gb_view_snapshot_release(s3);
        gb_view_snapshot_release(s2);
        gb_view_snapshot_release(s1);
        gb_view_state_destroy(&ws);
        gb_view_program_release(wp);
        gb_declarations_destroy(&wd);

        const char rsrc[] = "schema 1\n"
                            "provider p module=p.wasm\n"
                            "view main layout=column {\n"
                            "    repeat {\n"
                            "        source provider=p table=rows\n"
                            "        text format=\"{label}\" {\n"
                            "            when field=is_sep negate=#true\n"
                            "            source provider=p table=rows row=current\n"
                            "        }\n"
                            "    }\n"
                            "}\n"
                            "output view=main\n";
        struct gb_declarations *rd = style_compile(rsrc);
        struct gb_view_program *rp = nullptr;
        CHECK(gb_view_program_create(&rp, rd, 1 << 20, nullptr) == 0 &&
              gb_view_program_sources(rp) == 1);
        struct gb_view_state *rs = nullptr;
        CHECK(gb_view_state_create(&rs, rp, vw_view_id(rd, "main"), &epochs, 1 << 22) == 0);
        struct gb_view_input rin[1] = {{.model = vw_when_rows_model(r1, 3, 1), .owner = 77}};
        struct gb_view_snapshot *rs1 = vw_publish(rs, rin, 1, 1);
        vw_invariants(rs1);
        const struct gb_view_topology *rt1 = gb_view_snapshot_topology(rs1);
        CHECK(gb_view_topology_count(rt1) == 4);
        uint64_t r10_id = gb_view_topology_nodes(rt1)[2].identity,
                 r30_id = gb_view_topology_nodes(rt1)[3].identity;
        const struct vw_when_row_spec r5[] = {
            {10, false, true, false, "Open"},
            {20, false, true, false, "Unsep"},
            {30, false, false, true, "Muted"},
        };
        gb_model_release(rin[0].model);
        rin[0].model = vw_when_rows_model(r5, 3, 2);
        struct gb_view_snapshot *rs2 = vw_publish(rs, rin, 1, 1);
        vw_invariants(rs2);
        const struct gb_view_topology *rt2 = gb_view_snapshot_topology(rs2);
        CHECK(gb_view_topology_count(rt2) == 5 &&
              gb_view_topology_nodes(rt2)[2].identity == r10_id &&
              gb_view_topology_nodes(rt2)[4].identity == r30_id);
        gb_view_snapshot_release(rs2);
        gb_view_snapshot_release(rs1);
        gb_model_release(rin[0].model);
        gb_view_state_destroy(&rs);
        gb_view_program_release(rp);
        gb_declarations_destroy(&rd);
        gb_model_release(in[s_rows].model);
        gb_model_release(in[s_hdr].model);
    }
}

enum pa_workload { PA_FIXED, PA_SPARSE, PA_CHURN };
static bool pa_extra(enum pa_workload w, unsigned turn, unsigned i, unsigned rows)
{
    if (w == PA_SPARSE)
        return (turn & 1) && i == rows / 4;
    return w == PA_CHURN && (i + turn) % 3 == 0;
}
static uint64_t pa_row_id(unsigned i)
{
    return (UINT64_C(1) << 60) + (uint64_t)i * 2 + 1;
}
static struct gb_model *pa_sample(enum pa_workload w, unsigned turn, unsigned rows)
{
    uint32_t n = rows;
    for (unsigned i = 0; i < rows; ++i)
        n += pa_extra(w, turn, i, rows);
    const struct gb_column_spec c = {GB_BYTES_LITERAL("v"), {}, GB_VALUE_U64, false};
    uint32_t size;
    CHECK(!gb_model_size(&c, 1, n, 0, &size));
    uint8_t *data = malloc(size);
    CHECK(data != nullptr);
    struct gb_write_column column;
    struct gb_model_writer writer;
    CHECK(!gb_model_write_begin(&writer, data, size, &c, &column, 1, n, 0, turn + 1, 100));
    uint32_t at = 0;
    for (unsigned i = 0; i < rows; ++i) {
        if (pa_extra(w, turn, i, rows)) {
            CHECK(!gb_model_write_id(&writer, at, pa_row_id(i) - 1) &&
                  !gb_model_write_u64(&writer, at, 0, (uint64_t)i + turn));
            ++at;
        }
        CHECK(!gb_model_write_id(&writer, at, pa_row_id(i)) &&
              !gb_model_write_u64(&writer, at, 0, (uint64_t)i + turn));
        ++at;
    }
    struct gb_model *m = nullptr;
    struct gb_model_error err;
    CHECK(at == n && !gb_model_prepare(&m, data, size, &err));
    free_sized(data, size);
    return m;
}
static void pa_verify_descending_runs(const struct gb_declarations *d,
                                      struct gb_view_program *program,
                                      struct gb_epoch_allocator *epochs)
{
    struct gb_view_state *state = nullptr;
    CHECK(!gb_view_state_create(&state, program, gb_declarations_output(d, 0)->view, epochs,
                                1u << 26));
    const struct gb_column_spec c = {GB_BYTES_LITERAL("v"), {}, GB_VALUE_U64, false};
    for (unsigned step = 1; step <= 40; ++step) {
        uint32_t size;
        CHECK(!gb_model_size(&c, 1, step, 0, &size));
        uint8_t *data = malloc(size);
        CHECK(data != nullptr);
        struct gb_write_column column;
        struct gb_model_writer writer;
        CHECK(!gb_model_write_begin(&writer, data, size, &c, &column, 1, step, 0, step, 100));
        for (unsigned k = 0; k < step; ++k) {
            uint64_t id = (UINT64_C(1) << 59) + (uint64_t)(40 - step + k) * 2 + 1;
            CHECK(!gb_model_write_id(&writer, k, id) && !gb_model_write_u64(&writer, k, 0, k));
        }
        struct gb_model *m = nullptr;
        struct gb_model_error err;
        CHECK(!gb_model_prepare(&m, data, size, &err));
        free_sized(data, size);
        struct gb_view_input in = {m, 91, false};
        int r = gb_view_state_begin(state, &in, 1);
        CHECK(!r);
        while (!(r = gb_view_state_progress(state, 64))) {
        }
        CHECK(r == 1);
        struct gb_view_snapshot *s = gb_view_state_snapshot(state);
        const struct gb_view_topology *t = gb_view_snapshot_topology(s);
        const struct gb_view_node *nodes = gb_view_topology_nodes(t);
        for (uint64_t j = 0; j < gb_view_topology_count(t); ++j) {
            const struct gb_decl_node *def =
                gb_declarations_node(d, gb_view_node_definition(&nodes[j]));
            uint64_t hint = UINT64_MAX;
            if (def->flags & GB_NODE_POPUP_OWNER)
                CHECK(!gb_view_snapshot_popup_node(s, nodes[j].identity, &hint) && hint == j);
            else
                CHECK(gb_view_snapshot_popup_node(s, nodes[j].identity, &hint) == -ESTALE);
        }
        uint64_t missing = UINT64_MAX;
        CHECK(gb_view_snapshot_popup_node(s, UINT64_MAX - 1, &missing) == -ESTALE);
        gb_view_snapshot_release(s);
        gb_model_release(m);
    }
    gb_view_state_destroy(&state);
}
static void test_popup_anchors(void)
{
    static const char pa_src[] =
        "schema 1\n"
        "provider p module=bundle:fixture.wasm\n"
        "view list type=repeat {\n"
        "    source provider=p table=rows\n"
        "    row {\n"
        "        text Label\n"
        "        text Open { actions { press:272 popup=detail row=current { size 250 100 } } }\n"
        "    }\n"
        "}\n"
        "view detail type=text {\n"
        "    source provider=p table=rows row=current\n"
        "    parts { - column=v }\n"
        "}\n"
        "output view=list\n";
    struct gb_declarations *d = style_compile(pa_src);
    struct gb_view_program *program = nullptr;
    struct gb_epoch_allocator epochs;
    gb_epoch_init(&epochs, 1);
    CHECK(!gb_view_program_create(&program, d, 1u << 24, nullptr) &&
          gb_view_program_sources(program) == 1);

    enum { ROWS = 64, TURNS = 16, OPEN = 8 };
    const enum pa_workload shapes[] = {PA_FIXED, PA_SPARSE, PA_CHURN};
    for (unsigned si = 0; si < 3; ++si) {
        enum pa_workload shape = shapes[si];
        struct gb_view_state *state = nullptr;
        CHECK(!gb_view_state_create(&state, program, gb_declarations_output(d, 0)->view, &epochs,
                                    1u << 24));
        struct {
            uint64_t id, ordinal, row;
        } anchors[OPEN] = {};
        for (unsigned j = 0; j < OPEN; ++j)
            anchors[j].row = pa_row_id((unsigned)(((uint64_t)(2 * j + 1) * ROWS) / (2 * OPEN)));
        struct gb_view_snapshot *old = nullptr;
        uint32_t action = 0;
        uint64_t prior_extra = 0, prior_row = 0;
        for (unsigned i = 0; i < TURNS; ++i) {
            struct gb_model *m = pa_sample(shape, i, ROWS);
            struct gb_view_input in = {m, 77, false};
            int r = gb_view_state_begin(state, &in, 1);
            CHECK(!r);
            while (!(r = gb_view_state_progress(state, 64))) {
            }
            CHECK(r == 1);
            struct gb_view_snapshot *s = gb_view_state_snapshot(state);
            const struct gb_view_topology *t = gb_view_snapshot_topology(s);
            const struct gb_view_node *nodes = gb_view_topology_nodes(t);
            unsigned found = 0;
            if (prior_extra && shape == PA_CHURN) {
                uint32_t ordinal;
                if (gb_model_find_row(m, prior_row, &ordinal) == -ENOENT) {
                    uint64_t stale = 0;
                    CHECK(gb_view_snapshot_popup_node(s, prior_extra, &stale) == -ESTALE);
                }
            }
            prior_extra = 0;
            for (uint64_t j = 0; j < gb_view_topology_count(t); ++j) {
                const struct gb_decl_node *def =
                    gb_declarations_node(d, gb_view_node_definition(&nodes[j]));
                if (!(def->flags & GB_NODE_POPUP_OWNER)) {
                    uint64_t hint = j;
                    CHECK(gb_view_snapshot_popup_node(s, nodes[j].identity, &hint) == -ESTALE);
                    continue;
                }
                action = gb_declarations_action_group(d, def->actions)->first;
                struct gb_view_row row;
                CHECK(!gb_view_snapshot_popup_row(s, j, action, &row) && row.owner == 77);
                uint64_t hint = UINT64_MAX;
                CHECK(!gb_view_snapshot_popup_node(s, nodes[j].identity, &hint) && hint == j);
                if (!(row.id & 1)) {
                    prior_row = row.id;
                    prior_extra = nodes[j].identity;
                }
                if (found < OPEN && row.id == anchors[found].row) {
                    if (!i) {
                        anchors[found].id = nodes[j].identity;
                        anchors[found].ordinal = j;
                    } else
                        CHECK(anchors[found].id == nodes[j].identity);
                    ++found;
                }
            }
            CHECK(found == OPEN);
            for (unsigned j = 0; j < OPEN; ++j) {
                CHECK(!gb_view_snapshot_popup_node(s, anchors[j].id, &anchors[j].ordinal));
                struct gb_view_row row;
                CHECK(!gb_view_snapshot_popup_row(s, anchors[j].ordinal, action, &row) &&
                      row.id == anchors[j].row && row.owner == 77);
            }
            gb_model_release(m);
            gb_view_snapshot_release(old);
            old = s;
        }
        gb_view_snapshot_release(old);
        gb_view_state_destroy(&state);
    }
    pa_verify_descending_runs(d, program, &epochs);
    gb_view_program_release(program);
    gb_declarations_destroy(&d);
}

/* ---- 13. view_action_test ------------------------------------------------ */
static struct gb_model *va_model(uint64_t first, uint64_t last, uint64_t base)
{
    struct gb_column_spec column = {GB_BYTES_LITERAL("id"), {}, GB_VALUE_U64, false};
    uint8_t bytes[256];
    uint32_t size;
    CHECK(gb_model_size(&column, 1, 2, 0, &size) == 0 && size <= sizeof(bytes));
    struct gb_write_column field;
    struct gb_model_writer writer;
    CHECK(gb_model_write_begin(&writer, bytes, size, &column, &field, 1, 2, 0, base, 1) == 0 &&
          gb_model_write_id(&writer, 0, first) == 0 && gb_model_write_id(&writer, 1, last) == 0 &&
          gb_model_write_u64(&writer, 0, 0, base) == 0 &&
          gb_model_write_u64(&writer, 1, 0, base + 1) == 0);
    struct gb_model *m = nullptr;
    struct gb_model_error error;
    CHECK(gb_model_prepare(&m, bytes, size, &error) == 0);
    return m;
}
static bool va_name_is(struct gb_bytes name, const char *text)
{
    return name.length == strlen(text) && !memcmp(name.data, text, name.length);
}
static void va_routing_samples(struct gb_view_snapshot *s, uint64_t stride)
{
    const struct gb_view_topology *t = gb_view_snapshot_topology(s);
    const struct gb_view_node *nodes = gb_view_topology_nodes(t);
    const struct gb_declarations *d = gb_view_program_declarations(gb_view_snapshot_program(s));
    const uint32_t codes[] = {0, 1, 272, 273, 65535, UINT32_MAX};
    for (uint64_t node = 0; node < gb_view_topology_count(t); node += stride)
        for (unsigned trigger = 0; trigger <= GB_TRIGGER_MOTION; ++trigger)
            for (unsigned code = 0; code < sizeof(codes) / sizeof(*codes); ++code) {
                uint64_t owner = UINT64_MAX;
                uint32_t action = UINT32_MAX;
                for (uint64_t at = node;;) {
                    const struct gb_decl_node *n =
                        gb_declarations_node(d, gb_view_node_definition(&nodes[at]));
                    const struct gb_decl_action_group *g =
                        gb_declarations_action_group(d, n->actions);
                    if (g) {
                        for (uint32_t i = g->first; i < g->first + g->count; ++i) {
                            const struct gb_decl_action *a = gb_declarations_action(d, i);
                            if (a->trigger == trigger &&
                                (a->code == codes[code] || a->code == UINT32_MAX)) {
                                owner = at;
                                action = i;
                                if (a->code == codes[code])
                                    break;
                            }
                        }
                    }
                    if (owner != UINT64_MAX || !nodes[at].parent_distance)
                        break;
                    at -= nodes[at].parent_distance;
                }
                uint64_t actual_owner = UINT64_MAX;
                uint32_t actual_action = UINT32_MAX;
                CHECK(gb_view_snapshot_match_action(s, node, (enum gb_action_trigger)trigger,
                                                    codes[code], &actual_owner,
                                                    &actual_action) == (owner != UINT64_MAX) &&
                      actual_owner == owner && actual_action == action);
            }
}
static void va_row_contexts(struct gb_view_snapshot *s)
{
    const struct gb_view_topology *t = gb_view_snapshot_topology(s);
    const struct gb_view_node *nodes = gb_view_topology_nodes(t);
    const struct gb_declarations *d = gb_view_program_declarations(gb_view_snapshot_program(s));
    unsigned contextual = 0;
    for (uint64_t node = 0; node < gb_view_topology_count(t); ++node) {
        const struct gb_decl_node *n =
            gb_declarations_node(d, gb_view_node_definition(&nodes[node]));
        const struct gb_decl_action_group *g = gb_declarations_action_group(d, n->actions);
        if (!g)
            continue;
        for (uint32_t action = g->first; action < g->first + g->count; ++action) {
            struct gb_decl_action_program program;
            uint32_t target;
            const uint32_t *slots;
            uint64_t row;
            CHECK(gb_view_snapshot_action(s, node, action, &program, &target, &slots, &row) == 0);
            struct gb_view_source_info info;
            CHECK(gb_view_program_source(gb_view_snapshot_program(s), target, &info) == 0 &&
                  !info.model && info.provider == gb_declarations_action(d, action)->provider);
            if (program.bindings.requires_row) {
                uint32_t origin;
                uint64_t expected;
                CHECK(gb_view_snapshot_row(s, node, &origin, &expected) == 0 && row == expected);
                struct gb_binding_source source;
                CHECK(program.bindings.source_count == 1 &&
                      gb_view_snapshot_action_sources(s, node, action, &source, 1) == 0 &&
                      source.current_row_known &&
                      gb_model_row_id(source.model, source.current_row) == expected);
                ++contextual;
            }
        }
    }
    CHECK(contextual == 8);
}
static void test_view_action(void)
{
    static const char decl_src[] =
        "schema 1\n"
        "provider p module=bundle:mpd.wasm\n"
        "provider q module=bundle:cpu.wasm\n"
        "view main layout=row {\n"
        "    actions {\n"
        "        press:any provider=p action=root-any\n"
        "        press:272 provider=p action=root-left\n"
        "        click provider=p action=root-click\n"
        "    }\n"
        "    column {\n"
        "        actions { press:any provider=p action=inner-any }\n"
        "        text leaf {\n"
        "            actions {\n"
        "                press:272 provider=q action=leaf-left {\n"
        "                    source provider=p table=values row=7\n"
        "                    args { n @cell=id }\n"
        "                }\n"
        "            }\n"
        "        }\n"
        "        text inert\n"
        "    }\n"
        "    text sibling\n"
        "    repeat {\n"
        "        source provider=p table=outer\n"
        "        row {\n"
        "            actions {\n"
        "                click provider=p action=outer-row {\n"
        "                    source provider=p table=outer row=current\n"
        "                    args { id @cell=id }\n"
        "                }\n"
        "            }\n"
        "            repeat {\n"
        "                source provider=p table=inner\n"
        "                actions {\n"
        "                    release:any provider=p action=inner-container {\n"
        "                        source provider=p table=outer row=current\n"
        "                        args { id @cell=id }\n"
        "                    }\n"
        "                }\n"
        "                use item\n"
        "            }\n"
        "        }\n"
        "    }\n"
        "    text tail\n"
        "}\n"
        "view item type=text text=item {\n"
        "    actions {\n"
        "        click provider=p action=inner-row {\n"
        "            source provider=p table=inner row=current\n"
        "            args { id @cell=id }\n"
        "        }\n"
        "    }\n"
        "}\n"
        "output view=main\n";
    struct gb_declarations *d = style_compile(decl_src);
    struct gb_view_program *p = nullptr;
    CHECK(gb_view_program_create(&p, d, 1 << 25, nullptr) == 0);
    uint32_t count = gb_view_program_sources(p);
    CHECK(count == 5);
    struct gb_view_input *inputs = calloc(count, sizeof(*inputs));
    CHECK(inputs != nullptr);
    struct gb_model *outer = va_model(7, UINT64_MAX, 1000), *inner = va_model(20, 30, 2000),
                    *values = va_model(7, 8, 3000);
    uint32_t outer_slot = 0, inner_slot = 0, identity = 0;
    for (uint32_t i = 0; i < count; ++i) {
        struct gb_view_source_info info;
        CHECK(gb_view_program_source(p, i, &info) == 0);
        inputs[i].owner = info.provider ? 200 : 100;
        if (!info.model) {
            if (!info.provider)
                identity = i;
            continue;
        }
        if (va_name_is(info.name, "outer"))
            outer_slot = i;
        else if (va_name_is(info.name, "inner"))
            inner_slot = i;
        else
            CHECK(va_name_is(info.name, "values"));
    }
    struct gb_epoch_allocator epochs;
    gb_epoch_init(&epochs, 1);
    struct gb_view_state *state = nullptr;
    CHECK(gb_view_state_create(&state, p, vw_view_id(d, "main"), &epochs, 1 << 25) == 0);
    struct gb_view_snapshot *empty = vw_publish(state, inputs, count, 1);
    const struct gb_view_topology *empty_tree = gb_view_snapshot_topology(empty);
    CHECK(gb_view_topology_has_actions(empty_tree) &&
          gb_view_topology_action_source(empty_tree, identity) &&
          gb_view_topology_repeats_source(empty_tree, outer_slot) &&
          !gb_view_topology_action_source(empty_tree, inner_slot) &&
          !gb_view_topology_repeats_source(empty_tree, inner_slot));
    va_routing_samples(empty, 1);
    for (uint32_t i = 0; i < count; ++i) {
        struct gb_view_source_info info;
        CHECK(gb_view_program_source(p, i, &info) == 0);
        if (info.model)
            inputs[i].model = i == outer_slot ? outer : i == inner_slot ? inner : values;
    }
    struct gb_view_snapshot *full = vw_publish(state, inputs, count, 1);
    va_routing_samples(full, 1);
    va_row_contexts(full);
    struct gb_model *updated = va_model(7, UINT64_MAX, 9000);
    inputs[outer_slot].model = updated;
    struct gb_view_snapshot *next = vw_publish(state, inputs, count, 1);
    CHECK(gb_view_snapshot_topology(next) == gb_view_snapshot_topology(full));
    va_routing_samples(next, 1);
    va_row_contexts(next);
    inputs[identity].model = outer;
    CHECK(gb_view_state_begin(state, inputs, count) == -EINVAL);
    inputs[identity].model = nullptr;
    for (uint32_t i = 0; i < count; ++i) {
        struct gb_view_source_info info;
        CHECK(gb_view_program_source(p, i, &info) == 0);
        if (!info.provider)
            inputs[i].owner = 101;
    }
    struct gb_view_snapshot *replaced = vw_publish(state, inputs, count, 1);
    CHECK(gb_view_snapshot_source_owner(full, identity) == 100 &&
          gb_view_snapshot_source_owner(replaced, identity) == 101);
    va_routing_samples(replaced, 1);
    va_row_contexts(replaced);
    gb_view_state_destroy(&state);
    gb_view_program_release(p);
    gb_declarations_destroy(&d);
    gb_model_release(outer);
    gb_model_release(inner);
    gb_model_release(values);
    gb_model_release(updated);
    free(inputs);
    va_routing_samples(full, 1);
    gb_view_snapshot_release(empty);
    gb_view_snapshot_release(full);
    gb_view_snapshot_release(next);
    gb_view_snapshot_release(replaced);

    /* deep_routes */
    {
        char *source = nullptr;
        size_t length;
        FILE *f = open_memstream(&source, &length);
        CHECK(f != nullptr);
        fputs("schema 1\n"
              "provider p module=p\n"
              "view main layout=row { actions { click provider=p action=root }\n",
              f);
        enum { DEPTH = 4096 };
        for (unsigned i = 0; i < DEPTH; ++i)
            fprintf(f,
                    "column { actions { press:any provider=p action=press; click:%u provider=p "
                    "action=local }\n",
                    272 + i % 16);
        fputs("text deep", f);
        for (unsigned i = 0; i < DEPTH; ++i)
            fputs("; text sibling }", f);
        fputs("; text tail }\n"
              "output view=main\n",
              f);
        CHECK(!fclose(f) && length < UINT32_MAX);
        struct gb_declarations *dd = style_compile(source);
        free(source);
        struct gb_view_program *dp;
        CHECK(!gb_view_program_create(&dp, dd, 1 << 27, nullptr) &&
              gb_view_program_sources(dp) == 1);
        gb_epoch_init(&epochs, 1);
        struct gb_view_state *ds;
        CHECK(!gb_view_state_create(&ds, dp, 0, &epochs, 1 << 27));
        struct gb_view_input input = {nullptr, 100, false};
        struct gb_view_snapshot *s = vw_publish(ds, &input, 1, 1);
        CHECK(gb_view_topology_count(gb_view_snapshot_topology(s)) == DEPTH * 2 + 3);
        va_routing_samples(s, 127);
        uint64_t owner;
        uint32_t selected;
        for (uint64_t i = 0; i < DEPTH; ++i)
            CHECK(gb_view_snapshot_match_action(s, DEPTH + 2 + i, GB_TRIGGER_PRESS, 272, &owner,
                                                &selected) == 1 &&
                  owner == DEPTH - i);
        CHECK(gb_view_snapshot_match_action(s, DEPTH * 2 + 2, GB_TRIGGER_CLICK, 272, &owner,
                                            &selected) == 1 &&
              !owner);
        struct gb_decl_action_program plan;
        uint32_t target;
        const uint32_t *slots;
        uint64_t row;
        CHECK(gb_view_snapshot_action(s, DEPTH, selected, &plan, &target, &slots, &row) == -EINVAL);
        gb_view_state_destroy(&ds);
        gb_view_program_release(dp);
        gb_declarations_destroy(&dd);
        va_routing_samples(s, 257);
        gb_view_snapshot_release(s);
    }
}

/* ---- 14. presentation_test ----------------------------------------------- */
static struct gb_model *pr_model(const uint64_t *values, uint32_t count, bool fixed)
{
    struct gb_column_spec column = {GB_BYTES_LITERAL("value"), {}, GB_VALUE_U64, false};
    uint32_t length;
    CHECK(gb_model_size(&column, 1, count, 0, &length) == 0);
    uint8_t *bytes = malloc(length);
    CHECK(bytes != nullptr);
    struct gb_model_writer writer;
    struct gb_write_column field;
    CHECK(gb_model_write_begin(&writer, bytes, length, &column, &field, 1, count, 0, 1,
                               fixed ? 2 : 1) == 0);
    for (uint32_t i = 0; i < count; ++i)
        CHECK(gb_model_write_id(&writer, i, fixed ? 0 : i + 1) == 0 &&
              gb_model_write_u64(&writer, i, 0, values[i]) == 0);
    struct gb_model *result;
    struct gb_model_error error;
    CHECK(gb_model_prepare(&result, bytes, length, &error) == 0);
    free_sized(bytes, length);
    return result;
}
static struct gb_view_snapshot *pr_view(struct gb_view_state *state, struct gb_model *rows,
                                        struct gb_model *other, uint32_t row_slot)
{
    struct gb_view_input inputs[2] = {{.owner = 77}, {.owner = 77}};
    inputs[row_slot].model = rows;
    inputs[1 - row_slot].model = other;
    int r = gb_view_state_begin(state, inputs, 2);
    CHECK(r >= 0);
    if (!r)
        do {
            r = gb_view_state_progress(state, 17);
        } while (!r);
    CHECK(r == 1);
    return gb_view_state_snapshot(state);
}
static int pr_update(struct gb_presentation_state *state, struct gb_view_snapshot *snapshot)
{
    struct gb_presentation_snapshot *old = gb_presentation_capture(state);
    int r = gb_presentation_begin(state, snapshot);
    CHECK(r >= 0);
    while (!r) {
        struct gb_presentation_snapshot *current = gb_presentation_capture(state);
        CHECK(current == old);
        gb_presentation_snapshot_release(current);
        r = gb_presentation_progress(state, 3);
    }
    gb_presentation_snapshot_release(old);
    return r;
}
static struct gb_scene_image_item pr_item(struct gb_presentation_snapshot *snapshot, uint64_t node)
{
    struct gb_scene_image_source source = gb_presentation_image_source(snapshot);
    struct gb_layout_node layout;
    struct gb_scene_image_item value;
    CHECK(gb_layout_input_node(&source.layout, node, &layout) == 0 &&
          source.item(source.owner, node, layout.source, &value) == 0);
    return value;
}
static void pr_text_is(struct gb_presentation_snapshot *snapshot, uint64_t node, const char *text)
{
    struct gb_scene_image_item value = pr_item(snapshot, node);
    CHECK(value.text.length == strlen(text) && !memcmp(value.text.data, text, value.text.length));
}
static struct gb_presentation_snapshot *pr_serialize(struct gb_presentation_snapshot *snapshot)
{
    struct gb_reactor *reactor;
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(gb_reactor_create(&reactor, &config, &diagnostic) == 0);
    struct gb_image_encoder *encoder = nullptr;
    CHECK(gb_image_encoder_start(&encoder, reactor, 900) == 0 &&
          gb_image_encoder_submit(encoder, 50, snapshot, 1 << 24, nullptr, (struct gb_bytes){}) ==
              0 &&
          gb_image_encoder_submit(encoder, 51, snapshot, 1 << 24, nullptr, (struct gb_bytes){}) ==
              -EBUSY);
    gb_presentation_snapshot_release(snapshot);
    struct gb_encoded_scene result;
    for (;;) {
        CHECK(gb_image_encoder_progress(encoder) >= 0);
        int got = gb_image_encoder_take(encoder, &result);
        CHECK(got >= 0);
        if (got)
            break;
        struct gb_io_event event;
        size_t count;
        CHECK(gb_reactor_poll(reactor, &event, 1, test_deadline(), &count) == 0 && count &&
              gb_event_dispatch(&event) == 0);
    }
    CHECK(!result.error && result.fd >= 0 && result.scene == 50);
    struct gb_scene_image *image = nullptr;
    CHECK(gb_scene_image_map(&image, result.fd, 1 << 24, nullptr) == 0 && close(result.fd) == 0);
    CHECK(gb_scene_image_text(image, 73)->text.length == 3);
    gb_scene_image_release(image);
    CHECK(gb_image_encoder_submit(encoder, 51, result.snapshot, 1 << 24, nullptr,
                                  (struct gb_bytes){}) == 0);
    gb_image_encoder_stop(encoder);
    while (!gb_image_encoder_closed(encoder)) {
        int work = gb_image_encoder_progress(encoder);
        CHECK(work >= 0);
        if (gb_image_encoder_closed(encoder))
            break;
        struct gb_io_event events[4];
        size_t count;
        CHECK(gb_reactor_poll(reactor, events, 4, work ? 0 : test_deadline(), &count) == 0);
        for (size_t i = 0; i < count; ++i)
            CHECK(gb_event_dispatch(&events[i]) == 0);
    }
    CHECK(gb_image_encoder_destroy(&encoder) == 0 && gb_reactor_destroy(&reactor) == 0);
    return result.snapshot;
}
static void test_presentation(void)
{
    {
        const char *styles[] = {
            "unknown_prop=0.5",   "background=42",       "{ background inherit=#false }",
            "hover=42",           "{ hover width=100 }", "{ active bogus=1 }",
            "{ hover opacity=2 }"};
        const int expected[] = {-ENOTSUP, -EINVAL, -EINVAL, -EINVAL, -ENOTSUP, -ENOTSUP, -EINVAL};
        for (unsigned i = 0; i < sizeof(styles) / sizeof(styles[0]); ++i) {
            char text[512];
            CHECK(snprintf(text, sizeof(text),
                           "schema 1\n"
                           "view main type=text text=x { style %s }\n"
                           "output view=main\n",
                           styles[i]) > 0);
            struct gb_declarations *d = style_compile(text);
            struct gb_view_snapshot *snapshot = style_snapshot(d, "main");
            struct gb_style_engine *engine;
            struct gb_style_sheet *sheet = nullptr;
            struct gb_box_tree *tree = nullptr;
            CHECK(gb_style_engine_create(&engine, d, nullptr, 0, 1 << 20) == 0 &&
                  gb_style_sheet_prepare(engine, snapshot, &sheet, nullptr) == 0 &&
                  gb_box_tree_prepare(sheet, 1 << 20, &tree, nullptr) == 0);
            struct gb_presentation_program *program = nullptr;
            struct gb_style_error error;
            CHECK(gb_presentation_program_create(&program, tree, snapshot, 1 << 20, &error) ==
                      expected[i] &&
                  !program && error.usage != GB_SCHEMA_NONE);
            gb_box_tree_release(tree);
            gb_style_sheet_release(sheet);
            gb_style_engine_destroy(&engine);
            gb_view_snapshot_release(snapshot);
            gb_declarations_destroy(&d);
        }
    }
    {
        const char src[] = "schema 1\n"
                           "theme { tokens hover_bg=\"#334455\" active_bg=\"#667788\" }\n"
                           "view main layout=column {\n"
                           "    row {\n"
                           "        style background=\"#112233\" foreground=\"#aabbcc\" {\n"
                           "            hover background=\"${hover_bg}\" foreground=\"#ffffff\" "
                           "border_color=\"#102030\"\n"
                           "            active background=\"${active_bg}\"\n"
                           "        }\n"
                           "        text \"Item A\"\n"
                           "        text Ctrl+A { style foreground=\"#888888\" }\n"
                           "    }\n"
                           "    row {\n"
                           "        style background=\"#010203\"\n"
                           "        text Plain\n"
                           "    }\n"
                           "}\n"
                           "output view=main\n";
        struct gb_declarations *d = style_compile(src);
        struct gb_view_snapshot *vsnap = style_snapshot(d, "main");
        uint32_t theme = style_member(d, 0, "theme");
        struct gb_style_engine *styles = nullptr;
        struct gb_style_sheet *sheet = nullptr;
        struct gb_box_tree *tree = nullptr;
        struct gb_presentation_program *prog = nullptr;
        struct gb_text_budget *tbudget = nullptr;
        struct gb_presentation_state *state = nullptr;
        struct gb_epoch_allocator epochs;
        gb_epoch_init(&epochs, 100);
        CHECK(gb_style_engine_create(&styles, d, &theme, 1, 1 << 22) == 0 &&
              gb_style_sheet_prepare(styles, vsnap, &sheet, nullptr) == 0 &&
              gb_box_tree_prepare(sheet, 1 << 22, &tree, nullptr) == 0 &&
              gb_presentation_program_create(&prog, tree, vsnap, 1 << 22, nullptr) == 0 &&
              gb_text_budget_create(&tbudget, 1 << 20) == 0 &&
              gb_presentation_state_create(&state, prog, &epochs, tbudget, 16, 1 << 20) == 0 &&
              pr_update(state, vsnap) == 2);

        struct gb_presentation_snapshot *base = gb_presentation_capture(state);
        CHECK(gb_presentation_image_source(base).hit_test == true &&
              pr_item(base, 1).background == 0xff112233u);
        const struct gb_view_node *vnodes =
            gb_view_topology_nodes(gb_view_snapshot_topology(vsnap));
        uint64_t id_label = vnodes[2].identity, id_shortcut = vnodes[3].identity,
                 id_plain = vnodes[5].identity;
        CHECK(gb_presentation_set_pointer_state(state, id_plain, 0) == 0 &&
              gb_presentation_begin(state, vsnap) == 1);
        CHECK(gb_presentation_set_pointer_state(state, id_label, 0) == 1 &&
              pr_update(state, vsnap) == 2);
        struct gb_presentation_snapshot *hov = gb_presentation_capture(state);
        struct gb_scene_image_item row_hov = pr_item(hov, 1), lbl_hov = pr_item(hov, 2),
                                   sc_hov = pr_item(hov, 3);
        CHECK(row_hov.background == 0xff334455u && row_hov.visual != nullptr);
        CHECK(lbl_hov.visual != nullptr && (lbl_hov.visual->flags & GB_VISUAL_HAS_FG_LINEAR) &&
              lbl_hov.visual->foreground_linear.r == 1.0f &&
              lbl_hov.visual->foreground_linear.g == 1.0f &&
              lbl_hov.visual->foreground_linear.b == 1.0f);
        CHECK(!sc_hov.visual || !(sc_hov.visual->flags & GB_VISUAL_HAS_FG_LINEAR));
        CHECK(gb_presentation_set_pointer_state(state, id_shortcut, 0) == 0 &&
              gb_presentation_begin(state, vsnap) == 1);
        CHECK(gb_presentation_set_pointer_state(state, id_shortcut, id_shortcut) == 1 &&
              pr_update(state, vsnap) == 2);
        struct gb_presentation_snapshot *act = gb_presentation_capture(state);
        struct gb_scene_image_item row_act = pr_item(act, 1);
        CHECK(row_act.background == 0xff667788u && row_act.visual != nullptr &&
              row_act.visual->border_color[0].b > 0.01f);
        CHECK(gb_presentation_set_pointer_state(state, 0, 0) == 1 && pr_update(state, vsnap) == 2);
        struct gb_presentation_snapshot *restored = gb_presentation_capture(state);
        CHECK(pr_item(restored, 1).background == 0xff112233u);

        gb_presentation_snapshot_release(restored);
        gb_presentation_snapshot_release(act);
        gb_presentation_snapshot_release(hov);
        gb_presentation_snapshot_release(base);
        gb_presentation_state_destroy(&state);
        gb_text_budget_release(tbudget);
        gb_presentation_program_release(prog);
        gb_box_tree_release(tree);
        gb_style_sheet_release(sheet);
        gb_style_engine_destroy(&styles);
        gb_view_snapshot_release(vsnap);
        gb_declarations_destroy(&d);
    }
    {
        const char config[] = "schema 1\n"
                              "provider p module=noop.wasm\n"
                              "theme background=\"#abcdef\" { tokens accent=\"#1238\" }\n"
                              "view row type=text format=\"{value}\" {\n"
                              "    source provider=p table=rows row=current\n"
                              "    style background=\"#234\"\n"
                              "}\n"
                              "view main layout=column {\n"
                              "    style background=\"#102030\"\n"
                              "    text header { style { background inherit=#true } }\n"
                              "    text format=\"other {value}\" {\n"
                              "        source provider=p table=other row=0\n"
                              "        style background=\"${accent}\"\n"
                              "    }\n"
                              "    repeat {\n"
                              "        source provider=p table=rows\n"
                              "        use row\n"
                              "    }\n"
                              "}\n"
                              "output view=main\n";
        struct gb_declarations *d = style_compile(config);
        struct gb_view_program *view_program;
        CHECK(gb_view_program_create(&view_program, d, 1 << 24, nullptr) == 0 &&
              gb_view_program_sources(view_program) == 2);
        uint32_t row_slot = 0, view_index = 0;
        for (uint32_t i = 0; i < 2; ++i) {
            struct gb_view_source_info info;
            CHECK(gb_view_program_source(view_program, i, &info) == 0);
            if (info.name.length == 4 && !memcmp(info.name.data, "rows", 4))
                row_slot = i;
        }
        while (gb_declarations_view(d, view_index)->source !=
               style_member(d, style_member(d, 0, "views"), "main"))
            ++view_index;
        struct gb_epoch_allocator epochs;
        gb_epoch_init(&epochs, 1);
        struct gb_view_state *views;
        CHECK(gb_view_state_create(&views, view_program, view_index, &epochs, 1 << 24) == 0);
        uint64_t values[130], other_value = 5;
        for (unsigned i = 0; i < 130; ++i)
            values[i] = i;
        struct gb_model *rows = pr_model(values, 130, false),
                        *other = pr_model(&other_value, 1, true);
        struct gb_view_snapshot *snapshot = pr_view(views, rows, other, row_slot);
        uint32_t theme = style_member(d, 0, "theme");
        struct gb_style_engine *styles;
        struct gb_style_sheet *sheet = nullptr;
        struct gb_box_tree *tree = nullptr;
        CHECK(gb_style_engine_create(&styles, d, &theme, 1, 1 << 24) == 0 &&
              gb_style_sheet_prepare(styles, snapshot, &sheet, nullptr) == 0 &&
              gb_box_tree_prepare(sheet, 1 << 24, &tree, nullptr) == 0);
        struct gb_presentation_program *program;
        struct gb_style_error error;
        CHECK(gb_presentation_program_create(&program, tree, snapshot, 1 << 24, &error) == 0);
        struct gb_text_budget *text_budget;
        struct gb_presentation_state *state;
        CHECK(gb_text_budget_create(&text_budget, 1 << 20) == 0 &&
              gb_presentation_state_create(&state, program, &epochs, text_budget, 16, 1 << 20) ==
                  0 &&
              pr_update(state, snapshot) == 2);
        struct gb_presentation_snapshot *first = gb_presentation_capture(state);
        CHECK(pr_item(first, 0).background == 0xff102030 &&
              pr_item(first, 1).background == 0xff102030 &&
              pr_item(first, 2).background == 0x88112233 &&
              pr_item(first, 3).background == 0xff223344);
        pr_text_is(first, 1, "header");
        pr_text_is(first, 2, "other 5");
        pr_text_is(first, 73, "70");
        size_t before = gb_presentation_allocation(state);
        gb_view_snapshot_release(snapshot);
        gb_model_release(rows);
        values[70] = 999;
        rows = pr_model(values, 130, false);
        snapshot = pr_view(views, rows, other, row_slot);
        CHECK(pr_update(state, snapshot) == 2 && gb_presentation_allocation(state) - before < 1024);
        struct gb_presentation_snapshot *second = gb_presentation_capture(state);
        pr_text_is(first, 73, "70");
        pr_text_is(second, 73, "999");
        CHECK(pr_item(first, 73).identity == pr_item(second, 73).identity &&
              gb_presentation_revision(second) > gb_presentation_revision(first));

        gb_view_snapshot_release(snapshot);
        gb_model_release(rows);
        values[10] = 555;
        rows = pr_model(values, 130, false);
        snapshot = pr_view(views, rows, other, row_slot);
        gb_view_snapshot_release(snapshot);
        gb_model_release(other);
        other_value = 8;
        other = pr_model(&other_value, 1, true);
        snapshot = pr_view(views, rows, other, row_slot);
        CHECK(pr_update(state, snapshot) == 2);
        struct gb_presentation_snapshot *latest = gb_presentation_capture(state);
        pr_text_is(latest, 13, "555");
        pr_text_is(latest, 2, "other 8");

        gb_view_snapshot_release(snapshot);
        gb_model_release(other);
        other_value = UINT64_MAX;
        other = pr_model(&other_value, 1, true);
        snapshot = pr_view(views, rows, other, row_slot);
        CHECK(pr_update(state, snapshot) == -EMSGSIZE);
        struct gb_presentation_snapshot *unchanged = gb_presentation_capture(state);
        CHECK(unchanged == latest);
        gb_presentation_snapshot_release(unchanged);
        CHECK(gb_presentation_begin(state, snapshot) == 0);
        CHECK(gb_presentation_progress(state, 2) == 0);
        gb_presentation_cancel(state);
        unchanged = gb_presentation_capture(state);
        CHECK(unchanged == latest);
        gb_presentation_snapshot_release(unchanged);

        gb_presentation_state_destroy(&state);
        gb_presentation_program_release(program);
        gb_box_tree_release(tree);
        gb_style_sheet_release(sheet);
        gb_style_engine_destroy(&styles);
        gb_view_snapshot_release(snapshot);
        gb_view_state_destroy(&views);
        gb_view_program_release(view_program);
        gb_model_release(rows);
        gb_model_release(other);
        gb_declarations_destroy(&d);
        latest = pr_serialize(latest);
        pr_text_is(first, 73, "70");
        pr_text_is(second, 73, "999");
        pr_text_is(latest, 2, "other 8");
        gb_presentation_snapshot_release(first);
        gb_presentation_snapshot_release(second);
        gb_presentation_snapshot_release(latest);
        CHECK(gb_text_budget_used(text_budget) < 64);
        gb_text_budget_release(text_budget);
    }
}

/* ---- 15. presentation_action_test ---------------------------------------- */
static struct gb_model *pra_model(uint64_t number)
{
    struct gb_column_spec column = {GB_BYTES_LITERAL("n"), {}, GB_VALUE_U64, false};
    uint8_t bytes[128];
    uint32_t length;
    struct gb_write_column field;
    struct gb_model_writer writer;
    CHECK(gb_model_size(&column, 1, 1, 0, &length) == 0 && length <= sizeof(bytes) &&
          gb_model_write_begin(&writer, bytes, length, &column, &field, 1, 1, 0, number, 1) == 0 &&
          gb_model_write_id(&writer, 0, 0) == 0 && gb_model_write_u64(&writer, 0, 0, number) == 0);
    struct gb_model_error error;
    struct gb_model *m = nullptr;
    CHECK(gb_model_prepare(&m, bytes, length, &error) == 0);
    return m;
}
static int pra_finish(struct gb_presentation_state *state)
{
    int r;
    do {
        r = gb_presentation_progress(state, 1);
    } while (!r);
    return r;
}
static void pra_assert_caret(struct gb_presentation_state *s, uint64_t node, uint64_t owner,
                             uint32_t byte, uint32_t purpose)
{
    struct gb_presentation_snapshot *p = gb_presentation_capture(s);
    struct gb_view_snapshot *v = gb_presentation_input(p);
    uint64_t matched;
    uint64_t ordinal = UINT64_MAX;
    struct gb_text_target target = gb_presentation_text_target(p, &ordinal);
    CHECK(target.epoch == 100 && target.purpose == purpose && ordinal == owner &&
          target.owner == gb_view_topology_nodes(gb_view_snapshot_topology(v))[owner].identity);
    uint32_t action;
    CHECK(gb_presentation_edit_node(p) == node && gb_presentation_anchor(p).byte == byte &&
          gb_presentation_anchor(p).identity ==
              gb_view_topology_nodes(gb_view_snapshot_topology(v))[node].identity);
    CHECK(gb_view_snapshot_match_action(v, node, GB_TRIGGER_TEXT_COMMIT, UINT32_MAX, &matched,
                                        &action) == 1 &&
          matched == owner &&
          gb_declarations_action(gb_view_program_declarations(gb_view_snapshot_program(v)), action)
                  ->purpose == purpose);
    gb_presentation_snapshot_release(p);
}
static void test_presentation_action(void)
{
    {
        static const char main_src[] = "schema 1\n"
                                       "provider p module=bundle:mpd.wasm\n"
                                       "view main type=text text=\"constant pixels\" {\n"
                                       "    source provider=p table=t row=0\n"
                                       "    ime_cursor column=n\n"
                                       "    actions {\n"
                                       "        click provider=p action=probe {\n"
                                       "            source provider=p table=t row=0\n"
                                       "            args { n @cell=n }\n"
                                       "        }\n"
                                       "    }\n"
                                       "}\n"
                                       "output view=main\n";
        struct gb_declarations *d = style_compile(main_src);
        struct gb_view_program *program = nullptr;
        CHECK(gb_view_program_create(&program, d, 1 << 24, nullptr) == 0 &&
              gb_view_program_sources(program) == 2);
        struct gb_epoch_allocator epochs;
        gb_epoch_init(&epochs, 1);
        struct gb_view_state *view = nullptr;
        CHECK(gb_view_state_create(&view, program, 0, &epochs, 1 << 24) == 0);
        struct gb_model *first_model = pra_model(7), *next_model = pra_model(UINT64_MAX);
        struct gb_view_input input[2] = {{.owner = 100}, {.model = first_model, .owner = 100}};
        struct gb_view_source_info identity, table;
        CHECK(gb_view_program_source(program, 0, &identity) == 0 && !identity.model &&
              gb_view_program_source(program, 1, &table) == 0 && table.model);
        struct gb_view_snapshot *first = vw_publish(view, input, 2, 1);
        struct gb_style_engine *styles = nullptr;
        struct gb_style_sheet *sheet = nullptr;
        struct gb_box_tree *tree = nullptr;
        CHECK(gb_style_engine_create(&styles, d, nullptr, 0, 1 << 24) == 0 &&
              gb_style_sheet_prepare(styles, first, &sheet, nullptr) == 0 &&
              gb_box_tree_prepare(sheet, 1 << 24, &tree, nullptr) == 0);
        struct gb_presentation_program *prepared = nullptr;
        struct gb_presentation_state *state = nullptr;
        struct gb_text_budget *text_budget = nullptr;
        CHECK(gb_text_budget_create(&text_budget, 1 << 24) == 0);
        CHECK(gb_presentation_program_create(&prepared, tree, first, 1 << 24, nullptr) == 0 &&
              gb_presentation_state_create(&state, prepared, &epochs, text_budget, 65536,
                                           1 << 24) == 0 &&
              gb_presentation_begin(state, first) == 0 && pra_finish(state) == 2);
        struct gb_presentation_snapshot *old = gb_presentation_capture(state);
        CHECK(gb_presentation_anchor(old).identity && gb_presentation_anchor(old).byte == 7);
        CHECK(gb_presentation_input(old) == first && gb_presentation_image_source(old).hit_test &&
              gb_presentation_box_count(old) == 1 && gb_presentation_source_count(old) == 1 &&
              gb_presentation_action_box(old, 0) == 0);
        input[1].model = next_model;
        struct gb_view_snapshot *next = vw_publish(view, input, 2, 1);
        CHECK(gb_view_snapshot_topology(next) == gb_view_snapshot_topology(first));
        CHECK(gb_presentation_begin(state, next) == 0 && pra_finish(state) == 3);
        struct gb_presentation_snapshot *current = gb_presentation_capture(state);
        CHECK(!gb_presentation_anchor(current).identity && gb_presentation_anchor(old).byte == 7);
        CHECK(
            current != old && gb_presentation_revision(current) == gb_presentation_revision(old) &&
            gb_presentation_semantic_revision(current) != gb_presentation_semantic_revision(old) &&
            gb_presentation_input(current) == next && gb_presentation_input(old) == first);
        int images[2];
        struct gb_scene_image_source a = gb_presentation_image_source(old),
                                     b = gb_presentation_image_source(current);
        CHECK(gb_scene_image_prepare(&images[0], &a, 9, gb_presentation_revision(old), 1 << 24,
                                     nullptr) == 0 &&
              gb_scene_image_prepare(&images[1], &b, 9, gb_presentation_revision(current), 1 << 24,
                                     nullptr) == 0);
        struct stat info[2];
        CHECK(fstat(images[0], &info[0]) == 0 && fstat(images[1], &info[1]) == 0 &&
              info[0].st_size == info[1].st_size);
        size_t bytes = (size_t)info[0].st_size;
        uint8_t *left = malloc(bytes), *right = malloc(bytes);
        CHECK(left && right && pread(images[0], left, bytes, 0) == (ssize_t)bytes &&
              pread(images[1], right, bytes, 0) == (ssize_t)bytes && !memcmp(left, right, bytes));
        free_sized(left, bytes);
        free_sized(right, bytes);
        CHECK(close(images[0]) == 0 && close(images[1]) == 0);
        gb_presentation_state_destroy(&state);
        gb_presentation_program_release(prepared);
        gb_box_tree_release(tree);
        gb_style_sheet_release(sheet);
        gb_style_engine_destroy(&styles);
        gb_view_state_destroy(&view);
        gb_view_program_release(program);
        gb_view_snapshot_release(first);
        gb_view_snapshot_release(next);
        gb_declarations_destroy(&d);
        gb_model_release(first_model);
        gb_model_release(next_model);
        struct gb_model_value value;
        CHECK(gb_model_get(gb_view_snapshot_sources(gb_presentation_input(old))[1].model, 0, 0,
                           &value) == 0 &&
              value.integer == 7);
        CHECK(gb_model_get(gb_view_snapshot_sources(gb_presentation_input(current))[1].model, 0, 0,
                           &value) == 0 &&
              value.integer == UINT64_MAX);
        gb_presentation_snapshot_release(old);
        gb_presentation_snapshot_release(current);
        gb_text_budget_release(text_budget);
    }
    /* cancelled_carets */
    {
        static const char caret_src[] =
            "schema 1\n"
            "provider p module=p.wasm\n"
            "view main layout=row {\n"
            "    actions { text-commit provider=p action=parent }\n"
            "    text abcd {\n"
            "        source provider=p table=t row=0\n"
            "        ime_cursor column=n\n"
            "    }\n"
            "    text wxyz {\n"
            "        source provider=p table=u row=0\n"
            "        ime_cursor column=n\n"
            "        actions { text-commit provider=p action=child purpose=url }\n"
            "    }\n"
            "}\n"
            "output view=main\n";
        struct gb_declarations *d = style_compile(caret_src);
        struct gb_view_program *program = nullptr;
        CHECK(!gb_view_program_create(&program, d, 1 << 24, nullptr) &&
              gb_view_program_sources(program) == 3);
        struct gb_epoch_allocator epochs;
        gb_epoch_init(&epochs, 1);
        struct gb_view_state *vs = nullptr;
        CHECK(!gb_view_state_create(&vs, program, 0, &epochs, 1 << 24));
        struct gb_model *one = pra_model(1), *two = pra_model(2), *none = pra_model(UINT64_MAX);
        struct gb_view_input input[3] = {};
        uint32_t t = 3, u = 3;
        for (uint32_t i = 0; i < 3; ++i) {
            struct gb_view_source_info info;
            CHECK(!gb_view_program_source(program, i, &info));
            input[i].owner = 100;
            if (info.model) {
                CHECK(info.name.length == 1);
                if (*info.name.data == 't')
                    t = i;
                else
                    u = i;
                input[i].model = one;
            }
        }
        CHECK(t != u && t < 3 && u < 3);
        struct gb_view_snapshot *base = vw_publish(vs, input, 3, 1);
        input[t].model = none;
        struct gb_view_snapshot *revoked = vw_publish(vs, input, 3, 1);
        input[t].model = one;
        input[u].model = two;
        struct gb_view_snapshot *neighbor = vw_publish(vs, input, 3, 1);
        struct gb_style_engine *engine = nullptr;
        struct gb_style_sheet *sheet = nullptr;
        struct gb_box_tree *tree = nullptr;
        struct gb_presentation_program *prepared = nullptr;
        struct gb_presentation_state *s = nullptr;
        struct gb_text_budget *budget = nullptr;
        CHECK(!gb_style_engine_create(&engine, d, nullptr, 0, 1 << 24) &&
              !gb_style_sheet_prepare(engine, base, &sheet, nullptr) &&
              !gb_box_tree_prepare(sheet, 1 << 24, &tree, nullptr) &&
              !gb_presentation_program_create(&prepared, tree, base, 1 << 24, nullptr) &&
              !gb_text_budget_create(&budget, 1 << 24) &&
              !gb_presentation_state_create(&s, prepared, &epochs, budget, 65536, 1 << 24) &&
              !gb_presentation_begin(s, base) && pra_finish(s) == 2);
        uint32_t identity_slot = 3 - t - u;
        input[u].model = one;
        input[identity_slot].stale = true;
        struct gb_view_snapshot *warming = vw_publish(vs, input, 3, 1);
        CHECK(!gb_presentation_begin(s, warming) && pra_finish(s) == 3);
        struct gb_presentation_snapshot *unready = gb_presentation_capture(s);
        uint64_t untouched = UINT64_MAX;
        CHECK(gb_view_snapshot_source_owner(gb_presentation_input(unready), identity_slot) == 100 &&
              !gb_presentation_text_target(unready, &untouched).epoch && untouched == UINT64_MAX);
        gb_presentation_snapshot_release(unready);
        gb_view_snapshot_release(warming);
        CHECK(!gb_presentation_begin(s, base) && pra_finish(s) == 3);
        pra_assert_caret(s, 1, 0, 1, 0);
        for (unsigned cut = 0;; ++cut) {
            CHECK(!gb_presentation_begin(s, revoked) && cut < 256);
            int r = 0;
            for (unsigned step = 0; step < cut && !r; ++step)
                r = gb_presentation_progress(s, 1);
            if (r) {
                CHECK(r == 3);
                pra_assert_caret(s, 2, 2, 1, 5);
                break;
            }
            gb_presentation_cancel(s);
            CHECK(!gb_presentation_begin(s, neighbor) && pra_finish(s) == 3);
            pra_assert_caret(s, 1, 0, 1, 0);
            CHECK(!gb_presentation_begin(s, base) && pra_finish(s) == 3);
        }
        gb_presentation_state_destroy(&s);
        gb_presentation_program_release(prepared);
        gb_box_tree_release(tree);
        gb_style_sheet_release(sheet);
        gb_style_engine_destroy(&engine);
        gb_text_budget_release(budget);
        gb_view_snapshot_release(base);
        gb_view_snapshot_release(revoked);
        gb_view_snapshot_release(neighbor);
        gb_view_state_destroy(&vs);
        gb_view_program_release(program);
        gb_declarations_destroy(&d);
        gb_model_release(one);
        gb_model_release(two);
        gb_model_release(none);
    }
}

/* ---- 16. presentation_image_test ----------------------------------------- */
enum { PRI_ROWS = 66 };
static struct gb_model *pri_model(struct gb_pixel_asset *asset, uint32_t rows, uint64_t metadata,
                                  uint32_t absent, bool wrong_type)
{
    const struct gb_column_spec spec[] = {
        {GB_BYTES_LITERAL("icon"), {}, wrong_type ? GB_VALUE_U64 : GB_VALUE_IMAGE, true},
        {GB_BYTES_LITERAL("label"), {}, GB_VALUE_U64, false}};
    const uint64_t resource = 7;
    const struct gb_model_image_group group = {42, &resource, 1};
    uint32_t bytes;
    CHECK(!gb_model_size_images(spec, 2, rows, 0, &group, 1, &bytes));
    uint8_t *wire = malloc(bytes);
    struct gb_model_writer writer;
    struct gb_write_column fields[2];
    CHECK(wire && !gb_model_write_begin_images(&writer, wire, bytes, spec, fields, 2, rows, 0,
                                               &group, 1, metadata, 99));
    for (uint32_t i = 0; i < rows; ++i) {
        uint64_t id = rows == PRI_ROWS ? i + 1 : i == PRI_ROWS + 1 ? UINT64_MAX : i;
        CHECK(!gb_model_write_id(&writer, i, id) && !gb_model_write_u64(&writer, i, 1, metadata));
        if (i != absent) {
            if (wrong_type)
                CHECK(!gb_model_write_u64(&writer, i, 0, 9));
            else
                CHECK(!gb_model_write_image(&writer, i, 0, 0));
        }
    }
    struct gb_model *result;
    struct gb_model_error error;
    CHECK(!gb_model_prepare(&result, wire, bytes, &error));
    free_sized(wire, bytes);
    gb_pixel_asset_acquire(asset);
    CHECK(!gb_model_bind_image(result, 0, asset, gb_pixel_asset_release));
    return result;
}
static struct gb_view_snapshot *pri_capture(struct gb_view_state *state,
                                            struct gb_view_program *program, struct gb_model *rows,
                                            struct gb_model *icons, bool stale)
{
    struct gb_view_input inputs[2] = {};
    CHECK(gb_view_program_sources(program) == 2);
    for (uint32_t i = 0; i < 2; ++i) {
        struct gb_view_source_info source;
        CHECK(!gb_view_program_source(program, i, &source));
        bool is_rows = source.name.length == 4 && !memcmp(source.name.data, "rows", 4);
        inputs[i] = (struct gb_view_input){is_rows ? rows : icons, 77, stale};
    }
    int r = gb_view_state_begin(state, inputs, 2);
    while (!r)
        r = gb_view_state_progress(state, 1);
    CHECK(r == 1);
    return gb_view_state_snapshot(state);
}
static int pri_update(struct gb_presentation_state *state, struct gb_view_snapshot *input)
{
    struct gb_presentation_snapshot *old = gb_presentation_capture(state);
    int r = gb_presentation_begin(state, input);
    while (!r) {
        struct gb_presentation_snapshot *observed = gb_presentation_capture(state);
        CHECK(observed == old);
        gb_presentation_snapshot_release(observed);
        r = gb_presentation_progress(state, 1);
    }
    gb_presentation_snapshot_release(old);
    return r;
}
static void pri_verify(struct gb_presentation_snapshot *snapshot, struct gb_pixel_asset *a,
                       struct gb_pixel_asset *b, uint32_t absent)
{
    CHECK(gb_presentation_pixel_count(snapshot) == PRI_ROWS * 2 + 1);
    struct gb_scene_image_source source = gb_presentation_image_source(snapshot);
    uint64_t pixel = 0;
    for (uint64_t i = 0; i < source.layout.count; ++i) {
        struct gb_layout_node node;
        struct gb_scene_image_item item;
        CHECK(!gb_layout_input_node(&source.layout, i, &node) &&
              !source.item(source.owner, i, node.source, &item));
        if (node.kind != GB_VIEW_IMAGE) {
            CHECK(!item.pixels.resource);
            continue;
        }
        struct gb_image_run run;
        CHECK(!gb_presentation_pixel(snapshot, pixel, &run));
        struct gb_pixel_asset *wanted = pixel == PRI_ROWS * 2 ? b : pixel % 2 ? b : a;
        if (pixel < PRI_ROWS * 2 && pixel % 2 && pixel / 2 == absent)
            wanted = nullptr;
        CHECK(run.asset == wanted && item.pixels.resource == (wanted ? pixel + 1 : 0) &&
              run.representation ==
                  (wanted ? (pixel == PRI_ROWS * 2 ? 2u : (uint32_t)(pixel % 2)) : 0u) &&
              item.pixels.representation == run.representation);
        ++pixel;
    }
    CHECK(pixel == PRI_ROWS * 2 + 1);
}
static void test_presentation_image(void)
{
    static const char *const bindings[] = {"{ source provider=p table=t }",
                                           "{\n"
                                           "    source provider=p table=t\n"
                                           "    config\n"
                                           "}",
                                           "{\n"
                                           "    source provider=p table=t\n"
                                           "    config column=\"\"\n"
                                           "}",
                                           "{\n"
                                           "    source provider=p table=t\n"
                                           "    config column=icon unknown=#true\n"
                                           "}",
                                           "{\n"
                                           "    source provider=p table=t\n"
                                           "    config column=icon representation=4294967295\n"
                                           "}",
                                           "{\n"
                                           "    source provider=p table=t row=current\n"
                                           "    config column=icon\n"
                                           "}",
                                           "{ config column=icon }"};
    for (size_t i = 0; i < sizeof(bindings) / sizeof(*bindings); ++i) {
        char bytes[512];
        int n = snprintf(bytes, sizeof(bytes),
                         "schema 1\n"
                         "provider p module=p.wasm\n"
                         "view main type=image %s\n"
                         "output view=main\n",
                         bindings[i]);
        CHECK(n > 0 && (size_t)n < sizeof(bytes));
        int fd;
        struct gb_schema_error error;
        CHECK(gb_declarations_prepare_file(&fd, (struct gb_bytes){(uint8_t *)bytes, (uint32_t)n},
                                           1 << 20, &error) < 0 &&
              fd == -1 && error.error < 0);
    }

    static const char config_src[] =
        "schema 1\n"
        "provider p module=noop.wasm\n"
        "view icon type=image {\n"
        "    source provider=p table=icons row=current\n"
        "    config column=icon representation=1\n"
        "}\n"
        "view main layout=column {\n"
        "    text header\n"
        "    repeat {\n"
        "        source provider=p table=rows\n"
        "        row {\n"
        "            text format=\"{label}\" { source provider=p table=rows row=current }\n"
        "            image {\n"
        "                source provider=p table=rows row=current\n"
        "                config column=icon representation=0\n"
        "            }\n"
        "            use icon\n"
        "        }\n"
        "    }\n"
        "    image {\n"
        "        source provider=p table=icons row=\"18446744073709551615\"\n"
        "        config column=icon representation=2\n"
        "    }\n"
        "}\n"
        "output view=main\n";
    struct gb_declarations *declarations = style_compile(config_src);
    uint32_t main_view = vw_view_id(declarations, "main");
    struct gb_view_program *view_program;
    CHECK(!gb_view_program_create(&view_program, declarations, 1 << 24, nullptr));
    struct gb_epoch_allocator epochs;
    gb_epoch_init(&epochs, 1);
    struct gb_view_state *views;
    CHECK(!gb_view_state_create(&views, view_program, main_view, &epochs, 1 << 24));
    struct gb_pixel_pool *pool;
    CHECK(!gb_pixel_pool_create(&pool, 1 << 20, 8));
    size_t baseline = gb_pixel_pool_usage(pool).bytes;
    struct gb_pixel_asset *a = pixel_scene_asset(pool), *b = pixel_scene_asset(pool),
                          *replacement = pixel_scene_asset(pool);
    size_t pixel_bytes = gb_pixel_pool_usage(pool).bytes;
    struct gb_model *rows = pri_model(a, PRI_ROWS, 1, UINT32_MAX, false),
                    *icons = pri_model(b, PRI_ROWS + 2, 1, UINT32_MAX, false);
    struct gb_view_snapshot *input = pri_capture(views, view_program, rows, icons, false);
    const struct gb_view_topology *topology = gb_view_snapshot_topology(input);
    uint64_t count;
    const uint64_t *contents = gb_view_topology_contents(topology, &count);
    CHECK(count == 3 * PRI_ROWS + 2);
    for (uint32_t i = 0; i < 2; ++i) {
        const uint64_t *consumers;
        uint64_t users;
        CHECK(!gb_view_topology_consumers(topology, i, &consumers, &users));
        struct gb_view_source_info info;
        CHECK(!gb_view_program_source(view_program, i, &info));
        bool membership = info.name.length == 4 && !memcmp(info.name.data, "rows", 4);
        CHECK(users == (membership ? 2 * PRI_ROWS : PRI_ROWS + 1));
        for (uint64_t j = 0; j < users; ++j) {
            uint64_t expected = membership      ? 1 + (j / 2) * 3 + j % 2
                                : j == PRI_ROWS ? 3 * PRI_ROWS + 1
                                                : 3 + j * 3;
            CHECK(consumers[j] == expected &&
                  contents[expected] < gb_view_topology_count(topology));
        }
    }
    struct gb_style_engine *styles;
    struct gb_style_sheet *sheet = nullptr;
    struct gb_box_tree *tree = nullptr;
    struct gb_presentation_program *program;
    CHECK(!gb_style_engine_create(&styles, declarations, nullptr, 0, 1 << 24) &&
          !gb_style_sheet_prepare(styles, input, &sheet, nullptr) &&
          !gb_box_tree_prepare(sheet, 1 << 24, &tree, nullptr) &&
          !gb_presentation_program_create(&program, tree, input, 1 << 24, nullptr));
    struct gb_text_budget *text;
    struct gb_presentation_state *state;
    CHECK(!gb_text_budget_create(&text, 1 << 20) &&
          !gb_presentation_state_create(&state, program, &epochs, text, 256, 1 << 20) &&
          pri_update(state, input) == 2);
    gb_view_snapshot_release(input);
    struct gb_presentation_snapshot *first = gb_presentation_capture(state);
    pri_verify(first, a, b, UINT32_MAX);
    size_t retained = gb_presentation_allocation(state);

    gb_model_release(icons);
    icons = pri_model(b, PRI_ROWS + 2, 999, UINT32_MAX, false);
    input = pri_capture(views, view_program, rows, icons, true);
    CHECK(gb_view_snapshot_topology(input) == topology && pri_update(state, input) == 1);
    gb_view_snapshot_release(input);
    struct gb_presentation_snapshot *same = gb_presentation_capture(state);
    CHECK(same == first && gb_presentation_allocation(state) == retained &&
          gb_pixel_pool_usage(pool).bytes == pixel_bytes);
    gb_presentation_snapshot_release(same);
    gb_model_release(icons);
    icons = pri_model(b, PRI_ROWS + 2, 1000, 38, false);
    input = pri_capture(views, view_program, rows, icons, false);
    CHECK(pri_update(state, input) == 2);
    gb_view_snapshot_release(input);
    struct gb_presentation_snapshot *second = gb_presentation_capture(state);
    CHECK(gb_presentation_allocation(state) - retained < 1024);
    pri_verify(first, a, b, UINT32_MAX);
    pri_verify(second, a, b, 37);
    gb_model_release(icons);
    icons = pri_model(b, PRI_ROWS + 2, 1, UINT32_MAX, true);
    input = pri_capture(views, view_program, rows, icons, false);
    CHECK(pri_update(state, input) == -EPROTOTYPE && !gb_presentation_busy(state));
    gb_view_snapshot_release(input);
    same = gb_presentation_capture(state);
    CHECK(same == second);
    gb_presentation_snapshot_release(same);
    gb_model_release(icons);
    icons = pri_model(replacement, PRI_ROWS + 2, 1, UINT32_MAX, false);
    input = pri_capture(views, view_program, rows, icons, false);
    CHECK(!gb_presentation_begin(state, input));
    size_t before_cancel = gb_presentation_allocation(state);
    while (gb_presentation_allocation(state) <= before_cancel + 128)
        CHECK(!gb_presentation_progress(state, 1));
    gb_presentation_cancel(state);
    CHECK(gb_presentation_allocation(state) == before_cancel);
    pri_verify(second, a, b, 37);
    CHECK(pri_update(state, input) == 2);
    gb_view_snapshot_release(input);
    struct gb_presentation_snapshot *latest = gb_presentation_capture(state);
    pri_verify(latest, a, replacement, UINT32_MAX);

    int fd;
    struct gb_scene_image_source source = gb_presentation_image_source(latest);
    struct gb_scene_image *scene;
    CHECK(!gb_scene_image_prepare(&fd, &source, 91, gb_presentation_revision(latest), 1 << 24,
                                  nullptr) &&
          !gb_scene_image_map(&scene, fd, 1 << 24, nullptr) && !close(fd));
    for (uint64_t i = 0; i < gb_scene_image_pixel_count(scene); ++i) {
        struct gb_scene_pixel_reference reference;
        struct gb_image_run run;
        CHECK(!gb_scene_image_pixel_reference(scene, i, &reference) &&
              reference.resource == i + 1 && !gb_presentation_pixel(latest, i, &run) &&
              !gb_scene_image_bind_pixel(scene, i, run.asset));
    }
    gb_presentation_state_destroy(&state);
    gb_presentation_program_release(program);
    gb_text_budget_release(text);
    gb_box_tree_release(tree);
    gb_style_sheet_release(sheet);
    gb_style_engine_destroy(&styles);
    gb_view_state_destroy(&views);
    gb_view_program_release(view_program);
    gb_declarations_destroy(&declarations);
    gb_model_release(rows);
    gb_model_release(icons);
    gb_pixel_asset_release(a);
    gb_pixel_asset_release(b);
    gb_pixel_asset_release(replacement);
    pri_verify(first, a, b, UINT32_MAX);
    pri_verify(second, a, b, 37);
    pri_verify(latest, a, replacement, UINT32_MAX);
    gb_presentation_snapshot_release(first);
    gb_presentation_snapshot_release(second);
    gb_presentation_snapshot_release(latest);
    const struct gb_layout_input *layout = gb_scene_image_layout(scene);
    unsigned images = 0;
    for (uint64_t i = 0; i < layout->count; ++i) {
        const struct gb_image_run *run = gb_scene_image_pixels(scene, i);
        if (!run)
            continue;
        struct gb_pixel_representation pixels;
        CHECK(!gb_pixels_at(gb_pixel_asset_family(run->asset), run->representation, &pixels) &&
              pixels.pixels[run->representation] == 255);
        ++images;
    }
    CHECK(images == PRI_ROWS * 2 + 1);
    gb_scene_image_release(scene);
    CHECK(gb_pixel_pool_usage(pool).bytes == baseline && !gb_pixel_pool_usage(pool).files);
    gb_pixel_pool_release(pool);
}

/* ---- 17. paint_test + 18. paint_deep_test -------------------------------- */
static void pt_inspect(const struct gb_paint_frame *frame)
{
    struct gb_layout_node root;
    CHECK(gb_layout_input_node(gb_geometry_frame_input(gb_paint_frame_geometry(frame)), 0, &root) ==
          0);
    bool clipped = root.style->overflow == GB_BOX_CLIP;
    static const enum gb_paint_kind kinds[] = {GB_PAINT_FILL, GB_PAINT_CLIP, GB_PAINT_FILL,
                                               GB_PAINT_TEXT, GB_PAINT_FILL, GB_PAINT_TEXT,
                                               GB_PAINT_CLIP, GB_PAINT_FILL, GB_PAINT_TEXT};
    static const uint64_t nodes[] = {0, 2, 2, 2, 3, 3, 4, 4, 4};
    size_t length, at = 0;
    const uint8_t *bytes = gb_paint_frame_commands(frame, &length);
    unsigned idx = 0;
    while (at < length) {
        CHECK(idx < sizeof(kinds) / sizeof(*kinds));
        struct gb_paint_header h;
        memcpy(&h, bytes + at, sizeof(h));
        enum gb_paint_kind expected = idx == 6 && !clipped ? GB_PAINT_RESET : kinds[idx];
        CHECK(h.kind == expected && h.node == nodes[idx]);
        if (h.kind == GB_PAINT_RESET) {
            CHECK(!h.value);
            at += sizeof(h);
        } else if (h.kind == GB_PAINT_TEXT) {
            struct gb_paint_text t;
            memcpy(&t, bytes + at, sizeof(t));
            CHECK(t.x == (h.node == 4 ? 40 : 0) && t.y == (h.node == 3 ? 20 : 0) &&
                  t.width == (h.node == 4 ? 60 : 80) && t.run && t.run->profile.length);
            at += sizeof(t);
        } else {
            if (h.kind == GB_PAINT_CLIP) {
                struct gb_paint_rect clip;
                memcpy(&clip, bytes + at, sizeof(clip));
                CHECK(clip.x == 0 && clip.y == 0 && clip.height == 40 &&
                      clip.width == (h.node == 2 ? 40 : 100));
            }
            at += sizeof(struct gb_paint_rect);
        }
        ++idx;
    }
    CHECK(at == length && idx == sizeof(kinds) / sizeof(*kinds));
}
static void test_paint(void)
{
    static_assert(sizeof(struct gb_paint_header) == 16);
    static_assert(sizeof(struct gb_paint_rect) == 48);
    static_assert(sizeof(struct gb_paint_text) == 48);
    struct paint_layout layout;
    struct gb_geometry_frame *geometry = paint_geometry(&layout);
    struct paint_content content;
    content_init(&content, "hello");
    struct gb_paint_source source = content_source(&content);
    struct gb_paint_frame *frame = nullptr;
    struct gb_geometry_error error;
    CHECK(gb_paint_prepare(geometry, &source, 12, 1, 1 << 20, &frame, &error) == 0 &&
          !error.error && content.calls == 5 && content.references == 1 &&
          gb_paint_frame_scene(frame) == 12 && gb_paint_frame_generation(frame) == 1);
    pt_inspect(frame);
    struct gb_paint_frame *previous = frame;
    struct paint_content rejected;
    content_init(&rejected, "rejected");
    rejected.fail = 3;
    struct gb_paint_source bad = content_source(&rejected);
    CHECK(gb_paint_prepare(geometry, &bad, 12, 2, 1 << 20, &frame, &error) == -EIO &&
          error.node == 3 && error.source == 3 && frame == previous && !rejected.references);
    CHECK(gb_paint_prepare(geometry, &source, 12, 2, 1, &frame, nullptr) == -ENOSPC &&
          frame == previous && content.references == 1);
    CHECK(gb_paint_prepare(geometry, &source, 12, 2, 200, &frame, nullptr) == -ENOSPC &&
          frame == previous && content.references == 1);
    CHECK(gb_paint_prepare(geometry, &source, 12, 2, 800, &frame, nullptr) == 0 &&
          gb_paint_frame_allocation(frame) <= 800 && content.references == 1);
    pt_inspect(frame);
    gb_geometry_frame_release(geometry);
    CHECK(layout.references && gb_paint_frame_geometry(frame));
    pt_inspect(frame);
    gb_paint_frame_acquire(frame);
    gb_paint_frame_release(frame);
    gb_paint_frame_release(frame);
    CHECK(!layout.references && !content.references);
    content_destroy(&content);
    content_destroy(&rejected);
    for (unsigned variant = 1; variant <= 5; ++variant) {
        geometry = paint_geometry_variant(&layout, variant);
        content_init(&content, "variant");
        source = content_source(&content);
        frame = nullptr;
        int r = gb_paint_prepare(geometry, &source, 12, 3, 1 << 20, &frame, &error);
        if (variant == 3) {
            CHECK(r == -EINVAL && !frame && error.node == 3 && error.source == 3);
        } else {
            CHECK(!r && frame);
            if (variant >= 4)
                pt_inspect(frame);
            else if (variant == 2)
                CHECK(gb_paint_frame_counts(frame).texts == 3);
            else {
                CHECK(content.calls == 2);
                struct gb_geometry_box hidden;
                CHECK(gb_geometry_frame_box(geometry, 1, &hidden) == 0 &&
                      hidden.flags == GB_GEOMETRY_HIDDEN);
                size_t length;
                const uint8_t *commands = gb_paint_frame_commands(frame, &length);
                CHECK(length == 2 * sizeof(struct gb_paint_rect) + sizeof(struct gb_paint_text));
                struct gb_paint_text visible;
                memcpy(&visible, commands + 2 * sizeof(struct gb_paint_rect), sizeof(visible));
                CHECK(visible.header.node == 4 && visible.x == 0);
            }
        }
        gb_paint_frame_release(frame);
        gb_geometry_frame_release(geometry);
        CHECK(!layout.references);
        content_destroy(&content);
    }
}

struct pd_data {
    struct gb_box_style style;
    struct gb_box_style *styles;
    struct gb_text_run run;
    size_t references;
    uint32_t count;
    bool backgrounds;
};
static const struct gb_box_style *pd_style_at(const void *owner, uint64_t profile)
{
    const struct pd_data *data = owner;
    CHECK(profile < data->count);
    return data->styles ? &data->styles[profile] : &data->style;
}
static void pd_acquire(void *owner)
{
    ++((struct pd_data *)owner)->references;
}
static void pd_release(void *owner)
{
    CHECK(((struct pd_data *)owner)->references);
    --((struct pd_data *)owner)->references;
}
static int pd_item(const void *owner, uint64_t node, uint64_t source, struct gb_paint_item *out)
{
    const struct pd_data *data = owner;
    CHECK(node == source && node < data->count);
    *out = (struct gb_paint_item){.background = data->backgrounds ? 0xff101010 : 0,
                                  .text = node + 1 == data->count ? &data->run : nullptr};
    return 0;
}
static void test_paint_deep(void)
{
    for (unsigned mode = 0; mode < 3; ++mode) {
        enum { COUNT = 2000 };
        struct pd_data data = {.count = COUNT, .style = gb_box_style_default()};
        data.style.lengths[GB_BOX_WIDTH] = 100;
        data.style.lengths[GB_BOX_HEIGHT] = 40;
        data.style.units &= ~UINT64_C(63);
        data.style.overflow = mode ? GB_BOX_CLIP : GB_BOX_VISIBLE;
        if (mode == 2) {
            data.backgrounds = true;
            data.styles = malloc(COUNT * sizeof(*data.styles));
            CHECK(data.styles != nullptr);
            for (unsigned i = 0; i < COUNT; ++i) {
                data.styles[i] = data.style;
                data.styles[i].lengths[GB_BOX_WIDTH] = COUNT - i;
            }
        }
        uint32_t *planes = calloc(COUNT * 5, sizeof(*planes));
        uint8_t *kinds = malloc(COUNT);
        CHECK(planes && kinds);
        uint32_t *sources = planes, *parents = sources + COUNT, *arities = parents + COUNT,
                 *extents = arities + COUNT, *profiles = extents + COUNT;
        for (uint32_t i = 0; i < COUNT; ++i) {
            sources[i] = i;
            parents[i] = i ? 1 : 0;
            arities[i] = i + 1 < COUNT;
            extents[i] = COUNT - i;
            profiles[i] = mode == 2 ? i : 0;
            kinds[i] =
                (uint8_t)((i + 1 < COUNT ? GB_VIEW_ROW : GB_VIEW_TEXT) | GB_LAYOUT_DIRECT_CHILDREN);
        }
        struct gb_layout_input input = {.count = COUNT,
                                        .sources = sources,
                                        .parents = parents,
                                        .offsets = arities,
                                        .children = extents,
                                        .profiles = profiles,
                                        .kinds = kinds,
                                        .owner = &data,
                                        .style = pd_style_at,
                                        .acquire = pd_acquire,
                                        .release = pd_release,
                                        .implicit = true};
        struct gb_geometry_state *state;
        CHECK(gb_geometry_state_create(&state, &input, 1 << 28) == 0 &&
              gb_geometry_begin(state, nullptr, 100, 40, GB_LAYOUT_SCALE_1X) == 0);
        for (;;) {
            struct gb_geometry_query query;
            int r = gb_geometry_progress(state, 1000, &query);
            CHECK(r >= 0);
            if (r == 2)
                break;
            if (r == 1) {
                struct gb_geometry_measurement answer = {.content = {{5, 5, 5}, {10, 10, 10}},
                                                         .baseline = {0, 8}};
                CHECK(gb_geometry_answer(state, &query, &answer) == 0);
            }
        }
        struct gb_geometry_frame *geometry = gb_geometry_snapshot(state);
        gb_geometry_state_destroy(&state);
        struct gb_text_style text = gb_text_style_default();
        uint32_t prefix;
        CHECK(gb_text_profile_size(&text, &prefix) == 0);
        uint8_t *job = malloc(prefix);
        CHECK(job && gb_text_profile_write(&text, job, prefix, &prefix) == 0);
        data.run = (struct gb_text_run){.profile = {job, prefix}, .identity = 1};
        struct gb_paint_source source = {&data, pd_acquire, pd_release, pd_item, false, nullptr};
        struct gb_paint_frame *frame = nullptr;
        CHECK(gb_paint_prepare(geometry, &source, 1, 1, 1 << 20, &frame, nullptr) == 0);
        size_t length;
        const uint8_t *commands = gb_paint_frame_commands(frame, &length);
        if (mode) {
            CHECK(length == (mode == 2 ? COUNT * 2 : 1) * sizeof(struct gb_paint_rect) +
                                sizeof(struct gb_paint_text));
            struct gb_paint_text end;
            memcpy(&end, commands + length - sizeof(end), sizeof(end));
            CHECK(end.header.kind == GB_PAINT_TEXT && end.header.node == COUNT - 1);
            struct gb_paint_rect clip;
            memcpy(&clip, commands + length - sizeof(end) - sizeof(clip), sizeof(clip));
            CHECK(clip.header.kind == GB_PAINT_CLIP && clip.width == (mode == 2 ? 1 : 100));
            if (mode == 1)
                CHECK(gb_paint_frame_allocation(frame) < 1500);
        } else {
            CHECK(length == sizeof(struct gb_paint_text) &&
                  gb_paint_frame_allocation(frame) < 1500);
            struct gb_paint_header h;
            memcpy(&h, commands, sizeof(h));
            CHECK(h.kind == GB_PAINT_TEXT && h.node == COUNT - 1);
        }
        gb_paint_frame_release(frame);
        gb_geometry_frame_release(geometry);
        CHECK(!data.references);
        free_sized(job, prefix);
        free_sized(kinds, COUNT);
        free_sized(planes, COUNT * 5 * sizeof(*planes));
        if (data.styles)
            free_sized(data.styles, COUNT * sizeof(*data.styles));
    }
}

/* ---- 19. hit_test -------------------------------------------------------- */
static struct gb_hit_image *ht_image(const struct gb_paint_frame *paint, enum gb_hit_index strategy,
                                     uint64_t sources)
{
    int fd = -1;
    CHECK(gb_hit_image_prepare(&fd, paint, gb_paint_frame_generation(paint), strategy,
                               64 * 1024 * 1024) == 0);
    double viewport[2];
    gb_geometry_frame_viewport(gb_paint_frame_geometry(paint), viewport);
    struct gb_hit_context context = {.scene = gb_paint_frame_scene(paint),
                                     .geometry = gb_paint_frame_generation(paint),
                                     .sources = sources,
                                     .boxes =
                                         gb_geometry_frame_count(gb_paint_frame_geometry(paint)),
                                     .width = viewport[0],
                                     .height = viewport[1]};
    struct gb_hit_image *result = nullptr;
    CHECK(gb_hit_image_map(&result, fd, &context, 64 * 1024 * 1024) == 0 && close(fd) == 0);
    return result;
}
struct ht_star {
    size_t references;
    uint64_t count, *sources;
    uint32_t *parents, *offsets, *children, *profiles;
    uint8_t *kinds;
    struct gb_box_style styles[2];
};
static const struct gb_box_style *ht_star_style(const void *owner, uint64_t idx)
{
    return idx < 2 ? &((const struct ht_star *)owner)->styles[idx] : nullptr;
}
static void ht_star_acquire(void *owner)
{
    ++((struct ht_star *)owner)->references;
}
static void ht_star_release(void *owner)
{
    struct ht_star *s = owner;
    CHECK(s->references);
    --s->references;
}
static int ht_star_item(const void *owner, uint64_t node, uint64_t source,
                        struct gb_paint_item *out)
{
    const struct ht_star *s = owner;
    CHECK(node < s->count && s->sources[node] == source);
    *out = (struct gb_paint_item){};
    return 0;
}
static void ht_stars(uint32_t children, bool overlap)
{
    uint32_t count = children + 1;
    struct ht_star s = {.count = count};
    s.sources = calloc(count, sizeof(*s.sources));
    s.parents = calloc(count, sizeof(*s.parents));
    s.offsets = calloc((size_t)count + 1, sizeof(*s.offsets));
    s.children = calloc(children, sizeof(*s.children));
    s.profiles = calloc(count, sizeof(*s.profiles));
    s.kinds = calloc(count, sizeof(*s.kinds));
    CHECK(s.sources && s.parents && s.offsets && s.children && s.profiles && s.kinds);
    for (uint32_t i = 0; i < count; ++i) {
        s.sources[i] = (UINT64_C(1) << 40) + i;
        s.parents[i] = i;
        s.offsets[i + 1] = children;
        s.kinds[i] = GB_VIEW_ROW;
        s.profiles[i] = i != 0;
        if (i)
            s.children[i - 1] = count - i;
    }
    double width = (double)children * 10;
    for (unsigned i = 0; i < 2; ++i) {
        s.styles[i] = gb_box_style_default();
        s.styles[i].lengths[GB_BOX_WIDTH] = i ? 10 : width;
        s.styles[i].lengths[GB_BOX_HEIGHT] = 10;
        s.styles[i].units &= ~UINT64_C(63);
        s.styles[i].shrink = 0;
        s.styles[i].align = GB_FLOW_START;
        s.styles[i].overflow = GB_BOX_CLIP;
    }
    if (overlap)
        s.styles[1].lengths[GB_BOX_MARGIN_LEFT] = -7;
    struct gb_layout_input input = {.count = count,
                                    .sources = s.sources,
                                    .parents = s.parents,
                                    .offsets = s.offsets,
                                    .children = s.children,
                                    .profiles = s.profiles,
                                    .kinds = s.kinds,
                                    .owner = &s,
                                    .style = ht_star_style,
                                    .acquire = ht_star_acquire,
                                    .release = ht_star_release};
    uint64_t *planes = calloc((size_t)count * 3 + 1 + children, sizeof(*planes));
    CHECK(planes != nullptr);
    uint64_t *parents = planes, *offsets = parents + count, *profiles = offsets + count + 1,
             *order = profiles + count;
    for (uint32_t i = 0; i < count; ++i) {
        parents[i] = s.parents[i];
        offsets[i] = s.offsets[i];
        profiles[i] = s.profiles[i];
    }
    offsets[count] = children;
    for (uint32_t i = 0; i < children; ++i)
        order[i] = s.children[i];
    input.parents = parents;
    input.offsets = offsets;
    input.profiles = profiles;
    input.children = order;
    input.wide = true;
    struct gb_geometry_state *state = nullptr;
    CHECK(gb_geometry_state_create(&state, &input, 64 * 1024 * 1024) == 0 &&
          gb_geometry_begin(state, nullptr, width, 10, GB_LAYOUT_SCALE_1X) == 0);
    int r;
    struct gb_geometry_query query;
    do {
        r = gb_geometry_progress(state, 256, &query);
        CHECK(r == 0 || r == 2);
    } while (!r);
    struct gb_geometry_frame *geometry = gb_geometry_snapshot(state);
    gb_geometry_state_destroy(&state);
    struct gb_paint_source source = {&s,   ht_star_acquire, ht_star_release, ht_star_item,
                                     true, nullptr};
    struct gb_paint_frame *paint = nullptr;
    CHECK(gb_paint_prepare(geometry, &source, 37, 23, 64 * 1024 * 1024, &paint, nullptr) == 0);
    struct gb_hit_image *images[] = {ht_image(paint, GB_HIT_LINEAR, (UINT64_C(1) << 40) + count),
                                     ht_image(paint, GB_HIT_ORDERED, (UINT64_C(1) << 40) + count)};
    for (unsigned point = 0; point < 1003; ++point) {
        double x = point == 1002 ? width : width * point / 1002.0;
        bool found = x < width;
        uint64_t expected = found ? s.sources[0] : UINT64_MAX;
        for (uint32_t rank = 0; rank < children; ++rank) {
            uint64_t node = order[rank];
            struct gb_geometry_box box;
            CHECK(gb_geometry_frame_box(geometry, node, &box) == 0);
            if (x >= fmax(0, box.x) && x < fmin(width, box.x + box.width) && box.height > 5)
                expected = s.sources[node];
        }
        for (unsigned i = 0; i < 2; ++i) {
            uint64_t hit = UINT64_MAX;
            CHECK(gb_hit_image_query(images[i], x, 5, &hit) == (int)found && hit == expected);
        }
    }
    gb_paint_frame_release(paint);
    gb_geometry_frame_release(geometry);
    CHECK(!s.references);
    free(s.sources);
    free(s.parents);
    free(s.offsets);
    free(s.children);
    free(s.profiles);
    free(s.kinds);
    free(planes);
    for (unsigned i = 0; i < 2; ++i) {
        uint64_t hit;
        CHECK(gb_hit_image_query(images[i], width / 2, 5, &hit) == 1);
        gb_hit_image_release(images[i]);
    }
}
static int ht_copy_fd(const void *bytes, size_t length, bool seals)
{
    int fd = memfd_create("hit-corruption", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
    CHECK(fd >= 0 && write(fd, bytes, length) == (ssize_t)length);
    if (seals)
        CHECK(fcntl(fd, F_ADD_SEALS, F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_WRITE | F_SEAL_SEAL) ==
              0);
    return fd;
}
static void test_hit(void)
{
    // Nested control ranges include the node's own commands and all its
    // children. The final sibling belongs to the root alone. Check at
    // the producer boundary before either renderer has seen the stream.
    {
        struct paint_layout layout;
        struct gb_geometry_frame *geometry = paint_geometry_variant(&layout, 13);
        struct paint_content content;
        content_init(&content, "glass");
        struct gb_paint_source source = content_source(&content);
        struct gb_paint_frame *paint = nullptr;
        CHECK(!gb_paint_prepare(geometry, &source, 31, 17, 1 << 20, &paint, nullptr));
        CHECK(gb_paint_material_count(paint) == 5);
        pt_inspect(paint);
        size_t len;
        (void)gb_paint_frame_commands(paint, &len);
        CHECK(len == 9 * sizeof(struct gb_paint_rect));
        unsigned offsets[5][2] = {{0, 9}, {1, 6}, {1, 4}, {4, 6}, {6, 9}};
        for (uint32_t i = 0; i < 5; ++i) {
            struct gb_material_content span = gb_paint_material_content(paint, i);
            CHECK(span.begin == offsets[i][0] * sizeof(struct gb_paint_rect) &&
                  span.end == offsets[i][1] * sizeof(struct gb_paint_rect));
        }
        CHECK(!gb_paint_material_content(paint, 5).end);
        gb_paint_frame_release(paint);
        gb_geometry_frame_release(geometry);
        content_destroy(&content);
    }
    for (unsigned interactive = 0; interactive < 2; ++interactive) {
        struct paint_layout layout;
        struct gb_geometry_frame *geometry = paint_geometry_variant(&layout, 12);
        struct paint_content content;
        content_init(&content, "glass");
        struct gb_paint_source source = content_source(&content);
        source.hit_test = interactive != 0;
        struct gb_paint_frame *paint = nullptr;
        CHECK(!gb_paint_prepare(geometry, &source, 31, 17, 1 << 20, &paint, nullptr));
        CHECK(gb_paint_material_count(paint) == 2);
        struct gb_hit_image *mapped = ht_image(paint, GB_HIT_ORDERED, 5);
        uint32_t count;
        const struct gb_material_box *items = gb_hit_image_materials(mapped, &count);
        CHECK(count == 2 && items[0].source == 1 && items[1].source == 4 && items[0].radius == -1 &&
              items[1].radius == 0 && gb_hit_image_material_only(mapped) == !interactive &&
              !memcmp(items, gb_paint_material_boxes(paint), count * sizeof(*items)));
        struct gb_hit_target target;
        CHECK(gb_hit_image_target(mapped, 0, &target) == (interactive ? 0 : -EINVAL));
        gb_hit_image_release(mapped);
        gb_paint_frame_release(paint);
        gb_geometry_frame_release(geometry);
        content_destroy(&content);
    }
    for (unsigned variant = 0; variant <= 7; ++variant) {
        if (variant == 2 || variant == 3)
            continue;
        struct paint_layout layout;
        struct gb_geometry_frame *geometry = paint_geometry_variant(&layout, variant);
        struct paint_content content;
        content_init(&content, "hit");
        struct gb_paint_source source = content_source(&content);
        source.hit_test = true;
        struct gb_paint_frame *paint = nullptr;
        CHECK(gb_paint_prepare(geometry, &source, 31, 17, 1 << 20, &paint, nullptr) == 0);
        CHECK(gb_paint_frame_hit_count(paint) == (variant == 1 ? 2 : 5));
        struct gb_hit_image *images[] = {ht_image(paint, GB_HIT_LINEAR, 5),
                                         ht_image(paint, GB_HIT_ORDERED, 5)};
        for (unsigned i = 0; i < 2; ++i)
            for (uint64_t box = 0; box < 5; ++box) {
                struct gb_hit_target captured;
                struct gb_geometry_box original;
                CHECK(gb_hit_image_target(images[i], box, &captured) == 0 &&
                      gb_geometry_frame_box(geometry, box, &original) == 0 &&
                      captured.source == box &&
                      !memcmp(&captured.geometry, &original, sizeof(original)));
            }
        gb_paint_frame_release(paint);
        gb_geometry_frame_release(geometry);
        content_destroy(&content);
        CHECK(!layout.references);
        const double xs[] = {-1, 0, 0.3, 0.4, 39.9, 40, 40.3, 40.4, 59.9, 60, 99.9, 100};
        const double ys[] = {-1, 0, 19.9, 20, 39.9, 40};
        for (size_t x = 0; x < sizeof(xs) / sizeof(*xs); ++x)
            for (size_t y = 0; y < sizeof(ys) / sizeof(*ys); ++y) {
                double origin = variant >= 6 ? 0.4 : 0;
                bool found = xs[x] >= origin && xs[x] < (variant == 1 ? 60 : 100) && ys[y] >= 0 &&
                             ys[y] < 40;
                uint64_t expected = variant == 1 || xs[x] >= 40 + origin ? 4 : ys[y] < 20 ? 2 : 3;
                for (unsigned i = 0; i < 2; ++i) {
                    uint64_t hit = UINT64_MAX;
                    CHECK(gb_hit_image_query(images[i], xs[x], ys[y], &hit) == (int)found &&
                          hit == (found ? expected : UINT64_MAX));
                }
            }
        for (unsigned i = 0; i < 2; ++i) {
            uint64_t hit = 9;
            CHECK(gb_hit_image_query(images[i], (double)NAN, 0, &hit) == -EINVAL && hit == 9);
            gb_hit_image_acquire(images[i]);
            gb_hit_image_release(images[i]);
            gb_hit_image_release(images[i]);
        }
    }
    static const uint32_t counts[] = {1, 7, 8, 9, 23, 24, 25, 63, 64, 65, 513};
    for (size_t i = 0; i < sizeof(counts) / sizeof(*counts); ++i) {
        ht_stars(counts[i], false);
        ht_stars(counts[i], true);
    }
    /* corruptions */
    {
        struct paint_layout layout;
        struct gb_geometry_frame *geometry = paint_geometry(&layout);
        struct paint_content content;
        content_init(&content, "hit");
        struct gb_paint_source source = content_source(&content);
        source.hit_test = true;
        struct gb_paint_frame *paint = nullptr;
        CHECK(gb_paint_prepare(geometry, &source, 31, 17, 1 << 20, &paint, nullptr) == 0);
        int fd = -1;
        CHECK(gb_hit_image_prepare(&fd, paint, 17, GB_HIT_ORDERED, 1) == -ENOSPC && fd == -1);
        CHECK(gb_hit_image_prepare(&fd, paint, 17, GB_HIT_ORDERED, 1 << 20) == 0);
        struct stat st;
        CHECK(fstat(fd, &st) == 0 && st.st_size == 520);
        size_t size = (size_t)st.st_size;
        uint8_t *original = malloc(size), *copy = malloc(size);
        CHECK(original && copy && pread(fd, original, size, 0) == (ssize_t)size && close(fd) == 0);
        struct gb_hit_context context = {
            .scene = 31, .geometry = 17, .sources = 5, .boxes = 5, .width = 100, .height = 40};
        for (unsigned scenario = 0; scenario < 19; ++scenario) {
            memcpy(copy, original, size);
            int expected = -EPROTO;
            double invalid = (double)NAN;
            switch (scenario) {
            case 0:
                gb_put_u32(copy, 0);
                break;
            case 1:
                gb_put_u32(copy + 4, 8);
                break;
            case 2:
                gb_put_u64(copy + 8, size - 1);
                break;
            case 3:
                gb_put_u64(copy + 16, 32);
                break;
            case 4:
                gb_put_u64(copy + 24, 18);
                break;
            case 5:
                gb_put_u64(copy + 32, UINT64_MAX);
                expected = -EOVERFLOW;
                break;
            case 6:
                memcpy(copy + 56, &invalid, 8);
                break;
            case 7:
                gb_put_u64(copy + 72, 1);
                break;
            case 8:
                gb_put_u32(copy + 280, 5);
                break;
            case 9:
                memcpy(copy + 304, &invalid, 8);
                break;
            case 10:
                invalid = 101;
                memcpy(copy + 320, &invalid, 8);
                break;
            case 11:
                invalid = 99;
                memcpy(copy + 504, &invalid, 8);
                break;
            case 12:
                expected = -EPERM;
                break;
            case 13:
                gb_put_u64(copy + 40, 4);
                break;
            case 14:
                gb_put_u64(copy + 48, 6);
                break;
            case 15:
                gb_put_u32(copy + 464, 5);
                break;
            case 16:
                invalid = -1;
                memcpy(copy + 96, &invalid, 8);
                break;
            case 17:
                gb_put_u64(copy + 112, 2);
                break;
            case 18:
                gb_put_u64(copy + 112, GB_GEOMETRY_HIDDEN);
                break;
            }
            int bad = ht_copy_fd(copy, size, scenario != 12);
            struct gb_hit_image *out = (void *)(uintptr_t)1;
            CHECK(gb_hit_image_map(&out, bad, &context, 1 << 20) == expected &&
                  out == (void *)(uintptr_t)1 && close(bad) == 0);
        }
        for (unsigned wide = 1; wide <= 3; ++wide) {
            bool sources_wide = (wide & 1) != 0, frames_wide = (wide & 2) != 0;
            size_t clips = sources_wide ? 320 : 304, indexes = clips + 160,
                   nodes = (indexes + (frames_wide ? 40u : 20u) + 7) & ~(size_t)7,
                   length = nodes + 32;
            uint8_t *grown = calloc(1, length);
            CHECK(grown != nullptr);
            memcpy(grown, original, 280);
            gb_put_u32(grown + 4, 1u | (sources_wide ? 2u : 0u) | (frames_wide ? 4u : 0u));
            gb_put_u64(grown + 8, length);
            for (unsigned i = 0; i < 5; ++i) {
                uint64_t source_id = sources_wide ? (UINT64_C(1) << 40) + i : i;
                if (sources_wide)
                    gb_put_u64(grown + 280 + i * 8, source_id);
                else
                    gb_put_u32(grown + 280 + i * 4, i);
                uint32_t frame_id = gb_get_u32(original + 464 + i * 4);
                if (frames_wide)
                    gb_put_u64(grown + indexes + i * 8, frame_id);
                else
                    gb_put_u32(grown + indexes + i * 4, frame_id);
            }
            memcpy(grown + clips, original + 304, 160);
            memcpy(grown + nodes, original + 488, 32);
            int widened = ht_copy_fd(grown, length, true);
            struct gb_hit_context expected = context;
            expected.sources = sources_wide ? (UINT64_C(1) << 40) + 5 : 5;
            struct gb_hit_image *mapped = nullptr;
            uint64_t hit, box;
            CHECK(gb_hit_image_map(&mapped, widened, &expected, 1 << 20) == 0 &&
                  close(widened) == 0 && gb_hit_image_locate(mapped, 80, 5, &box) == 1 &&
                  box == 4 && gb_hit_image_query(mapped, 80, 5, &hit) == 1 &&
                  hit == (sources_wide ? (UINT64_C(1) << 40) + 4 : 4));
            gb_hit_image_release(mapped);
            free(grown);
        }
        free_sized(copy, size);
        free_sized(original, size);
        gb_paint_frame_release(paint);
        source.hit_test = false;
        paint = nullptr;
        CHECK(gb_paint_prepare(geometry, &source, 31, 17, 1 << 20, &paint, nullptr) == 0 &&
              gb_paint_frame_hit_count(paint) == 0);
        for (unsigned strategy = 0; strategy < 2; ++strategy) {
            struct gb_hit_image *empty = ht_image(paint, (enum gb_hit_index)strategy, 5);
            uint64_t hit = 9;
            CHECK(!gb_hit_image_count(empty) && !gb_hit_image_query(empty, 0, 0, &hit) && hit == 9);
            gb_hit_image_release(empty);
        }
        gb_paint_frame_release(paint);
        gb_geometry_frame_release(geometry);
        content_destroy(&content);
    }
    /* padding_only */
    {
        struct gb_paint_frame *frames[2] = {};
        struct gb_hit_bounds regions[2];
        struct paint_layout layouts[2];
        struct paint_content content;
        content_init(&content, "padding");
        struct gb_paint_source source = content_source(&content);
        source.hit_test = true;
        for (unsigned i = 0; i < 2; ++i) {
            struct gb_geometry_frame *geometry = paint_geometry_variant(&layouts[i], 8 + i);
            CHECK(gb_paint_prepare(geometry, &source, 41, i + 1, 1 << 20, &frames[i], nullptr) ==
                      0 &&
                  gb_paint_frame_hit_count(frames[i]) == 1);
            struct gb_hit_image *mapped = ht_image(frames[i], GB_HIT_ORDERED, 5);
            struct gb_hit_target target;
            CHECK(gb_hit_image_target(mapped, 0, &target) == 0 && !target.geometry.flags &&
                  target.geometry.width == 100 && target.geometry.padding[3] == (i ? 7 : 5));
            for (uint64_t child = 1; child < 5; ++child)
                CHECK(gb_hit_image_target(mapped, child, &target) == 0 && target.source == child &&
                      target.geometry.flags == GB_GEOMETRY_HIDDEN);
            int fd = -1;
            CHECK(gb_hit_image_prepare(&fd, frames[i], i + 1, GB_HIT_ORDERED, 1 << 20) == 0);
            struct stat st;
            CHECK(fstat(fd, &st) == 0 && st.st_size == 408);
            uint8_t bad_bytes[408];
            CHECK(pread(fd, bad_bytes, sizeof(bad_bytes), 0) == (ssize_t)sizeof(bad_bytes) &&
                  close(fd) == 0);
            memcpy(&regions[i], bad_bytes + 336, sizeof(regions[i]));
            double bad_padding = -1;
            memcpy(bad_bytes + 304, &bad_padding, sizeof(bad_padding));
            fd = ht_copy_fd(bad_bytes, sizeof(bad_bytes), true);
            struct gb_hit_context context = {.scene = 41,
                                             .geometry = i + 1,
                                             .sources = 5,
                                             .boxes = 5,
                                             .width = 100,
                                             .height = 40};
            struct gb_hit_image *unchanged = mapped;
            CHECK(gb_hit_image_map(&mapped, fd, &context, 1 << 20) == -EPROTO &&
                  mapped == unchanged && close(fd) == 0);
            gb_hit_image_release(mapped);
            gb_geometry_frame_release(geometry);
        }
        CHECK(!memcmp(&regions[0], &regions[1], sizeof(regions[0])));
        CHECK(!gb_paint_frame_same_hits(frames[0], frames[1]));
        gb_paint_frame_release(frames[0]);
        gb_paint_frame_release(frames[1]);
        CHECK(!layouts[0].references && !layouts[1].references);
        content_destroy(&content);
    }
}

/* ---- 20. scene_image_test + 21. scene_pixel_test + 22. scene_resources --- */
static unsigned si_descriptors(void)
{
    DIR *directory = opendir("/proc/self/fd");
    CHECK(directory != nullptr);
    unsigned n = 0;
    while (readdir(directory))
        ++n;
    CHECK(closedir(directory) == 0);
    return n;
}
static int si_sealed(const uint8_t *bytes, size_t size, bool immutable)
{
    int fd = memfd_create("scene-corruption", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
    CHECK(fd >= 0 && write(fd, bytes, size) == (ssize_t)size);
    if (immutable)
        CHECK(fcntl(fd, F_ADD_SEALS, F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_WRITE | F_SEAL_SEAL) ==
              0);
    return fd;
}
static void si_verify(struct gb_scene_image *image, const struct gb_scene_image_source *source)
{
    const struct gb_layout_input *input = gb_scene_image_layout(image);
    CHECK(input->count == source->layout.count);
    CHECK(gb_scene_image_paint(image).hit_test == source->hit_test);
    for (uint64_t i = 0; i < input->count; ++i) {
        struct gb_layout_node original, loaded;
        CHECK(gb_layout_input_node(&source->layout, i, &original) == 0 &&
              gb_layout_input_node(input, i, &loaded) == 0 && original.kind == loaded.kind &&
              original.parent == loaded.parent && original.source == loaded.source &&
              original.children == loaded.children &&
              !memcmp(original.style, loaded.style, sizeof(*loaded.style)));
        struct gb_layout_children a, b;
        gb_layout_input_children(&source->layout, i, &original, &a);
        gb_layout_input_children(input, i, &loaded, &b);
        for (uint64_t child = 0; child <= original.children; ++child)
            CHECK(gb_layout_input_next(&source->layout, &a) == gb_layout_input_next(input, &b));
        struct gb_scene_image_item expected;
        CHECK(scene_item(source->owner, i, original.source, &expected) == 0);
        const struct gb_text_run *text = gb_scene_image_text(image, i);
        if (i < 2)
            CHECK(!text);
        else {
            struct gb_text_style style;
            CHECK(text && text->identity == expected.identity &&
                  text->text.length == expected.text.length &&
                  !memcmp(text->text.data, expected.text.data, text->text.length) &&
                  gb_text_profile_decode(text->profile, &style) == 0 &&
                  style.size == scene_font(source->owner, expected.font)->size);
        }
    }
    CHECK(gb_scene_image_text(image, 2)->profile.data ==
          gb_scene_image_text(image, 4)->profile.data);
}
static void si_corruptions(int fd, bool implicit)
{
    struct stat st;
    CHECK(fstat(fd, &st) == 0);
    size_t size = (size_t)st.st_size;
    uint8_t *original = malloc(size), *copy = malloc(size);
    CHECK(original && copy && pread(fd, original, size, 0) == (ssize_t)size);
    const size_t profile_plane = implicit ? 168 : 160, run_plane = implicit ? 192 : 184,
                 kinds = implicit ? 212 : 204, boxes = implicit ? 240 : 232,
                 fonts = boxes + 5 * sizeof(struct gb_box_style), texts = fonts + 32;
    CHECK(gb_get_u32(original) == 0x34495347 && gb_get_u64(original + 32) == 5 &&
          gb_get_u64(original + 40) == 5 && gb_get_u64(original + 48) == 3 &&
          gb_get_u64(original + 56) == 2);
    for (unsigned scenario = 0; scenario < 18; ++scenario) {
        memcpy(copy, original, size);
        int expected = -EPROTO;
        switch (scenario) {
        case 0:
            gb_put_u32(copy + 4, 8);
            break;
        case 1:
            gb_put_u64(copy + 32, UINT64_MAX);
            break;
        case 2:
            gb_put_u32(copy + 4, gb_get_u32(copy + 4) | 1);
            gb_put_u64(copy + 40, UINT64_MAX);
            expected = -EOVERFLOW;
            break;
        case 3:
            gb_put_u64(copy + 8, size - 1);
            break;
        case 4:
            gb_put_u32(copy + 96, 1);
            break;
        case 5:
            gb_put_u32(copy + 144, implicit ? 4 : 1);
            if (!implicit)
                gb_put_u32(copy + 148, 1);
            break;
        case 6:
            copy[kinds] |= 16;
            break;
        case 7:
            copy[kinds + 3] = GB_VIEW_IMAGE;
            break;
        case 8:
            gb_put_u32(copy + profile_plane + 4, 5);
            break;
        case 9:
            gb_put_u32(copy + run_plane + 12, 0);
            break;
        case 10:
            gb_put_u64(copy + fonts, size);
            break;
        case 11:
            gb_put_u32(copy + gb_get_u64(copy + fonts), 0);
            break;
        case 12:
            gb_put_u64(copy + texts, 0);
            expected = -EINVAL;
            break;
        case 13:
            gb_put_u64(copy + texts + 32, UINT64_MAX);
            expected = -EINVAL;
            break;
        case 14:
            copy[gb_get_u64(copy + texts + 16)] = 0xff;
            expected = -EILSEQ;
            break;
        case 15:
            gb_put_u64(copy + texts + 8, 2);
            break;
        case 16:
            gb_put_u64(copy + boxes + offsetof(struct gb_box_style, units), UINT64_MAX);
            expected = -EINVAL;
            break;
        case 17:
            copy[boxes + offsetof(struct gb_box_style, ext_tag)] = 1;
            expected = -EINVAL;
            break;
        }
        int broken = si_sealed(copy, size, true);
        struct gb_scene_image *image = (void *)(uintptr_t)1;
        struct gb_scene_image_error error;
        int r = gb_scene_image_map(&image, broken, 1 << 20, &error);
        CHECK(r == expected && error.error == expected && image == (void *)(uintptr_t)1 &&
              close(broken) == 0);
    }
    int mut_fd = si_sealed(original, size, false);
    struct gb_scene_image *image = nullptr;
    CHECK(gb_scene_image_map(&image, mut_fd, 1 << 20, nullptr) == -EPERM && !image &&
          close(mut_fd) == 0);
    free_sized(copy, size);
    free_sized(original, size);
}
static void si_exported(struct gb_scene_image *image)
{
    const struct gb_layout_input *input = gb_scene_image_layout(image);
    uint8_t *seen = calloc((size_t)input->count, 1);
    CHECK(seen && input->count);
    seen[0] = 1;
    for (uint64_t i = 0; i < input->count; ++i) {
        struct gb_layout_node node;
        CHECK(gb_layout_input_node(input, i, &node) == 0 && node.children < input->count);
        struct gb_layout_children children;
        gb_layout_input_children(input, i, &node, &children);
        for (uint64_t n = 0; n < node.children; ++n) {
            uint64_t child = gb_layout_input_next(input, &children);
            struct gb_layout_node nested;
            CHECK(child > i && child < input->count && !seen[child] &&
                  gb_layout_input_node(input, child, &nested) == 0 && nested.parent == i);
            seen[child] = 1;
        }
        CHECK(gb_layout_input_next(input, &children) == UINT64_MAX);
        const struct gb_text_run *text = gb_scene_image_text(image, i);
        CHECK(node.kind == GB_VIEW_TEXT ? text && !gb_text_run_validate(text) : !text);
        if (text)
            for (uint64_t earlier = 0; earlier < i; ++earlier) {
                const struct gb_text_run *other = gb_scene_image_text(image, earlier);
                CHECK(!other || text->identity != other->identity);
            }
    }
    for (uint64_t i = 0; i < input->count; ++i)
        CHECK(seen[i]);
    free(seen);
}
static void si_mutations(int fd)
{
    struct stat st;
    CHECK(fstat(fd, &st) == 0);
    size_t size = (size_t)st.st_size;
    uint8_t *bytes = malloc(size);
    CHECK(bytes && pread(fd, bytes, size, 0) == (ssize_t)size);
    for (size_t at = 0; at < size; ++at) {
        for (unsigned bit = 0; bit < 8; ++bit) {
            bytes[at] ^= (uint8_t)(1u << bit);
            int changed = si_sealed(bytes, size, true);
            struct gb_scene_image *image = nullptr;
            int r = gb_scene_image_map(&image, changed, 1 << 20, nullptr);
            CHECK(close(changed) == 0);
            if (!r) {
                si_exported(image);
                gb_scene_image_release(image);
            } else
                CHECK(!image && r < 0);
            bytes[at] ^= (uint8_t)(1u << bit);
        }
    }
    free_sized(bytes, size);
}
static void test_scene_image(void)
{
    unsigned before = si_descriptors();
    for (unsigned mode = 0; mode < 4; ++mode) {
        struct paint_layout layout;
        struct gb_geometry_frame *frame = paint_geometry_variant(&layout, mode & 1 ? 4 : 0);
        struct scene_content content = make_scene_content();
        struct gb_scene_image_source source = scene_source(frame, &content);
        source.hit_test = (mode & 2) != 0;
        uint64_t planes[5][6] = {};
        if (mode & 2) {
            const void *old[] = {source.layout.sources, source.layout.parents,
                                 source.layout.offsets, source.layout.children,
                                 source.layout.profiles};
            for (unsigned p = 0; p < 5; ++p) {
                unsigned count = p == 2 && !source.layout.implicit   ? 6
                                 : p == 3 && !source.layout.implicit ? 4
                                                                     : 5;
                for (unsigned i = 0; i < count; ++i)
                    planes[p][i] = ((const uint32_t *)old[p])[i];
            }
            planes[0][4] = UINT64_C(1) << 40;
            source.layout.sources = planes[0];
            source.layout.parents = planes[1];
            source.layout.offsets = planes[2];
            source.layout.children = planes[3];
            source.layout.profiles = planes[4];
            source.layout.wide = true;
        }
        int fd = -1;
        struct gb_scene_image_error error;
        CHECK(gb_scene_image_prepare(&fd, &source, 17, 3, 1 << 20, &error) == 0 && fd >= 0 &&
              !error.error);
        struct gb_scene_image *image = nullptr;
        CHECK(gb_scene_image_map(&image, fd, 1 << 20, &error) == 0 &&
              gb_scene_image_id(image) == 17 && gb_scene_image_revision(image) == 3);
        si_verify(image, &source);
        struct gb_scene_image *rejected = nullptr;
        CHECK(gb_scene_image_map(&rejected, fd, gb_scene_image_allocation(image) - 1, nullptr) ==
                  -ENOSPC &&
              !rejected);
        if (mode < 2)
            si_corruptions(fd, source.layout.implicit);
        if (!mode)
            si_mutations(fd);
        CHECK(close(fd) == 0);
        gb_geometry_frame_release(frame);
        CHECK(!layout.references);
        struct gb_geometry_state *state;
        CHECK(gb_geometry_state_create(&state, gb_scene_image_layout(image), 1 << 20) == 0);
        gb_scene_image_release(image);
        gb_geometry_state_destroy(&state);
    }
    CHECK(si_descriptors() == before);
}

static struct gb_scene_image *sp_mapped(struct pixel_scene_content *content, int *fd)
{
    struct gb_scene_image_source source = pixel_scene_source(content);
    CHECK(!gb_scene_image_prepare(fd, &source, 17, 1, 1 << 20, nullptr));
    struct gb_scene_image *image = nullptr;
    CHECK(!gb_scene_image_map(&image, *fd, 1 << 20, nullptr));
    return image;
}
static void test_scene_pixel(void)
{
    struct gb_pixel_pool *pool;
    CHECK(!gb_pixel_pool_create(&pool, 1 << 20, 8));
    size_t baseline = gb_pixel_pool_usage(pool).bytes;
    struct gb_pixel_asset *asset = pixel_scene_asset(pool);
    struct pixel_scene_content content = {.references = {{123, 0}, {123, 1}}};
    int fd;
    struct gb_scene_image *image = sp_mapped(&content, &fd);
    {
        uint8_t bytes[600];
        CHECK(pread(fd, bytes, sizeof(bytes), 0) == sizeof(bytes) &&
              gb_get_u64(bytes + 8) == sizeof(bytes));
        for (unsigned scenario = 0; scenario < 9; ++scenario) {
            uint8_t copy[sizeof(bytes)];
            memcpy(copy, bytes, sizeof(bytes));
            switch (scenario) {
            case 0:
                gb_put_u32(copy, 0x32495347);
                break;
            case 1:
                gb_put_u64(copy + 64, 0);
                break;
            case 2:
                gb_put_u64(copy + 64, 4);
                break;
            case 3:
                gb_put_u64(copy + 568, 0);
                gb_put_u32(copy + 576, 1);
                break;
            case 4:
                gb_put_u32(copy + 580, 1);
                break;
            case 5:
                gb_put_u32(copy + 156, 1);
                break;
            case 6:
                gb_put_u32(copy + 160, 0);
                break;
            case 7:
                copy[165] = GB_VIEW_TEXT;
                break;
            case 8:
                gb_put_u32(copy + 108, 1);
                break;
            }
            int broken = memfd_create("scene-pixel-fault", MFD_CLOEXEC | MFD_ALLOW_SEALING);
            CHECK(broken >= 0 && write(broken, copy, sizeof(copy)) == sizeof(copy) &&
                  !fcntl(broken, F_ADD_SEALS,
                         F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_WRITE | F_SEAL_SEAL));
            struct gb_scene_image *bad = (void *)(uintptr_t)1;
            CHECK(gb_scene_image_map(&bad, broken, 1 << 20, nullptr) == -EPROTO &&
                  bad == (void *)(uintptr_t)1 && !close(broken));
        }
    }
    CHECK(!close(fd) && gb_scene_image_pixel_count(image) == 2);
    struct gb_scene_pixel_reference reference;
    CHECK(!gb_scene_image_pixel_reference(image, 1, &reference) && reference.resource == 123 &&
          reference.representation == 1 &&
          gb_scene_image_pixel_reference(image, 2, &reference) == -EINVAL);
    struct gb_paint_item item;
    struct gb_paint_source paint = gb_scene_image_paint(image);
    CHECK(paint.item(paint.owner, 0, 0, &item) == -EAGAIN && !gb_scene_image_pixels(image, 1) &&
          !gb_scene_image_text(image, 1));
    CHECK(gb_scene_image_bind_pixel(image, 1, asset) == -EINVAL &&
          !gb_scene_image_bind_pixel(image, 0, asset) && !gb_scene_image_pixels(image, 1) &&
          gb_scene_image_bind_pixel(image, 0, asset) == -EINVAL);
    gb_scene_image_acquire(image);
    CHECK(gb_scene_image_bind_pixel(image, 1, asset) == -EINVAL);
    gb_scene_image_release(image);
    CHECK(!gb_scene_image_bind_pixel(image, 1, asset) && !paint.item(paint.owner, 1, 41, &item) &&
          item.image && item.image->asset == asset && !item.image->representation &&
          !gb_scene_image_pixels(image, 0));
    const struct gb_image_run *second = gb_scene_image_pixels(image, 2);
    CHECK(second && second->asset == asset && second->representation == 1);
    gb_pixel_asset_release(asset);
    struct gb_pixel_representation pixels;
    CHECK(!gb_pixels_at(gb_pixel_asset_family(second->asset), second->representation, &pixels) &&
          pixels.ordinal == 1 && pixels.width == 1 && pixels.height == 1 &&
          pixels.pixels[1] == 255);
    CHECK(gb_pixel_pool_set_limit(pool, baseline) == -ENOSPC);
    gb_scene_image_release(image);
    CHECK(gb_pixel_pool_usage(pool).bytes == baseline && !gb_pixel_pool_usage(pool).files &&
          !gb_pixel_pool_set_limit(pool, baseline) && !gb_pixel_pool_set_limit(pool, 1 << 20));
    asset = pixel_scene_asset(pool);
    content.references[1].representation = 3;
    image = sp_mapped(&content, &fd);
    CHECK(!close(fd) && !gb_scene_image_bind_pixel(image, 0, asset) &&
          gb_scene_image_bind_pixel(image, 1, asset) == -ERANGE &&
          !gb_scene_image_pixels(image, 1));
    gb_pixel_asset_release(asset);
    gb_scene_image_release(image);
    CHECK(gb_pixel_pool_usage(pool).bytes == baseline && !gb_pixel_pool_usage(pool).files);
    content.references[0] = content.references[1] = (struct gb_scene_pixel_reference){};
    image = sp_mapped(&content, &fd);
    CHECK(!close(fd) && !gb_scene_image_bind_pixel(image, 0, nullptr) &&
          !gb_scene_image_bind_pixel(image, 1, nullptr));
    paint = gb_scene_image_paint(image);
    CHECK(gb_scene_image_pixels(image, 1) && !gb_scene_image_pixels(image, 1)->asset &&
          !paint.item(paint.owner, 1, 41, &item) && !item.image);
    gb_scene_image_release(image);
    gb_pixel_pool_release(pool);
}

static void sr_drain(struct gb_scene_resources *r)
{
    while (gb_scene_resources_progress(r, 1)) {
    }
}
static struct gb_scene_imports *sr_claim(struct gb_scene_resources *r, struct gb_pixel_asset *a,
                                         uint64_t *name)
{
    struct gb_scene_imports *p;
    CHECK(!gb_scene_imports_begin(r, 1, &p) && !gb_scene_imports_append(p, a));
    uint64_t n;
    const uint64_t *names = gb_scene_imports_names(p, &n);
    CHECK(n == 1 && names && names[0]);
    *name = names[0];
    gb_scene_imports_encoded(p);
    return p;
}
static void test_scene_resources(void)
{
    struct gb_epoch_allocator epochs;
    gb_epoch_init(&epochs, 37);
    struct gb_scene_resources *r;
    CHECK(!gb_scene_resources_create(&r, &epochs, 1 << 20));
    size_t base = gb_scene_resources_bytes(r);
    struct gb_pixel_pool *pool;
    CHECK(!gb_pixel_pool_create(&pool, 1 << 18, 8));
    struct gb_pixel_asset *a = pixel_scene_asset(pool), *b = pixel_scene_asset(pool),
                          *c = pixel_scene_asset(pool);
    struct gb_scene_imports *p, *other = nullptr;
    CHECK(!gb_scene_imports_begin(r, 0, &p) && !p &&
          gb_scene_imports_begin(r, UINT64_MAX, &p) == -EOVERFLOW && !p);
    CHECK(!gb_scene_imports_begin(r, 5, &p) && !gb_scene_imports_append(p, a) &&
          gb_scene_imports_begin(r, 1, &other) == -EBUSY && !other);
    uint64_t count;
    CHECK(!gb_scene_imports_names(p, &count) && !count);
    gb_scene_imports_encoded(p);
    CHECK(!gb_scene_imports_append(p, nullptr) && !gb_scene_imports_append(p, b) &&
          !gb_scene_imports_append(p, a) && !gb_scene_imports_append(p, c));
    const uint64_t *names = gb_scene_imports_names(p, &count);
    CHECK(names && count == 5 && !names[1] && names[0] == names[3] && names[0] != names[2] &&
          names[2] != names[4]);
    uint64_t an = names[0], bn = names[2], cn = names[4], n;
    size_t full = gb_scene_resources_bytes(r);
    gb_scene_imports_encoded(p);
    CHECK(full - gb_scene_resources_bytes(r) == 5 * sizeof(uint64_t));
    other = sr_claim(r, a, &n);
    CHECK(n == an);
    struct gb_pixel_transfer transfer;
    CHECK(gb_scene_imports_load(other, 1, &transfer) == 1 && transfer.name == an &&
          transfer.fd == gb_pixel_asset_fd(a) && gb_scene_resources_drop(r, &transfer) == -EBUSY &&
          gb_scene_resources_complete(r, bn, 0) == -ESTALE &&
          gb_scene_imports_load(p, 1, &transfer) == -EBUSY);
    gb_scene_imports_release(&other);
    sr_drain(r);
    CHECK(!gb_scene_resources_complete(r, an, 0) && gb_scene_imports_load(p, 1, &transfer) == 2 &&
          gb_scene_imports_load(p, 1, &transfer) == 1 && transfer.name == bn &&
          !gb_scene_resources_complete(r, bn, -ENOSPC));
    CHECK(gb_scene_imports_load(p, 1, &transfer) == 1 && transfer.name == bn &&
          !gb_scene_resources_complete(r, bn, 0) && gb_scene_imports_load(p, 1, &transfer) == 2 &&
          gb_scene_imports_load(p, 1, &transfer) == 1 && transfer.name == cn &&
          !gb_scene_resources_complete(r, cn, 0) && !gb_scene_imports_load(p, 1, &transfer));
    other = sr_claim(r, b, &n);
    CHECK(n == bn && !gb_scene_imports_load(other, 1, &transfer));
    gb_scene_imports_release(&p);
    CHECK(gb_scene_resources_progress(r, 1));
    p = sr_claim(r, c, &n);
    CHECK(n == cn && !gb_scene_imports_load(p, 1, &transfer));
    sr_drain(r);
    CHECK(gb_scene_resources_drop(r, &transfer) == 1 && transfer.name == an && transfer.fd < 0);
    struct gb_scene_imports *replacement = sr_claim(r, a, &n);
    CHECK(n != an && gb_scene_resources_complete(r, n, 0) == -ESTALE &&
          !gb_scene_resources_complete(r, an, 0) &&
          gb_scene_imports_load(replacement, 1, &transfer) == 1 && transfer.name == n);
    gb_scene_imports_release(&replacement);
    gb_scene_imports_release(&other);
    gb_scene_imports_release(&p);
    sr_drain(r);
    CHECK(gb_scene_resources_destroy(&r) == -EBUSY);
    gb_pixel_asset_release(a);
    gb_pixel_asset_release(b);
    gb_pixel_asset_release(c);
    CHECK(!gb_scene_resources_complete(r, n, 0));
    uint64_t expected[] = {bn, cn, n};
    for (unsigned i = 0; i < 3; ++i)
        CHECK(gb_scene_resources_drop(r, &transfer) == 1 && transfer.name == expected[i] &&
              !gb_scene_resources_complete(r, transfer.name, 0));
    CHECK(!gb_scene_resources_drop(r, &transfer) && gb_scene_resources_bytes(r) == base &&
          !gb_pixel_pool_usage(pool).files && !gb_scene_resources_destroy(&r));

    gb_epoch_init(&epochs, UINT64_MAX);
    CHECK(!gb_scene_resources_create(&r, &epochs, 1 << 20) && !gb_scene_imports_begin(r, 3, &p));
    size_t partial = gb_scene_resources_bytes(r);
    a = pixel_scene_asset(pool);
    CHECK(!gb_scene_imports_append(p, nullptr) && gb_scene_imports_append(p, a) == -EOVERFLOW);
    gb_scene_imports_release(&p);
    sr_drain(r);
    CHECK(gb_scene_resources_bytes(r) == base && !gb_scene_resources_destroy(&r));
    gb_epoch_init(&epochs, 1);
    CHECK(!gb_scene_resources_create(&r, &epochs, partial) && !gb_scene_imports_begin(r, 3, &p) &&
          gb_scene_imports_append(p, a) == -ENOSPC && gb_scene_resources_destroy(&r) == -EBUSY);
    gb_scene_imports_release(&p);
    CHECK(!gb_scene_resources_destroy(&r));
    gb_pixel_asset_release(a);
    gb_pixel_pool_release(pool);
}

/* ---- 23. scene_wave1_test ------------------------------------------------ */
struct w1_env {
    struct gb_declarations *decl;
    struct gb_view_snapshot *vsnap;
    struct gb_style_engine *sengine;
    struct gb_style_sheet *sheet;
    struct gb_box_tree *btree;
    struct gb_presentation_program *pprog;
    struct gb_epoch_allocator epochs;
    struct gb_text_budget *tbudget;
    struct gb_presentation_state *pstate;
    struct gb_presentation_snapshot *psnap;
};
static struct gb_view_snapshot *w1_make_snapshot(struct gb_declarations *d, const char *name,
                                                 struct gb_epoch_allocator *epochs)
{
    uint32_t source = style_member(d, style_member(d, 0, "views"), name), view = 0;
    while (view < gb_declarations_view_count(d) && gb_declarations_view(d, view)->source != source)
        ++view;
    CHECK(view < gb_declarations_view_count(d));
    struct gb_view_program *p = nullptr;
    CHECK(gb_view_program_create(&p, d, 1 << 26, nullptr) == 0);
    uint32_t ns = gb_view_program_sources(p);
    if (!ns) {
        gb_view_program_release(p);
        return style_snapshot(d, name);
    }
    CHECK(ns <= 8);
    struct gb_view_input inputs[8] = {0};
    for (uint32_t i = 0; i < ns; ++i)
        inputs[i].owner = 77;
    struct gb_view_state *state = nullptr;
    CHECK(gb_view_state_create(&state, p, view, epochs, 1 << 26) == 0);
    CHECK(gb_view_state_begin(state, ns ? inputs : nullptr, ns) == 0);
    int r;
    do {
        r = gb_view_state_progress(state, 10000);
    } while (!r);
    CHECK(r == 1);
    struct gb_view_snapshot *s = gb_view_state_snapshot(state);
    gb_view_state_destroy(&state);
    gb_view_program_release(p);
    return s;
}
static void w1_env_init(struct w1_env *e, const char *kdl_src)
{
    memset(e, 0, sizeof(*e));
    gb_epoch_init(&e->epochs, 1);
    e->decl = style_compile(kdl_src);
    e->vsnap = w1_make_snapshot(e->decl, "main", &e->epochs);
    const struct gb_decl_output *dout = gb_declarations_output(e->decl, 0);
    uint32_t base_layers[2], base_cnt = 0;
    if (dout->style != GB_SCHEMA_NONE)
        base_layers[base_cnt++] = dout->style;
    struct gb_style_error sterr = {0};
    CHECK(gb_style_engine_create(&e->sengine, e->decl, base_cnt ? base_layers : nullptr, base_cnt,
                                 1 << 22) == 0);
    CHECK(gb_style_sheet_prepare(e->sengine, e->vsnap, &e->sheet, &sterr) == 0);
    CHECK(gb_box_tree_prepare(e->sheet, 1 << 20, &e->btree, &sterr) == 0);
    CHECK(gb_presentation_program_create(&e->pprog, e->btree, e->vsnap, 1 << 22, &sterr) == 0);
    CHECK(gb_text_budget_create(&e->tbudget, 1 << 20) == 0);
    CHECK(gb_presentation_state_create(&e->pstate, e->pprog, &e->epochs, e->tbudget, 4096,
                                       1 << 22) == 0);
    CHECK(gb_presentation_begin(e->pstate, e->vsnap) == 0);
    int pr;
    do {
        pr = gb_presentation_progress(e->pstate, 256);
    } while (!pr);
    CHECK(pr >= 1);
    e->psnap = gb_presentation_capture(e->pstate);
    CHECK(e->psnap != nullptr);
}
static void w1_env_destroy(struct w1_env *e)
{
    gb_presentation_snapshot_release(e->psnap);
    gb_presentation_state_destroy(&e->pstate);
    gb_text_budget_release(e->tbudget);
    gb_presentation_program_release(e->pprog);
    gb_box_tree_release(e->btree);
    gb_style_sheet_release(e->sheet);
    gb_style_engine_destroy(&e->sengine);
    gb_view_snapshot_release(e->vsnap);
    gb_declarations_destroy(&e->decl);
}
static struct gb_geometry_frame *w1_run_layout(const struct gb_scene_image *img, double w, double h)
{
    struct gb_geometry_state *gs = nullptr;
    CHECK(gb_geometry_state_create(&gs, gb_scene_image_layout(img), 1 << 22) == 0);
    CHECK(gb_geometry_begin(gs, nullptr, w, h, GB_LAYOUT_SCALE_1X) == 0);
    for (;;) {
        struct gb_geometry_query q;
        int r = gb_geometry_progress(gs, 256, &q);
        CHECK(r >= 0);
        if (r == 2)
            break;
        if (r == 1) {
            const struct gb_text_run *tr = gb_scene_image_text(img, q.node);
            const struct gb_image_run *ir = gb_scene_image_pixels(img, q.node);
            struct gb_geometry_measurement m = {0};
            if (tr) {
                double tw = (double)tr->text.length * 8.0;
                m = (struct gb_geometry_measurement){.content = {{8.0, tw, tw}, {16.0, 16.0, 16.0}},
                                                     .baseline = {0.0, 12.0}};
            } else if (ir && ir->asset) {
                struct gb_pixel_representation rep;
                CHECK(gb_pixels_at(gb_pixel_asset_family(ir->asset), 0, &rep) == 0);
                m = (struct gb_geometry_measurement){
                    .content = {{0, rep.width, rep.width}, {0, rep.height, rep.height}}};
            } else {
                CHECK(gb_provider_subtree_measure(gb_scene_image_provider(img, q.node), &m) == 0);
            }
            CHECK(gb_geometry_answer(gs, &q, &m) == 0);
        }
    }
    struct gb_geometry_frame *gf = gb_geometry_snapshot(gs);
    gb_geometry_state_destroy(&gs);
    return gf;
}
static void w1_put_f32_le(uint8_t *p, float v)
{
    uint32_t bits;
    memcpy(&bits, &v, sizeof(bits));
    gb_put_u32(p, bits);
}
static size_t w1_make_valid_gwp1(uint8_t *buf)
{
    const char *label = "Wasm!";
    uint32_t tlen = (uint32_t)strlen(label);
    memset(buf, 0, 256);
    gb_put_u32(buf + 0, GB_PROVIDER_SUBTREE_MAGIC);
    w1_put_f32_le(buf + 8, 20.0f);
    w1_put_f32_le(buf + 12, 64.0f);
    w1_put_f32_le(buf + 16, 120.0f);
    w1_put_f32_le(buf + 20, 16.0f);
    w1_put_f32_le(buf + 24, 24.0f);
    w1_put_f32_le(buf + 28, 32.0f);
    w1_put_f32_le(buf + 32, 0.0f);
    w1_put_f32_le(buf + 36, 14.0f);
    gb_put_u32(buf + 40, 2);
    gb_put_u32(buf + 44, 2);
    gb_put_u32(buf + 48, tlen);

    struct gb_provider_node nodes[2] = {{.parent = UINT32_MAX,
                                         .hit_id = 1,
                                         .x = 0,
                                         .y = 0,
                                         .width = 64,
                                         .height = 24,
                                         .radius = 4,
                                         .clip = 1},
                                        {.parent = 0,
                                         .hit_id = 2,
                                         .x = 4,
                                         .y = 2,
                                         .width = 56,
                                         .height = 20,
                                         .radius = 2,
                                         .clip = 0}};
    memcpy(buf + GB_PROVIDER_SUBTREE_HEADER, nodes, sizeof(nodes));
    struct gb_provider_cmd cmds[2] = {{.node = 0,
                                       .kind = GB_PROV_CMD_RECT,
                                       .x = 0,
                                       .y = 0,
                                       .w = 64,
                                       .h = 24,
                                       .radius = 4,
                                       .color = {0.1f, 0.3f, 0.8f, 1.0f}},
                                      {.node = 1,
                                       .kind = GB_PROV_CMD_TEXT,
                                       .x = 2,
                                       .y = 2,
                                       .w = 50,
                                       .h = 16,
                                       .radius = 12,
                                       .color = {1.0f, 1.0f, 1.0f, 1.0f},
                                       .text_offset = 0,
                                       .text_len = tlen}};
    memcpy(buf + GB_PROVIDER_SUBTREE_HEADER + sizeof(nodes), cmds, sizeof(cmds));
    memcpy(buf + GB_PROVIDER_SUBTREE_HEADER + sizeof(nodes) + sizeof(cmds), label, tlen);
    return GB_PROVIDER_SUBTREE_HEADER + sizeof(nodes) + sizeof(cmds) + tlen;
}
static void w1_check_flex_case(const struct gb_flex_item *items, size_t n, double available)
{
    struct gb_flex_scratch s1[16] = {0}, s2[16] = {0};
    double o_limbs[16] = {0};
    limbs_exact_allocate(items, n, available, s1, o_limbs);
    for (size_t i = 0; i < n; ++i)
        CHECK(isfinite(o_limbs[i]) && o_limbs[i] >= items[i].minimum &&
              o_limbs[i] <= items[i].maximum);
#if GB_FLEX_HAS_NATIVE_BITINT
    double o_bitint[16] = {0};
    bitint_exact_allocate(items, n, available, s2, o_bitint);
    CHECK(memcmp(o_limbs, o_bitint, n * sizeof(double)) == 0);
#else
    (void)s2;
#endif
}
static struct gb_model *w1_single_text_model(const char *col_name, const char *val)
{
    struct gb_column_spec spec = {.name = {(const uint8_t *)col_name, (uint32_t)strlen(col_name)},
                                  .kind = GB_VALUE_TEXT,
                                  .nullable = false};
    uint32_t tlen = (uint32_t)strlen(val), mlen = 0;
    CHECK(gb_model_size(&spec, 1, 1, tlen, &mlen) == 0);
    uint8_t *buf = malloc(mlen);
    CHECK(buf != nullptr);
    struct gb_model_writer w;
    struct gb_write_column fc;
    CHECK(gb_model_write_begin(&w, buf, mlen, &spec, &fc, 1, 1, tlen, 1, 1) == 0);
    CHECK(gb_model_write_id(&w, 0, 0) == 0 &&
          gb_model_write_text(&w, 0, 0, (struct gb_bytes){(const uint8_t *)val, tlen}) == 0);
    struct gb_model *m = nullptr;
    struct gb_model_error merr;
    CHECK(gb_model_prepare(&m, buf, mlen, &merr) == 0);
    free_sized(buf, mlen);
    return m;
}
static struct gb_presentation_snapshot *w1_publish_widgets(struct w1_env *e)
{
    CHECK(!gb_presentation_begin(e->pstate, e->vsnap));
    int r;
    do {
        r = gb_presentation_progress(e->pstate, 128);
    } while (!r);
    CHECK(r == 2);
    return gb_presentation_capture(e->pstate);
}
static void w1_projection_retry(void)
{
    struct w1_env e;
    w1_env_init(&e, "schema 1\nprovider p module=probe.wasm\nview main layout=row {\n"
                    "    provider p { config table=widget row=0 }\n"
                    "    provider p { config table=widget row=1 }\n}\noutput view=main\n");
    gb_presentation_snapshot_release(e.psnap);
    e.psnap = nullptr;
    gb_presentation_state_destroy(&e.pstate);
    CHECK(!gb_presentation_state_create(&e.pstate, e.pprog, &e.epochs, e.tbudget, 4096, 65536));
    enum { length = 40 * 1024 };
    uint8_t *wire = calloc(1, length);
    CHECK(wire);
    size_t header_and_text = w1_make_valid_gwp1(wire);
    uint32_t old_text = gb_get_u32(wire + 48);
    gb_put_u32(wire + 48, old_text + length - (uint32_t)header_and_text);
    CHECK(!gb_presentation_set_provider_subtree(e.pstate, 2, (struct gb_bytes){wire, length}));
    struct gb_presentation_snapshot *held = w1_publish_widgets(&e);
    CHECK(!gb_presentation_set_provider_subtree(e.pstate, 2, (struct gb_bytes){}));
    e.psnap = w1_publish_widgets(&e);
    uint8_t *hex = malloc(length * 2);
    CHECK(hex);
    const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < length; ++i) {
        hex[2 * i] = (uint8_t)digits[wire[i] >> 4];
        hex[2 * i + 1] = (uint8_t)digits[wire[i] & 15];
    }
    struct gb_column_spec col = {.name = GB_BYTES_LITERAL("gwp1"), .kind = GB_VALUE_TEXT};
    uint32_t size, strings = 1 + length * 2;
    CHECK(!gb_model_size(&col, 1, 2, strings, &size));
    uint8_t *model_wire = malloc(size);
    struct gb_model_writer writer;
    struct gb_write_column field;
    struct gb_model *model = nullptr;
    struct gb_model_error error;
    CHECK(model_wire &&
          !gb_model_write_begin(&writer, model_wire, size, &col, &field, 1, 2, strings, 1, 1) &&
          !gb_model_write_id(&writer, 1, 1) &&
          !gb_model_write_text(&writer, 0, 0, GB_BYTES_LITERAL("!")) &&
          !gb_model_write_text(&writer, 1, 0, (struct gb_bytes){hex, length * 2}) &&
          !gb_model_prepare(&model, model_wire, size, &error));
    const uint64_t views[] = {1, 2};
    struct gb_provider_update update;
    CHECK(gb_presentation_set_provider_models(e.pstate, views, 2, model, nullptr,
                                              GB_PROVIDER_MODEL_REPLACE, &update) == -EPROTO &&
          update.rejected_view == 1 && update.retryable && !update.applied);
    gb_presentation_snapshot_release(held);
    CHECK(!gb_presentation_set_provider_models(e.pstate, views, 2, model, nullptr,
                                               GB_PROVIDER_MODEL_RETRY, &update) &&
          !update.retryable && update.applied == 1);
    struct gb_presentation_snapshot *next = w1_publish_widgets(&e);
    struct gb_scene_image_source source = gb_presentation_image_source(next);
    struct gb_scene_image_item item;
    CHECK(!source.item(source.owner, 2, 2, &item) && item.provider_subtree.length == length &&
          !memcmp(item.provider_subtree.data, wire, length));
    gb_presentation_snapshot_release(next);
    gb_model_release(model);
    free(model_wire);
    free(hex);
    free(wire);
    w1_env_destroy(&e);
}

static void test_scene_wave1(void)
{
    /* 1. grid layout */
    {
        const char *src = "schema 1\n"
                          "view main layout=grid {\n"
                          "    style column_gap=10 row_gap=6 align=baseline align_content=start { "
                          "columns 50 \"20%\" \"1fr\" \"2fr\" }\n"
                          "    text A { style height=20 }\n"
                          "    text B { style height=30 padding_top=4 }\n"
                          "    text C\n"
                          "    text D\n"
                          "    text E { style align_self=center }\n"
                          "    text F { style height=24 }\n"
                          "}\n"
                          "output view=main\n";
        struct w1_env e;
        w1_env_init(&e, src);
        struct gb_scene_image_source isrc = gb_presentation_image_source(e.psnap);
        int fd = -1;
        CHECK(gb_scene_image_prepare(&fd, &isrc, 1, 1, 1 << 20, nullptr) == 0);
        struct gb_scene_image *img = nullptr;
        CHECK(gb_scene_image_map(&img, fd, 1 << 20, nullptr) == 0);
        close(fd);
        struct gb_geometry_frame *gf = w1_run_layout(img, 400, 100);
        struct gb_geometry_box b0, b1, b2, b3, b4, b5;
        CHECK(gb_geometry_frame_box(gf, 1, &b0) == 0 && gb_geometry_frame_box(gf, 2, &b1) == 0 &&
              gb_geometry_frame_box(gf, 3, &b2) == 0 && gb_geometry_frame_box(gf, 4, &b3) == 0 &&
              gb_geometry_frame_box(gf, 5, &b4) == 0 && gb_geometry_frame_box(gf, 6, &b5) == 0);
        CHECK(fabs(b0.x - 0.0) < 1e-6 && fabs(b0.width - 50.0) < 1e-6);
        CHECK(fabs(b1.x - 60.0) < 1e-6 && fabs(b1.width - 80.0) < 1e-6);
        CHECK(fabs(b2.x - 150.0) < 1e-6 && fabs(b2.width - 80.0) < 1e-6);
        CHECK(fabs(b3.x - 240.0) < 1e-6 && fabs(b3.width - 160.0) < 1e-6);
        CHECK(fabs(b1.y - 0.0) < 1e-6 && fabs(b0.y - 4.0) < 1e-6);
        CHECK(b4.y > b5.y && fabs((b4.y - b5.y) - (b5.height - b4.height) * 0.5) < 1e-6);
        gb_geometry_frame_release(gf);
        gb_scene_image_release(img);
        w1_env_destroy(&e);
    }
    /* 2. overlay + hit */
    {
        const char *src = "schema 1\n"
                          "provider p module=noop.wasm\n"
                          "view main layout=overlay {\n"
                          "    style justify=center align=center\n"
                          "    actions { click provider=p action=nop }\n"
                          "    row {\n"
                          "        style width=200 height=40 background=\"#222222\"\n"
                          "        actions { click provider=p action=back }\n"
                          "        (array)children\n"
                          "    }\n"
                          "    row {\n"
                          "        style width=60 height=20 background=\"#ff0000\"\n"
                          "        actions { click provider=p action=front }\n"
                          "        (array)children\n"
                          "    }\n"
                          "}\n"
                          "output view=main\n";
        struct w1_env e;
        w1_env_init(&e, src);
        struct gb_scene_image_source isrc = gb_presentation_image_source(e.psnap);
        int fd = -1;
        CHECK(gb_scene_image_prepare(&fd, &isrc, 7, 1, 1 << 20, nullptr) == 0);
        struct gb_scene_image *img = nullptr;
        CHECK(gb_scene_image_map(&img, fd, 1 << 20, nullptr) == 0);
        close(fd);
        struct gb_geometry_frame *gf = w1_run_layout(img, 200, 40);
        struct gb_geometry_box back, front;
        CHECK(gb_geometry_frame_box(gf, 1, &back) == 0 &&
              gb_geometry_frame_box(gf, 2, &front) == 0);
        CHECK(back.x == 0 && back.y == 0 && back.width == 200 && back.height == 40);
        CHECK(front.x == 70 && front.y == 10 && front.width == 60 && front.height == 20);
        struct gb_paint_source psrc = gb_scene_image_paint(img);
        struct gb_paint_frame *pf = nullptr;
        CHECK(gb_paint_prepare(gf, &psrc, 7, 1, 1 << 20, &pf, nullptr) == 0);
        for (unsigned strat = 0; strat < 2; ++strat) {
            int hfd = -1;
            CHECK(gb_hit_image_prepare(&hfd, pf, 1, strat ? GB_HIT_ORDERED : GB_HIT_LINEAR,
                                       1 << 20) == 0);
            struct gb_hit_context hctx = {7, 1, 3, 3, 200, 40};
            struct gb_hit_image *himg = nullptr;
            CHECK(gb_hit_image_map(&himg, hfd, &hctx, 1 << 20) == 0);
            close(hfd);
            uint64_t hit_src = UINT64_MAX;
            CHECK(gb_hit_image_query(himg, 100, 20, &hit_src) == 1 && hit_src == 2);
            CHECK(gb_hit_image_query(himg, 10, 20, &hit_src) == 1 && hit_src == 1);
            gb_hit_image_release(himg);
        }
        gb_paint_frame_release(pf);
        gb_geometry_frame_release(gf);
        gb_scene_image_release(img);
        w1_env_destroy(&e);
    }
    /* 3. scroll + ellipsis */
    {
        const char *src = "schema 1\n"
                          "provider p module=noop.wasm\n"
                          "view main layout=scroll {\n"
                          "    style scroll_y=35\n"
                          "    actions { click provider=p action=root }\n"
                          "    text item0 {\n"
                          "        style height=30\n"
                          "        actions { click provider=p action=c0 }\n"
                          "    }\n"
                          "    text item1 {\n"
                          "        style height=30\n"
                          "        actions { click provider=p action=c1 }\n"
                          "    }\n"
                          "    text item2 {\n"
                          "        style height=30\n"
                          "        actions { click provider=p action=c2 }\n"
                          "    }\n"
                          "}\n"
                          "output view=main\n";
        struct w1_env e;
        w1_env_init(&e, src);
        struct gb_scene_image_source isrc = gb_presentation_image_source(e.psnap);
        int fd = -1;
        CHECK(gb_scene_image_prepare(&fd, &isrc, 9, 1, 1 << 20, nullptr) == 0);
        struct gb_scene_image *img = nullptr;
        CHECK(gb_scene_image_map(&img, fd, 1 << 20, nullptr) == 0);
        close(fd);
        struct gb_geometry_frame *gf = w1_run_layout(img, 100, 40);
        struct gb_geometry_box c0, c1, c2;
        CHECK(gb_geometry_frame_box(gf, 1, &c0) == 0 && gb_geometry_frame_box(gf, 2, &c1) == 0 &&
              gb_geometry_frame_box(gf, 3, &c2) == 0);
        CHECK(fabs(c0.y - (-35.0)) < 1e-6 && fabs(c1.y - (-5.0)) < 1e-6 &&
              fabs(c2.y - 25.0) < 1e-6);
        struct gb_paint_source psrc = gb_scene_image_paint(img);
        struct gb_paint_frame *pf = nullptr;
        CHECK(gb_paint_prepare(gf, &psrc, 9, 1, 1 << 20, &pf, nullptr) == 0);
        int hfd = -1;
        CHECK(gb_hit_image_prepare(&hfd, pf, 1, GB_HIT_ORDERED, 1 << 20) == 0);
        struct gb_hit_context hctx = {9, 1, 4, 4, 100, 40};
        struct gb_hit_image *himg = nullptr;
        CHECK(gb_hit_image_map(&himg, hfd, &hctx, 1 << 20) == 0);
        close(hfd);
        uint64_t hit_src = UINT64_MAX;
        CHECK(gb_hit_image_query(himg, 10, 10, &hit_src) == 1 && hit_src == 2);
        CHECK(gb_hit_image_query(himg, 10, 30, &hit_src) == 1 && hit_src == 3);
        gb_hit_image_release(himg);
        gb_paint_frame_release(pf);
        gb_geometry_frame_release(gf);
        gb_scene_image_release(img);
        w1_env_destroy(&e);
    }
    /* 4. static image, GWP1, rich visuals & semantics */
    {
        const char *src =
            "schema 1\n"
            "provider custom module=custom.wasm\n"
            "view main layout=row {\n"
            "    style background=\"linear-gradient(90deg, oklch(0.7 0.2 140), color(display-p3 1 "
            "0.2 0.1 / 0.9))\" border_color=\"#ffffff\" opacity=0.95 transition_duration=\"150ms\" "
            "transition_timing=\"cubic-bezier(0.2, 0.0, 0.0, 1.0)\" role=toolbar "
            "accessibility_id=top-bar label=\"Main status bar\" {\n"
            "        border_width 1 2 1 2\n"
            "        border_radius 6 6 4 4\n"
            "        box_shadow {\n"
            "            - x=0 y=4 blur=8 spread=1 color=\"rgba(0, 0, 0, 0.5)\"\n"
            "            - \"inset 0px 1px 2px rgba(255, 255, 255, 0.25)\"\n"
            "        }\n"
            "        transition_property background opacity\n"
            "    }\n"
            "    image { style width=16 height=16 role=image label=Logo }\n"
            "    provider custom { style role=widget accessibility_id=wasm-chip }\n"
            "    text HDR { style foreground=\"color(rec2020 0.9 0.95 0.2)\" "
            "text_antialiasing=subpixel overflow=ellipsis width=40 height=18 }\n"
            "}\n"
            "output view=main\n";
        struct w1_env e;
        w1_env_init(&e, src);
        uint64_t rev1 = gb_presentation_revision(e.psnap);
        uint8_t valid[256], bad[256];
        size_t vlen = w1_make_valid_gwp1(valid);
        memcpy(bad, valid, vlen);
        gb_put_u32(bad + GB_PROVIDER_SUBTREE_HEADER + sizeof(struct gb_provider_node), 1);
        CHECK(gb_presentation_set_provider_subtree(
                  e.pstate, 2, (struct gb_bytes){bad, (uint32_t)vlen}) == -ELOOP);
        memcpy(bad, valid, vlen);
        bad[vlen - 1] = 0xff;
        CHECK(gb_presentation_set_provider_subtree(
                  e.pstate, 2, (struct gb_bytes){bad, (uint32_t)vlen}) == -EILSEQ);
        memcpy(bad, valid, vlen);
        w1_put_f32_le(bad + 8, NAN);
        CHECK(gb_presentation_set_provider_subtree(
                  e.pstate, 2, (struct gb_bytes){bad, (uint32_t)vlen}) == -ERANGE);
        struct gb_presentation_snapshot *still = gb_presentation_capture(e.pstate);
        CHECK(still == e.psnap && gb_presentation_revision(still) == rev1);
        gb_presentation_snapshot_release(still);

        struct gb_pixel_pool *pool = nullptr;
        CHECK(gb_pixel_pool_create(&pool, 1 << 20, 4) == 0);
        uint8_t pbuf[GB_PIXELS_HEADER + GB_PIXELS_RECORD + 16] = {0};
        gb_put_u32(pbuf, GB_PIXELS_MAGIC);
        gb_put_u32(pbuf + 4, GB_PIXELS_RGBA8);
        gb_put_u64(pbuf + 8, sizeof(pbuf));
        gb_put_u32(pbuf + 16, 1);
        gb_put_u32(pbuf + GB_PIXELS_HEADER, 2);
        gb_put_u32(pbuf + GB_PIXELS_HEADER + 4, 2);
        gb_put_u64(pbuf + GB_PIXELS_HEADER + 8, GB_PIXELS_HEADER + GB_PIXELS_RECORD);
        memset(pbuf + GB_PIXELS_HEADER + GB_PIXELS_RECORD, 0xff, 16);
        struct gb_pixel_asset *up = nullptr, *asset = nullptr;
        CHECK(gb_pixel_upload_begin(pool, sizeof(pbuf), &up) == 0 &&
              gb_pixel_upload_append(up, (struct gb_bytes){pbuf, sizeof(pbuf)}) == 0 &&
              gb_pixel_upload_finish(&up, &asset, nullptr) == 0);

        CHECK(gb_presentation_bind_static_image(e.pstate, 1, asset) == 0);
        CHECK(gb_presentation_set_provider_subtree(e.pstate, 2,
                                                   (struct gb_bytes){valid, (uint32_t)vlen}) == 0);
        CHECK(gb_presentation_begin(e.pstate, e.vsnap) == 0);
        int pr;
        do {
            pr = gb_presentation_progress(e.pstate, 256);
        } while (!pr);
        CHECK(pr == 2);
        gb_presentation_snapshot_release(e.psnap);
        e.psnap = gb_presentation_capture(e.pstate);
        CHECK(gb_presentation_revision(e.psnap) > rev1);

        struct gb_scene_image_source isrc = gb_presentation_image_source(e.psnap);
        int fd = -1;
        CHECK(gb_scene_image_prepare(&fd, &isrc, 42, 2, 1 << 20, nullptr) == 0);
        struct gb_scene_image *img = nullptr;
        CHECK(gb_scene_image_map(&img, fd, 1 << 20, nullptr) == 0);
        close(fd);
        CHECK(gb_scene_image_pixel_count(img) == 1 &&
              gb_scene_image_bind_pixel(img, 0, asset) == 0 &&
              gb_scene_image_semantic_count(img) == 3);
        struct gb_semantic_node sem0, sem1, sem2;
        CHECK(gb_scene_image_semantic_at(img, 0, &sem0) == 0 && sem0.node == 0 &&
              sem0.role == GB_ROLE_TOOLBAR && sem0.accessibility_id.length == 7 &&
              !memcmp(sem0.accessibility_id.data, "top-bar", 7));
        CHECK(gb_scene_image_semantic_at(img, 1, &sem1) == 0 && sem1.node == 1 &&
              sem1.role == GB_ROLE_IMAGE);
        CHECK(gb_scene_image_semantic_at(img, 2, &sem2) == 0 && sem2.node == 2 &&
              sem2.role == GB_ROLE_WIDGET && sem2.accessibility_id.length == 9 &&
              !memcmp(sem2.accessibility_id.data, "wasm-chip", 9));
        const struct gb_visual_style *v0 = gb_scene_image_visual(img, 0);
        CHECK(v0 && (v0->flags & GB_VISUAL_HAS_GRADIENT) && v0->gradient_count == 2 &&
              v0->shadow_count == 2 && v0->shadows[1].inset == 1 &&
              v0->transition_duration_ns == 150000000ULL &&
              v0->transition_easing == GB_EASE_CUBIC_BEZIER);

        struct gb_geometry_frame *gf = w1_run_layout(img, 300, 36);
        struct gb_geometry_box prov_box;
        CHECK(gb_geometry_frame_box(gf, 2, &prov_box) == 0 && fabs(prov_box.width - 64.0) < 1e-6);
        struct gb_paint_source psrc = gb_scene_image_paint(img);
        struct gb_paint_frame *pf = nullptr;
        CHECK(gb_paint_prepare(gf, &psrc, 42, 2, 1 << 20, &pf, nullptr) == 0 &&
              gb_paint_frame_counts(pf).draws == 1);
        gb_paint_frame_release(pf);
        gb_geometry_frame_release(gf);
        gb_scene_image_release(img);
        gb_pixel_asset_release(asset);
        gb_pixel_pool_release(pool);
        w1_env_destroy(&e);
    }
    /* 5. flex_exact limbs vs BitInt parity */
    {
        const struct gb_flex_item extreme[] = {
            {.minimum = 0.0, .preferred = 1e300, .maximum = 1e305, .grow = 1.0, .shrink = 1e290},
            {.minimum = 0.0, .preferred = 0x1p-1074, .maximum = 1.0, .grow = 3.0, .shrink = 1.0},
            {.minimum = 0x1p-1022,
             .preferred = 10.0,
             .maximum = (double)INFINITY,
             .grow = 2.0,
             .shrink = 5.0},
            {.minimum = 0.0, .preferred = 7.0, .maximum = 14.0, .grow = 1e-200, .shrink = 1e-200}};
        w1_check_flex_case(extreme, 4, 1e300 + 25.0);
        w1_check_flex_case(extreme, 4, 1e299);
        w1_check_flex_case(extreme, 4, 0x1p-1022 + 0x3p-1074);
        for (unsigned num_u = 1; num_u <= 16; ++num_u) {
            for (unsigned den_u = 2; den_u <= 16; den_u += 2) {
                struct gb_flex_item tie[2] = {{.minimum = 0.0,
                                               .preferred = 0.0,
                                               .maximum = 100.0,
                                               .grow = 1.0,
                                               .shrink = 1.0},
                                              {.minimum = 0.0,
                                               .preferred = 0.0,
                                               .maximum = 100.0,
                                               .grow = (double)(den_u - 1),
                                               .shrink = 1.0}};
                w1_check_flex_case(tie, 2, (double)num_u * 0x1p-1074);
                w1_check_flex_case(tie, 2, (double)num_u * 0x1p-1022);
                w1_check_flex_case(tie, 2, (double)num_u);
            }
        }
        uint64_t rng = UINT64_C(0x9e3779b97f4a7c15);
        for (unsigned trial = 0; trial < 400; ++trial) {
            size_t n = 2 + (trial % 7);
            struct gb_flex_item items[8];
            for (size_t i = 0; i < n; ++i) {
                rng = rng * UINT64_C(6364136223846793005) + UINT64_C(1442695040888963407);
                int exp_shift = (int)((rng >> 32) % 600) - 300;
                double scale = ldexp(1.0 + (double)(rng & 0xffffu) / 65536.0, exp_shift);
                items[i].minimum = scale * 0.25;
                items[i].preferred = scale;
                items[i].maximum = (rng & 0x100000u) ? (double)INFINITY : scale * 4.0;
                items[i].grow = 0.5 + (double)((rng >> 16) & 0xffu) * 0.25;
                items[i].shrink = 0.5 + (double)((rng >> 24) & 0xffu) * 0.25;
            }
            rng = rng * UINT64_C(6364136223846793005) + 1u;
            double avail =
                ldexp(1.0 + (double)(rng & 0xffffu) / 1024.0, (int)((rng >> 40) % 500) - 250);
            w1_check_flex_case(items, n, avail);
        }
    }
    w1_projection_retry();
    /* 6. provider GBM2 + console_spans */
    {
        uint8_t valid[256], cyclic[256];
        size_t vlen = w1_make_valid_gwp1(valid);
        size_t clen = vlen;
        memcpy(cyclic, valid, vlen);
        gb_put_u32(cyclic + GB_PROVIDER_SUBTREE_HEADER + sizeof(struct gb_provider_node), 1);

        static const char hex_digits[] = "0123456789abcdef";
        char hex_valid[600], hex_cyclic[600];
        memcpy(hex_valid, "gwp1:", 5);
        for (size_t i = 0; i < vlen; ++i) {
            hex_valid[5 + i * 2] = hex_digits[valid[i] >> 4];
            hex_valid[5 + i * 2 + 1] = hex_digits[valid[i] & 0xf];
        }
        hex_valid[5 + vlen * 2] = '\0';
        for (size_t i = 0; i < clen; ++i) {
            hex_cyclic[i * 2] = hex_digits[cyclic[i] >> 4];
            hex_cyclic[i * 2 + 1] = hex_digits[cyclic[i] & 0xf];
        }
        hex_cyclic[clen * 2] = '\0';

        struct gb_model *m_valid = w1_single_text_model("gwp1", hex_valid);
        struct gb_model *m_cyclic = w1_single_text_model("gwp1", hex_cyclic);
        struct gb_model *m_badhex = w1_single_text_model("gwp1", "gwp1:47575031zz");
        const char *kdl = "schema 1\n"
                          "provider p module=probe.wasm\n"
                          "view main layout=row { provider p { config table=widget } }\n"
                          "output view=main\n";
        struct w1_env e;
        w1_env_init(&e, kdl);
        uint64_t rev0 = gb_presentation_revision(e.psnap);
        CHECK(gb_presentation_set_provider_model(e.pstate, 1, m_valid, nullptr) == 0);
        CHECK(gb_presentation_begin(e.pstate, e.vsnap) == 0);
        int pr;
        do {
            pr = gb_presentation_progress(e.pstate, 256);
        } while (!pr);
        CHECK(pr == 2);
        gb_presentation_snapshot_release(e.psnap);
        e.psnap = gb_presentation_capture(e.pstate);
        uint64_t rev1 = gb_presentation_revision(e.psnap);
        CHECK(rev1 > rev0);
        CHECK(gb_presentation_set_provider_model(e.pstate, 1, m_badhex, nullptr) == -EPROTO);
        CHECK(gb_presentation_set_provider_model(e.pstate, 1, m_cyclic, nullptr) == -ELOOP);
        struct gb_presentation_snapshot *cur = gb_presentation_capture(e.pstate);
        CHECK(cur == e.psnap && gb_presentation_revision(cur) == rev1);
        gb_presentation_snapshot_release(cur);

        struct gb_column_spec cols[] = {{GB_BYTES_LITERAL("row"), {}, GB_VALUE_U64, false},
                                        {GB_BYTES_LITERAL("start_col"), {}, GB_VALUE_U64, false},
                                        {GB_BYTES_LITERAL("end_col"), {}, GB_VALUE_U64, false},
                                        {GB_BYTES_LITERAL("text"), {}, GB_VALUE_TEXT, false},
                                        {GB_BYTES_LITERAL("fg"), {}, GB_VALUE_TEXT, false},
                                        {GB_BYTES_LITERAL("bg"), {}, GB_VALUE_TEXT, false},
                                        {GB_BYTES_LITERAL("bold"), {}, GB_VALUE_BOOL, false},
                                        {GB_BYTES_LITERAL("italic"), {}, GB_VALUE_BOOL, false},
                                        {GB_BYTES_LITERAL("underline"), {}, GB_VALUE_BOOL, false},
                                        {GB_BYTES_LITERAL("dim"), {}, GB_VALUE_BOOL, false},
                                        {GB_BYTES_LITERAL("has_bg"), {}, GB_VALUE_BOOL, false}};
        uint32_t tbytes = 7 + 7 + 7 + 6 + 7 + 7, mlen = 0;
        CHECK(gb_model_size(cols, 11, 2, tbytes, &mlen) == 0);
        uint8_t *sbuf = malloc(mlen);
        CHECK(sbuf != nullptr);
        struct gb_model_writer w;
        struct gb_write_column fc[11];
        CHECK(gb_model_write_begin(&w, sbuf, mlen, cols, fc, 11, 2, tbytes, 2, 1) == 0);
        CHECK(
            gb_model_write_id(&w, 0, 0) == 0 && gb_model_write_u64(&w, 0, 0, 0) == 0 &&
            gb_model_write_u64(&w, 0, 1, 0) == 0 && gb_model_write_u64(&w, 0, 2, 7) == 0 &&
            gb_model_write_text(&w, 0, 3, GB_BYTES_LITERAL("SGRSPAN")) == 0 &&
            gb_model_write_text(&w, 0, 4, GB_BYTES_LITERAL("#ff4080")) == 0 &&
            gb_model_write_text(&w, 0, 5, GB_BYTES_LITERAL("#102030")) == 0 &&
            gb_model_write_bool(&w, 0, 6, true) == 0 && gb_model_write_bool(&w, 0, 7, true) == 0 &&
            gb_model_write_bool(&w, 0, 8, true) == 0 && gb_model_write_bool(&w, 0, 9, false) == 0 &&
            gb_model_write_bool(&w, 0, 10, true) == 0);
        CHECK(gb_model_write_id(&w, 1, 1) == 0 && gb_model_write_u64(&w, 1, 0, 0) == 0 &&
              gb_model_write_u64(&w, 1, 1, 7) == 0 && gb_model_write_u64(&w, 1, 2, 13) == 0 &&
              gb_model_write_text(&w, 1, 3, GB_BYTES_LITERAL("DIMINV")) == 0 &&
              gb_model_write_text(&w, 1, 4, GB_BYTES_LITERAL("#161821")) == 0 &&
              gb_model_write_text(&w, 1, 5, GB_BYTES_LITERAL("#f1f1f1")) == 0 &&
              gb_model_write_bool(&w, 1, 6, false) == 0 &&
              gb_model_write_bool(&w, 1, 7, false) == 0 &&
              gb_model_write_bool(&w, 1, 8, false) == 0 &&
              gb_model_write_bool(&w, 1, 9, true) == 0 &&
              gb_model_write_bool(&w, 1, 10, true) == 0);
        struct gb_model *m_spans = nullptr;
        struct gb_model_error merr;
        CHECK(gb_model_prepare(&m_spans, sbuf, mlen, &merr) == 0);
        free_sized(sbuf, mlen);

        uint8_t *span_gwp = nullptr;
        uint32_t span_len = 0;
        CHECK(gb_provider_subtree_from_model(m_spans, nullptr, &span_gwp, &span_len) == 0);
        CHECK(span_gwp != nullptr && span_len > GB_PROVIDER_SUBTREE_HEADER);
        struct gb_geometry_measurement meas;
        CHECK(gb_provider_subtree_measure((struct gb_bytes){span_gwp, span_len}, &meas) == 0);
        CHECK(meas.content[0].preferred > 90.0 && meas.content[1].preferred >= 18.0);
        free(span_gwp);
        CHECK(gb_presentation_set_provider_model(e.pstate, 1, m_spans, nullptr) == 0);
        const uint64_t view = 1;
        const struct gb_provider_cursor moves[] = {{UINT32_MAX, UINT32_MAX}, {0, 0}, {2, 7}};
        for (size_t j = 0; j < sizeof(moves) / sizeof(*moves); ++j) {
            struct gb_provider_update update;
            CHECK(!gb_presentation_set_provider_models(e.pstate, &view, 1, m_spans, &moves[j],
                                                       GB_PROVIDER_CURSOR_MOVE, &update) &&
                  update.applied == 1);
            CHECK(!gb_presentation_begin(e.pstate, e.vsnap));
            do {
                pr = gb_presentation_progress(e.pstate, 256);
            } while (!pr);
            CHECK(pr == 2);
            struct gb_presentation_snapshot *cap = gb_presentation_capture(e.pstate);
            struct gb_scene_image_source source = gb_presentation_image_source(cap);
            struct gb_scene_image_item item;
            CHECK(!source.item(source.owner, view, view, &item));
            struct gb_provider_model_options ref = {
                .has_cursor = true, .cursor_row = moves[j].row, .cursor_col = moves[j].column};
            CHECK(!gb_provider_subtree_from_model(m_spans, &ref, &span_gwp, &span_len));
            CHECK(span_len == item.provider_subtree.length &&
                  !memcmp(span_gwp, item.provider_subtree.data, span_len));
            free(span_gwp);
            gb_presentation_snapshot_release(cap);
        }
        gb_model_release(m_spans);
        gb_model_release(m_valid);
        gb_model_release(m_cyclic);
        gb_model_release(m_badhex);
        w1_env_destroy(&e);
    }
    for (unsigned channel = 0; channel < 256; ++channel) {
        double encoded = channel / 255.0;
        double linear = encoded <= 0.04045 ? encoded / 12.92 : pow((encoded + 0.055) / 1.055, 2.4);
        CHECK(gb_srgb_u8_to_linear((uint8_t)channel) == (float)linear);
    }
    /* Independent ranges may overlap or leave arbitrary bytes unreferenced. Exercise
     * both sparse and dense range indexing, scalar boundaries, and large wire extents. */
    for (unsigned dense = 0; dense < 2; ++dense) {
        uint32_t nodes = 4101, cmds = dense ? 257 : 31, chars = dense ? 192 : (1 << 20) + 256;
        uint32_t length = GB_PROVIDER_SUBTREE_HEADER +
                          nodes * (uint32_t)sizeof(struct gb_provider_node) +
                          cmds * (uint32_t)sizeof(struct gb_provider_cmd) + chars;
        uint8_t *bytes = calloc(1, length);
        CHECK(bytes);
        gb_put_u32(bytes, GB_PROVIDER_SUBTREE_MAGIC);
        gb_put_u32(bytes + 40, nodes);
        gb_put_u32(bytes + 44, cmds);
        gb_put_u32(bytes + 48, chars);
        uint8_t *np = bytes + GB_PROVIDER_SUBTREE_HEADER;
        for (uint32_t i = 0; i < nodes; ++i)
            gb_put_u32(np + i * sizeof(struct gb_provider_node), i - 1);
        uint8_t *cp = np + nodes * sizeof(struct gb_provider_node);
        uint8_t *txt = cp + cmds * sizeof(struct gb_provider_cmd);
        memset(txt, 'x', chars);
        txt[chars - 1] = 0xff;
        for (uint32_t i = 0; i < cmds; ++i) {
            struct gb_provider_cmd cmd = {.kind = GB_PROV_CMD_TEXT,
                                          .node = nodes - 1,
                                          .text_offset = i & 1,
                                          .text_len = chars - 2};
            memcpy(cp + i * sizeof(cmd), &cmd, sizeof(cmd));
        }
        struct gb_bytes b = {bytes, length};
        CHECK(!gb_provider_subtree_validate(b));
        /* The final reference now ends halfway through a valid two-byte scalar. */
        txt[chars - 3] = 0xc2;
        txt[chars - 2] = 0xa2;
        for (uint32_t i = 0; i + 1 < cmds; ++i)
            gb_put_u32(cp + i * sizeof(struct gb_provider_cmd) +
                           offsetof(struct gb_provider_cmd, text_len),
                       chars - 1 - (i & 1));
        CHECK(gb_provider_subtree_validate(b) == -EILSEQ);
        txt[chars - 3] = 'x';
        txt[chars - 2] = 'x';
        txt[4] = 0xff;
        CHECK(gb_provider_subtree_validate(b) == -EILSEQ);
        gb_put_u32(bytes + 44, UINT32_MAX);
        CHECK(gb_provider_subtree_validate(b) == -EPROTO);
        free(bytes);
    }
    /* 7. runtime scroll + provider IME anchor */
    {
        const char *scroll_kdl = "schema 1\n"
                                 "view main layout=scroll {\n"
                                 "    text item0 { style height=35 }\n"
                                 "    text item1 { style height=35 }\n"
                                 "    text item2 { style height=35 }\n"
                                 "}\n"
                                 "output view=main\n";
        struct w1_env se;
        w1_env_init(&se, scroll_kdl);
        struct gb_scene_image_source src0 = gb_presentation_image_source(se.psnap);
        CHECK(src0.hit_test == true);
        double sx = -1, sy = -1;
        CHECK(gb_presentation_get_scroll(se.psnap, 0, &sx, &sy) == 0 && sx == 0.0 && sy == 0.0);
        CHECK(gb_presentation_set_scroll(se.pstate, 0, 0.0, 25.0) == 0);
        CHECK(gb_presentation_begin(se.pstate, se.vsnap) == 0);
        int pr;
        do {
            pr = gb_presentation_progress(se.pstate, 256);
        } while (!pr);
        CHECK(pr == 2);
        gb_presentation_snapshot_release(se.psnap);
        se.psnap = gb_presentation_capture(se.pstate);
        CHECK(gb_presentation_get_scroll(se.psnap, 0, &sx, &sy) == 0 && sx == 0.0 && sy == 25.0);

        int sfd = -1;
        struct gb_scene_image_error serr;
        src0 = gb_presentation_image_source(se.psnap);
        CHECK(gb_scene_image_prepare(&sfd, &src0, 77, 1, 1 << 20, &serr) == 0 && sfd >= 0);
        struct gb_scene_image *simg = nullptr;
        CHECK(gb_scene_image_map(&simg, sfd, 1 << 20, &serr) == 0);
        close(sfd);
        struct gb_geometry_frame *gf = w1_run_layout(simg, 100.0, 40.0);
        struct gb_geometry_box child0;
        CHECK(gb_geometry_frame_box(gf, 1, &child0) == 0 && fabs(child0.y - (-25.0)) < 1e-6);
        struct gb_geometry_scroll gsc;
        CHECK(gb_geometry_frame_scroll(gf, 0, &gsc) == 1 && fabs(gsc.max_y - 65.0) < 1e-6 &&
              (gsc.axes & GB_SCROLL_AXIS_Y));
        struct gb_paint_source psrc = gb_scene_image_paint(simg);
        struct gb_paint_frame *pf = nullptr;
        CHECK(gb_paint_prepare(gf, &psrc, 77, 1, 1 << 20, &pf, nullptr) == 0);
        int hfd = -1;
        CHECK(gb_hit_image_prepare(&hfd, pf, 1, GB_HIT_ORDERED, 1 << 20) == 0 && hfd >= 0);
        struct gb_hit_image *himg = nullptr;
        struct gb_hit_context hctx = {.scene = 77,
                                      .geometry = 1,
                                      .sources = gb_presentation_source_count(se.psnap),
                                      .boxes = gb_presentation_box_count(se.psnap),
                                      .width = 100.0,
                                      .height = 40.0};
        CHECK(gb_hit_image_map(&himg, hfd, &hctx, 1 << 20) == 0);
        close(hfd);
        struct gb_hit_scroll hsc;
        CHECK(gb_hit_image_source_scroll(himg, 0, &hsc) == 1 && fabs(hsc.max_y - 65.0) < 1e-6);
        gb_hit_image_release(himg);
        gb_paint_frame_release(pf);
        gb_geometry_frame_release(gf);
        gb_scene_image_release(simg);
        w1_env_destroy(&se);

        const char *ime_kdl =
            "schema 1\n"
            "provider ws module=ws.wasm\n"
            "view main layout=column {\n"
            "    actions { text-commit provider=ws action=input purpose=terminal { args { text "
            "@event=text } } }\n"
            "    provider ws { config table=console_spans font_size=13 columns=80 rows=24 }\n"
            "}\n"
            "output view=main\n";
        struct w1_env te;
        w1_env_init(&te, ime_kdl);
        struct gb_text_anchor tanchor = gb_presentation_anchor(te.psnap);
        CHECK(tanchor.identity != 0 && gb_presentation_edit_node(te.psnap) == 1);
        w1_env_destroy(&te);
    }
    /* 7. marquee style validation, ancestor :hover inheritance & centered 46% grid layout */
    {
        const char *mq_kdl =
            "schema 1\n"
            "view main layout=grid {\n"
            "    style align=center column_gap=10 {\n"
            "        columns \"1fr\" \"46%\" \"1fr\"\n"
            "        (array)rows \"1fr\"\n"
            "        padding 0 12\n"
            "    }\n"
            "    row {\n"
            "        style align=center justify=start\n"
            "        text \"CPU 12%\"\n"
            "    }\n"
            "    row {\n"
            "        style align=center justify=center gap=8 overflow=clip {\n"
            "            padding 3 12\n"
            "            hover background=\"#222836\" marquee=48\n"
            "        }\n"
            "        text ART { style width=20 flex_shrink=0 marquee=#false }\n"
            "        text \"Very Long Artist Name — Extremely Long Symphony Track Title That "
            "Overflows Narrow Boxes\" { style flex_shrink=1 min_width=0 overflow=clip max_lines=1 "
            "ellipsis=\"…\" text_align=center }\n"
            "        text \"Paused Static Title\" { style flex_shrink=1 min_width=0 max_lines=1 "
            "marquee=#false }\n"
            "        text \"· 75%\" { style flex_shrink=0 marquee=#false }\n"
            "    }\n"
            "    row {\n"
            "        style align=center justify=end\n"
            "        text \"Mon, Nov 23 · 10:15:00\"\n"
            "    }\n"
            "}\n"
            "output view=main\n";
        struct w1_env me;
        w1_env_init(&me, mq_kdl);
        const struct gb_view_topology *top = gb_view_snapshot_topology(me.vsnap);
        const struct gb_view_node *vnodes = gb_view_topology_nodes(top);
        /* Node indices: 0=grid, 1=left row, 2=CPU text, 3=MPD chip,
         * 4=ART, 5=playing text (inherits hover marquee), 6=paused text (marquee=false),
         * 7=volume (marquee=false), 8=right row, 9=clock text. */
        uint64_t chip_id = vnodes[3].identity, art_id = vnodes[4].identity,
                 play_id = vnodes[5].identity;
        struct gb_scene_image_source isrc = gb_presentation_image_source(me.psnap);
        int fd = -1;
        CHECK(gb_scene_image_prepare(&fd, &isrc, 91, 1, 1 << 20, nullptr) == 0);
        struct gb_scene_image *img = nullptr;
        CHECK(gb_scene_image_map(&img, fd, 1 << 20, nullptr) == 0);
        close(fd);
        /* Unhovered: no node has GB_VISUAL_HAS_MARQUEE. */
        const struct gb_visual_style *vp = gb_scene_image_visual(img, 5);
        CHECK(!vp || !(vp->flags & GB_VISUAL_HAS_MARQUEE));
        /* Verify 46% grid width & dead-center alignment on 2560px logical bar. */
        struct gb_geometry_frame *gf = w1_run_layout(img, 2560, 36);
        struct gb_geometry_box chip_box = {0}, art_box = {0}, play_box = {0}, vol_box = {0};
        CHECK(gb_geometry_frame_box(gf, 3, &chip_box) == 0 &&
              gb_geometry_frame_box(gf, 4, &art_box) == 0 &&
              gb_geometry_frame_box(gf, 5, &play_box) == 0 &&
              gb_geometry_frame_box(gf, 7, &vol_box) == 0);
        double expected_mid_w = (2560.0 - 24.0) * 0.46;
        CHECK(fabs(chip_box.width - expected_mid_w) < 0.5);
        CHECK(fabs((chip_box.x + chip_box.width * 0.5) - 1280.0) < 0.5);
        CHECK(fabs(art_box.width - 20.0) < 0.5 && play_box.width < chip_box.width &&
              vol_box.width > 0.0);
        gb_geometry_frame_release(gf);
        gb_scene_image_release(img);

        /* Hover ART sibling inside MPD chip -> playing text (node 5) inherits marquee=48,
         * while paused text (node 6) & volume (node 7) stay disabled (marquee=false). */
        CHECK(gb_presentation_set_pointer_state(me.pstate, art_id, 0) == 1);
        /* Moving hover from ART to playing text inside same chip must NOT re-dirty. */
        CHECK(gb_presentation_set_pointer_state(me.pstate, play_id, 0) == 0);
        CHECK(gb_presentation_set_pointer_state(me.pstate, chip_id, 0) == 0);
        CHECK(gb_presentation_begin(me.pstate, me.vsnap) == 0);
        int pr;
        do {
            pr = gb_presentation_progress(me.pstate, 256);
        } while (!pr);
        CHECK(pr == 2);
        gb_presentation_snapshot_release(me.psnap);
        me.psnap = gb_presentation_capture(me.pstate);
        isrc = gb_presentation_image_source(me.psnap);
        CHECK(gb_scene_image_prepare(&fd, &isrc, 91, 2, 1 << 20, nullptr) == 0);
        CHECK(gb_scene_image_map(&img, fd, 1 << 20, nullptr) == 0);
        close(fd);
        vp = gb_scene_image_visual(img, 5);
        const struct gb_visual_style *v_paused = gb_scene_image_visual(img, 6);
        const struct gb_visual_style *v_vol = gb_scene_image_visual(img, 7);
        CHECK(vp && (vp->flags & GB_VISUAL_HAS_MARQUEE) &&
              fabsf(vp->marquee_speed - 48.0f) < 1e-4f);
        CHECK(!v_paused || !(v_paused->flags & GB_VISUAL_HAS_MARQUEE));
        CHECK(!v_vol || !(v_vol->flags & GB_VISUAL_HAS_MARQUEE));
        gb_scene_image_release(img);

        /* Unhover -> marquee clears cleanly. */
        CHECK(gb_presentation_set_pointer_state(me.pstate, 0, 0) == 1);
        CHECK(gb_presentation_begin(me.pstate, me.vsnap) == 0);
        do {
            pr = gb_presentation_progress(me.pstate, 256);
        } while (!pr);
        CHECK(pr == 2);
        gb_presentation_snapshot_release(me.psnap);
        me.psnap = gb_presentation_capture(me.pstate);
        isrc = gb_presentation_image_source(me.psnap);
        CHECK(gb_scene_image_prepare(&fd, &isrc, 91, 3, 1 << 20, nullptr) == 0);
        CHECK(gb_scene_image_map(&img, fd, 1 << 20, nullptr) == 0);
        close(fd);
        vp = gb_scene_image_visual(img, 5);
        CHECK(!vp || !(vp->flags & GB_VISUAL_HAS_MARQUEE));
        gb_scene_image_release(img);
        w1_env_destroy(&me);

        /* Invalid marquee values must fail style compilation cleanly. */
        const char *bad_cases[] = {"schema 1\n"
                                   "view main layout=row { text x { style marquee=-10 } }\n"
                                   "output view=main\n",
                                   "schema 1\n"
                                   "view main layout=row { text x { style marquee=9999 } }\n"
                                   "output view=main\n",
                                   "schema 1\n"
                                   "view main layout=row { text x { style marquee=fast } }\n"
                                   "output view=main\n"};
        for (size_t bi = 0; bi < sizeof(bad_cases) / sizeof(*bad_cases); ++bi) {
            struct gb_epoch_allocator ep_bad = {0};
            gb_epoch_init(&ep_bad, 1);
            struct gb_declarations *decl = style_compile(bad_cases[bi]);
            struct gb_view_snapshot *vsnap_bad = w1_make_snapshot(decl, "main", &ep_bad);
            struct gb_style_engine *se_bad = nullptr;
            struct gb_style_sheet *sh_bad = nullptr;
            struct gb_box_tree *bt_bad = nullptr;
            struct gb_presentation_program *pp_bad = nullptr;
            struct gb_style_error sterr = {0};
            CHECK(gb_style_engine_create(&se_bad, decl, nullptr, 0, 1 << 20) == 0);
            CHECK(gb_style_sheet_prepare(se_bad, vsnap_bad, &sh_bad, &sterr) == 0);
            CHECK(gb_box_tree_prepare(sh_bad, 1 << 20, &bt_bad, &sterr) == 0);
            CHECK(gb_presentation_program_create(&pp_bad, bt_bad, vsnap_bad, 1 << 20, &sterr) < 0);
            gb_box_tree_release(bt_bad);
            gb_style_sheet_release(sh_bad);
            gb_style_engine_destroy(&se_bad);
            gb_view_snapshot_release(vsnap_bad);
            gb_declarations_destroy(&decl);
        }
    }
}

/* ---- 24. custom_provider_scene_test (seeded warm AOT cache) -------------- */
static struct gb_reactor *cp_reactor;
static struct gb_services *cp_services;
static struct gb_scopes *cp_scopes;

static uint64_t cp_aot_deadline(void)
{
    return test_now() + UINT64_C(30'000'000'000);
}
static void cp_progress_all(void)
{
    if (cp_scopes)
        CHECK(gb_scopes_progress(cp_scopes, 16) == 0);
    CHECK(gb_services_progress(cp_services) == 0);
    for (unsigned j = 0; j < 64; ++j) {
        struct gb_service_result ev;
        int got = gb_services_next(cp_services, &ev);
        CHECK(got >= 0);
        if (!got)
            break;
        int handled = cp_scopes ? gb_scopes_deliver(cp_scopes, &ev) : -ENOENT;
        CHECK(handled == 0 || handled == -EAGAIN || handled == -ENOENT);
        if (handled == -EAGAIN)
            CHECK(gb_services_defer(cp_services, ev.owner, ev.capability, ev.operation) == 0);
    }
    struct gb_scope_notice notice;
    while (cp_scopes && gb_scopes_next(cp_scopes, &notice) > 0) {
    }
}
static void cp_turn(uint64_t end)
{
    uint64_t wake = end;
    CHECK(gb_services_wait_deadline(cp_services, wake, &wake) == 0);
    if (cp_scopes)
        CHECK(gb_scopes_wait_deadline(cp_scopes, wake, &wake) == 0);
    struct gb_io_event events[32];
    size_t count = 0;
    CHECK(gb_reactor_poll(cp_reactor, events, 32, wake, &count) == 0);
    for (size_t j = 0; j < count; ++j) {
        int handled = cp_scopes ? gb_scopes_dispatch(cp_scopes, &events[j]) : -ENOENT;
        if (handled == -ENOENT)
            handled = gb_event_dispatch(&events[j]);
        CHECK(handled == 0);
    }
    cp_progress_all();
}
static uint64_t cp_submit_action(const struct gb_scope_lease *lease, const char *name,
                                 const char *text)
{
    struct gb_config_value nodes[2] = {
        {.kind = GB_CONFIG_TABLE, .children = {1, text ? 1u : 0u}},
        {.key = GB_BYTES_LITERAL("text"),
         .kind = GB_CONFIG_STRING,
         .text = {(const uint8_t *)text, text ? (uint32_t)strlen(text) : 0}}};
    uint32_t nlen = (uint32_t)strlen(name), clen = 0;
    uint8_t img[1024];
    gb_put_u32(img, nlen);
    memcpy(img + 4, name, nlen);
    CHECK(gb_config_encode(img + 4 + nlen, (uint32_t)sizeof(img) - 4 - nlen, nodes, text ? 2 : 1, 0,
                           &clen, nullptr) == 0);
    struct gb_configured_status inst_st = {};
    CHECK(gb_scopes_instance_status(lease, &inst_st) == 0);
    struct gb_action act;
    CHECK(gb_action_open(&act, (struct gb_bytes){img, 4 + nlen + clen}) == 0);
    struct gb_scope_action handle = {};
    CHECK(gb_scopes_action_submit_borrowed(lease, inst_st.provider_epoch, &act, &handle) == 0);
    uint64_t end = cp_aot_deadline();
    for (;;) {
        cp_progress_all();
        struct gb_action_result out = {};
        int r = gb_scopes_action_status(&handle, &out);
        if (!r) {
            CHECK(out.outcome == GB_ACTION_SUCCEEDED && out.status == 0);
            CHECK(gb_scopes_action_release(&handle) == 0);
            return out.detail;
        }
        CHECK(r == -EINPROGRESS && test_now() < end);
        cp_turn(end);
    }
}
static uint64_t cp_await_widget_model(const struct gb_scope_lease *lease, uint64_t min_row_id,
                                      struct gb_model **model_out, uint64_t *clicks_out)
{
    uint64_t end = cp_aot_deadline();
    for (;;) {
        cp_progress_all();
        struct gb_model *m = nullptr;
        bool stale = false;
        if (gb_scopes_model(lease, GB_BYTES_LITERAL("widget"), &m, &stale) == 0) {
            if (!stale && gb_model_rows(m) == 1) {
                uint64_t rid = gb_model_row_id(m, 0);
                if (rid >= min_row_id) {
                    uint32_t c_clicks = 0;
                    struct gb_model_value vc = {};
                    CHECK(gb_model_find_column(m, GB_BYTES_LITERAL("clicks"), &c_clicks) == 0);
                    CHECK(gb_model_get(m, 0, c_clicks, &vc) == 0 && vc.present &&
                          vc.kind == GB_VALUE_U64);
                    if (clicks_out)
                        *clicks_out = vc.integer;
                    *model_out = m;
                    return rid;
                }
            }
            gb_model_release(m);
        }
        CHECK(test_now() < end);
        cp_turn(end);
    }
}
static void cp_verify_scene_gwp1(struct gb_presentation_snapshot *psnap, uint64_t gen,
                                 double expected_w, const char *expected_label)
{
    struct gb_scene_image_source isrc = gb_presentation_image_source(psnap);
    int fd = -1;
    CHECK(gb_scene_image_prepare(&fd, &isrc, 77, gen, 1 << 20, nullptr) == 0);
    struct gb_scene_image *img = nullptr;
    CHECK(gb_scene_image_map(&img, fd, 1 << 20, nullptr) == 0 && close(fd) == 0);

    struct gb_geometry_frame *gf = w1_run_layout(img, 320.0, 36.0);
    struct gb_geometry_box pbox = {};
    CHECK(gb_geometry_frame_box(gf, 1, &pbox) == 0);
    CHECK(fabs(pbox.width - expected_w) < 1e-5 && fabs(pbox.height - 26.0) < 1e-5);

    struct gb_paint_source psrc = gb_scene_image_paint(img);
    struct gb_paint_frame *pf = nullptr;
    CHECK(gb_paint_prepare(gf, &psrc, 77, gen, 1 << 20, &pf, nullptr) == 0);

    size_t cmd_bytes = 0;
    const uint8_t *cmds = gb_paint_frame_commands(pf, &cmd_bytes);
    CHECK(cmds != nullptr && cmd_bytes >= sizeof(struct gb_paint_provider));

    bool found_provider_op = false;
    size_t off = 0;
    while (off + sizeof(struct gb_paint_header) <= cmd_bytes) {
        struct gb_paint_header hdr;
        memcpy(&hdr, cmds + off, sizeof(hdr));
        if (hdr.kind == GB_PAINT_PROVIDER) {
            struct gb_paint_provider op;
            memcpy(&op, cmds + off, sizeof(op));
            CHECK(op.data != nullptr && op.length > GB_PROVIDER_SUBTREE_HEADER);
            CHECK(gb_get_u32(op.data) == GB_PROVIDER_SUBTREE_MAGIC);
            CHECK(fabs(op.width - expected_w) < 1e-5 && fabs(op.height - 26.0) < 1e-5);
            size_t llen = strlen(expected_label);
            CHECK(memmem(op.data, op.length, expected_label, llen) != nullptr);
            found_provider_op = true;
            off += sizeof(op);
        } else if (hdr.kind == GB_PAINT_FILL || hdr.kind == GB_PAINT_CLIP) {
            off += sizeof(struct gb_paint_rect);
        } else if (hdr.kind == GB_PAINT_RESET) {
            off += sizeof(struct gb_paint_header);
        } else if (hdr.kind == GB_PAINT_TEXT) {
            off += sizeof(struct gb_paint_text);
        } else if (hdr.kind == GB_PAINT_BOX) {
            off += sizeof(struct gb_paint_box);
        } else {
            break;
        }
    }
    CHECK(found_provider_op);

    int hfd = -1;
    CHECK(gb_hit_image_prepare(&hfd, pf, gen, GB_HIT_ORDERED, 1 << 20) == 0);
    struct gb_hit_context hctx = {77, gen, 3, 3, 320.0, 36.0};
    struct gb_hit_image *himg = nullptr;
    CHECK(gb_hit_image_map(&himg, hfd, &hctx, 1 << 20) == 0 && close(hfd) == 0);
    uint64_t hit_src = UINT64_MAX;
    CHECK(gb_hit_image_query(himg, pbox.x + 10.0, pbox.y + 10.0, &hit_src) == 1 && hit_src == 1);

    gb_hit_image_release(himg);
    gb_paint_frame_release(pf);
    gb_geometry_frame_release(gf);
    gb_scene_image_release(img);
}
static void cp_noop_view_notify(void *owner)
{
    (void)owner;
}
static int cp_inspect_provider_init(struct gb_inspect_builder *builder,
                                    const struct gb_inspect_provider_entry *entry)
{
    bool *ready = (bool *)builder;
    CHECK(entry->error == 0);
    if (entry->initialized)
        *ready = true;
    return 0;
}
static void cp_test_widget_dashboard(const char *compiler_bin, const char *worker_bin,
                                     const char *preparer_bin, int root, int cache, bool cursors)
{
    const char *kdl =
        "schema 1\n"
        "provider custom module=bundle:custom_provider_probe.wasm scope=global start=on-demand {\n"
        "    (array)imports bar.monotonic_ns\n"
        "    config table=widget\n"
        "    limits memory_pages=32 output_bytes=\"64KiB\" model_bytes=\"512KiB\"\n"
        "}\n"
        "view main layout=row { provider custom { config table=initially_empty } }\n"
        "output view=main\n";
    if (cursors)
        kdl = "schema 1\n"
              "provider custom module=bundle:custom_provider_probe.wasm start=on-demand {\n"
              "    (array)imports bar.monotonic_ns\n"
              "    config table=console_spans\n"
              "    limits memory_pages=32 output_bytes=\"64KiB\" model_bytes=\"512KiB\"\n"
              "}\n"
              "view main layout=row {\n"
              "    actions { click provider=custom action=move_cursor }\n"
              "    provider custom { config table=console_spans cell_width=4 }\n"
              "    provider custom { config table=console_spans cell_width=7 }\n"
              "    provider custom { config table=console_spans cell_width=4 }\n"
              "}\noutput view=main\n";
    struct gb_declarations *d = style_compile(kdl);
    struct gb_ring_config rc = gb_ring_default_config();
    struct gb_ring_diagnostic diag = {};
    struct gb_reactor *r = nullptr;
    CHECK(gb_reactor_create(&r, &rc, &diag) == 0);
    struct gb_epoch_allocator ep;
    gb_epoch_init(&ep, 900);
    struct gb_dashboard_options dopts = {.modules = {.compiler = compiler_bin,
                                                     .worker = worker_bin,
                                                     .preparer = preparer_bin,
                                                     .config_directory = root,
                                                     .bundle_directory = root,
                                                     .cache_directory = cache,
                                                     .file_parallelism = 2,
                                                     .service_budget = 2u << 20,
                                                     .allocation_budget = 2u << 20},
                                         .module_budget = {8, 16ULL << 20, 64ULL << 20},
                                         .registry_bytes = 1u << 20,
                                         .view_bytes = 4u << 20,
                                         .text_bytes = 1u << 20,
                                         .output_bytes = 65536,
                                         .starting_limit = 2,
                                         .timeout_ns = UINT64_C(30'000'000'000)};
    struct gb_dashboard *dash = nullptr;
    CHECK(gb_dashboard_start(&dash, r, d, &ep, &dopts) == 0);
    uint64_t out_ctx = 0;
    CHECK(gb_dashboard_output_open(dash, &out_ctx) == 0);
    struct gb_output_identity oid = {.name = GB_BYTES_LITERAL("DP-1")};
    struct gb_glob_workspace *ws = nullptr;
    struct gb_output_effective eff = {};
    CHECK(gb_declarations_resolve(d, GB_BYTES_LITERAL("main"), &oid, &ws, 1 << 20, &eff) == 0);
    struct gb_dashboard_view *dview = nullptr;
    CHECK(gb_dashboard_view_create(&dview, dash, out_ctx, &eff, cp_noop_view_notify, nullptr) == 0);

    struct gb_scope_action move = {};
    uint8_t action_bytes[256];
    uint64_t end = cp_aot_deadline();
    for (;;) {
        CHECK(gb_dashboard_progress(dash) >= 0);
        while (gb_dashboard_view_progress(dview, 512) > 0) {
        }
        struct gb_style_error view_error = gb_dashboard_view_error(dview);
        if (view_error.error)
            fprintf(stderr, "widget dashboard %u error %d at %u\n", (unsigned)cursors,
                    view_error.error, view_error.usage);
        CHECK(gb_dashboard_view_error(dview).error == 0);
        uint32_t active = 0;
        bool init_ready = false;
        CHECK(gb_dashboard_inspect_providers(dash, cp_inspect_provider_init,
                                             (struct gb_inspect_builder *)&init_ready,
                                             &active) == 0);
        struct gb_presentation_snapshot *snap = gb_dashboard_view_capture(dview);
        if (snap && active == 1 && init_ready) {
            if (!cursors) {
                gb_presentation_snapshot_release(snap);
                break;
            }
            struct gb_scene_image_source image = gb_presentation_image_source(snap);
            float x[3] = {};
            const uint8_t *projection[3];
            for (unsigned i = 0; i < 3; ++i) {
                struct gb_scene_image_item item;
                float caret[4];
                CHECK(!image.item(image.owner, i + 1, i + 1, &item));
                projection[i] = item.provider_subtree.data;
                int found = gb_provider_subtree_caret(item.provider_subtree, caret);
                CHECK(found >= 0);
                if (found)
                    x[i] = caret[0];
            }
            CHECK(projection[0] == projection[2] && x[0] == x[2]);
            if (!move.lifetime.registry && x[0] == 8 && x[1] == 14) {
                struct gb_view_snapshot *view = gb_presentation_input(snap);
                uint64_t owner;
                uint32_t action_id, count;
                const struct gb_config_value args = {.kind = GB_CONFIG_TABLE, .children = {1, 0}};
                struct gb_action action;
                gb_put_u32(action_bytes, 11);
                memcpy(action_bytes + 4, "move_cursor", 11);
                CHECK(!gb_config_encode(action_bytes + 15, sizeof(action_bytes) - 15, &args, 1, 0,
                                        &count, nullptr));
                CHECK(!gb_action_open(&action, (struct gb_bytes){action_bytes, count + 15}));
                CHECK(gb_view_snapshot_match_action(view, 0, GB_TRIGGER_CLICK, 272, &owner,
                                                    &action_id) == 1);
                CHECK(!gb_dashboard_action_submit(dash, view, owner, action_id, &action, &move));
            } else if (move.lifetime.registry && x[0] == 36 && x[1] == 63) {
                struct gb_action_result result;
                if (!gb_scopes_action_status(&move, &result)) {
                    CHECK(result.outcome == GB_ACTION_SUCCEEDED &&
                          !gb_scopes_action_release(&move));
                    gb_presentation_snapshot_release(snap);
                    break;
                }
            }
        }
        gb_presentation_snapshot_release(snap);
        CHECK(test_now() < end);
        uint64_t wake = test_now() + 5'000'000;
        CHECK(gb_dashboard_wait_deadline(dash, wake, &wake) == 0);
        struct gb_io_event events[32];
        size_t count = 0;
        CHECK(gb_reactor_poll(r, events, 32, wake, &count) == 0);
        for (size_t i = 0; i < count; ++i) {
            int handled = gb_dashboard_dispatch(dash, &events[i]);
            if (handled == -ENOENT)
                handled = gb_event_dispatch(&events[i]);
            CHECK(handled >= 0);
        }
    }

    CHECK(gb_dashboard_view_destroy(&dview) == 0);
    gb_output_effective_destroy(&eff);
    gb_glob_workspace_destroy(&ws);
    CHECK(gb_dashboard_output_close(dash, out_ctx) == 0);
    CHECK(gb_dashboard_stop(dash) == 0);
    end = cp_aot_deadline();
    while (!gb_dashboard_closed(dash)) {
        CHECK(gb_dashboard_progress(dash) >= 0 && test_now() < end);
        uint64_t wake = test_now() + 5'000'000;
        CHECK(gb_dashboard_wait_deadline(dash, wake, &wake) == 0);
        struct gb_io_event events[32];
        size_t count = 0;
        CHECK(gb_reactor_poll(r, events, 32, wake, &count) == 0);
        for (size_t i = 0; i < count; ++i) {
            int handled = gb_dashboard_dispatch(dash, &events[i]);
            if (handled == -ENOENT)
                handled = gb_event_dispatch(&events[i]);
            CHECK(handled >= 0);
        }
    }
    CHECK(gb_dashboard_destroy(&dash) == 0 && gb_reactor_destroy(&r) == 0);
    gb_declarations_destroy(&d);
}
static void test_custom_provider_scene(void)
{
    unsigned fds_before = si_descriptors();
    char compiler_bin[PATH_MAX], worker_bin[PATH_MAX], preparer_bin[PATH_MAX], wasm_src[PATH_MAX];
    gb_test_build_path(compiler_bin, sizeof(compiler_bin), "libexec/gaybar-compiler");
    gb_test_build_path(worker_bin, sizeof(worker_bin), "gaybar-worker");
    gb_test_build_path(preparer_bin, sizeof(preparer_bin), "libexec/gaybar-prepare");
    gb_test_build_path(wasm_src, sizeof(wasm_src), "tests/wasm/custom_provider_probe.wasm");
    if (access(wasm_src, R_OK) != 0)
        return;

    char root_dir[] = "/tmp/gaybar-custom-prov-XXXXXX";
    CHECK(mkdtemp(root_dir) != nullptr);
    int root = open(root_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(root >= 0);
    int cache = gb_test_open_seeded_cache(root, "cache");
    gb_test_copy_fd_into(root, "custom_provider_probe.wasm", wasm_src, 0600);

    struct gb_ring_config rc = gb_ring_default_config();
    struct gb_ring_diagnostic diag = {};
    CHECK(gb_reactor_create(&cp_reactor, &rc, &diag) == 0 &&
          gb_services_create(&cp_services, cp_reactor) == 0);

    struct gb_epoch_allocator epochs;
    gb_epoch_init(&epochs, 500);
    struct gb_scope_budget budget;
    gb_scope_budget_init(&budget, (struct gb_scope_limits){8, 16ULL << 20, 64ULL << 20});
    struct gb_scopes_options opts = {.backend = {.compiler = compiler_bin,
                                                 .worker = worker_bin,
                                                 .preparer = preparer_bin,
                                                 .epochs = &epochs,
                                                 .config_directory = root,
                                                 .bundle_directory = root,
                                                 .cache_directory = cache,
                                                 .file_parallelism = 2,
                                                 .service_budget = 2u << 20,
                                                 .allocation_budget = 2u << 20},
                                     .epochs = &epochs,
                                     .budget = &budget,
                                     .metadata_bytes = 2u << 20,
                                     .starting_limit = 2,
                                     .admission_timeout_ns = UINT64_C(30'000'000'000)};

    const char *kdl1 =
        "schema 1\n"
        "provider custom module=bundle:custom_provider_probe.wasm scope=global start=eager {\n"
        "    (array)imports bar.monotonic_ns\n"
        "    config table=widget\n"
        "    limits memory_pages=32 output_bytes=\"64KiB\" model_bytes=\"512KiB\"\n"
        "}\n"
        "view main layout=row {\n"
        "    style align=center\n"
        "    provider custom {\n"
        "        actions click=click\n"
        "        style role=widget accessibility_id=custom-wasm\n"
        "    }\n"
        "    text status\n"
        "}\n"
        "output view=main\n";

    struct gb_declarations *d1 = style_compile(kdl1);
    CHECK(gb_scopes_create(&cp_scopes, cp_reactor, cp_services, d1, &opts) == 0);
    struct gb_scope_lease lease1 = {};
    CHECK(gb_scopes_acquire(cp_scopes, 0, (struct gb_scope_contexts){}, &lease1) == 0);

    struct gb_view_program *vprog = nullptr;
    CHECK(gb_view_program_create(&vprog, d1, 1 << 22, nullptr) == 0);
    uint32_t nsources = gb_view_program_sources(vprog);
    struct gb_view_input vinputs[4] = {};
    for (uint32_t i = 0; i < nsources; ++i)
        vinputs[i].owner = 1;
    struct gb_view_state *vstate = nullptr;
    CHECK(gb_view_state_create(&vstate, vprog, 0, &epochs, 1 << 22) == 0);
    CHECK(gb_view_state_begin(vstate, nsources ? vinputs : nullptr, nsources) == 0);
    while (gb_view_state_progress(vstate, 256) == 0) {
    }
    struct gb_view_snapshot *vsnap = gb_view_state_snapshot(vstate);
    CHECK(vsnap != nullptr);

    struct gb_style_engine *sengine = nullptr;
    struct gb_style_sheet *sheet = nullptr;
    struct gb_box_tree *btree = nullptr;
    struct gb_presentation_program *pprog = nullptr;
    struct gb_text_budget *tbudget = nullptr;
    struct gb_presentation_state *pstate = nullptr;
    struct gb_style_error sterr = {};
    CHECK(gb_style_engine_create(&sengine, d1, nullptr, 0, 1 << 22) == 0 &&
          gb_style_sheet_prepare(sengine, vsnap, &sheet, &sterr) == 0 &&
          gb_box_tree_prepare(sheet, 1 << 20, &btree, &sterr) == 0 &&
          gb_presentation_program_create(&pprog, btree, vsnap, 1 << 22, &sterr) == 0 &&
          gb_text_budget_create(&tbudget, 1 << 20) == 0 &&
          gb_presentation_state_create(&pstate, pprog, &epochs, tbudget, 4096, 1 << 22) == 0);

    struct gb_model *wmodel = nullptr;
    uint64_t clicks = 99;
    uint64_t rid = cp_await_widget_model(&lease1, 1, &wmodel, &clicks);
    CHECK(clicks == 0);
    CHECK(gb_presentation_set_provider_model(pstate, 1, wmodel, nullptr) == 0);
    gb_model_release(wmodel);
    CHECK(gb_presentation_begin(pstate, vsnap) == 0);
    while (gb_presentation_progress(pstate, 256) == 0) {
    }
    struct gb_presentation_snapshot *psnap = gb_presentation_capture(pstate);
    CHECK(psnap != nullptr);
    cp_verify_scene_gwp1(psnap, 1, 88.0, "Wasm GWP1");

    CHECK(cp_submit_action(&lease1, "click", nullptr) == 1);
    rid = cp_await_widget_model(&lease1, rid + 1, &wmodel, &clicks);
    CHECK(clicks == 1);
    CHECK(gb_presentation_set_provider_model(pstate, 1, wmodel, nullptr) == 0);
    gb_model_release(wmodel);
    CHECK(gb_presentation_begin(pstate, vsnap) == 0);
    while (gb_presentation_progress(pstate, 256) == 0) {
    }
    gb_presentation_snapshot_release(psnap);
    psnap = gb_presentation_capture(pstate);
    uint64_t good_rev = gb_presentation_revision(psnap);
    cp_verify_scene_gwp1(psnap, 2, 104.0, "Clicked #1");

    static const struct {
        const char *mode;
        int expected_err;
    } bad_cases[] = {
        {"cyclic", -ELOOP},    {"self_root", -ELOOP},  {"nan", -ERANGE},
        {"bad_utf8", -EILSEQ}, {"truncated", -EPROTO}, {"bad_magic", -EPROTO},
    };
    for (size_t i = 0; i < sizeof(bad_cases) / sizeof(bad_cases[0]); ++i) {
        (void)cp_submit_action(&lease1, "corrupt", bad_cases[i].mode);
        rid = cp_await_widget_model(&lease1, rid + 1, &wmodel, nullptr);
        CHECK(gb_presentation_set_provider_model(pstate, 1, wmodel, nullptr) ==
              bad_cases[i].expected_err);
        gb_model_release(wmodel);
        struct gb_presentation_snapshot *preserved = gb_presentation_capture(pstate);
        CHECK(preserved == psnap && gb_presentation_revision(preserved) == good_rev);
        gb_presentation_snapshot_release(preserved);
        cp_verify_scene_gwp1(psnap, 3 + i, 104.0, "Clicked #1");
    }

    (void)cp_submit_action(&lease1, "corrupt", "recover");
    rid = cp_await_widget_model(&lease1, rid + 1, &wmodel, &clicks);
    gb_model_release(wmodel);
    CHECK(clicks == 1);

    const char *kdl2 =
        "schema 1\n"
        "provider custom module=bundle:custom_provider_probe.wasm scope=global start=eager {\n"
        "    (array)imports bar.monotonic_ns\n"
        "    config table=widget\n"
        "    limits memory_pages=48 output_bytes=\"64KiB\" model_bytes=\"512KiB\"\n"
        "}\n"
        "view main layout=row { provider custom { actions click=click } }\n"
        "output view=main\n";
    struct gb_declarations *d2 = style_compile(kdl2);
    uint64_t scan_owner = 0;
    struct gb_file_scan *scan = nullptr;
    CHECK(gb_epoch_reserve(&epochs, 1, &scan_owner) == 0 &&
          gb_file_scan_start(&scan, cp_reactor, scan_owner, d2, root, root, 2, 1 << 20,
                             UINT64_C(30'000'000'000), gb_test_preparer(), false) == 0);
    uint64_t end = cp_aot_deadline();
    while (gb_file_scan_result(scan, nullptr) != 1) {
        CHECK(test_now() < end && gb_file_scan_progress(scan) >= 0);
        if (gb_file_scan_result(scan, nullptr) != 1)
            cp_turn(end);
    }
    struct gb_scope_catalog *cat = nullptr;
    CHECK(gb_scopes_stage(cp_scopes, d2, scan, &cat) == 0);
    struct gb_scope_lease lease2 = {};
    int acq;
    while ((acq = gb_scopes_acquire_from(cp_scopes, cat, 0, (struct gb_scope_contexts){},
                                         &lease2)) == -EAGAIN) {
        CHECK(test_now() < end);
        cp_turn(end);
    }
    CHECK(acq == 0);
    for (;;) {
        cp_progress_all();
        struct gb_configured_status st = {};
        CHECK(gb_scopes_instance_status(&lease2, &st) == 0 && !st.error && test_now() < end);
        if (st.initialized)
            break;
        cp_turn(end);
    }
    struct gb_scope_change ch = {};
    CHECK(gb_scopes_publish(cp_scopes, cat, &ch) == 0 && ch.started == 1);
    CHECK(gb_file_scan_destroy(&scan) == 0 && gb_scopes_release(&lease1) == 0);
    for (;;) {
        cp_progress_all();
        struct gb_configured_status st = {};
        CHECK(gb_scopes_instance_status(&lease2, &st) == 0 && !st.error && test_now() < end);
        if (st.module.restore_completed)
            break;
        cp_turn(end);
    }
    rid = cp_await_widget_model(&lease2, rid + 1, &wmodel, &clicks);
    gb_model_release(wmodel);
    CHECK(clicks == 1);
    CHECK(cp_submit_action(&lease2, "click", nullptr) == 2);
    rid = cp_await_widget_model(&lease2, rid + 1, &wmodel, &clicks);
    CHECK(clicks == 2);
    CHECK(gb_presentation_set_provider_model(pstate, 1, wmodel, nullptr) == 0);
    gb_model_release(wmodel);
    CHECK(gb_presentation_begin(pstate, vsnap) == 0);
    while (gb_presentation_progress(pstate, 256) == 0) {
    }
    gb_presentation_snapshot_release(psnap);
    psnap = gb_presentation_capture(pstate);
    cp_verify_scene_gwp1(psnap, 10, 104.0, "Clicked #2");

    gb_presentation_snapshot_release(psnap);
    gb_presentation_state_destroy(&pstate);
    gb_text_budget_release(tbudget);
    gb_presentation_program_release(pprog);
    gb_box_tree_release(btree);
    gb_style_sheet_release(sheet);
    gb_style_engine_destroy(&sengine);
    gb_view_snapshot_release(vsnap);
    gb_view_state_destroy(&vstate);
    gb_view_program_release(vprog);

    CHECK(gb_scopes_release(&lease2) == 0 && gb_scopes_stop(cp_scopes) == 0);
    end = cp_aot_deadline();
    for (;;) {
        cp_progress_all();
        struct gb_scopes_status st = {};
        CHECK(gb_scopes_status(cp_scopes, &st) == 0 && test_now() < end);
        if (st.closed)
            break;
        cp_turn(end);
    }
    CHECK(gb_scopes_destroy(&cp_scopes) == 0);
    gb_declarations_destroy(&d2);
    gb_declarations_destroy(&d1);
    CHECK(gb_services_destroy(&cp_services) == 0 && gb_reactor_destroy(&cp_reactor) == 0);

    cp_test_widget_dashboard(compiler_bin, worker_bin, preparer_bin, root, cache, false);
    cp_test_widget_dashboard(compiler_bin, worker_bin, preparer_bin, root, cache, true);

    gb_test_wipe_dir(cache);
    CHECK(close(cache) == 0);
    CHECK(unlinkat(root, "custom_provider_probe.wasm", 0) == 0 &&
          unlinkat(root, "cache", AT_REMOVEDIR) == 0 && close(root) == 0 && rmdir(root_dir) == 0);
    CHECK(si_descriptors() == fds_before);
}

/* ---- 25. native layout Geometry, Paint Physical Stream, Regions & GSI4 Ext Suite ---- */
struct layout_test_box_style {
    struct gb_box_style style;
    struct gb_box_ext ext;
};

struct layout_test_tree {
    unsigned refs;
    uint32_t count;
    struct layout_test_box_style styles[32];
    uint32_t sources[32], parents[32], offsets[33], children[32], profiles[32];
    uint8_t kinds[32];
    double leaf_w[32], leaf_h[32], leaf_base[32];
};

static const struct gb_box_style *at_style(const void *owner, uint64_t idx)
{
    const struct layout_test_tree *t = owner;
    return idx < t->count ? &t->styles[idx].style : nullptr;
}
static void at_acq(void *owner)
{
    ++((struct layout_test_tree *)owner)->refs;
}
static void at_rel(void *owner)
{
    struct layout_test_tree *t = owner;
    CHECK(t->refs > 0);
    --t->refs;
}
static void at_init_node(struct layout_test_tree *t, uint32_t idx, uint32_t source, uint32_t parent,
                         enum gb_view_kind kind)
{
    t->sources[idx] = source;
    t->parents[idx] = idx ? (idx - parent) : 0;
    t->profiles[idx] = idx;
    t->kinds[idx] = (uint8_t)kind;
    t->styles[idx].style = gb_box_style_default();
    memset(&t->styles[idx].ext, 0, sizeof(t->styles[idx].ext));
    t->leaf_w[idx] = 0;
    t->leaf_h[idx] = 16;
    t->leaf_base[idx] = 12;
}
static void at_set_px(struct gb_box_style *s, enum gb_box_length_slot slot, double v)
{
    s->lengths[slot] = v;
    s->units = (s->units & ~(UINT64_C(7) << (slot * 3))) | ((uint64_t)GB_BOX_PX << (slot * 3));
}
static struct gb_layout_input at_input(struct layout_test_tree *t)
{
    /* Build explicit offsets/children CSR from parents[]. */
    uint32_t counts[32] = {0};
    for (uint32_t i = 1; i < t->count; ++i)
        ++counts[i - t->parents[i]];
    t->offsets[0] = 0;
    for (uint32_t i = 0; i < t->count; ++i)
        t->offsets[i + 1] = t->offsets[i] + counts[i];
    uint32_t cursor[32];
    memcpy(cursor, t->offsets, t->count * sizeof(uint32_t));
    for (uint32_t i = 1; i < t->count; ++i) {
        uint32_t p = i - t->parents[i];
        t->children[cursor[p]++] = i;
    }
    return (struct gb_layout_input){.count = t->count,
                                    .sources = t->sources,
                                    .parents = t->parents,
                                    .offsets = t->offsets,
                                    .children = t->children,
                                    .profiles = t->profiles,
                                    .kinds = t->kinds,
                                    .owner = t,
                                    .style = at_style,
                                    .acquire = at_acq,
                                    .release = at_rel,
                                    .implicit = false};
}
static struct gb_geometry_frame *at_solve(struct gb_geometry_state *s,
                                          const struct layout_test_tree *t,
                                          const struct gb_layout_input *new_in, double w, double h,
                                          gb_raster_scale scale)
{
    CHECK(gb_geometry_begin(s, new_in, w, h, scale) == 0);
    for (;;) {
        struct gb_geometry_query q;
        int r = gb_geometry_progress(s, 64, &q);
        CHECK(r >= 0);
        if (r == 2)
            break;
        if (r == 1) {
            double lw = t->leaf_w[q.node], lh = t->leaf_h[q.node], lb = t->leaf_base[q.node];
            struct gb_geometry_measurement m = {.content = {{lw, lw, lw}, {lh, lh, lh}},
                                                .baseline = {0.0, lb}};
            CHECK(gb_geometry_answer(s, &q, &m) == 0);
        }
    }
    return gb_geometry_snapshot(s);
}

struct reg_paint_owner {
    unsigned refs;
    uint32_t bg[8];
    struct gb_visual_style vis[8];
    bool has_vis[8];
    enum gb_paint_interactive inter[8];
    bool has_ovr[8];
    bool has_ovr_phys[8];
    struct gb_layout_log_box ovr_sp120[8];
    struct gb_layout_phys_box ovr_phys[8];
    struct gb_text_run run;
};
static void rpo_acq(void *o)
{
    ++((struct reg_paint_owner *)o)->refs;
}
static void rpo_rel(void *o)
{
    struct reg_paint_owner *r = o;
    CHECK(r->refs > 0);
    --r->refs;
}
static int rpo_item(const void *o, uint64_t node, uint64_t source, struct gb_paint_item *out)
{
    (void)source;
    const struct reg_paint_owner *r = o;
    memset(out, 0, sizeof(*out));
    out->background = r->bg[node];
    out->visual = r->has_vis[node] ? &r->vis[node] : nullptr;
    out->interactive = r->inter[node];
    if (r->has_ovr[node]) {
        out->has_box_override = true;
        out->box_override_sp120 = r->ovr_sp120[node];
        if (r->has_ovr_phys[node]) {
            out->has_box_override_phys = true;
            out->box_override_phys = r->ovr_phys[node];
        }
    }
    if (r->run.profile.length && node == 2)
        out->text = &r->run;
    return 0;
}

struct gsi3_ext_owner {
    unsigned refs;
    struct layout_test_box_style box;
    uint32_t zero, one;
    uint8_t kind;
};
static const struct gb_box_style *ge_style(const void *o, uint64_t idx)
{
    return idx == 0 ? &((const struct gsi3_ext_owner *)o)->box.style : nullptr;
}
static void ge_acq(void *o)
{
    ++((struct gsi3_ext_owner *)o)->refs;
}
static void ge_rel(void *o)
{
    --((struct gsi3_ext_owner *)o)->refs;
}
static int ge_item(const void *o, uint64_t node, uint64_t source, struct gb_scene_image_item *out)
{
    (void)o;
    (void)node;
    (void)source;
    memset(out, 0, sizeof(*out));
    out->background = 0xff223344u;
    return 0;
}
static const struct gb_text_style *ge_font(const void *o, uint64_t idx)
{
    (void)o;
    (void)idx;
    return nullptr;
}

struct r70_tree {
    unsigned refs;
    struct layout_test_box_style styles[71];
    uint32_t sources[71], parents[71], offsets[72], children[71], profiles[71];
    uint8_t kinds[71];
};
static const struct gb_box_style *r70_style(const void *owner, uint64_t idx)
{
    const struct r70_tree *t = owner;
    return idx < 71u ? &t->styles[idx].style : nullptr;
}
static void r70_acq(void *owner)
{
    ++((struct r70_tree *)owner)->refs;
}
static void r70_rel(void *owner)
{
    struct r70_tree *t = owner;
    CHECK(t->refs > 0);
    --t->refs;
}

static void test_scene_layout_integration(void)
{
    /* 1. BAR_TRIBAND: 4 regimes (center-lock, push-before-compress, elastic compress,
     *    joint cross-band priority shedding + Schmitt-trigger hysteresis). */
    {
        struct layout_test_tree t = {.refs = 1, .count = 9};
        at_init_node(&t, 0, 100, 0, GB_VIEW_TRIBAND);
        at_set_px(&t.styles[0].style, GB_BOX_COLUMN_GAP, 10);

        at_init_node(&t, 1, 101, 0, GB_VIEW_ROW); /* START band */
        at_set_px(&t.styles[1].style, GB_BOX_COLUMN_GAP, 4);
        at_init_node(&t, 2, 102, 1, GB_VIEW_ROW); /* s0: non-elidable, w=40 */
        at_set_px(&t.styles[2].style, GB_BOX_WIDTH, 40);
        at_set_px(&t.styles[2].style, GB_BOX_MIN_WIDTH, 40);
        t.styles[2].style.shrink = 0;
        t.styles[2].style.flags &= (uint8_t)~GB_BOX_ELIDABLE;
        t.styles[2].style.priority = 5;
        at_init_node(&t, 3, 103, 1, GB_VIEW_ROW); /* s1: elidable, w=60, prio=1, hyst=12 */
        at_set_px(&t.styles[3].style, GB_BOX_WIDTH, 60);
        at_set_px(&t.styles[3].style, GB_BOX_MIN_WIDTH, 60);
        t.styles[3].style.shrink = 0;
        t.styles[3].style.priority = 1;
        t.styles[3].style.hysteresis = 12;

        at_init_node(&t, 4, 104, 0, GB_VIEW_ROW); /* CENTER band */
        at_init_node(&t, 5, 105, 4, GB_VIEW_ROW); /* c0: elastic 80..50, prio=10 */
        at_set_px(&t.styles[5].style, GB_BOX_WIDTH, 80);
        at_set_px(&t.styles[5].style, GB_BOX_MIN_WIDTH, 50);
        t.styles[5].style.shrink = 1;
        t.styles[5].style.flags &= (uint8_t)~GB_BOX_ELIDABLE;
        t.styles[5].style.priority = 10;

        at_init_node(&t, 6, 106, 0, GB_VIEW_ROW); /* END band */
        at_set_px(&t.styles[6].style, GB_BOX_COLUMN_GAP, 4);
        at_init_node(&t, 7, 107, 6, GB_VIEW_ROW); /* e0: elidable, w=50, prio=0, hyst=12 */
        at_set_px(&t.styles[7].style, GB_BOX_WIDTH, 50);
        at_set_px(&t.styles[7].style, GB_BOX_MIN_WIDTH, 50);
        t.styles[7].style.shrink = 0;
        t.styles[7].style.priority = 0;
        t.styles[7].style.hysteresis = 12;
        at_init_node(&t, 8, 108, 6, GB_VIEW_ROW); /* e1: non-elidable, w=40 */
        at_set_px(&t.styles[8].style, GB_BOX_WIDTH, 40);
        at_set_px(&t.styles[8].style, GB_BOX_MIN_WIDTH, 40);
        t.styles[8].style.shrink = 0;
        t.styles[8].style.flags &= (uint8_t)~GB_BOX_ELIDABLE;
        t.styles[8].style.priority = 5;

        struct gb_layout_input in = at_input(&t);
        struct gb_geometry_state *s = nullptr;
        CHECK(gb_geometry_state_create(&s, &in, 1 << 22) == 0);

        /* Regime 1 (wide W=400): center-locked at (400 - 80) / 2 = 160 */
        struct gb_geometry_frame *f = at_solve(s, &t, nullptr, 400, 32, 120);
        struct gb_geometry_box bc, bs1, be0;
        CHECK(gb_geometry_frame_has_phys(f));
        CHECK(gb_geometry_frame_box(f, 5, &bc) == 0 && bc.x == 160 && bc.width == 80 && !bc.flags);
        CHECK(gb_geometry_frame_box(f, 3, &bs1) == 0 && !bs1.flags);
        CHECK(gb_geometry_frame_box(f, 7, &be0) == 0 && !be0.flags);
        gb_geometry_frame_release(f);

        /* Regime 2 (push-before-compress W=300): START=104, gap=10 -> center pushed to 114,
         * still full preferred width 80 (104+10+80+10+94 = 298 <= 300). */
        f = at_solve(s, &t, nullptr, 300, 32, 120);
        CHECK(gb_geometry_frame_box(f, 5, &bc) == 0 && bc.x == 114 && bc.width == 80 && !bc.flags);
        gb_geometry_frame_release(f);

        /* Regime 3 (elastic compress W=280): total pref=298, c0 compresses from 80 -> 62,
         * no item shed yet (298 - 280 = 18 <= elastic room 30). */
        f = at_solve(s, &t, nullptr, 280, 32, 120);
        CHECK(gb_geometry_frame_box(f, 5, &bc) == 0 && bc.width == 62 && !bc.flags);
        CHECK(gb_geometry_frame_box(f, 7, &be0) == 0 && !be0.flags);
        gb_geometry_frame_release(f);

        /* Regime 4 (joint cross-band shedding W=250): exceeds compressed min 268 ->
         * lowest priority e0 (prio=0) sheds FIRST while s1 (prio=1) and c0 (prio=10) survive. */
        f = at_solve(s, &t, nullptr, 250, 32, 120);
        CHECK(gb_geometry_frame_box(f, 7, &be0) == 0 && (be0.flags & GB_GEOMETRY_HIDDEN) &&
              gb_geometry_frame_active_variant(f, 7) == 1u);
        CHECK(gb_geometry_frame_box(f, 3, &bs1) == 0 && !bs1.flags);
        CHECK(gb_geometry_frame_box(f, 5, &bc) == 0 && !bc.flags);
        gb_geometry_frame_release(f);

        /* Hysteresis ratchet: widening slightly to W=304 (< 298 + 12 = 310) keeps e0 hidden;
         * widening past 312 recovers e0 cleanly. */
        f = at_solve(s, &t, nullptr, 304, 32, 120);
        CHECK(gb_geometry_frame_box(f, 7, &be0) == 0 && (be0.flags & GB_GEOMETRY_HIDDEN));
        gb_geometry_frame_release(f);

        f = at_solve(s, &t, nullptr, 320, 32, 120);
        CHECK(gb_geometry_frame_box(f, 7, &be0) == 0 && !be0.flags &&
              gb_geometry_frame_active_variant(f, 7) == 0u);
        gb_geometry_frame_release(f);

        gb_geometry_state_destroy(&s);
        CHECK(t.refs == 1);
    }

    /* 2. VIEW_THAT_FITS (`GB_VIEW_FITS`) */
    {
        struct layout_test_tree t = {.refs = 1, .count = 5};
        at_init_node(&t, 0, 1, 0, GB_VIEW_ROW);
        at_init_node(&t, 1, 2, 0, GB_VIEW_FITS);
        t.styles[1].style.grow = 1;
        at_init_node(&t, 2, 3, 1, GB_VIEW_ROW);
        at_set_px(&t.styles[2].style, GB_BOX_WIDTH, 200);
        at_set_px(&t.styles[2].style, GB_BOX_HEIGHT, 24);
        at_init_node(&t, 3, 4, 1, GB_VIEW_ROW);
        at_set_px(&t.styles[3].style, GB_BOX_WIDTH, 100);
        at_set_px(&t.styles[3].style, GB_BOX_HEIGHT, 24);
        at_init_node(&t, 4, 5, 1, GB_VIEW_ROW);
        at_set_px(&t.styles[4].style, GB_BOX_WIDTH, 40);
        at_set_px(&t.styles[4].style, GB_BOX_HEIGHT, 24);

        struct gb_layout_input in = at_input(&t);
        struct gb_geometry_state *s = nullptr;
        CHECK(gb_geometry_state_create(&s, &in, 1 << 22) == 0);

        struct gb_geometry_box b2, b3, b4;
        struct gb_geometry_frame *f = at_solve(s, &t, nullptr, 240, 32, 120);
        CHECK(gb_geometry_frame_has_phys(f) && gb_geometry_frame_active_variant(f, 1) == 0u);
        CHECK(gb_geometry_frame_box(f, 2, &b2) == 0 && !b2.flags &&
              gb_geometry_frame_box(f, 3, &b3) == 0 && (b3.flags & GB_GEOMETRY_HIDDEN) &&
              gb_geometry_frame_box(f, 4, &b4) == 0 && (b4.flags & GB_GEOMETRY_HIDDEN));
        gb_geometry_frame_release(f);

        f = at_solve(s, &t, nullptr, 140, 32, 120);
        CHECK(gb_geometry_frame_active_variant(f, 1) == 1u);
        CHECK(gb_geometry_frame_box(f, 2, &b2) == 0 && (b2.flags & GB_GEOMETRY_HIDDEN) &&
              gb_geometry_frame_box(f, 3, &b3) == 0 && !b3.flags &&
              gb_geometry_frame_box(f, 4, &b4) == 0 && (b4.flags & GB_GEOMETRY_HIDDEN));
        gb_geometry_frame_release(f);

        f = at_solve(s, &t, nullptr, 60, 32, 120);
        CHECK(gb_geometry_frame_active_variant(f, 1) == 2u);
        CHECK(gb_geometry_frame_box(f, 2, &b2) == 0 && (b2.flags & GB_GEOMETRY_HIDDEN) &&
              gb_geometry_frame_box(f, 3, &b3) == 0 && (b3.flags & GB_GEOMETRY_HIDDEN) &&
              gb_geometry_frame_box(f, 4, &b4) == 0 && !b4.flags);
        gb_geometry_frame_release(f);

        gb_geometry_state_destroy(&s);
        CHECK(t.refs == 1);
    }

    /* 3. Persistent FIXED / TABULAR / HYSTERESIS Firewalls (Path 0) + Incremental Patch APIs
     *    + Live Cross-Revision Topology Reconciliation + 0-Relayout Follower Stepping +
     *    Intrinsic Popup Measurement */
    {
        struct layout_test_tree t = {.refs = 1, .count = 5};
        at_init_node(&t, 0, 1, 0, GB_VIEW_ROW);
        at_init_node(&t, 1, 10, 0, GB_VIEW_TEXT);
        t.styles[1].style.firewall = GB_BOX_FIREWALL_FIXED;
        t.leaf_w[1] = 60;
        at_init_node(&t, 2, 20, 0, GB_VIEW_TEXT);
        t.styles[2].style.firewall = GB_BOX_FIREWALL_TABULAR;
        t.leaf_w[2] = 60;
        at_init_node(&t, 3, 30, 0, GB_VIEW_TEXT);
        t.styles[3].style.firewall = GB_BOX_FIREWALL_HYSTERESIS;
        t.styles[3].style.hysteresis = 10;
        t.leaf_w[3] = 60;
        at_init_node(&t, 4, 40, 0, GB_VIEW_ROW);
        at_set_px(&t.styles[4].style, GB_BOX_WIDTH, 40);

        struct gb_layout_input in = at_input(&t);
        struct gb_geometry_state *s = nullptr;
        CHECK(gb_geometry_state_create(&s, &in, 1 << 22) == 0);
        struct gb_geometry_frame *f = at_solve(s, &t, nullptr, 400, 32, 160);
        struct gb_geometry_box b4;
        CHECK(gb_geometry_frame_box(f, 4, &b4) == 0 && b4.x == 180);
        gb_geometry_frame_release(f);

        /* FIXED firewall absorbs width wiggle (60 -> 85) with Path 0 (0 containers solved) */
        struct gb_geometry_measurement m85 = {.content = {{85, 85, 85}, {16, 16, 16}},
                                              .baseline = {0, 12}};
        CHECK(gb_geometry_patch_leaf_invalidate(s, 10, &m85) == 0 &&
              gb_geometry_commit_patches(s, 400, 32, 160) == 0);
        struct gb_layout_frame_stats st = gb_geometry_state_last_stats(s);
        f = gb_geometry_snapshot(s);
        CHECK(st.firewall_contained && st.containers_solved == 0 &&
              gb_geometry_frame_box(f, 4, &b4) == 0 && b4.x == 180);
        size_t dmg_n = 0;
        bool dmg_v = false;
        CHECK(gb_geometry_frame_damage(f, &dmg_n, &dmg_v) != nullptr && dmg_v && dmg_n >= 1);
        gb_geometry_frame_release(f);

        /* TABULAR firewall: shrink 60->50 absorbed (Path 0); grow 60->75 ratchets; shrink 75->62
         * absorbed */
        struct gb_geometry_measurement m50 = {.content = {{50, 50, 50}, {16, 16, 16}},
                                              .baseline = {0, 12}};
        CHECK(gb_geometry_patch_leaf_invalidate(s, 20, &m50) == 0 &&
              gb_geometry_commit_patches(s, 400, 32, 160) == 0);
        st = gb_geometry_state_last_stats(s);
        f = gb_geometry_snapshot(s);
        CHECK(st.firewall_contained && st.containers_solved == 0 &&
              gb_geometry_frame_box(f, 4, &b4) == 0 && b4.x == 180);
        gb_geometry_frame_release(f);

        struct gb_geometry_measurement m75 = {.content = {{75, 75, 75}, {16, 16, 16}},
                                              .baseline = {0, 12}};
        CHECK(gb_geometry_patch_leaf_invalidate(s, 20, &m75) == 0 &&
              gb_geometry_commit_patches(s, 400, 32, 160) == 0);
        f = gb_geometry_snapshot(s);
        CHECK(gb_geometry_frame_box(f, 4, &b4) == 0 && b4.x == 195);
        gb_geometry_frame_release(f);

        struct gb_geometry_measurement m62 = {.content = {{62, 62, 62}, {16, 16, 16}},
                                              .baseline = {0, 12}};
        CHECK(gb_geometry_patch_leaf_invalidate(s, 20, &m62) == 0 &&
              gb_geometry_commit_patches(s, 400, 32, 160) == 0);
        st = gb_geometry_state_last_stats(s);
        f = gb_geometry_snapshot(s);
        CHECK(st.firewall_contained && st.containers_solved == 0 &&
              gb_geometry_frame_box(f, 4, &b4) == 0 && b4.x == 195);
        gb_geometry_frame_release(f);

        /* HYSTERESIS(10) firewall: shrink 60->54 absorbed (Path 0); shrink 60->45 snaps down */
        struct gb_geometry_measurement m54 = {.content = {{54, 54, 54}, {16, 16, 16}},
                                              .baseline = {0, 12}};
        CHECK(gb_geometry_patch_leaf_invalidate(s, 30, &m54) == 0 &&
              gb_geometry_commit_patches(s, 400, 32, 160) == 0);
        st = gb_geometry_state_last_stats(s);
        f = gb_geometry_snapshot(s);
        CHECK(st.firewall_contained && st.containers_solved == 0 &&
              gb_geometry_frame_box(f, 4, &b4) == 0 && b4.x == 195);
        gb_geometry_frame_release(f);

        struct gb_geometry_measurement m45 = {.content = {{45, 45, 45}, {16, 16, 16}},
                                              .baseline = {0, 12}};
        CHECK(gb_geometry_patch_leaf_invalidate(s, 30, &m45) == 0 &&
              gb_geometry_commit_patches(s, 400, 32, 160) == 0);
        f = gb_geometry_snapshot(s);
        CHECK(gb_geometry_frame_box(f, 4, &b4) == 0 && b4.x == 180);
        gb_geometry_frame_release(f);

        /* Attach subpixel follower to src=40 before live topology reconciliation */
        int32_t fid = gb_geometry_attach_follower(s, 40, 30000);
        CHECK(fid >= 0);
        struct gb_layout_log_box fsp0 = {0};
        struct gb_layout_phys_box fph0 = {0};
        CHECK(gb_geometry_get_follower_boxes(s, fid, &fsp0, &fph0) && fsp0.u0 == 180 * 120);

        /* Live topology reconciliation (INSERT src=25 + REORDER src=30 & src=40):
         * TABULAR src=20 MUST retain its 75px fw_stable_w even though rev2 reports 62px,
         * and active follower MUST survive! */
        struct layout_test_tree t2 = {.refs = 1, .count = 6};
        at_init_node(&t2, 0, 1, 0, GB_VIEW_ROW);
        at_init_node(&t2, 1, 10, 0, GB_VIEW_TEXT);
        t2.styles[1].style.firewall = GB_BOX_FIREWALL_FIXED;
        t2.leaf_w[1] = 60;
        at_init_node(&t2, 2, 20, 0, GB_VIEW_TEXT);
        t2.styles[2].style.firewall = GB_BOX_FIREWALL_TABULAR;
        t2.leaf_w[2] = 62;
        at_init_node(&t2, 3, 25, 0, GB_VIEW_ROW); /* newly inserted */
        at_set_px(&t2.styles[3].style, GB_BOX_WIDTH, 30);
        at_init_node(&t2, 4, 40, 0, GB_VIEW_ROW); /* reordered before 30 */
        at_set_px(&t2.styles[4].style, GB_BOX_WIDTH, 40);
        at_init_node(&t2, 5, 30, 0, GB_VIEW_TEXT);
        t2.styles[5].style.firewall = GB_BOX_FIREWALL_HYSTERESIS;
        t2.styles[5].style.hysteresis = 10;
        t2.leaf_w[5] = 45;

        struct gb_layout_input in2 = at_input(&t2);
        f = at_solve(s, &t2, &in2, 400, 32, 160);
        struct gb_geometry_box b20, b25, b40;
        CHECK(gb_geometry_frame_box(f, 2, &b20) == 0 && b20.width == 75);
        CHECK(gb_geometry_frame_box(f, 3, &b25) == 0 && b25.x == 135 && b25.width == 30);
        CHECK(gb_geometry_frame_box(f, 4, &b40) == 0 && b40.x == 165 && b40.width == 40);
        struct gb_layout_log_box anc = {0};
        CHECK(gb_geometry_frame_sp120_by_source(f, 40, &anc) && anc.u0 == 165 * 120 &&
              anc.u1 == 205 * 120);
        gb_geometry_frame_release(f);

        /* Retarget follower to src=25 (x=135..165) and step at 240Hz with 0 layout solves */
        CHECK(gb_geometry_retarget_follower(s, fid, 25) == 0 && gb_geometry_followers_animating(s));
        struct gb_layout_damage_rect fdmg[8];
        size_t fdmg_n = 0;
        CHECK(gb_geometry_step_followers(s, 4167, 160, fdmg, 8, &fdmg_n) == 0);
        st = gb_geometry_state_last_stats(s);
        CHECK(st.containers_solved == 0 && st.firewall_contained && fdmg_n >= 1);
        struct gb_layout_log_box fsp1 = {0};
        struct gb_layout_phys_box fph1 = {0};
        CHECK(gb_geometry_get_follower_boxes(s, fid, &fsp1, &fph1));
        CHECK(fsp1.u0 < fsp0.u0 && fsp1.u0 > 135 * 120);

        /* Intrinsic popup query must not disturb live firewall watermark or follower state */
        struct gb_layout_intrinsic_size intr = {0};
        CHECK(gb_geometry_measure_intrinsic(s, 0, (double)NAN, &intr) == 0 &&
              intr.pref_w_sp == 250 * 120);
        struct gb_layout_log_box fsp_after = {0};
        CHECK(gb_geometry_get_follower_boxes(s, fid, &fsp_after, nullptr) &&
              fsp_after.u0 == fsp1.u0);

        /* Step follower until convergence */
        for (unsigned step_i = 0; step_i < 200 && gb_geometry_followers_animating(s); ++step_i)
            CHECK(gb_geometry_step_followers(s, 4167, 160, fdmg, 8, &fdmg_n) == 0);
        CHECK(!gb_geometry_followers_animating(s));
        CHECK(gb_geometry_get_follower_boxes(s, fid, &fsp_after, nullptr) &&
              fsp_after.u0 == 135 * 120 && fsp_after.u1 == 165 * 120);

        /* Indefinite NAN popup viewport on Native native layout */
        f = at_solve(s, &t2, nullptr, (double)NAN, (double)NAN, 160);
        double vp[2] = {0};
        gb_geometry_frame_viewport(f, vp);
        CHECK(vp[0] == 250.0 && vp[1] == 16.0 && gb_geometry_frame_has_phys(f));
        gb_geometry_frame_release(f);

        CHECK(gb_geometry_detach_follower(s, fid) == 0);
        gb_geometry_state_destroy(&s);
        CHECK(t.refs == 1 && t2.refs == 1);
    }

    /* 4. Exact Shared-Edge Cumulative N/120 & binary64 Physical Snapping (native layout + CSS
     * paths) */
    {
        gb_raster_scale scales[5] = {160, 200, 150, 180, gb_scale_from_factor(1.234567)};
        /* Native native layout: 3 equal-grow boxes in 100px row */
        struct layout_test_tree t = {.refs = 1, .count = 4};
        at_init_node(&t, 0, 1, 0, GB_VIEW_ROW);
        for (uint32_t i = 1; i <= 3; ++i) {
            at_init_node(&t, i, 10 + i, 0, GB_VIEW_ROW);
            t.styles[i].style.grow = 1.0;
        }
        struct gb_layout_input in = at_input(&t);
        struct gb_geometry_state *s = nullptr;
        CHECK(gb_geometry_state_create(&s, &in, 1 << 22) == 0);
        for (size_t si = 0; si < 5; ++si) {
            struct gb_geometry_frame *f = at_solve(s, &t, nullptr, 100, 30, scales[si]);
            CHECK(gb_geometry_frame_has_phys(f) && gb_geometry_frame_scale(f) == scales[si]);
            struct gb_layout_phys_box p0 = gb_geometry_frame_phys(f, 0);
            struct gb_layout_phys_box p1 = gb_geometry_frame_phys(f, 1);
            struct gb_layout_phys_box p2 = gb_geometry_frame_phys(f, 2);
            struct gb_layout_phys_box p3 = gb_geometry_frame_phys(f, 3);
            CHECK(p1.x0 == 0 && p1.x1 == p2.x0 && p2.x1 == p3.x0 && p3.x1 == p0.x1);
            gb_geometry_frame_release(f);
        }
        gb_geometry_state_destroy(&s);

        /* Unified engine: 3 percentage-width children (33.333333%) snapped onto exact lattice */
        struct layout_test_tree tc = {.refs = 1, .count = 4};
        at_init_node(&tc, 0, 1, 0, GB_VIEW_ROW);
        for (uint32_t i = 1; i <= 3; ++i) {
            at_init_node(&tc, i, 20 + i, 0, GB_VIEW_ROW);
            tc.styles[i].style.lengths[GB_BOX_WIDTH] = (i < 3) ? (100.0 / 3.0) : (100.0 / 3.0);
            tc.styles[i].style.units =
                (tc.styles[i].style.units & ~UINT64_C(7)) | (uint64_t)GB_BOX_PERCENT;
        }
        struct gb_layout_input inc = at_input(&tc);
        CHECK(gb_geometry_state_create(&s, &inc, 1 << 22) == 0);
        for (size_t si = 0; si < 5; ++si) {
            struct gb_geometry_frame *f = at_solve(s, &tc, nullptr, 100, 30, scales[si]);
            CHECK(gb_geometry_frame_has_phys(f) && gb_geometry_frame_scale(f) == scales[si]);
            struct gb_layout_phys_box p0 = gb_geometry_frame_phys(f, 0);
            struct gb_layout_phys_box p1 = gb_geometry_frame_phys(f, 1);
            struct gb_layout_phys_box p2 = gb_geometry_frame_phys(f, 2);
            struct gb_layout_phys_box p3 = gb_geometry_frame_phys(f, 3);
            CHECK(p1.x0 == 0 && p1.x1 == p2.x0 && p2.x1 == p3.x0 && p3.x1 == p0.x1);
            gb_geometry_frame_release(f);
        }
        gb_geometry_state_destroy(&s);
        CHECK(t.refs == 1 && tc.refs == 1);
    }

    /* 5. Single-Pass Clipped input_rects_sp120, Inward Corner-Radius-Inset opaque_rects_sp120,
     *    Pre-Snapped gb_paint_frame_op_phys & Follower Box Override */
    {
        /* Tree:
         * 0: root ROW (200x60), transparent, non-interactive
         * 1: CLIP container (50x40 at x=0), border_radius=0, non-interactive
         *    2: TEXT child (120x20, overflows parent 50x40!), interactive=YES, opaque solid + r=5.2
         * 3: opaque gradient box (40x40 at x=50), all stops alpha=1.0, r=0, interactive=YES
         * 4: translucent gradient box (40x40 at x=90), stop1 alpha=0.5, interactive=NO
         * 5: opacity=0.5 container (30x40 at x=130), non-interactive
         *    6: opaque 0xffffffff child (30x40 inside opacity=0.5!), interactive=NO
         * 7: follower-overridden box (10x10 at x=160), opaque solid, interactive=YES
         */
        struct layout_test_tree t = {.refs = 1, .count = 8};
        at_init_node(&t, 0, 1, 0, GB_VIEW_ROW);
        t.styles[0].style.align = GB_FLOW_START;
        at_init_node(&t, 1, 2, 0, GB_VIEW_ROW);
        at_set_px(&t.styles[1].style, GB_BOX_WIDTH, 50);
        at_set_px(&t.styles[1].style, GB_BOX_HEIGHT, 40);
        t.styles[1].style.shrink = 0;
        t.styles[1].style.overflow = GB_BOX_CLIP;
        at_init_node(&t, 2, 3, 1, GB_VIEW_TEXT);
        at_set_px(&t.styles[2].style, GB_BOX_WIDTH, 120);
        at_set_px(&t.styles[2].style, GB_BOX_HEIGHT, 20);
        t.styles[2].style.shrink = 0;
        t.leaf_w[2] = 120;
        t.leaf_h[2] = 20;
        t.leaf_base[2] = 14;
        at_init_node(&t, 3, 4, 0, GB_VIEW_ROW);
        at_set_px(&t.styles[3].style, GB_BOX_WIDTH, 40);
        at_set_px(&t.styles[3].style, GB_BOX_HEIGHT, 40);
        t.styles[3].style.shrink = 0;
        at_init_node(&t, 4, 5, 0, GB_VIEW_ROW);
        at_set_px(&t.styles[4].style, GB_BOX_WIDTH, 40);
        at_set_px(&t.styles[4].style, GB_BOX_HEIGHT, 40);
        t.styles[4].style.shrink = 0;
        at_init_node(&t, 5, 6, 0, GB_VIEW_ROW);
        at_set_px(&t.styles[5].style, GB_BOX_WIDTH, 30);
        at_set_px(&t.styles[5].style, GB_BOX_HEIGHT, 40);
        t.styles[5].style.shrink = 0;
        at_init_node(&t, 6, 7, 5, GB_VIEW_ROW);
        at_set_px(&t.styles[6].style, GB_BOX_WIDTH, 30);
        at_set_px(&t.styles[6].style, GB_BOX_HEIGHT, 40);
        t.styles[6].style.shrink = 0;
        at_init_node(&t, 7, 8, 0, GB_VIEW_ROW);
        at_set_px(&t.styles[7].style, GB_BOX_WIDTH, 10);
        at_set_px(&t.styles[7].style, GB_BOX_HEIGHT, 10);
        t.styles[7].style.shrink = 0;

        struct gb_layout_input in = at_input(&t);
        struct gb_geometry_state *s = nullptr;
        CHECK(gb_geometry_state_create(&s, &in, 1 << 22) == 0);
        struct gb_geometry_frame *gf = at_solve(s, &t, nullptr, 200, 60, 180 /* 1.5x */);
        gb_geometry_state_destroy(&s);

        struct gb_text_style ts = gb_text_style_default();
        uint32_t tsz = 0;
        CHECK(gb_text_profile_size(&ts, &tsz) == 0);
        uint8_t *tbuf = malloc(tsz);
        CHECK(tbuf && gb_text_profile_write(&ts, tbuf, tsz, &tsz) == 0);

        struct reg_paint_owner ro = {.refs = 1};
        ro.run = (struct gb_text_run){.profile = {tbuf, tsz}, .identity = 7};
        for (unsigned i = 0; i < 8; ++i) {
            ro.vis[i] = gb_visual_style_default();
            ro.inter[i] = GB_PAINT_INTERACTIVE_NO;
        }
        /* Node 2: interactive, opaque solid 0xff112233, border_radius={5.2, 3, 4, 2} -> inset
         * 6*120=720 */
        ro.bg[2] = 0xff112233u;
        ro.vis[2].border_radius[0] = 5.2f;
        ro.vis[2].border_radius[1] = 3.0f;
        ro.vis[2].border_radius[2] = 4.0f;
        ro.vis[2].border_radius[3] = 2.0f;
        ro.vis[2].flags = GB_VISUAL_HAS_RADIUS;
        ro.has_vis[2] = true;
        ro.inter[2] = GB_PAINT_INTERACTIVE_YES;
        /* Node 3: interactive, all-opaque gradient */
        ro.vis[3].flags = GB_VISUAL_HAS_GRADIENT;
        ro.vis[3].gradient_count = 2;
        ro.vis[3].gradient_stops[0] =
            (struct gb_gradient_stop){.color = {1, 0, 0, 1}, .offset = 0.0f};
        ro.vis[3].gradient_stops[1] =
            (struct gb_gradient_stop){.color = {0, 0, 1, 1}, .offset = 1.0f};
        ro.has_vis[3] = true;
        ro.inter[3] = GB_PAINT_INTERACTIVE_YES;
        /* Node 4: translucent gradient (must NOT appear in opaque_rects!) */
        ro.vis[4].flags = GB_VISUAL_HAS_GRADIENT;
        ro.vis[4].gradient_count = 2;
        ro.vis[4].gradient_stops[0] =
            (struct gb_gradient_stop){.color = {1, 0, 0, 1}, .offset = 0.0f};
        ro.vis[4].gradient_stops[1] =
            (struct gb_gradient_stop){.color = {0, 0, 1, 0.5f}, .offset = 1.0f};
        ro.has_vis[4] = true;
        /* Node 5: opacity=0.5 container with opaque Node 6 child (must NOT appear in opaque_rects!)
         */
        ro.vis[5].opacity = 0.5f;
        ro.has_vis[5] = true;
        ro.bg[6] = 0xffffffffu;
        /* Node 7: follower override to [170.5..190.5, 4..24] */
        ro.bg[7] = 0xff445566u;
        ro.inter[7] = GB_PAINT_INTERACTIVE_YES;
        ro.has_ovr[7] = true;
        ro.has_ovr_phys[7] = true;
        ro.ovr_sp120[7] =
            (struct gb_layout_log_box){170 * 120 + 60, 4 * 120, 190 * 120 + 60, 24 * 120};
        ro.ovr_phys[7] = (struct gb_layout_phys_box){256, 6, 286, 36};

        struct gb_paint_source psrc = {&ro, rpo_acq, rpo_rel, rpo_item, false, nullptr};
        struct gb_paint_frame *pf = nullptr;
        CHECK(gb_paint_prepare_reclaim(gf, &psrc, 1, 1, 180, 1 << 20, nullptr, &pf, nullptr) == 0);
        CHECK(gb_paint_frame_has_phys(pf) && gb_paint_frame_phys_scale(pf) == 180 &&
              gb_paint_frame_scale(pf) == 0);

        size_t in_cnt = 0, op_cnt = 0;
        const struct gb_layout_log_box *in_r = gb_paint_frame_input_rects_sp120(pf, &in_cnt);
        const struct gb_layout_log_box *op_r = gb_paint_frame_opaque_rects_sp120(pf, &op_cnt);
        /* Input rects: node 2 clipped to [0..50, 0..20], node 3 [50..90, 0..40], node 7 override */
        CHECK(in_cnt == 3);
        CHECK(in_r[0].u0 == 0 && in_r[0].v0 == 0 && in_r[0].u1 == 50 * 120 &&
              in_r[0].v1 == 20 * 120);
        CHECK(in_r[1].u0 == 50 * 120 && in_r[1].v0 == 0 && in_r[1].u1 == 90 * 120 &&
              in_r[1].v1 == 40 * 120);
        CHECK(in_r[2].u0 == ro.ovr_sp120[7].u0 && in_r[2].u1 == ro.ovr_sp120[7].u1);

        /* Opaque rects: node 2 inset by ceil(5.2)*120=720 & clipped to 50*120 => [720..6000,
         * 720..1680], node 3 [6000..10800, 0..4800], node 7 override; nodes 4, 5, 6 EXCLUDED! */
        CHECK(op_cnt == 3);
        bool saw_n2_op = false, saw_n3_op = false, saw_n7_op = false;
        for (size_t k = 0; k < op_cnt; ++k) {
            if (op_r[k].u0 == 720 && op_r[k].v0 == 720 && op_r[k].u1 == 50 * 120 &&
                op_r[k].v1 == 20 * 120 - 720)
                saw_n2_op = true;
            if (op_r[k].u0 == 50 * 120 && op_r[k].v0 == 0 && op_r[k].u1 == 90 * 120 &&
                op_r[k].v1 == 40 * 120)
                saw_n3_op = true;
            if (op_r[k].u0 == ro.ovr_sp120[7].u0 && op_r[k].u1 == ro.ovr_sp120[7].u1)
                saw_n7_op = true;
        }
        CHECK(saw_n2_op && saw_n3_op && saw_n7_op);

        /* Verify gb_paint_frame_op_phys on emitted commands (including follower override & text
         * baseline) */
        size_t cmd_bytes = 0;
        const uint8_t *cmds = gb_paint_frame_commands(pf, &cmd_bytes);
        bool saw_n2_text = false, saw_n7_fill = false;
        size_t off = 0;
        while (off < cmd_bytes) {
            struct gb_paint_header h;
            memcpy(&h, cmds + off, sizeof(h));
            struct gb_layout_phys_box op_p = {0};
            int32_t op_base = 0;
            bool ok = gb_paint_frame_op_phys(pf, off, &op_p, &op_base);
            if (h.kind == GB_PAINT_TEXT && h.node == 2) {
                CHECK(ok && op_p.x0 == 0 && op_p.x1 == 180 && op_base == 21);
                saw_n2_text = true;
            }
            if (h.kind == GB_PAINT_FILL && h.node == 7) {
                CHECK(ok && op_p.x0 == 256 && op_p.y0 == 6 && op_p.x1 == 286 && op_p.y1 == 36);
                saw_n7_fill = true;
            }
            switch (h.kind) {
            case GB_PAINT_FILL:
            case GB_PAINT_CLIP:
                off += sizeof(struct gb_paint_rect);
                break;
            case GB_PAINT_RCLIP:
                off += sizeof(struct gb_paint_rclip);
                break;
            case GB_PAINT_BOX:
            case GB_PAINT_SHADOW:
                off += sizeof(struct gb_paint_box);
                break;
            case GB_PAINT_LAYER_PUSH:
                off += sizeof(struct gb_paint_layer);
                break;
            case GB_PAINT_TEXT:
                off += sizeof(struct gb_paint_text);
                break;
            case GB_PAINT_TEXT_EXT:
                off += sizeof(struct gb_paint_text_ext);
                break;
            case GB_PAINT_IMAGE:
                off += sizeof(struct gb_paint_image);
                break;
            case GB_PAINT_PROVIDER:
                off += sizeof(struct gb_paint_provider);
                break;
            default:
                off += sizeof(struct gb_paint_header);
                break;
            }
        }
        CHECK(saw_n2_text && saw_n7_fill);

        /* Also verify rounded overflow=CLIP ancestor clips child's opaque rect by ceil(r)*120 */
        {
            struct layout_test_tree tr = {.refs = 1, .count = 2};
            at_init_node(&tr, 0, 1, 0, GB_VIEW_ROW);
            tr.styles[0].style.overflow = GB_BOX_CLIP;
            at_init_node(&tr, 1, 2, 0, GB_VIEW_ROW);
            at_set_px(&tr.styles[1].style, GB_BOX_WIDTH, 100);
            at_set_px(&tr.styles[1].style, GB_BOX_HEIGHT, 40);
            struct gb_layout_input inr = at_input(&tr);
            struct gb_geometry_state *sr = nullptr;
            CHECK(gb_geometry_state_create(&sr, &inr, 1 << 22) == 0);
            struct gb_geometry_frame *gfr = at_solve(sr, &tr, nullptr, 100, 40, 120);
            gb_geometry_state_destroy(&sr);

            struct reg_paint_owner ror = {.refs = 1};
            ror.vis[0] = gb_visual_style_default();
            ror.vis[0].border_radius[0] = 6.2f;
            ror.vis[0].flags = GB_VISUAL_HAS_RADIUS;
            ror.has_vis[0] = true;
            ror.inter[0] = GB_PAINT_INTERACTIVE_NO;
            ror.bg[1] = 0xff112233u; /* sharp-cornered opaque child inside r=6.2 rounded clip */
            ror.inter[1] = GB_PAINT_INTERACTIVE_NO;
            struct gb_paint_source rpsrc = {&ror, rpo_acq, rpo_rel, rpo_item, false, nullptr};
            struct gb_paint_frame *rpf = nullptr;
            CHECK(gb_paint_prepare_reclaim(gfr, &rpsrc, 1, 1, 120, 1 << 20, nullptr, &rpf,
                                           nullptr) == 0);
            size_t rop_cnt = 0;
            const struct gb_layout_log_box *rop = gb_paint_frame_opaque_rects_sp120(rpf, &rop_cnt);
            CHECK(rop_cnt == 1 && rop[0].u0 == 7 * 120 && rop[0].v0 == 7 * 120 &&
                  rop[0].u1 == (100 - 7) * 120 && rop[0].v1 == (40 - 7) * 120);
            gb_paint_frame_release(rpf);
            gb_geometry_frame_release(gfr);
            CHECK(ror.refs == 1 && tr.refs == 1);
        }

        gb_paint_frame_release(pf);
        gb_geometry_frame_release(gf);
        free_sized(tbuf, tsz);
        CHECK(ro.refs == 1 && t.refs == 1);
    }

    /* 6. GSI4 box_valid/box_ext_valid & GB_VIEW_TRIBAND > 3 Rejection Matrix */
    {
        struct gsi3_ext_owner o = {.refs = 1, .one = 1, .kind = GB_VIEW_TRIBAND};
        o.box.style = gb_box_style_default();
        o.box.style.firewall = GB_BOX_FIREWALL_HYSTERESIS;
        o.box.style.hysteresis = 8.0;
        o.box.style.flags |= GB_BOX_FOLLOWER;
        o.box.style.follower_tau = 45.0;

        struct gb_scene_image_source src = {.layout = {.count = 1,
                                                       .sources = &o.zero,
                                                       .parents = &o.zero,
                                                       .offsets = &o.zero,
                                                       .children = &o.one,
                                                       .profiles = &o.zero,
                                                       .kinds = &o.kind,
                                                       .owner = &o,
                                                       .style = ge_style,
                                                       .acquire = ge_acq,
                                                       .release = ge_rel,
                                                       .implicit = true},
                                            .boxes = 1,
                                            .fonts = 0,
                                            .owner = &o,
                                            .font = ge_font,
                                            .item = ge_item,
                                            .hit_test = false};
        int fd = -1;
        struct gb_scene_image_error err = {0};
        CHECK(gb_scene_image_prepare(&fd, &src, 1, 1, 1 << 20, &err) == 0 && fd >= 0);
        struct gb_scene_image *img = nullptr;
        CHECK(gb_scene_image_map(&img, fd, 1 << 20, &err) == 0 && img != nullptr);
        gb_scene_image_release(img);
        CHECK(close(fd) == 0);

        /* Reject invalid firewall, negative hysteresis, negative follower_tau, invalid flags,
         * invalid ext_tag, and invalid gb_box_ext border when ext_tag is set. */
        for (unsigned bad = 0; bad < 6; ++bad) {
            struct gb_box_style saved_style = o.box.style;
            struct gb_box_ext saved_ext = o.box.ext;
            if (bad == 0)
                o.box.style.firewall = 4;
            else if (bad == 1)
                o.box.style.hysteresis = -1.0;
            else if (bad == 2)
                o.box.style.follower_tau = -0.5;
            else if (bad == 3)
                o.box.style.flags = GB_BOX_GLASS_ROUNDED;
            else if (bad == 4)
                o.box.style.ext_tag = 1;
            else {
                o.box.style.ext_tag = GB_BOX_EXT_MAGIC;
                o.box.ext.border[0] = -1.0;
            }
            fd = -1;
            CHECK(gb_scene_image_prepare(&fd, &src, 1, 2 + bad, 1 << 20, &err) == -EINVAL &&
                  fd < 0);
            o.box.style = saved_style;
            o.box.ext = saved_ext;
        }

        /* Reject GB_VIEW_TRIBAND with 4 children cleanly in GSI4 prepare! */
        uint32_t tb_src[5] = {0, 1, 2, 3, 4};
        uint32_t tb_par[5] = {0, 1, 2, 3, 4};
        uint32_t tb_ari[5] = {4, 0, 0, 0, 0};
        uint32_t tb_ext[5] = {5, 1, 1, 1, 1};
        uint32_t tb_prof[5] = {0, 0, 0, 0, 0};
        uint8_t tb_kind[5] = {GB_VIEW_TRIBAND, GB_VIEW_ROW, GB_VIEW_ROW, GB_VIEW_ROW, GB_VIEW_ROW};
        struct gb_scene_image_source bad_tb = src;
        bad_tb.layout.count = 5;
        bad_tb.layout.sources = tb_src;
        bad_tb.layout.parents = tb_par;
        bad_tb.layout.offsets = tb_ari;
        bad_tb.layout.children = tb_ext;
        bad_tb.layout.profiles = tb_prof;
        bad_tb.layout.kinds = tb_kind;
        fd = -1;
        CHECK(gb_scene_image_prepare(&fd, &bad_tb, 1, 9, 1 << 20, &err) == -EINVAL && fd < 0);
        CHECK(o.refs == 1);
    }

    /* 7. CSS ROW flex-overflow natively in native layout: flex_shrink=0 & gap preserved under
     * overflow */
    {
        struct layout_test_tree t = {.refs = 1, .count = 4};
        at_init_node(&t, 0, 1, 0, GB_VIEW_ROW);
        at_set_px(&t.styles[0].style, GB_BOX_PADDING_LEFT, 12);
        at_set_px(&t.styles[0].style, GB_BOX_PADDING_RIGHT, 12);
        at_set_px(&t.styles[0].style, GB_BOX_COLUMN_GAP, 12);
        t.styles[0].style.align = GB_FLOW_CENTER;

        /* Image leaf (min_content=0, natural=3x2, explicit 24x24, flex_shrink=0) */
        at_init_node(&t, 1, 2, 0, GB_VIEW_IMAGE);
        at_set_px(&t.styles[1].style, GB_BOX_WIDTH, 24);
        at_set_px(&t.styles[1].style, GB_BOX_HEIGHT, 24);
        t.styles[1].style.shrink = 0;

        /* Flexible text (grow=1, shrink=1, min_width=48, natural=120x16) */
        at_init_node(&t, 2, 3, 0, GB_VIEW_TEXT);
        t.styles[2].style.grow = 1;
        t.styles[2].style.shrink = 1;
        at_set_px(&t.styles[2].style, GB_BOX_MIN_WIDTH, 48);

        /* Wide non-shrinking text (flex_shrink=0, natural=200x16) */
        at_init_node(&t, 3, 4, 0, GB_VIEW_TEXT);
        t.styles[3].style.shrink = 0;

        struct gb_layout_input in = at_input(&t);
        struct gb_geometry_state *s = nullptr;
        CHECK(gb_geometry_state_create(&s, &in, 1 << 22) == 0);

        /* Viewport W=200 (inner=176): req=24+12+120+12+200=368 > 176.
         * Only node 2 shrinks (120 -> 48). Node 1 stays 24x24 at x=12, y=4;
         * gap stays 12; node 3 stays 200 wide and cleanly overflows right edge. */
        CHECK(gb_geometry_begin(s, nullptr, 200, 32, 120) == 0);
        for (;;) {
            struct gb_geometry_query q;
            int r = gb_geometry_progress(s, 64, &q);
            CHECK(r >= 0);
            if (r == 2)
                break;
            if (r == 1) {
                struct gb_geometry_measurement m = {};
                if (q.node == 1)
                    m = (struct gb_geometry_measurement){.content = {{0, 3, 3}, {0, 2, 2}}};
                else if (q.node == 2)
                    m = (struct gb_geometry_measurement){.content = {{48, 120, 120}, {16, 16, 16}}};
                else
                    m = (struct gb_geometry_measurement){
                        .content = {{200, 200, 200}, {16, 16, 16}}};
                CHECK(gb_geometry_answer(s, &q, &m) == 0);
            }
        }
        struct gb_geometry_frame *f = gb_geometry_snapshot(s);
        CHECK(gb_geometry_frame_has_phys(f));
        struct gb_geometry_box b1, b2, b3;
        CHECK(gb_geometry_frame_box(f, 1, &b1) == 0 && gb_geometry_frame_box(f, 2, &b2) == 0 &&
              gb_geometry_frame_box(f, 3, &b3) == 0);
        CHECK(b1.x == 12 && b1.y == 4 && b1.width == 24 && b1.height == 24);
        CHECK(b2.x == 48 && b2.width == 48 && b2.y == 8 && b2.height == 16);
        CHECK(b3.x == 108 && b3.width == 200 && b3.y == 8 && b3.height == 16);
        gb_geometry_frame_release(f);

        gb_geometry_state_destroy(&s);
        CHECK(t.refs == 1);
    }

    /* 8. Adversarial Audit Regressions (Items 1..7) */
    {
        /* 8a. px -> larger % tree stays 100% in unified persistent gb_layout_ctx (0 fallback,
         * 0 OOB; find_source, commit_patches, measure_intrinsic, followers all work on % trees) */
        struct layout_test_tree t1 = {.refs = 1, .count = 3};
        at_init_node(&t1, 0, 100, 0, GB_VIEW_ROW);
        at_init_node(&t1, 1, 101, 0, GB_VIEW_ROW);
        at_set_px(&t1.styles[1].style, GB_BOX_WIDTH, 40);
        at_set_px(&t1.styles[1].style, GB_BOX_HEIGHT, 20);
        at_init_node(&t1, 2, 102, 0, GB_VIEW_ROW);
        at_set_px(&t1.styles[2].style, GB_BOX_WIDTH, 50);
        at_set_px(&t1.styles[2].style, GB_BOX_HEIGHT, 20);
        struct gb_layout_input in1 = at_input(&t1);
        struct gb_geometry_state *s = nullptr;
        CHECK(gb_geometry_state_create(&s, &in1, 1 << 22) == 0);
        struct gb_geometry_frame *f1 = at_solve(s, &t1, nullptr, 200, 20, 120);
        CHECK(gb_geometry_frame_has_phys(f1));
        CHECK(gb_geometry_state_find_source(s, 101, nullptr, nullptr));
        gb_geometry_frame_release(f1);

        struct layout_test_tree t2 = {.refs = 1, .count = 12};
        at_init_node(&t2, 0, 200, 0, GB_VIEW_ROW);
        for (uint32_t k = 1; k < 12; ++k) {
            at_init_node(&t2, k, 200 + k, 0, GB_VIEW_ROW);
            if (k == 1) {
                t2.styles[k].style.lengths[GB_BOX_WIDTH] = 25.0;
                t2.styles[k].style.units =
                    (t2.styles[k].style.units & ~(UINT64_C(7) << (GB_BOX_WIDTH * 3))) |
                    ((uint64_t)GB_BOX_PERCENT << (GB_BOX_WIDTH * 3));
            } else {
                at_set_px(&t2.styles[k].style, GB_BOX_WIDTH, 10);
            }
            at_set_px(&t2.styles[k].style, GB_BOX_HEIGHT, 20);
        }
        struct gb_layout_input in2 = at_input(&t2);
        struct gb_geometry_frame *f2 = at_solve(s, &t2, &in2, 200, 20, 120);
        struct gb_geometry_box bp1 = {0};
        CHECK(gb_geometry_frame_has_phys(f2) && gb_geometry_frame_count(f2) == 12 &&
              gb_geometry_frame_box(f2, 1, &bp1) == 0 && bp1.width == 50.0);
        struct gb_layout_intrinsic_size intr = {0};
        CHECK(!gb_geometry_state_find_source(s, 101, nullptr, nullptr));
        CHECK(gb_geometry_state_find_source(s, 201, nullptr, nullptr));
        CHECK(gb_geometry_measure_intrinsic(s, 0, 200, &intr) == 0);
        CHECK(gb_geometry_patch_paint_dirty(s, 201) == 0 &&
              gb_geometry_commit_patches(s, 200, 20, 120) == 0);
        int32_t pfid = gb_geometry_attach_follower(s, 201, 30000);
        CHECK(pfid >= 0 && gb_geometry_step_followers(s, 4000, 120, nullptr, 0, nullptr) == 0 &&
              gb_geometry_detach_follower(s, pfid) == 0);
        gb_geometry_frame_release(f2);

        /* Switch back to t1 and test pre-busy -ENOSPC preserves prior state & unified layout ctx */
        struct gb_geometry_frame *f3 = at_solve(s, &t1, &in1, 200, 20, 120);
        CHECK(gb_geometry_frame_has_phys(f3) &&
              gb_geometry_state_find_source(s, 101, nullptr, nullptr));
        /* Craft a 1000-node input whose candidate+index (~56KB) exceeds evicted 16KB slabs */
        uint32_t big_src[1000], big_par[1000], big_off[1001], big_ch[1000], big_prof[1000];
        uint8_t big_kind[1000];
        big_off[0] = 0;
        for (uint32_t k = 0; k < 1000; ++k) {
            big_src[k] = 900 + k;
            big_par[k] = k; /* parent delta: node 0 is parent of 1..999 */
            big_off[k + 1] = 999;
            big_ch[k] = k + 1;
            big_prof[k] = k ? 1 : 0;
            big_kind[k] = GB_VIEW_ROW;
        }
        struct gb_layout_input in_big = in1;
        in_big.count = 1000;
        in_big.sources = big_src;
        in_big.parents = big_par;
        in_big.offsets = big_off;
        in_big.children = big_ch;
        in_big.profiles = big_prof;
        in_big.kinds = big_kind;
        in_big.implicit = false;
        size_t cur_used = gb_geometry_allocation(s);
        CHECK(gb_geometry_set_budget(s, cur_used) == 0);
        CHECK(gb_geometry_begin(s, &in_big, 200, 20, 120) == -ENOSPC);
        /* Prior input (t1) and native layout state remain intact after pre-busy failure */
        CHECK(gb_geometry_state_find_source(s, 101, nullptr, nullptr));
        CHECK(gb_geometry_set_budget(s, 1 << 22) == 0);
        CHECK(gb_geometry_commit_patches(s, 200, 20, 120) == 0);
        gb_geometry_frame_release(f3);
        gb_geometry_state_destroy(&s);
        CHECK(t1.refs == 1 && t2.refs == 1);

        /* 8b. Mid-HFW cancel invalidates canceled candidate (cannot commit_patches canceled tree)
         */
        struct layout_test_tree th = {.refs = 1, .count = 2};
        at_init_node(&th, 0, 300, 0, GB_VIEW_ROW);
        at_init_node(&th, 1, 301, 0, GB_VIEW_TEXT);
        th.styles[1].style.shrink = 1;
        struct gb_layout_input inh = at_input(&th);
        CHECK(gb_geometry_state_create(&s, &inh, 1 << 22) == 0);
        /* Publish initial valid non-wrapping frame first */
        CHECK(gb_geometry_begin(s, nullptr, 200, 32, 120) == 0);
        for (;;) {
            struct gb_geometry_query q;
            int r = gb_geometry_progress(s, 32, &q);
            CHECK(r >= 0);
            if (r == 2)
                break;
            if (r == 1) {
                struct gb_geometry_measurement m = {.content = {{60, 60, 60}, {16, 16, 16}}};
                CHECK(gb_geometry_answer(s, &q, &m) == 0);
            }
        }
        struct gb_geometry_frame *fh0 = gb_geometry_snapshot(s);
        CHECK(fh0 && gb_geometry_frame_has_phys(fh0));
        /* Now start a narrowing HFW pass and cancel mid-LAYOUT_PHASE_HFW_QUERY */
        CHECK(gb_geometry_begin(s, nullptr, 50, 32, 120) == 0);
        bool saw_hfw = false;
        for (;;) {
            struct gb_geometry_query q;
            int r = gb_geometry_progress(s, 16, &q);
            CHECK(r >= 0);
            if (r == 1) {
                if (!isfinite(q.width)) {
                    struct gb_geometry_measurement m = {.content = {{20, 100, 100}, {16, 16, 16}}};
                    CHECK(gb_geometry_answer(s, &q, &m) == 0);
                } else {
                    saw_hfw = true;
                    gb_geometry_cancel(s);
                    break;
                }
            }
        }
        CHECK(saw_hfw);
        CHECK(!gb_geometry_state_find_source(s, 301, nullptr, nullptr));
        CHECK(gb_geometry_commit_patches(s, 50, 32, 120) == -ENOENT);
        /* Prior committed snapshot is preserved */
        struct gb_geometry_frame *fh1 = gb_geometry_snapshot(s);
        CHECK(fh1 == fh0);
        gb_geometry_frame_release(fh1);
        gb_geometry_frame_release(fh0);
        gb_geometry_state_destroy(&s);
        CHECK(th.refs == 1);

        /* 8c. Follower slot > 0 survives native layout rebuild after detaching slot 0 */
        struct layout_test_tree tf = {.refs = 1, .count = 3};
        at_init_node(&tf, 0, 400, 0, GB_VIEW_ROW);
        at_init_node(&tf, 1, 401, 0, GB_VIEW_ROW);
        at_set_px(&tf.styles[1].style, GB_BOX_WIDTH, 40);
        at_set_px(&tf.styles[1].style, GB_BOX_HEIGHT, 20);
        at_init_node(&tf, 2, 402, 0, GB_VIEW_ROW);
        at_set_px(&tf.styles[2].style, GB_BOX_WIDTH, 60);
        at_set_px(&tf.styles[2].style, GB_BOX_HEIGHT, 20);
        struct gb_layout_input inf = at_input(&tf);
        CHECK(gb_geometry_state_create(&s, &inf, 1 << 22) == 0);
        struct gb_geometry_frame *ff0 = at_solve(s, &tf, nullptr, 200, 20, 120);
        gb_geometry_frame_release(ff0);
        int32_t fid0 = gb_geometry_attach_follower(s, 401, 45000);
        int32_t fid1 = gb_geometry_attach_follower(s, 402, 45000);
        CHECK(fid0 == 0 && fid1 == 1);
        CHECK(gb_geometry_detach_follower(s, fid0) == 0);
        /* Trigger full native layout rebuild via structural root change (justify START -> CENTER)
         */
        tf.styles[0].style.justify = GB_FLOW_PACK_CENTER;
        struct gb_geometry_frame *ff1 = at_solve(s, &tf, &inf, 200, 20, 120);
        gb_geometry_frame_release(ff1);
        struct gb_layout_log_box flb = {0};
        struct gb_layout_phys_box fpb = {0};
        CHECK(gb_geometry_get_follower_boxes(s, fid1, &flb, &fpb));
        CHECK(flb.u0 == 90 * 120 && flb.u1 == 150 * 120 && fpb.x0 == 90 && fpb.x1 == 150);
        CHECK(gb_geometry_retarget_follower(s, fid1, 401) == 0);
        CHECK(gb_geometry_detach_follower(s, fid1) == 0);
        gb_geometry_state_destroy(&s);
        CHECK(tf.refs == 1);

        /* 8d. Unified gb_layout_ctx does NOT clip overflow=VISIBLE children */
        struct layout_test_tree tc = {.refs = 1, .count = 5};
        at_init_node(&tc, 0, 500, 0, GB_VIEW_ROW);
        at_init_node(&tc, 1, 501, 0, GB_VIEW_ROW);
        tc.styles[1].style.lengths[GB_BOX_WIDTH] = 25.0; /* 50px on CSS path */
        tc.styles[1].style.units =
            (tc.styles[1].style.units & ~(UINT64_C(7) << (GB_BOX_WIDTH * 3))) |
            ((uint64_t)GB_BOX_PERCENT << (GB_BOX_WIDTH * 3));
        at_set_px(&tc.styles[1].style, GB_BOX_HEIGHT, 20);
        tc.styles[1].style.overflow = GB_BOX_VISIBLE;
        at_init_node(&tc, 2, 502, 1, GB_VIEW_ROW);
        at_set_px(&tc.styles[2].style, GB_BOX_WIDTH, 120);
        at_set_px(&tc.styles[2].style, GB_BOX_HEIGHT, 20);
        tc.styles[2].style.shrink = 0;
        at_init_node(&tc, 3, 503, 0, GB_VIEW_ROW);
        at_set_px(&tc.styles[3].style, GB_BOX_WIDTH, 50);
        at_set_px(&tc.styles[3].style, GB_BOX_HEIGHT, 20);
        tc.styles[3].style.overflow = GB_BOX_CLIP;
        at_init_node(&tc, 4, 504, 3, GB_VIEW_ROW);
        at_set_px(&tc.styles[4].style, GB_BOX_WIDTH, 120);
        at_set_px(&tc.styles[4].style, GB_BOX_HEIGHT, 20);
        tc.styles[4].style.shrink = 0;
        struct gb_layout_input inc = at_input(&tc);
        CHECK(gb_geometry_state_create(&s, &inc, 1 << 22) == 0);
        struct gb_geometry_frame *fc = at_solve(s, &tc, nullptr, 200, 20, 120);
        CHECK(gb_geometry_frame_has_phys(fc));
        struct gb_layout_phys_box c2 = gb_geometry_frame_clip(fc, 2);
        struct gb_layout_phys_box c4 = gb_geometry_frame_clip(fc, 4);
        CHECK(c2.x0 == 0 && c2.y0 == 0 && c2.x1 == 120 && c2.y1 == 20);
        CHECK(c4.x0 == 50 && c4.y0 == 0 && c4.x1 == 100 && c4.y1 == 20);
        gb_geometry_frame_release(fc);
        gb_geometry_state_destroy(&s);
        CHECK(tc.refs == 1);

        /* 8e. Live reconciliation on retained leaf: max_w + height:30->AUTO & leaf padding */
        struct layout_test_tree tl = {.refs = 1, .count = 2};
        at_init_node(&tl, 0, 600, 0, GB_VIEW_ROW);
        tl.styles[0].style.align = GB_FLOW_START;
        at_init_node(&tl, 1, 601, 0, GB_VIEW_TEXT);
        at_set_px(&tl.styles[1].style, GB_BOX_MAX_WIDTH, 200);
        at_set_px(&tl.styles[1].style, GB_BOX_HEIGHT, 30);
        tl.leaf_w[1] = 80;
        tl.leaf_h[1] = 20;
        struct gb_layout_input inl = at_input(&tl);
        CHECK(gb_geometry_state_create(&s, &inl, 1 << 22) == 0);
        struct gb_geometry_frame *fl0 = at_solve(s, &tl, nullptr, 300, 40, 120);
        struct gb_geometry_box bl;
        CHECK(gb_geometry_frame_has_phys(fl0) && gb_geometry_frame_box(fl0, 1, &bl) == 0 &&
              bl.width == 80 && bl.height == 30);
        gb_geometry_frame_release(fl0);
        /* Change max_w 200->150 and height 30->AUTO on retained leaf */
        at_set_px(&tl.styles[1].style, GB_BOX_MAX_WIDTH, 150);
        tl.styles[1].style.units =
            (tl.styles[1].style.units & ~(UINT64_C(7) << (GB_BOX_HEIGHT * 3))) |
            ((uint64_t)GB_BOX_AUTO << (GB_BOX_HEIGHT * 3));
        tl.styles[1].style.lengths[GB_BOX_HEIGHT] = 0;
        struct gb_geometry_frame *fl1 = at_solve(s, &tl, &inl, 300, 40, 120);
        CHECK(gb_geometry_frame_has_phys(fl1) && gb_geometry_frame_box(fl1, 1, &bl) == 0 &&
              bl.width == 80 && bl.height == 20);
        gb_geometry_frame_release(fl1);
        /* Add 10+10 horizontal padding on retained leaf */
        at_set_px(&tl.styles[1].style, GB_BOX_PADDING_LEFT, 10);
        at_set_px(&tl.styles[1].style, GB_BOX_PADDING_RIGHT, 10);
        struct gb_geometry_frame *fl2 = at_solve(s, &tl, &inl, 300, 40, 120);
        CHECK(gb_geometry_frame_has_phys(fl2) && gb_geometry_frame_box(fl2, 1, &bl) == 0 &&
              bl.width == 100 && bl.height == 20);
        gb_geometry_frame_release(fl2);
        gb_geometry_state_destroy(&s);
        CHECK(tl.refs == 1);

        /* 8f. Explicit 0px max_width/width & ROW overflow=SCROLL both X and Y scroll */
        struct layout_test_tree tz = {.refs = 1, .count = 2};
        at_init_node(&tz, 0, 700, 0, GB_VIEW_ROW);
        tz.styles[0].style.align = GB_FLOW_START;
        at_init_node(&tz, 1, 701, 0, GB_VIEW_TEXT);
        at_set_px(&tz.styles[1].style, GB_BOX_MAX_WIDTH, 0);
        tz.leaf_w[1] = 60;
        tz.leaf_h[1] = 20;
        struct gb_layout_input inz = at_input(&tz);
        CHECK(gb_geometry_state_create(&s, &inz, 1 << 22) == 0);
        struct gb_geometry_frame *fz = at_solve(s, &tz, nullptr, 200, 40, 120);
        CHECK(gb_geometry_frame_box(fz, 1, &bl) == 0 && bl.width == 0.0);
        gb_geometry_frame_release(fz);
        gb_geometry_state_destroy(&s);
        CHECK(tz.refs == 1);

        struct layout_test_tree ts = {.refs = 1, .count = 3};
        at_init_node(&ts, 0, 710, 0, GB_VIEW_ROW);
        ts.styles[0].style.overflow = GB_BOX_SCROLL;
        ts.styles[0].style.align = GB_FLOW_START;
        at_init_node(&ts, 1, 711, 0, GB_VIEW_ROW);
        at_set_px(&ts.styles[1].style, GB_BOX_WIDTH, 80);
        at_set_px(&ts.styles[1].style, GB_BOX_HEIGHT, 120);
        at_init_node(&ts, 2, 712, 0, GB_VIEW_ROW);
        at_set_px(&ts.styles[2].style, GB_BOX_WIDTH, 70);
        at_set_px(&ts.styles[2].style, GB_BOX_HEIGHT, 30);
        struct gb_layout_input ins = at_input(&ts);
        CHECK(gb_geometry_state_create(&s, &ins, 1 << 22) == 0);
        struct gb_geometry_frame *fs = at_solve(s, &ts, nullptr, 100, 40, 120);
        struct gb_geometry_scroll sc = {0};
        struct gb_geometry_box bs2;
        CHECK(gb_geometry_frame_has_phys(fs));
        CHECK(gb_geometry_frame_scroll(fs, 0, &sc) == 1 && sc.max_x == 50.0 && sc.max_y == 80.0);
        CHECK(gb_geometry_frame_box(fs, 2, &bs2) == 0 && bs2.x == 80.0 && bs2.y == 0.0);
        gb_geometry_frame_release(fs);
        gb_geometry_state_destroy(&s);
        CHECK(ts.refs == 1);

        /* 8g. UBSan edge cases (border_radius=1e20f, huge leaf 1e8+pad, huge sp120 span) &
         * intentional {0,0,0,0} clipped follower override preserved by has_box_override_phys */
        struct layout_test_tree tu = {.refs = 1, .count = 2};
        at_init_node(&tu, 0, 800, 0, GB_VIEW_ROW);
        tu.styles[0].style.overflow = GB_BOX_CLIP;
        at_init_node(&tu, 1, 801, 0, GB_VIEW_TEXT);
        at_set_px(&tu.styles[1].style, GB_BOX_PADDING_LEFT, 10);
        at_set_px(&tu.styles[1].style, GB_BOX_PADDING_RIGHT, 10);
        tu.leaf_w[1] = 1e8;
        tu.leaf_h[1] = 20;
        struct gb_layout_input inu = at_input(&tu);
        CHECK(gb_geometry_state_create(&s, &inu, 1 << 22) == 0);
        struct gb_geometry_frame *fu = at_solve(s, &tu, nullptr, 100, 40, 120);
        gb_geometry_state_destroy(&s);

        struct reg_paint_owner rou = {.refs = 1};
        rou.bg[0] = 0xff112233u;
        rou.vis[0] = gb_visual_style_default();
        rou.vis[0].border_radius[0] = 1e20f;
        rou.vis[0].flags = GB_VISUAL_HAS_RADIUS;
        rou.has_vis[0] = true;
        rou.inter[0] = GB_PAINT_INTERACTIVE_NO;
        /* Off-screen follower with intentionally clipped {0,0,0,0} phys box */
        rou.bg[1] = 0xff445566u;
        rou.inter[1] = GB_PAINT_INTERACTIVE_NO;
        rou.has_ovr[1] = true;
        rou.has_ovr_phys[1] = true;
        rou.ovr_sp120[1] = (struct gb_layout_log_box){-1200, -1200, -120, -120};
        rou.ovr_phys[1] = (struct gb_layout_phys_box){0, 0, 0, 0};
        /* Node 1 is GB_VIEW_TEXT so supply valid minimal text run via non-text tree below */
        gb_geometry_frame_release(fu);
        CHECK(tu.refs == 1);

        struct layout_test_tree tu2 = {.refs = 1, .count = 3};
        at_init_node(&tu2, 0, 810, 0, GB_VIEW_ROW);
        tu2.styles[0].style.overflow = GB_BOX_CLIP;
        at_init_node(&tu2, 1, 811, 0, GB_VIEW_ROW);
        at_set_px(&tu2.styles[1].style, GB_BOX_WIDTH, 40);
        at_set_px(&tu2.styles[1].style, GB_BOX_HEIGHT, 20);
        at_init_node(&tu2, 2, 812, 0, GB_VIEW_ROW);
        at_set_px(&tu2.styles[2].style, GB_BOX_WIDTH, 40);
        at_set_px(&tu2.styles[2].style, GB_BOX_HEIGHT, 20);
        struct gb_layout_input inu2 = at_input(&tu2);
        CHECK(gb_geometry_state_create(&s, &inu2, 1 << 22) == 0);
        struct gb_geometry_frame *fu2 = at_solve(s, &tu2, nullptr, 100, 40, 120);
        gb_geometry_state_destroy(&s);

        /* Node 2 tests extreme int32_t span (u1 - u0 > INT32_MAX) without UBSan overflow */
        rou.bg[2] = 0xff778899u;
        rou.inter[2] = GB_PAINT_INTERACTIVE_NO;
        rou.has_ovr[2] = true;
        rou.has_ovr_phys[2] = false;
        rou.ovr_sp120[2] = (struct gb_layout_log_box){-1500000000, 0, 1500000000, 120};
        struct gb_paint_source psu = {&rou, rpo_acq, rpo_rel, rpo_item, false, nullptr};
        struct gb_paint_frame *pfu = nullptr;
        CHECK(gb_paint_prepare_reclaim(fu2, &psu, 1, 1, 120, 1 << 20, nullptr, &pfu, nullptr) == 0);
        size_t u_op_cnt = 0;
        (void)gb_paint_frame_opaque_rects_sp120(pfu, &u_op_cnt);
        CHECK(u_op_cnt == 0);
        size_t u_bytes = 0;
        const uint8_t *ucmds = gb_paint_frame_commands(pfu, &u_bytes);
        bool saw_n1_zero_phys = false;
        for (size_t off = 0; off < u_bytes;) {
            struct gb_paint_header h;
            memcpy(&h, ucmds + off, sizeof(h));
            struct gb_layout_phys_box op_p = {1, 1, 1, 1};
            if (h.kind == GB_PAINT_FILL && h.node == 1) {
                CHECK(gb_paint_frame_op_phys(pfu, off, &op_p, nullptr));
                CHECK(op_p.x0 == 0 && op_p.y0 == 0 && op_p.x1 == 0 && op_p.y1 == 0);
                saw_n1_zero_phys = true;
            }
            if (h.kind == GB_PAINT_FILL || h.kind == GB_PAINT_CLIP)
                off += sizeof(struct gb_paint_rect);
            else if (h.kind == GB_PAINT_RCLIP)
                off += sizeof(struct gb_paint_rclip);
            else if (h.kind == GB_PAINT_BOX || h.kind == GB_PAINT_SHADOW)
                off += sizeof(struct gb_paint_box);
            else if (h.kind == GB_PAINT_LAYER_PUSH)
                off += sizeof(struct gb_paint_layer);
            else
                off += sizeof(struct gb_paint_header);
        }
        CHECK(saw_n1_zero_phys);
        gb_paint_frame_release(pfu);
        gb_geometry_frame_release(fu2);
        CHECK(rou.refs == 1 && tu2.refs == 1);
    }

    /* 9. Unified Persistent gb_layout_ctx on % + Explicit Multi-Track GRID + OVERLAY + 0px +
     *    flex_basis/min-content/max-content + Firewall + Live Reconciliation + N/120 Snapping */
    {
        /* 9a. Explicit multi-track GRID [60px, 1fr, 25%] with TABULAR firewall + live
         * reconciliation + 240Hz follower + exact N/120 & binary64 snapping */
        struct layout_test_tree tg = {.refs = 1, .count = 4};
        at_init_node(&tg, 0, 900, 0, GB_VIEW_GRID);
        tg.styles[0].style.ext_tag = GB_BOX_EXT_MAGIC;
        tg.styles[0].ext.col_count = 3;
        tg.styles[0].ext.cols[0] = (struct gb_grid_track){60.0, GB_GRID_PX, 0};
        tg.styles[0].ext.cols[1] = (struct gb_grid_track){1.0, GB_GRID_FR, 0};
        tg.styles[0].ext.cols[2] = (struct gb_grid_track){25.0, GB_GRID_PERCENT, 0};
        tg.styles[0].style.align = GB_FLOW_STRETCH;

        at_init_node(&tg, 1, 901, 0, GB_VIEW_ROW);
        at_init_node(&tg, 2, 902, 0, GB_VIEW_TEXT);
        tg.styles[2].style.firewall = GB_BOX_FIREWALL_TABULAR;
        tg.leaf_w[2] = 80;
        tg.leaf_h[2] = 18;
        at_init_node(&tg, 3, 903, 0, GB_VIEW_ROW);

        struct gb_layout_input ing = at_input(&tg);
        struct gb_geometry_state *s = nullptr;
        CHECK(gb_geometry_state_create(&s, &ing, 1 << 22) == 0);
        struct gb_geometry_frame *fg = at_solve(s, &tg, nullptr, 400, 32, 160);
        struct gb_geometry_box bg1, bg2, bg3;
        CHECK(gb_geometry_frame_has_phys(fg));
        CHECK(gb_geometry_frame_box(fg, 1, &bg1) == 0 && bg1.x == 0 && bg1.width == 60);
        CHECK(gb_geometry_frame_box(fg, 2, &bg2) == 0 && bg2.x == 60 && bg2.width == 240 &&
              bg2.height == 32);
        CHECK(gb_geometry_frame_box(fg, 3, &bg3) == 0 && bg3.x == 300 && bg3.width == 100);
        /* Zero-seam physical snapping on GRID tracks at 4/3x scale */
        struct gb_layout_phys_box pg0 = gb_geometry_frame_phys(fg, 0);
        struct gb_layout_phys_box pg1 = gb_geometry_frame_phys(fg, 1);
        struct gb_layout_phys_box pg2 = gb_geometry_frame_phys(fg, 2);
        struct gb_layout_phys_box pg3 = gb_geometry_frame_phys(fg, 3);
        CHECK(pg1.x0 == 0 && pg1.x1 == pg2.x0 && pg2.x1 == pg3.x0 && pg3.x1 == pg0.x1);
        gb_geometry_frame_release(fg);

        /* Path 0 firewall absorption on TABULAR leaf inside GRID track (80 -> 70: 0 containers) */
        struct gb_geometry_measurement m70 = {.content = {{70, 70, 70}, {18, 18, 18}},
                                              .baseline = {0, 12}};
        CHECK(gb_geometry_patch_leaf_invalidate(s, 902, &m70) == 0 &&
              gb_geometry_commit_patches(s, 400, 32, 160) == 0);
        struct gb_layout_frame_stats st = gb_geometry_state_last_stats(s);
        CHECK(st.firewall_contained && st.containers_solved == 0);

        /* Attach follower to GRID cell src=903, then reconcile a 2nd row onto the GRID */
        int32_t gfid = gb_geometry_attach_follower(s, 903, 30000);
        CHECK(gfid >= 0);
        struct layout_test_tree tg2 = tg;
        tg2.refs = 1;
        tg2.count = 5;
        at_init_node(&tg2, 4, 904, 0, GB_VIEW_ROW);
        at_set_px(&tg2.styles[4].style, GB_BOX_HEIGHT, 20);
        struct gb_layout_input ing2 = at_input(&tg2);
        fg = at_solve(s, &tg2, &ing2, 400, 60, 160);
        struct gb_geometry_box bg4;
        CHECK(gb_geometry_frame_box(fg, 4, &bg4) == 0 && bg4.x == 0 && bg4.width == 60 &&
              bg4.height == 20 && bg4.y > 0);
        gb_geometry_frame_release(fg);
        CHECK(gb_geometry_retarget_follower(s, gfid, 904) == 0 &&
              gb_geometry_step_followers(s, 4167, 160, nullptr, 0, nullptr) == 0 &&
              gb_geometry_detach_follower(s, gfid) == 0);
        gb_geometry_state_destroy(&s);
        CHECK(tg.refs == 1 && tg2.refs == 1);

        /* 9b. 3x 1fr GRID zero-seam snapping across 5 fractional scales (160,200,150,180,f64) */
        gb_raster_scale scales[5] = {160, 200, 150, 180, gb_scale_from_factor(1.234567)};
        struct layout_test_tree tg3 = {.refs = 1, .count = 4};
        at_init_node(&tg3, 0, 910, 0, GB_VIEW_GRID);
        tg3.styles[0].style.ext_tag = GB_BOX_EXT_MAGIC;
        tg3.styles[0].ext.col_count = 3;
        for (unsigned k = 0; k < 3; ++k)
            tg3.styles[0].ext.cols[k] = (struct gb_grid_track){1.0, GB_GRID_FR, 0};
        for (uint32_t k = 1; k <= 3; ++k)
            at_init_node(&tg3, k, 910 + k, 0, GB_VIEW_ROW);
        struct gb_layout_input ing3 = at_input(&tg3);
        CHECK(gb_geometry_state_create(&s, &ing3, 1 << 22) == 0);
        for (size_t si = 0; si < 5; ++si) {
            fg = at_solve(s, &tg3, nullptr, 100, 30, scales[si]);
            struct gb_layout_phys_box p0 = gb_geometry_frame_phys(fg, 0);
            struct gb_layout_phys_box p1 = gb_geometry_frame_phys(fg, 1);
            struct gb_layout_phys_box p2 = gb_geometry_frame_phys(fg, 2);
            struct gb_layout_phys_box p3 = gb_geometry_frame_phys(fg, 3);
            CHECK(gb_geometry_frame_has_phys(fg) && p1.x0 == 0 && p1.x1 == p2.x0 &&
                  p2.x1 == p3.x0 && p3.x1 == p0.x1);
            gb_geometry_frame_release(fg);
        }
        gb_geometry_state_destroy(&s);
        CHECK(tg3.refs == 1);

        /* 9c. OVERLAY baseline + grow>0 + stretch + explicit 0px width/height + flex_basis */
        struct layout_test_tree tov = {.refs = 1, .count = 5};
        at_init_node(&tov, 0, 920, 0, GB_VIEW_OVERLAY);
        tov.styles[0].style.align = GB_FLOW_BASELINE;
        at_init_node(&tov, 1, 921, 0, GB_VIEW_TEXT);
        tov.styles[1].style.grow = 1.0;
        tov.leaf_w[1] = 50;
        tov.leaf_h[1] = 24;
        tov.leaf_base[1] = 18;
        at_init_node(&tov, 2, 922, 0, GB_VIEW_TEXT);
        tov.leaf_w[2] = 60;
        tov.leaf_h[2] = 16;
        tov.leaf_base[2] = 10;
        at_init_node(&tov, 3, 923, 0, GB_VIEW_ROW);
        tov.styles[3].style.align_self = GB_FLOW_STRETCH;
        at_set_px(&tov.styles[3].style, GB_BOX_WIDTH, 30);
        at_init_node(&tov, 4, 924, 0, GB_VIEW_TEXT);
        at_set_px(&tov.styles[4].style, GB_BOX_WIDTH, 0);
        at_set_px(&tov.styles[4].style, GB_BOX_HEIGHT, 0);
        tov.styles[4].style.overflow = GB_BOX_CLIP;
        tov.leaf_w[4] = 80;
        tov.leaf_h[4] = 20;
        struct gb_layout_input inov = at_input(&tov);
        CHECK(gb_geometry_state_create(&s, &inov, 1 << 22) == 0);
        struct gb_geometry_frame *fov = at_solve(s, &tov, nullptr, 200, 60, 120);
        struct gb_geometry_box bo1, bo2, bo3, bo4;
        CHECK(gb_geometry_frame_box(fov, 1, &bo1) == 0 && bo1.width == 200.0 && bo1.y == 0.0);
        CHECK(gb_geometry_frame_box(fov, 2, &bo2) == 0 && bo2.width == 60.0 && bo2.y == 8.0);
        CHECK(gb_geometry_frame_box(fov, 3, &bo3) == 0 && bo3.width == 30.0 && bo3.height == 60.0);
        CHECK(gb_geometry_frame_box(fov, 4, &bo4) == 0 && bo4.width == 0.0 && bo4.height == 0.0);
        gb_geometry_frame_release(fov);
        gb_geometry_state_destroy(&s);
        CHECK(tov.refs == 1);
    }

    /* 10. Verifier Audit Regressions:
     *     10a. Pure-px live reconciliation updating grow/shrink/margin_l
     *     10b. Failed gb_geometry_commit_patches (-ERANGE) recovers cleanly on retry
     *     10c. >64-item ROW flex solve tracks memory via s->memory (zero raw malloc bypass) */
    {
        /* 10a. Pure-px ROW with two grow=1 children reconciled to grow=3 + margin_l=20 on child 1
         */
        struct layout_test_tree t1 = {.refs = 1, .count = 3};
        at_init_node(&t1, 0, 950, 0, GB_VIEW_ROW);
        at_init_node(&t1, 1, 951, 0, GB_VIEW_ROW);
        at_set_px(&t1.styles[1].style, GB_BOX_WIDTH, 20);
        t1.styles[1].style.grow = 1.0;
        at_init_node(&t1, 2, 952, 0, GB_VIEW_ROW);
        at_set_px(&t1.styles[2].style, GB_BOX_WIDTH, 20);
        t1.styles[2].style.grow = 1.0;
        struct gb_layout_input in1 = at_input(&t1);
        struct gb_geometry_state *s = nullptr;
        CHECK(gb_geometry_state_create(&s, &in1, 1 << 22) == 0);
        struct gb_geometry_frame *f = at_solve(s, &t1, nullptr, 200, 40, 120);
        struct gb_geometry_box b1, b2;
        CHECK(gb_geometry_frame_box(f, 1, &b1) == 0 && b1.x == 0.0 && b1.width == 100.0);
        CHECK(gb_geometry_frame_box(f, 2, &b2) == 0 && b2.x == 100.0 && b2.width == 100.0);
        gb_geometry_frame_release(f);

        struct layout_test_tree t2 = t1;
        t2.refs = 1;
        t2.styles[1].style.grow = 3.0;
        at_set_px(&t2.styles[1].style, GB_BOX_MARGIN_LEFT, 20);
        struct gb_layout_input in2 = at_input(&t2);
        f = at_solve(s, &t2, &in2, 200, 40, 120);
        CHECK(gb_geometry_frame_box(f, 1, &b1) == 0 && b1.x == 20.0 && b1.width == 125.0);
        CHECK(gb_geometry_frame_box(f, 2, &b2) == 0 && b2.x == 145.0 && b2.width == 55.0);
        gb_geometry_frame_release(f);
        gb_geometry_state_destroy(&s);
        CHECK(t1.refs == 1 && t2.refs == 1);

        /* 10b. Failed gb_geometry_commit_patches (-ERANGE) does not corrupt subsequent retry */
        struct layout_test_tree te = {.refs = 1, .count = 3};
        at_init_node(&te, 0, 960, 0, GB_VIEW_ROW);
        at_init_node(&te, 1, 961, 0, GB_VIEW_ROW);
        te.styles[1].style.lengths[GB_BOX_WIDTH] = 200.0;
        te.styles[1].style.units =
            (te.styles[1].style.units & ~(UINT64_C(7) << (GB_BOX_WIDTH * 3))) |
            ((uint64_t)GB_BOX_PERCENT << (GB_BOX_WIDTH * 3));
        at_init_node(&te, 2, 962, 0, GB_VIEW_ROW);
        at_set_px(&te.styles[2].style, GB_BOX_WIDTH, 50);
        te.styles[2].style.shrink = 0.0;
        struct gb_layout_input ine = at_input(&te);
        CHECK(gb_geometry_state_create(&s, &ine, 1 << 22) == 0);
        f = at_solve(s, &te, nullptr, 200, 40, 120);
        CHECK(gb_geometry_frame_box(f, 2, &b2) == 0 && b2.width == 50.0);
        gb_geometry_frame_release(f);

        CHECK(gb_geometry_patch_pref_size(s, 962, 75, -1, false) == 0);
        CHECK(gb_geometry_commit_patches(s, 1e308, 40.0, 120) == -ERANGE);
        /* Prior committed frame remains intact */
        f = gb_geometry_snapshot(s);
        CHECK(gb_geometry_frame_box(f, 2, &b2) == 0 && b2.width == 50.0);
        gb_geometry_frame_release(f);
        /* Retry at valid width commits cleanly with patched width 75.00 */
        CHECK(gb_geometry_commit_patches(s, 200.0, 40.0, 120) == 0);
        f = gb_geometry_snapshot(s);
        CHECK(gb_geometry_frame_box(f, 2, &b2) == 0 && b2.width == 75.0);
        gb_geometry_frame_release(f);
        gb_geometry_state_destroy(&s);
        CHECK(te.refs == 1);

        /* 10c. 70-item ROW flex solve (>64 stack threshold) tracks scratch in s->memory */
        struct r70_tree *t70 = calloc(1, sizeof(*t70));
        CHECK(t70 != nullptr);
        t70->refs = 1;
        t70->sources[0] = 1000;
        t70->kinds[0] = (uint8_t)GB_VIEW_ROW;
        t70->styles[0].style = gb_box_style_default();
        t70->offsets[0] = 0;
        t70->offsets[1] = 70;
        for (uint32_t k = 1; k < 71; ++k) {
            t70->sources[k] = 1000 + k;
            t70->parents[k] = k;
            t70->profiles[k] = k;
            t70->kinds[k] = (uint8_t)GB_VIEW_ROW;
            t70->styles[k].style = gb_box_style_default();
            t70->styles[k].style.grow = 1.0;
            if (k == 1) {
                t70->styles[k].style.lengths[GB_BOX_WIDTH] = 1.0;
                t70->styles[k].style.units =
                    (t70->styles[k].style.units & ~(UINT64_C(7) << (GB_BOX_WIDTH * 3))) |
                    ((uint64_t)GB_BOX_PERCENT << (GB_BOX_WIDTH * 3));
            }
            t70->children[k - 1] = k;
            t70->offsets[k + 1] = 70;
        }
        struct gb_layout_input in70 = {.count = 71,
                                       .sources = t70->sources,
                                       .parents = t70->parents,
                                       .offsets = t70->offsets,
                                       .children = t70->children,
                                       .profiles = t70->profiles,
                                       .kinds = t70->kinds,
                                       .owner = t70,
                                       .style = r70_style,
                                       .acquire = r70_acq,
                                       .release = r70_rel};
        CHECK(gb_geometry_state_create(&s, &in70, 1 << 22) == 0);
        CHECK(gb_geometry_begin(s, nullptr, 700, 32, 120) == 0);
        for (;;) {
            struct gb_geometry_query q;
            int pr = gb_geometry_progress(s, 256, &q);
            CHECK(pr == 0 || pr == 2);
            if (pr == 2)
                break;
        }
        f = gb_geometry_snapshot(s);
        CHECK(f != nullptr);
        struct gb_geometry_box b70;
        CHECK(gb_geometry_frame_box(f, 70, &b70) == 0 && fabs(b70.width - 9.9) < 1e-6);
        gb_geometry_frame_release(f);
        size_t used_before = gb_geometry_allocation(s);
        /* Warm commit: candidate boxes + geometry_flex_alloc_cb(>64) scratch coexist at peak */
        CHECK(gb_geometry_patch_pref_size(s, 1002, 20, -1, false) == 0);
        CHECK(gb_geometry_commit_patches(s, 720, 32, 120) == 0);
        size_t peak_warm = gb_geometry_peak_allocation(s);
        size_t used_warm = gb_geometry_allocation(s);
        size_t flex_scratch_bytes =
            70u * (sizeof(struct gb_flex_item) + sizeof(struct gb_flex_scratch));
        size_t cand_boxes_bytes = 71u * sizeof(struct gb_geometry_record);
        CHECK(used_before > 0 && peak_warm >= used_warm + cand_boxes_bytes + flex_scratch_bytes);
        /* Tighten budget so frame_create fits, but geometry_flex_alloc_cb(>64) hits -ENOSPC on
         * root node 0 (verified via gb_geometry_state_error().node == 0)! */
        CHECK(gb_geometry_set_budget(s, used_warm + cand_boxes_bytes + 512u +
                                            flex_scratch_bytes / 2u) == 0);
        CHECK(gb_geometry_patch_pref_size(s, 1002, 25, -1, false) == 0);
        CHECK(gb_geometry_commit_patches(s, 725, 32, 120) == -ENOSPC);
        struct gb_geometry_error e70 = gb_geometry_state_error(s);
        CHECK(e70.error == -ENOSPC && e70.node == 0);
        gb_geometry_state_destroy(&s);
        CHECK(t70->refs == 1);
        free(t70);
    }
}

int main(void)
{
    test_flex_exact();
    test_flex();
    test_flow();
    test_box();
    test_box_tree();
    test_cascade_graph();
    test_styles();
    test_styles_graph();
    test_typography();
    test_geometry();
    test_view();
    test_popup_anchors();
    test_view_action();
    test_presentation();
    test_presentation_action();
    test_presentation_image();
    test_paint();
    test_paint_deep();
    test_hit();
    test_scene_image();
    test_scene_pixel();
    test_scene_resources();
    test_scene_wave1();
    test_custom_provider_scene();
    test_scene_layout_integration();
    puts("scene_suite_test: all 25 scene/layout/style/view/presentation/paint/hit/provider/native "
         "suites passed");
    return 0;
}
