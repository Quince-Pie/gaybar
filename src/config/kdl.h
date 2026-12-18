#ifndef GAYBAR_CONFIG_KDL_H
#define GAYBAR_CONFIG_KDL_H
#include "image.h"
#include "schema.h"

/* Parse KDL v2, lower the bar schema and produce a canonical owner-independent
 * GBC image. The budget includes parser, reduction and publication allocations. */
[[nodiscard]] int gb_kdl_config(struct gb_bytes source, size_t budget, struct gb_config_image *out,
                                struct gb_schema_error *error);
#endif
