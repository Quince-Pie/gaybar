#ifndef GAYBAR_PROTOCOL_PROVIDER_H
#define GAYBAR_PROTOCOL_PROVIDER_H

#include "abi.h"
#include "value.h"
#include "worker/wire.h"

enum : uint32_t {
    GB_PROVIDER_MAGIC = 0x31504247,
    GB_PROVIDER_HEADER = 32,
    GB_RECORD_HEADER = 16,
    GB_PROVIDER_LIMITS_BYTES = 12,
    GB_PROVIDER_LIMITS_RECORD = GB_RECORD_HEADER + GB_PROVIDER_LIMITS_BYTES
};
static inline bool gb_provider_restore_fits(uint32_t state_bytes, uint32_t input_limit)
{
    return (uint64_t)GB_PROVIDER_HEADER + GB_PROVIDER_LIMITS_RECORD + GB_RECORD_HEADER +
               state_bytes <=
           input_limit;
}
enum : uint32_t { GB_COMPUTE_REPORT_RECORD = GB_RECORD_HEADER + 16 };
enum gb_provider_call : uint16_t {
    GB_PROVIDER_INIT = 1,
    GB_PROVIDER_EVENTS,
    GB_PROVIDER_SAVE,
    GB_PROVIDER_RESTORE,
    GB_PROVIDER_SHUTDOWN,
    GB_PROVIDER_STEP,
    GB_PROVIDER_QUIESCE,
    GB_PROVIDER_REPLY = 0x8000
};
enum gb_record_kind : uint16_t {
    GB_EVENT_GRANT = 1,
    GB_EVENT_SNAPSHOT,
    GB_EVENT_TIMER,
    GB_EVENT_CONFIG,
    GB_EVENT_LIMITS,
    GB_EVENT_STREAM_OPEN,
    GB_EVENT_STREAM_READ,
    GB_EVENT_STREAM_WRITE,
    GB_EVENT_STREAM_CLOSE,
    GB_EVENT_CANCEL,
    GB_EVENT_ACTION,
    GB_EVENT_CLOCK,
    GB_EVENT_FRAME,
    GB_EVENT_IMAGE,
    GB_EVENT_BLOCK,
    GB_EVENT_ASSET,
    GB_COMMAND_SNAPSHOT = 256,
    GB_COMMAND_TIMER,
    GB_COMMAND_CANCEL,
    GB_COMMAND_MODEL,
    GB_COMMAND_ERROR,
    GB_COMMAND_STATE,
    GB_COMMAND_STREAM_OPEN,
    GB_COMMAND_STREAM_READ,
    GB_COMMAND_STREAM_WRITE,
    GB_COMMAND_STREAM_CLOSE,
    GB_COMMAND_MORE,
    GB_COMMAND_ACTION_RESULT,
    GB_COMMAND_CONTINUE,
    GB_COMMAND_CLOCK,
    GB_COMMAND_FRAME,
    GB_COMMAND_IMAGE,
    GB_COMMAND_BLOCK,
    GB_COMMAND_COMPUTE,
    GB_COMMAND_ASSET_READ,
    GB_COMMAND_QUIESCED,
    /* One private, sequential model stream per provider. PART contains u32
     * total, u32 offset and nonempty bytes; offset zero starts/replaces it.
     * PUBLISH contains u32 name length, name, u32 offset and u32 size.
     * Multiple named ranges join that same reply's atomic publication. */
    GB_COMMAND_MODEL_PART,
    GB_COMMAND_MODEL_PUBLISH
};
enum gb_capability_kind : uint8_t {
    GB_CAP_SNAPSHOT = 1,
    GB_CAP_TIMER,
    GB_CAP_CLOCK,
    GB_CAP_ENDPOINT,
    GB_CAP_STREAM_READ,
    GB_CAP_STREAM_WRITE,
    GB_CAP_STREAM_CLOSE,
    GB_CAP_FRAME,
    GB_CAP_IMAGE,
    GB_CAP_BLOCK,
    GB_CAP_ASSET
};
static inline bool gb_capability_storage(enum gb_capability_kind kind)
{
    return kind == GB_CAP_BLOCK || kind == GB_CAP_ASSET;
}
static inline bool gb_capability_network(enum gb_capability_kind kind)
{
    return kind >= GB_CAP_ENDPOINT && kind <= GB_CAP_STREAM_CLOSE;
}
static inline enum gb_record_kind gb_capability_event(enum gb_capability_kind kind)
{
    switch (kind) {
    case GB_CAP_SNAPSHOT:
        return GB_EVENT_SNAPSHOT;
    case GB_CAP_TIMER:
        return GB_EVENT_TIMER;
    case GB_CAP_CLOCK:
        return GB_EVENT_CLOCK;
    case GB_CAP_FRAME:
        return GB_EVENT_FRAME;
    case GB_CAP_IMAGE:
        return GB_EVENT_IMAGE;
    case GB_CAP_BLOCK:
        return GB_EVENT_BLOCK;
    case GB_CAP_ASSET:
        return GB_EVENT_ASSET;
    case GB_CAP_ENDPOINT:
        return GB_EVENT_STREAM_OPEN;
    case GB_CAP_STREAM_READ:
        return GB_EVENT_STREAM_READ;
    case GB_CAP_STREAM_WRITE:
        return GB_EVENT_STREAM_WRITE;
    case GB_CAP_STREAM_CLOSE:
        return GB_EVENT_STREAM_CLOSE;
    }
    return 0;
}
static inline enum gb_capability_kind gb_request_capability(enum gb_record_kind kind)
{
    switch (kind) {
    case GB_COMMAND_SNAPSHOT:
        return GB_CAP_SNAPSHOT;
    case GB_COMMAND_TIMER:
        return GB_CAP_TIMER;
    case GB_COMMAND_CLOCK:
        return GB_CAP_CLOCK;
    case GB_COMMAND_FRAME:
        return GB_CAP_FRAME;
    case GB_COMMAND_IMAGE:
        return GB_CAP_IMAGE;
    case GB_COMMAND_BLOCK:
        return GB_CAP_BLOCK;
    case GB_COMMAND_ASSET_READ:
        return GB_CAP_ASSET;
    case GB_COMMAND_STREAM_OPEN:
        return GB_CAP_ENDPOINT;
    case GB_COMMAND_STREAM_READ:
        return GB_CAP_STREAM_READ;
    case GB_COMMAND_STREAM_WRITE:
        return GB_CAP_STREAM_WRITE;
    case GB_COMMAND_STREAM_CLOSE:
        return GB_CAP_STREAM_CLOSE;
    default:
        return 0;
    }
}

/* Every record: byte_length u32 (includes its header), kind u16, flags u16=0,
 * operation u64. Payloads are described in docs/provider-abi.md. The enclosing
 * header carries total bytes, record count, instance epoch and call sequence. */
struct gb_provider_header {
    enum gb_provider_call call;
    uint32_t length, records;
    uint64_t epoch, sequence;
};
struct gb_record_view {
    enum gb_record_kind kind;
    uint64_t operation;
    struct gb_bytes payload;
    uint32_t source_offset;
};

[[nodiscard]] int gb_provider_header_read(const void *bytes, uint32_t length,
                                          struct gb_provider_header *header);
void gb_provider_header_write(uint8_t *bytes, const struct gb_provider_header *header);
/* One checked record at an already established frame offset. Does not establish
 * a complete batch; consumers may act only after their framing pass finishes. */
[[nodiscard]] int gb_provider_record_read(const void *bytes, uint32_t length, uint32_t position,
                                          struct gb_record_view *record);
/* Complete framing validation happens before any record can cause an effect. */
[[nodiscard]] int gb_provider_records_read(const void *bytes, uint32_t length,
                                           struct gb_record_view *records, uint32_t capacity,
                                           struct gb_provider_header *header);

#endif
