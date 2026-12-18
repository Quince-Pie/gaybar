/*
 * Gaybar Native Layout Engine Verification Suite (`tests/layout_suite_test.c`)
 *
 * Covers:
 *   - All 12 core invariants (a..l) from layout-design.md / native layout
 *   - 1,000-seed deterministic live-topology / quarantine / differential fuzzer
 *   - Regression tests for all 6 fixed upstream bugs (reorder corruption, root
 *     incremental visibility, depth-2000 iterative HFW & nested triband,
 *     fast/general max_w/hyst>=255/padding-squeeze/negative-snap/reset-epoch,
 *     ancestor scissor clips, interactive input region + tri-band click-through)
 *   - All CSS extensions & Gaybar hooks (negative margins, row/col gaps,
 *     align_self, align_content, SPACE_AROUND/EVENLY, SCROLL, WRAP ROW/COL,
 *     ELIDE_LAST_FIRST, rich measure_fn on text & box, detach_follower,
 *     query_intrinsic_size, user_data, sp120 regions, scale_f64/gb_raster_scale,
 *     alloc budget hooks)
 *   - Bit-exact multi-tier SIMD parity (AVX-512 vs AVX2 vs NEON vs Scalar)
 */

#include "scene/layout.h"
#include "support.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ========================================================================== *
 * Declarative Spec Helpers                                                   *
 * ========================================================================== */

static struct gb_layout_node_spec spec_tribar(bool horiz, enum gb_layout_dir dir, int16_t gap)
{
    return (struct gb_layout_node_spec){
        .kind = GB_LAYOUT_KIND_BAR_TRIBAND,
        .axis = horiz ? GB_LAYOUT_AXIS_ROW : GB_LAYOUT_AXIS_COL,
        .dir = dir,
        .align_cross = GB_LAYOUT_ALIGN_CENTER,
        .visible = true,
        .gap = gap,
    };
}

static struct gb_layout_node_spec spec_band(enum gb_layout_band_role role, bool horiz,
                                            enum gb_layout_dir dir, int16_t gap)
{
    return (struct gb_layout_node_spec){
        .kind = GB_LAYOUT_KIND_CONTAINER,
        .band = role,
        .axis = horiz ? GB_LAYOUT_AXIS_ROW : GB_LAYOUT_AXIS_COL,
        .dir = dir,
        .align_cross = GB_LAYOUT_ALIGN_CENTER,
        .visible = true,
        .gap = gap,
    };
}

static struct gb_layout_node_spec spec_box(int32_t min_w, int32_t pref_w, int32_t max_w,
                                           int32_t pref_h, float grow, float shrink, int16_t prio)
{
    return (struct gb_layout_node_spec){
        .kind = GB_LAYOUT_KIND_LEAF_BOX,
        .visible = true,
        .min_w = min_w,
        .pref_w = pref_w,
        .max_w = max_w,
        .min_h = pref_h,
        .pref_h = pref_h,
        .max_h = pref_h,
        .grow_weight = grow,
        .shrink_weight = shrink,
        .priority = prio,
    };
}

/* ========================================================================== *
 * Core Invariants (a..l)                                                     *
 * ========================================================================== */

static void test_inv_a_center_lock(void)
{
    const int32_t s_widths[4] = {60, 320, 680, 120};
    const int32_t e_widths[4] = {450, 90, 180, 710};
    const int32_t W = 1920, H = 32, cw = 200;

    for (size_t t = 0u; t < 4u; ++t) {
        struct gb_layout_ctx *ctx = gb_layout_create(32u);
        CHECK(ctx != nullptr);
        struct gb_layout_node_spec rs = spec_tribar(true, GB_LAYOUT_DIR_LTR, 8);
        gb_layout_node_id root = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &rs);
        struct gb_layout_node_spec bs = spec_band(GB_LAYOUT_BAND_START, true, GB_LAYOUT_DIR_LTR, 4);
        struct gb_layout_node_spec bc =
            spec_band(GB_LAYOUT_BAND_CENTER, true, GB_LAYOUT_DIR_LTR, 4);
        struct gb_layout_node_spec be = spec_band(GB_LAYOUT_BAND_END, true, GB_LAYOUT_DIR_LTR, 4);
        gb_layout_node_id ns = gb_layout_add_node(ctx, root, &bs);
        gb_layout_node_id nc = gb_layout_add_node(ctx, root, &bc);
        gb_layout_node_id ne = gb_layout_add_node(ctx, root, &be);

        struct gb_layout_node_spec ls = spec_box(20, s_widths[t], s_widths[t], 24, 0.0f, 1.0f, 50);
        struct gb_layout_node_spec lc = spec_box(40, cw, cw, 24, 0.0f, 1.0f, 100);
        struct gb_layout_node_spec le = spec_box(20, e_widths[t], e_widths[t], 24, 0.0f, 1.0f, 50);
        gb_layout_add_node(ctx, ns, &ls);
        gb_layout_node_id cid = gb_layout_add_node(ctx, nc, &lc);
        gb_layout_add_node(ctx, ne, &le);

        CHECK(gb_layout_solve_cold(ctx, W, H, 120));
        struct gb_layout_node_out co = {0};
        CHECK(gb_layout_query_node(ctx, cid, &co));
        CHECK(co.phys.x0 == (W - cw) / 2);
        CHECK((co.phys.x1 - co.phys.x0) == cw);
        gb_layout_destroy(ctx);
    }
}

static void test_inv_b_push_and_tier_shrink(void)
{
    const int32_t W = 1000, H = 32;
    for (int32_t sw = 300; sw <= 640; sw += 20) {
        struct gb_layout_ctx *ctx = gb_layout_create(32u);
        CHECK(ctx != nullptr);
        struct gb_layout_node_spec rs = spec_tribar(true, GB_LAYOUT_DIR_LTR, 8);
        gb_layout_node_id root = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &rs);
        struct gb_layout_node_spec bs = spec_band(GB_LAYOUT_BAND_START, true, GB_LAYOUT_DIR_LTR, 0);
        struct gb_layout_node_spec bc =
            spec_band(GB_LAYOUT_BAND_CENTER, true, GB_LAYOUT_DIR_LTR, 0);
        struct gb_layout_node_spec be = spec_band(GB_LAYOUT_BAND_END, true, GB_LAYOUT_DIR_LTR, 0);
        gb_layout_node_id ns = gb_layout_add_node(ctx, root, &bs);
        gb_layout_node_id nc = gb_layout_add_node(ctx, root, &bc);
        gb_layout_node_id ne = gb_layout_add_node(ctx, root, &be);

        struct gb_layout_node_spec ls = spec_box(60, sw, sw, 24, 0.0f, 1.0f, 50);
        struct gb_layout_node_spec lc = spec_box(60, 200, 200, 24, 0.0f, 1.0f, 100);
        struct gb_layout_node_spec le = spec_box(40, 100, 100, 24, 0.0f, 1.0f, 50);
        gb_layout_node_id sid = gb_layout_add_node(ctx, ns, &ls);
        gb_layout_node_id cid = gb_layout_add_node(ctx, nc, &lc);
        gb_layout_node_id eid = gb_layout_add_node(ctx, ne, &le);

        CHECK(gb_layout_solve_cold(ctx, W, H, 120));
        struct gb_layout_node_out os = {0}, oc = {0}, oe = {0};
        CHECK(gb_layout_query_node(ctx, sid, &os));
        CHECK(gb_layout_query_node(ctx, cid, &oc));
        CHECK(gb_layout_query_node(ctx, eid, &oe));
        int32_t exp_cx = (sw + 8 > 400) ? (sw + 8) : 400;
        CHECK((os.phys.x1 - os.phys.x0) == sw);
        CHECK((oc.phys.x1 - oc.phys.x0) == 200);
        CHECK((oe.phys.x1 - oe.phys.x0) == 100);
        CHECK(oc.phys.x0 == exp_cx);
        CHECK(os.phys.x1 <= oc.phys.x0 && oc.phys.x1 <= oe.phys.x0);
        gb_layout_destroy(ctx);
    }

    struct gb_layout_ctx *ctx = gb_layout_create(16u);
    CHECK(ctx != nullptr);
    struct gb_layout_node_spec rs = {
        .kind = GB_LAYOUT_KIND_CONTAINER, .axis = GB_LAYOUT_AXIS_ROW, .visible = true};
    gb_layout_node_id root = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &rs);
    struct gb_layout_node_spec a = spec_box(300, 350, 350, 24, 0.0f, 1.0f, 50);
    struct gb_layout_node_spec b = spec_box(100, 450, 450, 24, 0.0f, 1.0f, 50);
    struct gb_layout_node_spec c = spec_box(50, 200, 200, 24, 0.0f, 0.0f, 100);
    gb_layout_node_id ida = gb_layout_add_node(ctx, root, &a);
    gb_layout_node_id idb = gb_layout_add_node(ctx, root, &b);
    gb_layout_node_id idc = gb_layout_add_node(ctx, root, &c);
    CHECK(gb_layout_solve_cold(ctx, 800, 24, 120));
    struct gb_layout_node_out oa = {0}, ob = {0}, oc = {0};
    CHECK(gb_layout_query_node(ctx, ida, &oa));
    CHECK(gb_layout_query_node(ctx, idb, &ob));
    CHECK(gb_layout_query_node(ctx, idc, &oc));
    CHECK((oa.phys.x1 - oa.phys.x0) == 300);
    CHECK((ob.phys.x1 - ob.phys.x0) == 300);
    CHECK((oc.phys.x1 - oc.phys.x0) == 200);
    gb_layout_destroy(ctx);
}

static void test_inv_c_non_overlap_zero_width(void)
{
    struct gb_layout_ctx *ctx = gb_layout_create(64u);
    CHECK(ctx != nullptr);
    struct gb_layout_node_spec rs = spec_tribar(true, GB_LAYOUT_DIR_LTR, 6);
    gb_layout_node_id root = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &rs);
    struct gb_layout_node_spec bs = spec_band(GB_LAYOUT_BAND_START, true, GB_LAYOUT_DIR_LTR, 4);
    struct gb_layout_node_spec bc = spec_band(GB_LAYOUT_BAND_CENTER, true, GB_LAYOUT_DIR_LTR, 4);
    struct gb_layout_node_spec be = spec_band(GB_LAYOUT_BAND_END, true, GB_LAYOUT_DIR_LTR, 4);
    gb_layout_node_id bands[3] = {
        gb_layout_add_node(ctx, root, &bs),
        gb_layout_add_node(ctx, root, &bc),
        gb_layout_add_node(ctx, root, &be),
    };
    gb_layout_node_id items[3][4];
    for (int b = 0; b < 3; ++b) {
        for (int i = 0; i < 4; ++i) {
            struct gb_layout_node_spec it =
                spec_box(30, 80, 120, 24, 0.0f, 1.0f, (int16_t)(20 + i * 10));
            items[b][i] = gb_layout_add_node(ctx, bands[b], &it);
        }
    }

    const int32_t widths[] = {400, 250, 120, 60, 15, 3, 1, 0};
    for (size_t wi = 0u; wi < sizeof(widths) / sizeof(widths[0]); ++wi) {
        int32_t W = widths[wi];
        CHECK(gb_layout_solve_cold(ctx, W, 28, 120));
        struct gb_layout_node_out bo[3] = {0};
        for (int b = 0; b < 3; ++b) {
            CHECK(gb_layout_query_node(ctx, bands[b], &bo[b]));
            if (bo[b].visible) {
                CHECK(bo[b].phys.x0 >= 0 && bo[b].phys.x1 <= W && bo[b].phys.x0 <= bo[b].phys.x1);
            }
            int32_t prev_end = -1;
            for (int i = 0; i < 4; ++i) {
                struct gb_layout_node_out io = {0};
                CHECK(gb_layout_query_node(ctx, items[b][i], &io));
                if (!io.visible) {
                    continue;
                }
                CHECK(io.phys.x0 >= bo[b].phys.x0 && io.phys.x1 <= bo[b].phys.x1);
                CHECK(prev_end < 0 || io.phys.x0 >= prev_end);
                prev_end = io.phys.x1;
            }
        }
        if (bo[0].visible && bo[1].visible) {
            CHECK(bo[0].phys.x1 <= bo[1].phys.x0);
        }
        if (bo[1].visible && bo[2].visible) {
            CHECK(bo[1].phys.x1 <= bo[2].phys.x0);
        }
    }
    gb_layout_destroy(ctx);
}

static void test_inv_d_priority_and_hysteresis(void)
{
    struct gb_layout_ctx *ctx = gb_layout_create(16u);
    CHECK(ctx != nullptr);
    struct gb_layout_node_spec rs = {
        .kind = GB_LAYOUT_KIND_CONTAINER, .axis = GB_LAYOUT_AXIS_ROW, .visible = true, .gap = 4};
    gb_layout_node_id root = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &rs);

    const int16_t prios[3] = {90, 10, 50};
    gb_layout_node_id ids[3];
    for (int i = 0; i < 3; ++i) {
        struct gb_layout_node_spec sp = {
            .kind = GB_LAYOUT_KIND_LEAF_BOX,
            .visible = true,
            .min_w = 0,
            .pref_w = 120,
            .max_w = 120,
            .min_h = 24,
            .pref_h = 24,
            .max_h = 24,
            .priority = prios[i],
            .hysteresis_lpx = 12,
            .variant_count = 3,
            .variants =
                {
                    {.main_lpx = 120, .cross_lpx = 24, .visible = true},
                    {.main_lpx = 50, .cross_lpx = 24, .visible = true},
                    {.main_lpx = 0, .cross_lpx = 24, .visible = false},
                },
        };
        ids[i] = gb_layout_add_node(ctx, root, &sp);
    }

    CHECK(gb_layout_solve_cold(ctx, 310, 24, 120));
    struct gb_layout_node_out o0 = {0}, o1 = {0}, o2 = {0};
    CHECK(gb_layout_query_node(ctx, ids[0], &o0));
    CHECK(gb_layout_query_node(ctx, ids[1], &o1));
    CHECK(gb_layout_query_node(ctx, ids[2], &o2));
    CHECK(o0.active_variant == 0u && o1.active_variant == 1u && o2.active_variant == 0u);

    CHECK(gb_layout_solve_incremental(ctx, 372, 24, 120));
    CHECK(gb_layout_query_node(ctx, ids[1], &o1));
    CHECK(o1.active_variant == 1u);

    CHECK(gb_layout_solve_incremental(ctx, 385, 24, 120));
    CHECK(gb_layout_query_node(ctx, ids[1], &o1));
    CHECK(o1.active_variant == 0u);
    gb_layout_destroy(ctx);
}

static void test_inv_e_fractional_zero_seam(void)
{
    const int32_t scales[10] = {120, 135, 150, 160, 165, 180, 200, 210, 225, 240};
    const int32_t widths[9] = {13, 29, 47, 19, 31, 53, 17, 41, 23};

    struct gb_layout_ctx *ctx = gb_layout_create(32u);
    CHECK(ctx != nullptr);
    struct gb_layout_node_spec rs = {
        .kind = GB_LAYOUT_KIND_CONTAINER, .axis = GB_LAYOUT_AXIS_ROW, .visible = true, .gap = 0};
    gb_layout_node_id root = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &rs);
    gb_layout_node_id ch[9];
    for (int i = 0; i < 9; ++i) {
        struct gb_layout_node_spec bs =
            spec_box(widths[i], widths[i], widths[i], 25, 0.0f, 0.0f, 50);
        ch[i] = gb_layout_add_node(ctx, root, &bs);
    }

    for (size_t si = 0u; si < 10u; ++si) {
        int32_t sc = scales[si];
        CHECK(gb_layout_solve_cold(ctx, 273, 25, sc));
        struct gb_layout_node_out ro = {0};
        CHECK(gb_layout_query_node(ctx, root, &ro));
        int32_t expected_x = ro.phys.x0;
        for (int i = 0; i < 9; ++i) {
            struct gb_layout_node_out co = {0};
            CHECK(gb_layout_query_node(ctx, ch[i], &co));
            CHECK(co.phys.x0 == expected_x);
            expected_x = co.phys.x1;
        }
        CHECK(expected_x == ro.phys.x1);
    }
    gb_layout_destroy(ctx);
}

static void test_inv_f_incremental_and_firewalls(void)
{
    {
        struct gb_layout_ctx *ctx = gb_layout_create(16u);
        struct gb_layout_node_spec rs = {.kind = GB_LAYOUT_KIND_CONTAINER,
                                         .axis = GB_LAYOUT_AXIS_ROW,
                                         .visible = true,
                                         .gap = 4};
        gb_layout_node_id root = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &rs);
        struct gb_layout_node_spec ts = {
            .kind = GB_LAYOUT_KIND_LEAF_TEXT,
            .firewall = GB_LAYOUT_FW_TABULAR,
            .visible = true,
            .min_w = 10,
            .pref_w = 56,
            .max_w = 400,
            .min_h = 20,
            .pref_h = 20,
            .max_h = 20,
            .text_glyphs = 8,
            .glyph_adv_lpx = 7,
            .line_h_lpx = 16,
            .text_tabular = true,
        };
        struct gb_layout_node_spec ns = spec_box(40, 40, 40, 20, 0.0f, 0.0f, 50);
        gb_layout_node_id tid = gb_layout_add_node(ctx, root, &ts);
        gb_layout_node_id nid = gb_layout_add_node(ctx, root, &ns);
        CHECK(gb_layout_solve_cold(ctx, 400, 24, 150));

        struct gb_layout_node_out n_init = {0}, n_after = {0};
        CHECK(gb_layout_query_node(ctx, nid, &n_init));
        CHECK(gb_layout_set_text_metrics(ctx, tid, 5u, 35));
        CHECK(gb_layout_solve_incremental(ctx, 400, 24, 150));
        CHECK(gb_layout_query_node(ctx, nid, &n_after));
        CHECK(n_after.phys.x0 == n_init.phys.x0);
        CHECK(gb_layout_last_frame_stats(ctx).firewall_contained);

        CHECK(gb_layout_set_text_metrics(ctx, tid, 20u, 140));
        CHECK(gb_layout_solve_incremental(ctx, 400, 24, 150));
        struct gb_layout_node_out t_burst = {0};
        CHECK(gb_layout_query_node(ctx, tid, &t_burst));
        CHECK(gb_layout_query_node(ctx, nid, &n_after));
        CHECK(n_after.phys.x0 > n_init.phys.x0 && t_burst.phys.x1 <= n_after.phys.x0);
        gb_layout_destroy(ctx);
    }

    struct gb_layout_ctx *inc = gb_layout_create(64u);
    struct gb_layout_ctx *cold = gb_layout_create(64u);
    gb_layout_node_id inc_ids[20], cold_ids[20];
    struct gb_layout_node_spec rs = spec_tribar(true, GB_LAYOUT_DIR_LTR, 6);
    inc_ids[0] = gb_layout_add_node(inc, GB_LAYOUT_NO_NODE, &rs);
    cold_ids[0] = gb_layout_add_node(cold, GB_LAYOUT_NO_NODE, &rs);
    for (int b = 0; b < 3; ++b) {
        struct gb_layout_node_spec bs =
            spec_band((enum gb_layout_band_role)(b + 1), true, GB_LAYOUT_DIR_LTR, 4);
        inc_ids[1 + b] = gb_layout_add_node(inc, inc_ids[0], &bs);
        cold_ids[1 + b] = gb_layout_add_node(cold, cold_ids[0], &bs);
    }
    for (int i = 0; i < 16; ++i) {
        int b = i % 3;
        struct gb_layout_node_spec ls =
            spec_box(16, 30 + (i * 5), 300, 22, (i % 4 == 0) ? 1.0f : 0.0f, 1.0f, 50);
        ls.interactive = true;
        inc_ids[4 + i] = gb_layout_add_node(inc, inc_ids[1 + b], &ls);
        cold_ids[4 + i] = gb_layout_add_node(cold, cold_ids[1 + b], &ls);
    }

    CHECK(gb_layout_solve_cold(inc, 1280, 28, 150));
    CHECK(gb_layout_solve_cold(cold, 1280, 28, 150));

    uint64_t rng = UINT64_C(0x9E3779B97F4A7C15);
    for (int step = 0; step < 200; ++step) {
        rng = rng * UINT64_C(6364136223846793005) + UINT64_C(1442695040888963407);
        int idx = 4 + (int)((rng >> 32u) % 16u);
        int32_t nw = 18 + (int32_t)((rng >> 16u) % 110u);
        bool vis = ((rng >> 8u) & 7u) != 0u;
        CHECK(gb_layout_set_pref_width_lpx(inc, inc_ids[idx], nw, false));
        CHECK(gb_layout_set_visible(inc, inc_ids[idx], vis));
        CHECK(gb_layout_set_pref_width_lpx(cold, cold_ids[idx], nw, false));
        CHECK(gb_layout_set_visible(cold, cold_ids[idx], vis));

        int32_t W = (step % 17 == 0) ? (900 + (step * 3)) : 1280;
        CHECK(gb_layout_solve_incremental(inc, W, 28, 150));
        CHECK(gb_layout_solve_cold(cold, W, 28, 150));

        for (int k = 0; k < 20; ++k) {
            struct gb_layout_node_out oi = {0}, oc = {0};
            CHECK(gb_layout_query_node(inc, inc_ids[k], &oi));
            CHECK(gb_layout_query_node(cold, cold_ids[k], &oc));
            CHECK(oi.visible == oc.visible);
            if (oi.visible) {
                CHECK(oi.phys.x0 == oc.phys.x0 && oi.phys.y0 == oc.phys.y0 &&
                      oi.phys.x1 == oc.phys.x1 && oi.phys.y1 == oc.phys.y1);
            }
        }
    }
    gb_layout_destroy(inc);
    gb_layout_destroy(cold);
}

static void test_inv_g_vertical_and_rtl(void)
{
    struct gb_layout_ctx *ltr = gb_layout_create(16u);
    struct gb_layout_ctx *rtl = gb_layout_create(16u);
    struct gb_layout_ctx *vrt = gb_layout_create(16u);

    struct gb_layout_node_spec rl = spec_tribar(true, GB_LAYOUT_DIR_LTR, 8);
    struct gb_layout_node_spec rr = spec_tribar(true, GB_LAYOUT_DIR_RTL, 8);
    struct gb_layout_node_spec rv = spec_tribar(false, GB_LAYOUT_DIR_LTR, 8);

    gb_layout_node_id id_l = gb_layout_add_node(ltr, GB_LAYOUT_NO_NODE, &rl);
    gb_layout_node_id id_r = gb_layout_add_node(rtl, GB_LAYOUT_NO_NODE, &rr);
    gb_layout_node_id id_v = gb_layout_add_node(vrt, GB_LAYOUT_NO_NODE, &rv);

    const int32_t lens[3] = {140, 180, 90};
    gb_layout_node_id cl[3], cr[3], cv[3];
    for (int b = 0; b < 3; ++b) {
        struct gb_layout_node_spec bl =
            spec_band((enum gb_layout_band_role)(b + 1), true, GB_LAYOUT_DIR_LTR, 0);
        struct gb_layout_node_spec br =
            spec_band((enum gb_layout_band_role)(b + 1), true, GB_LAYOUT_DIR_RTL, 0);
        struct gb_layout_node_spec bv =
            spec_band((enum gb_layout_band_role)(b + 1), false, GB_LAYOUT_DIR_LTR, 0);
        gb_layout_node_id nbl = gb_layout_add_node(ltr, id_l, &bl);
        gb_layout_node_id nbr = gb_layout_add_node(rtl, id_r, &br);
        gb_layout_node_id nbv = gb_layout_add_node(vrt, id_v, &bv);

        struct gb_layout_node_spec sl = spec_box(lens[b], lens[b], lens[b], 24, 0.0f, 1.0f, 50);
        struct gb_layout_node_spec sv = {
            .kind = GB_LAYOUT_KIND_LEAF_BOX,
            .visible = true,
            .min_w = 24,
            .pref_w = 24,
            .max_w = 24,
            .min_h = lens[b],
            .pref_h = lens[b],
            .max_h = lens[b],
            .shrink_weight = 1.0f,
            .priority = 50,
        };
        cl[b] = gb_layout_add_node(ltr, nbl, &sl);
        cr[b] = gb_layout_add_node(rtl, nbr, &sl);
        cv[b] = gb_layout_add_node(vrt, nbv, &sv);
    }

    CHECK(gb_layout_solve_cold(ltr, 1000, 32, 120));
    CHECK(gb_layout_solve_cold(rtl, 1000, 32, 120));
    CHECK(gb_layout_solve_cold(vrt, 32, 1000, 120));

    for (int b = 0; b < 3; ++b) {
        struct gb_layout_node_out ol = {0}, orr = {0}, ov = {0};
        CHECK(gb_layout_query_node(ltr, cl[b], &ol));
        CHECK(gb_layout_query_node(rtl, cr[b], &orr));
        CHECK(gb_layout_query_node(vrt, cv[b], &ov));
        CHECK(orr.phys.x0 == 1000 - ol.phys.x1 && orr.phys.x1 == 1000 - ol.phys.x0);
        CHECK(ov.phys.y0 == ol.phys.x0 && ov.phys.y1 == ol.phys.x1);
    }
    gb_layout_destroy(ltr);
    gb_layout_destroy(rtl);
    gb_layout_destroy(vrt);
}

static void test_inv_h_extreme_depth_and_bounds(void)
{
    struct gb_layout_ctx *ctx = gb_layout_create(320u);
    CHECK(ctx != nullptr);
    gb_layout_node_id cur = GB_LAYOUT_NO_NODE;
    for (int d = 0; d < 300; ++d) {
        struct gb_layout_node_spec cs = {
            .kind = GB_LAYOUT_KIND_CONTAINER,
            .axis = (d % 2 == 0) ? GB_LAYOUT_AXIS_ROW : GB_LAYOUT_AXIS_COL,
            .visible = true,
            .pad_l = 1,
            .gap = 8,
        };
        cur = gb_layout_add_node(ctx, cur, &cs);
        CHECK(cur != GB_LAYOUT_NO_NODE);
    }
    struct gb_layout_node_spec leaf = spec_box(40, 80, 80, 20, 0.0f, 1.0f, 50);
    gb_layout_node_id lid = gb_layout_add_node(ctx, cur, &leaf);
    CHECK(gb_layout_solve_cold(ctx, 2000, 1000, 120));
    struct gb_layout_node_out lo = {0};
    CHECK(gb_layout_query_node(ctx, lid, &lo));
    CHECK(lo.phys.x0 == 300 && (lo.phys.x1 - lo.phys.x0) == 80);
    gb_layout_destroy(ctx);

    struct gb_layout_ctx *tctx = gb_layout_create(320u);
    gb_layout_node_id p = GB_LAYOUT_NO_NODE;
    for (int d = 0; d < 300; ++d) {
        struct gb_layout_node_spec cs = {
            .kind = GB_LAYOUT_KIND_CONTAINER,
            .axis = (d % 2 == 0) ? GB_LAYOUT_AXIS_ROW : GB_LAYOUT_AXIS_COL,
            .align_cross = GB_LAYOUT_ALIGN_STRETCH,
            .visible = true,
            .pad_l = 1,
            .pad_r = 1,
            .pref_w = 1000,
            .max_w = 2000,
            .pref_h = 400,
            .max_h = 1000,
            .grow_weight = 0.33f,
            .shrink_weight = 0.7f,
        };
        p = gb_layout_add_node(tctx, p, &cs);
        CHECK(p != GB_LAYOUT_NO_NODE);
    }
    struct gb_layout_node_spec tl = spec_box(10, 40, 100, 20, 0.33f, 0.7f, 50);
    gb_layout_node_id tlid = gb_layout_add_node(tctx, p, &tl);
    CHECK(tlid != GB_LAYOUT_NO_NODE && gb_layout_solve_cold(tctx, 1000, 400, 120));
    struct gb_layout_node_out tlo = {0};
    CHECK(gb_layout_query_node(tctx, tlid, &tlo) && tlo.phys.x1 >= tlo.phys.x0 &&
          tlo.phys.y1 >= tlo.phys.y0);
    gb_layout_destroy(tctx);

    struct gb_layout_ctx *wctx = gb_layout_create(144u);
    struct gb_layout_node_spec wrs = {
        .kind = GB_LAYOUT_KIND_CONTAINER, .axis = GB_LAYOUT_AXIS_ROW, .visible = true};
    gb_layout_node_id wroot = gb_layout_add_node(wctx, GB_LAYOUT_NO_NODE, &wrs);
    gb_layout_node_id wlast = GB_LAYOUT_NO_NODE;
    for (int i = 0; i < 128; ++i) {
        struct gb_layout_node_spec ws = spec_box(70000, 80000, 120000, 450, 0.3f, 0.6f, 50);
        wlast = gb_layout_add_node(wctx, wroot, &ws);
    }
    CHECK(wlast != GB_LAYOUT_NO_NODE && gb_layout_solve_cold(wctx, 128 * 80000, 500, 120));
    struct gb_layout_node_out wlo = {0};
    CHECK(gb_layout_query_node(wctx, wlast, &wlo));
    CHECK(wlo.phys.x0 == 127 * 80000 && wlo.phys.x1 == 128 * 80000);
    gb_layout_destroy(wctx);
}

static void test_inv_i_live_dynamic_topology(void)
{
    struct gb_layout_ctx *ctx = gb_layout_create(64u);
    CHECK(ctx != nullptr);
    struct gb_layout_node_spec rs = {
        .kind = GB_LAYOUT_KIND_CONTAINER, .axis = GB_LAYOUT_AXIS_ROW, .visible = true, .gap = 4};
    gb_layout_node_id root = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &rs);

    struct gb_layout_node_spec sa = {
        .kind = GB_LAYOUT_KIND_LEAF_TEXT,
        .firewall = GB_LAYOUT_FW_TABULAR,
        .visible = true,
        .min_w = 10,
        .pref_w = 70,
        .max_w = 300,
        .min_h = 20,
        .pref_h = 20,
        .max_h = 20,
        .text_glyphs = 10,
        .glyph_adv_lpx = 7,
        .line_h_lpx = 16,
        .text_tabular = true,
    };
    struct gb_layout_node_spec sc = spec_box(40, 40, 40, 20, 0.0f, 0.0f, 50);
    gb_layout_node_id id_a = gb_layout_add_node(ctx, root, &sa);
    gb_layout_node_id id_c = gb_layout_add_node(ctx, root, &sc);
    CHECK(gb_layout_solve_cold(ctx, 500, 24, 120));

    CHECK(gb_layout_set_text_metrics(ctx, id_a, 5u, 35));
    CHECK(gb_layout_solve_incremental(ctx, 500, 24, 120));

    struct gb_layout_node_spec sb_cont = {
        .kind = GB_LAYOUT_KIND_CONTAINER, .axis = GB_LAYOUT_AXIS_ROW, .visible = true, .gap = 2};
    gb_layout_node_id id_b = gb_layout_insert_child(ctx, root, 1u, &sb_cont);
    CHECK(id_b != GB_LAYOUT_NO_NODE);
    struct gb_layout_node_spec b_leaf = spec_box(30, 30, 30, 20, 0.0f, 0.0f, 50);
    gb_layout_node_id id_b_leaf = gb_layout_insert_child(ctx, id_b, 0u, &b_leaf);
    CHECK(gb_layout_solve_incremental(ctx, 500, 24, 120));

    struct gb_layout_node_out oa = {0}, ob = {0}, oc = {0};
    CHECK(gb_layout_query_node(ctx, id_a, &oa));
    CHECK(gb_layout_query_node(ctx, id_b, &ob));
    CHECK(gb_layout_query_node(ctx, id_c, &oc));
    CHECK((oa.phys.x1 - oa.phys.x0) == 70 && ob.phys.x0 == 74 && oc.phys.x0 == 108);

    const gb_layout_node_id perm[3] = {id_c, id_b, id_a};
    CHECK(gb_layout_reorder_children(ctx, root, perm, 3u));
    CHECK(gb_layout_solve_incremental(ctx, 500, 24, 120));
    CHECK(gb_layout_query_node(ctx, id_c, &oc));
    CHECK(gb_layout_query_node(ctx, id_b, &ob));
    CHECK(gb_layout_query_node(ctx, id_a, &oa));
    CHECK(oc.phys.x0 == 0 && ob.phys.x0 == 44 && oa.phys.x0 == 78 &&
          (oa.phys.x1 - oa.phys.x0) == 70);

    CHECK(gb_layout_remove_node(ctx, id_b));
    CHECK(!gb_layout_is_node_alive(ctx, id_b) && !gb_layout_is_node_alive(ctx, id_b_leaf));
    gb_layout_node_id recycled[8];
    for (int k = 0; k < 8; ++k) {
        struct gb_layout_node_spec nk = spec_box(12, 12, 12, 20, 0.0f, 0.0f, 50);
        recycled[k] = gb_layout_insert_child(ctx, root, (uint32_t)(k + 1), &nk);
    }
    CHECK(!gb_layout_set_pref_width_lpx(ctx, id_b_leaf, 999, false));
    CHECK(!gb_layout_remove_node(ctx, id_b_leaf));
    CHECK(!gb_layout_is_node_alive(ctx, id_b_leaf));
    CHECK(gb_layout_solve_incremental(ctx, 500, 24, 120));
    for (int k = 0; k < 8; ++k) {
        struct gb_layout_node_out rk = {0};
        CHECK(gb_layout_query_node(ctx, recycled[k], &rk) && (rk.phys.x1 - rk.phys.x0) == 12);
    }
    gb_layout_destroy(ctx);
}

static void test_inv_j_deep_hfw_and_variant_cross(void)
{
    struct gb_layout_ctx *ctx = gb_layout_create(32u);
    CHECK(ctx != nullptr);
    struct gb_layout_node_spec pop_col = {.kind = GB_LAYOUT_KIND_CONTAINER,
                                          .axis = GB_LAYOUT_AXIS_COL,
                                          .align_cross = GB_LAYOUT_ALIGN_STRETCH,
                                          .visible = true,
                                          .gap = 6};
    gb_layout_node_id root = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &pop_col);
    struct gb_layout_node_spec card_row = {.kind = GB_LAYOUT_KIND_CONTAINER,
                                           .axis = GB_LAYOUT_AXIS_ROW,
                                           .align_cross = GB_LAYOUT_ALIGN_START,
                                           .visible = true,
                                           .gap = 8};
    gb_layout_node_id card1 = gb_layout_add_node(ctx, root, &card_row);
    struct gb_layout_node_spec icon = spec_box(24, 24, 24, 24, 0.0f, 0.0f, 100);
    gb_layout_add_node(ctx, card1, &icon);
    struct gb_layout_node_spec inner_col = {.kind = GB_LAYOUT_KIND_CONTAINER,
                                            .axis = GB_LAYOUT_AXIS_COL,
                                            .align_cross = GB_LAYOUT_ALIGN_STRETCH,
                                            .visible = true,
                                            .grow_weight = 1.0f,
                                            .shrink_weight = 1.0f};
    gb_layout_node_id icol = gb_layout_add_node(ctx, card1, &inner_col);
    struct gb_layout_node_spec title = spec_box(40, 80, 200, 16, 0.0f, 1.0f, 50);
    gb_layout_add_node(ctx, icol, &title);
    struct gb_layout_node_spec body = {.kind = GB_LAYOUT_KIND_LEAF_TEXT,
                                       .visible = true,
                                       .shrink_weight = 1.0f,
                                       .text_glyphs = 40u,
                                       .glyph_adv_lpx = 7u,
                                       .line_h_lpx = 16u,
                                       .text_wrap = true};
    gb_layout_node_id bid = gb_layout_add_node(ctx, icol, &body);
    struct gb_layout_node_spec card2_sp = spec_box(60, 100, 400, 20, 0.0f, 1.0f, 50);
    gb_layout_node_id card2 = gb_layout_add_node(ctx, root, &card2_sp);

    CHECK(gb_layout_solve_cold(ctx, 180, 300, 120));
    struct gb_layout_node_out ob = {0}, oc1 = {0}, oc2 = {0};
    CHECK(gb_layout_query_node(ctx, bid, &ob));
    CHECK(gb_layout_query_node(ctx, card1, &oc1));
    CHECK(gb_layout_query_node(ctx, card2, &oc2));
    CHECK((ob.phys.y1 - ob.phys.y0) == 32 && (oc1.phys.y1 - oc1.phys.y0) == 48 &&
          oc2.phys.y0 == 54);

    CHECK(gb_layout_solve_incremental(ctx, 106, 300, 120));
    CHECK(gb_layout_query_node(ctx, bid, &ob));
    CHECK(gb_layout_query_node(ctx, card1, &oc1));
    CHECK(gb_layout_query_node(ctx, card2, &oc2));
    CHECK((ob.phys.y1 - ob.phys.y0) == 64 && (oc1.phys.y1 - oc1.phys.y0) == 80 &&
          oc2.phys.y0 == 86);
    gb_layout_destroy(ctx);

    struct gb_layout_ctx *vc = gb_layout_create(16u);
    struct gb_layout_node_spec croot = {.kind = GB_LAYOUT_KIND_CONTAINER,
                                        .axis = GB_LAYOUT_AXIS_COL,
                                        .align_cross = GB_LAYOUT_ALIGN_STRETCH,
                                        .visible = true,
                                        .gap = 4};
    gb_layout_node_id vr = gb_layout_add_node(vc, GB_LAYOUT_NO_NODE, &croot);
    struct gb_layout_node_spec rrow = {.kind = GB_LAYOUT_KIND_CONTAINER,
                                       .axis = GB_LAYOUT_AXIS_ROW,
                                       .align_cross = GB_LAYOUT_ALIGN_START,
                                       .visible = true};
    gb_layout_node_id row1 = gb_layout_add_node(vc, vr, &rrow);
    struct gb_layout_node_spec pill = {
        .kind = GB_LAYOUT_KIND_LEAF_BOX,
        .visible = true,
        .pref_w = 200,
        .pref_h = 22,
        .variant_count = 2,
        .variants =
            {
                {.main_lpx = 200, .cross_lpx = 22, .visible = true},
                {.main_lpx = 90, .cross_lpx = 40, .visible = true},
            },
    };
    gb_layout_add_node(vc, row1, &pill);
    struct gb_layout_node_spec next_item = spec_box(50, 80, 200, 18, 0.0f, 1.0f, 50);
    gb_layout_node_id nid = gb_layout_add_node(vc, vr, &next_item);
    CHECK(gb_layout_solve_cold(vc, 120, 200, 120));
    struct gb_layout_node_out on = {0};
    CHECK(gb_layout_query_node(vc, nid, &on));
    CHECK(on.phys.y0 == 44);
    gb_layout_destroy(vc);
}

static void test_inv_k_wayland_consumers_and_widening(void)
{
    {
        struct gb_layout_ctx *ctx = gb_layout_create(32u);
        struct gb_layout_node_spec rs = {.kind = GB_LAYOUT_KIND_CONTAINER,
                                         .axis = GB_LAYOUT_AXIS_ROW,
                                         .align_cross = GB_LAYOUT_ALIGN_CENTER,
                                         .visible = true,
                                         .opaque = false,
                                         .pad_l = 3,
                                         .gap = 5};
        gb_layout_node_id root = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &rs);
        struct gb_layout_node_spec card = {.kind = GB_LAYOUT_KIND_LEAF_BOX,
                                           .visible = true,
                                           .opaque = true,
                                           .corner_radius_lpx = 4,
                                           .min_w = 101,
                                           .pref_w = 101,
                                           .max_w = 101,
                                           .min_h = 28,
                                           .pref_h = 28,
                                           .max_h = 28};
        gb_layout_node_id cid = gb_layout_add_node(ctx, root, &card);
        struct gb_layout_node_spec txt = {.kind = GB_LAYOUT_KIND_LEAF_TEXT,
                                          .visible = true,
                                          .min_w = 20,
                                          .shrink_weight = 1.0f,
                                          .min_h = 20,
                                          .pref_h = 20,
                                          .max_h = 20,
                                          .text_glyphs = 20u,
                                          .glyph_adv_lpx = 8u,
                                          .line_h_lpx = 16u,
                                          .text_wrap = false};
        gb_layout_node_id tid = gb_layout_add_node(ctx, root, &txt);

        CHECK(gb_layout_solve_cold(ctx, 200, 32, 150));
        struct gb_layout_node_out to = {0}, co = {0};
        CHECK(gb_layout_query_node(ctx, tid, &to));
        CHECK(gb_layout_query_node(ctx, cid, &co));
        CHECK(to.truncated && to.visible_glyphs == 11u && to.avail_content_w_lpx == 91);

        struct gb_layout_logical_rect opq[8] = {0};
        size_t n_opq = gb_layout_extract_opaque_region_lpx(ctx, opq, 8u);
        CHECK(n_opq > 0u);
        for (size_t i = 0u; i < n_opq; ++i) {
            int32_t px0 = gb_layout_ref_snap_sp120(opq[i].x * 120, 150);
            int32_t px1 = gb_layout_ref_snap_sp120((opq[i].x + opq[i].w) * 120, 150);
            int32_t py0 = gb_layout_ref_snap_sp120(opq[i].y * 120, 150);
            int32_t py1 = gb_layout_ref_snap_sp120((opq[i].y + opq[i].h) * 120, 150);
            CHECK(opq[i].x >= 7 && (opq[i].x + opq[i].w) <= 100);
            CHECK(px0 >= co.clip.x0 && px1 <= co.clip.x1 && py0 >= co.clip.y0 && py1 <= co.clip.y1);
        }

        int32_t fid = gb_layout_attach_follower(ctx, cid, 16000u);
        struct gb_layout_phys_box f0 = {0}, f1 = {0}, f2 = {0};
        CHECK(fid >= 0 && gb_layout_get_follower_phys(ctx, fid, &f0) && f0.x0 == co.phys.x0);
        CHECK(gb_layout_retach_follower(ctx, fid, tid));
        CHECK(gb_layout_step_followers(ctx, 8000u, 150));
        struct gb_layout_frame_stats fs = gb_layout_last_frame_stats(ctx);
        struct gb_layout_damage_rect f_dmg[8] = {0};
        size_t nd = gb_layout_read_damage_rects(ctx, f_dmg, 8u);
        CHECK(gb_layout_get_follower_phys(ctx, fid, &f1));
        for (int s = 0; s < 64; ++s) {
            CHECK(gb_layout_step_followers(ctx, 64000u, 150));
        }
        CHECK(gb_layout_get_follower_phys(ctx, fid, &f2));
        CHECK(fs.containers_solved == 0u && nd > 0u);
        CHECK(f1.x0 > f0.x0 && f1.x0 < to.phys.x0);
        CHECK(f2.x0 == to.phys.x0 && f2.x1 == to.phys.x1);
        gb_layout_destroy(ctx);
    }

    {
        struct gb_layout_ctx *ctx = gb_layout_create(256u);
        struct gb_layout_node_spec rs = {
            .kind = GB_LAYOUT_KIND_CONTAINER, .axis = GB_LAYOUT_AXIS_ROW, .visible = true};
        gb_layout_node_id root = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &rs);
        const int32_t maxs[4] = {40, 80, 120, 500000};
        gb_layout_node_id gids[4];
        for (int i = 0; i < 4; ++i) {
            struct gb_layout_node_spec gs = spec_box(10, 20, maxs[i], 20, 1.0f, 1.0f, 50);
            gids[i] = gb_layout_add_node(ctx, root, &gs);
        }
        CHECK(gb_layout_solve_cold(ctx, 500, 20, 120));
        struct gb_layout_node_out go3 = {0};
        CHECK(gb_layout_query_node(ctx, gids[3], &go3) && (go3.phys.x1 - go3.phys.x0) == 260);
        CHECK(gb_layout_set_pref_width_lpx(ctx, gids[3], 150000, false));
        CHECK(gb_layout_solve_incremental(ctx, 200000, 20, 120));
        CHECK(gb_layout_query_node(ctx, gids[3], &go3));
        CHECK(go3.phys.x1 == 200000 && (go3.phys.x1 - go3.phys.x0) >= 150000);
        CHECK(gb_layout_set_pref_width_lpx(ctx, gids[3], 42, false));
        CHECK(gb_layout_solve_incremental(ctx, 500, 20, 120));
        CHECK(gb_layout_query_node(ctx, gids[3], &go3) && go3.phys.x1 == 500);
        gb_layout_destroy(ctx);
    }

    {
        struct gb_layout_ctx *gctx = gb_layout_create(200u);
        struct gb_layout_node_spec gr = {.kind = GB_LAYOUT_KIND_CONTAINER,
                                         .axis = GB_LAYOUT_AXIS_GRID,
                                         .grid_cols = 80u,
                                         .visible = true};
        gb_layout_node_id groot = gb_layout_add_node(gctx, GB_LAYOUT_NO_NODE, &gr);
        gb_layout_node_id last_cell = GB_LAYOUT_NO_NODE;
        for (int i = 0; i < 160; ++i) {
            struct gb_layout_node_spec cs = spec_box(4, 4, 4, 10, 0.0f, 0.0f, 50);
            last_cell = gb_layout_add_node(gctx, groot, &cs);
        }
        CHECK(gb_layout_solve_cold(gctx, 320, 40, 120));
        struct gb_layout_node_out lo = {0};
        CHECK(gb_layout_query_node(gctx, last_cell, &lo));
        CHECK(lo.phys.y0 == 10 && lo.phys.x1 == 320);
        gb_layout_destroy(gctx);

        struct gb_layout_ctx *big = gb_layout_create(70016u);
        CHECK(big != nullptr);
        struct gb_layout_node_spec brs = {
            .kind = GB_LAYOUT_KIND_CONTAINER, .axis = GB_LAYOUT_AXIS_COL, .visible = true};
        gb_layout_node_id broot = gb_layout_add_node(big, GB_LAYOUT_NO_NODE, &brs);
        gb_layout_node_id tail_id = GB_LAYOUT_NO_NODE;
        for (int grp = 0; grp < 700; ++grp) {
            struct gb_layout_node_spec rspec = {
                .kind = GB_LAYOUT_KIND_CONTAINER, .axis = GB_LAYOUT_AXIS_ROW, .visible = true};
            gb_layout_node_id rid = gb_layout_add_node(big, broot, &rspec);
            for (int c = 0; c < 99; ++c) {
                struct gb_layout_node_spec ls = spec_box(2, 2, 2, 2, 0.0f, 0.0f, 50);
                tail_id = gb_layout_add_node(big, rid, &ls);
            }
        }
        CHECK(gb_layout_live_node_count(big) == 70001u);
        CHECK(gb_layout_solve_cold(big, 400, 2000, 120));
        struct gb_layout_node_out bo = {0};
        CHECK(gb_layout_query_node(big, tail_id, &bo));
        CHECK(bo.phys.x1 == 198 && bo.phys.y0 == 1398);
        gb_layout_destroy(big);
    }
}

static void rogue_measure_cb(void *u, gb_layout_node_id id, uint64_t user_data, int32_t avail_w,
                             int32_t avail_h, struct gb_layout_measure_out *out)
{
    (void)u;
    (void)id;
    (void)user_data;
    (void)avail_w;
    (void)avail_h;
    out->pref_w_sp = -999999;
    out->pref_h_sp = INT32_MAX - 7;
}

static void test_inv_l_fault_quarantine(void)
{
    struct gb_layout_ctx *ctx = gb_layout_create(32u);
    CHECK(ctx != nullptr);
    struct gb_layout_node_spec rs = {
        .kind = GB_LAYOUT_KIND_CONTAINER, .axis = GB_LAYOUT_AXIS_ROW, .visible = true, .gap = 4};
    gb_layout_node_id root = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &rs);
    struct gb_layout_node_spec good1 = spec_box(50, 50, 50, 24, 0.0f, 0.0f, 80);
    gb_layout_node_id id_good1 = gb_layout_add_node(ctx, root, &good1);

    struct gb_layout_node_spec bad_spec = {
        .kind = GB_LAYOUT_KIND_LEAF_BOX,
        .visible = true,
        .pad_l = -50,
        .gap = -20,
        .min_w = 300,
        .pref_w = 80,
        .max_w = 60,
        .min_h = 24,
        .pref_h = 24,
        .max_h = 24,
        .grow_weight = NAN,
        .shrink_weight = -INFINITY,
        .variant_count = 99u,
    };
    uint32_t d0 = gb_layout_diag_count(ctx);
    gb_layout_node_id id_bad = gb_layout_add_node(ctx, root, &bad_spec);
    uint32_t d1 = gb_layout_diag_count(ctx);

    struct gb_layout_node_spec rogue = {.kind = GB_LAYOUT_KIND_LEAF_TEXT,
                                        .visible = true,
                                        .min_w = 20,
                                        .pref_w = 30,
                                        .max_w = 80,
                                        .min_h = 16,
                                        .pref_h = 20,
                                        .max_h = 32,
                                        .measure_fn = rogue_measure_cb};
    gb_layout_add_node(ctx, root, &rogue);

    gb_layout_node_id bad_child = gb_layout_add_node(ctx, id_good1, &good1);
    uint32_t d2 = gb_layout_diag_count(ctx);

    const gb_layout_node_id dup_perm[3] = {id_good1, id_good1, id_bad};
    CHECK(!gb_layout_reorder_children(ctx, root, dup_perm, 3u));

    struct gb_layout_node_spec good2 = spec_box(40, 40, 40, 24, 0.0f, 0.0f, 80);
    gb_layout_node_id id_good2 = gb_layout_add_node(ctx, root, &good2);

    CHECK(gb_layout_solve_cold(ctx, 500, 32, 120));
    uint32_t d3 = gb_layout_diag_count(ctx);
    struct gb_layout_node_out og1 = {0}, og2 = {0};
    CHECK(gb_layout_query_node(ctx, id_good1, &og1));
    CHECK(gb_layout_query_node(ctx, id_good2, &og2));
    CHECK(id_bad != GB_LAYOUT_NO_NODE && bad_child == GB_LAYOUT_NO_NODE);
    CHECK(d1 > d0 && d2 > d1 && d3 > d2);
    CHECK(og1.phys.x0 == 0 && og1.phys.x1 == 50 && (og2.phys.x1 - og2.phys.x0) == 40);
    gb_layout_destroy(ctx);

    struct gb_layout_ctx *octx = gb_layout_create(16u);
    struct gb_layout_node_spec ors = {
        .kind = GB_LAYOUT_KIND_CONTAINER, .axis = GB_LAYOUT_AXIS_ROW, .visible = true};
    gb_layout_node_id oroot = gb_layout_add_node(octx, GB_LAYOUT_NO_NODE, &ors);
    for (int i = 0; i < 3; ++i) {
        struct gb_layout_node_spec huge = spec_box(0, 8000000, 8000000, 20, 0.0f, 1.0f, 50);
        gb_layout_add_node(octx, oroot, &huge);
    }
    CHECK(gb_layout_solve_cold(octx, 1200, 20, 120));
    gb_layout_destroy(octx);
}

/* ========================================================================== *
 * 1,000-Seed Deterministic Differential Fuzzer                               *
 * ========================================================================== */

#define FUZZ_MAX_SLOTS 256u
#define FUZZ_MAX_CHILDREN 64u

typedef struct {
    bool alive;
    gb_layout_node_id live_id;
    int32_t parent_slot;
    uint32_t child_slots[FUZZ_MAX_CHILDREN];
    uint32_t child_count;
    struct gb_layout_node_spec base_spec;
    bool has_pref_w_mut;
    int32_t mut_pref_w;
    bool mut_adj_var;
    bool has_text_mut;
    uint16_t mut_glyphs;
    int32_t mut_text_w;
    bool has_vis_mut;
    bool mut_vis;
} ShadowNode;

static uint64_t sm64_next(uint64_t *state)
{
    uint64_t z = (*state += UINT64_C(0x9E3779B97F4A7C15));
    z = (z ^ (z >> 30u)) * UINT64_C(0xBF58476D1CE4E5B9);
    z = (z ^ (z >> 27u)) * UINT64_C(0x94D049BB133111EB);
    return z ^ (z >> 31u);
}

static uint32_t rng_u32(uint64_t *st, uint32_t mod)
{
    return (mod > 0u) ? (uint32_t)(sm64_next(st) % (uint64_t)mod) : 0u;
}

static bool is_shadow_cont(enum gb_layout_node_kind k)
{
    return k == GB_LAYOUT_KIND_CONTAINER || k == GB_LAYOUT_KIND_BAR_TRIBAND ||
           k == GB_LAYOUT_KIND_VIEW_THAT_FITS;
}

static void shadow_kill_rec(ShadowNode *nodes, uint32_t slot, gb_layout_node_id *stale_ring,
                            uint32_t *stale_cnt)
{
    if (!nodes[slot].alive) {
        return;
    }
    for (uint32_t i = 0u; i < nodes[slot].child_count; ++i) {
        shadow_kill_rec(nodes, nodes[slot].child_slots[i], stale_ring, stale_cnt);
    }
    if (*stale_cnt < 64u) {
        stale_ring[(*stale_cnt)++] = nodes[slot].live_id;
    }
    nodes[slot].alive = false;
    nodes[slot].child_count = 0u;
}

static struct gb_layout_node_spec gen_fuzz_spec(uint64_t *rng, bool force_container,
                                                bool stateless_mode)
{
    struct gb_layout_node_spec sp = {0};
    sp.visible = (rng_u32(rng, 10u) != 0u);
    sp.interactive = (rng_u32(rng, 3u) == 0u);
    sp.opaque = (rng_u32(rng, 3u) == 0u);
    sp.corner_radius_lpx = (int16_t)rng_u32(rng, 6u);
    sp.priority = (int16_t)((int32_t)rng_u32(rng, 120u) - 20);
    sp.hysteresis_lpx = stateless_mode ? (int16_t)0 : (int16_t)rng_u32(rng, 10u);
    sp.firewall = stateless_mode ? GB_LAYOUT_FW_NONE : (enum gb_layout_firewall)rng_u32(rng, 5u);

    if (force_container) {
        sp.kind = GB_LAYOUT_KIND_CONTAINER;
        sp.axis = (enum gb_layout_axis)rng_u32(rng, 5u);
        sp.dir = (rng_u32(rng, 4u) == 0u) ? GB_LAYOUT_DIR_RTL : GB_LAYOUT_DIR_LTR;
        sp.align_cross = (enum gb_layout_align)rng_u32(rng, 5u);
        sp.justify_main = (enum gb_layout_justify)rng_u32(rng, 4u);
        sp.grid_cols = (uint8_t)(1u + rng_u32(rng, 5u));
        sp.pad_l = (int16_t)rng_u32(rng, 6u);
        sp.pad_r = (int16_t)rng_u32(rng, 6u);
        sp.pad_t = (int16_t)rng_u32(rng, 4u);
        sp.pad_b = (int16_t)rng_u32(rng, 4u);
        sp.gap = (rng_u32(rng, 3u) == 0u) ? (int16_t)0 : (int16_t)rng_u32(rng, 6u);
        sp.grow_weight = (rng_u32(rng, 4u) == 0u) ? 1.0f : 0.0f;
        sp.shrink_weight = 1.0f;
        return sp;
    }

    if (rng_u32(rng, 2u) == 0u) {
        sp.kind = GB_LAYOUT_KIND_LEAF_BOX;
        bool wide = (rng_u32(rng, 16u) == 0u);
        int32_t min_w = (int32_t)(8u + rng_u32(rng, 30u));
        int32_t pref_w =
            wide ? (int32_t)(600u + rng_u32(rng, 1200u)) : (min_w + (int32_t)rng_u32(rng, 90u));
        int32_t max_w = (rng_u32(rng, 3u) == 0u) ? 0 : (pref_w + (int32_t)rng_u32(rng, 80u));
        sp.min_w = min_w;
        sp.pref_w = pref_w;
        sp.max_w = max_w;
        sp.min_h = 16;
        sp.pref_h = (int32_t)(18u + rng_u32(rng, 16u));
        sp.max_h = sp.pref_h + 20;
        sp.grow_weight = (rng_u32(rng, 4u) == 0u) ? (float)(1u + rng_u32(rng, 3u)) : 0.0f;
        sp.shrink_weight = (rng_u32(rng, 5u) == 0u) ? 0.0f : 1.0f;
        sp.baseline_lpx = (rng_u32(rng, 3u) == 0u) ? (int16_t)14 : (int16_t)0;

        if (rng_u32(rng, 4u) == 0u && !wide) {
            sp.variant_count = 3u;
            sp.variants[0] = (struct gb_layout_variant_step){pref_w, sp.pref_h, true};
            sp.variants[1] = (struct gb_layout_variant_step){min_w, sp.pref_h + 4, true};
            sp.variants[2] = (struct gb_layout_variant_step){0, sp.pref_h, false};
        }
    } else {
        sp.kind = GB_LAYOUT_KIND_LEAF_TEXT;
        sp.text_glyphs = (uint16_t)(2u + rng_u32(rng, 28u));
        sp.glyph_adv_lpx = (uint8_t)(6u + rng_u32(rng, 4u));
        sp.line_h_lpx = 16u;
        sp.text_tabular = (sp.firewall == GB_LAYOUT_FW_TABULAR);
        sp.text_wrap = (rng_u32(rng, 3u) == 0u);
        sp.min_w = 12;
        sp.min_h = 16;
        sp.pref_h = 18;
        sp.max_h = 120;
        sp.shrink_weight = 1.0f;
        sp.baseline_lpx = 13;
    }
    return sp;
}

static void build_fuzz_ref(struct gb_layout_ctx *ref, const ShadowNode *nodes, uint32_t slot,
                           gb_layout_node_id ref_parent, gb_layout_node_id *ref_ids)
{
    gb_layout_node_id nid = gb_layout_add_node(ref, ref_parent, &nodes[slot].base_spec);
    ref_ids[slot] = nid;
    if (nodes[slot].has_pref_w_mut) {
        gb_layout_set_pref_width_lpx(ref, nid, nodes[slot].mut_pref_w, nodes[slot].mut_adj_var);
    }
    if (nodes[slot].has_text_mut) {
        gb_layout_set_text_metrics(ref, nid, nodes[slot].mut_glyphs, nodes[slot].mut_text_w);
    }
    if (nodes[slot].has_vis_mut) {
        gb_layout_set_visible(ref, nid, nodes[slot].mut_vis);
    }
    for (uint32_t k = 0u; k < nodes[slot].child_count; ++k) {
        build_fuzz_ref(ref, nodes, nodes[slot].child_slots[k], nid, ref_ids);
    }
}

static void verify_fuzz_frame(const struct gb_layout_ctx *ctx, const ShadowNode *nodes,
                              uint32_t slot_cap, int32_t root_w, int32_t root_h, int32_t scale_120)
{
    int32_t px_W = gb_layout_ref_snap_sp120(root_w * 120, scale_120);
    int32_t px_H = gb_layout_ref_snap_sp120(root_h * 120, scale_120);

    for (uint32_t s = 0u; s < slot_cap; ++s) {
        if (!nodes[s].alive) {
            continue;
        }
        struct gb_layout_node_out uo = {0};
        CHECK(gb_layout_query_node(ctx, nodes[s].live_id, &uo));
        if (!uo.visible) {
            continue;
        }
        CHECK(uo.phys.x0 <= uo.phys.x1 && uo.phys.y0 <= uo.phys.y1);
        CHECK(uo.clip.x0 >= 0 && uo.clip.y0 >= 0 && uo.clip.x1 <= px_W && uo.clip.y1 <= px_H);
        CHECK(uo.clip.x0 <= uo.clip.x1 && uo.clip.y0 <= uo.clip.y1);
        if (nodes[s].parent_slot >= 0) {
            struct gb_layout_node_out po = {0};
            CHECK(gb_layout_query_node(ctx, nodes[nodes[s].parent_slot].live_id, &po));
            CHECK(po.visible);
            CHECK(uo.clip.x0 >= po.clip.x0 && uo.clip.x1 <= po.clip.x1 &&
                  uo.clip.y0 >= po.clip.y0 && uo.clip.y1 <= po.clip.y1);
        }
        if (nodes[s].base_spec.kind == GB_LAYOUT_KIND_CONTAINER &&
            (nodes[s].base_spec.axis == GB_LAYOUT_AXIS_ROW ||
             nodes[s].base_spec.axis == GB_LAYOUT_AXIS_COL) &&
            nodes[s].base_spec.dir == GB_LAYOUT_DIR_LTR) {
            bool horiz = (nodes[s].base_spec.axis == GB_LAYOUT_AXIS_ROW);
            bool zero_gap = (nodes[s].base_spec.gap == 0) &&
                            (nodes[s].base_spec.justify_main == GB_LAYOUT_JUSTIFY_START);
            int32_t prev_end = INT32_MIN;
            for (uint32_t k = 0u; k < nodes[s].child_count; ++k) {
                uint32_t cs = nodes[s].child_slots[k];
                struct gb_layout_node_out co = {0};
                CHECK(gb_layout_query_node(ctx, nodes[cs].live_id, &co));
                if (!co.visible) {
                    continue;
                }
                int32_t a = horiz ? co.phys.x0 : co.phys.y0;
                int32_t b = horiz ? co.phys.x1 : co.phys.y1;
                if (prev_end != INT32_MIN) {
                    CHECK(a >= prev_end);
                    if (zero_gap && b > a) {
                        CHECK(a == prev_end);
                    }
                }
                prev_end = b;
            }
        }
    }

    struct gb_layout_logical_rect opq[64];
    size_t n_opq = gb_layout_extract_opaque_region_lpx(ctx, opq, 64u);
    size_t cap_opq = (n_opq < 64u) ? n_opq : 64u;
    for (size_t i = 0u; i < cap_opq; ++i) {
        CHECK(opq[i].w > 0 && opq[i].h > 0);
        int32_t ox0 = gb_layout_ref_snap_sp120(opq[i].x * 120, scale_120);
        int32_t ox1 = gb_layout_ref_snap_sp120((opq[i].x + opq[i].w) * 120, scale_120);
        int32_t oy0 = gb_layout_ref_snap_sp120(opq[i].y * 120, scale_120);
        int32_t oy1 = gb_layout_ref_snap_sp120((opq[i].y + opq[i].h) * 120, scale_120);
        CHECK(ox0 >= 0 && oy0 >= 0 && ox1 <= px_W && oy1 <= px_H);
    }
}

static void test_differential_fuzzer_1000(void)
{
    const int32_t scales[8] = {120, 135, 150, 160, 180, 200, 210, 240};
    for (uint32_t seed = 0u; seed < 1000u; ++seed) {
        uint64_t rng =
            UINT64_C(0xD1B54A32D192ED03) ^ ((uint64_t)seed * UINT64_C(0x9E3779B97F4A7C15));
        bool stateless = ((seed & 1u) == 0u);

        struct gb_layout_ctx *ctx = gb_layout_create(192u);
        CHECK(ctx != nullptr);
        ShadowNode shadow[FUZZ_MAX_SLOTS];
        memset(shadow, 0, sizeof(shadow));
        gb_layout_node_id stale_ring[64];
        uint32_t stale_cnt = 0u;

        bool use_tribar = (rng_u32(&rng, 2u) == 0u);
        struct gb_layout_node_spec root_sp =
            use_tribar ? (struct gb_layout_node_spec){.kind = GB_LAYOUT_KIND_BAR_TRIBAND,
                                                      .axis = GB_LAYOUT_AXIS_ROW,
                                                      .align_cross = GB_LAYOUT_ALIGN_CENTER,
                                                      .visible = true,
                                                      .gap = 6}
                       : gen_fuzz_spec(&rng, true, stateless);
        root_sp.visible = true;

        shadow[0] = (ShadowNode){
            .alive = true,
            .live_id = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &root_sp),
            .parent_slot = -1,
            .base_spec = root_sp,
        };
        uint32_t next_sh = 1u;

        if (use_tribar) {
            for (int b = 0; b < 3; ++b) {
                struct gb_layout_node_spec bs = {
                    .kind = GB_LAYOUT_KIND_CONTAINER,
                    .band = (enum gb_layout_band_role)(b + 1),
                    .axis = GB_LAYOUT_AXIS_ROW,
                    .align_cross = GB_LAYOUT_ALIGN_CENTER,
                    .visible = true,
                    .gap = (int16_t)rng_u32(&rng, 6u),
                };
                gb_layout_node_id bid = gb_layout_add_node(ctx, shadow[0].live_id, &bs);
                shadow[next_sh] =
                    (ShadowNode){.alive = true, .live_id = bid, .parent_slot = 0, .base_spec = bs};
                shadow[0].child_slots[shadow[0].child_count++] = next_sh++;
            }
        }

        uint32_t init_n = 16u + rng_u32(&rng, 28u);
        for (uint32_t i = 0u; i < init_n && next_sh < FUZZ_MAX_SLOTS; ++i) {
            uint32_t cands[FUZZ_MAX_SLOTS], nc = 0u;
            for (uint32_t s = use_tribar ? 1u : 0u; s < next_sh; ++s) {
                if (shadow[s].alive && is_shadow_cont(shadow[s].base_spec.kind) &&
                    shadow[s].child_count < 24u) {
                    cands[nc++] = s;
                }
            }
            if (nc == 0u) {
                break;
            }
            uint32_t ps = cands[rng_u32(&rng, nc)];
            bool make_cont = (rng_u32(&rng, 4u) == 0u) && (ps < 12u);
            struct gb_layout_node_spec sp = gen_fuzz_spec(&rng, make_cont, stateless);
            gb_layout_node_id cid = gb_layout_add_node(ctx, shadow[ps].live_id, &sp);
            if (cid == GB_LAYOUT_NO_NODE) {
                break;
            }
            shadow[next_sh] = (ShadowNode){
                .alive = true, .live_id = cid, .parent_slot = (int32_t)ps, .base_spec = sp};
            shadow[ps].child_slots[shadow[ps].child_count++] = next_sh++;
        }

        int32_t root_w = 320 + (int32_t)rng_u32(&rng, 1600u);
        int32_t root_h = 36 + (int32_t)rng_u32(&rng, 240u);
        int32_t scale = scales[rng_u32(&rng, 8u)];
        CHECK(gb_layout_solve_cold(ctx, root_w, root_h, scale));

        for (uint32_t step = 0u; step < 16u; ++step) {
            uint32_t op = rng_u32(&rng, 6u);
            if (op == 0u && next_sh < FUZZ_MAX_SLOTS - 2u) {
                uint32_t cands[FUZZ_MAX_SLOTS], nc = 0u;
                for (uint32_t s = use_tribar ? 1u : 0u; s < next_sh; ++s) {
                    if (shadow[s].alive && is_shadow_cont(shadow[s].base_spec.kind) &&
                        shadow[s].child_count < FUZZ_MAX_CHILDREN - 1u) {
                        cands[nc++] = s;
                    }
                }
                if (nc > 0u) {
                    uint32_t ps = cands[rng_u32(&rng, nc)];
                    uint32_t pos = rng_u32(&rng, shadow[ps].child_count + 1u);
                    struct gb_layout_node_spec sp =
                        gen_fuzz_spec(&rng, rng_u32(&rng, 5u) == 0u, stateless);
                    gb_layout_node_id nid =
                        gb_layout_insert_child(ctx, shadow[ps].live_id, pos, &sp);
                    CHECK(nid != GB_LAYOUT_NO_NODE);
                    for (uint32_t k = shadow[ps].child_count; k > pos; --k) {
                        shadow[ps].child_slots[k] = shadow[ps].child_slots[k - 1u];
                    }
                    shadow[ps].child_slots[pos] = next_sh;
                    shadow[ps].child_count++;
                    shadow[next_sh++] = (ShadowNode){
                        .alive = true, .live_id = nid, .parent_slot = (int32_t)ps, .base_spec = sp};
                }
            } else if (op == 1u) {
                uint32_t min_s = use_tribar ? 4u : 1u;
                uint32_t cands[FUZZ_MAX_SLOTS], nc = 0u;
                for (uint32_t s = min_s; s < next_sh; ++s) {
                    if (shadow[s].alive) {
                        cands[nc++] = s;
                    }
                }
                if (nc > 3u) {
                    uint32_t victim = cands[rng_u32(&rng, nc)];
                    int32_t ps = shadow[victim].parent_slot;
                    CHECK(gb_layout_remove_node(ctx, shadow[victim].live_id));
                    if (ps >= 0) {
                        uint32_t w = 0u;
                        for (uint32_t k = 0u; k < shadow[ps].child_count; ++k) {
                            if (shadow[ps].child_slots[k] != victim) {
                                shadow[ps].child_slots[w++] = shadow[ps].child_slots[k];
                            }
                        }
                        shadow[ps].child_count = w;
                    }
                    shadow_kill_rec(shadow, victim, stale_ring, &stale_cnt);
                }
            } else if (op == 2u) {
                uint32_t cands[FUZZ_MAX_SLOTS], nc = 0u;
                for (uint32_t s = 0u; s < next_sh; ++s) {
                    if (shadow[s].alive && is_shadow_cont(shadow[s].base_spec.kind) &&
                        shadow[s].child_count >= 2u) {
                        cands[nc++] = s;
                    }
                }
                if (nc > 0u) {
                    uint32_t ps = cands[rng_u32(&rng, nc)];
                    uint32_t cnt = shadow[ps].child_count;
                    for (uint32_t i = cnt - 1u; i > 0u; --i) {
                        uint32_t j = rng_u32(&rng, i + 1u);
                        uint32_t tmp = shadow[ps].child_slots[i];
                        shadow[ps].child_slots[i] = shadow[ps].child_slots[j];
                        shadow[ps].child_slots[j] = tmp;
                    }
                    gb_layout_node_id perm[FUZZ_MAX_CHILDREN];
                    for (uint32_t i = 0u; i < cnt; ++i) {
                        perm[i] = shadow[shadow[ps].child_slots[i]].live_id;
                    }
                    CHECK(gb_layout_reorder_children(ctx, shadow[ps].live_id, perm, cnt));
                }
            } else if (op == 3u) {
                uint32_t cands[FUZZ_MAX_SLOTS], nc = 0u;
                for (uint32_t s = 1u; s < next_sh; ++s) {
                    if (shadow[s].alive && !is_shadow_cont(shadow[s].base_spec.kind)) {
                        cands[nc++] = s;
                    }
                }
                if (nc > 0u) {
                    uint32_t ls = cands[rng_u32(&rng, nc)];
                    if (shadow[ls].base_spec.kind == GB_LAYOUT_KIND_LEAF_TEXT) {
                        uint16_t gl = (uint16_t)(1u + rng_u32(&rng, 32u));
                        int32_t tw = (int32_t)gl * (int32_t)shadow[ls].base_spec.glyph_adv_lpx;
                        CHECK(gb_layout_set_text_metrics(ctx, shadow[ls].live_id, gl, tw));
                        shadow[ls].has_text_mut = true;
                        shadow[ls].mut_glyphs = gl;
                        shadow[ls].mut_text_w = tw;
                    } else {
                        int32_t nw = (int32_t)(12u + rng_u32(&rng, 140u));
                        CHECK(gb_layout_set_pref_width_lpx(ctx, shadow[ls].live_id, nw, true));
                        shadow[ls].has_pref_w_mut = true;
                        shadow[ls].mut_pref_w = nw;
                        shadow[ls].mut_adj_var = true;
                    }
                }
            } else if (op == 4u) {
                uint32_t min_s = use_tribar ? 4u : 1u;
                uint32_t cands[FUZZ_MAX_SLOTS], nc = 0u;
                for (uint32_t s = min_s; s < next_sh; ++s) {
                    if (shadow[s].alive) {
                        cands[nc++] = s;
                    }
                }
                if (nc > 0u) {
                    uint32_t ts = cands[rng_u32(&rng, nc)];
                    bool nv = (rng_u32(&rng, 4u) != 0u);
                    CHECK(gb_layout_set_visible(ctx, shadow[ts].live_id, nv));
                    shadow[ts].has_vis_mut = true;
                    shadow[ts].mut_vis = nv;
                }
            } else {
                if (stale_cnt > 0u) {
                    gb_layout_node_id dead = stale_ring[rng_u32(&rng, stale_cnt)];
                    CHECK(!gb_layout_is_node_alive(ctx, dead));
                    CHECK(!gb_layout_set_pref_width_lpx(ctx, dead, 777, false));
                }
                root_w = 180 + (int32_t)rng_u32(&rng, 1800u);
                scale = scales[rng_u32(&rng, 8u)];
            }

            CHECK(gb_layout_solve_incremental(ctx, root_w, root_h, scale));
            verify_fuzz_frame(ctx, shadow, next_sh, root_w, root_h, scale);
        }

        struct gb_layout_ctx *ref = gb_layout_create(192u);
        gb_layout_node_id ref_ids[FUZZ_MAX_SLOTS];
        memset(ref_ids, 0xFF, sizeof(ref_ids));
        build_fuzz_ref(ref, shadow, 0u, GB_LAYOUT_NO_NODE, ref_ids);
        if (stateless) {
            CHECK(gb_layout_solve_cold(ref, root_w, root_h, scale));
        } else {
            for (uint32_t s = 0u; s < next_sh; ++s) {
                if (shadow[s].alive) {
                    gb_layout_reset_firewall_state(ctx, shadow[s].live_id);
                    gb_layout_reset_firewall_state(ref, ref_ids[s]);
                }
            }
            CHECK(gb_layout_solve_cold(ctx, root_w, root_h, scale));
            CHECK(gb_layout_solve_cold(ref, root_w, root_h, scale));
        }

        for (uint32_t s = 0u; s < next_sh; ++s) {
            if (!shadow[s].alive) {
                continue;
            }
            struct gb_layout_node_out ol = {0}, orf = {0};
            CHECK(gb_layout_query_node(ctx, shadow[s].live_id, &ol));
            CHECK(gb_layout_query_node(ref, ref_ids[s], &orf));
            CHECK(ol.visible == orf.visible);
            if (ol.visible) {
                CHECK(ol.phys.x0 == orf.phys.x0 && ol.phys.y0 == orf.phys.y0 &&
                      ol.phys.x1 == orf.phys.x1 && ol.phys.y1 == orf.phys.y1 &&
                      ol.clip.x0 == orf.clip.x0 && ol.clip.y0 == orf.clip.y0 &&
                      ol.clip.x1 == orf.clip.x1 && ol.clip.y1 == orf.clip.y1 &&
                      ol.active_variant == orf.active_variant);
            }
        }
        gb_layout_destroy(ref);
        gb_layout_destroy(ctx);
    }
}

/* ========================================================================== *
 * Regression Tests for All 6 Fixed Upstream Bugs                             *
 * ========================================================================== */

static void test_bugfix_1_reorder_no_ops_corruption(void)
{
    struct gb_layout_ctx *ctx = gb_layout_create(128u);
    struct gb_layout_node_spec rs = {
        .kind = GB_LAYOUT_KIND_CONTAINER, .axis = GB_LAYOUT_AXIS_ROW, .visible = true, .gap = 4};
    gb_layout_node_id root = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &rs);
    gb_layout_node_id c[70];
    for (int i = 0; i < 70; ++i) {
        struct gb_layout_node_spec bs = spec_box(10, 10, 10, 20, 0.0f, 0.0f, 50);
        c[i] = gb_layout_add_node(ctx, root, &bs);
    }
    CHECK(gb_layout_solve_cold(ctx, 1200, 30, 120));

    /* Fail reorder_children with duplicate in >64 children AFTER solve_cold! */
    gb_layout_node_id bad_perm[70];
    memcpy(bad_perm, c, sizeof(bad_perm));
    bad_perm[69] = c[0];
    CHECK(!gb_layout_reorder_children(ctx, root, bad_perm, 70u));

    /* Fail reorder_children with invalid handle in small list */
    gb_layout_node_id bad_small[70];
    memcpy(bad_small, c, sizeof(bad_small));
    bad_small[5] = UINT64_C(0xDEADBEEF);
    CHECK(!gb_layout_reorder_children(ctx, root, bad_small, 70u));

    /* Incremental solve after failed reorders must stay completely uncorrupted! */
    CHECK(gb_layout_set_pref_width_lpx(ctx, c[0], 20, false));
    CHECK(gb_layout_solve_incremental(ctx, 1200, 30, 120));
    struct gb_layout_node_out o0 = {0}, o1 = {0}, o69 = {0};
    CHECK(gb_layout_query_node(ctx, c[0], &o0));
    CHECK(gb_layout_query_node(ctx, c[1], &o1));
    CHECK(gb_layout_query_node(ctx, c[69], &o69));
    CHECK(o0.phys.x0 == 0 && o0.phys.x1 == 20);
    CHECK(o1.phys.x0 == 24 && o1.phys.x1 == 34);
    CHECK(o69.phys.x0 == 20 + 69 * 14 - 10);
    gb_layout_destroy(ctx);
}

static void test_bugfix_2_incremental_root_visible(void)
{
    struct gb_layout_ctx *ctx = gb_layout_create(16u);
    struct gb_layout_node_spec rs = {
        .kind = GB_LAYOUT_KIND_CONTAINER, .axis = GB_LAYOUT_AXIS_ROW, .visible = true};
    gb_layout_node_id root = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &rs);
    struct gb_layout_node_spec bs = spec_box(60, 60, 60, 24, 0.0f, 0.0f, 50);
    gb_layout_node_id child = gb_layout_add_node(ctx, root, &bs);
    CHECK(gb_layout_solve_cold(ctx, 200, 32, 120));
    struct gb_layout_node_out ro = {0}, co = {0};
    CHECK(gb_layout_query_node(ctx, root, &ro) && ro.visible);
    CHECK(gb_layout_query_node(ctx, child, &co) && co.visible);

    /* Hide root at identical (W, H, scale) */
    CHECK(gb_layout_set_visible(ctx, root, false));
    CHECK(gb_layout_solve_incremental(ctx, 200, 32, 120));
    CHECK(gb_layout_query_node(ctx, root, &ro) && !ro.visible);
    CHECK(gb_layout_query_node(ctx, child, &co) && !co.visible);
    struct gb_layout_damage_rect dmg[8];
    CHECK(gb_layout_read_damage_rects(ctx, dmg, 8u) > 0u);

    /* Restore root at identical (W, H, scale) */
    CHECK(gb_layout_set_visible(ctx, root, true));
    CHECK(gb_layout_solve_incremental(ctx, 200, 32, 120));
    CHECK(gb_layout_query_node(ctx, root, &ro) && ro.visible && ro.phys.x1 == 200);
    CHECK(gb_layout_query_node(ctx, child, &co) && co.visible && co.phys.x1 == 60);
    CHECK(gb_layout_read_damage_rects(ctx, dmg, 8u) > 0u);
    gb_layout_destroy(ctx);
}

static void test_bugfix_3_iterative_hfw_depth_2000_and_nested_triband(void)
{
    /* Depth-2,000 alternating COL -> ROW chain with wrapped text leaf at bottom */
    struct gb_layout_ctx *ctx = gb_layout_create(2050u);
    CHECK(ctx != nullptr);
    gb_layout_node_id cur = GB_LAYOUT_NO_NODE;
    for (int d = 0; d < 2000; ++d) {
        struct gb_layout_node_spec cs = {
            .kind = GB_LAYOUT_KIND_CONTAINER,
            .axis = (d % 2 == 0) ? GB_LAYOUT_AXIS_COL : GB_LAYOUT_AXIS_ROW,
            .align_cross = (d % 2 == 0) ? GB_LAYOUT_ALIGN_STRETCH : GB_LAYOUT_ALIGN_START,
            .visible = true,
            .grow_weight = 1.0f,
            .shrink_weight = 1.0f,
        };
        cur = gb_layout_add_node(ctx, cur, &cs);
        CHECK(cur != GB_LAYOUT_NO_NODE);
    }
    /* 40 glyphs * 10px = 400px -> inside W=100 wraps to 4 lines * 16px = 64px! */
    struct gb_layout_node_spec body = {
        .kind = GB_LAYOUT_KIND_LEAF_TEXT,
        .visible = true,
        .grow_weight = 1.0f,
        .shrink_weight = 1.0f,
        .text_glyphs = 40u,
        .glyph_adv_lpx = 10u,
        .line_h_lpx = 16u,
        .text_wrap = true,
    };
    gb_layout_node_id bid = gb_layout_add_node(ctx, cur, &body);
    CHECK(bid != GB_LAYOUT_NO_NODE);

    struct gb_layout_intrinsic_size isz = {0};
    CHECK(gb_layout_query_intrinsic_size(ctx, gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &body),
                                         100, &isz) == false);
    CHECK(gb_layout_solve_cold(ctx, 100, 200, 120));
    struct gb_layout_node_out bo = {0};
    CHECK(gb_layout_query_node(ctx, bid, &bo));
    CHECK((bo.phys.y1 - bo.phys.y0) == 64);

    /* Change width to 200 -> 2 lines * 16px = 32px */
    CHECK(gb_layout_solve_incremental(ctx, 200, 200, 120));
    CHECK(gb_layout_query_node(ctx, bid, &bo));
    CHECK((bo.phys.y1 - bo.phys.y0) == 32);
    gb_layout_destroy(ctx);

    /* Nested BAR_TRIBAND inside BAR_TRIBAND (depth 60, zero recursion!) */
    struct gb_layout_ctx *tb = gb_layout_create(128u);
    gb_layout_node_id tp = GB_LAYOUT_NO_NODE;
    for (int d = 0; d < 60; ++d) {
        struct gb_layout_node_spec ts = spec_tribar(true, GB_LAYOUT_DIR_LTR, 0);
        ts.band = (d > 0) ? GB_LAYOUT_BAND_CENTER : GB_LAYOUT_BAND_NONE;
        tp = gb_layout_add_node(tb, tp, &ts);
        CHECK(tp != GB_LAYOUT_NO_NODE);
    }
    struct gb_layout_node_spec leaf = spec_box(40, 40, 40, 20, 0.0f, 0.0f, 50);
    leaf.band = GB_LAYOUT_BAND_CENTER;
    gb_layout_node_id lid = gb_layout_add_node(tb, tp, &leaf);
    CHECK(gb_layout_solve_cold(tb, 400, 30, 120));
    struct gb_layout_node_out lo = {0};
    CHECK(gb_layout_query_node(tb, lid, &lo));
    CHECK(lo.visible && lo.phys.x0 == 180 && lo.phys.x1 == 220);
    gb_layout_destroy(tb);
}

static void test_bugfix_4_fast_general_consistency_and_reset_epoch(void)
{
    /* 4a: set_pref_width_lpx widens spec_max_w cleanly across subsequent solve_cold */
    {
        struct gb_layout_ctx *ctx = gb_layout_create(16u);
        struct gb_layout_node_spec rs = {
            .kind = GB_LAYOUT_KIND_CONTAINER, .axis = GB_LAYOUT_AXIS_ROW, .visible = true};
        gb_layout_node_id root = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &rs);
        struct gb_layout_node_spec cs = {.kind = GB_LAYOUT_KIND_CONTAINER,
                                         .axis = GB_LAYOUT_AXIS_ROW,
                                         .visible = true,
                                         .pref_w = 50,
                                         .max_w = 60,
                                         .pref_h = 20,
                                         .max_h = 20};
        gb_layout_node_id cid = gb_layout_add_node(ctx, root, &cs);
        CHECK(gb_layout_solve_cold(ctx, 300, 30, 120));
        CHECK(gb_layout_set_pref_width_lpx(ctx, cid, 120, false));
        CHECK(gb_layout_solve_incremental(ctx, 300, 30, 120));
        struct gb_layout_node_out o_inc = {0}, o_cold = {0};
        CHECK(gb_layout_query_node(ctx, cid, &o_inc));
        CHECK((o_inc.phys.x1 - o_inc.phys.x0) == 120);
        CHECK(gb_layout_solve_cold(ctx, 300, 30, 120));
        CHECK(gb_layout_query_node(ctx, cid, &o_cold));
        CHECK((o_cold.phys.x1 - o_cold.phys.x0) == 120);
        gb_layout_destroy(ctx);
    }

    /* 4b: GB_LAYOUT_FW_HYSTERESIS with hyst_lpx = 300 (>= 255) holds deadband */
    {
        struct gb_layout_ctx *ctx = gb_layout_create(16u);
        struct gb_layout_node_spec rs = {
            .kind = GB_LAYOUT_KIND_CONTAINER, .axis = GB_LAYOUT_AXIS_ROW, .visible = true};
        gb_layout_node_id root = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &rs);
        struct gb_layout_node_spec hc = {.kind = GB_LAYOUT_KIND_CONTAINER,
                                         .axis = GB_LAYOUT_AXIS_ROW,
                                         .firewall = GB_LAYOUT_FW_HYSTERESIS,
                                         .hysteresis_lpx = 300,
                                         .visible = true};
        gb_layout_node_id cid = gb_layout_add_node(ctx, root, &hc);
        struct gb_layout_node_spec ls = spec_box(10, 400, 500, 20, 0.0f, 0.0f, 50);
        gb_layout_node_id lid = gb_layout_add_node(ctx, cid, &ls);
        CHECK(gb_layout_solve_cold(ctx, 800, 30, 120));

        /* Drop 400 -> 120 (delta=280 < 300 deadband): MUST hold 400! */
        CHECK(gb_layout_set_pref_width_lpx(ctx, lid, 120, false));
        CHECK(gb_layout_solve_incremental(ctx, 800, 30, 120));
        struct gb_layout_node_out co = {0};
        CHECK(gb_layout_query_node(ctx, cid, &co));
        CHECK((co.phys.x1 - co.phys.x0) == 400);

        /* Drop 400 -> 80 (delta=320 > 300 deadband): MUST snap down to 80! */
        CHECK(gb_layout_set_pref_width_lpx(ctx, lid, 80, false));
        CHECK(gb_layout_solve_incremental(ctx, 800, 30, 120));
        CHECK(gb_layout_query_node(ctx, cid, &co));
        CHECK((co.phys.x1 - co.phys.x0) == 80);
        gb_layout_destroy(ctx);
    }

    /* 4c: Padding squeeze guard precedence `(pl + pr) * 2` */
    {
        struct gb_layout_ctx *ctx = gb_layout_create(16u);
        struct gb_layout_node_spec rs = {.kind = GB_LAYOUT_KIND_CONTAINER,
                                         .axis = GB_LAYOUT_AXIS_ROW,
                                         .visible = true,
                                         .pad_l = 40,
                                         .pad_r = 5};
        gb_layout_node_id root = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &rs);
        struct gb_layout_node_spec ls = spec_box(40, 40, 40, 20, 0.0f, 1.0f, 50);
        gb_layout_node_id lid = gb_layout_add_node(ctx, root, &ls);
        /* min_w = 40 + 45 = 85; at box_w = 70 (< (40+5)*2 = 90), pl squeezes proportionally! */
        CHECK(gb_layout_solve_cold(ctx, 70, 30, 120));
        struct gb_layout_node_out lo = {0};
        CHECK(gb_layout_query_node(ctx, lid, &lo));
        CHECK(lo.phys.x0 < 40 && lo.phys.x0 > 0);
        gb_layout_destroy(ctx);
    }

    /* 4d: Exact int64 Euclidean negative-coord snap */
    CHECK(gb_layout_ref_snap_sp120(-120, 120) == -1);
    CHECK(gb_layout_ref_snap_sp120(-60, 120) == 0);
    CHECK(gb_layout_ref_snap_sp120(-61, 120) == -1);
    CHECK(gb_layout_ref_snap_sp120(-24000000, 150) == -250000);
    CHECK(gb_layout_ref_snap_f64(-120, 1.5) == -1);
    CHECK(gb_layout_ref_snap_f64(-120, 1.5) == gb_layout_ref_snap_sp120(-120, 180));
    CHECK(gb_layout_ref_snap_f64(-121, 1.5) == -2);

    /* 4e: reset() rejects pre-reset handles AND preserves identity_dfs == true! */
    {
        struct gb_layout_ctx *ctx = gb_layout_create(32u);
        struct gb_layout_node_spec rs = {
            .kind = GB_LAYOUT_KIND_CONTAINER, .axis = GB_LAYOUT_AXIS_ROW, .visible = true};
        gb_layout_node_id r1 = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &rs);
        struct gb_layout_node_spec bs = spec_box(20, 20, 20, 20, 0.0f, 0.0f, 50);
        gb_layout_node_id c1 = gb_layout_add_node(ctx, r1, &bs);
        CHECK(gb_layout_solve_cold(ctx, 100, 20, 120));
        CHECK(gb_layout_is_identity_dfs(ctx));

        gb_layout_reset(ctx);
        gb_layout_node_id r2 = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &rs);
        gb_layout_node_id c2 = gb_layout_add_node(ctx, r2, &bs);
        CHECK(r2 != r1 && c2 != c1);
        CHECK(!gb_layout_is_node_alive(ctx, r1) && !gb_layout_is_node_alive(ctx, c1));
        CHECK(!gb_layout_set_pref_width_lpx(ctx, c1, 99, false));
        CHECK(gb_layout_solve_cold(ctx, 100, 20, 120));
        CHECK(gb_layout_is_identity_dfs(ctx));
        gb_layout_node_id batch_ids[2] = {r2, c2};
        struct gb_layout_node_out batch_out[2] = {0};
        gb_layout_query_nodes_batch(ctx, batch_ids, batch_out, 2u);
        CHECK(batch_out[1].visible && batch_out[1].phys.x1 == 20);
        gb_layout_destroy(ctx);
    }
}

static void test_bugfix_5_and_6_ancestor_clips_and_input_regions(void)
{
    /* Clipping container with oversized child + nested clipping grandchild */
    struct gb_layout_ctx *ctx = gb_layout_create(32u);
    struct gb_layout_node_spec rs = {
        .kind = GB_LAYOUT_KIND_CONTAINER, .axis = GB_LAYOUT_AXIS_ROW, .visible = true, .gap = 10};
    gb_layout_node_id root = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &rs);
    struct gb_layout_node_spec lead = spec_box(40, 40, 40, 50, 0.0f, 0.0f, 50);
    gb_layout_node_id lead_id = gb_layout_add_node(ctx, root, &lead);

    struct gb_layout_node_spec sc = {.kind = GB_LAYOUT_KIND_CONTAINER,
                                     .axis = GB_LAYOUT_AXIS_SCROLL,
                                     .visible = true,
                                     .min_w = 100,
                                     .pref_w = 100,
                                     .max_w = 100,
                                     .min_h = 50,
                                     .pref_h = 50,
                                     .max_h = 50,
                                     .css_flags = GB_LAYOUT_CSS_SCROLL_X | GB_LAYOUT_CSS_CLIP};
    gb_layout_node_id scroll_id = gb_layout_add_node(ctx, root, &sc);
    struct gb_layout_node_spec wide_btn = spec_box(200, 200, 200, 40, 0.0f, 0.0f, 50);
    wide_btn.interactive = true;
    wide_btn.opaque = true;
    gb_layout_node_id btn_id = gb_layout_add_node(ctx, scroll_id, &wide_btn);

    CHECK(gb_layout_solve_cold(ctx, 400, 60, 120));
    struct gb_layout_node_out so = {0}, bo = {0};
    CHECK(gb_layout_query_node(ctx, scroll_id, &so));
    CHECK(gb_layout_query_node(ctx, btn_id, &bo));
    /* Scroll viewport is [50..150]; button phys is [50..250], clip MUST be [50..150]! */
    CHECK(so.phys.x0 == 50 && so.phys.x1 == 150);
    CHECK(bo.phys.x0 == 50 && bo.phys.x1 == 250);
    CHECK(bo.clip.x0 == 50 && bo.clip.x1 == 150);

    /* Input region MUST honor interactive_bits AND clip to scroll viewport [50..150]! */
    struct gb_layout_logical_rect irec[8] = {0};
    size_t ni = gb_layout_extract_input_region_lpx(ctx, irec, 8u);
    CHECK(ni == 1u && irec[0].x == 50 && irec[0].w == 100);
    struct gb_layout_log_box isp[8] = {0};
    CHECK(gb_layout_extract_input_region_sp120(ctx, isp, 8u) == 1u);
    CHECK(isp[0].u0 == 50 * 120 && isp[0].u1 == 150 * 120);

    /* Rigidly shift scroll container right by +20 via lead_id -> clip MUST shift to [70..170]! */
    CHECK(gb_layout_set_pref_width_lpx(ctx, lead_id, 60, false));
    CHECK(gb_layout_solve_incremental(ctx, 400, 60, 120));
    CHECK(gb_layout_query_node(ctx, btn_id, &bo));
    CHECK(bo.phys.x0 == 70 && bo.phys.x1 == 270);
    CHECK(bo.clip.x0 == 70 && bo.clip.x1 == 170);

    /* Scale-only re-snap to 1.5x (180/120): clip MUST remain [105..255]! */
    CHECK(gb_layout_solve_incremental(ctx, 400, 60, 180));
    CHECK(gb_layout_query_node(ctx, btn_id, &bo));
    CHECK(bo.clip.x0 == 105 && bo.clip.x1 == 255);
    gb_layout_destroy(ctx);

    /* Tri-band empty-gap click-through: both with interactive pills AND with num_interactive==0 */
    struct gb_layout_ctx *tb = gb_layout_create(32u);
    struct gb_layout_node_spec rtb = spec_tribar(true, GB_LAYOUT_DIR_LTR, 8);
    gb_layout_node_id troot = gb_layout_add_node(tb, GB_LAYOUT_NO_NODE, &rtb);
    struct gb_layout_node_spec b0 = spec_band(GB_LAYOUT_BAND_START, true, GB_LAYOUT_DIR_LTR, 0);
    struct gb_layout_node_spec b1 = spec_band(GB_LAYOUT_BAND_CENTER, true, GB_LAYOUT_DIR_LTR, 0);
    struct gb_layout_node_spec b2 = spec_band(GB_LAYOUT_BAND_END, true, GB_LAYOUT_DIR_LTR, 0);
    gb_layout_node_id nb0 = gb_layout_add_node(tb, troot, &b0);
    gb_layout_node_id nb1 = gb_layout_add_node(tb, troot, &b1);
    gb_layout_node_id nb2 = gb_layout_add_node(tb, troot, &b2);
    struct gb_layout_node_spec p = spec_box(60, 60, 60, 24, 0.0f, 0.0f, 50);
    gb_layout_add_node(tb, nb0, &p);
    gb_layout_node_id pc = gb_layout_add_node(tb, nb1, &p);
    gb_layout_add_node(tb, nb2, &p);
    CHECK(gb_layout_solve_cold(tb, 1000, 32, 120));
    /* num_interactive == 0 -> falls back to 3 band rects (excludes empty gaps!) */
    struct gb_layout_logical_rect tr[8] = {0};
    CHECK(gb_layout_extract_input_region_lpx(tb, tr, 8u) == 3u);
    CHECK(tr[0].x == 0 && tr[0].w == 60);
    CHECK(tr[1].x == 470 && tr[1].w == 60);
    CHECK(tr[2].x == 940 && tr[2].w == 60);
    /* Mark only center pill interactive -> emits ONLY center pill [470..530]! */
    CHECK(gb_layout_set_flags(tb, pc, true, true, false));
    CHECK(gb_layout_solve_incremental(tb, 1000, 32, 120));
    CHECK(gb_layout_extract_input_region_lpx(tb, tr, 8u) == 1u);
    CHECK(tr[0].x == 470 && tr[0].w == 60);
    gb_layout_destroy(tb);
}

/* ========================================================================== *
 * CSS Extensions, Gaybar Hooks & Multi-Tier SIMD Bit-Exact Parity            *
 * ========================================================================== */

typedef struct {
    int32_t pref_w_lpx;
    int32_t baseline_lpx;
    uint64_t seen_user_data;
    int calls;
} RichMeasCtx;

static void rich_measure_cb(void *u, gb_layout_node_id id, uint64_t user_data, int32_t avail_w_sp,
                            int32_t avail_h_sp, struct gb_layout_measure_out *out)
{
    (void)id;
    (void)avail_h_sp;
    RichMeasCtx *mc = (RichMeasCtx *)u;
    mc->calls++;
    mc->seen_user_data = user_data;
    int32_t pw = mc->pref_w_lpx * 120;
    int32_t lines = (avail_w_sp > 0 && pw > avail_w_sp) ? ((pw + avail_w_sp - 1) / avail_w_sp) : 1;
    out->min_w_sp = 20 * 120;
    out->pref_w_sp = pw;
    out->min_h_sp = 16 * 120;
    out->pref_h_sp = lines * 16 * 120;
    out->baseline_sp = mc->baseline_lpx * 120;
}

static void test_css_extensions(void)
{
    /* 1. Negative margins, align_self, SPACE_AROUND & SPACE_EVENLY */
    {
        struct gb_layout_ctx *ctx = gb_layout_create(32u);
        struct gb_layout_node_spec rs = {.kind = GB_LAYOUT_KIND_CONTAINER,
                                         .axis = GB_LAYOUT_AXIS_ROW,
                                         .align_cross = GB_LAYOUT_ALIGN_START,
                                         .justify_main = GB_LAYOUT_JUSTIFY_SPACE_EVENLY,
                                         .visible = true};
        gb_layout_node_id root = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &rs);
        struct gb_layout_node_spec a = spec_box(40, 40, 40, 20, 0.0f, 0.0f, 50);
        a.has_align_self = true;
        a.align_self = GB_LAYOUT_ALIGN_END;
        struct gb_layout_node_spec b = spec_box(40, 40, 40, 20, 0.0f, 0.0f, 50);
        b.has_align_self = true;
        b.align_self = GB_LAYOUT_ALIGN_CENTER;
        gb_layout_node_id ia = gb_layout_add_node(ctx, root, &a);
        gb_layout_node_id ib = gb_layout_add_node(ctx, root, &b);
        /* W = 140, two 40px boxes => free_slack = 60 => 3 slots of 20 => x=20 and x=80! */
        CHECK(gb_layout_solve_cold(ctx, 140, 60, 120));
        struct gb_layout_node_out oa = {0}, ob = {0};
        CHECK(gb_layout_query_node(ctx, ia, &oa));
        CHECK(gb_layout_query_node(ctx, ib, &ob));
        CHECK(oa.phys.x0 == 20 && oa.phys.x1 == 60 && oa.phys.y0 == 40 && oa.phys.y1 == 60);
        CHECK(ob.phys.x0 == 80 && ob.phys.x1 == 120 && ob.phys.y0 == 20 && ob.phys.y1 == 40);
        gb_layout_destroy(ctx);
    }

    /* Negative margin overlap + SPACE_AROUND */
    {
        struct gb_layout_ctx *ctx = gb_layout_create(32u);
        struct gb_layout_node_spec rs = {.kind = GB_LAYOUT_KIND_CONTAINER,
                                         .axis = GB_LAYOUT_AXIS_ROW,
                                         .justify_main = GB_LAYOUT_JUSTIFY_START,
                                         .visible = true};
        gb_layout_node_id root = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &rs);
        struct gb_layout_node_spec a = spec_box(50, 50, 50, 20, 0.0f, 0.0f, 50);
        struct gb_layout_node_spec b = spec_box(50, 50, 50, 20, 0.0f, 0.0f, 50);
        b.margin_l = -10;
        gb_layout_node_id ia = gb_layout_add_node(ctx, root, &a);
        gb_layout_node_id ib = gb_layout_add_node(ctx, root, &b);
        CHECK(gb_layout_solve_cold(ctx, 200, 40, 120));
        struct gb_layout_node_out oa = {0}, ob = {0};
        CHECK(gb_layout_query_node(ctx, ia, &oa));
        CHECK(gb_layout_query_node(ctx, ib, &ob));
        CHECK(oa.phys.x0 == 0 && oa.phys.x1 == 50);
        CHECK(ob.phys.x0 == 40 && ob.phys.x1 == 90);
        gb_layout_destroy(ctx);
    }

    /* 2. Separate row_gap & col_gap in GRID */
    {
        struct gb_layout_ctx *ctx = gb_layout_create(32u);
        struct gb_layout_node_spec gr = {.kind = GB_LAYOUT_KIND_CONTAINER,
                                         .axis = GB_LAYOUT_AXIS_GRID,
                                         .grid_cols = 2u,
                                         .visible = true,
                                         .css_flags = GB_LAYOUT_CSS_SEPARATE_GAPS,
                                         .col_gap = 20,
                                         .row_gap = 6};
        gb_layout_node_id root = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &gr);
        gb_layout_node_id cells[4];
        for (int i = 0; i < 4; ++i) {
            struct gb_layout_node_spec cs = spec_box(40, 40, 40, 10, 0.0f, 0.0f, 50);
            cells[i] = gb_layout_add_node(ctx, root, &cs);
        }
        CHECK(gb_layout_solve_cold(ctx, 100, 50, 120));
        struct gb_layout_node_out o0 = {0}, o1 = {0}, o2 = {0};
        CHECK(gb_layout_query_node(ctx, cells[0], &o0));
        CHECK(gb_layout_query_node(ctx, cells[1], &o1));
        CHECK(gb_layout_query_node(ctx, cells[2], &o2));
        CHECK(o0.phys.x1 == 40 && o1.phys.x0 == 60); /* col_gap = 20 */
        CHECK(o0.phys.y1 == 10 && o2.phys.y0 == 16); /* row_gap = 6 */
        gb_layout_destroy(ctx);
    }

    /* 3. GB_LAYOUT_AXIS_SCROLL vertical scrolling, scroll_max_y_sp & clamping */
    {
        struct gb_layout_ctx *ctx = gb_layout_create(32u);
        struct gb_layout_node_spec sc = {.kind = GB_LAYOUT_KIND_CONTAINER,
                                         .axis = GB_LAYOUT_AXIS_SCROLL,
                                         .visible = true,
                                         .gap = 5,
                                         .css_flags = GB_LAYOUT_CSS_SCROLL_Y};
        gb_layout_node_id root = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &sc);
        gb_layout_node_id items[5];
        for (int i = 0; i < 5; ++i) {
            struct gb_layout_node_spec it = spec_box(80, 80, 80, 30, 0.0f, 1.0f, 50);
            items[i] = gb_layout_add_node(ctx, root, &it);
        }
        /* Total content_h = 5*30 + 4*5 = 170; viewport = 80 => scroll_max_y = 90 lpx */
        CHECK(gb_layout_solve_cold(ctx, 100, 80, 120));
        struct gb_layout_scroll_state ss = {0};
        CHECK(gb_layout_query_scroll(ctx, root, &ss));
        CHECK(ss.scroll_max_y_sp == 90 * 120 && ss.scroll_max_x_sp == 0);
        struct gb_layout_node_out o0 = {0}, o4 = {0};
        CHECK(gb_layout_query_node(ctx, items[0], &o0));
        CHECK(gb_layout_query_node(ctx, items[4], &o4));
        CHECK(o0.phys.y0 == 0 && o0.phys.y1 == 30);
        CHECK(o4.phys.y0 == 140 && o4.phys.y1 == 170);
        CHECK(o4.clip.y0 == 80 && o4.clip.y1 == 80); /* Clipped outside viewport! */

        /* Scroll down 200 lpx -> clamped to 90 lpx -> item 4 now at [50..80]! */
        CHECK(gb_layout_set_scroll_sp120(ctx, root, 0, 200 * 120));
        CHECK(gb_layout_solve_incremental(ctx, 100, 80, 120));
        CHECK(gb_layout_query_node(ctx, items[4], &o4));
        CHECK(o4.phys.y0 == 50 && o4.phys.y1 == 80 && o4.clip.y0 == 50 && o4.clip.y1 == 80);
        gb_layout_destroy(ctx);
    }

    /* 4. GB_LAYOUT_CSS_WRAP on BOTH ROW (with align_content) and COL */
    {
        struct gb_layout_ctx *ctx = gb_layout_create(32u);
        struct gb_layout_node_spec wr = {.kind = GB_LAYOUT_KIND_CONTAINER,
                                         .axis = GB_LAYOUT_AXIS_ROW,
                                         .visible = true,
                                         .css_flags =
                                             GB_LAYOUT_CSS_WRAP | GB_LAYOUT_CSS_SEPARATE_GAPS,
                                         .col_gap = 10,
                                         .row_gap = 4,
                                         .align_content = GB_LAYOUT_JUSTIFY_CENTER};
        gb_layout_node_id root = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &wr);
        gb_layout_node_id ch[4];
        for (int i = 0; i < 4; ++i) {
            struct gb_layout_node_spec cs = spec_box(40, 40, 40, 20, 0.0f, 0.0f, 50);
            ch[i] = gb_layout_add_node(ctx, root, &cs);
        }
        /* W=100: 2 items/row (40+10+40=90<=100), 2 rows (20+4+20=44), H=84 -> centered at y=20! */
        CHECK(gb_layout_solve_cold(ctx, 100, 84, 120));
        struct gb_layout_node_out o0 = {0}, o2 = {0};
        CHECK(gb_layout_query_node(ctx, ch[0], &o0));
        CHECK(gb_layout_query_node(ctx, ch[2], &o2));
        CHECK(o0.phys.y0 == 20 && o2.phys.y0 == 44 && o2.phys.x0 == 0);
        gb_layout_destroy(ctx);

        struct gb_layout_ctx *cctx = gb_layout_create(32u);
        struct gb_layout_node_spec wc = {.kind = GB_LAYOUT_KIND_CONTAINER,
                                         .axis = GB_LAYOUT_AXIS_COL,
                                         .visible = true,
                                         .css_flags =
                                             GB_LAYOUT_CSS_WRAP | GB_LAYOUT_CSS_SEPARATE_GAPS,
                                         .col_gap = 8,
                                         .row_gap = 5};
        gb_layout_node_id croot = gb_layout_add_node(cctx, GB_LAYOUT_NO_NODE, &wc);
        gb_layout_node_id cch[3];
        for (int i = 0; i < 3; ++i) {
            struct gb_layout_node_spec cs = spec_box(30, 30, 30, 20, 0.0f, 0.0f, 50);
            cch[i] = gb_layout_add_node(cctx, croot, &cs);
        }
        /* H=50: 2 items in col 0 (20+5+20=45<=50), 3rd wraps to col 1 at x=30+8=38, y=0! */
        CHECK(gb_layout_solve_cold(cctx, 100, 50, 120));
        struct gb_layout_node_out co2 = {0};
        CHECK(gb_layout_query_node(cctx, cch[2], &co2));
        CHECK(co2.phys.x0 == 38 && co2.phys.y0 == 0);
        gb_layout_destroy(cctx);
    }

    /* 5. GB_LAYOUT_ELIDE_LAST_FIRST tie-break (idx DESC vs standard idx ASC) */
    {
        struct gb_layout_ctx *c_asc = gb_layout_create(16u);
        struct gb_layout_ctx *c_desc = gb_layout_create(16u);
        struct gb_layout_node_spec ra = {
            .kind = GB_LAYOUT_KIND_CONTAINER, .axis = GB_LAYOUT_AXIS_ROW, .visible = true};
        struct gb_layout_node_spec rd = ra;
        rd.css_flags = GB_LAYOUT_ELIDE_LAST_FIRST;
        gb_layout_node_id id_ra = gb_layout_add_node(c_asc, GB_LAYOUT_NO_NODE, &ra);
        gb_layout_node_id id_rd = gb_layout_add_node(c_desc, GB_LAYOUT_NO_NODE, &rd);
        gb_layout_node_id ia[3], id[3];
        for (int i = 0; i < 3; ++i) {
            struct gb_layout_node_spec sp = {
                .kind = GB_LAYOUT_KIND_LEAF_BOX,
                .visible = true,
                .pref_w = 100,
                .max_w = 100,
                .pref_h = 20,
                .max_h = 20,
                .priority = 50, /* Identical priority! */
                .variant_count = 2,
                .variants = {{100, 20, true}, {0, 20, false}},
            };
            ia[i] = gb_layout_add_node(c_asc, id_ra, &sp);
            id[i] = gb_layout_add_node(c_desc, id_rd, &sp);
        }
        CHECK(gb_layout_solve_cold(c_asc, 200, 20, 120));
        CHECK(gb_layout_solve_cold(c_desc, 200, 20, 120));
        struct gb_layout_node_out oa0 = {0}, oa2 = {0}, od0 = {0}, od2 = {0};
        CHECK(gb_layout_query_node(c_asc, ia[0], &oa0));
        CHECK(gb_layout_query_node(c_asc, ia[2], &oa2));
        CHECK(gb_layout_query_node(c_desc, id[0], &od0));
        CHECK(gb_layout_query_node(c_desc, id[2], &od2));
        CHECK(!oa0.visible && oa2.visible); /* ASC sheds index 0 first */
        CHECK(od0.visible && !od2.visible); /* ELIDE_LAST_FIRST sheds index 2 first! */
        gb_layout_destroy(c_asc);
        gb_layout_destroy(c_desc);
    }
}

static void test_gaybar_hooks_f64_and_budget(void)
{
    /* Rich measure_fn on LEAF_BOX + user_data + invalidate_measure + intrinsic_size + mutators */
    struct gb_layout_ctx *ctx = gb_layout_create(32u);
    RichMeasCtx mc = {.pref_w_lpx = 120, .baseline_lpx = 12};
    struct gb_layout_node_spec rs = {.kind = GB_LAYOUT_KIND_CONTAINER,
                                     .axis = GB_LAYOUT_AXIS_ROW,
                                     .align_cross = GB_LAYOUT_ALIGN_BASELINE,
                                     .visible = true,
                                     .gap = 4};
    gb_layout_node_id root = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &rs);
    struct gb_layout_node_spec mbox = {.kind = GB_LAYOUT_KIND_LEAF_BOX,
                                       .visible = true,
                                       .text_wrap = true,
                                       .measure_fn = rich_measure_cb,
                                       .measure_ctx = &mc,
                                       .user_data = UINT64_C(0x123456789ABCDEF0)};
    gb_layout_node_id mid = gb_layout_add_node(ctx, root, &mbox);
    uint64_t got_ud = 0u;
    CHECK(gb_layout_get_user_data(ctx, mid, &got_ud) && got_ud == UINT64_C(0x123456789ABCDEF0));
    CHECK(mc.seen_user_data == UINT64_C(0x123456789ABCDEF0));

    /* Query intrinsic size BEFORE solve_cold (popup pre-sizing!) */
    struct gb_layout_intrinsic_size isz = {0};
    CHECK(gb_layout_query_intrinsic_size(ctx, root, 60, &isz));
    CHECK(isz.pref_w_sp == 120 * 120 && isz.hfw_h_sp == 32 * 120);

    /* Mutate measure_ctx & call invalidate_measure */
    mc.pref_w_lpx = 80;
    CHECK(gb_layout_set_user_data(ctx, mid, UINT64_C(0xCAFEBABE)));
    CHECK(gb_layout_invalidate_measure(ctx, mid));
    CHECK(mc.seen_user_data == UINT64_C(0xCAFEBABE));
    CHECK(gb_layout_solve_cold(ctx, 200, 40, 120));
    struct gb_layout_node_out mo = {0};
    CHECK(gb_layout_query_node(ctx, mid, &mo));
    CHECK((mo.phys.x1 - mo.phys.x0) == 80 && mo.baseline_py == 12);

    /* Additional mutators: set_pref_height_lpx, set_bounds_lpx, set_spacings, set_corner_radius */
    CHECK(gb_layout_set_spacings(ctx, root, 6, 6, 4, 4, 8));
    CHECK(gb_layout_set_pref_height_lpx(ctx, mid, 26));
    CHECK(gb_layout_set_corner_radius(ctx, mid, 5));
    CHECK(gb_layout_set_flags(ctx, mid, true, true, true));
    CHECK(gb_layout_solve_incremental(ctx, 200, 40, 120));
    struct gb_layout_log_box lb = {0};
    CHECK(gb_layout_query_log_box(ctx, mid, &lb));
    CHECK(lb.u0 == 6 * 120 && lb.v0 == 4 * 120 && (lb.v1 - lb.v0) == 26 * 120);
    struct gb_layout_log_box osp[4] = {0};
    CHECK(gb_layout_extract_opaque_region_sp120(ctx, osp, 4u) == 1u);
    CHECK(osp[0].u0 == (6 + 5) * 120 && osp[0].v0 == (4 + 5) * 120);

    /* At width 50 < mc.pref_w_lpx (80), HFW wraps to 32 lpx and clamps to max_h = 22 */
    CHECK(gb_layout_set_bounds_lpx(ctx, mid, 30, 50, 70, 10, 18, 22));
    CHECK(gb_layout_solve_incremental(ctx, 200, 40, 120));
    CHECK(gb_layout_query_node(ctx, mid, &mo));
    CHECK((mo.phys.x1 - mo.phys.x0) == 50 && (mo.phys.y1 - mo.phys.y0) == 22);

    /* Shrink measured text width to 40 <= 50 -> 1 line (16 lpx), clamped up to spec pref_h = 18 */
    mc.pref_w_lpx = 40;
    CHECK(gb_layout_invalidate_measure(ctx, mid));
    CHECK(gb_layout_solve_incremental(ctx, 200, 40, 120));
    CHECK(gb_layout_query_node(ctx, mid, &mo));
    CHECK((mo.phys.x1 - mo.phys.x0) == 50 && (mo.phys.y1 - mo.phys.y0) == 18);

    /* Detach follower frees slot & emits damage */
    int32_t f0 = gb_layout_attach_follower(ctx, mid, 16000u);
    CHECK(f0 == 0);
    CHECK(gb_layout_detach_follower(ctx, f0));
    CHECK(!gb_layout_detach_follower(ctx, f0));
    int32_t f_reuse = gb_layout_attach_follower(ctx, mid, 16000u);
    CHECK(f_reuse == 0);
    CHECK(gb_layout_step_followers_f64(ctx, 4000u, 1.234567));
    gb_layout_destroy(ctx);

    /* Arbitrary binary64 gb_raster_scale override (0 seams across 6 adjacent items!) */
    {
        struct gb_layout_ctx *fctx = gb_layout_create(32u);
        struct gb_layout_node_spec fr = {
            .kind = GB_LAYOUT_KIND_CONTAINER, .axis = GB_LAYOUT_AXIS_ROW, .visible = true};
        gb_layout_node_id froot = gb_layout_add_node(fctx, GB_LAYOUT_NO_NODE, &fr);
        gb_layout_node_id fch[6];
        const int32_t ws[6] = {17, 31, 23, 41, 19, 29};
        for (int i = 0; i < 6; ++i) {
            struct gb_layout_node_spec bs = spec_box(ws[i], ws[i], ws[i], 24, 0.0f, 0.0f, 50);
            fch[i] = gb_layout_add_node(fctx, froot, &bs);
        }
        gb_raster_scale sc = gb_scale_from_factor(1.234567);
        CHECK((sc & gb_scale_tag) != 0u);
        CHECK(gb_layout_solve_cold_scale(fctx, 160, 24, sc));
        struct gb_layout_node_out fro = {0};
        CHECK(gb_layout_query_node(fctx, froot, &fro));
        int32_t ex = fro.phys.x0;
        for (int i = 0; i < 6; ++i) {
            struct gb_layout_node_out co = {0};
            CHECK(gb_layout_query_node(fctx, fch[i], &co));
            CHECK(co.phys.x0 == ex);
            ex = co.phys.x1;
        }
        CHECK(ex == fro.phys.x1);
        /* Also test incremental scale change back to native 150/120 */
        CHECK(gb_layout_solve_incremental_scale(fctx, 160, 24, 150u));
        CHECK(gb_layout_query_node(fctx, froot, &fro) && fro.phys.x1 == 200);
        gb_layout_destroy(fctx);
    }

    /* Budget hook enforcement: too-small budget rejects cleanly without leaking */
    {
        struct gb_layout_alloc_hooks tiny = {.budget_bytes = 256u, .reclaimer = nullptr};
        CHECK(gb_layout_create_with_hooks(64u, &tiny) == nullptr);
        struct gb_layout_alloc_hooks ok_h = {
            .budget_bytes = gb_layout_arena_bytes_required(64u, 0) + 1024u, .reclaimer = nullptr};
        struct gb_layout_ctx *bctx = gb_layout_create_with_hooks(64u, &ok_h);
        CHECK(bctx != nullptr);
        struct gb_layout_memory_stats ms = {0};
        gb_layout_query_memory(bctx, &ms);
        CHECK(ms.tracked_alloc_bytes > 0u && ms.tracked_alloc_bytes <= ok_h.budget_bytes);
        gb_layout_destroy(bctx);
    }
}

static void test_simd_tier_bit_exact_parity(void)
{
    const enum gb_layout_simd_tier tiers[4] = {
        GB_LAYOUT_SIMD_SCALAR,
        GB_LAYOUT_SIMD_AVX2,
        GB_LAYOUT_SIMD_AVX512,
        GB_LAYOUT_SIMD_NEON,
    };

    struct gb_layout_node_out ref_cold[25], ref_inc[25], ref_batch[25];
    struct gb_layout_damage_rect ref_dmg[32];
    size_t ref_dmg_cnt = 0u;
    bool have_ref = false;

    for (size_t ti = 0u; ti < 4u; ++ti) {
        struct gb_layout_ctx *ctx = gb_layout_create(64u);
        CHECK(ctx != nullptr);
        if (!gb_layout_set_simd_tier(ctx, tiers[ti])) {
            gb_layout_destroy(ctx);
            continue;
        }
        CHECK(gb_layout_simd_tier(ctx) == tiers[ti]);

        struct gb_layout_node_spec rs = {.kind = GB_LAYOUT_KIND_CONTAINER,
                                         .axis = GB_LAYOUT_AXIS_ROW,
                                         .visible = true,
                                         .gap = 3};
        gb_layout_node_id ids[25];
        ids[0] = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &rs);
        for (int i = 1; i < 25; ++i) {
            struct gb_layout_node_spec sp;
            if (i % 3 == 0) {
                sp = (struct gb_layout_node_spec){.kind = GB_LAYOUT_KIND_LEAF_TEXT,
                                                  .visible = (i != 7),
                                                  .min_w = 20,
                                                  .pref_w = 56,
                                                  .max_w = 120,
                                                  .min_h = 18,
                                                  .pref_h = 18,
                                                  .max_h = 24,
                                                  .shrink_weight = 1.0f,
                                                  .baseline_lpx = (int16_t)(10 + (i % 5)),
                                                  .text_glyphs = 12u,
                                                  .glyph_adv_lpx = 7u,
                                                  .line_h_lpx = 16u};
            } else {
                sp = spec_box(15, 25 + (i * 3), 200, 22, 0.0f, 1.0f, 50);
                sp.visible = (i != 13);
                sp.baseline_lpx = (i % 2 == 0) ? 14 : 0;
            }
            ids[i] = gb_layout_add_node(ctx, ids[0], &sp);
        }

        CHECK(gb_layout_solve_cold(ctx, 1100, 32, 165));
        struct gb_layout_node_out cold_out[25] = {0};
        gb_layout_query_nodes_batch(ctx, ids, cold_out, 25u);

        /* Trigger horizontal SHIFT_SLICE across 23 trailing siblings! */
        CHECK(gb_layout_set_pref_width_lpx(ctx, ids[1], 77, false));
        CHECK(gb_layout_solve_incremental(ctx, 1100, 32, 165));
        struct gb_layout_node_out inc_out[25] = {0};
        struct gb_layout_node_out batch_out[25] = {0};
        for (int i = 0; i < 25; ++i) {
            CHECK(gb_layout_query_node(ctx, ids[i], &inc_out[i]));
        }
        gb_layout_query_nodes_batch(ctx, ids, batch_out, 25u);
        struct gb_layout_damage_rect dmg[32] = {0};
        size_t nd = gb_layout_read_damage_rects(ctx, dmg, 32u);

        CHECK(memcmp(inc_out, batch_out, sizeof(inc_out)) == 0);
        if (!have_ref) {
            memcpy(ref_cold, cold_out, sizeof(ref_cold));
            memcpy(ref_inc, inc_out, sizeof(ref_inc));
            memcpy(ref_batch, batch_out, sizeof(ref_batch));
            memcpy(ref_dmg, dmg, sizeof(ref_dmg));
            ref_dmg_cnt = nd;
            have_ref = true;
        } else {
            CHECK(memcmp(ref_cold, cold_out, sizeof(ref_cold)) == 0);
            CHECK(memcmp(ref_inc, inc_out, sizeof(ref_inc)) == 0);
            CHECK(memcmp(ref_batch, batch_out, sizeof(ref_batch)) == 0);
            CHECK(nd == ref_dmg_cnt);
            if (nd > 0u) {
                CHECK(memcmp(ref_dmg, dmg, nd * sizeof(struct gb_layout_damage_rect)) == 0);
            }
        }
        gb_layout_destroy(ctx);
    }
    CHECK(have_ref);
}

static void test_verifier_f1_solve_items_1d_scratch_ord_no_overflow(void)
{
    struct gb_layout_ctx *ctx = gb_layout_create(16u);
    CHECK(ctx != nullptr);
    struct gb_layout_node_spec rs = {
        .kind = GB_LAYOUT_KIND_CONTAINER, .axis = GB_LAYOUT_AXIS_ROW, .visible = true, .gap = 2};
    gb_layout_node_id root = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &rs);
    gb_layout_node_id kids[14];
    for (int i = 0; i < 14; ++i) {
        struct gb_layout_node_spec sp = spec_box(0, 60, 100, 20, 0.0f, 0.0f, (int16_t)(10 + i));
        sp.variant_count = 3u;
        sp.variants[0] = (struct gb_layout_variant_step){60, 20, true};
        sp.variants[1] = (struct gb_layout_variant_step){30, 20, true};
        sp.variants[2] = (struct gb_layout_variant_step){0, 20, false};
        kids[i] = gb_layout_add_node(ctx, root, &sp);
        CHECK(kids[i] != GB_LAYOUT_NO_NODE);
    }
    /* Tight width forces full variant shedding with scratch_top == 14 and m == 14 (cap == 16) */
    CHECK(gb_layout_solve_cold(ctx, 200, 24, 120));
    int vis = 0;
    for (int i = 0; i < 14; ++i) {
        struct gb_layout_node_out o;
        CHECK(gb_layout_query_node(ctx, kids[i], &o));
        if (o.visible) {
            CHECK(o.phys.x1 <= 200);
            vis++;
        }
    }
    CHECK(vis > 0 && vis < 14);
    gb_layout_destroy(ctx);
}

static void test_verifier_f2_fail_cap_wide_free_head_clean(void)
{
    /* Fixed buffer pre-filled with 0xAA: catches any uninitialized cold[h].wide_idx read AND
     * post-reset stale wide_idx == 0 aliasing when fail_cap triggers before cold[h] init. */
    size_t req = gb_layout_arena_bytes_required(16u, 16u);
    void *raw = malloc(req + 64u);
    CHECK(raw != nullptr);
    memset(raw, 0xAA, req + 64u);
    void *aligned = (void *)(((uintptr_t)raw + 63u) & ~(uintptr_t)63u);
    struct gb_layout_ctx *ctx = gb_layout_init_in_buffer(aligned, req, 16u);
    CHECK(ctx != nullptr);

    /* Phase 1: create wide node at handle 1 so cold[1].wide_idx == 0, then reset() */
    struct gb_layout_node_spec rs = {
        .kind = GB_LAYOUT_KIND_CONTAINER, .axis = GB_LAYOUT_AXIS_ROW, .visible = true};
    gb_layout_node_id r0 = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &rs);
    struct gb_layout_node_spec ws0 = spec_box(0, 70000, 100000, 20, 0.0f, 0.0f, 10);
    CHECK(gb_layout_add_node(ctx, r0, &ws0) != GB_LAYOUT_NO_NODE);
    gb_layout_reset(ctx);

    /* Phase 2: trigger fail_cap on handle 1 (via CSS pool on fixed buffer) AND on handle 11
     * (via var_pool exhaustion after v_cap = 16/6 + 8 = 10) */
    gb_layout_node_id root = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &rs);
    CHECK(root != GB_LAYOUT_NO_NODE);
    struct gb_layout_node_spec css_fail = spec_box(0, 40, 100, 20, 0.0f, 0.0f, 10);
    css_fail.margin_l = 5;
    CHECK(gb_layout_add_node(ctx, root, &css_fail) == GB_LAYOUT_NO_NODE);

    struct gb_layout_node_spec vs = spec_box(0, 40, 100, 20, 0.0f, 0.0f, 10);
    vs.variant_count = 2u;
    vs.variants[0] = (struct gb_layout_variant_step){40, 20, true};
    vs.variants[1] = (struct gb_layout_variant_step){0, 20, false};
    int added_vars = 0;
    gb_layout_node_id failed = GB_LAYOUT_NO_NODE;
    for (int i = 0; i < 12; ++i) {
        gb_layout_node_id id = gb_layout_add_node(ctx, root, &vs);
        if (id == GB_LAYOUT_NO_NODE) {
            failed = id;
            break;
        }
        added_vars++;
    }
    CHECK(added_vars == 10 && failed == GB_LAYOUT_NO_NODE);

    /* Phase 3: add two wide nodes; must NOT alias wide_pool[0] */
    struct gb_layout_node_spec ws1 = spec_box(0, 70000, 200000, 20, 0.0f, 0.0f, 10);
    struct gb_layout_node_spec ws2 = spec_box(0, 80000, 200000, 20, 0.0f, 0.0f, 10);
    gb_layout_node_id w1 = gb_layout_add_node(ctx, root, &ws1);
    gb_layout_node_id w2 = gb_layout_add_node(ctx, root, &ws2);
    CHECK(w1 != GB_LAYOUT_NO_NODE && w2 != GB_LAYOUT_NO_NODE);
    CHECK(gb_layout_solve_cold(ctx, 200000, 30, 120));

    struct gb_layout_node_out o1, o2;
    CHECK(gb_layout_query_node(ctx, w1, &o1) && gb_layout_query_node(ctx, w2, &o2));
    CHECK((o1.phys.x1 - o1.phys.x0) == 70000);
    CHECK((o2.phys.x1 - o2.phys.x0) == 80000);
    gb_layout_destroy(ctx);
    free(raw);
}

static void test_verifier_f3_hfw_stack_growth_exact_cap(void)
{
    /* max_nodes=100 => max_cap=108 < 2*64=128; depth 75 must grow stack cleanly */
    struct gb_layout_ctx *ctx = gb_layout_create(100u);
    CHECK(ctx != nullptr);
    struct gb_layout_node_spec col = {.kind = GB_LAYOUT_KIND_CONTAINER,
                                      .axis = GB_LAYOUT_AXIS_COL,
                                      .align_cross = GB_LAYOUT_ALIGN_STRETCH,
                                      .visible = true};
    gb_layout_node_id parent = GB_LAYOUT_NO_NODE;
    for (int d = 0; d < 75; ++d) {
        parent = gb_layout_add_node(ctx, parent, &col);
        CHECK(parent != GB_LAYOUT_NO_NODE);
    }
    /* 16 glyphs * 5 lpx = 80 lpx; at width 20 lpx => 4 chars/line => 4 lines * 16 lpx = 64 lpx */
    struct gb_layout_node_spec txt = {.kind = GB_LAYOUT_KIND_LEAF_TEXT,
                                      .visible = true,
                                      .text_glyphs = 16u,
                                      .glyph_adv_lpx = 5u,
                                      .line_h_lpx = 16u,
                                      .text_wrap = true};
    gb_layout_node_id leaf = gb_layout_add_node(ctx, parent, &txt);
    CHECK(leaf != GB_LAYOUT_NO_NODE);

    CHECK(gb_layout_solve_cold(ctx, 20, 400, 120));
    CHECK(gb_layout_diag_count(ctx) == 0u);
    struct gb_layout_node_out lo;
    CHECK(gb_layout_query_node(ctx, leaf, &lo));
    CHECK((lo.phys.y1 - lo.phys.y0) == 64);
    gb_layout_destroy(ctx);
}

static void test_verifier_f4_query_intrinsic_and_hit_test_preserve_topo_and_fresh_env(void)
{
    /* 4a + 4c + 4d: query_intrinsic_size preserves topo rebuild, firewall latches & fresh env */
    struct gb_layout_ctx *ctx = gb_layout_create(32u);
    CHECK(ctx != nullptr);
    struct gb_layout_node_spec rs = {
        .kind = GB_LAYOUT_KIND_CONTAINER, .axis = GB_LAYOUT_AXIS_ROW, .visible = true};
    gb_layout_node_id root = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &rs);
    struct gb_layout_node_spec fw_s = {.kind = GB_LAYOUT_KIND_CONTAINER,
                                       .axis = GB_LAYOUT_AXIS_ROW,
                                       .firewall = GB_LAYOUT_FW_TABULAR,
                                       .visible = true};
    gb_layout_node_id fw_box = gb_layout_add_node(ctx, root, &fw_s);
    struct gb_layout_node_spec lf = spec_box(10, 100, 400, 20, 0.0f, 0.0f, 10);
    lf.interactive = true;
    gb_layout_node_id child = gb_layout_add_node(ctx, fw_box, &lf);

    CHECK(gb_layout_solve_cold(ctx, 600, 30, 120));

    /* Shrink child inside FW_TABULAR: firewall latch must stay at 100 even after query */
    CHECK(gb_layout_set_pref_width_lpx(ctx, child, 60, false));
    struct gb_layout_intrinsic_size isz;
    CHECK(gb_layout_query_intrinsic_size(ctx, fw_box, 0, &isz));
    CHECK(isz.pref_w_sp == 100 * 120);

    /* Grow child past latch to 170: query_intrinsic_size must return fresh 170 (not stale 100) */
    CHECK(gb_layout_set_pref_width_lpx(ctx, child, 170, false));
    CHECK(gb_layout_query_intrinsic_size(ctx, fw_box, 0, &isz));
    CHECK(isz.pref_w_sp == 170 * 120);

    /* Subsequent solve_incremental must STILL lay out the grown box and emit damage */
    CHECK(gb_layout_solve_incremental(ctx, 600, 30, 120));
    struct gb_layout_node_out fo;
    CHECK(gb_layout_query_node(ctx, fw_box, &fo));
    CHECK((fo.phys.x1 - fo.phys.x0) == 170);
    CHECK(gb_layout_read_damage_rects(ctx, nullptr, 0u) > 0u);

    /* Add new node, call query_intrinsic_size BEFORE solve_incremental -> must NOT drop new node */
    struct gb_layout_node_spec lf2 = spec_box(0, 55, 200, 20, 0.0f, 0.0f, 10);
    gb_layout_node_id n2 = gb_layout_add_node(ctx, root, &lf2);
    CHECK(gb_layout_query_intrinsic_size(ctx, n2, 0, &isz));
    CHECK(isz.pref_w_sp == 55 * 120);
    CHECK(gb_layout_solve_incremental(ctx, 600, 30, 120));
    struct gb_layout_node_out o2;
    CHECK(gb_layout_query_node(ctx, n2, &o2));
    CHECK(o2.visible && (o2.phys.x1 - o2.phys.x0) == 55);

    /* 4b: add node, call hit_test_px BEFORE solve_incremental -> must NOT drop new node */
    struct gb_layout_node_spec lf3 = spec_box(0, 45, 200, 20, 0.0f, 0.0f, 10);
    gb_layout_node_id n3 = gb_layout_add_node(ctx, root, &lf3);
    CHECK(gb_layout_hit_test_px(ctx, 5, 5) == child);
    CHECK(gb_layout_solve_incremental(ctx, 600, 30, 120));
    struct gb_layout_node_out o3;
    CHECK(gb_layout_query_node(ctx, n3, &o3));
    CHECK(o3.visible && (o3.phys.x1 - o3.phys.x0) == 45);

    gb_layout_destroy(ctx);
}

static void test_verifier_f5_fw_fixed_persists_across_rebake(void)
{
    struct gb_layout_ctx *ctx = gb_layout_create(32u);
    CHECK(ctx != nullptr);
    struct gb_layout_node_spec rs = {
        .kind = GB_LAYOUT_KIND_CONTAINER, .axis = GB_LAYOUT_AXIS_ROW, .visible = true};
    gb_layout_node_id root = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &rs);
    struct gb_layout_node_spec fw_s = {.kind = GB_LAYOUT_KIND_CONTAINER,
                                       .axis = GB_LAYOUT_AXIS_ROW,
                                       .firewall = GB_LAYOUT_FW_FIXED,
                                       .visible = true};
    gb_layout_node_id fw_box = gb_layout_add_node(ctx, root, &fw_s);
    struct gb_layout_node_spec lf = spec_box(10, 100, 200, 20, 0.0f, 0.0f, 10);
    (void)gb_layout_add_node(ctx, fw_box, &lf);

    CHECK(gb_layout_solve_cold(ctx, 400, 30, 120));
    struct gb_layout_node_out o1;
    CHECK(gb_layout_query_node(ctx, fw_box, &o1));
    CHECK((o1.phys.x1 - o1.phys.x0) == 100);

    /* Add unrelated sibling to trigger ly_bake_schedule() */
    struct gb_layout_node_spec sib = spec_box(0, 30, 100, 20, 0.0f, 0.0f, 10);
    CHECK(gb_layout_add_node(ctx, root, &sib) != GB_LAYOUT_NO_NODE);
    CHECK(gb_layout_solve_incremental(ctx, 400, 30, 120));
    struct gb_layout_node_out o2;
    CHECK(gb_layout_query_node(ctx, fw_box, &o2));
    CHECK((o2.phys.x1 - o2.phys.x0) == 100);
    gb_layout_destroy(ctx);
}

static void test_verifier_f6_triband_css_elide_last_first_and_clip(void)
{
    struct gb_layout_ctx *ctx = gb_layout_create(32u);
    CHECK(ctx != nullptr);
    struct gb_layout_node_spec tb = {.kind = GB_LAYOUT_KIND_BAR_TRIBAND,
                                     .axis = GB_LAYOUT_AXIS_ROW,
                                     .align_cross = GB_LAYOUT_ALIGN_STRETCH,
                                     .visible = true,
                                     .css_flags = GB_LAYOUT_ELIDE_LAST_FIRST | GB_LAYOUT_CSS_CLIP};
    gb_layout_node_id root = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &tb);
    struct gb_layout_node_spec bs = {.kind = GB_LAYOUT_KIND_CONTAINER,
                                     .axis = GB_LAYOUT_AXIS_ROW,
                                     .align_cross = GB_LAYOUT_ALIGN_STRETCH,
                                     .visible = true};
    bs.band = GB_LAYOUT_BAND_START;
    gb_layout_node_id b0 = gb_layout_add_node(ctx, root, &bs);
    bs.band = GB_LAYOUT_BAND_CENTER;
    gb_layout_node_id b1 = gb_layout_add_node(ctx, root, &bs);
    bs.band = GB_LAYOUT_BAND_END;
    gb_layout_node_id b2 = gb_layout_add_node(ctx, root, &bs);

    struct gb_layout_node_spec ms = spec_box(0, 100, 100, 24, 0.0f, 0.0f, 10);
    ms.variant_count = 2u;
    ms.variants[0] = (struct gb_layout_variant_step){100, 24, true};
    ms.variants[1] = (struct gb_layout_variant_step){0, 24, false};
    gb_layout_node_id m0 = gb_layout_add_node(ctx, b0, &ms);
    gb_layout_node_id m1 = gb_layout_add_node(ctx, b1, &ms);
    gb_layout_node_id m2 = gb_layout_add_node(ctx, b2, &ms);

    /* Width 200 with three equal-priority 100px modules & ELIDE_LAST_FIRST: keep m0 & m1, drop m2
     */
    CHECK(gb_layout_solve_cold(ctx, 200, 30, 120));
    struct gb_layout_node_out o0, o1, o2;
    CHECK(gb_layout_query_node(ctx, m0, &o0) && gb_layout_query_node(ctx, m1, &o1) &&
          gb_layout_query_node(ctx, m2, &o2));
    CHECK(o0.visible && (o0.phys.x1 - o0.phys.x0) == 100);
    CHECK(o1.visible && (o1.phys.x1 - o1.phys.x0) == 100);
    CHECK(!o2.visible);
    gb_layout_destroy(ctx);
}

static void test_verifier_f7_triband_duplicate_band_role(void)
{
    struct gb_layout_ctx *ctx = gb_layout_create(32u);
    CHECK(ctx != nullptr);
    struct gb_layout_node_spec tb = {.kind = GB_LAYOUT_KIND_BAR_TRIBAND,
                                     .axis = GB_LAYOUT_AXIS_ROW,
                                     .align_cross = GB_LAYOUT_ALIGN_STRETCH,
                                     .visible = true};
    gb_layout_node_id root = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &tb);
    struct gb_layout_node_spec bs = {.kind = GB_LAYOUT_KIND_CONTAINER,
                                     .axis = GB_LAYOUT_AXIS_ROW,
                                     .align_cross = GB_LAYOUT_ALIGN_STRETCH,
                                     .visible = true};
    struct gb_layout_node_spec lf = spec_box(0, 60, 100, 20, 0.0f, 0.0f, 10);

    bs.band = GB_LAYOUT_BAND_START;
    gb_layout_node_id b_start = gb_layout_add_node(ctx, root, &bs);
    gb_layout_node_id l_start = gb_layout_add_node(ctx, b_start, &lf);

    bs.band = GB_LAYOUT_BAND_CENTER;
    gb_layout_node_id b_c1 = gb_layout_add_node(ctx, root, &bs);
    gb_layout_node_id l_c1 = gb_layout_add_node(ctx, b_c1, &lf);

    /* Duplicate CENTER band before END */
    bs.band = GB_LAYOUT_BAND_CENTER;
    gb_layout_node_id b_c2 = gb_layout_add_node(ctx, root, &bs);
    gb_layout_node_id l_c2 = gb_layout_add_node(ctx, b_c2, &lf);

    bs.band = GB_LAYOUT_BAND_END;
    gb_layout_node_id b_end = gb_layout_add_node(ctx, root, &bs);
    gb_layout_node_id l_end = gb_layout_add_node(ctx, b_end, &lf);

    CHECK(gb_layout_solve_cold(ctx, 500, 30, 120));
    struct gb_layout_node_out os, oc1, oc2, oe;
    CHECK(gb_layout_query_node(ctx, l_start, &os) && gb_layout_query_node(ctx, l_c1, &oc1) &&
          gb_layout_query_node(ctx, l_c2, &oc2) && gb_layout_query_node(ctx, l_end, &oe));
    CHECK(os.visible && (os.phys.x1 - os.phys.x0) == 60);
    CHECK(oc1.visible && (oc1.phys.x1 - oc1.phys.x0) == 60);
    CHECK(oc2.visible && (oc2.phys.x1 - oc2.phys.x0) == 60);
    CHECK(oe.visible && (oe.phys.x1 - oe.phys.x0) == 60);
    CHECK(oe.phys.x1 == 500);
    gb_layout_destroy(ctx);
}

static void test_verifier_f8_ancestor_clip_and_damage_consistency(void)
{
    /* 8a: positive margin pushing child outside parent -> cold == incremental clip */
    {
        struct gb_layout_ctx *c_cold = gb_layout_create(16u);
        struct gb_layout_ctx *c_inc = gb_layout_create(16u);
        struct gb_layout_node_spec rs = {
            .kind = GB_LAYOUT_KIND_CONTAINER, .axis = GB_LAYOUT_AXIS_ROW, .visible = true};
        struct gb_layout_node_spec ps = {.kind = GB_LAYOUT_KIND_CONTAINER,
                                         .axis = GB_LAYOUT_AXIS_ROW,
                                         .visible = true,
                                         .min_w = 50,
                                         .pref_w = 50,
                                         .max_w = 50,
                                         .min_h = 20,
                                         .pref_h = 20,
                                         .max_h = 20};
        struct gb_layout_node_spec cs = spec_box(0, 30, 100, 20, 0.0f, 0.0f, 10);
        cs.margin_l = 80;

        gb_layout_node_id r1 = gb_layout_add_node(c_cold, GB_LAYOUT_NO_NODE, &rs);
        gb_layout_node_id p1 = gb_layout_add_node(c_cold, r1, &ps);
        gb_layout_node_id ch1 = gb_layout_add_node(c_cold, p1, &cs);
        CHECK(gb_layout_solve_cold(c_cold, 200, 30, 120));

        gb_layout_node_id r2 = gb_layout_add_node(c_inc, GB_LAYOUT_NO_NODE, &rs);
        gb_layout_node_id p2 = gb_layout_add_node(c_inc, r2, &ps);
        gb_layout_node_id ch2 = gb_layout_add_node(c_inc, p2, &cs);
        CHECK(gb_layout_solve_cold(c_inc, 200, 30, 120));
        CHECK(gb_layout_set_pref_width_lpx(c_inc, ch2, 31, false));
        CHECK(gb_layout_solve_incremental(c_inc, 200, 30, 120));
        CHECK(gb_layout_set_pref_width_lpx(c_inc, ch2, 30, false));
        CHECK(gb_layout_solve_incremental(c_inc, 200, 30, 120));

        struct gb_layout_node_out o1, o2;
        CHECK(gb_layout_query_node(c_cold, ch1, &o1) && gb_layout_query_node(c_inc, ch2, &o2));
        CHECK(memcmp(&o1, &o2, sizeof(o1)) == 0);
        CHECK(o1.clip.x0 == 50 && o1.clip.x1 == 50);
        gb_layout_destroy(c_cold);
        gb_layout_destroy(c_inc);
    }

    /* 8b: negative-margin child in non-clipping parent -> unified hit_test & input/opaque regions
     */
    {
        struct gb_layout_ctx *ctx = gb_layout_create(16u);
        struct gb_layout_node_spec rs = {
            .kind = GB_LAYOUT_KIND_CONTAINER, .axis = GB_LAYOUT_AXIS_ROW, .visible = true};
        gb_layout_node_id root = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &rs);
        struct gb_layout_node_spec spacer = spec_box(50, 50, 50, 20, 0.0f, 0.0f, 10);
        (void)gb_layout_add_node(ctx, root, &spacer);
        struct gb_layout_node_spec ps = {.kind = GB_LAYOUT_KIND_CONTAINER,
                                         .axis = GB_LAYOUT_AXIS_ROW,
                                         .visible = true,
                                         .min_w = 100,
                                         .pref_w = 100,
                                         .max_w = 100,
                                         .min_h = 20,
                                         .pref_h = 20,
                                         .max_h = 20};
        gb_layout_node_id parent = gb_layout_add_node(ctx, root, &ps);
        struct gb_layout_node_spec cs = spec_box(0, 60, 100, 20, 0.0f, 0.0f, 10);
        cs.margin_l = -20;
        cs.interactive = true;
        cs.opaque = true;
        gb_layout_node_id child = gb_layout_add_node(ctx, parent, &cs);

        CHECK(gb_layout_solve_cold(ctx, 200, 30, 120));
        struct gb_layout_node_out co;
        CHECK(gb_layout_query_node(ctx, child, &co));
        CHECK(co.phys.x0 == 30 && co.phys.x1 == 90);
        CHECK(co.clip.x0 == 50 && co.clip.x1 == 90);
        CHECK(gb_layout_hit_test_px(ctx, 40, 10) == GB_LAYOUT_NO_NODE);
        CHECK(gb_layout_hit_test_px(ctx, 55, 10) == child);

        struct gb_layout_logical_rect ir_lpx[4], or_lpx[4];
        struct gb_layout_log_box ir_sp[4], or_sp[4];
        CHECK(gb_layout_extract_input_region_lpx(ctx, ir_lpx, 4u) == 1u);
        CHECK(ir_lpx[0].x == 50 && ir_lpx[0].w == 40);
        CHECK(gb_layout_extract_input_region_sp120(ctx, ir_sp, 4u) == 1u);
        CHECK(ir_sp[0].u0 == 50 * 120 && ir_sp[0].u1 == 90 * 120);
        CHECK(gb_layout_extract_opaque_region_lpx(ctx, or_lpx, 4u) == 1u);
        CHECK(or_lpx[0].x == 50 && or_lpx[0].w == 40);
        CHECK(gb_layout_extract_opaque_region_sp120(ctx, or_sp, 4u) == 1u);
        CHECK(or_sp[0].u0 == 50 * 120 && or_sp[0].u1 == 90 * 120);
        gb_layout_destroy(ctx);
    }

    /* 8c & 8d: stationary clipped subtree emits ZERO bogus damage on topo_rebuilt across SIMD tiers
     */
    const enum gb_layout_simd_tier tiers[3] = {GB_LAYOUT_SIMD_SCALAR, GB_LAYOUT_SIMD_AVX2,
                                               GB_LAYOUT_SIMD_AVX512};
    for (size_t ti = 0u; ti < 3u; ++ti) {
        struct gb_layout_ctx *ctx = gb_layout_create(32u);
        if (!gb_layout_set_simd_tier(ctx, tiers[ti])) {
            gb_layout_destroy(ctx);
            continue;
        }
        struct gb_layout_node_spec rs = {
            .kind = GB_LAYOUT_KIND_CONTAINER, .axis = GB_LAYOUT_AXIS_ROW, .visible = true};
        gb_layout_node_id root = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &rs);
        struct gb_layout_node_spec clip_p = {.kind = GB_LAYOUT_KIND_CONTAINER,
                                             .axis = GB_LAYOUT_AXIS_SCROLL,
                                             .visible = true,
                                             .css_flags =
                                                 GB_LAYOUT_CSS_CLIP | GB_LAYOUT_CSS_SCROLL_X,
                                             .min_w = 100,
                                             .pref_w = 100,
                                             .max_w = 100,
                                             .min_h = 20,
                                             .pref_h = 20,
                                             .max_h = 20};
        gb_layout_node_id cp = gb_layout_add_node(ctx, root, &clip_p);
        struct gb_layout_node_spec wide_ch = spec_box(400, 400, 400, 20, 0.0f, 0.0f, 10);
        (void)gb_layout_add_node(ctx, cp, &wide_ch);
        CHECK(gb_layout_solve_cold(ctx, 500, 30, 120));

        /* Add unrelated invisible leaf to trigger topo_rebuilt while clipped child stays stationary
         */
        struct gb_layout_node_spec hidden = spec_box(0, 10, 10, 10, 0.0f, 0.0f, 10);
        hidden.visible = false;
        CHECK(gb_layout_add_node(ctx, root, &hidden) != GB_LAYOUT_NO_NODE);
        CHECK(gb_layout_solve_incremental(ctx, 500, 30, 120));
        struct gb_layout_damage_rect dmg[16];
        size_t nd = gb_layout_read_damage_rects(ctx, dmg, 16u);
        CHECK(nd == 0u);
        gb_layout_destroy(ctx);
    }

    /* 8d: clip change without phys change must emit identical damage on AVX-512, AVX2, and Scalar
     */
    struct gb_layout_damage_rect ref_dmg[16];
    size_t ref_nd = 0u;
    bool have_ref = false;
    for (size_t ti = 0u; ti < 3u; ++ti) {
        struct gb_layout_ctx *ctx = gb_layout_create(32u);
        if (!gb_layout_set_simd_tier(ctx, tiers[ti])) {
            gb_layout_destroy(ctx);
            continue;
        }
        struct gb_layout_node_spec rs = {
            .kind = GB_LAYOUT_KIND_CONTAINER, .axis = GB_LAYOUT_AXIS_ROW, .visible = true};
        gb_layout_node_id root = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &rs);
        for (int i = 0; i < 6; ++i) {
            struct gb_layout_node_spec bx = spec_box(50, 50, 50, 20, 0.0f, 0.0f, 10);
            (void)gb_layout_add_node(ctx, root, &bx);
        }
        CHECK(gb_layout_solve_cold(ctx, 200, 30, 120));
        /* Resize surface clip horizontally (triggers scale/topo-like cold snap with emit_diff) */
        CHECK(gb_layout_solve_incremental(ctx, 180, 30, 120));
        struct gb_layout_damage_rect dmg[16] = {0};
        size_t nd = gb_layout_read_damage_rects(ctx, dmg, 16u);
        CHECK(nd > 0u);
        if (!have_ref) {
            memcpy(ref_dmg, dmg, sizeof(ref_dmg));
            ref_nd = nd;
            have_ref = true;
        } else {
            CHECK(nd == ref_nd);
            CHECK(memcmp(ref_dmg, dmg, nd * sizeof(struct gb_layout_damage_rect)) == 0);
        }
        gb_layout_destroy(ctx);
    }
    CHECK(have_ref);
}

static void test_verifier_f9_ubsan_overflow_boundaries(void)
{
    /* Reference snap saturation & extreme scale_120 == INT32_MIN */
    CHECK(gb_layout_ref_snap_sp120(INT32_MAX, INT32_MAX) == INT32_MAX);
    CHECK(gb_layout_ref_snap_sp120(INT32_MIN, INT32_MAX) == INT32_MIN);
    CHECK(gb_layout_ref_wl_fixed_to_phys_px(INT32_MAX, INT32_MAX) == INT32_MAX);
    CHECK(gb_layout_ref_wl_fixed_to_phys_px(INT32_MIN, INT32_MAX) == INT32_MIN);

    /* Extreme scale_f64 + hit_test_wl_fixed (no float-cast-overflow under UBSan) */
    {
        struct gb_layout_ctx *ctx = gb_layout_create(16u);
        struct gb_layout_node_spec rs = {
            .kind = GB_LAYOUT_KIND_CONTAINER, .axis = GB_LAYOUT_AXIS_ROW, .visible = true};
        gb_layout_node_id root = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &rs);
        struct gb_layout_node_spec bx = spec_box(10, 50, 100, 20, 0.0f, 0.0f, 10);
        bx.interactive = true;
        (void)gb_layout_add_node(ctx, root, &bx);
        CHECK(gb_layout_solve_cold_f64(ctx, 100, 30, 1e15));
        (void)gb_layout_hit_test_wl_fixed(ctx, 1000000, 1000000);
        (void)gb_layout_hit_test_wl_fixed(ctx, -1000000, -1000000);
        CHECK(gb_layout_solve_cold(ctx, 100, 30, INT32_MIN));
        gb_layout_destroy(ctx);
    }

    /* SCROLL & WRAP with 3 x 8,000,000 lpx children (no int32 signed overflow under UBSan) */
    {
        struct gb_layout_ctx *ctx = gb_layout_create(16u);
        struct gb_layout_node_spec sc = {.kind = GB_LAYOUT_KIND_CONTAINER,
                                         .axis = GB_LAYOUT_AXIS_SCROLL,
                                         .visible = true,
                                         .css_flags = GB_LAYOUT_CSS_SCROLL_X | GB_LAYOUT_CSS_CLIP,
                                         .scroll_x_sp = 5000};
        gb_layout_node_id root = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &sc);
        struct gb_layout_node_spec huge = spec_box(0, 8000000, 8000000, 20, 0.0f, 0.0f, 10);
        for (int i = 0; i < 3; ++i) {
            CHECK(gb_layout_add_node(ctx, root, &huge) != GB_LAYOUT_NO_NODE);
        }
        CHECK(gb_layout_solve_cold(ctx, 500, 40, 120));
        CHECK(gb_layout_set_scroll_sp120(ctx, root, 12000, 0));
        CHECK(gb_layout_solve_incremental(ctx, 500, 40, 120));
        gb_layout_destroy(ctx);
    }
    {
        struct gb_layout_ctx *ctx = gb_layout_create(16u);
        struct gb_layout_node_spec wr = {.kind = GB_LAYOUT_KIND_CONTAINER,
                                         .axis = GB_LAYOUT_AXIS_ROW,
                                         .visible = true,
                                         .css_flags = GB_LAYOUT_CSS_WRAP};
        gb_layout_node_id root = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &wr);
        struct gb_layout_node_spec huge = spec_box(0, 8000000, 8000000, 20, 0.0f, 0.0f, 10);
        huge.margin_l = 100;
        huge.margin_r = 100;
        for (int i = 0; i < 3; ++i) {
            CHECK(gb_layout_add_node(ctx, root, &huge) != GB_LAYOUT_NO_NODE);
        }
        CHECK(gb_layout_solve_cold(ctx, 8000000, 200, 120));
        gb_layout_destroy(ctx);
    }
}

static void test_verifier_f10_phantom_empty_band_and_vtf_last_hidden(void)
{
    /* Empty CENTER band at fractional .5 lpx (odd width 1001 => u0=u1=60060 sp120) */
    {
        struct gb_layout_ctx *ctx = gb_layout_create(16u);
        struct gb_layout_node_spec tb = {.kind = GB_LAYOUT_KIND_BAR_TRIBAND,
                                         .axis = GB_LAYOUT_AXIS_ROW,
                                         .align_cross = GB_LAYOUT_ALIGN_STRETCH,
                                         .visible = true};
        gb_layout_node_id root = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &tb);
        struct gb_layout_node_spec bs = {.kind = GB_LAYOUT_KIND_CONTAINER,
                                         .axis = GB_LAYOUT_AXIS_ROW,
                                         .align_cross = GB_LAYOUT_ALIGN_STRETCH,
                                         .visible = true};
        struct gb_layout_node_spec lf = spec_box(0, 100, 100, 30, 0.0f, 0.0f, 10);

        bs.band = GB_LAYOUT_BAND_START;
        gb_layout_node_id b0 = gb_layout_add_node(ctx, root, &bs);
        (void)gb_layout_add_node(ctx, b0, &lf);

        bs.band = GB_LAYOUT_BAND_CENTER;
        (void)gb_layout_add_node(ctx, root, &bs); /* empty center band => w=0 at x=500.5 */

        bs.band = GB_LAYOUT_BAND_END;
        gb_layout_node_id b2 = gb_layout_add_node(ctx, root, &bs);
        (void)gb_layout_add_node(ctx, b2, &lf);

        CHECK(gb_layout_solve_cold(ctx, 1001, 30, 120));
        struct gb_layout_log_box sp_r[4];
        struct gb_layout_logical_rect lpx_r[4];
        size_t n_sp = gb_layout_extract_input_region_sp120(ctx, sp_r, 4u);
        size_t n_lpx = gb_layout_extract_input_region_lpx(ctx, lpx_r, 4u);
        CHECK(n_sp == 2u);
        CHECK(n_lpx == 2u);
        gb_layout_destroy(ctx);
    }

    /* VIEW_THAT_FITS: last child invisible => fallback picks last VISIBLE child (child 1) */
    {
        struct gb_layout_ctx *ctx = gb_layout_create(16u);
        struct gb_layout_node_spec vtf = {.kind = GB_LAYOUT_KIND_VIEW_THAT_FITS, .visible = true};
        gb_layout_node_id root = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &vtf);
        struct gb_layout_node_spec c0s = spec_box(0, 300, 300, 20, 0.0f, 0.0f, 10);
        struct gb_layout_node_spec c1s = spec_box(0, 200, 200, 20, 0.0f, 0.0f, 10);
        struct gb_layout_node_spec c2s = spec_box(0, 50, 50, 20, 0.0f, 0.0f, 10);
        c2s.visible = false;
        gb_layout_node_id c0 = gb_layout_add_node(ctx, root, &c0s);
        gb_layout_node_id c1 = gb_layout_add_node(ctx, root, &c1s);
        gb_layout_node_id c2 = gb_layout_add_node(ctx, root, &c2s);

        CHECK(gb_layout_solve_cold(ctx, 100, 30, 120));
        struct gb_layout_node_out o0, o1, o2;
        CHECK(gb_layout_query_node(ctx, c0, &o0) && gb_layout_query_node(ctx, c1, &o1) &&
              gb_layout_query_node(ctx, c2, &o2));
        CHECK(!o0.visible);
        CHECK(o1.visible);
        CHECK(!o2.visible);
        gb_layout_destroy(ctx);
    }
}

static void ly_test_f64_leaf_cb(void *ctx, gb_layout_node_id id, uint64_t udata, double avail_w,
                                double avail_h, struct gb_layout_measure_f64_out *out)
{
    (void)ctx;
    (void)id;
    (void)avail_h;
    double base_w = (double)(udata & 0xFFFFu);
    double min_w = (double)((udata >> 16u) & 0xFFFFu);
    double line_h = (double)((udata >> 32u) & 0xFFFFu);
    double asc = (double)((udata >> 48u) & 0xFFFFu);
    double h = line_h;
    if (isfinite(avail_w) && avail_w > 0.0 && avail_w < base_w && min_w < base_w) {
        double lines = ceil(base_w / avail_w);
        h = lines * line_h;
    }
    *out = (struct gb_layout_measure_f64_out){
        .min_w = min_w,
        .pref_w = base_w,
        .max_w = base_w,
        .min_h = h,
        .pref_h = h,
        .max_h = h,
        .baseline_x = 0.0,
        .baseline_y = asc,
        .has_baseline = (asc > 0.0),
    };
}

static struct gb_layout_css_lengths ly_test_default_css(void)
{
    struct gb_layout_css_lengths cl = {0};
    for (unsigned i = 0; i < GB_LAYOUT_SLOT_COUNT; ++i) {
        cl.units[i] = (uint8_t)GB_LAYOUT_LEN_PX;
    }
    cl.units[GB_LAYOUT_SLOT_WIDTH] = (uint8_t)GB_LAYOUT_LEN_AUTO;
    cl.units[GB_LAYOUT_SLOT_HEIGHT] = (uint8_t)GB_LAYOUT_LEN_AUTO;
    cl.units[GB_LAYOUT_SLOT_MIN_W] = (uint8_t)GB_LAYOUT_LEN_AUTO;
    cl.units[GB_LAYOUT_SLOT_MIN_H] = (uint8_t)GB_LAYOUT_LEN_AUTO;
    cl.units[GB_LAYOUT_SLOT_MAX_W] = (uint8_t)GB_LAYOUT_LEN_NONE;
    cl.units[GB_LAYOUT_SLOT_MAX_H] = (uint8_t)GB_LAYOUT_LEN_NONE;
    cl.units[GB_LAYOUT_SLOT_BASIS] = (uint8_t)GB_LAYOUT_LEN_AUTO;
    cl.grow_f64 = 0.0;
    cl.shrink_f64 = 1.0;
    cl.has_f64_weights = true;
    cl.has_f64_scroll = true;
    return cl;
}

static void test_unified_sparse_css_grid_overlay_scroll(void)
{
    /* 1. Explicit 0px vs AUTO/NONE + % + flex_basis + min/max-content + 0% on indefinite basis */
    {
        struct gb_layout_ctx *ctx = gb_layout_create(32u);
        struct gb_layout_css_lengths rcl = ly_test_default_css();
        rcl.units[GB_LAYOUT_SLOT_COL_GAP] = (uint8_t)GB_LAYOUT_LEN_PERCENT;
        rcl.values[GB_LAYOUT_SLOT_COL_GAP] = 5.0; /* 5% of 200 = 10px */
        struct gb_layout_node_spec root_s = {
            .kind = GB_LAYOUT_KIND_CONTAINER,
            .axis = GB_LAYOUT_AXIS_ROW,
            .align_cross = GB_LAYOUT_ALIGN_START,
            .visible = true,
            .css_flags = GB_LAYOUT_CSS_VISIBLE_NO_CLIP,
            .css_len = &rcl,
        };
        gb_layout_node_id root = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &root_s);

        /* Child 0: explicit width=0px, height=0px on leaf with intrinsic 80x20 */
        struct gb_layout_css_lengths c0l = ly_test_default_css();
        c0l.units[GB_LAYOUT_SLOT_WIDTH] = (uint8_t)GB_LAYOUT_LEN_PX;
        c0l.values[GB_LAYOUT_SLOT_WIDTH] = 0.0;
        c0l.units[GB_LAYOUT_SLOT_HEIGHT] = (uint8_t)GB_LAYOUT_LEN_PX;
        c0l.values[GB_LAYOUT_SLOT_HEIGHT] = 0.0;
        c0l.shrink_f64 = 0.0;
        struct gb_layout_node_spec c0s = {
            .kind = GB_LAYOUT_KIND_LEAF_BOX,
            .visible = true,
            .css_flags = GB_LAYOUT_CSS_EXPLICIT_W | GB_LAYOUT_CSS_EXPLICIT_H |
                         GB_LAYOUT_CSS_OVERFLOW_HIDDEN_MIN,
            .user_data =
                (UINT64_C(12) << 48u) | (UINT64_C(20) << 32u) | (UINT64_C(20) << 16u) | 80u,
            .css_len = &c0l,
            .measure_f64_fn = ly_test_f64_leaf_cb,
        };
        gb_layout_node_id c0 = gb_layout_add_node(ctx, root, &c0s);

        /* Child 1: flex_basis = 25% (=50px), max_height = 0px */
        struct gb_layout_css_lengths c1l = ly_test_default_css();
        c1l.units[GB_LAYOUT_SLOT_BASIS] = (uint8_t)GB_LAYOUT_LEN_PERCENT;
        c1l.values[GB_LAYOUT_SLOT_BASIS] = 25.0;
        c1l.units[GB_LAYOUT_SLOT_MAX_H] = (uint8_t)GB_LAYOUT_LEN_PX;
        c1l.values[GB_LAYOUT_SLOT_MAX_H] = 0.0;
        c1l.shrink_f64 = 0.0;
        struct gb_layout_node_spec c1s = {
            .kind = GB_LAYOUT_KIND_LEAF_BOX,
            .visible = true,
            .css_flags = GB_LAYOUT_CSS_EXPLICIT_MAX_H | GB_LAYOUT_CSS_OVERFLOW_HIDDEN_MIN,
            .user_data =
                (UINT64_C(12) << 48u) | (UINT64_C(24) << 32u) | (UINT64_C(10) << 16u) | 90u,
            .css_len = &c1l,
            .measure_f64_fn = ly_test_f64_leaf_cb,
        };
        gb_layout_node_id c1 = gb_layout_add_node(ctx, root, &c1s);

        /* Child 2: width = min-content (30px), height = max-content (wraps 90/30 = 3 lines = 48px)
         */
        struct gb_layout_css_lengths c2l = ly_test_default_css();
        c2l.units[GB_LAYOUT_SLOT_WIDTH] = (uint8_t)GB_LAYOUT_LEN_MIN_CONTENT;
        c2l.units[GB_LAYOUT_SLOT_HEIGHT] = (uint8_t)GB_LAYOUT_LEN_MAX_CONTENT;
        c2l.shrink_f64 = 0.0;
        struct gb_layout_node_spec c2s = {
            .kind = GB_LAYOUT_KIND_LEAF_BOX,
            .visible = true,
            .user_data =
                (UINT64_C(12) << 48u) | (UINT64_C(16) << 32u) | (UINT64_C(30) << 16u) | 90u,
            .css_len = &c2l,
            .measure_f64_fn = ly_test_f64_leaf_cb,
        };
        gb_layout_node_id c2 = gb_layout_add_node(ctx, root, &c2s);

        CHECK(gb_layout_solve_cold_ex(ctx, 200.0, 100.0, 120));
        struct gb_layout_f64_box b0 = {0}, b1 = {0}, b2 = {0};
        CHECK(gb_layout_query_f64_box(ctx, c0, &b0) && b0.width == 0.0 && b0.height == 0.0);
        CHECK(gb_layout_query_f64_box(ctx, c1, &b1) && fabs(b1.x - 10.0) < 1e-9 &&
              fabs(b1.width - 50.0) < 1e-9 && b1.height == 0.0);
        CHECK(gb_layout_query_f64_box(ctx, c2, &b2) && fabs(b2.x - 70.0) < 1e-9 &&
              fabs(b2.width - 30.0) < 1e-9 && fabs(b2.height - 48.0) < 1e-9);

        /* Live gb_layout_set_css_lengths update: c0 becomes 20% width, 15px height */
        c0l.units[GB_LAYOUT_SLOT_WIDTH] = (uint8_t)GB_LAYOUT_LEN_PERCENT;
        c0l.values[GB_LAYOUT_SLOT_WIDTH] = 20.0;
        c0l.values[GB_LAYOUT_SLOT_HEIGHT] = 15.0;
        CHECK(gb_layout_set_css_lengths(ctx, c0, &c0l, GB_LAYOUT_CSS_OVERFLOW_HIDDEN_MIN));
        CHECK(gb_layout_solve_incremental_ex(ctx, 200.0, 100.0, 120));
        CHECK(gb_layout_query_f64_box(ctx, c0, &b0) && fabs(b0.width - 40.0) < 1e-9 &&
              fabs(b0.height - 15.0) < 1e-9);
        CHECK(gb_layout_query_f64_box(ctx, c1, &b1) && fabs(b1.x - 50.0) < 1e-9);

        /* Indefinite NAN viewport: in Sweep 1, 0% resolves to 0 while non-zero % projects to AUTO
         * (giving root intrinsic width = 0 + 90 + 30 = 120); in Sweep 2, 25% resolves against
         * root's definite width 120 => 30px! */
        c0l.units[GB_LAYOUT_SLOT_WIDTH] = (uint8_t)GB_LAYOUT_LEN_PERCENT;
        c0l.values[GB_LAYOUT_SLOT_WIDTH] = 0.0; /* 0% => 0px even on indefinite basis */
        CHECK(gb_layout_set_css_lengths(ctx, c0, &c0l, GB_LAYOUT_CSS_OVERFLOW_HIDDEN_MIN));
        CHECK(gb_layout_solve_incremental_ex(ctx, (double)NAN, (double)NAN, 120));
        struct gb_layout_f64_box rb = {0};
        CHECK(gb_layout_query_f64_box(ctx, root, &rb) && fabs(rb.width - 120.0) < 1e-9);
        CHECK(gb_layout_query_f64_box(ctx, c0, &b0) && b0.width == 0.0);
        CHECK(gb_layout_query_f64_box(ctx, c1, &b1) && fabs(b1.width - 30.0) < 1e-9);
        gb_layout_destroy(ctx);
    }

    /* 2. Explicit Multi-Track GRID: [40px, 25%, 1fr, 2fr], fr freezing, HFW, per-row baselines,
     *    auto-height stretching, AND > 32 implicit rows (36 rows => hfw_buf spill path) */
    {
        struct gb_layout_ctx *ctx = gb_layout_create(64u);
        struct gb_layout_css_lengths gcl = ly_test_default_css();
        gcl.values[GB_LAYOUT_SLOT_COL_GAP] = 10.0;
        gcl.values[GB_LAYOUT_SLOT_ROW_GAP] = 5.0;
        struct gb_layout_grid_tracks gt = {
            .col_count = 4u,
            .row_count = 2u,
            .cols =
                {
                    {.value = 40.0, .unit = GB_LAYOUT_TRACK_PX},
                    {.value = 25.0, .unit = GB_LAYOUT_TRACK_PERCENT},
                    {.value = 1.0, .unit = GB_LAYOUT_TRACK_FR},
                    {.value = 2.0, .unit = GB_LAYOUT_TRACK_FR},
                },
            .rows =
                {
                    {.value = 0.0, .unit = GB_LAYOUT_TRACK_AUTO},
                    {.value = 40.0, .unit = GB_LAYOUT_TRACK_PX},
                },
        };
        struct gb_layout_node_spec gs = {
            .kind = GB_LAYOUT_KIND_CONTAINER,
            .axis = GB_LAYOUT_AXIS_GRID,
            .align_cross = GB_LAYOUT_ALIGN_BASELINE,
            .grid_cols = 4u,
            .visible = true,
            .css_flags = GB_LAYOUT_CSS_VISIBLE_NO_CLIP,
            .css_len = &gcl,
            .grid_tracks = &gt,
        };
        gb_layout_node_id root = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &gs);

        /* Row 0: col0=40px, col1=25% of 400 = 100px, col2(1fr) has min-content 120px => freezes at
         * 120px! Remaining for col3(2fr) = 400 - 30(gaps) - 40 - 100 - 120 = 110px.
         * Baseline check: cell0 asc=18 h=24, cell1 asc=10 h=30 => row0 height = 18 + 20 = 38! */
        gb_layout_node_id cells[8];
        for (int i = 0; i < 8; ++i) {
            struct gb_layout_css_lengths cl = ly_test_default_css();
            struct gb_layout_node_spec cs = {
                .kind = GB_LAYOUT_KIND_LEAF_BOX,
                .visible = true,
                .css_len = &cl,
                .measure_f64_fn = ly_test_f64_leaf_cb,
            };
            if (i == 0) {
                cs.user_data =
                    (UINT64_C(18) << 48u) | (UINT64_C(24) << 32u) | (UINT64_C(20) << 16u) | 30u;
            } else if (i == 1) {
                cs.user_data =
                    (UINT64_C(10) << 48u) | (UINT64_C(30) << 32u) | (UINT64_C(20) << 16u) | 60u;
            } else if (i == 2) {
                cs.user_data =
                    (UINT64_C(12) << 48u) | (UINT64_C(20) << 32u) | (UINT64_C(120) << 16u) | 120u;
            } else if (i == 4) {
                /* Row 1 (40px explicit): align_self=STRETCH stretches auto-height cell to 40px */
                cs.has_align_self = true;
                cs.align_self = GB_LAYOUT_ALIGN_STRETCH;
                cs.user_data =
                    (UINT64_C(10) << 48u) | (UINT64_C(14) << 32u) | (UINT64_C(10) << 16u) | 20u;
            } else {
                cs.user_data =
                    (UINT64_C(12) << 48u) | (UINT64_C(16) << 32u) | (UINT64_C(10) << 16u) | 30u;
            }
            cells[i] = gb_layout_add_node(ctx, root, &cs);
        }
        CHECK(gb_layout_solve_cold_ex(ctx, 400.0, 200.0, 120));
        struct gb_layout_f64_box bc[8];
        for (int i = 0; i < 8; ++i) {
            CHECK(gb_layout_query_f64_box(ctx, cells[i], &bc[i]) && bc[i].visible);
        }
        CHECK(fabs(bc[0].width - 40.0) < 1e-9 && fabs(bc[1].width - 100.0) < 1e-9);
        CHECK(fabs(bc[2].width - 120.0) < 1e-9 && fabs(bc[3].width - 110.0) < 1e-9);
        /* Baseline alignment in row 0: y0 + 18 == y1 + 10 => y0=0, y1=8; row1 starts at 38 + 5 = 43
         */
        CHECK(fabs(bc[0].y - 0.0) < 1e-9 && fabs(bc[1].y - 8.0) < 1e-9);
        CHECK(fabs(bc[4].y - 43.0) < 1e-9 && fabs(bc[4].height - 40.0) < 1e-9);
        gb_layout_destroy(ctx);
    }
    {
        /* 36 implicit rows (> 32 stack threshold in ly_grid_resolve_tracks_f64) */
        struct gb_layout_ctx *ctx = gb_layout_create(64u);
        struct gb_layout_css_lengths gcl = ly_test_default_css();
        struct gb_layout_grid_tracks gt = {
            .col_count = 1u,
            .cols = {{.value = 1.0, .unit = GB_LAYOUT_TRACK_FR}},
        };
        struct gb_layout_node_spec gs = {
            .kind = GB_LAYOUT_KIND_CONTAINER,
            .axis = GB_LAYOUT_AXIS_GRID,
            .grid_cols = 1u,
            .visible = true,
            .css_len = &gcl,
            .grid_tracks = &gt,
        };
        gb_layout_node_id root = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &gs);
        gb_layout_node_id last = GB_LAYOUT_NO_NODE;
        for (int i = 0; i < 36; ++i) {
            struct gb_layout_css_lengths cl = ly_test_default_css();
            cl.units[GB_LAYOUT_SLOT_HEIGHT] = (uint8_t)GB_LAYOUT_LEN_PX;
            cl.values[GB_LAYOUT_SLOT_HEIGHT] = 10.0;
            struct gb_layout_node_spec cs = {
                .kind = GB_LAYOUT_KIND_LEAF_BOX,
                .visible = true,
                .css_flags = GB_LAYOUT_CSS_EXPLICIT_H,
                .css_len = &cl,
            };
            last = gb_layout_add_node(ctx, root, &cs);
        }
        CHECK(gb_layout_solve_cold_ex(ctx, 100.0, (double)NAN, 120));
        struct gb_layout_f64_box rb = {0}, lb = {0};
        CHECK(gb_layout_query_f64_box(ctx, root, &rb) && fabs(rb.height - 360.0) < 1e-9);
        CHECK(gb_layout_query_f64_box(ctx, last, &lb) && fabs(lb.y - 350.0) < 1e-9);
        gb_layout_destroy(ctx);
    }

    /* 3. OVERLAY baseline + grow>0 horizontal fill + stretch vertical fill + SCROLL max-content */
    {
        struct gb_layout_ctx *ctx = gb_layout_create(16u);
        struct gb_layout_css_lengths ocl = ly_test_default_css();
        struct gb_layout_node_spec os = {
            .kind = GB_LAYOUT_KIND_CONTAINER,
            .axis = GB_LAYOUT_AXIS_OVERLAY,
            .align_cross = GB_LAYOUT_ALIGN_BASELINE,
            .visible = true,
            .css_len = &ocl,
        };
        gb_layout_node_id root = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &os);

        struct gb_layout_css_lengths c0l = ly_test_default_css();
        c0l.grow_f64 = 1.0; /* horizontal fill to 200px */
        struct gb_layout_node_spec c0s = {
            .kind = GB_LAYOUT_KIND_LEAF_BOX,
            .visible = true,
            .user_data =
                (UINT64_C(20) << 48u) | (UINT64_C(26) << 32u) | (UINT64_C(10) << 16u) | 40u,
            .css_len = &c0l,
            .measure_f64_fn = ly_test_f64_leaf_cb,
        };
        gb_layout_node_id c0 = gb_layout_add_node(ctx, root, &c0s);

        struct gb_layout_css_lengths c1l = ly_test_default_css();
        struct gb_layout_node_spec c1s = {
            .kind = GB_LAYOUT_KIND_LEAF_BOX,
            .visible = true,
            .user_data =
                (UINT64_C(12) << 48u) | (UINT64_C(18) << 32u) | (UINT64_C(10) << 16u) | 50u,
            .css_len = &c1l,
            .measure_f64_fn = ly_test_f64_leaf_cb,
        };
        gb_layout_node_id c1 = gb_layout_add_node(ctx, root, &c1s);

        struct gb_layout_css_lengths c2l = ly_test_default_css();
        struct gb_layout_node_spec c2s = {
            .kind = GB_LAYOUT_KIND_LEAF_BOX,
            .has_align_self = true,
            .align_self = GB_LAYOUT_ALIGN_STRETCH,
            .visible = true,
            .user_data =
                (UINT64_C(10) << 48u) | (UINT64_C(12) << 32u) | (UINT64_C(10) << 16u) | 30u,
            .css_len = &c2l,
            .measure_f64_fn = ly_test_f64_leaf_cb,
        };
        gb_layout_node_id c2 = gb_layout_add_node(ctx, root, &c2s);

        CHECK(gb_layout_solve_cold_ex(ctx, 200.0, 80.0, 120));
        struct gb_layout_f64_box b0 = {0}, b1 = {0}, b2 = {0};
        CHECK(gb_layout_query_f64_box(ctx, c0, &b0) && fabs(b0.width - 200.0) < 1e-9 &&
              fabs(b0.y - 0.0) < 1e-9);
        CHECK(gb_layout_query_f64_box(ctx, c1, &b1) && fabs(b1.width - 50.0) < 1e-9 &&
              fabs(b1.y - 8.0) < 1e-9);
        CHECK(gb_layout_query_f64_box(ctx, c2, &b2) && fabs(b2.height - 80.0) < 1e-9);
        gb_layout_destroy(ctx);
    }

    /* 4. Zero hot-path allocation overhead when sparse CSS/Grid is unused (and 0 ext_state with
     *    VISIBLE_NO_CLIP) */
    {
        struct gb_layout_ctx *ctx = gb_layout_create(128u);
        struct gb_layout_node_spec rs = {
            .kind = GB_LAYOUT_KIND_CONTAINER, .axis = GB_LAYOUT_AXIS_ROW, .visible = true};
        gb_layout_node_id root = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &rs);
        for (int i = 0; i < 64; ++i) {
            struct gb_layout_node_spec bx = spec_box(10, 20, 40, 24, 0.0f, 1.0f, 0);
            CHECK(gb_layout_add_node(ctx, root, &bx) != GB_LAYOUT_NO_NODE);
        }
        CHECK(gb_layout_solve_cold(ctx, 1920, 32, 120));
        struct gb_layout_memory_stats ms = {0};
        gb_layout_query_memory(ctx, &ms);
        CHECK(ms.retained_arena_bytes < 32768u && ms.tracked_alloc_bytes < 32768u);
        CHECK(gb_layout_last_solve_error(ctx, nullptr) == 0);
        gb_layout_destroy(ctx);

        /* Adding VISIBLE_NO_CLIP allocates only css_pool/h_css_idx (0 ext_state / 0 len_pool) */
        struct gb_layout_ctx *ctx2 = gb_layout_create(128u);
        rs.css_flags = GB_LAYOUT_CSS_VISIBLE_NO_CLIP;
        gb_layout_node_id root2 = gb_layout_add_node(ctx2, GB_LAYOUT_NO_NODE, &rs);
        for (int i = 0; i < 64; ++i) {
            struct gb_layout_node_spec bx = spec_box(10, 20, 40, 24, 0.0f, 1.0f, 0);
            CHECK(gb_layout_add_node(ctx2, root2, &bx) != GB_LAYOUT_NO_NODE);
        }
        CHECK(gb_layout_solve_cold(ctx2, 1920, 32, 120));
        struct gb_layout_memory_stats ms2 = {0};
        gb_layout_query_memory(ctx2, &ms2);
        CHECK(ms2.tracked_alloc_bytes <= ms.tracked_alloc_bytes + 3072u);
        gb_layout_destroy(ctx2);
    }
}

static void test_verifier_unified_audit_regressions(void)
{
    /* Regression #2: gb_layout_set_css_lengths on baked ctx clears fast-path flags on self+parent,
     * preserves default SCROLL_Y on AXIS_SCROLL, and handles child css_len in Sweep 1/2. */
    {
        struct gb_layout_ctx *ctx = gb_layout_create(32u);
        struct gb_layout_node_spec rs = {
            .kind = GB_LAYOUT_KIND_CONTAINER, .axis = GB_LAYOUT_AXIS_ROW, .visible = true};
        struct gb_layout_node_spec cs = {
            .kind = GB_LAYOUT_KIND_CONTAINER, .axis = GB_LAYOUT_AXIS_COL, .visible = true};
        struct gb_layout_node_spec ls = spec_box(40, 40, 40, 25, 0.0f, 0.0f, 0);
        gb_layout_node_id root = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &rs);
        gb_layout_node_id col = gb_layout_add_node(ctx, root, &cs);
        gb_layout_node_id leaf = gb_layout_add_node(ctx, col, &ls);
        CHECK(leaf != GB_LAYOUT_NO_NODE);
        CHECK(gb_layout_solve_cold(ctx, 200, 100, 120));
        struct gb_layout_node_out out = {0};
        CHECK(gb_layout_query_node(ctx, col, &out) && out.phys.x1 - out.phys.x0 == 40 &&
              out.phys.y1 - out.phys.y0 == 25);

        struct gb_layout_css_lengths cl50 = ly_test_default_css();
        cl50.units[GB_LAYOUT_SLOT_WIDTH] = (uint8_t)GB_LAYOUT_LEN_PERCENT;
        cl50.values[GB_LAYOUT_SLOT_WIDTH] = 50.0;
        CHECK(gb_layout_set_css_lengths(ctx, col, &cl50, GB_LAYOUT_CSS_NONE));
        CHECK(gb_layout_solve_incremental(ctx, 200, 100, 120));
        struct gb_layout_f64_box fb = {0};
        CHECK(gb_layout_query_f64_box(ctx, col, &fb) && fabs(fb.width - 100.0) < 1e-9 &&
              fabs(fb.height - 25.0) < 1e-9);

        struct gb_layout_css_lengths cl_auto = ly_test_default_css();
        CHECK(gb_layout_set_css_lengths(ctx, col, &cl_auto, GB_LAYOUT_CSS_NONE));
        CHECK(gb_layout_solve_incremental(ctx, 200, 100, 120));
        CHECK(gb_layout_query_f64_box(ctx, col, &fb) && fabs(fb.width - 40.0) < 1e-9 &&
              fabs(fb.height - 25.0) < 1e-9);
        gb_layout_destroy(ctx);
    }

    /* Regression #2b: AXIS_SCROLL preserves default SCROLL_Y after gb_layout_set_css_lengths(_, 0)
     * and ROW parent with GRID child (no css_len on ROW) dispatches CSS/f64 in Sweep 1/2. */
    {
        struct gb_layout_ctx *ctx = gb_layout_create(32u);
        struct gb_layout_node_spec ss = {
            .kind = GB_LAYOUT_KIND_CONTAINER, .axis = GB_LAYOUT_AXIS_SCROLL, .visible = true};
        struct gb_layout_node_spec tall = spec_box(40, 40, 40, 200, 0.0f, 0.0f, 0);
        gb_layout_node_id sroot = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &ss);
        CHECK(gb_layout_add_node(ctx, sroot, &tall) != GB_LAYOUT_NO_NODE);
        CHECK(gb_layout_solve_cold(ctx, 100, 80, 120));
        struct gb_layout_css_lengths cl = ly_test_default_css();
        CHECK(gb_layout_set_css_lengths(ctx, sroot, &cl, GB_LAYOUT_CSS_NONE));
        CHECK(gb_layout_solve_incremental(ctx, 100, 80, 120));
        double smax[2] = {0};
        CHECK(gb_layout_query_scroll_f64(ctx, sroot, smax) && fabs(smax[1] - 120.0) < 1e-9);
        gb_layout_destroy(ctx);
    }

    /* Regression #3: Container child in COL preserves true nat_h and shrinks below explicit height
     */
    {
        struct gb_layout_ctx *ctx = gb_layout_create(32u);
        struct gb_layout_css_lengths rcl = ly_test_default_css();
        struct gb_layout_node_spec rs = {.kind = GB_LAYOUT_KIND_CONTAINER,
                                         .axis = GB_LAYOUT_AXIS_COL,
                                         .visible = true,
                                         .css_len = &rcl};
        gb_layout_node_id root = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &rs);

        struct gb_layout_css_lengths c1l = ly_test_default_css();
        c1l.units[GB_LAYOUT_SLOT_HEIGHT] = (uint8_t)GB_LAYOUT_LEN_PX;
        c1l.values[GB_LAYOUT_SLOT_HEIGHT] = 80.0;
        c1l.shrink_f64 = 1.0;
        struct gb_layout_node_spec c1s = {.kind = GB_LAYOUT_KIND_CONTAINER,
                                          .axis = GB_LAYOUT_AXIS_COL,
                                          .visible = true,
                                          .shrink_weight = 1.0f,
                                          .css_flags = GB_LAYOUT_CSS_EXPLICIT_H,
                                          .css_len = &c1l};
        gb_layout_node_id c1 = gb_layout_add_node(ctx, root, &c1s);

        struct gb_layout_css_lengths il = ly_test_default_css();
        il.units[GB_LAYOUT_SLOT_HEIGHT] = (uint8_t)GB_LAYOUT_LEN_PX;
        il.values[GB_LAYOUT_SLOT_HEIGHT] = 20.0;
        struct gb_layout_node_spec is = {.kind = GB_LAYOUT_KIND_LEAF_BOX,
                                         .visible = true,
                                         .css_flags = GB_LAYOUT_CSS_EXPLICIT_H,
                                         .css_len = &il};
        CHECK(gb_layout_add_node(ctx, c1, &is) != GB_LAYOUT_NO_NODE);

        struct gb_layout_css_lengths c2l = ly_test_default_css();
        c2l.units[GB_LAYOUT_SLOT_HEIGHT] = (uint8_t)GB_LAYOUT_LEN_PX;
        c2l.values[GB_LAYOUT_SLOT_HEIGHT] = 30.0;
        c2l.shrink_f64 = 0.0;
        struct gb_layout_node_spec c2s = {.kind = GB_LAYOUT_KIND_LEAF_BOX,
                                          .visible = true,
                                          .shrink_weight = 0.0f,
                                          .css_flags = GB_LAYOUT_CSS_EXPLICIT_H,
                                          .css_len = &c2l};
        gb_layout_node_id c2 = gb_layout_add_node(ctx, root, &c2s);

        CHECK(gb_layout_solve_cold_ex(ctx, 100.0, 60.0, 120));
        struct gb_layout_f64_box b1 = {0}, b2 = {0};
        CHECK(gb_layout_query_f64_box(ctx, c1, &b1) && fabs(b1.height - 30.0) < 1e-9);
        CHECK(gb_layout_query_f64_box(ctx, c2, &b2) && fabs(b2.height - 30.0) < 1e-9 &&
              fabs(b2.y - 30.0) < 1e-9);
        gb_layout_destroy(ctx);
    }

    /* Regression #4: SHIFT_SLICE (ly_rigid_translate_slice) preserves VISIBLE_NO_CLIP &
     * BORDER_CLIP, and scale change uses current scale_120 (not stale prev_scale_120). */
    {
        struct gb_layout_ctx *ctx = gb_layout_create(32u);
        struct gb_layout_node_spec rs = {.kind = GB_LAYOUT_KIND_CONTAINER,
                                         .axis = GB_LAYOUT_AXIS_ROW,
                                         .visible = true,
                                         .css_flags = GB_LAYOUT_CSS_VISIBLE_NO_CLIP};
        gb_layout_node_id root = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &rs);
        struct gb_layout_node_spec sp = spec_box(50, 50, 50, 40, 0.0f, 0.0f, 0);
        gb_layout_node_id spacer = gb_layout_add_node(ctx, root, &sp);

        struct gb_layout_node_spec vnc = {
            .kind = GB_LAYOUT_KIND_CONTAINER,
            .axis = GB_LAYOUT_AXIS_ROW,
            .visible = true,
            .min_w = 40,
            .pref_w = 40,
            .max_w = 40,
            .min_h = 40,
            .pref_h = 40,
            .max_h = 40,
            .css_flags = GB_LAYOUT_CSS_VISIBLE_NO_CLIP | GB_LAYOUT_CSS_FLEX_OVERFLOW |
                         GB_LAYOUT_CSS_EXPLICIT_W | GB_LAYOUT_CSS_EXPLICIT_H};
        gb_layout_node_id box = gb_layout_add_node(ctx, root, &vnc);
        struct gb_layout_node_spec ov_leaf = spec_box(100, 100, 100, 40, 0.0f, 0.0f, 0);
        gb_layout_node_id leaf = gb_layout_add_node(ctx, box, &ov_leaf);

        struct gb_layout_css_lengths bcl = ly_test_default_css();
        bcl.units[GB_LAYOUT_SLOT_WIDTH] = (uint8_t)GB_LAYOUT_LEN_PX;
        bcl.values[GB_LAYOUT_SLOT_WIDTH] = 40.0;
        bcl.units[GB_LAYOUT_SLOT_HEIGHT] = (uint8_t)GB_LAYOUT_LEN_PX;
        bcl.values[GB_LAYOUT_SLOT_HEIGHT] = 40.0;
        bcl.border[0] = bcl.border[1] = bcl.border[2] = bcl.border[3] = 4.0;
        struct gb_layout_node_spec bcs = {.kind = GB_LAYOUT_KIND_CONTAINER,
                                          .axis = GB_LAYOUT_AXIS_ROW,
                                          .visible = true,
                                          .css_flags = GB_LAYOUT_CSS_BORDER_CLIP |
                                                       GB_LAYOUT_CSS_EXPLICIT_W |
                                                       GB_LAYOUT_CSS_EXPLICIT_H,
                                          .css_len = &bcl};
        gb_layout_node_id bclip = gb_layout_add_node(ctx, root, &bcs);
        struct gb_layout_css_lengths bcl_ch = ly_test_default_css();
        bcl_ch.units[GB_LAYOUT_SLOT_WIDTH] = (uint8_t)GB_LAYOUT_LEN_PX;
        bcl_ch.values[GB_LAYOUT_SLOT_WIDTH] = 60.0;
        bcl_ch.units[GB_LAYOUT_SLOT_HEIGHT] = (uint8_t)GB_LAYOUT_LEN_PX;
        bcl_ch.values[GB_LAYOUT_SLOT_HEIGHT] = 40.0;
        struct gb_layout_node_spec bc_leaf_s = {.kind = GB_LAYOUT_KIND_LEAF_BOX,
                                                .visible = true,
                                                .css_flags = GB_LAYOUT_CSS_EXPLICIT_W |
                                                             GB_LAYOUT_CSS_EXPLICIT_H,
                                                .css_len = &bcl_ch};
        gb_layout_node_id bc_leaf = gb_layout_add_node(ctx, bclip, &bc_leaf_s);

        CHECK(gb_layout_solve_cold_ex(ctx, 300.0, 40.0, 120));
        struct gb_layout_node_out lo = {0}, bco = {0};
        CHECK(gb_layout_query_node(ctx, leaf, &lo) && lo.clip.x0 == 50 && lo.clip.x1 == 150);
        CHECK(gb_layout_query_node(ctx, bc_leaf, &bco) && bco.clip.x0 == 94 && bco.clip.x1 == 126);

        /* Shift spacer +30px: triggers SHIFT_SLICE on box(VISIBLE_NO_CLIP) and bclip(BORDER_CLIP)
         */
        CHECK(gb_layout_set_pref_width_lpx(ctx, spacer, 80, false));
        CHECK(gb_layout_solve_incremental_ex(ctx, 300.0, 40.0, 120));
        CHECK(gb_layout_query_node(ctx, leaf, &lo) && lo.clip.x0 == 80 && lo.clip.x1 == 180);
        CHECK(gb_layout_query_node(ctx, bc_leaf, &bco) && bco.clip.x0 == 124 && bco.clip.x1 == 156);

        /* Scale change 1x -> 1.5x (180/120): BORDER_CLIP scissor uses current scale_120=180 */
        CHECK(gb_layout_solve_incremental_ex(ctx, 300.0, 40.0, 180));
        CHECK(gb_layout_query_node(ctx, leaf, &lo) && lo.clip.x0 == 120 && lo.clip.x1 == 270);
        CHECK(gb_layout_query_node(ctx, bc_leaf, &bco) && bco.clip.x0 == 186 && bco.clip.x1 == 234);
        gb_layout_destroy(ctx);
    }

    /* Regression #5: ly_layout_op_css_f64 does NOT elide VIEW_THAT_FITS or CSS_ELLIPSIS children */
    {
        struct gb_layout_ctx *ctx = gb_layout_create(32u);
        struct gb_layout_css_lengths rcl = ly_test_default_css();
        rcl.units[GB_LAYOUT_SLOT_WIDTH] = (uint8_t)GB_LAYOUT_LEN_PERCENT;
        rcl.values[GB_LAYOUT_SLOT_WIDTH] = 100.0;
        struct gb_layout_node_spec rs = {.kind = GB_LAYOUT_KIND_CONTAINER,
                                         .axis = GB_LAYOUT_AXIS_ROW,
                                         .visible = true,
                                         .css_flags = GB_LAYOUT_ELIDE_LAST_FIRST,
                                         .css_len = &rcl};
        gb_layout_node_id root = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &rs);

        struct gb_layout_css_lengths b0l = ly_test_default_css();
        b0l.units[GB_LAYOUT_SLOT_WIDTH] = (uint8_t)GB_LAYOUT_LEN_PX;
        b0l.values[GB_LAYOUT_SLOT_WIDTH] = 80.0;
        b0l.shrink_f64 = 0.0;
        struct gb_layout_node_spec b0s = {.kind = GB_LAYOUT_KIND_LEAF_BOX,
                                          .visible = true,
                                          .css_flags = GB_LAYOUT_CSS_EXPLICIT_W,
                                          .css_len = &b0l};
        CHECK(gb_layout_add_node(ctx, root, &b0s) != GB_LAYOUT_NO_NODE);

        struct gb_layout_node_spec vtf_s = {.kind = GB_LAYOUT_KIND_VIEW_THAT_FITS,
                                            .axis = GB_LAYOUT_AXIS_ROW,
                                            .shrink_weight = 1.0f,
                                            .visible = true};
        gb_layout_node_id vtf = gb_layout_add_node(ctx, root, &vtf_s);
        struct gb_layout_node_spec v0s = spec_box(60, 60, 60, 20, 0.0f, 0.0f, 0);
        struct gb_layout_node_spec v1s = spec_box(15, 15, 15, 20, 0.0f, 0.0f, 0);
        CHECK(gb_layout_add_node(ctx, vtf, &v0s) != GB_LAYOUT_NO_NODE);
        gb_layout_node_id v1 = gb_layout_add_node(ctx, vtf, &v1s);

        CHECK(gb_layout_solve_cold_ex(ctx, 90.0, 40.0, 120));
        struct gb_layout_node_out vo = {0}, v1o = {0};
        CHECK(gb_layout_query_node(ctx, vtf, &vo) && vo.visible);
        CHECK(gb_layout_query_node(ctx, v1, &v1o) && v1o.visible);
        gb_layout_destroy(ctx);
    }
    {
        /* CSS_ELLIPSIS alone must NOT trigger child elision */
        struct gb_layout_ctx *ctx = gb_layout_create(16u);
        struct gb_layout_css_lengths rcl = ly_test_default_css();
        rcl.units[GB_LAYOUT_SLOT_WIDTH] = (uint8_t)GB_LAYOUT_LEN_PERCENT;
        rcl.values[GB_LAYOUT_SLOT_WIDTH] = 100.0;
        struct gb_layout_node_spec rs = {.kind = GB_LAYOUT_KIND_CONTAINER,
                                         .axis = GB_LAYOUT_AXIS_ROW,
                                         .visible = true,
                                         .css_flags = GB_LAYOUT_CSS_ELLIPSIS,
                                         .css_len = &rcl};
        gb_layout_node_id root = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &rs);
        struct gb_layout_node_spec c0 = spec_box(70, 70, 70, 20, 0.0f, 0.0f, 0);
        struct gb_layout_node_spec c1 = spec_box(50, 50, 50, 20, 0.0f, 0.0f, 0);
        c1.variant_count = 2u;
        c1.variants[0] =
            (struct gb_layout_variant_step){.main_lpx = 50, .cross_lpx = 20, .visible = true};
        c1.variants[1] =
            (struct gb_layout_variant_step){.main_lpx = 0, .cross_lpx = 0, .visible = false};
        CHECK(gb_layout_add_node(ctx, root, &c0) != GB_LAYOUT_NO_NODE);
        gb_layout_node_id n1 = gb_layout_add_node(ctx, root, &c1);
        CHECK(gb_layout_solve_cold_ex(ctx, 90.0, 40.0, 120));
        struct gb_layout_node_out o1 = {0};
        CHECK(gb_layout_query_node(ctx, n1, &o1) && o1.visible);
        gb_layout_destroy(ctx);
    }

    /* Regression #6: Rigid translation via ly_place_or_coalesce_child shifts grandchildren f64 */
    {
        struct gb_layout_ctx *ctx = gb_layout_create(32u);
        struct gb_layout_node_spec root_s = {
            .kind = GB_LAYOUT_KIND_BAR_TRIBAND, .axis = GB_LAYOUT_AXIS_ROW, .visible = true};
        gb_layout_node_id root = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &root_s);

        struct gb_layout_node_spec b_s = {
            .kind = GB_LAYOUT_KIND_CONTAINER, .axis = GB_LAYOUT_AXIS_ROW, .visible = true};
        b_s.band = GB_LAYOUT_BAND_START;
        gb_layout_node_id bs = gb_layout_add_node(ctx, root, &b_s);
        struct gb_layout_node_spec sl = spec_box(30, 30, 30, 20, 0.0f, 0.0f, 0);
        CHECK(gb_layout_add_node(ctx, bs, &sl) != GB_LAYOUT_NO_NODE);

        b_s.band = GB_LAYOUT_BAND_CENTER;
        gb_layout_node_id bc = gb_layout_add_node(ctx, root, &b_s);
        struct gb_layout_node_spec cl_box = spec_box(20, 40, 40, 20, 0.0f, 1.0f, 0);
        CHECK(gb_layout_add_node(ctx, bc, &cl_box) != GB_LAYOUT_NO_NODE);

        b_s.band = GB_LAYOUT_BAND_END;
        gb_layout_node_id be = gb_layout_add_node(ctx, root, &b_s);
        struct gb_layout_css_lengths ml = ly_test_default_css();
        ml.units[GB_LAYOUT_SLOT_WIDTH] = (uint8_t)GB_LAYOUT_LEN_PX;
        ml.values[GB_LAYOUT_SLOT_WIDTH] = 50.0;
        ml.values[GB_LAYOUT_SLOT_PAD_L] = 1.0;
        struct gb_layout_node_spec ms = {.kind = GB_LAYOUT_KIND_CONTAINER,
                                         .axis = GB_LAYOUT_AXIS_ROW,
                                         .visible = true,
                                         .pad_l = 1,
                                         .min_w = 50,
                                         .pref_w = 50,
                                         .max_w = 50,
                                         .css_flags = GB_LAYOUT_CSS_EXPLICIT_W,
                                         .css_len = &ml};
        gb_layout_node_id m = gb_layout_add_node(ctx, be, &ms);
        struct gb_layout_css_lengths gl = ly_test_default_css();
        gl.units[GB_LAYOUT_SLOT_WIDTH] = (uint8_t)GB_LAYOUT_LEN_PX;
        gl.values[GB_LAYOUT_SLOT_WIDTH] = 20.0;
        struct gb_layout_node_spec gs = {.kind = GB_LAYOUT_KIND_LEAF_BOX,
                                         .visible = true,
                                         .min_w = 20,
                                         .pref_w = 20,
                                         .max_w = 20,
                                         .min_h = 20,
                                         .pref_h = 20,
                                         .css_flags = GB_LAYOUT_CSS_EXPLICIT_W,
                                         .css_len = &gl};
        gb_layout_node_id g = gb_layout_add_node(ctx, m, &gs);

        /* Tight joint solve at W=120 then resize to W=130 (shifts M and grandchild G by +10) */
        CHECK(gb_layout_solve_cold_ex(ctx, 120.0, 32.0, 120));
        struct gb_layout_f64_box fg0 = {0};
        struct gb_layout_node_out og0 = {0};
        CHECK(gb_layout_query_f64_box(ctx, g, &fg0) && gb_layout_query_node(ctx, g, &og0));
        CHECK(fabs(fg0.x - (double)og0.phys.x0) < 1e-9);

        CHECK(gb_layout_solve_incremental_ex(ctx, 130.0, 32.0, 120));
        struct gb_layout_f64_box fg1 = {0};
        struct gb_layout_node_out og1 = {0};
        CHECK(gb_layout_query_f64_box(ctx, g, &fg1) && gb_layout_query_node(ctx, g, &og1));
        CHECK(og1.phys.x0 == og0.phys.x0 + 10);
        CHECK(fabs(fg1.x - (double)og1.phys.x0) < 1e-9);
        gb_layout_destroy(ctx);
    }

    /* Regression #8b: Huge negative margin (-1e308) overflows via ly_f64_number => -ERANGE (not
     * -EINVAL) */
    {
        struct gb_layout_ctx *ctx = gb_layout_create(16u);
        struct gb_layout_css_lengths rcl = ly_test_default_css();
        struct gb_layout_node_spec rs = {.kind = GB_LAYOUT_KIND_CONTAINER,
                                         .axis = GB_LAYOUT_AXIS_ROW,
                                         .visible = true,
                                         .css_len = &rcl};
        gb_layout_node_id root = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &rs);

        struct gb_layout_css_lengths cl = ly_test_default_css();
        cl.values[GB_LAYOUT_SLOT_MAR_L] = -1e308;
        cl.values[GB_LAYOUT_SLOT_MAR_R] = -1e308;
        struct gb_layout_node_spec cs = {
            .kind = GB_LAYOUT_KIND_LEAF_BOX, .visible = true, .css_len = &cl};
        CHECK(gb_layout_add_node(ctx, root, &cs) != GB_LAYOUT_NO_NODE);

        CHECK(!gb_layout_solve_cold_ex(ctx, 1e308, 40.0, 120));
        CHECK(gb_layout_last_solve_error(ctx, nullptr) == -ERANGE);
        gb_layout_destroy(ctx);
    }
}

int main(void)
{
    test_inv_a_center_lock();
    test_inv_b_push_and_tier_shrink();
    test_inv_c_non_overlap_zero_width();
    test_inv_d_priority_and_hysteresis();
    test_inv_e_fractional_zero_seam();
    test_inv_f_incremental_and_firewalls();
    test_inv_g_vertical_and_rtl();
    test_inv_h_extreme_depth_and_bounds();
    test_inv_i_live_dynamic_topology();
    test_inv_j_deep_hfw_and_variant_cross();
    test_inv_k_wayland_consumers_and_widening();
    test_inv_l_fault_quarantine();
    test_differential_fuzzer_1000();
    test_bugfix_1_reorder_no_ops_corruption();
    test_bugfix_2_incremental_root_visible();
    test_bugfix_3_iterative_hfw_depth_2000_and_nested_triband();
    test_bugfix_4_fast_general_consistency_and_reset_epoch();
    test_bugfix_5_and_6_ancestor_clips_and_input_regions();
    test_css_extensions();
    test_gaybar_hooks_f64_and_budget();
    test_simd_tier_bit_exact_parity();
    test_verifier_f1_solve_items_1d_scratch_ord_no_overflow();
    test_verifier_f2_fail_cap_wide_free_head_clean();
    test_verifier_f3_hfw_stack_growth_exact_cap();
    test_verifier_f4_query_intrinsic_and_hit_test_preserve_topo_and_fresh_env();
    test_verifier_f5_fw_fixed_persists_across_rebake();
    test_verifier_f6_triband_css_elide_last_first_and_clip();
    test_verifier_f7_triband_duplicate_band_role();
    test_verifier_f8_ancestor_clip_and_damage_consistency();
    test_verifier_f9_ubsan_overflow_boundaries();
    test_verifier_f10_phantom_empty_band_and_vtf_last_hidden();
    test_unified_sparse_css_grid_overlay_scroll();
    test_verifier_unified_audit_regressions();
    printf("layout_suite_test: ALL PASS\n");
    return 0;
}
