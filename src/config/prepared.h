#ifndef GAYBAR_CONFIG_PREPARED_H
#define GAYBAR_CONFIG_PREPARED_H
#include "schema.h"
/* Native preparation boundary. Parses KDL, compiles declarations and selectors,
 * then transfers the actual compiled schedules in a sealed anonymous file.
 * budget bounds tracked construction storage and eventual mapped storage;
 * dependency allocations, borrowed request bytes and file page cache are not
 * counted as C allocations. The supervisor enforces elapsed-time deadlines;
 * whole-process memory admission remains a separate release gate. Failure
 * publishes no descriptor or partial declarations. */
[[nodiscard]] int gb_declarations_prepare_file(int *fd, struct gb_bytes source, size_t budget,
                                               struct gb_schema_error *error);
/* Only accept successful resources from our installed native configuration
 * service. Seals do not prove producer identity. This checks geometry in
 * constant work and adopts the producer's structural invariant, without
 * rescanning KDL, GBC nodes, declarations, templates or selectors. Not an
 * admission API for arbitrary or persisted files; no compatibility decoder. */
[[nodiscard]] int gb_declarations_map_trusted(struct gb_declarations **out, int fd, size_t budget);
struct gb_bytes gb_declarations_source(const struct gb_declarations *declarations);
#endif
