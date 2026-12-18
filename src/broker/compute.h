#ifndef GAYBAR_BROKER_COMPUTE_H
#define GAYBAR_BROKER_COMPUTE_H
#include <stdint.h>

/* All state belongs to the native provider owner. Only opted-in providers
 * allocate this record. The guest supplies demand and a tuning observation;
 * the process clock supplies the independent CPU charge. */
struct gb_compute {
    double share;
    uint64_t target_ns, start_wall, start_cpu, charged, eligible, wake;
    uint32_t estimate, ceiling, offered;
    uint64_t calls, steps, cpu_ns, attempts;
};
static inline uint64_t gb_compute_due(const struct gb_compute *s, bool events)
{
    if (!events && !s->ceiling)
        return UINT64_MAX;
    return !events && s->wake > s->eligible ? s->wake : s->eligible;
}
static inline void gb_compute_charge(struct gb_compute *s, uint64_t cpu)
{
    s->charged = cpu - s->start_cpu;
    ++s->calls;
    s->steps += s->offered != 0;
    s->cpu_ns += s->charged; /* Disjoint intervals of one nonwrapping process clock. */
    s->eligible = 0;
    if (s->share >= 1 || !s->charged)
        return;
    long double spacing = (long double)s->charged / (long double)s->share;
    uint64_t room = s->start_wall < UINT64_MAX - 1 ? UINT64_MAX - 1 - s->start_wall : 0;
    if (spacing >= (long double)room)
        s->eligible = UINT64_MAX - 1;
    else {
        uint64_t ns = (uint64_t)spacing;
        s->eligible = s->start_wall + ns + (spacing > (long double)ns);
    }
}
static inline void gb_compute_report(struct gb_compute *s, uint32_t used, uint32_t ceiling,
                                     uint64_t wake)
{
    s->attempts = UINT64_MAX - s->attempts < used ? UINT64_MAX : s->attempts + used;
    if (used && used == s->offered && s->charged) {
        __uint128_t desired = (__uint128_t)s->target_ns * used / s->charged;
        uint32_t low = used / 4 ? used / 4 : 1;
        uint32_t high = used > UINT32_MAX / 4 ? UINT32_MAX : used * 4;
        s->estimate = desired < low ? low : desired > high ? high : (uint32_t)desired;
    }
    s->ceiling = ceiling;
    s->wake = wake;
}
#endif
