#ifndef GAYBAR_PROTOCOL_CONFIGURATION_PRIVATE_H
#define GAYBAR_PROTOCOL_CONFIGURATION_PRIVATE_H
#include "configuration.h"
#include "worker/wire.h"
#include <string.h>

bool gb_config_date_valid(enum gb_config_kind kind, struct gb_bytes bytes);
static inline bool gb_config_container(enum gb_config_kind kind)
{
    return kind == GB_CONFIG_TABLE || kind == GB_CONFIG_ARRAY;
}
static inline bool gb_config_textual(enum gb_config_kind kind)
{
    return kind == GB_CONFIG_STRING ||
           (kind >= GB_CONFIG_DATE && kind <= GB_CONFIG_OFFSET_DATETIME);
}
/* Private output of an already validated producer; not an admission API. */
static inline void gb_config_header_write(uint8_t *out, uint32_t count, uint32_t keys,
                                          uint32_t text, uint32_t origin_limit)
{
    gb_put_u32(out, GB_CONFIG_MAGIC);
    gb_put_u32(out + 4, GB_CONFIG_VERSION);
    gb_put_u32(out + 8, GB_CONFIG_HEADER + count * GB_CONFIG_NODE + keys + text);
    gb_put_u32(out + 12, count);
    gb_put_u32(out + 16, keys);
    gb_put_u32(out + 20, text);
    gb_put_u32(out + 24, origin_limit);
    gb_put_u32(out + 28, 0);
}
static inline void gb_config_node_write(uint8_t *out, const struct gb_config_value *value,
                                        uint32_t key_offset, uint32_t text_offset)
{
    if (gb_config_container(value->kind)) {
        gb_put_u32(out, value->children.first);
        gb_put_u32(out + 4, value->children.count);
    } else if (gb_config_textual(value->kind)) {
        gb_put_u32(out, text_offset);
        gb_put_u32(out + 4, value->text.length);
    } else
        gb_put_u64(out, value->bits);
    gb_put_u32(out + 8, key_offset);
    gb_put_u32(out + 12, value->start);
    gb_put_u32(out + 16, value->end);
    gb_put_u32(out + 20, value->kind);
}
#endif
