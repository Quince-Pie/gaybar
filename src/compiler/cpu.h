#ifndef GAYBAR_COMPILER_CPU_H
#define GAYBAR_COMPILER_CPU_H
#include <stdint.h>

struct gb_cpu_profile {
    char *name, *features;
    uint32_t *cpus;
    uint32_t count;
};
/* Snapshot every CPU allowed to this compiler process. Restore its original
 * affinity on every path. Differing ISA sets use their intersection. */
[[nodiscard]] int gb_cpu_profile_create(struct gb_cpu_profile *profile);
void gb_cpu_profile_free(struct gb_cpu_profile *profile);

#endif
