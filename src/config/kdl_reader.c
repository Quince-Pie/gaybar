#include "kdl_reader.h"
#include "kdl_space.h"
#include "protocol/utf8.h"
#include <errno.h>
#include <locale.h>
#include <math.h>
#include <stdckdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int gb_kdl_resize(struct gb_kdl_memory *m, void **data, size_t old, size_t bytes)
{
    if (bytes < old || bytes - old > m->limit - m->used)
        return -ENOSPC;
    void *grown = realloc(*data, bytes);
    if (!grown)
        return -ENOMEM;
    *data = grown;
    m->used += bytes - old;
    return 0;
}
int gb_kdl_grow(struct gb_kdl_memory *m, void **data, uint32_t *cap, uint32_t need, size_t stride)
{
    if (need <= *cap)
        return 0;
    uint32_t next = *cap ? *cap : 8;
    while (next < need && next <= UINT32_MAX / 2)
        next *= 2;
    if (next < need)
        next = need;
    size_t bytes;
    if (ckd_mul(&bytes, (size_t)next, stride))
        return -EOVERFLOW;
    int r = gb_kdl_resize(m, data, *cap * stride, bytes);
    if (!r)
        *cap = next;
    return r;
}

struct block {
    bool parent_discard, seen_children, inherited;
};
struct reader {
    const uint8_t *s;
    uint32_t n, pos, decoded;
    uint8_t *arena;
    char *number;
    size_t number_capacity;
    struct block *blocks;
    uint32_t depth, capacity;
    locale_t numeric;
    gb_kdl_receiver emit;
    void *context;
    struct gb_kdl_memory *memory;
    struct gb_schema_error *error;
};
static int problem(struct reader *p, int code, uint32_t start, uint32_t end, const char *message)
{
    *p->error = (struct gb_schema_error){.error = code, .start = start, .end = end};
    snprintf(p->error->message, sizeof(p->error->message), "%s", message);
    return code;
}
static int syntax(struct reader *p, uint32_t pos, const char *message)
{
    return problem(p, -EINVAL, pos, pos + (pos < p->n), message);
}
static bool pair(const struct reader *p, uint32_t i, uint8_t a, uint8_t b)
{
    return p->n - i >= 2 && p->s[i] == a && p->s[i + 1] == b;
}
static unsigned white(const uint8_t *s, uint32_t n)
{
    unsigned w = gb_kdl_space(s, n);
    return w ? w : gb_kdl_newline(s, n);
}
static int validate(struct reader *p)
{
    /* Validate comments and skipped blocks too. All subsequent slices are on scalar boundaries. */
    for (uint32_t i = 0; i < p->n;) {
        uint8_t c = p->s[i];
        if (c < 0x80) {
            if (c < 9 || (c > 13 && c < 32) || c == 127)
                return syntax(p, i, "disallowed literal control character");
            ++i;
            continue;
        }
        uint32_t width = gb_utf8_scalar(p->s + i, p->n - i);
        if (!width)
            return problem(p, -EILSEQ, i, i + 1, "invalid UTF-8");
        if (width == 3) {
            uint8_t b = p->s[i + 1], d = p->s[i + 2];
            if ((c == 0xef && b == 0xbb && d == 0xbf && i) ||
                (c == 0xe2 &&
                 ((b == 0x80 && (d == 0x8e || d == 0x8f || (d >= 0xaa && d <= 0xae))) ||
                  (b == 0x81 && d >= 0xa6 && d <= 0xa9))))
                return problem(p, -EINVAL, i, i + 3, "disallowed literal Unicode character");
        }
        i += width;
    }
    return 0;
}
static void line_comment(struct reader *p)
{
    p->pos += 2;
    while (p->pos < p->n && !gb_kdl_newline(p->s + p->pos, p->n - p->pos))
        ++p->pos;
}
static int spaces(struct reader *p, bool lines)
{
    bool escaped = false;
    for (;;) {
        uint32_t i = p->pos, left = p->n - i;
        unsigned n = gb_kdl_space(p->s + i, left);
        if (n) {
            p->pos += n;
            continue;
        }
        if (pair(p, i, '/', '*')) {
            uint32_t depth = 1;
            p->pos += 2;
            while (depth) {
                if (p->pos == p->n)
                    return syntax(p, i, "unterminated block comment");
                if (pair(p, p->pos, '/', '*')) {
                    ++depth;
                    p->pos += 2;
                } else if (pair(p, p->pos, '*', '/')) {
                    --depth;
                    p->pos += 2;
                } else
                    ++p->pos;
            }
            continue;
        }
        if (lines || escaped) {
            if (pair(p, i, '/', '/'))
                line_comment(p);
            n = gb_kdl_newline(p->s + p->pos, p->n - p->pos);
            if (n) {
                p->pos += n;
                escaped = false;
                continue;
            }
            if (p->pos == p->n)
                return 0;
        }
        if (escaped)
            return syntax(p, i, "expected a newline after line continuation");
        if (left && p->s[i] == '\\') {
            escaped = true;
            ++p->pos;
            continue;
        }
        return 0;
    }
}
static int arena(struct reader *p)
{
    if (p->arena)
        return 0;
    return gb_kdl_resize(p->memory, (void **)&p->arena, 0, (size_t)p->n + 1);
}
static int digit(uint8_t c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}
static uint32_t utf8_write(uint8_t *out, uint32_t cp)
{
    if (cp < 128) {
        *out = (uint8_t)cp;
        return 1;
    }
    unsigned count = cp < 0x800 ? 2u : cp < 0x10000 ? 3u : 4u;
    for (unsigned i = count - 1; i; i--) {
        out[i] = (uint8_t)(0x80 | (cp & 63));
        cp >>= 6;
    }
    out[0] = (uint8_t)((count == 2 ? 0xc0 : count == 3 ? 0xe0 : 0xf0) | cp);
    return count;
}
static bool same(struct gb_bytes value, const char *text)
{
    size_t n = strlen(text);
    return n == value.length && !memcmp(value.data, text, n);
}
static int unescape(struct reader *p, uint32_t origin, uint8_t *s, uint32_t n, uint32_t *len)
{
    uint32_t w = 0;
    for (uint32_t i = 0; i < n;) {
        uint8_t c = s[i++];
        if (c != '\\') {
            s[w++] = c;
            continue;
        }
        if (i == n)
            return syntax(p, origin, "incomplete string escape");
        c = s[i++];
        switch (c) {
        case '"':
        case '\\':
            s[w++] = c;
            break;
        case 'b':
            s[w++] = '\b';
            break;
        case 't':
            s[w++] = '\t';
            break;
        case 's':
            s[w++] = ' ';
            break;
        case 'r':
            s[w++] = '\r';
            break;
        case 'n':
            s[w++] = '\n';
            break;
        case 'f':
            s[w++] = '\f';
            break;
        case 'u': {
            if (i == n || s[i++] != '{')
                return syntax(p, origin, "expected a Unicode scalar escape");
            uint32_t cp = 0, first = i;
            while (i < n && digit(s[i]) >= 0 && i - first < 6)
                cp = (cp << 4) | (uint32_t)digit(s[i++]);
            if (i == first || i == n || s[i++] != '}' || cp > 0x10ffff ||
                (cp >= 0xd800 && cp <= 0xdfff))
                return syntax(p, origin, "invalid Unicode scalar escape");
            w += utf8_write(s + w, cp);
            break;
        }
        default:
            return syntax(p, origin, "unknown string escape");
        }
    }
    *len = w;
    return 0;
}
static int dedent(struct reader *p, uint32_t origin, uint8_t *s, uint32_t n, uint32_t *len)
{
    if (!n || s[0] != '\n')
        return syntax(p, origin, "multiline string must start on a new line");
    uint32_t last = n;
    while (last && s[last - 1] != '\n')
        --last;
    uint32_t prefix = n - last;
    for (uint32_t i = last; i < n;) {
        unsigned w = gb_kdl_space(s + i, n - i);
        if (!w)
            return syntax(p, origin, "closing delimiter must be on its own line");
        i += w;
    }
    uint32_t out = 0;
    for (uint32_t first = 1; first < last;) {
        uint32_t end = first;
        while (end < last && s[end] != '\n')
            ++end;
        uint32_t i = first;
        for (unsigned w; i < end && (w = gb_kdl_space(s + i, end - i));)
            i += w;
        if (i < end) {
            if (end - first < prefix || memcmp(s + first, s + last, prefix))
                return syntax(p, origin,
                              "multiline indentation does not match the closing delimiter");
            uint32_t bytes = end - first - prefix;
            memmove(s + out, s + first + prefix, bytes);
            out += bytes;
        }
        first = end + 1;
        if (first < last)
            s[out++] = '\n';
    }
    *len = out;
    return 0;
}
static int quoted(struct reader *p, uint32_t hashes, struct gb_bytes *out)
{
    uint32_t origin = p->pos, q = origin + hashes;
    unsigned quotes = p->n - q >= 3 && p->s[q + 1] == '"' && p->s[q + 2] == '"' ? 3u : 1u;
    uint32_t first = q + quotes, end = first;
    bool escape = false;
    while (end < p->n) {
        if (p->s[end] == '"') {
            uint32_t after = end;
            while (after < p->n && after - end < quotes && p->s[after] == '"')
                ++after;
            if (after - end == quotes) {
                uint32_t j = after;
                while (j < p->n && j - after < hashes && p->s[j] == '#')
                    ++j;
                if (j - after == hashes) {
                    p->pos = j;
                    break;
                }
            }
        }
        if (!hashes && p->s[end] == '\\') {
            escape = true;
            ++end;
            if (end == p->n)
                break;
            unsigned w = white(p->s + end, p->n - end);
            if (w) {
                do {
                    end += w;
                } while ((w = white(p->s + end, p->n - end)));
                continue;
            }
        } else if (quotes == 1 && gb_kdl_newline(p->s + end, p->n - end))
            return syntax(p, end, "newline inside a single-line string");
        ++end;
    }
    if (end == p->n)
        return syntax(p, origin, "unterminated string");
    if (quotes == 1 && !escape) {
        *out = (struct gb_bytes){p->s + first, end - first};
        return 0;
    }
    int r = arena(p);
    if (r < 0)
        return r;
    uint8_t *s = p->arena + p->decoded;
    uint32_t n = 0;
    for (uint32_t i = first; i < end;) {
        uint8_t c = p->s[i];
        if (!hashes && c == '\\') {
            ++i;
            unsigned w = white(p->s + i, end - i);
            if (w) {
                do {
                    i += w;
                } while ((w = white(p->s + i, end - i)));
            } else {
                s[n++] = '\\';
                s[n++] = p->s[i++];
            }
        } else {
            unsigned w = gb_kdl_newline(p->s + i, end - i);
            if (w) {
                s[n++] = '\n';
                i += w;
            } else
                s[n++] = p->s[i++];
        }
    }
    if (quotes == 3 && (r = dedent(p, origin, s, n, &n)) < 0)
        return r;
    if (escape && (r = unescape(p, origin, s, n, &n)) < 0)
        return r;
    *out = (struct gb_bytes){s, n};
    p->decoded += n;
    return 0;
}
static bool decimal(uint8_t c)
{
    return c >= '0' && c <= '9';
}
static int number(struct reader *p, struct gb_bytes v, struct gb_kdl_entry *e)
{
    const uint8_t *s = v.data;
    uint32_t n = v.length, i = (s[0] == '+' || s[0] == '-');
    bool neg = s[0] == '-', overflow = false;
    uint32_t base = 10;
    if (n - i >= 2 && s[i] == '0') {
        if (s[i + 1] == 'x')
            base = 16;
        if (s[i + 1] == 'o')
            base = 8;
        if (s[i + 1] == 'b')
            base = 2;
        if (base != 10)
            i += 2;
    }
    uint64_t magnitude = 0;
    int d;
    if (i == n || (d = digit(s[i])) < 0 || (uint32_t)d >= base)
        goto invalid;
    for (; i < n; ++i) {
        if (s[i] == '_')
            continue;
        d = digit(s[i]);
        if (d < 0 || (uint32_t)d >= base)
            break;
        if (magnitude > (UINT64_MAX - (uint32_t)d) / base)
            overflow = true;
        magnitude = magnitude * base + (uint32_t)d;
    }
    if (i == n) {
        if (overflow || (neg && magnitude > (UINT64_C(1) << 63))) {
            e->big_integer = true;
            e->value.text = v;
        } else {
            e->value.kind = !neg && magnitude > INT64_MAX ? GB_CONFIG_U64 : GB_CONFIG_I64;
            e->value.bits = neg ? 0 - magnitude : magnitude;
        }
        return 0;
    }
    if (base != 10)
        goto invalid;
    if (s[i] == '.') {
        if (++i == n || !decimal(s[i]))
            goto invalid;
        while (++i < n && (decimal(s[i]) || s[i] == '_')) {
        }
    }
    if (i < n && (s[i] == 'e' || s[i] == 'E')) {
        ++i;
        if (i < n && (s[i] == '+' || s[i] == '-'))
            ++i;
        if (i == n || !decimal(s[i]))
            goto invalid;
        while (++i < n && (decimal(s[i]) || s[i] == '_')) {
        }
    }
    if (i != n)
        goto invalid;
    char short_number[64];
    char *tmp = short_number;
    if (n >= sizeof(short_number)) {
        size_t bytes = (size_t)n + 1;
        if (bytes > p->number_capacity) {
            int r = gb_kdl_resize(p->memory, (void **)&p->number, p->number_capacity, bytes);
            if (r < 0)
                return r;
            p->number_capacity = bytes;
        }
        tmp = p->number;
    }
    uint32_t w = 0;
    for (i = 0; i < n; ++i)
        if (s[i] != '_')
            tmp[w++] = (char)s[i];
    tmp[w] = 0;
    if (!p->numeric && !(p->numeric = newlocale(LC_NUMERIC_MASK, "C", (locale_t)0)))
        return -errno;
    double value = strtod_l(tmp, nullptr, p->numeric);
    e->value.kind = GB_CONFIG_F64;
    memcpy(&e->value.bits, &value, sizeof(value));
    return 0;
invalid:
    return problem(p, -EINVAL, e->value.start, p->pos, "invalid KDL number");
}
static bool delimiter(struct reader *p, uint32_t i)
{
    uint8_t c = p->s[i];
    if (c < 0x80)
        return c <= 32 || strchr("\\/(){};[]\"#=", c);
    return white(p->s + i, p->n - i) != 0;
}
static int atom(struct reader *p, struct gb_kdl_entry *e)
{
    uint32_t i = p->pos, hashes = 0;
    e->value.start = i;
    while (hashes < p->n - i && p->s[i + hashes] == '#')
        ++hashes;
    if (i + hashes < p->n && p->s[i + hashes] == '"') {
        e->value.kind = GB_CONFIG_STRING;
        int r = quoted(p, hashes, &e->value.text);
        e->value.end = p->pos;
        return r;
    }
    p->pos += hashes;
    while (p->pos < p->n && !delimiter(p, p->pos))
        ++p->pos;
    struct gb_bytes v = {p->s + i, p->pos - i};
    e->value.end = p->pos;
    if (!v.length)
        return syntax(p, i, "expected a KDL name or value");
    if (hashes) {
        if (same(v, "#true") || same(v, "#false")) {
            e->value.kind = GB_CONFIG_BOOL;
            e->value.bits = v.data[1] == 't';
        } else if (same(v, "#null"))
            e->value.kind = GB_CONFIG_NULL;
        else {
            double d;
            if (same(v, "#inf"))
                d = (double)INFINITY;
            else if (same(v, "#-inf"))
                d = -(double)INFINITY;
            else if (same(v, "#nan"))
                d = (double)NAN;
            else
                return problem(p, -EINVAL, i, p->pos, "unknown KDL keyword");
            e->value.kind = GB_CONFIG_F64;
            memcpy(&e->value.bits, &d, sizeof(d));
        }
        return 0;
    }
    uint32_t sign = (*v.data == '+' || *v.data == '-');
    if (sign < v.length && decimal(v.data[sign]))
        return number(p, v, e);
    if ((v.length - sign >= 2 && v.data[sign] == '.' && decimal(v.data[sign + 1])) ||
        same(v, "true") || same(v, "false") || same(v, "null") || same(v, "inf") ||
        same(v, "-inf") || same(v, "nan"))
        return problem(p, -EINVAL, i, p->pos, "reserved identifier must be quoted");
    e->value.kind = GB_CONFIG_STRING;
    e->value.text = v;
    return 0;
}
static int value(struct reader *p, struct gb_kdl_entry *e)
{
    *e = (struct gb_kdl_entry){};
    uint32_t start = p->pos;
    int r;
    if (p->pos < p->n && p->s[p->pos] == '(') {
        ++p->pos;
        struct gb_kdl_entry type = {};
        if ((r = spaces(p, false)) < 0 || (r = atom(p, &type)) < 0)
            return r;
        if (type.value.kind != GB_CONFIG_STRING)
            return syntax(p, start, "expected a type name");
        if ((r = spaces(p, false)) < 0)
            return r;
        if (p->pos == p->n || p->s[p->pos] != ')')
            return syntax(p, p->pos, "expected ')' after type name");
        ++p->pos;
        if ((r = spaces(p, false)) < 0)
            return r;
        e->annotation = type.value.text;
    }
    r = atom(p, e);
    e->value.start = start;
    return r;
}
/* Only the exact leading version-marker production declares a version.
 * Elsewhere kdl-version is an ordinary (possibly slashdashed) node. */
static int version(struct reader *p)
{
    uint32_t i = p->pos;
    if (!pair(p, i, '/', '-'))
        return 0;
    i += 2;
    unsigned w;
    while ((w = gb_kdl_space(p->s + i, p->n - i)))
        i += w;
    static constexpr char marker[] = "kdl-version";
    if (p->n - i < sizeof(marker) || memcmp(p->s + i, marker, sizeof(marker) - 1))
        return 0;
    i += sizeof(marker) - 1;
    if (!gb_kdl_space(p->s + i, p->n - i))
        return 0;
    while ((w = gb_kdl_space(p->s + i, p->n - i)))
        i += w;
    if (i == p->n || (p->s[i] != '1' && p->s[i] != '2'))
        return 0;
    uint32_t v = i++;
    while ((w = gb_kdl_space(p->s + i, p->n - i)))
        i += w;
    w = gb_kdl_newline(p->s + i, p->n - i);
    if (!w)
        return 0;
    if (p->s[v] != '2')
        return problem(p, -EPROTONOSUPPORT, v, v + 1, "this configuration requires KDL version 2");
    p->pos = i + w;
    return 0;
}
static int parse(struct reader *p)
{
    bool node = false, ignored = false, inherited = false, block_seen = false, tail = false;
    int r;
    for (;;) {
        uint32_t before = p->pos;
        if ((r = spaces(p, !node)) < 0)
            return r;
        bool gap = p->pos != before, discard = pair(p, p->pos, '/', '-');
        if (discard) {
            p->pos += 2;
            if ((r = spaces(p, true)) < 0)
                return r;
        }
        uint32_t i = p->pos;
        int c = i == p->n ? -1 : p->s[i];
        struct gb_kdl_entry e = {.value = {.start = i, .end = i}};
        if (node && (c < 0 || c == '}' || c == ';' || gb_kdl_newline(p->s + i, p->n - i) ||
                     pair(p, i, '/', '/'))) {
            if (discard)
                return syntax(p, i, "missing slashdashed entry");
            if (!ignored && (r = p->emit(p->context, GB_KDL_END, &e)) < 0)
                return r;
            if (c == ';')
                ++p->pos;
            node = false;
            continue;
        }
        if (c < 0) {
            if (discard || p->depth)
                return syntax(p, i, "unexpected end of KDL document");
            return p->emit(p->context, GB_KDL_EOF, &e);
        }
        if (!node && c == '}' && !discard) {
            if (!p->depth)
                return syntax(p, i, "unexpected '}'");
            struct block b = p->blocks[--p->depth];
            ignored = b.parent_discard;
            inherited = b.inherited;
            node = true;
            block_seen = b.seen_children;
            tail = true;
            ++p->pos;
            continue;
        }
        if (!node) {
            if ((r = value(p, &e)) < 0)
                return r;
            if (e.value.kind != GB_CONFIG_STRING)
                return syntax(p, i, "expected a string node name");
            ignored = inherited || discard;
            e.name = e.value.text;
            if (!ignored && (r = p->emit(p->context, GB_KDL_NODE, &e)) < 0)
                return r;
            node = true;
            block_seen = false;
            tail = false;
            continue;
        }
        if (c == '{') {
            if (!discard && block_seen)
                return syntax(p, i, "node already has a children block");
            block_seen |= !discard;
            if (!discard && !ignored && (r = p->emit(p->context, GB_KDL_CHILDREN, &e)) < 0)
                return r;
            if ((r = gb_kdl_grow(p->memory, (void **)&p->blocks, &p->capacity, p->depth + 1,
                                 sizeof(*p->blocks))) < 0)
                return r;
            p->blocks[p->depth++] = (struct block){ignored, block_seen, inherited};
            inherited = ignored || discard;
            ++p->pos;
            node = false;
            continue;
        }
        if (tail)
            return syntax(p, i, "entry after children block");
        if (!gap && !discard)
            return syntax(p, i, "expected space before entry");
        if ((r = value(p, &e)) < 0)
            return r;
        uint32_t end = p->pos;
        if ((r = spaces(p, false)) < 0)
            return r;
        enum gb_kdl_event event = GB_KDL_ARG;
        if (p->pos < p->n && p->s[p->pos] == '=') {
            if (e.annotation.data || e.value.kind != GB_CONFIG_STRING)
                return syntax(p, i, "expected an unannotated property name");
            struct gb_bytes name = e.value.text;
            ++p->pos;
            if ((r = spaces(p, false)) < 0 || (r = value(p, &e)) < 0)
                return r;
            e.name = name;
            e.value.start = i;
            event = GB_KDL_PROP;
        } else
            p->pos = end;
        if (!ignored && !discard && (r = p->emit(p->context, event, &e)) < 0)
            return r;
    }
}
int gb_kdl_read(struct gb_bytes source, struct gb_kdl_memory *memory, gb_kdl_receiver receive,
                void *context, struct gb_schema_error *error)
{
    if (!memory || !receive || !error || (source.length && !source.data))
        return -EINVAL;
    struct reader p = {.s = source.data ? source.data : (const uint8_t *)"",
                       .n = source.length,
                       .memory = memory,
                       .emit = receive,
                       .context = context,
                       .error = error};
    *error = (struct gb_schema_error){};
    int r = validate(&p);
    if (!r) {
        if (p.n >= 3 && !memcmp(p.s, "\xef\xbb\xbf", 3))
            p.pos = 3;
        r = version(&p);
        if (!r)
            r = parse(&p);
    }
    if (r < 0 && !error->error)
        problem(&p, r, p.pos, p.pos,
                r == -ENOSPC   ? "KDL allocation budget exceeded"
                : r == -ENOMEM ? "KDL allocation failed"
                               : "KDL input exceeds representation");
    if (p.numeric)
        freelocale(p.numeric);
    free_sized(p.number, p.number_capacity);
    memory->used -= p.number_capacity;
    if (p.arena) {
        free_sized(p.arena, (size_t)p.n + 1);
        memory->used -= (size_t)p.n + 1;
    }
    free_sized(p.blocks, p.capacity * sizeof(*p.blocks));
    memory->used -= p.capacity * sizeof(*p.blocks);
    return r;
}
