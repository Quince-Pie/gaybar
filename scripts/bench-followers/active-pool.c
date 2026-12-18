/* Stable-handle allocation, detach/reuse, retarget, integrate four edges and
 * read back all live public handles. INTEGRATE_ONLY excludes final readback. */
#define _GNU_SOURCE
#include "bench_check.h"
#include <inttypes.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
enum rep { holes, words, dense, indexed };
struct row {
    uint64_t target;
    int32_t cur[4], phys[4];
    uint32_t tau;
    uint32_t state;
};
_Static_assert(sizeof(struct row) == 48, "expected layout");
struct coidx {
    struct row row;
    uint32_t rank, id_at_rank;
};
typedef struct {
    enum rep m;
    uint32_t max, cap, count, free;
    struct row *rows;
    struct coidx *co;
    uint32_t *map, *rev;
    uint64_t *used;
} Pool;
static const uint32_t NONE = UINT32_MAX;
static volatile uint64_t sink;
static uint64_t ns(void)
{
    struct timespec t;
    BENCH_CHECK(!clock_gettime(CLOCK_MONOTONIC_RAW, &t));
    return t.tv_sec * UINT64_C(1000000000) + t.tv_nsec;
}
static void *grow(void *v, size_t n, size_t b)
{
    void *p = reallocarray(v, n, b);
    BENCH_CHECK(p);
    return p;
}
static int cmp(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}
static uint32_t loc(const Pool *p, uint32_t h)
{
    return p->m == dense ? p->map[h] : h;
}
static struct row *get(Pool *p, uint32_t h)
{
    return p->m == indexed ? &p->co[h].row : &p->rows[loc(p, h)];
}
static uint32_t attach(Pool *p, uint32_t target)
{
    uint32_t h;
    if (p->free != NONE) {
        h = p->free;
        p->free = p->m == dense ? p->map[h] : (uint32_t)get(p, h)->target;
    } else {
        if (p->cap == p->max) {
            uint32_t n = p->cap ? 2 * p->cap : 8;
            if (p->m == indexed)
                p->co = grow(p->co, n, sizeof(*p->co));
            else
                p->rows = grow(p->rows, n, sizeof(*p->rows));
            if (p->m == dense) {
                p->map = grow(p->map, n, sizeof(*p->map));
                p->rev = grow(p->rev, n, sizeof(*p->rev));
            }
            if (p->m == words) {
                size_t a = (p->cap + 63) / 64u, b = (n + 63) / 64u;
                p->used = grow(p->used, b, sizeof(*p->used));
                if (b > a)
                    memset(p->used + a, 0, (b - a) * sizeof(*p->used));
            }
            p->cap = n;
        }
        h = p->max++;
    }
    uint32_t i = p->m == dense ? p->count : h;
    struct row *active = p->m == indexed ? &p->co[h].row : &p->rows[i];
    *active = (struct row){
        .target = target, .cur = {-5, 9, 17, 26}, .tau = 5000 + target % 896, .state = 1};
    if (p->m == dense) {
        p->map[h] = i;
        p->rev[i] = h;
    }
    if (p->m == words)
        p->used[h / 64] |= UINT64_C(1) << (h % 64);
    if (p->m == indexed) {
        p->co[h].rank = p->count;
        p->co[p->count].id_at_rank = h;
    }
    ++p->count;
    return h;
}
static void detach(Pool *p, uint32_t id)
{
    --p->count;
    if (p->m == dense) {
        uint32_t i = p->map[id];
        if (i != p->count) {
            p->rows[i] = p->rows[p->count];
            p->rev[i] = p->rev[p->count];
            p->map[p->rev[i]] = i;
        }
        p->map[id] = p->free;
    } else if (p->m == indexed) {
        uint32_t r = p->co[id].rank, last = p->co[p->count].id_at_rank;
        p->co[last].rank = r;
        p->co[r].id_at_rank = last;
        p->co[id].row.target = p->free;
        p->co[id].row.state = 0;
    } else {
        p->rows[id].state = 0;
        p->rows[id].target = p->free;
        if (p->m == words)
            p->used[id / 64] &= ~(UINT64_C(1) << (id % 64));
    }
    p->free = id;
}
static uint64_t step_row(struct row *r, uint32_t epoch)
{
    uint64_t z = 0;
    for (unsigned k = 0; k < 4; ++k) {
        int32_t delta = (int32_t)((r->target * 13 + epoch * 3) % 16384) + k * 21 - r->cur[k];
        int32_t jump = (int32_t)((int64_t)delta * 4167 / (4167 + r->tau));
        if (!jump && delta)
            jump = delta > 0 ? 1 : -1;
        r->cur[k] += jump;
        r->phys[k] = (r->cur[k] + 60) / 120;
        z += r->cur[k] + r->phys[k];
    }
    return z;
}
static __attribute__((noinline)) uint64_t step(Pool *p, uint32_t epoch)
{
    uint64_t z = 0;
    switch (p->m) {
    case dense:
        for (uint32_t i = 0; i < p->count; ++i)
            z += step_row(p->rows + i, epoch);
        break;
    case indexed:
        for (uint32_t i = 0; i < p->count; ++i)
            z += step_row(&p->co[p->co[i].id_at_rank].row, epoch);
        break;
    case holes:
        for (uint32_t i = 0; i < p->max; ++i)
            if (p->rows[i].state)
                z += step_row(p->rows + i, epoch);
        break;
    case words:
        for (uint32_t g = 0; g < (p->max + 63) / 64u; ++g) {
            uint64_t m = p->used[g];
            while (m) {
                unsigned bit = __builtin_ctzll(m);
                m &= m - 1;
                z += step_row(p->rows + 64 * g + bit, epoch);
            }
        }
        break;
    }
    return z;
}
static size_t bytes(const Pool *p)
{
    if (p->m == indexed)
        return p->cap * sizeof(*p->co);
    return p->cap * sizeof(*p->rows) + (p->m == dense   ? 8 * p->cap
                                        : p->m == words ? 8 * ((p->cap + 63) / 64u)
                                                        : 0);
}
static void drop(Pool *p)
{
    free(p->rows);
    free(p->co);
    free(p->map);
    free(p->rev);
    free(p->used);
}
static Pool start(enum rep m, unsigned max, unsigned keep)
{
    Pool p = {.m = m, .free = NONE};
    for (unsigned i = 0; i < max; ++i)
        BENCH_CHECK(attach(&p, i) == i);
    if (keep)
        for (unsigned i = 0; i < max; ++i)
            if (i % keep)
                detach(&p, i);
    return p;
}
static uint64_t cycle(Pool *p, unsigned k, unsigned keep, unsigned max)
{
    unsigned stride = keep ? keep : 1, id = (k % p->count) * stride;
    BENCH_CHECK(id < max);
    detach(p, id);
    BENCH_CHECK(attach(p, 17 + id) == id);
    get(p, (id + stride) % max)->target += k;
    uint64_t z = step(p, k);
#ifdef INTEGRATE_ONLY
    return z;
#else
    for (unsigned lookup = 0; lookup < max; lookup += stride) {
        const struct row *r = get(p, lookup);
        unsigned sum = 0;
        for (unsigned edge = 0; edge < 4; ++edge)
            sum += (uint32_t)r->cur[edge] + (uint32_t)r->phys[edge];
        z += (uint64_t)sum * (1 + lookup);
    }
    return z;
#endif
}
#define S 41
int main(int argc, char **argv)
{
    BENCH_CHECK(argc == 2);
    unsigned seed = (unsigned)atoi(argv[1]);
    unsigned cases[][2] = {{1, 0},    {8, 0},    {16, 0},     {257, 0},
                           {1024, 0}, {4096, 0}, {4096, 128}, {4096, 16}};
    char *names[] = {"holes", "bitmap", "packed", "embedded-index"};
    for (unsigned c = 0; c < sizeof(cases) / sizeof(*cases); ++c) {
        unsigned max = cases[c][0], keep = cases[c][1], live = keep ? max / keep : max;
        uint64_t ref = 0;
        for (unsigned m = 0; m < 4; ++m) {
            Pool p = start(m, max, keep);
            uint64_t h = 0;
            for (unsigned i = 0; i < 16; ++i)
                h = h * 31 + cycle(&p, i, keep, max);
            if (m)
                BENCH_CHECK(h == ref);
            else
                ref = h;
            drop(&p);
        }
        for (unsigned z = 0; z < 4; ++z) {
            enum rep m = (z + c + seed) % 4;
            Pool p = start(m, max, keep);
            unsigned batch = 12000 / live + 1, cn = 1024 / max + 1;
            uint64_t a[S], b[S];
            for (unsigned rep = 0; rep < S + 5; ++rep) {
                uint64_t h = 0, t = ns();
                for (unsigned k = 0; k < batch; ++k)
                    h += cycle(&p, k + rep, keep, max);
                uint64_t end = ns();
                if (rep >= 5)
                    a[rep - 5] = (end - t) / batch;
                sink ^= h;
                t = ns();
                for (unsigned k = 0; k < cn; ++k) {
                    Pool q = start(m, max, keep);
                    h += cycle(&q, k + rep, keep, max);
                    drop(&q);
                }
                end = ns();
                if (rep >= 5)
                    b[rep - 5] = (end - t) / cn;
                sink ^= h;
            }
            qsort(a, S, 8, cmp);
            qsort(b, S, 8, cmp);
            printf("%u,%u,%s,%zu,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 "\n", max, live,
                   names[m], bytes(&p), a[20], a[40], b[20], b[40]);
            fflush(stdout);
            drop(&p);
        }
    }
}
