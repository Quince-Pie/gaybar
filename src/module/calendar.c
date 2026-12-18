#include "calendar.h"
#include "protocol/error.h"
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>

#if defined(__wasm__)
__attribute__((import_module("bar"), import_name("calendar")))
#endif
extern int64_t gb_import_calendar(const void *input, uint32_t length, void *output,
                                  uint32_t capacity);

static void header(uint8_t *p, uint32_t bytes, enum gb_civil_operation operation, uint64_t domain,
                   uint64_t context)
{
    gb_put_u32(p, GB_CIVIL_REQUEST_MAGIC);
    gb_put_u32(p + 4, bytes);
    gb_put_u32(p + 8, operation);
    gb_put_u32(p + 12, 0);
    gb_put_u64(p + 16, domain);
    gb_put_u64(p + 24, context);
}
static int exchange(struct gb_module_calendar *calendar, struct gb_bytes request, uint32_t capacity,
                    struct gb_civil_reply *reply)
{
    if (request.length > calendar->input_bytes || capacity > calendar->output_bytes)
        return -GB_EMSGSIZE;
    int r = gb_buffer_reserve(&calendar->exchange, capacity);
    if (r)
        return r;
    int64_t result =
        gb_import_calendar(request.data, request.length, calendar->exchange.data, capacity);
    if (result < 0)
        return result >= INT32_MIN ? (int)result : -GB_EPROTO;
    if ((uint64_t)result > capacity)
        return -GB_EPROTO;
    struct gb_civil_reply value;
    r = gb_civil_reply_read((struct gb_bytes){calendar->exchange.data, (uint32_t)result}, &value);
    if (r)
        return r;
    if (value.operation != gb_get_u32(request.data + 8) || value.domain != calendar->domain ||
        (value.operation != GB_CIVIL_CREATE && value.context != gb_get_u64(request.data + 24)))
        return -GB_EPROTO;
    calendar->exchange.length = (uint32_t)result;
    *reply = value;
    return 0;
}
int gb_module_calendar_open(struct gb_module_calendar *calendar)
{
    if (!calendar || calendar->domain || calendar->exchange.data)
        return -GB_EINVAL;
    uint8_t request[GB_CIVIL_REQUEST_BYTES], output[GB_CIVIL_REPLY_BYTES + GB_CIVIL_INFO_BYTES];
    header(request, sizeof(request), GB_CIVIL_INFO, 0, 0);
    int64_t result = gb_import_calendar(request, sizeof(request), output, sizeof(output));
    if (result < 0)
        return result >= INT32_MIN ? (int)result : -GB_EPROTO;
    if (result != sizeof(output))
        return -GB_EPROTO;
    struct gb_civil_reply reply;
    int r = gb_civil_reply_read((struct gb_bytes){output, sizeof(output)}, &reply);
    if (r || reply.operation != GB_CIVIL_INFO || reply.status)
        return r ? r : -GB_EPROTO;
    const uint8_t *p = reply.payload.data;
    uint32_t input_bytes = gb_get_u32(p), output_bytes = gb_get_u32(p + 4),
             work = gb_get_u32(p + 8);
    uint64_t icu_bytes = gb_get_u64(p + 16), address_bytes = gb_get_u64(p + 24);
    *calendar = (struct gb_module_calendar){.exchange = {.limit = output_bytes},
                                            .domain = reply.domain,
                                            .icu_bytes = icu_bytes,
                                            .address_bytes = address_bytes,
                                            .input_bytes = input_bytes,
                                            .output_bytes = output_bytes,
                                            .work = work};
    return 0;
}
void gb_module_calendar_free(struct gb_module_calendar *calendar)
{
    if (calendar) {
        gb_buffer_free(&calendar->exchange);
        *calendar = (struct gb_module_calendar){};
    }
}
int gb_module_calendar_create(struct gb_module_calendar *calendar,
                              const struct gb_module_calendar_options *options,
                              struct gb_module_calendar_context *context,
                              struct gb_civil_reply *reply)
{
    if (!calendar || !calendar->domain || !options || !context || context->handle || !reply ||
        (options->pattern.length && !options->pattern.data) || !options->locale.data ||
        !options->locale.length || !options->zone.data || !options->zone.length)
        return -GB_EINVAL;
    uint32_t length = 64;
    if (ckd_add(&length, length, options->pattern.length) ||
        ckd_add(&length, length, options->locale.length) ||
        ckd_add(&length, length, options->zone.length))
        return -GB_EOVERFLOW;
    if (length > calendar->input_bytes)
        return -GB_EMSGSIZE;
    uint8_t *p = malloc(length);
    if (!p)
        return -GB_ENOMEM;
    header(p, length, GB_CIVIL_CREATE, calendar->domain, 0);
    gb_put_u64(p + 32, options->format_bytes);
    gb_put_u64(p + 40, options->zone_bytes);
    gb_put_u32(p + 48, options->output_bytes);
    gb_put_u32(p + 52, options->pattern.length);
    gb_put_u32(p + 56, options->locale.length);
    gb_put_u32(p + 60, options->zone.length);
    if (options->pattern.length)
        memcpy(p + 64, options->pattern.data, options->pattern.length);
    memcpy(p + 64 + options->pattern.length, options->locale.data, options->locale.length);
    memcpy(p + 64 + options->pattern.length + options->locale.length, options->zone.data,
           options->zone.length);
    int r = exchange(calendar, (struct gb_bytes){p, length}, GB_CIVIL_REPLY_BYTES, reply);
    free(p);
    if (!r && !reply->status)
        *context = (struct gb_module_calendar_context){.domain = reply->domain,
                                                       .handle = reply->context,
                                                       .output_bytes = options->output_bytes};
    return r;
}
static bool owned(const struct gb_module_calendar *calendar,
                  const struct gb_module_calendar_context *context)
{
    return calendar && context && calendar->domain && context->handle &&
           context->domain == calendar->domain;
}
int gb_module_calendar_begin(struct gb_module_calendar *calendar,
                             struct gb_module_calendar_context *context, uint64_t at,
                             uint64_t limit, struct gb_civil_reply *reply)
{
    if (!owned(calendar, context) || !reply)
        return -GB_EINVAL;
    uint32_t capacity;
    if (ckd_add(&capacity, GB_CIVIL_REPLY_BYTES, context->output_bytes))
        return -GB_EOVERFLOW;
    uint8_t request[48];
    header(request, sizeof(request), GB_CIVIL_BEGIN, calendar->domain, context->handle);
    gb_put_u64(request + 32, at);
    gb_put_u64(request + 40, limit);
    int r = exchange(calendar, (struct gb_bytes){request, sizeof(request)}, capacity, reply);
    if (!r && !reply->status) {
        if (!reply->revision || reply->at != at || reply->payload.length > context->output_bytes)
            return -GB_EPROTO;
        context->revision = reply->revision;
    }
    return r;
}
int gb_module_calendar_advance(struct gb_module_calendar *calendar,
                               const struct gb_module_calendar_context *context, uint32_t work,
                               struct gb_civil_reply *reply)
{
    if (!owned(calendar, context) || !reply || !context->revision)
        return -GB_EINVAL;
    if (work > calendar->work)
        return -GB_ERANGE;
    uint8_t request[48];
    header(request, sizeof(request), GB_CIVIL_ADVANCE, calendar->domain, context->handle);
    gb_put_u64(request + 32, context->revision);
    gb_put_u32(request + 40, work);
    gb_put_u32(request + 44, 0);
    int r = exchange(calendar, (struct gb_bytes){request, sizeof(request)}, GB_CIVIL_REPLY_BYTES,
                     reply);
    if (!r && !reply->status && reply->revision != context->revision)
        return -GB_EPROTO;
    return r;
}
int gb_module_calendar_drop(struct gb_module_calendar *calendar,
                            struct gb_module_calendar_context *context,
                            struct gb_civil_reply *reply)
{
    if (!owned(calendar, context) || !reply)
        return -GB_EINVAL;
    uint8_t request[GB_CIVIL_REQUEST_BYTES];
    header(request, sizeof(request), GB_CIVIL_DROP, calendar->domain, context->handle);
    int r = exchange(calendar, (struct gb_bytes){request, sizeof(request)}, GB_CIVIL_REPLY_BYTES,
                     reply);
    if (!r && !reply->status)
        *context = (struct gb_module_calendar_context){};
    return r;
}
