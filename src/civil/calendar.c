#include "calendar.h"
#include <errno.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>

enum date_key : uint16_t {
    DAY = 1,
    YEAR = 2,
    ERA = 4,
    MONTH = 8,
    QUARTER = 16,
    WEEK_YEAR = 32,
    WEEK = 64,
    MONTH_WEEK = 128
};
/* Month subsumes quarter; the largest prepared signature has six fields. */
enum { SIGNATURE_FIELDS = 6 };
static constexpr int64_t DAY_MS = 86'400'000;
static constexpr uint64_t NS_PER_MS = 1'000'000;
struct plan {
    uint64_t quantum;
    uint16_t keys;
    uint8_t names;
    bool offset;
};
struct search {
    struct gb_civil_calendar_span span;
    int64_t offset;
    int32_t signature[SIGNATURE_FIELDS];
    int32_t origin, last, low, high, probe;
    bool active, complete;
};
struct gb_civil_calendar {
    const void *owner;
    UCalendar *zone, *local;
    struct plan plan;
    struct search search;
};
static thread_local unsigned char calendar_owner;
static int failed(UErrorCode status, UErrorCode *error)
{
    if (error)
        *error = status;
    return status == U_MEMORY_ALLOCATION_ERROR ? -ENOMEM : -EINVAL;
}
static bool has(const struct gb_civil_pattern *p, const char *symbols)
{
    for (; *symbols; ++symbols)
        if (gb_civil_pattern_has(p, (uint8_t)*symbols))
            return true;
    return false;
}
static struct plan prepare(const struct gb_civil_pattern *p)
{
    struct plan plan = {};
    uint32_t fractions = gb_civil_pattern_fraction_width(p);
    if (fractions) {
        plan.quantum = 1;
        for (uint32_t n = fractions; n < 9; ++n)
            plan.quantum *= 10;
    } else if (has(p, "A"))
        plan.quantum = NS_PER_MS;
    else if (has(p, "s"))
        plan.quantum = 1'000'000'000;
    else if (has(p, "m"))
        plan.quantum = 60'000'000'000;
    else if (has(p, "hHkKbB"))
        plan.quantum = 3'600'000'000'000;
    else if (has(p, "a"))
        plan.quantum = 43'200'000'000'000;
    /* A can be finer than an S field of one or two places. */
    if (has(p, "A") && (!plan.quantum || plan.quantum > NS_PER_MS))
        plan.quantum = NS_PER_MS;

    if (has(p, "dDgEec"))
        plan.keys = DAY;
    else {
        if (has(p, "yU"))
            plan.keys |= YEAR | ERA;
        if (has(p, "ur"))
            plan.keys |= YEAR;
        if (has(p, "G"))
            plan.keys |= ERA;
        if (has(p, "MLWF"))
            plan.keys |= YEAR | MONTH;
        if (has(p, "Qq") && !(plan.keys & MONTH))
            plan.keys |= YEAR | QUARTER;
        if (has(p, "Y"))
            plan.keys |= WEEK_YEAR;
        if (has(p, "wW"))
            plan.keys |= YEAR | WEEK;
        if (has(p, "F"))
            plan.keys |= MONTH_WEEK;
    }
    if (has(p, "z"))
        plan.names |= GB_CIVIL_ZONE_SPECIFIC;
    if (has(p, "v"))
        plan.names |= GB_CIVIL_ZONE_GENERIC;
    plan.offset = plan.quantum || plan.keys || plan.names || gb_civil_pattern_offset_fields(p);
    return plan;
}
static UCalendar *zone_calendar(const UCalendar *source, UErrorCode *status)
{
    /* Calendar::get(offset) also computes the calendar's date fields. Do not
     * run the requested calendar's astronomy for this zone-only consumer.
     * The source is a validated named/fixed zone in the same immutable ICU
     * data generation, so its identity reconstructs the same zone rules. */
    UChar local[128], *id = local;
    int32_t length = ucal_getTimeZoneID(source, local, 128, status);
    size_t allocated = 0;
    if (*status == U_BUFFER_OVERFLOW_ERROR) {
        if (length < 0 || length == INT32_MAX ||
            ckd_mul(&allocated, (size_t)length + 1, sizeof(*id))) {
            *status = U_MEMORY_ALLOCATION_ERROR;
            return nullptr;
        }
        id = malloc(allocated);
        if (!id) {
            *status = U_MEMORY_ALLOCATION_ERROR;
            return nullptr;
        }
        *status = U_ZERO_ERROR;
        length = ucal_getTimeZoneID(source, id, length + 1, status);
    }
    UCalendar *calendar = nullptr;
    if (U_SUCCESS(*status)) {
        if (length <= 0)
            *status = U_ILLEGAL_ARGUMENT_ERROR;
        else
            calendar = ucal_open(id, length, "", UCAL_GREGORIAN, status);
    }
    if (allocated)
        free_sized(id, allocated);
    return calendar;
}
int gb_civil_calendar_create(struct gb_civil_calendar **out, const struct gb_civil_pattern *pattern,
                             const UCalendar *source, UErrorCode *error)
{
    if (!out || *out || !pattern || !source)
        return failed(U_ILLEGAL_ARGUMENT_ERROR, error);
    struct gb_civil_calendar *c = calloc(1, sizeof(*c));
    if (!c)
        return failed(U_MEMORY_ALLOCATION_ERROR, error);
    c->owner = &calendar_owner;
    c->plan = prepare(pattern);
    UErrorCode status = U_ZERO_ERROR;
    if (c->plan.offset)
        c->zone = zone_calendar(source, &status);
    if (U_SUCCESS(status) && (c->plan.keys & ~DAY)) {
        c->local = ucal_clone(source, &status);
        if (U_SUCCESS(status)) {
            static const UChar utc[] = {'U', 'T', 'C'};
            ucal_setTimeZone(c->local, utc, 3, &status);
        }
    }
    if (U_FAILURE(status)) {
        gb_civil_calendar_destroy(&c);
        return failed(status, error);
    }
    *out = c;
    if (error)
        *error = U_ZERO_ERROR;
    return 0;
}
void gb_civil_calendar_destroy(struct gb_civil_calendar **out)
{
    if (!out || !*out)
        return;
    struct gb_civil_calendar *c = *out;
    if (c->owner != &calendar_owner)
        abort();
    ucal_close(c->zone);
    ucal_close(c->local);
    free_sized(c, sizeof(*c));
    *out = nullptr;
}
uint8_t gb_civil_calendar_zone_dependencies(const struct gb_civil_calendar *c)
{
    return c ? c->plan.names : 0;
}
size_t gb_civil_calendar_allocation(const struct gb_civil_calendar *c)
{
    return c ? sizeof(*c) : 0;
}
static int64_t floor_divide(int64_t value, int64_t divisor)
{
    int64_t quotient = value / divisor;
    return quotient - (value % divisor < 0);
}
static int32_t local_day(uint64_t instant, int64_t offset)
{
    /* Linux ns -> ms leaves ample room for both signed 32-bit ICU offsets.
     * The complete domain spans fewer than 107,000 epoch-relative days. */
    return (int32_t)floor_divide((int64_t)(instant / NS_PER_MS) + offset, DAY_MS);
}
static uint64_t midnight(int32_t day, int64_t offset)
{
    /* A searched day is strictly later than the starting local day, so the
     * result is positive. It may exceed INT64_MAX, but still fits uint64_t. */
    return (uint64_t)((int64_t)day * DAY_MS - offset) * NS_PER_MS;
}
static void candidate(struct search *s, uint64_t at, bool zone)
{
    if (at < s->span.end || (at == s->span.end && !s->span.boundary))
        s->span = (struct gb_civil_calendar_span){at, true, zone};
    else if (at == s->span.end && zone)
        s->span.zone = true;
}
static int signature(struct gb_civil_calendar *c, int32_t day,
                     int32_t values[static SIGNATURE_FIELDS], UErrorCode *error)
{
    UErrorCode status = U_ZERO_ERROR;
    ucal_setMillis(c->local, (UDate)((int64_t)day * DAY_MS), &status);
    uint16_t keys = c->plan.keys;
    unsigned n = 0;
    if (keys & YEAR)
        values[n++] = ucal_get(c->local, UCAL_EXTENDED_YEAR, &status);
    if (keys & ERA)
        values[n++] = ucal_get(c->local, UCAL_ERA, &status);
    if (keys & MONTH)
        values[n++] = ucal_get(c->local, UCAL_ORDINAL_MONTH, &status);
    if (keys & QUARTER)
        values[n++] = ucal_get(c->local, UCAL_MONTH, &status) / 3;
    if (keys & WEEK_YEAR)
        values[n++] = ucal_get(c->local, UCAL_YEAR_WOY, &status);
    if (keys & WEEK)
        values[n++] = day - (ucal_get(c->local, UCAL_DOW_LOCAL, &status) - 1);
    if (keys & MONTH_WEEK)
        values[n++] = (ucal_get(c->local, UCAL_DAY_OF_MONTH, &status) - 1) / 7;
    while (n < SIGNATURE_FIELDS)
        values[n++] = 0;
    return U_FAILURE(status) ? failed(status, error) : 0;
}
static void search_position(struct search *s)
{
    if (s->high != INT32_MIN) {
        if (s->high - s->low == 1) {
            candidate(s, midnight(s->high, s->offset), false);
            s->complete = true;
        } else
            s->probe = s->low + (s->high - s->low) / 2;
    } else if (s->low == s->last)
        s->complete = true;
    else {
        int32_t distance = (s->low - s->origin) * 2;
        s->probe = distance < s->last - s->origin ? s->origin + distance : s->last;
    }
}
static int evaluate(struct gb_civil_calendar *c, struct search *s, int32_t day, UErrorCode *error)
{
    int32_t value[SIGNATURE_FIELDS];
    int r = signature(c, day, value, error);
    if (r)
        return r;
    if (memcmp(s->signature, value, sizeof(value)))
        s->high = day;
    else
        s->low = day;
    return 0;
}
static int initial_probe(struct gb_civil_calendar *c, struct search *s, UErrorCode *error)
{
    UErrorCode status = U_ZERO_ERROR;
    int32_t days = INT32_MAX;
    uint16_t keys = c->plan.keys;
    if (keys & WEEK)
        days = 8 - ucal_get(c->local, UCAL_DOW_LOCAL, &status);
    if (keys & MONTH_WEEK) {
        int32_t n = 7 - (ucal_get(c->local, UCAL_DAY_OF_MONTH, &status) - 1) % 7;
        if (n < days)
            days = n;
    }
    if (days == INT32_MAX && (keys & (MONTH | QUARTER | YEAR | WEEK_YEAR))) {
        if (keys & QUARTER) {
            int32_t month = ucal_get(c->local, UCAL_MONTH, &status);
            ucal_set(c->local, UCAL_MONTH, month + 3 - month % 3);
            ucal_set(c->local, UCAL_DATE, 1);
            ucal_set(c->local, UCAL_IS_LEAP_MONTH, 0);
            days = ucal_get(c->local, UCAL_JULIAN_DAY, &status) - 2440588 - s->origin;
        } else {
            UCalendarDateFields field = keys & MONTH ? UCAL_DAY_OF_MONTH : UCAL_DAY_OF_YEAR;
            days = ucal_getLimit(c->local, field, UCAL_ACTUAL_MAXIMUM, &status) -
                   ucal_get(c->local, field, &status) + 1;
        }
    }
    if (U_FAILURE(status) || days < 1)
        return failed(U_FAILURE(status) ? status : U_INTERNAL_PROGRAM_ERROR, error);
    if (days == INT32_MAX)
        return 0; /* An era-only picture has no arithmetic hint. */
    int32_t hint = s->origin + (days < s->last - s->origin ? days : s->last - s->origin);
    /* Calendar arithmetic supplies a hypothesis, not a boundary guarantee.
     * Validate both sides against the entire signature. Japanese eras can
     * change before a year/month boundary; leap months and week years also
     * defeat naive field addition. A disagreement supplies a search bracket. */
    if (hint > s->origin + 1) {
        int r = evaluate(c, s, hint - 1, error);
        if (r)
            return r;
        if (s->high != INT32_MIN) {
            search_position(s);
            return 0;
        }
    }
    int r = evaluate(c, s, hint, error);
    if (!r)
        search_position(s);
    return r;
}
int gb_civil_calendar_begin(struct gb_civil_calendar *c, uint64_t after, uint64_t limit,
                            UErrorCode *error)
{
    if (!c || after > limit || limit > INT64_MAX)
        return failed(U_ILLEGAL_ARGUMENT_ERROR, error);
    if (c->owner != &calendar_owner)
        return -EXDEV;
    struct search s = {.span = {.end = limit}, .high = INT32_MIN, .active = true, .complete = true};
    UErrorCode status = U_ZERO_ERROR;
    if (c->zone) {
        int64_t millis = (int64_t)(after / NS_PER_MS);
        ucal_setMillis(c->zone, (UDate)millis, &status);
        s.offset = (int64_t)ucal_get(c->zone, UCAL_ZONE_OFFSET, &status) +
                   ucal_get(c->zone, UCAL_DST_OFFSET, &status);
        UDate transition;
        bool present =
            ucal_getTimeZoneTransitionDate(c->zone, UCAL_TZ_TRANSITION_NEXT, &transition, &status);
        if (U_FAILURE(status))
            return failed(status, error);
        if (present && transition <= (UDate)(limit / NS_PER_MS)) {
            /* Built-in zone rules use integral milliseconds. Verify the
             * boundary before converting it, including strict progress. */
            if (!(transition > (UDate)millis) || transition != (UDate)(int64_t)transition)
                return failed(U_INTERNAL_PROGRAM_ERROR, error);
            candidate(&s, (uint64_t)transition * NS_PER_MS, true);
        }
    }
    uint64_t quantum = c->plan.quantum;
    if (quantum) {
        int64_t phase =
            (int64_t)(after % quantum) + s.offset * (int64_t)NS_PER_MS % (int64_t)quantum;
        phase %= (int64_t)quantum;
        if (phase < 0)
            phase += (int64_t)quantum;
        uint64_t delta = quantum - (uint64_t)phase;
        if (delta <= limit - after)
            candidate(&s, after + delta, false);
    }
    if (c->plan.keys) {
        s.origin = local_day(after, s.offset);
        uint64_t first = midnight(s.origin + 1, s.offset);
        if (c->plan.keys == DAY)
            candidate(&s, first, false);
        else if (first < s.span.end || (first == s.span.end && !s.span.boundary)) {
            s.last = local_day(s.span.end - (uint64_t)s.span.boundary, s.offset);
            int r = signature(c, s.origin, s.signature, error);
            if (r)
                return r;
            s.low = s.origin;
            s.probe = s.origin + 1;
            s.complete = false;
            r = initial_probe(c, &s, error);
            if (r)
                return r;
        }
    }
    c->search = s;
    if (error)
        *error = U_ZERO_ERROR;
    return 0;
}
int gb_civil_calendar_advance(struct gb_civil_calendar *c, uint32_t work,
                              struct gb_civil_calendar_span *out, UErrorCode *error)
{
    if (!c || !out)
        return failed(U_ILLEGAL_ARGUMENT_ERROR, error);
    if (c->owner != &calendar_owner)
        return -EXDEV;
    if (!c->search.active)
        return failed(U_ILLEGAL_ARGUMENT_ERROR, error);
    struct search *s = &c->search;
    while (!s->complete && work) {
        int r = evaluate(c, s, s->probe, error);
        if (r)
            return r;
        --work;
        search_position(s);
    }
    if (error)
        *error = U_ZERO_ERROR;
    if (!s->complete)
        return 0;
    *out = s->span;
    return 1;
}
