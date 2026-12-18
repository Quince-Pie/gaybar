#ifndef GAYBAR_SCENE_FLEX_H
#define GAYBAR_SCENE_FLEX_H
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* One already-measured main-axis item. Sizes are finite nonnegative logical
 * units, except maximum may be +infinity. The preferred size is clamped to the
 * bounds. Grow and shrink are independent, finite nonnegative weights; zero
 * freezes that direction. A caller wanting basis-scaled shrinking supplies the
 * resolved weight. This is space distribution, not the browser CSS algorithm. */
struct gb_flex_item {
    double minimum, preferred, maximum, grow, shrink;
};

/* Scratch is caller-owned and reusable. Each entry holds one breakpoint and its
 * input identity; no copied child/style graph or per-item allocation is needed.
 * It has no meaning after the call. This is a native API, never an IPC record. */
struct gb_flex_scratch {
    long double threshold;
    size_t item;
};
struct gb_flex_result {
    /* Sum of the rounded output sizes, and available minus that sum. Positive
     * remaining is unused space; negative is overflow. Wider accumulation keeps
     * even a SIZE_MAX-length array of finite doubles representable. */
    long double occupied, remaining;
};

/* Distribute available space after the caller subtracts padding and gaps.
 * For growing/shrinking, adjustments are min(capacity, lambda * weight), with
 * one common nonnegative lambda. Exhausted capacity leaves remaining space or
 * overflow. Every output is finite and within its item's bounds. No rounding to
 * device pixels, alignment, clipping or priority removal occurs here.
 *
 * count scratch entries and count output doubles are required. Input, scratch,
 * output and result must be separate nonoverlapping objects. nullptr arrays are
 * permitted only when count is zero. Invalid input returns -EINVAL, extent
 * overflow -EOVERFLOW, and leaves outputs and result unchanged. No allocation,
 * recursion, retained borrow, or failure after validation. Severe shrink
 * cancellation uses exact rational breakpoints and correctly rounded binary64
 * results through fixed-width C23 integers. FE_TONEAREST and no
 * fast-math are required. Numerical error is scale-relative; remaining reports
 * actual rounded output, not a claimed exact real-number sum. */
int gb_flex_allocate(const struct gb_flex_item *items, size_t count, double available,
                     struct gb_flex_scratch *scratch, double *sizes, struct gb_flex_result *result);

#ifdef __cplusplus
}
#endif
#endif
