#include "module/model_writer.h"
#include "module/sdk.h"
#include "protocol/pixels.h"

static const uint8_t first[] = {128, 255, 0, 20, 0, 77, 33, 55};
static const uint8_t second[] = {255, 1, 2, 3};
static struct gb_module_grant grant;
static struct gb_pixel_encoder encoder;
static uint64_t operation, pending, resource, epoch, appends;
static uint32_t offered;
static enum gb_image_command command;
static bool finished;
static int representation(const void *owner, uint32_t index, struct gb_pixel_representation *out)
{
    (void)owner;
    if (index > 1)
        return -GB_ERANGE;
    *out = index ? (struct gb_pixel_representation){second, sizeof(second), 1, 1, 4}
                 : (struct gb_pixel_representation){first, sizeof(first), 2, 1, 0};
    return 0;
}
static int publish(void)
{
    const struct gb_column_spec fields[] = {
        {GB_BYTES_LITERAL("capability"), {}, GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("source"), {}, GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("resource"), {}, GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("appends"), {}, GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("image"), {}, GB_VALUE_IMAGE, false}};
    const struct gb_model_image_group images = {grant.capability, &resource, 1};
    uint32_t size;
    int r = gb_model_size_images(fields, 5, 1, 0, &images, 1, &size);
    uint8_t *bytes;
    if (!r)
        r = gb_module_model(GB_BYTES_LITERAL("image_probe"), size, &bytes);
    struct gb_model_writer writer;
    struct gb_write_column columns[5];
    if (!r)
        r = gb_model_write_begin_images(&writer, bytes, size, fields, columns, 5, 1, 0, &images, 1,
                                        1, epoch);
    if (!r)
        r = gb_model_write_id(&writer, 0, 1);
    const uint64_t values[] = {grant.capability, grant.source, resource, appends};
    for (uint32_t i = 0; !r && i < 4; ++i)
        r = gb_model_write_u64(&writer, 0, i, values[i]);
    if (!r)
        r = gb_model_write_image(&writer, 0, 4, 0);
    if (!r)
        finished = true;
    return r;
}
static int advance(void)
{
    if (pending || finished)
        return 0;
    if (!gb_module_request_credits())
        return gb_module_continue(true);
    struct gb_image_request request = {
        .capability = grant.capability, .source = grant.source, .resource = resource};
    if (!resource) {
        request.command = GB_IMAGE_BEGIN;
        request.argument = encoder.length;
    } else {
        uint32_t available = gb_module_output_available();
        if (available <= GB_RECORD_HEADER + GB_IMAGE_REQUEST_HEADER + 20)
            return gb_module_continue(false);
        available -= GB_RECORD_HEADER + GB_IMAGE_REQUEST_HEADER + 20;
        if (available > grant.limit)
            available = (uint32_t)grant.limit;
        int r = gb_pixels_encode_next(&encoder, available, &request.bytes);
        if (r < 0)
            return r;
        request.command = r ? GB_IMAGE_APPEND : GB_IMAGE_FINISH;
    }
    if (operation == UINT64_MAX)
        return -GB_EOVERFLOW;
    int r = gb_module_image(operation + 1, &request);
    if (!r) {
        pending = ++operation;
        command = request.command;
        offered = request.bytes.length;
    }
    return r;
}
static int init(const struct gb_module_call *call)
{
    epoch = call->header.epoch;
    int r = gb_module_grant(call, GB_BYTES_LITERAL("pixels"), GB_CAP_IMAGE, &grant);
    if (r || !grant.source || !grant.limit)
        return r ? r : -GB_EPROTO;
    const struct gb_pixel_source source = {nullptr, 2, GB_PIXELS_ARGB8, representation};
    r = gb_pixels_encode_begin(&encoder, &source);
    return r ? r : advance();
}
static int events(const struct gb_module_call *call)
{
    for (uint32_t i = 1; i < call->header.records; ++i) {
        const struct gb_record_view *record = &call->records[i];
        if (record->kind != GB_EVENT_IMAGE)
            return -GB_EPROTO;
        struct gb_module_image_result result;
        int r = gb_module_image_event(record, &result);
        if (r || result.status)
            return r ? r : result.status;
        if (result.operation != pending || result.capability != grant.capability ||
            result.source != grant.source || result.image.command != command ||
            (resource && result.image.resource != resource))
            return -GB_EPROTO;
        pending = 0;
        if (command == GB_IMAGE_BEGIN)
            resource = result.image.resource;
        else if (command == GB_IMAGE_APPEND) {
            r = gb_pixels_encode_consume(&encoder, offered);
            if (r)
                return r;
            ++appends;
        } else if (command == GB_IMAGE_FINISH)
            return publish();
    }
    return advance();
}
static int shutdown(const struct gb_module_call *call)
{
    (void)call;
    return 0;
}
const struct gb_module_hooks gb_module_hooks = {
    .init = init, .events = events, .shutdown = shutdown};
