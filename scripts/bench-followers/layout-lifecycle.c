#include "bench_check.h"
#include "scene/layout.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static struct gb_layout_node_spec row(void)
{
    return (struct gb_layout_node_spec){
        .kind = GB_LAYOUT_KIND_CONTAINER, .visible = true, .axis = GB_LAYOUT_AXIS_ROW};
}
static struct gb_layout_node_spec box(void)
{
    return (struct gb_layout_node_spec){.kind = GB_LAYOUT_KIND_LEAF_BOX,
                                        .visible = true,
                                        .min_w = 40,
                                        .pref_w = 40,
                                        .max_w = 40,
                                        .min_h = 16,
                                        .pref_h = 16,
                                        .max_h = 16};
}
int main(int argc, char **argv)
{
    BENCH_CHECK(argc == 2);
    unsigned n = (unsigned)strtoul(argv[1], 0, 10);
    BENCH_CHECK(n > 2);
    size_t used = 0, peak = 0, limit = SIZE_MAX;
    int error = 0;
    struct gb_layout_alloc_hooks hooks = {.shared_used_bytes = &used,
                                          .shared_peak_bytes = &peak,
                                          .shared_budget_bytes = &limit,
                                          .last_alloc_error = &error};
    struct gb_layout_ctx *c = gb_layout_create_with_hooks(8, &hooks);
    BENCH_CHECK(c);
    struct gb_layout_node_spec r = row(), b = box();
    gb_layout_node_id root = gb_layout_add_node(c, GB_LAYOUT_NO_NODE, &r);
    gb_layout_node_id left = gb_layout_add_node(c, root, &b),
                      right = gb_layout_add_node(c, root, &b);
    BENCH_CHECK(gb_layout_solve_cold(c, 120, 20, 120));
    struct gb_layout_node_out l, rr;
    BENCH_CHECK(gb_layout_query_node(c, left, &l) && gb_layout_query_node(c, right, &rr) &&
                l.phys.x0 < rr.phys.x0);
    int32_t *h = malloc(n * sizeof(*h));
    BENCH_CHECK(h);
    unsigned accepted = 0;
    for (unsigned i = 0; i < n; ++i) {
        h[i] = gb_layout_attach_follower(c, left, 12000);
        if (h[i] < 0)
            break;
        ++accepted;
    }
    printf("requested=%u, accepted=%u; ", n, accepted);
    if (accepted != n) {
        puts("could not attach all independent followers");
        free(h);
        gb_layout_destroy(c);
        BENCH_CHECK(!used);
        return 2;
    }
    for (unsigned i = 1; i < n; i += 2)
        BENCH_CHECK(gb_layout_retach_follower(c, h[i], right));
    BENCH_CHECK(gb_layout_step_followers(c, 5000, 120));
    struct gb_layout_phys_box old, twice;
    BENCH_CHECK(gb_layout_get_follower_phys(c, h[1], &old) && old.x0 > l.phys.x0 &&
                old.x0 < rr.phys.x0);
    for (unsigned i = 0; i < n; ++i) {
        BENCH_CHECK(gb_layout_get_follower_phys(c, h[i], &twice));
        BENCH_CHECK(twice.x0 == (i % 2 ? old.x0 : l.phys.x0));
    }
    for (unsigned i = 0; i < n; i += 2)
        BENCH_CHECK(gb_layout_detach_follower(c, h[i]));
    for (unsigned i = 0; i < n; i += 2)
        BENCH_CHECK(!gb_layout_get_follower_phys(c, h[i], &twice));
    for (unsigned i = 1; i < n; i += 2)
        BENCH_CHECK(gb_layout_get_follower_phys(c, h[i], &twice) && twice.x0 == old.x0);
    int32_t replacement = gb_layout_attach_follower(c, right, 0);
    BENCH_CHECK(replacement >= 0);
    BENCH_CHECK(gb_layout_remove_node(c, left));
    BENCH_CHECK(gb_layout_solve_cold(c, 120, 20, 120));
    BENCH_CHECK(!gb_layout_retach_follower(c, replacement, left));
    BENCH_CHECK(gb_layout_get_follower_phys(c, replacement, &twice));
    BENCH_CHECK(gb_layout_step_followers_f64(c, 1000, 1.25));
    BENCH_CHECK(gb_layout_get_follower_phys(c, replacement, &twice));
    size_t at_peak = peak;
    gb_layout_reset(c);
    BENCH_CHECK(!gb_layout_get_follower_phys(c, replacement, &twice));
    gb_layout_destroy(c);
    BENCH_CHECK(used == 0);
    free(h);
    printf(
        "partial detach, survivor boxes, stale target, reset, and accounting passed (peak=%zu)\n",
        at_peak);
    return 0;
}
