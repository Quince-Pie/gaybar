#ifndef GAYBAR_CIVIL_CALENDAR_H
#define GAYBAR_CIVIL_CALENDAR_H
#include "pattern.h"
#include <unicode/ucal.h>

struct gb_civil_calendar;
enum gb_civil_zone_dependency : uint8_t { GB_CIVIL_ZONE_SPECIFIC = 1, GB_CIVIL_ZONE_GENERIC = 2 };
struct gb_civil_calendar_span {
    uint64_t end;
    bool boundary;
    bool zone; /* The boundary includes a zone-rule transition. */
};
/* Internal native component. The source is a formatter's ICU calendar with
 * its default calendar rules and explicit locale/zone. The civil calendar
 * copy preserves week preferences; the zone-only context is Gregorian. Zone
 * identity refers to the same immutable ICU data generation. Neither the
 * source nor the prepared pattern is retained.
 * ICU heap allocations belong to the enclosing dependency-memory domain. */
int gb_civil_calendar_create(struct gb_civil_calendar **out, const struct gb_civil_pattern *pattern,
                             const UCalendar *source, UErrorCode *error);
void gb_civil_calendar_destroy(struct gb_civil_calendar **calendar);
size_t gb_civil_calendar_allocation(const struct gb_civil_calendar *calendar);
/* Zone-name dependencies are exported separately: a calendar span does not
 * certify that a specific/generic zone NAME stays unchanged in that span. */
uint8_t gb_civil_calendar_zone_dependencies(const struct gb_civil_calendar *calendar);
/* Linux realtime scheduling domain: 0 <= after <= limit <= INT64_MAX ns.
 * Successful begin replaces an existing search. A failed begin preserves it.
 * Setup evaluates at most three local-day signatures, including validation
 * of an arithmetic hint. All operations belong to the creating thread. */
int gb_civil_calendar_begin(struct gb_civil_calendar *calendar, uint64_t after, uint64_t limit,
                            UErrorCode *error);
/* Finds the next candidate for changed intrinsic calendar fields or UTC
 * offset, bounded by limit. boundary=true certifies a constant dependency
 * span [after,end); false certifies [after,end], with end=limit. Candidates
 * can still render the same text. A complete text scheduler must combine the
 * exported zone-name dependencies and compare full rendered results.
 * One work unit evaluates one local-day signature. 0 yields, 1 publishes a
 * complete span, negative reports failure without changing out. Failed work
 * may be retried. No owned allocation or recursive traversal in the search;
 * dependency-internal allocation is outside this claim. */
int gb_civil_calendar_advance(struct gb_civil_calendar *calendar, uint32_t work,
                              struct gb_civil_calendar_span *out, UErrorCode *error);
#endif
