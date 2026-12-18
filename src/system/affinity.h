#ifndef GAYBAR_SYSTEM_AFFINITY_H
#define GAYBAR_SYSTEM_AFFINITY_H

#include <sched.h>
#include <stddef.h>
#include <stdint.h>

struct gb_affinity {
    cpu_set_t *mask;
    size_t bytes;
};
[[nodiscard]] int gb_affinity_get(struct gb_affinity *affinity);
void gb_affinity_free(struct gb_affinity *affinity);
/* Verify that every currently allowed CPU is in the certified sorted LE u32
 * domain, then freeze that currently allowed set. Newly hotplugged CPUs cannot
 * silently expand the execution domain; expansion requires fresh preparation. */
[[nodiscard]] int gb_affinity_check_domain(const uint8_t *cpus, uint32_t count);

#endif
