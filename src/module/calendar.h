#ifndef GAYBAR_MODULE_CALENDAR_H
#define GAYBAR_MODULE_CALENDAR_H
#include "buffer.h"
#include "protocol/civil.h"

/* Pure formatting: explicit locale, zone and timestamp. Clock observations and
 * notifications use the separate clock capability. No host pointers cross ABI. */
struct gb_module_calendar {
    struct gb_buffer exchange;
    uint64_t domain, icu_bytes, address_bytes;
    uint32_t input_bytes, output_bytes, work;
};
struct gb_module_calendar_context {
    uint64_t domain, handle, revision;
    uint32_t output_bytes;
};
struct gb_module_calendar_options {
    struct gb_bytes pattern, locale, zone;
    uint64_t format_bytes, zone_bytes;
    uint32_t output_bytes;
};

/* All owners start zeroed. Native contexts live until DROP or worker teardown;
 * free releases only the SDK exchange buffer. Do not serialize native handles
 * as restorable state: their domain belongs to one worker incarnation. */
[[nodiscard]] int gb_module_calendar_open(struct gb_module_calendar *calendar);
void gb_module_calendar_free(struct gb_module_calendar *calendar);
/* Zero means a complete validated reply, including native rejection in status.
 * Negative means no usable reply. Native rejection preserves context/revision.
 * Text borrows the exchange buffer until the next call on this calendar. CREATE
 * accepts strings borrowing that buffer and copies them before replacing it. */
[[nodiscard]] int gb_module_calendar_create(struct gb_module_calendar *calendar,
                                            const struct gb_module_calendar_options *options,
                                            struct gb_module_calendar_context *context,
                                            struct gb_civil_reply *reply);
[[nodiscard]] int gb_module_calendar_begin(struct gb_module_calendar *calendar,
                                           struct gb_module_calendar_context *context, uint64_t at,
                                           uint64_t limit, struct gb_civil_reply *reply);
[[nodiscard]] int gb_module_calendar_advance(struct gb_module_calendar *calendar,
                                             const struct gb_module_calendar_context *context,
                                             uint32_t work, struct gb_civil_reply *reply);
[[nodiscard]] int gb_module_calendar_drop(struct gb_module_calendar *calendar,
                                          struct gb_module_calendar_context *context,
                                          struct gb_civil_reply *reply);
#endif
