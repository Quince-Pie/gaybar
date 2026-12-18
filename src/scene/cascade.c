#include "cascade.h"
#include <errno.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>

enum : uint32_t {
    SOURCE_MASK = 0x0fffffff,
    CACHE_MISSING = 0x10000000,
    CACHE_CYCLE = 0x20000000,
    CACHE_INVALID = 0x30000000,
    CACHE_ACTIVE = 0x40000000,
    CACHE_STATE = 0xf0000000,
    CACHE_EMPTY = UINT32_MAX
};
static_assert((UINT32_MAX - GB_CONFIG_HEADER) / GB_CONFIG_NODE < SOURCE_MASK);

struct entry {
    struct gb_bytes name;
    uint32_t source, order;
};
struct gb_style_cascade {
    struct gb_declarations *declarations;
    struct entry *properties, *tokens;
    size_t references, allocation, property_capacity, token_capacity;
    uint32_t property_count, token_count, layers;
};
static int fail(struct gb_style_error *error, int code, uint32_t use, uint32_t value)
{
    if (error)
        *error = (struct gb_style_error){code, use, value};
    return code;
}
static bool equal(struct gb_bytes name, const char *text)
{
    size_t length = strlen(text);
    return name.length == length && (!length || !memcmp(name.data, text, length));
}
static int name_order(struct gb_bytes a, struct gb_bytes b)
{
    uint32_t n = a.length < b.length ? a.length : b.length;
    int order = n ? memcmp(a.data, b.data, n) : 0;
    return order ? order : (a.length > b.length) - (a.length < b.length);
}
static int order(const struct entry *a, const struct entry *b)
{
    int c = name_order(a->name, b->name);
    return c ? c : (a->order > b->order) - (a->order < b->order);
}
static void swap(struct entry *a, struct entry *b)
{
    struct entry t = *a;
    *a = *b;
    *b = t;
}
static void sift(struct entry *entries, size_t count, size_t root)
{
    while (root < count / 2) {
        size_t child = root * 2 + 1;
        if (child + 1 < count && order(&entries[child], &entries[child + 1]) < 0)
            ++child;
        if (order(&entries[root], &entries[child]) >= 0)
            break;
        swap(&entries[root], &entries[child]);
        root = child;
    }
}
static void sort(struct entry *entries, size_t count)
{
    for (size_t i = count / 2; i; --i)
        sift(entries, count, i - 1);
    for (size_t i = count; i > 1; --i) {
        swap(&entries[0], &entries[i - 1]);
        sift(entries, i - 1, 0);
    }
}
static int normalize(struct entry *entries, size_t count, uint32_t *result,
                     struct gb_style_error *error)
{
    sort(entries, count);
    size_t out = 0;
    for (size_t i = 0; i < count;) {
        size_t end = i + 1;
        while (end < count && !name_order(entries[i].name, entries[end].name)) {
            if (entries[end - 1].order == entries[end].order)
                return fail(error, -EEXIST, entries[end - 1].source, entries[end].source);
            ++end;
        }
        if (out == UINT32_MAX)
            return fail(error, -EOVERFLOW, GB_SCHEMA_NONE, GB_SCHEMA_NONE);
        struct entry winner = entries[end - 1];
        entries[out++] = winner;
        i = end;
    }
    *result = (uint32_t)out;
    return 0;
}
void gb_style_cascade_acquire(struct gb_style_cascade *c)
{
    if (c) {
        if (c->references == SIZE_MAX)
            abort();
        ++c->references;
    }
}
void gb_style_cascade_release(struct gb_style_cascade *c)
{
    if (!c || --c->references)
        return;
    gb_declarations_destroy(&c->declarations);
    free_sized(c->properties, c->property_capacity * sizeof(*c->properties) +
                                  (size_t)c->layers * sizeof(uint32_t));
    free_sized(c->tokens, c->token_capacity * sizeof(*c->tokens));
    free_sized(c, sizeof(*c));
}
size_t gb_style_cascade_allocation(const struct gb_style_cascade *c)
{
    return c ? c->allocation : 0;
}
uint32_t gb_style_cascade_count(const struct gb_style_cascade *c)
{
    return c ? c->property_count : 0;
}
const struct gb_config *gb_style_cascade_input(const struct gb_style_cascade *c)
{
    return c ? gb_declarations_input(c->declarations) : nullptr;
}
struct gb_declarations *gb_style_cascade_declarations(const struct gb_style_cascade *c)
{
    return c ? c->declarations : nullptr;
}
uint32_t gb_style_cascade_tokens(const struct gb_style_cascade *c)
{
    return c ? c->token_count : 0;
}
int gb_style_cascade_token(const struct gb_style_cascade *c, uint32_t ordinal,
                           struct gb_bytes *name, uint32_t *source)
{
    if (!c || ordinal >= c->token_count || !name || !source)
        return -EINVAL;
    *name = c->tokens[ordinal].name;
    *source = c->tokens[ordinal].source;
    return 0;
}
int gb_style_cascade_create(struct gb_style_cascade **out, struct gb_declarations *d,
                            const struct gb_style_layer *layers, uint32_t count, size_t budget,
                            struct gb_style_error *error)
{
    if (!out)
        return -EINVAL;
    *out = nullptr;
    if (error)
        *error = (struct gb_style_error){};
    if (!d || (count && !layers))
        return fail(error, -EINVAL, GB_SCHEMA_NONE, GB_SCHEMA_NONE);
    if (count > UINT32_MAX / 2)
        return fail(error, -EOVERFLOW, GB_SCHEMA_NONE, GB_SCHEMA_NONE);
    const struct gb_config *input = gb_declarations_input(d);
    const struct gb_decl_runtime *rt = gb_declarations_runtime(d);
    uint32_t theme_table = rt ? rt->theme : GB_SCHEMA_NONE;
    size_t properties = 0, tokens = 0;
    for (uint32_t i = 0; i < count; ++i) {
        if (layers[i].table == GB_SCHEMA_NONE)
            continue;
        bool is_theme = theme_table != GB_SCHEMA_NONE && layers[i].table == theme_table;
        struct gb_config_value table;
        if (gb_config_get(input, layers[i].table, &table) || table.kind != GB_CONFIG_TABLE)
            return fail(error, -EINVAL, layers[i].table, layers[i].table);
        for (uint32_t j = 0; j < table.children.count; ++j) {
            uint32_t id = table.children.first + j;
            struct gb_config_value v;
            if (gb_config_get(input, id, &v) || !v.key.length ||
                memchr(v.key.data, 0, v.key.length))
                return fail(error, -EINVAL, id, id);
            size_t add = 0;
            if (equal(v.key, "tokens")) {
                if (v.kind != GB_CONFIG_TABLE)
                    return fail(error, -EINVAL, id, id);
                add = v.children.count;
            } else if (equal(v.key, "accent")) {
                add = 1;
            } else {
                if (is_theme && (equal(v.key, "foreground") || equal(v.key, "background")))
                    add = 1;
                if (!layers[i].tokens_only && ckd_add(&properties, properties, 1))
                    return fail(error, -EOVERFLOW, id, id);
            }
            if (ckd_add(&tokens, tokens, add))
                return fail(error, -EOVERFLOW, id, id);
        }
    }
    size_t total, bytes, layer_bytes = properties ? (size_t)count * sizeof(uint32_t) : 0;
    if (ckd_add(&total, properties, tokens) || ckd_mul(&bytes, total, sizeof(struct entry)) ||
        ckd_add(&bytes, bytes, sizeof(struct gb_style_cascade)) ||
        ckd_add(&bytes, bytes, layer_bytes))
        return fail(error, -EOVERFLOW, GB_SCHEMA_NONE, GB_SCHEMA_NONE);
    if (bytes > budget)
        return fail(error, -ENOSPC, GB_SCHEMA_NONE, GB_SCHEMA_NONE);
    struct gb_style_cascade *c = calloc(1, sizeof(*c));
    if (!c)
        return fail(error, -ENOMEM, GB_SCHEMA_NONE, GB_SCHEMA_NONE);
    *c = (struct gb_style_cascade){.declarations = d,
                                   .references = 1,
                                   .allocation = bytes,
                                   .property_capacity = properties,
                                   .token_capacity = tokens,
                                   .layers = properties ? count : 0};
    gb_declarations_acquire(d);
    c->properties =
        properties ? malloc(properties * sizeof(*c->properties) + layer_bytes) : nullptr;
    c->tokens = tokens ? malloc(tokens * sizeof(*c->tokens)) : nullptr;
    if ((properties && !c->properties) || (tokens && !c->tokens)) {
        gb_style_cascade_release(c);
        return fail(error, -ENOMEM, GB_SCHEMA_NONE, GB_SCHEMA_NONE);
    }
    uint32_t *tables = (void *)(c->properties ? c->properties + properties : nullptr);
    for (uint32_t i = 0; i < c->layers; ++i)
        tables[i] = layers[i].table;
    size_t p = 0, t = 0;
    for (uint32_t i = 0; i < count; ++i) {
        if (layers[i].table == GB_SCHEMA_NONE)
            continue;
        bool is_theme = theme_table != GB_SCHEMA_NONE && layers[i].table == theme_table;
        struct gb_config_value table;
        if (gb_config_get(input, layers[i].table, &table))
            abort();
        for (uint32_t j = 0; j < table.children.count; ++j) {
            uint32_t id = table.children.first + j;
            struct gb_config_value v;
            if (gb_config_get(input, id, &v))
                abort();
            if (equal(v.key, "tokens")) {
                for (uint32_t k = 0; k < v.children.count; ++k) {
                    uint32_t child = v.children.first + k;
                    struct gb_config_value token;
                    if (gb_config_get(input, child, &token))
                        abort();
                    if (!token.key.length || memchr(token.key.data, 0, token.key.length)) {
                        gb_style_cascade_release(c);
                        return fail(error, -EINVAL, child, child);
                    }
                    c->tokens[t++] = (struct entry){token.key, child, i * 2 + 1};
                }
            } else if (equal(v.key, "accent")) {
                c->tokens[t++] = (struct entry){v.key, id, i * 2};
            } else {
                if (is_theme && (equal(v.key, "foreground") || equal(v.key, "background")))
                    c->tokens[t++] = (struct entry){v.key, id, i * 2};
                if (!layers[i].tokens_only)
                    c->properties[p++] = (struct entry){v.key, id, i};
            }
        }
    }
    int r = normalize(c->properties, properties, &c->property_count, error);
    if (!r)
        r = normalize(c->tokens, tokens, &c->token_count, error);
    if (r) {
        gb_style_cascade_release(c);
        return r;
    }
    /* Token owning-table ordinals are dead after precedence selection. Their
     * word becomes an untyped resolution cache; source IDs retain provenance. */
    for (uint32_t i = 0; i < c->token_count; ++i)
        c->tokens[i].order = CACHE_EMPTY;
    *out = c;
    return 0;
}
int gb_style_cascade_at(const struct gb_style_cascade *c, uint32_t index, uint32_t *source,
                        uint32_t *table, struct gb_bytes *name)
{
    if (!c || index >= c->property_count || !source || !table || !name)
        return -EINVAL;
    *source = c->properties[index].source;
    const uint32_t *tables = (const void *)(c->properties + c->property_capacity);
    *table = tables[c->properties[index].order];
    *name = c->properties[index].name;
    return 0;
}
int gb_style_cascade_rank(const struct gb_style_cascade *c, uint32_t index, uint32_t *rank)
{
    if (!c || index >= c->property_count || !rank)
        return -EINVAL;
    *rank = c->properties[index].order;
    return 0;
}
static int find_slot(const struct entry *entries, uint32_t count, struct gb_bytes name,
                     uint32_t *slot)
{
    uint32_t low = 0, high = count;
    while (low < high) {
        uint32_t middle = low + (high - low) / 2;
        int order = name_order(entries[middle].name, name);
        if (order < 0)
            low = middle + 1;
        else
            high = middle;
    }
    if (low == count || name_order(entries[low].name, name))
        return -ENOENT;
    *slot = low;
    return 0;
}
static int find(const struct entry *entries, uint32_t count, struct gb_bytes name, uint32_t *source)
{
    uint32_t slot;
    int r = find_slot(entries, count, name, &slot);
    if (!r)
        *source = entries[slot].source;
    return r;
}
int gb_style_cascade_find(const struct gb_style_cascade *c, struct gb_bytes name, uint32_t *source)
{
    if (!c || !source || (name.length && !name.data))
        return -EINVAL;
    return find(c->properties, c->property_count, name, source);
}
int gb_style_cascade_resolve(const struct gb_style_cascade *c, uint32_t source,
                             struct gb_config_value *out, uint32_t *resolved,
                             struct gb_style_error *error)
{
    if (!c || !out || !resolved)
        return fail(error, -EINVAL, source, source);
    uint32_t at = source, previous = SOURCE_MASK;
    struct gb_config_value v;
    int result = 0;
    for (;;) {
        result = gb_config_get(gb_style_cascade_input(c), at, &v);
        if (result)
            break;
        if (v.kind == GB_CONFIG_STRING && v.text.length >= 3 && !memcmp(v.text.data, "$${", 3)) {
            ++v.text.data;
            --v.text.length;
            break;
        }
        if (v.kind != GB_CONFIG_STRING || v.text.length < 2 || memcmp(v.text.data, "${", 2))
            break;
        if (v.text.length < 4 || v.text.data[v.text.length - 1] != '}' ||
            memchr(v.text.data, 0, v.text.length)) {
            result = -EINVAL;
            break;
        }
        uint32_t slot;
        result = find_slot(c->tokens, c->token_count,
                           (struct gb_bytes){v.text.data + 2, v.text.length - 3}, &slot);
        if (result)
            break;
        struct entry *token = &c->tokens[slot];
        uint32_t cached = token->order;
        if (cached == CACHE_EMPTY) {
            token->order = CACHE_ACTIVE | previous;
            previous = slot;
            at = token->source;
        } else if (!(cached & CACHE_STATE)) {
            at = cached;
        } else {
            uint32_t state = cached & CACHE_STATE;
            at = state == CACHE_ACTIVE ? token->source : cached & SOURCE_MASK;
            result = state == CACHE_MISSING ? -ENOENT : state == CACHE_INVALID ? -EINVAL : -ELOOP;
            break;
        }
    }
    uint32_t cached = CACHE_EMPTY;
    if (at <= SOURCE_MASK) {
        if (!result)
            cached = at;
        else if (result == -ENOENT)
            cached = CACHE_MISSING | at;
        else if (result == -ELOOP)
            cached = CACHE_CYCLE | at;
        else if (result == -EINVAL)
            cached = CACHE_INVALID | at;
    }
    /* Active links form a predecessor chain, even when the alias graph cycles:
     * a revisited active entry is never overwritten. Unwind on every outcome. */
    while (previous != SOURCE_MASK) {
        struct entry *token = &c->tokens[previous];
        previous = token->order & SOURCE_MASK;
        token->order = cached;
    }
    if (result)
        return fail(error, result, source, at);
    *out = v;
    *resolved = at;
    if (error)
        *error = (struct gb_style_error){};
    return 0;
}
