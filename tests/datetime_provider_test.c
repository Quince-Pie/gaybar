#include "broker/configured.h"
#include "config/export.h"
#include "config/kdl.h"
#include "config/prepared.h"
#include "helpers/publication_peer.h"
#include "model/model.h"
#include "protocol/clock.h"
#include "protocol/frame.h"
#include "protocol/provider.h"
#include "reactor/dispatch.h"
#include "support.h"
#include "system/address_space.h"
#include "system/epoch.h"
#include "worker/supervisor.h"

#include <dirent.h>
#include <fcntl.h>
#include <inttypes.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/utsname.h>
#include <unistd.h>

static char dt_compiler_bin[PATH_MAX];
static char dt_worker_bin[PATH_MAX];
static char dt_preparer_bin[PATH_MAX];
static char dt_module_path[PATH_MAX];
static int dt_shared_cache_fd = -1;

/* ========================================================================== *
 * 1. Direct WAMR supervisor protocol & scheduling suite (datetime_wasm_test) *
 * ========================================================================== */

enum : uint64_t { DT_SECOND = 1'000'000'000, DT_HOUR = 3600 * DT_SECOND };
enum { DT_TABLES = 128 };

static struct gb_reactor *dt_wasm_reactor;
static struct gb_wasm_limits dt_wasm_limits;

struct dt_wasm_peer {
    struct gb_worker *worker;
    uint64_t epoch, sequence, monotonic, issued[2];
    struct {
        uint64_t operation, generation, deadline;
    } pending[2];
    struct {
        uint64_t operation, target;
    } cancel;
    struct {
        uint64_t issued, pending, generation, cancel_operation, cancel_target;
        struct gb_frame_target targets[DT_TABLES];
        uint32_t count;
        uint32_t replaces, patches, sets[DT_TABLES], drops[DT_TABLES];
    } frame;
    struct {
        char name[32];
        struct gb_model *model;
    } tables[DT_TABLES];
    uint8_t saved[4];
    uint32_t table_count, frame_models, last_models;
    bool more, failed;
};

static struct gb_worker_notice dt_wasm_await(struct gb_worker *worker,
                                             enum gb_worker_notice_kind kind)
{
    uint64_t end = test_now() + 15'000'000'000;
    for (;;) {
        CHECK(!gb_worker_progress(worker) && test_now() < end);
        struct gb_worker_notice notice;
        int r = gb_worker_next(worker, &notice);
        CHECK(r >= 0);
        if (r) {
            if (kind == GB_WORKER_NOTICE_CLOSED && notice.kind == GB_WORKER_NOTICE_FAILED)
                continue;
            CHECK(notice.kind == kind);
            return notice;
        }
        struct gb_io_event events[16];
        size_t count;
        CHECK(!gb_reactor_poll(dt_wasm_reactor, events, 16, end, &count));
        for (size_t i = 0; i < count; ++i)
            CHECK(!gb_event_dispatch(&events[i]));
    }
}

static struct gb_model *dt_wasm_table(struct dt_wasm_peer *p, const char *name)
{
    for (uint32_t i = 0; i < p->table_count; ++i)
        if (!strcmp(p->tables[i].name, name))
            return p->tables[i].model;
    CHECK(false);
    return nullptr;
}

static struct gb_model_value dt_model_field(struct gb_model *model, const char *name)
{
    uint32_t column;
    struct gb_model_value result;
    CHECK(!gb_model_find_column(
              model, (struct gb_bytes){(const uint8_t *)name, (uint32_t)strlen(name)}, &column) &&
          !gb_model_get(model, 0, column, &result));
    return result;
}

static uint64_t dt_model_number(struct gb_model *model, const char *name)
{
    struct gb_model_value field = dt_model_field(model, name);
    CHECK(field.present && field.kind == GB_VALUE_U64);
    return field.integer;
}

static bool dt_model_flag(struct gb_model *model, const char *name)
{
    struct gb_model_value field = dt_model_field(model, name);
    CHECK(field.present && field.kind == GB_VALUE_BOOL);
    return field.boolean;
}

static void dt_model_text_eq(struct gb_model *model, const char *wanted)
{
    struct gb_model_value field = dt_model_field(model, "text");
    CHECK(field.present && field.kind == GB_VALUE_TEXT && field.text.length == strlen(wanted) &&
          (!field.text.length || !memcmp(field.text.data, wanted, field.text.length)));
}

static int dt_wasm_invoke(struct dt_wasm_peer *p, enum gb_provider_call call,
                          const struct gb_record_view *extra, uint32_t count)
{
    uint32_t size = GB_PROVIDER_HEADER + GB_PROVIDER_LIMITS_RECORD;
    for (uint32_t i = 0; i < count; ++i)
        size += GB_RECORD_HEADER + extra[i].payload.length;
    CHECK(size <= dt_wasm_limits.max_input_bytes);
    uint8_t *bytes = calloc(1, size);
    CHECK(bytes);
    struct gb_provider_header header = {call, size, count + 1, p->epoch, ++p->sequence};
    gb_provider_header_write(bytes, &header);
    uint8_t control[GB_PROVIDER_LIMITS_BYTES];
    gb_put_u32(control, dt_wasm_limits.max_input_bytes);
    gb_put_u32(control + 4, dt_wasm_limits.max_output_bytes);
    gb_put_u32(control + 8, call == GB_PROVIDER_SAVE || call == GB_PROVIDER_SHUTDOWN ? 0 : 1);
    uint32_t at = GB_PROVIDER_HEADER;
    for (uint32_t i = 0; i <= count; ++i) {
        struct gb_record_view record =
            i ? extra[i - 1]
              : (struct gb_record_view){.kind = GB_EVENT_LIMITS,
                                        .payload = {control, sizeof(control)}};
        uint32_t length = GB_RECORD_HEADER + record.payload.length;
        gb_put_u32(bytes + at, length);
        bytes[at + 4] = (uint8_t)record.kind;
        bytes[at + 5] = (uint8_t)(record.kind >> 8);
        gb_put_u64(bytes + at + 8, record.operation);
        if (record.payload.length)
            memcpy(bytes + at + GB_RECORD_HEADER, record.payload.data, record.payload.length);
        at += length;
    }
    uint64_t sequence;
    CHECK(!gb_worker_invoke(p->worker, bytes, size, test_deadline(), &sequence));
    free(bytes);
    struct gb_worker_notice notice = dt_wasm_await(p->worker, GB_WORKER_NOTICE_RESULT);
    CHECK(notice.sequence == p->sequence && sequence == p->sequence);
    p->frame_models = 0;
    if (call == GB_PROVIDER_EVENTS)
        p->more = false;
    if (notice.status) {
        CHECK(notice.status == -ECANCELED && notice.diagnostic.guest_status < 0 && !notice.length);
        p->failed = true;
        return notice.diagnostic.guest_status;
    }
    CHECK(notice.records == 1 && notice.length >= 4 &&
          gb_get_u32(notice.bytes) == notice.length - 4);
    struct gb_record_view records[DT_TABLES];
    CHECK(!gb_provider_records_read(notice.bytes + 4, notice.length - 4, records, DT_TABLES,
                                    &header) &&
          header.call == (call | GB_PROVIDER_REPLY));
    bool replaced[DT_TABLES] = {};
    for (uint32_t i = 0; i < header.records; ++i) {
        const struct gb_record_view *record = &records[i];
        const uint8_t *body = record->payload.data;
        if (record->kind == GB_COMMAND_MODEL) {
            uint32_t length = gb_get_u32(body), index = 0;
            CHECK(length && length < sizeof(p->tables[0].name) &&
                  length + 4 < record->payload.length);
            while (index < p->table_count && (strlen(p->tables[index].name) != length ||
                                              memcmp(p->tables[index].name, body + 4, length)))
                ++index;
            CHECK(index < DT_TABLES && !replaced[index]);
            replaced[index] = true;
            if (index == p->table_count) {
                ++p->table_count;
                memcpy(p->tables[index].name, body + 4, length);
            }
            struct gb_model *model;
            struct gb_model_error error;
            CHECK(!gb_model_prepare(&model, body + 4 + length, record->payload.length - 4 - length,
                                    &error));
            CHECK(gb_model_source(model) == 77);
            gb_model_release(p->tables[index].model);
            p->tables[index].model = model;
            ++p->frame_models;
        } else if (record->kind == GB_COMMAND_FRAME) {
            struct gb_frame_request request;
            CHECK(!gb_frame_request_read(&request, record->payload) && request.capability == 30 &&
                  request.source == 77 && request.count <= DT_TABLES && !p->frame.pending &&
                  !p->frame.cancel_operation && record->operation > p->frame.issued);
            p->frame.issued = p->frame.pending = record->operation;
            p->frame.cancel_target = 0;
            p->frame.generation = request.generation;
            if (request.update == GB_FRAME_REPLACE) {
                ++p->frame.replaces;
                p->frame.count = 0;
            } else {
                ++p->frame.patches;
            }
            for (uint32_t j = 0; j < request.count; ++j) {
                struct gb_frame_target target;
                CHECK(!gb_frame_target_read(&target, body + GB_FRAME_REQUEST_HEADER +
                                                         (size_t)j * GB_FRAME_TARGET_BYTES));
                CHECK(target.table < DT_TABLES);
                uint32_t index = 0;
                while (index < p->frame.count && p->frame.targets[index].table != target.table)
                    ++index;
                if (target.deadline == GB_FRAME_DROP) {
                    ++p->frame.drops[target.table];
                    if (index < p->frame.count)
                        p->frame.targets[index] = p->frame.targets[--p->frame.count];
                } else {
                    ++p->frame.sets[target.table];
                    if (index == p->frame.count) {
                        CHECK(p->frame.count < DT_TABLES);
                        ++p->frame.count;
                    }
                    p->frame.targets[index] = target;
                }
            }
        } else if (record->kind == GB_COMMAND_CLOCK || record->kind == GB_COMMAND_CANCEL) {
            uint64_t capability = gb_get_u64(body);
            if (capability == 30) {
                CHECK(record->kind == GB_COMMAND_CANCEL && record->payload.length == 16 &&
                      record->operation > p->frame.issued && !p->frame.cancel_operation &&
                      p->frame.pending && gb_get_u64(body + 8) == p->frame.pending);
                p->frame.issued = p->frame.cancel_operation = record->operation;
                p->frame.cancel_target = p->frame.pending;
                continue;
            }
            CHECK(capability == 10 || capability == 20);
            unsigned channel = capability == 20;
            CHECK(record->operation > p->issued[channel]);
            p->issued[channel] = record->operation;
            if (record->kind == GB_COMMAND_CLOCK) {
                CHECK(record->payload.length == 32 && gb_get_u64(body + 8) == 77 &&
                      !p->pending[channel].operation && (channel || !p->cancel.operation));
                p->pending[channel] = (typeof(*p->pending)){
                    record->operation, gb_get_u64(body + 16), gb_get_u64(body + 24)};
            } else {
                CHECK(!channel && record->payload.length == 16 && !p->cancel.operation &&
                      gb_get_u64(body + 8) == p->pending[0].operation);
                p->cancel = (typeof(p->cancel)){record->operation, gb_get_u64(body + 8)};
            }
        } else if (record->kind == GB_COMMAND_MORE || record->kind == GB_COMMAND_CONTINUE) {
            p->more = true;
        } else if (record->kind == GB_COMMAND_STATE) {
            CHECK(record->payload.length == sizeof(p->saved));
            memcpy(p->saved, body, sizeof(p->saved));
        } else {
            CHECK(false);
        }
    }
    if (p->frame_models)
        p->last_models = p->frame_models;
    return 0;
}

static void dt_wasm_tick(struct dt_wasm_peer *p)
{
    CHECK(p->more && !dt_wasm_invoke(p, GB_PROVIDER_EVENTS, nullptr, 0));
}

static void dt_wasm_clock_event(struct dt_wasm_peer *p, unsigned channel, uint64_t realtime,
                                uint64_t generation, int status)
{
    CHECK(p->pending[channel].operation);
    uint8_t bytes[32 + GB_CLOCK_OBSERVATION_BYTES] = {};
    gb_put_u64(bytes, channel ? 20 : 10);
    gb_put_u64(bytes + 8, 77);
    gb_put_u32(bytes + 24, (uint32_t)status);
    if (!status) {
        uint64_t monotonic = (p->monotonic += 100);
        gb_put_u64(bytes + 16, monotonic);
        gb_put_u32(bytes + 28, GB_CLOCK_OBSERVATION_BYTES);
        struct gb_clock_observation observation = {
            .realtime = realtime,
            .monotonic_before = monotonic - 1,
            .monotonic_after = monotonic,
            .boottime = monotonic + 1000,
            .generation = generation,
            .changes = !p->pending[channel].generation ? 0
                       : channel || generation != p->pending[channel].generation
                           ? GB_CLOCK_CHANGED
                           : GB_CLOCK_DEADLINE};
        gb_clock_observation_write(bytes + 32, &observation);
    }
    struct gb_record_view event = {.kind = GB_EVENT_CLOCK,
                                   .operation = p->pending[channel].operation,
                                   .payload = {bytes, status ? 32 : sizeof(bytes)}};
    p->pending[channel].operation = 0;
    CHECK(!dt_wasm_invoke(p, GB_PROVIDER_EVENTS, &event, 1));
}

static void dt_wasm_cancel_ack(struct dt_wasm_peer *p)
{
    uint8_t bytes[20] = {};
    CHECK(p->cancel.operation);
    gb_put_u64(bytes, 10);
    gb_put_u64(bytes + 8, p->cancel.target);
    struct gb_record_view event = {.kind = GB_EVENT_CANCEL,
                                   .operation = p->cancel.operation,
                                   .payload = {bytes, sizeof(bytes)}};
    p->cancel.operation = 0;
    CHECK(!dt_wasm_invoke(p, GB_PROVIDER_EVENTS, &event, 1));
}

static void dt_wasm_finish_work(struct dt_wasm_peer *p)
{
    for (unsigned i = 0; p->more; ++i) {
        CHECK(i < 2000);
        dt_wasm_tick(p);
    }
}

static uint32_t dt_wasm_table_id(struct dt_wasm_peer *p, const char *name)
{
    uint32_t id = 0;
    bool found = false;
    for (uint32_t i = 0; i < p->table_count; ++i) {
        int order = strcmp(p->tables[i].name, name);
        id += order < 0;
        found |= !order;
    }
    CHECK(found);
    return id;
}

static struct gb_frame_target dt_wasm_frame_target(struct dt_wasm_peer *p, const char *name)
{
    uint32_t id = dt_wasm_table_id(p, name);
    for (uint32_t i = 0; i < p->frame.count; ++i)
        if (p->frame.targets[i].table == id)
            return p->frame.targets[i];
    CHECK(false);
    return (struct gb_frame_target){};
}

static void dt_wasm_frame_event_detail(struct dt_wasm_peer *p, const char *name, uint64_t realtime,
                                       uint64_t generation, int status, int entry_status,
                                       bool stale)
{
    CHECK(p->frame.pending);
    uint8_t bytes[32 + GB_FRAME_RESULT_HEADER + GB_FRAME_RESULT_BYTES] = {};
    gb_put_u64(bytes, 30);
    gb_put_u64(bytes + 8, 77);
    gb_put_u32(bytes + 24, (uint32_t)status);
    if (!status) {
        struct gb_frame_target target = dt_wasm_frame_target(p, name);
        for (uint32_t i = 0; i < p->frame.count; ++i)
            if (p->frame.targets[i].table == target.table) {
                p->frame.targets[i] = p->frame.targets[--p->frame.count];
                break;
            }
        struct gb_frame_result_entry entry = {target.table, target.tag, target.cookie,
                                              entry_status};
        uint64_t monotonic = stale ? p->monotonic - 1 : (p->monotonic += 100);
        const struct gb_clock_observation observation = {.realtime = realtime,
                                                         .monotonic_before = monotonic - 1,
                                                         .monotonic_after = monotonic,
                                                         .boottime = monotonic + 1000,
                                                         .generation = generation};
        gb_put_u64(bytes + 16, monotonic);
        gb_put_u32(bytes + 28, GB_FRAME_RESULT_HEADER + GB_FRAME_RESULT_BYTES);
        gb_clock_observation_write(bytes + 32, &observation);
        gb_put_u32(bytes + 32 + GB_CLOCK_OBSERVATION_BYTES, 1);
        gb_frame_result_entry_write(bytes + 32 + GB_FRAME_RESULT_HEADER, &entry);
    }
    struct gb_record_view event = {.kind = GB_EVENT_FRAME,
                                   .operation = p->frame.pending,
                                   .payload = {bytes, status ? 32 : sizeof(bytes)}};
    p->frame.pending = 0;
    CHECK(!dt_wasm_invoke(p, GB_PROVIDER_EVENTS, &event, 1));
}

static void dt_wasm_frame_event(struct dt_wasm_peer *p, const char *name, uint64_t realtime,
                                uint64_t generation, int status)
{
    dt_wasm_frame_event_detail(p, name, realtime, generation, status, 0, false);
}

static void dt_wasm_frame_cancel_ack(struct dt_wasm_peer *p)
{
    uint8_t bytes[20] = {};
    CHECK(p->frame.cancel_operation);
    gb_put_u64(bytes, 30);
    gb_put_u64(bytes + 8, p->frame.cancel_target);
    struct gb_record_view event = {.kind = GB_EVENT_CANCEL,
                                   .operation = p->frame.cancel_operation,
                                   .payload = {bytes, sizeof(bytes)}};
    p->frame.cancel_operation = 0;
    CHECK(!dt_wasm_invoke(p, GB_PROVIDER_EVENTS, &event, 1));
}

static void dt_wasm_settle(struct dt_wasm_peer *p)
{
    for (unsigned i = 0;; ++i) {
        CHECK(i < DT_TABLES);
        dt_wasm_finish_work(p);
        if (p->frame.cancel_operation) {
            if (p->frame.pending)
                dt_wasm_frame_event(p, nullptr, 0, 0, -ECANCELED);
            dt_wasm_frame_cancel_ack(p);
        } else if (!p->cancel.operation) {
            return;
        } else {
            if (p->pending[0].operation)
                dt_wasm_clock_event(p, 0, 0, 0, -ECANCELED);
            dt_wasm_cancel_ack(p);
        }
    }
}

static int dt_wasm_init_formatted(struct dt_wasm_peer *p, const char *source, uint64_t time_fmt,
                                  uint64_t changes_fmt)
{
    struct gb_schema_error error;
    struct gb_config_image image = {};
    CHECK(!gb_kdl_config((struct gb_bytes){(const uint8_t *)source, (uint32_t)strlen(source)},
                         1 << 20, &image, &error));
    uint8_t time_grant[36] = {}, changes[39] = {}, frames[38] = {};
    gb_put_u64(time_grant, 10);
    gb_put_u64(changes, 20);
    gb_put_u64(time_grant + 8, 77);
    gb_put_u64(changes + 8, 77);
    gb_put_u32(time_grant + 16, GB_CAP_CLOCK);
    gb_put_u32(changes + 16, GB_CAP_CLOCK);
    gb_put_u32(time_grant + 20, 4);
    gb_put_u32(changes + 20, 7);
    gb_put_u64(time_grant + 24, time_fmt);
    gb_put_u64(changes + 24, changes_fmt);
    memcpy(time_grant + 32, "time", 4);
    memcpy(changes + 32, "changes", 7);
    gb_put_u64(frames, 30);
    gb_put_u64(frames + 8, 77);
    gb_put_u32(frames + 16, GB_CAP_FRAME);
    gb_put_u32(frames + 20, 6);
    gb_put_u64(frames + 24, 4096);
    memcpy(frames + 32, "frames", 6);
    const struct gb_record_view records[] = {
        {.kind = GB_EVENT_CONFIG, .payload = {image.data, image.length}},
        {.kind = GB_EVENT_GRANT, .payload = {time_grant, sizeof(time_grant)}},
        {.kind = GB_EVENT_GRANT, .payload = {changes, sizeof(changes)}},
        {.kind = GB_EVENT_GRANT, .payload = {frames, sizeof(frames)}}};
    int r = dt_wasm_invoke(p, GB_PROVIDER_INIT, records, 4);
    gb_config_image_free(&image);
    return r;
}

static int dt_wasm_init_single_clock(struct dt_wasm_peer *p, const char *source, uint64_t time_fmt)
{
    struct gb_schema_error error;
    struct gb_config_image image = {};
    CHECK(!gb_kdl_config((struct gb_bytes){(const uint8_t *)source, (uint32_t)strlen(source)},
                         1 << 20, &image, &error));
    uint8_t time_grant[36] = {}, frames[38] = {};
    gb_put_u64(time_grant, 10);
    gb_put_u64(time_grant + 8, 77);
    gb_put_u32(time_grant + 16, GB_CAP_CLOCK);
    gb_put_u32(time_grant + 20, 4);
    gb_put_u64(time_grant + 24, time_fmt);
    memcpy(time_grant + 32, "time", 4);
    gb_put_u64(frames, 30);
    gb_put_u64(frames + 8, 77);
    gb_put_u32(frames + 16, GB_CAP_FRAME);
    gb_put_u32(frames + 20, 6);
    gb_put_u64(frames + 24, 4096);
    memcpy(frames + 32, "frames", 6);
    const struct gb_record_view records[] = {
        {.kind = GB_EVENT_CONFIG, .payload = {image.data, image.length}},
        {.kind = GB_EVENT_GRANT, .payload = {time_grant, sizeof(time_grant)}},
        {.kind = GB_EVENT_GRANT, .payload = {frames, sizeof(frames)}}};
    int r = dt_wasm_invoke(p, GB_PROVIDER_INIT, records, 3);
    gb_config_image_free(&image);
    return r;
}

static int dt_wasm_init(struct dt_wasm_peer *p, const char *source)
{
    return dt_wasm_init_formatted(p, source, 0, 0);
}

static void dt_wasm_clock_event_ambient(struct dt_wasm_peer *p, unsigned channel, uint64_t realtime,
                                        uint64_t generation, const char *tz, const char *loc)
{
    CHECK(p->pending[channel].operation);
    uint16_t tz_len = tz ? (uint16_t)strlen(tz) : 0;
    uint16_t loc_len = loc ? (uint16_t)strlen(loc) : 0;
    uint32_t meta = (tz_len || loc_len) ? (4u + tz_len + loc_len) : 0u;
    uint8_t bytes[32 + GB_CLOCK_OBSERVATION_BYTES + 200] = {};
    gb_put_u64(bytes, channel ? 20 : 10);
    gb_put_u64(bytes + 8, 77);
    gb_put_u32(bytes + 24, 0);
    uint64_t monotonic = (p->monotonic += 100);
    gb_put_u64(bytes + 16, monotonic);
    gb_put_u32(bytes + 28, GB_CLOCK_OBSERVATION_BYTES + meta);
    struct gb_clock_observation observation = {
        .realtime = realtime,
        .monotonic_before = monotonic - 1,
        .monotonic_after = monotonic,
        .boottime = monotonic + 1000,
        .generation = generation,
        .changes = !p->pending[channel].generation                           ? 0
                   : channel || generation != p->pending[channel].generation ? GB_CLOCK_CHANGED
                                                                             : GB_CLOCK_DEADLINE};
    gb_clock_observation_write(bytes + 32, &observation);
    if (meta) {
        uint8_t *m = bytes + 32 + GB_CLOCK_OBSERVATION_BYTES;
        m[0] = (uint8_t)tz_len;
        m[1] = (uint8_t)(tz_len >> 8);
        m[2] = (uint8_t)loc_len;
        m[3] = (uint8_t)(loc_len >> 8);
        if (tz_len)
            memcpy(m + 4, tz, tz_len);
        if (loc_len)
            memcpy(m + 4 + tz_len, loc, loc_len);
    }
    struct gb_record_view event = {.kind = GB_EVENT_CLOCK,
                                   .operation = p->pending[channel].operation,
                                   .payload = {bytes, 32 + GB_CLOCK_OBSERVATION_BYTES + meta}};
    p->pending[channel].operation = 0;
    CHECK(!dt_wasm_invoke(p, GB_PROVIDER_EVENTS, &event, 1));
}

static void dt_wasm_start(struct dt_wasm_peer *p, int file, bool aot, uint64_t epoch)
{
    *p = (struct dt_wasm_peer){.epoch = epoch};
    CHECK(!(aot ? gb_worker_start_aot(&p->worker, dt_wasm_reactor, epoch, dt_worker_bin, file,
                                      &dt_wasm_limits, test_deadline())
                : gb_worker_start(&p->worker, dt_wasm_reactor, epoch, dt_worker_bin, file,
                                  &dt_wasm_limits, test_deadline())));
    CHECK(!dt_wasm_await(p->worker, GB_WORKER_NOTICE_READY).status);
}

static void dt_wasm_stop(struct dt_wasm_peer *p)
{
    if (!p->failed) {
        CHECK(!dt_wasm_invoke(p, GB_PROVIDER_SHUTDOWN, nullptr, 0));
        CHECK(!gb_worker_shutdown(p->worker, test_deadline()));
    }
    CHECK((dt_wasm_await(p->worker, GB_WORKER_NOTICE_CLOSED).status < 0) == p->failed);
    CHECK(!gb_worker_destroy(&p->worker));
    for (uint32_t i = 0; i < p->table_count; ++i)
        gb_model_release(p->tables[i].model);
}

static void dt_wasm_future_failure(struct dt_wasm_peer *p)
{
    CHECK(!dt_wasm_init(p, "sampling interval\n"
                           "minimum_interval 1\n"
                           "retry_interval \"1h\"\n"
                           "work 1\n"
                           "formats { hour pattern=H locale=en-US zone=UTC text_bytes=1 }\n"));
    CHECK(!p->pending[0].operation && !p->pending[1].operation && !p->table_count);
    CHECK(!dt_wasm_invoke(p, GB_PROVIDER_SAVE, nullptr, 0) && gb_get_u32(p->saved) == 0x31544447);
    struct gb_record_view state = {.kind = GB_COMMAND_STATE,
                                   .payload = {p->saved, sizeof(p->saved)}};
    CHECK(!dt_wasm_invoke(p, GB_PROVIDER_RESTORE, &state, 1));
    dt_wasm_tick(p);
    CHECK(p->pending[0].generation == 0);
    dt_wasm_clock_event(p, 0, 9 * DT_HOUR, 1, 0);
    CHECK(p->frame_models == 1);
    struct gb_model *old = dt_wasm_table(p, "hour");
    gb_model_acquire(old);
    dt_model_text_eq(old, "9");
    dt_wasm_finish_work(p);
    struct gb_model *current = dt_wasm_table(p, "hour");
    dt_model_text_eq(current, "9");
    CHECK(dt_model_flag(current, "future") && !dt_model_flag(current, "stale") &&
          dt_model_number(current, "error") == EMSGSIZE &&
          dt_model_number(current, "error_at") == 10 * DT_HOUR &&
          dt_model_number(current, "error_generation") == 1 &&
          dt_model_number(current, "error_phase") == 2 &&
          dt_model_number(current, "sampled_at") == 9 * DT_HOUR &&
          p->pending[0].deadline == 10 * DT_HOUR && p->pending[1].operation);
    dt_wasm_clock_event(p, 0, 10 * DT_HOUR, 1, 0);
    dt_wasm_finish_work(p);
    current = dt_wasm_table(p, "hour");
    dt_model_text_eq(current, "9");
    CHECK(dt_model_flag(current, "stale") && !dt_model_flag(current, "future") &&
          dt_model_number(current, "error_phase") == 1 && p->pending[0].deadline == 11 * DT_HOUR);
    dt_wasm_clock_event(p, 0, 24 * DT_HOUR, 1, 0);
    dt_wasm_finish_work(p);
    current = dt_wasm_table(p, "hour");
    dt_model_text_eq(current, "0");
    CHECK(!dt_model_number(current, "error") && !dt_model_flag(current, "stale") &&
          dt_model_number(current, "sampled_at") == 24 * DT_HOUR &&
          p->pending[0].deadline == 25 * DT_HOUR);
    dt_wasm_stop(p);
    dt_model_text_eq(old, "9");
    gb_model_release(old);
}

static void dt_wasm_invalidation(struct dt_wasm_peer *p)
{
    CHECK(!dt_wasm_init(p, "sampling interval\n"
                           "minimum_interval 1\n"
                           "work 1\n"
                           "formats {\n"
                           "    fast pattern=ss.S locale=en-US zone=UTC text_bytes=64\n"
                           "    slow pattern=HH locale=en-US zone=UTC text_bytes=64\n"
                           "}\n"));
    dt_wasm_tick(p);
    dt_wasm_clock_event(p, 0, 0, 1, 0);
    CHECK(!p->frame_models && !p->table_count && p->pending[1].operation);
    uint64_t forward = 2 * DT_HOUR + 123'456'789;
    dt_wasm_clock_event(p, 1, forward, 2, 0);
    CHECK(!p->frame_models && !p->table_count);
    dt_wasm_tick(p);
    CHECK(p->frame_models == 2 &&
          dt_model_number(dt_wasm_table(p, "fast"), "sampled_at") == forward &&
          dt_model_number(dt_wasm_table(p, "slow"), "sampled_at") == forward);
    dt_wasm_finish_work(p);
    if (p->cancel.operation) {
        dt_wasm_clock_event(p, 0, 0, 0, -ECANCELED);
        CHECK(!p->pending[0].operation);
        dt_wasm_cancel_ack(p);
        dt_wasm_finish_work(p);
    }
    CHECK(p->pending[0].operation && p->pending[0].generation == 2);
    uint64_t backward = DT_HOUR + 300'000'000;
    dt_wasm_clock_event(p, 1, backward, 3, 0);
    CHECK(!p->frame_models);
    dt_wasm_clock_event(p, 0, forward + 100'000'000, 2, 0);
    CHECK(p->frame_models == 2 && dt_model_number(dt_wasm_table(p, "fast"), "generation") == 3 &&
          dt_model_number(dt_wasm_table(p, "slow"), "generation") == 3 &&
          dt_model_number(dt_wasm_table(p, "fast"), "sampled_at") == backward &&
          dt_model_number(dt_wasm_table(p, "slow"), "sampled_at") == backward);
    dt_model_text_eq(dt_wasm_table(p, "fast"), "00.3");
    dt_model_text_eq(dt_wasm_table(p, "slow"), "01");
    dt_wasm_stop(p);
}

static void dt_wasm_many_formats(struct dt_wasm_peer *p)
{
    char *source = nullptr;
    size_t length;
    FILE *stream = open_memstream(&source, &length);
    CHECK(stream);
    fputs("sampling interval\nminimum_interval 1\nwork 1\nformats {\n", stream);
    static const char *const patterns[] = {"s", "m", "H", "'x'"};
    for (unsigned i = 0; i < 96; ++i)
        fprintf(stream, "p%03u pattern=\"%s\" locale=en-US zone=UTC text_bytes=64\n", i,
                patterns[i % 4]);
    fputs("}\n", stream);
    CHECK(!fclose(stream) && length < dt_wasm_limits.max_input_bytes && !dt_wasm_init(p, source));
    free(source);
    dt_wasm_tick(p);
    dt_wasm_clock_event(p, 0, 0, 1, 0);
    dt_wasm_settle(p);
    CHECK(p->table_count == 96 && p->last_models == 96 && p->pending[0].deadline == DT_SECOND);
    struct gb_model *constant = dt_wasm_table(p, "p003");
    gb_model_acquire(constant);
    const uint64_t times[] = {DT_SECOND, 60 * DT_SECOND, DT_HOUR};
    const unsigned changed[] = {24, 48, 48};
    for (unsigned step = 0; step < 3; ++step) {
        dt_wasm_clock_event(p, 0, times[step], 1, 0);
        dt_wasm_settle(p);
        CHECK(p->last_models == changed[step]);
        for (unsigned i = 0; i < 96; ++i) {
            char name[8], expected[8];
            CHECK(snprintf(name, sizeof(name), "p%03u", i) == 4);
            struct gb_model *model = dt_wasm_table(p, name);
            if (i % 4 == 3) {
                dt_model_text_eq(model, "x");
            } else {
                uint64_t divisor = i % 4 == 0 ? DT_SECOND : i % 4 == 1 ? 60 * DT_SECOND : DT_HOUR;
                unsigned value_ = (unsigned)((times[step] / divisor) % (i % 4 == 2 ? 24 : 60));
                CHECK(snprintf(expected, sizeof(expected), "%u", value_) > 0);
                dt_model_text_eq(model, expected);
            }
            CHECK(!dt_model_number(model, "error") && !dt_model_flag(model, "stale"));
        }
        CHECK(dt_wasm_table(p, "p003") == constant &&
              p->pending[0].deadline == times[step] + DT_SECOND);
    }
    dt_wasm_stop(p);
    dt_model_text_eq(constant, "x");
    gb_model_release(constant);
}

static void dt_wasm_selected_frames(struct dt_wasm_peer *p)
{
    CHECK(!dt_wasm_init(
        p, "sampling frame\n"
           "work 1\n"
           "formats {\n"
           "    z_fast pattern=ss.SSS locale=en-US zone=UTC text_bytes=64\n"
           "    a_constant pattern=\"'steady'\" locale=fr-FR zone=\"Europe/Paris\" text_bytes=64\n"
           "    m_slow pattern=\"'year='yyyy\" locale=en-US zone=UTC text_bytes=64\n"
           "    c_empty pattern=\"\" locale=ja-JP zone=\"Asia/Tokyo\" text_bytes=0\n"
           "}\n"));
    dt_wasm_finish_work(p);
    CHECK(p->pending[0].operation && !p->frame.pending);
    dt_wasm_clock_event(p, 0, DT_SECOND + 10'000'000, 1, 0);
    dt_wasm_settle(p);
    CHECK(p->frame.pending && p->frame.count == 2 && !p->pending[0].operation);
    CHECK(dt_wasm_frame_target(p, "z_fast").table == 3 &&
          dt_wasm_frame_target(p, "m_slow").table == 2);
    CHECK(p->frame.replaces == 1 && p->frame.sets[2] == 1 && p->frame.sets[3] == 1 &&
          !p->frame.sets[0] && !p->frame.sets[1] && !p->frame.drops[0] && !p->frame.drops[1]);
    struct gb_model *constant = dt_wasm_table(p, "a_constant"), *slow = dt_wasm_table(p, "m_slow");
    gb_model_acquire(constant);
    gb_model_acquire(slow);
    struct gb_model *before = dt_wasm_table(p, "z_fast");
    gb_model_acquire(before);
    uint64_t cookie = dt_wasm_frame_target(p, "z_fast").cookie;
    p->last_models = 0;
    dt_wasm_frame_event_detail(p, "z_fast", 2 * DT_SECOND, 1, 0, -GB_ESTALE, false);
    dt_wasm_settle(p);
    CHECK(!p->last_models && dt_wasm_table(p, "z_fast") == before && p->frame.sets[3] == 2 &&
          p->frame.sets[2] == 1 && dt_wasm_frame_target(p, "z_fast").cookie == cookie);
    dt_wasm_frame_event_detail(p, "z_fast", 2 * DT_SECOND, 1, 0, 0, true);
    dt_wasm_settle(p);
    CHECK(!p->last_models && dt_wasm_table(p, "z_fast") == before && p->frame.sets[3] == 3 &&
          p->frame.sets[2] == 1 && dt_wasm_frame_target(p, "z_fast").cookie == cookie);
    gb_model_release(before);
    dt_wasm_frame_event(p, "z_fast", 3 * DT_SECOND + 123'000'000, 1, 0);
    dt_wasm_settle(p);
    CHECK(p->last_models == 1 && dt_wasm_table(p, "a_constant") == constant &&
          dt_wasm_table(p, "m_slow") == slow);
    CHECK(p->frame.replaces == 1 && p->frame.patches && p->frame.sets[2] == 1 &&
          p->frame.sets[3] == 4 && !p->frame.drops[2] && !p->frame.drops[3]);
    dt_model_text_eq(dt_wasm_table(p, "z_fast"), "03.123");
    struct gb_model *fast = dt_wasm_table(p, "z_fast");
    gb_model_acquire(fast);
    dt_wasm_frame_event(p, "m_slow", UINT64_C(31536000) * DT_SECOND, 1, 0);
    dt_wasm_settle(p);
    dt_model_text_eq(dt_wasm_table(p, "m_slow"), "year=1971");
    CHECK(p->last_models == 1 && dt_wasm_table(p, "z_fast") == fast &&
          dt_wasm_table(p, "a_constant") == constant && !p->pending[0].operation);
    for (unsigned i = 0; i < 4; ++i)
        CHECK(!dt_wasm_invoke(p, GB_PROVIDER_EVENTS, nullptr, 0) && !p->more && !p->frame_models);
    dt_wasm_clock_event(p, 1, DT_SECOND, 2, 0);
    CHECK(!p->frame_models && p->frame.pending);
    dt_wasm_frame_event(p, "z_fast", UINT64_C(31536001) * DT_SECOND, 1, 0);
    dt_wasm_settle(p);
    CHECK(p->last_models == 4 && !p->pending[0].operation);
    for (uint32_t i = 0; i < p->table_count; ++i)
        CHECK(dt_model_number(p->tables[i].model, "generation") == 2 &&
              dt_model_number(p->tables[i].model, "sampled_at") == DT_SECOND);
    dt_model_text_eq(dt_wasm_table(p, "z_fast"), "01.000");
    dt_model_text_eq(dt_wasm_table(p, "m_slow"), "year=1970");
    dt_model_text_eq(dt_wasm_table(p, "a_constant"), "steady");
    CHECK(p->frame.replaces == 2);
    dt_wasm_frame_event(p, "z_fast", INT64_MAX, 2, 0);
    dt_wasm_settle(p);
    CHECK(p->frame.drops[3] == 1 && p->frame.count == 1 &&
          dt_model_number(dt_wasm_table(p, "z_fast"), "sampled_at") == INT64_MAX &&
          !dt_model_number(dt_wasm_table(p, "z_fast"), "error"));
    gb_model_release(fast);
    gb_model_release(slow);
    gb_model_release(constant);
    dt_wasm_stop(p);
}

static void dt_wasm_frame_failure(struct dt_wasm_peer *p)
{
    CHECK(!dt_wasm_init(p, "sampling frame\n"
                           "retry_interval \"1h\"\n"
                           "work 1\n"
                           "formats { hour pattern=H locale=en-US zone=UTC text_bytes=1 }\n"));
    dt_wasm_finish_work(p);
    dt_wasm_clock_event(p, 0, 9 * DT_HOUR, 1, 0);
    dt_wasm_settle(p);
    struct gb_model *current = dt_wasm_table(p, "hour");
    dt_model_text_eq(current, "9");
    CHECK(dt_model_flag(current, "future") && !dt_model_flag(current, "stale") &&
          dt_wasm_frame_target(p, "hour").deadline == 10 * DT_HOUR && !p->pending[0].operation);
    dt_wasm_frame_event(p, "hour", 10 * DT_HOUR, 1, 0);
    dt_wasm_settle(p);
    current = dt_wasm_table(p, "hour");
    dt_model_text_eq(current, "9");
    CHECK(dt_model_flag(current, "stale") && !dt_model_flag(current, "future") &&
          dt_wasm_frame_target(p, "hour").deadline == 11 * DT_HOUR);
    dt_wasm_frame_event(p, "hour", 24 * DT_HOUR, 1, 0);
    dt_wasm_settle(p);
    current = dt_wasm_table(p, "hour");
    dt_model_text_eq(current, "0");
    CHECK(!dt_model_flag(current, "stale") && !dt_model_number(current, "error") &&
          dt_model_number(current, "sampled_at") == 24 * DT_HOUR &&
          dt_wasm_frame_target(p, "hour").deadline == 25 * DT_HOUR && !p->pending[0].operation);
    dt_wasm_stop(p);
}

static void dt_wasm_ambient_formats(struct dt_wasm_peer *p)
{
    CHECK(!dt_wasm_init_formatted(p,
                                  "sampling interval\n"
                                  "minimum_interval 1\n"
                                  "work 4\n"
                                  "calendar first_day=locale\n"
                                  "formats { z pattern=VV }\n",
                                  1, 2));
    dt_wasm_tick(p);
    CHECK(p->pending[0].operation && !p->pending[1].operation);
    dt_wasm_clock_event_ambient(p, 0, 9 * DT_HOUR, 1, "Asia/Tokyo", nullptr);
    CHECK(!p->table_count && !p->more && p->pending[1].operation && !p->pending[1].generation);
    dt_wasm_clock_event_ambient(p, 1, 9 * DT_HOUR + 5, 1, nullptr, "de-DE");
    dt_wasm_settle(p);
    dt_model_text_eq(dt_wasm_table(p, "z"), "Asia/Tokyo");
    CHECK(dt_model_number(dt_wasm_table(p, "calendar_header"), "first_day") == 1 &&
          p->pending[0].operation && p->pending[1].operation && p->pending[1].generation == 1);
    dt_wasm_clock_event_ambient(p, 1, 9 * DT_HOUR + 100, 2, nullptr, "en-US");
    CHECK(!p->more && !p->cancel.operation && p->pending[0].operation &&
          p->pending[0].generation == 1 && p->pending[1].operation &&
          p->pending[1].generation == 2);
    dt_model_text_eq(dt_wasm_table(p, "z"), "Asia/Tokyo");
    dt_wasm_clock_event_ambient(p, 0, 9 * DT_HOUR + 200, 2, "America/New_York", nullptr);
    dt_wasm_settle(p);
    dt_model_text_eq(dt_wasm_table(p, "z"), "America/New_York");
    CHECK(dt_model_number(dt_wasm_table(p, "calendar_header"), "first_day") == 7 &&
          dt_model_number(dt_wasm_table(p, "z"), "generation") == 2);
    dt_wasm_stop(p);
}

static void dt_wasm_ambient_frame_probe(struct dt_wasm_peer *p)
{
    CHECK(!dt_wasm_init_formatted(p,
                                  "sampling frame\n"
                                  "work 4\n"
                                  "formats { z pattern=VV }\n",
                                  1, 2));
    dt_wasm_finish_work(p);
    CHECK(p->pending[0].operation && !p->pending[1].operation);
    dt_wasm_clock_event_ambient(p, 0, 9 * DT_HOUR, 1, "Asia/Tokyo", nullptr);
    CHECK(!p->table_count && !p->more && p->pending[1].operation && !p->pending[1].generation);
    dt_wasm_clock_event_ambient(p, 1, 9 * DT_HOUR + 5, 1, nullptr, "de-DE");
    dt_wasm_settle(p);
    dt_model_text_eq(dt_wasm_table(p, "z"), "Asia/Tokyo");
    CHECK(!p->pending[0].operation && p->pending[1].operation && p->pending[1].generation == 1);
    dt_wasm_clock_event_ambient(p, 1, 9 * DT_HOUR + 100, 2, nullptr, "en-US");
    dt_wasm_finish_work(p);
    CHECK(!p->more && p->pending[0].operation && !p->pending[0].generation &&
          p->pending[1].operation && p->pending[1].generation == 2);
    dt_model_text_eq(dt_wasm_table(p, "z"), "Asia/Tokyo");
    dt_wasm_clock_event_ambient(p, 0, 9 * DT_HOUR + 200, 2, "America/Chicago", nullptr);
    dt_wasm_settle(p);
    dt_model_text_eq(dt_wasm_table(p, "z"), "America/Chicago");
    CHECK(dt_model_number(dt_wasm_table(p, "z"), "generation") == 2);
    dt_wasm_stop(p);
}

static void dt_wasm_single_clock_grant(struct dt_wasm_peer *p)
{
    CHECK(!dt_wasm_init_single_clock(p,
                                     "sampling frame\n"
                                     "work 4\n"
                                     "calendar first_day=locale\n"
                                     "formats { z pattern=VV }\n",
                                     3));
    dt_wasm_finish_work(p);
    CHECK(p->pending[0].operation && !p->pending[1].operation);
    dt_wasm_clock_event_ambient(p, 0, 9 * DT_HOUR, 1, "Asia/Tokyo", "de-DE");
    dt_wasm_settle(p);
    dt_model_text_eq(dt_wasm_table(p, "z"), "Asia/Tokyo");
    CHECK(dt_model_number(dt_wasm_table(p, "calendar_header"), "first_day") == 1 &&
          p->pending[0].operation && p->pending[0].generation == 1 &&
          p->pending[0].deadline == UINT64_MAX && !p->pending[1].operation);
    dt_wasm_clock_event_ambient(p, 0, 9 * DT_HOUR + 500, 2, "America/Chicago", "en-US");
    dt_wasm_settle(p);
    dt_model_text_eq(dt_wasm_table(p, "z"), "America/Chicago");
    CHECK(dt_model_number(dt_wasm_table(p, "calendar_header"), "first_day") == 7 &&
          dt_model_number(dt_wasm_table(p, "z"), "generation") == 2 && p->pending[0].operation &&
          p->pending[0].generation == 2);
    dt_wasm_stop(p);
}

static void dt_wasm_run_all(void)
{
    uint64_t footprint;
    CHECK(!gb_address_space_current(&footprint));
    dt_wasm_limits = (struct gb_wasm_limits){.stack_bytes = 65536,
                                             .max_memory_pages = 128,
                                             .max_input_bytes = 65536,
                                             .max_output_bytes = 131072,
                                             .capabilities = GB_WASM_CAP_CALENDAR,
                                             .address_bytes = footprint + (UINT64_C(512) << 20),
                                             .icu_bytes = 16 << 20,
                                             .calendar_work = 64};
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(!gb_reactor_create(&dt_wasm_reactor, &config, &diagnostic));
    int source = open(dt_module_path, O_RDONLY | O_CLOEXEC);
    int artifact = memfd_create("datetime", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
    CHECK(source >= 0 && artifact >= 0);

    struct gb_worker *compiler;
    CHECK(!gb_worker_start_compiler(&compiler, dt_wasm_reactor, 1, dt_compiler_bin, source,
                                    artifact, dt_shared_cache_fd, &dt_wasm_limits, test_deadline(),
                                    false));
    CHECK(!dt_wasm_await(compiler, GB_WORKER_NOTICE_READY).status &&
          !gb_worker_shutdown(compiler, test_deadline()));
    CHECK(!dt_wasm_await(compiler, GB_WORKER_NOTICE_CLOSED).status &&
          !gb_worker_destroy(&compiler));

    uint64_t epoch = 10;
    struct dt_wasm_peer p;

    /* Interpreter smoke qualification */
    dt_wasm_start(&p, source, false, epoch++);
    dt_wasm_future_failure(&p);
    dt_wasm_start(&p, source, false, epoch++);
    dt_wasm_invalidation(&p);

    /* Full AOT qualification across all scheduling, ambient, frame & rejection paths */
    dt_wasm_start(&p, artifact, true, epoch++);
    dt_wasm_future_failure(&p);
    dt_wasm_start(&p, artifact, true, epoch++);
    dt_wasm_invalidation(&p);
    dt_wasm_start(&p, artifact, true, epoch++);
    dt_wasm_many_formats(&p);
    dt_wasm_start(&p, artifact, true, epoch++);
    dt_wasm_selected_frames(&p);
    dt_wasm_start(&p, artifact, true, epoch++);
    dt_wasm_frame_failure(&p);
    dt_wasm_start(&p, artifact, true, epoch++);
    dt_wasm_ambient_formats(&p);
    dt_wasm_start(&p, artifact, true, epoch++);
    dt_wasm_ambient_frame_probe(&p);
    dt_wasm_start(&p, artifact, true, epoch++);
    dt_wasm_single_clock_grant(&p);

    dt_wasm_start(&p, artifact, true, epoch++);
    CHECK(dt_wasm_init(&p, "sampling interval\n"
                           "minimum_interval 1\n"
                           "formats { z pattern=VV }\n") == -EINVAL &&
          !p.table_count);
    dt_wasm_stop(&p);

    dt_wasm_start(&p, artifact, true, epoch++);
    CHECK(dt_wasm_init(&p, "minimum_interval 1\n"
                           "formats { bad pattern=ss locale=en-US zone=UTC }\n") == -EINVAL &&
          !p.table_count);
    dt_wasm_stop(&p);

    dt_wasm_start(&p, artifact, true, epoch++);
    CHECK(dt_wasm_init(&p, "sampling frame\n"
                           "minimum_interval 1\n"
                           "formats { bad pattern=ss locale=en-US zone=UTC }\n") == -EINVAL &&
          !p.table_count);
    dt_wasm_stop(&p);

    uint32_t usual_output = dt_wasm_limits.max_output_bytes;
    dt_wasm_limits.max_output_bytes = 112;
    dt_wasm_start(&p, artifact, true, epoch++);
    CHECK(!dt_wasm_init(&p, "formats\n") && !p.more && !p.table_count);
    CHECK(!dt_wasm_invoke(&p, GB_PROVIDER_EVENTS, nullptr, 0) && !p.pending[0].operation &&
          !p.pending[1].operation);
    dt_wasm_stop(&p);
    dt_wasm_limits.max_output_bytes = usual_output;

    dt_wasm_start(&p, artifact, true, epoch++);
    CHECK(dt_wasm_init(&p, "sampling interval\n"
                           "minimum_interval 1\n"
                           "formats { bad pattern=\"'\" locale=en-US zone=UTC }\n") < 0 &&
          !p.table_count);
    dt_wasm_stop(&p);

    dt_wasm_start(&p, artifact, true, epoch++);
    CHECK(dt_wasm_init(&p,
                       "sampling interval\n"
                       "minimum_interval 1\n"
                       "formats { bad pattern=ss locale=en-US zone=UTC text_bytes=131072 }\n") ==
              -EMSGSIZE &&
          !p.table_count);
    dt_wasm_stop(&p);

    struct gb_wasm_limits denied = dt_wasm_limits;
    denied.capabilities = 0;
    denied.address_bytes = denied.icu_bytes = denied.calendar_work = 0;
    struct gb_worker *unprivileged = nullptr;
    CHECK(!gb_worker_start(&unprivileged, dt_wasm_reactor, epoch++, dt_worker_bin, source, &denied,
                           test_deadline()));
    CHECK(dt_wasm_await(unprivileged, GB_WORKER_NOTICE_READY).status == -EPERM);
    CHECK(dt_wasm_await(unprivileged, GB_WORKER_NOTICE_CLOSED).status == -EPERM &&
          !gb_worker_destroy(&unprivileged));

    CHECK(!close(source) && !close(artifact) && !gb_reactor_destroy(&dt_wasm_reactor));
}

/* ========================================================================== *
 * 2. Configured broker + calendar + ambient live suite                       *
 * ========================================================================== */

static struct gb_reactor *dt_prov_reactor;
static struct gb_services *dt_prov_services;
static struct gb_configured_module *dt_prov_module;

static void dt_prov_progress(uint64_t end)
{
    CHECK(test_now() < end && !gb_configured_progress(dt_prov_module) &&
          !gb_services_progress(dt_prov_services));
    struct gb_service_result event;
    int got;
    while ((got = gb_services_next(dt_prov_services, &event)) > 0) {
        int r = gb_configured_deliver(dt_prov_module, &event);
        CHECK(!r || r == -EAGAIN);
        if (r) {
            CHECK(!gb_services_defer(dt_prov_services, event.owner, event.capability,
                                     event.operation));
            break;
        }
    }
    CHECK(got >= 0);
    uint64_t wake = end;
    CHECK(!gb_configured_wait_deadline(dt_prov_module, wake, &wake) &&
          !gb_services_wait_deadline(dt_prov_services, wake, &wake));
    uint64_t inspect = test_now() + 1'000'000;
    if (inspect < wake)
        wake = inspect;
    struct gb_io_event events[32];
    size_t count;
    CHECK(!gb_reactor_poll(dt_prov_reactor, events, 32, wake, &count));
    for (size_t i = 0; i < count; ++i)
        CHECK(!gb_event_dispatch(&events[i]));
    publication_check(dt_prov_module);
}

static void dt_prov_healthy(struct gb_model *model)
{
    CHECK(gb_model_rows(model) == 1 && !dt_model_number(model, "error") &&
          dt_model_number(model, "generation"));
    struct gb_model_value stale = dt_model_field(model, "stale"),
                          future = dt_model_field(model, "future");
    CHECK(stale.present && stale.kind == GB_VALUE_BOOL && !stale.boolean && future.present &&
          future.kind == GB_VALUE_BOOL && !future.boolean &&
          !dt_model_field(model, "error_at").present);
}

static void dt_prov_clock_text(struct gb_model *model)
{
    dt_prov_healthy(model);
    uint64_t at = dt_model_number(model, "sampled_at");
    time_t seconds = (time_t)(at / 1'000'000'000);
    struct tm calendar;
    CHECK(gmtime_r(&seconds, &calendar));
    char expected[32];
    CHECK(snprintf(expected, sizeof(expected), "%02d:%02d:%02d.%09u", calendar.tm_hour,
                   calendar.tm_min, calendar.tm_sec, (unsigned)(at % 1'000'000'000)) == 18);
    dt_model_text_eq(model, expected);
}

static void dt_prov_isolated_vm(void)
{
    CHECK(!geteuid());
    struct utsname system;
    CHECK(!uname(&system) && !strncmp(system.release, "6.18.", 5));
    int fd = open("/sys/class/dmi/id/product_serial", O_RDONLY | O_CLOEXEC);
    char serial[64] = {};
    CHECK(fd >= 0 && read(fd, serial, sizeof(serial) - 1) > 0 && !close(fd) &&
          !strcmp(serial, "gaybar-kernel-qualification\n"));
}

static void dt_prov_submit_calendar_offset(const char *key, int64_t val, uint64_t end)
{
    uint8_t image[256];
    const char name[] = "calendar_offset";
    gb_put_u32(image, sizeof(name) - 1);
    memcpy(image + 4, name, sizeof(name) - 1);
    uint64_t bits = 0;
    memcpy(&bits, &val, sizeof(bits));
    const struct gb_config_value nodes[2] = {{.kind = GB_CONFIG_TABLE, .children = {1, 1}},
                                             {.key = {(const uint8_t *)key, (uint32_t)strlen(key)},
                                              .bits = bits,
                                              .kind = GB_CONFIG_I64}};
    uint32_t cfg_len = 0;
    struct gb_config_error cfg_err;
    CHECK(!gb_config_encode(image + 4 + sizeof(name) - 1, sizeof(image) - 4 - sizeof(name) + 1,
                            nodes, 2, 0, &cfg_len, &cfg_err));
    struct gb_action action;
    CHECK(!gb_action_open(&action, (struct gb_bytes){image, 4 + sizeof(name) - 1 + cfg_len}));
    struct gb_configured_status state;
    CHECK(!gb_configured_status(dt_prov_module, &state));
    struct gb_action_handle handle;
    CHECK(!gb_configured_action_submit_borrowed(dt_prov_module, state.provider_epoch, &action,
                                                &handle));
    for (;;) {
        dt_prov_progress(end);
        struct gb_action_result result;
        int r = gb_configured_action_status(dt_prov_module, handle, &result);
        CHECK(!r || r == -EINPROGRESS);
        if (!r) {
            CHECK(result.outcome == GB_ACTION_SUCCEEDED && !result.status &&
                  !gb_configured_action_release(dt_prov_module, handle));
            break;
        }
    }
}

static void dt_prov_write_text_atomic(const char *tmp_path, const char *dst_path,
                                      const char *content)
{
    int fd = open(tmp_path, O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0600);
    size_t len = strlen(content);
    CHECK(fd >= 0 && write(fd, content, len) == (ssize_t)len && !close(fd) &&
          !rename(tmp_path, dst_path));
}

static bool dt_prov_has_suffix(struct gb_bytes s, const char *suf)
{
    size_t n = strlen(suf);
    return s.length >= n && !memcmp(s.data + s.length - n, suf, n);
}

static void dt_prov_verify_ambient_live(bool frame_mode)
{
    char etc_dir[] = "/tmp/gaybar-dt-ambient-etc-XXXXXX";
    char root_dir[] = "/tmp/gaybar-dt-ambient-root-XXXXXX";
    CHECK(mkdtemp(etc_dir) && mkdtemp(root_dir));
    char lt_path[256], lt_tmp[256], lc_path[256], lc_tmp[256];
    CHECK(snprintf(lt_path, sizeof(lt_path), "%s/localtime", etc_dir) > 0 &&
          snprintf(lt_tmp, sizeof(lt_tmp), "%s/localtime.tmp", etc_dir) > 0 &&
          snprintf(lc_path, sizeof(lc_path), "%s/locale.conf", etc_dir) > 0 &&
          snprintf(lc_tmp, sizeof(lc_tmp), "%s/locale.conf.tmp", etc_dir) > 0);
    CHECK(!symlink("/usr/share/zoneinfo/Europe/London", lt_path));
    dt_prov_write_text_atomic(lc_tmp, lc_path, "LANG=de_DE.UTF-8\n");

    int root = open(root_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    uint64_t footprint;
    CHECK(root >= 0 && !gb_address_space_current(&footprint));
    char source[4096];
    int length = snprintf(
        source, sizeof(source),
        "schema 1\n"
        "provider p module=\"%s\" {\n"
        "    (array)imports bar.calendar\n"
        "    limits memory_pages=128 pending_events=8 input_bytes=\"64KiB\" output_bytes=\"64KiB\" "
        "address_space_bytes=\"%" PRIu64 "B\" icu_heap_bytes=\"16MiB\"\n"
        "    grants {\n"
        "        time kind=clock { config allocation_bytes=\"64KiB\" timezone=#true locale=#true "
        "}\n"
        "        changes kind=clock { config allocation_bytes=\"64KiB\" timezone=#true "
        "locale=#true }\n"
        "        %s\n"
        "    }\n"
        "    config work=4 { %s\n"
        "        calendar first_day=locale\n"
        "        formats {\n"
        "            fast pattern=VV text_bytes=128\n"
        "            constant pattern=EEEE text_bytes=128\n"
        "            empty pattern=\"\" text_bytes=0\n"
        "        }\n"
        "    }\n"
        "}\n"
        "view main type=text text=ambient\n"
        "output view=main\n",
        dt_module_path, footprint + (UINT64_C(512) << 20),
        frame_mode ? "frames kind=frame { config allocation_bytes=\"64KiB\" max_bytes=\"4KiB\" }\n"
                   : "",
        frame_mode ? "sampling frame" : "sampling interval\nminimum_interval \"20ms\"");
    CHECK(length > 0 && (size_t)length < sizeof(source));

    publication_peer = (struct publication_peer){};
    publication_start();
    struct gb_schema_error error;
    int fd;
    CHECK(!gb_declarations_prepare_file(&fd, (struct gb_bytes){(uint8_t *)source, (uint32_t)length},
                                        1 << 24, &error));
    struct gb_declarations *declarations;
    CHECK(!gb_declarations_map_trusted(&declarations, fd, 1 << 24) && !close(fd));
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(!gb_reactor_create(&dt_prov_reactor, &config, &diagnostic) &&
          !gb_services_create(&dt_prov_services, dt_prov_reactor));
    struct gb_epoch_allocator epochs;
    gb_epoch_init(&epochs, 300);
    CHECK(!gb_services_clock_set_paths(dt_prov_services, &epochs, 1u << 20, lt_path, lc_path));
    uint64_t first;
    CHECK(!gb_epoch_reserve(&epochs, frame_mode ? 8 : 7, &first));
    uint64_t end = test_now() + 20'000'000'000;
    struct gb_configured_options options = {.compiler = dt_compiler_bin,
                                            .pacing = &publication_peer.registry,
                                            .pacing_bytes = 1 << 20,
                                            .worker = dt_worker_bin,
                                            .preparer = dt_preparer_bin,
                                            .epochs = &epochs,
                                            .config_directory = root,
                                            .bundle_directory = -1,
                                            .cache_directory = dt_shared_cache_fd,
                                            .file_parallelism = 2,
                                            .allocation_budget = 1 << 20,
                                            .service_budget = 1 << 20,
                                            .first_epoch = first,
                                            .deadline_ns = end};
    CHECK(!gb_configured_start(&dt_prov_module, dt_prov_reactor, dt_prov_services, declarations, 0,
                               &options));

    uint64_t gen0 = 0;
    for (;;) {
        dt_prov_progress(end);
        struct gb_configured_status st;
        CHECK(!gb_configured_status(dt_prov_module, &st) && !st.error &&
              !st.module.provider.fatal_error);
        struct gb_model *zid = nullptr, *wday = nullptr, *hdr = nullptr;
        if (!gb_configured_get_model(dt_prov_module, GB_BYTES_LITERAL("fast"), &zid) &&
            !gb_configured_get_model(dt_prov_module, GB_BYTES_LITERAL("constant"), &wday) &&
            !gb_configured_get_model(dt_prov_module, GB_BYTES_LITERAL("calendar_header"), &hdr)) {
            dt_prov_healthy(zid);
            dt_prov_healthy(wday);
            dt_model_text_eq(zid, "Europe/London");
            struct gb_model_value wv = dt_model_field(wday, "text");
            CHECK(wv.present &&
                  (dt_prov_has_suffix(wv.text, "tag") || dt_prov_has_suffix(wv.text, "woch")));
            CHECK(dt_model_number(hdr, "first_day") == 1);
            gen0 = dt_model_number(zid, "generation");
            gb_model_release(zid);
            gb_model_release(wday);
            gb_model_release(hdr);
            break;
        }
        if (zid)
            gb_model_release(zid);
        if (wday)
            gb_model_release(wday);
        if (hdr)
            gb_model_release(hdr);
    }

    CHECK(!symlink("/usr/share/zoneinfo/America/New_York", lt_tmp) && !rename(lt_tmp, lt_path));
    dt_prov_write_text_atomic(lc_tmp, lc_path, "LANG=en_US.UTF-8\n");

    uint64_t hints = 0;
    for (;;) {
        if (frame_mode)
            CHECK(!gb_pacing_output_update(&publication_peer.outputs[0], ++hints, true));
        dt_prov_progress(end);
        struct gb_configured_status st;
        CHECK(!gb_configured_status(dt_prov_module, &st) && !st.error &&
              !st.module.provider.fatal_error);
        struct gb_model *zid = nullptr, *wday = nullptr, *hdr = nullptr;
        if (!gb_configured_get_model(dt_prov_module, GB_BYTES_LITERAL("fast"), &zid) &&
            !gb_configured_get_model(dt_prov_module, GB_BYTES_LITERAL("constant"), &wday) &&
            !gb_configured_get_model(dt_prov_module, GB_BYTES_LITERAL("calendar_header"), &hdr)) {
            struct gb_model_value zv = dt_model_field(zid, "text"),
                                  wv = dt_model_field(wday, "text");
            bool updated = zv.present && zv.text.length == strlen("America/New_York") &&
                           !memcmp(zv.text.data, "America/New_York", zv.text.length) &&
                           wv.present && dt_prov_has_suffix(wv.text, "day") &&
                           dt_model_number(hdr, "first_day") == 7;
            if (updated) {
                dt_prov_healthy(zid);
                dt_prov_healthy(wday);
                CHECK(dt_model_number(zid, "generation") > gen0);
                gb_model_release(zid);
                gb_model_release(wday);
                gb_model_release(hdr);
                break;
            }
            gb_model_release(zid);
            gb_model_release(wday);
            gb_model_release(hdr);
        } else {
            if (zid)
                gb_model_release(zid);
            if (wday)
                gb_model_release(wday);
            if (hdr)
                gb_model_release(hdr);
        }
    }

    CHECK(!gb_configured_stop(dt_prov_module));
    for (;;) {
        dt_prov_progress(end);
        struct gb_configured_status st;
        struct gb_service_stats stats;
        CHECK(!gb_configured_status(dt_prov_module, &st) &&
              !gb_services_stats(dt_prov_services, &stats));
        if (st.closed && !stats.clock_pending)
            break;
    }
    publication_release();
    CHECK(!gb_configured_destroy(&dt_prov_module) && !gb_services_destroy(&dt_prov_services) &&
          !gb_reactor_destroy(&dt_prov_reactor));
    publication_stop();
    gb_declarations_destroy(&declarations);

    gb_test_wipe_dir(root);
    CHECK(!close(root) && !rmdir(root_dir));
    CHECK(!unlink(lt_path) && !unlink(lc_path) && !rmdir(etc_dir));
}

static void dt_prov_verify_calendar_models(uint64_t end)
{
    struct gb_model *grid = nullptr, *hdr = nullptr;
    for (;;) {
        if (!gb_configured_get_model(dt_prov_module, GB_BYTES_LITERAL("calendar"), &grid) &&
            !gb_configured_get_model(dt_prov_module, GB_BYTES_LITERAL("calendar_header"), &hdr))
            break;
        if (grid) {
            gb_model_release(grid);
            grid = nullptr;
        }
        dt_prov_progress(end);
    }
    CHECK(gb_model_rows(grid) == 42 && gb_model_rows(hdr) == 1 && gb_model_row_id(hdr, 0) == 0);
    CHECK(dt_model_number(hdr, "first_day") == 1 && !dt_model_number(hdr, "error"));
    struct gb_model_value off0 = dt_model_field(hdr, "month_offset");
    CHECK(off0.present && off0.kind == GB_VALUE_F64 && off0.real == 0.0);
    uint64_t base_year = dt_model_number(hdr, "year"), base_month = dt_model_number(hdr, "month");
    CHECK(base_year >= 1970 && base_month >= 1 && base_month <= 12);
    unsigned today_count = 0, in_month_count = 0;
    uint32_t col_in, col_today, col_wd, col_reg, col_out;
    CHECK(!gb_model_find_column(grid, GB_BYTES_LITERAL("in_month"), &col_in) &&
          !gb_model_find_column(grid, GB_BYTES_LITERAL("is_today"), &col_today) &&
          !gb_model_find_column(grid, GB_BYTES_LITERAL("weekday"), &col_wd) &&
          !gb_model_find_column(grid, GB_BYTES_LITERAL("regular_in_month"), &col_reg) &&
          !gb_model_find_column(grid, GB_BYTES_LITERAL("out_of_month"), &col_out));
    for (uint32_t r = 0; r < 42; ++r) {
        struct gb_model_value vin, vtod, vwd, vreg, vout;
        CHECK(!gb_model_get(grid, r, col_in, &vin) && vin.present &&
              !gb_model_get(grid, r, col_today, &vtod) && vtod.present &&
              !gb_model_get(grid, r, col_wd, &vwd) && vwd.present &&
              !gb_model_get(grid, r, col_reg, &vreg) && vreg.present &&
              !gb_model_get(grid, r, col_out, &vout) && vout.present);
        CHECK(vreg.boolean == (vin.boolean && !vtod.boolean) &&
              vout.boolean == (!vin.boolean && !vtod.boolean) &&
              (unsigned)vtod.boolean + (unsigned)vreg.boolean + (unsigned)vout.boolean == 1u);
        in_month_count += vin.boolean;
        today_count += vtod.boolean;
        if (r == 0)
            CHECK(vwd.integer == 1);
    }
    CHECK(in_month_count >= 28 && in_month_count <= 31 && today_count == 1);
    gb_model_release(grid);
    gb_model_release(hdr);

    dt_prov_submit_calendar_offset("delta", 1, end);
    for (;;) {
        dt_prov_progress(end);
        CHECK(!gb_configured_get_model(dt_prov_module, GB_BYTES_LITERAL("calendar_header"), &hdr));
        struct gb_model_value off1 = dt_model_field(hdr, "month_offset");
        if (off1.present && off1.real == 1.0)
            break;
        gb_model_release(hdr);
    }
    uint64_t exp_m = base_month == 12 ? 1 : base_month + 1;
    uint64_t exp_y = base_month == 12 ? base_year + 1 : base_year;
    CHECK(dt_model_number(hdr, "month") == exp_m && dt_model_number(hdr, "year") == exp_y);
    gb_model_release(hdr);

    dt_prov_submit_calendar_offset("delta", -2, end);
    for (;;) {
        dt_prov_progress(end);
        CHECK(!gb_configured_get_model(dt_prov_module, GB_BYTES_LITERAL("calendar_header"), &hdr));
        struct gb_model_value off_neg = dt_model_field(hdr, "month_offset");
        if (off_neg.present && off_neg.real == -1.0)
            break;
        gb_model_release(hdr);
    }
    uint64_t prev_m = base_month == 1 ? 12 : base_month - 1;
    uint64_t prev_y = base_month == 1 ? base_year - 1 : base_year;
    CHECK(dt_model_number(hdr, "month") == prev_m && dt_model_number(hdr, "year") == prev_y);
    gb_model_release(hdr);

    dt_prov_submit_calendar_offset("offset", 0, end);
    for (;;) {
        dt_prov_progress(end);
        CHECK(!gb_configured_get_model(dt_prov_module, GB_BYTES_LITERAL("calendar_header"), &hdr));
        struct gb_model_value off_zero = dt_model_field(hdr, "month_offset");
        if (off_zero.present && off_zero.real == 0.0)
            break;
        gb_model_release(hdr);
    }
    CHECK(dt_model_number(hdr, "month") == base_month && dt_model_number(hdr, "year") == base_year);
    gb_model_release(hdr);
}

static void dt_prov_clock_step(time_t seconds, struct gb_model **last, uint64_t end)
{
    uint64_t generation = dt_model_number(*last, "generation"),
             before = dt_model_number(*last, "sampled_at");
    struct timespec now;
    CHECK(!clock_gettime(CLOCK_REALTIME, &now));
    now.tv_sec += seconds;
    CHECK(!clock_settime(CLOCK_REALTIME, &now));
    for (;;) {
        dt_prov_progress(end);
        struct gb_configured_status status;
        CHECK(!gb_configured_status(dt_prov_module, &status) && !status.error &&
              !status.module.provider.fatal_error);
        struct gb_model *model;
        CHECK(!gb_configured_get_model(dt_prov_module, GB_BYTES_LITERAL("fast"), &model));
        dt_prov_clock_text(model);
        if (dt_model_number(model, "generation") > generation) {
            uint64_t at = dt_model_number(model, "sampled_at");
            CHECK(seconds > 0 ? at > before : at < before);
            struct gb_model *constant, *empty;
            CHECK(
                !gb_configured_get_model(dt_prov_module, GB_BYTES_LITERAL("constant"), &constant) &&
                !gb_configured_get_model(dt_prov_module, GB_BYTES_LITERAL("empty"), &empty));
            CHECK(dt_model_number(constant, "generation") == dt_model_number(model, "generation") &&
                  dt_model_number(empty, "generation") == dt_model_number(model, "generation") &&
                  dt_model_number(constant, "sampled_at") == at &&
                  dt_model_number(empty, "sampled_at") == at);
            dt_model_text_eq(constant, "steady");
            dt_model_text_eq(empty, "");
            gb_model_release(constant);
            gb_model_release(empty);
            gb_model_release(*last);
            *last = model;
            return;
        }
        gb_model_release(model);
    }
}

static void dt_prov_run_mode(bool one_credit, bool frame_mode, bool calendar_mode, bool steps)
{
    publication_peer = (struct publication_peer){};
    publication_start();
    struct timespec original = {}, boot_start = {};
    if (steps) {
        dt_prov_isolated_vm();
        CHECK(!clock_gettime(CLOCK_REALTIME, &original) &&
              !clock_gettime(CLOCK_BOOTTIME, &boot_start));
    }
    char directory[] = "/tmp/gaybar-datetime-provider-XXXXXX";
    CHECK(mkdtemp(directory));
    int root = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    uint64_t footprint;
    CHECK(root >= 0 && !gb_address_space_current(&footprint));
    char source[4096];
    int length = snprintf(
        source, sizeof(source),
        "schema 1\n"
        "provider p module=\"%s\" { (array)imports bar.calendar; limits memory_pages=128 "
        "pending_events=%u input_bytes=\"8KiB\" output_bytes=\"64KiB\" "
        "address_space_bytes=\"%" PRIu64 "B\" icu_heap_bytes=\"16MiB\"\n"
        "grants { time kind=clock { config allocation_bytes=\"4KiB\" }; changes kind=clock { "
        "config allocation_bytes=\"4KiB\" }; %s }\n"
        "config work=1 { %s\n"
        "%s\n"
        "formats { fast pattern=\"HH:mm:ss.SSSSSSSSS\" locale=en-US zone=UTC text_bytes=64; "
        "constant pattern=\"'steady'\" locale=fr-FR zone=\"Europe/Paris\" text_bytes=64; empty "
        "pattern=\"\" locale=ja-JP zone=\"Asia/Tokyo\" text_bytes=0; slow pattern=yyyy "
        "locale=en-US zone=UTC text_bytes=16 } } }\n"
        "view main type=text text=datetime\n"
        "output view=main\n",
        dt_module_path, one_credit ? 1u : 8u, footprint + (UINT64_C(512) << 20),
        frame_mode ? "frames kind=frame { config allocation_bytes=\"64KiB\" max_bytes=\"4KiB\" }\n"
                   : "",
        frame_mode ? "sampling frame\n"
                   : "sampling interval\n"
                     "minimum_interval \"20ms\"\n",
        calendar_mode ? "calendar locale=en-GB zone=UTC first_day=monday\n" : "");
    CHECK(length > 0 && (size_t)length < sizeof(source));
    struct gb_schema_error error;
    int fd;
    CHECK(!gb_declarations_prepare_file(&fd, (struct gb_bytes){(uint8_t *)source, (uint32_t)length},
                                        1 << 24, &error));
    struct gb_declarations *declarations;
    CHECK(!gb_declarations_map_trusted(&declarations, fd, 1 << 24) && !close(fd));
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(!gb_reactor_create(&dt_prov_reactor, &config, &diagnostic) &&
          !gb_services_create(&dt_prov_services, dt_prov_reactor));
    struct gb_epoch_allocator epochs;
    gb_epoch_init(&epochs, 100);
    uint64_t first;
    CHECK(!gb_epoch_reserve(&epochs, frame_mode ? 7 : 6, &first));
    uint64_t end = test_now() + 20'000'000'000;
    struct gb_configured_options options = {.compiler = dt_compiler_bin,
                                            .pacing = &publication_peer.registry,
                                            .pacing_bytes = 1 << 20,
                                            .worker = dt_worker_bin,
                                            .preparer = dt_preparer_bin,
                                            .epochs = &epochs,
                                            .config_directory = root,
                                            .bundle_directory = -1,
                                            .cache_directory = dt_shared_cache_fd,
                                            .file_parallelism = 2,
                                            .allocation_budget = 1 << 20,
                                            .service_budget = 1 << 20,
                                            .first_epoch = first,
                                            .deadline_ns = end};
    CHECK(!gb_configured_start(&dt_prov_module, dt_prov_reactor, dt_prov_services, declarations, 0,
                               &options));
    struct gb_model *constant = nullptr, *empty = nullptr, *last = nullptr;
    uint64_t last_at = 0, last_generation = 0;
    uint64_t hints = 0, consumed_hint = 0;
    unsigned updates = 0;
    while (updates < 4) {
        dt_prov_progress(end);
        struct gb_configured_status status;
        CHECK(!gb_configured_status(dt_prov_module, &status));
        if (status.error || status.module.provider.fatal_error) {
            struct gb_wasm_error detail = {};
            (void)gb_configured_diagnostic(dt_prov_module, &detail);
            fprintf(stderr, "datetime failed: error=%d fatal=%d guest=%d %s\n", status.error,
                    status.module.provider.fatal_error, detail.guest_status, detail.detail);
        }
        CHECK(!status.error && !status.module.provider.fatal_error &&
              !status.module.provider.reported_error);
        struct gb_model *model;
        int r = gb_configured_get_model(dt_prov_module, GB_BYTES_LITERAL("fast"), &model);
        CHECK(!r || r == -ENOENT);
        if (r)
            continue;
        dt_prov_clock_text(model);
        uint64_t at = dt_model_number(model, "sampled_at"),
                 generation = dt_model_number(model, "generation");
        if (!last) {
            CHECK(
                !gb_configured_get_model(dt_prov_module, GB_BYTES_LITERAL("constant"), &constant) &&
                !gb_configured_get_model(dt_prov_module, GB_BYTES_LITERAL("empty"), &empty));
            dt_prov_healthy(constant);
            dt_prov_healthy(empty);
            dt_model_text_eq(constant, "steady");
            dt_model_text_eq(empty, "");
            CHECK(dt_model_number(constant, "sampled_at") == at &&
                  dt_model_number(empty, "sampled_at") == at);
        }
        if (!last || at != last_at || generation != last_generation) {
            if (last && generation == last_generation) {
                CHECK(at >= last_at);
                CHECK(frame_mode ? hints > consumed_hint : at - last_at >= 20'000'000);
            }
            ++updates;
            last_at = at;
            last_generation = generation;
            gb_model_release(last);
            last = model;
            consumed_hint = hints;
            if (frame_mode && updates < 4)
                CHECK(!gb_pacing_output_update(&publication_peer.outputs[0], ++hints, true));
        } else {
            gb_model_release(model);
        }
    }
    struct gb_model *unchanged;
    CHECK(!gb_configured_get_model(dt_prov_module, GB_BYTES_LITERAL("constant"), &unchanged));
    if (dt_model_number(unchanged, "generation") == dt_model_number(constant, "generation"))
        CHECK(unchanged == constant);
    gb_model_release(unchanged);
    if (calendar_mode)
        dt_prov_verify_calendar_models(end);
    if (steps) {
        dt_prov_clock_step(60, &last, end);
        dt_prov_clock_step(-120, &last, end);
    }
    CHECK(!gb_configured_stop(dt_prov_module));
    for (;;) {
        dt_prov_progress(end);
        struct gb_configured_status status;
        struct gb_service_stats stats;
        CHECK(!gb_configured_status(dt_prov_module, &status) &&
              !gb_services_stats(dt_prov_services, &stats));
        if (status.closed && !stats.clock_pending)
            break;
    }
    publication_release();
    CHECK(!gb_configured_destroy(&dt_prov_module) && !gb_services_destroy(&dt_prov_services) &&
          !gb_reactor_destroy(&dt_prov_reactor));
    publication_stop();
    dt_prov_clock_text(last);
    dt_model_text_eq(constant, "steady");
    dt_model_text_eq(empty, "");
    gb_model_release(last);
    gb_model_release(constant);
    gb_model_release(empty);
    gb_declarations_destroy(&declarations);
    gb_test_wipe_dir(root);
    CHECK(!close(root) && !rmdir(directory));

    if (calendar_mode)
        dt_prov_verify_ambient_live(frame_mode);

    if (steps) {
        struct timespec boot_end;
        CHECK(!clock_gettime(CLOCK_BOOTTIME, &boot_end));
        original.tv_sec += boot_end.tv_sec - boot_start.tv_sec;
        original.tv_nsec += boot_end.tv_nsec - boot_start.tv_nsec;
        if (original.tv_nsec < 0) {
            original.tv_nsec += 1'000'000'000;
            --original.tv_sec;
        }
        if (original.tv_nsec >= 1'000'000'000) {
            original.tv_nsec -= 1'000'000'000;
            ++original.tv_sec;
        }
        CHECK(!clock_settime(CLOCK_REALTIME, &original));
    }
}

/* ========================================================================== *
 * 3. Dashboard consumer pacing boundary (dashboard_pacing_test)              *
 * ========================================================================== */

#include "app/dashboard.c"

static struct gb_dashboard *dt_dash;
static struct gb_reactor *dt_dash_reactor;
static uint64_t dt_dash_deadline;
static const char *dt_dash_phase = "initial consumer";
static struct gb_dashboard_view *dt_dash_inspected;

static void dt_dash_turn(void)
{
    uint64_t now = test_now();
    int progress = gb_dashboard_progress(dt_dash);
    if (now >= dt_dash_deadline || progress < 0) {
        struct gb_scopes_status status;
        CHECK(!gb_scopes_status(dt_dash->scopes, &status));
        fprintf(stderr,
                "%s: progress=%d late=%u instances=%" PRIu64 " notices=%" PRIu64
                " runnable=%u view=%u/%u/%u/%u acknowledgments=%u/%u\n",
                dt_dash_phase, progress, now >= dt_dash_deadline, status.instances, status.notices,
                status.runnable, dt_dash_inspected && dt_dash_inspected->dirty,
                dt_dash_inspected && dt_dash_inspected->building_view,
                dt_dash_inspected && dt_dash_inspected->building_text,
                dt_dash_inspected && dt_dash_inspected->acknowledging,
                dt_dash_inspected ? dt_dash_inspected->acknowledgment_cursor : 0,
                dt_dash_inspected ? dt_dash_inspected->acknowledgment_count : 0);
    }
    CHECK(now < dt_dash_deadline && progress >= 0);
    uint64_t wake = test_now() + 1'000'000;
    CHECK(!gb_dashboard_wait_deadline(dt_dash, wake, &wake));
    struct gb_io_event events[32];
    size_t count;
    CHECK(!gb_reactor_poll(dt_dash_reactor, events, 32, wake, &count));
    for (size_t i = 0; i < count; ++i) {
        int r = gb_dashboard_dispatch(dt_dash, &events[i]);
        CHECK(!r || r == -ENOENT);
        if (r == -ENOENT)
            CHECK(!gb_event_dispatch(&events[i]));
    }
}

static struct gb_declarations *dt_dash_configuration(const char *module)
{
    uint64_t footprint;
    CHECK(!gb_address_space_current(&footprint));
    char *text = nullptr;
    size_t length;
    FILE *f = open_memstream(&text, &length);
    CHECK(f);
    fprintf(f,
            "schema 1\n"
            "provider p module=\"%s\" start=on-demand {\n"
            "    (array)imports bar.calendar\n"
            "    limits memory_pages=128 pending_events=1 input_bytes=\"8KiB\" "
            "output_bytes=\"64KiB\" address_space_bytes=\"%" PRIu64 "B\"\n"
            "    grants {\n"
            "        time kind=clock { config allocation_bytes=\"4KiB\" }\n"
            "        changes kind=clock { config allocation_bytes=\"4KiB\" }\n"
            "    }\n"
            "    config sampling=interval minimum_interval=\"20ms\" work=1 {\n"
            "        formats {\n"
            "            fast pattern=ss.SSSSSSSSS locale=en-US zone=UTC text_bytes=64\n"
            "            constant pattern=\"'steady'\" locale=en-US zone=UTC text_bytes=64\n"
            "        }\n"
            "    }\n"
            "}\n",
            module, footprint + (UINT64_C(512) << 20));
    for (unsigned i = 0; i < 16; ++i)
        fprintf(f,
                "view \"unused%u\" type=text format=\"{text}\" { source provider=p "
                "table=\"unused%u\" row=0 }\n",
                i, i);
    fputs("view main layout=row {\n"
          "    text format=\"{text}\" { source provider=p table=fast row=0 }\n"
          "    text format=\"{text}\" { source provider=p table=constant row=0 }\n"
          "}\n"
          "output view=main\n",
          f);
    CHECK(!fclose(f) && length <= UINT32_MAX);
    struct gb_schema_error error;
    int fd;
    int r = gb_declarations_prepare_file(&fd, (struct gb_bytes){(uint8_t *)text, (uint32_t)length},
                                         1 << 24, &error);
    if (r)
        fprintf(stderr, "configuration %d: %s\n", r, error.message);
    CHECK(!r);
    struct gb_declarations *declarations;
    CHECK(!gb_declarations_map_trusted(&declarations, fd, 1 << 24) && !close(fd));
    free(text);
    return declarations;
}

static uint32_t dt_dash_root_view(const struct gb_declarations *d)
{
    for (uint32_t i = 0; i < gb_declarations_view_count(d); ++i) {
        struct gb_config_value value;
        CHECK(!gb_config_get(gb_declarations_input(d), gb_declarations_view(d, i)->source, &value));
        if (value.key.length == 4 && !memcmp(value.key.data, "main", 4))
            return i;
    }
    CHECK(false);
    return 0;
}

static uint32_t dt_dash_slot(const char *name)
{
    for (uint32_t i = 0; i < dt_dash->active->source_count; ++i)
        if (dt_dash->active->sources[i].name.length == strlen(name) &&
            !memcmp(dt_dash->active->sources[i].name.data, name, strlen(name)))
            return i;
    CHECK(false);
    return 0;
}

static uint64_t dt_dash_version(struct observation *o)
{
    struct gb_pacing_capture token;
    CHECK(!gb_pacing_capture(&o->subscription.binding, &token));
    return token.model.version;
}

static void dt_dash_settle_view(struct gb_dashboard_view *v)
{
    for (unsigned i = 0;; ++i) {
        CHECK(i < 100000);
        int r = gb_dashboard_view_progress(v, 1);
        CHECK(r >= 0);
        if (!r)
            return;
    }
}

static void dt_dash_run(void)
{
    char directory[] = "/tmp/gaybar-dashboard-pacing-XXXXXX";
    CHECK(mkdtemp(directory));
    int root = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(root >= 0);
    struct gb_declarations *declarations = dt_dash_configuration(dt_module_path);
    struct gb_ring_config ring = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(!gb_reactor_create(&dt_dash_reactor, &ring, &diagnostic));
    struct gb_epoch_allocator epochs;
    gb_epoch_init(&epochs, 1000);
    struct gb_dashboard_options options = {
        .modules = {.compiler = dt_compiler_bin,
                    .worker = dt_worker_bin,
                    .preparer = dt_preparer_bin,
                    .epochs = &epochs,
                    .config_directory = root,
                    .bundle_directory = -1,
                    .cache_directory = dt_shared_cache_fd,
                    .file_parallelism = 2,
                    .allocation_budget = 1 << 20,
                    .service_budget = 1 << 20},
        .module_budget = {.instances = 8, .service_bytes = 1 << 24, .wasm_bytes = 1 << 28},
        .registry_bytes = 1 << 23,
        .view_bytes = 1 << 23,
        .text_bytes = 1 << 23,
        .output_bytes = 1 << 20,
        .starting_limit = 2,
        .timeout_ns = 10'000'000'000};
    CHECK(!gb_dashboard_start(&dt_dash, dt_dash_reactor, declarations, &epochs, &options));
    uint64_t context;
    CHECK(!gb_dashboard_output_open(dt_dash, &context));
    struct gb_output_effective effective = {.owner = declarations,
                                            .view = dt_dash_root_view(declarations)};
    struct gb_dashboard_view *v;
    CHECK(!gb_dashboard_view_create(&v, dt_dash, context, &effective, nullptr, nullptr));
    dt_dash_inspected = v;
    dt_dash_deadline = test_now() + 30'000'000'000;
    while (!v->acknowledging || v->acknowledgment_count != 2) {
        dt_dash_turn();
        CHECK(gb_dashboard_view_progress(v, 1) >= 0);
    }
    CHECK(dt_dash->active->source_count > 2);
    uint32_t fast = dt_dash_slot("fast"), constant = dt_dash_slot("constant");
    struct observation *a = &v->observations[fast], *b = &v->observations[constant];
    bool seen[2] = {};
    for (uint32_t i = 0; i < v->acknowledgment_count; ++i) {
        uint32_t index;
        memcpy(&index, (uint8_t *)v->inputs + (size_t)i * sizeof(index), sizeof(index));
        CHECK(index == fast || index == constant);
        unsigned which = index == fast ? 0u : 1u;
        CHECK(!seen[which]);
        seen[which] = true;
    }
    uint64_t captured = a->capture.model.version;
    dt_dash_phase = "provider replacement";
    while (dt_dash_version(a) == captured)
        dt_dash_turn();
    uint64_t current = dt_dash_version(a), stable = dt_dash_version(b);
    while (v->acknowledging) {
        uint32_t before = v->acknowledgment_cursor;
        CHECK(gb_dashboard_view_progress(v, 1) == 1 && v->acknowledgment_cursor - before <= 1);
    }
    CHECK(v->dirty && a->subscription.binding.acknowledged != current &&
          b->subscription.binding.acknowledged == stable);
    dt_dash_settle_view(v);
    CHECK(a->subscription.binding.acknowledged == current &&
          b->subscription.binding.acknowledged == stable);
    for (unsigned i = 0; i < 3; ++i) {
        v->dirty = true;
        dt_dash_settle_view(v);
    }
    CHECK(!gb_scopes_retire(&a->lease));
    dt_dash_phase = "retained stopped provider";
    for (;;) {
        dt_dash_turn();
        CHECK(gb_dashboard_view_progress(v, 1) >= 0);
        struct gb_configured_status status;
        CHECK(!gb_scopes_instance_status(&a->lease, &status));
        if (status.closed && !v->dirty && !v->building_view && !v->building_text &&
            !v->acknowledging)
            break;
    }
    CHECK(!a->subscription.owner && !b->subscription.owner && !dt_dash->pacing.sources);
    struct gb_presentation_snapshot *last = gb_dashboard_view_capture(v);
    CHECK(last && gb_presentation_box_count(last));
    gb_presentation_snapshot_release(last);
    CHECK(!gb_dashboard_view_destroy(&v) && !gb_dashboard_output_close(dt_dash, context) &&
          !gb_dashboard_stop(dt_dash));
    dt_dash_inspected = nullptr;
    dt_dash_phase = "dashboard retirement";
    while (!gb_dashboard_closed(dt_dash))
        dt_dash_turn();
    CHECK(!gb_dashboard_destroy(&dt_dash) && !gb_reactor_destroy(&dt_dash_reactor));
    gb_declarations_destroy(&declarations);
    gb_test_wipe_dir(root);
    CHECK(!close(root) && !rmdir(directory));
}

int main(int argc, char **argv)
{
    CHECK(argc == 1 || (argc == 2 && !strcmp(argv[1], "--isolated-vm-clock-steps")));
    bool vm_steps = (argc == 2);

    gb_test_build_path(dt_compiler_bin, sizeof(dt_compiler_bin), "libexec/gaybar-compiler");
    gb_test_build_path(dt_worker_bin, sizeof(dt_worker_bin), "libexec/gaybar-worker");
    if (access(dt_worker_bin, X_OK) != 0)
        gb_test_build_path(dt_worker_bin, sizeof(dt_worker_bin), "gaybar-worker");
    gb_test_build_path(dt_preparer_bin, sizeof(dt_preparer_bin), "libexec/gaybar-prepare");
    char raw_wasm[PATH_MAX];
    gb_test_build_path(raw_wasm, sizeof(raw_wasm), "libexec/modules/datetime.wasm");
    char *resolved = realpath(raw_wasm, nullptr);
    CHECK(resolved && (size_t)snprintf(dt_module_path, sizeof(dt_module_path), "%s", resolved) <
                          sizeof(dt_module_path));
    free(resolved);

    char cache_holder[] = "/tmp/gaybar-dt-cache-XXXXXX";
    CHECK(mkdtemp(cache_holder));
    int holder_fd = open(cache_holder, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(holder_fd >= 0);
    dt_shared_cache_fd = gb_test_open_seeded_cache(holder_fd, "cache");

    if (vm_steps) {
        dt_prov_run_mode(true, false, false, true);
    } else {
        dt_wasm_run_all();
        dt_prov_run_mode(false, false, true, false);
        dt_prov_run_mode(true, false, false, false);
        dt_prov_run_mode(true, true, true, false);
        dt_dash_run();
    }

    gb_test_wipe_dir(dt_shared_cache_fd);
    CHECK(!close(dt_shared_cache_fd) && !unlinkat(holder_fd, "cache", AT_REMOVEDIR) &&
          !close(holder_fd) && !rmdir(cache_holder));

    puts("datetime provider: WAMR interpreter/AOT scheduling, 96-format invalidation, calendar "
         "month grids, live /etc/localtime + locale.conf flips, frame pacing and dashboard "
         "acknowledgment consumer passed");
    return 0;
}
