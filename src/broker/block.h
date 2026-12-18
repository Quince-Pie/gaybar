#ifndef GAYBAR_BROKER_BLOCK_H
#define GAYBAR_BROKER_BLOCK_H
#include "protocol/block.h"

/* One allocation per disk. The write-copy cursor becomes the completed-I/O
 * cursor after submission. INFO and READ reuse the same result storage. */
struct gb_block_storage {
    uint64_t capacity;
    union {
        uint64_t offset;
        /* A queued successor cannot issue an operation until this fires. */
        const struct gb_service_drain_watch *predecessor_drained;
    };
    uint32_t chunk, length, cursor;
    uint8_t command;
    bool writable, fua;
    alignas(max_align_t) uint8_t data[];
};
static_assert(offsetof(struct gb_block_storage, data) == sizeof(struct gb_block_storage));
static inline uint32_t gb_block_result_limit(uint32_t chunk)
{
    return chunk < GB_BLOCK_INFO_BYTES ? GB_BLOCK_INFO_BYTES : chunk;
}
static inline uint64_t gb_block_storage_bytes(uint32_t chunk)
{
    return sizeof(struct gb_block_storage) + (uint64_t)gb_block_result_limit(chunk);
}
#endif
