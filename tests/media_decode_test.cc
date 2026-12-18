#include "helpers/cover_png.h"
#include "media/decode.h"
#include "media/pq_encode.h"
#include "protocol/pq_math.h"
#include <array>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <jpeglib.h>
#include <lcms2.h>
#include <png.h>
#include <unistd.h>
#include <vector>
#include <webp/encode.h>
#include <webp/mux.h>

#define REQUIRE(x)                                                                                 \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            std::fprintf(stderr, "%s:%d %s\n", __FILE__, __LINE__, #x);                            \
            std::abort();                                                                          \
        }                                                                                          \
    } while (false)
using Bytes = std::vector<uint8_t>;
struct Plane {
    uint32_t width, height;
    gb_pixel_order order;
    std::vector<uint32_t> pixels, original;
    Bytes scratch;
    bool single_plane = false, deferred = false;
};
static int oriented(void *owner, size_t bytes, void **dst, uint8_t **map)
{
    auto &p = *static_cast<Plane *>(owner);
    if (p.deferred) {
        p.original.swap(p.pixels);
        p.pixels.resize(p.original.size());
    } else
        p.scratch.resize(bytes);
    *dst = p.pixels.data();
    *map = p.scratch.data();
    return 0;
}
static int allocate(void *owner, uint32_t w, uint32_t h, gb_pixel_order order, size_t scratch,
                    bool defer_file, gb_media_plane *out)
{
    auto &p = *static_cast<Plane *>(owner);
    REQUIRE(p.pixels.empty());
    p.width = w;
    p.order = order;
    p.deferred = defer_file && !p.single_plane;
    p.height = h;
    p.pixels.resize(static_cast<size_t>(w) * h * (gb_pixel_size(order) / 4));
    p.scratch.resize(scratch);
    *out = {p.pixels.data(), p.scratch.data(), 1u << 24, oriented};
    return 0;
}
static Plane decode(const Bytes &bytes, bool single = false)
{
    Plane p{};
    p.single_plane = single;
    REQUIRE(!gb_media_decode(bytes.data(), bytes.size(), allocate, &p));
    return p;
}
static Bytes tiff(unsigned origin)
{
    return {
        'I', 'I', 42, 0, 8, 0, 0, 0, 1, 0, 0x12, 1, 3, 0, 1, 0, 0, 0, static_cast<uint8_t>(origin),
        0,   0,   0,  0, 0, 0, 0};
}
static uint16_t high_code(unsigned pixel, unsigned channel)
{
    return (uint16_t)((1u + 10937u * pixel + 139u * channel) & 65535u);
}
static Bytes make_png(unsigned origin, const Bytes &profile = {}, unsigned width = 3,
                      unsigned height = 2, bool deep = false, bool pq = false,
                      unsigned transfer = 16, int type = PNG_COLOR_TYPE_RGBA, bool key = false)
{
    Bytes data, exif = tiff(origin);
    auto *w = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    auto *info = png_create_info_struct(w);
    REQUIRE(w && info);
    png_set_write_fn(
        w, &data,
        [](png_structp png, png_bytep bytes, png_size_t n) {
            auto &out = *static_cast<Bytes *>(png_get_io_ptr(png));
            out.insert(out.end(), bytes, bytes + n);
        },
        nullptr);
    REQUIRE(width * height <= sizeof(cover_rgba) / 4);
    png_set_IHDR(w, info, width, height, deep ? 16 : 8, type, 0, 0, 0);
    png_set_eXIf_1(w, info, exif.size(), exif.data());
    if (pq)
        png_set_cICP(w, info, 9, (png_byte)transfer, 0, 1);
    else if (profile.empty())
        png_set_sRGB(w, info, PNG_sRGB_INTENT_RELATIVE);
    else
        png_set_iCCP(w, info, "linear RGB", 0, profile.data(), profile.size());
    if (key) {
        png_color_16 transparency{};
        transparency.gray = high_code(1, 0);
        png_set_tRNS(w, info, nullptr, 0, &transparency);
    }
    png_write_info(w, info);
    for (unsigned y = 0; y < height; ++y) {
        if (deep) {
            unsigned channels = type == PNG_COLOR_TYPE_GRAY         ? 1
                                : type == PNG_COLOR_TYPE_GRAY_ALPHA ? 2
                                                                    : 4;
            Bytes row(width * channels * 2);
            for (unsigned x = 0; x < width; ++x)
                for (unsigned c = 0; c < channels; ++c) {
                    uint16_t v = high_code(y * width + x, channels == 2 && c == 1 ? 3 : c);
                    row[2 * (x * channels + c)] = (uint8_t)(v >> 8);
                    row[2 * (x * channels + c) + 1] = (uint8_t)v;
                }
            png_write_row(w, row.data());
        } else
            png_write_row(w, const_cast<png_bytep>(cover_rgba + y * width * 4));
    }
    png_write_end(w, info);
    png_destroy_write_struct(&w, &info);
    return data;
}
static Bytes jpeg_image(unsigned origin, const Bytes &profile = {})
{
    jpeg_compress_struct c{};
    jpeg_error_mgr error{};
    c.err = jpeg_std_error(&error);
    jpeg_create_compress(&c);
    unsigned char *encoded = nullptr;
    unsigned long n = 0;
    jpeg_mem_dest(&c, &encoded, &n);
    c.image_width = 3;
    c.image_height = 2;
    c.input_components = 4;
    c.in_color_space = JCS_EXT_RGBA;
    jpeg_set_defaults(&c);
    jpeg_set_quality(&c, 98, true);
    jpeg_start_compress(&c, true);
    if (!profile.empty())
        jpeg_write_icc_profile(&c, profile.data(), (unsigned)profile.size());
    Bytes marker{'E', 'x', 'i', 'f', 0, 0};
    auto exif = tiff(origin);
    marker.insert(marker.end(), exif.begin(), exif.end());
    jpeg_write_marker(&c, JPEG_APP0 + 1, marker.data(), marker.size());
    while (c.next_scanline < c.image_height) {
        auto *row = const_cast<uint8_t *>(cover_rgba + c.next_scanline * 12);
        REQUIRE(jpeg_write_scanlines(&c, &row, 1) == 1);
    }
    jpeg_finish_compress(&c);
    Bytes result(encoded, encoded + n);
    jpeg_destroy_compress(&c);
    std::free(encoded);
    return result;
}
static Bytes webp_image(unsigned origin, const Bytes &profile = {})
{
    uint8_t *pixels = nullptr;
    size_t n = WebPEncodeLosslessRGBA(cover_rgba, 3, 2, 12, &pixels);
    REQUIRE(n);
    WebPData bitstream{pixels, n};
    WebPMux *mux = WebPMuxCreate(&bitstream, 0);
    auto bytes = tiff(origin);
    WebPData exif{bytes.data(), bytes.size()}, encoded{};
    if (!profile.empty()) {
        WebPData icc{profile.data(), profile.size()};
        REQUIRE(mux && WebPMuxSetChunk(mux, "ICCP", &icc, 0) == WEBP_MUX_OK);
    }
    REQUIRE(mux && WebPMuxSetChunk(mux, "EXIF", &exif, 0) == WEBP_MUX_OK &&
            WebPMuxAssemble(mux, &encoded) == WEBP_MUX_OK);
    Bytes result(encoded.bytes, encoded.bytes + encoded.size);
    WebPDataClear(&encoded);
    WebPMuxDelete(mux);
    WebPFree(pixels);
    return result;
}
static Bytes linear_profile(bool display_p3 = false)
{
    cmsCIExyY white{0.3127, 0.3290, 1};
    cmsCIExyYTRIPLE primaries{{0.64, 0.33, 1}, {0.30, 0.60, 1}, {0.15, 0.06, 1}};
    if (display_p3)
        primaries = {{.68, .32, 1}, {.265, .69, 1}, {.15, .06, 1}};
    auto *curve = cmsBuildGamma(nullptr, 1.0);
    cmsToneCurve *curves[] = {curve, curve, curve};
    auto profile = cmsCreateRGBProfile(&white, &primaries, curves);
    cmsUInt32Number n;
    REQUIRE(curve && profile && cmsSaveProfileToMem(profile, nullptr, &n));
    Bytes result(n);
    REQUIRE(cmsSaveProfileToMem(profile, result.data(), &n));
    cmsCloseProfile(profile);
    cmsFreeToneCurve(curve);
    return result;
}
static double absolute_sample(const uint8_t *p)
{
    double v = (p[0] + 256u * p[1]) / 65535.0;
    double s = std::pow(v, 32.0 / 2523);
    return 10000 * std::pow(std::max(s - 3424.0 / 4096, 0.0) / (2413.0 / 128 - 2392.0 / 128 * s),
                            16384.0 / 2610);
}
static void other_gamuts()
{
    auto p3 = decode(make_png(1, linear_profile(true)));
    auto hlg = decode(make_png(1, {}, 3, 2, true, true, 18));
    REQUIRE(p3.order == GB_PIXELS_BT2100_PQ_RGBA16 && hlg.order == p3.order);
    static const double to2020[][3] = {
        {.7538330343617214, .19859736905261635, .04756959658566179},
        {.045743848965358325, .9417772198116942, .012478931222948134},
        {-.0012103403545183956, .017601717301089986, .9836086230534283}};
    double p3_error = 0, hlg_error = 0;
    for (unsigned i = 0; i < 6; ++i) {
        double scene[3];
        for (unsigned c = 0; c < 3; ++c) {
            double s = high_code(i, c) / 65535.0;
            constexpr double a = .17883277, b = 1 - 4 * a;
            const double off = .5 - a * std::log(4 * a);
            scene[c] = s <= .5 ? s * s / 3 : (std::exp((s - off) / a) + b) / 12;
        }
        double system = 1000 * std::pow(.2627 * scene[0] + .678 * scene[1] + .0593 * scene[2], .2);
        for (unsigned c = 0; c < 3; ++c) {
            double expected = 0;
            for (unsigned k = 0; k < 3; ++k)
                expected += to2020[c][k] * cover_rgba[4 * i + k] / 255.0;
            double actual = absolute_sample(reinterpret_cast<const uint8_t *>(p3.pixels.data()) +
                                            8 * i + 2 * c);
            p3_error = std::max(p3_error, std::abs(actual - std::max(0.0, 203 * expected)));
            actual = absolute_sample(reinterpret_cast<const uint8_t *>(hlg.pixels.data()) + 8 * i +
                                     2 * c);
            hlg_error = std::max(hlg_error, std::abs(actual - system * scene[c]));
        }
    }
    std::printf(
        "wide source normalization max optical error: linear P3 ICC %.6f cd/m2, HLG %.6f cd/m2\n",
        p3_error, hlg_error);
    REQUIRE(p3_error < .1 && hlg_error < .05);
    for (bool jpeg : {false, true}) {
        auto icc = linear_profile(true);
        auto untagged = decode(jpeg ? jpeg_image(1) : webp_image(1));
        auto tagged = decode(jpeg ? jpeg_image(1, icc) : webp_image(1, icc));
        REQUIRE(untagged.order == GB_PIXELS_RGBA8 && tagged.order == GB_PIXELS_BT2100_PQ_RGBA16);
        auto codes = reinterpret_cast<const uint8_t *>(untagged.pixels.data());
        auto master = reinterpret_cast<const uint8_t *>(tagged.pixels.data());
        double worst = 0;
        for (unsigned i = 0; i < 6; ++i) {
            REQUIRE(master[8 * i + 6] == codes[4 * i + 3] && master[8 * i + 7] == codes[4 * i + 3]);
            if (!codes[4 * i + 3])
                continue;
            for (unsigned c = 0; c < 3; ++c) {
                double v = 0;
                for (unsigned k = 0; k < 3; ++k)
                    v += to2020[c][k] * codes[4 * i + k] / 255.0;
                worst = std::max(worst, std::abs(absolute_sample(master + 8 * i + 2 * c) -
                                                 std::max(0.0, 203 * v)));
            }
        }
        std::printf("%s P3 ICC max optical error %.6f cd/m2\n", jpeg ? "JPEG" : "WebP", worst);
        REQUIRE(worst < .1);
    }
}
static void svg_icons()
{
    const char svg_semi[] =
        "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"4\" height=\"4\" viewBox=\"0 0 4 4\">"
        "<rect width=\"4\" height=\"4\" fill=\"#ff0020\" fill-opacity=\"0.5\"/></svg>";
    Plane p{};
    REQUIRE(!gb_media_decode(svg_semi, sizeof(svg_semi) - 1, allocate, &p));
    REQUIRE(p.width == 4 && p.height == 4 && p.order == GB_PIXELS_RGBA8 && p.pixels.size() == 16);
    const auto *px = reinterpret_cast<const uint8_t *>(p.pixels.data());
    for (unsigned i = 0; i < 16; ++i) {
        REQUIRE(px[4 * i + 0] >= 253 && px[4 * i + 1] == 0 && px[4 * i + 2] >= 30 &&
                px[4 * i + 2] <= 34 && px[4 * i + 3] >= 127 && px[4 * i + 3] <= 129);
    }

    const char svg_viewbox[] =
        "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 16 16\">"
        "<rect x=\"0\" y=\"0\" width=\"16\" height=\"16\" fill=\"#1080ff\"/></svg>";
    Plane scaled{};
    REQUIRE(
        !gb_media_decode_sized(svg_viewbox, sizeof(svg_viewbox) - 1, 32, 24, allocate, &scaled));
    REQUIRE(scaled.width == 32 && scaled.height == 24 && scaled.order == GB_PIXELS_RGBA8);
    const auto *spx = reinterpret_cast<const uint8_t *>(scaled.pixels.data());
    /* Default preserveAspectRatio="xMidYMid meet" centers 16x16 into 24x24 at x=4..27 */
    REQUIRE(spx[0] == 0 && spx[1] == 0 && spx[2] == 0 && spx[3] == 0);
    size_t mid = (12u * 32u + 16u) * 4u;
    REQUIRE(spx[mid + 0] == 0x10 && spx[mid + 1] == 0x80 && spx[mid + 2] == 0xff &&
            spx[mid + 3] == 0xff);

    /* Reject DTD / entity expansion bombs before XML parsing */
    const char bomb[] = "<!DOCTYPE svg [<!ENTITY lol \"lol\">]><svg width=\"4\" height=\"4\"/>";
    Plane rejected{};
    REQUIRE(gb_media_decode(bomb, sizeof(bomb) - 1, allocate, &rejected) == -EBADMSG);

    /* Block external file/URL image references via SandboxResourceProvider */
    const char ext_img[] = "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"4\" height=\"4\">"
                           "<image href=\"file:///etc/passwd\" width=\"4\" height=\"4\"/></svg>";
    Plane sandboxed{};
    REQUIRE(!gb_media_decode(ext_img, sizeof(ext_img) - 1, allocate, &sandboxed));
    for (uint32_t word : sandboxed.pixels)
        REQUIRE(word == 0u);
    std::puts("media SVG: intrinsic/target sizing, straight-alpha unpremultiply, DTD/entity "
              "rejection and zero-external-resource sandbox passed");
}

static void xpm_icons()
{
    /* 1-cpp XPM3 with None transparency, hex colors, named colors, comments and c > m priority */
    const char xpm1[] = "/* XPM */\n"
                        "static const char *const icon_xpm[] = {\n"
                        "/* width height ncolors cpp [x_hot y_hot] */\n"
                        "\"4 2 5 1 0 0\",\n"
                        "\".\tc None\",\n"
                        "\"r\tm white\tc #ff2040\",\n"
                        "\"g\tc lime\",\n"
                        "\"b\tc #123456789abc\",\n"
                        "\"h\tc gray50\",\n"
                        "/* pixels */\n"
                        "\".rgb\",\n"
                        "\"h.rg\"\n"
                        "};\n";
    Plane p1{};
    REQUIRE(!gb_media_decode(xpm1, sizeof(xpm1) - 1, allocate, &p1));
    REQUIRE(p1.width == 4 && p1.height == 2 && p1.order == GB_PIXELS_RGBA8 &&
            p1.pixels.size() == 8);
    const auto *px1 = reinterpret_cast<const uint8_t *>(p1.pixels.data());
    /* Row 0: None, #ff2040, lime(0,255,0), 16-bit #123456789abc -> (0x12, 0x56, 0x9a, 0xff) */
    REQUIRE(px1[0] == 0 && px1[1] == 0 && px1[2] == 0 && px1[3] == 0);
    REQUIRE(px1[4] == 0xff && px1[5] == 0x20 && px1[6] == 0x40 && px1[7] == 0xff);
    REQUIRE(px1[8] == 0x00 && px1[9] == 0xff && px1[10] == 0x00 && px1[11] == 0xff);
    REQUIRE(px1[12] == 0x12 && px1[13] == 0x56 && px1[14] == 0x9a && px1[15] == 0xff);
    /* Row 1: gray50(128,128,128), None */
    REQUIRE(px1[16] == 128 && px1[17] == 128 && px1[18] == 128 && px1[19] == 255);
    REQUIRE(px1[20] == 0 && px1[21] == 0 && px1[22] == 0 && px1[23] == 0);

    /* 2-cpp XPM3 with binary-searched multi-byte keys */
    const char xpm2[] = "/* XPM */\n"
                        "static char *xpm2[] = {\n"
                        "\"2 2 3 2\",\n"
                        "\".. c transparent\",\n"
                        "\"ab c #369\",\n"
                        "\"cd c gold\",\n"
                        "\"abcd\",\n"
                        "\"..ab\"\n"
                        "};\n";
    Plane p2{};
    REQUIRE(!gb_media_decode(xpm2, sizeof(xpm2) - 1, allocate, &p2));
    REQUIRE(p2.width == 2 && p2.height == 2 && p2.order == GB_PIXELS_RGBA8);
    const auto *px2 = reinterpret_cast<const uint8_t *>(p2.pixels.data());
    REQUIRE(px2[0] == 0x33 && px2[1] == 0x66 && px2[2] == 0x99 && px2[3] == 0xff);
    REQUIRE(px2[4] == 255 && px2[5] == 215 && px2[6] == 0 && px2[7] == 255);
    REQUIRE(px2[8] == 0 && px2[9] == 0 && px2[10] == 0 && px2[11] == 0);

    /* Adversarial XPM inputs: undefined key, truncated row, oversized dimensions */
    const char bad_key[] = "/* XPM */ static char *x[] = {\"2 1 1 1\", \"a c red\", \"az\"};";
    const char short_row[] = "/* XPM */ static char *x[] = {\"3 1 1 1\", \"a c red\", \"aa\"};";
    const char huge_dim[] = "/* XPM */ static char *x[] = {\"5000 5000 1 1\", \"a c red\", \"a\"};";
    Plane bad{};
    REQUIRE(gb_media_decode(bad_key, sizeof(bad_key) - 1, allocate, &bad) == -EBADMSG);
    REQUIRE(gb_media_decode(short_row, sizeof(short_row) - 1, allocate, &bad) == -EBADMSG);
    REQUIRE(gb_media_decode(huge_dim, sizeof(huge_dim) - 1, allocate, &bad) == -EMSGSIZE);
    std::puts("media XPM: 1-cpp/2-cpp palettes, None transparency, hex/named colors and "
              "malformed/oversized rejection passed");
}

static void verify_srgb_icc()
{
    cmsHPROFILE generated = cmsCreate_sRGBProfile();
    cmsUInt32Number n = 0;
    REQUIRE(generated && cmsSaveProfileToMem(generated, nullptr, &n) && n >= 132);
    Bytes expected(n);
    REQUIRE(cmsSaveProfileToMem(generated, expected.data(), &n));
    cmsCloseProfile(generated);
    const uint8_t date[12] = {7, 208, 0, 1, 0, 1, 0, 0, 0, 0, 0, 0};
    std::memcpy(expected.data() + 24, date, sizeof(date));
    std::memset(expected.data() + 84, 0, 16);

    cmsHPROFILE check_prof = cmsOpenProfileFromMem(expected.data(), n);
    REQUIRE(check_prof && cmsGetColorSpace(check_prof) == cmsSigRgbData &&
            cmsGetPCS(check_prof) == cmsSigXYZData);
    const cmsTagSignature tags[] = {cmsSigRedTRCTag, cmsSigGreenTRCTag, cmsSigBlueTRCTag};
    for (cmsTagSignature tag : tags) {
        const auto *curve = static_cast<const cmsToneCurve *>(cmsReadTag(check_prof, tag));
        REQUIRE(curve != nullptr);
        for (unsigned i = 0; i <= 4096; ++i) {
            double x = static_cast<double>(i) / 4096.0;
            double want = x <= 0.04045 ? x / 12.92 : std::pow((x + 0.055) / 1.055, 2.4);
            REQUIRE(std::fabs(cmsEvalToneCurveFloat(curve, static_cast<float>(x)) - want) <=
                    0.00003);
        }
    }
    cmsCloseProfile(check_prof);

    const char *env_path = std::getenv("GB_TEST_SRGB_ICC");
    const char *candidates[] = {env_path, "src/wayland/srgb.icc", "../src/wayland/srgb.icc",
                                "../../src/wayland/srgb.icc"};
    const char *found = nullptr;
    for (const char *cand : candidates) {
        if (cand && *cand && access(cand, R_OK) == 0) {
            found = cand;
            break;
        }
    }
    if (found) {
        FILE *fp = std::fopen(found, "rb");
        REQUIRE(fp && std::fseek(fp, 0, SEEK_END) == 0);
        long sz = std::ftell(fp);
        REQUIRE(sz == static_cast<long>(n) && std::fseek(fp, 0, SEEK_SET) == 0);
        Bytes on_disk(expected.size());
        REQUIRE(std::fread(on_disk.data(), 1, on_disk.size(), fp) == on_disk.size());
        std::fclose(fp);
        REQUIRE(on_disk == expected);
    }
    std::puts("media sRGB ICC: IEC 61966-2-1 tone curves and deterministic profile bytes passed");
}

int main()
{
    verify_srgb_icc();
    const std::array<std::array<int, 6>, 8> expected{{{0, 1, 2, 3, 4, 5},
                                                      {2, 1, 0, 5, 4, 3},
                                                      {5, 4, 3, 2, 1, 0},
                                                      {3, 4, 5, 0, 1, 2},
                                                      {0, 3, 1, 4, 2, 5},
                                                      {3, 0, 4, 1, 5, 2},
                                                      {5, 2, 4, 1, 3, 0},
                                                      {2, 5, 1, 4, 0, 3}}};
    for (unsigned format = 0; format < 3; ++format) {
        Plane first;
        for (unsigned origin = 1; origin <= 8; ++origin) {
            auto bytes = format == 0   ? make_png(origin)
                         : format == 1 ? jpeg_image(origin)
                                       : webp_image(origin);
            auto p = decode(bytes);
            REQUIRE(decode(bytes, true).pixels == p.pixels);
            REQUIRE(p.width == (origin < 5 ? 3u : 2u) && p.height == (origin < 5 ? 2u : 3u));
            if (origin == 1) {
                first = p;
                if (format != 1)
                    REQUIRE(!std::memcmp(p.pixels.data(), cover_rgba, sizeof(cover_rgba)));
            }
            for (size_t i = 0; i < expected[origin - 1].size(); ++i)
                REQUIRE(p.pixels[i] == first.pixels[expected[origin - 1][i]]);
        }
    }
    const std::array<std::array<unsigned, 2>, 4> shapes{{{1, 1}, {1, 6}, {6, 1}, {2, 2}}};
    for (auto [w, h] : shapes) {
        for (unsigned origin = 1; origin <= 8; ++origin) {
            auto p = decode(make_png(origin, {}, w, h));
            REQUIRE(p.width == (origin < 5 ? w : h) && p.height == (origin < 5 ? h : w));
            for (unsigned y = 0; y < h; ++y)
                for (unsigned x = 0; x < w; ++x) {
                    unsigned dx = origin < 5 ? x : y, dy = origin < 5 ? y : x;
                    if (origin == 2 || origin == 3 || origin == 6 || origin == 7)
                        dx = p.width - 1 - dx;
                    if (origin == 3 || origin == 4 || origin == 7 || origin == 8)
                        dy = p.height - 1 - dy;
                    REQUIRE(!std::memcmp(&p.pixels[dy * p.width + dx], cover_rgba + 4 * (y * w + x),
                                         4));
                }
        }
    }
    auto converted = decode(make_png(1, linear_profile()));
    const auto *rgba = reinterpret_cast<const uint8_t *>(converted.pixels.data());
    for (size_t i = 0; i < sizeof(cover_rgba); ++i) {
        double source = cover_rgba[i] / 255.0;
        int expected_value =
            i % 4 == 3
                ? cover_rgba[i]
                : static_cast<int>(std::lround(
                      255 * (source <= 0.0031308 ? 12.92 * source
                                                 : 1.055 * std::pow(source, 1 / 2.4) - 0.055)));
        REQUIRE(std::abs(int(rgba[i]) - expected_value) <= (i % 4 == 3 ? 0 : 1));
    }
    for (bool pq : {false, true})
        for (unsigned origin = 1; origin <= 8; ++origin) {
            auto png = make_png(origin, {}, 3, 2, true, pq);
            auto p = decode(png);
            REQUIRE(p.order == (pq ? GB_PIXELS_BT2100_PQ_RGBA16 : GB_PIXELS_SRGB_RGBA16));
            REQUIRE(decode(png, true).pixels == p.pixels);
            auto bytes = reinterpret_cast<const uint8_t *>(p.pixels.data());
            for (unsigned i = 0; i < 6; ++i)
                for (unsigned c = 0; c < 4; ++c) {
                    uint16_t code = high_code(expected[origin - 1][i], c);
                    if (bytes[8 * i + 2 * c] != (uint8_t)code ||
                        bytes[8 * i + 2 * c + 1] != (code >> 8))
                        std::fprintf(
                            stderr,
                            "PQ=%u orientation=%u pixel=%u channel=%u expected=%u received=%u\n",
                            pq, origin, i, c, code,
                            (unsigned)bytes[8 * i + 2 * c] + 256u * bytes[8 * i + 2 * c + 1]);
                    REQUIRE(bytes[8 * i + 2 * c] == (uint8_t)code &&
                            bytes[8 * i + 2 * c + 1] == code >> 8);
                }
        }
    for (int type : {PNG_COLOR_TYPE_GRAY, PNG_COLOR_TYPE_GRAY_ALPHA})
        for (bool pq : {false, true})
            for (unsigned origin : {1u, 6u, 8u}) {
                bool key = type == PNG_COLOR_TYPE_GRAY;
                auto p = decode(make_png(origin, {}, 3, 2, true, pq, 16, type, key));
                REQUIRE(p.order == (pq ? GB_PIXELS_BT2100_PQ_RGBA16 : GB_PIXELS_SRGB_RGBA16));
                auto bytes = reinterpret_cast<const uint8_t *>(p.pixels.data());
                for (unsigned i = 0; i < 6; ++i)
                    for (unsigned c = 0; c < 4; ++c) {
                        unsigned rank = (unsigned)expected[origin - 1][i];
                        uint16_t code = c < 3 ? high_code(rank, 0)
                                        : key ? (rank == 1 ? 0 : 65535)
                                              : high_code(rank, 3);
                        REQUIRE(bytes[8 * i + 2 * c] == (uint8_t)code &&
                                bytes[8 * i + 2 * c + 1] == (code >> 8));
                    }
            }
    std::puts("media color: exact 16-bit RGB, gray, gray-alpha, transparent-key samples and "
              "orientation passed");
    Plane bad{};
    other_gamuts();
    svg_icons();
    xpm_icons();
    for (unsigned i = 0; i < 65536; ++i) {
        REQUIRE(absolute_color::encode(gb_pq_code_nits(i)) == i);
        if (i < 65535) {
            double edge = absolute_color::thresholds[i];
            REQUIRE(absolute_color::encode(std::nextafter(edge, 0.0)) == i &&
                    absolute_color::encode(edge) == i + (i & 1) &&
                    absolute_color::encode(std::nextafter(edge, 10000.0)) == i + 1);
        }
    }
    std::puts("media color: every PQ16 code center, midpoint and adjacent binary64 value passed");
    REQUIRE(gb_media_decode(cover_png, 30, allocate, &bad) < 0);
    REQUIRE(gb_media_decode(
                cover_png, sizeof(cover_png),
                [](void *, uint32_t, uint32_t, gb_pixel_order, size_t, bool, gb_media_plane *) {
                    return -ENOSPC;
                },
                nullptr) == -ENOSPC);
    std::puts("media: PNG, JPEG, WebP, 24 oriented rectangles, linear ICC to sRGB, straight alpha "
              "and quota rejection passed");
}
