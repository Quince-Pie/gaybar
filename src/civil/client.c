#include "client.h"
#include "domain.h"
#include "protocol/civil.h"
#include "schedule.h"
#include <errno.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>

struct context {
    struct gb_civil_schedule *schedule;
    struct gb_civil_month_grid *grid;
    uint64_t revision;
    uint32_t generation, next, output_bytes;
};
struct gb_civil_client {
    const void *owner;
    struct gb_civil_client_limits limits;
    struct context *contexts;
    uint32_t count, capacity, free_head;
};
static thread_local unsigned char client_owner;
int gb_civil_client_create(struct gb_civil_client **out,
                           const struct gb_civil_client_limits *limits)
{
    if (!out || *out || !limits || !limits->epoch || !limits->address_bytes || !limits->icu_bytes ||
        limits->icu_bytes > limits->address_bytes ||
        limits->input_bytes < GB_CIVIL_REQUEST_BYTES + 32 ||
        limits->output_bytes < GB_CIVIL_REPLY_BYTES + GB_CIVIL_INFO_BYTES || !limits->work)
        return -EINVAL;
    struct gb_civil_domain_stats domain;
    int r = gb_civil_domain_stats(&domain);
    if (r)
        return r;
    if (domain.limit != limits->icu_bytes)
        return -EINVAL;
    struct rlimit address;
    if (getrlimit(RLIMIT_AS, &address) < 0)
        return -errno;
    if (address.rlim_cur == RLIM_INFINITY || limits->address_bytes != address.rlim_cur)
        return -EINVAL;
    struct gb_civil_client *c = calloc(1, sizeof(*c));
    if (!c)
        return -ENOMEM;
    c->owner = &client_owner;
    c->limits = *limits;
    c->free_head = UINT32_MAX;
    *out = c;
    return 0;
}
void gb_civil_client_destroy(struct gb_civil_client **out)
{
    if (!out || !*out)
        return;
    struct gb_civil_client *c = *out;
    if (c->owner != &client_owner)
        abort();
    for (uint32_t i = 0; i < c->count; ++i) {
        gb_civil_schedule_destroy(&c->contexts[i].schedule);
        gb_civil_month_grid_destroy(&c->contexts[i].grid);
    }
    if (c->contexts)
        free_sized(c->contexts, (size_t)c->capacity * sizeof(*c->contexts));
    free_sized(c, sizeof(*c));
    *out = nullptr;
}
static struct context *lookup(struct gb_civil_client *c, uint64_t token)
{
    uint32_t slot = (uint32_t)token, generation = (uint32_t)(token >> 32);
    if (slot >= c->count || !generation)
        return nullptr;
    struct context *ctx = &c->contexts[slot];
    return (ctx->schedule || ctx->grid) && ctx->generation == generation ? ctx : nullptr;
}
static int reserve(struct gb_civil_client *c, uint32_t *out)
{
    if (c->free_head != UINT32_MAX) {
        uint32_t slot = c->free_head;
        c->free_head = c->contexts[slot].next;
        *out = slot;
        return 0;
    }
    if (c->count == UINT32_MAX)
        return -EOVERFLOW;
    if (c->count == c->capacity) {
        uint32_t capacity = c->capacity ? c->capacity : 1;
        if (capacity <= c->count)
            capacity = capacity > UINT32_MAX / 2 ? UINT32_MAX : capacity * 2;
        size_t bytes;
        if (ckd_mul(&bytes, (size_t)capacity, sizeof(*c->contexts)))
            return -EOVERFLOW;
        void *p = realloc(c->contexts, bytes);
        if (!p)
            return -ENOMEM;
        c->contexts = p;
        c->capacity = capacity;
    }
    *out = c->count++;
    c->contexts[*out] = (struct context){.generation = 1};
    return 0;
}
static void recycle(struct gb_civil_client *c, uint32_t index)
{
    struct context *ctx = &c->contexts[index];
    ctx->revision = 0;
    ctx->output_bytes = 0;
    ctx->next = c->free_head;
    c->free_head = index;
}
static void error_reply(struct gb_civil_reply *reply, int status,
                        const struct gb_civil_schedule_error *error)
{
    reply->status = status;
    if (error) {
        reply->at = error->at;
        reply->metadata_origin = error->metadata_origin;
        reply->stage = error->stage;
        reply->library_error = error->library_error;
        reply->start = error->start;
        reply->end = error->end;
        reply->format_domain = error->format_domain;
    }
}
int64_t gb_civil_client_call(struct gb_civil_client *c, struct gb_bytes input, uint8_t *output,
                             uint32_t capacity)
{
    if (!c || !output)
        return -EINVAL;
    if (c->owner != &client_owner)
        return -EXDEV;
    if (input.length > c->limits.input_bytes)
        return -EMSGSIZE;
    struct gb_civil_request request;
    int r = gb_civil_request_read(input, &request);
    if (r)
        return r;
    uint32_t need = GB_CIVIL_REPLY_BYTES;
    struct context *ctx = nullptr;
    if (request.operation == GB_CIVIL_INFO)
        need += GB_CIVIL_INFO_BYTES;
    else if (request.domain == c->limits.epoch && request.operation != GB_CIVIL_CREATE) {
        ctx = lookup(c, request.context);
        if (ctx && request.operation == GB_CIVIL_BEGIN)
            need += ctx->output_bytes;
    }
    if (capacity < need || capacity > c->limits.output_bytes)
        return -EMSGSIZE;
    struct gb_civil_reply reply = {.operation = request.operation,
                                   .domain = c->limits.epoch,
                                   .context = request.context,
                                   .metadata_origin = UINT32_MAX};
    struct gb_civil_schedule_error error;
    uint8_t info[GB_CIVIL_INFO_BYTES];
    if (request.operation == GB_CIVIL_INFO) {
        gb_put_u32(info, c->limits.input_bytes);
        gb_put_u32(info + 4, c->limits.output_bytes);
        gb_put_u32(info + 8, c->limits.work);
        gb_put_u32(info + 12, 0);
        gb_put_u64(info + 16, c->limits.icu_bytes);
        gb_put_u64(info + 24, c->limits.address_bytes);
        reply.payload = (struct gb_bytes){info, sizeof(info)};
    } else if (request.domain != c->limits.epoch)
        reply.status = -ESTALE;
    else if (request.operation == GB_CIVIL_CREATE) {
        if (!request.create.format_bytes || request.create.format_bytes > SIZE_MAX ||
            request.create.zone_bytes > SIZE_MAX ||
            request.create.format_bytes > c->limits.address_bytes ||
            request.create.zone_bytes > c->limits.address_bytes ||
            request.create.output_bytes > c->limits.output_bytes - GB_CIVIL_REPLY_BYTES)
            reply.status = -ERANGE;
        else {
            uint32_t index;
            r = reserve(c, &index);
            if (r)
                reply.status = r;
            else {
                ctx = &c->contexts[index];
                struct gb_bytes pat = request.create.pattern;
                if (pat.length >= 11 && !memcmp(pat.data, "\x01GCL1:", 6)) {
                    uint8_t first_icu = pat.data[6];
                    uint16_t hlen = (uint16_t)pat.data[7] | (uint16_t)((uint16_t)pat.data[8] << 8);
                    uint16_t dlen = (uint16_t)pat.data[9] | (uint16_t)((uint16_t)pat.data[10] << 8);
                    if ((uint32_t)11 + hlen + dlen != pat.length) {
                        recycle(c, index);
                        reply.status = -EINVAL;
                    } else {
                        struct gb_civil_month_grid_options gopts = {
                            .locale = request.create.locale,
                            .timezone = request.create.zone,
                            .header_pattern = {pat.data + 11, hlen},
                            .date_pattern = {pat.data + 11 + hlen, dlen},
                            .allocation_bytes = (size_t)request.create.format_bytes,
                            .output_bytes = request.create.output_bytes,
                            .first_day_icu = first_icu};
                        struct gb_civil_error gerr = {};
                        r = gb_civil_month_grid_create(&ctx->grid, &gopts, &gerr);
                        if (r) {
                            recycle(c, index);
                            reply.status = r;
                            reply.library_error = gerr.library_error;
                            reply.format_domain = gerr.domain;
                            reply.start = gerr.start;
                            reply.end = gerr.end;
                        } else {
                            ctx->output_bytes = request.create.output_bytes;
                            reply.context = (uint64_t)ctx->generation << 32 | index;
                        }
                    }
                } else {
                    struct gb_civil_schedule_options options = {
                        {request.create.pattern, request.create.locale, request.create.zone,
                         (size_t)request.create.format_bytes, request.create.output_bytes},
                        (size_t)request.create.zone_bytes};
                    r = gb_civil_schedule_create(&ctx->schedule, &options, &error);
                    if (r) {
                        recycle(c, index);
                        error_reply(&reply, r, &error);
                    } else {
                        ctx->output_bytes = request.create.output_bytes;
                        reply.context = (uint64_t)ctx->generation << 32 | index;
                    }
                }
            }
        }
    } else if (!ctx)
        reply.status = -ESTALE;
    else if (request.operation == GB_CIVIL_BEGIN) {
        struct gb_civil_result current;
        if (ctx->grid) {
            struct gb_civil_error gerr = {};
            r = gb_civil_month_grid_begin(ctx->grid, request.begin.at,
                                          (int32_t)(uint32_t)request.begin.limit, &current, &gerr);
            if (r) {
                reply.status = r;
                reply.library_error = gerr.library_error;
                reply.format_domain = gerr.domain;
            } else {
                ctx->revision = current.revision;
                reply.revision = current.revision;
                reply.at = request.begin.at;
                reply.payload = current.text;
            }
        } else {
            r = gb_civil_schedule_begin(ctx->schedule, request.begin.at, request.begin.limit,
                                        &current, &error);
            if (r)
                error_reply(&reply, r, &error);
            else {
                ctx->revision = current.revision;
                reply.revision = current.revision;
                reply.at = request.begin.at;
                reply.payload = current.text;
            }
        }
    } else if (request.operation == GB_CIVIL_ADVANCE) {
        if (!request.advance.revision || request.advance.revision != ctx->revision)
            reply.status = -ESTALE;
        else if (request.advance.work > c->limits.work)
            reply.status = -ERANGE;
        else if (ctx->grid) {
            uint64_t next_at = 0;
            bool change = false;
            struct gb_civil_error gerr = {};
            r = gb_civil_month_grid_advance(ctx->grid, request.advance.work, &next_at, &change,
                                            &gerr);
            reply.revision = ctx->revision;
            if (r < 0) {
                reply.status = r;
                reply.library_error = gerr.library_error;
                reply.format_domain = gerr.domain;
            } else if (r) {
                reply.flags = GB_CIVIL_READY | (change ? GB_CIVIL_CHANGE : 0);
                reply.at = next_at;
            }
        } else {
            struct gb_civil_deadline next;
            r = gb_civil_schedule_advance(ctx->schedule, request.advance.work, &next, &error);
            reply.revision = ctx->revision;
            if (r < 0)
                error_reply(&reply, r, &error);
            else if (r) {
                reply.flags = GB_CIVIL_READY | (next.change ? GB_CIVIL_CHANGE : 0);
                reply.at = next.at;
            }
        }
    } else {
        uint32_t index = (uint32_t)request.context;
        gb_civil_schedule_destroy(&ctx->schedule);
        gb_civil_month_grid_destroy(&ctx->grid);
        if (ctx->generation != UINT32_MAX) {
            ++ctx->generation;
            recycle(c, index);
        }
    }
    gb_civil_reply_write(output, &reply);
    return GB_CIVIL_REPLY_BYTES + (int64_t)reply.payload.length;
}
