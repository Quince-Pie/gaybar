#include "datetime_clock.h"

#include <string.h>

int gb_datetime_clock_init(struct gb_datetime_clock *clock, const struct gb_module_call *call)
{
    if (!clock || !call)
        return -GB_EINVAL;
    struct gb_datetime_clock value = {.wanted = true, .deadline = UINT64_MAX};
    int r = gb_module_grant(call, GB_BYTES_LITERAL("time"), GB_CAP_CLOCK,
                            &value.grants[GB_DATETIME_TIME]);
    if (r)
        return r;
    if (!value.grants[0].source || !value.grants[0].capability)
        return -GB_EINVAL;
    r = gb_module_grant(call, GB_BYTES_LITERAL("changes"), GB_CAP_CLOCK,
                        &value.grants[GB_DATETIME_CHANGES]);
    if (r == -GB_EPERM) {
        value.grants[GB_DATETIME_CHANGES] = (struct gb_module_grant){};
    } else if (r) {
        return r;
    } else if (!value.grants[1].source || value.grants[0].source != value.grants[1].source ||
               !value.grants[1].capability ||
               value.grants[0].capability == value.grants[1].capability) {
        return -GB_EINVAL;
    }
    constexpr uint64_t known_fmt = GB_DATETIME_FMT_TIMEZONE | GB_DATETIME_FMT_LOCALE;
    if ((value.grants[0].limit & ~known_fmt) || (value.grants[1].limit & ~known_fmt))
        return -GB_EPROTO;
    value.formatting = (uint32_t)(value.grants[0].limit | value.grants[1].limit);
    *clock = value;
    return 0;
}
static int record_ambient(struct gb_datetime_clock *clock, unsigned index,
                          const struct gb_module_clock_result *result, bool generation_changed)
{
    uint32_t gfmt = (uint32_t)clock->grants[index].limit;
    if (((gfmt & GB_DATETIME_FMT_TIMEZONE) != 0) != (result->timezone.length != 0) ||
        ((gfmt & GB_DATETIME_FMT_LOCALE) != 0) != (result->locale.length != 0))
        return -GB_EPROTO;
    if (generation_changed)
        clock->seen_formatting = 0;
    if (result->observation.generation == clock->observation.generation) {
        if (result->timezone.length) {
            memcpy(clock->timezone, result->timezone.data, result->timezone.length);
            clock->timezone_len = (uint16_t)result->timezone.length;
            clock->seen_formatting |= GB_DATETIME_FMT_TIMEZONE;
        }
        if (result->locale.length) {
            memcpy(clock->locale, result->locale.data, result->locale.length);
            clock->locale_len = (uint16_t)result->locale.length;
            clock->seen_formatting |= GB_DATETIME_FMT_LOCALE;
        }
        uint32_t missing = clock->formatting & ~clock->seen_formatting;
        clock->refresh_ambient = (missing & (uint32_t)clock->grants[GB_DATETIME_TIME].limit) != 0;
    }
    return 0;
}
int gb_datetime_clock_event(struct gb_datetime_clock *clock, const struct gb_record_view *record)
{
    if (!clock)
        return -GB_EINVAL;
    if (record && record->kind == GB_EVENT_CANCEL) {
        struct gb_module_cancel_result canceled;
        int r = gb_module_cancel_event(record, &canceled);
        if (r)
            return r;
        if (!clock->cancel_operation || canceled.operation != clock->cancel_operation ||
            canceled.target != clock->cancel_target ||
            canceled.capability != clock->grants[GB_DATETIME_TIME].capability)
            return -GB_EPROTO;
        clock->cancel_operation = 0;
        return canceled.status == 0 || canceled.status == -GB_ENOENT ||
                       canceled.status == -GB_ESTALE
                   ? 0
                   : canceled.status;
    }
    struct gb_module_clock_result result;
    int r = gb_module_clock_event(record, &result);
    if (r)
        return r;
    unsigned index;
    for (index = 0; index < GB_DATETIME_CLOCKS; ++index)
        if (clock->grants[index].capability && clock->grants[index].capability == result.capability)
            break;
    if (index == GB_DATETIME_CLOCKS || !clock->pending[index] ||
        result.operation != clock->pending[index] ||
        (!result.status && result.source != clock->grants[index].source))
        return -GB_EPROTO;
    clock->pending[index] = 0;
    if (result.status == -GB_ECANCELED && index == GB_DATETIME_TIME &&
        result.operation == clock->cancel_target)
        return 0;
    if (result.status)
        return result.status;
    uint64_t prev_gen = clock->observed ? clock->observation.generation : 0;
    uint32_t prev_seen = clock->seen_formatting;
    r = gb_datetime_clock_observe(clock, &result.observation);
    if (r < 0)
        return r;
    int meta_r =
        record_ambient(clock, index, &result, r > 0 && result.observation.generation != prev_gen);
    if (meta_r)
        return meta_r;
    return r > 0 || clock->seen_formatting != prev_seen ? 1 : 0;
}
int gb_datetime_clock_observe(struct gb_datetime_clock *clock,
                              const struct gb_clock_observation *next)
{
    if (!clock || !next || !next->generation || next->monotonic_before > next->monotonic_after ||
        (next->changes & ~(GB_CLOCK_DEADLINE | GB_CLOCK_CHANGED)))
        return -GB_EPROTO;
    const struct gb_clock_observation *old = &clock->observation;
    if (clock->observed &&
        (next->generation < old->generation ||
         (next->generation == old->generation && next->monotonic_after <= old->monotonic_after)))
        return 0;
    if (clock->observed && next->generation != old->generation) {
        clock->seen_formatting = 0;
        clock->refresh_ambient =
            (clock->formatting & (uint32_t)clock->grants[GB_DATETIME_TIME].limit) != 0;
    }
    clock->observation = *next;
    clock->observed = true;
    clock->wanted = false;
    return 1;
}
int gb_datetime_clock_deadline(struct gb_datetime_clock *clock, uint64_t deadline)
{
    if (!clock || !clock->observed)
        return -GB_EINVAL;
    if (deadline != UINT64_MAX && deadline > INT64_MAX)
        return -GB_ERANGE;
    clock->deadline = deadline;
    clock->wanted = true;
    return 0;
}
int gb_datetime_clock_drive(struct gb_datetime_clock *clock)
{
    if (!clock)
        return -GB_EINVAL;
    /* Install the continuous invalidation watch before a finite time wait. */
    for (unsigned turn = 0; turn < GB_DATETIME_CLOCKS; ++turn) {
        unsigned index = GB_DATETIME_CHANGES - turn;
        if (!clock->grants[index].capability)
            continue;
        if (index == GB_DATETIME_TIME && clock->cancel_target) {
            if (clock->pending[index] || clock->cancel_operation)
                continue;
            clock->cancel_target = 0;
        }
        bool want_time =
            clock->wanted || (!clock->pending[GB_DATETIME_TIME] && clock->refresh_ambient);
        if (index == GB_DATETIME_CHANGES ? !clock->observed || clock->pending[index] : !want_time)
            continue;
        bool cancel = index == GB_DATETIME_TIME && clock->pending[index];
        if (cancel && (clock->time_generation != clock->observation.generation ||
                       clock->time_deadline <= clock->deadline))
            continue;
        if (!gb_module_request_credits() || gb_module_output_available() < GB_RECORD_HEADER + 32)
            return 1;
        if (clock->issued[index] == UINT64_MAX)
            return -GB_EOVERFLOW;
        uint64_t operation = clock->issued[index] + 1;
        bool time_probe = index == GB_DATETIME_TIME && !cancel && clock->refresh_ambient;
        bool changes_probe = index == GB_DATETIME_CHANGES &&
                             ((clock->formatting & ~clock->seen_formatting) &
                              (uint32_t)clock->grants[GB_DATETIME_CHANGES].limit) != 0;
        uint64_t req_gen = (time_probe || changes_probe) ? 0
                           : clock->observed             ? clock->observation.generation
                                                         : 0;
        uint64_t deadline =
            index == GB_DATETIME_CHANGES || time_probe ? UINT64_MAX : clock->deadline;
        int r = cancel ? gb_module_cancel(clock->grants[index].capability, operation,
                                          clock->pending[index])
                       : gb_module_clock(clock->grants[index].capability, operation,
                                         clock->grants[index].source, req_gen, deadline);
        if (r)
            return r;
        clock->issued[index] = operation;
        if (cancel) {
            clock->cancel_operation = operation;
            clock->cancel_target = clock->pending[index];
        } else {
            clock->pending[index] = operation;
        }
        if (index == GB_DATETIME_TIME && !cancel) {
            clock->time_generation = req_gen;
            clock->time_deadline = deadline;
            if (time_probe)
                clock->refresh_ambient = false;
            else
                clock->wanted = false;
        }
    }
    return 0;
}
