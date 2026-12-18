#ifndef GAYBAR_SYSTEM_CLOCK_H
#define GAYBAR_SYSTEM_CLOCK_H
#include "protocol/clock.h"
/* Zero-initialize. One native owner thread; no process-global TZ/locale state.
 * The caller duplicates fd into the reactor and retires that watch before close.
 * One monitor can serve the earliest deadline of many clock clients. */
struct gb_clock_monitor {
    const void *owner;
    uint64_t generation, deadline;
    int fd;
    uint32_t pending;
};
int gb_clock_monitor_open(struct gb_clock_monitor *monitor);
/* Absolute CLOCK_REALTIME ns. UINT64_MAX means change notifications only.
 * Finite deadlines use Linux's signed 64-bit ktime range; 0 is already due.
 * Rearming preserves observed notifications and clock-discontinuity state.
 * Deadline readiness is a coalesced wakeup, not a request completion: the
 * caller owns its deadline queue and checks it against fresh observations.
 * Same-deadline calls avoid timerfd_settime; expiration does not make a repeated
 * request for that past deadline into a new timer. An observed clock change
 * invalidates that cache even after its notification is consumed. A client reconciles against
 * the observation before choosing its next deadline. */
int gb_clock_monitor_arm(struct gb_clock_monitor *monitor, uint64_t deadline);
/* Observe always samples; next returns 1 with an event, 0 when none, or error.
 * Both consume at most one nonblocking timerfd read and publish output only
 * after all samples succeed. Failed sampling retains pending notification state. */
int gb_clock_monitor_observe(struct gb_clock_monitor *monitor,
                             struct gb_clock_observation *observation);
int gb_clock_monitor_next(struct gb_clock_monitor *monitor,
                          struct gb_clock_observation *observation);
/* Local notification state after arm/failed sampling must prevent a blocking
 * reactor wait even if timerfd no longer has readable bytes. */
bool gb_clock_monitor_pending(const struct gb_clock_monitor *monitor);
/* Record an external clock/timezone/locale metadata invalidation, advancing the
 * monitor generation and retaining GB_CLOCK_CHANGED without touching global state. */
int gb_clock_monitor_invalidate(struct gb_clock_monitor *monitor);
int gb_clock_monitor_close(struct gb_clock_monitor *monitor);

enum : uint32_t {
    GB_CLOCK_FORMAT_TIMEZONE = 1u << 0,
    GB_CLOCK_FORMAT_LOCALE = 1u << 1,
    GB_CLOCK_TIMEZONE_MAX = 128,
    GB_CLOCK_LOCALE_MAX = 60,
    GB_CLOCK_METADATA_HEADER = 4,
    GB_CLOCK_FORMATTED_MAX_BYTES = GB_CLOCK_OBSERVATION_BYTES + GB_CLOCK_METADATA_HEADER +
                                   GB_CLOCK_TIMEZONE_MAX + GB_CLOCK_LOCALE_MAX
};
int gb_clock_formatted_read(struct gb_bytes bytes, struct gb_clock_observation *observation,
                            struct gb_bytes *tz_out, struct gb_bytes *locale_out);
#endif
