#ifndef GAYBAR_WORKER_WIRE_H
#define GAYBAR_WORKER_WIRE_H

#include <stdint.h>

enum : uint32_t { GB_WORKER_HEADER_BYTES = 32, GB_WORKER_LIMIT_BYTES = 24 };
/* A compiler READY record always includes its four-byte record prefix.
 * Only bootstrap requests for source verification append the input identity. */
enum : uint32_t {
    GB_COMPILER_METADATA_BYTES = 52,
    GB_COMPILER_RECEIPT_BYTES = GB_COMPILER_METADATA_BYTES + 32
};
static inline uint32_t gb_compiler_ready_bytes(bool source_receipt)
{
    return source_receipt ? GB_COMPILER_RECEIPT_BYTES : GB_COMPILER_METADATA_BYTES;
}

enum gb_worker_image : uint8_t {
    GB_WORKER_SOURCE,
    GB_WORKER_AOT,
    GB_WORKER_COMPILER,
    GB_WORKER_RENDERER,
    GB_WORKER_PREPARER,
    GB_WORKER_RESOLVER,
    GB_WORKER_KEYBOARD,
    GB_WORKER_GPU,
    GB_WORKER_GRAPHITE,
    GB_WORKER_CONFIGURATION,
    GB_WORKER_GROUP,
    GB_WORKER_FILE_PREPARER
};
/* Native services with a resource budget in the bootstrap. A file preparer
 * may also inherit its private capture or destination directory on FD 4. */
static inline bool gb_worker_control_only(uint32_t image)
{
    return image == GB_WORKER_PREPARER || image == GB_WORKER_FILE_PREPARER ||
           image == GB_WORKER_RESOLVER || image == GB_WORKER_KEYBOARD || image == GB_WORKER_GPU ||
           image == GB_WORKER_GRAPHITE || image == GB_WORKER_CONFIGURATION;
}
static inline uint32_t gb_worker_extension(uint32_t image)
{
    return image == GB_WORKER_GRAPHITE || image == GB_WORKER_COMPILER ? 32
           : gb_worker_control_only(image)                            ? 8
                                                                      : 24;
}
enum gb_worker_message : uint16_t {
    GB_WORKER_INIT = 1,
    GB_WORKER_READY,
    GB_WORKER_INVOKE,
    GB_WORKER_RESULT,
    GB_WORKER_STOP,
    GB_WORKER_RESOURCE,
    GB_WORKER_GPU_LOSS, /* Intermediate notification on a busy native Graphite invocation. */
    GB_WORKER_ATTACH,
    GB_WORKER_DETACH
};
struct gb_worker_header {
    uint64_t epoch, sequence;
    uint32_t length;
    int32_t status;
    enum gb_worker_message type;
};
/* Native bootstrap budgets. Renderer sends all three; preparation services
 * and resolver services send resource_bytes only. Wasm/compiler roles use the
 * three words for address-space bytes, ICU request bytes and calendar work;
 * the work word's high 32 bits are reserved. No older bootstrap is accepted.
 * Resolver messages cannot transfer descriptors. */
struct gb_native_limits {
    uint64_t resource_bytes, scene_bytes, workspace_bytes, image_bytes;
};

static inline uint32_t gb_get_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static inline uint64_t gb_get_u64(const uint8_t *p)
{
    return (uint64_t)gb_get_u32(p) | (uint64_t)gb_get_u32(p + 4) << 32;
}
static inline void gb_put_u32(uint8_t *p, uint32_t v)
{
    for (unsigned i = 0; i < 4; ++i)
        p[i] = (uint8_t)(v >> (i * 8));
}
static inline void gb_put_u64(uint8_t *p, uint64_t v)
{
    gb_put_u32(p, (uint32_t)v);
    gb_put_u32(p + 4, (uint32_t)(v >> 32));
}

void gb_worker_encode(uint8_t out[GB_WORKER_HEADER_BYTES], const struct gb_worker_header *header);
[[nodiscard]] int gb_worker_decode(const uint8_t in[GB_WORKER_HEADER_BYTES],
                                   struct gb_worker_header *header);
/* Validate the entire record list before any record may have an effect. */
[[nodiscard]] int gb_worker_records(const uint8_t *bytes, uint32_t length, uint32_t *count);

#endif
