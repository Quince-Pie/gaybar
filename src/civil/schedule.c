#include "schedule.h"
#include "calendar.h"
#include "zone_names.h"
#include <errno.h>
#include <stdlib.h>

enum stage : uint8_t {
    IDLE,
    START,
    NAMES_BEGIN,
    NAMES_WAIT,
    CALENDAR_BEGIN,
    CALENDAR_WAIT,
    PROBE,
    DONE
};
struct gb_civil_schedule {
    const void *owner;
    struct gb_civil_formatter *formatter;
    struct gb_civil_calendar *calendar;
    struct gb_civil_zone_names *names;
    uint64_t cursor, limit, revision;
    enum stage stage;
    bool name_cached, change;
    struct gb_civil_calendar_span calendar_span;
    struct gb_civil_zone_span name_span;
    uint64_t name_from, cycle_start, cycle, deadline;
};
static thread_local unsigned char schedule_owner;
static int schedule_fail(struct gb_civil_schedule_error *error, int code, UErrorCode library,
                         uint64_t at, enum gb_civil_schedule_stage stage)
{
    if (error)
        *error = (struct gb_civil_schedule_error){.error = code,
                                                  .library_error = library,
                                                  .at = at,
                                                  .stage = stage,
                                                  .metadata_origin = UINT32_MAX};
    return code;
}
static int format_fail(struct gb_civil_schedule_error *error, int code, uint64_t at,
                       const struct gb_civil_error *native)
{
    schedule_fail(error, code, (UErrorCode)native->library_error, at, GB_CIVIL_SCHEDULE_FORMAT);
    if (error) {
        error->format_domain = native->domain;
        error->start = native->start;
        error->end = native->end;
    }
    return code;
}
static bool needs_calendar(const struct gb_civil_pattern *p)
{
    if (gb_civil_pattern_offset_fields(p))
        return true;
    const char *fields = "GyYuUrQqMLwWdDFgEecabBhHKkmsSA";
    for (; *fields; ++fields)
        if (gb_civil_pattern_has(p, (uint8_t)*fields))
            return true;
    return false;
}
int gb_civil_schedule_create(struct gb_civil_schedule **out,
                             const struct gb_civil_schedule_options *options,
                             struct gb_civil_schedule_error *error)
{
    if (!out || *out || !options)
        return schedule_fail(error, -EINVAL, U_ILLEGAL_ARGUMENT_ERROR, 0, GB_CIVIL_SCHEDULE_STATE);
    struct gb_civil_schedule *s = calloc(1, sizeof(*s));
    if (!s)
        return schedule_fail(error, -ENOMEM, U_MEMORY_ALLOCATION_ERROR, 0, GB_CIVIL_SCHEDULE_STATE);
    s->owner = &schedule_owner;
    struct gb_civil_error native;
    int r = gb_civil_formatter_create(&s->formatter, &options->format, &native);
    if (r) {
        format_fail(error, r, 0, &native);
        goto fail;
    }
    const struct gb_civil_pattern *p = gb_civil_formatter_pattern(s->formatter);
    s->cycle = gb_civil_pattern_cycle_ns(p);
    if (needs_calendar(p)) {
        r = gb_civil_formatter_calendar(s->formatter, &s->calendar, &native);
        if (r) {
            schedule_fail(error, r, (UErrorCode)native.library_error, 0,
                          GB_CIVIL_SCHEDULE_CALENDAR);
            goto fail;
        }
    }
    if (gb_civil_pattern_has(p, 'z') || gb_civil_pattern_has(p, 'v')) {
        struct gb_civil_zone_data_error data;
        r = gb_civil_zone_names_create(&s->names, gb_civil_formatter_zone(s->formatter),
                                       (const char *)gb_civil_formatter_locale(s->formatter).data,
                                       gb_civil_pattern_has(p, 'v'), options->zone_bytes, &data);
        if (r) {
            schedule_fail(error, r, (UErrorCode)data.library_error, 0, GB_CIVIL_SCHEDULE_NAMES);
            if (error)
                error->metadata_origin = data.origin;
            goto fail;
        }
    }
    *out = s;
    if (error)
        *error = (struct gb_civil_schedule_error){};
    return 0;
fail:
    gb_civil_schedule_destroy(&s);
    return r;
}
void gb_civil_schedule_destroy(struct gb_civil_schedule **out)
{
    if (!out || !*out)
        return;
    struct gb_civil_schedule *s = *out;
    if (s->owner != &schedule_owner)
        abort();
    gb_civil_zone_names_destroy(&s->names);
    gb_civil_calendar_destroy(&s->calendar);
    gb_civil_formatter_destroy(&s->formatter);
    free_sized(s, sizeof(*s));
    *out = nullptr;
}
size_t gb_civil_schedule_allocation(const struct gb_civil_schedule *s)
{
    return s ? sizeof(*s) + gb_civil_formatter_allocation(s->formatter) +
                   gb_civil_calendar_allocation(s->calendar) +
                   gb_civil_zone_names_allocation(s->names)
             : 0;
}
int gb_civil_schedule_begin(struct gb_civil_schedule *s, uint64_t at, uint64_t limit,
                            struct gb_civil_result *out, struct gb_civil_schedule_error *error)
{
    if (!s || !out || at > limit || limit > INT64_MAX)
        return schedule_fail(error, -EINVAL, U_ILLEGAL_ARGUMENT_ERROR, at, GB_CIVIL_SCHEDULE_STATE);
    if (s->owner != &schedule_owner)
        return schedule_fail(error, -EXDEV, U_ZERO_ERROR, at, GB_CIVIL_SCHEDULE_STATE);
    struct gb_civil_instant instant = {(int64_t)(at / 1'000'000'000),
                                       (uint32_t)(at % 1'000'000'000)};
    struct gb_civil_error native;
    int r = gb_civil_formatter_render(s->formatter, instant, out, &native);
    if (r)
        return format_fail(error, r, at, &native);
    s->cursor = s->cycle_start = at;
    s->limit = limit;
    s->deadline = limit;
    s->revision = out->revision;
    s->change = false;
    s->stage = at == limit || !s->cycle ? DONE : START;
    if (error)
        *error = (struct gb_civil_schedule_error){};
    return 0;
}
static bool names_valid(const struct gb_civil_schedule *s)
{
    return s->name_cached && s->cursor >= s->name_from &&
           (s->cursor < s->name_span.end ||
            (!s->name_span.boundary && s->cursor == s->name_span.end));
}
int gb_civil_schedule_advance(struct gb_civil_schedule *s, uint32_t work,
                              struct gb_civil_deadline *out, struct gb_civil_schedule_error *error)
{
    if (!s || !out)
        return schedule_fail(error, -EINVAL, U_ILLEGAL_ARGUMENT_ERROR, 0, GB_CIVIL_SCHEDULE_STATE);
    if (s->owner != &schedule_owner)
        return schedule_fail(error, -EXDEV, U_ZERO_ERROR, 0, GB_CIVIL_SCHEDULE_STATE);
    if (s->stage == IDLE)
        return schedule_fail(error, -EINVAL, U_ILLEGAL_ARGUMENT_ERROR, 0, GB_CIVIL_SCHEDULE_STATE);
    while (s->stage != DONE && work) {
        int r;
        UErrorCode status = U_ZERO_ERROR;
        switch (s->stage) {
        case START:
            s->stage = s->names && !names_valid(s) ? NAMES_BEGIN : CALENDAR_BEGIN;
            break;
        case NAMES_BEGIN:
            r = gb_civil_zone_names_begin(s->names, s->cursor, INT64_MAX, &status);
            --work;
            if (r)
                return schedule_fail(error, r, status, s->cursor, GB_CIVIL_SCHEDULE_NAMES);
            s->stage = NAMES_WAIT;
            break;
        case NAMES_WAIT: {
            struct gb_civil_zone_span span;
            r = gb_civil_zone_names_advance(s->names, 1, &span, &status);
            --work;
            if (r < 0)
                return schedule_fail(error, r, status, s->cursor, GB_CIVIL_SCHEDULE_NAMES);
            if (r) {
                s->name_span = span;
                s->name_from = s->cursor;
                s->name_cached = true;
                s->stage = CALENDAR_BEGIN;
            }
            break;
        }
        case CALENDAR_BEGIN: {
            uint64_t limit = s->limit;
            if (s->names && s->name_span.boundary && s->name_span.end < limit)
                limit = s->name_span.end;
            if (!s->calendar) {
                s->calendar_span = (struct gb_civil_calendar_span){.end = limit};
                s->stage = PROBE;
                break;
            }
            r = gb_civil_calendar_begin(s->calendar, s->cursor, limit, &status);
            --work;
            if (r)
                return schedule_fail(error, r, status, s->cursor, GB_CIVIL_SCHEDULE_CALENDAR);
            s->stage = CALENDAR_WAIT;
            break;
        }
        case CALENDAR_WAIT: {
            struct gb_civil_calendar_span span;
            r = gb_civil_calendar_advance(s->calendar, 1, &span, &status);
            --work;
            if (r < 0)
                return schedule_fail(error, r, status, s->cursor, GB_CIVIL_SCHEDULE_CALENDAR);
            if (r) {
                s->calendar_span = span;
                s->stage = PROBE;
            }
            break;
        }
        case PROBE: {
            uint64_t at = s->calendar_span.end;
            bool boundary = s->calendar_span.boundary;
            if (s->names && s->name_span.boundary && s->name_span.end <= at) {
                at = s->name_span.end;
                boundary = true;
            }
            if (!boundary) {
                s->stage = DONE;
                break;
            }
            if (at <= s->cursor || at > s->limit)
                return schedule_fail(error, -EPROTO, U_INTERNAL_PROGRAM_ERROR, at,
                                     GB_CIVIL_SCHEDULE_STATE);
            struct gb_civil_instant instant = {(int64_t)(at / 1'000'000'000),
                                               (uint32_t)(at % 1'000'000'000)};
            struct gb_civil_error native;
            bool equal;
            r = gb_civil_formatter_compare(s->formatter, instant, &equal, &native);
            --work;
            if (r)
                return format_fail(error, r, at, &native);
            if (!equal) {
                s->deadline = at;
                s->change = true;
                s->stage = DONE;
                break;
            }
            s->cursor = at;
            if (s->calendar_span.zone && at == s->calendar_span.end)
                s->cycle_start = at;
            if (at == s->limit || (s->cycle != UINT64_MAX && at - s->cycle_start >= s->cycle))
                s->stage = DONE;
            else
                s->stage = START;
            break;
        }
        default:
            abort();
        }
    }
    if (error)
        *error = (struct gb_civil_schedule_error){};
    if (s->stage != DONE)
        return 0;
    *out = (struct gb_civil_deadline){s->deadline, s->revision, s->change};
    return 1;
}
