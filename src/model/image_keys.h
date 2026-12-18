#ifndef GAYBAR_MODEL_IMAGE_KEYS_H
#define GAYBAR_MODEL_IMAGE_KEYS_H
#include "worker/wire.h"
#include <stdbit.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* Qualified contenders for uniqueness in a prepared model's resource catalog.
 * Caller established the strided source extent and lends 8*count scratch bytes.
 * The two index planes reuse the future owned-wire region before text
 * validation. No source mutation, recursive control or per-key allocation. */
enum gb_image_key_algorithm {
    GB_IMAGE_KEY_HEAP,
    GB_IMAGE_KEY_RADIX4,
    GB_IMAGE_KEY_RADIX8,
    GB_IMAGE_KEY_POWER,
    GB_IMAGE_KEY_ADAPTIVE
};
struct gb_image_keys {
    const uint8_t *data;
    uint32_t stride;
    const uint8_t *starts; /* Optional LE indexes for entries 1..N; entry zero is implicit. */
};
static uint64_t image_key(struct gb_image_keys keys, uint32_t index)
{
    uint32_t at = keys.starts && index ? gb_get_u32(keys.starts + (size_t)(index - 1) * 4) : index;
    return gb_get_u64(keys.data + (size_t)at * keys.stride);
}
static bool image_key_less(struct gb_image_keys keys, uint32_t a, uint32_t b)
{
    uint64_t x = image_key(keys, a), y = image_key(keys, b);
    return x < y || (x == y && a < b);
}
static void image_key_sift(struct gb_image_keys keys, uint32_t *a, uint32_t n, uint32_t at)
{
    uint32_t value = a[at];
    while ((uint64_t)at * 4 + 1 < n) {
        uint32_t child = at * 4 + 1;
        uint32_t end = n - child < 4 ? n : child + 4;
        for (uint32_t i = child + 1; i < end; ++i)
            if (image_key_less(keys, a[child], a[i]))
                child = i;
        if (!image_key_less(keys, value, a[child]))
            break;
        a[at] = a[child];
        at = child;
    }
    a[at] = value;
}
static void image_key_heap(struct gb_image_keys keys, uint32_t *a, uint32_t n)
{
    if (n < 2)
        return;
    for (uint32_t parent = (n - 2) / 4 + 1; parent;)
        image_key_sift(keys, a, n, --parent);
    for (uint32_t end = n; --end;) {
        uint32_t first = a[0];
        a[0] = a[end];
        a[end] = first;
        image_key_sift(keys, a, end, 0);
    }
}
static uint64_t image_key_digits(uint64_t variation, unsigned bits)
{
    uint64_t low = bits == 4 ? UINT64_C(0x7777777777777777) : UINT64_C(0x7f7f7f7f7f7f7f7f);
    /* Each independent digit addition is below its radix: no carry crosses a
     * digit boundary. Its high bit then reports a nonzero original digit. */
    return (((variation & low) + low) | variation) & ~low;
}
static uint32_t *image_key_radix(struct gb_image_keys keys, uint32_t *a, uint32_t *b, uint32_t n,
                                 uint64_t variation, unsigned bits)
{
    uint32_t histogram[256];
    uint32_t radix = 1U << bits, mask = radix - 1;
    uint64_t digits = image_key_digits(variation, bits);
    while (digits) {
        unsigned shift = stdc_trailing_zeros(digits) - (bits - 1);
        digits &= digits - 1;
        memset(histogram, 0, (size_t)radix * sizeof(*histogram));
        for (uint32_t i = 0; i < n; ++i)
            ++histogram[(image_key(keys, a[i]) >> shift) & mask];
        uint32_t total = 0;
        for (uint32_t bucket = 0; bucket < radix; ++bucket) {
            uint32_t count = histogram[bucket];
            histogram[bucket] = total;
            total += count;
        }
        for (uint32_t i = 0; i < n; ++i)
            b[histogram[(image_key(keys, a[i]) >> shift) & mask]++] = a[i];
        uint32_t *swap = a;
        a = b;
        b = swap;
    }
    return a;
}
struct image_key_run {
    uint32_t first, count, power;
};
static uint32_t image_key_run(struct gb_image_keys keys, uint32_t *a, uint32_t start, uint32_t n)
{
    uint32_t end = start + 1;
    if (end == n)
        return 1;
    bool descending = image_key(keys, a[start]) > image_key(keys, a[end]);
    ++end;
    while (end < n) {
        uint64_t previous = image_key(keys, a[end - 1]), current = image_key(keys, a[end]);
        if (descending ? previous <= current : previous > current)
            break;
        ++end;
    }
    if (descending)
        for (uint32_t left = start, right = end; left < --right; ++left) {
            uint32_t swap = a[left];
            a[left] = a[right];
            a[right] = swap;
        }
    return end - start;
}
static uint32_t image_key_power(uint32_t first, uint32_t left, uint32_t right, uint32_t total)
{
    /* First differing binary digit of the adjacent normalized run midpoints.
     * u64 intermediates cover the complete u32 input-count contract. */
    uint64_t a = (uint64_t)first * 2 + left, b = a + left + right;
    uint32_t power = 0;
    for (;;) {
        ++power;
        if (a >= total) {
            a -= total;
            b -= total;
        } else if (b >= total)
            return power;
        a *= 2;
        b *= 2;
    }
}
static uint32_t image_key_bound(struct gb_image_keys keys, const uint32_t *a, uint32_t n,
                                uint64_t value, bool upper)
{
    uint32_t first = 0;
    while (first < n) {
        uint32_t mid = first + (n - first) / 2;
        uint64_t key = image_key(keys, a[mid]);
        if (key < value || (upper && key == value))
            first = mid + 1;
        else
            n = mid;
    }
    return first;
}
static struct image_key_run image_key_merge(struct gb_image_keys keys, uint32_t *a,
                                            uint32_t *scratch, struct image_key_run left,
                                            struct image_key_run right)
{
    struct image_key_run combined = {left.first, left.count + right.count, 0};
    uint32_t mid = right.first, end = right.first + right.count;
    if (image_key(keys, a[mid - 1]) <= image_key(keys, a[mid]))
        return combined;
    uint32_t first = left.first + image_key_bound(keys, a + left.first, left.count,
                                                  image_key(keys, a[mid]), true);
    end = mid + image_key_bound(keys, a + mid, end - mid, image_key(keys, a[mid - 1]), false);
    uint32_t nl = mid - first, nr = end - mid;
    if (nl <= nr) {
        memcpy(scratch, a + first, (size_t)nl * sizeof(*a));
        uint32_t l = 0, r = mid, out = first;
        while (l < nl && r < end) {
            if (image_key(keys, scratch[l]) <= image_key(keys, a[r]))
                a[out++] = scratch[l++];
            else
                a[out++] = a[r++];
        }
        if (l < nl)
            memcpy(a + out, scratch + l, (size_t)(nl - l) * sizeof(*a));
    } else {
        memcpy(scratch, a + mid, (size_t)nr * sizeof(*a));
        uint32_t l = mid, r = nr, out = end;
        while (l > first && r) {
            if (image_key(keys, a[l - 1]) > image_key(keys, scratch[r - 1]))
                a[--out] = a[--l];
            else
                a[--out] = scratch[--r];
        }
        if (r)
            memcpy(a + first, scratch, (size_t)r * sizeof(*a));
    }
    return combined;
}
static void image_key_powersort(struct gb_image_keys keys, uint32_t *a, uint32_t *scratch,
                                uint32_t n, const uint32_t *cuts)
{
    if (n < 2)
        return;
    /* Pending node powers increase strictly and are bounded by the bit width
     * of a u32 count. This is a numeric proof, not an imposed run/depth limit. */
    struct image_key_run pending[33];
    uint32_t depth = 0;
    uint32_t cut = 0;
    uint32_t count =
        cuts ? (cuts[-1 - (ptrdiff_t)cut++] & UINT32_C(0x7fffffff)) : image_key_run(keys, a, 0, n);
    if (cuts && (cuts[-1] >> 31))
        for (uint32_t l = 0, r = count; l < --r; ++l) {
            uint32_t v = a[l];
            a[l] = a[r];
            a[r] = v;
        }
    struct image_key_run current = {0, count, 0};
    while (current.first + current.count < n) {
        uint32_t start = current.first + current.count;
        uint32_t marker = cuts ? cuts[-1 - (ptrdiff_t)cut++] : 0;
        count = cuts ? (marker & UINT32_C(0x7fffffff)) - start : image_key_run(keys, a, start, n);
        if (cuts && (marker >> 31))
            for (uint32_t l = start, r = start + count; l < --r; ++l) {
                uint32_t v = a[l];
                a[l] = a[r];
                a[r] = v;
            }
        struct image_key_run next = {start, count, 0};
        uint32_t power = image_key_power(current.first, current.count, next.count, n);
        while (depth && pending[depth - 1].power > power)
            current = image_key_merge(keys, a, scratch, pending[--depth], current);
        if (depth == 33 || (depth && pending[depth - 1].power >= power))
            abort();
        current.power = power;
        pending[depth++] = current;
        current = next;
    }
    while (depth)
        current = image_key_merge(keys, a, scratch, pending[--depth], current);
}
static uint32_t *image_key_order(struct gb_image_keys keys, uint32_t count, uint32_t *workspace,
                                 uint64_t variation, enum gb_image_key_algorithm algorithm)
{
    uint32_t *scratch = workspace + count;
    for (uint32_t i = 0; i < count; ++i)
        workspace[i] = i;
    switch (algorithm) {
    case GB_IMAGE_KEY_HEAP:
        image_key_heap(keys, workspace, count);
        return workspace;
    case GB_IMAGE_KEY_RADIX4:
        return image_key_radix(keys, workspace, scratch, count, variation, 4);
    case GB_IMAGE_KEY_RADIX8:
        return image_key_radix(keys, workspace, scratch, count, variation, 8);
    case GB_IMAGE_KEY_POWER:
        image_key_powersort(keys, workspace, scratch, count, nullptr);
        return workspace;
    case GB_IMAGE_KEY_ADAPTIVE:
        break;
    }
    abort();
}
/* UINT32_MAX means valid. Otherwise return the earliest source index with a
 * zero key or repeated value (or a broken declared ordering). All contenders
 * receive the same complete operation and ordered fast path. */
static enum gb_image_key_algorithm image_key_choose(uint32_t count, uint32_t runs,
                                                    uint64_t variation)
{
    unsigned nibbles = stdc_count_ones(image_key_digits(variation, 4)),
             bytes = stdc_count_ones(image_key_digits(variation, 8));
    uint64_t work4 = (uint64_t)nibbles * ((uint64_t)count * 2 + 16),
             work8 = (uint64_t)bytes * ((uint64_t)count * 2 + 256);
    bool narrow = work4 < work8;
    unsigned passes = narrow ? nibbles : bytes;
    /* Observed run levels versus nonuniform radix passes: a qualified work
     * proxy, not an assumed input distribution or cycle-count guarantee. */
    return runs <= 4 || stdc_bit_width(runs) < passes ? GB_IMAGE_KEY_POWER
           : narrow                                   ? GB_IMAGE_KEY_RADIX4
                                                      : GB_IMAGE_KEY_RADIX8;
}
static uint32_t gb_image_keys_unique(struct gb_image_keys keys, uint32_t count, bool ordered,
                                     uint32_t *workspace, enum gb_image_key_algorithm algorithm)
{
    if (!count)
        return UINT32_MAX;
    uint64_t first = image_key(keys, 0), previous = first, variation = 0;
    if (!first)
        return 0;
    if (ordered) {
        for (uint32_t i = 1; i < count; ++i) {
            uint64_t key = image_key(keys, i);
            if (key <= previous)
                return i;
            previous = key;
        }
        return UINT32_MAX;
    }
    uint32_t bad = UINT32_MAX, broken = UINT32_MAX;
    uint32_t runs = 0;
    int direction = 0;
    bool prepare_runs = algorithm == GB_IMAGE_KEY_ADAPTIVE || algorithm == GB_IMAGE_KEY_POWER;
    uint32_t *cuts = workspace + (size_t)count * 2;
    /* Every valid model has at least eight encoded bytes per catalog key.
     * Its u32 wire length leaves high index bits free for run direction. Natural
     * runs have >=2 items except the final singleton, so the markers fit in the
     * upper half of the second index plane. Smaller-side merge scratch fits in
     * its lower half; the two lifetimes cannot collide. */
    if (prepare_runs && count > UINT32_MAX / 8)
        abort();
    for (uint32_t i = 1; i < count; ++i) {
        uint64_t key = image_key(keys, i);
        if (i == 1 && key == first)
            return 1;
        if (!key && i < bad)
            bad = i;
        if (key <= previous && broken == UINT32_MAX)
            broken = i;
        if (prepare_runs) {
            if (!direction)
                direction = key < previous ? -1 : 1;
            else if (direction < 0 ? key >= previous : key < previous) {
                cuts[-1 - (ptrdiff_t)runs++] = i | (direction < 0 ? UINT32_C(1) << 31 : 0);
                direction = 0;
            }
        }
        variation |= key ^ first;
        previous = key;
    }
    if (broken == UINT32_MAX || !bad)
        return bad;
    if (prepare_runs)
        cuts[-1 - (ptrdiff_t)runs++] = count | (direction < 0 ? UINT32_C(1) << 31 : 0);
    if (algorithm == GB_IMAGE_KEY_ADAPTIVE)
        algorithm = image_key_choose(count, runs, variation);
    const uint32_t *indexes;
    if (algorithm == GB_IMAGE_KEY_POWER && prepare_runs) {
        for (uint32_t i = 0; i < count; ++i)
            workspace[i] = i;
        image_key_powersort(keys, workspace, workspace + count, count, cuts);
        indexes = workspace;
    } else
        indexes = image_key_order(keys, count, workspace, variation, algorithm);
    for (uint32_t i = 1; i < count; ++i)
        if (image_key(keys, indexes[i - 1]) == image_key(keys, indexes[i]) && indexes[i] < bad)
            bad = indexes[i];
    return bad;
}
#endif
