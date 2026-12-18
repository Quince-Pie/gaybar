#ifndef GAYBAR_WALLPAPER_RNG_H
#define GAYBAR_WALLPAPER_RNG_H

#include <stdbit.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/random.h>
#include <time.h>
#include <unistd.h>

struct gb_wall_rng {
    uint64_t s[4];
};

static inline uint64_t gb_wall_rotl64(uint64_t x, int k)
{
    return (x << k) | (x >> (64 - k));
}

static inline void gb_wall_rng_seed(struct gb_wall_rng *rng)
{
    ssize_t got = getrandom(rng->s, sizeof(rng->s), GRND_NONBLOCK);
    if (got == (ssize_t)sizeof(rng->s) && (rng->s[0] | rng->s[1] | rng->s[2] | rng->s[3]) != 0)
        return;
    struct timespec ts = {};
    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t seed =
        ((uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec) ^ (uint64_t)getpid();
    for (size_t i = 0; i < 4; ++i) {
        uint64_t z = (seed += UINT64_C(0x9e3779b97f4a7c15));
        z = (z ^ (z >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
        z = (z ^ (z >> 27)) * UINT64_C(0x94d049bb133111eb);
        rng->s[i] = z ^ (z >> 31);
    }
}

static inline uint64_t gb_wall_rng_next(struct gb_wall_rng *rng)
{
    const uint64_t result = gb_wall_rotl64(rng->s[0] + rng->s[3], 23) + rng->s[0];
    const uint64_t t = rng->s[1] << 17;
    rng->s[2] ^= rng->s[0];
    rng->s[3] ^= rng->s[1];
    rng->s[1] ^= rng->s[2];
    rng->s[0] ^= rng->s[3];
    rng->s[2] ^= t;
    rng->s[3] = gb_wall_rotl64(rng->s[3], 45);
    return result;
}

static inline uint64_t gb_wall_rng_bounded(struct gb_wall_rng *rng, uint64_t limit)
{
    if (limit <= 1u)
        return 0;
    if (stdc_has_single_bit(limit))
        return gb_wall_rng_next(rng) & (limit - 1u);

    typedef unsigned _BitInt(128) u128;
    u128 m = (u128)gb_wall_rng_next(rng) * (u128)limit;
    uint64_t l = (uint64_t)m;
    if (l < limit) {
        const uint64_t threshold = (-limit) % limit;
        while (l < threshold) {
            m = (u128)gb_wall_rng_next(rng) * (u128)limit;
            l = (uint64_t)m;
        }
    }
    return (uint64_t)(m >> 64);
}

#endif
