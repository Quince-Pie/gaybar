#include "decode.h"
#include "absolute_color.h"
#include <cstddef>
/* gaybar-skia-codecs static archives are built once with SK_RELEASE and without
 * ASan container-poisoning fields; keep Skia's TArray/STArray ABI identical
 * when libgaybar-media.so itself is compiled under AddressSanitizer. */
#ifndef GB_SKIA_ASAN
#define SkASAN_DEFINED
static inline void sk_asan_poison_memory_region(const volatile void *, size_t)
{
}
static inline void sk_asan_unpoison_memory_region(const volatile void *, size_t)
{
}
static inline int sk_asan_address_is_poisoned(const volatile void *)
{
    return 0;
}
#endif
#include "include/codec/SkCodec.h"
#include "include/codec/SkJpegDecoder.h"
#include "include/codec/SkPngDecoder.h"
#include "include/codec/SkWebpDecoder.h"
#include "include/core/SkCanvas.h"
#include "include/core/SkColorSpace.h"
#include "include/core/SkFontMgr.h"
#include "include/core/SkStream.h"
#include "include/core/SkSurface.h"
#ifdef SK_ENABLE_SVG
#include "modules/skresources/include/SkResources.h"
#include "modules/skshaper/include/SkShaper_factory.h"
#include "modules/svg/include/SkSVGDOM.h"
#include "modules/svg/include/SkSVGSVG.h"
#endif
#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <zlib.h>

namespace
{
int result_error(SkCodec::Result r)
{
    if (r == SkCodec::kOutOfMemory)
        return -ENOMEM;
    if (r == SkCodec::kUnimplemented)
        return -ENOTSUP;
    return -EBADMSG;
}

/* After transposition the old row is the new column. Move a cycle in
 * place, carrying its one displaced pixel. The bitset costs one bit per
 * pixel and is needed only for a non-square, genuinely two-dimensional
 * transpose. It never contains pixel values. */
template <class T> void transpose(T *p, size_t w, size_t h, uint8_t *visited)
{
    if (w == 1 || h == 1)
        return;
    if (w == h) {
        for (size_t y = 0; y < h; ++y)
            for (size_t x = 0; x < y; ++x)
                std::swap(p[y * w + x], p[x * w + y]);
        return;
    }
    size_t count = w * h;
    std::memset(visited, 0, (count + 7) / 8);
    for (size_t first = 1; first < count - 1; ++first) {
        if (visited[first / 8] & (1u << (first % 8)))
            continue;
        T carried = p[first];
        size_t at = first;
        do {
            visited[at / 8] |= static_cast<uint8_t>(1u << (at % 8));
            at = (at % w) * h + at / w;
            std::swap(p[at], carried);
        } while (at != first);
    }
}
template <class T> void orient(T *p, uint8_t *scratch, size_t w, size_t h, SkEncodedOrigin origin)
{
    if (origin == kTopLeft_SkEncodedOrigin)
        return;
    if (SkEncodedOriginSwapsWidthHeight(origin)) {
        transpose(p, w, h, scratch);
        std::swap(w, h);
    }
    if (origin == kBottomRight_SkEncodedOrigin || origin == kRightBottom_SkEncodedOrigin)
        std::reverse(p, p + w * h);
    else if (origin == kTopRight_SkEncodedOrigin || origin == kRightTop_SkEncodedOrigin) {
        for (size_t y = 0; y < h; ++y)
            std::reverse(p + y * w, p + (y + 1) * w);
    } else if (origin == kBottomLeft_SkEncodedOrigin || origin == kLeftBottom_SkEncodedOrigin) {
        for (size_t y = 0; y < h / 2; ++y)
            std::swap_ranges(p + y * w, p + (y + 1) * w, p + (h - 1 - y) * w);
    }
}
template <class T>
void copy_oriented(const T *src, T *dst, size_t w, size_t h, SkEncodedOrigin origin)
{
    if (origin == kTopLeft_SkEncodedOrigin) {
        std::memcpy(dst, src, w * h * sizeof(*dst));
        return;
    }
    if (!SkEncodedOriginSwapsWidthHeight(origin)) {
        for (size_t y = 0; y < h; ++y) {
            const auto *row = src + (origin == kTopRight_SkEncodedOrigin ? y : h - 1 - y) * w;
            if (origin == kBottomLeft_SkEncodedOrigin)
                std::memcpy(dst + y * w, row, w * sizeof(*dst));
            else
                std::reverse_copy(row, row + w, dst + y * w);
        }
        return;
    }
    bool mirror_x = origin == kRightTop_SkEncodedOrigin || origin == kRightBottom_SkEncodedOrigin;
    bool mirror_y = origin == kRightBottom_SkEncodedOrigin || origin == kLeftBottom_SkEncodedOrigin;
    constexpr size_t tile = 32;
    for (size_t y0 = 0; y0 < w; y0 += tile)
        for (size_t x0 = 0; x0 < h; x0 += tile)
            for (size_t y = y0; y < std::min(w, y0 + tile); ++y) {
                const auto *column = src + (mirror_y ? w - 1 - y : y);
                for (size_t x = x0; x < std::min(h, x0 + tile); ++x)
                    dst[y * h + x] = column[(mirror_x ? h - 1 - x : x) * w];
            }
}
struct WidePixel {
    uint16_t components[4];
};
static_assert(sizeof(WidePixel) == 8);
template <class T>
void store_oriented(const void *decoded, gb_media_plane plane, bool separate, size_t w, size_t h,
                    SkEncodedOrigin origin)
{
    auto dest = static_cast<T *>(plane.pixels);
    if (separate)
        copy_oriented(static_cast<const T *>(decoded), dest, w, h, origin);
    else
        orient(dest, plane.scratch, w, h, origin);
}
struct DecodeColor {
    gb_pixel_order order;
    sk_sp<SkColorSpace> decode, source, destination;
};
DecodeColor choose_color(SkCodec &codec)
{
    auto srgb = SkColorSpace::MakeSRGB();
    auto source = codec.getInfo().refColorSpace();
    if (!source)
        source = srgb;
    const auto *profile = codec.getICCProfile();
    bool complex =
        profile && SkColorSpace::Equals(source.get(), srgb.get()) && !SkColorSpace::Make(*profile);
    skcms_TransferFunction fn;
    source->transferFn(&fn);
    auto tf = skcms_TransferFunction_getType(&fn);
    bool absolute = tf == skcms_TFType_PQ || tf == skcms_TFType_HLG;
    bool wide = !SkColorSpace::Equals(source->makeLinearGamma().get(),
                                      SkColorSpace::MakeSRGBLinear().get());
    if (!absolute && !wide && !complex) {
        bool deep = codec.hasHighBitDepthEncodedData();
        return {deep ? GB_PIXELS_SRGB_RGBA16 : GB_PIXELS_RGBA8,
                deep && SkColorSpace::Equals(source.get(), srgb.get()) ? nullptr : srgb, nullptr,
                nullptr};
    }
    auto pq = SkColorSpace::MakeRGB(SkNamedTransferFn::kPQ, SkNamedGamut::kRec2020);
    /* The codec can emit the source's exact 16-bit samples. Skia's color
     * space transform handles absolute PQ/HLG. A LUT ICC profile is instead
     * interpreted by the codec into linear BT.2020 before that transform. */
    if (complex) {
        auto linear = SkColorSpace::MakeRGB(SkNamedTransferFn::kLinear, SkNamedGamut::kRec2020);
        return {GB_PIXELS_BT2100_PQ_RGBA16, linear, linear, pq};
    }
    return {GB_PIXELS_BT2100_PQ_RGBA16, nullptr, source, pq};
}

#ifdef SK_ENABLE_SVG
constexpr size_t kMaxSvgBytes = 4u * 1024u * 1024u;
constexpr uint32_t kMaxSvgDimension = 4096u;

class SandboxResourceProvider final : public skresources::ResourceProvider
{
  public:
    static sk_sp<SandboxResourceProvider> Make()
    {
        return sk_sp<SandboxResourceProvider>(new SandboxResourceProvider());
    }
};

char ascii_lower(uint8_t c)
{
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : static_cast<char>(c);
}

bool contains_ci_token(const uint8_t *data, size_t len, const char *needle, size_t nlen)
{
    if (len < nlen)
        return false;
    for (size_t i = 0; i <= len - nlen; ++i) {
        if (ascii_lower(data[i]) != needle[0])
            continue;
        bool match = true;
        for (size_t j = 1; j < nlen; ++j) {
            if (ascii_lower(data[i + j]) != needle[j]) {
                match = false;
                break;
            }
        }
        if (match)
            return true;
    }
    return false;
}

bool looks_like_svg(const uint8_t *data, size_t len)
{
    size_t i = 0;
    if (len >= 3 && data[0] == 0xEF && data[1] == 0xBB && data[2] == 0xBF)
        i = 3;
    while (i < len && (data[i] == ' ' || data[i] == '\t' || data[i] == '\r' || data[i] == '\n'))
        ++i;
    if (i >= len || data[i] != '<')
        return false;
    return contains_ci_token(data + i, len - i, "<svg", 4);
}

int decode_svg(const void *bytes, size_t length, uint32_t target_w, uint32_t target_h,
               gb_media_allocate allocate, void *owner)
{
    const auto *raw = static_cast<const uint8_t *>(bytes);
    if (length > kMaxSvgBytes)
        return -EMSGSIZE;
    if (!looks_like_svg(raw, length))
        return -EBADMSG;
    /* Block XML DTDs and entity expansion bombs before Expat touches the stream. */
    if (contains_ci_token(raw, length, "<!doctype", 9) ||
        contains_ci_token(raw, length, "<!entity", 8))
        return -EBADMSG;

    SkMemoryStream stream(bytes, length, false);
    auto dom = SkSVGDOM::Builder()
                   .setFontManager(SkFontMgr::RefEmpty())
                   .setResourceProvider(SandboxResourceProvider::Make())
                   .setTextShapingFactory(SkShapers::Primitive::Factory())
                   .make(stream);
    if (!dom || !dom->getRoot())
        return -EBADMSG;

    SkSVGSVG *root = dom->getRoot();
    SkSize intrinsic = dom->containerSize();
    float iw = intrinsic.width(), ih = intrinsic.height();
    const auto &vb = root->getViewBox();
    if (vb.has_value()) {
        if (vb->width() <= 0 || vb->height() <= 0 || !std::isfinite(vb->width()) ||
            !std::isfinite(vb->height()))
            return -EBADMSG;
        if (iw <= 0 || ih <= 0 || !std::isfinite(iw) || !std::isfinite(ih)) {
            iw = vb->width();
            ih = vb->height();
        }
    } else {
        if (iw <= 0 || ih <= 0 || !std::isfinite(iw) || !std::isfinite(ih))
            iw = ih = 24.0f;
        root->setViewBox(SkRect::MakeWH(iw, ih));
    }

    uint32_t out_w = target_w, out_h = target_h;
    if (!out_w && !out_h) {
        double cw = std::ceil(static_cast<double>(iw));
        double ch = std::ceil(static_cast<double>(ih));
        if (cw < 1.0)
            cw = 1.0;
        if (ch < 1.0)
            ch = 1.0;
        if (cw > kMaxSvgDimension || ch > kMaxSvgDimension)
            return -EMSGSIZE;
        out_w = static_cast<uint32_t>(cw);
        out_h = static_cast<uint32_t>(ch);
    } else if (out_w && !out_h) {
        double ch = std::round(static_cast<double>(out_w) * (static_cast<double>(ih) / iw));
        out_h = ch < 1.0                ? 1u
                : ch > kMaxSvgDimension ? kMaxSvgDimension
                                        : static_cast<uint32_t>(ch);
    } else if (!out_w && out_h) {
        double cw = std::round(static_cast<double>(out_h) * (static_cast<double>(iw) / ih));
        out_w = cw < 1.0                ? 1u
                : cw > kMaxSvgDimension ? kMaxSvgDimension
                                        : static_cast<uint32_t>(cw);
    }
    if (!out_w || !out_h || out_w > kMaxSvgDimension || out_h > kMaxSvgDimension)
        return -EMSGSIZE;

    root->setWidth(SkSVGLength(100.0f, SkSVGLength::Unit::kPercentage));
    root->setHeight(SkSVGLength(100.0f, SkSVGLength::Unit::kPercentage));
    dom->setContainerSize(SkSize::Make(static_cast<float>(out_w), static_cast<float>(out_h)));

    size_t pixel_bytes = static_cast<size_t>(out_w) * out_h * 4u;
    gb_media_plane plane{};
    int r = allocate(owner, out_w, out_h, GB_PIXELS_RGBA8, 0, false, &plane);
    if (r)
        return r;
    if (!plane.pixels || plane.decode_budget < pixel_bytes)
        return -ENOSPC;
    std::memset(plane.pixels, 0, pixel_bytes);

    auto info =
        SkImageInfo::Make(static_cast<int>(out_w), static_cast<int>(out_h), kRGBA_8888_SkColorType,
                          kPremul_SkAlphaType, SkColorSpace::MakeSRGB());
    auto surface = SkSurfaces::WrapPixels(info, plane.pixels, static_cast<size_t>(out_w) * 4u);
    if (!surface)
        return -ENOMEM;
    dom->render(surface->getCanvas());
    surface.reset();
    dom.reset();

    /* Convert premultiplied RGBA8 in-place to Gaybar's straight-alpha RGBA8 contract. */
    auto *px = static_cast<uint8_t *>(plane.pixels);
    size_t count = static_cast<size_t>(out_w) * out_h;
    for (size_t i = 0; i < count; ++i) {
        uint8_t a = px[4 * i + 3];
        if (!a) {
            px[4 * i + 0] = px[4 * i + 1] = px[4 * i + 2] = 0;
        } else if (a < 255u) {
            for (unsigned c = 0; c < 3; ++c) {
                uint32_t v = (static_cast<uint32_t>(px[4 * i + c]) * 255u + (a / 2u)) / a;
                px[4 * i + c] = static_cast<uint8_t>(v > 255u ? 255u : v);
            }
        }
    }
    return 0;
}
#endif

constexpr size_t kMaxXpmBytes = 4u * 1024u * 1024u;
constexpr uint32_t kMaxXpmDimension = 4096u;
constexpr uint32_t kMaxXpmColors = 32768u;

bool is_xpm_space(uint8_t c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v';
}

int hex_nibble(uint8_t c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F')
        return 10 + (c - 'A');
    return -1;
}

bool parse_hex_run(const uint8_t *p, size_t digits, uint32_t *out)
{
    uint32_t v = 0;
    for (size_t i = 0; i < digits; ++i) {
        int d = hex_nibble(p[i]);
        if (d < 0)
            return false;
        v = (v << 4) | static_cast<uint32_t>(d);
    }
    *out = v;
    return true;
}

bool eq_ci(const uint8_t *s, size_t n, const char *lit)
{
    size_t m = std::strlen(lit);
    if (n != m)
        return false;
    for (size_t i = 0; i < m; ++i) {
        uint8_t c = s[i];
        if (c >= 'A' && c <= 'Z')
            c = static_cast<uint8_t>(c + ('a' - 'A'));
        if (c != static_cast<uint8_t>(lit[i]))
            return false;
    }
    return true;
}

bool parse_xpm_color_value(const uint8_t *s, size_t len, uint8_t out_rgba[4])
{
    while (len && (s[0] == ' ' || s[0] == '\t')) {
        ++s;
        --len;
    }
    while (len && (s[len - 1] == ' ' || s[len - 1] == '\t'))
        --len;
    if (!len)
        return false;
    if (eq_ci(s, len, "none") || eq_ci(s, len, "transparent")) {
        out_rgba[0] = out_rgba[1] = out_rgba[2] = out_rgba[3] = 0;
        return true;
    }
    if (s[0] == '#') {
        const uint8_t *h = s + 1;
        size_t n = len - 1;
        uint32_t r = 0, g = 0, b = 0, a = 255;
        if (n == 3 || n == 4) {
            if (!parse_hex_run(h, 1, &r) || !parse_hex_run(h + 1, 1, &g) ||
                !parse_hex_run(h + 2, 1, &b) || (n == 4 && !parse_hex_run(h + 3, 1, &a)))
                return false;
            r *= 17u;
            g *= 17u;
            b *= 17u;
            if (n == 4)
                a *= 17u;
        } else if (n == 6 || n == 8) {
            if (!parse_hex_run(h, 2, &r) || !parse_hex_run(h + 2, 2, &g) ||
                !parse_hex_run(h + 4, 2, &b) || (n == 8 && !parse_hex_run(h + 6, 2, &a)))
                return false;
        } else if (n == 9) {
            if (!parse_hex_run(h, 3, &r) || !parse_hex_run(h + 3, 3, &g) ||
                !parse_hex_run(h + 6, 3, &b))
                return false;
            r = (r * 255u + 2047u) / 4095u;
            g = (g * 255u + 2047u) / 4095u;
            b = (b * 255u + 2047u) / 4095u;
        } else if (n == 12) {
            if (!parse_hex_run(h, 4, &r) || !parse_hex_run(h + 4, 4, &g) ||
                !parse_hex_run(h + 8, 4, &b))
                return false;
            r = (r * 255u + 32767u) / 65535u;
            g = (g * 255u + 32767u) / 65535u;
            b = (b * 255u + 32767u) / 65535u;
        } else {
            return false;
        }
        out_rgba[0] = static_cast<uint8_t>(r);
        out_rgba[1] = static_cast<uint8_t>(g);
        out_rgba[2] = static_cast<uint8_t>(b);
        out_rgba[3] = static_cast<uint8_t>(a);
        return true;
    }
    if (len >= 5 && len <= 7 &&
        ((s[0] == 'g' || s[0] == 'G') && (s[1] == 'r' || s[1] == 'R') &&
         (s[2] == 'a' || s[2] == 'A' || s[2] == 'e' || s[2] == 'E') &&
         (s[3] == 'y' || s[3] == 'Y')) &&
        s[4] >= '0' && s[4] <= '9') {
        uint32_t pct = 0;
        for (size_t i = 4; i < len; ++i) {
            if (s[i] < '0' || s[i] > '9')
                return false;
            pct = pct * 10u + static_cast<uint32_t>(s[i] - '0');
        }
        if (pct <= 100u) {
            uint8_t v = static_cast<uint8_t>((pct * 255u + 50u) / 100u);
            out_rgba[0] = out_rgba[1] = out_rgba[2] = v;
            out_rgba[3] = 255u;
            return true;
        }
    }
    struct NamedColor {
        const char *name;
        uint8_t r, g, b;
    };
    static constexpr NamedColor kNamed[] = {
        {"black", 0, 0, 0},           {"white", 255, 255, 255},     {"red", 255, 0, 0},
        {"green", 0, 128, 0},         {"lime", 0, 255, 0},          {"blue", 0, 0, 255},
        {"yellow", 255, 255, 0},      {"cyan", 0, 255, 255},        {"aqua", 0, 255, 255},
        {"magenta", 255, 0, 255},     {"fuchsia", 255, 0, 255},     {"gray", 128, 128, 128},
        {"grey", 128, 128, 128},      {"darkgray", 169, 169, 169},  {"darkgrey", 169, 169, 169},
        {"lightgray", 211, 211, 211}, {"lightgrey", 211, 211, 211}, {"silver", 192, 192, 192},
        {"maroon", 128, 0, 0},        {"darkred", 139, 0, 0},       {"darkgreen", 0, 100, 0},
        {"olive", 128, 128, 0},       {"navy", 0, 0, 128},          {"darkblue", 0, 0, 139},
        {"purple", 128, 0, 128},      {"teal", 0, 128, 128},        {"orange", 255, 165, 0},
        {"brown", 165, 42, 42},       {"pink", 255, 192, 203},      {"gold", 255, 215, 0}};
    for (const auto &nc : kNamed) {
        if (eq_ci(s, len, nc.name)) {
            out_rgba[0] = nc.r;
            out_rgba[1] = nc.g;
            out_rgba[2] = nc.b;
            out_rgba[3] = 255u;
            return true;
        }
    }
    return false;
}

int xpm_mode_rank(const uint8_t *t, size_t n)
{
    if (n == 1 && (t[0] == 'c' || t[0] == 'C'))
        return 4;
    if (n == 1 && (t[0] == 'g' || t[0] == 'G'))
        return 3;
    if (n == 2 && (t[0] == 'g' || t[0] == 'G') && t[1] == '4')
        return 2;
    if (n == 1 && (t[0] == 'm' || t[0] == 'M'))
        return 1;
    if (n == 1 && (t[0] == 's' || t[0] == 'S'))
        return 0;
    return -1;
}

bool parse_xpm_palette_entry(const uint8_t *rest, size_t len, uint8_t out_rgba[4])
{
    int best_rank = 0;
    size_t pos = 0;
    while (pos < len) {
        while (pos < len && (rest[pos] == ' ' || rest[pos] == '\t'))
            ++pos;
        if (pos >= len)
            break;
        size_t kw_end = pos;
        while (kw_end < len && rest[kw_end] != ' ' && rest[kw_end] != '\t')
            ++kw_end;
        int rank = xpm_mode_rank(rest + pos, kw_end - pos);
        pos = kw_end;
        if (rank < 0)
            return false;
        while (pos < len && (rest[pos] == ' ' || rest[pos] == '\t'))
            ++pos;
        size_t val_start = pos;
        size_t val_end = pos;
        while (pos < len) {
            size_t tok_start = pos;
            while (pos < len && rest[pos] != ' ' && rest[pos] != '\t')
                ++pos;
            if (pos > tok_start && val_end > val_start &&
                xpm_mode_rank(rest + tok_start, pos - tok_start) >= 0 && pos < len &&
                (rest[pos] == ' ' || rest[pos] == '\t')) {
                pos = tok_start;
                break;
            }
            val_end = pos;
            while (pos < len && (rest[pos] == ' ' || rest[pos] == '\t'))
                ++pos;
        }
        if (rank > best_rank) {
            uint8_t candidate[4];
            if (parse_xpm_color_value(rest + val_start, val_end - val_start, candidate)) {
                std::memcpy(out_rgba, candidate, 4);
                best_rank = rank;
            }
        }
    }
    return best_rank > 0;
}

bool xpm_skip_ws_comments(const uint8_t *data, size_t len, size_t *pos)
{
    size_t i = *pos;
    while (i < len) {
        if (is_xpm_space(data[i])) {
            ++i;
            continue;
        }
        if (i + 1 < len && data[i] == '/' && data[i + 1] == '*') {
            i += 2;
            bool closed = false;
            while (i + 1 < len) {
                if (data[i] == '*' && data[i + 1] == '/') {
                    i += 2;
                    closed = true;
                    break;
                }
                ++i;
            }
            if (!closed)
                return false;
            continue;
        }
        if (i + 1 < len && data[i] == '/' && data[i + 1] == '/') {
            i += 2;
            while (i < len && data[i] != '\n')
                ++i;
            continue;
        }
        break;
    }
    *pos = i;
    return true;
}

bool xpm_next_string(const uint8_t *data, size_t len, size_t *pos, const uint8_t **out_ptr,
                     size_t *out_len)
{
    if (!xpm_skip_ws_comments(data, len, pos))
        return false;
    size_t i = *pos;
    if (i < len && data[i] == ',') {
        ++i;
        if (!xpm_skip_ws_comments(data, len, &i))
            return false;
    }
    if (i >= len || data[i] != '"')
        return false;
    ++i;
    size_t start = i;
    while (i < len && data[i] != '"' && data[i] != '\n' && data[i] != '\r')
        ++i;
    if (i >= len || data[i] != '"')
        return false;
    *out_ptr = data + start;
    *out_len = i - start;
    *pos = i + 1;
    return true;
}

bool parse_xpm_u32(const uint8_t *s, size_t len, size_t *pos, uint32_t *out)
{
    size_t i = *pos;
    while (i < len && (s[i] == ' ' || s[i] == '\t'))
        ++i;
    if (i >= len || s[i] < '0' || s[i] > '9')
        return false;
    uint64_t v = 0;
    while (i < len && s[i] >= '0' && s[i] <= '9') {
        v = v * 10u + static_cast<uint64_t>(s[i] - '0');
        if (v > UINT32_MAX)
            return false;
        ++i;
    }
    *pos = i;
    *out = static_cast<uint32_t>(v);
    return true;
}

uint32_t pack_xpm_key(const uint8_t *p, uint32_t cpp)
{
    uint32_t k = 0;
    for (uint32_t i = 0; i < cpp; ++i)
        k = (k << 8) | p[i];
    return k;
}

bool looks_like_xpm(const uint8_t *data, size_t len)
{
    size_t head = len < 256u ? len : 256u;
    for (size_t i = 0; i + 6 <= head; ++i) {
        if (data[i] == '/' && data[i + 1] == '*') {
            size_t j = i + 2;
            while (j < head && (data[j] == ' ' || data[j] == '\t'))
                ++j;
            if (j + 3 <= head && (data[j] == 'X' || data[j] == 'x') &&
                (data[j + 1] == 'P' || data[j + 1] == 'p') &&
                (data[j + 2] == 'M' || data[j + 2] == 'm'))
                return true;
        }
    }
    return false;
}

int decode_xpm(const void *bytes, size_t length, gb_media_allocate allocate, void *owner)
{
    const auto *raw = static_cast<const uint8_t *>(bytes);
    if (length > kMaxXpmBytes)
        return -EMSGSIZE;
    if (!looks_like_xpm(raw, length))
        return -EBADMSG;

    size_t pos = 0;
    if (length >= 3 && raw[0] == 0xEF && raw[1] == 0xBB && raw[2] == 0xBF)
        pos = 3;
    while (pos < length) {
        if (!xpm_skip_ws_comments(raw, length, &pos))
            return -EBADMSG;
        if (pos >= length)
            return -EBADMSG;
        if (raw[pos] == '{') {
            ++pos;
            break;
        }
        if (raw[pos] == '"')
            return -EBADMSG;
        ++pos;
    }

    const uint8_t *vals = nullptr;
    size_t vals_len = 0;
    if (!xpm_next_string(raw, length, &pos, &vals, &vals_len))
        return -EBADMSG;

    size_t vp = 0;
    uint32_t width = 0, height = 0, ncolors = 0, cpp = 0;
    if (!parse_xpm_u32(vals, vals_len, &vp, &width) ||
        !parse_xpm_u32(vals, vals_len, &vp, &height) ||
        !parse_xpm_u32(vals, vals_len, &vp, &ncolors) || !parse_xpm_u32(vals, vals_len, &vp, &cpp))
        return -EBADMSG;
    if (!width || !height || !ncolors || !cpp || cpp > 4u)
        return -EBADMSG;
    if (width > kMaxXpmDimension || height > kMaxXpmDimension || ncolors > kMaxXpmColors)
        return -EMSGSIZE;

    struct XpmColor {
        uint32_t key;
        uint8_t rgba[4];
    };
    uint8_t lut1[256][4]{};
    bool valid1[256]{};
    XpmColor *table = nullptr;
    if (cpp > 1u) {
        table = static_cast<XpmColor *>(std::calloc(ncolors, sizeof(XpmColor)));
        if (!table)
            return -ENOMEM;
    }

    for (uint32_t c = 0; c < ncolors; ++c) {
        const uint8_t *line = nullptr;
        size_t line_len = 0;
        if (!xpm_next_string(raw, length, &pos, &line, &line_len) || line_len <= cpp) {
            std::free(table);
            return -EBADMSG;
        }
        uint8_t rgba[4]{};
        if (!parse_xpm_palette_entry(line + cpp, line_len - cpp, rgba)) {
            std::free(table);
            return -EBADMSG;
        }
        if (cpp == 1u) {
            std::memcpy(lut1[line[0]], rgba, 4);
            valid1[line[0]] = true;
        } else {
            table[c].key = pack_xpm_key(line, cpp);
            std::memcpy(table[c].rgba, rgba, 4);
        }
    }

    if (cpp > 1u) {
        std::sort(table, table + ncolors,
                  [](const XpmColor &a, const XpmColor &b) { return a.key < b.key; });
    }

    size_t rows_start = pos;
    size_t row_chars = static_cast<size_t>(width) * cpp;
    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t *row = nullptr;
        size_t row_len = 0;
        if (!xpm_next_string(raw, length, &pos, &row, &row_len) || row_len < row_chars) {
            std::free(table);
            return -EBADMSG;
        }
        if (cpp == 1u) {
            for (uint32_t x = 0; x < width; ++x) {
                if (!valid1[row[x]]) {
                    std::free(table);
                    return -EBADMSG;
                }
            }
        } else {
            for (uint32_t x = 0; x < width; ++x) {
                uint32_t k = pack_xpm_key(row + static_cast<size_t>(x) * cpp, cpp);
                const auto *it = std::lower_bound(
                    table, table + ncolors, k,
                    [](const XpmColor &e, uint32_t target) { return e.key < target; });
                if (it == table + ncolors || it->key != k) {
                    std::free(table);
                    return -EBADMSG;
                }
            }
        }
    }

    size_t pixel_bytes = static_cast<size_t>(width) * height * 4u;
    gb_media_plane plane{};
    int r = allocate(owner, width, height, GB_PIXELS_RGBA8, 0, false, &plane);
    if (r) {
        std::free(table);
        return r;
    }
    if (!plane.pixels || plane.decode_budget < pixel_bytes) {
        std::free(table);
        return -ENOSPC;
    }

    auto *dst = static_cast<uint8_t *>(plane.pixels);
    pos = rows_start;
    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t *row = nullptr;
        size_t row_len = 0;
        (void)xpm_next_string(raw, length, &pos, &row, &row_len);
        uint8_t *out_row = dst + static_cast<size_t>(y) * width * 4u;
        if (cpp == 1u) {
            for (uint32_t x = 0; x < width; ++x)
                std::memcpy(out_row + x * 4u, lut1[row[x]], 4);
        } else {
            for (uint32_t x = 0; x < width; ++x) {
                uint32_t k = pack_xpm_key(row + static_cast<size_t>(x) * cpp, cpp);
                const auto *it = std::lower_bound(
                    table, table + ncolors, k,
                    [](const XpmColor &e, uint32_t target) { return e.key < target; });
                std::memcpy(out_row + x * 4u, it->rgba, 4);
            }
        }
    }
    std::free(table);
    return 0;
}
} // namespace

int gb_media_decode_sized(const void *bytes, size_t length, uint32_t target_width,
                          uint32_t target_height, gb_media_allocate allocate, void *owner)
{
    if (!bytes || !length || !allocate)
        return -EINVAL;
    static constexpr SkCodecs::Decoder formats[] = {
        SkJpegDecoder::Decoder(), SkPngDecoder::Decoder(), SkWebpDecoder::Decoder()};
    SkCodec::Result status;
    auto codec =
        SkCodec::MakeFromStream(SkMemoryStream::MakeDirect(bytes, length), formats, &status);
    if (!codec) {
#ifdef SK_ENABLE_SVG
        const auto *raw = static_cast<const uint8_t *>(bytes);
        if (looks_like_svg(raw, length))
            return decode_svg(bytes, length, target_width, target_height, allocate, owner);
        if (looks_like_xpm(raw, length))
            return decode_xpm(bytes, length, allocate, owner);
#else
        const auto *raw = static_cast<const uint8_t *>(bytes);
        (void)target_width;
        (void)target_height;
        if (looks_like_xpm(raw, length))
            return decode_xpm(bytes, length, allocate, owner);
#endif
        return result_error(status);
    }
    (void)target_width;
    (void)target_height;
    auto dimensions = codec->dimensions();
    auto origin = codec->getOrigin();
    if (dimensions.isEmpty() || origin < kTopLeft_SkEncodedOrigin || origin > kLast_SkEncodedOrigin)
        return -EBADMSG;
    size_t w = static_cast<size_t>(dimensions.width()),
           h = static_cast<size_t>(dimensions.height());
    auto color = choose_color(*codec);
    unsigned bpp = gb_pixel_size(color.order);
    if (w > SIZE_MAX / bpp / h)
        return -EOVERFLOW;
    bool axes = SkEncodedOriginSwapsWidthHeight(origin);
    size_t scratch = axes && w != h && w > 1 && h > 1 ? (w * h + 7) / 8 : 0;
    gb_media_plane plane{};
    int r = allocate(owner, static_cast<uint32_t>(axes ? h : w),
                     static_cast<uint32_t>(axes ? w : h), color.order, 0, scratch != 0, &plane);
    if (r)
        return r;
    if (!plane.pixels || !plane.decode_budget)
        return -ENOSPC;
    auto info = SkImageInfo::Make(
        dimensions, bpp == 8 ? kR16G16B16A16_unorm_SkColorType : kRGBA_8888_SkColorType,
        kUnpremul_SkAlphaType, color.decode);
    SkCodec::Options options;
    options.fMaxDecodeMemory = plane.decode_budget;
    void *decoded = plane.pixels;
    status = codec->getPixels(info, decoded, w * bpp, &options);
    if (status != SkCodec::kSuccess)
        return result_error(status);
    codec.reset();
    if (color.source && !SkColorSpace::Equals(color.source.get(), color.destination.get())) {
        r = absolute_color::convert(decoded, w * h, *color.source, *color.destination);
        if (r)
            return r;
    }
    bool detached = false;
    if (scratch) {
        void *destination;
        if (!plane.orient_plane)
            return -EINVAL;
        r = plane.orient_plane(owner, scratch, &destination, &plane.scratch);
        if (r)
            return r;
        if (destination != decoded) {
            plane.pixels = destination;
            detached = true;
        }
    }
    if (bpp == 8)
        store_oriented<WidePixel>(decoded, plane, detached, w, h, origin);
    else
        store_oriented<uint32_t>(decoded, plane, detached, w, h, origin);
    return 0;
}

int gb_media_decode(const void *bytes, size_t length, gb_media_allocate allocate, void *owner)
{
    return gb_media_decode_sized(bytes, length, 0, 0, allocate, owner);
}

namespace
{
#ifdef SK_ENABLE_SVG
constexpr size_t kMaxWallSvgBytes = 32u * 1024u * 1024u;
constexpr uint32_t kMaxWallSvgDimension = 16384u;

int gunzip_svgz(const uint8_t *src, size_t src_len, uint8_t **out_buf, size_t *out_len)
{
    *out_buf = nullptr;
    *out_len = 0;
    if (src_len < 10 || src[0] != 0x1f || src[1] != 0x8b)
        return 0;
    z_stream zs{};
    if (inflateInit2(&zs, 15 + 32) != Z_OK)
        return -ENOMEM;
    size_t cap = std::min(std::max(src_len * 4u, static_cast<size_t>(4096u)), kMaxWallSvgBytes);
    auto *buf = static_cast<uint8_t *>(std::malloc(cap));
    if (!buf) {
        inflateEnd(&zs);
        return -ENOMEM;
    }
    zs.next_in = const_cast<Bytef *>(src);
    zs.avail_in = static_cast<uInt>(std::min(src_len, static_cast<size_t>(UINT32_MAX)));
    size_t pos = 0;
    size_t consumed = 0;
    int err = 0;
    for (;;) {
        if (zs.avail_in == 0 && consumed < src_len) {
            size_t chunk = std::min(src_len - consumed, static_cast<size_t>(1u << 20));
            zs.next_in = const_cast<Bytef *>(src + consumed);
            zs.avail_in = static_cast<uInt>(chunk);
            consumed += chunk;
        }
        if (pos == cap) {
            if (cap >= kMaxWallSvgBytes) {
                err = -EMSGSIZE;
                break;
            }
            size_t next_cap = std::min(cap * 2u, kMaxWallSvgBytes);
            auto *grown = static_cast<uint8_t *>(std::realloc(buf, next_cap));
            if (!grown) {
                err = -ENOMEM;
                break;
            }
            buf = grown;
            cap = next_cap;
        }
        zs.next_out = buf + pos;
        zs.avail_out = static_cast<uInt>(std::min(cap - pos, static_cast<size_t>(1u << 20)));
        uInt before = zs.avail_out;
        int zrc = inflate(&zs, Z_NO_FLUSH);
        pos += before - zs.avail_out;
        if (zrc == Z_STREAM_END)
            break;
        if (zrc != Z_OK) {
            err = -EBADMSG;
            break;
        }
    }
    inflateEnd(&zs);
    if (err) {
        std::free(buf);
        return err;
    }
    *out_buf = buf;
    *out_len = pos;
    return 1;
}

int parse_wall_svg_dom(const void *bytes, size_t length, sk_sp<SkSVGDOM> *out_dom, double *out_w,
                       double *out_h)
{
    if (!bytes || !length)
        return -EINVAL;
    if (length > kMaxWallSvgBytes)
        return -EMSGSIZE;
    const auto *raw = static_cast<const uint8_t *>(bytes);
    uint8_t *inflated = nullptr;
    size_t inflated_len = 0;
    int gz = gunzip_svgz(raw, length, &inflated, &inflated_len);
    if (gz < 0)
        return gz;
    const uint8_t *xml = gz > 0 ? inflated : raw;
    size_t xml_len = gz > 0 ? inflated_len : length;
    if (!looks_like_svg(xml, xml_len) || contains_ci_token(xml, xml_len, "<!doctype", 9) ||
        contains_ci_token(xml, xml_len, "<!entity", 8)) {
        std::free(inflated);
        return -EBADMSG;
    }
    SkMemoryStream stream(xml, xml_len, false);
    auto dom = SkSVGDOM::Builder()
                   .setFontManager(SkFontMgr::RefEmpty())
                   .setResourceProvider(SandboxResourceProvider::Make())
                   .setTextShapingFactory(SkShapers::Primitive::Factory())
                   .make(stream);
    std::free(inflated);
    if (!dom || !dom->getRoot())
        return -EBADMSG;
    SkSVGSVG *root = dom->getRoot();
    SkSize intrinsic = dom->containerSize();
    float iw = intrinsic.width(), ih = intrinsic.height();
    const auto &vb = root->getViewBox();
    if (vb.has_value()) {
        if (vb->width() <= 0 || vb->height() <= 0 || !std::isfinite(vb->width()) ||
            !std::isfinite(vb->height()))
            return -EBADMSG;
        if (iw <= 0 || ih <= 0 || !std::isfinite(iw) || !std::isfinite(ih)) {
            iw = vb->width();
            ih = vb->height();
        }
    } else {
        if (iw <= 0 || ih <= 0 || !std::isfinite(iw) || !std::isfinite(ih))
            iw = ih = 24.0f;
        root->setViewBox(SkRect::MakeWH(iw, ih));
    }
    if (iw > kMaxWallSvgDimension || ih > kMaxWallSvgDimension)
        return -EMSGSIZE;
    *out_dom = std::move(dom);
    *out_w = static_cast<double>(iw);
    *out_h = static_cast<double>(ih);
    return 0;
}
#endif
} // namespace

int gb_media_svg_probe(const void *bytes, size_t length, double *width, double *height)
{
#ifdef SK_ENABLE_SVG
    if (!width || !height)
        return -EINVAL;
    sk_sp<SkSVGDOM> dom;
    return parse_wall_svg_dom(bytes, length, &dom, width, height);
#else
    (void)bytes;
    (void)length;
    (void)width;
    (void)height;
    return -ENOTSUP;
#endif
}

int gb_media_svg_rasterize(const void *bytes, size_t length, uint32_t width, uint32_t height,
                           void *rgba_pixels, size_t row_bytes)
{
#ifdef SK_ENABLE_SVG
    if (!rgba_pixels || !width || !height || width > kMaxWallSvgDimension ||
        height > kMaxWallSvgDimension || row_bytes < static_cast<size_t>(width) * 4u)
        return -EINVAL;
    sk_sp<SkSVGDOM> dom;
    double iw = 0, ih = 0;
    int r = parse_wall_svg_dom(bytes, length, &dom, &iw, &ih);
    if (r)
        return r;
    SkSVGSVG *root = dom->getRoot();
    root->setPreserveAspectRatio(
        SkSVGPreserveAspectRatio(SkSVGPreserveAspectRatio::kNone, SkSVGPreserveAspectRatio::kMeet));
    root->setWidth(SkSVGLength(100.0f, SkSVGLength::Unit::kPercentage));
    root->setHeight(SkSVGLength(100.0f, SkSVGLength::Unit::kPercentage));
    dom->setContainerSize(SkSize::Make(static_cast<float>(width), static_cast<float>(height)));

    for (uint32_t y = 0; y < height; ++y)
        std::memset(static_cast<uint8_t *>(rgba_pixels) + static_cast<size_t>(y) * row_bytes, 0,
                    static_cast<size_t>(width) * 4u);

    auto info =
        SkImageInfo::Make(static_cast<int>(width), static_cast<int>(height), kRGBA_8888_SkColorType,
                          kPremul_SkAlphaType, SkColorSpace::MakeSRGB());
    auto surface = SkSurfaces::WrapPixels(info, rgba_pixels, row_bytes);
    if (!surface)
        return -ENOMEM;
    dom->render(surface->getCanvas());
    surface.reset();
    dom.reset();

    for (uint32_t y = 0; y < height; ++y) {
        auto *px = static_cast<uint8_t *>(rgba_pixels) + static_cast<size_t>(y) * row_bytes;
        for (uint32_t x = 0; x < width; ++x) {
            uint8_t a = px[4 * x + 3];
            if (!a) {
                px[4 * x + 0] = px[4 * x + 1] = px[4 * x + 2] = 0;
            } else if (a < 255u) {
                for (unsigned c = 0; c < 3; ++c) {
                    uint32_t v = (static_cast<uint32_t>(px[4 * x + c]) * 255u + (a / 2u)) / a;
                    px[4 * x + c] = static_cast<uint8_t>(v > 255u ? 255u : v);
                }
            }
        }
    }
    return 0;
#else
    (void)bytes;
    (void)length;
    (void)width;
    (void)height;
    (void)rgba_pixels;
    (void)row_bytes;
    return -ENOTSUP;
#endif
}
