#include "config/prepared.h"
#include "gpu/admission.h"
#include "gpu/repaint.h"
#include "helpers/surface_server.h"
#include "protocol/scale.h"
#include "reactor/dispatch.h"
#include "render/api.h"
#include "render/arena.h"
#include "render/arena_plan.h"
#include "render/patch.h"
#include "render/protocol.h"
#include "render/text.h"
#include "scene/hit.h"
#include "scene/typography.h"
#include "scene_image_fixture.h"
#include "scene_pixel_fixture.h"
#include "support.h"
#include "worker/supervisor.h"
#include "worker/wire.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <float.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

/* ---- 1. arena_test ------------------------------------------------------- */
static uint64_t arena_rng_state = 0x8367901ffUL;
static uint32_t arena_random_value(void)
{
    arena_rng_state ^= arena_rng_state << 13;
    arena_rng_state ^= arena_rng_state >> 7;
    arena_rng_state ^= arena_rng_state << 17;
    return (uint32_t)arena_rng_state;
}
static int arena_layout_order(const void *a, const void *b)
{
    uint64_t x = ((const struct gb_pixel_layout *)a)->offset,
             y = ((const struct gb_pixel_layout *)b)->offset;
    return (x > y) - (x < y);
}
static void test_arena(void)
{
    enum { COUNT = 128 };
    uint64_t capacity = 1'000'123;
    struct gb_pixel_arena *arena = nullptr;
    CHECK(gb_pixel_arena_create(&arena, capacity) == 0);
    int fd = gb_pixel_arena_fd(arena);
    CHECK(fd >= 0);
    struct gb_pixel_slot *slots[COUNT] = {};
    struct gb_pixel_layout live[COUNT];
    long page = sysconf(_SC_PAGESIZE);
    CHECK(page > 0);
    for (unsigned step = 0; step < 4096; ++step) {
        unsigned index = arena_random_value() % COUNT;
        if (slots[index]) {
            CHECK(gb_pixel_free(&slots[index]) == 0 && !slots[index]);
            continue;
        }
        uint32_t width = 1 + arena_random_value() % 511, height = 1 + arena_random_value() % 91;
        uint64_t need = ((uint64_t)width * 4 + 63) / 64 * 64 * height + GB_RENDER_CONTROL;
        unsigned count = 0;
        for (unsigned i = 0; i < COUNT; ++i)
            if (slots[i])
                CHECK(gb_pixel_layout(slots[i], &live[count++]) == 0);
        qsort(live, count, sizeof(*live), arena_layout_order);
        uint64_t end = 0;
        bool fits = false;
        for (unsigned i = 0; i < count; ++i) {
            CHECK(live[i].offset >= end && live[i].offset + live[i].bytes <= capacity);
            if (live[i].offset - end >= need)
                fits = true;
            end = live[i].offset + live[i].bytes;
        }
        if (capacity - end >= need)
            fits = true;
        int result = gb_pixel_allocate(arena, width, height, &slots[index]);
        CHECK(fits ? result == 0 : result == -ENOSPC);
        if (result)
            continue;
        struct gb_pixel_layout layout;
        CHECK(gb_pixel_layout(slots[index], &layout) == 0);
        CHECK(layout.offset % (uint64_t)page == 0 && layout.bytes >= need &&
              layout.stride % 64 == 0);
        CHECK(gb_render_observe(layout.control) == 0);
        uint32_t pixel = 9;
        CHECK(pread(fd, &pixel, sizeof(pixel), (off_t)(layout.offset + GB_RENDER_CONTROL)) ==
                  (ssize_t)sizeof(pixel) &&
              !pixel);
        pixel = index + 1;
        CHECK(pwrite(fd, &pixel, sizeof(pixel), (off_t)(layout.offset + GB_RENDER_CONTROL)) ==
              (ssize_t)sizeof(pixel));
        gb_render_publish(layout.control, step + 1);
        CHECK(gb_render_observe(layout.control) == step + 1);
        CHECK(gb_pixel_arena_destroy(&arena) == -EBUSY);
    }
    for (unsigned i = 0; i < COUNT; ++i)
        CHECK(gb_pixel_free(&slots[i]) == 0);
    CHECK(gb_pixel_allocate(arena, 16, (uint32_t)((capacity - GB_RENDER_CONTROL) / 64),
                            &slots[0]) == 0);
    struct gb_pixel_layout all;
    CHECK(gb_pixel_layout(slots[0], &all) == 0 && all.offset == 0 && all.bytes == capacity);
    CHECK(gb_pixel_free(&slots[0]) == 0 && gb_pixel_arena_destroy(&arena) == 0);
    puts("pixel arena: exact admission, nonoverlap, page alignment, reclamation, ragged extent and "
         "full coalescing passed");
}

/* ---- 2. arena_plan_test -------------------------------------------------- */
static bool plan_available(void *context, void *cache)
{
    (void)context;
    return cache != nullptr;
}
static void plan_layout(unsigned pattern)
{
    struct gb_pixel_extent ordered[6];
    uint32_t count = 0, cap = 1;
    for (unsigned i = 0; i < 6; ++i, pattern /= 5) {
        unsigned kind = pattern % 5;
        uint32_t n = 1 + (i % 3);
        if (kind) {
            ordered[count++] =
                (struct gb_pixel_extent){.begin = cap,
                                         .end = cap + n,
                                         .cache = kind & 1 ? (void *)(uintptr_t)(i + 1) : nullptr};
            cap += n;
        }
        cap += kind > 2 ? 0 : n;
    }
    ++cap;
    for (uint32_t i = 1; i < count; ++i)
        ordered[i - 1].next = ordered + i;
    for (uint32_t need = 1; need <= cap; ++need) {
        uint32_t best = UINT32_MAX, fewest = UINT32_MAX, best_mask = 0;
        for (unsigned mask = 0; mask < (1u << count); ++mask) {
            uint32_t cost = 0, slots = 0, start = 0, room = 0;
            bool allowed = true;
            for (unsigned i = 0; i < count; ++i) {
                if (mask & (1u << i)) {
                    if (!ordered[i].cache) {
                        allowed = false;
                        break;
                    }
                    ++slots;
                    cost += ordered[i].end - ordered[i].begin;
                } else {
                    if (ordered[i].begin - start > room)
                        room = ordered[i].begin - start;
                    start = ordered[i].end;
                }
            }
            if (cap - start > room)
                room = cap - start;
            if (allowed && room >= need && (cost < best || (cost == best && slots < fewest))) {
                best = cost;
                fewest = slots;
                best_mask = mask;
            }
        }
        struct gb_pixel_window plan = {ordered, ordered + 1};
        int r = gb_pixel_extent_plan(count ? ordered : nullptr, cap, need, plan_available, nullptr,
                                     &plan);
        if (best == UINT32_MAX)
            CHECK(r == -ENOBUFS && plan.first == ordered && plan.after == ordered + 1);
        else {
            CHECK(!r);
            unsigned mask = 0, retired = 0;
            for (const struct gb_pixel_extent *e = plan.first; e != plan.after; e = e->next) {
                CHECK(e && e->cache && e >= ordered && e < ordered + count);
                mask |= 1u << (unsigned)(e - ordered);
                ++retired;
            }
            CHECK(retired == fewest && mask == best_mask);
        }
    }
}
static void test_arena_plan(void)
{
    for (unsigned i = 0; i < 15625; ++i)
        plan_layout(i);
    struct gb_pixel_window p = {};
    struct gb_pixel_arena *arena = nullptr;
    CHECK(!gb_pixel_arena_create(&arena, 4096));
    CHECK(gb_pixel_arena_plan(arena, 1, nullptr, nullptr, &p) == -EINVAL &&
          gb_pixel_arena_plan(arena, 4097, plan_available, nullptr, &p) == -ENOSPC);
    CHECK(!gb_pixel_arena_plan(arena, 4096, plan_available, nullptr, &p) && !p.first && !p.after);
    CHECK(!gb_pixel_arena_destroy(&arena));
    puts("pixel arena: minimum-cost contiguous eviction matched exhaustive ownership, lease, gap "
         "and tie oracles");
}

/* ---- 3. damage_test ------------------------------------------------------ */
enum { DMG_W = 23, DMG_H = 17, DMG_N = 257 };
static uint32_t dmg_state = 0xd74a1059;
static uint32_t dmg_random_word(void)
{
    dmg_state ^= dmg_state << 13;
    dmg_state ^= dmg_state >> 17;
    return dmg_state ^= dmg_state << 5;
}
static bool dmg_covered(const struct gb_damage *a, int x, int y)
{
    if (a->count == GB_DAMAGE_FULL)
        return true;
    for (uint32_t i = 0; i < a->count; ++i) {
        struct gb_damage_rect v = a->rects[i];
        if (v.l <= x && x < v.r && v.t <= y && y < v.b)
            return true;
    }
    return false;
}
static void dmg_region(void)
{
    for (unsigned trial = 0; trial < 40; ++trial) {
        bool touched[DMG_H][DMG_W] = {};
        struct gb_damage d = {};
        gb_damage_add(&d, (struct gb_damage_rect){INT_MIN, INT_MIN, 0, 0});
        for (unsigned i = 0; i < 65; ++i) {
            int x = (int)(dmg_random_word() % DMG_W), y = (int)(dmg_random_word() % DMG_H);
            int r = x + 1 + (int)(dmg_random_word() % 4), b = y + 1 + (int)(dmg_random_word() % 3);
            struct gb_damage_rect box = {x, y, r > DMG_W ? DMG_W : r, b > DMG_H ? DMG_H : b};
            for (int j = box.t; j < box.b; ++j)
                for (int k = box.l; k < box.r; ++k)
                    touched[j][k] = true;
            gb_damage_add(&d, box);
            struct gb_damage view = d;
            if (i % 4 == 3)
                gb_damage_limit(&view, dmg_random_word() % (GB_DAMAGE_RECTS + 1));
            else if (i % 4 == 2)
                gb_damage_tiles(&view, DMG_W, DMG_H);
            CHECK(gb_damage_valid(&view, DMG_W, DMG_H));
            unsigned area = 0;
            for (int j = 0; j < DMG_H; ++j)
                for (int k = 0; k < DMG_W; ++k) {
                    bool in = dmg_covered(&view, k, j);
                    CHECK(in || !touched[j][k]);
                    CHECK(in ==
                          gb_damage_intersects(&view, (struct gb_damage_rect){k, j, k + 1, j + 1}));
                    area += in;
                }
            CHECK(area == gb_damage_pixels(&view, DMG_W, DMG_H));
        }
    }
}
static void dmg_histories(uint32_t mode)
{
    struct gb_damage_history hist = {};
    struct gb_working_stamp scratch = {};
    unsigned scene[DMG_H][DMG_W] = {}, working[DMG_H][DMG_W] = {}, slots[3][DMG_H][DMG_W] = {};
    uint64_t base[3] = {}, seq = 0, display = 0;
    int displayed[DMG_H][DMG_W] = {};
    for (unsigned i = 0; i < DMG_N; ++i) {
        seq += 1 + dmg_random_word() % 4;
        unsigned slot = i < 64 ? i % 2 : dmg_random_word() % 3;
        struct gb_render_patch p = {
            .history = &hist, .scene = 11, .sequence = seq, .base = base[slot], .mode = mode};
        unsigned n = dmg_random_word() % 5;
        for (unsigned j = 0; j < n; ++j) {
            int x = (int)(dmg_random_word() % DMG_W), y = (int)(dmg_random_word() % DMG_H);
            scene[y][x] = i + 1;
            gb_damage_add(&p.change, (struct gb_damage_rect){x, y, x + 1, y + 1});
        }
        if (i == 100 || !i)
            p.change.count = GB_DAMAGE_FULL;
        gb_damage_since(&hist, p.base, &p.change, &p.repair);
        struct gb_damage draw, shown;
        struct gb_working_stamp next;
        gb_damage_working(&p, DMG_W, DMG_H, &scratch, &draw, &next);
        gb_damage_since(&hist, display, &p.change, &shown);
        CHECK(gb_damage_display_base(&hist, display) == (display != 0));
        bool commit = i >= 50 && i < 85 ? false : (i % 3 != 1);
        for (int y = 0; y < DMG_H; ++y)
            for (int x = 0; x < DMG_W; ++x) {
                if (dmg_covered(&draw, x, y))
                    working[y][x] = scene[y][x];
                if (dmg_covered(&p.repair, x, y))
                    slots[slot][y][x] = working[y][x];
                CHECK(slots[slot][y][x] == scene[y][x]);
                CHECK(working[y][x] == scene[y][x] || dmg_covered(&next.missing, x, y));
                CHECK((unsigned)displayed[y][x] == scene[y][x] || dmg_covered(&shown, x, y));
                if (commit)
                    displayed[y][x] = (int)scene[y][x];
            }
        gb_damage_advance(&hist, seq, display, &p.change, i < 9 ? 0 : SIZE_MAX);
        scratch = next;
        if (i % 13 == 7) {
            memset(working, 0xff, sizeof(working));
            scratch = (struct gb_working_stamp){};
        }
        if (commit)
            display = seq;
        base[slot] = seq;
    }
    CHECK(hist.used < 10 && hist.bytes > 0 && !gb_damage_display_base(&hist, seq + 1));
    gb_damage_history_free(&hist);
    CHECK(!hist.levels && !hist.bytes);
}
static void dmg_repaint_trials(void)
{
    struct gb_repaint_policy p = {};
    struct gb_repaint_domain d = {.device = 83, .format = 73, .width = 802, .height = 40};
    struct gb_repaint_choice choices[6];
    uint64_t sequence = 0;
    unsigned rects = 0;
    for (unsigned i = 0; i < 6; ++i) {
        choices[i] = gb_repaint_choose(&p, d, ++sequence, 81, 325, false);
        CHECK(choices[i].token && choices[i].token == choices[0].token);
        rects += choices[i].mode == GB_REDRAW_DRAW_RECTS;
    }
    CHECK(rects == 3 && !gb_repaint_choose(&p, d, ++sequence, 81, 325, false).token);
    for (unsigned i = 6; i--;) {
        bool partial = choices[i].mode == GB_REDRAW_DRAW_RECTS;
        gb_repaint_finish(&p, choices[i], i == 2 ? 20000 : partial ? 400 : 800, false);
    }
    for (unsigned i = 0; i < 64; ++i) {
        struct gb_repaint_choice best = gb_repaint_choose(&p, d, ++sequence, 81, 325, false);
        CHECK(!best.token && best.mode == GB_REDRAW_DRAW_RECTS);
    }
    struct gb_repaint_choice retired = gb_repaint_choose(&p, d, ++sequence, 81, 325, false);
    CHECK(retired.token);
    ++d.device;
    struct gb_repaint_choice first = gb_repaint_choose(&p, d, ++sequence, 81, 325, false);
    CHECK(first.token != retired.token);
    gb_repaint_finish(&p, retired, 1, false);
    gb_repaint_finish(&p, first, 0, false);
    struct gb_repaint_choice retry = gb_repaint_choose(&p, d, ++sequence, 81, 325, false);
    CHECK(retry.token == first.token && retry.mode == first.mode);
    gb_repaint_finish(&p, retry, 0, true);
    CHECK(!gb_repaint_choose(&p, d, ++sequence, 81, 325, false).token);
    for (unsigned i = 0; i <= GB_REPAINT_PROFILES; ++i)
        CHECK(gb_repaint_choose(&p, d, ++sequence, (size_t)1 << i, 319, true).token);
    CHECK(gb_repaint_choose(&p, d, ++sequence, 81, 325, false).token != first.token);
}
static void dmg_replacement_space(void)
{
    for (uint64_t b = 0; b < 32; ++b)
        for (uint64_t a = 0; a < 20; ++a)
            for (uint64_t c = 0; c < 20; ++c)
                for (unsigned slots = 1; slots <= 2; ++slots) {
                    uint64_t last = 0, largest = a > c ? a : c;
                    for (uint64_t s = 1; s <= b; ++s)
                        if (a + c + s + (slots == 1 ? 0 : (s > largest ? s : largest)) <= b)
                            last = s;
                    CHECK(gb_gpu_preferred_bytes(b, a + c, largest, slots > 1) == last);
                    const uint64_t removed[] = {0, a, c, UINT64_MAX};
                    for (unsigned i = 0; i < 4; ++i) {
                        struct gb_gpu_demand d = {};
                        gb_gpu_demand_add(&d, a);
                        gb_gpu_demand_add(&d, removed[i]);
                        gb_gpu_demand_add(&d, c);
                        CHECK(gb_gpu_demand_except(&d, removed[i], b, slots > 1) == last);
                    }
                }
    struct gb_gpu_demand large = {};
    gb_gpu_demand_add(&large, UINT64_MAX);
    gb_gpu_demand_add(&large, UINT64_MAX);
    CHECK(!gb_gpu_demand_except(&large, UINT64_MAX, UINT64_MAX, false));
    CHECK(gb_gpu_preferred_bytes(UINT64_MAX, 0, 0, true) == UINT64_MAX / 2);
    CHECK(gb_gpu_preferred_bytes(370000, 133120, 133120, true) == 103760);
    CHECK(gb_gpu_preferred_bytes(370000, 90112, 90112, true) == 139944);
}
static void test_damage(void)
{
    dmg_region();
    dmg_repaint_trials();
    dmg_replacement_space();
    struct gb_render_patch edge = {
        .scene = 1,
        .sequence = 1,
        .mode = GB_REDRAW_DIRECT,
        .repair = {.count = 1, .rects = {{INT32_MAX - 2, 0, INT32_MAX - 1, 1}}}};
    struct gb_damage draw;
    struct gb_working_stamp next;
    gb_damage_working(&edge, INT32_MAX, 1, nullptr, &draw, &next);
    CHECK(draw.count == 1 && edge.copied_pixels == 1);
    ++edge.repair.rects[0].r;
    gb_damage_working(&edge, INT32_MAX, 1, nullptr, &draw, &next);
    CHECK(draw.count == GB_DAMAGE_FULL && edge.copied_pixels == INT32_MAX);
    for (uint32_t i = GB_REDRAW_BOX; i < GB_REDRAW_MODE_COUNT; ++i)
        dmg_histories(i);
    puts("physical region covers, exact area, aged slots, stale scratch and skipped surface "
         "commits passed");
}

/* ---- 4. text_wire_test --------------------------------------------------- */
static void tw_scalar(uint8_t *p, float value)
{
    uint32_t bits;
    memcpy(&bits, &value, 4);
    gb_put_u32(p, bits);
}
static void tw_profile_check(struct gb_text_style style)
{
    style.weight = 567;
    style.width = 6;
    style.slant = 2;
    style.hinting = 3;
    style.align = 2;
    style.flags = GB_TEXT_FLAGS;
    style.lines = 3;
    style.letter_spacing = 1.25f;
    style.word_spacing = 2.5f;
    style.line_height = 1.75f;
    style.baseline_shift = -3.5f;
    style.decoration = 7;
    style.decoration_style = 4;
    style.decoration_color = 0x90234567;
    style.decoration_thickness = 1.125f;
    style.palette = 2;
    style.optical_sizing = 1;
    uint8_t bytes[1024], copy[1024];
    memset(bytes, 0xa5, sizeof(bytes));
    uint32_t size, written;
    CHECK(gb_text_profile_size(&style, &size) == 0 && size == 180 &&
          gb_text_profile_write(&style, bytes, sizeof(bytes), &written) == 0 && written == size);
    CHECK(gb_get_u32(bytes) == 0x31505447 && gb_get_u32(bytes + 4) == 180 &&
          gb_get_u32(bytes + 8) == style.foreground && gb_get_u32(bytes + 24) == GB_TEXT_FLAGS &&
          gb_get_u32(bytes + 32) == 567 && gb_get_u32(bytes + 36) == 6 &&
          gb_get_u32(bytes + 72) == 2 && gb_get_u32(bytes + 76) == 2 &&
          gb_get_u32(bytes + 84) == 2 && gb_get_u32(bytes + 88) == 3 &&
          gb_get_u32(bytes + 92) == 7 && gb_get_u32(bytes + 100) == style.decoration_color &&
          gb_get_u32(bytes + 108) == 1 && bytes[size] == 0xa5);
    struct gb_text_style decoded;
    CHECK(gb_text_profile_decode((struct gb_bytes){bytes, size}, &decoded) == 0);
    static_assert(offsetof(struct gb_text_style, families) == 80);
    CHECK(!memcmp(&decoded, &style, 80));
    const struct gb_bytes expected[] = {style.families, style.locale,     style.ellipsis,
                                        style.features, style.variations, style.palette_overrides};
    const struct gb_bytes actual[] = {decoded.families,   decoded.locale,
                                      decoded.ellipsis,   decoded.features,
                                      decoded.variations, decoded.palette_overrides};
    for (unsigned i = 0; i < 6; ++i)
        CHECK(expected[i].length == actual[i].length &&
              !memcmp(expected[i].data, actual[i].data, actual[i].length));
    memcpy(copy, bytes, sizeof(bytes));
    const uint32_t offsets[] = {4, 16, 20, 72, 76, 84, 88};
    for (unsigned i = 0; i < sizeof(offsets) / sizeof(*offsets); ++i) {
        uint8_t previous[sizeof(decoded)];
        memcpy(previous, &decoded, sizeof(decoded));
        gb_put_u32(bytes + offsets[i], UINT32_MAX);
        CHECK(gb_text_profile_decode((struct gb_bytes){bytes, size}, &decoded) < 0 &&
              !memcmp(previous, &decoded, sizeof(decoded)));
        memcpy(bytes, copy, sizeof(bytes));
    }
    for (uint32_t length = 0; length < size; ++length)
        CHECK(gb_text_profile_decode((struct gb_bytes){bytes, length}, &decoded) == -EPROTO);
    CHECK(gb_text_profile_decode((struct gb_bytes){bytes, size},
                                 (struct gb_text_style *)(void *)bytes) == -EINVAL &&
          !memcmp(bytes, copy, sizeof(bytes)));
    CHECK(gb_text_profile_write(&style, bytes, size - 1, &written) == -ENOSPC &&
          !memcmp(bytes, copy, sizeof(bytes)) && written == size);
    gb_put_u32(bytes, GB_RENDER_TEXT);
    CHECK(gb_text_profile_decode((struct gb_bytes){bytes, size}, &decoded) == -EPROTO);
}
static void test_text_wire(void)
{
    struct gb_text_style style = gb_text_style_default();
    uint8_t features[16], axes[16], palette[16];
    gb_put_u32(features, 0x6b65726e);
    gb_put_u32(features + 4, 0);
    gb_put_u32(features + 8, 0x746e756d);
    gb_put_u32(features + 12, 1);
    gb_put_u32(axes, 0x77647468);
    tw_scalar(axes + 4, 90);
    gb_put_u32(axes + 8, 0x77676874);
    tw_scalar(axes + 12, 500);
    gb_put_u32(palette, 0);
    gb_put_u32(palette + 4, 0xff123456);
    gb_put_u32(palette + 8, 2);
    gb_put_u32(palette + 12, 0xffabcdef);
    style.features = (struct gb_bytes){features, sizeof(features)};
    style.variations = (struct gb_bytes){axes, sizeof(axes)};
    style.palette_overrides = (struct gb_bytes){palette, sizeof(palette)};
    style.foreground = 0x80123456;
    style.size = 16.25f;
    tw_profile_check(style);
    uint8_t bytes[1024], original[1024];
    memset(bytes, 0xa5, sizeof(bytes));
    uint32_t length = 99;
    CHECK(gb_text_prefix_write(&style, 5, bytes, sizeof(bytes), &length) == 0 && length == 228);
    CHECK(gb_get_u32(bytes) == 0x33545247 && gb_get_u32(bytes + 4) == 233 &&
          gb_get_u32(bytes + 48) == 0x80123456 && gb_get_u32(bytes + 80) == 400 &&
          gb_get_u32(bytes + 84) == 5 && gb_get_u32(bytes + 120) == 2 &&
          gb_get_u32(bytes + 124) == 2 && gb_get_u32(bytes + 132) == 2 &&
          gb_get_u32(bytes + 136) == 3);
    CHECK(bytes[180] == 0x6e && bytes[181] == 0x72 && bytes[182] == 0x65 && bytes[183] == 0x6b);
    memcpy(bytes + length, "hello", 5);
    struct gb_text_geometry geometry = {.identity = 7,
                                        .width = 101,
                                        .height = 33,
                                        .pixel_width = 148,
                                        .pixel_height = 49,
                                        .stride = 640,
                                        .scale = 175,
                                        .background = 0xff010203,
                                        .padding = 3.5f};
    CHECK(gb_text_place(bytes, &geometry) == 0 && gb_get_u64(bytes + 32) == 175);
    struct gb_text_style decoded;
    struct gb_text_geometry decoded_geometry;
    struct gb_bytes text;
    CHECK(gb_text_decode(bytes, 233, &decoded, &decoded_geometry, &text) == 0 && text.length == 5 &&
          !memcmp(text.data, "hello", 5));
    CHECK(decoded_geometry.identity == 7 && decoded_geometry.padding == 3.5f &&
          decoded.size == 16.25f && decoded.features.length == 16 &&
          !memcmp(decoded.features.data, features, 16));
    uint32_t checked;
    CHECK(gb_text_prefix_size(&decoded, &checked) == 0 && checked == length);
    memcpy(original, bytes, sizeof(bytes));
    const uint32_t offsets[] = {4, 60, 64, 68, 120, 124, 132, 136, 36};
    for (unsigned i = 0; i < sizeof(offsets) / sizeof(*offsets); ++i) {
        gb_put_u32(bytes + offsets[i], UINT32_MAX);
        uint8_t sentinel[sizeof(decoded)], old_geometry[sizeof(decoded_geometry)];
        memcpy(sentinel, &decoded, sizeof(decoded));
        memcpy(old_geometry, &decoded_geometry, sizeof(decoded_geometry));
        struct gb_bytes old_text = text;
        CHECK(gb_text_decode(bytes, 233, &decoded, &decoded_geometry, &text) < 0 &&
              !memcmp(sentinel, &decoded, sizeof(decoded)) &&
              !memcmp(old_geometry, &decoded_geometry, sizeof(decoded_geometry)) &&
              text.data == old_text.data && text.length == old_text.length);
        memcpy(bytes, original, sizeof(bytes));
    }
    gb_put_u32(bytes, 0x31545247);
    CHECK(gb_text_decode(bytes, 233, &decoded, &decoded_geometry, &text) == -EPROTO);
    memcpy(bytes, original, sizeof(bytes));
    CHECK(gb_text_decode(bytes, 233, (struct gb_text_style *)(void *)bytes, &decoded_geometry,
                         &text) == -EINVAL &&
          !memcmp(bytes, original, sizeof(bytes)));
    geometry.pixel_height = 48;
    CHECK(gb_text_place(bytes, &geometry) == -EINVAL && !memcmp(bytes, original, sizeof(bytes)));
    geometry.pixel_height = 49;
    geometry.scale = 0;
    CHECK(gb_text_place(bytes, &geometry) == -EINVAL && !memcmp(bytes, original, sizeof(bytes)));
    geometry.scale = 175;
    geometry.stride = 2;
    CHECK(gb_text_place(bytes, &geometry) == -EINVAL && !memcmp(bytes, original, sizeof(bytes)));
    uint32_t saved = 91;
    style.weight = 1001;
    CHECK(gb_text_prefix_write(&style, 0, bytes, sizeof(bytes), &saved) == -EINVAL && saved == 91 &&
          !memcmp(bytes, original, sizeof(bytes)));
    style.weight = 400;
    CHECK(gb_text_prefix_write(&style, 0, bytes, 10, &saved) == -ENOSPC && saved == 91 &&
          !memcmp(bytes, original, sizeof(bytes)));
    CHECK(gb_text_prefix_write(&style, UINT32_MAX, bytes, sizeof(bytes), &saved) == -EOVERFLOW &&
          saved == 91);
    CHECK(gb_text_prefix_write(&decoded, 0, bytes, sizeof(bytes), &saved) == -EINVAL);
    gb_put_u32(features + 8, 0x6b65726e);
    CHECK(gb_text_prefix_size(&style, &saved) == -EINVAL && saved == 91);
    gb_put_u32(features + 8, 0x746e756d);
    gb_put_u32(features + 12, UINT32_MAX);
    CHECK(gb_text_prefix_size(&style, &saved) == -EINVAL);
    gb_put_u32(features + 12, 1);
    tw_scalar(axes + 4, __builtin_nanf(""));
    CHECK(gb_text_prefix_size(&style, &saved) == -EINVAL);
    tw_scalar(axes + 4, 90);
    gb_put_u32(palette + 8, UINT16_MAX);
    CHECK(gb_text_prefix_size(&style, &saved) == -EINVAL);
    gb_put_u32(palette + 8, 2);
    style.locale = (struct gb_bytes){(const uint8_t *)"\xff", 1};
    CHECK(gb_text_prefix_size(&style, &saved) == -EILSEQ);
    style = gb_text_style_default();
    CHECK(gb_text_profile_write(&style, bytes, sizeof(bytes), &saved) == 0);
    struct gb_text_run run = {
        .profile = {bytes, saved}, .text = GB_BYTES_LITERAL("shared"), .identity = 8};
    CHECK(gb_text_run_validate(&run) == 0 && gb_text_profile_decode(run.profile, &decoded) == 0 &&
          decoded.size == style.size && decoded.families.data >= bytes &&
          decoded.families.data < bytes + saved);
    run.text = (struct gb_bytes){nullptr, 0};
    CHECK(gb_text_run_validate(&run) == 0);
    run.text.length = 1;
    CHECK(gb_text_run_validate(&run) == -EINVAL);
    run.text = (struct gb_bytes){(const uint8_t *)"\xc0", 1};
    CHECK(gb_text_run_validate(&run) == -EILSEQ);
    run.text = GB_BYTES_LITERAL("valid");
    run.identity = 0;
    CHECK(gb_text_run_validate(&run) == -EINVAL);
    run.identity = 8;
    gb_put_u32(bytes + 32, 1001);
    CHECK(gb_text_run_validate(&run) == -EINVAL);
    puts("text wire: current LE fields, explicit scale, canonical arrays, overflow/alias rejection "
         "and unchanged failed outputs passed");
}

/* ---- 5. raster_scale_test ------------------------------------------------ */
static uint32_t rs_oracle(gb_raster_scale s, uint32_t logical, bool fixed)
{
    if (!logical)
        return 0;
    double factor = s & gb_scale_tag ? gb_scale_factor(s) : (double)s;
    double denominator = s & gb_scale_tag ? 1 : 120;
    if (fixed)
        denominator /= 256;
    uint32_t left = 1, right = INT32_MAX;
    double upper = (double)right + (fixed ? 0.5 : 0);
    double delta = fma((double)logical, factor, -upper * denominator);
    if (fixed ? delta >= 0 : delta > 0)
        return 0;
    while (left < right) {
        uint32_t mid = left + (right - left) / 2;
        double comparison =
            fma((double)logical, factor, -((double)mid + (fixed ? 0.5 : 0)) * denominator);
        if (fixed ? comparison >= 0 : comparison > 0)
            left = mid + 1;
        else
            right = mid;
    }
    return left;
}
static void rs_verify(gb_raster_scale scale, uint32_t logical)
{
    CHECK(gb_scale_canonical(scale));
    uint32_t n = gb_scale_extent(scale, logical);
    CHECK(n == rs_oracle(scale, logical, false));
    CHECK((uint32_t)gb_scale_source_extent(scale, logical, n) ==
          (n ? rs_oracle(scale, logical, true) : 0));
}
static uint64_t rs_random_word(uint64_t *seed)
{
    uint64_t x = *seed;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    return *seed = x;
}
static void rs_frame_wire(void)
{
    struct gb_text_geometry target = {.identity = 37,
                                      .width = 641,
                                      .height = 31,
                                      .pixel_width = 792,
                                      .pixel_height = 39,
                                      .stride = 3200,
                                      .scale = gb_scale_from_factor(1.234567)};
    uint8_t command[GB_RENDER_FRAME_BYTES], text[GB_RENDER_HEADER + 128];
    struct gb_text_style style = gb_text_style_default(), decoded;
    uint32_t written;
    CHECK(!gb_text_prefix_write(&style, 0, text, sizeof(text), &written) &&
          !gb_text_place(text, &target) && gb_get_u64(text + 32) == target.scale);
    struct gb_text_geometry received;
    struct gb_bytes bytes;
    CHECK(!gb_text_decode(text, written, &decoded, &received, &bytes) &&
          received.scale == target.scale && received.pixel_width == 792 &&
          received.pixel_height == 39);
    CHECK(!gb_render_scene_frame(command, &target, 31) &&
          gb_get_u64(command + 40) == target.scale && gb_get_u32(command + 48) == 3200 &&
          gb_get_u32(command + 4) == GB_RENDER_FRAME_BYTES && !gb_get_u64(command + 76) &&
          !gb_get_u64(command + 84) && gb_render_frame_flags(command) == 0);
    gb_render_frame_bases(command, 17, 29);
    gb_render_frame_anchor(command, (struct gb_text_anchor){765, 11, 2}, 3);
    CHECK(gb_get_u64(command + 56) == 765 && gb_get_u32(command + 64) == 11 &&
          gb_get_u32(command + 68) == 2 && gb_get_u32(command + 72) == 3 &&
          gb_get_u64(command + 76) == 17 && gb_get_u64(command + 84) == 29);
    gb_render_frame_set_subpixel(command, GB_SUBPIXEL_VERTICAL_BGR);
    uint32_t subpx = 0;
    CHECK(gb_render_frame_has_subpixel(command, &subpx) && subpx == GB_SUBPIXEL_VERTICAL_BGR &&
          gb_render_frame_flags(command) == 0 && command[75] == GB_SUBPIXEL_VERTICAL_BGR + 1u &&
          (gb_get_u32(command + 72) & 0x00ffffffu) == 3u);
    CHECK(gb_render_frame_set_flags(command, 0) == 0);
    subpx = 0;
    CHECK(gb_render_frame_has_subpixel(command, &subpx) && subpx == GB_SUBPIXEL_VERTICAL_BGR);
    CHECK(gb_render_frame_set_flags(command, 1u) == -EINVAL &&
          gb_render_frame_set_flags(command, 1u << 1) == -EINVAL);
    ++target.pixel_width;
    CHECK(gb_render_scene_frame(command, &target, 31) == -EINVAL);
    gb_put_u64(text + 32, gb_scale_tag | UINT64_C(0x3ff0000000000000));
    CHECK(gb_text_decode(text, written, &decoded, &received, &bytes) < 0 &&
          received.scale == target.scale);
    gb_put_u32(text, UINT32_C(0x32545247));
    CHECK(gb_text_decode(text, written, &decoded, &received, &bytes) == -EPROTO);
}
static void test_raster_scale(void)
{
    rs_frame_wire();
    CHECK(!gb_scale_from_factor(-0.) && !gb_scale_from_factor(0.) && !gb_scale_from_factor(-1.) &&
          !gb_scale_from_factor(__builtin_huge_val()) && !gb_scale_from_factor(__builtin_nan("")));
    CHECK(!gb_scale_valid(0) && !gb_scale_valid(UINT64_MAX) && !gb_scale_valid(gb_scale_tag) &&
          !gb_scale_valid(UINT64_C(1) << 32));
    CHECK(gb_scale_from_factor(1.1) == 132 && gb_scale_extent(132, 100) == 110);
    CHECK(gb_scale_extent(30, UINT32_MAX) == UINT32_C(1073741824));
    CHECK(gb_scale_extent(gb_scale_from_factor(nextafter(1.1, __builtin_huge_val())), 100) == 111);
    CHECK(gb_scale_extent(gb_scale_from_factor(nextafter(1.1, 0)), 100) == 110);
    CHECK(!gb_scale_canonical(gb_scale_tag | UINT64_C(0x3ff0000000000000)));
    const double factors[] = {DBL_TRUE_MIN,     DBL_MIN,  nextafter(1., 0), 1.,
                              nextafter(1., 2), 1.234567, 0.5009765625,     0.501953125,
                              8388607.998,      8388608., INT32_MAX,        DBL_MAX};
    const uint32_t dims[] = {0, 1, 2, 3, 31, 120, 256, 641, 16777217, INT32_MAX, UINT32_MAX};
    for (size_t i = 0; i < sizeof(factors) / sizeof(*factors); ++i) {
        gb_raster_scale s = gb_scale_from_factor(factors[i]);
        CHECK(gb_scale_factor(s) == factors[i]);
        for (size_t j = 0; j < sizeof(dims) / sizeof(*dims); ++j)
            rs_verify(s, dims[j]);
    }
    uint64_t seed = UINT64_C(0x3fe34d51e7721647);
    for (unsigned i = 0; i < 18000; ++i) {
        uint64_t raw = rs_random_word(&seed);
        uint32_t dim = (uint32_t)(raw >> 33) + 1;
        if (dim > INT32_MAX)
            --dim;
        uint32_t n = (uint32_t)raw | 1;
        CHECK(gb_scale_from_factor((double)n / 120) == n);
        rs_verify(n, dim);
        uint64_t bits =
            (raw & UINT64_C(0x000fffffffffffff)) | ((UINT64_C(965) + (raw >> 55) % 92) << 52);
        double factor;
        memcpy(&factor, &bits, sizeof(factor));
        rs_verify(gb_scale_from_factor(factor), dim);
    }
    puts("raster scale: canonical densities, adjacent binary64 edges, i32 extents and 24.8 crops "
         "match independent fused comparisons");
}

/* ---- 6. render_test (out-of-process gaybar-render IPC) ------------------- */
static struct gb_reactor *rt_reactor;
static struct gb_hit_image *rt_latest_hit;
static struct gb_worker_notice rt_await(struct gb_worker *worker, enum gb_worker_notice_kind wanted)
{
    uint64_t deadline = test_deadline();
    for (;;) {
        CHECK(gb_worker_progress(worker) == 0);
        struct gb_worker_notice notice;
        int next;
        while ((next = gb_worker_next(worker, &notice)) > 0) {
            if (notice.kind == wanted)
                return notice;
            if (notice.kind == GB_WORKER_NOTICE_FAILED && wanted == GB_WORKER_NOTICE_CLOSED)
                continue;
            fprintf(stderr, "render notice: kind=%u status=%d wanted=%u\n", notice.kind,
                    notice.status, wanted);
            CHECK(false);
        }
        CHECK(next == 0 && test_now() < deadline);
        struct gb_io_event events[32];
        size_t count;
        CHECK(gb_reactor_poll(rt_reactor, events, 32, deadline, &count) == 0 && count);
        for (size_t i = 0; i < count; ++i)
            CHECK(gb_event_dispatch(&events[i]) == 0);
    }
}
static uint32_t rt_job(uint8_t bytes[1024], uint64_t offset, uint64_t id, const char *text,
                       uint32_t background, uint32_t foreground)
{
    const uint8_t family[] = {9, 0, 0, 0, 'N', 'o', 't', 'o', ' ', 'S', 'a', 'n', 's'};
    const uint8_t figures[] = {0x6d, 0x75, 0x6e, 0x74, 1, 0, 0, 0};
    struct gb_text_style style = gb_text_style_default();
    style.foreground = foreground;
    style.size = 16;
    style.lines = 1;
    style.families = (struct gb_bytes){family, sizeof(family)};
    style.features = (struct gb_bytes){figures, sizeof(figures)};
    style.locale = GB_BYTES_LITERAL("en");
    uint32_t count = (uint32_t)strlen(text), prefix;
    CHECK(gb_text_prefix_write(&style, count, bytes, 1024, &prefix) == 0);
    CHECK(prefix + count <= 1024);
    memcpy(bytes + prefix, text, count);
    const struct gb_text_geometry geometry = {.offset = offset,
                                              .identity = id,
                                              .width = 400,
                                              .height = 40,
                                              .pixel_width = 500,
                                              .pixel_height = 50,
                                              .stride = 2016,
                                              .scale = 150,
                                              .background = background,
                                              .padding = 12};
    CHECK(gb_text_place(bytes, &geometry) == 0);
    return prefix + count;
}
static uint64_t rt_invoke(struct gb_worker *worker, const uint8_t *bytes, uint32_t length)
{
    uint64_t sequence;
    CHECK(gb_worker_invoke(worker, bytes, length, test_deadline(), &sequence) == 0);
    struct gb_worker_notice notice = rt_await(worker, GB_WORKER_NOTICE_RESULT);
    struct gb_render_result result;
    CHECK(!notice.status && notice.sequence == sequence && notice.records == 1 &&
          gb_render_result_read(notice.bytes, notice.length, sequence, &result) == 0 &&
          !result.error && !result.unresolved && !result.scene && !result.revision);
    return sequence;
}
static struct gb_render_result rt_scene_invoke(struct gb_worker *worker, const uint8_t *bytes,
                                               uint32_t length, int fd)
{
    uint64_t sequence;
    int r = fd >= 0
                ? gb_worker_invoke_resource(worker, bytes, length, fd, test_deadline(), &sequence)
                : gb_worker_invoke(worker, bytes, length, test_deadline(), &sequence);
    CHECK(!r);
    if (fd >= 0)
        CHECK(close(fd) == 0);
    struct gb_worker_notice notice = rt_await(worker, GB_WORKER_NOTICE_RESULT);
    struct gb_render_result result;
    CHECK(!notice.status && notice.records == 1 &&
          gb_render_result_read(notice.bytes, notice.length, sequence, &result) == 0);
    CHECK(notice.has_resource == ((result.flags & GB_RENDER_HIT_IMAGE) != 0));
    if (notice.has_resource) {
        CHECK(!result.error && length == GB_RENDER_FRAME_BYTES &&
              gb_get_u32(bytes) == GB_RENDER_SCENE_FRAME);
        int received = -1;
        CHECK(gb_worker_take_resource(worker, sequence + 1, &received) == -ESTALE &&
              received == -1);
        CHECK(gb_worker_take_resource(worker, sequence, &received) == 0 && received >= 0);
        struct gb_hit_context expected = {.scene = result.scene,
                                          .geometry = result.hit_geometry,
                                          .sources = 5,
                                          .boxes = 5,
                                          .width = gb_get_u32(bytes + 32),
                                          .height = gb_get_u32(bytes + 36)};
        CHECK(gb_hit_image_map(&rt_latest_hit, received, &expected, 1 << 20) == 0 &&
              close(received) == 0);
        CHECK(gb_worker_take_resource(worker, sequence, &received) == -ENOENT && received == -1);
        uint64_t hit;
        CHECK(gb_hit_image_count(rt_latest_hit) == 5 &&
              gb_hit_image_query(rt_latest_hit, 5, 5, &hit) == 1 && hit == 2 &&
              gb_hit_image_query(rt_latest_hit, 80, 5, &hit) == 1 && hit == 4);
    }
    return result;
}
static struct gb_render_result rt_scene_meta(struct gb_worker *worker, uint32_t operation,
                                             uint64_t revision, int fd)
{
    uint8_t bytes[GB_RENDER_META_BYTES];
    CHECK(gb_render_scene_meta(bytes, operation, 17, revision) == 0);
    return rt_scene_invoke(worker, bytes, sizeof(bytes), fd);
}
static int rt_scene_file(const struct gb_scene_image_source *source, uint64_t revision)
{
    int fd;
    CHECK(gb_scene_image_prepare(&fd, source, 17, revision, 1 << 20, nullptr) == 0);
    return fd;
}
static void rt_scene_roundtrip(struct gb_worker *worker, uint8_t *pixels)
{
    struct paint_layout layout;
    struct gb_geometry_frame *geometry = paint_geometry(&layout);
    struct scene_content content = make_scene_content();
    struct gb_scene_image_source source = scene_source(geometry, &content);
    source.hit_test = true;
    uint64_t before = gb_render_observe(pixels);
    struct gb_render_result result =
        rt_scene_meta(worker, GB_RENDER_SCENE_LOAD, 1, rt_scene_file(&source, 1));
    CHECK(!result.error && result.scene == 17 && result.revision == 1 &&
          gb_render_observe(pixels) == before);
    const struct gb_text_geometry target = {.identity = 17,
                                            .width = 100,
                                            .height = 40,
                                            .pixel_width = 125,
                                            .pixel_height = 50,
                                            .stride = 512,
                                            .scale = 150};
    uint8_t command[GB_RENDER_FRAME_BYTES];
    CHECK(gb_render_scene_frame(command, &target, 1) == 0);
    result = rt_scene_invoke(worker, command, sizeof(command), -1);
    CHECK(!result.error && !result.unresolved && gb_render_observe(pixels) == result.sequence);
    uint64_t hit_geometry = result.hit_geometry;
    struct gb_hit_image *original_hits = rt_latest_hit;
    gb_hit_image_acquire(original_hits);
    uint32_t color;
    memcpy(&color, pixels + GB_RENDER_CONTROL + 512 + 4, 4);
    CHECK(color == 0xffff0000);
    memcpy(&color, pixels + GB_RENDER_CONTROL + 26 * 512 + 4, 4);
    CHECK(color == 0xff00ff00);
    memcpy(&color, pixels + GB_RENDER_CONTROL + 512 + 100 * 4, 4);
    CHECK(color == 0xff0000ff);
    uint8_t saved[GB_RENDER_CONTROL + 512 * 50];
    memcpy(saved, pixels, sizeof(saved));
    content.fonts[0].size = FLT_MAX;
    result = rt_scene_meta(worker, GB_RENDER_SCENE_LOAD, 2, rt_scene_file(&source, 2));
    CHECK(!result.error && !memcmp(saved, pixels, sizeof(saved)));
    CHECK(gb_render_scene_frame(command, &target, 2) == 0);
    result = rt_scene_invoke(worker, command, sizeof(command), -1);
    CHECK(result.error == -ERANGE && result.node == 2 && !memcmp(saved, pixels, sizeof(saved)));
    CHECK(gb_render_scene_frame(command, &target, 1) == 0);
    result = rt_scene_invoke(worker, command, sizeof(command), -1);
    CHECK(!result.error && gb_render_observe(pixels) == result.sequence);
    result = rt_scene_meta(worker, GB_RENDER_SCENE_ABORT, 1, -1);
    CHECK(result.error == -ESTALE);
    result = rt_scene_meta(worker, GB_RENDER_SCENE_ABORT, 2, -1);
    CHECK(!result.error);
    content.fonts[0].size = 12;
    result = rt_scene_meta(worker, GB_RENDER_SCENE_LOAD, 2, rt_scene_file(&source, 2));
    CHECK(result.error == -ESTALE);
    content.texts[2] = GB_BYTES_LITERAL("Updated");
    result = rt_scene_meta(worker, GB_RENDER_SCENE_LOAD, 3, rt_scene_file(&source, 3));
    CHECK(!result.error);
    CHECK(gb_render_scene_frame(command, &target, 3) == 0);
    result = rt_scene_invoke(worker, command, sizeof(command), -1);
    CHECK(!result.error && gb_render_observe(pixels) == result.sequence &&
          result.hit_geometry == hit_geometry);
    before = result.sequence;
    CHECK(gb_render_scene_frame(command, &target, 1) == 0);
    result = rt_scene_invoke(worker, command, sizeof(command), -1);
    CHECK(result.error == -ESTALE && gb_render_observe(pixels) == before);
    result = rt_scene_meta(worker, GB_RENDER_SCENE_DROP, 2, -1);
    CHECK(result.error == -ESTALE);
    result = rt_scene_meta(worker, GB_RENDER_SCENE_DROP, 3, -1);
    CHECK(!result.error && gb_render_observe(pixels) == before);
    CHECK(gb_render_scene_frame(command, &target, 3) == 0);
    result = rt_scene_invoke(worker, command, sizeof(command), -1);
    CHECK(result.error == -ENOENT);
    uint64_t hit;
    CHECK(rt_latest_hit && gb_hit_image_query(rt_latest_hit, 5, 25, &hit) == 1 && hit == 3);
    CHECK(gb_hit_image_query(original_hits, 80, 5, &hit) == 1 && hit == 4);
    gb_hit_image_release(original_hits);
    gb_hit_image_release(rt_latest_hit);
    rt_latest_hit = nullptr;
    gb_geometry_frame_release(geometry);
    CHECK(!layout.references);
}
static void rt_pixel_roundtrip(struct gb_worker *worker, uint8_t *output)
{
    struct gb_pixel_pool *pool = nullptr;
    CHECK(!gb_pixel_pool_create(&pool, 1 << 20, 8));
    struct gb_pixel_asset *asset = pixel_scene_asset(pool);
    uint8_t command[GB_RENDER_FRAME_BYTES];
    CHECK(!gb_render_pixels_meta(command, GB_RENDER_PIXELS_LOAD, 700));
    int transferred = fcntl(gb_pixel_asset_fd(asset), F_DUPFD_CLOEXEC, 0);
    CHECK(transferred >= 0);
    struct gb_render_result result =
        rt_scene_invoke(worker, command, GB_RENDER_META_BYTES, transferred);
    CHECK(!result.error && result.scene == 700 && !result.revision);
    gb_pixel_asset_release(asset);
    gb_pixel_pool_release(pool);
    struct pixel_scene_content content = {.references = {{700, 0}, {700, 1}}};
    struct gb_scene_image_source source = pixel_scene_source(&content);
    int fd;
    CHECK(!gb_scene_image_prepare(&fd, &source, 31, 1, 1 << 20, nullptr) &&
          !gb_render_scene_meta(command, GB_RENDER_SCENE_LOAD, 31, 1));
    result = rt_scene_invoke(worker, command, GB_RENDER_META_BYTES, fd);
    CHECK(!result.error);
    CHECK(!gb_render_pixels_meta(command, GB_RENDER_PIXELS_DROP, 700));
    result = rt_scene_invoke(worker, command, GB_RENDER_META_BYTES, -1);
    CHECK(!result.error);
    const uint32_t scales[] = {120, 150, 180, 240};
    for (unsigned i = 0; i < 4; ++i) {
        struct gb_text_geometry target = {.identity = 31,
                                          .width = 24,
                                          .height = 16,
                                          .pixel_width = (24 * scales[i] + 119) / 120,
                                          .pixel_height = (16 * scales[i] + 119) / 120,
                                          .stride = 256,
                                          .scale = scales[i]};
        CHECK(!gb_render_scene_frame(command, &target, 1));
        result = rt_scene_invoke(worker, command, GB_RENDER_FRAME_BYTES, -1);
        unsigned x = 4 * scales[i] / 120, x2 = 12 * scales[i] / 120;
        CHECK(!result.error && !result.unresolved && gb_render_observe(output) == result.sequence &&
              gb_get_u32(output + GB_RENDER_CONTROL + x * 256 + x * 4) == 0xffff0000 &&
              gb_get_u32(output + GB_RENDER_CONTROL + x * 256 + x2 * 4) == 0xff00ff00);
    }
    uint64_t published = gb_render_observe(output);
    CHECK(!gb_scene_image_prepare(&fd, &source, 31, 2, 1 << 20, nullptr) &&
          !gb_render_scene_meta(command, GB_RENDER_SCENE_LOAD, 31, 2));
    result = rt_scene_invoke(worker, command, GB_RENDER_META_BYTES, fd);
    CHECK(result.error == -ENOENT && gb_render_observe(output) == published);
    CHECK(!gb_render_scene_meta(command, GB_RENDER_SCENE_DROP, 31, 1));
    result = rt_scene_invoke(worker, command, GB_RENDER_META_BYTES, -1);
    CHECK(!result.error);
}
static uint32_t rt_configured_job(uint8_t bytes[1024])
{
    const struct gb_bytes source =
        GB_BYTES_LITERAL("schema 1\n"
                         "theme font_size=\"${size}\" foreground=\"#40ff80\" {\n"
                         "    (array)font_family \"Noto Sans\"\n"
                         "    tokens size=16\n"
                         "}\n"
                         "view main type=text text=x { style font_weight=650 letter_spacing=0.5 "
                         "max_lines=1 { (array)features tnum } }\n"
                         "output view=main { style text_align=center { tokens size=17 } }\n");
    int fd;
    struct gb_schema_error error;
    struct gb_declarations *d = nullptr;
    CHECK(gb_declarations_prepare_file(&fd, source, 1 << 20, &error) == 0 &&
          gb_declarations_map_trusted(&d, fd, 1 << 20) == 0 && close(fd) == 0);
    const struct gb_decl_node *root = gb_declarations_node(d, gb_declarations_view(d, 0)->root);
    struct gb_style_layer layers[] = {{gb_declarations_runtime(d)->theme, false},
                                      {gb_declarations_output(d, 0)->style, false},
                                      {root->style, false}};
    struct gb_style_cascade *cascade = nullptr;
    struct gb_typography *profile = nullptr;
    CHECK(gb_style_cascade_create(&cascade, d, layers, 3, 1 << 20, nullptr) == 0 &&
          gb_typography_create(&profile, cascade, nullptr, 1 << 20, nullptr) == 0);
    uint32_t pending;
    (void)gb_typography_unclaimed(profile, &pending);
    CHECK(!pending);
    const char *text = "Configured ffi 0123";
    uint32_t text_bytes = (uint32_t)strlen(text), prefix;
    CHECK(gb_text_prefix_write(gb_typography_style(profile), text_bytes, bytes, 1024, &prefix) ==
          0);
    CHECK(prefix + text_bytes <= 1024);
    memcpy(bytes + prefix, text, text_bytes);
    const struct gb_text_geometry place = {.identity = 1,
                                           .width = 400,
                                           .height = 40,
                                           .pixel_width = 500,
                                           .pixel_height = 50,
                                           .stride = 2016,
                                           .scale = 150,
                                           .background = 0xff203040,
                                           .padding = 12};
    CHECK(gb_text_place(bytes, &place) == 0);
    gb_typography_destroy(&profile);
    gb_style_cascade_release(cascade);
    gb_declarations_destroy(&d);
    return prefix + text_bytes;
}
static void ensure_fontconfig_env(char *tmp_dir, size_t tmp_cap)
{
    tmp_dir[0] = '\0';
    const char *fc = getenv("FONTCONFIG_FILE");
    if (fc && *fc && access(fc, R_OK) == 0)
        return;
    const char *font_dir = getenv("GB_TEST_FONT_DIR");
    if (!font_dir || !*font_dir)
        return;
    CHECK(snprintf(tmp_dir, tmp_cap, "/tmp/gaybar-render-ipc-XXXXXX") < (int)tmp_cap);
    CHECK(mkdtemp(tmp_dir) != nullptr);
    char conf_path[512];
    CHECK(snprintf(conf_path, sizeof(conf_path), "%s/fonts.conf", tmp_dir) <
          (int)sizeof(conf_path));
    FILE *fp = fopen(conf_path, "w");
    CHECK(fp != nullptr);
    CHECK(fprintf(fp, "<fontconfig><dir>%s</dir><cachedir>%s</cachedir></fontconfig>\n", font_dir,
                  tmp_dir) > 0);
    CHECK(fclose(fp) == 0 && setenv("FONTCONFIG_FILE", conf_path, 1) == 0);
}
static void pv_wipe_tree(int dir_fd)
{
    int dup_fd = fcntl(dir_fd, F_DUPFD_CLOEXEC, 0);
    CHECK(dup_fd >= 0);
    DIR *dir = fdopendir(dup_fd);
    CHECK(dir != nullptr);
    struct dirent *de;
    while ((de = readdir(dir)) != nullptr) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
            continue;
        struct stat st = {};
        CHECK(fstatat(dir_fd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) == 0);
        if (S_ISDIR(st.st_mode)) {
            int sub = openat(dir_fd, de->d_name, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
            CHECK(sub >= 0);
            pv_wipe_tree(sub);
            CHECK(close(sub) == 0 && unlinkat(dir_fd, de->d_name, AT_REMOVEDIR) == 0);
        } else {
            CHECK(unlinkat(dir_fd, de->d_name, 0) == 0);
        }
    }
    CHECK(closedir(dir) == 0);
}
static void cleanup_fontconfig_env(const char *tmp_dir)
{
    if (!tmp_dir || !*tmp_dir)
        return;
    int dfd = open(tmp_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd >= 0) {
        pv_wipe_tree(dfd);
        close(dfd);
    }
    (void)rmdir(tmp_dir);
}
static void test_render_worker(const char *renderer_bin)
{
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(gb_reactor_create(&rt_reactor, &config, &diagnostic) == 0);
    int arena = memfd_create("render-test", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
    CHECK(arena >= 0);
    size_t capacity = 4 * 1024 * 1024;
    CHECK(ftruncate(arena, (off_t)capacity) == 0 &&
          fcntl(arena, F_ADD_SEALS, F_SEAL_GROW | F_SEAL_SHRINK) == 0);
    uint8_t *pixels = mmap(nullptr, capacity, PROT_READ | PROT_WRITE, MAP_SHARED, arena, 0);
    CHECK(pixels != MAP_FAILED);
    memset(pixels, 0xa5, 2016 * 50 + GB_RENDER_CONTROL);
    struct gb_renderer_limits limits = {.retained_bytes = 1024 * 1024,
                                        .max_input_bytes = 65536,
                                        .max_output_bytes = GB_RENDER_REPLY_BYTES,
                                        .scene_bytes = 1 << 20,
                                        .workspace_bytes = 1 << 24};
    struct gb_worker *worker = nullptr;
    CHECK(gb_worker_start_renderer(&worker, rt_reactor, 90, renderer_bin, arena, &limits,
                                   test_deadline()) == 0);
    struct gb_worker_notice notice = rt_await(worker, GB_WORKER_NOTICE_READY);
    CHECK(!notice.status && !notice.length);
    uint8_t bytes[1024];
    uint32_t length = rt_job(bytes, 0, 1, "Gaybar \xe2\x80\xa2 012345", 0xff203040, 0xffe0e8f0);
    uint64_t sequence = rt_invoke(worker, bytes, length);
    CHECK(gb_render_observe(pixels) == sequence && !gb_get_u64(pixels + 8));
    for (unsigned i = 16; i < GB_RENDER_CONTROL; ++i)
        CHECK(pixels[i] == 0xa5);
    unsigned ink = 0;
    for (unsigned y = 0; y < 50; ++y) {
        uint32_t *row = (void *)(pixels + GB_RENDER_CONTROL + y * 2016);
        for (unsigned x = 0; x < 500; ++x)
            ink += row[x] != 0xff203040;
        for (unsigned x = 2000; x < 2016; ++x)
            CHECK(pixels[GB_RENDER_CONTROL + y * 2016 + x] == 0xa5);
    }
    CHECK(ink > 20 && *(uint32_t *)(pixels + GB_RENDER_CONTROL) == 0xff203040);
    uint8_t before[2016 * 50];
    memcpy(before, pixels + GB_RENDER_CONTROL, sizeof(before));
    gb_put_u32(bytes + 48, 0xffff8080);
    sequence = rt_invoke(worker, bytes, length);
    CHECK(gb_render_observe(pixels) == sequence &&
          memcmp(before, pixels + GB_RENDER_CONTROL, sizeof(before)));
    memcpy(before, pixels + GB_RENDER_CONTROL, sizeof(before));
    length = rt_configured_job(bytes);
    sequence = rt_invoke(worker, bytes, length);
    CHECK(gb_render_observe(pixels) == sequence &&
          memcmp(before, pixels + GB_RENDER_CONTROL, sizeof(before)));
    for (uint64_t id = 2; id < 10; ++id) {
        gb_put_u64(bytes + 16, id);
        sequence = rt_invoke(worker, bytes, length);
        CHECK(gb_render_observe(pixels) == sequence);
    }
    uint8_t drop[16];
    gb_put_u32(drop, GB_RENDER_DROP);
    gb_put_u32(drop + 4, sizeof(drop));
    gb_put_u64(drop + 8, 9);
    (void)rt_invoke(worker, drop, sizeof(drop));
    CHECK(gb_render_observe(pixels) == sequence);
    memcpy(before, pixels + GB_RENDER_CONTROL, sizeof(before));
    bytes[length - 1] = 0xff;
    CHECK(gb_worker_invoke(worker, bytes, length, test_deadline(), &sequence) == 0);
    notice = rt_await(worker, GB_WORKER_NOTICE_RESULT);
    struct gb_render_result rejected;
    CHECK(!notice.status &&
          gb_render_result_read(notice.bytes, notice.length, sequence, &rejected) == 0 &&
          rejected.error == -EILSEQ && !memcmp(before, pixels + GB_RENDER_CONTROL, sizeof(before)));
    length = rt_job(bytes, 0, 1, "", 0xff102030, 0xffffffff);
    sequence = rt_invoke(worker, bytes, length);
    CHECK(gb_render_observe(pixels) == sequence &&
          *(uint32_t *)(pixels + GB_RENDER_CONTROL) == 0xff102030);
    rt_scene_roundtrip(worker, pixels);
    rt_pixel_roundtrip(worker, pixels);
    CHECK(gb_worker_shutdown(worker, test_deadline()) == 0);
    notice = rt_await(worker, GB_WORKER_NOTICE_CLOSED);
    CHECK(!notice.status && gb_worker_destroy(&worker) == 0);
    CHECK(munmap(pixels, capacity) == 0 && close(arena) == 0 &&
          gb_reactor_destroy(&rt_reactor) == 0);
    puts("render service: isolated Fontations text and multiscale image resources, retained "
         "scenes after DROP, publication, stride canaries and malformed-job rollback passed");
}

struct gsp_fixture {
    unsigned references;
    struct gb_box_style styles[8];
    struct gb_visual_style visual_pill;
    struct gb_text_style font;
    struct gb_bytes texts[3];
    uint32_t sources[8], parents[8], arities[8], extents[8], profiles[8];
    uint8_t kinds[8];
    uint32_t backgrounds[8];
    bool use_visual_pill;
};
static const struct gb_box_style *gsp_style(const void *owner, uint64_t profile)
{
    const struct gsp_fixture *f = owner;
    return profile < 8 ? &f->styles[profile] : nullptr;
}
static void gsp_acquire(void *owner)
{
    ++((struct gsp_fixture *)owner)->references;
}
static void gsp_release(void *owner)
{
    struct gsp_fixture *f = owner;
    CHECK(f->references);
    --f->references;
}
static const struct gb_text_style *gsp_font(const void *owner, uint64_t index)
{
    const struct gsp_fixture *f = owner;
    return index == 0 ? &f->font : nullptr;
}
static int gsp_item(const void *owner, uint64_t node, uint64_t source,
                    struct gb_scene_image_item *item)
{
    (void)source;
    const struct gsp_fixture *f = owner;
    CHECK(node < 8);
    memset(item, 0, sizeof(*item));
    item->background = f->backgrounds[node];
    if (node == 2 && f->use_visual_pill)
        item->visual = &f->visual_pill;
    if (node == 1 || node == 4 || node == 5) {
        unsigned ti = node == 1 ? 0u : (node == 4 ? 1u : 2u);
        item->identity = 1001u + node;
        item->font = 0;
        item->text = f->texts[ti];
    }
    return 0;
}
static void gsp_init_fixture(struct gsp_fixture *f, struct gb_scene_image_source *out_src)
{
    static const uint32_t sources[8] = {100, 101, 102, 103, 104, 105, 106, 107};
    static const uint32_t parents[8] = {0, 1, 2, 3, 1, 2, 6, 7};
    static const uint32_t arities[8] = {5, 0, 0, 2, 0, 0, 0, 0};
    static const uint32_t extents[8] = {8, 1, 1, 3, 1, 1, 1, 1};
    static const uint32_t profiles[8] = {0, 1, 2, 3, 4, 5, 6, 7};
    static const uint8_t kinds[8] = {
        GB_VIEW_ROW,  GB_VIEW_TEXT,
        GB_VIEW_ROW,  (uint8_t)(GB_VIEW_SCROLL | GB_LAYOUT_DIRECT_CHILDREN),
        GB_VIEW_TEXT, GB_VIEW_TEXT,
        GB_VIEW_ROW,  GB_VIEW_ROW};
    static const uint32_t bgs[8] = {0x00000000u, 0xff203040u, 0xffff0000u, 0xff181c24u,
                                    0xff00aa00u, 0xff0000aau, 0xff404850u, 0xffff00ffu};
    memset(f, 0, sizeof(*f));
    memcpy(f->sources, sources, sizeof(sources));
    memcpy(f->parents, parents, sizeof(parents));
    memcpy(f->arities, arities, sizeof(arities));
    memcpy(f->extents, extents, sizeof(extents));
    memcpy(f->profiles, profiles, sizeof(profiles));
    memcpy(f->kinds, kinds, sizeof(kinds));
    memcpy(f->backgrounds, bgs, sizeof(bgs));
    f->font = gb_text_style_default();
    f->font.size = 12;
    f->texts[0] = GB_BYTES_LITERAL("CPU 10%");
    f->texts[1] = GB_BYTES_LITERAL("Row0");
    f->texts[2] = GB_BYTES_LITERAL("Row1");
    for (unsigned i = 0; i < 8; ++i) {
        f->styles[i] = gb_box_style_default();
        f->styles[i].shrink = 0;
        f->styles[i].align = GB_FLOW_START;
    }
    f->styles[0].lengths[GB_BOX_WIDTH] = 240;
    f->styles[0].lengths[GB_BOX_HEIGHT] = 40;
    f->styles[0].units &= ~UINT64_C(63);
    f->styles[1].lengths[GB_BOX_HEIGHT] = 20;
    f->styles[1].units &= ~(UINT64_C(7) << (3 * GB_BOX_HEIGHT));
    f->styles[1].firewall = GB_BOX_FIREWALL_TABULAR;
    f->styles[2].lengths[GB_BOX_WIDTH] = 40;
    f->styles[2].lengths[GB_BOX_HEIGHT] = 20;
    f->styles[2].units &= ~UINT64_C(63);
    f->styles[3].lengths[GB_BOX_WIDTH] = 40;
    f->styles[3].lengths[GB_BOX_HEIGHT] = 20;
    f->styles[3].units &= ~UINT64_C(63);
    f->styles[3].overflow = GB_BOX_SCROLL;
    f->styles[4].lengths[GB_BOX_WIDTH] = 40;
    f->styles[4].lengths[GB_BOX_HEIGHT] = 20;
    f->styles[4].units &= ~UINT64_C(63);
    f->styles[5].lengths[GB_BOX_WIDTH] = 40;
    f->styles[5].lengths[GB_BOX_HEIGHT] = 20;
    f->styles[5].units &= ~UINT64_C(63);
    f->styles[6].lengths[GB_BOX_WIDTH] = 30;
    f->styles[6].lengths[GB_BOX_HEIGHT] = 20;
    f->styles[6].units &= ~UINT64_C(63);
    f->styles[7].lengths[GB_BOX_WIDTH] = 20;
    f->styles[7].lengths[GB_BOX_HEIGHT] = 20;
    f->styles[7].units &= ~UINT64_C(63);
    f->styles[7].flags |= GB_BOX_FOLLOWER;
    f->styles[7].follower_tau = 20.0;

    f->visual_pill = gb_visual_style_default();
    f->visual_pill.flags = GB_VISUAL_HAS_RADIUS | GB_VISUAL_HAS_BG_LINEAR;
    for (unsigned k = 0; k < 4; ++k)
        f->visual_pill.border_radius[k] = 6.0f;
    f->visual_pill.background_linear = (struct gb_linear_color){1.0f, 0.0f, 0.0f, 1.0f};
    f->use_visual_pill = true;

    memset(out_src, 0, sizeof(*out_src));
    out_src->layout = (struct gb_layout_input){.count = 8,
                                               .sources = f->sources,
                                               .parents = f->parents,
                                               .offsets = f->arities,
                                               .children = f->extents,
                                               .profiles = f->profiles,
                                               .kinds = f->kinds,
                                               .owner = f,
                                               .style = gsp_style,
                                               .acquire = gsp_acquire,
                                               .release = gsp_release,
                                               .implicit = true};
    out_src->boxes = 8;
    out_src->fonts = 1;
    out_src->owner = f;
    out_src->font = gsp_font;
    out_src->item = gsp_item;
    out_src->hit_test = true;
}
static struct gb_render_result rt_raw_invoke(struct gb_worker *worker, const uint8_t *bytes,
                                             uint32_t length, int fd, int *out_hit_fd)
{
    uint64_t sequence;
    int r = fd >= 0
                ? gb_worker_invoke_resource(worker, bytes, length, fd, test_deadline(), &sequence)
                : gb_worker_invoke(worker, bytes, length, test_deadline(), &sequence);
    CHECK(!r);
    if (fd >= 0)
        CHECK(close(fd) == 0);
    struct gb_worker_notice notice = rt_await(worker, GB_WORKER_NOTICE_RESULT);
    struct gb_render_result result;
    CHECK(!notice.status && notice.records == 1 &&
          gb_render_result_read(notice.bytes, notice.length, sequence, &result) == 0);
    if (out_hit_fd)
        *out_hit_fd = -1;
    if (notice.has_resource) {
        int rec = -1;
        CHECK(gb_worker_take_resource(worker, sequence, &rec) == 0 && rec >= 0);
        if (out_hit_fd)
            *out_hit_fd = rec;
        else
            CHECK(close(rec) == 0);
    }
    return result;
}
static uint32_t build_patch_cmd(uint8_t *buf, uint32_t cap, uint64_t scene, uint64_t rev,
                                uint64_t base_rev, const struct gb_render_patch_op *ops,
                                uint32_t op_count)
{
    uint32_t at = GB_RENDER_PATCH_BYTES;
    for (uint32_t i = 0; i < op_count; ++i) {
        uint32_t wrote = 0;
        CHECK(gb_render_patch_op_write(buf + at, cap - at, &ops[i], &wrote) == 0);
        at += wrote;
    }
    struct gb_render_patch_header hdr = {.scene = scene,
                                         .revision = rev,
                                         .base_revision = base_rev,
                                         .total_length = at,
                                         .op_count = op_count,
                                         .flags = 0};
    CHECK(gb_render_patch_header_write(buf, &hdr) == 0);
    return at;
}
static void handoff_retarget(struct gb_worker *worker, uint64_t scene, uint64_t follower,
                             uint64_t target)
{
    uint8_t bytes[GB_RENDER_PATCH_BYTES + 32];
    struct gb_render_patch_op op = {
        .kind = GB_PATCH_FOLLOWER,
        .node = follower,
        .follower = {.target_box = target, .tau_usec = UINT32_C(4000000000)}};
    uint32_t length = build_patch_cmd(bytes, sizeof(bytes), scene, 2, 1, &op, 1);
    CHECK(!rt_raw_invoke(worker, bytes, length, -1, nullptr).error);
}
static void handoff_redraw(struct gb_worker *w, uint64_t scene, uint64_t revision)
{
    const struct gb_text_geometry tg = {.identity = scene,
                                        .offset = (scene - 80) * 131072,
                                        .width = 240,
                                        .height = 40,
                                        .pixel_width = 320,
                                        .pixel_height = 54,
                                        .stride = 1280,
                                        .scale = 160,
                                        .background = 0xff101820};
    uint8_t frame[GB_RENDER_FRAME_BYTES];
    CHECK(!gb_render_scene_frame(frame, &tg, revision));
    struct gb_render_result res = rt_raw_invoke(w, frame, sizeof(frame), -1, 0);
    CHECK(!res.error);
}
enum { handoff_TC_MAX = 32, handoff_TC_F = 2 };
struct handoff_actor {
    uint64_t box, target, identity;
};
struct handoff_tree_case {
    size_t refs;
    uint32_t sources[handoff_TC_MAX], parents[handoff_TC_MAX], arities[handoff_TC_MAX],
        extents[handoff_TC_MAX], profiles[handoff_TC_MAX], handoff_colors[handoff_TC_MAX];
    uint8_t kinds[handoff_TC_MAX];
    struct gb_box_style styles[handoff_TC_MAX];
    struct handoff_actor followers[2];
    unsigned marked;
};
static const struct gb_box_style *handoff_map_style(const void *memory, uint64_t profile)
{
    return &((const struct handoff_tree_case *)memory)->styles[profile];
}
static void handoff_hold_case(void *v)
{
    ++((struct handoff_tree_case *)v)->refs;
}
static void handoff_drop_case(void *v)
{
    struct handoff_tree_case *t = v;
    CHECK(t->refs);
    --t->refs;
}
static int handoff_map_actor(const void *owner, uint32_t ordinal, struct gb_scene_follower *out)
{
    const struct handoff_tree_case *t = owner;
    CHECK(ordinal < t->marked);
    const struct handoff_actor *a = &t->followers[ordinal];
    *out = (struct gb_scene_follower){.box = a->box, .target = a->target, .identity = a->identity};
    return 0;
}
static int handoff_map_item(const void *owner, uint64_t box, uint64_t source,
                            struct gb_scene_image_item *item)
{
    (void)source;
    *item = (struct gb_scene_image_item){
        .background = ((const struct handoff_tree_case *)owner)->handoff_colors[box]};
    return 0;
}
struct handoff_result_px {
    int x[2];
};
static const uint32_t handoff_colors[handoff_TC_F] = {0xffff00ff, 0xff00ffff};
static struct handoff_result_px handoff_actor_pixels(const uint8_t *pixels, uint64_t scene)
{
    struct handoff_result_px bounds = {.x = {-1, -1}};
    const uint8_t *base = pixels + (scene - 80) * 131072 + GB_RENDER_CONTROL;
    for (unsigned y = 0; y < 54; ++y)
        for (unsigned x = 0; x < 320; ++x) {
            uint32_t value;
            memcpy(&value, base + y * 1280 + 4 * x, 4);
            for (unsigned i = 0; i < handoff_TC_F; i++)
                if (value == handoff_colors[i] && (bounds.x[i] < 0 || x < (unsigned)bounds.x[i]))
                    bounds.x[i] = (int)x;
        }
    return bounds;
}
static struct handoff_result_px handoff_frame_case(struct gb_worker *worker, uint8_t *pixels,
                                                   uint64_t scene, unsigned rev, unsigned count,
                                                   struct handoff_actor first,
                                                   struct handoff_actor second, bool column)
{
    struct handoff_tree_case t = {};
    unsigned fcount = (unsigned)(first.box != UINT64_MAX) + (unsigned)(second.box != UINT64_MAX);
    CHECK(count >= 2 && count <= handoff_TC_MAX);
    for (unsigned i = 0; i < count; ++i) {
        t.kinds[i] = GB_VIEW_ROW;
        t.sources[i] = 100 + i;
        t.parents[i] = i;
        t.extents[i] = 1;
        t.profiles[i] = i;
        t.styles[i] = gb_box_style_default();
        t.styles[i].lengths[GB_BOX_WIDTH] = 24;
        t.styles[i].lengths[GB_BOX_HEIGHT] = 20;
        t.styles[i].units &= ~UINT64_C(63);
        t.styles[i].shrink = 0;
    }
    t.arities[0] = count - 1;
    t.extents[0] = count;
    t.kinds[0] = (column ? GB_VIEW_COLUMN : GB_VIEW_ROW) | GB_LAYOUT_DIRECT_CHILDREN;
    t.styles[0].lengths[GB_BOX_WIDTH] = 240;
    t.styles[0].lengths[GB_BOX_HEIGHT] = 40;

    t.followers[0] = first;
    t.followers[1] = second;
    t.marked = fcount;
    for (unsigned i = 0; i < fcount; i++) {
        uint64_t node = t.followers[i].box;
        CHECK(node < count);
        t.styles[node].flags |= GB_BOX_FOLLOWER;
        /* One physical pixel would take many seconds of wall time to move. */
        t.styles[node].follower_tau = 4000000.;
        t.handoff_colors[node] = handoff_colors[i];
    }
    struct gb_scene_image_source source = {.layout = {.count = count,
                                                      .sources = t.sources,
                                                      .parents = t.parents,
                                                      .offsets = t.arities,
                                                      .children = t.extents,
                                                      .profiles = t.profiles,
                                                      .kinds = t.kinds,
                                                      .style = handoff_map_style,
                                                      .owner = &t,
                                                      .acquire = handoff_hold_case,
                                                      .release = handoff_drop_case,
                                                      .implicit = true},
                                           .boxes = count,
                                           .owner = &t,
                                           .item = handoff_map_item,
                                           .follower_owner = &t,
                                           .follower = handoff_map_actor};
    int fd = -1;
    CHECK(!gb_scene_image_prepare(&fd, &source, scene, rev, 1 << 23, NULL));
    uint8_t meta[GB_RENDER_META_BYTES];
    CHECK(!gb_render_scene_meta(meta, GB_RENDER_SCENE_LOAD, scene, rev));
    struct gb_render_result res = rt_raw_invoke(worker, meta, sizeof(meta), fd, 0);
    CHECK(!res.error);
    handoff_redraw(worker, scene, rev);
    struct handoff_result_px bounds = handoff_actor_pixels(pixels, scene);
    CHECK(!t.refs);
    return bounds;
}

static void handoff_expect_case(const char *label, struct handoff_result_px got, int x0, int x1)
{
    bool pass = abs(got.x[0] - x0) <= 1 && abs(got.x[1] - x1) <= 1;
    if (!pass)
        fprintf(stderr, "follower handoff %s: got (%d,%d), expected (%d,%d)\n", label, got.x[0],
                got.x[1], x0, x1);
    CHECK(pass);
}
#define handoff_A(box, target, id) ((struct handoff_actor){(box), (target), (id)})
#define handoff_NONE handoff_A(UINT64_MAX, UINT64_MAX, 0)

static void test_follower_handoff(struct gb_worker *worker, uint8_t *pixels)
{
#define handoff_DRAW(id, rev, count, f, s)                                                         \
    handoff_frame_case(worker, pixels, (id), (rev), (count), (f), (s), false)
    handoff_expect_case("control full", handoff_DRAW(80, 1, 8, handoff_A(1, 7, 101), handoff_NONE),
                        192, -1);
    handoff_expect_case("old target removed",
                        handoff_DRAW(80, 2, 4, handoff_A(1, 2, 101), handoff_NONE), 192, -1);
    handoff_expect_case("control old target survives",
                        handoff_DRAW(81, 1, 8, handoff_A(1, 2, 101), handoff_NONE), 32, -1);
    handoff_expect_case("same actor at different box",
                        handoff_DRAW(81, 2, 4, handoff_A(3, 1, 101), handoff_NONE), 32, -1);
    handoff_expect_case("small initial scene",
                        handoff_DRAW(82, 1, 4, handoff_A(1, 3, 101), handoff_NONE), 64, -1);
    handoff_expect_case("new scene exceeds old layout allocation",
                        handoff_DRAW(82, 2, 17, handoff_A(1, 2, 101), handoff_NONE), 64, -1);
    handoff_expect_case("old identity", handoff_DRAW(83, 1, 8, handoff_A(1, 7, 101), handoff_NONE),
                        192, -1);
    handoff_expect_case("different identity",
                        handoff_DRAW(83, 2, 4, handoff_A(1, 2, 288), handoff_NONE), 32, -1);
    handoff_expect_case("old anonymous", handoff_DRAW(84, 1, 8, handoff_A(1, 7, 0), handoff_NONE),
                        192, -1);
    handoff_expect_case("new anonymous", handoff_DRAW(84, 2, 4, handoff_A(1, 2, 0), handoff_NONE),
                        32, -1);
    handoff_expect_case("duplicate old actors",
                        handoff_DRAW(85, 1, 8, handoff_A(1, 7, 101), handoff_A(2, 4, 101)), 192,
                        96);
    handoff_expect_case("ambiguous old identities",
                        handoff_DRAW(85, 2, 4, handoff_A(1, 3, 101), handoff_NONE), 64, -1);
    handoff_expect_case("one unique old",
                        handoff_DRAW(86, 1, 8, handoff_A(1, 7, 101), handoff_NONE), 192, -1);
    handoff_expect_case("ambiguous new identities",
                        handoff_DRAW(86, 2, 5, handoff_A(1, 3, 101), handoff_A(2, 4, 101)), 64, 96);
    handoff_expect_case("about to remove",
                        handoff_DRAW(87, 1, 8, handoff_A(1, 7, 101), handoff_NONE), 192, -1);
    handoff_expect_case("absent from revision", handoff_DRAW(87, 2, 4, handoff_NONE, handoff_NONE),
                        -1, -1);
    handoff_expect_case("after absent revision",
                        handoff_DRAW(87, 3, 4, handoff_A(1, 2, 101), handoff_NONE), 32, -1);
    handoff_expect_case("about to detach",
                        handoff_DRAW(88, 1, 8, handoff_A(1, 7, 101), handoff_NONE), 192, -1);
    handoff_expect_case("detached same actor",
                        handoff_DRAW(88, 2, 4, handoff_A(1, UINT64_MAX, 101), handoff_NONE), 0, -1);
    handoff_expect_case("attached after detach",
                        handoff_DRAW(88, 3, 4, handoff_A(1, 2, 101), handoff_NONE), 32, -1);
    handoff_expect_case("two distinct actors",
                        handoff_DRAW(89, 1, 8, handoff_A(1, 7, 101), handoff_A(2, 4, 102)), 192,
                        96);
    handoff_expect_case("swapped distinct identities + removed target",
                        handoff_DRAW(89, 2, 5, handoff_A(1, 2, 102), handoff_A(3, 1, 101)), 96,
                        192);
    handoff_expect_case("initial row root",
                        handoff_DRAW(90, 1, 8, handoff_A(1, 2, 101), handoff_NONE), 32, -1);
    handoff_expect_case(
        "replace parent layout with column",
        handoff_frame_case(worker, pixels, 90, 2, 8, handoff_A(1, 1, 101), handoff_NONE, true), 32,
        -1);
    handoff_expect_case("moving actor initially",
                        handoff_DRAW(91, 1, 4, handoff_A(1, 3, 101), handoff_NONE), 64, -1);
    handoff_retarget(worker, 91, 1, 2);
    handoff_redraw(worker, 91, 2);
    handoff_expect_case("growing topology with in-flight follower",
                        handoff_DRAW(91, 3, 17, handoff_A(1, 2, 101), handoff_NONE), 64, -1);
    handoff_expect_case("detached initial actor",
                        handoff_DRAW(92, 1, 8, handoff_A(1, UINT64_MAX, 101), handoff_NONE), 0, -1);
    handoff_retarget(worker, 92, 1, 7);
    handoff_redraw(worker, 92, 2);
    handoff_expect_case("new long-tau GSP attachment starts at follower's own box",
                        handoff_actor_pixels(pixels, 92), 0, -1);
    const uint8_t revisions[] = {2, 2, 2, 2, 2, 2, 2, 3, 3, 2, 2, 3, 2};
    for (size_t i = 0; i < sizeof(revisions); ++i) {
        uint8_t message[GB_RENDER_META_BYTES];
        CHECK(!gb_render_scene_meta(message, GB_RENDER_SCENE_DROP, 80 + i, revisions[i]));
        CHECK(!rt_raw_invoke(worker, message, sizeof(message), -1, nullptr).error);
    }
}
#undef handoff_DRAW
#undef handoff_A
#undef handoff_NONE

static void test_render_worker_patch_and_regions(const char *renderer_bin)
{
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(gb_reactor_create(&rt_reactor, &config, &diagnostic) == 0);
    int arena = memfd_create("render-gsp2-test", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
    CHECK(arena >= 0);
    size_t capacity = 4 * 1024 * 1024;
    CHECK(ftruncate(arena, (off_t)capacity) == 0 &&
          fcntl(arena, F_ADD_SEALS, F_SEAL_GROW | F_SEAL_SHRINK) == 0);
    uint8_t *pixels = mmap(nullptr, capacity, PROT_READ | PROT_WRITE, MAP_SHARED, arena, 0);
    CHECK(pixels != MAP_FAILED);

    struct gb_renderer_limits limits = {.retained_bytes = 1024 * 1024,
                                        .max_input_bytes = 65536,
                                        .max_output_bytes = 65536,
                                        .scene_bytes = 1 << 20,
                                        .workspace_bytes = 1 << 24};
    struct gb_worker *worker = nullptr;
    CHECK(gb_worker_start_renderer(&worker, rt_reactor, 91, renderer_bin, arena, &limits,
                                   test_deadline()) == 0);
    struct gb_worker_notice notice = rt_await(worker, GB_WORKER_NOTICE_READY);
    CHECK(!notice.status && !notice.length);

    struct gsp_fixture fx;
    struct gb_scene_image_source src;
    gsp_init_fixture(&fx, &src);

    int sfd = -1;
    CHECK(gb_scene_image_prepare(&sfd, &src, 42, 1, 1 << 20, nullptr) == 0);
    uint8_t mcmd[GB_RENDER_META_BYTES];
    CHECK(gb_render_scene_meta(mcmd, GB_RENDER_SCENE_LOAD, 42, 1) == 0);
    struct gb_render_result res = rt_raw_invoke(worker, mcmd, sizeof(mcmd), sfd, nullptr);
    CHECK(!res.error && res.scene == 42 && res.revision == 1);

    /* 1. Unconditional GB_RENDER_REGIONS on GSF4 at fractional 4/3 (160/120). */
    const struct gb_text_geometry target = {.identity = 42,
                                            .width = 240,
                                            .height = 40,
                                            .pixel_width = 320,
                                            .pixel_height = 54,
                                            .stride = 1280,
                                            .scale = 160,
                                            .background = 0xff101820u};
    uint8_t fcmd[GB_RENDER_FRAME_BYTES];
    CHECK(gb_render_scene_frame(fcmd, &target, 1) == 0);
    int hit_fd = -1;
    res = rt_raw_invoke(worker, fcmd, sizeof(fcmd), -1, &hit_fd);
    CHECK(!res.error && hit_fd >= 0 && (res.flags & GB_RENDER_REGIONS) &&
          res.input_regions.length >= GB_RENDER_REGION_RECT_BYTES &&
          res.opaque_regions.length >= GB_RENDER_REGION_RECT_BYTES && !res.region_flags &&
          gb_render_observe(pixels) == res.sequence);
    CHECK(close(hit_fd) == 0);
    uint8_t snap1[1280 * 54];
    memcpy(snap1, pixels + GB_RENDER_CONTROL, sizeof(snap1));

    /* Non-zero reserved GSF4 flags must be rejected with -EPROTO. */
    gb_put_u32(fcmd + 92, 1u);
    res = rt_raw_invoke(worker, fcmd, sizeof(fcmd), -1, nullptr);
    CHECK(res.error == -EPROTO);
    gb_put_u32(fcmd + 92, 0u);

    /* 2. GSP2 rev 2: GB_PATCH_TEXT + GB_PATCH_BG | GB_PATCH_BG_CLEAR_VISUAL.
     * Node 2's base visual_pill is red with 6px radius; CLEAR_VISUAL must clear it completely
     * so node 2 paints flat 0xff123456 with sharp corners and ZERO red pixels remaining. */
    uint8_t pbuf[2048];
    struct gb_render_patch_op ops2[2] = {
        {.node = 1, .kind = GB_PATCH_TEXT, .text = GB_BYTES_LITERAL("CPU 99%")},
        {.node = 2, .kind = GB_PATCH_BG, .flags = GB_PATCH_BG_CLEAR_VISUAL, .param = 0xff123456u}};
    uint32_t plen = build_patch_cmd(pbuf, sizeof(pbuf), 42, 2, 1, ops2, 2);
    res = rt_raw_invoke(worker, pbuf, plen, -1, nullptr);
    CHECK(!res.error && res.scene == 42 && res.revision == 2);
    CHECK(gb_render_scene_frame(fcmd, &target, 2) == 0);
    res = rt_raw_invoke(worker, fcmd, sizeof(fcmd), -1, nullptr);
    CHECK(!res.error && (res.flags & GB_RENDER_REGIONS) &&
          memcmp(snap1, pixels + GB_RENDER_CONTROL, sizeof(snap1)) != 0);
    uint8_t snap2[1280 * 54];
    memcpy(snap2, pixels + GB_RENDER_CONTROL, sizeof(snap2));
    {
        unsigned cleared_px = 0, red_px = 0;
        for (uint32_t y = 0; y < 54; ++y) {
            for (uint32_t x = 0; x < 320; ++x) {
                uint32_t px = gb_get_u32(snap2 + (size_t)y * 1280 + (size_t)x * 4);
                if (px == 0xff123456u)
                    ++cleared_px;
                if (px == 0xffff0000u)
                    ++red_px;
            }
        }
        /* Node 2 is 40x20 logical -> ~53x27 = ~1431 physical pixels; all sharp, zero red. */
        CHECK(cleared_px >= 1200u && red_px == 0u);
    }

    /* 3. GSP2 rev 3: GB_PATCH_VISUAL + GB_PATCH_SCROLL. */
    struct gb_visual_style new_vis = gb_visual_style_default();
    new_vis.flags = GB_VISUAL_HAS_BG_LINEAR | GB_VISUAL_HAS_RADIUS;
    new_vis.background_linear = (struct gb_linear_color){0.1f, 0.8f, 0.2f, 1.0f};
    for (unsigned k = 0; k < 4; ++k)
        new_vis.border_radius[k] = 4.0f;
    static_assert(sizeof(new_vis) == GB_RENDER_PATCH_VISUAL_BYTES);
    uint8_t vis_wire[GB_RENDER_PATCH_VISUAL_BYTES];
    memcpy(vis_wire, &new_vis, sizeof(vis_wire));
    struct gb_render_patch_op ops3[2] = {
        {.node = 2,
         .kind = GB_PATCH_VISUAL,
         .param = 0xff22cc44u,
         .visual = {vis_wire, sizeof(vis_wire)}},
        {.node = 3, .kind = GB_PATCH_SCROLL, .scroll = {.x = 0.0, .y = 20.0}}};
    plen = build_patch_cmd(pbuf, sizeof(pbuf), 42, 3, 2, ops3, 2);
    res = rt_raw_invoke(worker, pbuf, plen, -1, nullptr);
    CHECK(!res.error && res.revision == 3);
    CHECK(gb_render_scene_frame(fcmd, &target, 3) == 0);
    res = rt_raw_invoke(worker, fcmd, sizeof(fcmd), -1, nullptr);
    CHECK(!res.error && memcmp(snap2, pixels + GB_RENDER_CONTROL, sizeof(snap2)) != 0);

    /* Retarget the declared follower while retaining its current position. */
    struct gb_render_patch_op op4 = {.node = 7,
                                     .kind = GB_PATCH_FOLLOWER,
                                     .param = 0,
                                     .follower = {.target_box = 6, .tau_usec = 30000}};
    plen = build_patch_cmd(pbuf, sizeof(pbuf), 42, 4, 3, &op4, 1);
    res = rt_raw_invoke(worker, pbuf, plen, -1, nullptr);
    CHECK(!res.error && res.revision == 4);
    CHECK(gb_render_scene_frame(fcmd, &target, 4) == 0);
    res = rt_raw_invoke(worker, fcmd, sizeof(fcmd), -1, nullptr);
    CHECK(!res.error && (res.flags & GB_RENDER_ANIMATING) != 0);
    uint8_t snap4a[1280 * 54];
    memcpy(snap4a, pixels + GB_RENDER_CONTROL, sizeof(snap4a));
    usleep(12000);
    res = rt_raw_invoke(worker, fcmd, sizeof(fcmd), -1, nullptr);
    CHECK(!res.error && memcmp(snap4a, pixels + GB_RENDER_CONTROL, sizeof(snap4a)) != 0);

    /* 5. GSP2 rev 5: GB_PATCH_FOLLOWER detach -> clears GB_RENDER_ANIMATING. */
    struct gb_render_patch_op op5 = {.node = 7,
                                     .kind = GB_PATCH_FOLLOWER,
                                     .param = 0,
                                     .follower = {.target_box = UINT64_MAX, .tau_usec = 0}};
    plen = build_patch_cmd(pbuf, sizeof(pbuf), 42, 5, 4, &op5, 1);
    res = rt_raw_invoke(worker, pbuf, plen, -1, nullptr);
    CHECK(!res.error && res.revision == 5);
    CHECK(gb_render_scene_frame(fcmd, &target, 5) == 0);
    res = rt_raw_invoke(worker, fcmd, sizeof(fcmd), -1, nullptr);
    CHECK(!res.error && !(res.flags & GB_RENDER_ANIMATING));
    uint8_t snap5[1280 * 54];
    memcpy(snap5, pixels + GB_RENDER_CONTROL, sizeof(snap5));

    /* 6. GSM1 non-destructive measure on patched rev 5. */
    uint8_t meas[GB_RENDER_MEASURE_BYTES];
    CHECK(gb_render_scene_measure(meas, 42, 5, 300, 100, 160) == 0);
    res = rt_raw_invoke(worker, meas, sizeof(meas), -1, nullptr);
    uint32_t mw = 0, mh = 0;
    gb_render_measure_unpack(res.node, &mw, &mh);
    CHECK(!res.error && mw == 240 && mh == 40);

    /* 7. Strict error & atomic rollback checks (rev 5 must stay intact after every rejection). */
    /* Wrong base_revision -> -ESTALE. */
    struct gb_render_patch_op op_ok = {
        .node = 1, .kind = GB_PATCH_TEXT, .text = GB_BYTES_LITERAL("OK")};
    plen = build_patch_cmd(pbuf, sizeof(pbuf), 42, 6, 4, &op_ok, 1);
    res = rt_raw_invoke(worker, pbuf, plen, -1, nullptr);
    CHECK(res.error == -ESTALE);

    /* Pending GSL1 staged -> GSP2 returns -ESTALE until aborted. */
    CHECK(gb_scene_image_prepare(&sfd, &src, 42, 6, 1 << 20, nullptr) == 0 &&
          gb_render_scene_meta(mcmd, GB_RENDER_SCENE_LOAD, 42, 6) == 0);
    res = rt_raw_invoke(worker, mcmd, sizeof(mcmd), sfd, nullptr);
    CHECK(!res.error);
    plen = build_patch_cmd(pbuf, sizeof(pbuf), 42, 7, 5, &op_ok, 1);
    res = rt_raw_invoke(worker, pbuf, plen, -1, nullptr);
    CHECK(res.error == -ESTALE);
    CHECK(gb_render_scene_meta(mcmd, GB_RENDER_SCENE_ABORT, 42, 6) == 0);
    res = rt_raw_invoke(worker, mcmd, sizeof(mcmd), -1, nullptr);
    CHECK(!res.error);

    /* Non-zero padding byte in GB_PATCH_TEXT -> -EPROTO. */
    plen = build_patch_cmd(pbuf, sizeof(pbuf), 42, 7, 5, &op_ok, 1);
    pbuf[plen - 1] = 0x7f;
    res = rt_raw_invoke(worker, pbuf, plen, -1, nullptr);
    CHECK(res.error == -EPROTO);

    /* Invalid UTF-8 -> -EILSEQ. */
    struct gb_render_patch_op op_utf8 = {
        .node = 1, .kind = GB_PATCH_TEXT, .text = {(const uint8_t *)"\xff", 1}};
    plen = build_patch_cmd(pbuf, sizeof(pbuf), 42, 7, 5, &op_utf8, 1);
    res = rt_raw_invoke(worker, pbuf, plen, -1, nullptr);
    CHECK(res.error == -EILSEQ);

    /* Out-of-bounds node, wrong node kind for text/scroll/follower -> -EINVAL.
     */
    struct gb_render_patch_op bad_ops[] = {
        {.node = 99, .kind = GB_PATCH_BG, .param = 0xff112233u},
        {.node = 2, .kind = GB_PATCH_TEXT, .text = GB_BYTES_LITERAL("x")},
        {.node = 2, .kind = GB_PATCH_SCROLL, .scroll = {.x = 0.0, .y = 5.0}},
        {.node = 2,
         .kind = GB_PATCH_FOLLOWER,
         .param = 0,
         .follower = {.target_box = 6, .tau_usec = 1000}}};
    for (size_t i = 0; i < sizeof(bad_ops) / sizeof(*bad_ops); ++i) {
        plen = build_patch_cmd(pbuf, sizeof(pbuf), 42, 7, 5, &bad_ops[i], 1);
        res = rt_raw_invoke(worker, pbuf, plen, -1, nullptr);
        CHECK(res.error == -EINVAL);
    }

    plen = build_patch_cmd(pbuf, sizeof(pbuf), 42, 7, 5, &op4, 1);
    gb_put_u32(pbuf + GB_RENDER_PATCH_BYTES + 4, UINT32_MAX);
    res = rt_raw_invoke(worker, pbuf, plen, -1, nullptr);
    CHECK(res.error == -EPROTO);

    /* Missing scene and unknown follower target box -> -ENOENT. */
    plen = build_patch_cmd(pbuf, sizeof(pbuf), 9999, 7, 5, &op_ok, 1);
    res = rt_raw_invoke(worker, pbuf, plen, -1, nullptr);
    CHECK(res.error == -ENOENT);
    struct gb_render_patch_op bad_target = {.node = 7,
                                            .kind = GB_PATCH_FOLLOWER,
                                            .param = 0,
                                            .follower = {.target_box = 9999, .tau_usec = 1000}};
    plen = build_patch_cmd(pbuf, sizeof(pbuf), 42, 7, 5, &bad_target, 1);
    res = rt_raw_invoke(worker, pbuf, plen, -1, nullptr);
    CHECK(res.error == -ENOENT);

    /* Active rev 5 must remain completely intact and render bit-identically. */
    CHECK(gb_render_scene_frame(fcmd, &target, 5) == 0);
    res = rt_raw_invoke(worker, fcmd, sizeof(fcmd), -1, nullptr);
    CHECK(!res.error && memcmp(snap5, pixels + GB_RENDER_CONTROL, sizeof(snap5)) == 0);

    /* 9. Verifier regressions:
     * (a) CSS-extended-path (% width) GSL1 transition starts GB_RENDER_ANIMATING.
     * (b) Concurrent viewport resize + GSP2 falls back to full HFW coroutine (bit-exact vs fresh).
     */
    {
        struct gsp_fixture css_fx;
        struct gb_scene_image_source css_src;
        gsp_init_fixture(&css_fx, &css_src);
        /* Node 2 uses 50% width -> forces CSS-extended path (layout_state_ready == false). */
        css_fx.styles[2].lengths[GB_BOX_WIDTH] = 50;
        css_fx.styles[2].units = (css_fx.styles[2].units & ~(UINT64_C(7) << (3 * GB_BOX_WIDTH))) |
                                 ((uint64_t)GB_BOX_PERCENT << (3 * GB_BOX_WIDTH));
        css_fx.visual_pill.transition_duration_ns = UINT64_C(400000000);
        css_fx.visual_pill.transition_mask = GB_TRANS_BACKGROUND;
        css_fx.visual_pill.transition_easing = GB_EASE_LINEAR;
        CHECK(gb_scene_image_prepare(&sfd, &css_src, 44, 1, 1 << 20, nullptr) == 0 &&
              gb_render_scene_meta(mcmd, GB_RENDER_SCENE_LOAD, 44, 1) == 0);
        res = rt_raw_invoke(worker, mcmd, sizeof(mcmd), sfd, nullptr);
        CHECK(!res.error);
        struct gb_text_geometry t44 = target;
        t44.identity = 44;
        CHECK(gb_render_scene_frame(fcmd, &t44, 1) == 0);
        res = rt_raw_invoke(worker, fcmd, sizeof(fcmd), -1, nullptr);
        CHECK(!res.error && !(res.flags & GB_RENDER_ANIMATING));

        css_fx.visual_pill.background_linear = (struct gb_linear_color){0.0f, 0.0f, 1.0f, 1.0f};
        css_fx.backgrounds[2] = 0xff0000ffu;
        CHECK(gb_scene_image_prepare(&sfd, &css_src, 44, 2, 1 << 20, nullptr) == 0 &&
              gb_render_scene_meta(mcmd, GB_RENDER_SCENE_LOAD, 44, 2) == 0);
        res = rt_raw_invoke(worker, mcmd, sizeof(mcmd), sfd, nullptr);
        CHECK(!res.error);
        CHECK(gb_render_scene_frame(fcmd, &t44, 2) == 0);
        res = rt_raw_invoke(worker, fcmd, sizeof(fcmd), -1, nullptr);
        CHECK(!res.error && (res.flags & GB_RENDER_ANIMATING));
        CHECK(gb_render_scene_meta(mcmd, GB_RENDER_SCENE_DROP, 44, 2) == 0);
        res = rt_raw_invoke(worker, mcmd, sizeof(mcmd), -1, nullptr);
        CHECK(!res.error);
        CHECK(!css_fx.references);

        /* (b) Concurrent resize + GSP2 on wrapping multi-word text leaf must match fresh solve. */
        struct gsp_fixture wrap_fx;
        struct gb_scene_image_source wrap_src;
        gsp_init_fixture(&wrap_fx, &wrap_src);
        wrap_fx.texts[0] = GB_BYTES_LITERAL("Alpha Beta Gamma Delta");
        wrap_fx.styles[0].lengths[GB_BOX_WIDTH] = 0;
        wrap_fx.styles[0].lengths[GB_BOX_HEIGHT] = 0;
        wrap_fx.styles[0].units = (wrap_fx.styles[0].units & ~UINT64_C(63)) |
                                  (uint64_t)GB_BOX_AUTO |
                                  ((uint64_t)GB_BOX_AUTO << (3 * GB_BOX_HEIGHT));
        wrap_fx.styles[1].lengths[GB_BOX_HEIGHT] = 0;
        wrap_fx.styles[1].units =
            (wrap_fx.styles[1].units & ~(UINT64_C(7) << (3 * GB_BOX_HEIGHT))) |
            ((uint64_t)GB_BOX_AUTO << (3 * GB_BOX_HEIGHT));
        wrap_fx.styles[1].shrink = 1.0;
        wrap_fx.styles[1].firewall = GB_BOX_FIREWALL_NONE;
        wrap_fx.use_visual_pill = false;
        CHECK(gb_scene_image_prepare(&sfd, &wrap_src, 45, 1, 1 << 20, nullptr) == 0 &&
              gb_render_scene_meta(mcmd, GB_RENDER_SCENE_LOAD, 45, 1) == 0);
        res = rt_raw_invoke(worker, mcmd, sizeof(mcmd), sfd, nullptr);
        CHECK(!res.error);
        const struct gb_text_geometry t_wide = {.identity = 45,
                                                .width = 240,
                                                .height = 60,
                                                .pixel_width = 240,
                                                .pixel_height = 60,
                                                .stride = 960,
                                                .scale = 120,
                                                .background = 0xff101820u};
        CHECK(gb_render_scene_frame(fcmd, &t_wide, 1) == 0);
        res = rt_raw_invoke(worker, fcmd, sizeof(fcmd), -1, nullptr);
        CHECK(!res.error);

        /* Patch node 2 bg (sets g_patches_dirty = true), then immediately resize narrow to 70x60.
         */
        struct gb_render_patch_op op_bg = {.node = 2, .kind = GB_PATCH_BG, .param = 0xff00cc88u};
        plen = build_patch_cmd(pbuf, sizeof(pbuf), 45, 2, 1, &op_bg, 1);
        res = rt_raw_invoke(worker, pbuf, plen, -1, nullptr);
        CHECK(!res.error);
        const struct gb_text_geometry t_narrow = {.identity = 45,
                                                  .width = 70,
                                                  .height = 60,
                                                  .pixel_width = 70,
                                                  .pixel_height = 60,
                                                  .stride = 280,
                                                  .scale = 120,
                                                  .background = 0xff101820u};
        CHECK(gb_render_scene_frame(fcmd, &t_narrow, 2) == 0);
        res = rt_raw_invoke(worker, fcmd, sizeof(fcmd), -1, nullptr);
        CHECK(!res.error);
        uint8_t snap_patched_narrow[280 * 60];
        memcpy(snap_patched_narrow, pixels + GB_RENDER_CONTROL, sizeof(snap_patched_narrow));

        /* Fresh scene 46 with identical final bg rendered straight at 70x60 must match bit-exact.
         */
        wrap_fx.backgrounds[2] = 0xff00cc88u;
        CHECK(gb_scene_image_prepare(&sfd, &wrap_src, 46, 1, 1 << 20, nullptr) == 0 &&
              gb_render_scene_meta(mcmd, GB_RENDER_SCENE_LOAD, 46, 1) == 0);
        res = rt_raw_invoke(worker, mcmd, sizeof(mcmd), sfd, nullptr);
        CHECK(!res.error);
        struct gb_text_geometry t_ref = t_narrow;
        t_ref.identity = 46;
        CHECK(gb_render_scene_frame(fcmd, &t_ref, 1) == 0);
        res = rt_raw_invoke(worker, fcmd, sizeof(fcmd), -1, nullptr);
        CHECK(!res.error && memcmp(snap_patched_narrow, pixels + GB_RENDER_CONTROL,
                                   sizeof(snap_patched_narrow)) == 0);
        CHECK(gb_render_scene_meta(mcmd, GB_RENDER_SCENE_DROP, 45, 2) == 0);
        res = rt_raw_invoke(worker, mcmd, sizeof(mcmd), -1, nullptr);
        CHECK(!res.error);
        CHECK(gb_render_scene_meta(mcmd, GB_RENDER_SCENE_DROP, 46, 1) == 0);
        res = rt_raw_invoke(worker, mcmd, sizeof(mcmd), -1, nullptr);
        CHECK(!res.error);
        CHECK(!wrap_fx.references);
    }

    test_follower_handoff(worker, pixels);
    CHECK(gb_worker_shutdown(worker, test_deadline()) == 0);
    notice = rt_await(worker, GB_WORKER_NOTICE_CLOSED);
    CHECK(!notice.status && gb_worker_destroy(&worker) == 0);

    /* 8. Tight reply_limit -> Priority 1 input union bbox & Priority 2 opaque truncation,
     * plus tight scene_bytes -> transitioning GSP2 must NEVER underflow scene_used, and
     * giant GSP2 patch must still fail -ENOSPC atomically.
     * Use a smaller GB_BOX_VISIBLE root so children are not contained in root's input rect,
     * producing >= 5 distinct input rects AND >= 5 distinct opaque rects. */
    fx.styles[0].lengths[GB_BOX_WIDTH] = 10;
    fx.styles[0].lengths[GB_BOX_HEIGHT] = 10;
    fx.styles[0].overflow = GB_BOX_VISIBLE;
    fx.visual_pill.transition_duration_ns = UINT64_C(300000000);
    fx.visual_pill.transition_mask = GB_TRANS_BACKGROUND;
    fx.visual_pill.transition_easing = GB_EASE_LINEAR;
    struct gb_renderer_limits tight_limits = {.retained_bytes = 256 * 1024,
                                              .max_input_bytes = 65536,
                                              .max_output_bytes = GB_RENDER_REPLY_BYTES +
                                                                  2 * GB_RENDER_REGION_RECT_BYTES +
                                                                  GB_RENDER_REGIONS_FOOTER_BYTES,
                                              .scene_bytes = 12288,
                                              .workspace_bytes = 1 << 23};
    CHECK(gb_worker_start_renderer(&worker, rt_reactor, 92, renderer_bin, arena, &tight_limits,
                                   test_deadline()) == 0);
    notice = rt_await(worker, GB_WORKER_NOTICE_READY);
    CHECK(!notice.status);
    CHECK(gb_scene_image_prepare(&sfd, &src, 43, 1, 1 << 20, nullptr) == 0 &&
          gb_render_scene_meta(mcmd, GB_RENDER_SCENE_LOAD, 43, 1) == 0);
    res = rt_raw_invoke(worker, mcmd, sizeof(mcmd), sfd, nullptr);
    CHECK(!res.error);
    struct gb_text_geometry t43 = target;
    t43.identity = 43;
    CHECK(gb_render_scene_frame(fcmd, &t43, 1) == 0);
    res = rt_raw_invoke(worker, fcmd, sizeof(fcmd), -1, nullptr);
    /* With budget for 2 region rects and >= 5 interactive + >= 5 opaque boxes:
     * Priority 1 collapses input rects into 1 union bbox (INPUT_OVERFLOW) and
     * Priority 2 truncates opaque rects to remaining 1 slot (OPAQUE_OVERFLOW)! */
    CHECK(!res.error && (res.flags & GB_RENDER_REGIONS) &&
          (res.region_flags & GB_RENDER_REGIONS_INPUT_OVERFLOW) &&
          (res.region_flags & GB_RENDER_REGIONS_OPAQUE_OVERFLOW) &&
          res.input_regions.length == GB_RENDER_REGION_RECT_BYTES &&
          res.opaque_regions.length == GB_RENDER_REGION_RECT_BYTES);

    /* Transitioning GB_PATCH_BG under tight scene_bytes (where overlay + 4*node_transition
     * would overflow if transition grew before s->scene_used += np->allocation) must succeed
     * cleanly without underflowing s->scene_limit - scene_bytes(s)! */
    struct gb_render_patch_op trans_bg = {.node = 2, .kind = GB_PATCH_BG, .param = 0xff0044ffu};
    plen = build_patch_cmd(pbuf, sizeof(pbuf), 43, 2, 1, &trans_bg, 1);
    res = rt_raw_invoke(worker, pbuf, plen, -1, nullptr);
    CHECK(!res.error && res.revision == 2);

    /* Giant GSP2 text patch exceeding scene_bytes must STILL fail -ENOSPC atomically. */
    uint8_t *big_patch = malloc(40000);
    uint8_t *big_text = malloc(32000);
    CHECK(big_patch && big_text);
    memset(big_text, 'A', 32000);
    struct gb_render_patch_op big_op = {
        .node = 1, .kind = GB_PATCH_TEXT, .text = {big_text, 32000}};
    plen = build_patch_cmd(big_patch, 40000, 43, 3, 2, &big_op, 1);
    res = rt_raw_invoke(worker, big_patch, plen, -1, nullptr);
    CHECK(res.error == -ENOSPC);
    free(big_text);
    free(big_patch);
    /* Rev 2 must still render cleanly after -ENOSPC rollback, and GSD1 must retire cleanly. */
    CHECK(gb_render_scene_frame(fcmd, &t43, 2) == 0);
    res = rt_raw_invoke(worker, fcmd, sizeof(fcmd), -1, nullptr);
    CHECK(!res.error);
    CHECK(gb_render_scene_meta(mcmd, GB_RENDER_SCENE_DROP, 43, 2) == 0);
    res = rt_raw_invoke(worker, mcmd, sizeof(mcmd), -1, nullptr);
    CHECK(!res.error);

    CHECK(gb_worker_shutdown(worker, test_deadline()) == 0);
    notice = rt_await(worker, GB_WORKER_NOTICE_CLOSED);
    CHECK(!notice.status && gb_worker_destroy(&worker) == 0);
    CHECK(munmap(pixels, capacity) == 0 && close(arena) == 0 &&
          gb_reactor_destroy(&rt_reactor) == 0);
    CHECK(!fx.references);
    puts("render IPC GSP2 + regions: text/bg/visual/scroll/follower patches, atomic error/OOM "
         "rollback, and unconditional Priority 1/2 region overflow passed");
}

/* ---- 7. preview_test (default, duration, long-text, live) ---------------- */
enum preview_mode { PV_REFERENCE, PV_DEFAULT, PV_DURATION, PV_LONG_TEXT, PV_LIVE };
static uint64_t pv_hashes[8];
static const char pv_initial_text[] = "CPU —   Memory 4.0 MiB / 8.0 MiB";

static void pv_pixels(struct server_surface *view, struct wl_shm_buffer *buffer)
{
    const uint8_t *bytes = wl_shm_buffer_get_data(buffer);
    size_t length =
        (size_t)wl_shm_buffer_get_stride(buffer) * (size_t)wl_shm_buffer_get_height(buffer);
    uint64_t hash = UINT64_C(14695981039346656037);
    for (size_t i = 0; i < length; ++i)
        hash = (hash ^ bytes[i]) * UINT64_C(1099511628211);
    pv_hashes[view - views] = hash;
}
static void pv_fixture(int fd, const char *text)
{
    size_t n = strlen(text);
    CHECK(pwrite(fd, text, n, 0) == (ssize_t)n && ftruncate(fd, (off_t)n) == 0);
}
static void run_preview_child(const char *program, enum preview_mode mode, uint64_t initial_hash,
                              int hash_out_fd)
{
    bool live = mode == PV_LIVE;
    bool reference = mode == PV_REFERENCE;
    bool duration = mode == PV_DURATION;
    bool long_text = mode == PV_LONG_TEXT;

    char cache_path[] = "/tmp/gaybar-preview-cache-XXXXXX";
    CHECK(mkdtemp(cache_path) != nullptr && chmod(cache_path, 0700) == 0);
    if (live) {
        int cfd = open(cache_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        CHECK(cfd >= 0 && mkdirat(cfd, "gaybar", 0700) == 0);
        int gfd = openat(cfd, "gaybar", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        CHECK(gfd >= 0);
        int afd = gb_test_open_seeded_cache(gfd, "aot");
        CHECK(close(afd) == 0 && close(gfd) == 0 && close(cfd) == 0);
    }
    CHECK(setenv("XDG_CACHE_HOME", cache_path, 1) == 0);

    char cpu_path[] = "/tmp/gaybar-preview-cpu-XXXXXX",
         mem_path[] = "/tmp/gaybar-preview-mem-XXXXXX";
    int cpu = -1, mem = -1;
    if (live) {
        cpu = mkstemp(cpu_path);
        mem = mkstemp(mem_path);
        CHECK(cpu >= 0 && mem >= 0);
        CHECK(fcntl(cpu, F_SETFD, FD_CLOEXEC) == 0 && fcntl(mem, F_SETFD, FD_CLOEXEC) == 0);
        pv_fixture(cpu, "cpu 10 0 0 90 0 0 0 0 0 0\n");
        pv_fixture(mem, "MemTotal: 8192 kB\nMemAvailable: 4096 kB\n");
    }
    if (live || reference)
        inspect_pixels = pv_pixels;

    automatic_server = true;
    expected_namespace = "gaybar-preview";
    hold_output = "A";
    server = wl_display_create();
    CHECK(server && wl_display_init_shm(server) == 0);
    CHECK(test_color_global());
    struct wl_protocol_logger *logger =
        wl_display_add_protocol_logger(server, record_protocol, nullptr);
    CHECK(logger);
    CHECK(wl_global_create(server, &wl_compositor_interface, 6, nullptr, bind_compositor));
    CHECK(wl_global_create(server, &zwlr_layer_shell_v1_interface, 5, nullptr, bind_layer));
    CHECK(wl_global_create(server, &wp_viewporter_interface, 1, nullptr, bind_viewporter));
    CHECK(wl_global_create(server, &wp_fractional_scale_manager_v1_interface, 1, nullptr,
                           bind_fractional));
    struct output_fixture a = {.name = "A"}, b = {.name = "B"}, replacement = {.name = "A"};
    a.global = wl_global_create(server, &wl_output_interface, 4, &a, bind_output);
    b.global = wl_global_create(server, &wl_output_interface, 4, &b, bind_output);
    CHECK(a.global && b.global);
    int pair[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) == 0);
    struct wl_client *client = wl_client_create(server, pair[1]);
    CHECK(client);
    client_alive = true;
    client_death.notify = client_destroyed;
    wl_client_add_destroy_listener(client, &client_death);
    CHECK(setenv("WAYLAND_SOCKET", "3", 1) == 0);
    posix_spawn_file_actions_t actions;
    CHECK(posix_spawn_file_actions_init(&actions) == 0);
    CHECK(posix_spawn_file_actions_adddup2(&actions, pair[0], 3) == 0);
    if (reference)
        CHECK(posix_spawn_file_actions_adddup2(&actions, STDERR_FILENO, STDOUT_FILENO) == 0);
    char text[8193];
    memset(text, 'X', sizeof(text) - 1);
    text[sizeof(text) - 1] = 0;
    char *args[] = {(char *)program,
                    "preview",
                    "--software-sdr",
                    "--seconds",
                    duration ? "1" : "0",
                    "--height",
                    "31",
                    "--background",
                    "ff203040",
                    "--family",
                    "Noto Sans",
                    "--text",
                    reference   ? (char *)pv_initial_text
                    : long_text ? text
                                : "Gaybar — Wayland · WAMR",
                    nullptr};
    char *live_args[] = {(char *)program,   "preview",  "--software-sdr", "--live",
                         "--seconds",       "0",        "--height",       "31",
                         "--background",    "ff203040", "--family",       "Noto Sans",
                         "--interval-ms",   "40",       "--cpu-source",   cpu_path,
                         "--memory-source", mem_path,   nullptr};
    pid_t pid;
    CHECK(posix_spawn(&pid, program, &actions, nullptr, live ? live_args : args, environ) == 0);
    CHECK(posix_spawn_file_actions_destroy(&actions) == 0 && close(pair[0]) == 0);
    bool replaced = false;
    uint64_t end = test_now() + 30'000'000'000, quiet = 0, before_hash = 0, good_hash = 0;
    unsigned stage = 0, b_index = 0, baseline = 0;
    bool signalled = false;
    int status;
    for (;;) {
        CHECK(wl_event_loop_dispatch(wl_display_get_event_loop(server), 1) == 0);
        wl_display_flush_clients(server);
        if (live && view_count >= 2 && views[0].commits && views[1].commits) {
            b_index = !strcmp(views[0].output->name, "B") ? 0 : 1;
            struct server_surface *v = &views[b_index];
            if (!stage) {
                baseline = v->commits;
                quiet = test_now();
                stage = 1;
            } else if (stage == 1) {
                if (v->commits != baseline) {
                    baseline = v->commits;
                    quiet = test_now();
                } else if (pv_hashes[b_index] == initial_hash && test_now() - quiet > 500'000'000) {
                    before_hash = pv_hashes[b_index];
                    pv_fixture(mem, "MemTotal: 8192 kB\nMemAvailable: 1024 kB\n");
                    stage = 2;
                }
            } else if (stage == 2 && v->commits > baseline) {
                CHECK(pv_hashes[b_index] != before_hash && views[1 - b_index].commits == 1);
                baseline = v->commits;
                good_hash = pv_hashes[b_index];
                quiet = test_now();
                stage = 3;
            } else if (stage == 3) {
                CHECK(v->commits == baseline);
                if (test_now() - quiet > 500'000'000) {
                    pv_fixture(mem, "invalid meminfo\n");
                    quiet = test_now();
                    stage = 4;
                }
            } else if (stage == 4) {
                if (v->commits > baseline && test_now() - quiet > 500'000'000) {
                    CHECK(pv_hashes[b_index] != good_hash && v->commits == baseline + 1);
                    pv_fixture(mem, "MemTotal: 8192 kB\nMemAvailable: 1024 kB\n");
                    stage = 5;
                }
            } else if (stage == 5 && pv_hashes[b_index] == good_hash) {
                CHECK(v->commits == baseline + 2);
                stage = 6;
            }
        }
        if (!duration && !replaced && view_count == 2 && views[0].commits && views[1].commits &&
            (!live || stage == 6)) {
            wl_global_destroy(a.global);
            a.global = nullptr;
            replacement.global =
                wl_global_create(server, &wl_output_interface, 4, &replacement, bind_output);
            CHECK(replacement.global);
            replaced = true;
        }
        if (replaced && view_count == 3 && views[2].commits && !signalled) {
            if (live)
                CHECK(pv_hashes[2] == pv_hashes[b_index] && pv_hashes[2] != pv_hashes[1 - b_index]);
            else if (!quiet)
                quiet = test_now();
            if (live || test_now() - quiet >= 500'000'000) {
                CHECK(kill(pid, SIGTERM) == 0);
                signalled = true;
            }
        }
        pid_t exited = waitpid(pid, &status, WNOHANG);
        CHECK(exited == 0 || exited == pid);
        if (exited)
            break;
        if (test_now() >= end) {
            CHECK(kill(pid, SIGKILL) == 0);
            CHECK(waitpid(pid, nullptr, 0) == pid);
            CHECK(false);
        }
    }
    CHECK(wl_event_loop_dispatch(wl_display_get_event_loop(server), 0) == 0);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == (duration ? 0 : 128 + SIGTERM));
    if (!duration)
        CHECK(replaced && view_count == 3 && signalled && pools_created == 1 &&
              buffers_created >= 3);
    else
        CHECK(pools_created <= 1);
    CHECK(pools_destroyed <= pools_created);
    for (unsigned i = 0; i < view_count; ++i)
        CHECK((duration || views[i].commits >= 1) && (duration || live || views[i].commits == 1) &&
              views[i].destroyed);
    if (!live && !duration)
        CHECK(buffers_created == 3);
    else if (live)
        CHECK(stage == 6 && signalled);
    wl_display_destroy_clients(server);
    wl_protocol_logger_destroy(logger);
    wl_display_destroy(server);
    if (live)
        CHECK(close(cpu) == 0 && close(mem) == 0 && unlink(cpu_path) == 0 && unlink(mem_path) == 0);
    int root = open(cache_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(root >= 0);
    pv_wipe_tree(root);
    CHECK(close(root) == 0 && rmdir(cache_path) == 0);
    if (reference) {
        CHECK(write(hash_out_fd, &pv_hashes[0], sizeof(pv_hashes[0])) ==
              (ssize_t)sizeof(pv_hashes[0]));
        CHECK(close(hash_out_fd) == 0);
    }
}

static void test_preview(const char *program)
{
    int pfd[2];
    CHECK(pipe2(pfd, O_CLOEXEC) == 0);
    fflush(nullptr);
    pid_t ref_pid = fork();
    CHECK(ref_pid >= 0);
    if (ref_pid == 0) {
        close(pfd[0]);
        run_preview_child(program, PV_REFERENCE, 0, pfd[1]);
        _exit(0);
    }
    close(pfd[1]);
    uint64_t initial_hash = 0;
    CHECK(read(pfd[0], &initial_hash, sizeof(initial_hash)) == (ssize_t)sizeof(initial_hash));
    close(pfd[0]);
    int ref_status = 0;
    CHECK(waitpid(ref_pid, &ref_status, 0) == ref_pid && WIFEXITED(ref_status) &&
          WEXITSTATUS(ref_status) == 0);

    const enum preview_mode modes[4] = {PV_DEFAULT, PV_DURATION, PV_LONG_TEXT, PV_LIVE};
    pid_t pids[4] = {};
    fflush(nullptr);
    for (unsigned i = 0; i < 4; ++i) {
        pids[i] = fork();
        CHECK(pids[i] >= 0);
        if (pids[i] == 0) {
            run_preview_child(program, modes[i], initial_hash, -1);
            _exit(0);
        }
    }
    for (unsigned i = 0; i < 4; ++i) {
        int st = 0;
        CHECK(waitpid(pids[i], &st, 0) == pids[i] && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    }
    puts("software preview: default, timed exit, long-text, and warm-cache live WAMR multi-output "
         "hotplug/rollback passed");
}

int main(void)
{
    test_arena();
    test_arena_plan();
    test_damage();
    test_text_wire();
    test_raster_scale();

    char fc_tmp[256];
    ensure_fontconfig_env(fc_tmp, sizeof(fc_tmp));

    char renderer_bin[512];
    gb_test_build_path(renderer_bin, sizeof(renderer_bin), "libexec/gaybar-render");
    if (access(renderer_bin, X_OK) != 0) {
        const char *env_rend = getenv("GB_TEST_RENDERER");
        if (env_rend && *env_rend && access(env_rend, X_OK) == 0)
            snprintf(renderer_bin, sizeof(renderer_bin), "%s", env_rend);
    }
    CHECK(access(renderer_bin, X_OK) == 0);
    test_render_worker(renderer_bin);
    test_render_worker_patch_and_regions(renderer_bin);

    char gaybar_bin[512];
    gb_test_build_path(gaybar_bin, sizeof(gaybar_bin), "gaybar");
    CHECK(access(gaybar_bin, X_OK) == 0);
    test_preview(gaybar_bin);

    cleanup_fontconfig_env(fc_tmp);
    return 0;
}
