#include "glob_private.h"
#include "protocol/utf8.h"
#include <errno.h>
#include <simdutf_c.h>
#include <stdckdint.h>
#include <stdlib.h>

enum : uint32_t { STAR = 0x110000, ANY, CLASS, NOT_CLASS };
struct gb_glob_workspace {
    uint32_t *states;
    uint32_t capacity;
};
static int fail(struct gb_glob_error *e, int error, uint32_t at)
{
    if (e)
        *e = (struct gb_glob_error){error, at};
    return error;
}
int gb_glob_text_prepare(struct gb_glob_text *out, struct gb_bytes bytes,
                         struct gb_glob_error *error)
{
    if (!out || (bytes.length && !bytes.data))
        return fail(error, -EINVAL, 0);
    if (bytes.length) {
        simdutf_result r =
            simdutf_validate_utf8_with_errors((const char *)bytes.data, bytes.length);
        if (r.error != SIMDUTF_ERROR_SUCCESS)
            return fail(error, -EILSEQ, (uint32_t)r.count);
    }
    *out = (struct gb_glob_text){bytes};
    if (error)
        *error = (struct gb_glob_error){};
    return 0;
}
/* Input validity is established once by prepare, so decoding need not repeat
 * scalar-range/continuation discovery at every selector. */
static uint32_t scalar(const uint8_t *p, uint32_t *at)
{
    uint32_t c = p[(*at)++];
    if (c < 128)
        return c;
    unsigned n = c < 0xe0 ? 1 : c < 0xf0 ? 2 : 3;
    c &= n == 1 ? 31u : n == 2 ? 15u : 7u;
    while (n--)
        c = c << 6 | (p[(*at)++] & 63u);
    return c;
}
static int reserve(struct gb_globs *s, void **data, uint32_t *capacity, uint32_t need, size_t item,
                   size_t budget)
{
    if (s->allocation > budget)
        return -ENOSPC;
    if (need <= *capacity)
        return 0;
    uint32_t next = *capacity ? *capacity : 16;
    while (next < need)
        if (ckd_mul(&next, next, 2)) {
            next = need;
            break;
        }
    size_t bytes, old = (size_t)*capacity * item;
    if (ckd_mul(&bytes, (size_t)next, item))
        return -EOVERFLOW;
    if (bytes - old > budget - s->allocation)
        return -ENOSPC;
    void *grown = realloc(*data, bytes);
    if (!grown)
        return -ENOMEM;
    *data = grown;
    *capacity = next;
    s->allocation += bytes - old;
    return 0;
}
static int word(struct gb_globs *s, uint32_t value, size_t budget)
{
    if (s->words == UINT32_MAX)
        return -EOVERFLOW;
    int r =
        reserve(s, (void **)&s->code, &s->word_capacity, s->words + 1, sizeof(*s->code), budget);
    if (!r)
        s->code[s->words++] = value;
    return r;
}
static int range(struct gb_globs *s, uint32_t first, uint32_t last, size_t budget)
{
    if (s->range_count == UINT32_MAX)
        return -EOVERFLOW;
    int r = reserve(s, (void **)&s->ranges, &s->range_capacity, s->range_count + 1,
                    sizeof(*s->ranges), budget);
    if (!r)
        s->ranges[s->range_count++] = (struct interval){first, last};
    return r;
}
static int interval_order(const void *a, const void *b)
{
    const struct interval *x = a, *y = b;
    return x->first != y->first ? (x->first > y->first) - (x->first < y->first)
                                : (x->last > y->last) - (x->last < y->last);
}
static int class_scalar(struct gb_bytes text, uint32_t *at, uint32_t *value)
{
    if (*at == text.length)
        return -EINVAL;
    if (text.data[*at] == '\\') {
        ++*at;
        if (*at == text.length)
            return -EINVAL;
    }
    *value = scalar(text.data, at);
    return 0;
}
static int character_class(struct gb_globs *s, struct gb_bytes text, uint32_t *at, size_t budget)
{
    bool negate = *at < text.length && (text.data[*at] == '!' || text.data[*at] == '^');
    if (negate)
        ++*at;
    uint32_t first = s->range_count;
    bool initial = true, closed = false;
    while (*at < text.length) {
        if (text.data[*at] == ']' && !initial) {
            ++*at;
            closed = true;
            break;
        }
        if (text.data[*at] == '[' && *at + 1 < text.length && text.data[*at + 1] == ':')
            return -ENOTSUP;
        uint32_t low, high;
        int r = class_scalar(text, at, &low);
        if (r < 0)
            return r;
        initial = false;
        high = low;
        if (*at < text.length && text.data[*at] == '-' && *at + 1 < text.length &&
            text.data[*at + 1] != ']') {
            ++*at;
            if ((r = class_scalar(text, at, &high)) < 0)
                return r;
            if (high < low)
                return -EINVAL;
        }
        if ((r = range(s, low, high, budget)) < 0)
            return r;
    }
    if (!closed)
        return -EINVAL;
    qsort(s->ranges + first, s->range_count - first, sizeof(*s->ranges), interval_order);
    uint32_t end = first;
    for (uint32_t i = first; i < s->range_count; ++i) {
        struct interval v = s->ranges[i];
        if (end > first && v.first <= s->ranges[end - 1].last + 1) {
            if (v.last > s->ranges[end - 1].last)
                s->ranges[end - 1].last = v.last;
        } else
            s->ranges[end++] = v;
    }
    s->range_count = end;
    int r = word(s, negate ? NOT_CLASS : CLASS, budget);
    if (!r)
        r = word(s, first, budget);
    if (!r)
        r = word(s, end - first, budget);
    return r;
}
int gb_globs_add(struct gb_globs **handle, struct gb_bytes text, size_t budget, uint32_t *id,
                 struct gb_glob_error *error)
{
    if (!handle || !id)
        return fail(error, -EINVAL, 0);
    struct gb_glob_text valid;
    int r = gb_glob_text_prepare(&valid, text, error);
    if (r < 0)
        return r;
    struct gb_globs *s = *handle;
    if (s && s->borrowed)
        return fail(error, -EROFS, 0);
    if (!s) {
        if (budget < sizeof(*s))
            return fail(error, -ENOSPC, 0);
        s = calloc(1, sizeof(*s));
        if (!s)
            return fail(error, -ENOMEM, 0);
        s->allocation = sizeof(*s);
        *handle = s;
    }
    if (s->count == UINT32_MAX)
        return fail(error, -EOVERFLOW, 0);
    if (s->allocation > budget)
        return fail(error, -ENOSPC, 0);
    uint32_t old_words = s->words, old_ranges = s->range_count, states = 1, at = 0,
             last = UINT32_MAX;
    bool pattern = false;
    while (at < text.length) {
        uint32_t start = at, c = scalar(text.data, &at);
        if (c == '\\') {
            if (at == text.length) {
                r = fail(error, -EINVAL, start);
                goto rollback;
            }
            c = scalar(text.data, &at);
        } else if (c == '*') {
            pattern = true;
            if (last == STAR)
                continue;
            c = STAR;
        } else if (c == '?') {
            c = ANY;
            pattern = true;
        } else if (c == '[') {
            pattern = true;
            r = character_class(s, text, &at, budget);
            if (r < 0) {
                r = fail(error, r, start);
                goto rollback;
            }
            last = CLASS;
            if (states == UINT32_MAX) {
                r = fail(error, -EOVERFLOW, start);
                goto rollback;
            }
            ++states;
            continue;
        }
        if ((r = word(s, c, budget)) < 0) {
            r = fail(error, r, start);
            goto rollback;
        }
        last = c;
        if (states == UINT32_MAX) {
            r = fail(error, -EOVERFLOW, start);
            goto rollback;
        }
        ++states;
    }
    r = reserve(s, (void **)&s->patterns, &s->capacity, s->count + 1, sizeof(*s->patterns), budget);
    if (r < 0) {
        r = fail(error, r, 0);
        goto rollback;
    }
    uint32_t words = s->words - old_words;
    enum gb_glob_kind kind = !pattern                                   ? GB_GLOB_LITERAL
                             : words == 1 && s->code[old_words] == STAR ? GB_GLOB_UNIVERSAL
                                                                        : GB_GLOB_PATTERN;
    *id = s->count;
    s->patterns[s->count++] = (struct pattern){old_words, words, states, kind};
    if (error)
        *error = (struct gb_glob_error){};
    return 0;
rollback:
    s->words = old_words;
    s->range_count = old_ranges;
    return r;
}
uint32_t gb_globs_count(const struct gb_globs *s)
{
    return s ? s->count : 0;
}
size_t gb_globs_allocation(const struct gb_globs *s)
{
    return s ? s->allocation : 0;
}
int gb_globs_kind(const struct gb_globs *s, uint32_t id, enum gb_glob_kind *kind)
{
    if (!s || !kind || id >= s->count)
        return -EINVAL;
    *kind = s->patterns[id].kind;
    return 0;
}
void gb_globs_destroy(struct gb_globs **handle)
{
    if (!handle || !*handle)
        return;
    struct gb_globs *s = *handle;
    if (!s->borrowed) {
        free_sized(s->code, (size_t)s->word_capacity * sizeof(*s->code));
        free_sized(s->ranges, (size_t)s->range_capacity * sizeof(*s->ranges));
        free_sized(s->patterns, (size_t)s->capacity * sizeof(*s->patterns));
    }
    free_sized(s, sizeof(*s));
    *handle = nullptr;
}
size_t gb_glob_workspace_allocation(const struct gb_glob_workspace *w)
{
    return w ? sizeof(*w) + (size_t)w->capacity * 2 * sizeof(*w->states) : 0;
}
void gb_glob_workspace_destroy(struct gb_glob_workspace **handle)
{
    if (!handle || !*handle)
        return;
    struct gb_glob_workspace *w = *handle;
    free_sized(w->states, (size_t)w->capacity * 2 * sizeof(*w->states));
    free_sized(w, sizeof(*w));
    *handle = nullptr;
}
static void emit(const uint32_t *code, uint32_t end, uint32_t state, uint32_t *out, uint32_t *used)
{
    if (!*used || state > out[*used - 1])
        out[(*used)++] = state;
    if (state < end && code[state] == STAR && (!*used || state + 1 > out[*used - 1]))
        out[(*used)++] = state + 1;
}
static bool contains(const struct gb_globs *s, uint32_t first, uint32_t count, uint32_t c)
{
    uint32_t low = 0, high = count;
    while (low < high) {
        uint32_t middle = low + (high - low) / 2;
        struct interval v = s->ranges[first + middle];
        if (c < v.first)
            high = middle;
        else if (c > v.last)
            low = middle + 1;
        else
            return true;
    }
    return false;
}
int gb_globs_match(const struct gb_globs *s, uint32_t id, const struct gb_glob_text *text,
                   struct gb_glob_workspace **workspace, size_t budget, bool *matches)
{
    if (!s || id >= s->count || !text || !workspace || !matches)
        return -EINVAL;
    if (*workspace && gb_glob_workspace_allocation(*workspace) > budget)
        return -ENOSPC;
    const struct pattern *p = &s->patterns[id];
    const uint32_t *code = p->words ? s->code + p->first : nullptr;
    if (p->kind == GB_GLOB_UNIVERSAL) {
        *matches = true;
        return 0;
    }
    if (p->kind == GB_GLOB_LITERAL) {
        uint32_t at = 0, i = 0;
        while (at < text->bytes.length && i < p->words)
            if (scalar(text->bytes.data, &at) != code[i++]) {
                *matches = false;
                return 0;
            }
        *matches = at == text->bytes.length && i == p->words;
        return 0;
    }
    size_t bytes;
    if (ckd_mul(&bytes, (size_t)p->states, 2 * sizeof(uint32_t)) ||
        bytes > SIZE_MAX - sizeof(struct gb_glob_workspace))
        return -EOVERFLOW;
    if (bytes + sizeof(struct gb_glob_workspace) > budget)
        return -ENOSPC;
    struct gb_glob_workspace *w = *workspace;
    if (w && gb_glob_workspace_allocation(w) > budget)
        return -ENOSPC;
    if (!w) {
        w = calloc(1, sizeof(*w));
        if (!w)
            return -ENOMEM;
        *workspace = w;
    }
    if (!p->states)
        return -EPROTO;
    if (p->states > w->capacity) {
        void *grown = realloc(w->states, bytes);
        if (!grown)
            return -ENOMEM;
        w->states = grown;
        w->capacity = p->states;
    }
    if (!w->states)
        return -EPROTO;
    uint32_t *active = w->states, *next = active + w->capacity, used = 0, at = 0;
    emit(code, p->words, 0, active, &used);
    while (at < text->bytes.length && used) {
        uint32_t c = scalar(text->bytes.data, &at), filled = 0;
        for (uint32_t i = 0; i < used; ++i) {
            uint32_t pc = active[i];
            if (pc == p->words)
                continue;
            uint32_t op = code[pc];
            if (op == STAR)
                emit(code, p->words, pc, next, &filled);
            else if (op == ANY || op == c)
                emit(code, p->words, pc + 1, next, &filled);
            else if (op == CLASS || op == NOT_CLASS) {
                bool hit = contains(s, code[pc + 1], code[pc + 2], c);
                if (hit != (op == NOT_CLASS))
                    emit(code, p->words, pc + 3, next, &filled);
            }
        }
        uint32_t *swap = active;
        active = next;
        next = swap;
        used = filled;
    }
    *matches = at == text->bytes.length && used && active[used - 1] == p->words;
    return 0;
}
