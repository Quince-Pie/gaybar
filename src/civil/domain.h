#ifndef GAYBAR_CIVIL_DOMAIN_H
#define GAYBAR_CIVIL_DOMAIN_H
#include <stddef.h>
#include <stdint.h>

enum : int { GB_CIVIL_DOMAIN_STATE_EXIT = 87, GB_CIVIL_DOMAIN_MEMORY_EXIT = 88 };
struct gb_civil_domain_stats {
    size_t limit, live_bytes, peak_bytes, live_blocks;
    uint64_t allocations;
};
/* A fresh, supervised process with finite RLIMIT_AS must call this before any
 * ICU use. One owner thread; installation lasts for the process lifetime.
 * The quota counts retained ICU allocation requests plus our aligned headers.
 * RLIMIT_AS separately bounds mappings, allocator overhead/retention and resize
 * peaks. Neither quota counts kernel memory or promises a process RSS value.
 * Allocator denial terminates the process before ICU can swallow failure or
 * dereference null. The supervisor must preserve prior committed model output. */
int gb_civil_domain_start(size_t icu_bytes);
int gb_civil_domain_stats(struct gb_civil_domain_stats *out);
#endif
