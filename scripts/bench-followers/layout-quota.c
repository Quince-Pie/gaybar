#define _GNU_SOURCE
#include "bench_check.h"
#include "scene/layout.h"
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static gb_layout_node_id setup(struct gb_layout_ctx *c)
{
    struct gb_layout_node_spec n = {.visible = true, .kind = GB_LAYOUT_KIND_CONTAINER};
    gb_layout_node_id node = gb_layout_add_node(c, GB_LAYOUT_NO_NODE, &n);
    BENCH_CHECK(node != GB_LAYOUT_NO_NODE);
    BENCH_CHECK(gb_layout_solve_cold(c, 40, 12, 120));
    return node;
}
static void fixed(uint32_t slots)
{
    size_t required = gb_layout_arena_bytes_required(8, slots);
    unsigned char *mem = NULL;
    BENCH_CHECK(!posix_memalign((void **)&mem, 64, required + 128));
    memset(mem, 0xa5, required + 128);
    struct gb_layout_ctx *c = gb_layout_init_in_buffer(mem + 64, required, 8);
    BENCH_CHECK(c);
    gb_layout_node_id node = setup(c);
    for (unsigned i = 0; i < slots; ++i)
        BENCH_CHECK(gb_layout_attach_follower(c, node, 1) == (int)i);
    BENCH_CHECK(!gb_layout_reserve_followers(c, slots + 1));
    BENCH_CHECK(gb_layout_attach_follower(c, node, 1) < 0);
    struct gb_layout_phys_box b;
    for (unsigned i = 0; i < slots; ++i)
        BENCH_CHECK(gb_layout_get_follower_phys(c, i, &b) && b.x1 > b.x0);
    gb_layout_reset(c);
    BENCH_CHECK(!gb_layout_get_follower_phys(c, 0, &b));
    gb_layout_destroy(c);
    for (size_t i = 0; i < 64; i++)
        BENCH_CHECK(mem[i] == 0xa5 && mem[64 + required + i] == 0xa5);
    free(mem);
    printf("caller-memory=%zu slots=%u prior records and canaries intact\n", required, slots);
}
int main(void)
{
    unsigned limits[] = {0, 1, 17, 65, 257};
    for (unsigned i = 0; i < sizeof(limits) / sizeof(*limits); i++)
        fixed(limits[i]);
    size_t used = 0, peak = 0, quota = SIZE_MAX;
    int err = 0;
    struct gb_layout_alloc_hooks hooks = {.shared_used_bytes = &used,
                                          .shared_peak_bytes = &peak,
                                          .shared_budget_bytes = &quota,
                                          .last_alloc_error = &err};
    struct gb_layout_ctx *c = gb_layout_create_with_hooks(8, &hooks);
    BENCH_CHECK(c);
    gb_layout_node_id root = setup(c);
    BENCH_CHECK(gb_layout_reserve_followers(c, 64));
    for (unsigned i = 0; i < 64; ++i)
        BENCH_CHECK(gb_layout_attach_follower(c, root, 20) == (int)i);
    size_t before = used;
    quota = used;
    err = 0;
    BENCH_CHECK(!gb_layout_reserve_followers(c, 65) && err == -ENOSPC && used == before);
    BENCH_CHECK(gb_layout_attach_follower(c, root, 20) < 0 && used == before);
    BENCH_CHECK(!gb_layout_reserve_followers(c, UINT32_MAX));
    struct gb_layout_phys_box b;
    for (unsigned i = 0; i < 64; ++i)
        BENCH_CHECK(gb_layout_get_follower_phys(c, i, &b) && b.x1 > b.x0);
    quota = SIZE_MAX;
    BENCH_CHECK(gb_layout_reserve_followers(c, 65) && gb_layout_attach_follower(c, root, 20) == 64);
    gb_layout_destroy(c);
    BENCH_CHECK(!used);
    printf("bounded growth preserved 64 entries, rejected impossible reservation, recovered at "
           "slot 64, accounted peak=%zu\n",
           peak);
}
