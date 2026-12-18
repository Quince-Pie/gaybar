#include "module/model_writer.h"
#include "module/sdk.h"
#include <stdlib.h>
#include <string.h>

enum { PAYLOAD = 200000 };
static struct gb_module_grant endpoint;
static struct gb_module_stream_connection connection;
static uint64_t read_operation = 3;
static uint32_t received;
static unsigned initial_requests;
static uint64_t wake_turns;
static bool cancel_seen, read_canceled, reading, written, closing, closed;
static int state(void)
{
    static const struct gb_column_spec columns[] = {
        {GB_BYTES_LITERAL("cancel_seen"), {}, GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("closed"), {}, GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("read_canceled"), {}, GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("received"), {}, GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("written"), {}, GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("wake_turns"), {}, GB_VALUE_U64, false}};
    struct gb_write_column fields[6];
    struct gb_model_writer writer;
    uint32_t length;
    uint8_t *bytes;
    int r = gb_model_size(columns, 6, 1, 0, &length);
    if (!r)
        r = gb_module_model(GB_BYTES_LITERAL("state"), length, &bytes);
    if (!r)
        r = gb_model_write_begin(&writer, bytes, length, columns, fields, 6, 1, 0,
                                 gb_module_monotonic(), connection.control);
    uint64_t values[] = {cancel_seen, closed, read_canceled, received, written, wake_turns};
    for (unsigned i = 0; !r && i < 6; ++i)
        r = gb_model_write_u64(&writer, 0, i, values[i]);
    return r;
}
static int send_large(void)
{
    struct gb_column_spec column = {GB_BYTES_LITERAL("text"), {}, GB_VALUE_TEXT, false};
    struct gb_write_column field;
    struct gb_model_writer writer;
    uint32_t length;
    uint8_t *bytes;
    int r = gb_model_size(&column, 1, 1, PAYLOAD, &length);
    if (!r)
        r = gb_module_model(GB_BYTES_LITERAL("bulk"), length, &bytes);
    if (!r)
        r = gb_model_write_begin(&writer, bytes, length, &column, &field, 1, 1, PAYLOAD,
                                 gb_module_monotonic(), connection.control);
    if (r)
        return r;
    uint8_t *text = malloc(PAYLOAD);
    if (!text)
        return -GB_ENOMEM;
    memset(text, 'q', PAYLOAD);
    r = gb_model_write_text(&writer, 0, 0, (struct gb_bytes){text, PAYLOAD});
    free(text);
    /* Exercise an SDK source span inside its output allocation across growth. */
    return r ? r
             : gb_module_stream_write(connection.write, 1, (struct gb_bytes){writer.text, PAYLOAD});
}
static int init(const struct gb_module_call *call)
{
    int r = gb_module_grant(call, GB_BYTES_LITERAL("network"), GB_CAP_ENDPOINT, &endpoint);
    return r ? r : gb_module_stream_open(endpoint.capability, 1);
}
static int events(const struct gb_module_call *call)
{
    int r = 0;
    wake_turns += call->header.records == 1;
    for (uint32_t i = 1; !r && i < call->header.records; ++i) {
        const struct gb_record_view *record = &call->records[i];
        if (record->kind == GB_EVENT_CANCEL) {
            struct gb_module_cancel_result result;
            r = gb_module_cancel_event(record, &result);
            if (!r && (result.capability != connection.read || result.operation != 2 ||
                       result.target != 1 || result.status))
                r = -GB_EPROTO;
            cancel_seen = true;
            continue;
        }
        struct gb_module_stream_result result;
        r = gb_module_stream_event(record, &result);
        if (r)
            break;
        if (result.kind == GB_EVENT_STREAM_OPEN) {
            if (connection.control || result.capability != endpoint.capability ||
                result.source != endpoint.source || result.status)
                return -GB_EPROTO;
            connection = result.connection;
        } else if (result.source != connection.control)
            r = -GB_EPROTO;
        else if (result.kind == GB_EVENT_STREAM_WRITE) {
            if (result.capability != connection.write || result.operation != 1 || result.status ||
                result.transferred != PAYLOAD)
                return -GB_EPROTO;
            written = true;
        } else if (result.kind == GB_EVENT_STREAM_READ) {
            if (result.capability != connection.read)
                return -GB_EPROTO;
            if (result.operation == 1) {
                if (result.status != -GB_ECANCELED || result.bytes.length)
                    return -GB_EPROTO;
                read_canceled = true;
            } else {
                if (!reading || result.operation + 1 != read_operation || result.status ||
                    !result.bytes.length || result.bytes.length > 3 - received)
                    return -GB_EPROTO;
                if (memcmp(result.bytes.data, &"OK\n"[received], result.bytes.length))
                    return -GB_EPROTO;
                received += result.bytes.length;
                reading = false;
            }
        } else if (result.kind == GB_EVENT_STREAM_CLOSE) {
            if (result.capability != connection.control || result.operation != 1 || result.status ||
                !closing)
                return -GB_EPROTO;
            closed = true;
        }
    }
    while (!r && initial_requests < 3 && gb_module_request_credits()) {
        r = initial_requests == 0   ? gb_module_stream_read(connection.read, 1)
            : initial_requests == 1 ? gb_module_cancel(connection.read, 2, 1)
                                    : send_large();
        if (!r)
            ++initial_requests;
    }
    if (!r && cancel_seen && read_canceled && !reading && received < 3) {
        if (gb_module_request_credits()) {
            r = gb_module_stream_read(connection.read, read_operation++);
            reading = !r;
        } else
            r = gb_module_more();
    }
    if (!r && written && received == 3 && !closing) {
        if (gb_module_request_credits()) {
            r = gb_module_stream_close(connection.control, 1);
            closing = !r;
        } else
            r = gb_module_more();
    }
    if (!r && initial_requests < 3)
        r = gb_module_more();
    return r ? r : state();
}
static int shutdown(const struct gb_module_call *call)
{
    (void)call;
    return 0;
}
const struct gb_module_hooks gb_module_hooks = {
    .init = init, .events = events, .shutdown = shutdown};
