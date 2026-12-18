/* Shared by the software and Graphite render service suites. */
static int build_glass_scene_fd(const char *kdl_src, uint64_t scene_id, uint64_t rev,
                                uint32_t width, uint32_t height, gb_raster_scale scale,
                                gb_surface_face *out_face, gb_hit_context *context = nullptr)
{
    gb_epoch_allocator ep{};
    gb_epoch_init(&ep, 1);
    gb_declarations *decl = style_compile(kdl_src);
    gb_glob_workspace *ws = nullptr;
    gb_output_effective eff{};
    gb_output_identity oid{};
    oid.name = GB_BYTES_LITERAL("DP-1");
    CHECK(gb_declarations_resolve(decl, GB_BYTES_LITERAL("main"), &oid, &ws, 1 << 20, &eff) == 0);
    *out_face = gb_surface_face{};
    out_face->material = eff.glass;
    out_face->interactive = eff.glass_interactive;
    out_face->backing = scale;
    out_face->width = width;
    out_face->height = height;
    out_face->layout = gb_material_uses_view(eff.glass_elements);
    out_face->ui_scale = out_face->layout ? 120 : 0;
    out_face->backdrop.fd = -1;

    gb_view_snapshot *vsnap = make_snapshot(decl, "main", &ep);
    gb_style_engine *se = nullptr;
    CHECK(gb_style_engine_create(&se, decl, nullptr, 0, 1 << 22) == 0);
    gb_style_sheet *sheet = nullptr;
    CHECK(gb_style_sheet_prepare(se, vsnap, &sheet, nullptr) == 0);
    gb_box_tree *bt = nullptr;
    CHECK(gb_box_tree_prepare(sheet, 1 << 20, &bt, nullptr) == 0);
    gb_presentation_program *pp = nullptr;
    CHECK(gb_presentation_program_create(&pp, bt, vsnap, 1 << 22, nullptr) == 0);
    gb_text_budget *tb = nullptr;
    CHECK(gb_text_budget_create(&tb, 1 << 20) == 0);
    gb_presentation_state *ps = nullptr;
    CHECK(gb_presentation_state_create(&ps, pp, &ep, tb, 4096, 1 << 22) == 0);
    CHECK(gb_presentation_begin(ps, vsnap) == 0);
    while (!gb_presentation_progress(ps, 256)) {
    }
    gb_presentation_snapshot *psnap = gb_presentation_capture(ps);
    if (context)
        *context = {scene_id,
                    0,
                    gb_presentation_source_count(psnap),
                    gb_presentation_box_count(psnap),
                    (double)width,
                    (double)height};
    gb_scene_image_source isrc = gb_presentation_image_source(psnap);
    isrc.omit_materials = !out_face->layout;
    isrc.surface_elements = eff.glass_elements;
    int fd = -1;
    CHECK(gb_scene_image_prepare(&fd, &isrc, scene_id, rev, 1 << 22, nullptr) == 0);

    gb_output_effective_destroy(&eff);
    gb_glob_workspace_destroy(&ws);
    gb_presentation_snapshot_release(psnap);
    gb_presentation_state_destroy(&ps);
    gb_text_budget_release(tb);
    gb_presentation_program_release(pp);
    gb_box_tree_release(bt);
    gb_style_sheet_release(sheet);
    gb_style_engine_destroy(&se);
    gb_view_snapshot_release(vsnap);
    gb_declarations_destroy(&decl);
    return fd;
}

struct glass_reference {
    unsigned kind, tint, mode;
    int gap;
    unsigned radius, scale, pattern, width, height, canvas;
    double x, y, fx, fy;
    uint32_t rgb[2][20];
};

#include "glass_samples.h"
static_assert(sizeof(glass_points) / sizeof(*glass_points) == 20);

// The optical surface has square ends. Its first control is still a
// capsule. The second owns a bright child, and the gap owns no input.
static std::string glass_control_scene(bool interaction, bool marked)
{
    std::string s = R"(schema 1
view main layout=row {
    style background="#00000000" align=center
    text "" { style width=80 height=40 glass=capsule margin_right=60 }
    row {
        style width=120 height=40 glass=rounded border_radius=6 align=center
        text "" { style width=16 height=12 margin_left=12 background="#00ff00" }
    }
    text "" { style width=60 height=40 }
}
output view=main height=68 {
    glass appearance=dark radius=0 tint_amount=0.5 interactive=)";
    if (!marked)
        for (const char *style : {"glass=capsule", "glass=rounded"})
            s.replace(s.find(style), std::strlen(style), "glass=none");
    s += interaction ? "view\n}\n" : "#false\n}\n";
    return s;
}

static uint64_t glass_hit_owner(gb_hit_context &context, int fd, uint64_t geometry, uint32_t count,
                                uint32_t index)
{
    context.geometry = geometry;
    gb_hit_image *hits = nullptr;
    CHECK(!gb_hit_image_map(&hits, fd, &context, 1 << 20));
    uint32_t n = 0;
    const auto *boxes = gb_hit_image_materials(hits, &n);
    CHECK(n == count && index < n);
    uint64_t owner = boxes[index].source + 1;
    gb_hit_image_release(hits);
    return owner;
}

template <class Render>
static void check_glass_controls(const std::vector<uint8_t> &rest, uint64_t second, Render frame)
{
    auto pixel = [](const auto &image, unsigned x, unsigned y) {
        return gb_get_u32(image.data() + (y * 320u + x) * 4u);
    };
    auto unchanged = [&](const auto &image, unsigned left, unsigned right) {
        for (unsigned y = 0; y < 68; ++y)
            for (unsigned x = 0; x < 320; ++x)
                if (x < left || x >= right || y < 10 || y >= 58)
                    CHECK(pixel(image, x, y) == pixel(rest, x, y));
    };
    CHECK(second && (pixel(rest, 112, 34) >> 24) != 0);
    CHECK(frame({GB_GLASS_HOVER, 2, 15}) == rest);   // Outside the capsule.
    CHECK(frame({GB_GLASS_HOVER, 112, 34}) == rest); // Unmarked gap.
    CHECK(frame({GB_GLASS_DOWN, 290, 34, 290, 34, 1, 1, 1, second}) == rest);
    auto left = frame({GB_GLASS_HOVER, 36, 34});
    CHECK(pixel(left, 36, 34) != pixel(rest, 36, 34));
    unchanged(left, 0, 82);
    auto right = frame({GB_GLASS_HOVER, 190, 34});
    CHECK(pixel(right, 190, 34) != pixel(rest, 190, 34));
    unchanged(right, 138, 262);
    CHECK(frame({GB_GLASS_DOWN, 190, 34, 190, 34, 1, 1, 1, second + 1}) == right);
    auto down = frame({GB_GLASS_DOWN, 190, 34, 190, 34, 1, 1, 1, second});
    CHECK(pixel(down, 190, 34) != pixel(right, 190, 34));
    // The green child begins at x=152 and expands nearly a pixel
    // leftward. The backdrop light alone cannot paint a green marker.
    auto green = [](uint32_t p) {
        int g = (p >> 8) & 255;
        return g > 190 && g > 110 + (int)std::max(p & 255u, (p >> 16) & 255u);
    };
    CHECK(!green(pixel(right, 151, 34)) && green(pixel(right, 152, 34)));
    CHECK(green(pixel(down, 151, 34)));
    unchanged(down, 136, 264);
    auto release = frame({GB_GLASS_HOVER, 36, 34, 190, 34, -.1f, .5f, 2, second});
    CHECK(pixel(release, 36, 34) == pixel(left, 36, 34));
    CHECK(pixel(release, 190, 34) != pixel(rest, 190, 34));
    CHECK(pixel(release, 112, 34) == pixel(rest, 112, 34));
    CHECK(frame({}) == rest);
}

// Compare identical held optics with and without foreground motion.
// Both labels are in the same liquid group. Only the first one moves.
static void check_label_lift(const uint8_t *fixed, const uint8_t *lifted, unsigned w, unsigned h)
{
    unsigned changed = 0;
    for (unsigned y = 0; y < h; ++y)
        for (unsigned x = 0; x < w; ++x) {
            size_t i = ((size_t)y * w + x) * 4;
            if (std::memcmp(fixed + i, lifted + i, 4)) {
                CHECK(x >= 14 && x <= 66);
                ++changed;
            }
        }
    CHECK(changed > 8);
}

// A live popup submits only its foreground. Even with a wallpaper still
// bound, the empty bridge must be clear, hover must add no client light,
// and only the pressed label can move. Switching back restores the lens.
template <class Replay>
static void check_delegated_popup(gb_surface_face &face, uint64_t owner, const uint8_t *pixels,
                                  unsigned width, unsigned height, Replay replay)
{
    CHECK(face.interactive && face.layout && owner && !face.delegated);
    size_t bytes = (size_t)width * height * 4;
    auto bridge = [&] { return pixels[((size_t)(height / 2) * width + 73) * 4 + 3]; };
    CHECK(bridge() > 64);
    std::vector<uint8_t> original(pixels, pixels + bytes);
    face.delegated = true;
    replay({});
    CHECK(bridge() == 0);
    std::vector<uint8_t> ink(pixels, pixels + bytes);
    float y = (float)height * 0.5f;
    replay({GB_GLASS_HOVER, 24, y});
    CHECK(!std::memcmp(ink.data(), pixels, bytes));
    replay({GB_GLASS_DOWN, 24, y, 24, y, 1, 1, 1, owner});
    CHECK(bridge() == 0);
    check_label_lift(ink.data(), pixels, width, height);
    replay({});
    CHECK(!std::memcmp(ink.data(), pixels, bytes));
    face.delegated = false;
    replay({});
    CHECK(!std::memcmp(original.data(), pixels, bytes));
}

static void reference_wallpaper(std::vector<uint8_t> &wall, unsigned w, unsigned h,
                                unsigned pattern)
{
    wall.resize((size_t)w * h * 4);
    for (unsigned y = 0; y < h; ++y) {
        for (unsigned x = 0; x < w; ++x) {
            uint8_t *p = wall.data() + ((size_t)y * w + x) * 4;
            unsigned i = x / 16, j = y / 16;
            if (pattern) {
                p[0] = (3 * x + y) % 256;
                p[1] = (11 * y + x / 2) % 256;
                p[2] = (x / 12 % 2) * 255;
            } else if ((i + j) & 1) {
                p[0] = p[1] = p[2] = 242;
            } else {
                p[0] = i * 37 % 255;
                p[1] = j * 53 % 255;
                p[2] = (i + j) * 29 % 255;
            }
            p[3] = 255;
        }
    }
}

// Both workers replay the same sealed scenes and native-size wallpaper
// snapshots. Opaque M1 readbacks are compared after compositing the bar.
struct glass_target {
    unsigned scale, height;
    bool settled;
};

template <typename Run> static void glass_targets(Run run)
{
    for (bool settled : {false, true}) {
        for (unsigned height : {68u, 100u, 136u}) {
            for (unsigned scale : {120u, 144u, 150u, 180u, 240u}) {
                for (const auto &s : glass_references) {
                    if (s.scale == scale && s.canvas == height) {
                        run(glass_target{scale, height, settled});
                        break;
                    }
                }
            }
        }
    }
}

template <typename Render>
static void glass_fixtures(uint64_t id, glass_target output, const char *engine, const char *dir,
                           Render render)
{
    unsigned density = output.scale;
    const char *phase = output.settled ? "" : "-early";
    unsigned w = gb_scale_extent(density, 320), h = gb_scale_extent(density, output.height);
    std::vector<uint8_t> wall, pixels((size_t)w * h * 4);
    unsigned index = 0, failures = 0, worst = 0;
    uint64_t revision = 0;
    for (const auto &t : glass_references) {
        unsigned scene = index++;
        if (t.scale != density || t.canvas != output.height)
            continue;
        char elements[96];
        std::snprintf(elements, sizeof(elements), "- %.2f %.2f %u %u", t.x, t.y, t.width, t.height);
        if (t.gap >= 0)
            std::snprintf(elements, sizeof(elements), "- %d 14 80 40; - %d 14 80 40",
                          80 - t.gap / 2, 160 + t.gap / 2);
        char radius[16];
        std::snprintf(radius, sizeof(radius), "%u", t.radius);
        char kdl[512];
        int length = std::snprintf(
            kdl, sizeof(kdl),
            "schema 1\nview main layout=row { style background=\"#00000000\"; text \"\" }\n"
            "output view=main height=%u { glass style=%s appearance=%s active=%s "
            "tint_amount=%.2f interactive=%s radius=%s spacing=30 { elements { %s } } }\n",
            t.canvas, ((t.kind - 1) & 2) ? "clear" : "regular", (t.kind & 1) ? "light" : "dark",
            t.kind <= 4 ? "#true" : "#false", t.tint / 100.0, t.mode ? "#true" : "#false",
            t.mode ? "auto" : radius, elements);
        CHECK(length > 0 && (size_t)length < sizeof(kdl));
        gb_surface_face face{};
        int sfd = build_glass_scene_fd(kdl, id, ++revision, 320, t.canvas, density, &face);
        CHECK((unsigned)face.material.kind == t.kind &&
              face.material.tint_amount == t.tint / 100.f && face.interactive == (t.mode != 0));
        if (t.mode) {
            float x = (float)(t.x + t.fx * t.width), y = (float)(t.y + t.fy * t.height);
            float held = t.mode == 3 ? 1.f : 0.f;
            face.feedback = {
                t.mode == 1 ? GB_GLASS_HOVER : GB_GLASS_DOWN, x, y, x, y, held, held, held};
        }
        gb_surface_backdrop bd{-1, revision, w, h, 320, t.canvas, density, 0, 0};
        reference_wallpaper(wall, w, h, t.pattern);
        int fd = memfd_create("glass-reference", MFD_CLOEXEC);
        CHECK(fd >= 0 && write(fd, wall.data(), wall.size()) == (ssize_t)wall.size());
        render(sfd, fd, face, bd, pixels.data());
        close(sfd);
        close(fd);
        // Every published bar is premultiplied, including the bright rim.
        for (size_t i = 0; i < pixels.size(); i += 4)
            CHECK(std::max({pixels[i], pixels[i + 1], pixels[i + 2]}) <= pixels[i + 3]);
        if (dir) {
            char path[4096];
            int n = std::snprintf(path, sizeof(path), "%s/%s%s-%u.bgra", dir, engine, phase, scene);
            CHECK(n > 0 && (size_t)n < sizeof(path));
            FILE *raw = std::fopen(path, "wb");
            CHECK(raw && std::fwrite(pixels.data(), 1, pixels.size(), raw) == pixels.size());
            CHECK(std::fclose(raw) == 0);
        }
        unsigned peak = 0;
        for (unsigned j = 0; j < 20; ++j) {
            unsigned x = glass_points[j][0] * density / 120, y = glass_points[j][1] * density / 120;
            size_t i = ((size_t)y * w + x) * 4;
            for (unsigned ch = 0; ch < 3; ++ch) {
                unsigned rest = (wall[i + 2 - ch] * (255u - pixels[i + 3]) + 127u) / 255u;
                unsigned actual = std::min(255u, pixels[i + ch] + rest);
                unsigned expected = (t.rgb[output.settled][j] >> (8 * ch)) & 255;
                peak = std::max(peak, actual > expected ? actual - expected : expected - actual);
            }
        }
        worst = std::max(worst, peak);
        if (peak > (t.mode == 3 ? 10u : 6u)) {
            std::fprintf(stderr, "%s%s glass reference case %u, peak error %u\n", engine, phase,
                         scene, peak);
            ++failures;
        }
    }
    std::printf("%s%s Liquid Glass at %u/120, %" PRIu64 " macOS references, peak sample error %u\n",
                engine, phase, density, revision, worst);
    CHECK(!failures || dir);
}
