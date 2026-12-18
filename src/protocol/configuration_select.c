#include "configuration_private.h"
#include "error.h"
#include <stdckdint.h>

int gb_config_select(const struct gb_config *source, uint32_t root, struct gb_config_selection *out)
{
    if (!source || !out || !source->image.data || root >= source->count)
        return -GB_EINVAL;
    struct gb_config_selection selected = {.source = *source, .root = root};
    uint32_t first = root, count = 1;
    while (count) {
        uint32_t next = 0, next_count = 0;
        for (uint32_t i = first; i < first + count; ++i) {
            struct gb_config_value v;
            int r = gb_config_get(source, i, &v);
            if (r < 0)
                return r;
            if (ckd_add(&selected.count, selected.count, 1) ||
                (i != root && ckd_add(&selected.key_bytes, selected.key_bytes, v.key.length)) ||
                (gb_config_textual(v.kind) &&
                 ckd_add(&selected.text_bytes, selected.text_bytes, v.text.length)))
                return -GB_EOVERFLOW;
            if (v.end > selected.origin_limit)
                selected.origin_limit = v.end;
            if (gb_config_container(v.kind) && v.children.count) {
                if (!next_count)
                    next = v.children.first;
                next_count += v.children.count;
            }
        }
        first = next;
        count = next_count;
    }
    uint64_t length = GB_CONFIG_HEADER + (uint64_t)selected.count * GB_CONFIG_NODE +
                      selected.key_bytes + selected.text_bytes;
    if (length > UINT32_MAX)
        return -GB_EOVERFLOW;
    selected.length = (uint32_t)length;
    *out = selected;
    return 0;
}
int gb_config_write_selection(const struct gb_config_selection *s, uint8_t *output,
                              uint32_t capacity)
{
    if (!s || !output || !s->source.image.data || !s->count)
        return -GB_EINVAL;
    if (s->length > capacity)
        return -GB_EMSGSIZE;
    uintptr_t dst = (uintptr_t)output, src = (uintptr_t)s->source.image.data;
    if (dst <= src ? src - dst < s->length : dst - src < s->source.image.length)
        return -GB_EINVAL;
    uintptr_t metadata = (uintptr_t)s;
    if (dst <= metadata ? metadata - dst < s->length : dst - metadata < sizeof(*s))
        return -GB_EINVAL;
    gb_config_header_write(output, s->count, s->key_bytes, s->text_bytes, s->origin_limit);
    uint8_t *keys = output + GB_CONFIG_HEADER + (size_t)s->count * GB_CONFIG_NODE,
            *text = keys + s->key_bytes;
    uint32_t key_at = 0, text_at = 0, children = 1, written = 0, first = s->root, count = 1;
    while (count) {
        uint32_t next = 0, next_count = 0;
        for (uint32_t i = first; i < first + count; ++i) {
            struct gb_config_value v;
            int r = gb_config_get(&s->source, i, &v);
            if (r < 0)
                return r;
            if (i == s->root)
                v.key = (struct gb_bytes){};
            if (gb_config_container(v.kind)) {
                if (v.children.count) {
                    if (!next_count)
                        next = v.children.first;
                    next_count += v.children.count;
                }
                v.children.first = children;
                children += v.children.count;
            }
            gb_config_node_write(output + GB_CONFIG_HEADER + (size_t)written++ * GB_CONFIG_NODE, &v,
                                 key_at, text_at);
            if (v.key.length)
                memcpy(keys + key_at, v.key.data, v.key.length);
            key_at += v.key.length;
            if (gb_config_textual(v.kind)) {
                if (v.text.length)
                    memcpy(text + text_at, v.text.data, v.text.length);
                text_at += v.text.length;
            }
        }
        first = next;
        count = next_count;
    }
    return 0;
}
