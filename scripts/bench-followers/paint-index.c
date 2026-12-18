/* Compare marked-box lookup families over identical immutable scene topology,
 * membership, traversal order and four-word resolved box. */
#define _GNU_SOURCE
#include "bench_check.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum family {
    scan_all,
    scan_flag,
    binary_flag,
    hash_flag,
    rank_flag,
    direct_flag,
    cursor_or_binary,
    count_families
};
static const char *const names[] = {"linear-all",        "linear-marked", "binary-marked",
                                    "hash-marked",       "rank-marked",   "direct-marked",
                                    "preorder-or-binary"};
typedef struct {
    uint64_t q[4];
} Box;
typedef struct {
    uint64_t mask;
    uint32_t rank;
} Rank;
typedef struct {
    uint32_t node, ordinal;
} Key;
typedef struct {
    uint32_t n, f, slots, words;
    enum family family;
    Box *boxes;
    uint64_t *ids; /* transport box index is u64 */
    Key *hash;
    uint32_t *direct;
    Rank *rank;
    size_t bytes;
} Index;
typedef struct {
    uint32_t n, f, *order;
    uint8_t *marked;
    int monotone;
} Data;
static volatile uint64_t sink;
static uint64_t mix(uint64_t x)
{
    x ^= x >> 30;
    x *= UINT64_C(0xbf58476d1ce4e5b9);
    x ^= x >> 27;
    x *= UINT64_C(0x94d049bb133111eb);
    return x ^ (x >> 31);
}
static uint64_t now(void)
{
    struct timespec t;
    BENCH_CHECK(!clock_gettime(CLOCK_MONOTONIC_RAW, &t));
    return t.tv_sec * UINT64_C(1000000000) + (uint64_t)t.tv_nsec;
}
static int cmp(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}
static uint32_t hslot(uint32_t n, uint32_t mask)
{
    return (uint32_t)mix(n) & mask;
}
static Index build(enum family m, const Data *d)
{
    Index v = {.n = d->n, .f = d->f, .family = m};
    if (!v.f)
        return v;
    v.boxes = malloc(v.f * sizeof(Box));
    v.bytes = v.f * sizeof(Box);
    BENCH_CHECK(v.boxes);
    switch (m) {
    case scan_all:
    case scan_flag:
    case binary_flag:
    case cursor_or_binary:
        v.ids = malloc(v.f * sizeof(*v.ids));
        v.bytes += v.f * sizeof(*v.ids);
        BENCH_CHECK(v.ids);
        break;
    case hash_flag:
        for (v.slots = 2; v.slots < 2 * v.f; v.slots *= 2) {
        }
        v.hash = calloc(v.slots, sizeof(*v.hash));
        v.bytes += v.slots * sizeof(*v.hash);
        BENCH_CHECK(v.hash);
        break;
    case rank_flag:
        v.words = (v.n + 63) / 64;
        v.rank = calloc(v.words, sizeof(*v.rank));
        v.bytes += v.words * sizeof(*v.rank);
        BENCH_CHECK(v.rank);
        break;
    case direct_flag:
        /* Accesses are restricted to declared followers, so untouched entries need no
         * initialization. */
        v.direct = malloc(v.n * sizeof(*v.direct));
        v.bytes += v.n * sizeof(*v.direct);
        BENCH_CHECK(v.direct);
        break;
    default:
        abort();
    }
    uint32_t at = 0;
    for (uint32_t i = 0; i < v.n; ++i)
        if (d->marked[i]) {
            for (unsigned k = 0; k < 4; ++k)
                v.boxes[at].q[k] = mix((uint64_t)i * 4 + k);
            if (v.ids)
                v.ids[at] = i;
            else if (v.direct)
                v.direct[i] = at;
            else if (v.rank) {
                Rank *r = v.rank + i / 64;
                if (!r->mask)
                    r->rank = at;
                r->mask |= UINT64_C(1) << (i % 64);
            } else {
                uint32_t slot = hslot(i, v.slots - 1);
                while (v.hash[slot].ordinal)
                    slot = (slot + 1) & (v.slots - 1);
                v.hash[slot] = (Key){i, at + 1};
            }
            ++at;
        }
    BENCH_CHECK(at == v.f);
    return v;
}
static void drop(Index *v)
{
    free(v->boxes);
    free(v->ids);
    free(v->hash);
    free(v->rank);
    free(v->direct);
}
static uint32_t linear(const Index *v, uint32_t n)
{
    for (uint32_t i = 0; i < v->f; ++i)
        if (v->ids[i] == n)
            return i;
    return UINT32_MAX;
}
static uint32_t binary(const Index *v, uint32_t n)
{
    uint32_t lo = 0, hi = v->f;
    while (lo < hi) {
        uint32_t m = lo + (hi - lo) / 2;
        if (v->ids[m] < n)
            lo = m + 1;
        else
            hi = m;
    }
    return lo;
}
static uint32_t hashed(const Index *v, uint32_t n)
{
    uint32_t i = hslot(n, v->slots - 1);
    while (v->hash[i].node != n)
        i = (i + 1) & (v->slots - 1);
    return v->hash[i].ordinal - 1;
}
static uint32_t ranked(const Index *v, uint32_t n)
{
    const Rank r = v->rank[n / 64];
    return r.rank + (uint32_t)__builtin_popcountll(r.mask & ((UINT64_C(1) << (n % 64)) - 1));
}
static uint32_t cursor(const Index *v, uint32_t n, uint32_t *next)
{
    while (v->ids[*next] < n)
        ++*next;
    return (*next)++;
}
static uint64_t read_box(Box b)
{
    return b.q[0] + b.q[1] + b.q[2] + b.q[3];
}
#define ACCESS_LOOP(CODE)                                                                          \
    do {                                                                                           \
        for (uint32_t t = 0; t < d->n; ++t) {                                                      \
            uint32_t n = d->order[t];                                                              \
            uint32_t flag = d->marked[n];                                                          \
            sum += flag * 3 + n;                                                                   \
            CODE;                                                                                  \
        }                                                                                          \
    } while (0)
/* Order and style membership are loaded in every contender, as in visit(). */
static __attribute__((noinline)) uint64_t frame(Index *v, const Data *d, unsigned iter)
{
    if (v->f)
        v->boxes[iter % v->f].q[0] ^= mix(iter);
    uint32_t next = 0;
    uint64_t sum = 0;
    if (!v->f) {
        ACCESS_LOOP((void)flag);
        return sum;
    }
    switch (v->family) {
    case scan_all:
        ACCESS_LOOP(uint32_t x = linear(v, n); if (x != UINT32_MAX) sum += read_box(v->boxes[x]));
        break;
    case scan_flag:
        ACCESS_LOOP(if (flag) sum += read_box(v->boxes[linear(v, n)]));
        break;
    case binary_flag:
        ACCESS_LOOP(if (flag) sum += read_box(v->boxes[binary(v, n)]));
        break;
    case hash_flag:
        ACCESS_LOOP(if (flag) sum += read_box(v->boxes[hashed(v, n)]));
        break;
    case rank_flag:
        ACCESS_LOOP(if (flag) sum += read_box(v->boxes[ranked(v, n)]));
        break;
    case direct_flag:
        ACCESS_LOOP(if (flag) sum += read_box(v->boxes[v->direct[n]]));
        break;
    case cursor_or_binary:
        if (d->monotone) {
            ACCESS_LOOP(if (flag) sum += read_box(v->boxes[cursor(v, n, &next)]));
        } else {
            ACCESS_LOOP(if (flag) sum += read_box(v->boxes[binary(v, n)]));
        }
        break;
    default:
        abort();
    }
    return sum;
}
static Data input(uint32_t n, uint32_t f, int mono)
{
    Data d = {.n = n,
              .f = f,
              .order = malloc(n * sizeof(uint32_t)),
              .marked = calloc(n, 1),
              .monotone = mono};
    BENCH_CHECK(d.order && d.marked);
    uint32_t *per = malloc(n * sizeof(*per));
    BENCH_CHECK(per);
    for (uint32_t i = 0; i < n; ++i)
        per[i] = d.order[i] = i;
    uint64_t rng = 917;
    for (uint32_t i = n - 1; i; i--) {
        rng = mix(rng);
        uint32_t j = rng % (i + 1), s = per[i];
        per[i] = per[j];
        per[j] = s;
    }
    for (uint32_t i = 0; i < f; ++i)
        d.marked[per[i]] = 1;
    /* A binary heap's BFS numbering is a legal explicit tree. Its DFS visit order
       is nonmonotonic, including for the marked nodes, with the same N and F. */
    if (!mono) {
        uint32_t stack[64], sz = 1, j = 0;
        stack[0] = 0;
        while (sz) {
            uint32_t k = stack[--sz];
            d.order[j++] = k;
            if (2 * k + 2 < n)
                stack[sz++] = 2 * k + 2;
            if (2 * k + 1 < n)
                stack[sz++] = 2 * k + 1;
        }
        BENCH_CHECK(j == n);
    }
    free(per);
    return d;
}
#define SAMPLES 41
int main(int argc, char **argv)
{
    BENCH_CHECK(argc == 2);
    unsigned seed = atoi(argv[1]);
    const uint32_t sizes[][2] = {{120, 0},   {120, 1},  {120, 8},    {120, 17},
                                 {1024, 64}, {9890, 1}, {4096, 1024}};
    for (unsigned s = 0; s < sizeof(sizes) / sizeof(*sizes); ++s)
        for (unsigned mono = 0; mono < 2; ++mono) {
            Data d = input(sizes[s][0], sizes[s][1], mono);
            uint64_t expect = 0;
            for (unsigned m = 0; m < count_families; ++m) {
                Index v = build(m, &d);
                uint64_t h = 0;
                for (unsigned i = 0; i < 5; ++i)
                    h = h * 31 + frame(&v, &d, i);
                if (!m)
                    expect = h;
                else
                    BENCH_CHECK(expect == h);
                drop(&v);
            }
            for (unsigned z = 0; z < count_families; ++z) {
                enum family m = (z + seed + s) % count_families;
                Index v = build(m, &d);
                size_t bytes = v.bytes;
                uint64_t a[SAMPLES], b[SAMPLES];
                uint32_t frames = 100000 / d.n + 1;
                if (m == scan_all && d.f > 16)
                    frames = 2 + frames / 8;
                for (unsigned rep = 0; rep < SAMPLES + 5; ++rep) {
                    uint64_t r = now(), h = 0;
                    for (unsigned j = 0; j < frames; ++j)
                        h += frame(&v, &d, j + rep);
                    uint64_t t = now();
                    if (rep >= 5)
                        a[rep - 5] = (t - r) / frames;
                    sink ^= h;
                    r = now();
                    for (unsigned j = 0; j < 3; ++j) {
                        Index cold = build(m, &d);
                        h += frame(&cold, &d, j);
                        drop(&cold);
                    }
                    t = now();
                    if (rep >= 5)
                        b[rep - 5] = (t - r) / 3;
                    sink ^= h;
                }
                qsort(a, SAMPLES, sizeof(uint64_t), cmp);
                qsort(b, SAMPLES, sizeof(uint64_t), cmp);
                printf("%u,%u,%u,%s,%zu,%llu,%llu,%llu,%llu\n", d.n, d.f, mono, names[m], bytes,
                       (unsigned long long)a[20], (unsigned long long)a[40],
                       (unsigned long long)b[20], (unsigned long long)b[40]);
                fflush(stdout);
                drop(&v);
            }
            free(d.order);
            free(d.marked);
        }
    return 0;
}
