#include "datetime_frame.h"

int gb_datetime_frame_init(struct gb_datetime_frame *frame, const struct gb_module_call *call)
{
    if (!frame || !call)
        return -GB_EINVAL;
    struct gb_datetime_frame value = {.replace = true};
    int r = gb_module_grant(call, GB_BYTES_LITERAL("frames"), GB_CAP_FRAME, &value.grant);
    if (r)
        return r;
    if (!value.grant.capability || !value.grant.source)
        return -GB_EINVAL;
    *frame = value;
    return 0;
}
int gb_datetime_frame_event(struct gb_datetime_frame *frame, const struct gb_record_view *record,
                            struct gb_module_frame_result *out)
{
    if (!frame || !record || !out)
        return -GB_EINVAL;
    if (record->kind == GB_EVENT_CANCEL) {
        struct gb_module_cancel_result canceled;
        int r = gb_module_cancel_event(record, &canceled);
        if (r)
            return r;
        if (!frame->cancel_operation || canceled.operation != frame->cancel_operation ||
            canceled.target != frame->cancel_target ||
            canceled.capability != frame->grant.capability)
            return -GB_EPROTO;
        frame->cancel_operation = 0;
        return !canceled.status || canceled.status == -GB_ENOENT || canceled.status == -GB_ESTALE
                   ? 0
                   : canceled.status;
    }
    struct gb_module_frame_result result;
    int r = gb_module_frame_event(record, &result);
    if (r)
        return r;
    if (!frame->pending || result.operation != frame->pending ||
        result.capability != frame->grant.capability ||
        (!result.status && result.source != frame->grant.source))
        return -GB_EPROTO;
    frame->pending = 0;
    frame->dirty = true;
    if (result.status == -GB_ECANCELED && result.operation == frame->cancel_target)
        return 0;
    if (result.status)
        return result.status;
    *out = result;
    return 1;
}
int gb_datetime_frame_drive(struct gb_datetime_frame *frame, uint64_t generation,
                            const struct gb_frame_target *targets, uint32_t count, bool busy)
{
    if (!frame || (count && !targets))
        return -GB_EINVAL;
    if (frame->cancel_target) {
        if (frame->pending || frame->cancel_operation)
            return 0;
        frame->cancel_target = 0;
    }
    bool cancel = frame->pending != 0;
    if (cancel ? !frame->dirty && generation == frame->generation
               : busy || (!frame->started && !count))
        return 0;
    uint64_t bytes =
        GB_RECORD_HEADER +
        (cancel ? 16 : GB_FRAME_REQUEST_HEADER + (uint64_t)count * GB_FRAME_TARGET_BYTES);
    if (bytes > UINT32_MAX)
        return -GB_EOVERFLOW;
    if (!gb_module_request_credits() || gb_module_output_available() < bytes)
        return 1;
    if (frame->issued == UINT64_MAX)
        return -GB_EOVERFLOW;
    uint64_t operation = frame->issued + 1;
    int r = cancel ? gb_module_cancel(frame->grant.capability, operation, frame->pending)
                   : gb_module_frame(frame->grant.capability, operation, frame->grant.source,
                                     generation, frame->replace ? GB_FRAME_REPLACE : GB_FRAME_PATCH,
                                     targets, count);
    if (r)
        return r;
    frame->issued = operation;
    if (cancel) {
        frame->cancel_operation = operation;
        frame->cancel_target = frame->pending;
    } else {
        frame->pending = operation;
        frame->generation = generation;
        frame->dirty = false;
        frame->replace = false;
        frame->started = true;
    }
    return 0;
}
