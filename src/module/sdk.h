#ifndef GAYBAR_MODULE_SDK_H
#define GAYBAR_MODULE_SDK_H

#include "buffer.h"
#include "protocol/action.h"
#include "protocol/block.h"
#include "protocol/clock.h"
#include "protocol/configuration.h"
#include "protocol/error.h"
#include "protocol/frame.h"
#include "protocol/image.h"
#include "protocol/provider.h"

struct gb_module_call {
    struct gb_provider_header header;
    const struct gb_record_view *records;
};
/* Every call starts with a validated LIMITS control record at records[0].
 * Provider data records start at index 1; raw header/source identities remain
 * intact. Credits are reserved natively through the corresponding reply. */
uint32_t gb_module_request_credits(void);
uint32_t
gb_module_output_available(void); /* Remaining bytes in this reply, excluding native prefix. */
int gb_module_more(void);         /* Ask for another ordinary EVENTS turn after this reply. */
/* Priority EVENTS continuation. False delivers only LIMITS; true also delivers
 * one queued event when necessary to guarantee at least one request credit.
 * Use only for pending local work/publication, not polling external I/O. */
int gb_module_continue(bool request_credit);
/* Coalesces queued service/input events into a STEP call. Its first LIMITS
 * record carries the nonzero native attempt budget. Return actual used
 * attempts (zero on INIT/EVENTS), the next ceiling and earliest monotonic
 * wake. A zero ceiling parks until another event. */
int gb_module_compute(uint32_t used, uint32_t next_ceiling, uint64_t wake_ns);
int gb_module_quiesced(int status);
static inline uint32_t gb_module_step_budget(const struct gb_module_call *call)
{
    return call->header.call == GB_PROVIDER_STEP ? (uint32_t)call->records[0].operation : 0;
}
/* Call records and payloads are borrowed only for the callback. Persistent
 * configuration is the explicit exception exposed below; other retained state
 * must be copied by the module. */
struct gb_module_grant {
    uint64_t capability, source, limit;
    enum gb_capability_kind kind;
};
struct gb_module_hooks {
    int (*init)(const struct gb_module_call *call);
    int (*events)(const struct gb_module_call *call);
    int (*save)(const struct gb_module_call *call);
    int (*restore)(const struct gb_module_call *call);
    int (*shutdown)(const struct gb_module_call *call);
    int (*step)(const struct gb_module_call *call);
    int (*quiesce)(const struct gb_module_call *call);
};
extern const struct gb_module_hooks gb_module_hooks;
struct gb_module_mark {
    uint32_t length, records, requests;
};
struct gb_module_mark gb_module_mark(void);
void gb_module_rollback(struct gb_module_mark mark);

[[nodiscard]] int gb_module_grant(const struct gb_module_call *call, struct gb_bytes name,
                                  enum gb_capability_kind kind, struct gb_module_grant *grant);
[[nodiscard]] int gb_module_record(enum gb_record_kind kind, uint64_t operation,
                                   uint32_t payload_size, uint8_t **payload);
/* Append to the sole STATE record of a SAVE call. The record may move.
 * A SAVE handler returning an error discards the entire partial reply. */
[[nodiscard]] int gb_module_state_append(struct gb_bytes bytes);
[[nodiscard]] int gb_module_snapshot(uint64_t capability, uint64_t operation);
[[nodiscard]] int gb_module_timer(uint64_t capability, uint64_t operation, uint64_t deadline);
[[nodiscard]] int gb_module_clock(uint64_t capability, uint64_t operation, uint64_t source,
                                  uint64_t generation, uint64_t deadline);
struct gb_module_clock_result {
    uint64_t capability, operation, source;
    int status;
    struct gb_clock_observation observation;
    struct gb_bytes timezone, locale;
};
int gb_module_clock_event(const struct gb_record_view *record,
                          struct gb_module_clock_result *result);
int gb_module_frame(uint64_t capability, uint64_t operation, uint64_t source, uint64_t generation,
                    enum gb_frame_update update, const struct gb_frame_target *targets,
                    uint32_t count);
struct gb_module_frame_result {
    uint64_t capability, operation, source;
    int status;
    struct gb_frame_result batch;
};
int gb_module_frame_event(const struct gb_record_view *record,
                          struct gb_module_frame_result *result);
int gb_module_image(uint64_t operation, const struct gb_image_request *request);
int gb_module_block(uint64_t operation, const struct gb_block_request *request);
int gb_module_asset_read(uint64_t capability, uint64_t operation, uint64_t offset, uint32_t length);
struct gb_module_storage_result {
    struct gb_bytes bytes;
    int status;
};
/* Validation failure preserves the output. A validated backend error is an
 * owned terminal outcome with an empty byte span. */
int gb_module_asset_event(const struct gb_record_view *record, const struct gb_module_grant *grant,
                          uint64_t operation, uint64_t offset, uint32_t requested,
                          struct gb_module_storage_result *out);
int gb_module_block_reply(const struct gb_record_view *record, const struct gb_module_grant *grant,
                          uint64_t operation, enum gb_block_command command, uint32_t read_bytes,
                          struct gb_module_storage_result *out);
/* The reserved WRITE body is writable until the next SDK output operation.
 * Fill all bytes or roll back the mark that preceded the reservation. */
int gb_module_block_write_begin(uint64_t capability, uint64_t operation, uint64_t offset,
                                uint32_t length, uint32_t flags, uint8_t **body);
/* Match the exact outstanding request. On successful READ verify read_bytes,
 * on INFO verify the geometry record length. Returned bytes borrow this call. */
int gb_module_block_event(const struct gb_record_view *record, const struct gb_module_grant *grant,
                          uint64_t operation, enum gb_block_command command, uint32_t read_bytes,
                          struct gb_bytes *out);
struct gb_module_image_result {
    uint64_t capability, operation, source;
    int status;
    struct gb_image_result image;
};
int gb_module_image_event(const struct gb_record_view *record,
                          struct gb_module_image_result *result);
[[nodiscard]] int gb_module_cancel(uint64_t capability, uint64_t operation, uint64_t target);
[[nodiscard]] int gb_module_stream_open(uint64_t endpoint, uint64_t operation);
[[nodiscard]] int gb_module_stream_open_peer(uint64_t endpoint, uint64_t peer_control,
                                             uint64_t operation);
[[nodiscard]] int gb_module_stream_read(uint64_t capability, uint64_t operation);
[[nodiscard]] int gb_module_stream_write(uint64_t capability, uint64_t operation,
                                         struct gb_bytes bytes);
[[nodiscard]] int gb_module_stream_close(uint64_t capability, uint64_t operation);
struct gb_module_stream_connection {
    uint64_t control, read, write;
    uint32_t receive_bytes, send_bytes;
};
struct gb_module_stream_result {
    uint64_t capability, operation, source, observed_ns;
    int status;
    enum gb_record_kind kind;
    union {
        struct gb_module_stream_connection connection;
        struct gb_bytes bytes;
        uint64_t transferred;
    };
};
struct gb_module_cancel_result {
    uint64_t capability, operation, target;
    int status; /* Zero acknowledges intent; the target's own result follows. */
};
int gb_module_stream_event(const struct gb_record_view *record,
                           struct gb_module_stream_result *result);
int gb_module_cancel_event(const struct gb_record_view *record,
                           struct gb_module_cancel_result *result);
[[nodiscard]] int gb_module_action_event(const struct gb_record_view *record,
                                         struct gb_action *action);
[[nodiscard]] int gb_module_action_result(uint64_t operation,
                                          const struct gb_action_result *result);
[[nodiscard]] int gb_module_error(uint64_t operation, int error, uint32_t source_offset);
int gb_module_model_part(uint32_t total, uint32_t offset, struct gb_bytes part);
int gb_module_model_publish(struct gb_bytes name, uint32_t offset, uint32_t length);
[[nodiscard]] int gb_module_model(struct gb_bytes name, uint32_t model_size, uint8_t **model);
/* Validated SDK-owned configuration, stable across event/save/restore input
 * growth. Available to init and subsequent callbacks until successful shutdown.
 * Modules may borrow its strings for that lifetime; it carries no authority. */
const struct gb_config *gb_module_configuration(void);
uint64_t gb_module_monotonic(void);

#endif
