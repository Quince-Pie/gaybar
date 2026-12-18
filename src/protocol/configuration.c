#include "configuration_private.h"
#include "error.h"
#include "utf8.h"
#include <stdckdint.h>
#if !defined(__wasm__)
#include <simdutf_c.h>
#endif

static int failure(struct gb_config_error *error, int result, uint32_t offset, uint32_t node)
{
    if (error)
        *error = (struct gb_config_error){result, offset, node};
    return result;
}
/* The native consumer uses the already qualified SIMD codec. Wasm retains the
 * shared strict scalar/ASCII path without a new host import or locale service. */
static bool utf8(struct gb_bytes bytes, uint32_t *bad)
{
    if (bytes.length && !bytes.data) {
        *bad = 0;
        return false;
    }
    if (!bytes.length) {
        *bad = 0;
        return true;
    }
#if defined(__wasm__)
    *bad = gb_utf8_portable_prefix(bytes.data, bytes.length);
    return *bad == bytes.length;
#else
    simdutf_result result =
        simdutf_validate_utf8_with_errors((const char *)bytes.data, bytes.length);
    *bad = (uint32_t)result.count;
    return result.error == SIMDUTF_ERROR_SUCCESS;
#endif
}
static bool boundary(const uint8_t *p, uint32_t offset, uint32_t size)
{
    return offset == size || (p[offset] & 0xc0) != 0x80;
}
static int compare(struct gb_bytes a, struct gb_bytes b)
{
    uint32_t n = a.length < b.length ? a.length : b.length;
    int r = n ? memcmp(a.data, b.data, n) : 0;
    return r ? r : (a.length > b.length) - (a.length < b.length);
}
static uint8_t ascii_lower(uint8_t c)
{
    return (c >= 'A' && c <= 'Z') ? (uint8_t)(c + ('a' - 'A')) : c;
}
static bool equal_ci_cstr(struct gb_bytes a, const char *lit)
{
    uint32_t n = (uint32_t)strlen(lit);
    if (a.length != n)
        return false;
    for (uint32_t i = 0; i < n; ++i)
        if (ascii_lower(a.data[i]) != ascii_lower((uint8_t)lit[i]))
            return false;
    return true;
}
static bool digits(const uint8_t *p, uint32_t count, unsigned *value)
{
    unsigned v = 0;
    for (uint32_t i = 0; i < count; ++i) {
        if (p[i] < '0' || p[i] > '9')
            return false;
        v = v * 10 + p[i] - '0';
    }
    *value = v;
    return true;
}
/* TOML 1.1 date/time lexical and calendar rules, including omitted seconds,
 * arbitrary fractional precision and the accepted 00..60 seconds range. */
bool gb_config_date_valid(enum gb_config_kind kind, struct gb_bytes bytes)
{
    const uint8_t *p = bytes.data;
    uint32_t n = bytes.length, at = 0;
    unsigned year, month, day, hour, minute, second;
    if (kind != GB_CONFIG_TIME) {
        if (n < 10 || p[4] != '-' || p[7] != '-' || !digits(p, 4, &year) ||
            !digits(p + 5, 2, &month) || !digits(p + 8, 2, &day) || month < 1 || month > 12)
            return false;
        static constexpr uint8_t days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
        unsigned maximum =
            (unsigned)days[month - 1] +
            (unsigned)(month == 2 && year % 4 == 0 && (year % 100 != 0 || year % 400 == 0));
        if (!day || day > maximum)
            return false;
        if (kind == GB_CONFIG_DATE)
            return n == 10;
        if (n == 10 || (p[10] != 'T' && p[10] != 't' && p[10] != ' '))
            return false;
        at = 11;
    }
    if (n - at < 5 || p[at + 2] != ':' || !digits(p + at, 2, &hour) ||
        !digits(p + at + 3, 2, &minute) || hour > 23 || minute > 59)
        return false;
    at += 5;
    if (at < n && p[at] == ':') {
        if (n - at < 3 || !digits(p + at + 1, 2, &second) || second > 60)
            return false;
        at += 3;
        if (at < n && p[at] == '.') {
            uint32_t first = ++at;
            while (at < n && p[at] >= '0' && p[at] <= '9')
                ++at;
            if (at == first)
                return false;
        }
    }
    if (kind != GB_CONFIG_OFFSET_DATETIME)
        return at == n;
    if (n - at == 1 && (p[at] == 'Z' || p[at] == 'z'))
        return true;
    return n - at == 6 && (p[at] == '+' || p[at] == '-') && p[at + 3] == ':' &&
           digits(p + at + 1, 2, &hour) && digits(p + at + 4, 2, &minute) && hour <= 23 &&
           minute <= 59;
}
static bool known(uint32_t kind)
{
    return (kind >= GB_CONFIG_STRING && kind <= GB_CONFIG_NULL) || kind == GB_CONFIG_TABLE ||
           kind == GB_CONFIG_ARRAY;
}
static const uint8_t *record(const struct gb_config *v, uint32_t id)
{
    return v->image.data + GB_CONFIG_HEADER + (size_t)id * GB_CONFIG_NODE;
}
static struct gb_bytes key_at(const struct gb_config *v, uint32_t id)
{
    uint32_t first = gb_get_u32(record(v, id) + 8);
    uint32_t end = id + 1 < v->count ? gb_get_u32(record(v, id + 1) + 8) : v->text - v->keys;
    return (struct gb_bytes){v->image.data + v->keys + first, end - first};
}
int gb_config_open(struct gb_config *out, struct gb_bytes image, struct gb_config_error *error)
{
    if (!out || !image.data || image.length < GB_CONFIG_HEADER)
        return failure(error, -GB_EPROTO, 0, GB_CONFIG_NONE);
    const uint8_t *p = image.data;
    if (gb_get_u32(p) != GB_CONFIG_MAGIC || gb_get_u32(p + 4) != GB_CONFIG_VERSION ||
        gb_get_u32(p + 8) != image.length || gb_get_u32(p + 28))
        return failure(error, -GB_EPROTO, 0, GB_CONFIG_NONE);
    uint32_t count = gb_get_u32(p + 12), key_bytes = gb_get_u32(p + 16),
             text_bytes = gb_get_u32(p + 20);
    uint64_t keys = GB_CONFIG_HEADER + (uint64_t)count * GB_CONFIG_NODE;
    if (!count || keys + key_bytes + text_bytes != image.length)
        return failure(error, -GB_EPROTO, 12, GB_CONFIG_NONE);
    struct gb_config v = {.image = image,
                          .count = count,
                          .keys = (uint32_t)keys,
                          .text = (uint32_t)keys + key_bytes,
                          .origin_limit = gb_get_u32(p + 24)};
    uint32_t bad;
    if (!utf8((struct gb_bytes){p + v.keys, key_bytes}, &bad))
        return failure(error, -GB_EILSEQ, v.keys + bad, GB_CONFIG_NONE);
    if (!utf8((struct gb_bytes){p + v.text, text_bytes}, &bad))
        return failure(error, -GB_EILSEQ, v.text + bad, GB_CONFIG_NONE);
    uint32_t children = 1, text = 0, parent = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t *node = record(&v, i);
        uint32_t offset = GB_CONFIG_HEADER + i * GB_CONFIG_NODE;
        uint32_t key = gb_get_u32(node + 8);
        uint32_t next = i + 1 < count ? gb_get_u32(record(&v, i + 1) + 8) : key_bytes;
        uint32_t kind = gb_get_u32(node + 20), start = gb_get_u32(node + 12),
                 end = gb_get_u32(node + 16);
        if (!known(kind) || start > end || end > v.origin_limit || key > next || next > key_bytes ||
            !boundary(p + v.keys, key, key_bytes) || !boundary(p + v.keys, next, key_bytes))
            return failure(error, -GB_EPROTO, offset + 8, i);
        if (!i) {
            if (key || next)
                return failure(error, -GB_EPROTO, offset + 8, i);
        } else {
            while (parent < i) {
                const uint8_t *n = record(&v, parent);
                uint32_t k = gb_get_u32(n + 20), first = gb_get_u32(n), size = gb_get_u32(n + 4);
                if (gb_config_container((enum gb_config_kind)k) && size && i < first + size)
                    break;
                ++parent;
            }
            if (parent == i)
                return failure(error, -GB_EPROTO, offset, i);
            const uint8_t *owner = record(&v, parent);
            if (gb_get_u32(owner + 20) == GB_CONFIG_ARRAY) {
                if (next != key)
                    return failure(error, -GB_EPROTO, offset + 8, i);
            } else if (i > gb_get_u32(owner) && compare(key_at(&v, i - 1), key_at(&v, i)) >= 0)
                return failure(error, -GB_EPROTO, offset + 8, i);
        }
        if (gb_config_container((enum gb_config_kind)kind)) {
            uint32_t first = gb_get_u32(node), n = gb_get_u32(node + 4);
            if (first != children || first <= i || n > count - children)
                return failure(error, -GB_EPROTO, offset, i);
            children += n;
        } else if (gb_config_textual((enum gb_config_kind)kind)) {
            uint32_t first = gb_get_u32(node), n = gb_get_u32(node + 4);
            if (first != text || n > text_bytes - text ||
                !boundary(p + v.text, text + n, text_bytes))
                return failure(error, -GB_EPROTO, offset, i);
            if (kind != GB_CONFIG_STRING &&
                !gb_config_date_valid((enum gb_config_kind)kind,
                                      (struct gb_bytes){p + v.text + first, n}))
                return failure(error, -GB_EINVAL, offset, i);
            text += n;
        } else if ((kind == GB_CONFIG_BOOL && gb_get_u64(node) > 1) ||
                   (kind == GB_CONFIG_NULL && gb_get_u64(node)))
            return failure(error, -GB_EPROTO, offset, i);
    }
    if (children != count || text != text_bytes)
        return failure(error, -GB_EPROTO, 12, GB_CONFIG_NONE);
    *out = v;
    if (error)
        *error = (struct gb_config_error){.node = GB_CONFIG_NONE};
    return 0;
}
int gb_config_get(const struct gb_config *v, uint32_t id, struct gb_config_value *value)
{
    if (!v || !value || !v->image.data || id >= v->count)
        return -GB_EINVAL;
    const uint8_t *p = record(v, id);
    *value = (struct gb_config_value){.key = key_at(v, id),
                                      .kind = (enum gb_config_kind)gb_get_u32(p + 20),
                                      .start = gb_get_u32(p + 12),
                                      .end = gb_get_u32(p + 16)};
    if (gb_config_container(value->kind))
        value->children = (typeof(value->children)){gb_get_u32(p), gb_get_u32(p + 4)};
    else if (gb_config_textual(value->kind))
        value->text = (struct gb_bytes){v->image.data + v->text + gb_get_u32(p), gb_get_u32(p + 4)};
    else
        value->bits = gb_get_u64(p);
    return 0;
}
int gb_config_child(const struct gb_config *v, uint32_t parent, uint32_t ordinal, uint32_t *id)
{
    struct gb_config_value value;
    int r = gb_config_get(v, parent, &value);
    if (r < 0 || !id || !gb_config_container(value.kind))
        return r < 0 ? r : -GB_EINVAL;
    if (ordinal >= value.children.count)
        return -GB_ENOENT;
    *id = value.children.first + ordinal;
    return 0;
}
int gb_config_find(const struct gb_config *v, uint32_t parent, struct gb_bytes key, uint32_t *id)
{
    struct gb_config_value value;
    int r = gb_config_get(v, parent, &value);
    if (r < 0 || !id || value.kind != GB_CONFIG_TABLE || (key.length && !key.data))
        return r < 0 ? r : -GB_EINVAL;
    uint32_t low = 0, high = value.children.count;
    while (low < high) {
        uint32_t middle = low + (high - low) / 2, node = value.children.first + middle;
        int order = compare(key_at(v, node), key);
        if (order < 0)
            low = middle + 1;
        else if (order > 0)
            high = middle;
        else {
            *id = node;
            return 0;
        }
    }
    return -GB_ENOENT;
}
int gb_config_u64(const struct gb_config *v, uint32_t id, uint64_t *out)
{
    struct gb_config_value value;
    int r = gb_config_get(v, id, &value);
    if (r < 0 || !out)
        return r < 0 ? r : -GB_EINVAL;
    if (value.kind != GB_CONFIG_U64 && value.kind != GB_CONFIG_I64)
        return -GB_EINVAL;
    if (value.kind == GB_CONFIG_I64 && value.bits > INT64_MAX)
        return -GB_ERANGE;
    *out = value.bits;
    return 0;
}
static int parse_scaled_decimal(struct gb_bytes text, bool bytes, bool allow_case_aliases,
                                uint64_t *out)
{
    if (!out || !text.data || !text.length)
        return -GB_EINVAL;
    const uint8_t *p = text.data;
    uint32_t n = text.length, at = 0;
    uint64_t whole = 0;
    while (at < n && p[at] >= '0' && p[at] <= '9') {
        if (ckd_mul(&whole, whole, 10) || ckd_add(&whole, whole, p[at] - '0'))
            return -GB_ERANGE;
        ++at;
    }
    if (!at)
        return -GB_EINVAL;
    uint32_t first = at, end = at;
    if (at < n && p[at] == '.') {
        first = ++at;
        while (at < n && p[at] >= '0' && p[at] <= '9')
            ++at;
        if (at == first)
            return -GB_EINVAL;
        end = at;
    }
    while (allow_case_aliases && at < n && p[at] == ' ')
        ++at;
    struct gb_bytes unit = {p + at, n - at};
    uint64_t scale = 0;
    if (bytes) {
        static const char *const units[] = {"B",   "kB",  "MB",  "GB",  "TB",  "PB", "EB",
                                            "KiB", "MiB", "GiB", "TiB", "PiB", "EiB"};
        static const uint64_t factors[] = {1,
                                           1000,
                                           1'000'000,
                                           1'000'000'000,
                                           1'000'000'000'000,
                                           1'000'000'000'000'000,
                                           1'000'000'000'000'000'000,
                                           UINT64_C(1) << 10,
                                           UINT64_C(1) << 20,
                                           UINT64_C(1) << 30,
                                           UINT64_C(1) << 40,
                                           UINT64_C(1) << 50,
                                           UINT64_C(1) << 60};
        unsigned i = 0;
        for (; i < sizeof(factors) / sizeof(*factors); ++i)
            if (!compare(unit,
                         (struct gb_bytes){(const uint8_t *)units[i], (uint32_t)strlen(units[i])}))
                break;
        if (i < sizeof(factors) / sizeof(*factors)) {
            scale = factors[i];
        } else if (allow_case_aliases) {
            if (equal_ci_cstr(unit, "b"))
                scale = 1;
            else if (equal_ci_cstr(unit, "k") || equal_ci_cstr(unit, "kb"))
                scale = 1000;
            else if (equal_ci_cstr(unit, "m") || equal_ci_cstr(unit, "mb"))
                scale = 1'000'000;
            else if (equal_ci_cstr(unit, "g") || equal_ci_cstr(unit, "gb"))
                scale = 1'000'000'000;
            else if (equal_ci_cstr(unit, "t") || equal_ci_cstr(unit, "tb"))
                scale = 1'000'000'000'000;
            else if (equal_ci_cstr(unit, "p") || equal_ci_cstr(unit, "pb"))
                scale = 1'000'000'000'000'000;
            else if (equal_ci_cstr(unit, "e") || equal_ci_cstr(unit, "eb"))
                scale = 1'000'000'000'000'000'000;
            else if (equal_ci_cstr(unit, "ki") || equal_ci_cstr(unit, "kib"))
                scale = UINT64_C(1) << 10;
            else if (equal_ci_cstr(unit, "mi") || equal_ci_cstr(unit, "mib"))
                scale = UINT64_C(1) << 20;
            else if (equal_ci_cstr(unit, "gi") || equal_ci_cstr(unit, "gib"))
                scale = UINT64_C(1) << 30;
            else if (equal_ci_cstr(unit, "ti") || equal_ci_cstr(unit, "tib"))
                scale = UINT64_C(1) << 40;
            else if (equal_ci_cstr(unit, "pi") || equal_ci_cstr(unit, "pib"))
                scale = UINT64_C(1) << 50;
            else if (equal_ci_cstr(unit, "ei") || equal_ci_cstr(unit, "eib"))
                scale = UINT64_C(1) << 60;
            else
                return -GB_EINVAL;
        } else {
            return -GB_EINVAL;
        }
    } else if (!compare(unit, GB_BYTES_LITERAL("ns")))
        scale = 1;
    else if (!compare(unit, GB_BYTES_LITERAL("us")))
        scale = 1'000;
    else if (!compare(unit, GB_BYTES_LITERAL("ms")))
        scale = 1'000'000;
    else if (!compare(unit, GB_BYTES_LITERAL("s")))
        scale = 1'000'000'000;
    else if (!compare(unit, GB_BYTES_LITERAL("min")))
        scale = 60'000'000'000;
    else if (!compare(unit, GB_BYTES_LITERAL("h")))
        scale = 3'600'000'000'000;
    else if (!compare(unit, GB_BYTES_LITERAL("d")))
        scale = 86'400'000'000'000;
    else if (allow_case_aliases) {
        if (equal_ci_cstr(unit, "ns"))
            scale = 1;
        else if (equal_ci_cstr(unit, "us"))
            scale = 1'000;
        else if (equal_ci_cstr(unit, "ms"))
            scale = 1'000'000;
        else if (equal_ci_cstr(unit, "s") || equal_ci_cstr(unit, "sec") ||
                 equal_ci_cstr(unit, "secs"))
            scale = 1'000'000'000;
        else if (equal_ci_cstr(unit, "m") || equal_ci_cstr(unit, "min") ||
                 equal_ci_cstr(unit, "mins"))
            scale = 60'000'000'000;
        else if (equal_ci_cstr(unit, "h") || equal_ci_cstr(unit, "hr") ||
                 equal_ci_cstr(unit, "hrs"))
            scale = 3'600'000'000'000;
        else if (equal_ci_cstr(unit, "d") || equal_ci_cstr(unit, "day") ||
                 equal_ci_cstr(unit, "days"))
            scale = 86'400'000'000'000;
        else
            return -GB_EINVAL;
    } else
        return -GB_EINVAL;

    if (ckd_mul(&whole, whole, scale))
        return -GB_ERANGE;
    /* Multiply the fractional decimal from its least significant end. Every
     * discarded digit must be zero; the final carry is the exact scaled value.
     * Every supported scale is <= 2^60, so intermediates below 10*scale fit u64,
     * independently of the number of fractional digits. */
    uint64_t carry = 0;
    while (end > first) {
        uint64_t product = (uint64_t)(p[--end] - '0') * scale + carry;
        if (product % 10)
            return -GB_ERANGE;
        carry = product / 10;
    }
    if (ckd_add(&whole, whole, carry))
        return -GB_ERANGE;
    *out = whole;
    return 0;
}
static int scaled_integer(const struct gb_config *v, uint32_t id, uint64_t *out, bool bytes)
{
    struct gb_config_value value;
    int r = gb_config_get(v, id, &value);
    if (r < 0 || !out)
        return r < 0 ? r : -GB_EINVAL;
    if (value.kind != GB_CONFIG_STRING)
        return gb_config_u64(v, id, out);
    return parse_scaled_decimal(value.text, bytes, false, out);
}
int gb_config_duration_ns(const struct gb_config *v, uint32_t id, uint64_t *out)
{
    return scaled_integer(v, id, out, false);
}
int gb_config_size_bytes(const struct gb_config *v, uint32_t id, uint64_t *out)
{
    return scaled_integer(v, id, out, true);
}
int gb_parse_size_bytes(struct gb_bytes text, bool allow_case_aliases, uint64_t *value)
{
    return parse_scaled_decimal(text, true, allow_case_aliases, value);
}
int gb_parse_duration_ns(struct gb_bytes text, bool allow_case_aliases, uint64_t *value)
{
    return parse_scaled_decimal(text, false, allow_case_aliases, value);
}
int gb_config_encode(uint8_t *output, uint32_t capacity, const struct gb_config_value *nodes,
                     uint32_t count, uint32_t origin_limit, uint32_t *length,
                     struct gb_config_error *error)
{
    if (!output || !nodes || !count || !length)
        return failure(error, -GB_EINVAL, 0, GB_CONFIG_NONE);
    uint64_t size = GB_CONFIG_HEADER + (uint64_t)count * GB_CONFIG_NODE;
    uint32_t keys = 0, text = 0, children = 1, parent = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const struct gb_config_value *v = &nodes[i];
        if (ckd_add(&keys, keys, v->key.length) ||
            (gb_config_textual(v->kind) && ckd_add(&text, text, v->text.length)))
            return failure(error, -GB_EOVERFLOW, 0, i);
    }
    size += (uint64_t)keys + text;
    if (size > capacity)
        return failure(error, -GB_EMSGSIZE, 0, GB_CONFIG_NONE);
    for (uint32_t i = 0; i < count; ++i) {
        const struct gb_config_value *v = &nodes[i];
        uint32_t bad;
        if (!known(v->kind) || v->start > v->end || v->end > origin_limit || (!i && v->key.length))
            return failure(error, -GB_EINVAL, 0, i);
        if (!utf8(v->key, &bad))
            return failure(error, -GB_EILSEQ, bad, i);
        if (i) {
            while (parent < i &&
                   (!gb_config_container(nodes[parent].kind) || !nodes[parent].children.count ||
                    i >= nodes[parent].children.first + nodes[parent].children.count))
                ++parent;
            if (parent == i || (nodes[parent].kind == GB_CONFIG_ARRAY && v->key.length) ||
                (nodes[parent].kind == GB_CONFIG_TABLE && i > nodes[parent].children.first &&
                 compare(nodes[i - 1].key, v->key) >= 0))
                return failure(error, -GB_EINVAL, 0, i);
        }
        if (gb_config_container(v->kind)) {
            if (v->children.first != children || children <= i ||
                v->children.count > count - children)
                return failure(error, -GB_EINVAL, 0, i);
            children += v->children.count;
        } else if (gb_config_textual(v->kind)) {
            if (!utf8(v->text, &bad))
                return failure(error, -GB_EILSEQ, bad, i);
            if (v->kind != GB_CONFIG_STRING && !gb_config_date_valid(v->kind, v->text))
                return failure(error, -GB_EINVAL, 0, i);
        } else if ((v->kind == GB_CONFIG_BOOL && v->bits > 1) ||
                   (v->kind == GB_CONFIG_NULL && v->bits))
            return failure(error, -GB_EINVAL, 0, i);
    }
    if (children != count)
        return failure(error, -GB_EINVAL, 0, GB_CONFIG_NONE);
    gb_config_header_write(output, count, keys, text, origin_limit);
    uint8_t *key_data = output + GB_CONFIG_HEADER + count * GB_CONFIG_NODE;
    uint8_t *text_data = key_data + keys;
    uint32_t key_at = 0, text_at = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const struct gb_config_value *v = &nodes[i];
        gb_config_node_write(output + GB_CONFIG_HEADER + (size_t)i * GB_CONFIG_NODE, v, key_at,
                             text_at);
        if (v->key.length)
            memcpy(key_data + key_at, v->key.data, v->key.length);
        key_at += v->key.length;
        if (gb_config_textual(v->kind)) {
            if (v->text.length)
                memcpy(text_data + text_at, v->text.data, v->text.length);
            text_at += v->text.length;
        }
    }
    *length = (uint32_t)size;
    if (error)
        *error = (struct gb_config_error){.node = GB_CONFIG_NONE};
    return 0;
}
int gb_config_encode_u64(uint8_t *output, uint32_t capacity, struct gb_bytes key, uint64_t value,
                         uint32_t *length)
{
    const struct gb_config_value nodes[] = {{.kind = GB_CONFIG_TABLE, .children = {1, 1}},
                                            {.key = key, .kind = GB_CONFIG_U64, .bits = value}};
    return gb_config_encode(output, capacity, nodes, 2, 0, length, nullptr);
}
