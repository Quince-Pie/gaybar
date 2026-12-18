#ifndef GAYBAR_CIVIL_PATTERN_H
#define GAYBAR_CIVIL_PATTERN_H
#include "protocol/value.h"

struct gb_civil_pattern;
enum gb_civil_pattern_error_kind : uint32_t {
    GB_CIVIL_PATTERN_ARGUMENT,
    GB_CIVIL_PATTERN_UTF8,
    GB_CIVIL_PATTERN_QUOTE,
    GB_CIVIL_PATTERN_FIELD,
    GB_CIVIL_PATTERN_WIDTH,
    GB_CIVIL_PATTERN_MEMORY
};
struct gb_civil_pattern_error {
    int error;
    enum gb_civil_pattern_error_kind kind;
    uint32_t start, end;
};
struct gb_civil_pattern_cursor {
    uint32_t token, literal;
};
struct gb_civil_pattern_item {
    uint32_t start, end; /* Original UTF-8 pattern byte positions. */
    uint8_t symbol;      /* Zero is decoded literal text. */
    union {
        uint32_t width;
        struct gb_bytes text;
    };
};
/* Compiles the UTS 35 date-picture grammar, including balanced apostrophe
 * quoting. Every unquoted ASCII letter is a field; unknown fields/widths fail.
 * Output must initially be null. Failure preserves it and borrows no input.
 * Budget counts owned allocation capacities, not allocator metadata. */
int gb_civil_pattern_compile(struct gb_civil_pattern **out, struct gb_bytes source, size_t budget,
                             struct gb_civil_pattern_error *error);
/* Immutable data; reference mutations belong to one native owner thread. */
void gb_civil_pattern_acquire(struct gb_civil_pattern *pattern);
void gb_civil_pattern_release(struct gb_civil_pattern *pattern);
size_t gb_civil_pattern_allocation(const struct gb_civil_pattern *pattern);
uint32_t gb_civil_pattern_count(const struct gb_civil_pattern *pattern);
bool gb_civil_pattern_has(const struct gb_civil_pattern *pattern, uint8_t symbol);
uint32_t gb_civil_pattern_fractions(const struct gb_civil_pattern *pattern);
/* Maximum requested S width; no implicit 3/9-digit format restriction. */
uint32_t gb_civil_pattern_fraction_width(const struct gb_civil_pattern *pattern);
/* Numeric offset fields, including VVVV's GMT fallback. V/VV/VVV are static
 * identities/locations and have no offset-format fallback in pinned ICU. */
bool gb_civil_pattern_offset_fields(const struct gb_civil_pattern *pattern);
/* A complete output cycle in naive local nanoseconds for pure time/weekday
 * pictures. Zero means time-independent; UINT64_MAX means date/zone-dependent.
 * A consumer must observe a complete cycle without a zone-rule transition
 * before using it to prove that all future phases have equal text. */
uint64_t gb_civil_pattern_cycle_ns(const struct gb_civil_pattern *pattern);
/* Zero-initialize the cursor; its literal offset follows prepared production
 * order. 1 item, 0 end, negative invalid cursor. Item text borrows the pattern. */
int gb_civil_pattern_next(const struct gb_civil_pattern *pattern,
                          struct gb_civil_pattern_cursor *cursor,
                          struct gb_civil_pattern_item *item);
/* Fraction positions are prepared during compilation, not rediscovered while
 * refining each formatted output. 0 success; negative invalid ordinal. */
int gb_civil_pattern_fraction(const struct gb_civil_pattern *pattern, uint32_t ordinal,
                              struct gb_civil_pattern_item *item);
#endif
