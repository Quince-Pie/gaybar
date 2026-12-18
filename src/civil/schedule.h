#ifndef GAYBAR_CIVIL_SCHEDULE_H
#define GAYBAR_CIVIL_SCHEDULE_H
#include "format.h"

struct gb_civil_schedule;
struct gb_civil_schedule_options {
    struct gb_civil_options format;
    size_t zone_bytes; /* Owned zone-name program/context quota, if needed. */
};
enum gb_civil_schedule_stage : uint32_t {
    GB_CIVIL_SCHEDULE_STATE,
    GB_CIVIL_SCHEDULE_FORMAT,
    GB_CIVIL_SCHEDULE_CALENDAR,
    GB_CIVIL_SCHEDULE_NAMES
};
struct gb_civil_schedule_error {
    int error, library_error;
    uint64_t at;
    enum gb_civil_schedule_stage stage;
    enum gb_civil_error_domain format_domain;
    uint32_t start, end, metadata_origin;
};
struct gb_civil_deadline {
    uint64_t at, revision;
    bool change;
};
/* Native-only composition. Component quotas cover the formatter and zone-name
 * program's owned capacities. The fixed coordinator/calendar records and ICU
 * dependency heap are separate accounting domains. No total-process memory
 * admission is claimed. Output must initially be null; failure preserves it. */
int gb_civil_schedule_create(struct gb_civil_schedule **out,
                             const struct gb_civil_schedule_options *options,
                             struct gb_civil_schedule_error *error);
void gb_civil_schedule_destroy(struct gb_civil_schedule **schedule);
size_t gb_civil_schedule_allocation(const struct gb_civil_schedule *schedule);
/* Render the requested current instant, then start a new forward search.
 * 0 <= at <= limit <= INT64_MAX ns. A failed begin preserves the previous
 * baseline/search. Successful begin expires the previous text borrow. The new
 * borrow survives all advance calls, including errors, until next successful
 * begin or destruction. Dependency initialization is deferred to advance. */
int gb_civil_schedule_begin(struct gb_civil_schedule *schedule, uint64_t at, uint64_t limit,
                            struct gb_civil_result *current, struct gb_civil_schedule_error *error);
/* 0 yields, 1 publishes the earliest different formatted bytes, or change=false
 * at limit if the complete bounded interval was checked/proved constant.
 * One work unit performs one bounded dependency operation or complete format
 * comparison. ICU internals and output-size work are not instruction-bounded.
 * Failed advance preserves out and the baseline, and can be retried. An error
 * identifies its exact future instant/stage; it is not a successful deadline
 * and need not mean that rendering the current baseline failed. */
int gb_civil_schedule_advance(struct gb_civil_schedule *schedule, uint32_t work,
                              struct gb_civil_deadline *out, struct gb_civil_schedule_error *error);
#endif
