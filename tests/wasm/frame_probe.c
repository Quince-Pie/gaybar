#include "module/model_writer.h"
#include "module/sdk.h"

static struct gb_module_grant frames;
static uint64_t issued, pending, generation, sampled[2], observed;
static uint64_t cookies[2];
static bool dirty[2] = {true, true};
static int publish_counter(uint32_t table)
{
    const struct gb_column_spec column = {GB_BYTES_LITERAL("value"), {}, GB_VALUE_U64, false};
    struct gb_bytes name = table ? GB_BYTES_LITERAL("zulu") : GB_BYTES_LITERAL("alpha");
    uint32_t length;
    int r = gb_model_size(&column, 1, 1, 0, &length);
    uint8_t *bytes;
    if (!r)
        r = gb_module_model(name, length, &bytes);
    struct gb_model_writer writer;
    struct gb_write_column field;
    if (!r)
        r = gb_model_write_begin(&writer, bytes, length, &column, &field, 1, 1, 0, observed,
                                 frames.source);
    if (!r)
        r = gb_model_write_id(&writer, 0, 0);
    if (!r)
        r = gb_model_write_u64(&writer, 0, 0, sampled[table] / 2);
    return r;
}
static int init(const struct gb_module_call *call)
{
    int r = gb_module_grant(call, GB_BYTES_LITERAL("frames"), GB_CAP_FRAME, &frames);
    /* Native IDs are assigned to new names in byte order, independently of
     * model record order. alpha=0, zulu=1. */
    if (!r)
        r = publish_counter(1);
    if (!r)
        r = publish_counter(0);
    return r ? r : gb_module_more();
}
static int events(const struct gb_module_call *call)
{
    for (uint32_t i = 1; i < call->header.records; ++i) {
        struct gb_module_frame_result result;
        int r = gb_module_frame_event(&call->records[i], &result);
        if (r)
            return r;
        if (!pending || result.operation != pending || result.capability != frames.capability)
            return -GB_EPROTO;
        pending = 0;
        if (result.status)
            return result.status;
        if (result.source != frames.source)
            return -GB_EPROTO;
        generation = result.batch.observation.generation;
        observed = result.batch.observation.monotonic_after;
        bool seen[2] = {};
        for (uint32_t j = 0; j < result.batch.count; ++j) {
            struct gb_frame_result_entry entry;
            r = gb_frame_result_entry(&result.batch, j, &entry);
            if (r)
                return r;
            if (entry.table >= 2 || seen[entry.table] || entry.tag != 100 + entry.table ||
                entry.cookie != cookies[entry.table] || entry.status)
                return -GB_EPROTO;
            seen[entry.table] = true;
            dirty[entry.table] = true;
            if (sampled[entry.table] == UINT64_MAX)
                return -GB_EOVERFLOW;
            if (!(++sampled[entry.table] % 2) && (r = publish_counter(entry.table)))
                return r;
        }
    }
    if (pending)
        return 0;
    uint32_t count = (uint32_t)dirty[0] + (uint32_t)dirty[1];
    if (!gb_module_request_credits() ||
        gb_module_output_available() <
            GB_RECORD_HEADER + GB_FRAME_REQUEST_HEADER + count * GB_FRAME_TARGET_BYTES)
        return gb_module_continue(true);
    if (issued == UINT64_MAX)
        return -GB_EOVERFLOW;
    uint64_t operation = issued + 1;
    struct gb_frame_target targets[2];
    uint32_t at = 0;
    for (uint32_t i = 0; i < 2; ++i)
        if (dirty[i])
            targets[at++] = (struct gb_frame_target){i, 100 + i, operation, 0};
    int r = gb_module_frame(frames.capability, operation, frames.source, generation,
                            issued ? GB_FRAME_PATCH : GB_FRAME_REPLACE, targets, count);
    if (!r) {
        for (uint32_t i = 0; i < count; ++i) {
            cookies[targets[i].table] = operation;
            dirty[targets[i].table] = false;
        }
        issued = pending = operation;
    }
    return r;
}
static int save(const struct gb_module_call *call)
{
    (void)call;
    uint8_t *bytes;
    int r = gb_module_record(GB_COMMAND_STATE, 0, 4, &bytes);
    if (!r)
        gb_put_u32(bytes, 0x31504647); /* GFP1: deliberately stateless test counter. */
    return r;
}
static int restore(const struct gb_module_call *call)
{
    return call->header.records == 2 && call->records[1].kind == GB_COMMAND_STATE &&
                   call->records[1].payload.length == 4 &&
                   gb_get_u32(call->records[1].payload.data) == 0x31504647
               ? 0
               : -GB_EPROTO;
}
static int shutdown(const struct gb_module_call *call)
{
    (void)call;
    return 0;
}
const struct gb_module_hooks gb_module_hooks = {
    .init = init, .events = events, .save = save, .restore = restore, .shutdown = shutdown};
