#ifndef GAYBAR_SOURCE_SEED_H
#define GAYBAR_SOURCE_SEED_H

#include <stdint.h>

enum { GB_SEED_REQUEST_MAGIC = 0x31445347, GB_SEED_HEADER = 12, GB_SEED_REPLY = 12 };

/* Relative source and destination names resolve under their respective directory
 * descriptors. Absolute names use the process root. No seed replaces an incumbent. */
[[nodiscard]] int gb_seed_materialize(int source_root, const char *source_path, int target_root,
                                      const char *target_path, bool *source_error);

#endif
