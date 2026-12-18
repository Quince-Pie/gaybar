#include "flex.h"
#include <errno.h>
#include <float.h>
#include <limits.h>
#include <math.h>
#include <stdint.h>

/* The supported Linux ABIs have an extended-exponent long double. Do not
 * silently use binary64 for intermediate sums or extreme double ratios. */
static_assert(LDBL_MAX_EXP >= 2 * DBL_MAX_EXP + DBL_MANT_DIG + 128);
static_assert(LDBL_MANT_DIG > DBL_MANT_DIG);

struct sum {
    long double value, correction;
};
static void add(struct sum *s, long double value)
{
    long double next = s->value + value;
    s->correction +=
        fabsl(s->value) >= fabsl(value) ? (s->value - next) + value : (value - next) + s->value;
    s->value = next;
}
static long double total(struct sum s)
{
    return s.value + s.correction;
}
static double basis(const struct gb_flex_item *item)
{
    return item->preferred < item->minimum   ? item->minimum
           : item->preferred > item->maximum ? item->maximum
                                             : item->preferred;
}
static long double capacity(const struct gb_flex_item *item, bool grow)
{
    return grow ? (long double)item->maximum - (long double)basis(item)
                : (long double)basis(item) - (long double)item->minimum;
}
static double weight(const struct gb_flex_item *item, bool grow)
{
    return grow ? item->grow : item->shrink;
}
#include "flex_exact.h"
static void swap(struct gb_flex_scratch *a, struct gb_flex_scratch *b)
{
    struct gb_flex_scratch value = *a;
    *a = *b;
    *b = value;
}

/* Exact order-statistic selection. The explicit frames represent median-of-five
 * dependencies, not scene depth. Every descent divides count by at least two,
 * so the bit width of size_t proves this storage sufficient for every extent. */
static long double median(struct gb_flex_scratch *values, size_t count)
{
    struct frame {
        struct gb_flex_scratch *values;
        size_t count, rank;
    } frames[sizeof(size_t) * CHAR_BIT];
    size_t depth = 0, rank = count / 2;
    long double pivot;
    for (;;) {
        if (count > 5) {
            size_t groups = 0;
            for (size_t first = 0; first < count;) {
                size_t end = count - first < 5 ? count : first + 5;
                for (size_t i = first + 1; i < end; ++i)
                    for (size_t j = i; j > first && values[j - 1].threshold > values[j].threshold;
                         --j)
                        swap(&values[j - 1], &values[j]);
                swap(&values[groups++], &values[first + (end - first) / 2]);
                first = end;
            }
            frames[depth++] = (struct frame){values, count, rank};
            count = groups;
            rank = count / 2;
            continue;
        }
        for (size_t i = 1; i < count; ++i)
            for (size_t j = i; j && values[j - 1].threshold > values[j].threshold; --j)
                swap(&values[j - 1], &values[j]);
        pivot = values[rank].threshold;
        for (;;) {
            if (!depth)
                return pivot;
            struct frame f = frames[--depth];
            values = f.values;
            count = f.count;
            rank = f.rank;
            size_t low = 0, next = 0, high = count;
            while (next < high) {
                if (values[next].threshold < pivot)
                    swap(&values[low++], &values[next++]);
                else if (values[next].threshold > pivot)
                    swap(&values[next], &values[--high]);
                else
                    ++next;
            }
            if (rank < low) {
                count = low;
                break;
            }
            if (rank >= high) {
                values += high;
                count -= high;
                rank -= high;
                break;
            }
        }
    }
}

/* Known capped terms contribute C, known linear terms contribute lambda*W.
 * Partition at the median breakpoint and discard at least half of the unknown
 * breakpoints. Only positive additions enter W: subtracting frozen weights from
 * a total would lose a surviving tiny weight after a huge weight is removed. */
static long double prune(const struct gb_flex_item *items, struct gb_flex_scratch *scratch,
                         size_t count, bool grow, long double available)
{
    struct sum fixed = {}, linear = {};
    while (count) {
        long double pivot = median(scratch, count);
        size_t low = 0;
        struct sum capped = {}, slope = {};
        for (size_t i = 0; i < count; ++i) {
            const struct gb_flex_item *item = &items[scratch[i].item];
            if (scratch[i].threshold <= pivot) {
                add(&capped, capacity(item, grow));
                swap(&scratch[low++], &scratch[i]);
            } else {
                add(&slope, (long double)weight(item, grow));
            }
        }
        long double used =
            isinf(pivot) ? (long double)INFINITY
                         : total(fixed) + total(capped) + pivot * (total(linear) + total(slope));
        if (used == available)
            return pivot;
        if (used < available) {
            add(&fixed, total(capped));
            scratch += low;
            count -= low;
        } else {
            add(&linear, total(slope));
            /* Equal breakpoints are linear on the lower side as well. Removing
             * ties guarantees progress even when every threshold is identical. */
            size_t keep = 0;
            for (size_t i = 0; i < low; ++i) {
                if (scratch[i].threshold < pivot)
                    scratch[keep++] = scratch[i];
                else
                    add(&linear, (long double)weight(&items[scratch[i].item], grow));
            }
            count = keep;
        }
    }
    long double slope = total(linear);
    return slope > 0 ? (available - total(fixed)) / slope : (long double)INFINITY;
}

static long double solve(const struct gb_flex_item *items, struct gb_flex_scratch *scratch,
                         size_t count, bool grow, long double available)
{
    size_t work = count * 3;
    struct sum fixed = {};
    for (;;) {
        struct sum slope = {};
        for (size_t i = 0; i < count; ++i)
            add(&slope, (long double)weight(&items[scratch[i].item], grow));
        if (!count)
            return (long double)INFINITY;
        long double lambda = (available - total(fixed)) / total(slope);
        size_t keep = 0;
        for (size_t i = 0; i < count; ++i) {
            if (scratch[i].threshold < lambda)
                add(&fixed, capacity(&items[scratch[i].item], grow));
            else
                scratch[keep++] = scratch[i];
        }
        if (keep == count)
            return lambda;
        count = keep;
        /* A fixed number of input-lengths of fixing work before guaranteed-linear
         * pruning. This is a work bound, never a limit on accepted children. */
        if (count > work)
            return prune(items, scratch, count, grow, available - total(fixed));
        work -= count;
    }
}

int gb_flex_allocate(const struct gb_flex_item *items, size_t count, double available,
                     struct gb_flex_scratch *scratch, double *sizes, struct gb_flex_result *result)
{
    if (!result || !isfinite(available) || available < 0 ||
        (count && (!items || !scratch || !sizes)))
        return -EINVAL;
    if (count > SIZE_MAX / sizeof(*items) || count > SIZE_MAX / sizeof(*scratch) ||
        count > SIZE_MAX / sizeof(*sizes))
        return -EOVERFLOW;
    struct sum bases = {};
    for (size_t i = 0; i < count; ++i) {
        const struct gb_flex_item *item = &items[i];
        if (!isfinite(item->minimum) || item->minimum < 0 || !isfinite(item->preferred) ||
            item->preferred < 0 || isnan(item->maximum) || item->maximum < item->minimum ||
            !isfinite(item->grow) || item->grow < 0 || !isfinite(item->shrink) || item->shrink < 0)
            return -EINVAL;
        add(&bases, (long double)basis(item));
    }
    long double difference = (long double)available - total(bases);
    bool grow = difference >= 0;
    size_t active = 0;
    if (difference != 0) {
        for (size_t i = 0; i < count; ++i) {
            double w = weight(&items[i], grow);
            long double cap = capacity(&items[i], grow);
            if (w > 0 && cap > 0)
                scratch[active++] = (struct gb_flex_scratch){cap / (long double)w, i};
        }
    }
    long double lambda = active ? solve(items, scratch, active, grow, fabsl(difference)) : 0;
    struct sum occupied = {};
    bool cancellation = lambda < 0;
    for (size_t i = 0; i < count; ++i) {
        const struct gb_flex_item *item = &items[i];
        double b = basis(item), w = weight(item, grow);
        long double cap = capacity(item, grow), change = w > 0 ? lambda * (long double)w : 0;
        if (!grow && w > 0 && b > 0 && fabsl((long double)b - change) < (long double)b * 0x1p-32L)
            cancellation = true;
        double value;
        if (change >= cap)
            value = grow ? item->maximum : item->minimum;
        else
            value = (double)(grow ? (long double)b + change : (long double)b - change);
        /* Final clamping also handles the last rounding at a representable bound. */
        value = value < item->minimum   ? item->minimum
                : value > item->maximum ? item->maximum
                                        : value;
        sizes[i] = value;
        add(&occupied, (long double)value);
    }
    if (cancellation) {
        exact_allocate(items, count, available, scratch, sizes);
        occupied = (struct sum){};
        for (size_t i = 0; i < count; ++i)
            add(&occupied, (long double)sizes[i]);
    }
    *result = (struct gb_flex_result){total(occupied), (long double)available - total(occupied)};
    return 0;
}
