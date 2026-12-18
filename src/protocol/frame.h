#ifndef GAYBAR_PROTOCOL_FRAME_H
#define GAYBAR_PROTOCOL_FRAME_H
#include "clock.h"

enum : uint32_t {
    GB_FRAME_REQUEST_HEADER = 32,
    GB_FRAME_TARGET_BYTES = 24,
    GB_FRAME_RESULT_HEADER = GB_CLOCK_OBSERVATION_BYTES + 8,
    GB_FRAME_RESULT_BYTES = 24
};
enum gb_frame_update : uint32_t { GB_FRAME_REPLACE, GB_FRAME_PATCH };
static constexpr uint64_t GB_FRAME_DROP = UINT64_MAX - 1;
struct gb_frame_target {
    uint32_t table, tag;
    uint64_t cookie, deadline;
};
struct gb_frame_result_entry {
    uint32_t table, tag;
    uint64_t cookie;
    int status;
};
struct gb_frame_request {
    uint64_t capability, source, generation;
    uint32_t count;
    enum gb_frame_update update;
};
struct gb_frame_result {
    struct gb_clock_observation observation;
    struct gb_bytes entries;
    uint32_t count;
};
static inline int gb_frame_request_read(struct gb_frame_request *out, struct gb_bytes bytes)
{
    if (!out || !bytes.data || bytes.length < GB_FRAME_REQUEST_HEADER ||
        gb_get_u32(bytes.data + 28) > GB_FRAME_PATCH)
        return -GB_EPROTO;
    uint32_t count = gb_get_u32(bytes.data + 24);
    if ((uint64_t)count * GB_FRAME_TARGET_BYTES != bytes.length - GB_FRAME_REQUEST_HEADER)
        return -GB_EPROTO;
    *out = (struct gb_frame_request){gb_get_u64(bytes.data), gb_get_u64(bytes.data + 8),
                                     gb_get_u64(bytes.data + 16), count,
                                     (enum gb_frame_update)gb_get_u32(bytes.data + 28)};
    return 0;
}
static inline int gb_frame_target_read(struct gb_frame_target *out,
                                       const uint8_t bytes[GB_FRAME_TARGET_BYTES])
{
    if (!out || !bytes)
        return -GB_EINVAL;
    struct gb_frame_target value = {gb_get_u32(bytes), gb_get_u32(bytes + 4), gb_get_u64(bytes + 8),
                                    gb_get_u64(bytes + 16)};
    if (value.table == UINT32_MAX ||
        (value.deadline != UINT64_MAX && value.deadline != GB_FRAME_DROP &&
         value.deadline > INT64_MAX))
        return -GB_ERANGE;
    *out = value;
    return 0;
}
static inline void gb_frame_target_write(uint8_t bytes[GB_FRAME_TARGET_BYTES],
                                         const struct gb_frame_target *value)
{
    gb_put_u32(bytes, value->table);
    gb_put_u32(bytes + 4, value->tag);
    gb_put_u64(bytes + 8, value->cookie);
    gb_put_u64(bytes + 16, value->deadline);
}
static inline void gb_frame_result_entry_write(uint8_t bytes[GB_FRAME_RESULT_BYTES],
                                               const struct gb_frame_result_entry *value)
{
    gb_put_u32(bytes, value->table);
    gb_put_u32(bytes + 4, value->tag);
    gb_put_u64(bytes + 8, value->cookie);
    gb_put_u32(bytes + 16, (uint32_t)value->status);
    gb_put_u32(bytes + 20, 0);
}
static inline int gb_frame_result_entry(const struct gb_frame_result *result, uint32_t index,
                                        struct gb_frame_result_entry *out)
{
    if (!result || !out || index >= result->count)
        return -GB_EINVAL;
    const uint8_t *p = result->entries.data + (size_t)index * GB_FRAME_RESULT_BYTES;
    struct gb_frame_result_entry value = {gb_get_u32(p), gb_get_u32(p + 4), gb_get_u64(p + 8),
                                          (int32_t)gb_get_u32(p + 16)};
    if (value.table == UINT32_MAX || value.status > 0 || gb_get_u32(p + 20))
        return -GB_EPROTO;
    *out = value;
    return 0;
}
static inline int gb_frame_result_read(struct gb_frame_result *out, struct gb_bytes bytes)
{
    if (!out || !bytes.data || bytes.length < GB_FRAME_RESULT_HEADER ||
        gb_get_u32(bytes.data + GB_CLOCK_OBSERVATION_BYTES + 4))
        return -GB_EPROTO;
    struct gb_frame_result value = {
        .count = gb_get_u32(bytes.data + GB_CLOCK_OBSERVATION_BYTES),
        .entries = {bytes.data + GB_FRAME_RESULT_HEADER, bytes.length - GB_FRAME_RESULT_HEADER}};
    if (!value.count || (uint64_t)value.count * GB_FRAME_RESULT_BYTES != value.entries.length)
        return -GB_EPROTO;
    int r = gb_clock_observation_read(&value.observation,
                                      (struct gb_bytes){bytes.data, GB_CLOCK_OBSERVATION_BYTES});
    if (r)
        return r;
    for (uint32_t i = 0; i < value.count; ++i) {
        struct gb_frame_result_entry entry;
        if ((r = gb_frame_result_entry(&value, i, &entry)))
            return r;
    }
    *out = value;
    return 0;
}
#endif
