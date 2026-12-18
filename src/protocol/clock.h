#ifndef GAYBAR_PROTOCOL_CLOCK_H
#define GAYBAR_PROTOCOL_CLOCK_H
#include "error.h"
#include "value.h"
#include "worker/wire.h"

enum : uint32_t { GB_CLOCK_DEADLINE = 1, GB_CLOCK_CHANGED = 2, GB_CLOCK_OBSERVATION_BYTES = 48 };
/* Realtime and boottime reads occur between the two monotonic observations.
 * This is a bracket, not an atomic cross-clock timestamp. Generation counts
 * observed invalidations; several physical clock changes can coalesce. */
struct gb_clock_observation {
    uint64_t realtime, monotonic_before, boottime, monotonic_after, generation;
    uint32_t changes;
};
static inline void gb_clock_observation_write(uint8_t bytes[GB_CLOCK_OBSERVATION_BYTES],
                                              const struct gb_clock_observation *value)
{
    gb_put_u64(bytes, value->realtime);
    gb_put_u64(bytes + 8, value->monotonic_before);
    gb_put_u64(bytes + 16, value->boottime);
    gb_put_u64(bytes + 24, value->monotonic_after);
    gb_put_u64(bytes + 32, value->generation);
    gb_put_u32(bytes + 40, value->changes);
    gb_put_u32(bytes + 44, 0);
}
static inline int gb_clock_observation_read(struct gb_clock_observation *out, struct gb_bytes bytes)
{
    if (!out || !bytes.data || bytes.length != GB_CLOCK_OBSERVATION_BYTES)
        return -GB_EPROTO;
    struct gb_clock_observation value = {.realtime = gb_get_u64(bytes.data),
                                         .monotonic_before = gb_get_u64(bytes.data + 8),
                                         .boottime = gb_get_u64(bytes.data + 16),
                                         .monotonic_after = gb_get_u64(bytes.data + 24),
                                         .generation = gb_get_u64(bytes.data + 32),
                                         .changes = gb_get_u32(bytes.data + 40)};
    if (!value.generation || value.monotonic_before > value.monotonic_after ||
        (value.changes & ~(GB_CLOCK_DEADLINE | GB_CLOCK_CHANGED)) || gb_get_u32(bytes.data + 44))
        return -GB_EPROTO;
    *out = value;
    return 0;
}
#endif
