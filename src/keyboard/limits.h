#ifndef GAYBAR_KEYBOARD_LIMITS_H
#define GAYBAR_KEYBOARD_LIMITS_H
#include "protocol/key.h"
enum { GB_KEY_TURN = 64 };
struct gb_keyboard_limits {
    size_t
        metadata_bytes; /* All live devices, queue capacities and parent transport reservations. */
    uint64_t address_bytes, total_address_bytes, timeout_ns;
    uint32_t output_bytes, batch_keys;
};
static inline struct gb_keyboard_limits gb_keyboard_default_limits(void)
{
    return (struct gb_keyboard_limits){4u << 20,   128u << 20, UINT64_C(4) << 30,
                                       5000000000, 65536,      GB_KEY_TURN};
}
static inline bool gb_keyboard_limits_valid(const struct gb_keyboard_limits *p)
{
    return p && p->metadata_bytes && p->address_bytes &&
           p->address_bytes <= p->total_address_bytes && p->timeout_ns &&
           p->timeout_ns < UINT64_MAX && p->output_bytes > 4 + GB_KEY_REPLY + GB_KEY_RESULT &&
           p->batch_keys && p->batch_keys <= GB_KEY_TURN;
}
#endif
