#ifndef GAYBAR_PROVIDERS_DATETIME_CLOCK_H
#define GAYBAR_PROVIDERS_DATETIME_CLOCK_H
#include "module/sdk.h"

enum : unsigned { GB_DATETIME_TIME, GB_DATETIME_CHANGES, GB_DATETIME_CLOCKS };
enum : uint32_t {
    GB_DATETIME_FMT_TIMEZONE = 1u << 0,
    GB_DATETIME_FMT_LOCALE = 1u << 1,
    GB_DATETIME_TZ_MAX = 128,
    GB_DATETIME_LOCALE_MAX = 60
};
struct gb_datetime_clock {
    struct gb_module_grant grants[GB_DATETIME_CLOCKS];
    uint64_t issued[GB_DATETIME_CLOCKS], pending[GB_DATETIME_CLOCKS];
    uint64_t time_generation, time_deadline, cancel_operation, cancel_target;
    struct gb_clock_observation observation;
    uint64_t deadline;
    uint32_t formatting, seen_formatting;
    uint16_t timezone_len, locale_len;
    uint8_t timezone[GB_DATETIME_TZ_MAX], locale[GB_DATETIME_LOCALE_MAX];
    bool observed, wanted, refresh_ambient;
};
/* Distinct grants share one monitor identity. The change watch remains live
 * during local work; at most one wait per grant is owned at any instant. */
int gb_datetime_clock_init(struct gb_datetime_clock *clock, const struct gb_module_call *call);
/* 1 installs a newer observation, 0 consumes an obsolete completion. Matching
 * terminal errors are returned after retiring their operation. Other invalid
 * records preserve state. Generation authority precedes observation time. */
int gb_datetime_clock_event(struct gb_datetime_clock *clock, const struct gb_record_view *record);
/* Merge a validated observation from another grant on the same monitor. */
int gb_datetime_clock_observe(struct gb_datetime_clock *clock,
                              const struct gb_clock_observation *observation);
int gb_datetime_clock_deadline(struct gb_datetime_clock *clock, uint64_t deadline);
/* 1 needs another credit-bearing turn, 0 has no locally issuable request.
 * Normal ticks need no cancellation. An earlier discovered deadline cancels
 * the exact old wait and observes both its result and intent acknowledgment
 * before reuse, while the separate change watch remains live. */
int gb_datetime_clock_drive(struct gb_datetime_clock *clock);
#endif
