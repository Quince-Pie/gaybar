#ifndef GAYBAR_COMPILER_HOST_CPU_H
#define GAYBAR_COMPILER_HOST_CPU_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif
struct gb_host_feature {
    const char *name;
    uint32_t length;
    bool enabled;
};
struct gb_host_cpu {
    const char *name;
    struct gb_host_feature *features;
    uint32_t count;
};
/* One owned allocation. Names are NUL-terminated; features are sorted and
 * unique at return. The caller may reduce its private enabled flags. */
struct gb_host_cpu *gb_host_cpu_probe(void);
void gb_host_cpu_free(struct gb_host_cpu *cpu);
char *gb_host_target_triple(void); /* malloc-owned result. */
#ifdef __cplusplus
}
#endif
#endif
