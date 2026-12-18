#ifndef GAYBAR_CIVIL_ZONE_DATA_H
#define GAYBAR_CIVIL_ZONE_DATA_H
#include "protocol/value.h"
#include <unicode/utypes.h>

struct gb_civil_zone_data;
struct gb_civil_zone_slice {
    uint64_t end; /* Exclusive; INT64_MAX + 1 ends the Linux clock domain. */
    uint32_t reference, origin;
    bool metazone;
};
struct gb_civil_zone_reference {
    const UChar *id;
    uint32_t length;
    /* ICU's historic/final-rule implementation switch, in epoch milliseconds.
     * INT64_MAX means absent. This is also a local-wall-time breakpoint. */
    int64_t final_millis;
};
struct gb_civil_zone_data_error {
    int error, library_error;
    uint32_t origin; /* Original metazone mapping index; UINT32_MAX otherwise. */
};
/* Immutable prepared dependencies from pinned ICU data. Input zone may be an
 * alias; reference zero is its canonical CLDR identity. Locale is the already
 * validated, NUL-terminated ICU locale ID from the formatter. Generic names
 * require regional reference-zone mappings; specific names do not.
 * Failure preserves initially-null output. Quota counts owned capacities,
 * including construction scratch, and excludes ICU's heap and allocator metadata. */
int gb_civil_zone_data_create(struct gb_civil_zone_data **out, struct gb_bytes zone,
                              const char *locale, bool generic, size_t budget,
                              struct gb_civil_zone_data_error *error);
void gb_civil_zone_data_destroy(struct gb_civil_zone_data **data);
size_t gb_civil_zone_data_allocation(const struct gb_civil_zone_data *data);
uint32_t gb_civil_zone_data_references(const struct gb_civil_zone_data *data);
uint32_t gb_civil_zone_data_slices(const struct gb_civil_zone_data *data);
const char *gb_civil_zone_data_region(const struct gb_civil_zone_data *data);
int gb_civil_zone_data_reference(const struct gb_civil_zone_data *data, uint32_t reference,
                                 struct gb_civil_zone_reference *out);
/* A total, ordered, disjoint partition, including explicit gaps in metazone
 * data. A gap has metazone=false and origin=UINT32_MAX. No reference means
 * reference zero (the selected zone). Returned IDs borrow the immutable data. */
int gb_civil_zone_data_lookup(const struct gb_civil_zone_data *data, uint64_t at,
                              struct gb_civil_zone_slice *out);
#endif
