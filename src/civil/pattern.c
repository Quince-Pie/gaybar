#include "pattern.h"
#include <errno.h>
#include <simdutf_c.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>

/* Fields store their ASCII symbol; width is already implied by source extent.
 * Literal length is biased past ASCII. The escape value covers the final 129
 * u32 lengths without narrowing accepted input. At most one such literal can
 * exist in a u32-byte pattern, so its full length belongs in the owner. */
struct pattern_token {
    uint32_t start, end, value;
};
static_assert(sizeof(struct pattern_token) == 12);
struct gb_civil_pattern {
    struct pattern_token *tokens;
    uint8_t *literals;
    uint32_t *fractions;
    size_t references, allocation, budget;
    uint64_t fields;
    uint32_t count, token_capacity, literal_bytes, literal_capacity, fraction_count,
        fraction_capacity;
    uint32_t source_bytes, wide_literal, fraction_width;
};
/* ASCII field presence uses bits 0..51; this derived width fact needs no
 * additional persistent field or later scan of the prepared token stream. */
static constexpr uint64_t OFFSET_V = UINT64_C(1) << 52;
static uint64_t field_bit(uint8_t c)
{
    return c >= 'A' && c <= 'Z'   ? UINT64_C(1) << (c - 'A')
           : c >= 'a' && c <= 'z' ? UINT64_C(1) << (26 + c - 'a')
                                  : 0;
}
static bool width_valid(uint8_t c, uint32_t width)
{
    switch (c) {
    case 'y':
    case 'Y':
    case 'u':
    case 'r':
    case 'g':
    case 'S':
    case 'A':
        return true;
    case 'G':
    case 'U':
    case 'Q':
    case 'q':
    case 'M':
    case 'L':
    case 'a':
    case 'b':
    case 'B':
    case 'Z':
    case 'X':
    case 'x':
        return width <= 5;
    case 'E':
    case 'e':
    case 'c':
        return width <= 6;
    case 'w':
    case 'h':
    case 'H':
    case 'K':
    case 'k':
    case 'm':
    case 's':
        return width <= 2;
    case 'W':
    case 'F':
        return width == 1;
    case 'D':
    case 'd':
        return width <= 3;
    case 'z':
    case 'V':
        return width <= 4;
    case 'O':
    case 'v':
        return width == 1 || width == 4;
    default:
        return false;
    }
}
static int reserve(struct gb_civil_pattern *p, void *storage, uint32_t *capacity, uint32_t needed,
                   size_t width, void **out)
{
    if (!needed || (storage && needed <= *capacity)) {
        *out = storage;
        return 0;
    }
    uint32_t next = *capacity ? *capacity : 8;
    while (next < needed)
        next = next > UINT32_MAX / 2 ? UINT32_MAX : next * 2;
    size_t old, bytes, total;
    if (ckd_mul(&old, (size_t)*capacity, width) || ckd_mul(&bytes, (size_t)next, width) ||
        ckd_add(&total, p->allocation - old, bytes))
        return -EOVERFLOW;
    if (total > p->budget) {
        next = needed;
        if (ckd_mul(&bytes, (size_t)next, width) || ckd_add(&total, p->allocation - old, bytes))
            return -EOVERFLOW;
        if (total > p->budget)
            return -ENOSPC;
    }
    void *grown = realloc(storage, bytes);
    if (!grown)
        return -ENOMEM;
    *out = grown;
    *capacity = next;
    p->allocation = total;
    return 0;
}
static uint32_t literal_tag(struct gb_civil_pattern *p, uint32_t length)
{
    if (length < UINT32_MAX - 128)
        return length + 128;
    if (p->wide_literal)
        abort(); /* Two such disjoint literals cannot fit the validated input extent. */
    p->wide_literal = length;
    return UINT32_MAX;
}
static uint32_t literal_length(const struct gb_civil_pattern *p, uint32_t tag)
{
    return tag == UINT32_MAX ? p->wide_literal : tag - 128;
}
static int token(struct gb_civil_pattern *p, uint32_t start, uint32_t end, uint32_t value)
{
    if (p->count == UINT32_MAX)
        return -EOVERFLOW;
    void *grown;
    int r = reserve(p, p->tokens, &p->token_capacity, p->count + 1, sizeof(*p->tokens), &grown);
    if (r)
        return r;
    p->tokens = grown;
    if (value == 'S') {
        r = reserve(p, p->fractions, &p->fraction_capacity, p->fraction_count + 1,
                    sizeof(*p->fractions), &grown);
        if (r)
            return r;
        p->fractions = grown;
        p->fractions[p->fraction_count++] = p->count;
        if (end - start > p->fraction_width)
            p->fraction_width = end - start;
    }
    if (value < 128)
        p->fields |= field_bit((uint8_t)value);
    if (value == 'V' && end - start == 4)
        p->fields |= OFFSET_V;
    p->tokens[p->count++] = (struct pattern_token){start, end, value};
    return 0;
}
static int append_literal(struct gb_civil_pattern *p, const uint8_t *bytes, uint32_t count)
{
    if (!count)
        return 0;
    uint32_t length;
    if (ckd_add(&length, p->literal_bytes, count))
        return -EOVERFLOW;
    void *grown;
    int r = reserve(p, p->literals, &p->literal_capacity, length, 1, &grown);
    if (!r) {
        p->literals = grown;
        memcpy(p->literals + p->literal_bytes, bytes, count);
        p->literal_bytes = length;
    }
    return r;
}
void gb_civil_pattern_acquire(struct gb_civil_pattern *p)
{
    if (p && p->references++ == SIZE_MAX)
        abort();
}
void gb_civil_pattern_release(struct gb_civil_pattern *p)
{
    if (!p || --p->references)
        return;
    if (p->tokens)
        free_sized(p->tokens, (size_t)p->token_capacity * sizeof(*p->tokens));
    if (p->literals)
        free_sized(p->literals, p->literal_capacity);
    if (p->fractions)
        free_sized(p->fractions, (size_t)p->fraction_capacity * sizeof(*p->fractions));
    free_sized(p, sizeof(*p));
}
int gb_civil_pattern_compile(struct gb_civil_pattern **out, struct gb_bytes source, size_t budget,
                             struct gb_civil_pattern_error *error)
{
    struct gb_civil_pattern_error detail = {.error = -EINVAL, .kind = GB_CIVIL_PATTERN_ARGUMENT};
    struct gb_civil_pattern *p = nullptr;
    if (!out || *out || (source.length && !source.data))
        goto failed;
    if (source.length) {
        simdutf_result valid =
            simdutf_validate_utf8_with_errors((const char *)source.data, source.length);
        if (valid.error != SIMDUTF_ERROR_SUCCESS) {
            detail = (struct gb_civil_pattern_error){
                -EILSEQ, GB_CIVIL_PATTERN_UTF8, (uint32_t)valid.count, (uint32_t)valid.count + 1};
            goto failed;
        }
    }
    detail.kind = GB_CIVIL_PATTERN_MEMORY;
    if (budget < sizeof(*p)) {
        detail.error = -ENOSPC;
        goto failed;
    }
    p = calloc(1, sizeof(*p));
    if (!p) {
        detail.error = -ENOMEM;
        goto failed;
    }
    *p = (struct gb_civil_pattern){
        .references = 1, .allocation = sizeof(*p), .budget = budget, .source_bytes = source.length};
    detail.error = 0;
    uint32_t at = 0, quote_start = 0, literal_start = 0, literal_begin = 0;
    bool quoted = false;
    while (at < source.length) {
        uint32_t start = at;
        uint8_t c = source.data[at];
        if (c == '\'') {
            ++at;
            if (at < source.length && source.data[at] == '\'') {
                ++at;
                detail.error = append_literal(p, &c, 1);
            } else {
                if (!quoted)
                    quote_start = start;
                quoted = !quoted;
            }
        } else if (!quoted && field_bit(c)) {
            if (p->literal_bytes != literal_begin) {
                detail.error =
                    token(p, literal_start, at, literal_tag(p, p->literal_bytes - literal_begin));
                if (detail.error)
                    goto failed;
            }
            while (at < source.length && source.data[at] == c)
                ++at;
            if (!strchr("GyYuUrQqMLwWdDFgEecabBhHKkmsSAzZOvVXx", c) ||
                !width_valid(c, at - start)) {
                detail = (struct gb_civil_pattern_error){
                    -EINVAL,
                    strchr("GyYuUrQqMLwWdDFgEecabBhHKkmsSAzZOvVXx", c) ? GB_CIVIL_PATTERN_WIDTH
                                                                       : GB_CIVIL_PATTERN_FIELD,
                    start, at};
                goto failed;
            }
            detail.error = token(p, start, at, c);
            literal_begin = p->literal_bytes;
            literal_start = at;
        } else {
            do {
                ++at;
            } while (at < source.length && source.data[at] != '\'' &&
                     (quoted || !field_bit(source.data[at])));
            detail.error = append_literal(p, source.data + start, at - start);
        }
        if (detail.error)
            goto failed;
    }
    if (quoted) {
        detail = (struct gb_civil_pattern_error){-EINVAL, GB_CIVIL_PATTERN_QUOTE, quote_start, at};
        goto failed;
    }
    if (p->literal_bytes != literal_begin) {
        detail.error =
            token(p, literal_start, at, literal_tag(p, p->literal_bytes - literal_begin));
        if (detail.error)
            goto failed;
    }
    *out = p;
    if (error)
        *error = (struct gb_civil_pattern_error){};
    return 0;
failed:
    gb_civil_pattern_release(p);
    if (error)
        *error = detail;
    return detail.error;
}
size_t gb_civil_pattern_allocation(const struct gb_civil_pattern *p)
{
    return p ? p->allocation : 0;
}
uint32_t gb_civil_pattern_count(const struct gb_civil_pattern *p)
{
    return p ? p->count : 0;
}
bool gb_civil_pattern_has(const struct gb_civil_pattern *p, uint8_t symbol)
{
    return p && (p->fields & field_bit(symbol));
}
uint32_t gb_civil_pattern_fractions(const struct gb_civil_pattern *p)
{
    return p ? p->fraction_count : 0;
}
uint32_t gb_civil_pattern_fraction_width(const struct gb_civil_pattern *p)
{
    return p ? p->fraction_width : 0;
}
bool gb_civil_pattern_offset_fields(const struct gb_civil_pattern *p)
{
    return p && (p->fields &
                 (OFFSET_V | field_bit('O') | field_bit('Z') | field_bit('X') | field_bit('x')));
}
uint64_t gb_civil_pattern_cycle_ns(const struct gb_civil_pattern *p)
{
    if (!p || gb_civil_pattern_offset_fields(p))
        return UINT64_MAX;
    const char *noncyclic = "GyYuUrQqMLwWdDFgzv";
    for (; *noncyclic; ++noncyclic)
        if (gb_civil_pattern_has(p, (uint8_t)*noncyclic))
            return UINT64_MAX;
    if (gb_civil_pattern_has(p, 'E') || gb_civil_pattern_has(p, 'e') ||
        gb_civil_pattern_has(p, 'c'))
        return UINT64_C(604800) * 1'000'000'000;
    if (gb_civil_pattern_has(p, 'H') || gb_civil_pattern_has(p, 'k') ||
        gb_civil_pattern_has(p, 'a') || gb_civil_pattern_has(p, 'b') ||
        gb_civil_pattern_has(p, 'B') || gb_civil_pattern_has(p, 'A'))
        return UINT64_C(86400) * 1'000'000'000;
    if (gb_civil_pattern_has(p, 'h') || gb_civil_pattern_has(p, 'K'))
        return UINT64_C(43200) * 1'000'000'000;
    if (gb_civil_pattern_has(p, 'm'))
        return UINT64_C(3600) * 1'000'000'000;
    if (gb_civil_pattern_has(p, 's'))
        return UINT64_C(60) * 1'000'000'000;
    return gb_civil_pattern_has(p, 'S') ? UINT64_C(1'000'000'000) : 0;
}
int gb_civil_pattern_next(const struct gb_civil_pattern *p, struct gb_civil_pattern_cursor *cursor,
                          struct gb_civil_pattern_item *out)
{
    if (!p || !cursor || !out || cursor->token > p->count || cursor->literal > p->literal_bytes)
        return -EINVAL;
    if (cursor->token == p->count)
        return cursor->literal == p->literal_bytes ? 0 : -EINVAL;
    const struct pattern_token *t = &p->tokens[cursor->token];
    struct gb_civil_pattern_item item = {.start = t->start, .end = t->end};
    uint32_t bytes = 0;
    if (t->value < 128) {
        item.symbol = (uint8_t)t->value;
        item.width = t->end - t->start;
    } else {
        bytes = literal_length(p, t->value);
        if (bytes > p->literal_bytes - cursor->literal)
            return -EINVAL;
        item.text = (struct gb_bytes){p->literals + cursor->literal, bytes};
    }
    *out = item;
    ++cursor->token;
    cursor->literal += bytes;
    return 1;
}
int gb_civil_pattern_fraction(const struct gb_civil_pattern *p, uint32_t ordinal,
                              struct gb_civil_pattern_item *out)
{
    if (!p || !out || ordinal >= p->fraction_count)
        return -EINVAL;
    const struct pattern_token *t = &p->tokens[p->fractions[ordinal]];
    *out = (struct gb_civil_pattern_item){
        .start = t->start, .end = t->end, .symbol = 'S', .width = t->end - t->start};
    return 0;
}
