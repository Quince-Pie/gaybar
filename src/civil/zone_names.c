#include "zone_names.h"
#include <errno.h>
#include <stdlib.h>
#include <unicode/ucal.h>

static constexpr int64_t NX_MS = 1'000'000;
static constexpr int64_t NX_DST_RANGE = INT64_C(184) * 86'400'000;
/* The C calendar API returns separate signed 32-bit raw/DST offsets. Their
 * sum gives a proved bound, without guessing a number of nearby transitions. */
static constexpr int64_t NX_MIN_OFFSET = INT64_C(2) * INT32_MIN;
static constexpr int64_t NX_MAX_OFFSET = INT64_C(2) * INT32_MAX;
enum nx_phase : uint8_t { NX_IDLE, NX_REFERENCE, NX_COMPLETE };
struct nx_search {
    struct gb_civil_zone_span span;
    uint64_t after;
    int64_t offset, cursor;
    uint32_t reference;
    enum nx_phase phase;
};
struct gb_civil_zone_names {
    const void *owner;
    struct gb_civil_zone_data *data;
    UCalendar *zone, *reference;
    struct nx_search search;
    uint32_t active_reference;
    bool generic;
};
static thread_local unsigned char nx_owner;
static int nx_library(UErrorCode status, UErrorCode *error)
{
    if (error)
        *error = status;
    return status == U_MEMORY_ALLOCATION_ERROR ? -ENOMEM : -EINVAL;
}
static int nx_fail(struct gb_civil_zone_data_error *error, int code, UErrorCode status)
{
    if (error)
        *error = (struct gb_civil_zone_data_error){code, status, UINT32_MAX};
    return code;
}
int gb_civil_zone_names_create(struct gb_civil_zone_names **out, struct gb_bytes zone,
                               const char *locale, bool generic, size_t budget,
                               struct gb_civil_zone_data_error *error)
{
    if (!out || *out)
        return nx_fail(error, -EINVAL, U_ILLEGAL_ARGUMENT_ERROR);
    if (budget < sizeof(struct gb_civil_zone_names))
        return nx_fail(error, -ENOSPC, U_ZERO_ERROR);
    struct gb_civil_zone_names *n = calloc(1, sizeof(*n));
    if (!n)
        return nx_fail(error, -ENOMEM, U_MEMORY_ALLOCATION_ERROR);
    n->owner = &nx_owner;
    n->generic = generic;
    n->active_reference = UINT32_MAX;
    int r = gb_civil_zone_data_create(&n->data, zone, locale, generic, budget - sizeof(*n), error);
    if (r) {
        gb_civil_zone_names_destroy(&n);
        return r;
    }
    struct gb_civil_zone_reference own;
    r = gb_civil_zone_data_reference(n->data, 0, &own);
    UErrorCode status = U_ZERO_ERROR;
    if (!r)
        n->zone = ucal_open(own.id, (int32_t)own.length, "", UCAL_GREGORIAN, &status);
    if (r || U_FAILURE(status) || !n->zone) {
        gb_civil_zone_names_destroy(&n);
        return nx_fail(error, r ? r : nx_library(status, nullptr), status);
    }
    *out = n;
    if (error)
        *error = (struct gb_civil_zone_data_error){};
    return 0;
}
void gb_civil_zone_names_destroy(struct gb_civil_zone_names **out)
{
    if (!out || !*out)
        return;
    struct gb_civil_zone_names *n = *out;
    if (n->owner != &nx_owner)
        abort();
    ucal_close(n->reference);
    ucal_close(n->zone);
    gb_civil_zone_data_destroy(&n->data);
    free_sized(n, sizeof(*n));
    *out = nullptr;
}
size_t gb_civil_zone_names_allocation(const struct gb_civil_zone_names *n)
{
    return n ? sizeof(*n) + gb_civil_zone_data_allocation(n->data) : 0;
}
static int nx_transition(UCalendar *calendar, UTimeZoneTransitionType kind, int64_t *out,
                         bool *present, UErrorCode *error)
{
    UErrorCode status = U_ZERO_ERROR;
    UDate date;
    bool found = ucal_getTimeZoneTransitionDate(calendar, kind, &date, &status);
    if (U_FAILURE(status))
        return nx_library(status, error);
    if (found) {
        if (!(date >= -9007199254740991.0 && date <= 9007199254740991.0) ||
            date != (UDate)(int64_t)date)
            return nx_library(U_INTERNAL_PROGRAM_ERROR, error);
        *out = (int64_t)date;
    }
    *present = found;
    return 0;
}
static int nx_offsets(UCalendar *calendar, int64_t at, int32_t *raw, int32_t *dst,
                      UErrorCode *error)
{
    UErrorCode status = U_ZERO_ERROR;
    ucal_setMillis(calendar, (UDate)at, &status);
    int32_t r = ucal_get(calendar, UCAL_ZONE_OFFSET, &status),
            d = ucal_get(calendar, UCAL_DST_OFFSET, &status);
    if (U_FAILURE(status))
        return nx_library(status, error);
    *raw = r;
    *dst = d;
    return 0;
}
static void nx_candidate(struct nx_search *s, int64_t millis)
{
    if (millis < 0 || (uint64_t)millis > INT64_MAX / (uint64_t)NX_MS)
        return;
    uint64_t at = (uint64_t)millis * (uint64_t)NX_MS;
    if (at > s->after && at <= s->span.end)
        s->span = (struct gb_civil_zone_span){at, true};
}
static int nx_reference(struct gb_civil_zone_names *n, uint32_t index, UErrorCode *error)
{
    if (index == n->active_reference)
        return 0;
    struct gb_civil_zone_reference ref;
    int r = gb_civil_zone_data_reference(n->data, index, &ref);
    if (r)
        return r;
    UErrorCode status = U_ZERO_ERROR;
    /* A failed library mutation can leave scratch state uncertain. Invalidate
     * before touching it; an older search always reinstalls its exact zone. */
    n->active_reference = UINT32_MAX;
    if (!n->reference) {
        UCalendar *fresh = ucal_open(ref.id, (int32_t)ref.length, "", UCAL_GREGORIAN, &status);
        if (U_FAILURE(status)) {
            ucal_close(fresh);
            return nx_library(status, error);
        }
        n->reference = fresh;
    } else
        ucal_setTimeZone(n->reference, ref.id, (int32_t)ref.length, &status);
    if (U_FAILURE(status))
        return nx_library(status, error);
    if (!n->reference)
        return nx_library(U_INTERNAL_PROGRAM_ERROR, error);
    n->active_reference = index;
    return 0;
}
int gb_civil_zone_names_begin(struct gb_civil_zone_names *n, uint64_t after, uint64_t limit,
                              UErrorCode *error)
{
    if (!n || after > limit || limit > INT64_MAX)
        return nx_library(U_ILLEGAL_ARGUMENT_ERROR, error);
    if (n->owner != &nx_owner)
        return -EXDEV;
    struct nx_search s = {.span = {limit, false}, .after = after, .phase = NX_COMPLETE};
    if (after == limit) {
        n->search = s;
        if (error)
            *error = U_ZERO_ERROR;
        return 0;
    }
    struct gb_civil_zone_slice slice;
    struct gb_civil_zone_reference own;
    int r = gb_civil_zone_data_lookup(n->data, after, &slice);
    if (!r)
        r = gb_civil_zone_data_reference(n->data, 0, &own);
    if (r)
        return r;
    if (slice.end <= limit)
        s.span = (struct gb_civil_zone_span){slice.end, true};
    if (own.final_millis != INT64_MAX)
        nx_candidate(&s, own.final_millis);
    int64_t millis = (int64_t)(after / (uint64_t)NX_MS), next = 0, previous = 0;
    int32_t raw, dst;
    r = nx_offsets(n->zone, millis, &raw, &dst, error);
    if (r)
        return r;
    s.offset = (int64_t)raw + dst;
    bool has_next, has_previous;
    r = nx_transition(n->zone, UCAL_TZ_TRANSITION_NEXT, &next, &has_next, error);
    if (r)
        return r;
    if (has_next) {
        if (next <= millis)
            return nx_library(U_INTERNAL_PROGRAM_ERROR, error);
        nx_candidate(&s, next);
    }
    if (n->generic && slice.metazone) {
        if (!dst) {
            r = nx_transition(n->zone, UCAL_TZ_TRANSITION_PREVIOUS_INCLUSIVE, &previous,
                              &has_previous, error);
            if (r)
                return r;
            if (has_previous) {
                if (previous > millis)
                    return nx_library(U_INTERNAL_PROGRAM_ERROR, error);
                int64_t boundary = previous + NX_DST_RANGE;
                if (boundary > millis && boundary <= (int64_t)(s.span.end / (uint64_t)NX_MS)) {
                    r = nx_offsets(n->zone, previous - 1, &raw, &dst, error);
                    if (r)
                        return r;
                    if (dst)
                        nx_candidate(&s, boundary);
                }
            }
            if (has_next) {
                /* ICU uses next - date < 184 days. With integral milliseconds,
                 * the first true point is next - range + 1, not the threshold. */
                int64_t boundary = next - NX_DST_RANGE + 1;
                if (boundary > millis && boundary <= (int64_t)(s.span.end / (uint64_t)NX_MS)) {
                    r = nx_offsets(n->zone, next, &raw, &dst, error);
                    if (r)
                        return r;
                    if (dst)
                        nx_candidate(&s, boundary);
                }
            }
        }
        if (slice.reference) {
            struct gb_civil_zone_reference ref;
            r = gb_civil_zone_data_reference(n->data, slice.reference, &ref);
            if (r)
                return r;
            if (ref.final_millis != INT64_MAX)
                nx_candidate(&s, ref.final_millis - s.offset);
            s.reference = slice.reference;
            s.cursor = millis + s.offset - NX_MAX_OFFSET;
            s.phase = NX_REFERENCE;
        }
    }
    n->search = s;
    if (error)
        *error = U_ZERO_ERROR;
    return 0;
}
int gb_civil_zone_names_advance(struct gb_civil_zone_names *n, uint32_t work,
                                struct gb_civil_zone_span *out, UErrorCode *error)
{
    if (!n || !out)
        return nx_library(U_ILLEGAL_ARGUMENT_ERROR, error);
    if (n->owner != &nx_owner)
        return -EXDEV;
    if (n->search.phase == NX_IDLE)
        return nx_library(U_ILLEGAL_ARGUMENT_ERROR, error);
    struct nx_search *s = &n->search;
    while (s->phase == NX_REFERENCE && work) {
        int r = nx_reference(n, s->reference, error);
        if (r)
            return r;
        UErrorCode status = U_ZERO_ERROR;
        ucal_setMillis(n->reference, (UDate)s->cursor, &status);
        if (U_FAILURE(status))
            return nx_library(status, error);
        int64_t next;
        bool exists;
        r = nx_transition(n->reference, UCAL_TZ_TRANSITION_NEXT, &next, &exists, error);
        if (r)
            return r;
        if (!exists) {
            s->phase = NX_COMPLETE;
            break;
        }
        if (next <= s->cursor)
            return nx_library(U_INTERNAL_PROGRAM_ERROR, error);
        int64_t earliest = next + NX_MIN_OFFSET - s->offset;
        int64_t last_ms = (int64_t)(s->span.end / (uint64_t)NX_MS);
        if (earliest > last_ms ||
            (s->span.boundary && earliest == last_ms && s->span.end % (uint64_t)NX_MS == 0)) {
            s->phase = NX_COMPLETE;
            break;
        }
        int32_t raw_before, dst_before, raw_after, dst_after;
        r = nx_offsets(n->reference, next - 1, &raw_before, &dst_before, error);
        if (!r)
            r = nx_offsets(n->reference, next, &raw_after, &dst_after, error);
        if (r)
            return r;
        nx_candidate(s, next + (int64_t)raw_before + dst_before - s->offset);
        nx_candidate(s, next + (int64_t)raw_after + dst_after - s->offset);
        s->cursor = next;
        --work;
    }
    if (error)
        *error = U_ZERO_ERROR;
    if (s->phase != NX_COMPLETE)
        return 0;
    *out = s->span;
    return 1;
}
