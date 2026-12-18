#include "module/model_writer.h"
#include "module/sdk.h"
#include <string.h>

static struct gb_module_grant endpoint, foreign;
static struct gb_module_stream_connection connections[2];
static bool ready_sent, reading, foreign_sent, denied, second_sent, sent[2], written[2], closing[2],
    closed[2];
static uint32_t received;
static uint64_t read_operation = 1;
static int state(void)
{
    static const struct gb_column_spec columns[] = {
        {GB_BYTES_LITERAL("closed"), {}, GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("opened"), {}, GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("peer_denied"), {}, GB_VALUE_U64, false}};
    struct gb_write_column fields[3];
    struct gb_model_writer writer;
    uint32_t length;
    uint8_t *bytes;
    int r = gb_model_size(columns, 3, 1, 0, &length);
    if (!r)
        r = gb_module_model(GB_BYTES_LITERAL("state"), length, &bytes);
    if (!r)
        r = gb_model_write_begin(&writer, bytes, length, columns, fields, 3, 1, 0,
                                 gb_module_monotonic(), connections[0].control);
    if (!r)
        r = gb_model_write_u64(&writer, 0, 0, (uint64_t)closed[0] + closed[1]);
    if (!r)
        r = gb_model_write_u64(&writer, 0, 1,
                               (uint64_t)!!connections[0].control + !!connections[1].control);
    if (!r)
        r = gb_model_write_u64(&writer, 0, 2, denied);
    return r;
}
static int init(const struct gb_module_call *call)
{
    int r = gb_module_grant(call, GB_BYTES_LITERAL("network"), GB_CAP_ENDPOINT, &endpoint);
    if (!r)
        r = gb_module_grant(call, GB_BYTES_LITERAL("foreign"), GB_CAP_ENDPOINT, &foreign);
    return r ? r : gb_module_stream_open(endpoint.capability, 1);
}
static int events(const struct gb_module_call *call)
{
    for (uint32_t i = 1; i < call->header.records; ++i) {
        struct gb_module_stream_result result;
        int r = gb_module_stream_event(&call->records[i], &result);
        if (r)
            return r;
        if (result.kind == GB_EVENT_STREAM_OPEN) {
            if (result.capability == foreign.capability) {
                if (!foreign_sent || result.operation != 1 || result.status != -GB_EPERM)
                    return -GB_EPROTO;
                denied = true;
            } else {
                if (result.capability != endpoint.capability || result.status ||
                    !result.operation || result.operation > 2 ||
                    connections[result.operation - 1].control)
                    return -GB_EPROTO;
                connections[result.operation - 1] = result.connection;
            }
            continue;
        }
        unsigned n = result.source == connections[0].control ? 0 : 1;
        if (!connections[n].control || result.source != connections[n].control || result.status)
            return -GB_EPROTO;
        if (result.kind == GB_EVENT_STREAM_WRITE) {
            if (result.capability != connections[n].write || result.transferred != 1)
                return -GB_EPROTO;
            if (n || result.operation == 2)
                written[n] = true;
            else if (result.operation != 1)
                return -GB_EPROTO;
        } else if (result.kind == GB_EVENT_STREAM_READ) {
            if (n || result.capability != connections[0].read || !reading ||
                result.operation + 1 != read_operation || !result.bytes.length ||
                result.bytes.length > 2 - received ||
                memcmp(result.bytes.data, &"GO"[received], result.bytes.length))
                return -GB_EPROTO;
            received += result.bytes.length;
            reading = false;
        } else if (result.kind == GB_EVENT_STREAM_CLOSE) {
            if (!closing[n] || result.capability != connections[n].control || result.operation != 1)
                return -GB_EPROTO;
            closed[n] = true;
        } else
            return -GB_EPROTO;
    }
    for (;;) {
        unsigned action = !ready_sent                               ? 1
                          : !reading && received < 2                ? 2
                          : received == 2 && !foreign_sent          ? 3
                          : denied && !second_sent                  ? 4
                          : connections[1].control && !sent[0]      ? 5
                          : connections[1].control && !sent[1]      ? 6
                          : written[0] && written[1] && !closing[0] ? 7
                          : written[0] && written[1] && !closing[1] ? 8
                                                                    : 0;
        if (!action)
            break;
        if (!gb_module_request_credits()) {
            int r = gb_module_more();
            if (r)
                return r;
            break;
        }
        int r = 0;
        switch (action) {
        case 1:
            r = gb_module_stream_write(connections[0].write, 1, GB_BYTES_LITERAL("R"));
            ready_sent = !r;
            break;
        case 2:
            r = gb_module_stream_read(connections[0].read, read_operation++);
            reading = !r;
            break;
        case 3:
            r = gb_module_stream_open_peer(foreign.capability, connections[0].control, 1);
            foreign_sent = !r;
            break;
        case 4:
            r = gb_module_stream_open_peer(endpoint.capability, connections[0].control, 2);
            second_sent = !r;
            break;
        case 5:
            r = gb_module_stream_write(connections[0].write, 2, GB_BYTES_LITERAL("A"));
            sent[0] = !r;
            break;
        case 6:
            r = gb_module_stream_write(connections[1].write, 1, GB_BYTES_LITERAL("B"));
            sent[1] = !r;
            break;
        case 7:
            r = gb_module_stream_close(connections[0].control, 1);
            closing[0] = !r;
            break;
        case 8:
            r = gb_module_stream_close(connections[1].control, 1);
            closing[1] = !r;
            break;
        }
        if (r)
            return r;
    }
    return state();
}
static int shutdown(const struct gb_module_call *call)
{
    (void)call;
    return 0;
}
const struct gb_module_hooks gb_module_hooks = {
    .init = init, .events = events, .shutdown = shutdown};
