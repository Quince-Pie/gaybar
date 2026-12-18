#ifndef GAYBAR_SYSTEM_ADDRESS_SPACE_H
#define GAYBAR_SYSTEM_ADDRESS_SPACE_H
#include <stdint.h>

struct gb_address_space_limit {
    uint64_t initial_bytes, limit_bytes;
};
/* Linux mm.total_vm, as exported by /proc/self/statm. No heap allocation. */
int gb_address_space_current(uint64_t *bytes);
/* Dedicated post-exec worker only: irreversibly lower soft/hard RLIMIT_AS.
 * Never relax an inherited limit. The effective ceiling is page-rounded and
 * returned explicitly. Refuse a ceiling below the current mapping footprint.
 * Failure preserves out, but an error after setrlimit may leave a tighter
 * process limit installed; such a worker must not continue initialization. */
int gb_address_space_apply(uint64_t requested, struct gb_address_space_limit *out);
#endif
