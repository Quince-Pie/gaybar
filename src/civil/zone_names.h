#ifndef GAYBAR_CIVIL_ZONE_NAMES_H
#define GAYBAR_CIVIL_ZONE_NAMES_H
#include "zone_data.h"

struct gb_civil_zone_names;
struct gb_civil_zone_span {
    uint64_t end;
    bool boundary;
};
/* Internal formatter dependency: an explicit zone and already validated ICU
 * locale ID, with immutable pinned data. generic=false covers specific names;
 * true covers both specific and generic names. No process-global TZ/locale
 * mutation. Owned allocation quota excludes ICU heap/cache allocations. */
int gb_civil_zone_names_create(struct gb_civil_zone_names **out, struct gb_bytes zone,
                               const char *locale, bool generic, size_t budget,
                               struct gb_civil_zone_data_error *error);
void gb_civil_zone_names_destroy(struct gb_civil_zone_names **names);
size_t gb_civil_zone_names_allocation(const struct gb_civil_zone_names *names);
/* One owner thread. 0 <= after <= limit <= INT64_MAX ns. Failed begin preserves
 * an earlier search. Success replaces it. Fine time/calendar fields are not
 * covered by this component. Full-text comparison may discard its candidates. */
int gb_civil_zone_names_begin(struct gb_civil_zone_names *names, uint64_t after, uint64_t limit,
                              UErrorCode *error);
/* One unit examines one reference-zone transition. 0 yields, 1 publishes,
 * negative preserves out and permits retry. boundary=true certifies constant
 * name dependencies on [after,end); false on [after,end], with end=limit. */
int gb_civil_zone_names_advance(struct gb_civil_zone_names *names, uint32_t work,
                                struct gb_civil_zone_span *out, UErrorCode *error);
#endif
