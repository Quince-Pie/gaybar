#include "app/glass_backdrop.h"
#include "material/material_boundary.h"
#include "material/panel.h"
#include "material/sdf_cache.h"
#include "protocol/wallpaper.h"
#include "reactor/reactor.h"
#include "support.h"
#include "wallpaper/cache.h"
#include "wallpaper/plan.h"
#include "wallpaper/portal_bus.h"
#include "wallpaper/rng.h"
#include "wallpaper/transition.h"
#include <sys/mman.h>

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void check_rng(void)
{
    struct gb_wall_rng rng = {};
    gb_wall_rng_seed(&rng);
    CHECK((rng.s[0] | rng.s[1] | rng.s[2] | rng.s[3]) != 0);
    CHECK(gb_wall_rng_bounded(&rng, 0) == 0);
    CHECK(gb_wall_rng_bounded(&rng, 1) == 0);
    for (unsigned i = 0; i < 256; ++i) {
        CHECK(gb_wall_rng_bounded(&rng, 16) < 16);
        CHECK(gb_wall_rng_bounded(&rng, 17) < 17);
    }
}

/* Values recorded from NSGlassEffectView, 144 x 40 pt, 2x, 27.3 (26C62).
 * Sample both uniform layouts before either consumer can alter the result. */
static void check_golden_gate_recipe(void)
{
    struct wm_material_input in = {
        .style = WM_REGULAR,
        .active = true,
        .tint_amount = 0.5f,
        .width_points = 144,
        .height_points = 40,
        .backing_scale = 2,
    };
    const struct wm_render_domain domain = {.source_width = 256,
                                            .source_height = 192,
                                            .source_scale = .5,
                                            .transform = {2, 0, 0, -2},
                                            .headroom = 1,
                                            .gamma = 2.2};
    struct wm_recipe *r = wm_recipe_create(&in);
    struct wm_shader_packet p;
    CHECK(r && wm_recipe_pack(r, &domain, &p));
    CHECK(p.plan.backdrop_scale == .5 && p.plan.blur_max == 8.);
    const float (*rows)[4] = p.glass.optics.rows;
    // The consumer's half operands and six-bit fractional mip weight
    // are prepared once, before either shader sees this packet.
    CHECK(rows[0][0] == -20.f && rows[0][1] == 0.0999755859375f && rows[0][2] == 16.f);
    CHECK(rows[1][1] == 8.f && rows[1][3] == 3.671875f);
    CHECK(rows[3][1] == 0.05999755859375f && rows[4][3] == 0.52001953125f);
    CHECK(rows[12][0] == 0.5f && rows[12][1] == 0.1737060546875f && rows[12][2] == 0.61572265625f);
    CHECK(p.glass.view.pixel_length == .5f && p.glass.view.shadow_offset[1] == -8.f);
    uint32_t texture[] = {384, 192}, fn;
    struct wm_glass_packet cached;
    CHECK(wm_recipe_pack_glass_texture(r, &domain, 1, texture, &cached, &fn));
    CHECK(!memcmp(&p.glass.optics, &cached.optics, sizeof(cached.optics)) &&
          cached.view.shadow_offset[1] == 16.f / 192.f);
    in.tint_amount = 1.f;
    CHECK(wm_recipe_update(r, &in) && wm_recipe_pack(r, &domain, &p));
    CHECK(p.plan.backdrop_scale == .125 && rows[12][0] == 1.f);
    // In the lower half of the slider, regular dark glass changes
    // its luma limit as the shorter side grows from 64 to 104 points.
    in.dark = true;
    in.tint_amount = 0.15f;
    in.height_points = 96;
    CHECK(wm_recipe_update(r, &in) && wm_recipe_pack(r, &domain, &p));
    CHECK(fabsf(rows[3][3] - 0.544f) < 1e-6f);
    in.height_points = 136;
    in.tint_amount = 0.5f;
    CHECK(wm_recipe_update(r, &in) && wm_recipe_pack(r, &domain, &p));
    CHECK(fabsf(rows[3][3] - 0.65f) < 1.e-6f && fabs(p.plan.blur_min - 1.5) < 1e-5);
    in.height_points = 40;
    in.dark = false;
    in.tint_amount = 1.f;
    in.style = WM_CLEAR;
    CHECK(wm_recipe_update(r, &in) && wm_recipe_pack(r, &domain, &p));
    CHECK(p.plan.backdrop_scale == .5 && rows[12][0] == 1.f && rows[3][1] == 0.f);
    in.tint_amount = .5f;
    CHECK(wm_recipe_update(r, &in) && wm_recipe_pack(r, &domain, &p));
    CHECK(rows[12][0] == 0.f && rows[1][3] == 0.f && rows[1][1] == 1.2f);
    in.tint_amount = 0.f;
    CHECK(wm_recipe_update(r, &in) && wm_recipe_pack(r, &domain, &p));
    CHECK(p.plan.blur_max == 0. && rows[1][1] == 0.f && rows[10][0] == 0.f && rows[10][1] == 0.f &&
          rows[10][2] == 0.f);
    in.active = false;
    CHECK(wm_recipe_update(r, &in) && wm_recipe_pack(r, &domain, &p));
    CHECK(p.plan.blur_max == 5. && rows[10][0] == 1.f);
    in.tint_amount = INFINITY;
    CHECK(!wm_recipe_update(r, &in));
    in.tint_amount = -.1f;
    CHECK(!wm_recipe_update(r, &in));
    wm_recipe_destroy(r);
}

static void check_button_capture(void)
{
    /* 144 x 40 pt, 2x, non-key NSButton. Its byte capture starts at
     * texel 86 at rest, then 85 under a held click. Smaller changes
     * leave the entire prepared capture, including its edge crop, valid. */
    struct wm_panel_elem element = {176, 60, 288, 80, -1};
    struct wm_panel_plan panel;
    CHECK(!wm_panel_plan_build(&panel, 640, 200, 5, 2., .5f, &element, 1, -1., 0., 1 << 20));
    struct wm_panel_capture a, b;
    CHECK(!wm_panel_capture_prepare(&a, &panel, false, 640, 200, 0, 0, 1, 1));
    CHECK(!a.active && !a.original[2] && a.scale == .5f && a.reduced[0] == 86 &&
          a.reduced[1] == 28 && a.reduced[2] == 234 && a.reduced[3] == 72);
    CHECK(!wm_panel_capture_prepare(&a, &panel, true, 640, 200, 0, 0, 1, 1));
    CHECK(!a.active && !memcmp(a.original, panel.union_box, sizeof(a.original)));
    struct wm_panel_resolved_elem initial = panel.elems[0];
    wm_panel_zoom(panel.elems, 1.0001f);
    CHECK(!wm_panel_capture_prepare(&b, &panel, true, 640, 200, 0, 0, 1, 1));
    CHECK(!memcmp(&a, &b, sizeof(a)));
    panel.elems[0] = initial;
    wm_panel_zoom(panel.elems, 1.f + 2.25f / 144.f);
    CHECK(!wm_panel_capture_prepare(&b, &panel, true, 640, 200, 0, 0, 1, 1));
    CHECK(b.reduced[0] == 85 && b.reduced[1] == 28 && b.reduced[2] == 235 && b.reduced[3] == 72 &&
          !memcmp(a.original, b.original, sizeof(a.original)));
    CHECK(!wm_panel_capture_prepare(&b, &panel, true, 640, 200, 2000, 0, 1, 1));
    CHECK(!b.wall_w && !b.reduced[2] && !b.original[2]);
    wm_panel_plan_free(&panel);
}

static void check_subnormal_blur(void)
{
    // A one-code red impulse contributes a subnormal center product.
    // The final three half FMAs are on opposite sides of the 1/2 byte
    // rounding boundary if that product is rounded like a normal half.
    enum { SIDE = 128 };
    uint8_t *wall = calloc(SIDE * SIDE, 4);
    CHECK(wall);
    for (unsigned i = 0; i < SIDE * SIDE; ++i)
        wall[4 * i + 3] = 255;
    wall[(91 * SIDE + 36) * 4] = 1;
    wall[(95 * SIDE + 40) * 4] = 18;
    wall[(91 * SIDE + 32) * 4] = 101;
    wall[(91 * SIDE + 28) * 4] = 238;
    int fd = memfd_create("glass-impulse", MFD_CLOEXEC);
    CHECK(fd >= 0 && write(fd, wall, SIDE * SIDE * 4) == SIDE * SIDE * 4);
    free(wall);
    struct wm_panel_elem element = {0, 0, SIDE, SIDE, -1};
    struct wm_panel_plan panel;
    CHECK(!wm_panel_plan_build(&panel, SIDE, SIDE, 3, 1., .5f, &element, 1, -1., 0., 1 << 20));
    struct wm_panel_capture capture;
    CHECK(!wm_panel_capture_prepare(&capture, &panel, false, SIDE, SIDE, 0, 0, 1, 1));
    struct wm_panel_pyramid pyr;
    CHECK(!wm_panel_pyramid_build(&pyr, &capture, fd, nullptr, 1 << 20, nullptr));
    CHECK(pyr.levels == 2 && !pyr.half_float);
    size_t row = (size_t)pyr.mip_rects[1][2] + 10;
    CHECK(pyr.rgba[(row * pyr.atlas_w + 10) * 4] == 2);
    wm_panel_pyramid_free(&pyr);
    CHECK(wm_panel_pyramid_build(&pyr, &capture, -1, nullptr, 1 << 20, nullptr) == -EINVAL);
    CHECK(!ftruncate(fd, 8));
    CHECK(wm_panel_pyramid_build(&pyr, &capture, fd, nullptr, 1 << 20, nullptr) == -EINVAL);
    close(fd);
    wm_panel_plan_free(&panel);
}

static void check_packed_capture(void)
{
    /* A crop is storage only. Even with a fractional viewport, the bar
     * must reconstruct the same texels as it does from a complete output. */
    enum { W = 653, H = 429 };
    int fd = memfd_create("whole", MFD_CLOEXEC), packed = memfd_create("packed", MFD_CLOEXEC);
    size_t bytes = W * H * 4;
    CHECK(fd >= 0 && packed >= 0 && !ftruncate(fd, (off_t)bytes));
    uint32_t *data = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(data != MAP_FAILED);
    for (unsigned i = 0; i < W * H; ++i)
        data[i] = (i * 0x9e3779b9u) | 0xff000000u;
    const struct gb_panel_material cases[] = {{GB_MATERIAL_REGULAR_DARK, -1, .4f},
                                              {GB_MATERIAL_CLEAR_LIGHT, -1, 0.f},
                                              {GB_MATERIAL_CLEAR_DARK_INACTIVE, -1, .9f},
                                              {GB_MATERIAL_REGULAR_LIGHT, -1, 1.f}};
    for (unsigned mode = 0; mode < 6; ++mode) {
        bool fractional = (mode & 1) != 0;
        gb_raster_scale backing = fractional ? 155u : 120u;
        double scale = gb_scale_factor(backing);
        uint32_t w = mode >= 4 ? 39 : 301, h = mode >= 4 ? 203 : 39;
        uint32_t pw = gb_scale_extent(backing, w), ph = gb_scale_extent(backing, h);
        struct gb_surface_backdrop wall = {.wall_px_w = W,
                                           .wall_px_h = H,
                                           .wall_wl_w = fractional ? 522u : W,
                                           .wall_wl_h = fractional ? 343u : H,
                                           .wall_scale = fractional ? 150u : 120u,
                                           .bar_wl_x = mode >= 4 ? 480 : 75,
                                           .bar_wl_y = mode < 2   ? 0
                                                       : mode < 4 ? (double)(fractional ? 304 : 390)
                                                                  : 67.5};
        struct gb_backdrop_transform t = gb_backdrop_map(&wall, backing, w, h, pw, ph);
        for (unsigned j = 0; j < sizeof(cases) / sizeof(*cases); ++j) {
            struct gb_panel_material m = cases[j];
            struct gb_material_rect b =
                gb_glass_control_rect((struct gb_material_rect){0, 0, w, h, -1}, 1. / scale);
            struct wm_panel_elem e = {0, 0, b.width * scale, b.height * scale, -1};
            struct wm_panel_plan plan;
            CHECK(!wm_panel_plan_build(&plan, pw, ph, m.kind, scale, m.tint_amount, &e, 1, -1, 0,
                                       1 << 20));
            wm_panel_zoom(plan.elems, gb_glass_zoom((float)fmax(b.width, b.height), 1.5f));
            struct wm_panel_capture capture;
            CHECK(!wm_panel_capture_prepare(&capture, &plan, true, W, H, t.x, t.y, t.sx, t.sy));
            struct wm_backdrop_rect need = wm_panel_capture_region(&capture);
            struct wm_backdrop_rect region = gb_glass_backdrop_region(&wall, m, (struct gb_bytes){},
                                                                      true, backing, w, h, pw, ph);
            CHECK(wm_backdrop_contains(region, need));
            CHECK(region.x1 - region.x0 < W && region.y1 - region.y0 < H);
            struct wm_panel_pyramid full, part;
            CHECK(!wm_panel_pyramid_build(&full, &capture, fd, nullptr, 4 << 20, nullptr));
            for (unsigned pad = 0; pad < 2; ++pad) {
                struct wm_backdrop_crop crop = {.rect = pad ? region : need};
                struct wm_backdrop_rect r = crop.rect;
                size_t pitch = (size_t)(r.x1 - r.x0) * 4;
                CHECK(!ftruncate(packed, 0) && lseek(packed, 0, SEEK_SET) == 0);
                for (unsigned y = r.y0; y < r.y1; ++y)
                    CHECK(write(packed, data + y * W + r.x0, pitch) == (ssize_t)pitch);
                CHECK(!wm_panel_pyramid_build(&part, &capture, packed, &crop, 4 << 20, nullptr));
                CHECK(full.rgba_bytes && full.rgba_bytes == part.rgba_bytes &&
                      !memcmp(full.rgba, part.rgba, full.rgba_bytes) &&
                      !memcmp(full.uv_bias, part.uv_bias, sizeof full.uv_bias) &&
                      !memcmp(full.uv_scale, part.uv_scale, sizeof full.uv_scale));
                wm_panel_pyramid_free(&part);
                crop.rect.x0 = need.x0 + 1;
                CHECK(wm_panel_pyramid_build(&part, &capture, packed, &crop, 4 << 20, nullptr) ==
                      -ESTALE);
                crop.rect = r;
                CHECK(!ftruncate(packed, (off_t)(pitch * (r.y1 - r.y0) - 1)));
                CHECK(wm_panel_pyramid_build(&part, &capture, packed, &crop, 4 << 20, nullptr) ==
                      -EINVAL);
            }
            wm_panel_pyramid_free(&full);
            wm_panel_plan_free(&plan);
        }
    }
    CHECK(!munmap(data, bytes));
    close(fd);
    close(packed);
}

static void check_cache_age(void)
{
    // Four consecutive ages above 334 ms, evaluated before moving
    // the change timestamp. A one-point change alone is insufficient.
    struct wm_sdf_stability age = {};
    for (int i = 0; i < 8; ++i) {
        bool changed = false;
        CHECK(wm_sdf_stable(&age, (double)i * .15, 144., 40., &changed) == (i >= 6));
        CHECK(changed == (i == 0));
    }
    bool changed = false;
    CHECK(wm_sdf_stable(&age, 1.2, 145., 40., &changed) && !changed);
    CHECK(wm_sdf_stable(&age, 1.3, 145.01, 40., &changed) && changed);
    changed = false;
    CHECK(!wm_sdf_stable(&age, 1.4, 145.01, 40., &changed) && !changed);
    age = (struct wm_sdf_stability){.steady = 3};
    CHECK(!wm_sdf_stable(&age, 0.334, 0., 0., &changed) && age.steady == 0);
}

static void check_materialize(void)
{
    struct gb_wall_transition_options options = {
        .style = WM_REGULAR,
        .active = true,
        .dark = true,
        .tint_amount = .5f,
        .tint = {.present = true, .srgb = {83, 117, 112, 180}},
        .motion = GB_WALL_TRANSITION_LENS,
        .duration_ns = 2400000000,
        .origin = {.5, .5},
        .direction = {1, 0},
    };
    struct gb_wall_transition *tr;
    CHECK(gb_wall_transition_create(320, 192, 1., &options, &tr));
    /* Spring.smooth.value and the active SwiftUI circular material. */
    const double spring[] = {0., .35773955646956457, .7154156890859573, .8900339392267871};
    struct gb_wall_transition_geometry g;
    for (unsigned i = 0; i < 4; ++i) {
        CHECK(gb_wall_transition_geometry_at(tr, i / 24., &g));
        CHECK(fabs(g.presence - spring[i]) < 1e-12);
        CHECK(gb_wall_transition_geometry_at(tr, (16. + i) / 24., &g));
        CHECK(fabs(g.presence - (1. - spring[i])) < 1e-12);
    }
    CHECK(gb_wall_transition_geometry_at(tr, 8. / 60., &g));
    CHECK(fabs(g.radius * 2. - 10.180069069837373) < 1e-10);
    CHECK(g.unmasked_ring);
    const struct gb_wall_vk_frame *f;
    CHECK(gb_wall_transition_build(tr, 8. / 60., 1., false, &f));
    CHECK(f->capture && f->capture->scale == .5 && f->material_opacity == (float)g.presence);
    bool glass = false;
    for (size_t j = 0; j < f->draw_count; ++j)
        if (f->draws[j].pass == GB_WALL_VK_GLASS_REGULAR) {
            struct wm_optical_packet packet;
            memcpy(&packet, f->draws[j].glass + 48, sizeof packet);
            CHECK(packet.rows[0][0] == -4.6328125f);
            CHECK(packet.rows[10][0] == .0819091796875f);
            CHECK(packet.rows[10][1] == .0655517578125f);
            CHECK(packet.rows[12][0] == .455078125f);
            glass = true;
        }
    CHECK(glass);
    CHECK(gb_wall_transition_build(tr, .5, 2., false, &f));
    CHECK(f->capture && f->capture->scale == .25 && f->material_opacity == 1.f);
    /* A discarded submission cannot advance a later retry's spring. */
    CHECK(gb_wall_transition_build(tr, 8. / 60., 5., false, &f));
    CHECK(f->capture && f->capture->scale == .5 && f->material_opacity == (float)g.presence);
    for (unsigned mode = 0; mode < 2; ++mode) {
        if (mode) {
            options.motion = GB_WALL_TRANSITION_SWEEP;
            options.duration_ns = 600000000;
            CHECK(gb_wall_transition_update(tr, 320, 192, 1.25, &options));
            CHECK(gb_wall_transition_geometry_at(tr, .125, &g));
            CHECK(fabs(g.presence - spring[2]) < 1e-12);
        }
        double previous = 0.;
        for (unsigned i = 0; i <= 1000; ++i) {
            CHECK(gb_wall_transition_geometry_at(tr, .001 * i, &g));
            CHECK(g.presence >= 0. && g.presence <= 1.);
            CHECK(i <= 500 ? g.presence >= previous : g.presence <= previous);
            if (!i || i == 1000)
                CHECK(g.presence == 0.);
            if (i == 500)
                CHECK(g.presence == 1.);
            previous = g.presence;
        }
    }
    gb_wall_transition_destroy(tr);
}

static void check_material_and_transition(void)
{
    CHECK(gb_wall_transition_material_groups(nullptr) == 0);
    const struct gb_wall_transition_options cases[2] = {
        {
            .style = WM_CLEAR,
            .tint_amount = 0.5f,
            .dark = false,
            .active = true,
            .motion = GB_WALL_TRANSITION_SWEEP,
            .origin = {0.25, 0.5},
            .direction = {1.0, 0.25},
        },
        {
            .style = WM_REGULAR,
            .tint_amount = 0.75f,
            .dark = true,
            .active = true,
            .tint = {.present = true, .srgb = {0x29, 0xc7, 0x8f, 0x80}},
            .motion = GB_WALL_TRANSITION_LENS,
            .origin = {0.5, 0.5},
            .direction = {0.0, 1.0},
        },
    };
    for (size_t c = 0; c < 2; ++c) {
        struct gb_wall_transition *tr = nullptr;
        CHECK(gb_wall_transition_create(2560, 2880, 1.0, &cases[c], &tr));
        CHECK(tr != nullptr);
        unsigned groups = gb_wall_transition_material_groups(tr);
        CHECK((groups & GB_WALL_VK_COMMON_MATERIAL) != 0);

        const struct gb_wall_vk_frame *frame = nullptr;
        CHECK(gb_wall_transition_build(tr, 0.0, 0.0, true, &frame));
        CHECK(frame != nullptr && frame->plain_incoming && frame->draw_count == 0);
        gb_wall_transition_commit(tr);

        size_t total_draws = 0;
        for (unsigned step = 1; step <= 12; ++step) {
            double progress = (double)step / 12.0;
            CHECK(gb_wall_transition_build(tr, progress, progress * 2.4, false, &frame));
            CHECK(frame != nullptr);
            if (step < 12) {
                CHECK(!frame->plain_incoming);
                total_draws += frame->draw_count;
                for (size_t d = 0; d < frame->draw_count; ++d) {
                    CHECK(frame->draws[d].vertex_count > 0);
                    CHECK(frame->draws[d].index_count > 0);
                    CHECK(isfinite(frame->draws[d].edr_scale));
                }
            } else {
                CHECK(frame->plain_incoming && frame->draw_count == 0);
            }
            gb_wall_transition_commit(tr);
        }
        CHECK(total_draws > 0);

        /* Hold stationary geometry across eligibility window to exercise SDF cache
         * activation and analytic recovery fallback. */
        bool saw_sdf_cache = false;
        for (unsigned step = 0; step < 8; ++step) {
            CHECK(gb_wall_transition_build(tr, .25, 3.0 + (double)step * 0.5, false, &frame));
            CHECK(frame != nullptr && !frame->plain_incoming);
            if (frame->sdf_surface != nullptr) {
                saw_sdf_cache = true;
                const struct gb_wall_vk_frame *recovered = nullptr;
                CHECK(gb_wall_transition_recover_analytic(tr, &recovered));
                CHECK(recovered != nullptr && recovered->sdf_surface == nullptr &&
                      recovered->draw_count > 0);
                CHECK(!gb_wall_transition_recover_analytic(tr, &recovered));
                break;
            }
            gb_wall_transition_commit(tr);
        }
        CHECK(saw_sdf_cache == (cases[c].motion == GB_WALL_TRANSITION_LENS));
        gb_wall_transition_destroy(tr);
    }
}

/* The retirement disc is a promise about what the frame itself draws, so every
 * expectation here is derived from the frame's draws and the product geometry:
 * a retiring frame has exactly one single-quad circle reveal that nothing but
 * SDF cache passes precede, the disc sits inside that circle and inside the
 * reveal's scissor on the output, the endpoints retire nothing, and along the
 * motion a retired pixel stays retired until almost the whole output is. The
 * 3640-pixel case previously split the SDF reveal near a radius of 4096.
 * The native circle image stays a single quad even for this input. */
static void check_outgoing_retirement(void)
{
    const struct {
        uint32_t width, height;
        double scale;
        struct gb_wall_transition_options options;
    } cases[] = {
        {5120,
         2880,
         1.0,
         {.style = WM_CLEAR,
          .active = true,
          .motion = GB_WALL_TRANSITION_SWEEP,
          .origin = {0.5, 0.5},
          .direction = {1.0, 0.0}}},
        {2560,
         2880,
         1.0,
         {.style = WM_CLEAR,
          .active = true,
          .motion = GB_WALL_TRANSITION_SWEEP,
          .origin = {0.3, 0.75},
          .direction = {-1.0, 0.0}}},
        {2560,
         1440,
         1.5,
         {.style = WM_REGULAR,
          .dark = true,
          .active = true,
          .tint = {.present = true, .srgb = {0x29, 0xc7, 0x8f, 0x80}},
          .motion = GB_WALL_TRANSITION_LENS,
          .origin = {0.3, 0.7},
          .direction = {0.0, 1.0}}},
        {1920,
         1080,
         2.0,
         {.style = WM_CLEAR,
          .active = true,
          .motion = GB_WALL_TRANSITION_SWEEP,
          .origin = {0.25, 0.5},
          .direction = {1.0, 0.25}}},
        {3640,
         1876,
         1.0,
         {.style = WM_CLEAR,
          .active = true,
          .motion = GB_WALL_TRANSITION_LENS,
          .origin = {0.5, 0.5},
          .direction = {1.0, 0.0}}},
        {32768,
         384,
         1.0,
         {.style = WM_CLEAR,
          .active = true,
          .motion = GB_WALL_TRANSITION_SWEEP,
          .origin = {0.5, 0.5},
          .direction = {1.0, 0.0}}},
    };
    enum { STEPS = 240, GRID = 64, POINTS = 81 * 46 };
    for (size_t c = 0; c < sizeof cases / sizeof *cases; ++c) {
        const uint32_t width = cases[c].width, height = cases[c].height;
        const double scale = cases[c].scale;
        struct gb_wall_transition *tr = nullptr;
        CHECK(gb_wall_transition_create(width, height, scale, &cases[c].options, &tr));
        const struct gb_wall_vk_frame *frame = nullptr;
        CHECK(gb_wall_transition_build(tr, 0.0, 0.0, false, &frame));
        CHECK(!frame->plain_incoming && frame->draw_count == 0 && frame->outgoing_retired[2] == 0);
        CHECK(gb_wall_transition_build(tr, 1.0, 0.0, false, &frame));
        CHECK(frame->plain_incoming && frame->outgoing_retired[2] == 0);
        CHECK(gb_wall_transition_build(tr, 0.5, 0.0, true, &frame));
        CHECK(frame->plain_incoming && frame->outgoing_retired[2] == 0);

        const unsigned columns = (width + GRID - 1) / GRID, rows = (height + GRID - 1) / GRID;
        CHECK(columns * rows <= POINTS);
        bool retired_before[POINTS] = {};
        unsigned retiring_frames = 0, retired_points = 0, split_frames = 0;
        for (unsigned step = 1; step < STEPS; ++step) {
            double progress = (double)step / (double)STEPS;
            CHECK(gb_wall_transition_build(tr, progress, 10.0 + progress * 2.4, false, &frame));
            struct gb_wall_transition_geometry g;
            CHECK(gb_wall_transition_geometry_at(tr, progress, &g));
            const double *disc = frame->outgoing_retired;
            CHECK(isfinite(disc[0]) && isfinite(disc[1]) && isfinite(disc[2]) && disc[2] >= 0);
            const struct gb_wall_vk_draw *reveal = nullptr;
            unsigned reveals = 0;
            bool only_cache_before = true;
            for (size_t d = 0; d < frame->draw_count; ++d) {
                if (frame->draws[d].pass == GB_WALL_VK_REVEAL) {
                    if (!reveals++)
                        reveal = &frame->draws[d];
                } else if (!reveals && frame->draws[d].pass != GB_WALL_VK_SDF_CACHE) {
                    only_cache_before = false;
                }
            }
            split_frames += reveals > 1;
            if (disc[2] > 0) {
                ++retiring_frames;
                CHECK(reveals == 1 && only_cache_before);
                CHECK(reveal->vertex_count == 4 && reveal->index_count == 6 &&
                      reveal->shape_mode == 10 && !reveal->cached_sdf);
                CHECK(reveal->scissor[2] > 0 && reveal->scissor[3] > 0);
                CHECK(disc[0] == scale * g.center[0] && disc[1] == scale * g.center[1]);
                /* Include the shader's minimum width in normalized circle coordinates. */
                double radius = scale * g.radius;
                CHECK(radius - disc[2] >= fmax(1., .00005 * radius));
                CHECK(disc[2] >= radius - 64.);
            }
            retired_points = 0;
            for (unsigned y = 0; y < rows; ++y)
                for (unsigned x = 0; x < columns; ++x) {
                    double px = x * GRID + 0.5, py = y * GRID + 0.5;
                    bool retired = disc[2] > 0 && hypot(px - disc[0], py - disc[1]) < disc[2];
                    if (retired) {
                        ++retired_points;
                        CHECK(px >= reveal->scissor[0] && py >= reveal->scissor[1] &&
                              px < (double)reveal->scissor[0] + reveal->scissor[2] &&
                              py < (double)reveal->scissor[1] + reveal->scissor[3]);
                    }
                    CHECK(retired || !retired_before[y * columns + x]);
                    retired_before[y * columns + x] = retired;
                }
            gb_wall_transition_commit(tr);
        }
        CHECK(split_frames == 0 && retiring_frames > STEPS / 2);
        CHECK(retired_points * 100u >= columns * rows * 95u);
        gb_wall_transition_destroy(tr);
    }
}

static void check_cache(void)
{
    char tmpl[] = "/tmp/gaybar-wall-cache-XXXXXX";
    char *dir = mkdtemp(tmpl);
    CHECK(dir != nullptr);
    int dir_fd = open(dir, O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    CHECK(dir_fd >= 0);

    struct gb_wall_cache cache = {
        .directory = dir_fd,
        .low = 4096,
        .high = 8192,
    };

    struct gb_content_id id = {.size = 4096};
    for (unsigned i = 0; i < 32; ++i)
        id.bytes[i] = (unsigned char)(i * 7 + 3);

    char key[GB_WALL_CACHE_NAME];
    gb_wall_cache_key(key, &id, 32, 32, 0, 0);
    CHECK(strlen(key) > 10);

    bool backed = false;
    int fd = gb_wall_cache_allocate(&cache, 4096, &backed);
    CHECK(fd >= 0 && backed);
    uint8_t buf[64];
    memset(buf, 0xa5, sizeof buf);
    CHECK(pwrite(fd, buf, sizeof buf, 0) == (ssize_t)sizeof buf);
    gb_wall_cache_publish(&cache, fd, key, 4096);
    CHECK(close(fd) == 0);

    int hit = gb_wall_cache_read(&cache, key, 4096);
    CHECK(hit >= 0);
    uint8_t verify[64] = {};
    CHECK(pread(hit, verify, sizeof verify, 0) == (ssize_t)sizeof verify);
    CHECK(memcmp(buf, verify, sizeof buf) == 0);
    CHECK(close(hit) == 0);

    CHECK(unlinkat(dir_fd, key, 0) == 0);
    gb_wall_cache_finish(&cache);
    CHECK(close(dir_fd) == 0);
    CHECK(rmdir(dir) == 0);
}

static void check_plan_and_portal(void)
{
    char tmpl[] = "/tmp/gaybar-wall-plan-XXXXXX";
    char *dir = mkdtemp(tmpl);
    CHECK(dir != nullptr);
    int dir_fd = open(dir, O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    CHECK(dir_fd >= 0);

    /* Write two valid PNM P6 test images */
    for (int i = 0; i < 2; ++i) {
        char name[16];
        snprintf(name, sizeof name, "img%d.ppm", i);
        int fd = openat(dir_fd, name, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        CHECK(fd >= 0);
        const char hdr[] = "P6\n2 2\n255\n\xff\x00\x00\x00\xff\x00\x00\x00\xff\xff\xff\xff";
        CHECK(write(fd, hdr, sizeof hdr - 1u) == (ssize_t)(sizeof hdr - 1u));
        CHECK(close(fd) == 0);
    }

    /* Build raw GWP2 plan */
    uint8_t raw[512] = {};
    size_t off = 0;
    const char dev[] = "auto";
    const char out_name[] = "DP-1";
    const char p0[] = "img0.ppm";
    const char p1[] = "img1.ppm";
    struct gb_wall_header wh = {
        .magic = GB_WALLPAPER_MAGIC,
        .outputs = 1,
        .device_bytes = sizeof dev,
    };
    struct gb_wall_output wo = {
        .interval_ns = 30'000'000'000ULL,
        .duration_ns = 2'400'000'000ULL,
        .name_bytes = sizeof out_name,
        .images = 2,
        .tint = {0x29, 0xc7, 0x8f, 0x80},
        .tint_amount = 0.375f,
        .flags = GB_WALL_TRANSITION | GB_WALL_TINT,
        .style = 1,
        .appearance = 2,
        .motion = 1,
    };
    struct gb_wall_image im0 = {.path_bytes = sizeof p0, .fit = 0, .crop = 1};
    struct gb_wall_image im1 = {.path_bytes = sizeof p1, .fit = 1, .crop = 0};

    off = sizeof wh;
    memcpy(raw + off, dev, sizeof dev);
    off += sizeof dev;
    memcpy(raw + off, &wo, sizeof wo);
    off += sizeof wo;
    memcpy(raw + off, out_name, sizeof out_name);
    off += sizeof out_name;
    memcpy(raw + off, &im0, sizeof im0);
    off += sizeof im0;
    memcpy(raw + off, p0, sizeof p0);
    off += sizeof p0;
    memcpy(raw + off, &im1, sizeof im1);
    off += sizeof im1;
    memcpy(raw + off, p1, sizeof p1);
    off += sizeof p1;
    wh.bytes = (uint32_t)off;
    memcpy(raw, &wh, sizeof wh);

    struct gb_wall_plan *resolved = nullptr;
    CHECK(gb_wall_plan_resolve((struct gb_bytes){raw, (uint32_t)off}, dir_fd, false, &resolved) ==
          0);
    CHECK(resolved != nullptr && resolved->output_count == 1);
    CHECK(resolved->outputs[0].item_count == 2);

    int sealed_fd = -1;
    CHECK(gb_wall_plan_serialize_sealed(resolved, &sealed_fd) == 0);
    CHECK(sealed_fd >= 0);

    struct gb_wall_plan *deser = nullptr;
    CHECK(gb_wall_plan_deserialize_fd(sealed_fd, &deser) == 0);
    CHECK(close(sealed_fd) == 0);
    CHECK(deser != nullptr && strcmp(deser->device, "auto") == 0);
    const struct gb_wall_output_plan *matched = gb_wall_plan_match_output(deser, "DP-1");
    CHECK(matched != nullptr && matched->item_count == 2);
    CHECK(matched->tint.present && matched->style == 1 && matched->motion == 1 &&
          matched->tint_amount == 0.375f);

    struct gb_wall_rng rng = {};
    gb_wall_rng_seed(&rng);
    CHECK(gb_wall_plan_retain_occurrence(resolved->outputs[0].items, 2, 1, matched, &rng) == 1);

    gb_wall_plan_destroy(&deser);
    gb_wall_plan_destroy(&resolved);

    /* Verify portal_bus graceful degradation on absent bus socket */
    char bus_addr[128];
    snprintf(bus_addr, sizeof bus_addr, "unix:path=%s/nonexistent-bus", dir);
    CHECK(setenv("DBUS_SESSION_BUS_ADDRESS", bus_addr, 1) == 0);
    struct gb_reactor *reactor = nullptr;
    struct gb_ring_config cfg = gb_ring_default_config();
    struct gb_ring_diagnostic diag = {};
    CHECK(gb_reactor_create(&reactor, &cfg, &diag) == 0);
    struct gb_wall_portal_bus *bus = nullptr;
    CHECK(gb_wall_portal_bus_start(&bus, reactor, 42, true, nullptr, nullptr, nullptr) == 0);
    gb_wall_portal_bus_stop(bus);
    struct gb_io_event evs[8];
    while (!gb_wall_portal_bus_closed(bus)) {
        size_t n = 0;
        CHECK(gb_reactor_poll(reactor, evs, 8, UINT64_MAX, &n) == 0);
        for (size_t i = 0; i < n; ++i)
            (void)gb_event_dispatch(&evs[i]);
    }
    gb_wall_portal_bus_destroy(&bus);
    CHECK(gb_reactor_destroy(&reactor) == 0);

    CHECK(unlinkat(dir_fd, "img0.ppm", 0) == 0);
    CHECK(unlinkat(dir_fd, "img1.ppm", 0) == 0);
    CHECK(close(dir_fd) == 0);
    CHECK(rmdir(dir) == 0);
}

int main(void)
{
    check_rng();
    check_golden_gate_recipe();
    check_button_capture();
    check_subnormal_blur();
    check_packed_capture();
    check_cache_age();
    check_materialize();
    check_material_and_transition();
    check_outgoing_retirement();
    check_cache();
    check_plan_and_portal();
    puts("wallpaper_suite_test: ok");
    return 0;
}
