#include "sdk.h"

#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>

#if defined(__wasm__)
#define EXPORT(name) __attribute__((export_name(name)))
__attribute__((import_module("bar"), import_name("emit"))) extern int32_t
gb_import_emit(const void *bytes, uint32_t length);
__attribute__((import_module("bar"), import_name("monotonic_ns"))) extern uint64_t
gb_import_clock(void);
#else
#define EXPORT(name)
extern int32_t gb_import_emit(const void *bytes, uint32_t length);
extern uint64_t gb_import_clock(void);
#endif

static struct gb_buffer input = {.limit = UINT32_MAX}, output = {.limit = UINT32_MAX};
static struct gb_record_view *records;
static uint32_t records_capacity, emitted;
static uint32_t request_credits, emitted_requests;
static uint64_t instance_epoch, last_sequence;
static enum { NEW, RUNNING, STOPPED } phase;
static bool events_started;
static bool quiescing;
static struct gb_provider_header current;
static struct gb_config configuration;

const struct gb_config *gb_module_configuration(void)
{
    return configuration.image.data ? &configuration : nullptr;
}
static void clear_configuration(void)
{
    free((void *)configuration.image.data);
    configuration = (struct gb_config){};
}

uint64_t gb_module_monotonic(void)
{
    return gb_import_clock();
}
struct gb_module_mark gb_module_mark(void)
{
    return (struct gb_module_mark){output.length, emitted, emitted_requests};
}
void gb_module_rollback(struct gb_module_mark mark)
{
    output.length = mark.length;
    emitted = mark.records;
    emitted_requests = mark.requests;
}
uint32_t gb_module_request_credits(void)
{
    return request_credits - emitted_requests;
}
uint32_t gb_module_output_available(void)
{
    return output.limit - output.length;
}
int gb_module_more(void)
{
    uint8_t *unused;
    return gb_module_record(GB_COMMAND_MORE, 0, 0, &unused);
}
int gb_module_continue(bool request_credit)
{
    uint8_t *payload;
    int r = gb_module_record(GB_COMMAND_CONTINUE, 0, 4, &payload);
    if (!r)
        gb_put_u32(payload, request_credit ? 1u : 0u);
    return r;
}

int gb_module_quiesced(int status)
{
    if (!quiescing || status > 0)
        return -GB_EINVAL;
    uint8_t *p;
    int r = gb_module_record(GB_COMMAND_QUIESCED, 0, 4, &p);
    if (!r)
        gb_put_u32(p, (uint32_t)status);
    return r;
}
static int finish_quiesce(const struct gb_module_call *call)
{
    (void)call;
    return gb_module_quiesced(0);
}
int gb_module_compute(uint32_t used, uint32_t next_ceiling, uint64_t wake_ns)
{
    if ((!next_ceiling && wake_ns) || wake_ns == UINT64_MAX ||
        (current.call == GB_PROVIDER_STEP ? used > records[0].operation : used != 0))
        return -GB_EINVAL;
    uint8_t *p;
    int r = gb_module_record(GB_COMMAND_COMPUTE, 0, 16, &p);
    if (!r) {
        gb_put_u32(p, used);
        gb_put_u32(p + 4, next_ceiling);
        gb_put_u64(p + 8, wake_ns);
    }
    return r;
}
int gb_module_record(enum gb_record_kind kind, uint64_t operation, uint32_t payload_size,
                     uint8_t **payload)
{
    if (!payload)
        return -GB_EINVAL;
    if (current.call == GB_PROVIDER_SAVE && kind != GB_COMMAND_STATE && kind != GB_COMMAND_ERROR)
        return -GB_EPERM;
    if (current.call == GB_PROVIDER_SHUTDOWN)
        return -GB_EPERM;
    bool request = gb_request_capability(kind) || kind == GB_COMMAND_CANCEL;
    if (request && emitted_requests == request_credits)
        return -GB_EAGAIN;
    uint32_t size, total;
    if (ckd_add(&size, payload_size, GB_RECORD_HEADER) || ckd_add(&total, output.length, size))
        return -GB_EOVERFLOW;
    int result = gb_buffer_reserve(&output, total);
    if (result < 0)
        return result;
    uint8_t *p = output.data + output.length;
    gb_put_u32(p, size);
    p[4] = (uint8_t)kind;
    p[5] = (uint8_t)(kind >> 8);
    p[6] = p[7] = 0;
    gb_put_u64(p + 8, operation);
    *payload = p + GB_RECORD_HEADER;
    output.length = total;
    ++emitted;
    emitted_requests += request;
    return 0;
}
int gb_module_state_append(struct gb_bytes bytes)
{
    if (current.call != GB_PROVIDER_SAVE || emitted != 1 ||
        gb_get_u32(output.data + GB_PROVIDER_HEADER + 4) != GB_COMMAND_STATE)
        return -GB_EINVAL;
    int r = gb_buffer_append(&output, bytes.data, bytes.length);
    if (!r)
        gb_put_u32(output.data + GB_PROVIDER_HEADER, output.length - GB_PROVIDER_HEADER);
    return r;
}
int gb_module_snapshot(uint64_t capability, uint64_t operation)
{
    uint8_t *p;
    int result = gb_module_record(GB_COMMAND_SNAPSHOT, operation, 8, &p);
    if (!result)
        gb_put_u64(p, capability);
    return result;
}
int gb_module_asset_read(uint64_t capability, uint64_t operation, uint64_t offset, uint32_t length)
{
    if (!capability || !operation || !length)
        return -GB_EINVAL;
    uint8_t *p;
    int r = gb_module_record(GB_COMMAND_ASSET_READ, operation, 20, &p);
    if (!r) {
        gb_put_u64(p, capability);
        gb_put_u64(p + 8, offset);
        gb_put_u32(p + 16, length);
    }
    return r;
}
static int storage_reply(const struct gb_record_view *record, const struct gb_module_grant *grant,
                         uint64_t operation, enum gb_capability_kind kind,
                         struct gb_module_storage_result *out)
{
    if (!record || !grant || !operation || grant->kind != kind)
        return -GB_EINVAL;
    if (record->operation != operation)
        return -GB_ESTALE;
    if (record->kind != gb_capability_event(kind) || !record->payload.data ||
        record->payload.length < 32)
        return -GB_EPROTO;
    const uint8_t *p = record->payload.data;
    if (gb_get_u64(p) != grant->capability || gb_get_u64(p + 8) != grant->source)
        return -GB_ESTALE;
    int status = (int32_t)gb_get_u32(p + 24);
    uint32_t n = gb_get_u32(p + 28);
    if (status > 0 || n != record->payload.length - 32 || (status && n))
        return -GB_EPROTO;
    *out = (struct gb_module_storage_result){{p + 32, n}, status};
    return 0;
}
int gb_module_asset_event(const struct gb_record_view *record, const struct gb_module_grant *grant,
                          uint64_t operation, uint64_t offset, uint32_t requested,
                          struct gb_module_storage_result *out)
{
    if (!out || !requested)
        return -GB_EINVAL;
    struct gb_module_storage_result reply;
    int r = storage_reply(record, grant, operation, GB_CAP_ASSET, &reply);
    if (r)
        return r;
    uint32_t n = reply.bytes.length;
    if (!reply.status && (offset > grant->limit || n > grant->limit - offset || n > requested ||
                          (!n && offset < grant->limit)))
        return -GB_EPROTO;
    *out = reply;
    return 0;
}
static int block_record(uint64_t operation, const struct gb_block_request *request, uint32_t bytes,
                        uint8_t **body)
{
    uint8_t *p;
    int r = gb_module_record(GB_COMMAND_BLOCK, operation, bytes, &p);
    if (!r) {
        gb_block_request_header(p, request);
        *body = p + GB_BLOCK_HEADER;
    }
    return r;
}
int gb_module_block_write_begin(uint64_t capability, uint64_t operation, uint64_t offset,
                                uint32_t length, uint32_t flags, uint8_t **body)
{
    if (!capability || !operation || !body || !length || flags & ~(uint32_t)GB_BLOCK_FUA)
        return -GB_EINVAL;
    uint32_t size;
    if (ckd_add(&size, length, GB_BLOCK_HEADER))
        return -GB_EOVERFLOW;
    const struct gb_block_request request = {capability, offset, length, GB_BLOCK_WRITE, flags, {}};
    return block_record(operation, &request, size, body);
}
int gb_module_block(uint64_t operation, const struct gb_block_request *request)
{
    if (!operation)
        return -GB_EINVAL;
    uint32_t bytes;
    int r = gb_block_request_size(request, &bytes);
    if (r)
        return r;
    uint8_t *p;
    r = block_record(operation, request, bytes, &p);
    if (!r && request->bytes.length)
        memcpy(p, request->bytes.data, request->bytes.length);
    return r;
}
int gb_module_block_reply(const struct gb_record_view *record, const struct gb_module_grant *grant,
                          uint64_t operation, enum gb_block_command command, uint32_t read_bytes,
                          struct gb_module_storage_result *out)
{
    if (!out || command < GB_BLOCK_READ || command > GB_BLOCK_INFO ||
        (command == GB_BLOCK_READ ? !read_bytes : read_bytes != 0))
        return -GB_EINVAL;
    struct gb_module_storage_result reply;
    int r = storage_reply(record, grant, operation, GB_CAP_BLOCK, &reply);
    if (r)
        return r;
    if (!reply.status &&
        (reply.bytes.length != (command == GB_BLOCK_INFO ? GB_BLOCK_INFO_BYTES : read_bytes) ||
         (command == GB_BLOCK_READ && read_bytes > grant->limit)))
        return -GB_EPROTO;
    *out = reply;
    return 0;
}
int gb_module_block_event(const struct gb_record_view *record, const struct gb_module_grant *grant,
                          uint64_t operation, enum gb_block_command command, uint32_t read_bytes,
                          struct gb_bytes *out)
{
    if (!out)
        return -GB_EINVAL;
    struct gb_module_storage_result reply;
    int r = gb_module_block_reply(record, grant, operation, command, read_bytes, &reply);
    if (r || reply.status)
        return r ? r : reply.status;
    *out = reply.bytes;
    return 0;
}
int gb_module_image(uint64_t operation, const struct gb_image_request *request)
{
    if (!operation)
        return -GB_EINVAL;
    uint32_t bytes;
    int r = gb_image_request_size(request, &bytes);
    if (r)
        return r;
    uint8_t *p;
    r = gb_module_record(GB_COMMAND_IMAGE, operation, bytes, &p);
    if (r)
        return r;
    gb_image_request_header(p, request);
    if (request->bytes.length)
        memcpy(p + GB_IMAGE_REQUEST_HEADER, request->bytes.data, request->bytes.length);
    return 0;
}
int gb_module_image_event(const struct gb_record_view *record, struct gb_module_image_result *out)
{
    if (!record || !out || record->kind != GB_EVENT_IMAGE || !record->operation ||
        record->payload.length < 32)
        return -GB_EPROTO;
    const uint8_t *p = record->payload.data;
    uint32_t length = gb_get_u32(p + 28);
    int status = (int32_t)gb_get_u32(p + 24);
    if (status > 0 || length != record->payload.length - 32 || !gb_get_u64(p))
        return -GB_EPROTO;
    struct gb_module_image_result result = {.capability = gb_get_u64(p),
                                            .source = gb_get_u64(p + 8),
                                            .operation = record->operation,
                                            .status = status};
    if (length) {
        if (!result.source ||
            gb_image_result_read(&result.image, (struct gb_bytes){p + 32, length}))
            return -GB_EPROTO;
        if (result.image.catalog_pressure && status != -GB_ENOSPC && status != -GB_EMFILE &&
            status != -GB_ENOMEM)
            return -GB_EPROTO;
        if (!status &&
            (!result.image.resource || result.image.error_offset || result.image.representation))
            return -GB_EPROTO;
    } else if (!status)
        return -GB_EPROTO;
    *out = result;
    return 0;
}
int gb_module_timer(uint64_t capability, uint64_t operation, uint64_t deadline)
{
    uint8_t *p;
    int result = gb_module_record(GB_COMMAND_TIMER, operation, 16, &p);
    if (!result) {
        gb_put_u64(p, capability);
        gb_put_u64(p + 8, deadline);
    }
    return result;
}
int gb_module_cancel(uint64_t capability, uint64_t operation, uint64_t target)
{
    if (!capability || !operation || !target)
        return -GB_EINVAL;
    uint8_t *p;
    int r = gb_module_record(GB_COMMAND_CANCEL, operation, 16, &p);
    if (!r) {
        gb_put_u64(p, capability);
        gb_put_u64(p + 8, target);
    }
    return r;
}
int gb_module_clock(uint64_t capability, uint64_t operation, uint64_t source, uint64_t generation,
                    uint64_t deadline)
{
    if (!capability || !operation || !source)
        return -GB_EINVAL;
    if (deadline != UINT64_MAX && deadline > INT64_MAX)
        return -GB_ERANGE;
    uint8_t *p;
    int r = gb_module_record(GB_COMMAND_CLOCK, operation, 32, &p);
    if (!r) {
        gb_put_u64(p, capability);
        gb_put_u64(p + 8, source);
        gb_put_u64(p + 16, generation);
        gb_put_u64(p + 24, deadline);
    }
    return r;
}
int gb_module_clock_event(const struct gb_record_view *record, struct gb_module_clock_result *out)
{
    if (!record || !out || record->kind != GB_EVENT_CLOCK || !record->operation ||
        record->payload.length < 32 || !gb_get_u64(record->payload.data))
        return -GB_EPROTO;
    const uint8_t *p = record->payload.data;
    struct gb_module_clock_result result = {.capability = gb_get_u64(p),
                                            .operation = record->operation,
                                            .source = gb_get_u64(p + 8),
                                            .status = (int32_t)gb_get_u32(p + 24)};
    uint32_t bytes = gb_get_u32(p + 28);
    if (result.status > 0 || bytes != record->payload.length - 32 || (result.status && bytes))
        return -GB_EPROTO;
    if (!result.status) {
        if (bytes < GB_CLOCK_OBSERVATION_BYTES)
            return -GB_EPROTO;
        int r = gb_clock_observation_read(&result.observation,
                                          (struct gb_bytes){p + 32, GB_CLOCK_OBSERVATION_BYTES});
        if (r || !result.source || gb_get_u64(p + 16) != result.observation.monotonic_after)
            return -GB_EPROTO;
        if (bytes > GB_CLOCK_OBSERVATION_BYTES) {
            enum : uint32_t { META_HDR = 4, TZ_MAX = 128, LOC_MAX = 60 };
            if (bytes < GB_CLOCK_OBSERVATION_BYTES + META_HDR ||
                bytes > GB_CLOCK_OBSERVATION_BYTES + META_HDR + TZ_MAX + LOC_MAX)
                return -GB_EPROTO;
            const uint8_t *meta = p + 32 + GB_CLOCK_OBSERVATION_BYTES;
            uint32_t tz_len = (uint32_t)meta[0] | ((uint32_t)meta[1] << 8);
            uint32_t loc_len = (uint32_t)meta[2] | ((uint32_t)meta[3] << 8);
            if (tz_len > TZ_MAX || loc_len > LOC_MAX ||
                GB_CLOCK_OBSERVATION_BYTES + META_HDR + tz_len + loc_len != bytes)
                return -GB_EPROTO;
            const uint8_t *text = meta + META_HDR;
            if ((tz_len && memchr(text, 0, tz_len)) ||
                (loc_len && memchr(text + tz_len, 0, loc_len)))
                return -GB_EPROTO;
            result.timezone = (struct gb_bytes){tz_len ? text : nullptr, tz_len};
            result.locale = (struct gb_bytes){loc_len ? text + tz_len : nullptr, loc_len};
        }
    }
    *out = result;
    return 0;
}
int gb_module_frame(uint64_t capability, uint64_t operation, uint64_t source, uint64_t generation,
                    enum gb_frame_update update, const struct gb_frame_target *targets,
                    uint32_t count)
{
    if (!capability || !operation || !source || update > GB_FRAME_PATCH || (count && !targets))
        return -GB_EINVAL;
    uint64_t bytes = GB_FRAME_REQUEST_HEADER + (uint64_t)count * GB_FRAME_TARGET_BYTES;
    if (bytes > UINT32_MAX)
        return -GB_EOVERFLOW;
    for (uint32_t i = 0; i < count; ++i)
        if (targets[i].table == UINT32_MAX ||
            (targets[i].deadline != UINT64_MAX && targets[i].deadline != GB_FRAME_DROP &&
             targets[i].deadline > INT64_MAX))
            return -GB_ERANGE;
    uint8_t *p;
    int r = gb_module_record(GB_COMMAND_FRAME, operation, (uint32_t)bytes, &p);
    if (r)
        return r;
    gb_put_u64(p, capability);
    gb_put_u64(p + 8, source);
    gb_put_u64(p + 16, generation);
    gb_put_u32(p + 24, count);
    gb_put_u32(p + 28, update);
    for (uint32_t i = 0; i < count; ++i)
        gb_frame_target_write(p + GB_FRAME_REQUEST_HEADER + (size_t)i * GB_FRAME_TARGET_BYTES,
                              &targets[i]);
    return 0;
}
int gb_module_frame_event(const struct gb_record_view *record, struct gb_module_frame_result *out)
{
    if (!record || !out || record->kind != GB_EVENT_FRAME || !record->operation ||
        record->payload.length < 32 || !gb_get_u64(record->payload.data))
        return -GB_EPROTO;
    const uint8_t *p = record->payload.data;
    struct gb_module_frame_result result = {.capability = gb_get_u64(p),
                                            .operation = record->operation,
                                            .source = gb_get_u64(p + 8),
                                            .status = (int32_t)gb_get_u32(p + 24)};
    uint32_t bytes = gb_get_u32(p + 28);
    if (result.status > 0 || bytes != record->payload.length - 32 || (result.status && bytes))
        return -GB_EPROTO;
    if (!result.status) {
        int r = gb_frame_result_read(&result.batch, (struct gb_bytes){p + 32, bytes});
        if (r || !result.source || gb_get_u64(p + 16) != result.batch.observation.monotonic_after)
            return -GB_EPROTO;
    }
    *out = result;
    return 0;
}
static int stream_request(enum gb_record_kind kind, uint64_t capability, uint64_t operation)
{
    if (!capability || !operation)
        return -GB_EINVAL;
    uint8_t *p;
    int r = gb_module_record(kind, operation, 8, &p);
    if (!r)
        gb_put_u64(p, capability);
    return r;
}
int gb_module_stream_open(uint64_t capability, uint64_t operation)
{
    return gb_module_stream_open_peer(capability, 0, operation);
}
int gb_module_stream_open_peer(uint64_t capability, uint64_t peer, uint64_t operation)
{
    if (!capability || !operation)
        return -GB_EINVAL;
    uint8_t *p;
    int r = gb_module_record(GB_COMMAND_STREAM_OPEN, operation, 16, &p);
    if (!r) {
        gb_put_u64(p, capability);
        gb_put_u64(p + 8, peer);
    }
    return r;
}
int gb_module_stream_read(uint64_t capability, uint64_t operation)
{
    return stream_request(GB_COMMAND_STREAM_READ, capability, operation);
}
int gb_module_stream_close(uint64_t capability, uint64_t operation)
{
    return stream_request(GB_COMMAND_STREAM_CLOSE, capability, operation);
}
int gb_module_stream_write(uint64_t capability, uint64_t operation, struct gb_bytes bytes)
{
    if (!capability || !operation || (bytes.length && !bytes.data))
        return -GB_EINVAL;
    uint32_t size;
    if (ckd_add(&size, bytes.length, 8))
        return -GB_EOVERFLOW;
    bool alias = bytes.length && output.data && (uintptr_t)bytes.data >= (uintptr_t)output.data &&
                 (uintptr_t)bytes.data - (uintptr_t)output.data < output.capacity;
    uint32_t offset = alias ? (uint32_t)((uintptr_t)bytes.data - (uintptr_t)output.data) : 0;
    if (alias && (offset > output.length || bytes.length > output.length - offset))
        return -GB_EINVAL;
    uint8_t *p;
    int r = gb_module_record(GB_COMMAND_STREAM_WRITE, operation, size, &p);
    if (!r) {
        gb_put_u64(p, capability);
        if (bytes.length)
            memmove(p + 8, alias ? output.data + offset : bytes.data, bytes.length);
    }
    return r;
}
int gb_module_stream_event(const struct gb_record_view *record, struct gb_module_stream_result *out)
{
    if (!record || !out)
        return -GB_EINVAL;
    if (!record->operation || record->kind < GB_EVENT_STREAM_OPEN ||
        record->kind > GB_EVENT_STREAM_CLOSE || record->payload.length < 32 ||
        !record->payload.data)
        return -GB_EPROTO;
    const uint8_t *p = record->payload.data;
    uint32_t length = gb_get_u32(p + 28);
    int32_t status = (int32_t)gb_get_u32(p + 24);
    if (length != record->payload.length - 32 || status > 0 ||
        (!status && (!gb_get_u64(p) || !gb_get_u64(p + 8))))
        return -GB_EPROTO;
    struct gb_module_stream_result result = {.capability = gb_get_u64(p),
                                             .operation = record->operation,
                                             .source = gb_get_u64(p + 8),
                                             .observed_ns = gb_get_u64(p + 16),
                                             .status = status,
                                             .kind = record->kind};
    if (record->kind == GB_EVENT_STREAM_OPEN) {
        if (length != (status ? 0u : 32u))
            return -GB_EPROTO;
        if (!status) {
            result.connection = (struct gb_module_stream_connection){
                gb_get_u64(p + 32), gb_get_u64(p + 40), gb_get_u64(p + 48), gb_get_u32(p + 56),
                gb_get_u32(p + 60)};
            const struct gb_module_stream_connection *c = &result.connection;
            if (!c->control || !c->read || !c->write || !c->receive_bytes || !c->send_bytes ||
                c->control == c->read || c->control == c->write || c->read == c->write)
                return -GB_EPROTO;
        }
    } else if (record->kind == GB_EVENT_STREAM_READ)
        result.bytes = (struct gb_bytes){p + 32, length};
    else if (record->kind == GB_EVENT_STREAM_WRITE) {
        if (length != 8 || gb_get_u64(p + 32) > UINT32_MAX)
            return -GB_EPROTO;
        result.transferred = gb_get_u64(p + 32);
    } else if (length)
        return -GB_EPROTO;
    *out = result;
    return 0;
}
int gb_module_cancel_event(const struct gb_record_view *record, struct gb_module_cancel_result *out)
{
    if (!record || !out)
        return -GB_EINVAL;
    if (!record->operation || record->kind != GB_EVENT_CANCEL || record->payload.length != 20 ||
        !record->payload.data)
        return -GB_EPROTO;
    const uint8_t *p = record->payload.data;
    int32_t status = (int32_t)gb_get_u32(p + 16);
    if (status > 0 || (!status && (!gb_get_u64(p) || !gb_get_u64(p + 8))))
        return -GB_EPROTO;
    *out = (struct gb_module_cancel_result){gb_get_u64(p), record->operation, gb_get_u64(p + 8),
                                            status};
    return 0;
}
int gb_module_error(uint64_t operation, int error, uint32_t source_offset)
{
    uint8_t *p;
    int result = gb_module_record(GB_COMMAND_ERROR, operation, 8, &p);
    if (!result) {
        gb_put_u32(p, (uint32_t)error);
        gb_put_u32(p + 4, source_offset);
    }
    return result;
}
int gb_module_model_part(uint32_t total, uint32_t offset, struct gb_bytes part)
{
    if (offset > total || !part.length || !part.data || part.length > total - offset ||
        part.length > UINT32_MAX - 8)
        return -GB_EINVAL;
    uint8_t *p;
    int r = gb_module_record(GB_COMMAND_MODEL_PART, 0, part.length + 8, &p);
    if (!r) {
        gb_put_u32(p, total);
        gb_put_u32(p + 4, offset);
        memcpy(p + 8, part.data, part.length);
    }
    return r;
}
int gb_module_model_publish(struct gb_bytes name, uint32_t offset, uint32_t length)
{
    if (!name.length || !name.data || name.length > UINT32_MAX - 12 || !length)
        return -GB_EINVAL;
    uint8_t *p;
    int r = gb_module_record(GB_COMMAND_MODEL_PUBLISH, 0, name.length + 12, &p);
    if (!r) {
        gb_put_u32(p, name.length);
        memcpy(p + 4, name.data, name.length);
        gb_put_u32(p + 4 + name.length, offset);
        gb_put_u32(p + 8 + name.length, length);
    }
    return r;
}
int gb_module_model(struct gb_bytes name, uint32_t model_size, uint8_t **model)
{
    uint32_t payload_size;
    if (!name.length || !name.data || !model || ckd_add(&payload_size, name.length, 4) ||
        ckd_add(&payload_size, payload_size, model_size))
        return -GB_EINVAL;
    uint8_t *p;
    int result = gb_module_record(GB_COMMAND_MODEL, 0, payload_size, &p);
    if (!result) {
        gb_put_u32(p, name.length);
        memcpy(p + 4, name.data, name.length);
        *model = p + 4 + name.length;
    }
    return result;
}
int gb_module_action_event(const struct gb_record_view *record, struct gb_action *action)
{
    if (!record || record->kind != GB_EVENT_ACTION || !record->operation)
        return -GB_EPROTO;
    return gb_action_open(action, record->payload);
}
int gb_module_action_result(uint64_t operation, const struct gb_action_result *result)
{
    if (!operation || !gb_action_result_valid(result))
        return -GB_EINVAL;
    uint8_t *p;
    int r = gb_module_record(GB_COMMAND_ACTION_RESULT, operation, GB_ACTION_RESULT_BYTES, &p);
    if (!r)
        gb_action_result_write(p, result);
    return r;
}
int gb_module_grant(const struct gb_module_call *call, struct gb_bytes name,
                    enum gb_capability_kind kind, struct gb_module_grant *grant)
{
    bool found = false;
    for (uint32_t i = 0; i < call->header.records; ++i) {
        const struct gb_record_view *record = &call->records[i];
        if (record->kind != GB_EVENT_GRANT)
            continue;
        const uint8_t *p = record->payload.data;
        if (record->payload.length < 32 || gb_get_u32(p + 20) != record->payload.length - 32)
            return -GB_EPROTO;
        if (name.length != gb_get_u32(p + 20) || memcmp(name.data, p + 32, name.length))
            continue;
        if (found || gb_get_u32(p + 16) != (uint32_t)kind || !gb_get_u64(p))
            return -GB_EPROTO;
        *grant =
            (struct gb_module_grant){gb_get_u64(p), gb_get_u64(p + 8), gb_get_u64(p + 24), kind};
        found = true;
    }
    return found ? 0 : -GB_EPERM;
}
static int capture_configuration(const struct gb_module_call *call)
{
    bool found = false;
    struct gb_bytes config = {};
    for (uint32_t i = 0; i < call->header.records; ++i) {
        if (call->records[i].kind != GB_EVENT_CONFIG)
            continue;
        if (found)
            return -GB_EPROTO;
        config = call->records[i].payload;
        found = true;
    }
    if (!found)
        return -GB_ENOENT;
    struct gb_config prepared;
    int result = gb_config_open(&prepared, config, nullptr);
    if (result < 0)
        return result;
    uint8_t *copy = malloc(config.length);
    if (!copy)
        return -GB_ENOMEM;
    memcpy(copy, config.data, config.length);
    clear_configuration();
    configuration = prepared;
    configuration.image.data = copy;
    return 0;
}

EXPORT("bar_abi_version") uint32_t bar_abi_version(void);
EXPORT("bar_reserve") uint32_t bar_reserve(uint32_t length);
EXPORT("bar_handle") int32_t bar_handle(uint32_t address, uint32_t length);
uint32_t bar_abi_version(void)
{
    return GB_PROVIDER_ABI;
}
uint32_t bar_reserve(uint32_t length)
{
    return gb_buffer_reserve(&input, length ? length : 1) < 0 ? 0 : (uint32_t)(uintptr_t)input.data;
}
int32_t bar_handle(uint32_t address, uint32_t length)
{
    if ((uintptr_t)input.data != address || length > input.capacity)
        return -GB_EPROTO;
    struct gb_provider_header header;
    int result = gb_provider_header_read(input.data, length, &header);
    if (result < 0 || (header.call & GB_PROVIDER_REPLY))
        return -GB_EPROTO;
    if (phase == NEW) {
        if (header.call != GB_PROVIDER_INIT || header.sequence != 1)
            return -GB_EPROTO;
    } else if (phase == STOPPED || header.call == GB_PROVIDER_INIT ||
               header.epoch != instance_epoch || last_sequence == UINT64_MAX ||
               header.sequence != last_sequence + 1)
        return -GB_ESTALE;
    if (header.call == GB_PROVIDER_RESTORE && events_started)
        return -GB_EPERM;
    if (header.records > records_capacity) {
        size_t bytes;
        if (ckd_mul(&bytes, header.records, sizeof(*records)))
            return -GB_EOVERFLOW;
        void *grown = realloc(records, bytes);
        if (!grown)
            return -GB_ENOMEM;
        records = grown;
        records_capacity = header.records;
    }
    result = gb_provider_records_read(input.data, length, records, records_capacity, &header);
    if (result < 0)
        return result;
    struct gb_module_call call = {header, records};
    if (!header.records || records[0].kind != GB_EVENT_LIMITS ||
        (header.call == GB_PROVIDER_STEP
             ? !records[0].operation || records[0].operation > UINT32_MAX
             : records[0].operation != 0) ||
        records[0].payload.length != GB_PROVIDER_LIMITS_BYTES)
        return -GB_EPROTO;
    for (uint32_t i = 1; i < header.records; ++i)
        if (records[i].kind == GB_EVENT_LIMITS)
            return -GB_EPROTO;
    uint32_t input_limit = gb_get_u32(records[0].payload.data),
             maximum = gb_get_u32(records[0].payload.data + 4);
    if (maximum < GB_PROVIDER_HEADER + GB_RECORD_HEADER + 8 + 4 || length > input_limit)
        return -GB_EMSGSIZE;
    if (phase == NEW) {
        input.limit = input_limit;
        output.limit = maximum - 4;
    } else if (input.limit != input_limit || output.limit != maximum - 4)
        return -GB_EPROTO;
    request_credits = gb_get_u32(records[0].payload.data + 8);
    if ((header.call == GB_PROVIDER_SAVE || header.call == GB_PROVIDER_SHUTDOWN) && request_credits)
        return -GB_EPROTO;
    result = gb_buffer_reserve(&output, GB_PROVIDER_HEADER);
    if (result < 0)
        return result;
    output.length = GB_PROVIDER_HEADER;
    emitted = emitted_requests = 0;
    current = header;
    if (header.call == GB_PROVIDER_INIT) {
        result = capture_configuration(&call);
        if (result < 0)
            return result;
    }
    int (*handler)(const struct gb_module_call *) = nullptr;
    switch (header.call) {
    case GB_PROVIDER_INIT:
        handler = gb_module_hooks.init;
        break;
    case GB_PROVIDER_EVENTS:
        handler = gb_module_hooks.events;
        break;
    case GB_PROVIDER_SAVE:
        handler = gb_module_hooks.save;
        break;
    case GB_PROVIDER_RESTORE:
        handler = gb_module_hooks.restore;
        break;
    case GB_PROVIDER_SHUTDOWN:
        handler = gb_module_hooks.shutdown;
        break;
    case GB_PROVIDER_STEP:
        handler = gb_module_hooks.step;
        break;
    case GB_PROVIDER_QUIESCE:
        if (quiescing)
            return -GB_EPROTO;
        quiescing = true;
        handler = gb_module_hooks.quiesce ? gb_module_hooks.quiesce : finish_quiesce;
        break;
    default:
        return -GB_EPROTO;
    }
    result = handler ? handler(&call) : -GB_ENOTSUP;
    if (result < 0 && (header.call == GB_PROVIDER_SAVE || header.call == GB_PROVIDER_RESTORE)) {
        output.length = GB_PROVIDER_HEADER;
        emitted = emitted_requests = 0;
        result = gb_module_error(0, result, 0);
    }
    if (result) {
        if (header.call == GB_PROVIDER_INIT)
            clear_configuration();
        return result;
    }
    struct gb_provider_header reply = header;
    reply.call = (enum gb_provider_call)(header.call | GB_PROVIDER_REPLY);
    reply.length = output.length;
    reply.records = emitted;
    gb_provider_header_write(output.data, &reply);
    result = gb_import_emit(output.data, output.length);
    if (result) {
        if (header.call == GB_PROVIDER_INIT)
            clear_configuration();
        return result;
    }
    instance_epoch = header.epoch;
    last_sequence = header.sequence;
    if (header.call == GB_PROVIDER_EVENTS || header.call == GB_PROVIDER_STEP ||
        header.call == GB_PROVIDER_QUIESCE)
        events_started = true;
    phase = header.call == GB_PROVIDER_SHUTDOWN ? STOPPED : RUNNING;
    if (phase == STOPPED)
        clear_configuration();
    if (header.call == GB_PROVIDER_INIT) {
        /* Configuration owns its exact copy. The large initialization packet
         * and its grants are no longer live after the callback and emission;
         * ordinary event traffic must not retain that high-water capacity. */
        uint32_t limit = input.limit;
        gb_buffer_free(&input);
        input.limit = limit;
        free(records);
        records = nullptr;
        records_capacity = 0;
    }
    return 0;
}
