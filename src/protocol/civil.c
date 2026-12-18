#include "civil.h"
#include "error.h"
#include <string.h>

int gb_civil_request_read(struct gb_bytes bytes, struct gb_civil_request *out)
{
    if (!out || !bytes.data || bytes.length < GB_CIVIL_REQUEST_BYTES)
        return -GB_EINVAL;
    const uint8_t *p = bytes.data;
    uint32_t operation = gb_get_u32(p + 8);
    if (gb_get_u32(p) != GB_CIVIL_REQUEST_MAGIC || gb_get_u32(p + 4) != bytes.length ||
        gb_get_u32(p + 12) || operation < GB_CIVIL_INFO || operation > GB_CIVIL_DROP)
        return -GB_EPROTO;
    struct gb_civil_request value = {.operation = (enum gb_civil_operation)operation,
                                     .domain = gb_get_u64(p + 16),
                                     .context = gb_get_u64(p + 24)};
    uint32_t left = bytes.length - GB_CIVIL_REQUEST_BYTES;
    p += GB_CIVIL_REQUEST_BYTES;
    if (value.operation == GB_CIVIL_INFO) {
        if (value.domain || value.context || left)
            return -GB_EPROTO;
    } else if (!value.domain)
        return -GB_EPROTO;
    else if (value.operation == GB_CIVIL_CREATE) {
        if (value.context || left < 32)
            return -GB_EPROTO;
        uint32_t pattern = gb_get_u32(p + 20), locale = gb_get_u32(p + 24),
                 zone = gb_get_u32(p + 28);
        if ((uint64_t)pattern + locale + zone != left - 32 || !locale || !zone)
            return -GB_EPROTO;
        value.create.format_bytes = gb_get_u64(p);
        value.create.zone_bytes = gb_get_u64(p + 8);
        value.create.output_bytes = gb_get_u32(p + 16);
        value.create.pattern = (struct gb_bytes){p + 32, pattern};
        value.create.locale = (struct gb_bytes){p + 32 + pattern, locale};
        value.create.zone = (struct gb_bytes){p + 32 + pattern + locale, zone};
    } else {
        if (!value.context)
            return -GB_EPROTO;
        if (value.operation == GB_CIVIL_BEGIN) {
            if (left != 16)
                return -GB_EPROTO;
            value.begin.at = gb_get_u64(p);
            value.begin.limit = gb_get_u64(p + 8);
        } else if (value.operation == GB_CIVIL_ADVANCE) {
            if (left != 16 || gb_get_u32(p + 12))
                return -GB_EPROTO;
            value.advance.revision = gb_get_u64(p);
            value.advance.work = gb_get_u32(p + 8);
        } else if (left)
            return -GB_EPROTO;
    }
    *out = value;
    return 0;
}
int gb_civil_reply_read(struct gb_bytes bytes, struct gb_civil_reply *out)
{
    if (!out || !bytes.data || bytes.length < GB_CIVIL_REPLY_BYTES)
        return -GB_EINVAL;
    const uint8_t *p = bytes.data;
    uint32_t operation = gb_get_u32(p + 8), payload = gb_get_u32(p + 76),
             flags = gb_get_u32(p + 60);
    int32_t status = (int32_t)gb_get_u32(p + 12);
    if (gb_get_u32(p) != GB_CIVIL_REPLY_MAGIC || gb_get_u32(p + 4) != bytes.length ||
        operation < GB_CIVIL_INFO || operation > GB_CIVIL_DROP || status > 0 ||
        payload != bytes.length - GB_CIVIL_REPLY_BYTES ||
        (flags & ~(GB_CIVIL_READY | GB_CIVIL_CHANGE)) ||
        ((flags & GB_CIVIL_CHANGE) && !(flags & GB_CIVIL_READY)) || !gb_get_u64(p + 16))
        return -GB_EPROTO;
    if (status && (payload || flags))
        return -GB_EPROTO;
    if (!status &&
        ((operation == GB_CIVIL_INFO && (payload != GB_CIVIL_INFO_BYTES || gb_get_u64(p + 24))) ||
         (operation != GB_CIVIL_INFO && !gb_get_u64(p + 24)) ||
         (operation != GB_CIVIL_INFO && operation != GB_CIVIL_BEGIN && payload) ||
         (operation != GB_CIVIL_ADVANCE && flags)))
        return -GB_EPROTO;
    if (!status) {
        uint64_t revision = gb_get_u64(p + 32), at = gb_get_u64(p + 40);
        if (gb_get_u32(p + 48) != UINT32_MAX || gb_get_u32(p + 52) || gb_get_u32(p + 56) ||
            gb_get_u32(p + 64) || gb_get_u32(p + 68) || gb_get_u32(p + 72) ||
            ((operation == GB_CIVIL_BEGIN || operation == GB_CIVIL_ADVANCE) ? !revision
                                                                            : revision) ||
            at > INT64_MAX || (operation != GB_CIVIL_BEGIN && !(flags & GB_CIVIL_READY) && at))
            return -GB_EPROTO;
        if (operation == GB_CIVIL_INFO) {
            const uint8_t *info = p + GB_CIVIL_REPLY_BYTES;
            if (gb_get_u32(info) < 64 || gb_get_u32(info + 4) < 112 || !gb_get_u32(info + 8) ||
                gb_get_u32(info + 12) || !gb_get_u64(info + 16) || !gb_get_u64(info + 24) ||
                gb_get_u64(info + 16) > gb_get_u64(info + 24))
                return -GB_EPROTO;
        }
    }
    *out = (struct gb_civil_reply){.operation = (enum gb_civil_operation)operation,
                                   .status = status,
                                   .domain = gb_get_u64(p + 16),
                                   .context = gb_get_u64(p + 24),
                                   .revision = gb_get_u64(p + 32),
                                   .at = gb_get_u64(p + 40),
                                   .metadata_origin = gb_get_u32(p + 48),
                                   .stage = gb_get_u32(p + 52),
                                   .library_error = (int32_t)gb_get_u32(p + 56),
                                   .flags = flags,
                                   .start = gb_get_u32(p + 64),
                                   .end = gb_get_u32(p + 68),
                                   .format_domain = gb_get_u32(p + 72),
                                   .payload = {p + GB_CIVIL_REPLY_BYTES, payload}};
    return 0;
}
void gb_civil_reply_write(uint8_t *out, const struct gb_civil_reply *reply)
{
    gb_put_u32(out, GB_CIVIL_REPLY_MAGIC);
    gb_put_u32(out + 4, GB_CIVIL_REPLY_BYTES + reply->payload.length);
    gb_put_u32(out + 8, reply->operation);
    gb_put_u32(out + 12, (uint32_t)reply->status);
    gb_put_u64(out + 16, reply->domain);
    gb_put_u64(out + 24, reply->context);
    gb_put_u64(out + 32, reply->revision);
    gb_put_u64(out + 40, reply->at);
    gb_put_u32(out + 48, reply->metadata_origin);
    gb_put_u32(out + 52, reply->stage);
    gb_put_u32(out + 56, (uint32_t)reply->library_error);
    gb_put_u32(out + 60, reply->flags);
    gb_put_u32(out + 64, reply->start);
    gb_put_u32(out + 68, reply->end);
    gb_put_u32(out + 72, reply->format_domain);
    gb_put_u32(out + 76, reply->payload.length);
    if (reply->payload.length)
        memcpy(out + GB_CIVIL_REPLY_BYTES, reply->payload.data, reply->payload.length);
}
