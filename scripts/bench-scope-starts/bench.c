/* A complete enqueue/cancel/serve scheduling wave over real scope objects.
 * Simulates acquiring the worker slot, waiting on the cache, or timed expiries.
 * Every contender must return each due startup before its successor deadline. */
#ifndef SCOPES_IMPLEMENTATION
#define SCOPES_IMPLEMENTATION "broker/scopes.c"
#endif
#include SCOPES_IMPLEMENTATION
#include "policies.h"
#include <assert.h>
#include <inttypes.h>
#include <time.h>

static uint64_t raw_time(void)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC_RAW, &t))
        abort();
    return (uint64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}
static uint64_t draw(uint64_t *state)
{
    uint64_t v = *state;
    v ^= v << 13;
    v ^= v >> 7;
    v ^= v << 17;
    return *state = v;
}
static uint64_t deadline(unsigned i, unsigned n, unsigned shape, uint64_t *seed)
{
    switch (shape) {
    case 0:
        return i + 100;
    case 1:
        return i % 19 ? i + n : i;
    case 2:
        return draw(seed) % n;
    case 3:
        return n - i;
    default:
        return i / 32;
    }
}
static volatile uint64_t sink;
int main(int argc, char **argv)
{
    assert(argc == 7);
    unsigned n = strtoul(argv[1], nullptr, 10), shape = strtoul(argv[2], nullptr, 10),
             gate = strtoul(argv[3], nullptr, 10), waves = strtoul(argv[4], nullptr, 10),
             samples = strtoul(argv[5], nullptr, 10);
    uint64_t seed = strtoull(argv[6], nullptr, 10);
    assert(n && n <= 65536 && waves && samples);
    struct scope_instance *nodes = calloc(n, sizeof(*nodes));
    assert(nodes);
    for (unsigned r = 0; r < samples + 3; ++r) {
        for (unsigned i = 0; i < n; ++i) {
            nodes[i].id = (2 * i) + 5;
            nodes[i].deadline = deadline(i, n, shape, &seed);
        }
        uint64_t elapsed = 0, sum = 0;
        for (unsigned w = 0; w < waves; ++w) {
            struct gb_scopes registry = {};
            uint64_t start = raw_time();
            for (unsigned i = 0; i < n; ++i)
                add_start(&registry, &nodes[i]);
            /* Revocation can remove an interior node before either blocker resolves. */
            for (unsigned i = 23; i < n; i += 32)
                drop_start(&registry, &nodes[i]);
            struct scope_instance *node;
            uint64_t last = 0;
            unsigned pass = 0;
            while ((node = pick_start(&registry, gate != 0 && (gate == 1 || pass++ % 8 == 0)))) {
                if (gate == 1 && node->deadline < last)
                    abort();
                last = node->deadline;
                sum += node->id;
                drop_start(&registry, node);
            }
            elapsed += raw_time() - start;
        }
        sink = sum;
        if (r >= 3)
            printf("%" PRIu64 ",%" PRIu64 "\n", elapsed, sum);
    }
    free(nodes);
}
