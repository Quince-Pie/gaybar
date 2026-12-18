#ifndef GAYBAR_MODEL_TEXT_H
#define GAYBAR_MODEL_TEXT_H

#include "protocol/utf8.h"
#include "worker/wire.h"
#include <errno.h>
#include <simdutf_c.h>
#include <stdbit.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>

static inline bool gb_utf8_valid(const uint8_t *p, uint32_t size)
{
    return simdutf_validate_utf8((const char *)p, size);
}
static inline uint32_t gb_utf8_prefix(const uint8_t *p, uint32_t size)
{
    return (uint32_t)simdutf_validate_utf8_with_errors((const char *)p, size).count;
}
struct gb_text_ranges {
    const uint8_t *image;
    uint32_t *references;
    uint32_t count, previous, varying;
    bool ordered;
};
static inline void gb_text_collect(struct gb_text_ranges *v, uint32_t offset,
                                   uint32_t source_offset)
{
    if (v->count) {
        if (offset < v->previous)
            v->ordered = false;
        v->varying |= offset ^ v->previous;
    }
    v->previous = offset;
    v->references[v->count++] = source_offset;
}
struct gb_text_validator {
    const uint8_t *text;
    uint8_t *workspace;
    union {
        struct {
            uint64_t *bad;
            uint32_t *previous_bad;
        };
        struct gb_text_ranges ranges;
    };
    uint32_t potential;
    uint32_t bytes, credit;
    enum : uint8_t {
        GB_TEXT_SCANNING,
        GB_TEXT_VALID_STORAGE,
        GB_TEXT_INDEXED,
        GB_TEXT_DEFERRED
    } state;
    uint32_t lower, upper;
};
static inline struct gb_text_validator gb_text_begin(const uint8_t *image, const uint8_t *text,
                                                     uint32_t bytes, uint32_t potential,
                                                     void *workspace)
{
    return (struct gb_text_validator){
        .text = text,
        .workspace = workspace,
        .bytes = bytes,
        .credit = bytes,
        .potential = potential,
        .ranges = {.image = image, .references = workspace, .ordered = true},
    };
}
[[gnu::noinline]] static int gb_text_index(struct gb_text_validator *v)
{
    uint32_t first = gb_utf8_prefix(v->text, v->bytes);
    if (first == v->bytes) {
        v->state = GB_TEXT_VALID_STORAGE;
        return 0;
    }
    /* Dense query sets justify a byte index. For sparse queries over malformed
     * unused storage, defer the remaining references and scan only their union.
     * The bound is derived from encoded text-column/row counts, not a capacity
     * limit or an assumed average string size. */
    uint32_t blocks = v->bytes / 64 + !!(v->bytes % 64);
    if (!v->workspace) {
        size_t scratch;
        if (v->bytes > v->potential) {
            if (ckd_mul(&scratch, (size_t)v->potential, 2 * sizeof(uint32_t)))
                return -EOVERFLOW;
        } else
            scratch = (size_t)blocks * (sizeof(uint64_t) + sizeof(uint32_t));
        v->workspace = malloc(scratch);
        if (!v->workspace)
            return -ENOMEM;
        v->ranges.references = (void *)v->workspace;
    }
    if (v->bytes > v->potential) {
        v->state = GB_TEXT_DEFERRED;
        return 0;
    }
    v->bad = (void *)v->workspace;
    v->previous_bad = (void *)(v->bad + blocks);
    memset(v->bad, 0, (size_t)blocks * sizeof(*v->bad));
    uint32_t filled = 0, previous = 0;
    v->previous_bad[0] = 0;
    /* The first prefix is already known valid. Continue from its actual first
     * error instead of rescanning it when unused malformed storage exists. */
    for (uint32_t i = first; i < v->bytes;) {
        /* Amortize error-returning SIMD dispatch over a full 64-byte block.
         * Dense malformed runs must not call it once per rejected byte. A
         * scalar may cross this work boundary; it never crosses storage end. */
        uint32_t stop = v->bytes - i < 64 ? v->bytes : i + 64;
        do {
            uint32_t n = v->text[i] < 0x80 && gb_utf8_ascii16(v->text + i, v->bytes - i)
                             ? 16
                             : gb_utf8_scalar(v->text + i, v->bytes - i);
            if (n) {
                i += n;
                continue;
            }
            uint32_t block = i / 64;
            while (filled < block)
                v->previous_bad[++filled] = previous;
            v->bad[block] |= UINT64_C(1) << (i % 64);
            previous = ++i; /* One-based position; zero means no earlier error. */
        } while (i < stop);
        i += gb_utf8_prefix(v->text + i, v->bytes - i);
    }
    while (filled + 1 < blocks)
        v->previous_bad[++filled] = previous;
    v->state = GB_TEXT_INDEXED;
    return 0;
}
static inline uint32_t gb_text_last_bad(const struct gb_text_validator *v, uint32_t end)
{
    /* Existence in [start,end) only needs the final error before end. Store
     * that predecessor at block boundaries instead of computing two ranks and
     * popcounts for each span. The last partial block supplies its own answer. */
    uint32_t block = (end - 1) / 64, bit = (end - 1) % 64;
    uint64_t word = v->bad[block] & (UINT64_MAX >> (63 - bit));
    return word ? block * 64 + stdc_bit_width(word) : v->previous_bad[block];
}
static inline int gb_text_accept(struct gb_text_validator *v, uint32_t offset, uint32_t size,
                                 uint32_t source_offset)
{
    if (!size)
        return 0;
    if (v->state == GB_TEXT_SCANNING) {
        if (offset >= v->lower && offset + size <= v->upper)
            return (v->text[offset] & 0xc0) != 0x80 &&
                           (offset + size == v->upper || (v->text[offset + size] & 0xc0) != 0x80)
                       ? 0
                       : -EILSEQ;
        if (size <= v->credit) {
            v->credit -= size;
            if (!(size == 1 && v->text[offset] < 0x80) && !gb_utf8_valid(v->text + offset, size))
                return -EILSEQ;
            v->lower = offset;
            v->upper = offset + size;
            return 0;
        }
        int r = gb_text_index(v);
        if (r)
            return r;
    }
    if (v->state == GB_TEXT_DEFERRED) {
        gb_text_collect(&v->ranges, offset, source_offset);
        return 0;
    }
    if ((v->text[offset] & 0xc0) == 0x80)
        return -EILSEQ;
    uint32_t end = offset + size;
    if (end < v->bytes && (v->text[end] & 0xc0) == 0x80 &&
        (v->state == GB_TEXT_VALID_STORAGE || !(v->bad[end / 64] & (UINT64_C(1) << (end % 64)))))
        return -EILSEQ;
    /* A continuation after a complete valid slice is a boundary only when it
     * is itself malformed, rather than the tail of a scalar crossing the end.
     * The prepared storage index establishes exactly that distinction. */
    return v->state == GB_TEXT_VALID_STORAGE || gb_text_last_bad(v, offset + size) <= offset
               ? 0
               : -EILSEQ;
}
static inline void gb_text_sort(struct gb_text_ranges *v)
{
    uint32_t *source = v->references, *target = source + v->count;
    /* Two u32 reference arrays fit the eight wire bytes of each text cell.
     * Stable byte-radix passes avoid qsort's hidden allocation and comparison
     * rediscovery. Already ordered references and constant key bytes skip work. */
    for (unsigned shift = 0; shift < 32; shift += 8) {
        if (!((v->varying >> shift) & 255))
            continue;
        uint32_t buckets[256] = {};
        for (uint32_t i = 0; i < v->count; ++i)
            ++buckets[(gb_get_u32(v->image + source[i]) >> shift) & 255];
        uint32_t prefix = 0;
        for (unsigned i = 0; i < 256; ++i) {
            uint32_t n = buckets[i];
            buckets[i] = prefix;
            prefix += n;
        }
        for (uint32_t i = 0; i < v->count; ++i) {
            uint32_t key = (gb_get_u32(v->image + source[i]) >> shift) & 255;
            target[buckets[key]++] = source[i];
        }
        uint32_t *swap = source;
        source = target;
        target = swap;
    }
    v->references = source;
}
static inline int gb_text_ranges_finish(struct gb_text_ranges *v, const uint8_t *text,
                                        uint32_t bytes, uint32_t *source_offset)
{
    if (!v->ordered)
        gb_text_sort(v);
    uint32_t frontier = 0, first_bad = UINT32_MAX, credit = bytes;
    bool bad = false;
    for (uint32_t i = 0; i < v->count; ++i) {
        const uint8_t *p = v->image + v->references[i];
        uint32_t offset = gb_get_u32(p), size = gb_get_u32(p + 4);
        bool valid = (text[offset] & 0xc0) != 0x80;
        if (valid) {
            if (offset > frontier) {
                frontier = offset;
                bad = false;
            }
            uint32_t end = offset + size;
            if (frontier < end && !bad) {
                uint32_t span = end - frontier;
                /* Use the fast success-only validator, capped by storage size so
                 * repeated failing long spans cannot force unbounded rescanning. */
                if (span <= credit) {
                    credit -= span;
                    if (gb_utf8_valid(text + frontier, span))
                        frontier = end;
                }
                if (frontier < end) {
                    frontier += gb_utf8_prefix(text + frontier, end - frontier);
                    bad = frontier < end;
                }
                if (bad) {
                    uint32_t n = gb_utf8_scalar(text + frontier, bytes - frontier);
                    if (n) {
                        frontier += n;
                        bad = false;
                    }
                }
            }
            valid = frontier >= end && (frontier == end || (text[end] & 0xc0) != 0x80);
        }
        if (!valid) {
            if (v->references[i] < first_bad)
                first_bad = v->references[i];
        }
    }
    if (first_bad != UINT32_MAX) {
        *source_offset = first_bad;
        return -EILSEQ;
    }
    return 0;
}
static inline int gb_text_finish(struct gb_text_validator *v, uint32_t *source_offset)
{
    return v->state == GB_TEXT_DEFERRED
               ? gb_text_ranges_finish(&v->ranges, v->text, v->bytes, source_offset)
               : 0;
}
#endif
