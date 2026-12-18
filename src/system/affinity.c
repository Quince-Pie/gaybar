#include "affinity.h"
#include "worker/wire.h"

#include <errno.h>
#include <limits.h>
#include <stdckdint.h>
#include <stdlib.h>

int gb_affinity_get(struct gb_affinity *affinity)
{
    if (!affinity)
        return -EINVAL;
    *affinity = (struct gb_affinity){};
    size_t bytes = sizeof(cpu_set_t);
    for (;;) {
        cpu_set_t *mask = calloc(1, bytes);
        if (!mask)
            return -ENOMEM;
        if (sched_getaffinity(0, bytes, mask) == 0) {
            *affinity = (struct gb_affinity){mask, bytes};
            return 0;
        }
        int error = errno;
        free_sized(mask, bytes);
        if (error != EINVAL)
            return -error;
        if (ckd_mul(&bytes, bytes, 2))
            return -EOVERFLOW;
    }
}

void gb_affinity_free(struct gb_affinity *affinity)
{
    if (affinity && affinity->mask) {
        free_sized(affinity->mask, affinity->bytes);
        *affinity = (struct gb_affinity){};
    }
}

int gb_affinity_check_domain(const uint8_t *cpus, uint32_t count)
{
    if (!cpus || !count)
        return -EINVAL;
    struct gb_affinity current;
    int result = gb_affinity_get(&current);
    if (result < 0)
        return result;
    unsigned matched = 0;
    uint32_t previous = 0;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t cpu = gb_get_u32(cpus + (size_t)i * 4);
        if (cpu > INT_MAX || (i && cpu <= previous)) {
            result = -EINVAL;
            break;
        }
        previous = cpu;
        if ((size_t)cpu / CHAR_BIT < current.bytes && CPU_ISSET_S(cpu, current.bytes, current.mask))
            ++matched;
    }
    if (!result && matched != (unsigned)CPU_COUNT_S(current.bytes, current.mask))
        result = -EXDEV;
    if (!result && sched_setaffinity(0, current.bytes, current.mask) < 0)
        result = -errno;
    gb_affinity_free(&current);
    return result;
}
