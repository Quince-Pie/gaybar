#ifndef GAYBAR_GPU_ADMISSION_H
#define GAYBAR_GPU_ADMISSION_H
#include <stdint.h>
/* One visible image per peer and one replacement shared among changing
 * outputs. Return the largest size s with peers+s+max(s,largest)<=limit.
 * The single-slot policy only needs the first two terms. */
static inline uint64_t gb_gpu_preferred_bytes(uint64_t limit, uint64_t peers, uint64_t largest,
                                              bool replacement)
{
    if (peers >= limit)
        return 0;
    uint64_t available = limit - peers;
    if (!replacement)
        return available;
    if (largest >= available)
        return 0;
    uint64_t removal = available - largest;
    return removal < available / 2 ? removal : available / 2;
}
struct gb_gpu_demand {
    __uint128_t total;
    uint64_t largest, second;
};
static inline void gb_gpu_demand_add(struct gb_gpu_demand *d, uint64_t bytes)
{
    d->total += bytes;
    if (bytes >= d->largest) {
        d->second = d->largest;
        d->largest = bytes;
    } else if (bytes > d->second)
        d->second = bytes;
}
/* The caller removes one known member, or zero when the view was omitted. */
static inline uint64_t gb_gpu_demand_except(const struct gb_gpu_demand *d, uint64_t bytes,
                                            uint64_t limit, bool replacement)
{
    __uint128_t others = d->total - bytes;
    return others >= limit
               ? 0
               : gb_gpu_preferred_bytes(limit, (uint64_t)others,
                                        bytes == d->largest ? d->second : d->largest, replacement);
}
#endif
