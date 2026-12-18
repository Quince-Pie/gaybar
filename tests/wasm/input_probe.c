#include "module/model_writer.h"
#include "module/sdk.h"
#include <string.h>
static uint64_t value = 7, count, revision;
static bool named(struct gb_bytes name, const char *text)
{
    return name.length == strlen(text) && !memcmp(name.data, text, name.length);
}
static int publish(void)
{
    const struct gb_column_spec schema[] = {{GB_BYTES_LITERAL("count"), {}, GB_VALUE_U64, false},
                                            {GB_BYTES_LITERAL("value"), {}, GB_VALUE_U64, false}};
    uint32_t bytes;
    int r = gb_model_size(schema, 2, 1, 0, &bytes);
    uint8_t *output;
    if (!r)
        r = gb_module_model(GB_BYTES_LITERAL("state"), bytes, &output);
    struct gb_write_column columns[2];
    struct gb_model_writer writer;
    if (!r)
        r = gb_model_write_begin(&writer, output, bytes, schema, columns, 2, 1, 0, ++revision, 1);
    if (!r)
        r = gb_model_write_id(&writer, 0, 0);
    if (!r)
        r = gb_model_write_u64(&writer, 0, 0, count);
    if (!r)
        r = gb_model_write_u64(&writer, 0, 1, value);
    return r;
}
static int init(const struct gb_module_call *call)
{
    (void)call;
    return publish();
}
static int events(const struct gb_module_call *call)
{
    for (uint32_t i = 1; i < call->header.records; ++i) {
        const struct gb_record_view *record = &call->records[i];
        struct gb_action action;
        int r = gb_module_action_event(record, &action);
        if (r)
            return r;
        uint32_t at;
        uint64_t number, seat;
        int status = gb_config_find(&action.arguments, 0, GB_BYTES_LITERAL("value"), &at);
        if (!status)
            status = gb_config_u64(&action.arguments, at, &number);
        bool silent = named(action.name, "set-silent");
        if (!status && (named(action.name, "set") || silent))
            value = number;
        else if (!status && (named(action.name, "check") || named(action.name, "check-old"))) {
            if (number != (named(action.name, "check-old") ? 41 : value))
                status = -GB_ESTALE;
            if (!status)
                status = gb_config_find(&action.arguments, 0, GB_BYTES_LITERAL("seat"), &at);
            if (!status)
                status = gb_config_u64(&action.arguments, at, &seat);
            if (!status && !seat)
                status = -GB_EINVAL;
            if (!status)
                status = gb_config_find(&action.arguments, 0, GB_BYTES_LITERAL("x"), &at);
            struct gb_config_value x;
            if (!status)
                status = gb_config_get(&action.arguments, at, &x);
            double number_x;
            if (!status) {
                memcpy(&number_x, &x.bits, sizeof(number_x));
                if (x.kind != GB_CONFIG_F64 || number_x != -2.0)
                    status = -GB_EINVAL;
            }
        } else if (!status)
            status = -GB_EINVAL;
        if (!silent)
            ++count;
        struct gb_action_result result = {status ? GB_ACTION_FAILED : GB_ACTION_SUCCEEDED, status,
                                          count};
        r = gb_module_action_result(record->operation, &result);
        if (r)
            return r;
    }
    return publish();
}
static int shutdown(const struct gb_module_call *call)
{
    (void)call;
    return 0;
}
const struct gb_module_hooks gb_module_hooks = {
    .init = init, .events = events, .shutdown = shutdown};
