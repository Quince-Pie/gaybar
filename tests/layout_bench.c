/*
 * Gaybar Native Layout Engine Benchmark Harness (`tests/layout_bench.c`)
 *
 * Run pinned on an isolated core, e.g.:
 *   taskset -c 0 ./build/clang-mold-release/tests/layout_bench
 */

#include "scene/layout.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static uint64_t now_ns(void)
{
    struct timespec ts;
    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a;
    uint64_t y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static uint64_t sm64(uint64_t *state)
{
    uint64_t z = (*state += UINT64_C(0x9E3779B97F4A7C15));
    z = (z ^ (z >> 30u)) * UINT64_C(0xBF58476D1CE4E5B9);
    z = (z ^ (z >> 27u)) * UINT64_C(0x94D049BB133111EB);
    return z ^ (z >> 31u);
}

static struct gb_layout_node_spec mk_row(int16_t px, int16_t py, int16_t gap, int16_t prio,
                                         enum gb_layout_firewall fw, bool inter)
{
    return (struct gb_layout_node_spec){
        .kind = GB_LAYOUT_KIND_CONTAINER,
        .axis = GB_LAYOUT_AXIS_ROW,
        .dir = GB_LAYOUT_DIR_LTR,
        .align_cross = GB_LAYOUT_ALIGN_CENTER,
        .firewall = fw,
        .visible = true,
        .interactive = inter,
        .pad_l = px,
        .pad_r = px,
        .pad_t = py,
        .pad_b = py,
        .gap = gap,
        .min_h = 24,
        .pref_h = 28,
        .max_h = 36,
        .max_w = GB_LAYOUT_UNBOUNDED_LPX,
        .shrink_weight = 1.0f,
        .priority = prio,
    };
}

static struct gb_layout_node_spec mk_col(int16_t px, int16_t py, int16_t gap, int16_t prio)
{
    struct gb_layout_node_spec s = mk_row(px, py, gap, prio, GB_LAYOUT_FW_NONE, false);
    s.axis = GB_LAYOUT_AXIS_COL;
    s.align_cross = GB_LAYOUT_ALIGN_STRETCH;
    return s;
}

static struct gb_layout_node_spec mk_icon(int32_t w, int32_t h, int16_t prio)
{
    return (struct gb_layout_node_spec){
        .kind = GB_LAYOUT_KIND_LEAF_BOX,
        .visible = true,
        .min_w = w,
        .pref_w = w,
        .max_w = w,
        .min_h = h,
        .pref_h = h,
        .max_h = h,
        .shrink_weight = 0.0f,
        .baseline_lpx = (int16_t)(h - 3),
        .priority = prio,
    };
}

static struct gb_layout_node_spec mk_text(uint16_t glyphs, uint8_t adv, int32_t min_w, float shrink,
                                          int16_t prio, bool tab, enum gb_layout_firewall fw)
{
    int32_t w = (int32_t)glyphs * (int32_t)adv;
    return (struct gb_layout_node_spec){
        .kind = GB_LAYOUT_KIND_LEAF_TEXT,
        .firewall = fw,
        .visible = true,
        .min_w = (min_w >= 0) ? min_w : w,
        .pref_w = w,
        .max_w = w,
        .min_h = 16,
        .pref_h = 18,
        .max_h = 22,
        .shrink_weight = shrink,
        .baseline_lpx = 14,
        .priority = prio,
        .text_glyphs = glyphs,
        .glyph_adv_lpx = adv,
        .line_h_lpx = 18,
        .text_tabular = tab,
    };
}

typedef struct {
    gb_layout_node_id clock_text;
    gb_layout_node_id cpu_text;
    gb_layout_node_id net_up_text;
    gb_layout_node_id net_down_text;
    gb_layout_node_id win_title_text;
    gb_layout_node_id revealer_box;
    gb_layout_node_id ws_pills[10];
} BarHandles;

static void build_bar_120(struct gb_layout_ctx *ctx, BarHandles *bh)
{
    struct gb_layout_node_spec root = mk_row(8, 4, 12, 100, GB_LAYOUT_FW_NONE, false);
    root.kind = GB_LAYOUT_KIND_BAR_TRIBAND;
    root.pref_w = 3840;
    root.max_w = 3840;
    root.min_h = 36;
    root.pref_h = 36;
    root.max_h = 36;
    gb_layout_node_id rid = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &root);

    struct gb_layout_node_spec b0 = mk_row(0, 0, 8, 80, GB_LAYOUT_FW_NONE, false);
    b0.band = GB_LAYOUT_BAND_START;
    gb_layout_node_id s_id = gb_layout_add_node(ctx, rid, &b0);
    struct gb_layout_node_spec b1 = mk_row(0, 0, 10, 95, GB_LAYOUT_FW_NONE, false);
    b1.band = GB_LAYOUT_BAND_CENTER;
    gb_layout_node_id c_id = gb_layout_add_node(ctx, rid, &b1);
    struct gb_layout_node_spec b2 = mk_row(0, 0, 8, 85, GB_LAYOUT_FW_NONE, false);
    b2.band = GB_LAYOUT_BAND_END;
    gb_layout_node_id e_id = gb_layout_add_node(ctx, rid, &b2);

    /* START (42 nodes) */
    struct gb_layout_node_spec lch = mk_row(8, 4, 0, 100, GB_LAYOUT_FW_FIXED, true);
    lch.min_w = lch.pref_w = lch.max_w = 32;
    gb_layout_node_id lid = gb_layout_add_node(ctx, s_id, &lch);
    struct gb_layout_node_spec ic16 = mk_icon(16, 16, 100);
    gb_layout_add_node(ctx, lid, &ic16);

    struct gb_layout_node_spec wss = mk_row(4, 2, 4, 90, GB_LAYOUT_FW_NONE, false);
    gb_layout_node_id wsid = gb_layout_add_node(ctx, s_id, &wss);
    for (int i = 0; i < 10; ++i) {
        bool act = (i == 0);
        struct gb_layout_node_spec p =
            mk_row(6, 2, 4, (int16_t)(act ? 95 : 65), GB_LAYOUT_FW_NONE, true);
        p.min_w = 22;
        p.pref_w = act ? 44 : 26;
        p.max_w = 48;
        p.shrink_weight = act ? 0.0f : 0.5f;
        gb_layout_node_id pid = gb_layout_add_node(ctx, wsid, &p);
        bh->ws_pills[i] = pid;
        struct gb_layout_node_spec t =
            mk_text(act ? 2u : 1u, 7u, 7, 0.0f, 90, true, GB_LAYOUT_FW_NONE);
        gb_layout_add_node(ctx, pid, &t);
        struct gb_layout_node_spec d = mk_icon(6, 6, 70);
        gb_layout_add_node(ctx, pid, &d);
    }

    struct gb_layout_node_spec wp = mk_row(10, 4, 6, 20, GB_LAYOUT_FW_HYSTERESIS, true);
    wp.pref_w = 240;
    wp.max_w = 420;
    wp.shrink_weight = 4.0f;
    wp.hysteresis_lpx = 12;
    wp.variant_count = 4u;
    wp.variants[0] = (struct gb_layout_variant_step){240, 28, true};
    wp.variants[1] = (struct gb_layout_variant_step){140, 28, true};
    wp.variants[2] = (struct gb_layout_variant_step){36, 28, true};
    wp.variants[3] = (struct gb_layout_variant_step){0, 28, false};
    gb_layout_node_id wid = gb_layout_add_node(ctx, s_id, &wp);
    gb_layout_add_node(ctx, wid, &ic16);
    struct gb_layout_node_spec wt = mk_text(28u, 7u, 28, 4.0f, 20, false, GB_LAYOUT_FW_NONE);
    bh->win_title_text = gb_layout_add_node(ctx, wid, &wt);

    struct gb_layout_node_spec rev = mk_row(6, 2, 6, 15, GB_LAYOUT_FW_ISOLATED, true);
    rev.pref_w = 96;
    rev.max_w = 160;
    rev.shrink_weight = 2.0f;
    rev.variant_count = 2u;
    rev.variants[0] = (struct gb_layout_variant_step){96, 28, true};
    rev.variants[1] = (struct gb_layout_variant_step){0, 28, false};
    bh->revealer_box = gb_layout_add_node(ctx, s_id, &rev);
    struct gb_layout_node_spec ic14 = mk_icon(14, 14, 15);
    for (int i = 0; i < 5; ++i) {
        gb_layout_add_node(ctx, bh->revealer_box, &ic14);
    }

    /* CENTER (26 nodes) */
    struct gb_layout_node_spec mp = mk_row(10, 3, 8, 30, GB_LAYOUT_FW_HYSTERESIS, true);
    mp.hysteresis_lpx = 16;
    mp.variant_count = 4u;
    mp.variants[0] = (struct gb_layout_variant_step){260, 28, true};
    mp.variants[1] = (struct gb_layout_variant_step){164, 28, true};
    mp.variants[2] = (struct gb_layout_variant_step){44, 28, true};
    mp.variants[3] = (struct gb_layout_variant_step){0, 28, false};
    gb_layout_node_id mid = gb_layout_add_node(ctx, c_id, &mp);
    struct gb_layout_node_spec ic20 = mk_icon(20, 20, 35);
    gb_layout_add_node(ctx, mid, &ic20);
    struct gb_layout_node_spec mcol = mk_col(0, 0, 1, 30);
    gb_layout_node_id mcid = gb_layout_add_node(ctx, mid, &mcol);
    struct gb_layout_node_spec mt1 = mk_text(14u, 7u, 42, 1.5f, 30, false, GB_LAYOUT_FW_NONE);
    struct gb_layout_node_spec mt2 = mk_text(18u, 6u, 48, 2.0f, 28, false, GB_LAYOUT_FW_NONE);
    gb_layout_add_node(ctx, mcid, &mt1);
    gb_layout_add_node(ctx, mcid, &mt2);
    struct gb_layout_node_spec pb = mk_row(0, 0, 0, 25, GB_LAYOUT_FW_FIXED, false);
    pb.min_w = pb.pref_w = pb.max_w = 48;
    gb_layout_node_id pbid = gb_layout_add_node(ctx, mid, &pb);
    struct gb_layout_node_spec pb1 = mk_icon(19, 4, 25), pb2 = mk_icon(29, 4, 25);
    gb_layout_add_node(ctx, pbid, &pb1);
    gb_layout_add_node(ctx, pbid, &pb2);
    struct gb_layout_node_spec tr = mk_row(0, 0, 4, 32, GB_LAYOUT_FW_NONE, false);
    gb_layout_node_id trid = gb_layout_add_node(ctx, mid, &tr);
    struct gb_layout_node_spec ic12 = mk_icon(12, 12, 32);
    for (int i = 0; i < 5; ++i) {
        gb_layout_add_node(ctx, trid, &ic12);
    }

    struct gb_layout_node_spec cp = mk_row(12, 4, 6, 100, GB_LAYOUT_FW_TABULAR, true);
    cp.shrink_weight = 0.0f;
    gb_layout_node_id clkid = gb_layout_add_node(ctx, c_id, &cp);
    gb_layout_add_node(ctx, clkid, &ic14);
    struct gb_layout_node_spec dt = mk_text(10u, 7u, 70, 0.0f, 85, true, GB_LAYOUT_FW_TABULAR);
    struct gb_layout_node_spec tm = mk_text(8u, 8u, 64, 0.0f, 100, true, GB_LAYOUT_FW_TABULAR);
    gb_layout_add_node(ctx, clkid, &dt);
    bh->clock_text = gb_layout_add_node(ctx, clkid, &tm);

    struct gb_layout_node_spec np = mk_row(8, 4, 4, 75, GB_LAYOUT_FW_TABULAR, true);
    gb_layout_node_id npid = gb_layout_add_node(ctx, c_id, &np);
    gb_layout_add_node(ctx, npid, &ic14);
    struct gb_layout_node_spec bb = mk_row(4, 1, 0, 75, GB_LAYOUT_FW_FIXED, false);
    bb.min_w = bb.pref_w = 18;
    bb.max_w = 24;
    gb_layout_node_id bbid = gb_layout_add_node(ctx, npid, &bb);
    struct gb_layout_node_spec bt = mk_text(2u, 7u, 14, 0.0f, 75, true, GB_LAYOUT_FW_FIXED);
    gb_layout_add_node(ctx, bbid, &bt);

    struct gb_layout_node_spec pp = mk_row(8, 4, 4, 92, GB_LAYOUT_FW_NONE, true);
    gb_layout_node_id ppid = gb_layout_add_node(ctx, c_id, &pp);
    for (int i = 0; i < 3; ++i) {
        gb_layout_add_node(ctx, ppid, &ic12);
    }

    /* END (48 nodes) */
    struct gb_layout_node_spec tray = mk_row(6, 2, 4, 40, GB_LAYOUT_FW_HYSTERESIS, false);
    tray.hysteresis_lpx = 10;
    tray.variant_count = 3u;
    tray.variants[0] = (struct gb_layout_variant_step){196, 28, true};
    tray.variants[1] = (struct gb_layout_variant_step){100, 28, true};
    tray.variants[2] = (struct gb_layout_variant_step){0, 28, false};
    gb_layout_node_id trayid = gb_layout_add_node(ctx, e_id, &tray);
    for (int i = 0; i < 8; ++i) {
        struct gb_layout_node_spec ti = mk_row(2, 2, 0, 40, GB_LAYOUT_FW_FIXED, true);
        ti.min_w = ti.pref_w = ti.max_w = 20;
        gb_layout_node_id tiid = gb_layout_add_node(ctx, trayid, &ti);
        gb_layout_add_node(ctx, tiid, &ic16);
    }

    struct gb_layout_node_spec net = mk_row(8, 4, 4, 45, GB_LAYOUT_FW_HYSTERESIS, true);
    net.hysteresis_lpx = 14;
    net.variant_count = 3u;
    net.variants[0] = (struct gb_layout_variant_step){148, 28, true};
    net.variants[1] = (struct gb_layout_variant_step){34, 28, true};
    net.variants[2] = (struct gb_layout_variant_step){0, 28, false};
    gb_layout_node_id netid = gb_layout_add_node(ctx, e_id, &net);
    gb_layout_add_node(ctx, netid, &ic14);
    struct gb_layout_node_spec nt = mk_text(8u, 7u, 42, 1.0f, 45, true, GB_LAYOUT_FW_TABULAR);
    bh->net_up_text = gb_layout_add_node(ctx, netid, &nt);
    struct gb_layout_node_spec sep = mk_icon(6, 12, 45);
    gb_layout_add_node(ctx, netid, &sep);
    bh->net_down_text = gb_layout_add_node(ctx, netid, &nt);

    struct gb_layout_node_spec cpu = mk_row(8, 4, 4, 50, GB_LAYOUT_FW_HYSTERESIS, true);
    cpu.hysteresis_lpx = 12;
    cpu.variant_count = 3u;
    cpu.variants[0] = (struct gb_layout_variant_step){126, 28, true};
    cpu.variants[1] = (struct gb_layout_variant_step){68, 28, true};
    cpu.variants[2] = (struct gb_layout_variant_step){0, 28, false};
    gb_layout_node_id cpuid = gb_layout_add_node(ctx, e_id, &cpu);
    gb_layout_add_node(ctx, cpuid, &ic14);
    struct gb_layout_node_spec ct = mk_text(4u, 7u, 28, 0.5f, 50, true, GB_LAYOUT_FW_TABULAR);
    bh->cpu_text = gb_layout_add_node(ctx, cpuid, &ct);
    gb_layout_add_node(ctx, cpuid, &sep);
    gb_layout_add_node(ctx, cpuid, &ic14);
    gb_layout_add_node(ctx, cpuid, &ct);

    struct gb_layout_node_spec aud = mk_row(8, 4, 5, 65, GB_LAYOUT_FW_TABULAR, true);
    gb_layout_node_id audid = gb_layout_add_node(ctx, e_id, &aud);
    gb_layout_add_node(ctx, audid, &ic14);
    struct gb_layout_node_spec abar = mk_row(0, 0, 0, 60, GB_LAYOUT_FW_FIXED, false);
    abar.min_w = abar.pref_w = abar.max_w = 40;
    gb_layout_node_id abarid = gb_layout_add_node(ctx, audid, &abar);
    struct gb_layout_node_spec af1 = mk_icon(23, 6, 60), af2 = mk_icon(17, 6, 60);
    gb_layout_add_node(ctx, abarid, &af1);
    gb_layout_add_node(ctx, abarid, &af2);
    gb_layout_add_node(ctx, audid, &ct);

    struct gb_layout_node_spec bat = mk_row(8, 4, 4, 80, GB_LAYOUT_FW_TABULAR, true);
    gb_layout_node_id batid = gb_layout_add_node(ctx, e_id, &bat);
    gb_layout_add_node(ctx, batid, &ic16);
    struct gb_layout_node_spec bbar = mk_row(0, 0, 0, 75, GB_LAYOUT_FW_FIXED, false);
    bbar.min_w = bbar.pref_w = bbar.max_w = 20;
    gb_layout_node_id bbarid = gb_layout_add_node(ctx, batid, &bbar);
    struct gb_layout_node_spec bf = mk_icon(16, 8, 75);
    gb_layout_add_node(ctx, bbarid, &bf);
    gb_layout_add_node(ctx, batid, &ct);
    struct gb_layout_node_spec bw = mk_text(5u, 7u, 35, 0.5f, 55, true, GB_LAYOUT_FW_TABULAR);
    gb_layout_add_node(ctx, batid, &bw);

    struct gb_layout_node_spec kb = mk_row(6, 4, 4, 60, GB_LAYOUT_FW_FIXED, true);
    kb.min_w = kb.pref_w = kb.max_w = 48;
    gb_layout_node_id kbid = gb_layout_add_node(ctx, e_id, &kb);
    gb_layout_add_node(ctx, kbid, &ic14);
    gb_layout_add_node(ctx, kbid, &bt);
    struct gb_layout_node_spec d6 = mk_icon(6, 6, 60);
    gb_layout_add_node(ctx, kbid, &d6);

    struct gb_layout_node_spec div = mk_icon(2, 20, 90);
    gb_layout_add_node(ctx, e_id, &div);
    struct gb_layout_node_spec pwr = mk_row(8, 4, 4, 100, GB_LAYOUT_FW_FIXED, true);
    pwr.min_w = pwr.pref_w = pwr.max_w = 44;
    gb_layout_node_id pwrid = gb_layout_add_node(ctx, e_id, &pwr);
    gb_layout_add_node(ctx, pwrid, &ic14);
    gb_layout_add_node(ctx, pwrid, &ic12);
}

static void build_popover_150(struct gb_layout_ctx *ctx, gb_layout_node_id parent)
{
    struct gb_layout_node_spec root = mk_col(12, 12, 10, 100);
    root.min_w = 320;
    root.pref_w = 380;
    root.max_w = 440;
    root.min_h = 400;
    root.pref_h = 560;
    root.max_h = 720;
    gb_layout_node_id rid = gb_layout_add_node(ctx, parent, &root);

    struct gb_layout_node_spec ic14 = mk_icon(14, 14, 90), ic16 = mk_icon(16, 16, 75),
                               ic6 = mk_icon(6, 6, 70);
    struct gb_layout_node_spec hdr = mk_row(4, 4, 8, 90, GB_LAYOUT_FW_NONE, false);
    gb_layout_node_id hid = gb_layout_add_node(ctx, rid, &hdr);
    struct gb_layout_node_spec btn = mk_row(6, 4, 0, 90, GB_LAYOUT_FW_FIXED, true);
    gb_layout_add_node(ctx, gb_layout_add_node(ctx, hid, &btn), &ic14);
    struct gb_layout_node_spec mt = mk_text(14u, 8u, 96, 0.0f, 95, false, GB_LAYOUT_FW_NONE);
    mt.grow_weight = 1.0f;
    gb_layout_add_node(ctx, hid, &mt);
    gb_layout_add_node(ctx, gb_layout_add_node(ctx, hid, &btn), &ic14);

    struct gb_layout_node_spec wkh = mk_row(2, 2, 4, 85, GB_LAYOUT_FW_NONE, false);
    gb_layout_node_id wkhid = gb_layout_add_node(ctx, rid, &wkh);
    for (int d = 0; d < 7; ++d) {
        struct gb_layout_node_spec dl = mk_text(2u, 7u, 36, 1.0f, 85, true, GB_LAYOUT_FW_FIXED);
        dl.grow_weight = 1.0f;
        gb_layout_add_node(ctx, wkhid, &dl);
    }

    struct gb_layout_node_spec cal = mk_col(0, 0, 4, 80);
    gb_layout_node_id calid = gb_layout_add_node(ctx, rid, &cal);
    int dots = 12;
    for (int w = 0; w < 6; ++w) {
        struct gb_layout_node_spec wr = mk_row(0, 0, 4, 80, GB_LAYOUT_FW_NONE, false);
        gb_layout_node_id wrid = gb_layout_add_node(ctx, calid, &wr);
        for (int d = 0; d < 7; ++d) {
            struct gb_layout_node_spec cell = mk_col(4, 2, 2, 80);
            cell.interactive = true;
            cell.min_w = 36;
            cell.pref_w = 44;
            cell.max_w = 64;
            cell.min_h = 28;
            cell.pref_h = 32;
            cell.max_h = 36;
            cell.grow_weight = 1.0f;
            gb_layout_node_id cid = gb_layout_add_node(ctx, wrid, &cell);
            if (dots > 0 && ((w * 7 + d) % 3 == 1)) {
                gb_layout_add_node(ctx, cid, &ic6);
                dots--;
            }
        }
    }

    struct gb_layout_node_spec qt = mk_col(0, 0, 6, 75);
    gb_layout_node_id qtid = gb_layout_add_node(ctx, rid, &qt);
    for (int r = 0; r < 2; ++r) {
        struct gb_layout_node_spec qr = mk_row(0, 0, 6, 75, GB_LAYOUT_FW_NONE, false);
        gb_layout_node_id qrid = gb_layout_add_node(ctx, qtid, &qr);
        for (int c = 0; c < 3; ++c) {
            struct gb_layout_node_spec tp = mk_row(8, 6, 6, 75, GB_LAYOUT_FW_NONE, true);
            tp.min_w = 80;
            tp.pref_w = 110;
            tp.max_w = 150;
            tp.grow_weight = 1.0f;
            gb_layout_node_id tpid = gb_layout_add_node(ctx, qrid, &tp);
            gb_layout_add_node(ctx, tpid, &ic16);
            struct gb_layout_node_spec tl = mk_text(7u, 7u, 42, 1.0f, 75, false, GB_LAYOUT_FW_NONE);
            gb_layout_add_node(ctx, tpid, &tl);
        }
    }

    struct gb_layout_node_spec nf = mk_col(0, 0, 6, 50);
    gb_layout_node_id nfid = gb_layout_add_node(ctx, rid, &nf);
    for (int i = 0; i < 8; ++i) {
        struct gb_layout_node_spec card = mk_col(8, 6, 4, 50);
        card.interactive = true;
        card.min_h = 44;
        card.pref_h = 52;
        card.max_h = 96;
        gb_layout_node_id cid = gb_layout_add_node(ctx, nfid, &card);
        struct gb_layout_node_spec ch = mk_row(0, 0, 6, 50, GB_LAYOUT_FW_NONE, false);
        gb_layout_node_id chid = gb_layout_add_node(ctx, cid, &ch);
        gb_layout_add_node(ctx, chid, &ic14);
        struct gb_layout_node_spec at = mk_text(12u, 7u, 60, 1.0f, 50, false, GB_LAYOUT_FW_NONE);
        at.grow_weight = 1.0f;
        gb_layout_add_node(ctx, chid, &at);
        struct gb_layout_node_spec ts = mk_text(4u, 7u, 28, 0.0f, 50, true, GB_LAYOUT_FW_TABULAR);
        gb_layout_add_node(ctx, chid, &ts);
        struct gb_layout_node_spec body =
            mk_text((uint16_t)(32 + (i % 4) * 10), 7u, 120, 1.0f, 45, false, GB_LAYOUT_FW_NONE);
        body.text_wrap = true;
        gb_layout_add_node(ctx, cid, &body);
    }

    struct gb_layout_node_spec ftr = mk_row(4, 4, 8, 70, GB_LAYOUT_FW_NONE, false);
    gb_layout_node_id ftrid = gb_layout_add_node(ctx, rid, &ftr);
    struct gb_layout_node_spec cb = mk_row(8, 4, 4, 70, GB_LAYOUT_FW_NONE, true);
    cb.grow_weight = 1.0f;
    gb_layout_node_id cbid = gb_layout_add_node(ctx, ftrid, &cb);
    struct gb_layout_node_spec cl = mk_text(9u, 7u, 63, 0.0f, 70, false, GB_LAYOUT_FW_NONE);
    gb_layout_add_node(ctx, cbid, &cl);
    gb_layout_add_node(ctx, ftrid, &ic16);
}

static void build_scaled(struct gb_layout_ctx *ctx, size_t target_nodes)
{
    struct gb_layout_node_spec root = mk_row(8, 4, 12, 100, GB_LAYOUT_FW_NONE, false);
    root.kind = GB_LAYOUT_KIND_BAR_TRIBAND;
    root.pref_w = 3840;
    root.max_w = 3840;
    gb_layout_node_id rid = gb_layout_add_node(ctx, GB_LAYOUT_NO_NODE, &root);

    gb_layout_node_id bands[3];
    const enum gb_layout_band_role roles[3] = {GB_LAYOUT_BAND_START, GB_LAYOUT_BAND_CENTER,
                                               GB_LAYOUT_BAND_END};
    for (int b = 0; b < 3; ++b) {
        struct gb_layout_node_spec bs =
            mk_row(0, 0, 6, (int16_t)(80 + b * 5), GB_LAYOUT_FW_NONE, false);
        bs.band = roles[b];
        bands[b] = gb_layout_add_node(ctx, rid, &bs);
    }

    uint32_t g = 0u;
    struct gb_layout_node_spec ic14 = mk_icon(14, 14, 50), ic8 = mk_icon(8, 8, 50);
    while (gb_layout_live_node_count(ctx) + 4u <= target_nodes) {
        gb_layout_node_id pb = bands[g % 3u];
        int16_t prio = (int16_t)(10 + (g * 17u) % 85u);
        enum gb_layout_firewall fw = (g % 4u == 0u)   ? GB_LAYOUT_FW_TABULAR
                                     : (g % 4u == 1u) ? GB_LAYOUT_FW_HYSTERESIS
                                                      : GB_LAYOUT_FW_NONE;
        struct gb_layout_node_spec pill = mk_row(6, 3, 4, prio, fw, true);
        pill.min_w = 24;
        pill.pref_w = 76;
        pill.max_w = 140;
        pill.grow_weight = (g % 5u == 0u) ? 1.0f : 0.0f;
        pill.shrink_weight = 1.0f;
        if (g % 3u == 0u) {
            pill.hysteresis_lpx = 8;
            pill.variant_count = 3u;
            pill.variants[0] = (struct gb_layout_variant_step){76, 28, true};
            pill.variants[1] = (struct gb_layout_variant_step){32, 28, true};
            pill.variants[2] = (struct gb_layout_variant_step){0, 28, false};
        }
        gb_layout_node_id pid = gb_layout_add_node(ctx, pb, &pill);
        gb_layout_add_node(ctx, pid, &ic14);
        struct gb_layout_node_spec txt =
            mk_text((uint16_t)(4u + (g % 8u)), 7u, 21, 1.0f, prio, (g % 2u == 0u), fw);
        gb_layout_add_node(ctx, pid, &txt);
        gb_layout_add_node(ctx, pid, &ic8);
        g++;
    }
    while (gb_layout_live_node_count(ctx) < target_nodes) {
        gb_layout_add_node(ctx, bands[gb_layout_live_node_count(ctx) % 3u], &ic14);
    }
}

static const char *tier_name(enum gb_layout_simd_tier t)
{
    switch (t) {
    case GB_LAYOUT_SIMD_AVX512:
        return "AVX-512";
    case GB_LAYOUT_SIMD_AVX2:
        return "AVX2";
    case GB_LAYOUT_SIMD_NEON:
        return "NEON";
    case GB_LAYOUT_SIMD_SCALAR:
    default:
        return "Scalar";
    }
}

static void bench_cold_scene(const char *label, struct gb_layout_ctx *ctx, int32_t w, int32_t h,
                             int32_t sc, int iters)
{
    for (int i = 0; i < 64; ++i) {
        (void)gb_layout_solve_cold(ctx, w, h, sc);
    }
    uint64_t *samples = calloc((size_t)iters, sizeof(uint64_t));
    for (int i = 0; i < iters; ++i) {
        uint64_t t0 = now_ns();
        (void)gb_layout_solve_cold(ctx, w, h, sc);
        samples[i] = now_ns() - t0;
    }
    qsort(samples, (size_t)iters, sizeof(uint64_t), cmp_u64);
    struct gb_layout_memory_stats ms = {0};
    gb_layout_query_memory(ctx, &ms);
    printf("  %-18s N=%-4u cold: p50=%6llu ns  p99=%6llu ns | retained=%6zu B (%zu B/n) hot=%zu B "
           "(%zu CL)\n",
           label, gb_layout_live_node_count(ctx), (unsigned long long)samples[iters / 2],
           (unsigned long long)samples[(iters * 99) / 100], ms.retained_arena_bytes,
           ms.retained_arena_bytes / gb_layout_live_node_count(ctx), ms.hot_working_bytes,
           ms.hot_cache_lines);
    free(samples);
}

int main(void)
{
    struct gb_layout_ctx *probe = gb_layout_create(16u);
    enum gb_layout_simd_tier active = gb_layout_simd_tier(probe);
    gb_layout_destroy(probe);
    printf("=== Gaybar Native Layout Engine Benchmark (active SIMD: %s) ===\n", tier_name(active));

    /* 1. Cold solve latencies & memory across canonical workloads */
    struct gb_layout_ctx *bar = gb_layout_create(128u);
    BarHandles bh = {0};
    build_bar_120(bar, &bh);
    bench_cold_scene("bar_120", bar, 3840, 36, 150, 4000);

    struct gb_layout_ctx *pop = gb_layout_create(160u);
    build_popover_150(pop, GB_LAYOUT_NO_NODE);
    bench_cold_scene("popover_150", pop, 380, 560, 150, 2000);

    struct gb_layout_ctx *comb = gb_layout_create(280u);
    BarHandles bh2 = {0};
    build_bar_120(comb, &bh2);
    build_popover_150(comb, UINT64_C(1) << 32u); /* root handle epoch 1, idx 0 */
    bench_cold_scene("combined_270", comb, 3840, 600, 150, 2000);

    const size_t scale_ns[4] = {64u, 256u, 1024u, 4096u};
    for (size_t i = 0u; i < 4u; ++i) {
        struct gb_layout_ctx *sc = gb_layout_create((uint32_t)(scale_ns[i] + 8u));
        build_scaled(sc, scale_ns[i]);
        char lbl[32];
        snprintf(lbl, sizeof(lbl), "scale_%zu", scale_ns[i]);
        bench_cold_scene(lbl, sc, 3840, 36, 150, (scale_ns[i] <= 256u) ? 2000 : 400);
        gb_layout_destroy(sc);
    }

    /* 2. 10,000-Frame Realistic Bar Tick Trace */
    {
        (void)gb_layout_solve_cold(bar, 1920, 36, 150);
        uint64_t rng = UINT64_C(0x514B494D41323032);
        uint32_t active_ws = 0u;
        int32_t anim_phase = 0;
        uint64_t *ticks = calloc(10000u, sizeof(uint64_t));
        uint64_t contained = 0u;
        for (size_t i = 0u; i < 10000u; ++i) {
            uint64_t r = sm64(&rng);
            uint32_t pct = (uint32_t)(r % 100u);
            uint64_t t0 = now_ns();
            if (pct < 45u) {
                (void)gb_layout_set_text_metrics(bar, bh.clock_text, 8u, 64);
            } else if (pct < 70u) {
                uint32_t sub = (uint32_t)((r >> 8u) % 3u);
                if (sub == 0u) {
                    uint16_t gl = (uint16_t)(2u + ((r >> 16u) % 3u));
                    (void)gb_layout_set_text_metrics(bar, bh.cpu_text, gl, (int32_t)gl * 7);
                } else if (sub == 1u) {
                    uint16_t gl = (uint16_t)(5u + ((r >> 16u) % 4u));
                    (void)gb_layout_set_text_metrics(bar, bh.net_up_text, gl, (int32_t)gl * 7);
                } else {
                    uint16_t gl = (uint16_t)(5u + ((r >> 16u) % 4u));
                    (void)gb_layout_set_text_metrics(bar, bh.net_down_text, gl, (int32_t)gl * 7);
                }
            } else if (pct < 85u) {
                anim_phase = (anim_phase + 1) % 120;
                int32_t tri = (anim_phase < 60) ? anim_phase : (120 - anim_phase);
                (void)gb_layout_set_pref_width_lpx(bar, bh.revealer_box, 24 + tri * 2, true);
            } else if (pct < 95u) {
                uint16_t gl = (uint16_t)(10u + ((r >> 16u) % 39u));
                (void)gb_layout_set_text_metrics(bar, bh.win_title_text, gl, (int32_t)gl * 7);
            } else {
                uint32_t nxt = (uint32_t)((active_ws + 1u + ((r >> 16u) % 9u)) % 10u);
                (void)gb_layout_set_pref_width_lpx(bar, bh.ws_pills[active_ws], 26, false);
                (void)gb_layout_set_pref_width_lpx(bar, bh.ws_pills[nxt], 44, false);
                active_ws = nxt;
            }
            (void)gb_layout_solve_incremental(bar, 1920, 36, 150);
            ticks[i] = now_ns() - t0;
            if (gb_layout_last_frame_stats(bar).firewall_contained) {
                contained++;
            }
        }
        qsort(ticks, 10000u, sizeof(uint64_t), cmp_u64);
        printf(
            "  %-18s 10k ticks: p50=%4llu ns  p95=%4llu ns  p99=%4llu ns  (fw_contained=%.1f%%)\n",
            "bar_120_inc", (unsigned long long)ticks[5000], (unsigned long long)ticks[9500],
            (unsigned long long)ticks[9900], (double)contained / 100.0);
        free(ticks);
    }

    /* 3. 43,686-Frame Resize Sweep across 6 Wayland Scales (1x..2x) */
    {
        const int32_t scales[6] = {120, 150, 160, 180, 200, 240};
        uint64_t total_frames = 0u;
        uint64_t t0 = now_ns();
        for (int s = 0; s < 6; ++s) {
            (void)gb_layout_solve_cold(bar, 3840, 36, scales[s]);
            for (int32_t w = 3840; w >= 200; --w) {
                (void)gb_layout_solve_incremental(bar, w, 36, scales[s]);
                total_frames++;
            }
            for (int32_t w = 200; w <= 3840; ++w) {
                (void)gb_layout_solve_incremental(bar, w, 36, scales[s]);
                total_frames++;
            }
        }
        uint64_t dt = now_ns() - t0;
        printf("  %-18s %llu frames: avg=%llu ns/frame (total=%.2f ms)\n", "resize_sweep_43k",
               (unsigned long long)total_frames, (unsigned long long)(dt / total_frames),
               (double)dt / 1e6);
    }

    /* 4. 240 Hz Subpixel Follower Ticks */
    {
        (void)gb_layout_solve_cold(bar, 1920, 36, 150);
        int32_t fid = gb_layout_attach_follower(bar, bh.ws_pills[0], 30000u);
        uint64_t t0 = now_ns();
        for (int i = 0; i < 10000; ++i) {
            if ((i & 31) == 0) {
                (void)gb_layout_retach_follower(bar, fid, bh.ws_pills[(i / 32) % 10]);
            }
            (void)gb_layout_step_followers(bar, 4167u, 150);
        }
        uint64_t dt = now_ns() - t0;
        printf("  %-18s 10k steps: avg=%llu ns/step\n", "follower_240hz",
               (unsigned long long)(dt / 10000u));
        (void)gb_layout_detach_follower(bar, fid);
    }

    /* 5. Multi-tier SIMD comparison on scale_4096 cold snap */
    printf("--- SIMD Tier Comparison (scale_4096 cold solve, 300 iters) ---\n");
    const enum gb_layout_simd_tier tiers[4] = {
        GB_LAYOUT_SIMD_AVX512,
        GB_LAYOUT_SIMD_AVX2,
        GB_LAYOUT_SIMD_NEON,
        GB_LAYOUT_SIMD_SCALAR,
    };
    struct gb_layout_ctx *s4k = gb_layout_create(4104u);
    build_scaled(s4k, 4096u);
    for (size_t ti = 0u; ti < 4u; ++ti) {
        if (!gb_layout_set_simd_tier(s4k, tiers[ti])) {
            continue;
        }
        char lbl[32];
        snprintf(lbl, sizeof(lbl), "tier_%s", tier_name(tiers[ti]));
        bench_cold_scene(lbl, s4k, 3840, 36, 150, 300);
    }
    gb_layout_destroy(s4k);
    gb_layout_destroy(comb);
    gb_layout_destroy(pop);
    gb_layout_destroy(bar);
    return 0;
}
