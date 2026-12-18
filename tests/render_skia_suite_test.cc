#ifndef GB_PQ_PRECOMPUTED
#define GB_PQ_PRECOMPUTED
#endif
#ifndef GB_RENDER_SW_ONLY
#define GB_RENDER_SW_ONLY 1
#endif

#include "include/core/SkCanvas.h"
#include "include/core/SkColorSpace.h"
#include "include/core/SkData.h"
#include "include/core/SkFontArguments.h"
#include "include/core/SkFontMgr.h"
#include "include/core/SkFontParameters.h"
#include "include/core/SkImageInfo.h"
#include "include/core/SkSurface.h"
#include "include/core/SkTypeface.h"
#include "include/ports/SkFontMgr_fontconfig.h"
#include "include/ports/SkFontScanner_Fontations.h"

extern "C" {
#include "config/prepared.h"
#include "config/schema.h"
#include "model/model.h"
#include "module/model_writer.h"
#include "protocol/preedit.h"
#include "render/api.h"
#include "render/scene.h"
#include "render/service.h"
#include "render/text.h"
#include "scene/box_tree.h"
#include "scene/flow.h"
#include "scene/geometry.h"
#include "scene/hit.h"
#include "scene/image.h"
#include "scene/paint.h"
#include "scene/presentation.h"
#include "scene/styles.h"
#include "scene/typography.h"
#include "scene/view.h"
#include "worker/wire.h"
}

#include "paint_fixture.h"
#include "render/pq_precise.h"
#include "scene_image_fixture.h"
#include "scene_pixel_fixture.h"
#include "style_fixture.h"

#include <algorithm>
#include <bit>
#include <cerrno>
#include <cinttypes>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <string>
#include <sys/mman.h>
#include <unistd.h>
#include <utility>
#include <vector>

/* ---- 1. typography_render_test ------------------------------------------- */
namespace suite_typography_render
{
static uint32_t bits(float value)
{
    uint32_t result;
    std::memcpy(&result, &value, sizeof(result));
    return result;
}
static std::vector<uint8_t> family(const char *name)
{
    size_t n = std::strlen(name);
    std::vector<uint8_t> value(n + 4);
    gb_put_u32(value.data(), static_cast<uint32_t>(n));
    std::memcpy(value.data() + 4, name, n);
    return value;
}
struct fixture {
    gb_renderer *renderer = nullptr;
    int fd = -1;
    uint8_t *pixels = nullptr;
    uint64_t sequence = 0;
    static constexpr size_t capacity = 16 << 20;
    gb_text_geometry geometry = {0, 1, 240, 30, 300, 38, 1216, 150, 0xff101010, 2};
    fixture()
    {
        fd = memfd_create("paragraph-test", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
        CHECK(fd >= 0 && ftruncate(fd, capacity) == 0);
        pixels = static_cast<uint8_t *>(
            mmap(nullptr, capacity, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
        CHECK(pixels != MAP_FAILED && gb_renderer_create(&renderer, capacity) == 0);
    }
    ~fixture()
    {
        gb_renderer_destroy(renderer);
        CHECK(munmap(pixels, capacity) == 0 && close(fd) == 0);
    }
    std::vector<uint8_t> job(const gb_text_style &style, const char *text)
    {
        uint32_t prefix;
        CHECK(gb_text_prefix_size(&style, &prefix) == 0);
        uint32_t text_bytes = static_cast<uint32_t>(std::strlen(text));
        std::vector<uint8_t> bytes(static_cast<size_t>(prefix) + text_bytes);
        CHECK(gb_text_prefix_write(&style, text_bytes, bytes.data(), prefix, &prefix) == 0);
        CHECK(gb_text_place(bytes.data(), &geometry) == 0);
        std::memcpy(bytes.data() + prefix, text, text_bytes);
        return bytes;
    }
    gb_paragraph_metrics draw(const gb_text_style &style, const char *text)
    {
        auto bytes = job(style, text);
        uint32_t unresolved;
        CHECK(gb_renderer_execute(renderer, fd, capacity, bytes.data(),
                                  static_cast<uint32_t>(bytes.size()), ++sequence,
                                  &unresolved) == 0 &&
              !unresolved);
        CHECK(gb_render_observe(pixels) == sequence);
        gb_paragraph_metrics metrics;
        CHECK(gb_renderer_metrics(renderer, geometry.identity, &metrics) == 0);
        return metrics;
    }
    uint64_t hash() const
    {
        uint64_t result = 14695981039346656037ULL;
        for (uint32_t y = 0; y < geometry.pixel_height; ++y)
            for (uint32_t x = 0; x < geometry.pixel_width * 4; ++x) {
                result ^= pixels[GB_RENDER_CONTROL + static_cast<size_t>(y) * geometry.stride + x];
                result *= 1099511628211ULL;
            }
        return result;
    }
};

static void run()
{
    fixture f;
    auto names = family("Noto Sans");
    gb_text_style style = gb_text_style_default();
    style.families = {names.data(), static_cast<uint32_t>(names.size())};
    style.size = 16;
    style.lines = 1;
    auto first = f.draw(style, "office AV 0123");
    CHECK(first.font_size == 20 && first.maximum > 0 && first.minimum >= 0 && first.builds == 1);
    uint64_t original = f.hash();
    style.foreground = 0xffff4040;
    auto recolor = f.draw(style, "office AV 0123");
    CHECK(recolor.builds == first.builds && recolor.hits == first.hits + 1 && f.hash() != original);

    f.geometry.height = 31;
    f.geometry.pixel_height = 39;
    auto taller = f.draw(style, "office AV 0123");
    CHECK(taller.font_size == 20 && taller.builds == recolor.builds &&
          taller.maximum == first.maximum);
    style.align = 2;
    auto aligned = f.draw(style, "office AV 0123");
    CHECK(aligned.builds == taller.builds && aligned.relayouts == taller.relayouts + 1);
    f.geometry.width = 239;
    f.geometry.pixel_width = 299;
    auto resized = f.draw(style, "office AV 0123");
    CHECK(resized.builds == aligned.builds && resized.relayouts == aligned.relayouts + 1 &&
          resized.width == 293.75f);

    style.align = 0;
    style.decoration = 5;
    style.decoration_style = 4;
    style.decoration_thickness = 2;
    f.draw(style, "Decorations");
    uint64_t decorated = f.hash();
    style.flags &= ~static_cast<uint32_t>(GB_TEXT_DECORATION_FOREGROUND);
    style.decoration_color = 0xff00ff00;
    auto paint = f.draw(style, "Decorations");
    CHECK(paint.hits > 0 && f.hash() != decorated);
    uint64_t builds = paint.builds;
    style.decoration_color = 0xff4040ff;
    auto paint_again = f.draw(style, "Decorations");
    CHECK(paint_again.builds == builds);

    style.decoration = 0;
    style.foreground = 0xffffffff;
    auto normal = f.draw(style, "A A");
    style.word_spacing = 8;
    auto words = f.draw(style, "A A");
    CHECK(std::abs(words.maximum - normal.maximum - 10.0f) < 0.001f);
    style.letter_spacing = 2;
    auto letters = f.draw(style, "A A");
    CHECK(letters.maximum > words.maximum + 4);
    style.word_spacing = style.letter_spacing = 0;
    (void)f.draw(style, "officeffi");
    uint64_t liga = f.hash();
    uint8_t features[8];
    gb_put_u32(features, 0x6c696761);
    gb_put_u32(features + 4, 0);
    style.features = {features, sizeof(features)};
    f.draw(style, "officeffi");
    CHECK(f.hash() != liga);
    style.features = {};

    auto manager = SkFontMgr_New_FontConfig(nullptr, SkFontScanner_Make_Fontations());
    auto variable = manager->matchFamilyStyle("Variable", SkFontStyle());
    CHECK(variable);
    int count = variable->getVariationDesignParameters({});
    CHECK(count > 0);
    std::vector<SkFontParameters::Variation::Axis> axes(static_cast<size_t>(count));
    CHECK(variable->getVariationDesignParameters({axes.data(), axes.size()}) == count);
    auto variable_name = family("Variable");
    style.families = {variable_name.data(), static_cast<uint32_t>(variable_name.size())};
    uint8_t variation[8];
    gb_put_u32(variation, axes[0].tag);
    gb_put_u32(variation + 4, bits(axes[0].min));
    style.variations = {variation, sizeof(variation)};
    f.draw(style, "abc");
    uint64_t narrow = f.hash();
    gb_put_u32(variation + 4, bits(axes[0].max));
    f.draw(style, "abc");
    CHECK(f.hash() != narrow);
    style.variations = {};
    style.flags &= ~static_cast<uint32_t>(GB_TEXT_FALLBACK);
    auto strict_job = f.job(style, "Z");
    uint32_t unavailable;
    CHECK(gb_renderer_execute(f.renderer, f.fd, f.capacity, strict_job.data(),
                              static_cast<uint32_t>(strict_job.size()), ++f.sequence,
                              &unavailable) == 0 &&
          unavailable > 0);
    style.flags |= GB_TEXT_FALLBACK;
    f.draw(style, "Z");

    auto color_font = manager->matchFamilyStyle("Emoji COLR", SkFontStyle());
    CHECK(color_font);
    auto cpal = color_font->copyTableData(SkSetFourByteTag('C', 'P', 'A', 'L'));
    CHECK(cpal && cpal->size() >= 12);
    const auto *data = static_cast<const uint8_t *>(cpal->data());
    uint32_t entries = static_cast<uint32_t>(data[2]) * 256 + data[3];
    CHECK(entries > 0);
    auto color_name = family("Emoji COLR");
    style.families = {color_name.data(), static_cast<uint32_t>(color_name.size())};
    f.draw(style, "\xf0\x9f\x98\x80");
    uint64_t colored = f.hash();
    std::vector<uint8_t> palette(static_cast<size_t>(entries) * 8);
    for (uint32_t i = 0; i < entries; ++i) {
        gb_put_u32(palette.data() + i * 8, i);
        gb_put_u32(palette.data() + i * 8 + 4, 0xff00ff00);
    }
    style.palette_overrides = {palette.data(), static_cast<uint32_t>(palette.size())};
    f.draw(style, "\xf0\x9f\x98\x80");
    CHECK(f.hash() != colored);

    style = gb_text_style_default();
    style.families = {names.data(), static_cast<uint32_t>(names.size())};
    style.size = 16;
    f.geometry.height = 80;
    f.geometry.pixel_height = 100;
    auto lines = f.draw(style, "one\nsecond");
    style.line_height = 2;
    auto spaced = f.draw(style, "one\nsecond");
    CHECK(spaced.height > lines.height + 10);
    auto before = f.job(style, "unchanged");
    f.draw(style, "unchanged");
    uint64_t good = f.hash(), published = gb_render_observe(f.pixels);
    gb_put_u32(before.data(), 0x31545247);
    uint32_t missing;
    CHECK(gb_renderer_execute(f.renderer, f.fd, f.capacity, before.data(),
                              static_cast<uint32_t>(before.size()), ++f.sequence,
                              &missing) == -EPROTO);
    CHECK(f.hash() == good && gb_render_observe(f.pixels) == published);
    gb_renderer *small = nullptr;
    CHECK(gb_renderer_create(&small, 4096) == 0);
    auto small_job = f.job(style, "retained paragraph");
    CHECK(gb_renderer_execute(small, f.fd, f.capacity, small_job.data(),
                              static_cast<uint32_t>(small_job.size()), 1, &missing) == 0 &&
          !missing);
    gb_paragraph_metrics small_metrics;
    CHECK(gb_renderer_metrics(small, 1, &small_metrics) == 0 && small_metrics.builds == 1);
    CHECK(gb_renderer_execute(small, f.fd, f.capacity, small_job.data(),
                              static_cast<uint32_t>(small_job.size()), 2, &missing) == 0 &&
          gb_renderer_metrics(small, 1, &small_metrics) == 0 && small_metrics.builds == 1 &&
          small_metrics.hits == 1);
    gb_renderer_destroy(small);

    style = gb_text_style_default();
    style.families = {names.data(), static_cast<uint32_t>(names.size())};
    style.size = 16;
    const char *measure_text = "one two three four five";
    auto measure_job = f.job(style, measure_text);
    gb_text_measurement intrinsic, wrapped, again;
    uint64_t pixels_before = f.hash(), sequence_before = gb_render_observe(f.pixels);
    CHECK(gb_renderer_measure(f.renderer, measure_job.data(),
                              static_cast<uint32_t>(measure_job.size()),
                              std::numeric_limits<double>::infinity(), &intrinsic) == 0);
    CHECK(std::isinf(intrinsic.width) && intrinsic.minimum > 0 &&
          intrinsic.maximum > intrinsic.minimum && intrinsic.height > 0 && !intrinsic.unresolved);
    CHECK(gb_renderer_measure(f.renderer, measure_job.data(),
                              static_cast<uint32_t>(measure_job.size()), 17.375, &wrapped) == 0);
    CHECK(wrapped.width == 17.375 && wrapped.height > intrinsic.height &&
          wrapped.minimum == intrinsic.minimum && wrapped.maximum == intrinsic.maximum &&
          f.hash() == pixels_before && gb_render_observe(f.pixels) == sequence_before);
    gb_paragraph_metrics measured_metrics;
    CHECK(gb_renderer_metrics(f.renderer, 1, &measured_metrics) == 0 &&
          measured_metrics.width == 21.71875f && measured_metrics.height / 1.25 == wrapped.height);
    uint64_t measured_builds = measured_metrics.builds;
    f.geometry.padding = (static_cast<float>(f.geometry.width) - 17.375f) / 2;
    auto after_measure = f.draw(style, measure_text);
    CHECK(after_measure.builds == measured_builds &&
          after_measure.width == measured_metrics.width &&
          after_measure.height == measured_metrics.height);
    CHECK(gb_renderer_measure(f.renderer, measure_job.data(),
                              static_cast<uint32_t>(measure_job.size()), 0, &again) == 0 &&
          again.height >= wrapped.height);
    const double invalid_widths[] = {
        -1, -std::numeric_limits<double>::infinity(), std::numeric_limits<double>::quiet_NaN(),
        std::numeric_limits<double>::denorm_min(), std::numeric_limits<double>::max()};
    for (double width : invalid_widths) {
        again = wrapped;
        CHECK(gb_renderer_measure(f.renderer, measure_job.data(),
                                  static_cast<uint32_t>(measure_job.size()), width, &again) < 0 &&
              again.width == wrapped.width && again.height == wrapped.height &&
              again.maximum == wrapped.maximum);
    }
    measure_job.back() = 0xc0;
    CHECK(gb_renderer_measure(f.renderer, measure_job.data(),
                              static_cast<uint32_t>(measure_job.size()), 20, &again) == -EILSEQ);
    CHECK(gb_renderer_create(&small, 1) == 0);
    measure_job = f.job(style, measure_text);
    CHECK(gb_renderer_measure(small, measure_job.data(), static_cast<uint32_t>(measure_job.size()),
                              17.375, &again) == 0 &&
          again.height == wrapped.height &&
          gb_renderer_metrics(small, 1, &small_metrics) == -ENOENT);
    measure_job = f.job(style, "");
    CHECK(gb_renderer_measure(small, measure_job.data(), static_cast<uint32_t>(measure_job.size()),
                              0, &again) == 0 &&
          std::isfinite(again.height) && !again.unresolved);
    gb_renderer_destroy(small);

    uint32_t profile_size;
    CHECK(gb_text_profile_size(&style, &profile_size) == 0);
    std::vector<uint8_t> profile(profile_size);
    CHECK(gb_text_profile_write(&style, profile.data(), profile_size, &profile_size) == 0);
    gb_text_run run{{profile.data(), profile_size},
                    {reinterpret_cast<const uint8_t *>(measure_text),
                     static_cast<uint32_t>(std::strlen(measure_text))},
                    41};
    gb_text_measurement separate;
    CHECK(gb_renderer_measure_scene(f.renderer, 99, &run, 150, 17.375, &separate) == 0 &&
          separate.height == wrapped.height && separate.minimum == wrapped.minimum &&
          separate.maximum == wrapped.maximum && separate.alphabetic == wrapped.alphabetic);
    CHECK(gb_renderer_scene_metrics(f.renderer, 99, 41, &measured_metrics) == 0 &&
          measured_metrics.font_size == 20);
    uint64_t prepared = measured_metrics.builds;
    gb_text_run sibling = run;
    sibling.identity = 42;
    CHECK(gb_renderer_measure_scene(f.renderer, 99, &sibling, 150, 17.375, &separate) == 0 &&
          gb_renderer_measure_scene(f.renderer, 99, &run, 150, 17.375, &separate) == 0 &&
          gb_renderer_scene_metrics(f.renderer, 99, 41, &measured_metrics) == 0 &&
          measured_metrics.builds == prepared + 1);
    CHECK(gb_renderer_measure_scene(f.renderer, 99, &run, 120, 17.375, &separate) == 0 &&
          gb_renderer_scene_metrics(f.renderer, 99, 41, &measured_metrics) == 0 &&
          measured_metrics.font_size == 16);
    CHECK(gb_renderer_measure_scene(f.renderer, 99, &run, 150, 17.375, &separate) == 0 &&
          separate.height == wrapped.height);
    again = separate;
    CHECK(gb_renderer_measure_scene(f.renderer, 99, &run, 0, 17.375, &again) == -EINVAL &&
          again.height == separate.height);
    run.text = {reinterpret_cast<const uint8_t *>("\xc0"), 1};
    CHECK(gb_renderer_measure_scene(f.renderer, 99, &run, 150, 17.375, &again) == -EILSEQ &&
          again.height == separate.height);
    run.text = {nullptr, 0};
    CHECK(gb_renderer_measure_scene(f.renderer, 99, &run, 150, 17.375, &again) == 0 &&
          std::isfinite(again.height) && !again.unresolved);

    const float logical_a = std::bit_cast<float>(UINT32_C(0x41d00001));
    const float logical_b = std::bit_cast<float>(UINT32_C(0x41d00002));
    CHECK(static_cast<float>(static_cast<double>(logical_a) * 1.25) ==
              static_cast<float>(static_cast<double>(logical_b) * 1.25) &&
          logical_a * 0.75f != logical_b * 0.75f);
    style.optical_sizing = 1;
    style.size = logical_a;
    run.text = {reinterpret_cast<const uint8_t *>("Optical"), 7};
    CHECK(gb_text_profile_write(&style, profile.data(), profile_size, &profile_size) == 0 &&
          gb_renderer_measure_scene(f.renderer, 99, &run, 150, 100, &separate) == 0 &&
          gb_renderer_scene_metrics(f.renderer, 99, 41, &measured_metrics) == 0);
    uint64_t optical_builds = measured_metrics.builds;
    style.size = logical_b;
    CHECK(gb_text_profile_write(&style, profile.data(), profile_size, &profile_size) == 0 &&
          gb_renderer_measure_scene(f.renderer, 99, &run, 150, 100, &separate) == 0 &&
          gb_renderer_scene_metrics(f.renderer, 99, 41, &measured_metrics) == 0 &&
          measured_metrics.builds == optical_builds + 1);

    gb_text_style density_style = gb_text_style_default();
    density_style.size = 16;
    density_style.letter_spacing = 1.75f;
    uint32_t density_bytes;
    CHECK(!gb_text_profile_size(&density_style, &density_bytes));
    std::vector<uint8_t> density_profile(density_bytes);
    CHECK(!gb_text_profile_write(&density_style, density_profile.data(), density_bytes,
                                 &density_bytes));
    gb_text_run density_run{
        {density_profile.data(), density_bytes}, GB_BYTES_LITERAL("Density"), 90};
    auto at_factor = [&](double factor) {
        gb_raster_scale s = gb_scale_from_factor(factor);
        gb_text_measurement m;
        gb_paragraph_metrics metrics;
        CHECK(!gb_renderer_measure_scene(f.renderer, 901, &density_run, s, 8, &m) &&
              !gb_renderer_scene_metrics(f.renderer, 901, 90, &metrics) &&
              metrics.font_size == static_cast<float>(density_style.size * factor));
        return metrics;
    };
    auto low = at_factor(1.00000003);
    auto adjacent = at_factor(std::nextafter(1.00000003, 2.0));
    auto high = at_factor(1.000000055);
    CHECK(low.font_size == high.font_size && low.builds == adjacent.builds &&
          high.builds == low.builds + 1);
    CHECK(at_factor(1.234567).font_size == static_cast<float>(16.0 * 1.234567));
    uint8_t axis[8];
    gb_put_u32(axis, 0x6f70737a);
    gb_put_u32(axis + 4, bits(12.f));
    density_style.variations = {axis, sizeof(axis)};
    density_style.optical_sizing = 1;
    density_style.size = logical_a;
    density_style.letter_spacing = 0;
    CHECK(!gb_text_profile_size(&density_style, &density_bytes));
    density_profile.resize(density_bytes);
    auto explicit_axis = [&] {
        CHECK(!gb_text_profile_write(&density_style, density_profile.data(), density_bytes,
                                     &density_bytes));
        density_run.profile = {density_profile.data(), density_bytes};
        return at_factor(1.25);
    };
    auto first_axis = explicit_axis();
    density_style.size = logical_b;
    CHECK(explicit_axis().builds == first_axis.builds);
    density_style.optical_sizing = 0;
    CHECK(explicit_axis().builds == first_axis.builds);
    std::puts("typography pixels: exact scale, fractional layout, retained relayout, "
              "paint/decorations, features, variation outlines, color palettes and measurement "
              "passed");
    gb_renderer_purge_caches();
}
} // namespace suite_typography_render

/* ---- 2. typography_color_pq_test + transfer midpoints -------------------- */
namespace suite_typography_color_pq
{
static bool all_midpoints()
{
    for (uint16_t bits = 0; bits < 0x7bff; ++bits) {
        double lo = static_cast<double>(std::bit_cast<_Float16>(bits));
        double hi = static_cast<double>(std::bit_cast<_Float16>(static_cast<uint16_t>(bits + 1)));
        double mid = lo + (hi - lo) * .5;
        for (unsigned sign = 0; sign < 2; ++sign) {
            uint16_t base = static_cast<uint16_t>(sign << 15);
            for (auto [v, expected] :
                 {std::pair{std::nextafter(mid, lo), bits},
                  std::pair{mid, static_cast<uint16_t>(bits + (bits & 1))},
                  std::pair{std::nextafter(mid, hi), static_cast<uint16_t>(bits + 1)}})
                if (gb_pq::half_code(sign ? -v : v) != static_cast<uint16_t>(base | expected))
                    return false;
        }
    }
    return true;
}

template <bool Wide> static bool precise_lanes_unaligned()
{
    std::vector<uint8_t> input(8 * 65536), expected(input.size() + 11), got(expected.size());
    for (unsigned i = 0; i < 65536; ++i)
        for (unsigned c = 0; c < 4; ++c) {
            uint16_t v = static_cast<uint16_t>(c == 0   ? i
                                               : c == 1 ? (i * 49031u)
                                               : c == 2 ? (i * 477u + 91u)
                                                        : (i * 951u));
            input[8 * i + 2 * c] = static_cast<uint8_t>(v);
            input[8 * i + 2 * c + 1] = static_cast<uint8_t>(v >> 8);
        }
    gb_pq::precise_scalar<Wide>(input.data(), expected.data() + 3, 65536);
    gb_pq::precise_plane<Wide>(input.data(), got.data() + 3, 65536);
    return got == expected;
}

static void verify_pq_exact_all_codes()
{
    CHECK(all_midpoints() && precise_lanes_unaligned<false>() && precise_lanes_unaligned<true>());
    std::vector<uint8_t> src(65536 * 8);
    std::vector<uint16_t> simd_out(65536 * 4);
    for (uint32_t c = 0; c < 65536; ++c) {
        uint16_t r = static_cast<uint16_t>(c);
        uint16_t g = static_cast<uint16_t>((c * 257u + 1023u) & 0xffffu);
        uint16_t b = static_cast<uint16_t>(65535u - c);
        uint16_t a = 65535u;
        uint8_t *p = src.data() + c * 8;
        p[0] = static_cast<uint8_t>(r & 0xffu);
        p[1] = static_cast<uint8_t>(r >> 8);
        p[2] = static_cast<uint8_t>(g & 0xffu);
        p[3] = static_cast<uint8_t>(g >> 8);
        p[4] = static_cast<uint8_t>(b & 0xffu);
        p[5] = static_cast<uint8_t>(b >> 8);
        p[6] = static_cast<uint8_t>(a & 0xffu);
        p[7] = static_cast<uint8_t>(a >> 8);
    }
    for (int wide_mode = 0; wide_mode < 2; ++wide_mode) {
        if (wide_mode)
            gb_pq::precise_plane<true>(src.data(), reinterpret_cast<uint8_t *>(simd_out.data()),
                                       65536);
        else
            gb_pq::precise_plane<false>(src.data(), reinterpret_cast<uint8_t *>(simd_out.data()),
                                        65536);
        for (uint32_t c = 0; c < 65536; ++c) {
            const uint8_t *p = src.data() + c * 8;
            auto s = wide_mode ? gb_pq::precise<true>(p) : gb_pq::precise<false>(p);
            uint16_t er = gb_pq::half_code(s.r);
            uint16_t eg = gb_pq::half_code(s.g);
            uint16_t eb = gb_pq::half_code(s.b);
            uint16_t ea = gb_pq::half_code(s.a);
            CHECK(simd_out[c * 4 + 0] == er && simd_out[c * 4 + 1] == eg &&
                  simd_out[c * 4 + 2] == eb && simd_out[c * 4 + 3] == ea);
        }
    }

    for (uint32_t h = 0; h < 0x7bffu; ++h) {
        auto f16_to_f64 = [](uint16_t bits) -> double {
            uint32_t exp = (bits >> 10) & 0x1fu, mant = bits & 0x3ffu;
            double v = exp == 0 ? std::ldexp(static_cast<double>(mant), -24)
                                : std::ldexp(static_cast<double>(mant + 1024u), (int)exp - 25);
            return (bits & 0x8000u) ? -v : v;
        };
        double v0 = f16_to_f64(static_cast<uint16_t>(h));
        double v1 = f16_to_f64(static_cast<uint16_t>(h + 1));
        double mid = 0.5 * (v0 + v1);
        double above = std::nextafter(mid, HUGE_VAL);
        double below = std::nextafter(mid, -HUGE_VAL);
        double vals[4] = {mid, above, below, -mid};
        uint16_t got[8] = {};
#if defined(__x86_64__)
        if (gb_pq::f16c_available() && __builtin_cpu_supports("avx2")) {
            auto run_avx = [](const double in_v[4], uint16_t out_w[8])
                               __attribute__((target("avx2,f16c"))) {
                                   __m128i hv = gb_pq::round_four(_mm256_loadu_pd(in_v));
                                   std::memcpy(out_w, &hv, sizeof(hv));
                               };
            run_avx(vals, got);
            for (int k = 0; k < 4; ++k)
                CHECK(got[k] == gb_pq::half_code(vals[k]));
        }
#elif defined(__aarch64__) && defined(__ARM_NEON)
        uint16x4_t hv = gb_pq::round_four(vld1q_f64(vals), vld1q_f64(vals + 2));
        vst1_u16(got, hv);
        for (int k = 0; k < 4; ++k)
            CHECK(got[k] == gb_pq::half_code(vals[k]));
#endif
    }
}

static void verify_wide_gamut_and_hdr_colors()
{
    auto parse_str = [](const char *lit, gb_linear_color &lin, uint32_t &srgb, bool &wide) {
        gb_config_value v{};
        v.kind = GB_CONFIG_STRING;
        v.text = {reinterpret_cast<const uint8_t *>(lit), static_cast<uint32_t>(std::strlen(lit))};
        return gb_style_linear_color(v, &lin, &srgb, &wide);
    };
    gb_linear_color p3_red{}, rec2020_green{}, hdr_white{}, ok_cyan{};
    uint32_t srgb = 0;
    bool wide = false;
    CHECK(parse_str("color(display-p3 1 0 0)", p3_red, srgb, wide) == 0 && wide);
    CHECK(p3_red.r > 1.20f && p3_red.g < -0.03f && p3_red.b < -0.01f && p3_red.a == 1.0f);

    CHECK(parse_str("color(rec2020 0 1 0)", rec2020_green, srgb, wide) == 0 && wide);
    CHECK(rec2020_green.r < -0.5f && rec2020_green.g > 1.1f && rec2020_green.b < -0.05f);

    CHECK(parse_str("color(srgb-linear 2.5 1.5 0.5 / 80%)", hdr_white, srgb, wide) == 0 && wide);
    CHECK(std::fabs(hdr_white.r - 2.5f) < 1e-6f && std::fabs(hdr_white.g - 1.5f) < 1e-6f &&
          std::fabs(hdr_white.a - 0.8f) < 1e-6f);

    CHECK(parse_str("oklch(0.85 0.25 195deg / 0.9)", ok_cyan, srgb, wide) == 0 && wide);
    CHECK(std::isfinite(ok_cyan.r) && std::isfinite(ok_cyan.g) && std::isfinite(ok_cyan.b) &&
          std::fabs(ok_cyan.a - 0.9f) < 1e-6f);

    auto surf = SkSurfaces::Raster(SkImageInfo::Make(
        4, 4, kRGBA_F16_SkColorType, kPremul_SkAlphaType, SkColorSpace::MakeSRGBLinear()));
    CHECK(surf != nullptr);
    SkPaint paint;
    paint.setColor4f({p3_red.r, p3_red.g, p3_red.b, 1.0f}, SkColorSpace::MakeSRGBLinear().get());
    surf->getCanvas()->drawRect(SkRect::MakeWH(2, 4), paint);
    paint.setColor4f({hdr_white.r, hdr_white.g, hdr_white.b, 1.0f},
                     SkColorSpace::MakeSRGBLinear().get());
    surf->getCanvas()->drawRect(SkRect::MakeXYWH(2, 0, 2, 4), paint);
    SkColor4f px0{}, px2{};
    auto f32_info = SkImageInfo::Make(1, 1, kRGBA_F32_SkColorType, kUnpremul_SkAlphaType,
                                      SkColorSpace::MakeSRGBLinear());
    CHECK(surf->readPixels(f32_info, &px0, sizeof(px0), 0, 0));
    CHECK(surf->readPixels(f32_info, &px2, sizeof(px2), 2, 0));
    CHECK(px0.fR > 1.20f && px0.fG < -0.03f && px2.fR > 2.4f && px2.fG > 1.4f);
}

static uint32_t count_chromatic_fringe(const uint8_t *bgra, uint32_t w, uint32_t h, uint32_t stride,
                                       int32_t &signed_rb_sum)
{
    uint32_t diff_pixels = 0;
    signed_rb_sum = 0;
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t *row = bgra + static_cast<size_t>(y) * stride;
        for (uint32_t x = 0; x < w; ++x) {
            uint8_t b = row[x * 4 + 0], g = row[x * 4 + 1], r = row[x * 4 + 2];
            if (r != b || r != g) {
                ++diff_pixels;
                if (x + 1 < w && row[(x + 1) * 4 + 1] < g)
                    signed_rb_sum += static_cast<int32_t>(r) - static_cast<int32_t>(b);
            }
        }
    }
    return diff_pixels;
}

static void verify_subpixel_lcd_policy()
{
    gb_renderer *renderer = nullptr;
    CHECK(gb_renderer_create(&renderer, 16 << 20) == 0);
    int fd = memfd_create("subpx-arena", MFD_CLOEXEC);
    size_t cap = 65536;
    CHECK(fd >= 0 && ftruncate(fd, static_cast<off_t>(cap)) == 0);
    auto *mapped =
        static_cast<uint8_t *>(mmap(nullptr, cap, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    CHECK(mapped != MAP_FAILED);

    const char *fam_name = "Noto Sans";
    uint32_t fam_len = static_cast<uint32_t>(std::strlen(fam_name));
    std::vector<uint8_t> fam_wire(4 + fam_len);
    gb_put_u32(fam_wire.data(), fam_len);
    std::memcpy(fam_wire.data() + 4, fam_name, fam_len);

    auto render_grt3 = [&](uint32_t subpx, uint32_t bg, uint64_t id, uint64_t seq) {
        gb_renderer_set_subpixel(renderer, subpx);
        gb_text_style st = gb_text_style_default();
        st.families = {fam_wire.data(), static_cast<uint32_t>(fam_wire.size())};
        st.size = 18.0f;
        st.foreground = 0xff000000u;
        st.edging = GB_TEXT_EDGING_SUBPIXEL;
        gb_text_geometry geom{};
        geom.identity = id;
        geom.width = 96;
        geom.height = 32;
        geom.pixel_width = 96;
        geom.pixel_height = 32;
        geom.stride = 96 * 4;
        geom.scale = 120;
        geom.background = bg;
        const char *txt = "Illumination";
        gb_bytes tb{reinterpret_cast<const uint8_t *>(txt),
                    static_cast<uint32_t>(std::strlen(txt))};
        uint32_t prefix = 0;
        CHECK(gb_text_prefix_size(&st, &prefix) == 0);
        std::vector<uint8_t> job(static_cast<size_t>(prefix) + tb.length);
        CHECK(gb_text_prefix_write(&st, tb.length, job.data(), prefix, &prefix) == 0);
        CHECK(gb_text_place(job.data(), &geom) == 0);
        std::memcpy(job.data() + prefix, txt, tb.length);
        uint32_t unresolved = 0;
        CHECK(gb_renderer_execute(renderer, fd, cap, job.data(), static_cast<uint32_t>(job.size()),
                                  seq, &unresolved) == 0 &&
              unresolved == 0);
    };

    int32_t rgb_sum = 0, bgr_sum = 0, trans_sum = 0;
    render_grt3(GB_SUBPIXEL_HORIZONTAL_RGB, 0xffffffffu, 101, 1);
    CHECK(count_chromatic_fringe(mapped + GB_RENDER_CONTROL, 96, 32, 96 * 4, rgb_sum) > 0);

    render_grt3(GB_SUBPIXEL_HORIZONTAL_BGR, 0xffffffffu, 102, 2);
    CHECK(count_chromatic_fringe(mapped + GB_RENDER_CONTROL, 96, 32, 96 * 4, bgr_sum) > 0 &&
          rgb_sum != bgr_sum);

    render_grt3(GB_SUBPIXEL_HORIZONTAL_RGB, 0x80ffffffu, 103, 3);
    CHECK(count_chromatic_fringe(mapped + GB_RENDER_CONTROL, 96, 32, 96 * 4, trans_sum) == 0);

    gb_renderer_set_subpixel(renderer, GB_SUBPIXEL_NONE);
    {
        gb_text_style st = gb_text_style_default();
        st.families = {fam_wire.data(), static_cast<uint32_t>(fam_wire.size())};
        st.size = 18.0f;
        st.foreground = 0xff000000u;
        st.edging = GB_TEXT_EDGING_SUBPIXEL;
        gb_text_geometry geom{};
        geom.identity = 104;
        geom.width = 96;
        geom.height = 32;
        geom.pixel_width = 96;
        geom.pixel_height = 32;
        geom.stride = 96 * 4;
        geom.scale = 120;
        geom.background = 0xffffffffu;
        const char *txt = "Illumination";
        gb_bytes tb{reinterpret_cast<const uint8_t *>(txt),
                    static_cast<uint32_t>(std::strlen(txt))};
        uint32_t prefix = 0;
        CHECK(gb_text_prefix_size(&st, &prefix) == 0);
        std::vector<uint8_t> job(static_cast<size_t>(prefix) + tb.length);
        CHECK(gb_text_prefix_write(&st, tb.length, job.data(), prefix, &prefix) == 0);
        CHECK(gb_text_place(job.data(), &geom) == 0);
        CHECK(gb_text_place_subpixel(job.data(), GB_SUBPIXEL_HORIZONTAL_RGB) == 0);
        std::memcpy(job.data() + prefix, txt, tb.length);
        uint32_t unresolved = 0;
        CHECK(gb_renderer_execute(renderer, fd, cap, job.data(), static_cast<uint32_t>(job.size()),
                                  4, &unresolved) == 0);
        int32_t wire_sum = 0;
        CHECK(count_chromatic_fringe(mapped + GB_RENDER_CONTROL, 96, 32, 96 * 4, wire_sum) > 0);
        CHECK(gb_renderer_subpixel(renderer) == GB_SUBPIXEL_HORIZONTAL_RGB);

        CHECK(gb_text_place_subpixel(job.data(), GB_SUBPIXEL_NONE) == 0);
        CHECK(gb_renderer_execute(renderer, fd, cap, job.data(), static_cast<uint32_t>(job.size()),
                                  5, &unresolved) == 0);
        int32_t none_sum = 0;
        CHECK(count_chromatic_fringe(mapped + GB_RENDER_CONTROL, 96, 32, 96 * 4, none_sum) == 0);
        CHECK(gb_renderer_subpixel(renderer) == GB_SUBPIXEL_NONE);
    }

    CHECK(!gb_renderer_revalidate_fonts(renderer) && gb_renderer_font_reloads(renderer) == 0);
    munmap(mapped, cap);
    close(fd);
    gb_renderer_destroy(renderer);
}

static void run()
{
    verify_pq_exact_all_codes();
    verify_wide_gamut_and_hdr_colors();
    verify_subpixel_lcd_policy();
    gb_renderer_purge_caches();
    std::puts("typography_color_pq: 65536-code PQ16 + midpoint ties-to-even, F16 wide-gamut/HDR "
              "colors, and LCD subpixel opaque/translucent policy passed");
}
} // namespace suite_typography_color_pq

/* ---- 3. flow_render_test ------------------------------------------------- */
namespace suite_flow_render
{
struct content {
    gb_renderer *renderer;
    std::vector<std::vector<uint8_t>> jobs;
    size_t calls = 0;
};
static std::vector<uint8_t> job(uint64_t identity, float size, const char *text)
{
    gb_text_style style = gb_text_style_default();
    style.size = size;
    uint32_t prefix, text_size = static_cast<uint32_t>(std::strlen(text));
    CHECK(gb_text_prefix_size(&style, &prefix) == 0);
    std::vector<uint8_t> bytes(static_cast<size_t>(prefix) + text_size);
    CHECK(gb_text_prefix_write(&style, text_size, bytes.data(), prefix, &prefix) == 0);
    gb_text_geometry geometry = {0, identity, 800, 80, 1000, 100, 4000, 150, 0, 0};
    CHECK(gb_text_place(bytes.data(), &geometry) == 0);
    std::memcpy(bytes.data() + prefix, text, text_size);
    return bytes;
}
static int measure(void *opaque, size_t item, double main, double, gb_flow_measurement *result)
{
    auto *c = static_cast<content *>(opaque);
    ++c->calls;
    const auto &bytes = c->jobs[item];
    gb_text_measurement metrics;
    int r = gb_renderer_measure(c->renderer, bytes.data(), static_cast<uint32_t>(bytes.size()),
                                main, &metrics);
    if (!r) {
        CHECK(!metrics.unresolved);
        *result = {metrics.height, metrics.alphabetic, 0, INFINITY};
    }
    return r;
}
static void run()
{
    content c = {};
    CHECK(gb_renderer_create(&c.renderer, 1 << 24) == 0);
    c.jobs = {job(10, 16, "CPU 27%"), job(11, 21, "Memory 4.1 GiB"),
              job(12, 13, "A long music title that wraps after actual width allocation")};
    gb_flow_item items[3] = {};
    double minimum = 0, preferred = 0;
    for (size_t i = 0; i < 3; ++i) {
        gb_text_measurement m;
        CHECK(gb_renderer_measure(c.renderer, c.jobs[i].data(),
                                  static_cast<uint32_t>(c.jobs[i].size()),
                                  std::numeric_limits<double>::infinity(), &m) == 0 &&
              !m.unresolved);
        items[i].main = {m.minimum, m.maximum, INFINITY, 1, 1};
        items[i].align = GB_FLOW_BASELINE;
        minimum += m.minimum;
        preferred += m.maximum;
    }
    gb_flow_options options = {};
    options.main = (minimum + preferred) / 2 + 12;
    options.cross = INFINITY;
    options.gap = 6;
    size_t bytes;
    CHECK(gb_flow_scratch_size(3, &bytes) == 0);
    void *scratch = std::malloc(bytes);
    CHECK(scratch);
    gb_flow_box boxes[3];
    gb_flow_result result;
    CHECK(gb_flow_allocate(items, 3, &options, measure, &c, scratch, bytes, boxes, &result) == 0 &&
          result.lines == 1 && result.visible == 3 && c.calls == 3 &&
          std::abs(result.max_main - options.main) < 1e-8);
    double baseline = -1;
    for (size_t i = 0; i < 3; ++i) {
        gb_text_measurement m;
        CHECK(gb_renderer_measure(c.renderer, c.jobs[i].data(),
                                  static_cast<uint32_t>(c.jobs[i].size()), boxes[i].main_size,
                                  &m) == 0);
        CHECK(boxes[i].cross_size == m.height && boxes[i].main_size >= items[i].main.minimum);
        double absolute = boxes[i].cross + m.alphabetic;
        if (i)
            CHECK(std::abs(absolute - baseline) < 1e-8);
        baseline = absolute;
        gb_paragraph_metrics cached;
        CHECK(gb_renderer_metrics(c.renderer, 10 + i, &cached) == 0 && cached.builds == 3);
    }
    gb_flow_box old_boxes[3];
    std::memcpy(old_boxes, boxes, sizeof(boxes));
    gb_flow_result old = result;
    c.jobs[1].back() = 0xc0;
    CHECK(gb_flow_allocate(items, 3, &options, measure, &c, scratch, bytes, boxes, &result) < 0 &&
          !std::memcmp(old_boxes, boxes, sizeof(boxes)) &&
          !std::memcmp(&old, &result, sizeof(result)));
    std::free(scratch);
    gb_renderer_destroy(c.renderer);
    std::puts("font-driven flow: real intrinsic widths, constrained wrapping, logical metrics at "
              "fractional scale, shared paragraphs, baseline geometry and atomic failure passed");
    gb_renderer_purge_caches();
}
} // namespace suite_flow_render

/* ---- 4. box_render_test -------------------------------------------------- */
namespace suite_box_render
{
struct leaf {
    uint8_t *job;
    uint32_t length;
    const gb_box_style *style;
    gb_box_spacing spacing;
    gb_box_content intrinsic;
    gb_text_measurement measured;
};
struct scene {
    gb_renderer *renderer;
    leaf leaves[3];
    double basis[2];
};
static int measure(void *opaque, size_t index, double main, double, gb_flow_measurement *out)
{
    auto *sc = static_cast<scene *>(opaque);
    leaf *lf = &sc->leaves[index];
    double padding = lf->spacing.padding[1] + lf->spacing.padding[3];
    CHECK(main >= padding);
    int r = gb_renderer_measure(sc->renderer, lf->job, lf->length, main - padding, &lf->measured);
    if (r)
        return r;
    CHECK(!lf->measured.unresolved);
    double height = lf->measured.height;
    gb_box_content content{height, height, height};
    return gb_box_flow_measure_prepare(lf->style, false, sc->basis, &lf->spacing, content,
                                       lf->measured.alphabetic, out);
}
static void run()
{
    static const char text[] =
        "schema 1\n"
        "theme font_size=16 { (array)font_family \"Noto Sans\" }\n"
        "view main layout=row {\n"
        "    style gap=6 align=baseline { padding 4 8 }\n"
        "    text \"CPU 27%\" { style width=\"25%\" flex_shrink=0 { padding 1 2 } }\n"
        "    use memory { style padding=2 }\n"
        "    text \"A long music title that wraps after actual width allocation\" { style "
        "font_size=13 flex=1 min_width=\"10%\" max_width=\"60%\" min_height=min-content }\n"
        "}\n"
        "view memory type=text text=\"Memory 4.1 GiB\" { style font_size=19 flex_shrink=0 "
        "padding_left=9 }\n"
        "output view=main\n";
    gb_declarations *d = style_compile(text);
    gb_view_snapshot *snapshot = style_snapshot(d, "main");
    uint32_t theme = style_member(d, 0, "theme");
    gb_style_engine *engine = nullptr;
    gb_style_sheet *sheet = nullptr;
    gb_box_tree *tree = nullptr;
    CHECK(gb_style_engine_create(&engine, d, &theme, 1, 1 << 26) == 0 &&
          gb_style_sheet_prepare(engine, snapshot, &sheet, nullptr) == 0 &&
          gb_box_tree_prepare(sheet, 1 << 26, &tree, nullptr) == 0);
    gb_box_node root;
    CHECK(gb_box_tree_node(tree, 0, &root) == 0 && root.children == 3 && root.kind == GB_VIEW_ROW);
    const gb_box_style *parent = &gb_style_sheet_box_at(sheet, root.profile)->style;
    scene sc = {};
    CHECK(gb_renderer_create(&sc.renderer, 1 << 24) == 0);
    const gb_view_node *views = gb_view_topology_nodes(gb_style_sheet_topology(sheet));
    for (unsigned i = 0; i < 3; ++i) {
        gb_box_node node;
        CHECK(gb_box_tree_node(tree, gb_box_tree_child(tree, 0, i), &node) == 0 &&
              node.kind == GB_VIEW_TEXT);
        leaf *lf = &sc.leaves[i];
        lf->style = &gb_style_sheet_box_at(sheet, node.profile)->style;
        const gb_decl_node *definition =
            gb_declarations_node(d, gb_view_node_definition(&views[node.view]));
        gb_config_value value;
        CHECK(gb_config_get(gb_declarations_input(d), definition->literal.source, &value) == 0);
        const gb_text_style *typography =
            gb_typography_style(gb_style_sheet_typography(sheet, node.view));
        uint32_t prefix;
        CHECK(gb_text_prefix_size(typography, &prefix) == 0);
        lf->length = prefix + value.text.length;
        lf->job = static_cast<uint8_t *>(std::malloc(lf->length));
        CHECK(lf->job &&
              gb_text_prefix_write(typography, value.text.length, lf->job, prefix, &prefix) == 0);
        gb_text_geometry geometry{};
        geometry.identity = views[node.view].identity;
        geometry.width = 800;
        geometry.height = 120;
        geometry.pixel_width = 1000;
        geometry.pixel_height = 150;
        geometry.stride = 4000;
        geometry.scale = 150;
        CHECK(gb_text_place(lf->job, &geometry) == 0);
        std::memcpy(lf->job + prefix, value.text.data, value.text.length);
        gb_text_measurement metrics;
        CHECK(gb_renderer_measure(sc.renderer, lf->job, lf->length, HUGE_VAL, &metrics) == 0 &&
              !metrics.unresolved);
        lf->intrinsic = {metrics.minimum, metrics.maximum, metrics.maximum};
    }
    size_t bytes;
    CHECK(gb_flow_scratch_size(3, &bytes) == 0);
    void *scratch = std::malloc(bytes);
    CHECK(scratch);
    gb_flow_item items[3];
    gb_flow_box boxes[3];
    gb_flow_result result;
    for (unsigned scenario = 0; scenario < 2; ++scenario) {
        double border[] = {scenario ? 640.0 : 400.0, 120.0};
        gb_box_spacing spacing;
        gb_flow_options options;
        CHECK(gb_box_spacing_resolve(parent, border, &spacing) == 0 &&
              gb_box_flow_options_prepare(parent, false, border, &spacing, &options) == 0);
        sc.basis[0] = options.main;
        sc.basis[1] = options.cross;
        for (unsigned i = 0; i < 3; ++i) {
            leaf *lf = &sc.leaves[i];
            CHECK(gb_box_spacing_resolve(lf->style, sc.basis, &lf->spacing) == 0 &&
                  gb_box_flow_item_prepare(lf->style, parent, false, sc.basis, &lf->spacing,
                                           lf->intrinsic, &items[i]) == 0);
        }
        CHECK(gb_flow_allocate(items, 3, &options, measure, &sc, scratch, bytes, boxes, &result) ==
              0);
        CHECK(boxes[0].main_size == options.main / 4 && sc.leaves[1].spacing.padding[3] == 2);
        double baseline =
            boxes[0].cross + sc.leaves[0].spacing.padding[0] + sc.leaves[0].measured.alphabetic;
        for (unsigned i = 1; i < 3; ++i)
            CHECK(std::fabs(boxes[i].cross + sc.leaves[i].spacing.padding[0] +
                            sc.leaves[i].measured.alphabetic - baseline) < 1e-8);
        CHECK(boxes[2].cross_size == sc.leaves[2].measured.height &&
              boxes[2].main_size >= options.main / 10 &&
              boxes[2].main_size <= options.main * 0.6 + 1e-8 &&
              result.max_main <= options.main + 1e-8);
        gb_flow_box before[3];
        std::memcpy(before, boxes, sizeof(boxes));
        gb_flow_result previous = result;
        uint8_t saved = sc.leaves[1].job[sc.leaves[1].length - 1];
        sc.leaves[1].job[sc.leaves[1].length - 1] = 0xc0;
        CHECK(gb_flow_allocate(items, 3, &options, measure, &sc, scratch, bytes, boxes, &result) ==
                  -EILSEQ &&
              !std::memcmp(boxes, before, sizeof(boxes)) &&
              !std::memcmp(&result, &previous, sizeof(result)));
        sc.leaves[1].job[sc.leaves[1].length - 1] = saved;
        CHECK(gb_flow_allocate(items, 3, &options, measure, &sc, scratch, bytes, boxes, &result) ==
              0);
    }
    std::free(scratch);
    for (unsigned i = 0; i < 3; ++i)
        std::free(sc.leaves[i].job);
    gb_renderer_destroy(sc.renderer);
    gb_box_tree_release(tree);
    gb_style_sheet_release(sheet);
    gb_style_engine_destroy(&engine);
    gb_view_snapshot_release(snapshot);
    gb_declarations_destroy(&d);
    std::puts("configured font geometry: KDL, layer ranks, shared styles, compact box topology, "
              "percent/border-box constraints, baselines and atomic failure passed");
    gb_renderer_purge_caches();
}
} // namespace suite_box_render

/* ---- 5. geometry_render_test --------------------------------------------- */
namespace suite_geometry_render
{
struct text_job {
    uint8_t *bytes;
    uint32_t length;
    gb_text_run run;
};
struct content {
    text_job *jobs;
    uint64_t count, references;
};
static void acquire(void *owner)
{
    ++static_cast<content *>(owner)->references;
}
static void release(void *owner)
{
    auto *c = static_cast<content *>(owner);
    CHECK(c->references);
    --c->references;
}
static int item(const void *owner, uint64_t node, uint64_t, gb_paint_item *out)
{
    const auto *c = static_cast<const content *>(owner);
    CHECK(node < c->count && c->references);
    *out = {};
    out->background = node ? 0 : 0xff101010u;
    out->text = c->jobs[node].bytes ? &c->jobs[node].run : nullptr;
    return 0;
}
static void run()
{
    const char text[] =
        "schema 1\n"
        "theme font_size=16 { (array)font_family \"Noto Sans\" }\n"
        "view main layout=row {\n"
        "    style gap=6 align=baseline { padding 4 8 }\n"
        "    column {\n"
        "        style width=\"35%\" min_width=60 flex_shrink=0 padding=2 gap=3 "
        "align_self=baseline\n"
        "        text \"CPU 27%\" { style font_size=17 }\n"
        "        text \"Memory usage and available memory\" { style font_size=13 "
        "min_height=min-content }\n"
        "    }\n"
        "    text \"A long music title that wraps across the allocated remaining space\" { style "
        "flex=1 min_width=\"10%\" font_size=15 min_height=min-content }\n"
        "}\n"
        "output view=main\n";
    gb_declarations *d = style_compile(text);
    gb_view_snapshot *view = style_snapshot(d, "main");
    uint32_t theme = style_member(d, 0, "theme");
    gb_style_engine *styles = nullptr;
    gb_style_sheet *sheet = nullptr;
    gb_box_tree *tree = nullptr;
    CHECK(gb_style_engine_create(&styles, d, &theme, 1, 1 << 26) == 0 &&
          gb_style_sheet_prepare(styles, view, &sheet, nullptr) == 0 &&
          gb_box_tree_prepare(sheet, 1 << 26, &tree, nullptr) == 0);
    gb_layout_input input;
    gb_geometry_state *geometry = nullptr;
    CHECK(gb_box_tree_input(tree, &input) == 0 &&
          gb_geometry_state_create(&geometry, &input, 1 << 26) == 0);
    gb_renderer *renderer = nullptr;
    CHECK(gb_renderer_create(&renderer, 1 << 24) == 0);
    text_job *jobs =
        static_cast<text_job *>(std::calloc(static_cast<size_t>(input.count), sizeof(*jobs)));
    CHECK(jobs);
    const gb_view_node *nodes = gb_view_topology_nodes(gb_style_sheet_topology(sheet));
    for (uint64_t i = 0; i < input.count; ++i) {
        gb_layout_node node;
        CHECK(gb_layout_input_node(&input, i, &node) == 0);
        if (node.kind != GB_VIEW_TEXT)
            continue;
        const gb_decl_node *definition =
            gb_declarations_node(d, gb_view_node_definition(&nodes[node.source]));
        gb_config_value value;
        CHECK(gb_config_get(gb_declarations_input(d), definition->literal.source, &value) == 0);
        const gb_text_style *style =
            gb_typography_style(gb_style_sheet_typography(sheet, node.source));
        uint32_t prefix;
        CHECK(gb_text_profile_size(style, &prefix) == 0);
        jobs[i].length = prefix + value.text.length;
        jobs[i].bytes = static_cast<uint8_t *>(std::malloc(jobs[i].length));
        CHECK(jobs[i].bytes && gb_text_profile_write(style, jobs[i].bytes, prefix, &prefix) == 0);
        std::memcpy(jobs[i].bytes + prefix, value.text.data, value.text.length);
        jobs[i].run = {{jobs[i].bytes, prefix},
                       {jobs[i].bytes + prefix, value.text.length},
                       nodes[node.source].identity};
    }
    gb_geometry_frame *previous = nullptr;
    content cnt{jobs, input.count, 0};
    gb_paint_source paint_source{&cnt, acquire, release, item, false};
    const size_t arena_bytes = 1 << 20;
    int fd = memfd_create("nested-scene", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
    CHECK(fd >= 0 && ftruncate(fd, static_cast<off_t>(arena_bytes)) == 0);
    auto *pixels = static_cast<uint8_t *>(
        mmap(nullptr, arena_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    CHECK(pixels != MAP_FAILED);
    for (unsigned scenario = 0; scenario < 3; ++scenario) {
        double width = scenario == 1 ? 600 : 320;
        CHECK(gb_geometry_begin(geometry, nullptr, width, 160, GB_LAYOUT_SCALE_1X) == 0);
        for (;;) {
            gb_geometry_query query;
            int r = gb_geometry_progress(geometry, 32, &query);
            CHECK(r >= 0);
            if (r == 2)
                break;
            gb_geometry_frame *visible = gb_geometry_snapshot(geometry);
            CHECK(visible == previous);
            gb_geometry_frame_release(visible);
            if (r == 1) {
                CHECK(query.node < input.count && jobs[query.node].bytes);
                gb_text_measurement measured;
                CHECK(gb_renderer_measure_scene(renderer, 7, &jobs[query.node].run, 150,
                                                query.width, &measured) == 0 &&
                      !measured.unresolved);
                gb_geometry_measurement answer{};
                answer.content[0] = {measured.minimum, measured.maximum, measured.maximum};
                answer.content[1] = {measured.height, measured.height, measured.height};
                answer.baseline[1] = measured.alphabetic;
                CHECK(gb_geometry_answer(geometry, &query, &answer) == 0);
            }
        }
        gb_geometry_frame *frame = gb_geometry_snapshot(geometry);
        gb_geometry_box root, column, first, second, title;
        CHECK(gb_geometry_frame_box(frame, 0, &root) == 0 && root.width == width &&
              root.height == 160);
        CHECK(gb_geometry_frame_box(frame, 1, &column) == 0 &&
              std::fabs(column.width - (width - 16) * 0.35) < 1e-9);
        CHECK(gb_geometry_frame_box(frame, 2, &first) == 0 &&
              gb_geometry_frame_box(frame, 3, &second) == 0 &&
              gb_geometry_frame_box(frame, 4, &title) == 0);
        CHECK(first.x == column.x + 2 && second.x == first.x &&
              std::fabs(second.y - first.y - first.height - 3) < 1e-8);
        CHECK(std::fabs(first.width - column.width + 4) < 1e-8 &&
              title.x >= column.x + column.width + 6 - 1e-8);
        gb_text_measurement a, b;
        CHECK(
            gb_renderer_measure_scene(renderer, 7, &jobs[2].run, 150,
                                      first.width - first.padding[1] - first.padding[3], &a) == 0 &&
            gb_renderer_measure_scene(renderer, 7, &jobs[4].run, 150,
                                      title.width - title.padding[1] - title.padding[3], &b) == 0);
        CHECK(std::fabs(first.y + first.padding[0] + a.alphabetic - title.y - title.padding[0] -
                        b.alphabetic) < 1e-7);
        gb_paint_frame *paint = nullptr;
        CHECK(gb_paint_prepare(frame, &paint_source, 7, scenario + 1, 1 << 20, &paint, nullptr) ==
              0);
        gb_text_geometry target{};
        target.identity = 7;
        target.width = static_cast<uint32_t>(width);
        target.height = 160;
        target.pixel_width = static_cast<uint32_t>(width * 1.25);
        target.pixel_height = 200;
        target.scale = 150;
        target.stride = target.pixel_width * 4;
        uint32_t missing;
        uint64_t sequence = static_cast<uint64_t>(scenario) * 2 + 1;
        CHECK(gb_renderer_paint(renderer, fd, arena_bytes, &target, paint, sequence, &missing) ==
                  0 &&
              !missing && gb_render_observe(pixels) == sequence);
        const gb_geometry_box boxes[] = {first, second, title};
        for (unsigned i = 0; i < 3; ++i) {
            unsigned colored = 0;
            for (unsigned y = static_cast<unsigned>(std::ceil(boxes[i].y * 1.25));
                 y < static_cast<unsigned>(std::floor((boxes[i].y + boxes[i].height) * 1.25)) &&
                 y < 200;
                 ++y)
                for (unsigned x = static_cast<unsigned>(std::ceil(boxes[i].x * 1.25));
                     x < static_cast<unsigned>(std::floor((boxes[i].x + boxes[i].width) * 1.25)) &&
                     x < target.pixel_width;
                     ++x) {
                    uint32_t color;
                    std::memcpy(&color,
                                pixels + GB_RENDER_CONTROL +
                                    static_cast<size_t>(y) * target.stride + x * 4,
                                4);
                    colored += color != 0xff101010u;
                }
            CHECK(colored > 10);
        }
        gb_paragraph_metrics before, after;
        CHECK(gb_renderer_scene_metrics(renderer, 7, nodes[2].identity, &before) == 0 &&
              gb_renderer_paint(renderer, fd, arena_bytes, &target, paint, sequence + 1,
                                &missing) == 0 &&
              gb_renderer_scene_metrics(renderer, 7, nodes[2].identity, &after) == 0 &&
              before.builds == after.builds && before.relayouts == after.relayouts);
        gb_paint_frame_release(paint);
        CHECK(!cnt.references);
        gb_geometry_frame_release(previous);
        previous = frame;
    }
    gb_geometry_state_destroy(&geometry);
    gb_box_tree_release(tree);
    gb_style_sheet_release(sheet);
    gb_style_engine_destroy(&styles);
    gb_view_snapshot_release(view);
    gb_declarations_destroy(&d);
    gb_geometry_box root;
    CHECK(gb_geometry_frame_box(previous, 0, &root) == 0 && root.width == 320);
    gb_geometry_frame_release(previous);
    for (uint64_t i = 0; i < input.count; ++i)
        std::free(jobs[i].bytes);
    std::free(jobs);
    gb_renderer_destroy(renderer);
    CHECK(munmap(pixels, arena_bytes) == 0 && close(fd) == 0);
    std::puts("nested font geometry: mixed row/column constraints, wrapping, descendant baselines "
              "and prepared multi-paragraph pixels passed");
    gb_renderer_purge_caches();
}
} // namespace suite_geometry_render

/* ---- 6. paint_render_test ------------------------------------------------ */
namespace suite_paint_render
{
static uint32_t pixel(const uint8_t *pixels, uint32_t stride, unsigned x, unsigned y)
{
    uint32_t value;
    std::memcpy(&value, pixels + GB_RENDER_CONTROL + static_cast<size_t>(y) * stride + x * 4,
                sizeof(value));
    return value;
}
static void run()
{
    paint_layout layout;
    gb_geometry_frame *geometry = paint_geometry(&layout);
    paint_content content;
    content_init(&content, "");
    gb_paint_source source = content_source(&content);
    source.hit_test = true;
    gb_paint_frame *frame = nullptr;
    CHECK(gb_paint_prepare(geometry, &source, 12, 1, 1 << 20, &frame, nullptr) == 0);
    gb_text_geometry target{};
    target.identity = 12;
    target.width = 100;
    target.height = 40;
    target.pixel_width = 125;
    target.pixel_height = 50;
    target.stride = 512;
    target.scale = 150;
    const size_t capacity = 1 << 20;
    int fd = memfd_create("paint-test", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
    CHECK(fd >= 0 && ftruncate(fd, static_cast<off_t>(capacity)) == 0);
    auto *pixels =
        static_cast<uint8_t *>(mmap(nullptr, capacity, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    CHECK(pixels != MAP_FAILED);
    gb_renderer *renderer = nullptr;
    CHECK(gb_renderer_create(&renderer, capacity) == 0);
    uint32_t missing;
    CHECK(gb_renderer_paint(renderer, fd, capacity, &target, frame, 1, &missing) == 0 && !missing &&
          gb_render_observe(pixels) == 1);
    CHECK(pixel(pixels, 512, 20, 10) == 0xffff0000u && pixel(pixels, 512, 20, 35) == 0xff00ff00u &&
          pixel(pixels, 512, 70, 10) == 0xff0000ffu && pixel(pixels, 512, 70, 35) == 0xff0000ffu);
    for (unsigned y = 0; y < 50; ++y)
        for (unsigned x = 500; x < 512; ++x)
            CHECK(pixels[GB_RENDER_CONTROL + y * 512 + x] == 0);

    size_t pixel_bytes = 512 * 50;
    auto *fractional = static_cast<uint8_t *>(std::malloc(pixel_bytes));
    CHECK(fractional);
    for (unsigned variant = 6; variant <= 7; ++variant) {
        paint_layout fractional_layout;
        gb_geometry_frame *fractional_geometry =
            paint_geometry_variant(&fractional_layout, variant);
        gb_paint_frame *fractional_frame = nullptr;
        CHECK(gb_paint_prepare(fractional_geometry, &source, 12, variant, 1 << 20,
                               &fractional_frame, nullptr) == 0 &&
              gb_renderer_paint(renderer, fd, capacity, &target, fractional_frame, variant,
                                &missing) == 0);
        if (variant == 6)
            std::memcpy(fractional, pixels + GB_RENDER_CONTROL, pixel_bytes);
        else
            CHECK(!std::memcmp(fractional, pixels + GB_RENDER_CONTROL, pixel_bytes));
        gb_paint_frame_release(fractional_frame);
        gb_geometry_frame_release(fractional_geometry);
        CHECK(!fractional_layout.references);
    }
    std::free(fractional);
    gb_paragraph_metrics metrics;
    CHECK(gb_renderer_scene_metrics(renderer, 12, 3, &metrics) == 0);
    uint64_t builds = metrics.builds;
    CHECK(gb_renderer_paint(renderer, fd, capacity, &target, frame, 2, &missing) == 0 &&
          gb_renderer_scene_metrics(renderer, 12, 3, &metrics) == 0 && metrics.builds == builds);
    paint_content alpha;
    content_init(&alpha, "");
    alpha.backgrounds[2] = 0x80ffffffu;
    gb_paint_source alpha_source = content_source(&alpha);
    gb_paint_frame *alpha_frame = nullptr;
    CHECK(gb_paint_prepare(geometry, &alpha_source, 13, 1, 1 << 20, &alpha_frame, nullptr) == 0);
    target.identity = 13;
    CHECK(gb_renderer_paint(renderer, fd, capacity, &target, alpha_frame, 3, &missing) == 0);
    uint32_t gray = pixel(pixels, 512, 20, 10);
    CHECK((gray >> 24) == 255 && (gray & 255) >= 187 && (gray & 255) <= 189 &&
          ((gray >> 8) & 255) == (gray & 255) && ((gray >> 16) & 255) == (gray & 255));
    CHECK(gb_renderer_scene_metrics(renderer, 13, 3, &metrics) == 0 &&
          metrics.builds == builds + 3);
    gb_renderer_drop_scene(renderer, 13);
    CHECK(gb_renderer_scene_metrics(renderer, 13, 3, &metrics) == -ENOENT &&
          gb_renderer_scene_metrics(renderer, 12, 3, &metrics) == 0);
    paint_content unrenderable;
    content_init(&unrenderable, "hello");
    gb_put_u32(unrenderable.storage + 12, UINT32_C(0x7f7fffff));
    gb_paint_source wrong_source = content_source(&unrenderable);
    gb_paint_frame *wrong = nullptr;
    CHECK(gb_paint_prepare(geometry, &wrong_source, 13, 2, 1 << 20, &wrong, nullptr) == 0);
    size_t used = GB_RENDER_CONTROL + 512 * 50;
    auto *before = static_cast<uint8_t *>(std::malloc(used));
    CHECK(before);
    std::memcpy(before, pixels, used);
    missing = 777;
    CHECK(gb_renderer_paint(renderer, fd, capacity, &target, wrong, 4, &missing) == -ERANGE &&
          missing == 777 && !std::memcmp(before, pixels, used));
    target.scale = 0;
    CHECK(gb_renderer_paint(renderer, fd, capacity, &target, frame, 4, &missing) == -EINVAL &&
          !std::memcmp(before, pixels, used));
    target.scale = 150;
    target.identity = 12;
    gb_renderer *uncached = nullptr;
    CHECK(gb_renderer_create(&uncached, 1) == 0 &&
          gb_renderer_paint(uncached, fd, capacity, &target, frame, 8, &missing) == 0 && !missing &&
          gb_render_observe(pixels) == 8 &&
          gb_renderer_scene_metrics(uncached, 12, 3, &metrics) == -ENOENT &&
          pixel(pixels, 512, 20, 10) == 0xffff0000u);
    gb_renderer_destroy(uncached);
    target.scale = 120;
    target.pixel_width = 100;
    target.pixel_height = 40;
    target.stride = 400;
    CHECK(gb_renderer_paint(renderer, fd, capacity, &target, frame, 9, &missing) == 0 && !missing &&
          gb_renderer_scene_metrics(renderer, 12, 3, &metrics) == 0 && metrics.font_size == 12 &&
          pixel(pixels, 400, 20, 10) == 0xffff0000u);
    std::free(before);
    gb_paint_frame_release(wrong);
    gb_paint_frame_release(alpha_frame);
    gb_paint_frame_release(frame);
    gb_geometry_frame_release(geometry);
    CHECK(!layout.references);
    content_destroy(&unrenderable);
    content_destroy(&alpha);
    content_destroy(&content);
    gb_renderer_destroy(renderer);
    CHECK(munmap(pixels, capacity) == 0 && close(fd) == 0);
    std::puts("scene pixels: nested clip restoration, exact output scale, linear-light alpha, "
              "stride isolation, scoped paragraph reuse and failed-frame publication passed");
    gb_renderer_purge_caches();
}
} // namespace suite_paint_render

/* ---- 7. pixel_render_test ------------------------------------------------ */
namespace suite_pixel_render
{
struct content {
    gb_box_style style;
    gb_image_run run;
    unsigned references;
    gb_bytes provider{};
};
static void acquire(void *owner)
{
    auto *c = static_cast<content *>(owner);
    ++c->references;
    if (c->run.asset)
        gb_pixel_asset_acquire(c->run.asset);
}
static void release(void *owner)
{
    auto *c = static_cast<content *>(owner);
    CHECK(c->references);
    --c->references;
    if (c->run.asset)
        gb_pixel_asset_release(c->run.asset);
}
static const gb_box_style *style_cb(const void *owner, uint64_t index)
{
    CHECK(!index);
    return &static_cast<const content *>(owner)->style;
}
static int item(const void *owner, uint64_t node, uint64_t source, gb_paint_item *out)
{
    CHECK(!node && !source);
    const auto *c = static_cast<const content *>(owner);
    *out = {};
    if (c->provider.length)
        out->provider_subtree = c->provider;
    else
        out->image = &c->run;
    return 0;
}
static gb_paint_frame *make_frame(content *c, double width, double height)
{
    static const uint32_t zero = 0, one = 1;
    const uint8_t kind = c->provider.length ? GB_VIEW_PROVIDER : GB_VIEW_IMAGE;
    gb_layout_input input{};
    input.count = 1;
    input.sources = &zero;
    input.parents = &zero;
    input.offsets = &zero;
    input.children = &one;
    input.profiles = &zero;
    input.kinds = &kind;
    input.owner = c;
    input.style = style_cb;
    input.acquire = acquire;
    input.release = release;
    input.implicit = true;
    c->style = gb_box_style_default();
    gb_geometry_state *geometry = nullptr;
    CHECK(!gb_geometry_state_create(&geometry, &input, 1 << 20) &&
          !gb_geometry_begin(geometry, nullptr, width, height, GB_LAYOUT_SCALE_1X));
    for (;;) {
        gb_geometry_query q;
        int r = gb_geometry_progress(geometry, 16, &q);
        CHECK(r >= 0);
        if (r == 2)
            break;
        if (r == 1) {
            gb_geometry_measurement m{};
            m.content[0] = {0, width, width};
            m.content[1] = {0, height, height};
            CHECK(!gb_geometry_answer(geometry, &q, &m));
        }
    }
    gb_geometry_frame *g = gb_geometry_snapshot(geometry);
    gb_geometry_state_destroy(&geometry);
    gb_paint_source source{c, acquire, release, item, false};
    gb_paint_frame *f = nullptr;
    CHECK(!gb_paint_prepare(g, &source, 17, 1, 1 << 20, &f, nullptr));
    gb_geometry_frame_release(g);
    return f;
}
static gb_pixel_asset *make_asset(gb_pixel_pool *pool, uint32_t width, uint32_t height,
                                  const uint8_t *pixels)
{
    uint32_t n = width * height * 4;
    uint8_t header[44] = {};
    gb_put_u32(header, GB_PIXELS_MAGIC);
    gb_put_u32(header + 4, GB_PIXELS_RGBA8);
    gb_put_u64(header + 8, 44 + n);
    gb_put_u32(header + 16, 1);
    gb_put_u32(header + 24, width);
    gb_put_u32(header + 28, height);
    gb_put_u64(header + 32, 44);
    gb_pixel_asset *upload = nullptr, *a = nullptr;
    CHECK(!gb_pixel_upload_begin(pool, 44 + n, &upload) &&
          !gb_pixel_upload_append(upload, {header, 44}) &&
          !gb_pixel_upload_append(upload, {pixels, n}) &&
          !gb_pixel_upload_finish(&upload, &a, nullptr));
    return a;
}
static uint32_t pixel(const uint8_t *p, unsigned x, unsigned y)
{
    return gb_get_u32(p + GB_RENDER_CONTROL + y * 256 + x * 4);
}
static void draw(gb_renderer *renderer, int fd, gb_paint_frame *f, double width, double height,
                 uint32_t scale, uint64_t sequence)
{
    gb_text_geometry target{};
    target.identity = 17;
    target.width = static_cast<uint32_t>(width);
    target.height = static_cast<uint32_t>(height);
    target.pixel_width = static_cast<uint32_t>(std::ceil(width * scale / 120));
    target.pixel_height = static_cast<uint32_t>(std::ceil(height * scale / 120));
    target.stride = 256;
    target.scale = scale;
    target.background = 0xff000000u;
    uint32_t missing = 99;
    CHECK(!gb_renderer_paint(renderer, fd, 65536, &target, f, sequence, &missing) && !missing);
}
static void compare_provider_text(int fd, uint8_t *output)
{
    constexpr uint32_t count = 9001;
    const char text[] = "Q\xc3\xa9"
                        "\0"
                        "XY";
    gb_provider_node root{UINT32_MAX, 0, 0, 0, 64, 64, 0, 1, 0};
    std::vector<uint8_t> bytes(GB_PROVIDER_SUBTREE_HEADER + sizeof(root) +
                               count * sizeof(gb_provider_cmd) + sizeof(text));
    gb_put_u32(bytes.data(), GB_PROVIDER_SUBTREE_MAGIC);
    gb_put_u32(bytes.data() + 40, 1);
    gb_put_u32(bytes.data() + 44, count);
    gb_put_u32(bytes.data() + 48, sizeof(text));
    std::memcpy(bytes.data() + GB_PROVIDER_SUBTREE_HEADER, &root, sizeof(root));
    auto *commands = bytes.data() + GB_PROVIDER_SUBTREE_HEADER + sizeof(root);
    std::memcpy(commands + count * sizeof(gb_provider_cmd), text, sizeof(text));
    for (uint32_t i = 0; i < count; ++i) {
        gb_provider_cmd c{};
        c.kind = GB_PROV_CMD_TEXT | ((i / 17 % 32) << 8);
        c.radius = 7.0f + float(i / 5 % 3);
        c.x = float(i % 8) * 6.25f;
        c.y = float(i / 8 % 8) * 6.5f;
        c.w = 10.0f + float(i / 3 % 3);
        c.color = {i % 3 == 0 ? 1.f : .3f, i % 7 == 0 ? 1.f : .5f, .75f, 1.f};
        c.text_len = i / 67 % 2 ? 1 : sizeof(text) - 1;
        if (i == count - 1) {
            c = {};
            c.kind = GB_PROV_CMD_RECT;
            c.x = c.y = 60;
            c.w = c.h = 4;
            c.color = {1, 0, 0, 1};
        }
        std::memcpy(commands + i * sizeof(c), &c, sizeof(c));
    }
    content module{};
    module.provider = {bytes.data(), static_cast<uint32_t>(bytes.size())};
    auto *frame = make_frame(&module, 64, 64);
    gb_renderer *single = nullptr, *cached = nullptr;
    CHECK(!gb_renderer_create(&single, 128) && !gb_renderer_create(&cached, 65536));
    draw(single, fd, frame, 64, 64, 120, 1);
    std::vector<uint8_t> expected(output + GB_RENDER_CONTROL,
                                  output + GB_RENDER_CONTROL + 64 * 256);
    draw(cached, fd, frame, 64, 64, 120, 2);
    CHECK(!std::memcmp(expected.data(), output + GB_RENDER_CONTROL, expected.size()) &&
          pixel(output, 63, 63) == 0xffff0000);
    unsigned ink = 0;
    for (unsigned y = 0; y < 55; ++y)
        for (unsigned x = 0; x < 55; ++x)
            ink += pixel(output, x, y) != 0xff000000;
    CHECK(ink > 100);
    gb_renderer_destroy(cached);
    gb_renderer_destroy(single);
    gb_paint_frame_release(frame);
    CHECK(!module.references);
}
static void run()
{
    gb_pixel_pool *pool = nullptr;
    CHECK(!gb_pixel_pool_create(&pool, 1 << 20, 16));
    int fd = memfd_create("pixel-render", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
    CHECK(fd >= 0 && !ftruncate(fd, 65536));
    auto *output =
        static_cast<uint8_t *>(mmap(nullptr, 65536, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    CHECK(output != MAP_FAILED);
    gb_renderer *renderer = nullptr;
    CHECK(!gb_renderer_create(&renderer, 65536));
    // Two rounded ancestors, an unclipped descendant, a disjoint rectangular
    // child, then a sibling draw followed by a return to the original branch.
    gb_provider_node nodes[6]{};
    nodes[0] = {UINT32_MAX, 0, 0, 0, 32, 32, 12, 1, 0};
    nodes[1] = {0, 0, 0, 0, 32, 32, 0, 0, 0};
    nodes[2] = {1, 0, 4, 4, 12, 12, 6, 1, 0};
    nodes[3] = {1, 0, 20, 20, 4, 4, 0, 1, 0};
    nodes[4] = {3, 0, -20, -20, 12, 12, 0, 1, 0};
    nodes[5] = {2, 0, 0, 0, 12, 12, 0, 0, 0};
    gb_provider_cmd commands[4]{};
    const uint32_t order[] = {1, 5, 4, 5};
    const gb_linear_color colors[] = {{1, 0, 0, 1}, {0, 1, 0, 1}, {0, 0, 1, 1}, {0, 1, 0, 1}};
    for (unsigned j = 0; j < 4; ++j) {
        commands[j].node = order[j];
        commands[j].kind = GB_PROV_CMD_RECT;
        commands[j].w = 32;
        commands[j].h = 32;
        commands[j].color = colors[j];
    }
    uint8_t bytes[GB_PROVIDER_SUBTREE_HEADER + sizeof(nodes) + sizeof(commands)]{};
    gb_put_u32(bytes, GB_PROVIDER_SUBTREE_MAGIC);
    gb_put_u32(bytes + 40, 6);
    gb_put_u32(bytes + 44, 4);
    std::memcpy(bytes + GB_PROVIDER_SUBTREE_HEADER, nodes, sizeof(nodes));
    std::memcpy(bytes + GB_PROVIDER_SUBTREE_HEADER + sizeof(nodes), commands, sizeof(commands));
    content module{};
    module.provider = {bytes, sizeof(bytes)};
    auto *module_frame = make_frame(&module, 32, 32);
    draw(renderer, fd, module_frame, 32, 32, 120, 1);
    CHECK(pixel(output, 0, 0) == 0xff000000 && pixel(output, 16, 2) == 0xffff0000 &&
          pixel(output, 10, 10) == 0xff00ff00 && pixel(output, 4, 4) == 0xffff0000 &&
          pixel(output, 3, 12) == 0xffff0000);
    gb_paint_frame_release(module_frame);
    const uint8_t px_half_white[] = {255, 255, 255, 128};
    content c{};
    c.run = {make_asset(pool, 1, 1, px_half_white), 0};
    gb_paint_frame *f = make_frame(&c, 8, 8);
    const uint32_t scales[] = {120, 150, 180, 240};
    for (unsigned i = 0; i < 4; ++i) {
        draw(renderer, fd, f, 8, 8, scales[i], i + 1);
        uint32_t v = pixel(output, 3, 3), gray = v & 255;
        CHECK((v >> 24) == 255 && gray >= 187 && gray <= 189 && ((v >> 8) & 255) == gray &&
              ((v >> 16) & 255) == gray);
    }
    gb_pixel_metrics metrics;
    CHECK(!gb_renderer_pixel_metrics(renderer, &metrics) && metrics.conversions == 1 &&
          metrics.hits == 3 && metrics.entries == 1 && metrics.retained_bytes <= 65536);
    gb_paint_frame_release(f);
    CHECK(!c.references);
    gb_renderer_drop_pixels(renderer, c.run.asset);
    gb_pixel_asset_release(c.run.asset);
    const uint8_t px_bleed[] = {255, 0, 0, 0, 255, 255, 255, 255};
    c.run.asset = make_asset(pool, 2, 1, px_bleed);
    f = make_frame(&c, 20, 10);
    draw(renderer, fd, f, 20, 10, 120, 5);
    for (unsigned x = 0; x < 20; ++x) {
        uint32_t p = pixel(output, x, 4), gray = p & 255;
        CHECK(((p >> 8) & 255) == gray && ((p >> 16) & 255) == gray);
    }
    gb_paint_frame_release(f);
    gb_renderer_drop_pixels(renderer, c.run.asset);
    gb_pixel_asset_release(c.run.asset);
    uint8_t checker[64 * 64 * 4];
    for (unsigned y = 0; y < 64; ++y)
        for (unsigned x = 0; x < 64; ++x) {
            size_t at = (y * 64 + x) * 4;
            std::memset(checker + at, (x + y) % 2 ? 255 : 0, 3);
            checker[at + 3] = 255;
        }
    c.run.asset = make_asset(pool, 64, 64, checker);
    f = make_frame(&c, 1, 1);
    draw(renderer, fd, f, 1, 1, 120, 6);
    uint32_t gray = pixel(output, 0, 0) & 255;
    CHECK(gray >= 187 && gray <= 189);
    uint8_t reference[256];
    std::memcpy(reference, output + GB_RENDER_CONTROL, sizeof(reference));
    gb_renderer *uncached = nullptr;
    CHECK(!gb_renderer_create(&uncached, 1));
    draw(uncached, fd, f, 1, 1, 120, 7);
    CHECK(!std::memcmp(reference, output + GB_RENDER_CONTROL, sizeof(reference)) &&
          !gb_renderer_pixel_metrics(uncached, &metrics) && !metrics.entries &&
          metrics.conversions == 1);
    gb_renderer_destroy(uncached);

    gb_pixel_metrics before;
    CHECK(!gb_renderer_pixel_metrics(renderer, &before));
    content other{};
    other.run = {make_asset(pool, 64, 64, checker), 0};
    gb_paint_frame *other_frame = make_frame(&other, 1, 1);
    draw(renderer, fd, other_frame, 1, 1, 120, 9);
    draw(renderer, fd, f, 1, 1, 120, 10);
    CHECK(!gb_renderer_pixel_metrics(renderer, &metrics) &&
          metrics.conversions == before.conversions + 2 && metrics.entries == 1 &&
          metrics.retained_bytes <= 65536 &&
          !std::memcmp(reference, output + GB_RENDER_CONTROL, sizeof(reference)));
    gb_paint_frame_release(other_frame);
    CHECK(!other.references);
    gb_pixel_asset_release(other.run.asset);

    paint_layout text_layout;
    gb_geometry_frame *text_geometry = paint_geometry(&text_layout);
    char text[8193];
    std::memset(text, 'x', sizeof(text) - 1);
    text[sizeof(text) - 1] = 0;
    paint_content words;
    content_init(&words, text);
    gb_paint_source text_source = content_source(&words);
    gb_paint_frame *text_frame = nullptr;
    CHECK(!gb_paint_prepare(text_geometry, &text_source, 18, 1, 1 << 20, &text_frame, nullptr));
    gb_geometry_frame_release(text_geometry);
    gb_text_geometry text_target{};
    text_target.identity = 18;
    text_target.width = 100;
    text_target.height = 40;
    text_target.pixel_width = 100;
    text_target.pixel_height = 40;
    text_target.stride = 512;
    text_target.scale = 120;
    uint32_t missing;
    CHECK(!gb_renderer_paint(renderer, fd, 65536, &text_target, text_frame, 11, &missing) &&
          !missing && !gb_renderer_pixel_metrics(renderer, &metrics) && !metrics.entries);
    uint8_t padding[252];
    std::memcpy(padding, output + GB_RENDER_CONTROL + 4, sizeof(padding));
    before = metrics;
    draw(renderer, fd, f, 1, 1, 120, 12);
    CHECK(!gb_renderer_pixel_metrics(renderer, &metrics) &&
          metrics.conversions == before.conversions + 1 && metrics.entries == 1 &&
          metrics.retained_bytes <= 65536 &&
          !std::memcmp(padding, output + GB_RENDER_CONTROL + 4, sizeof(padding)));
    gb_paint_frame_release(text_frame);
    CHECK(!text_layout.references && !words.references);
    content_destroy(&words);

    gb_pixel_asset_release(c.run.asset);
    gb_pixel_pool_release(pool);
    draw(renderer, fd, f, 1, 1, 120, 13);
    CHECK(!std::memcmp(reference, output + GB_RENDER_CONTROL, 4) &&
          !std::memcmp(padding, output + GB_RENDER_CONTROL + 4, sizeof(padding)));
    gb_paint_frame_release(f);
    CHECK(!c.references);
    gb_renderer_drop_pixels(renderer, c.run.asset);
    CHECK(!gb_renderer_pixel_metrics(renderer, &metrics) && !metrics.entries);
    gb_renderer_destroy(renderer);
    compare_provider_text(fd, output);
    CHECK(!munmap(output, 65536) && !close(fd));
    {
        constexpr size_t cap = 4u << 20;
        int mfd = memfd_create("mip-prune-test", MFD_CLOEXEC | MFD_ALLOW_SEALING);
        CHECK(mfd >= 0 && !ftruncate(mfd, cap));
        auto *buf =
            static_cast<uint8_t *>(mmap(nullptr, cap, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0));
        CHECK(buf != MAP_FAILED);
        gb_pixel_pool *big_pool = nullptr;
        CHECK(!gb_pixel_pool_create(&big_pool, 16u << 20, 8));
        std::vector<uint8_t> art(768u * 768u * 4u);
        for (uint32_t y = 0; y < 768u; ++y)
            for (uint32_t x = 0; x < 768u; ++x) {
                size_t o = (static_cast<size_t>(y) * 768u + x) * 4u;
                art[o + 0] = static_cast<uint8_t>((x * 37u + y * 13u) & 255u);
                art[o + 1] = static_cast<uint8_t>(((x ^ y) * 5u) & 255u);
                art[o + 2] = ((x + y) & 1u) ? 255u : 17u;
                art[o + 3] = (x % 7u == 0u) ? 180u : 255u;
            }
        content ac{};
        ac.run = {make_asset(big_pool, 768, 768, art.data()), 0};
        gb_renderer *ref_r = nullptr, *opt_r = nullptr;
        CHECK(!gb_renderer_create(&ref_r, 32u << 20) && !gb_renderer_create(&opt_r, 32u << 20));
        auto paint_at = [&](gb_renderer *r, uint32_t lw, uint32_t lh, uint32_t sc, uint64_t seq) {
            gb_paint_frame *pf = make_frame(&ac, lw, lh);
            gb_text_geometry t{};
            t.identity = 17;
            t.width = lw;
            t.height = lh;
            t.pixel_width = lw * sc / 120u;
            t.pixel_height = lh * sc / 120u;
            t.stride = t.pixel_width * 4u;
            t.scale = sc;
            t.background = 0xff101820u;
            uint32_t miss = 99;
            CHECK(!gb_renderer_paint(r, mfd, cap, &t, pf, seq, &miss) && !miss);
            gb_paint_frame_release(pf);
            return static_cast<size_t>(t.stride) * t.pixel_height;
        };
        /* Force ref_r to cache full unpruned 768x768 root_shift=0 first. */
        (void)paint_at(ref_r, 600, 600, 120, 1);
        gb_pixel_metrics ref_m{}, opt_m{};
        CHECK(!gb_renderer_pixel_metrics(ref_r, &ref_m) && ref_m.retained_bytes > 8500000u);

        size_t n40 = paint_at(ref_r, 20, 20, 240, 2);
        std::vector<uint8_t> ref40(buf + GB_RENDER_CONTROL, buf + GB_RENDER_CONTROL + n40);
        size_t n112 = paint_at(ref_r, 56, 56, 240, 3);
        std::vector<uint8_t> ref112(buf + GB_RENDER_CONTROL, buf + GB_RENDER_CONTROL + n112);

        /* opt_r caches root_shift=3 (96x96 = 96 KiB F16 pyramid instead of 6.14 MiB). */
        CHECK(paint_at(opt_r, 20, 20, 240, 4) == n40 &&
              !std::memcmp(ref40.data(), buf + GB_RENDER_CONTROL, n40) &&
              !gb_renderer_pixel_metrics(opt_r, &opt_m) && opt_m.entries == 1 &&
              opt_m.conversions == 1 && opt_m.retained_bytes < 2500000u);

        /* Opening popup (112x112) upgrades opt_r in-place to root_shift=2 (192x192). */
        CHECK(paint_at(opt_r, 56, 56, 240, 5) == n112 &&
              !std::memcmp(ref112.data(), buf + GB_RENDER_CONTROL, n112) &&
              !gb_renderer_pixel_metrics(opt_r, &opt_m) && opt_m.entries == 1 &&
              opt_m.conversions == 2 && opt_m.retained_bytes < 2800000u);

        /* Subsequent bar icon draw hits the upgraded 192x192 cache entry bit-identically. */
        CHECK(paint_at(opt_r, 20, 20, 240, 6) == n40 &&
              !std::memcmp(ref40.data(), buf + GB_RENDER_CONTROL, n40) &&
              !gb_renderer_pixel_metrics(opt_r, &opt_m) && opt_m.hits == 1 &&
              opt_m.conversions == 2);

        gb_renderer_destroy(ref_r);
        gb_renderer_destroy(opt_r);
        gb_pixel_asset_release(ac.run.asset);
        gb_pixel_pool_release(big_pool);
        CHECK(!munmap(buf, cap) && !close(mfd));
    }
    std::puts(
        "pixel rendering: linear-light alpha/mipmaps, transparent color rejection, "
        "dyadic mip-root pruning, multi-scale cache reuse and retained source lifetimes passed");
    gb_renderer_purge_caches();
}
} // namespace suite_pixel_render

/* ---- 8. scene_service_render_test ---------------------------------------- */
namespace suite_scene_service_render
{
struct test_service {
    gb_renderer *renderer = nullptr;
    gb_render_service *service = nullptr;
    int arena = -1;
    uint8_t *pixels = nullptr;
    uint64_t sequence = 0;
};
static gb_render_result command(test_service *t, const uint8_t *bytes, uint32_t size, int fd)
{
    gb_render_result result;
    gb_render_service_execute(t->service, t->arena, 1 << 20, bytes, size, fd, ++t->sequence,
                              &result);
    if (fd >= 0)
        CHECK(close(fd) == 0);
    CHECK(result.sequence == t->sequence);
    int hit = gb_render_service_resource(t->service);
    CHECK((hit >= 0) == ((result.flags & GB_RENDER_HIT_IMAGE) != 0));
    if (hit >= 0) {
        CHECK(!result.error && gb_get_u32(bytes) == GB_RENDER_SCENE_FRAME);
        gb_hit_context expected{};
        expected.scene = result.scene;
        expected.geometry = result.hit_geometry;
        expected.sources = 5;
        expected.boxes = 5;
        expected.width = gb_get_u32(bytes + 32);
        expected.height = gb_get_u32(bytes + 36);
        gb_hit_image *map = nullptr;
        uint64_t source;
        CHECK(gb_hit_image_map(&map, hit, &expected, 1 << 20) == 0 &&
              gb_hit_image_query(map, 80, 5, &source) == 1 && source == 4);
        gb_hit_image_release(map);
    }
    return result;
}
static gb_render_result meta(test_service *t, uint32_t operation, uint64_t scene, uint64_t revision,
                             int fd)
{
    uint8_t bytes[GB_RENDER_META_BYTES];
    CHECK(gb_render_scene_meta(bytes, operation, scene, revision) == 0);
    return command(t, bytes, sizeof(bytes), fd);
}
static gb_render_result draw(test_service *t, uint64_t scene, uint64_t revision)
{
    gb_text_geometry target{};
    target.identity = scene;
    target.width = 100;
    target.height = 40;
    target.pixel_width = 125;
    target.pixel_height = 50;
    target.stride = 512;
    target.scale = 150;
    uint8_t bytes[GB_RENDER_FRAME_BYTES];
    CHECK(gb_render_scene_frame(bytes, &target, revision) == 0);
    return command(t, bytes, sizeof(bytes), -1);
}
static gb_cursor_rect text_cursor(test_service *t, uint64_t identity, gb_bytes sample,
                                  uint32_t units, uint32_t byte, uint32_t caret16)
{
    uint8_t request[GB_RENDER_FRAME_BYTES + 8 + GB_PREEDIT_HEADER + GB_PREEDIT_RUN + 16] = {};
    uint32_t length = 8 + GB_PREEDIT_HEADER + GB_PREEDIT_RUN + sample.length;
    CHECK(sample.length <= 16);
    gb_text_geometry target{};
    target.identity = 17;
    target.width = 100;
    target.height = 40;
    target.pixel_width = 125;
    target.pixel_height = 50;
    target.stride = 512;
    target.scale = 150;
    CHECK(!gb_render_scene_frame(request, &target, 1));
    gb_put_u32(request + 4, GB_RENDER_FRAME_BYTES + length);
    gb_render_frame_anchor(request, {identity, 1, 0}, 1);
    uint8_t *p = request + GB_RENDER_FRAME_BYTES;
    gb_put_u64(p, 3);
    p += 8;
    gb_put_u32(p, GB_PREEDIT_MAGIC);
    gb_put_u32(p + 4, length - 8);
    gb_put_u32(p + 8, sample.length);
    gb_put_u32(p + 12, 1);
    gb_put_u32(p + 16, byte);
    gb_put_u32(p + 20, byte);
    gb_put_u32(p + 24, caret16);
    gb_put_u32(p + 28, caret16);
    gb_put_u32(p + 32, sample.length);
    gb_put_u32(p + 36, units);
    std::memcpy(p + 44, sample.data, sample.length);
    gb_render_result r = command(t, request, GB_RENDER_FRAME_BYTES + length, -1);
    CHECK(!r.error && r.positions.length == 24);
    return gb_cursor_rect_read(r.positions.data + 8);
}
static void compose_frame(test_service *t, uint64_t identity)
{
    enum { per = 8 + GB_PREEDIT_HEADER + GB_PREEDIT_RUN + 1 };
    uint8_t bytes[GB_RENDER_FRAME_BYTES + 2 * per] = {}, ordinary[GB_RENDER_REPLY_BYTES];
    gb_text_geometry target{};
    target.identity = 17;
    target.width = 100;
    target.height = 40;
    target.pixel_width = 125;
    target.pixel_height = 50;
    target.stride = 512;
    target.scale = 150;
    CHECK(!gb_render_scene_frame(bytes, &target, 1));
    gb_put_u32(bytes + 4, sizeof(bytes));
    gb_render_frame_anchor(bytes, {identity, 1, 0}, 2);
    for (unsigned i = 0; i < 2; ++i) {
        uint8_t *p = bytes + GB_RENDER_FRAME_BYTES + i * per;
        gb_put_u64(p, i + 1);
        p += 8;
        gb_put_u32(p, GB_PREEDIT_MAGIC);
        gb_put_u32(p + 4, per - 8);
        gb_put_u32(p + 8, 1);
        gb_put_u32(p + 12, 1);
        gb_put_u32(p + 16, 1);
        gb_put_u32(p + 20, 1);
        gb_put_u32(p + 24, 1);
        gb_put_u32(p + 28, 1);
        gb_put_u32(p + 32, 1);
        gb_put_u32(p + 36, 1);
        gb_put_u32(p + 40, i ? GB_PREEDIT_SELECTION : GB_PREEDIT_ERROR);
        p[44] = static_cast<uint8_t>('A' + i);
    }
    uint8_t original[512 * 50];
    std::memcpy(original, t->pixels + GB_RENDER_CONTROL, sizeof(original));
    gb_render_result rendered = command(t, bytes, sizeof(bytes), -1), decoded;
    CHECK(!rendered.error && (rendered.flags & GB_RENDER_CARET) &&
          (rendered.flags & GB_RENDER_REGIONS));
    gb_bytes reply = gb_render_service_reply(t->service, &rendered, ordinary);
    CHECK(!gb_render_result_read(reply.data, reply.length, t->sequence, &decoded) &&
          (decoded.flags & GB_RENDER_REGIONS) &&
          reply.length == GB_RENDER_REPLY_BYTES + 16 + 48 + decoded.input_regions.length +
                              decoded.opaque_regions.length + GB_RENDER_REGIONS_FOOTER_BYTES &&
          decoded.cursor.width > 0 && decoded.cursor.height > 0 &&
          gb_get_u64(decoded.positions.data) == 1 && gb_get_u64(decoded.positions.data + 24) == 2);
    gb_cursor_rect a = gb_cursor_rect_read(decoded.positions.data + 8),
                   b = gb_cursor_rect_read(decoded.positions.data + 32);
    CHECK(a.x >= decoded.cursor.x && b.x >= a.x && a.height && b.height);
    uint8_t positions[48];
    std::memcpy(positions, decoded.positions.data, sizeof(positions));
    uint32_t caret_bytes = GB_RENDER_REPLY_BYTES + 16 + sizeof(positions);
    for (unsigned extra = 0; extra <= 4; extra += 4) {
        gb_render_service_reply_limit(t->service, caret_bytes + extra);
        gb_render_frame_bases(bytes, t->sequence, t->sequence);
        rendered = command(t, bytes, sizeof(bytes), -1);
        reply = gb_render_service_reply(t->service, &rendered, ordinary);
        CHECK(!rendered.error && reply.length == caret_bytes + extra &&
              !gb_render_result_read(reply.data, reply.length, t->sequence, &decoded) &&
              decoded.damage.count == (extra ? 0u : static_cast<uint32_t>(GB_DAMAGE_FULL)) &&
              decoded.positions.length == sizeof(positions) &&
              !std::memcmp(decoded.positions.data, positions, sizeof(positions)));
    }
    gb_render_service_reply_limit(t->service, UINT32_MAX);
    CHECK(std::memcmp(original, t->pixels + GB_RENDER_CONTROL, sizeof(original)));
    uint64_t last = t->sequence;
    gb_put_u64(bytes + GB_RENDER_FRAME_BYTES + per, 1);
    rendered = command(t, bytes, sizeof(bytes), -1);
    CHECK(rendered.error == -EPROTO && gb_render_observe(t->pixels) == last);
    CHECK(!draw(t, 17, 1).error &&
          !std::memcmp(original, t->pixels + GB_RENDER_CONTROL, sizeof(original)));
    gb_bytes rtl = GB_BYTES_LITERAL("אבג");
    gb_cursor_rect r0 = text_cursor(t, identity, rtl, 3, 0, 0),
                   r1 = text_cursor(t, identity, rtl, 3, 2, 1),
                   r2 = text_cursor(t, identity, rtl, 3, 4, 2);
    CHECK(r0.height && r1.height && r2.height && r0.x > r1.x && r1.x > r2.x);
    gb_bytes marks = GB_BYTES_LITERAL("e\xcc\x81x");
    r0 = text_cursor(t, identity, marks, 3, 0, 0);
    r1 = text_cursor(t, identity, marks, 3, 1, 1);
    CHECK(r0.height && !std::memcmp(&r0, &r1, sizeof(r0)) &&
          gb_render_service_layouts(t->service) == 1);
    CHECK(!draw(t, 17, 1).error &&
          !std::memcmp(original, t->pixels + GB_RENDER_CONTROL, sizeof(original)));
}
static int prepare_image(const gb_scene_image_source *source, uint64_t scene, uint64_t revision)
{
    int fd;
    CHECK(gb_scene_image_prepare(&fd, source, scene, revision, 1 << 20, nullptr) == 0);
    return fd;
}
static void recreate(test_service *t, size_t scene_bytes, size_t work_bytes)
{
    gb_render_service_destroy(t->service);
    t->service = nullptr;
    CHECK(gb_render_service_create(&t->service, t->renderer, scene_bytes, work_bytes) == 0);
}
static void run()
{
    test_service t;
    CHECK(gb_renderer_create(&t.renderer, 1 << 20) == 0);
    t.arena = memfd_create("scene-service", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
    CHECK(t.arena >= 0 && ftruncate(t.arena, 1 << 20) == 0);
    t.pixels = static_cast<uint8_t *>(
        mmap(nullptr, 1 << 20, PROT_READ | PROT_WRITE, MAP_SHARED, t.arena, 0));
    CHECK(t.pixels != MAP_FAILED);
    paint_layout layout;
    gb_geometry_frame *geometry = paint_geometry(&layout);
    scene_content content = make_scene_content();
    gb_scene_image_source source = scene_source(geometry, &content);
    source.hit_test = true;
    recreate(&t, 1 << 20, 1 << 24);
    size_t baseline = gb_render_service_scene_bytes(t.service);
    CHECK(!meta(&t, GB_RENDER_SCENE_LOAD, 17, 1, prepare_image(&source, 17, 1)).error);
    size_t single_scene = gb_render_service_scene_bytes(t.service);
    {
        uint8_t mcmd[GB_RENDER_MEASURE_BYTES], ordinary[GB_RENDER_REPLY_BYTES];
        gb_render_result mres, decoded;
        CHECK(gb_render_scene_measure(mcmd, 17, 1, 240, 260, 150) == 0);
        gb_render_service_execute(t.service, -1, 0, mcmd, sizeof(mcmd), -1, ++t.sequence, &mres);
        gb_bytes mreply = gb_render_service_reply(t.service, &mres, ordinary);
        CHECK(!mres.error && mreply.length == GB_RENDER_REPLY_BYTES &&
              !gb_render_result_read(mreply.data, mreply.length, t.sequence, &decoded));
        uint32_t mw = 0, mh = 0;
        gb_render_measure_unpack(decoded.node, &mw, &mh);
        CHECK(mw == 100 && mh == 40 && gb_render_service_layouts(t.service) == 1);
        CHECK(gb_render_scene_measure(mcmd, 17, 1, 80, 30, 150) == 0);
        gb_render_service_execute(t.service, -1, 0, mcmd, sizeof(mcmd), -1, ++t.sequence, &mres);
        gb_render_measure_unpack(mres.node, &mw, &mh);
        CHECK(!mres.error && mw == 80 && mh == 30 && gb_render_service_layouts(t.service) == 2);
        CHECK(gb_render_scene_measure(mcmd, 999, 1, 240, 260, 150) == 0);
        gb_render_service_execute(t.service, -1, 0, mcmd, sizeof(mcmd), -1, ++t.sequence, &mres);
        CHECK(mres.error == -ENOENT);
        CHECK(gb_render_scene_measure(mcmd, 17, 99, 240, 260, 150) == 0);
        gb_render_service_execute(t.service, -1, 0, mcmd, sizeof(mcmd), -1, ++t.sequence, &mres);
        CHECK(mres.error == -ESTALE);
        CHECK(!meta(&t, GB_RENDER_SCENE_DROP, 17, 1, -1).error);
        recreate(&t, 1 << 20, 1 << 24);
        CHECK(!meta(&t, GB_RENDER_SCENE_LOAD, 17, 1, prepare_image(&source, 17, 1)).error);
    }
    gb_render_result result = draw(&t, 17, 1);
    CHECK(!result.error && !result.unresolved && gb_render_observe(t.pixels) == result.sequence);
    size_t single_work = gb_render_service_workspace_bytes(t.service);
    CHECK(single_work > 4096 && gb_render_service_layouts(t.service) == 1);
    CHECK(!draw(&t, 17, 1).error && gb_render_service_layouts(t.service) == 1);
    compose_frame(&t, content.identities[0]);
    CHECK(!meta(&t, GB_RENDER_SCENE_DROP, 17, 1, -1).error &&
          gb_render_service_scene_bytes(t.service) == baseline &&
          !gb_render_service_workspace_bytes(t.service));

    size_t tight = 125 * 50 * 8 + single_work + 4096;
    recreate(&t, 1 << 20, tight);
    for (uint64_t scene = 17; scene <= 18; ++scene) {
        CHECK(!meta(&t, GB_RENDER_SCENE_LOAD, scene, 1, prepare_image(&source, scene, 1)).error);
        result = draw(&t, scene, 1);
        CHECK(!result.error && gb_render_observe(t.pixels) == result.sequence &&
              gb_render_service_workspace_bytes(t.service) <= tight - 125 * 50 * 8);
    }
    CHECK(gb_render_service_reclaims(t.service) > 0 && gb_render_service_layouts(t.service) == 2);
    CHECK(!draw(&t, 17, 1).error && gb_render_service_layouts(t.service) == 2);
    for (uint64_t scene = 19; scene < 40; ++scene) {
        CHECK(!meta(&t, GB_RENDER_SCENE_LOAD, scene, 1, prepare_image(&source, scene, 1)).error);
        CHECK(!draw(&t, scene, 1).error);
    }
    uint64_t layouts = gb_render_service_layouts(t.service);
    CHECK(!draw(&t, 17, 1).error && gb_render_service_layouts(t.service) == layouts + 1);
    uint64_t saved_sequence = gb_render_observe(t.pixels);
    uint8_t saved_pixels[GB_RENDER_CONTROL + 512 * 50];
    std::memcpy(saved_pixels, t.pixels, sizeof(saved_pixels));
    auto wide = static_cast<uint32_t>((tight / 16) * 4 / 5);
    gb_text_geometry crowded{};
    crowded.identity = 17;
    crowded.width = wide;
    crowded.height = 1;
    crowded.pixel_width = (wide * 150 + 119) / 120;
    crowded.pixel_height = 2;
    crowded.scale = 150;
    crowded.stride = crowded.pixel_width * 4;
    uint8_t crowded_command[GB_RENDER_FRAME_BYTES];
    CHECK(gb_render_scene_frame(crowded_command, &crowded, 1) == 0);
    result = command(&t, crowded_command, sizeof(crowded_command), -1);
    CHECK(result.error == -ENOSPC && gb_render_observe(t.pixels) == saved_sequence &&
          !std::memcmp(saved_pixels, t.pixels, sizeof(saved_pixels)) &&
          !gb_render_service_workspace_bytes(t.service));
    CHECK(!draw(&t, 17, 1).error);
    for (uint64_t scene = 17; scene < 40; ++scene)
        CHECK(!meta(&t, GB_RENDER_SCENE_DROP, scene, 1, -1).error);
    CHECK(gb_render_service_scene_bytes(t.service) == baseline &&
          !gb_render_service_workspace_bytes(t.service));

    recreate(&t, single_scene, 1 << 24);
    CHECK(!meta(&t, GB_RENDER_SCENE_LOAD, 17, 1, prepare_image(&source, 17, 1)).error &&
          !draw(&t, 17, 1).error);
    uint64_t published = gb_render_observe(t.pixels);
    result = meta(&t, GB_RENDER_SCENE_LOAD, 17, 2, prepare_image(&source, 17, 2));
    CHECK(result.error == -ENOSPC && gb_render_observe(t.pixels) == published &&
          !draw(&t, 17, 1).error);
    CHECK(!meta(&t, GB_RENDER_SCENE_DROP, 17, 1, -1).error);

    recreate(&t, 1 << 20, 1);
    CHECK(!meta(&t, GB_RENDER_SCENE_LOAD, 17, 1, prepare_image(&source, 17, 1)).error);
    published = gb_render_observe(t.pixels);
    CHECK(draw(&t, 17, 1).error == -ENOSPC && gb_render_observe(t.pixels) == published &&
          !gb_render_service_workspace_bytes(t.service));
    CHECK(!meta(&t, GB_RENDER_SCENE_ABORT, 17, 1, -1).error &&
          meta(&t, GB_RENDER_SCENE_LOAD, 17, 1, prepare_image(&source, 17, 1)).error == -ESTALE);
    CHECK(!meta(&t, GB_RENDER_SCENE_DROP, 17, 1, -1).error);
    gb_render_service_destroy(t.service);
    gb_renderer_destroy(t.renderer);
    gb_geometry_frame_release(geometry);
    CHECK(!layout.references && munmap(t.pixels, 1 << 20) == 0 && close(t.arena) == 0);
    std::puts(
        "scene service: real font rendering, cached frames, aggregate quotas, in-pass "
        "geometry/paint reclamation, required-image retention and complete retirement passed");
    gb_renderer_purge_caches();
}
} // namespace suite_scene_service_render

/* ---- 9. scene_pixel_render_test ------------------------------------------ */
namespace suite_scene_pixel_render
{
struct fixture {
    gb_renderer *renderer = nullptr;
    gb_render_service *service = nullptr;
    int arena = -1;
    uint8_t *output = nullptr;
    uint64_t sequence = 0;
};
static gb_render_result execute(fixture *f, const uint8_t *bytes, uint32_t length, int resource)
{
    gb_render_result result;
    gb_render_service_execute(f->service, f->arena, 65536, bytes, length, resource, ++f->sequence,
                              &result);
    uint32_t expected_flags =
        (!result.error && length >= 4 && gb_get_u32(bytes) == GB_RENDER_SCENE_FRAME)
            ? GB_RENDER_REGIONS
            : 0u;
    CHECK(result.sequence == f->sequence && result.flags == expected_flags &&
          gb_render_service_resource(f->service) == -1);
    return result;
}
static int pixels(fixture *f, uint32_t command, uint64_t resource, gb_pixel_asset *asset)
{
    uint8_t bytes[GB_RENDER_META_BYTES];
    CHECK(!gb_render_pixels_meta(bytes, command, resource));
    gb_render_result result = execute(f, bytes, sizeof(bytes), gb_pixel_asset_fd(asset));
    CHECK(result.scene == resource && !result.revision);
    return result.error;
}
static int scene(fixture *f, uint32_t command, uint64_t identity, uint64_t revision,
                 const gb_scene_image_source *source)
{
    int fd = -1;
    uint8_t bytes[GB_RENDER_META_BYTES];
    CHECK(!gb_render_scene_meta(bytes, command, identity, revision));
    if (source)
        CHECK(!gb_scene_image_prepare(&fd, source, identity, revision, 1 << 20, nullptr));
    gb_render_result result = execute(f, bytes, sizeof(bytes), fd);
    if (fd >= 0)
        CHECK(!close(fd));
    return result.error;
}
static void draw(fixture *f, uint64_t identity, uint64_t revision, gb_raster_scale scale,
                 uint32_t first, uint32_t second)
{
    gb_text_geometry target{};
    target.identity = identity;
    target.width = 24;
    target.height = 16;
    target.pixel_width = static_cast<uint32_t>(std::ceil(24 * gb_scale_factor(scale)));
    target.pixel_height = static_cast<uint32_t>(std::ceil(16 * gb_scale_factor(scale)));
    target.stride = 256;
    target.scale = scale;
    uint8_t bytes[GB_RENDER_FRAME_BYTES];
    CHECK(!gb_render_scene_frame(bytes, &target, revision));
    gb_render_result result = execute(f, bytes, sizeof(bytes), -1);
    CHECK(!result.error && !result.unresolved && gb_render_observe(f->output) == result.sequence);
    double factor = gb_scale_factor(scale);
    auto x = static_cast<unsigned>(4 * factor);
    auto x2 = static_cast<unsigned>(12 * factor);
    auto y = static_cast<unsigned>(4 * factor);
    CHECK(gb_get_u32(f->output + GB_RENDER_CONTROL + y * 256 + x * 4) == first &&
          gb_get_u32(f->output + GB_RENDER_CONTROL + y * 256 + x2 * 4) == second);
}
static void automatic_selection(fixture *f, gb_pixel_pool *pool)
{
    const uint32_t widths[] = {16, 8, 16, 32}, heights[] = {16, 8, 16, 16};
    const uint8_t colors[][4] = {
        {0, 255, 0, 255}, {255, 0, 0, 255}, {255, 0, 255, 255}, {0, 0, 255, 255}};
    uint8_t header[GB_PIXELS_HEADER + 4 * GB_PIXELS_RECORD] = {};
    gb_put_u32(header, GB_PIXELS_MAGIC);
    gb_put_u32(header + 4, GB_PIXELS_RGBA8);
    gb_put_u32(header + 16, 4);
    uint64_t bytes = sizeof(header);
    for (uint32_t i = 0; i < 4; ++i) {
        uint8_t *entry = header + GB_PIXELS_HEADER + i * GB_PIXELS_RECORD;
        gb_put_u32(entry, widths[i]);
        gb_put_u32(entry + 4, heights[i]);
        gb_put_u64(entry + 8, bytes);
        gb_put_u32(entry + 16, i * 3);
        bytes += widths[i] * heights[i] * 4;
    }
    gb_put_u64(header + 8, bytes);
    gb_pixel_asset *upload = nullptr, *asset = nullptr;
    CHECK(!gb_pixel_upload_begin(pool, bytes, &upload) &&
          !gb_pixel_upload_append(upload, {header, sizeof(header)}));
    for (uint32_t i = 0; i < 4; ++i)
        for (uint32_t j = 0; j < widths[i] * heights[i]; ++j)
            CHECK(!gb_pixel_upload_append(upload, {colors[i], 4}));
    CHECK(!gb_pixel_upload_finish(&upload, &asset, nullptr) &&
          !pixels(f, GB_RENDER_PIXELS_LOAD, 600, asset));
    gb_pixel_asset_release(asset);
    pixel_scene_content content{};
    content.references[0] = {600, GB_PIXEL_AUTO};
    content.references[1] = {600, 2};
    gb_scene_image_source source = pixel_scene_source(&content);
    CHECK(!scene(f, GB_RENDER_SCENE_LOAD, 65, 1, &source));
    draw(f, 65, 1, 120, 0xffff0000u, 0xffff00ffu);
    draw(f, 65, 1, gb_scale_from_factor(1.0000000000000002), 0xff00ff00u, 0xffff00ffu);
    draw(f, 65, 1, 150, 0xff00ff00u, 0xffff00ffu);
    draw(f, 65, 1, 180, 0xff00ff00u, 0xffff00ffu);
    draw(f, 65, 1, 240, 0xff00ff00u, 0xffff00ffu);
    draw(f, 65, 1, 120, 0xffff0000u, 0xffff00ffu);
    CHECK(!scene(f, GB_RENDER_SCENE_DROP, 65, 1, nullptr) &&
          !pixels(f, GB_RENDER_PIXELS_DROP, 600, nullptr));
}
static void run()
{
    fixture f;
    CHECK(!gb_renderer_create(&f.renderer, 1 << 20) &&
          !gb_render_service_create(&f.service, f.renderer, 1 << 20, 1 << 20));
    f.arena = memfd_create("scene-pixel-output", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    CHECK(f.arena >= 0 && !ftruncate(f.arena, 65536));
    f.output = static_cast<uint8_t *>(
        mmap(nullptr, 65536, PROT_READ | PROT_WRITE, MAP_SHARED, f.arena, 0));
    CHECK(f.output != MAP_FAILED);
    gb_pixel_pool *pool = nullptr;
    CHECK(!gb_pixel_pool_create(&pool, 1 << 20, 8));
    gb_pixel_asset *asset = pixel_scene_asset(pool);
    pixel_scene_content content{};
    content.references[0] = {123, 0};
    content.references[1] = {123, 1};
    gb_scene_image_source source = pixel_scene_source(&content);
    size_t baseline = gb_render_service_scene_bytes(f.service);
    CHECK(scene(&f, GB_RENDER_SCENE_LOAD, 17, 1, &source) == -ENOENT &&
          gb_render_service_scene_bytes(f.service) == baseline);
    CHECK(!pixels(&f, GB_RENDER_PIXELS_LOAD, 123, asset));
    size_t resource_bytes = gb_render_service_scene_bytes(f.service);
    CHECK(resource_bytes > baseline && pixels(&f, GB_RENDER_PIXELS_LOAD, 123, asset) == -EEXIST &&
          gb_render_service_scene_bytes(f.service) == resource_bytes &&
          pixels(&f, GB_RENDER_PIXELS_DROP, 124, nullptr) == -ENOENT);
    uint8_t corrupt[100];
    CHECK(pread(gb_pixel_asset_fd(asset), corrupt, sizeof(corrupt), 0) == sizeof(corrupt));
    corrupt[20] = 1;
    int bad = memfd_create("corrupt-scene-pixel", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    CHECK(bad >= 0 && write(bad, corrupt, sizeof(corrupt)) == sizeof(corrupt) &&
          !fcntl(bad, F_ADD_SEALS, F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL));
    uint8_t invalid[GB_RENDER_META_BYTES];
    CHECK(!gb_render_pixels_meta(invalid, GB_RENDER_PIXELS_LOAD, 124) &&
          execute(&f, invalid, sizeof(invalid), bad).error == -EPROTO && !close(bad) &&
          gb_render_service_scene_bytes(f.service) == resource_bytes &&
          execute(&f, invalid, sizeof(invalid), -1).error == -EPROTO);
    gb_put_u64(invalid + 16, 1);
    CHECK(execute(&f, invalid, sizeof(invalid), gb_pixel_asset_fd(asset)).error == -EPROTO);
    CHECK(!scene(&f, GB_RENDER_SCENE_LOAD, 17, 1, &source));
    size_t complete_bytes = gb_render_service_scene_bytes(f.service);
    const uint32_t scales[] = {120, 150, 180, 240};
    for (unsigned i = 0; i < 4; ++i)
        draw(&f, 17, 1, scales[i], 0xffff0000u, 0xff00ff00u);
    gb_pixel_metrics metrics;
    CHECK(!gb_renderer_pixel_metrics(f.renderer, &metrics) && metrics.conversions == 2 &&
          metrics.entries == 2);
    uint8_t saved[GB_RENDER_CONTROL + 32 * 256];
    std::memcpy(saved, f.output, sizeof(saved));
    content.references[1].resource = 124;
    CHECK(scene(&f, GB_RENDER_SCENE_LOAD, 17, 2, &source) == -ENOENT &&
          gb_render_service_scene_bytes(f.service) == complete_bytes &&
          !std::memcmp(saved, f.output, sizeof(saved)));
    content.references[1] = {123, 3};
    CHECK(scene(&f, GB_RENDER_SCENE_LOAD, 17, 2, &source) == -ERANGE &&
          gb_render_service_scene_bytes(f.service) == complete_bytes);
    content.references[1].representation = 1;
    CHECK(!scene(&f, GB_RENDER_SCENE_LOAD, 18, 1, &source));
    draw(&f, 18, 1, 180, 0xffff0000u, 0xff00ff00u);
    CHECK(!scene(&f, GB_RENDER_SCENE_LOAD, 17, 2, &source));
    draw(&f, 17, 2, 150, 0xffff0000u, 0xff00ff00u);
    CHECK(!gb_renderer_pixel_metrics(f.renderer, &metrics) && metrics.conversions == 2);
    content.references[1].representation = 2;
    CHECK(!scene(&f, GB_RENDER_SCENE_LOAD, 17, 3, &source) &&
          !pixels(&f, GB_RENDER_PIXELS_DROP, 123, nullptr));
    gb_pixel_asset_release(asset);
    gb_pixel_pool_release(pool);
    draw(&f, 18, 1, 240, 0xffff0000u, 0xff00ff00u);
    draw(&f, 17, 3, 120, 0xffff0000u, 0xff0000ffu);
    CHECK(scene(&f, GB_RENDER_SCENE_LOAD, 19, 1, &source) == -ENOENT);
    CHECK(!scene(&f, GB_RENDER_SCENE_DROP, 17, 3, nullptr) &&
          !scene(&f, GB_RENDER_SCENE_DROP, 18, 1, nullptr));
    gb_render_service_destroy(f.service);
    CHECK(!gb_renderer_pixel_metrics(f.renderer, &metrics) && !metrics.entries);

    CHECK(!gb_render_service_create(&f.service, f.renderer, complete_bytes, 1 << 20) &&
          !gb_pixel_pool_create(&pool, 1 << 20, 8));
    asset = pixel_scene_asset(pool);
    content.references[1].representation = 1;
    CHECK(!pixels(&f, GB_RENDER_PIXELS_LOAD, 223, asset));
    content.references[0].resource = content.references[1].resource = 223;
    CHECK(!scene(&f, GB_RENDER_SCENE_LOAD, 27, 1, &source));
    draw(&f, 27, 1, 150, 0xffff0000u, 0xff00ff00u);
    CHECK(pixels(&f, GB_RENDER_PIXELS_LOAD, 224, asset) == -ENOSPC &&
          !pixels(&f, GB_RENDER_PIXELS_DROP, 223, nullptr));
    draw(&f, 27, 1, 150, 0xffff0000u, 0xff00ff00u);
    CHECK(pixels(&f, GB_RENDER_PIXELS_LOAD, 224, asset) == -ENOSPC &&
          !scene(&f, GB_RENDER_SCENE_DROP, 27, 1, nullptr) &&
          !pixels(&f, GB_RENDER_PIXELS_LOAD, 224, asset) &&
          !pixels(&f, GB_RENDER_PIXELS_DROP, 224, nullptr) &&
          gb_render_service_scene_bytes(f.service) == baseline);
    content.references[0] = content.references[1] = {};
    CHECK(!scene(&f, GB_RENDER_SCENE_LOAD, 28, 1, &source));
    draw(&f, 28, 1, 180, 0, 0);
    CHECK(!scene(&f, GB_RENDER_SCENE_DROP, 28, 1, nullptr) &&
          gb_render_service_scene_bytes(f.service) == baseline);
    gb_pixel_asset_release(asset);
    gb_pixel_pool_release(pool);
    gb_render_service_destroy(f.service);
    CHECK(!gb_render_service_create(&f.service, f.renderer, 1 << 20, 1 << 20) &&
          !gb_pixel_pool_create(&pool, 1 << 20, 8));
    automatic_selection(&f, pool);
    gb_render_service_destroy(f.service);
    gb_pixel_pool_release(pool);
    gb_renderer_destroy(f.renderer);
    CHECK(!munmap(f.output, 65536) && !close(f.arena));
    std::puts("scene pixel service: real multiscale raster, cross-scene cache reuse, "
              "transactional binding, resource retirement and quota recovery passed");
    gb_renderer_purge_caches();
}
} // namespace suite_scene_pixel_render

/* ---- 10. scene_wave1_render_test (software) ------------------------------ */
namespace suite_scene_wave1_sw
{
static void put_f32_le(uint8_t *p, float v)
{
    uint32_t bits;
    std::memcpy(&bits, &v, sizeof(bits));
    gb_put_u32(p, bits);
}
static size_t build_gwp1_badge(uint8_t *buf, float r_col, float g_col, float b_col)
{
    std::memset(buf, 0, 256);
    gb_put_u32(buf + 0, GB_PROVIDER_SUBTREE_MAGIC);
    put_f32_le(buf + 8, 28.0f);
    put_f32_le(buf + 12, 36.0f);
    put_f32_le(buf + 16, 48.0f);
    put_f32_le(buf + 20, 16.0f);
    put_f32_le(buf + 24, 20.0f);
    put_f32_le(buf + 28, 24.0f);
    gb_put_u32(buf + 40, 1);
    gb_put_u32(buf + 44, 2);
    gb_put_u32(buf + 48, 0);
    gb_provider_node node{};
    node.parent = UINT32_MAX;
    node.width = 36.0f;
    node.height = 20.0f;
    node.radius = 5.0f;
    node.clip = 1;
    std::memcpy(buf + GB_PROVIDER_SUBTREE_HEADER, &node, sizeof(node));
    gb_provider_cmd cmds[2]{};
    cmds[0].node = 0;
    cmds[0].kind = GB_PROV_CMD_RECT;
    cmds[0].w = 36.0f;
    cmds[0].h = 20.0f;
    cmds[0].radius = 5.0f;
    cmds[0].color = {r_col, g_col, b_col, 1.0f};
    cmds[1].node = 0;
    cmds[1].kind = GB_PROV_CMD_LINE;
    cmds[1].x = 4.0f;
    cmds[1].y = 10.0f;
    cmds[1].w = 32.0f;
    cmds[1].h = 10.0f;
    cmds[1].stroke_width = 2.0f;
    cmds[1].color = {1.0f, 1.0f, 1.0f, 0.9f};
    std::memcpy(buf + GB_PROVIDER_SUBTREE_HEADER + sizeof(node), cmds, sizeof(cmds));
    return GB_PROVIDER_SUBTREE_HEADER + sizeof(node) + sizeof(cmds);
}
static gb_view_snapshot *make_snapshot(gb_declarations *d, const char *name,
                                       gb_epoch_allocator *epochs)
{
    uint32_t source = style_member(d, style_member(d, 0, "views"), name), view = 0;
    while (view < gb_declarations_view_count(d) && gb_declarations_view(d, view)->source != source)
        ++view;
    CHECK(view < gb_declarations_view_count(d));
    gb_view_program *p = nullptr;
    CHECK(gb_view_program_create(&p, d, 1 << 26, nullptr) == 0);
    uint32_t ns = gb_view_program_sources(p);
    CHECK(ns <= 8);
    gb_view_input inputs[8]{};
    for (uint32_t i = 0; i < ns; ++i)
        inputs[i].owner = 77;
    gb_view_state *state = nullptr;
    CHECK(gb_view_state_create(&state, p, view, epochs, 1 << 26) == 0);
    CHECK(gb_view_state_begin(state, ns ? inputs : nullptr, ns) == 0);
    int r;
    do {
        r = gb_view_state_progress(state, 10000);
    } while (!r);
    CHECK(r == 1);
    gb_view_snapshot *s = gb_view_state_snapshot(state);
    gb_view_state_destroy(&state);
    gb_view_program_release(p);
    return s;
}
static int build_scene_fd(const char *kdl_src, uint64_t scene_id, uint64_t rev,
                          const uint8_t *prov_blob, uint32_t prov_len, uint64_t prov_view,
                          gb_text_anchor *out_anchor = nullptr, uint64_t follower_view = UINT64_MAX,
                          uint64_t target_view = UINT64_MAX)
{
    gb_epoch_allocator ep{};
    gb_epoch_init(&ep, 1);
    gb_declarations *decl = style_compile(kdl_src);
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
    if (follower_view != UINT64_MAX)
        CHECK(gb_presentation_set_follower_target(ps, follower_view, target_view) == 1);
    if (prov_blob && prov_len) {
        gb_bytes pspan{prov_blob, prov_len};
        CHECK(gb_presentation_set_provider_subtree(ps, prov_view, pspan) == 0);
    }
    CHECK(gb_presentation_begin(ps, vsnap) == 0);
    while (!gb_presentation_progress(ps, 256)) {
    }
    gb_presentation_snapshot *psnap = gb_presentation_capture(ps);
    if (out_anchor)
        *out_anchor = gb_presentation_anchor(psnap);
    gb_scene_image_source isrc = gb_presentation_image_source(psnap);
    int fd = -1;
    CHECK(gb_scene_image_prepare(&fd, &isrc, scene_id, rev, 1 << 22, nullptr) == 0);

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
static void format_step_scene(char *buf, size_t cap, unsigned step)
{
    const char *card_bg = (step % 2 == 0) ? "#2b59c3" : "oklch(0.62 0.19 35)";
    const char *shadow_c = (step == 2) ? "rgba(255, 60, 20, 0.70)" : "rgba(0, 0, 0, 0.65)";
    unsigned radius = (step >= 4) ? 12 : 7;
    unsigned scroll_y = (step * 11) % 30;
    const char *ov_opacity = (step == 3) ? "0.65" : "0.90";
    int n = std::snprintf(
        buf, cap,
        "schema 1\n"
        "provider w module=w.wasm\n"
        "view main layout=grid {\n"
        "    style column_gap=10 padding=8 background=\"#141820\" { columns 84 \"1fr\" 92 }\n"
        "    overlay {\n"
        "        style height=48 border_radius=%u background=\"%s\" {\n"
        "            box_shadow {\n"
        "                - x=3 y=5 blur=10 spread=2 color=\"%s\"\n"
        "                - x=0 y=2 blur=4 spread=1 inset=#true color=\"rgba(255,255,255,0.35)\"\n"
        "            }\n"
        "        }\n"
        "        text \"Card%u\" { style foreground=\"#ffffff\" margin_left=6 align_self=center }\n"
        "        row {\n"
        "            style width=24 height=16 border_radius=4 opacity=%s "
        "background=\"linear-gradient(90deg, #ff5500, #ffcc00)\" align_self=end\n"
        "            (array)children\n"
        "        }\n"
        "    }\n"
        "    scroll {\n"
        "        style height=48 scroll_y=%u border_radius=8 border_width=2 "
        "border_color=\"#4a608a\" background=\"#1d2432\" padding=4\n"
        "        text \"Row Alpha 01\" { style height=22 foreground=\"#d8e2f0\" }\n"
        "        text \"Row Beta 02\" { style height=22 foreground=\"#90e0ef\" }\n"
        "        text \"Row Gamma 03\" { style height=22 foreground=\"#ffb703\" }\n"
        "    }\n"
        "    column {\n"
        "        style height=48 row_gap=4\n"
        "        provider w\n"
        "        text OverflowingLongStatusLabel { style width=84 height=18 overflow=ellipsis "
        "foreground=\"#e0fbfc\" }\n"
        "    }\n"
        "}\n"
        "output view=main\n",
        radius, card_bg, shadow_c, step, ov_opacity, scroll_y);
    CHECK(n > 0 && static_cast<size_t>(n) < cap);
}
static void test_software_partial_damage_parity()
{
    const uint32_t w = 320, h = 68, stride = w * 4;
    const size_t arena_cap = GB_RENDER_CONTROL + static_cast<size_t>(stride) * h + 4096;
    const uint32_t modes[] = {GB_REDRAW_BOX,     GB_REDRAW_LAYER,      GB_REDRAW_HYBRID,
                              GB_REDRAW_TILES,   GB_REDRAW_COPY_RECTS, GB_REDRAW_DRAW_RECTS,
                              GB_REDRAW_ADAPTIVE};

    for (uint32_t mode : modes) {
        gb_renderer *r_full = nullptr, *r_part = nullptr;
        gb_render_service *s_full = nullptr, *s_part = nullptr;
        CHECK(gb_renderer_create(&r_full, 16 << 20) == 0 &&
              gb_renderer_create(&r_part, 16 << 20) == 0);
        CHECK(gb_render_service_create(&s_full, r_full, 8 << 20, 16 << 20) == 0 &&
              gb_render_service_create(&s_part, r_part, 8 << 20, 16 << 20) == 0);
        gb_render_service_damage_mode(s_full, GB_REDRAW_FULL);
        gb_render_service_damage_mode(s_part, mode);

        int fd_full = memfd_create("sw-full", MFD_CLOEXEC);
        int fd_part = memfd_create("sw-part", MFD_CLOEXEC);
        CHECK(fd_full >= 0 && fd_part >= 0 &&
              ftruncate(fd_full, static_cast<off_t>(arena_cap)) == 0 &&
              ftruncate(fd_part, static_cast<off_t>(arena_cap)) == 0);
        auto *px_full = static_cast<uint8_t *>(
            mmap(nullptr, arena_cap, PROT_READ | PROT_WRITE, MAP_SHARED, fd_full, 0));
        auto *px_part = static_cast<uint8_t *>(
            mmap(nullptr, arena_cap, PROT_READ | PROT_WRITE, MAP_SHARED, fd_part, 0));
        CHECK(px_full != MAP_FAILED && px_part != MAP_FAILED);

        uint64_t seq_full = 0, seq_part = 0, prev_part = 0;
        for (unsigned step = 0; step < 6; ++step) {
            char kdl[2048];
            format_step_scene(kdl, sizeof(kdl), step);
            uint8_t gwp[256];
            size_t glen = build_gwp1_badge(gwp, step % 2 ? 0.8f : 0.2f, 0.4f, 0.9f);
            int sfd1 = build_scene_fd(kdl, 55, step + 1, gwp, static_cast<uint32_t>(glen), 9);
            int sfd2 = fcntl(sfd1, F_DUPFD_CLOEXEC, 0);
            CHECK(sfd2 >= 0);

            uint8_t load_cmd[GB_RENDER_META_BYTES];
            CHECK(gb_render_scene_meta(load_cmd, GB_RENDER_SCENE_LOAD, 55, step + 1) == 0);
            gb_render_result res{};
            gb_render_service_execute(s_full, fd_full, arena_cap, load_cmd, sizeof(load_cmd), sfd1,
                                      ++seq_full, &res);
            CHECK(res.error == 0);
            gb_render_service_execute(s_part, fd_part, arena_cap, load_cmd, sizeof(load_cmd), sfd2,
                                      ++seq_part, &res);
            CHECK(res.error == 0);
            close(sfd1);
            close(sfd2);

            std::memset(px_full + GB_RENDER_CONTROL, 0xaa, static_cast<size_t>(stride) * h);
            gb_text_geometry target{};
            target.identity = 55;
            target.width = w;
            target.height = h;
            target.pixel_width = w;
            target.pixel_height = h;
            target.stride = stride;
            target.scale = 120;
            target.background = 0xff141820u;

            uint8_t fcmd[GB_RENDER_FRAME_BYTES];
            CHECK(gb_render_scene_frame(fcmd, &target, step + 1) == 0);
            gb_render_service_execute(s_full, fd_full, arena_cap, fcmd, sizeof(fcmd), -1,
                                      ++seq_full, &res);
            CHECK(res.error == 0);

            CHECK(gb_render_scene_frame(fcmd, &target, step + 1) == 0);
            gb_render_frame_bases(fcmd, prev_part, prev_part);
            uint64_t cur_seq = ++seq_part;
            gb_render_service_execute(s_part, fd_part, arena_cap, fcmd, sizeof(fcmd), -1, cur_seq,
                                      &res);
            CHECK(res.error == 0);
            prev_part = cur_seq;

            CHECK(std::memcmp(px_full + GB_RENDER_CONTROL, px_part + GB_RENDER_CONTROL,
                              static_cast<size_t>(stride) * h) == 0);
        }
        munmap(px_full, arena_cap);
        munmap(px_part, arena_cap);
        close(fd_full);
        close(fd_part);
        gb_render_service_destroy(s_full);
        gb_render_service_destroy(s_part);
        gb_renderer_destroy(r_full);
        gb_renderer_destroy(r_part);
    }
}
static void test_terminal_console_spans_zero_seam()
{
    gb_column_spec cols[] = {{GB_BYTES_LITERAL("row"), {}, GB_VALUE_U64, false},
                             {GB_BYTES_LITERAL("start_col"), {}, GB_VALUE_U64, false},
                             {GB_BYTES_LITERAL("end_col"), {}, GB_VALUE_U64, false},
                             {GB_BYTES_LITERAL("text"), {}, GB_VALUE_TEXT, false},
                             {GB_BYTES_LITERAL("fg"), {}, GB_VALUE_TEXT, false},
                             {GB_BYTES_LITERAL("bg"), {}, GB_VALUE_TEXT, false},
                             {GB_BYTES_LITERAL("bold"), {}, GB_VALUE_BOOL, false},
                             {GB_BYTES_LITERAL("italic"), {}, GB_VALUE_BOOL, false},
                             {GB_BYTES_LITERAL("underline"), {}, GB_VALUE_BOOL, false},
                             {GB_BYTES_LITERAL("dim"), {}, GB_VALUE_BOOL, false},
                             {GB_BYTES_LITERAL("has_bg"), {}, GB_VALUE_BOOL, false}};
    uint32_t tbytes = (6 + 7 + 7) + (6 + 7 + 7) + (7 + 7 + 7);
    uint32_t mlen = 0;
    CHECK(gb_model_size(cols, 11, 3, tbytes, &mlen) == 0);
    auto *mbuf = static_cast<uint8_t *>(std::malloc(mlen));
    CHECK(mbuf != nullptr);
    gb_model_writer mw{};
    gb_write_column mf[11]{};
    CHECK(gb_model_write_begin(&mw, mbuf, mlen, cols, mf, 11, 3, tbytes, 1, 1) == 0);
    CHECK(gb_model_write_id(&mw, 0, 0) == 0 && gb_model_write_u64(&mw, 0, 0, 0) == 0 &&
          gb_model_write_u64(&mw, 0, 1, 0) == 0 && gb_model_write_u64(&mw, 0, 2, 6) == 0 &&
          gb_model_write_text(&mw, 0, 3, GB_BYTES_LITERAL("      ")) == 0 &&
          gb_model_write_text(&mw, 0, 4, GB_BYTES_LITERAL("#ffffff")) == 0 &&
          gb_model_write_text(&mw, 0, 5, GB_BYTES_LITERAL("#ff0000")) == 0 &&
          gb_model_write_bool(&mw, 0, 6, false) == 0 &&
          gb_model_write_bool(&mw, 0, 7, false) == 0 &&
          gb_model_write_bool(&mw, 0, 8, false) == 0 &&
          gb_model_write_bool(&mw, 0, 9, false) == 0 && gb_model_write_bool(&mw, 0, 10, true) == 0);
    CHECK(gb_model_write_id(&mw, 1, 1) == 0 && gb_model_write_u64(&mw, 1, 0, 0) == 0 &&
          gb_model_write_u64(&mw, 1, 1, 6) == 0 && gb_model_write_u64(&mw, 1, 2, 12) == 0 &&
          gb_model_write_text(&mw, 1, 3, GB_BYTES_LITERAL("      ")) == 0 &&
          gb_model_write_text(&mw, 1, 4, GB_BYTES_LITERAL("#ffffff")) == 0 &&
          gb_model_write_text(&mw, 1, 5, GB_BYTES_LITERAL("#00ff00")) == 0 &&
          gb_model_write_bool(&mw, 1, 6, false) == 0 &&
          gb_model_write_bool(&mw, 1, 7, false) == 0 &&
          gb_model_write_bool(&mw, 1, 8, false) == 0 &&
          gb_model_write_bool(&mw, 1, 9, false) == 0 && gb_model_write_bool(&mw, 1, 10, true) == 0);
    CHECK(gb_model_write_id(&mw, 2, 2) == 0 && gb_model_write_u64(&mw, 2, 0, 1) == 0 &&
          gb_model_write_u64(&mw, 2, 1, 0) == 0 && gb_model_write_u64(&mw, 2, 2, 7) == 0 &&
          gb_model_write_text(&mw, 2, 3, GB_BYTES_LITERAL("SGRSPAN")) == 0 &&
          gb_model_write_text(&mw, 2, 4, GB_BYTES_LITERAL("#ff4080")) == 0 &&
          gb_model_write_text(&mw, 2, 5, GB_BYTES_LITERAL("#102030")) == 0 &&
          gb_model_write_bool(&mw, 2, 6, true) == 0 && gb_model_write_bool(&mw, 2, 7, true) == 0 &&
          gb_model_write_bool(&mw, 2, 8, true) == 0 && gb_model_write_bool(&mw, 2, 9, false) == 0 &&
          gb_model_write_bool(&mw, 2, 10, true) == 0);
    gb_model *m_spans = nullptr;
    gb_model_error merr{};
    CHECK(gb_model_prepare(&m_spans, mbuf, mlen, &merr) == 0);
    std::free(mbuf);

    uint8_t *gwp = nullptr;
    uint32_t glen = 0;
    CHECK(gb_provider_subtree_from_model(m_spans, nullptr, &gwp, &glen) == 0 && gwp != nullptr);
    gb_model_release(m_spans);

    const char *kdl = "schema 1\n"
                      "provider vm module=vm.wasm\n"
                      "view main layout=row {\n"
                      "    actions { text-commit provider=vm action=input purpose=terminal { args "
                      "{ text @event=text } } }\n"
                      "    provider vm { config }\n"
                      "}\n"
                      "output view=main\n";
    gb_text_anchor span_anchor{};
    int sfd = build_scene_fd(kdl, 99, 1, gwp, glen, 1, &span_anchor);
    CHECK(span_anchor.identity != 0);
    std::free(gwp);

    const uint32_t w = 160, h = 48, pw = 200, ph = 60, stride = pw * 4;
    const size_t cap = GB_RENDER_CONTROL + static_cast<size_t>(stride) * ph + 4096;
    gb_renderer *renderer = nullptr;
    gb_render_service *svc = nullptr;
    CHECK(gb_renderer_create(&renderer, 8 << 20) == 0 &&
          gb_render_service_create(&svc, renderer, 4 << 20, 8 << 20) == 0);
    int arena = memfd_create("spans-arena", MFD_CLOEXEC);
    CHECK(arena >= 0 && ftruncate(arena, static_cast<off_t>(cap)) == 0);
    auto *px =
        static_cast<uint8_t *>(mmap(nullptr, cap, PROT_READ | PROT_WRITE, MAP_SHARED, arena, 0));
    CHECK(px != MAP_FAILED);

    uint8_t meta_cmd[GB_RENDER_META_BYTES], fcmd[GB_RENDER_FRAME_BYTES];
    gb_render_result res{};
    uint64_t seq = 0;
    CHECK(gb_render_scene_meta(meta_cmd, GB_RENDER_SCENE_LOAD, 99, 1) == 0);
    gb_render_service_execute(svc, arena, cap, meta_cmd, sizeof(meta_cmd), sfd, ++seq, &res);
    close(sfd);
    CHECK(res.error == 0);

    gb_text_geometry target{};
    target.identity = 99;
    target.width = w;
    target.height = h;
    target.pixel_width = pw;
    target.pixel_height = ph;
    target.stride = stride;
    target.scale = 150;
    target.background = 0xff141820u;
    CHECK(gb_render_scene_frame(fcmd, &target, 1) == 0);
    gb_render_service_execute(svc, arena, cap, fcmd, sizeof(fcmd), -1, ++seq, &res);
    CHECK(res.error == 0);

    uint32_t red_cnt = 0, green_cnt = 0;
    for (uint32_t x = 1; x <= 115; ++x) {
        uint32_t argb = gb_get_u32(px + GB_RENDER_CONTROL + 5u * stride + x * 4u);
        if (argb == 0xffff0000u)
            ++red_cnt;
        else if (argb == 0xff00ff00u)
            ++green_cnt;
        else
            CHECK(false);
    }
    CHECK(red_cnt >= 55 && green_cnt >= 55);

    CHECK(gb_render_frame_set_subpixel(fcmd, GB_SUBPIXEL_HORIZONTAL_RGB) == 0);
    gb_render_frame_anchor(fcmd, span_anchor, 0);
    gb_render_frame_bases(fcmd, seq, seq);
    gb_render_service_execute(svc, arena, cap, fcmd, sizeof(fcmd), -1, ++seq, &res);
    CHECK(res.error == 0 && (res.flags & GB_RENDER_CARET));
    CHECK(res.cursor.width > 0 && res.cursor.height > 0 && res.cursor.x >= 50 &&
          res.cursor.y >= 16);
    CHECK(gb_renderer_subpixel(renderer) == GB_SUBPIXEL_HORIZONTAL_RGB);

    munmap(px, cap);
    close(arena);
    gb_render_service_destroy(svc);
    gb_renderer_destroy(renderer);
}
static void test_property_transitions_and_settled_idle()
{
    const uint32_t w = 80, h = 32, stride = w * 4;
    const size_t cap = GB_RENDER_CONTROL + static_cast<size_t>(stride) * h + 4096;
    gb_renderer *renderer = nullptr;
    gb_render_service *svc = nullptr;
    CHECK(gb_renderer_create(&renderer, 8 << 20) == 0 &&
          gb_render_service_create(&svc, renderer, 4 << 20, 8 << 20) == 0);
    int arena = memfd_create("anim-arena", MFD_CLOEXEC);
    CHECK(arena >= 0 && ftruncate(arena, static_cast<off_t>(cap)) == 0);
    auto *px =
        static_cast<uint8_t *>(mmap(nullptr, cap, PROT_READ | PROT_WRITE, MAP_SHARED, arena, 0));
    CHECK(px != MAP_FAILED);

    const char *rev1_kdl =
        "schema 1\n"
        "view main layout=row {\n"
        "    style background=\"#ff0000\" transition_duration=\"200ms\" transition_timing=linear\n"
        "    (array)children\n"
        "}\n"
        "output view=main\n";
    const char *rev2_kdl =
        "schema 1\n"
        "view main layout=row {\n"
        "    style background=\"#0000ff\" transition_duration=\"200ms\" transition_timing=linear\n"
        "    (array)children\n"
        "}\n"
        "output view=main\n";

    uint64_t t0 = 1000000000ULL, seq = 0;
    gb_render_service_set_time(svc, t0);
    uint8_t meta_cmd[GB_RENDER_META_BYTES], fcmd[GB_RENDER_FRAME_BYTES];
    gb_render_result res{};
    gb_text_geometry target{};
    target.identity = 88;
    target.width = w;
    target.height = h;
    target.pixel_width = w;
    target.pixel_height = h;
    target.stride = stride;
    target.scale = 120;
    target.background = 0xff000000u;

    int fd1 = build_scene_fd(rev1_kdl, 88, 1, nullptr, 0, 0);
    CHECK(gb_render_scene_meta(meta_cmd, GB_RENDER_SCENE_LOAD, 88, 1) == 0);
    gb_render_service_execute(svc, arena, cap, meta_cmd, sizeof(meta_cmd), fd1, ++seq, &res);
    close(fd1);
    CHECK(res.error == 0);
    CHECK(gb_render_scene_frame(fcmd, &target, 1) == 0);
    gb_render_service_execute(svc, arena, cap, fcmd, sizeof(fcmd), -1, ++seq, &res);
    CHECK(res.error == 0 && !(res.flags & GB_RENDER_ANIMATING) &&
          !gb_render_service_animating(svc, 88));
    CHECK(gb_get_u32(px + GB_RENDER_CONTROL) == 0xffff0000u);

    int fd2 = build_scene_fd(rev2_kdl, 88, 2, nullptr, 0, 0);
    CHECK(gb_render_scene_meta(meta_cmd, GB_RENDER_SCENE_LOAD, 88, 2) == 0);
    gb_render_service_execute(svc, arena, cap, meta_cmd, sizeof(meta_cmd), fd2, ++seq, &res);
    close(fd2);
    CHECK(res.error == 0);

    CHECK(gb_render_scene_frame(fcmd, &target, 2) == 0);
    gb_render_frame_bases(fcmd, seq - 1, seq - 1);
    gb_render_service_execute(svc, arena, cap, fcmd, sizeof(fcmd), -1, ++seq, &res);
    CHECK(res.error == 0 && (res.flags & GB_RENDER_ANIMATING) &&
          gb_render_service_animating(svc, 88));

    gb_render_service_set_time(svc, t0 + 100000000ULL);
    gb_render_frame_bases(fcmd, seq, seq);
    gb_render_service_execute(svc, arena, cap, fcmd, sizeof(fcmd), -1, ++seq, &res);
    CHECK(res.error == 0 && (res.flags & GB_RENDER_ANIMATING));
    uint32_t mid_px = gb_get_u32(px + GB_RENDER_CONTROL);
    uint8_t mid_r = static_cast<uint8_t>((mid_px >> 16) & 0xffu);
    uint8_t mid_b = static_cast<uint8_t>(mid_px & 0xffu);
    CHECK(mid_r > 80 && mid_r < 240 && mid_b > 80 && mid_b < 240);

    gb_render_service_set_time(svc, t0 + 200000000ULL);
    gb_render_frame_bases(fcmd, seq, seq);
    gb_render_service_execute(svc, arena, cap, fcmd, sizeof(fcmd), -1, ++seq, &res);
    CHECK(res.error == 0 && !(res.flags & GB_RENDER_ANIMATING) &&
          !gb_render_service_animating(svc, 88));
    CHECK(gb_get_u32(px + GB_RENDER_CONTROL) == 0xff0000ffu);

    uint64_t empty_before = gb_render_service_damage_metrics(svc).empty_repairs;
    gb_render_service_set_time(svc, t0 + 216000000ULL);
    gb_render_frame_bases(fcmd, seq, seq);
    gb_render_service_execute(svc, arena, cap, fcmd, sizeof(fcmd), -1, ++seq, &res);
    CHECK(res.error == 0 && !(res.flags & GB_RENDER_ANIMATING) &&
          gb_render_service_damage_metrics(svc).empty_repairs == empty_before + 1);

    munmap(px, cap);
    close(arena);
    gb_render_service_destroy(svc);
    gb_renderer_destroy(renderer);
}
static void test_wave6_measure_and_hover_render()
{
    const char *discord_kdl =
        "schema 1\n"
        "view main layout=scroll {\n"
        "    style width=max-content height=max-content min_width=152 max_width=320 max_height=380 "
        "border_width=1 background=\"#181c24\" { padding 5 5 }\n"
        "    row {\n"
        "        style { padding 4 8 }\n"
        "        text \"Open Discord\"\n"
        "    }\n"
        "    row {\n"
        "        style height=1 background=\"#333333\" { margin 3 6 }\n"
        "        (array)children\n"
        "    }\n"
        "    row {\n"
        "        style opacity=0.45 { padding 4 8 }\n"
        "        text Muted\n"
        "    }\n"
        "    row {\n"
        "        style { padding 4 8 }\n"
        "        text \"Quit Discord\"\n"
        "    }\n"
        "}\n"
        "output view=main\n";
    const char *steam_kdl =
        "schema 1\n"
        "view main layout=scroll {\n"
        "    style width=max-content height=max-content min_width=152 max_width=320 max_height=380 "
        "border_width=1 background=\"#181c24\" { padding 5 5 }\n"
        "    row {\n"
        "        style { padding 4 8 }\n"
        "        text \"Launch Steam Big Picture Mode\"\n"
        "    }\n"
        "    row {\n"
        "        style { padding 4 8 }\n"
        "        text Store\n"
        "    }\n"
        "    row {\n"
        "        style { padding 4 8 }\n"
        "        text Library\n"
        "    }\n"
        "    row {\n"
        "        style { padding 4 8 }\n"
        "        text Community\n"
        "    }\n"
        "    row {\n"
        "        style { padding 4 8 }\n"
        "        text \"Friends & Chat\"\n"
        "    }\n"
        "    row {\n"
        "        style { padding 4 8 }\n"
        "        text Servers\n"
        "    }\n"
        "    row {\n"
        "        style { padding 4 8 }\n"
        "        text Screenshots\n"
        "    }\n"
        "    row {\n"
        "        style { padding 4 8 }\n"
        "        text Settings\n"
        "    }\n"
        "    row {\n"
        "        style height=1 background=\"#333333\" { margin 3 6 }\n"
        "        (array)children\n"
        "    }\n"
        "    row {\n"
        "        style { padding 4 8 }\n"
        "        text \"Exit Steam\"\n"
        "    }\n"
        "}\n"
        "output view=main\n";

    gb_renderer *renderer = nullptr;
    gb_render_service *svc = nullptr;
    CHECK(gb_renderer_create(&renderer, 8 << 20) == 0 &&
          gb_render_service_create(&svc, renderer, 4 << 20, 8 << 20) == 0);

    int dfd = build_scene_fd(discord_kdl, 201, 1, nullptr, 0, 0);
    int sfd = build_scene_fd(steam_kdl, 202, 1, nullptr, 0, 0);
    uint8_t meta_cmd[GB_RENDER_META_BYTES], mcmd[GB_RENDER_MEASURE_BYTES];
    gb_render_result res{};
    uint64_t seq = 0;
    CHECK(gb_render_scene_meta(meta_cmd, GB_RENDER_SCENE_LOAD, 201, 1) == 0);
    gb_render_service_execute(svc, -1, 0, meta_cmd, sizeof(meta_cmd), dfd, ++seq, &res);
    close(dfd);
    CHECK(res.error == 0);
    CHECK(gb_render_scene_meta(meta_cmd, GB_RENDER_SCENE_LOAD, 202, 1) == 0);
    gb_render_service_execute(svc, -1, 0, meta_cmd, sizeof(meta_cmd), sfd, ++seq, &res);
    close(sfd);
    CHECK(res.error == 0);

    CHECK(gb_render_scene_measure(mcmd, 201, 1, 480, 480, 120) == 0);
    gb_render_service_execute(svc, -1, 0, mcmd, sizeof(mcmd), -1, ++seq, &res);
    uint32_t dw = 0, dh = 0;
    gb_render_measure_unpack(res.node, &dw, &dh);
    CHECK(res.error == 0 && dw >= 152 && dw < 200 && dh > 60 && dh < 150);

    CHECK(gb_render_scene_measure(mcmd, 202, 1, 480, 480, 120) == 0);
    gb_render_service_execute(svc, -1, 0, mcmd, sizeof(mcmd), -1, ++seq, &res);
    uint32_t sw = 0, sh = 0;
    gb_render_measure_unpack(res.node, &sw, &sh);
    CHECK(res.error == 0 && sw > dw && sh > dh && sw <= 320 && sh <= 380);

    gb_render_service_destroy(svc);
    gb_renderer_destroy(renderer);
}
static uint32_t build_gsp2_cmd(uint8_t *buf, uint32_t cap, uint64_t scene, uint64_t rev,
                               uint64_t base_rev, const gb_render_patch_op *ops, uint32_t count);
static void test_marquee_overflow_and_idle()
{
    const uint32_t w = 240, h = 36, stride = w * 4;
    const size_t cap = GB_RENDER_CONTROL + static_cast<size_t>(stride) * h;
    gb_renderer *renderer = nullptr;
    gb_render_service *svc = nullptr;
    CHECK(gb_renderer_create(&renderer, 8 << 20) == 0 &&
          gb_render_service_create(&svc, renderer, 4 << 20, 8 << 20) == 0);
    int arena = memfd_create("marquee-arena", MFD_CLOEXEC);
    CHECK(arena >= 0 && ftruncate(arena, static_cast<off_t>(cap)) == 0);
    auto *px =
        static_cast<uint8_t *>(mmap(nullptr, cap, PROT_READ | PROT_WRITE, MAP_SHARED, arena, 0));
    CHECK(px != MAP_FAILED);

    /* 1. Fitting text with marquee=60 MUST NOT animate (0% idle CPU). */
    const char *fit_kdl = "schema 1\n"
                          "view main layout=row {\n"
                          "    style align=center background=\"#141820\" { padding 0 8 }\n"
                          "    text Hi { style width=100 overflow=clip max_lines=1 "
                          "foreground=\"#eef2f9\" marquee=60 }\n"
                          "}\n"
                          "output view=main\n";

    /* 2. Overflowing text inside 80px box surrounded by static 60px siblings. */
    const char *over_kdl = "schema 1\n"
                           "view main layout=row {\n"
                           "    style align=center background=\"#141820\" gap=8 { padding 0 8 }\n"
                           "    text LEFT { style width=60 foreground=\"#9aa5bd\" }\n"
                           "    text \"ABCDEFGHIJKLMNOPQRSTUVWXYZ — 0123456789 — Long Marquee "
                           "Track\" { style width=80 overflow=clip max_lines=1 ellipsis=\"…\" "
                           "text_align=center foreground=\"#eef2f9\" marquee=60 }\n"
                           "    text RIGHT { style width=60 foreground=\"#9aa5bd\" }\n"
                           "}\n"
                           "output view=main\n";

    /* 3. Same overflowing text with a sibling update (simulated clock tick) preserves phase. */
    const char *over_tick_kdl =
        "schema 1\n"
        "view main layout=row {\n"
        "    style align=center background=\"#141820\" gap=8 { padding 0 8 }\n"
        "    text LEFT { style width=60 foreground=\"#9aa5bd\" }\n"
        "    text \"ABCDEFGHIJKLMNOPQRSTUVWXYZ — 0123456789 — Long Marquee Track\" { style "
        "width=80 overflow=clip max_lines=1 ellipsis=\"…\" text_align=center "
        "foreground=\"#eef2f9\" marquee=60 }\n"
        "    text \"12:01\" { style width=60 foreground=\"#9aa5bd\" }\n"
        "}\n"
        "output view=main\n";

    /* 4. Unhovered / paused (marquee=false) stops animating immediately. */
    const char *stop_kdl = "schema 1\n"
                           "view main layout=row {\n"
                           "    style align=center background=\"#141820\" gap=8 { padding 0 8 }\n"
                           "    text LEFT { style width=60 foreground=\"#9aa5bd\" }\n"
                           "    text \"ABCDEFGHIJKLMNOPQRSTUVWXYZ — 0123456789 — Long Marquee "
                           "Track\" { style width=80 overflow=clip max_lines=1 ellipsis=\"…\" "
                           "text_align=center foreground=\"#eef2f9\" marquee=#false }\n"
                           "    text \"12:01\" { style width=60 foreground=\"#9aa5bd\" }\n"
                           "}\n"
                           "output view=main\n";

    uint64_t t0 = 5000000000ULL, seq = 0;
    gb_render_service_set_time(svc, t0);
    uint8_t meta_cmd[GB_RENDER_META_BYTES], fcmd[GB_RENDER_FRAME_BYTES];
    gb_render_result res{};
    gb_text_geometry target{};
    target.identity = 95;
    target.width = w;
    target.height = h;
    target.pixel_width = w;
    target.pixel_height = h;
    target.stride = stride;
    target.scale = 120;
    target.background = 0xff141820u;

    int fd1 = build_scene_fd(fit_kdl, 95, 1, nullptr, 0, 0);
    CHECK(gb_render_scene_meta(meta_cmd, GB_RENDER_SCENE_LOAD, 95, 1) == 0);
    gb_render_service_execute(svc, arena, cap, meta_cmd, sizeof(meta_cmd), fd1, ++seq, &res);
    close(fd1);
    CHECK(res.error == 0);
    CHECK(gb_render_scene_frame(fcmd, &target, 1) == 0);
    gb_render_service_execute(svc, arena, cap, fcmd, sizeof(fcmd), -1, ++seq, &res);
    CHECK(res.error == 0 && !(res.flags & GB_RENDER_ANIMATING) &&
          !gb_render_service_animating(svc, 95));

    uint64_t empty_before = gb_render_service_damage_metrics(svc).empty_repairs;
    gb_render_service_set_time(svc, t0 + 1000000000ULL);
    gb_render_frame_bases(fcmd, seq, seq);
    gb_render_service_execute(svc, arena, cap, fcmd, sizeof(fcmd), -1, ++seq, &res);
    CHECK(res.error == 0 && !(res.flags & GB_RENDER_ANIMATING) &&
          gb_render_service_damage_metrics(svc).empty_repairs == empty_before + 1);

    /* Load overflowing marquee scene at t1. */
    uint64_t t1 = t0 + 2000000000ULL;
    gb_render_service_set_time(svc, t1);
    int fd2 = build_scene_fd(over_kdl, 95, 2, nullptr, 0, 0);
    CHECK(gb_render_scene_meta(meta_cmd, GB_RENDER_SCENE_LOAD, 95, 2) == 0);
    gb_render_service_execute(svc, arena, cap, meta_cmd, sizeof(meta_cmd), fd2, ++seq, &res);
    close(fd2);
    CHECK(res.error == 0);
    CHECK(gb_render_scene_frame(fcmd, &target, 2) == 0);
    gb_render_frame_bases(fcmd, seq - 1, seq - 1);
    gb_render_service_execute(svc, arena, cap, fcmd, sizeof(fcmd), -1, ++seq, &res);
    CHECK(res.error == 0 && (res.flags & GB_RENDER_ANIMATING) &&
          gb_render_service_animating(svc, 95));
    std::vector<uint8_t> snap_dwell0(px + GB_RENDER_CONTROL,
                                     px + GB_RENDER_CONTROL + static_cast<size_t>(stride) * h);

    /* Inside 350ms dwell: still animating, zero pixels changed, zero repaint work. */
    empty_before = gb_render_service_damage_metrics(svc).empty_repairs;
    gb_render_service_set_time(svc, t1 + 200000000ULL);
    gb_render_frame_bases(fcmd, seq, seq);
    gb_render_service_execute(svc, arena, cap, fcmd, sizeof(fcmd), -1, ++seq, &res);
    CHECK(res.error == 0 && (res.flags & GB_RENDER_ANIMATING) &&
          gb_render_service_damage_metrics(svc).empty_repairs == empty_before + 1);
    CHECK(std::memcmp(snap_dwell0.data(), px + GB_RENDER_CONTROL, snap_dwell0.size()) == 0);

    /* After dwell (+1.0s past dwell = 60px scroll): pixels shift & damage stays clipped. */
    gb_render_service_set_time(svc, t1 + 1350000000ULL);
    gb_render_frame_bases(fcmd, seq, seq);
    gb_render_service_execute(svc, arena, cap, fcmd, sizeof(fcmd), -1, ++seq, &res);
    CHECK(res.error == 0 && (res.flags & GB_RENDER_ANIMATING) && (res.flags & GB_RENDER_DAMAGE) &&
          res.damage.count > 0 && res.damage.count != GB_DAMAGE_FULL);
    /* Marquee text box is at x = 8 + 60 + 8 = 76 .. 156; damage must not leak to LEFT/RIGHT. */
    for (uint32_t di = 0; di < res.damage.count; ++di) {
        CHECK(res.damage.rects[di].l >= 70 && res.damage.rects[di].r <= 162);
    }
    CHECK(std::memcmp(snap_dwell0.data(), px + GB_RENDER_CONTROL, snap_dwell0.size()) != 0);
    std::vector<uint8_t> snap_mid(px + GB_RENDER_CONTROL,
                                  px + GB_RENDER_CONTROL + static_cast<size_t>(stride) * h);

    /* Unrelated revision (clock tick in sibling) at same timestamp must preserve marquee phase. */
    int fd3 = build_scene_fd(over_tick_kdl, 95, 3, nullptr, 0, 0);
    CHECK(gb_render_scene_meta(meta_cmd, GB_RENDER_SCENE_LOAD, 95, 3) == 0);
    gb_render_service_execute(svc, arena, cap, meta_cmd, sizeof(meta_cmd), fd3, ++seq, &res);
    close(fd3);
    CHECK(res.error == 0);
    CHECK(gb_render_scene_frame(fcmd, &target, 3) == 0);
    gb_render_frame_bases(fcmd, seq - 1, seq - 1);
    gb_render_service_execute(svc, arena, cap, fcmd, sizeof(fcmd), -1, ++seq, &res);
    CHECK(res.error == 0 && (res.flags & GB_RENDER_ANIMATING));
    /* Pixels inside marquee window x=[76..155] must match snap_mid bit-for-bit (no phase jump). */
    for (uint32_t y = 0; y < h; ++y) {
        size_t off = static_cast<size_t>(y) * stride + 76 * 4;
        CHECK(std::memcmp(snap_mid.data() + off, px + GB_RENDER_CONTROL + off, 80 * 4) == 0);
    }

    // A repeated inline payload retains its phase. Replacing the same run
    // with fitting text clears animation on the very next prepared frame.
    gb_render_patch_op op{};
    op.kind = GB_PATCH_TEXT;
    op.node = 2;
    op.text = GB_BYTES_LITERAL("ABCDEFGHIJKLMNOPQRSTUVWXYZ — 0123456789 — Long Marquee Track");
    uint8_t patch[512];
    std::vector<uint8_t> before_patch(px + GB_RENDER_CONTROL, px + cap);
    for (uint64_t revision = 4; revision <= 5; ++revision) {
        if (revision == 5)
            op.text = GB_BYTES_LITERAL("Hi");
        uint32_t length = build_gsp2_cmd(patch, sizeof(patch), 95, revision, revision - 1, &op, 1);
        gb_render_service_execute(svc, arena, cap, patch, length, -1, ++seq, &res);
        CHECK(res.error == 0 && gb_render_scene_frame(fcmd, &target, revision) == 0);
        gb_render_frame_bases(fcmd, seq - 1, seq - 1);
        gb_render_service_execute(svc, arena, cap, fcmd, sizeof(fcmd), -1, ++seq, &res);
        CHECK(res.error == 0 && bool(res.flags & GB_RENDER_ANIMATING) == (revision == 4));
        if (revision == 4)
            CHECK(!std::memcmp(before_patch.data(), px + GB_RENDER_CONTROL, before_patch.size()));
    }

    /* Disable marquee (unhover/pause): GB_RENDER_ANIMATING clears immediately. */
    gb_render_service_set_time(svc, t1 + 1500000000ULL);
    int fd4 = build_scene_fd(stop_kdl, 95, 6, nullptr, 0, 0);
    CHECK(gb_render_scene_meta(meta_cmd, GB_RENDER_SCENE_LOAD, 95, 6) == 0);
    gb_render_service_execute(svc, arena, cap, meta_cmd, sizeof(meta_cmd), fd4, ++seq, &res);
    close(fd4);
    CHECK(res.error == 0);
    CHECK(gb_render_scene_frame(fcmd, &target, 6) == 0);
    gb_render_frame_bases(fcmd, seq - 1, seq - 1);
    gb_render_service_execute(svc, arena, cap, fcmd, sizeof(fcmd), -1, ++seq, &res);
    CHECK(res.error == 0 && !(res.flags & GB_RENDER_ANIMATING) &&
          !gb_render_service_animating(svc, 95));

    empty_before = gb_render_service_damage_metrics(svc).empty_repairs;
    gb_render_service_set_time(svc, t1 + 1600000000ULL);
    gb_render_frame_bases(fcmd, seq, seq);
    gb_render_service_execute(svc, arena, cap, fcmd, sizeof(fcmd), -1, ++seq, &res);
    CHECK(res.error == 0 && !(res.flags & GB_RENDER_ANIMATING) &&
          gb_render_service_damage_metrics(svc).empty_repairs == empty_before + 1);

    munmap(px, cap);
    close(arena);
    gb_render_service_destroy(svc);
    gb_renderer_destroy(renderer);
}
static uint32_t build_gsp2_cmd(uint8_t *buf, uint32_t cap, uint64_t scene, uint64_t rev,
                               uint64_t base_rev, const gb_render_patch_op *ops, uint32_t count)
{
    uint32_t at = GB_RENDER_PATCH_BYTES;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t wrote = 0;
        CHECK(gb_render_patch_op_write(buf + at, cap - at, &ops[i], &wrote) == 0);
        at += wrote;
    }
    gb_render_patch_header hdr{scene, rev, base_rev, at, count, 0};
    CHECK(gb_render_patch_header_write(buf, &hdr) == 0);
    return at;
}
static void test_fractional_presnapped_zero_seam_and_parity()
{
    const char *scene0 =
        "schema 1\n"
        "view main layout=triband {\n"
        "    style background=\"#101820\" { padding 0 2 2 0 }\n"
        "    row {\n"
        "        style gap=0 align=stretch\n"
        "        row {\n"
        "            style width=31 height=29 background=\"#ff0000\"\n"
        "            (array)children\n"
        "        }\n"
        "        row {\n"
        "            style width=29 height=29 background=\"#00ff00\"\n"
        "            (array)children\n"
        "        }\n"
        "        row {\n"
        "            style width=37 height=29 background=\"#0000ff\"\n"
        "            (array)children\n"
        "        }\n"
        "        row {\n"
        "            style width=23 height=29 background=\"#ffcc00\"\n"
        "            (array)children\n"
        "        }\n"
        "    }\n"
        "    row {\n"
        "        style height=18 overflow=clip border_radius=5 border_width=1 "
        "border_color=\"#507090\" background=\"#203040\" { padding 2 4 }\n"
        "        text \"Center 12:34\" { style font_size=10 foreground=\"#ffffff\" }\n"
        "    }\n"
        "    row {\n"
        "        style height=18 overflow=clip background=\"#302040\" { padding 2 4 }\n"
        "        text \"Right 42%\" { style font_size=10 foreground=\"#eef2f9\" }\n"
        "    }\n"
        "}\n"
        "output view=main\n";
    const char *scene1 =
        "schema 1\n"
        "view main layout=triband {\n"
        "    style background=\"#101820\" { padding 0 2 2 0 }\n"
        "    row {\n"
        "        style gap=0 align=stretch\n"
        "        row {\n"
        "            style width=31 height=29 background=\"#ff0000\"\n"
        "            (array)children\n"
        "        }\n"
        "        row {\n"
        "            style width=29 height=29 background=\"#00e060\"\n"
        "            (array)children\n"
        "        }\n"
        "        row {\n"
        "            style width=37 height=29 background=\"#0000ff\"\n"
        "            (array)children\n"
        "        }\n"
        "        row {\n"
        "            style width=23 height=29 background=\"#ffcc00\"\n"
        "            (array)children\n"
        "        }\n"
        "    }\n"
        "    row {\n"
        "        style height=18 overflow=clip border_radius=5 border_width=1 "
        "border_color=\"#7090b0\" background=\"#283848\" { padding 2 4 }\n"
        "        text \"Center 12:35\" { style font_size=10 foreground=\"#ffffff\" }\n"
        "    }\n"
        "    row {\n"
        "        style height=18 overflow=clip background=\"#302040\" { padding 2 4 }\n"
        "        text \"Right 88%\" { style font_size=10 foreground=\"#eef2f9\" }\n"
        "    }\n"
        "}\n"
        "output view=main\n";

    const gb_raster_scale scales[] = {160u, 200u, 150u, 180u, gb_scale_from_factor(1.234567)};
    const uint32_t modes[] = {GB_REDRAW_BOX,     GB_REDRAW_LAYER,      GB_REDRAW_HYBRID,
                              GB_REDRAW_TILES,   GB_REDRAW_COPY_RECTS, GB_REDRAW_DRAW_RECTS,
                              GB_REDRAW_ADAPTIVE};
    const uint32_t lw = 301, lh = 31;

    for (gb_raster_scale sc : scales) {
        uint32_t pw = gb_scale_extent(sc, lw), ph = gb_scale_extent(sc, lh);
        uint32_t stride = ((pw * 4u) + 63u) & ~63u;
        size_t cap = GB_RENDER_CONTROL + static_cast<size_t>(stride) * ph + 4096u;
        for (uint32_t mode : modes) {
            gb_renderer *rf = nullptr, *rp = nullptr;
            gb_render_service *sf = nullptr, *sp = nullptr;
            CHECK(gb_renderer_create(&rf, 8 << 20) == 0 && gb_renderer_create(&rp, 8 << 20) == 0);
            CHECK(gb_render_service_create(&sf, rf, 4 << 20, 8 << 20) == 0 &&
                  gb_render_service_create(&sp, rp, 4 << 20, 8 << 20) == 0);
            gb_render_service_damage_mode(sf, GB_REDRAW_FULL);
            gb_render_service_damage_mode(sp, mode);

            int fdf = memfd_create("frac-full", MFD_CLOEXEC);
            int fdp = memfd_create("frac-part", MFD_CLOEXEC);
            CHECK(fdf >= 0 && fdp >= 0 && ftruncate(fdf, static_cast<off_t>(cap)) == 0 &&
                  ftruncate(fdp, static_cast<off_t>(cap)) == 0);
            auto *pxf = static_cast<uint8_t *>(
                mmap(nullptr, cap, PROT_READ | PROT_WRITE, MAP_SHARED, fdf, 0));
            auto *pxp = static_cast<uint8_t *>(
                mmap(nullptr, cap, PROT_READ | PROT_WRITE, MAP_SHARED, fdp, 0));
            CHECK(pxf != MAP_FAILED && pxp != MAP_FAILED);

            uint64_t seqf = 0, seqp = 0, prevp = 0;
            const char *scenes[2] = {scene0, scene1};
            for (unsigned step = 0; step < 2; ++step) {
                int s1 = build_scene_fd(scenes[step], 301, step + 1, nullptr, 0, 0);
                int s2 = fcntl(s1, F_DUPFD_CLOEXEC, 0);
                CHECK(s2 >= 0);
                uint8_t lcmd[GB_RENDER_META_BYTES];
                CHECK(gb_render_scene_meta(lcmd, GB_RENDER_SCENE_LOAD, 301, step + 1) == 0);
                gb_render_result rf_res{}, rp_res{};
                gb_render_service_execute(sf, fdf, cap, lcmd, sizeof(lcmd), s1, ++seqf, &rf_res);
                gb_render_service_execute(sp, fdp, cap, lcmd, sizeof(lcmd), s2, ++seqp, &rp_res);
                close(s1);
                close(s2);
                CHECK(rf_res.error == 0 && rp_res.error == 0);

                /* Fill FULL buffer with canary to prove root covers every pixel incl. fringe! */
                for (uint32_t y = 0; y < ph; ++y)
                    for (uint32_t x = 0; x < pw; ++x)
                        gb_put_u32(pxf + GB_RENDER_CONTROL + static_cast<size_t>(y) * stride +
                                       x * 4u,
                                   0xdeadbeefu);
                if (step == 0)
                    std::memcpy(pxp + GB_RENDER_CONTROL, pxf + GB_RENDER_CONTROL,
                                static_cast<size_t>(stride) * ph);

                gb_text_geometry target{};
                target.identity = 301;
                target.width = lw;
                target.height = lh;
                target.pixel_width = pw;
                target.pixel_height = ph;
                target.stride = stride;
                target.scale = sc;
                /* Use bright magenta canvas clear on integer-snapped fractional scales so any
                 * uncovered 1px root fringe immediately stands out against root #101820! */
                target.background = (sc & gb_scale_tag) ? 0xff101820u : 0xffff00ffu;

                uint8_t fcmd[GB_RENDER_FRAME_BYTES];
                CHECK(gb_render_scene_frame(fcmd, &target, step + 1) == 0);
                gb_render_service_execute(sf, fdf, cap, fcmd, sizeof(fcmd), -1, ++seqf, &rf_res);
                CHECK(rf_res.error == 0 && (rf_res.flags & GB_RENDER_REGIONS));

                CHECK(gb_render_scene_frame(fcmd, &target, step + 1) == 0);
                gb_render_frame_bases(fcmd, prevp, prevp);
                uint64_t cur_seq = ++seqp;
                gb_render_service_execute(sp, fdp, cap, fcmd, sizeof(fcmd), -1, cur_seq, &rp_res);
                CHECK(rp_res.error == 0 && (rp_res.flags & GB_RENDER_REGIONS));
                prevp = cur_seq;

                /* 1. Bit-exact GB_REDRAW_FULL == partial parity across all fractional scales! */
                for (uint32_t y = 0; y < ph; ++y) {
                    const uint8_t *rf_row =
                        pxf + GB_RENDER_CONTROL + static_cast<size_t>(y) * stride;
                    const uint8_t *rp_row =
                        pxp + GB_RENDER_CONTROL + static_cast<size_t>(y) * stride;
                    CHECK(std::memcmp(rf_row, rp_row, static_cast<size_t>(pw) * 4u) == 0);
                }

                /* 2. Root covers full [0, pw) x [0, ph) — zero 1px bottom/right magenta fringe! */
                uint32_t br_px = gb_get_u32(pxf + GB_RENDER_CONTROL +
                                            static_cast<size_t>(ph - 1u) * stride + (pw - 1u) * 4u);
                uint32_t r_mid = gb_get_u32(pxf + GB_RENDER_CONTROL +
                                            static_cast<size_t>(ph / 2u) * stride + (pw - 1u) * 4u);
                uint32_t b_mid = gb_get_u32(pxf + GB_RENDER_CONTROL +
                                            static_cast<size_t>(ph - 1u) * stride + (pw / 2u) * 4u);
                CHECK(br_px == 0xff101820u && r_mid == 0xff101820u && b_mid == 0xff101820u);

                /* 3. ZERO seam pixels between the 4 abutting siblings (x in [0 .. 120*scale))! */
                if (!(sc & gb_scale_tag)) {
                    uint32_t green_col = step == 0 ? 0xff00ff00u : 0xff00e060u;
                    uint32_t span_end = static_cast<uint32_t>(
                        gb_layout_ref_snap_sp120(120 * 120, static_cast<int32_t>(sc)));
                    uint32_t mid_y = ph / 2u;
                    unsigned c_red = 0, c_grn = 0, c_blu = 0, c_yel = 0;
                    for (uint32_t x = 0; x < span_end; ++x) {
                        uint32_t px = gb_get_u32(pxf + GB_RENDER_CONTROL +
                                                 static_cast<size_t>(mid_y) * stride + x * 4u);
                        if (px == 0xffff0000u)
                            ++c_red;
                        else if (px == green_col)
                            ++c_grn;
                        else if (px == 0xff0000ffu)
                            ++c_blu;
                        else if (px == 0xffffcc00u)
                            ++c_yel;
                        else
                            CHECK(false); /* Fractional seam or root bleed detected! */
                    }
                    CHECK(c_red > 20 && c_grn > 20 && c_blu > 20 && c_yel > 15);
                }

                /* 4. Damage rects strictly clamped to [0, pw] x [0, ph]. */
                if (rp_res.flags & GB_RENDER_DAMAGE) {
                    CHECK(gb_damage_valid(&rp_res.damage, pw, ph));
                    if (rp_res.damage.count != GB_DAMAGE_FULL) {
                        for (uint32_t di = 0; di < rp_res.damage.count; ++di) {
                            CHECK(rp_res.damage.rects[di].l >= 0 &&
                                  rp_res.damage.rects[di].t >= 0 &&
                                  rp_res.damage.rects[di].r <= static_cast<int32_t>(pw) &&
                                  rp_res.damage.rects[di].b <= static_cast<int32_t>(ph));
                        }
                    }
                }
            }

            munmap(pxf, cap);
            munmap(pxp, cap);
            close(fdf);
            close(fdp);
            gb_render_service_destroy(sf);
            gb_render_service_destroy(sp);
            gb_renderer_destroy(rf);
            gb_renderer_destroy(rp);
        }
    }
}
static void test_persistent_geometry_gsp2_firewall_and_regions()
{
    const char *kdl_v1 = "schema 1\n"
                         "view main layout=triband {\n"
                         "    style background=\"#101820\"\n"
                         "    row {\n"
                         "        style background=\"#ff0000\" width=48 height=28 "
                         "transition_duration=\"200ms\" transition_timing=linear\n"
                         "        (array)children\n"
                         "    }\n"
                         "    row {\n"
                         "        style background=\"#203040\" { padding 2 6 }\n"
                         "        text \"CPU 100%\" { style firewall=tabular overflow=ellipsis "
                         "foreground=\"#ffffff\" }\n"
                         "    }\n"
                         "    row {\n"
                         "        style background=\"#00aa40\" width=40 height=28 border_radius=6\n"
                         "        (array)children\n"
                         "    }\n"
                         "}\n"
                         "output view=main\n";
    const char *kdl_v2 = "schema 1\n"
                         "view main layout=triband {\n"
                         "    row {\n"
                         "        style background=\"#ff0000\" width=48 height=28 "
                         "transition_duration=\"200ms\" transition_timing=linear\n"
                         "        (array)children\n"
                         "    }\n"
                         "    row {\n"
                         "        style background=\"#203040\" { padding 2 6 }\n"
                         "        text \"CPU 5%\" { style firewall=tabular overflow=ellipsis "
                         "foreground=\"#ffffff\" }\n"
                         "    }\n"
                         "    row {\n"
                         "        style background=\"#00aa40\" width=40 height=28 border_radius=6\n"
                         "        (array)children\n"
                         "    }\n"
                         "}\n"
                         "output view=main\n";

    const uint32_t lw = 300, lh = 31;
    const gb_raster_scale sc = 160u;
    const uint32_t pw = gb_scale_extent(sc, lw), ph = gb_scale_extent(sc, lh);
    const uint32_t stride = ((pw * 4u) + 63u) & ~63u;
    const size_t cap = GB_RENDER_CONTROL + static_cast<size_t>(stride) * ph + 4096u;

    gb_renderer *renderer = nullptr;
    gb_render_service *svc = nullptr;
    CHECK(gb_renderer_create(&renderer, 8 << 20) == 0 &&
          gb_render_service_create(&svc, renderer, 4 << 20, 8 << 20) == 0);
    int arena = memfd_create("gsp2-fw", MFD_CLOEXEC);
    CHECK(arena >= 0 && ftruncate(arena, static_cast<off_t>(cap)) == 0);
    auto *px =
        static_cast<uint8_t *>(mmap(nullptr, cap, PROT_READ | PROT_WRITE, MAP_SHARED, arena, 0));
    CHECK(px != MAP_FAILED);

    uint64_t t0 = 2000000000ULL, seq = 0;
    gb_render_service_set_time(svc, t0);
    int fd1 = build_scene_fd(kdl_v1, 302, 1, nullptr, 0, 0);
    /* Inspect scene image to find exact box indices of the text node and left visual box. */
    gb_scene_image *inspect_img = nullptr;
    CHECK(gb_scene_image_map(&inspect_img, fd1, 1 << 22, nullptr) == 0);
    const gb_layout_input *lin = gb_scene_image_layout(inspect_img);
    uint64_t text_node = UINT64_MAX, trans_node = UINT64_MAX;
    for (uint64_t i = 0; i < lin->count; ++i) {
        if ((lin->kinds[i] & GB_LAYOUT_KIND_MASK) == GB_VIEW_TEXT)
            text_node = i;
        const gb_visual_style *v = gb_scene_image_visual(inspect_img, i);
        if (v && v->transition_duration_ns > 0)
            trans_node = i;
    }
    CHECK(text_node != UINT64_MAX && trans_node != UINT64_MAX);
    gb_scene_image_release(inspect_img);

    uint8_t lcmd[GB_RENDER_META_BYTES], fcmd[GB_RENDER_FRAME_BYTES], ord[GB_RENDER_REPLY_BYTES];
    gb_render_result res{};
    CHECK(gb_render_scene_meta(lcmd, GB_RENDER_SCENE_LOAD, 302, 1) == 0);
    gb_render_service_execute(svc, arena, cap, lcmd, sizeof(lcmd), fd1, ++seq, &res);
    close(fd1);
    CHECK(res.error == 0);

    gb_text_geometry target{};
    target.identity = 302;
    target.width = lw;
    target.height = lh;
    target.pixel_width = pw;
    target.pixel_height = ph;
    target.stride = stride;
    target.scale = sc;
    target.background = 0xff101820u;
    CHECK(gb_render_scene_frame(fcmd, &target, 1) == 0);
    gb_render_service_execute(svc, arena, cap, fcmd, sizeof(fcmd), -1, ++seq, &res);
    CHECK(res.error == 0 && (res.flags & GB_RENDER_REGIONS) && gb_render_service_layouts(svc) == 1);
    gb_bytes rep = gb_render_service_reply(svc, &res, ord);
    gb_render_result dec{};
    CHECK(gb_render_result_read(rep.data, rep.length, seq, &dec) == 0 &&
          (dec.flags & GB_RENDER_REGIONS) &&
          dec.opaque_regions.length >= GB_RENDER_REGION_RECT_BYTES);

    /* Non-destructive GSM1 measure at smaller dimensions must NOT disturb persistent firewall! */
    uint8_t meas[GB_RENDER_MEASURE_BYTES];
    CHECK(gb_render_scene_measure(meas, 302, 1, 140, 24, sc) == 0);
    gb_render_service_execute(svc, -1, 0, meas, sizeof(meas), -1, ++seq, &res);
    CHECK(res.error == 0);
    uint64_t layouts_after_meas = gb_render_service_layouts(svc);

    /* GSP2 rev 2: shrink tabular text "CPU 100%" -> "CPU 5%" -> Path-0 firewall (0 cold solves!).
     */
    uint8_t pbuf[1024];
    gb_render_patch_op op_txt{};
    op_txt.node = text_node;
    op_txt.kind = GB_PATCH_TEXT;
    op_txt.text = GB_BYTES_LITERAL("CPU 5%");
    uint32_t plen = build_gsp2_cmd(pbuf, sizeof(pbuf), 302, 2, 1, &op_txt, 1);
    gb_render_service_execute(svc, arena, cap, pbuf, plen, -1, ++seq, &res);
    CHECK(res.error == 0 && res.revision == 2);

    std::vector<uint8_t> snap1(px + GB_RENDER_CONTROL,
                               px + GB_RENDER_CONTROL + static_cast<size_t>(stride) * ph);
    CHECK(gb_render_scene_frame(fcmd, &target, 2) == 0);
    gb_render_frame_bases(fcmd, seq - 2, seq - 2);
    gb_render_service_execute(svc, arena, cap, fcmd, sizeof(fcmd), -1, ++seq, &res);
    CHECK(res.error == 0 && gb_render_service_layouts(svc) == layouts_after_meas);
    gb_layout_frame_stats fw_stats = gb_render_service_layout_stats(svc, 302);
    CHECK(fw_stats.firewall_contained && fw_stats.containers_solved == 0);
    CHECK(std::memcmp(snap1.data(), px + GB_RENDER_CONTROL, snap1.size()) != 0);

    /* GSP2 rev 3: O(k) visual transition via GB_PATCH_BG on transitioning node! */
    gb_render_patch_op op_bg{};
    op_bg.node = trans_node;
    op_bg.kind = GB_PATCH_BG;
    op_bg.param = 0xff0000ffu;
    plen = build_gsp2_cmd(pbuf, sizeof(pbuf), 302, 3, 2, &op_bg, 1);
    gb_render_service_execute(svc, arena, cap, pbuf, plen, -1, ++seq, &res);
    CHECK(res.error == 0 && res.revision == 3);

    CHECK(gb_render_scene_frame(fcmd, &target, 3) == 0);
    gb_render_service_execute(svc, arena, cap, fcmd, sizeof(fcmd), -1, ++seq, &res);
    CHECK(res.error == 0 && (res.flags & GB_RENDER_ANIMATING) &&
          gb_render_service_animating(svc, 302) &&
          gb_render_service_layouts(svc) == layouts_after_meas);

    gb_render_service_set_time(svc, t0 + 100000000ULL);
    gb_render_frame_bases(fcmd, seq, seq);
    gb_render_service_execute(svc, arena, cap, fcmd, sizeof(fcmd), -1, ++seq, &res);
    CHECK(res.error == 0 && (res.flags & GB_RENDER_ANIMATING));
    uint32_t mid_px = gb_get_u32(px + GB_RENDER_CONTROL + 4u * stride + 4u * 4u);
    uint8_t mid_r = static_cast<uint8_t>((mid_px >> 16) & 0xffu);
    uint8_t mid_b = static_cast<uint8_t>(mid_px & 0xffu);
    CHECK(mid_r > 80 && mid_r < 240 && mid_b > 80 && mid_b < 240);

    gb_render_service_set_time(svc, t0 + 200000000ULL);
    gb_render_frame_bases(fcmd, seq, seq);
    gb_render_service_execute(svc, arena, cap, fcmd, sizeof(fcmd), -1, ++seq, &res);
    CHECK(res.error == 0 && !(res.flags & GB_RENDER_ANIMATING) &&
          gb_get_u32(px + GB_RENDER_CONTROL + 4u * stride + 4u * 4u) == 0xff0000ffu);

    /* New GSL1 rev 4 reuses persistent gb_geometry_state across revisions cleanly! */
    int fd2 = build_scene_fd(kdl_v2, 302, 4, nullptr, 0, 0);
    CHECK(gb_render_scene_meta(lcmd, GB_RENDER_SCENE_LOAD, 302, 4) == 0);
    gb_render_service_execute(svc, arena, cap, lcmd, sizeof(lcmd), fd2, ++seq, &res);
    close(fd2);
    CHECK(res.error == 0);
    CHECK(gb_render_scene_frame(fcmd, &target, 4) == 0);
    gb_render_service_execute(svc, arena, cap, fcmd, sizeof(fcmd), -1, ++seq, &res);
    CHECK(res.error == 0 && (res.flags & GB_RENDER_REGIONS));

    /* Reply-limit overflow checks directly on gb_render_service:
     * 1 rect budget -> opaque truncated (OPAQUE_OVERFLOW); 0 rect budget with 0 input -> 0 opaque.
     */
    gb_render_service_reply_limit(svc, GB_RENDER_REPLY_BYTES + GB_RENDER_REGION_RECT_BYTES +
                                           GB_RENDER_REGIONS_FOOTER_BYTES);
    gb_render_frame_bases(fcmd, 0, 0);
    gb_render_service_execute(svc, arena, cap, fcmd, sizeof(fcmd), -1, ++seq, &res);
    rep = gb_render_service_reply(svc, &res, ord);
    CHECK(res.error == 0 && gb_render_result_read(rep.data, rep.length, seq, &dec) == 0 &&
          (dec.flags & GB_RENDER_REGIONS) &&
          (dec.region_flags & GB_RENDER_REGIONS_OPAQUE_OVERFLOW) &&
          dec.opaque_regions.length == GB_RENDER_REGION_RECT_BYTES);
    gb_render_service_reply_limit(svc, UINT32_MAX);

    munmap(px, cap);
    close(arena);
    gb_render_service_destroy(svc);
    gb_renderer_destroy(renderer);
}
static void test_follower_240hz_zero_relayout()
{
    const char *kdl = "schema 1\n"
                      "view main layout=row {\n"
                      "    style background=\"#101820\" gap=8 { padding 4 8 }\n"
                      "    row {\n"
                      "        style width=48 height=22 background=\"#203040\"\n"
                      "        text T1 { style foreground=\"#ffffff\" }\n"
                      "    }\n"
                      "    row {\n"
                      "        style width=48 height=22 background=\"#203040\"\n"
                      "        text T2 { style foreground=\"#ffffff\" }\n"
                      "    }\n"
                      "    row {\n"
                      "        style width=48 height=22 background=\"#203040\"\n"
                      "        text T3 { style foreground=\"#ffffff\" }\n"
                      "    }\n"
                      "    row {\n"
                      "        style width=48 height=22 background=\"#ff2080\" follower=#true "
                      "follower_tau=\"25ms\"\n"
                      "        (array)children\n"
                      "    }\n"
                      "}\n"
                      "output view=main\n";

    const uint32_t lw = 280, lh = 31;
    const gb_raster_scale sc = 160u;
    const uint32_t pw = gb_scale_extent(sc, lw), ph = gb_scale_extent(sc, lh);
    const uint32_t stride = ((pw * 4u) + 63u) & ~63u;
    const size_t cap = GB_RENDER_CONTROL + static_cast<size_t>(stride) * ph + 4096u;

    gb_renderer *renderer = nullptr;
    gb_render_service *svc = nullptr;
    CHECK(gb_renderer_create(&renderer, 8 << 20) == 0 &&
          gb_render_service_create(&svc, renderer, 4 << 20, 8 << 20) == 0);
    int arena = memfd_create("foll-240hz", MFD_CLOEXEC);
    CHECK(arena >= 0 && ftruncate(arena, static_cast<off_t>(cap)) == 0);
    auto *px =
        static_cast<uint8_t *>(mmap(nullptr, cap, PROT_READ | PROT_WRITE, MAP_SHARED, arena, 0));
    CHECK(px != MAP_FAILED);

    int sfd = build_scene_fd(kdl, 303, 1, nullptr, 0, 0);
    gb_scene_image *img = nullptr;
    CHECK(gb_scene_image_map(&img, sfd, 1 << 22, nullptr) == 0);
    const gb_layout_input *lin = gb_scene_image_layout(img);
    uint64_t follower_box = 0, first_box = 0, third_box = 0, follower_view = 0, first_view = 0;
    unsigned tab_seen = 0;
    for (uint64_t i = 1; i < lin->count; ++i) {
        gb_layout_node ln{};
        CHECK(gb_layout_input_node(lin, i, &ln) == 0);
        if (ln.style && (ln.style->flags & GB_BOX_FOLLOWER)) {
            follower_box = i;
            follower_view = ln.source;
        } else if (ln.kind == GB_VIEW_ROW) {
            if (tab_seen == 0) {
                first_box = i;
                first_view = ln.source;
            } else if (tab_seen == 2)
                third_box = i;
            ++tab_seen;
        }
    }
    CHECK(follower_box && first_box && third_box);
    gb_scene_image_release(img);

    uint64_t t_ns = 3000000000ULL, seq = 0;
    gb_render_service_set_time(svc, t_ns);
    uint8_t lcmd[GB_RENDER_META_BYTES], fcmd[GB_RENDER_FRAME_BYTES], pbuf[256];
    gb_render_result res{};
    CHECK(gb_render_scene_meta(lcmd, GB_RENDER_SCENE_LOAD, 303, 1) == 0);
    gb_render_service_execute(svc, arena, cap, lcmd, sizeof(lcmd), sfd, ++seq, &res);
    close(sfd);
    CHECK(res.error == 0);

    gb_text_geometry target{};
    target.identity = 303;
    target.width = lw;
    target.height = lh;
    target.pixel_width = pw;
    target.pixel_height = ph;
    target.stride = stride;
    target.scale = sc;
    target.background = 0xff101820u;
    CHECK(gb_render_scene_frame(fcmd, &target, 1) == 0);
    gb_render_service_execute(svc, arena, cap, fcmd, sizeof(fcmd), -1, ++seq, &res);
    CHECK(res.error == 0 && !(res.flags & GB_RENDER_ANIMATING));
    uint64_t layouts_baseline = gb_render_service_layouts(svc);

    auto find_magenta_x = [&]() -> int32_t {
        uint32_t mid_y = ph / 2u;
        for (uint32_t x = 0; x < pw; ++x)
            if (gb_get_u32(px + GB_RENDER_CONTROL + static_cast<size_t>(mid_y) * stride + x * 4u) ==
                0xffff2080u)
                return static_cast<int32_t>(x);
        return -1;
    };
    int32_t x_initial = find_magenta_x();
    CHECK(x_initial > 180); /* Follower starts at rightmost 4th slot. */

    /* Retarget the detached follower from its drawn position to Tab 1. */
    gb_render_patch_op op{};
    op.node = follower_box;
    op.kind = GB_PATCH_FOLLOWER;
    op.follower = {first_box, 25000u};
    uint32_t plen = build_gsp2_cmd(pbuf, sizeof(pbuf), 303, 2, 1, &op, 1);
    gb_render_service_execute(svc, arena, cap, pbuf, plen, -1, ++seq, &res);
    CHECK(res.error == 0 && res.revision == 2);

    /* Step at 240 Hz (4167 us per frame) until convergence with ZERO layout solves! */
    CHECK(gb_render_scene_frame(fcmd, &target, 2) == 0);
    int32_t prev_x = x_initial;
    unsigned moving_frames = 0;
    bool converged = false;
    uint64_t prev_seq = seq - 1;
    for (unsigned step = 0; step < 240; ++step) {
        t_ns += 4167000ULL;
        gb_render_service_set_time(svc, t_ns);
        gb_render_frame_bases(fcmd, prev_seq, prev_seq);
        uint64_t cur_seq = ++seq;
        gb_render_service_execute(svc, arena, cap, fcmd, sizeof(fcmd), -1, cur_seq, &res);
        CHECK(res.error == 0 && gb_render_service_layouts(svc) == layouts_baseline);
        CHECK(gb_render_service_layout_stats(svc, 303).containers_solved == 0);
        prev_seq = cur_seq;
        int32_t cur_x = find_magenta_x();
        CHECK(cur_x >= 0 && cur_x <= prev_x);
        if (cur_x < prev_x)
            ++moving_frames;
        prev_x = cur_x;
        if (!(res.flags & GB_RENDER_ANIMATING)) {
            converged = true;
            break;
        }
    }
    CHECK(converged && moving_frames >= 8 && prev_x <= 20 &&
          !gb_render_service_animating(svc, 303));

    /* Idle frame after convergence must hit empty_repairs (0% CPU). */
    uint64_t empty_before = gb_render_service_damage_metrics(svc).empty_repairs;
    t_ns += 16667000ULL;
    gb_render_service_set_time(svc, t_ns);
    gb_render_frame_bases(fcmd, prev_seq, prev_seq);
    gb_render_service_execute(svc, arena, cap, fcmd, sizeof(fcmd), -1, ++seq, &res);
    CHECK(res.error == 0 && !(res.flags & GB_RENDER_ANIMATING) &&
          gb_render_service_damage_metrics(svc).empty_repairs == empty_before + 1);
    prev_seq = seq;

    /* Stale-dt check after 10 s idle + GSL1 moving Tab 1 right (without GB_PATCH_FOLLOWER):
     * frame 0 must step with dt_usec == 0 (no teleport!), preserve the explicitly selected target,
     * then smoothly animate across subsequent frames! */
    const char *kdl_shifted = "schema 1\n"
                              "view main layout=row {\n"
                              "    style background=\"#101820\" gap=8 { padding 4 8 4 68 }\n"
                              "    row {\n"
                              "        style width=48 height=22 background=\"#203040\"\n"
                              "        text T1 { style foreground=\"#ffffff\" }\n"
                              "    }\n"
                              "    row {\n"
                              "        style width=48 height=22 background=\"#203040\"\n"
                              "        text T2 { style foreground=\"#ffffff\" }\n"
                              "    }\n"
                              "    row {\n"
                              "        style width=48 height=22 background=\"#203040\"\n"
                              "        text T3 { style foreground=\"#ffffff\" }\n"
                              "    }\n"
                              "    row {\n"
                              "        style width=48 height=22 background=\"#ff2080\" "
                              "follower=#true follower_tau=\"25ms\"\n"
                              "        (array)children\n"
                              "    }\n"
                              "}\n"
                              "output view=main\n";
    t_ns += 10000000000ULL; /* 10 full seconds idle! */
    gb_render_service_set_time(svc, t_ns);
    int sfd_shift =
        build_scene_fd(kdl_shifted, 303, 3, nullptr, 0, 0, nullptr, follower_view, first_view);
    CHECK(gb_render_scene_meta(lcmd, GB_RENDER_SCENE_LOAD, 303, 3) == 0);
    gb_render_service_execute(svc, arena, cap, lcmd, sizeof(lcmd), sfd_shift, ++seq, &res);
    close(sfd_shift);
    CHECK(res.error == 0);
    CHECK(gb_render_scene_frame(fcmd, &target, 3) == 0);
    gb_render_frame_bases(fcmd, prev_seq, prev_seq);
    gb_render_service_execute(svc, arena, cap, fcmd, sizeof(fcmd), -1, ++seq, &res);
    prev_seq = seq;
    int32_t x_after_idle_f0 = find_magenta_x();
    CHECK(res.error == 0 && (res.flags & GB_RENDER_ANIMATING) && x_after_idle_f0 == prev_x);
    t_ns += 8000000ULL; /* +8 ms smooth frame */
    gb_render_service_set_time(svc, t_ns);
    gb_render_frame_bases(fcmd, prev_seq, prev_seq);
    gb_render_service_execute(svc, arena, cap, fcmd, sizeof(fcmd), -1, ++seq, &res);
    prev_seq = seq;
    int32_t x_after_idle_f1 = find_magenta_x();
    CHECK(res.error == 0 && (res.flags & GB_RENDER_ANIMATING) && x_after_idle_f1 > prev_x &&
          x_after_idle_f1 < prev_x + 60);

    /* Retarget from Tab 1 -> Tab 3 smoothly, then detach back to base layout slot! */
    uint64_t layouts_post_gsl = gb_render_service_layouts(svc);
    op.follower = {third_box, 25000u};
    plen = build_gsp2_cmd(pbuf, sizeof(pbuf), 303, 4, 3, &op, 1);
    gb_render_service_execute(svc, arena, cap, pbuf, plen, -1, ++seq, &res);
    CHECK(res.error == 0);
    CHECK(gb_render_scene_frame(fcmd, &target, 4) == 0);
    t_ns += 25000000ULL;
    gb_render_service_set_time(svc, t_ns);
    gb_render_frame_bases(fcmd, prev_seq, prev_seq);
    gb_render_service_execute(svc, arena, cap, fcmd, sizeof(fcmd), -1, ++seq, &res);
    CHECK(res.error == 0 && (res.flags & GB_RENDER_ANIMATING) &&
          gb_render_service_layouts(svc) == layouts_post_gsl && find_magenta_x() > x_after_idle_f1);
    prev_seq = seq;

    op.follower = {UINT64_MAX, 0};
    plen = build_gsp2_cmd(pbuf, sizeof(pbuf), 303, 5, 4, &op, 1);
    gb_render_service_execute(svc, arena, cap, pbuf, plen, -1, ++seq, &res);
    CHECK(res.error == 0);
    CHECK(gb_render_scene_frame(fcmd, &target, 5) == 0);
    gb_render_frame_bases(fcmd, prev_seq, prev_seq);
    gb_render_service_execute(svc, arena, cap, fcmd, sizeof(fcmd), -1, ++seq, &res);
    CHECK(res.error == 0 && !(res.flags & GB_RENDER_ANIMATING) &&
          gb_render_service_layouts(svc) == layouts_post_gsl && find_magenta_x() > x_initial);

    munmap(px, cap);
    close(arena);
    gb_render_service_destroy(svc);
    gb_renderer_destroy(renderer);
}
#include "glass_fixture.h"

// Independent optical reference for the nested live compositor test. Use the
// unmodified scene captured before mapping the popup as the worker's output
// wallpaper. The test composites these premultiplied BGRA bytes over it.
static void software_popup(char **args)
{
    unsigned w = 0, h = 0, scale = 0, ww = 0, wh = 0;
    int x = 0, y = 0;
    CHECK(std::sscanf(args[0], "%u %u %u %d %d %u %u", &w, &h, &scale, &x, &y, &ww, &wh) == 7);
    CHECK(w && h && ww && wh && w <= ww && h <= wh && scale >= 120 && scale <= 960 && ww <= 32768 &&
          wh <= 32768);
    constexpr uint64_t id = 872;
    gb_text_geometry t{};
    t.identity = id;
    t.width = w;
    t.height = h;
    t.scale = scale;
    t.pixel_width = gb_scale_extent(scale, w);
    t.pixel_height = gb_scale_extent(scale, h);
    t.stride = t.pixel_width * 4;
    int scene = build_glass_scene_fd(args[1], id, 1, w, h, scale, &t.face);
    int fd = open(args[2], O_RDONLY | O_CLOEXEC);
    CHECK(fd >= 0);
    auto &f = t.face.feedback;
    unsigned contact = 0;
    CHECK(std::sscanf(args[3], "%u %f %f %f %f %f %f %f", &contact, &f.x, &f.y, &f.press_x,
                      &f.press_y, &f.lift, &f.glow, &f.spread) == 8);
    f.contact = (gb_glass_contact)contact;
    // The input is a framebuffer, already projected to native pixels.
    // Give the foreground and its reference viewport the same 24.8
    // mapping so their projection cancels exactly, including at 1.2x.
    double sx = gb_scale_source_extent(scale, w, t.pixel_width) / (256. * w);
    double sy = gb_scale_source_extent(scale, h, t.pixel_height) / (256. * h);
    gb_surface_backdrop bd{-1, 1, ww, wh, w, h, scale, x / sx, y / sy};
    gb_renderer *renderer = nullptr;
    gb_render_service *svc = nullptr;
    CHECK(!gb_renderer_create(&renderer, 16 << 20));
    CHECK(!gb_render_service_create(&svc, renderer, 16 << 20, 128 << 20));
    size_t bytes = (size_t)t.stride * t.pixel_height;
    size_t capacity = GB_RENDER_CONTROL + bytes + 4096;
    int arena = memfd_create("glass-popup", MFD_CLOEXEC);
    CHECK(arena >= 0 && !ftruncate(arena, (off_t)capacity));
    uint8_t op[GB_RENDER_FRAME_BYTES];
    uint64_t seq = 0;
    auto send = [&](uint32_t length, int resource) {
        gb_render_result result{};
        gb_render_service_execute(svc, arena, capacity, op, length, resource, ++seq, &result);
        CHECK(!result.error);
    };
    CHECK(!gb_render_scene_meta(op, GB_RENDER_SCENE_LOAD, id, 1));
    send(GB_RENDER_META_BYTES, scene);
    CHECK(!gb_render_scene_backdrop(op, id, &bd));
    send(GB_RENDER_BACKDROP_BYTES, fd);
    CHECK(!gb_render_scene_frame(op, &t, 1));
    send(GB_RENDER_FRAME_BYTES, -1);
    std::vector<uint8_t> pixels(bytes);
    CHECK(pread(arena, pixels.data(), bytes, GB_RENDER_CONTROL) == (ssize_t)bytes);
    CHECK(std::fwrite(pixels.data(), 1, bytes, stdout) == bytes);
    close(arena);
    close(scene);
    close(fd);
    gb_render_service_destroy(svc);
    gb_renderer_destroy(renderer);
}

static void software_glass_fixtures(const char *directory)
{
    glass_targets([&](glass_target output) {
        unsigned scale = output.scale;
        constexpr uint64_t scene = 871;
        gb_renderer *renderer = nullptr;
        gb_render_service *svc = nullptr;
        CHECK(gb_renderer_create(&renderer, 16 << 20) == 0);
        CHECK(gb_render_service_create(&svc, renderer, 8 << 20, 32 << 20) == 0);
        gb_render_service_damage_mode(svc, GB_REDRAW_ADAPTIVE);
        unsigned w = gb_scale_extent(scale, 320), h = gb_scale_extent(scale, output.height);
        size_t size = (size_t)w * h * 4;
        size_t capacity = GB_RENDER_CONTROL + size + 4096;
        int arena = memfd_create("glass-raster", MFD_CLOEXEC);
        CHECK(arena >= 0 && !ftruncate(arena, (off_t)capacity));
        uint64_t seq = 0, base = 0;
        auto command = [&](const uint8_t *buffer, uint32_t len, int fd) {
            gb_render_result rr{};
            gb_render_service_execute(svc, arena, capacity, buffer, len, fd, ++seq, &rr);
            CHECK(!rr.error);
        };
        glass_fixtures(
            scene, output, "software", directory,
            [&](int scene_fd, int wall_fd, const gb_surface_face &face,
                const gb_surface_backdrop &bd, uint8_t *pixels) {
                uint8_t op[GB_RENDER_FRAME_BYTES];
                CHECK(!gb_render_scene_meta(op, GB_RENDER_SCENE_LOAD, scene, bd.revision));
                command(op, GB_RENDER_META_BYTES, scene_fd);
                CHECK(!gb_render_scene_backdrop(op, scene, &bd));
                command(op, GB_RENDER_BACKDROP_BYTES, wall_fd);
                gb_text_geometry target{};
                target.identity = scene;
                target.width = 320;
                target.height = output.height;
                target.pixel_width = w;
                target.pixel_height = h;
                target.scale = scale;
                target.stride = 4 * w;
                target.face = face;
                CHECK(!gb_render_scene_frame(op, &target, bd.revision));
                for (unsigned frame = 0; frame < (output.settled ? 8u : 1u); ++frame) {
                    gb_render_service_set_time(svc, output.settled ? bd.revision * 2'000'000'000 +
                                                                         frame * 150'000'000ull
                                                                   : 0);
                    gb_render_frame_bases(op, base, base);
                    command(op, sizeof(op), -1);
                    base = seq;
                }
                CHECK(pread(arena, pixels, size, GB_RENDER_CONTROL) == (ssize_t)size);
            });
        close(arena);
        gb_render_service_destroy(svc);
        gb_renderer_destroy(renderer);
    });
}

static int make_wallpaper_fd(uint32_t w, uint32_t h, bool bright_below_bar)
{
    int fd = memfd_create("test-wall-rgba", MFD_CLOEXEC);
    CHECK(fd >= 0);
    size_t bytes = static_cast<size_t>(w) * h * 4u;
    auto *buf = static_cast<uint8_t *>(std::malloc(bytes));
    CHECK(buf != nullptr);
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            uint8_t *p = buf + (static_cast<size_t>(y) * w + x) * 4u;
            if (y >= 48u && !bright_below_bar) {
                p[0] = 0;
                p[1] = 0;
                p[2] = 0;
                p[3] = 255;
            } else if (y >= 48u && bright_below_bar) {
                /* Vivid neon green outside the bar's 48px height to verify cross-edge optical
                 * margin capture into the bar's bottom capsule rim! */
                p[0] = 20;
                p[1] = 255;
                p[2] = 40;
                p[3] = 255;
            } else if (x < 160u) {
                /* Left half under Capsule 1: vivid warm crimson/amber pattern */
                uint8_t stripe = ((x / 6u + y / 6u) & 1u) ? 250u : 195u;
                p[0] = stripe;
                p[1] = 35;
                p[2] = 20;
                p[3] = 255;
            } else {
                /* Right half under Capsules 2 & 3: vivid cool cobalt/cyan pattern */
                uint8_t stripe = ((x / 6u + y / 6u) & 1u) ? 250u : 190u;
                p[0] = 18;
                p[1] = 95;
                p[2] = stripe;
                p[3] = 255;
            }
        }
    }
    ssize_t wr = write(fd, buf, bytes);
    CHECK(wr == static_cast<ssize_t>(bytes));
    std::free(buf);
    return fd;
}
// Exercise renderer fallbacks without any hand-authored scene or shader.
static std::vector<uint8_t> replay_glass(unsigned count, size_t workspace, float hover_x = 24.f)
{
    bool bound = count == 0;
    const unsigned width = bound ? 320 : count == 1 ? 160 : 64, height = bound ? 68 : 48;
    const unsigned scale = bound ? 240 : count == 1 ? 144 : 150;
    const unsigned w = gb_scale_extent(scale, width), h = gb_scale_extent(scale, height);
    size_t size = (size_t)w * h * 4, cap = size + GB_RENDER_CONTROL;
    std::string config = "schema 1\nview main layout=row { style background=\"#00000000\"; text "
                         "\"\" }\noutput view=main { ";
    if (bound)
        config += "glass appearance=light interactive=#true";
    else if (count == 1)
        config += "glass interactive=#true radius=0 { elements { - 4 0 120 40 } }";
    else {
        config +=
            "glass style=clear appearance=dark interactive=#true radius=14 spacing=0 { elements {";
        for (unsigned i = 0; i < count; ++i)
            config += "- 0 0 48 40; ";
        config += "} }";
    }
    config += " }\n";
    gb_renderer *renderer = nullptr;
    gb_render_service *svc = nullptr;
    CHECK(!gb_renderer_create(&renderer, 16 << 20));
    CHECK(!gb_render_service_create(&svc, renderer, 8 << 20, workspace));
    gb_render_service_damage_mode(svc, GB_REDRAW_ADAPTIVE);
    gb_render_service_set_time(svc, 0);
    int arena = memfd_create("glass-replay", MFD_CLOEXEC);
    CHECK(arena >= 0 && !ftruncate(arena, (off_t)cap));
    uint64_t seq = 0;
    gb_text_geometry target{};
    target.identity = 814;
    target.width = width;
    target.height = height;
    target.pixel_width = w;
    target.pixel_height = h;
    target.scale = scale;
    target.stride = w * 4;
    uint8_t op[GB_RENDER_FRAME_BYTES];
    auto command = [&](unsigned len, int fd) {
        gb_render_result result{};
        gb_render_service_execute(svc, arena, cap, op, len, fd, ++seq, &result);
        if (fd >= 0)
            close(fd);
        if (result.error)
            std::fprintf(stderr, "glass command %" PRIu64 " with %zu bytes failed: %d\n", seq,
                         workspace, result.error);
        CHECK(!result.error);
    };
    int scene = build_glass_scene_fd(config.c_str(), target.identity, 1, width, height, scale,
                                     &target.face);
    CHECK(!gb_render_scene_meta(op, GB_RENDER_SCENE_LOAD, target.identity, 1));
    command(GB_RENDER_META_BYTES, scene);
    if (bound) {
        gb_surface_backdrop backdrop{-1, 1, w, h, width, height, scale, 0., 0.};
        if (workspace == (16u << 20)) {
            // A once-valid descriptor can shrink before first capture.
            // Refuse that frame, then recover on a new binding.
            int broken = make_wallpaper_fd(w, h, true);
            int copy = fcntl(broken, F_DUPFD_CLOEXEC, 0);
            CHECK(copy >= 0 && !gb_render_scene_backdrop(op, target.identity, &backdrop));
            command(GB_RENDER_BACKDROP_BYTES, copy);
            CHECK(!ftruncate(broken, 8));
            close(broken);
            CHECK(!gb_render_scene_frame(op, &target, 1));
            gb_render_result failure{};
            gb_render_service_execute(svc, arena, cap, op, sizeof(op), -1, ++seq, &failure);
            CHECK(failure.error == -EINVAL);
            ++backdrop.revision;
        }
        CHECK(!gb_render_scene_backdrop(op, target.identity, &backdrop));
        command(GB_RENDER_BACKDROP_BYTES, make_wallpaper_fd(w, h, true));
    }
    std::vector<uint8_t> images(3 * size);
    uint64_t previous = 0;
    for (unsigned i = 0; i < 3; ++i) {
        target.face.feedback =
            i == 1 ? gb_glass_feedback{GB_GLASS_HOVER, hover_x, 20.f} : gb_glass_feedback{};
        CHECK(!gb_render_scene_frame(op, &target, 1));
        gb_render_frame_bases(op, previous, previous);
        command(sizeof(op), -1);
        previous = seq;
        CHECK(pread(arena, images.data() + i * size, size, GB_RENDER_CONTROL) == (ssize_t)size);
    }
    CHECK(std::memcmp(images.data(), images.data() + size, size) != 0);
    CHECK(std::memcmp(images.data(), images.data() + 2 * size, size) == 0);
    close(arena);
    gb_render_service_destroy(svc);
    gb_renderer_destroy(renderer);
    return images;
}

static void test_glass_storage_changes()
{
    // A conservative memory fallback must still be able to present the
    // next frame. The original scene and the wallpaper are not re-sent.
    auto reference = replay_glass(0, 16 << 20);
    CHECK(replay_glass(0, 2 << 20) == reference);
    CHECK(replay_glass(0, 1792 << 10) == reference); // Bounded software tiles.
    // At 1.2x the first pixel-space center minus the half-width rounds
    // above 4 * 1.2f. The closed logical left edge still owns the hover.
    CHECK(replay_glass(1, 8 << 20, 4.f) == replay_glass(1, 8 << 20, 25.f));
    // With zero spacing, the hard union of identical shapes is idempotent.
    // Crossing the inline limit must preserve the visible rim.
    CHECK(replay_glass(8, 8 << 20) == replay_glass(9, 8 << 20));
}

static void test_glass_view_controls(bool wallpaper, unsigned mode, size_t budget)
{
    constexpr uint32_t w = 320, h = 68;
    constexpr size_t size = (size_t)w * h * 4, cap = GB_RENDER_CONTROL + size;
    gb_renderer *renderer = nullptr;
    gb_render_service *service = nullptr;
    CHECK(!gb_renderer_create(&renderer, 16 << 20));
    CHECK(!gb_render_service_create(&service, renderer, 8 << 20, budget));
    gb_render_service_damage_mode(service, mode);
    gb_render_service_set_time(service, 0);
    int arena = memfd_create("controls", MFD_CLOEXEC);
    CHECK(arena >= 0 && !ftruncate(arena, cap));
    uint64_t seq = 0, base = 0, revision = 0;
    gb_text_geometry t{};
    t.identity = 913;
    t.width = t.pixel_width = w;
    t.height = t.pixel_height = h;
    t.scale = 120;
    t.stride = w * 4;
    gb_render_result result{};
    uint8_t op[GB_RENDER_FRAME_BYTES];
    auto send = [&](unsigned bytes, int fd) {
        gb_render_service_execute(service, arena, cap, op, bytes, fd, ++seq, &result);
        if (fd >= 0)
            close(fd);
        CHECK(!result.error);
    };
    auto draw = [&](gb_glass_feedback f) {
        t.face.feedback = f;
        CHECK(!gb_render_scene_frame(op, &t, revision));
        gb_render_frame_bases(op, base, base);
        send(sizeof(op), -1);
        base = seq;
        std::vector<uint8_t> pixels(size);
        CHECK(pread(arena, pixels.data(), size, GB_RENDER_CONTROL) == (ssize_t)size);
        if (mode == GB_REDRAW_ADAPTIVE && f.x == 36 && !f.glow && budget == 8u << 20) {
            CHECK((result.flags & GB_RENDER_DAMAGE) && result.damage.count &&
                  result.damage.count != GB_DAMAGE_FULL);
            for (unsigned i = 0; i < result.damage.count; ++i)
                CHECK(result.damage.rects[i].r <= 82);
        }
        return pixels;
    };
    gb_hit_context ctx{};
    auto load = [&](bool controls, bool marked, bool inactive = false) {
        auto kdl = glass_control_scene(controls, marked);
        if (inactive)
            kdl.insert(kdl.find("appearance=dark"), "active=#false ");
        int fd =
            build_glass_scene_fd(kdl.c_str(), t.identity, ++revision, w, h, 120, &t.face, &ctx);
        CHECK(!gb_render_scene_meta(op, GB_RENDER_SCENE_LOAD, t.identity, revision));
        send(GB_RENDER_META_BYTES, fd);
        if (wallpaper && revision == 1) {
            gb_surface_backdrop bd{-1, 1, w, h, w, h, 120, 0., 0.};
            CHECK(!gb_render_scene_backdrop(op, t.identity, &bd));
            send(GB_RENDER_BACKDROP_BYTES, make_wallpaper_fd(w, h, true));
        }
        return draw({});
    };
    auto rest = load(false, true);
    CHECK(load(true, true) == rest);
    auto second =
        glass_hit_owner(ctx, gb_render_service_resource(service), result.hit_geometry, 2, 1);
    check_glass_controls(rest, second, draw);
    // A replacement scene with no visible targets still owns the entire lens.
    (void)draw({GB_GLASS_DOWN, 190, 34, 190, 34, 1, 1, 1, second});
    CHECK(load(true, false) == rest);
    CHECK(draw({GB_GLASS_DOWN, 190, 34, 190, 34, 1, 1, 1, second}) == rest);
    auto nonkey = load(false, false, true);
    CHECK(load(true, false, true) == nonkey);
    CHECK(draw({GB_GLASS_HOVER, 190, 34}) == nonkey);
    if (wallpaper) {
        // The bottom rim is only partially covered. Preserve its SDR
        // headroom even when a distant marker enables the feedback pass.
        t.height = 33;
        t.scale = 144;
        t.pixel_width = 384;
        t.pixel_height = 40;
        t.stride = 384 * 4;
        int fd = build_glass_scene_fd("schema 1\nview main layout=row { text \"\" { style "
                                      "glass=capsule width=80 height=30 } }\n"
                                      "output view=main height=33 { glass style=clear "
                                      "tint_amount=0 radius=0 interactive=view }\n",
                                      t.identity, ++revision, w, t.height, t.scale, &t.face);
        CHECK(!gb_render_scene_meta(op, GB_RENDER_SCENE_LOAD, t.identity, revision));
        send(GB_RENDER_META_BYTES, fd);
        std::vector<uint32_t> wall(384 * 40, 0xffffffff);
        std::fill(wall.end() - 384, wall.end(), 0xff000000);
        fd = memfd_create("clear-edge", MFD_CLOEXEC);
        CHECK(fd >= 0 && write(fd, wall.data(), wall.size() * 4) == (ssize_t)wall.size() * 4);
        gb_surface_backdrop bd{-1, 2, 384, 40, w, 33, 144, 0., 0.};
        CHECK(!gb_render_scene_backdrop(op, t.identity, &bd));
        send(GB_RENDER_BACKDROP_BYTES, fd);
        auto idle = draw({});
        auto hover = draw({GB_GLASS_HOVER, 40, 15});
        CHECK(idle != hover);
        for (unsigned y = 0; y < 40; ++y) {
            size_t begin = (y * 384u + 100u) * 4;
            CHECK(!std::memcmp(idle.data() + begin, hover.data() + begin, (384 - 100) * 4));
        }
    }
    close(arena);
    gb_render_service_destroy(service);
    gb_renderer_destroy(renderer);
}

static void test_liquid_glass_wallpaper_and_live_blur()
{
    const uint32_t w = 320, h = 48, stride = w * 4u;
    const size_t cap = GB_RENDER_CONTROL + static_cast<size_t>(stride) * h + 4096u;
    gb_renderer *r_full = nullptr, *r_part = nullptr;
    gb_render_service *s_full = nullptr, *s_part = nullptr;
    CHECK(gb_renderer_create(&r_full, 16 << 20) == 0 && gb_renderer_create(&r_part, 16 << 20) == 0);
    CHECK(gb_render_service_create(&s_full, r_full, 8 << 20, 16 << 20) == 0 &&
          gb_render_service_create(&s_part, r_part, 8 << 20, 16 << 20) == 0);
    gb_render_service_damage_mode(s_full, GB_REDRAW_FULL);
    gb_render_service_damage_mode(s_part, GB_REDRAW_ADAPTIVE);

    int af = memfd_create("lg-sw-full", MFD_CLOEXEC);
    int ap = memfd_create("lg-sw-part", MFD_CLOEXEC);
    CHECK(af >= 0 && ap >= 0 && ftruncate(af, static_cast<off_t>(cap)) == 0 &&
          ftruncate(ap, static_cast<off_t>(cap)) == 0);
    auto *pxf =
        static_cast<uint8_t *>(mmap(nullptr, cap, PROT_READ | PROT_WRITE, MAP_SHARED, af, 0));
    auto *pxp =
        static_cast<uint8_t *>(mmap(nullptr, cap, PROT_READ | PROT_WRITE, MAP_SHARED, ap, 0));
    CHECK(pxf != MAP_FAILED && pxp != MAP_FAILED);

    /* Capsule 1: x=[16..64], Capsule 2: x=[82..130] (18px gap < spacing=40 -> sdfUnion bridge at
     * x=73!), Capsule 3: x=[262..304] (132px gap -> midpoint x=196 has d_union = 66 - 10 = 56 >
     * 48px 2-sigma shadow reach of 24px shadow_radius -> exact transparent RGBA=(0,0,0,0)!). */
    const char *kdl_v1 =
        "schema 1\n"
        "view main layout=row {\n"
        "    style background=\"#00000000\" align=center { padding 0 16 }\n"
        "    row {\n"
        "        style width=48 height=32 glass=capsule align=center justify=center "
        "margin_right=18\n"
        "        row {\n"
        "            style width=20 height=16 overflow=clip border_radius=4\n"
        "            text \"MMMM\" { style width=32 height=18 flex_shrink=0 foreground=\"#101418\" "
        "background=\"#00ff00\" }\n"
        "        }\n"
        "    }\n"
        "    row {\n"
        "        style width=48 height=32 glass=capsule align=center justify=center "
        "margin_right=132\n"
        "        text \"B2\" { style foreground=\"#101418\" }\n"
        "    }\n"
        "    row {\n"
        "        style width=42 height=44 glass=capsule align=center justify=center\n"
        "        text \"C3\" { style foreground=\"#101418\" }\n"
        "    }\n"
        "}\n"
        "output view=main height=48 {\n"
        "    glass style=regular appearance=light elements=view spacing=40 backdrop=auto\n"
        "}\n";

    gb_surface_face face{};
    gb_hit_context context{};
    int sfd1 = build_glass_scene_fd(kdl_v1, 707, 1, w, h, 120, &face, &context);
    int sfd2 = fcntl(sfd1, F_DUPFD_CLOEXEC, 0);
    CHECK(sfd2 >= 0);

    uint64_t qf = 0, qp = 0, prev_p = 0;
    uint8_t lcmd[GB_RENDER_META_BYTES], bcmd[GB_RENDER_BACKDROP_BYTES], fcmd[GB_RENDER_FRAME_BYTES];
    gb_render_result rr{};

    /* 0. Reject malformed GSB1 commands before and after scene load. */
    gb_surface_backdrop valid_bd{-1, 1, 640, 360, 640, 360, 120, 0.0, 0.0};
    CHECK(gb_render_scene_backdrop(bcmd, 707, &valid_bd) == 0);
    gb_render_service_execute(s_full, af, cap, bcmd, sizeof(bcmd), -1, ++qf, &rr);
    CHECK(rr.error == -ENOENT); /* Scene 707 not loaded yet */

    CHECK(gb_render_scene_meta(lcmd, GB_RENDER_SCENE_LOAD, 707, 1) == 0);
    gb_render_service_execute(s_full, af, cap, lcmd, sizeof(lcmd), sfd1, ++qf, &rr);
    CHECK(rr.error == 0);
    gb_render_service_execute(s_part, ap, cap, lcmd, sizeof(lcmd), sfd2, ++qp, &rr);
    CHECK(rr.error == 0);
    close(sfd1);
    close(sfd2);

    /* Revision 1 without FD when no FD is bound -> -ESTALE */
    gb_render_service_execute(s_full, af, cap, bcmd, sizeof(bcmd), -1, ++qf, &rr);
    CHECK(rr.error == -ESTALE);
    /* Undersized wallpaper FD -> -EINVAL */
    int tiny_fd = memfd_create("tiny-wall", MFD_CLOEXEC);
    CHECK(tiny_fd >= 0 && ftruncate(tiny_fd, 64) == 0);
    gb_render_service_execute(s_full, af, cap, bcmd, sizeof(bcmd), tiny_fd, ++qf, &rr);
    close(tiny_fd);
    CHECK(rr.error == -EINVAL);
    /* Detach (revision 0) with unexpected FD -> -EPROTO */
    gb_surface_backdrop detach_bd{-1, 0, 0, 0, 0, 0, 0, 0.0, 0.0};
    CHECK(gb_render_scene_backdrop(bcmd, 707, &detach_bd) == 0);
    int extra_fd = memfd_create("unexpected-fd", MFD_CLOEXEC);
    CHECK(extra_fd >= 0);
    gb_render_service_execute(s_full, af, cap, bcmd, sizeof(bcmd), extra_fd, ++qf, &rr);
    close(extra_fd);
    CHECK(rr.error == -EPROTO);

    /* 1. Live-blur analytic SDF mode (no wallpaper bound): */
    gb_text_geometry target{};
    target.identity = 707;
    target.width = w;
    target.height = h;
    target.pixel_width = w;
    target.pixel_height = h;
    target.stride = stride;
    target.scale = 120;
    target.background = 0x00000000u;
    target.face = face;

    // A GBV1 marker contains no rectangles. Refuse a frame that
    // disagrees with the admitted scene before it can index the marker.
    CHECK(face.layout);
    target.face.layout = false;
    CHECK(!gb_render_scene_frame(fcmd, &target, 1));
    gb_render_service_execute(s_full, af, cap, fcmd, sizeof(fcmd), -1, ++qf, &rr);
    CHECK(rr.error == -EINVAL);
    target.face = face;
    CHECK(gb_render_scene_frame(fcmd, &target, 1) == 0);
    gb_render_service_execute(s_full, af, cap, fcmd, sizeof(fcmd), -1, ++qf, &rr);
    CHECK(rr.error == 0);
    gb_render_service_execute(s_part, ap, cap, fcmd, sizeof(fcmd), -1, ++qp, &rr);
    CHECK(rr.error == 0);
    prev_p = qp;
    CHECK(std::memcmp(pxf + GB_RENDER_CONTROL, pxp + GB_RENDER_CONTROL,
                      static_cast<size_t>(stride) * h) == 0);

    auto pixel_at = [&](const uint8_t *base, uint32_t x, uint32_t y) -> uint32_t {
        return gb_get_u32(base + GB_RENDER_CONTROL + static_cast<size_t>(y) * stride + x * 4u);
    };
    /* Liquid bridge midpoint between Capsule 1 (right=64) and Capsule 2 (left=82): x=73, y=24 */
    uint32_t bridge_live = pixel_at(pxf, 73, 24);
    CHECK(((bridge_live >> 24) & 0xffu) > 64u);
    /* Wide gap between Capsule 2 (right=130) and Capsule 3 (left=262): x=196, y=24 is outside both
     * sdfUnion and 48px 2-sigma shadow reach -> exact transparent RGBA=(0,0,0,0)! */
    CHECK(pixel_at(pxf, 196, 24) == 0x00000000u);
    /* Exterior sdfShadowPunchout directly below Capsule 1 bottom (y=40 -> y=44 at x=40): */
    uint32_t shadow_live = pixel_at(pxf, 40, 44);
    uint32_t shadow_a = (shadow_live >> 24) & 0xffu;
    CHECK(shadow_a > 0u && shadow_a < 48u);
    /* Directional specular rim lighting on Capsule 3: top edge (y=2) vs interior (y=9) at x=283: */
    uint32_t rim_top = pixel_at(pxf, 283, 2);
    uint32_t body_mid = pixel_at(pxf, 283, 9);
    CHECK(((rim_top >> 24) & 0xffu) >= ((body_mid >> 24) & 0xffu) && rim_top != body_mid);

    auto *live_snapshot = static_cast<uint8_t *>(std::malloc(static_cast<size_t>(stride) * h));
    CHECK(live_snapshot != nullptr);
    std::memcpy(live_snapshot, pxf + GB_RENDER_CONTROL, static_cast<size_t>(stride) * h);

    /* 2. Output-aligned Wallpaper Optical Refraction (GSB1 bind revision 1): */
    int wall1 = make_wallpaper_fd(640, 360, false);
    int wall1_dup = fcntl(wall1, F_DUPFD_CLOEXEC, 0);
    CHECK(wall1_dup >= 0);
    CHECK(gb_render_scene_backdrop(bcmd, 707, &valid_bd) == 0);
    gb_render_service_execute(s_full, af, cap, bcmd, sizeof(bcmd), wall1, ++qf, &rr);
    CHECK(rr.error == 0);
    gb_render_service_execute(s_part, ap, cap, bcmd, sizeof(bcmd), wall1_dup, ++qp, &rr);
    CHECK(rr.error == 0);
    close(wall1);
    close(wall1_dup);

    CHECK(gb_render_scene_frame(fcmd, &target, 1) == 0);
    gb_render_service_execute(s_full, af, cap, fcmd, sizeof(fcmd), -1, ++qf, &rr);
    CHECK(rr.error == 0);
    gb_render_frame_bases(fcmd, prev_p, prev_p);
    gb_render_service_execute(s_part, ap, cap, fcmd, sizeof(fcmd), -1, ++qp, &rr);
    CHECK(rr.error == 0);
    prev_p = qp;
    CHECK(std::memcmp(pxf + GB_RENDER_CONTROL, pxp + GB_RENDER_CONTROL,
                      static_cast<size_t>(stride) * h) == 0);

    /* Capsule 1 (x=28, y=12, over warm crimson wallpaper) vs Capsule 3 (x=283, y=12, over cool
     * cobalt wallpaper): verify refracted RGB reflects output wallpaper and inter-capsule gap stays
     * transparent! */
    uint32_t cap1_wall1 = pixel_at(pxf, 28, 12);
    uint32_t cap2_wall1 = pixel_at(pxf, 283, 12);
    uint32_t c1_r = (cap1_wall1 >> 16) & 0xffu, c1_b = cap1_wall1 & 0xffu;
    uint32_t c2_r = (cap2_wall1 >> 16) & 0xffu, c2_b = cap2_wall1 & 0xffu;
    CHECK(((cap1_wall1 >> 24) & 0xffu) == 255u && ((cap2_wall1 >> 24) & 0xffu) == 255u);
    CHECK(c1_r > c1_b + 30u && c2_b > c2_r + 30u);
    CHECK(pixel_at(pxf, 196, 24) == 0x00000000u);

    // Exercise the interaction path on a retained scene, with no new scene
    // or wallpaper revision. The same smooth field joins the first two
    // capsules. Only a control's own mask receives its hover and press.
    context.geometry = rr.hit_geometry;
    gb_hit_image *hits = nullptr;
    CHECK(gb_hit_image_map(&hits, gb_render_service_resource(s_part), &context, 1 << 20) == 0);
    uint32_t nboxes = 0;
    const gb_material_box *boxes = gb_hit_image_materials(hits, &nboxes);
    CHECK(nboxes == 3);
    uint64_t first = boxes[0].source + 1, second = boxes[1].source + 1;
    gb_hit_image_release(hits);
    auto replay = [&](gb_glass_feedback feedback) {
        target.face.feedback = feedback;
        CHECK(gb_render_scene_frame(fcmd, &target, 1) == 0);
        gb_render_service_execute(s_full, af, cap, fcmd, sizeof(fcmd), -1, ++qf, &rr);
        CHECK(rr.error == 0);
        gb_render_frame_bases(fcmd, prev_p, prev_p);
        gb_render_service_execute(s_part, ap, cap, fcmd, sizeof(fcmd), -1, ++qp, &rr);
        CHECK(rr.error == 0);
        prev_p = qp;
        CHECK(!std::memcmp(pxf + GB_RENDER_CONTROL, pxp + GB_RENDER_CONTROL, (size_t)stride * h));
    };
    uint32_t neighbor = pixel_at(pxf, 106, 12);
    std::vector<uint8_t> rest(pxf + GB_RENDER_CONTROL,
                              pxf + GB_RENDER_CONTROL + (size_t)stride * h);
    replay({GB_GLASS_HOVER, 73, 24}); // Liquid bridge, with no input owner.
    CHECK(!std::memcmp(rest.data(), pxf + GB_RENDER_CONTROL, rest.size()));
    replay({GB_GLASS_HOVER, 28, 12});
    uint32_t hover = pixel_at(pxf, 28, 12);
    CHECK((hover & 255) + 9 <= c1_b && pixel_at(pxf, 106, 12) == neighbor);
    replay({GB_GLASS_DOWN, 28, 12, 28, 12, 1, 1, 1, second});
    CHECK(pixel_at(pxf, 28, 12) == hover); // Wrong source cannot take over the press.
    replay({GB_GLASS_DOWN, 28, 12, 28, 12, 1, 1, 1, first});
    CHECK(pixel_at(pxf, 28, 12) != hover && pixel_at(pxf, 106, 12) == neighbor);
    CHECK(pixel_at(pxf, 283, 12) == cap2_wall1);
    std::vector<uint8_t> fixed_label(pxf + GB_RENDER_CONTROL,
                                     pxf + GB_RENDER_CONTROL + (size_t)stride * h);
    target.face.interactive = true;
    replay({GB_GLASS_DOWN, 28, 12, 28, 12, 1, 1, 1, first});
    check_label_lift(fixed_label.data(), pxf + GB_RENDER_CONTROL, w, h);
    CHECK((rr.flags & GB_RENDER_REGIONS) && !rr.opaque_regions.length);
    replay({GB_GLASS_DOWN, 28, 12, 28, 12, 1.5f, 1, 1, first});
    replay({GB_GLASS_HOVER, 28, 12, 28, 12, -0.25f, 0.25f, 3, first});
    replay({GB_GLASS_HOVER, 106, 12, 28, 12, -0.1f, 0.3f, 3, first});
    CHECK(pixel_at(pxf, 106, 12) != neighbor && pixel_at(pxf, 283, 12) == cap2_wall1);
    replay({});
    CHECK(!std::memcmp(rest.data(), pxf + GB_RENDER_CONTROL, rest.size()));
    CHECK(rr.opaque_regions.length);
    check_delegated_popup(target.face, first, pxf + GB_RENDER_CONTROL, w, h, replay);
    target.face.interactive = false;
    target.face.material.tint_amount = 1;
    replay({});
    CHECK(pixel_at(pxf, 28, 12) != cap1_wall1 && pixel_at(pxf, 283, 12) != cap2_wall1);
    target.face.material.tint_amount = face.material.tint_amount;
    replay({});
    CHECK(!std::memcmp(rest.data(), pxf + GB_RENDER_CONTROL, rest.size()));

    /* 3. Cross-edge optical margin sampling: replace wallpaper with revision 2 where ONLY pixels
     * outside the bar (y >= 48) change from black to neon green! Capsule 3's bottom rim (y=45, 3px
     * inside the y=48 bar edge) blurs & refracts across y=48 into the surrounding output wallpaper,
     * so its green channel increases! */
    uint32_t bottom_rim_before = pixel_at(pxf, 283, 45);
    // A frame-local transition crop must produce the same result as a
    // fresh full-output bind, without replacing the retained wallpaper.
    uint8_t moving[GB_RENDER_FRAME_BYTES + GB_RENDER_FRAME_CROP_BYTES];
    CHECK(!gb_render_scene_frame(moving, &target, 1));
    gb_put_u32(moving + 4, sizeof moving);
    int part = make_wallpaper_fd(336, 80, true);
    auto draw_crop = [&](uint64_t base, uint64_t revision, wm_backdrop_rect rect, int fd) {
        gb_render_frame_crop(moving, base, revision, rect, false);
        gb_render_service_execute(s_full, af, cap, moving, sizeof moving, fd, ++qf, &rr);
        return rr.error;
    };
    wm_backdrop_rect region{0, 0, 336, 80};
    CHECK(draw_crop(1, 2, region, -1) == -EPROTO);
    CHECK(draw_crop(3, 4, region, part) == -ESTALE);
    CHECK(draw_crop(1, 1, region, part) == -EINVAL);
    CHECK(draw_crop(1, 2, {0, 0, 641, 80}, part) == -EINVAL);
    CHECK(draw_crop(1, 2, {0, 0, 336, 48}, part) == -ESTALE);
    CHECK(!draw_crop(1, 2, region, part));
    close(part);
    std::vector<uint8_t> moving_pixels(pxf + GB_RENDER_CONTROL,
                                       pxf + GB_RENDER_CONTROL + rest.size());
    CHECK(moving_pixels != rest);
    replay({});
    CHECK(!std::memcmp(rest.data(), pxf + GB_RENDER_CONTROL, rest.size()));
    int wall2 = make_wallpaper_fd(640, 360, true);
    int wall2_dup = fcntl(wall2, F_DUPFD_CLOEXEC, 0);
    CHECK(wall2_dup >= 0);
    gb_surface_backdrop rev2_bd{-1, 2, 640, 360, 640, 360, 120, 0.0, 0.0};
    CHECK(gb_render_scene_backdrop(bcmd, 707, &rev2_bd) == 0);
    gb_render_service_execute(s_full, af, cap, bcmd, sizeof(bcmd), wall2, ++qf, &rr);
    CHECK(rr.error == 0);
    gb_render_service_execute(s_part, ap, cap, bcmd, sizeof(bcmd), wall2_dup, ++qp, &rr);
    CHECK(rr.error == 0);
    close(wall2);
    close(wall2_dup);

    CHECK(gb_render_scene_frame(fcmd, &target, 1) == 0);
    gb_render_service_execute(s_full, af, cap, fcmd, sizeof(fcmd), -1, ++qf, &rr);
    CHECK(rr.error == 0);
    gb_render_frame_bases(fcmd, prev_p, prev_p);
    gb_render_service_execute(s_part, ap, cap, fcmd, sizeof(fcmd), -1, ++qp, &rr);
    CHECK(rr.error == 0);
    prev_p = qp;
    CHECK(std::memcmp(pxf + GB_RENDER_CONTROL, pxp + GB_RENDER_CONTROL,
                      static_cast<size_t>(stride) * h) == 0);
    uint32_t bottom_rim_after = pixel_at(pxf, 283, 45);
    CHECK(!std::memcmp(moving_pixels.data(), pxf + GB_RENDER_CONTROL, rest.size()));
    CHECK(((bottom_rim_after >> 8) & 0xffu) > ((bottom_rim_before >> 8) & 0xffu));

    /* 4. Placement shift on same revision without resending FD (bar_wl_x = 160.0 moves Capsule 1
     * over the blue half of the wallpaper!): */
    gb_surface_backdrop shifted_bd{-1, 2, 640, 360, 640, 360, 120, 160.0, 0.0};
    CHECK(gb_render_scene_backdrop(bcmd, 707, &shifted_bd) == 0);
    gb_render_service_execute(s_full, af, cap, bcmd, sizeof(bcmd), -1, ++qf, &rr);
    CHECK(rr.error == 0);
    gb_render_service_execute(s_part, ap, cap, bcmd, sizeof(bcmd), -1, ++qp, &rr);
    CHECK(rr.error == 0);

    CHECK(gb_render_scene_frame(fcmd, &target, 1) == 0);
    gb_render_service_execute(s_full, af, cap, fcmd, sizeof(fcmd), -1, ++qf, &rr);
    CHECK(rr.error == 0);
    gb_render_frame_bases(fcmd, prev_p, prev_p);
    gb_render_service_execute(s_part, ap, cap, fcmd, sizeof(fcmd), -1, ++qp, &rr);
    CHECK(rr.error == 0);
    prev_p = qp;
    CHECK(std::memcmp(pxf + GB_RENDER_CONTROL, pxp + GB_RENDER_CONTROL,
                      static_cast<size_t>(stride) * h) == 0);
    uint32_t cap1_shifted = pixel_at(pxf, 28, 14);
    CHECK((cap1_shifted & 0xffu) > ((cap1_shifted >> 16) & 0xffu) + 30u);

    /* 5. Partial-damage text update while wallpaper refraction is active: */
    const char *kdl_v2 =
        "schema 1\n"
        "view main layout=row {\n"
        "    style background=\"#00000000\" align=center { padding 0 16 }\n"
        "    row {\n"
        "        style width=48 height=32 glass=capsule align=center justify=center "
        "margin_right=18\n"
        "        text \"A1\" { style foreground=\"#101418\" }\n"
        "    }\n"
        "    row {\n"
        "        style width=48 height=32 glass=capsule align=center justify=center "
        "margin_right=132\n"
        "        text \"Up\" { style foreground=\"#101418\" }\n"
        "    }\n"
        "    row {\n"
        "        style width=42 height=44 glass=capsule align=center justify=center\n"
        "        text \"C3\" { style foreground=\"#101418\" }\n"
        "    }\n"
        "}\n"
        "output view=main height=48 {\n"
        "    glass style=regular appearance=light elements=view spacing=40 backdrop=auto\n"
        "}\n";
    gb_surface_face face2{};
    int ufd1 = build_glass_scene_fd(kdl_v2, 707, 2, w, h, 120, &face2);
    int ufd2 = fcntl(ufd1, F_DUPFD_CLOEXEC, 0);
    CHECK(ufd2 >= 0);
    CHECK(gb_render_scene_meta(lcmd, GB_RENDER_SCENE_LOAD, 707, 2) == 0);
    gb_render_service_execute(s_full, af, cap, lcmd, sizeof(lcmd), ufd1, ++qf, &rr);
    CHECK(rr.error == 0);
    gb_render_service_execute(s_part, ap, cap, lcmd, sizeof(lcmd), ufd2, ++qp, &rr);
    CHECK(rr.error == 0);
    close(ufd1);
    close(ufd2);
    CHECK(gb_render_scene_frame(fcmd, &target, 2) == 0);
    gb_render_service_execute(s_full, af, cap, fcmd, sizeof(fcmd), -1, ++qf, &rr);
    CHECK(rr.error == 0);
    gb_render_frame_bases(fcmd, prev_p, prev_p);
    gb_render_service_execute(s_part, ap, cap, fcmd, sizeof(fcmd), -1, ++qp, &rr);
    CHECK(rr.error == 0);
    prev_p = qp;
    CHECK(std::memcmp(pxf + GB_RENDER_CONTROL, pxp + GB_RENDER_CONTROL,
                      static_cast<size_t>(stride) * h) == 0);

    /* 6. Detach backdrop (revision = 0) and reload rev 3 matching rev 1: pixels must match
     * live_snapshot bit-for-bit! */
    CHECK(gb_render_scene_backdrop(bcmd, 707, &detach_bd) == 0);
    gb_render_service_execute(s_full, af, cap, bcmd, sizeof(bcmd), -1, ++qf, &rr);
    CHECK(rr.error == 0);
    gb_render_service_execute(s_part, ap, cap, bcmd, sizeof(bcmd), -1, ++qp, &rr);
    CHECK(rr.error == 0);

    int rfd1 = build_glass_scene_fd(kdl_v1, 707, 3, w, h, 120, &face2);
    int rfd2 = fcntl(rfd1, F_DUPFD_CLOEXEC, 0);
    CHECK(rfd2 >= 0);
    CHECK(gb_render_scene_meta(lcmd, GB_RENDER_SCENE_LOAD, 707, 3) == 0);
    gb_render_service_execute(s_full, af, cap, lcmd, sizeof(lcmd), rfd1, ++qf, &rr);
    CHECK(rr.error == 0);
    gb_render_service_execute(s_part, ap, cap, lcmd, sizeof(lcmd), rfd2, ++qp, &rr);
    CHECK(rr.error == 0);
    close(rfd1);
    close(rfd2);
    CHECK(gb_render_scene_frame(fcmd, &target, 3) == 0);
    gb_render_service_execute(s_full, af, cap, fcmd, sizeof(fcmd), -1, ++qf, &rr);
    CHECK(rr.error == 0);
    gb_render_frame_bases(fcmd, prev_p, prev_p);
    gb_render_service_execute(s_part, ap, cap, fcmd, sizeof(fcmd), -1, ++qp, &rr);
    CHECK(rr.error == 0);
    prev_p = qp;
    CHECK(
        std::memcmp(pxf + GB_RENDER_CONTROL, live_snapshot, static_cast<size_t>(stride) * h) == 0 &&
        std::memcmp(pxp + GB_RENDER_CONTROL, live_snapshot, static_cast<size_t>(stride) * h) == 0);
    std::free(live_snapshot);

    /* 7. Dense >8-element cluster (10 adjacent GGE1 pills with spacing=36 -> single connected
     * cluster exercising wm_panel_cluster_raster_sdf RGBA16F texture sampling in both live-blur and
     * wallpaper refraction modes!): */
    const char *kdl_dense =
        "schema 1\n"
        "view main layout=row {\n"
        "    style background=\"#00000000\" align=center\n"
        "    text \"\" { style foreground=\"#ffffff\" }\n"
        "}\n"
        "output view=main height=48 {\n"
        "    glass style=clear appearance=dark radius=10 spacing=36 {\n"
        "        elements {\n"
        "            - 8 10 22 28; - 34 10 22 28; - 60 10 22 28; - 86 10 22 28; - 112 10 22 28\n"
        "            - 138 10 22 28; - 164 10 22 28; - 190 10 22 28; - 216 10 22 28; - 242 10 22 "
        "28\n"
        "        }\n"
        "    }\n"
        "}\n";
    gb_surface_face dense_face{};
    int dfd = build_glass_scene_fd(kdl_dense, 708, 1, w, h, 120, &dense_face);
    CHECK(gb_render_scene_meta(lcmd, GB_RENDER_SCENE_LOAD, 708, 1) == 0);
    gb_render_service_execute(s_part, ap, cap, lcmd, sizeof(lcmd), dfd, ++qp, &rr);
    CHECK(!rr.error);
    prev_p = 0;
    gb_render_service_execute(s_full, af, cap, lcmd, sizeof(lcmd), dfd, ++qf, &rr);
    close(dfd);
    CHECK(rr.error == 0);
    target.identity = 708;
    target.face = dense_face;
    CHECK(gb_render_scene_frame(fcmd, &target, 1) == 0);
    gb_render_service_execute(s_full, af, cap, fcmd, sizeof(fcmd), -1, ++qf, &rr);
    CHECK(rr.error == 0);
    /* Inside pill 1 (x=19, y=24) and bridge between pill 5 & 6 (x=136, y=24) covered; far right
     * x=312, y=24 transparent! */
    CHECK(((pixel_at(pxf, 19, 24) >> 24) & 0xffu) > 40u &&
          ((pixel_at(pxf, 136, 24) >> 24) & 0xffu) > 40u && pixel_at(pxf, 312, 24) == 0x00000000u);

    // Over live mid-gray, clear dark glass starts with RGB == alpha.
    // Positive hover must be able to raise coverage as well as the color.
    auto on_gray = [](uint32_t color) { return 2u * (color & 255u) + 255u - (color >> 24); };
    auto resting_clear = pixel_at(pxf, 19, 24);
    auto adjacent_clear = pixel_at(pxf, 253, 24);
    replay({GB_GLASS_HOVER, 19, 24});
    CHECK(on_gray(pixel_at(pxf, 19, 24)) >= on_gray(resting_clear) + 38u);
    CHECK(pixel_at(pxf, 253, 24) == adjacent_clear);
    replay({});
    CHECK(pixel_at(pxf, 19, 24) == resting_clear);
    int wall3 = make_wallpaper_fd(640, 360, false);
    CHECK(gb_render_scene_backdrop(bcmd, 708, &valid_bd) == 0);
    gb_render_service_execute(s_part, ap, cap, bcmd, sizeof(bcmd), wall3, ++qp, &rr);
    CHECK(!rr.error);
    gb_render_service_execute(s_full, af, cap, bcmd, sizeof(bcmd), wall3, ++qf, &rr);
    close(wall3);
    CHECK(rr.error == 0);
    CHECK(gb_render_scene_frame(fcmd, &target, 1) == 0);
    gb_render_service_execute(s_full, af, cap, fcmd, sizeof(fcmd), -1, ++qf, &rr);
    CHECK(rr.error == 0);
    uint32_t dp_left = pixel_at(pxf, 19, 24), dp_right = pixel_at(pxf, 253, 24);
    CHECK(((dp_left >> 16) & 0xffu) > (dp_left & 0xffu) &&
          (dp_right & 0xffu) > ((dp_right >> 16) & 0xffu) && pixel_at(pxf, 312, 24) == 0x00000000u);
    std::memcpy(rest.data(), pxf + GB_RENDER_CONTROL, rest.size());
    replay({GB_GLASS_HOVER, 253, 24});
    CHECK(pixel_at(pxf, 19, 24) == dp_left && pixel_at(pxf, 253, 24) != dp_right);
    replay({GB_GLASS_DOWN, 19, 24, 19, 24, 1.25f, 1, 1});
    CHECK(pixel_at(pxf, 19, 24) != dp_left && pixel_at(pxf, 253, 24) == dp_right);
    replay({});
    CHECK(!std::memcmp(rest.data(), pxf + GB_RENDER_CONTROL, rest.size()));

    /* 8. Fractional scale 1.25x (150) on odd logical dimensions (bar 253x33 -> 317x42 px, output
     * wallpaper 513x291 -> 642x364 px) verifying exact wp_viewport 24.8 sub-pixel alignment and
     * full-vs-partial damage parity: */
    const uint32_t fw = 253, fh = 33;
    const uint32_t fpw = gb_scale_extent(150, fw), fph = gb_scale_extent(150, fh);
    const uint32_t fstride = fpw * 4u;
    const size_t fcap = GB_RENDER_CONTROL + static_cast<size_t>(fstride) * fph + 4096u;
    CHECK(ftruncate(af, static_cast<off_t>(fcap)) == 0 &&
          ftruncate(ap, static_cast<off_t>(fcap)) == 0);
    munmap(pxf, cap);
    munmap(pxp, cap);
    pxf = static_cast<uint8_t *>(mmap(nullptr, fcap, PROT_READ | PROT_WRITE, MAP_SHARED, af, 0));
    pxp = static_cast<uint8_t *>(mmap(nullptr, fcap, PROT_READ | PROT_WRITE, MAP_SHARED, ap, 0));
    CHECK(pxf != MAP_FAILED && pxp != MAP_FAILED);

    gb_surface_face frac_face{};
    int ffd1 = build_glass_scene_fd(kdl_v1, 709, 1, fw, fh, 150, &frac_face);
    int ffd2 = fcntl(ffd1, F_DUPFD_CLOEXEC, 0);
    CHECK(ffd2 >= 0);
    CHECK(gb_render_scene_meta(lcmd, GB_RENDER_SCENE_LOAD, 709, 1) == 0);
    gb_render_service_execute(s_full, af, fcap, lcmd, sizeof(lcmd), ffd1, ++qf, &rr);
    CHECK(rr.error == 0);
    gb_render_service_execute(s_part, ap, fcap, lcmd, sizeof(lcmd), ffd2, ++qp, &rr);
    CHECK(rr.error == 0);
    close(ffd1);
    close(ffd2);

    const uint32_t w_wl_w = 513, w_wl_h = 291;
    const uint32_t w_px_w = gb_scale_extent(150, w_wl_w), w_px_h = gb_scale_extent(150, w_wl_h);
    int wall_frac1 = make_wallpaper_fd(w_px_w, w_px_h, true);
    int wall_frac2 = fcntl(wall_frac1, F_DUPFD_CLOEXEC, 0);
    CHECK(wall_frac2 >= 0);
    gb_surface_backdrop frac_bd{-1, 1, w_px_w, w_px_h, w_wl_w, w_wl_h, 150, 7.0, 5.0};
    CHECK(gb_render_scene_backdrop(bcmd, 709, &frac_bd) == 0);
    gb_render_service_execute(s_full, af, fcap, bcmd, sizeof(bcmd), wall_frac1, ++qf, &rr);
    CHECK(rr.error == 0);
    gb_render_service_execute(s_part, ap, fcap, bcmd, sizeof(bcmd), wall_frac2, ++qp, &rr);
    CHECK(rr.error == 0);
    close(wall_frac1);
    close(wall_frac2);

    gb_text_geometry ftarget{};
    ftarget.identity = 709;
    ftarget.width = fw;
    ftarget.height = fh;
    ftarget.pixel_width = fpw;
    ftarget.pixel_height = fph;
    ftarget.stride = fstride;
    ftarget.scale = 150;
    ftarget.background = 0x00000000u;
    ftarget.face = frac_face;
    CHECK(gb_render_scene_frame(fcmd, &ftarget, 1) == 0);
    gb_render_service_execute(s_full, af, fcap, fcmd, sizeof(fcmd), -1, ++qf, &rr);
    CHECK(rr.error == 0);
    gb_render_service_execute(s_part, ap, fcap, fcmd, sizeof(fcmd), -1, ++qp, &rr);
    CHECK(rr.error == 0);
    CHECK(std::memcmp(pxf + GB_RENDER_CONTROL, pxp + GB_RENDER_CONTROL,
                      static_cast<size_t>(fstride) * fph) == 0);

    munmap(pxf, fcap);
    munmap(pxp, fcap);
    close(af);
    close(ap);
    gb_render_service_destroy(s_full);
    gb_render_service_destroy(s_part);
    gb_renderer_destroy(r_full);
    gb_renderer_destroy(r_part);
}
static void run()
{
    test_software_partial_damage_parity();
    test_property_transitions_and_settled_idle();
    test_terminal_console_spans_zero_seam();
    test_wave6_measure_and_hover_render();
    test_marquee_overflow_and_idle();
    test_fractional_presnapped_zero_seam_and_parity();
    test_persistent_geometry_gsp2_firewall_and_regions();
    test_follower_240hz_zero_relayout();
    test_glass_storage_changes();
    for (bool wallpaper : {false, true}) {
        test_glass_view_controls(wallpaper, GB_REDRAW_FULL, 8 << 20);
        test_glass_view_controls(wallpaper, GB_REDRAW_ADAPTIVE, 8 << 20);
    }
    test_glass_view_controls(false, GB_REDRAW_ADAPTIVE, 240 << 10);
    test_liquid_glass_wallpaper_and_live_blur();
    software_glass_fixtures(nullptr);
    gb_renderer_purge_caches();
    std::puts("scene_wave1_render (software): F16 7-mode partial-damage pixel parity, property "
              "transitions, zero-seam console_spans, intrinsic measurement, marquee, fractional "
              "pre-snapped zero-seam parity, persistent GSP2/firewall/regions, and 240Hz follower "
              "passed");
}
} // namespace suite_scene_wave1_sw

int main(int argc, char **argv)
{
    if (argc == 6 && !std::strcmp(argv[1], "--glass-popup")) {
        suite_scene_wave1_sw::software_popup(argv + 2);
        gb_renderer_purge_caches();
        return 0;
    }
    if (argc == 3 && !std::strcmp(argv[1], "--glass-frames")) {
        suite_scene_wave1_sw::software_glass_fixtures(argv[2]);
        gb_renderer_purge_caches();
        return 0;
    }
    CHECK(argc == 1);
    suite_typography_render::run();
    suite_typography_color_pq::run();
    suite_flow_render::run();
    suite_box_render::run();
    suite_geometry_render::run();
    suite_paint_render::run();
    suite_pixel_render::run();
    suite_scene_service_render::run();
    suite_scene_pixel_render::run();
    suite_scene_wave1_sw::run();
    return 0;
}
