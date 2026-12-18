#include "module/sdk.h"
#include <string.h>
static bool expect_continuation, expect_credit;

static bool named(struct gb_bytes name, const char *text)
{
    return name.length == strlen(text) && !memcmp(name.data, text, name.length);
}
static int empty(const struct gb_module_call *call)
{
    (void)call;
    return 0;
}
static int events(const struct gb_module_call *call)
{
    if (expect_continuation) {
        if ((!expect_credit && call->header.records != 1) ||
            (expect_credit && (call->header.records > 2 || !gb_module_request_credits())))
            return -GB_EPROTO;
        expect_continuation = false;
        if (!expect_credit)
            return 0;
    }
    expect_credit = false;
    for (uint32_t i = 1; i < call->header.records; ++i) {
        const struct gb_record_view *record = &call->records[i];
        struct gb_action action;
        int r = gb_module_action_event(record, &action);
        if (r)
            return r;
        expect_credit |= named(action.name, "credit");
        if (named(action.name, "hold"))
            continue;
        uint64_t checksum = 0;
        for (uint32_t n = 0; n < action.arguments.image.length; ++n)
            checksum = checksum * 131 + action.arguments.image.data[n];
        struct gb_action_result result = {GB_ACTION_SUCCEEDED, 0, checksum};
        if (named(action.name, "reject"))
            result = (struct gb_action_result){GB_ACTION_FAILED, -GB_EINVAL, 50};
        r = gb_module_action_result(record->operation, &result);
        if (r)
            return r;
        if (named(action.name, "duplicate"))
            r = gb_module_action_result(record->operation, &result);
        else if (named(action.name, "bad_tail")) {
            uint8_t *unused;
            r = gb_module_record((enum gb_record_kind)65535, 0, 0, &unused);
        } else if (named(action.name, "bad_continue")) {
            uint8_t *payload;
            r = gb_module_record(GB_COMMAND_CONTINUE, 0, 4, &payload);
            if (!r)
                gb_put_u32(payload, 2);
        } else if (named(action.name, "double_continue"))
            r = gb_module_continue(false);
        else if (named(action.name, "bad_model")) {
            uint8_t *model;
            r = gb_module_model(GB_BYTES_LITERAL("broken"), 4, &model);
            if (!r)
                memset(model, 0, 4);
        }
        if (r)
            return r;
    }
    expect_continuation = call->header.records > 1;
    return expect_continuation ? gb_module_continue(expect_credit) : 0;
}
const struct gb_module_hooks gb_module_hooks = {.init = empty, .events = events, .shutdown = empty};
