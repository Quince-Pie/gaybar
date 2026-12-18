#ifndef GAYBAR_PROTOCOL_KEY_H
#define GAYBAR_PROTOCOL_KEY_H
#include "value.h"
#include "worker/wire.h"

enum gb_key_command : uint32_t { GB_KEY_MAP = 1, GB_KEY_BATCH, GB_KEY_NEXT };
enum : uint32_t {
    GB_KEY_SHIFT = 1,
    GB_KEY_CTRL = 2,
    GB_KEY_ALT = 4,
    GB_KEY_SUPER = 8,
    GB_KEY_CAPS = 16,
    GB_KEY_NUM = 32,
    GB_KEY_REPEATABLE = 1,
    GB_KEY_COMPOSING = 2,
    GB_KEY_RELEASE = 0,
    GB_KEY_PRESS = 1,
    GB_KEY_REPEAT = 2,
    GB_KEY_HEADER = 16,
    GB_KEY_INPUT = 32,
    GB_KEY_REPLY = 24,
    GB_KEY_RESULT = 28
};
struct gb_key_input {
    uint64_t focus;
    uint32_t code, state, depressed, latched, locked, group;
};
struct gb_key_result {
    uint32_t keysym, modifiers, consumed, base, flags;
    int status;
    struct gb_bytes text;
};
static inline void gb_key_header_write(uint8_t *p, enum gb_key_command cmd, uint32_t count,
                                       uint64_t map)
{
    gb_put_u32(p, cmd);
    gb_put_u32(p + 4, count);
    gb_put_u64(p + 8, map);
}
static inline void gb_key_input_write(uint8_t *p, const struct gb_key_input *e)
{
    gb_put_u64(p, e->focus);
    gb_put_u32(p + 8, e->code);
    gb_put_u32(p + 12, e->state);
    gb_put_u32(p + 16, e->depressed);
    gb_put_u32(p + 20, e->latched);
    gb_put_u32(p + 24, e->locked);
    gb_put_u32(p + 28, e->group);
}
static inline struct gb_key_input gb_key_input_read(const uint8_t *p)
{
    return (struct gb_key_input){gb_get_u64(p),      gb_get_u32(p + 8),  gb_get_u32(p + 12),
                                 gb_get_u32(p + 16), gb_get_u32(p + 20), gb_get_u32(p + 24),
                                 gb_get_u32(p + 28)};
}
void gb_key_result_write(uint8_t *header, const struct gb_key_result *result);
int gb_key_result_read(struct gb_bytes bytes, struct gb_key_result *out);
#endif
