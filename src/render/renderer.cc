#include "api.h"
#include "canvas.h"
#include "include/core/SkBBHFactory.h"
#include "include/core/SkBitmap.h"
#include "include/core/SkBlurTypes.h"
#include "include/core/SkCanvas.h"
#include "include/core/SkColorFilter.h"
#include "include/core/SkColorSpace.h"
#include "include/core/SkData.h"
#include "include/core/SkGraphics.h"
#include "include/core/SkImage.h"
#include "include/core/SkMaskFilter.h"
#include "include/core/SkPaint.h"
#include "include/core/SkPath.h"
#include "include/core/SkPathBuilder.h"
#include "include/core/SkPicture.h"
#include "include/core/SkPictureRecorder.h"
#include "include/core/SkPixmap.h"
#include "include/core/SkRRect.h"
#include "include/core/SkSurface.h"
#include "include/core/SkSurfaceProps.h"
#include "include/effects/SkDashPathEffect.h"
#include "include/effects/SkGradient.h"
#include "include/effects/SkRuntimeEffect.h"
#include "include/ports/SkFontMgr_fontconfig.h"
#include "include/ports/SkFontScanner_Fontations.h"
#include "include/private/SkHdrMetadata.h"
#include "modules/skparagraph/include/ParagraphBuilder.h"
#include "modules/skparagraph/src/ParagraphPainterImpl.h"
#include "modules/skunicode/include/SkUnicode_icu.h"
#include "modules/svg/include/SkSVGOpenTypeSVGDecoder.h"
#include "physical_clip.h"
#include "pq_precise.h"
#include "protocol/color.h"
#include "protocol/preedit.h"
#include "scene.h"
#include "src/core/SkArenaAlloc.h"
#include "src/core/SkEffectPriv.h"
#include "src/core/SkMipmap.h"
#include "src/core/SkRasterPipeline.h"
#include "src/core/SkTextBlobPriv.h"
#include "src/core/SkUTF.h"
#include "src/effects/colorfilters/SkColorFilterBase.h"
#if defined(SK_USE_PARTITION_ALLOC) && (!defined(GB_SKIA_PACKAGE_ASAN) || !GB_SKIA_PACKAGE_ASAN)
#include "partition_alloc/memory_reclaimer.h"
#include "partition_alloc/thread_cache.h"
#define GB_HAS_PA_RECLAIMER 1
#else
#define GB_HAS_PA_RECLAIMER 0
#endif
#include "text.h"
#include "visual.h"
#include "worker/wire.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <climits>
#include <cmath>
#include <cstring>
#include <fontconfig/fontconfig.h>
#include <list>
#include <memory>
#include <new>
#include <string_view>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

using namespace skia::textlayout;

static bool can_lcd_mask(const SkTextBlob *blob)
{
    if (!blob)
        return false;
    bool any_lcd = false;
    for (SkTextBlobRunIterator it(blob); !it.done(); it.next()) {
        if (it.isLCD())
            any_lcd = true;
        const SkTypeface *tf = it.font().getTypeface();
        if (tf && (tf->getTableSize(SkSetFourByteTag('C', 'O', 'L', 'R')) > 0 ||
                   tf->getTableSize(SkSetFourByteTag('S', 'V', 'G', ' ')) > 0 ||
                   tf->getTableSize(SkSetFourByteTag('C', 'B', 'D', 'T')) > 0 ||
                   tf->getTableSize(SkSetFourByteTag('s', 'b', 'i', 'x')) > 0))
            return false;
    }
    return any_lcd;
}

/* TextLine retains both blob and paint. Updating Paragraph's style alone does
 * not invalidate that paint cache. Supply the job's uniform foreground at the
 * painter boundary while reusing the prepared blobs, clipping and layout. */
class foreground_painter final : public CanvasParagraphPainter
{
    SkColor color, decoration;
    SkColor4f fg4{}, dec4{};
    bool linear_fg = false, linear_dec = false;
    SkPixelGeometry lcd_geom = kUnknown_SkPixelGeometry;
    SkCanvas *target;
    sk_sp<SkBlender> lcd_blender;

    void apply_fg(SkPaint &paint) const
    {
        if (linear_fg)
            paint.setColor4f(fg4, SkColorSpace::MakeSRGBLinear().get());
        else
            paint.setColor(color);
    }
    void apply_dec(SkPaint &paint) const
    {
        if (linear_dec)
            paint.setColor4f(dec4, SkColorSpace::MakeSRGBLinear().get());
        else
            paint.setColor(decoration);
    }

  public:
    foreground_painter(SkCanvas *canvas, SkColor foreground, SkColor line_color,
                       bool has_lfg = false, SkColor4f lfg = {}, bool has_ldec = false,
                       SkColor4f ldec = {}, SkPixelGeometry subpx = kUnknown_SkPixelGeometry)
        : CanvasParagraphPainter(canvas), color(foreground), decoration(line_color), fg4(lfg),
          dec4(ldec), linear_fg(has_lfg), linear_dec(has_ldec), lcd_geom(subpx), target(canvas)
    {
    }
    void drawTextBlob(const sk_sp<SkTextBlob> &blob, SkScalar x, SkScalar y,
                      const SkPaintOrID &original) override
    {
        SkPaint paint = std::get<SkPaint>(original);
        apply_fg(paint);
        if (lcd_geom == kUnknown_SkPixelGeometry || !target ||
            !target->getTotalMatrix().isTranslate() || !can_lcd_mask(blob.get())) {
            CanvasParagraphPainter::drawTextBlob(blob, x, y, paint);
            return;
        }
        const auto &matrix = target->getTotalMatrix();
        float tx = matrix.getTranslateX(), ty = matrix.getTranslateY();
        SkIRect bounds = blob->bounds().makeOffset(x + tx, y + ty).roundOut().makeOutset(2, 2);
        if (!bounds.intersect(target->getDeviceClipBounds()) || bounds.isEmpty())
            return;
        // Coverage is physical RGB data. Reading it through a raw shader preserves
        // channel identity on both linear-sRGB and wide-gamut working surfaces.
        static const auto effect = SkRuntimeEffect::MakeForBlender(SkString(R"(
            uniform float4 ink;
            half4 main(half4 mask, half4 dst) {
                float3 coverage = float3(mask.rgb) * ink.a;
                return half4(mix(float3(dst.rgb), fromLinearSrgb(ink.rgb), coverage), dst.a);
            }
        )"))
                                       .effect;
        if (!lcd_blender && effect) {
            const SkColor4f ink = linear_fg
                                      ? fg4
                                      : SkColor4f{gb_srgb_u8_to_linear(SkColorGetR(color)),
                                                  gb_srgb_u8_to_linear(SkColorGetG(color)),
                                                  gb_srgb_u8_to_linear(SkColorGetB(color)),
                                                  static_cast<float>(SkColorGetA(color)) / 255};
            if (ink.fA <= 0)
                return;
            lcd_blender = effect->makeBlender(SkData::MakeWithCopy(&ink, sizeof(ink)));
        }
        if (!lcd_blender) {
            CanvasParagraphPainter::drawTextBlob(blob, x, y, paint);
            return;
        }
        SkSurfaceProps props(0, lcd_geom);
        SkPaint white;
        white.setColor(SK_ColorWHITE);
        white.setAntiAlias(true);
        SkPaint composite;
        composite.setBlender(lcd_blender);
        // One MiB of coverage per tile. Small bar glyph runs use one tile;
        // wide and deeply zoomed text retains LCD coverage at every edge.
        constexpr int tile_pixels = 256 * 1024;
        int tile_w = std::min(4096, bounds.width());
        int tile_h = std::max(1, tile_pixels / tile_w);
        for (int top = bounds.top(); top < bounds.bottom();) {
            int h = std::min(tile_h, bounds.bottom() - top);
            for (int left = bounds.left(); left < bounds.right();) {
                int w = std::min(tile_w, bounds.right() - left);
                auto mask = SkSurfaces::Raster(SkImageInfo::Make(w, h, kBGRA_8888_SkColorType,
                                                                 kOpaque_SkAlphaType,
                                                                 SkColorSpace::MakeSRGBLinear()),
                                               &props);
                float dx = static_cast<float>(left) - tx, dy = static_cast<float>(top) - ty;
                sk_sp<SkShader> shader;
                if (mask) {
                    auto mc = mask->getCanvas();
                    mc->clear(SK_ColorBLACK);
                    mc->drawTextBlob(blob, x - dx, y - dy, white);
                    if (auto coverage = mask->makeImageSnapshot())
                        shader = coverage->makeRawShader(SkSamplingOptions(SkFilterMode::kNearest),
                                                         SkMatrix::Translate(dx, dy));
                }
                SkRect rect =
                    SkRect::MakeXYWH(dx, dy, static_cast<float>(w), static_cast<float>(h));
                if (shader) {
                    composite.setShader(std::move(shader));
                    target->drawRect(rect, composite);
                } else {
                    SkAutoCanvasRestore restore(target, true);
                    target->clipRect(rect, false);
                    CanvasParagraphPainter::drawTextBlob(blob, x, y, paint);
                }
                left += w;
            }
            top += h;
        }
    }
    void drawFilledRect(const SkRect &rect, const DecorationStyle &original) override
    {
        SkPaint paint(original.skPaint());
        apply_dec(paint);
        paint.setStroke(false);
        target->drawRect(rect, paint);
    }
    void drawPath(const SkPath &path, const DecorationStyle &original) override
    {
        SkPaint paint(original.skPaint());
        apply_dec(paint);
        target->drawPath(path, paint);
    }
    void drawLine(SkScalar x0, SkScalar y0, SkScalar x1, SkScalar y1,
                  const DecorationStyle &original) override
    {
        SkPaint paint(original.skPaint());
        apply_dec(paint);
        target->drawLine(x0, y0, x1, y1, paint);
    }
};
struct paragraph_id {
    uint64_t scene = 0, node = 0;
    bool operator==(const paragraph_id &) const = default;
};
struct paragraph_hash {
    size_t operator()(const paragraph_id &id) const
    {
        uint64_t x = id.scene + 0x9e3779b97f4a7c15ULL;
        x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
        x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
        return static_cast<size_t>((x ^ (x >> 31)) ^ id.node);
    }
};
struct entry {
    paragraph_id identity;
    std::array<uint8_t, 88> key = {};
    uint8_t align = 4;
    uint8_t eff_edging = 0;
    uint32_t eff_lines = 0;
    bool auto_ellipsis = false;
    bool composed = false;
    float font_size = 0, layout_width = 0;
    float optical_points = 0; /* Negative when the retained variations already specify opsz. */
    std::vector<uint8_t> source;
    std::unique_ptr<Paragraph> paragraph;
    sk_sp<SkSurface> scratch;
    size_t charged = 0;
    uint64_t used = 0;
};
struct pixel_key {
    gb_pixel_asset *asset;
    uint32_t representation;
    bool sdr_map, rec2020;
    bool operator==(const pixel_key &) const = default;
};
struct pixel_hash {
    size_t operator()(const pixel_key &key) const
    {
        return (reinterpret_cast<uintptr_t>(key.asset) >> 3) ^
               (static_cast<size_t>(key.representation) * 0x9e3779b9U) ^
               ((size_t)key.sdr_map << 1) ^ (size_t)key.rec2020;
    }
};
struct asset_deleter {
    void operator()(gb_pixel_asset *asset) const
    {
        gb_pixel_asset_release(asset);
    }
};
struct pixel_entry {
    pixel_key key;
    std::unique_ptr<gb_pixel_asset, asset_deleter> asset;
    sk_sp<SkImage> image;
    size_t charged = 0;
    uint64_t used = 0;
    uint8_t root_shift = 0;
};
static inline void reclaim_allocator_fast()
{
#if GB_HAS_PA_RECLAIMER
    partition_alloc::ThreadCache::PurgeCurrentThread();
    if (auto *reclaimer = partition_alloc::MemoryReclaimer::Instance())
        reclaimer->ReclaimFast();
#endif
}
static inline void reclaim_allocator_all()
{
#if GB_HAS_PA_RECLAIMER
    partition_alloc::ThreadCache::PurgeCurrentThread();
    if (auto *reclaimer = partition_alloc::MemoryReclaimer::Instance())
        reclaimer->ReclaimAll();
#endif
}
struct gb_raster_layer {
    sk_sp<SkSurface> surface;
    gb_working_stamp stamp{};
    gb_raster_layer **owner = nullptr;
    gb_raster_layer *older = nullptr, *newer = nullptr;
    size_t bytes = 0;
};
struct arena_cache {
    void *base = MAP_FAILED;
    size_t length = 0;
    int fd = -1;
    dev_t dev = 0;
    ino_t ino = 0;
    ~arena_cache()
    {
        reset();
    }
    void reset()
    {
        if (base != MAP_FAILED) {
            munmap(base, length);
            base = MAP_FAILED;
        }
        length = 0;
        fd = -1;
        dev = 0;
        ino = 0;
    }
};
struct gb_renderer {
    FcConfig *fc_config = nullptr;
    sk_sp<FontCollection> fonts, strict_fonts;
    sk_sp<SkUnicode> unicode;
    std::list<entry> entries;
    std::unordered_map<paragraph_id, std::list<entry>::iterator, paragraph_hash> index,
        composed_index;
    std::list<pixel_entry> pixels;
    std::unordered_map<pixel_key, std::list<pixel_entry>::iterator, pixel_hash> pixel_index;
    gb_raster_layer *shared = nullptr, *oldest_layer = nullptr, *newest_layer = nullptr;
    arena_cache arena;
    size_t layer_bytes = 0;
    uint32_t subpixel = 0;
    uint64_t budget = 0, retained = 0, builds = 0, relayouts = 0, hits = 0;
    uint64_t clock = 0, pixel_builds = 0, pixel_hits = 0, font_reloads = 0;
};
static std::unique_ptr<gb_raster_layer> take_layer(gb_renderer *r, gb_raster_layer **owner)
{
    std::unique_ptr<gb_raster_layer> layer(*owner);
    if (layer) {
        if (layer->newer)
            layer->newer->older = layer->older;
        else
            r->newest_layer = layer->older;
        if (layer->older)
            layer->older->newer = layer->newer;
        else
            r->oldest_layer = layer->newer;
        r->layer_bytes -= layer->bytes;
        *owner = nullptr;
    }
    return layer;
}
extern "C" void gb_renderer_forget_layer(gb_renderer *r, gb_raster_layer **owner)
{
    if (take_layer(r, owner))
        reclaim_allocator_fast();
}
static void trim_layers(gb_renderer *r, size_t incoming = 0)
{
    while (r->layer_bytes > r->budget - r->retained - incoming)
        gb_renderer_forget_layer(r, r->oldest_layer->owner);
}
static void keep_layer(gb_renderer *r, gb_raster_layer **owner,
                       std::unique_ptr<gb_raster_layer> layer, sk_sp<SkSurface> pixels,
                       size_t bytes, const gb_working_stamp &stamp)
{
    size_t room = r->budget - r->retained;
    if (room < sizeof(gb_raster_layer) || bytes > room - sizeof(gb_raster_layer))
        return;
    if (!layer) {
        layer.reset(new (std::nothrow) gb_raster_layer);
        if (!layer)
            return;
    }
    bytes += sizeof(*layer);
    trim_layers(r, bytes);
    layer->owner = owner;
    layer->bytes = bytes;
    layer->surface = std::move(pixels);
    layer->stamp = stamp;
    layer->older = r->newest_layer;
    layer->newer = nullptr;
    if (r->newest_layer)
        r->newest_layer->newer = layer.get();
    else
        r->oldest_layer = layer.get();
    r->layer_bytes += bytes;
    r->newest_layer = *owner = layer.release();
}
static uint64_t cache_tick(gb_renderer *context)
{
    if (context->clock == UINT64_MAX) {
        /* Rare counter renormalization preserves the merged LRU order without
         * allocating, wrapping authority, or retaining an unbounded history. */
        auto text = context->entries.rbegin();
        auto image = context->pixels.rbegin();
        context->clock = 0;
        while (text != context->entries.rend() || image != context->pixels.rend()) {
            if (image == context->pixels.rend() ||
                (text != context->entries.rend() && text->used < image->used))
                (text++)->used = ++context->clock;
            else
                (image++)->used = ++context->clock;
        }
    }
    return ++context->clock;
}
static void cache_room(gb_renderer *context, size_t incoming)
{
    while (context->retained > context->budget - incoming) {
        if (context->pixels.empty() ||
            (!context->entries.empty() &&
             context->entries.back().used < context->pixels.back().used)) {
            context->retained -= context->entries.back().charged;
            auto &old = context->entries.back();
            (old.composed ? context->composed_index : context->index).erase(old.identity);
            context->entries.pop_back();
        } else {
            context->retained -= context->pixels.back().charged;
            context->pixel_index.erase(context->pixels.back().key);
            context->pixels.pop_back();
        }
    }
}
extern "C" void gb_renderer_drop_pixels(gb_renderer *context, gb_pixel_asset *asset)
{
    if (!context || !asset)
        return;
    bool erased = false;
    for (auto i = context->pixels.begin(); i != context->pixels.end();) {
        if (i->key.asset == asset) {
            context->retained -= i->charged;
            context->pixel_index.erase(i->key);
            i = context->pixels.erase(i);
            erased = true;
        } else
            ++i;
    }
    if (erased)
        reclaim_allocator_fast();
}
extern "C" bool gb_renderer_reclaim_pixels(gb_renderer *context)
{
    if (!context || context->pixels.empty())
        return false;
    context->retained -= context->pixels.back().charged;
    context->pixel_index.erase(context->pixels.back().key);
    context->pixels.pop_back();
    reclaim_allocator_fast();
    return true;
}
extern "C" int gb_renderer_pixel_metrics(gb_renderer *context, gb_pixel_metrics *out)
{
    if (!context || !out)
        return -EINVAL;
    uint64_t bytes = 0;
    for (const auto &entry : context->pixels)
        bytes += entry.charged;
    *out = {context->pixel_builds, context->pixel_hits, context->pixels.size(), bytes};
    return 0;
}
#include "hdr_image_private.h"
static void release_pixel_payload_ptes(const gb_pixel_family *family,
                                       const gb_pixel_representation &p)
{
    long ps = sysconf(_SC_PAGESIZE);
    if (ps <= 0 || !family || !family->data || !p.pixels || !p.bytes)
        return;
    size_t page = static_cast<size_t>(ps);
    size_t dir_end = GB_PIXELS_HEADER + static_cast<size_t>(family->count) * GB_PIXELS_RECORD;
    size_t raw_off = static_cast<size_t>(p.pixels - family->data);
    size_t start_off = std::max(raw_off, dir_end);
    start_off = (start_off + page - 1u) & ~(page - 1u);
    size_t end_off = (raw_off + static_cast<size_t>(p.bytes)) & ~(page - 1u);
    if (end_off > start_off && end_off <= family->length)
        (void)madvise(const_cast<uint8_t *>(family->data + start_off), end_off - start_off,
                      MADV_DONTNEED);
}
static SkRect effective_draw_extent(const SkCanvas *canvas, SkRect dst_rect)
{
    if (!canvas || dst_rect.isEmpty())
        return SkRect::MakeEmpty();
    const SkMatrix &m = canvas->getTotalMatrix();
    if (!m.isScaleTranslate())
        return SkRect::MakeEmpty();
    float w = dst_rect.width() * std::abs(m.getScaleX());
    float h = dst_rect.height() * std::abs(m.getScaleY());
    if (!std::isfinite(w) || !std::isfinite(h) || w <= 0.0f || h <= 0.0f)
        return SkRect::MakeEmpty();
    return SkRect::MakeWH(w, h);
}
static int prepare_pixels(gb_renderer *context, const gb_image_run *run, gb_color_encoding encoding,
                          SkRect dst_extent, sk_sp<SkImage> *out, uint64_t *retained)
{
    if (!run)
        return -EINVAL;
    const gb_pixel_family *family = gb_pixel_asset_family(run->asset);
    gb_pixel_representation p;
    if (!family || gb_pixels_at(family, run->representation, &p))
        return -EINVAL;
    constexpr size_t metadata = sizeof(pixel_entry) + sizeof(pixel_key) + 5 * sizeof(void *);
    bool pq = family->order == GB_PIXELS_BT2100_PQ_RGBA16;
    if (p.width > INT_MAX || p.height > INT_MAX || (uint64_t)p.width * p.height > SIZE_MAX / 8)
        return -ERANGE;

    /* Exact dyadic mip-root pruning: when both axes are exact multiples of 2^k,
     * nw, nh >= 64, and dst_extent <= 0.70 * (nw, nh) (< 2^-0.5), both CPU Skia
     * (L = -log2(scale) - 0.5 > 0) and Vulkan trilinear sampling (LOD > 0.5)
     * exclusively access mip levels >= k with identical fractional weights and
     * identical HQDownSampler proc_2_2 texel values. */
    uint8_t root_shift = 0;
    uint32_t rw = p.width, rh = p.height;
    if (!pq && rw > 64u && rh > 64u && !dst_extent.isEmpty()) {
        while (root_shift < 16u && (rw & 1u) == 0u && (rh & 1u) == 0u) {
            uint32_t nw = rw >> 1, nh = rh >> 1;
            if (nw < 64u || nh < 64u)
                break;
            if (dst_extent.width() > static_cast<float>(nw) * 0.70f ||
                dst_extent.height() > static_cast<float>(nh) * 0.70f)
                break;
            rw = nw;
            rh = nh;
            ++root_shift;
        }
    }

    pixel_key key{run->asset, run->representation, pq && encoding == GB_COLOR_SRGB,
                  pq && encoding == GB_COLOR_BT2100};
    auto found = context->pixel_index.find(key);
    if (found != context->pixel_index.end()) {
        if (found->second->root_shift <= root_shift) {
            found->second->used = cache_tick(context);
            context->pixels.splice(context->pixels.begin(), context->pixels, found->second);
            ++context->pixel_hits;
            *retained = found->second->charged - metadata - gb_pixel_asset_allocation(run->asset);
            *out = found->second->image;
            return 0;
        }
        /* A larger view requested a finer mip root; upgrade the cached entry. */
        gb_pixel_asset_acquire(run->asset);
        context->retained -= found->second->charged;
        context->pixels.erase(found->second);
        context->pixel_index.erase(found);
        gb_pixel_asset_release(run->asset);
    }

    static const auto rec2020 =
        SkColorSpace::MakeRGB(SkNamedTransferFn::kLinear, SkNamedGamut::kRec2020);
    auto cs = key.rec2020 ? rec2020 : SkColorSpace::MakeSRGBLinear();
    auto linear_info =
        SkImageInfo::Make((int)rw, (int)rh, kRGBA_F16_SkColorType, kPremul_SkAlphaType, cs);
    size_t stride = (size_t)rw * 8, bytes = stride * rh;
    auto data = SkData::MakeUninitialized(bytes);
    if (!data)
        return -ENOMEM;
    if (pq) {
        int r = prepare_pq(p, linear_info, data->writable_data(), key.sdr_map, key.rec2020);
        if (r)
            return r;
    } else {
        unsigned bpp = gb_pixel_size(family->order);
        SkColorType src_ct = bpp == 8 ? kR16G16B16A16_unorm_SkColorType : kRGBA_8888_SkColorType;
        const void *source_bytes = p.pixels;
        sk_sp<SkData> native;
        if constexpr (std::endian::native != std::endian::little) {
            if (bpp == 8) {
                native = SkData::MakeUninitialized((size_t)p.bytes);
                if (!native)
                    return -ENOMEM;
                auto words = static_cast<uint16_t *>(native->writable_data());
                for (size_t i = 0; i < p.bytes / 2; ++i)
                    words[i] = gb_pq::word(p.pixels + 2 * i);
                source_bytes = native->data();
            }
        }
        if (root_shift == 0) {
            auto encoded = SkImageInfo::Make((int)p.width, (int)p.height, src_ct,
                                             kUnpremul_SkAlphaType, SkColorSpace::MakeSRGB());
            SkPixmap source(encoded, source_bytes, (size_t)p.width * bpp);
            if (!source.readPixels(linear_info, data->writable_data(), stride))
                return -EIO;
        } else {
            uint32_t block = UINT32_C(1) << root_shift;
            size_t strip0_words = static_cast<size_t>(p.width) * block;
            size_t strip1_words =
                root_shift > 1u ? static_cast<size_t>(p.width >> 1) * (block >> 1) : 0u;
            auto strip_buf = std::make_unique<uint64_t[]>(strip0_words + strip1_words);
            uint64_t *buf0 = strip_buf.get();
            uint64_t *buf1 = strip_buf.get() + strip0_words;
            SkPixmap dummy_src(SkImageInfo::Make((int)p.width, (int)block, kRGBA_F16_SkColorType,
                                                 kPremul_SkAlphaType),
                               buf0, (size_t)p.width * 8);
            auto downsampler = SkMipmap::MakeDownSampler(dummy_src);
            if (!downsampler)
                return -ENOMEM;
            auto src_strip_info = SkImageInfo::Make(
                (int)p.width, (int)block, src_ct, kUnpremul_SkAlphaType, SkColorSpace::MakeSRGB());
            auto lin_strip_info = SkImageInfo::Make((int)p.width, (int)block, kRGBA_F16_SkColorType,
                                                    kPremul_SkAlphaType, cs);
            for (uint32_t oy = 0; oy < rh; ++oy) {
                const uint8_t *row_src = static_cast<const uint8_t *>(source_bytes) +
                                         static_cast<size_t>(oy) * block * p.width * bpp;
                SkPixmap src_strip(src_strip_info, row_src, (size_t)p.width * bpp);
                if (!src_strip.readPixels(lin_strip_info, buf0, (size_t)p.width * 8))
                    return -EIO;
                uint32_t cw = p.width, ch = block;
                void *cur_in = buf0;
                for (uint8_t s = 0; s < root_shift; ++s) {
                    uint32_t nw = cw >> 1, nh = ch >> 1;
                    void *cur_out =
                        (s + 1u == root_shift)
                            ? static_cast<void *>(static_cast<uint8_t *>(data->writable_data()) +
                                                  static_cast<size_t>(oy) * stride)
                            : ((s & 1u) ? static_cast<void *>(buf0) : static_cast<void *>(buf1));
                    SkPixmap in_pm(SkImageInfo::Make((int)cw, (int)ch, kRGBA_F16_SkColorType,
                                                     kPremul_SkAlphaType),
                                   cur_in, (size_t)cw * 8);
                    SkPixmap out_pm(SkImageInfo::Make((int)nw, (int)nh, kRGBA_F16_SkColorType,
                                                      kPremul_SkAlphaType),
                                    cur_out, (size_t)nw * 8);
                    downsampler->buildLevel(out_pm, in_pm);
                    cur_in = cur_out;
                    cw = nw;
                    ch = nh;
                }
            }
        }
    }
    auto image = SkImages::RasterFromData(linear_info, std::move(data), stride);
    if (!image)
        return -ENOMEM;
    auto mipmapped = image->withDefaultMipmaps();
    if (!mipmapped)
        return -ENOMEM;
    image = std::move(mipmapped);
    ++context->pixel_builds;
    /* Account every retained F16 level plus the retained source lease. */
    uint64_t charge = bytes;
    for (uint32_t w = rw, h = rh; w > 1 || h > 1;) {
        w = std::max(1U, w / 2);
        h = std::max(1U, h / 2);
        uint64_t level = static_cast<uint64_t>(w) * h * 8;
        if (level > UINT64_MAX - charge)
            return -EOVERFLOW;
        charge += level;
    }
    *retained = charge;
    if (metadata > UINT64_MAX - charge ||
        gb_pixel_asset_allocation(run->asset) > UINT64_MAX - charge - metadata)
        return -EOVERFLOW;
    charge += metadata + gb_pixel_asset_allocation(run->asset);
    if (charge <= context->budget) {
        pixel_entry candidate{
            key, {}, image, static_cast<size_t>(charge), cache_tick(context), root_shift};
        gb_pixel_asset_acquire(run->asset);
        candidate.asset.reset(run->asset);
        cache_room(context, static_cast<size_t>(charge));
        try {
            context->pixels.push_front(std::move(candidate));
            try {
                context->pixel_index.emplace(key, context->pixels.begin());
                release_pixel_payload_ptes(family, p);
            } catch (...) {
                context->pixels.pop_front();
                throw;
            }
            context->retained += charge;
        } catch (const std::bad_alloc &) { /* Valid drawing does not require a cache entry. */
        }
    }
    trim_layers(context);
    reclaim_allocator_fast();
    *out = std::move(image);
    return 0;
}
static bool utf8(const uint8_t *bytes, size_t size, bool identifier)
{
    if (identifier && std::memchr(bytes, 0, size))
        return false;
    const char *p = reinterpret_cast<const char *>(bytes), *end = p + size;
    while (p < end)
        if (SkUTF::NextUTF8(&p, end) < 0)
            return false;
    return true;
}
extern "C" int gb_renderer_create(gb_renderer **out, uint64_t retained_bytes)
{
    if (!out || !retained_bytes || retained_bytes > SIZE_MAX)
        return -EINVAL;
    *out = nullptr;
    try {
        auto context = std::make_unique<gb_renderer>();
        SkGraphics::Init();
        const size_t skia_global_cap =
            std::min(static_cast<size_t>(retained_bytes), static_cast<size_t>(8u << 20));
        SkGraphics::SetFontCacheLimit(skia_global_cap);
        SkGraphics::SetResourceCacheTotalByteLimit(skia_global_cap);
        SkGraphics::SetOpenTypeSVGDecoderFactory(SkSVGOpenTypeSVGDecoder::Make);
        context->fc_config = FcInitLoadConfigAndFonts();
        auto manager =
            SkFontMgr_New_FontConfig(context->fc_config, SkFontScanner_Make_Fontations());
        if (!manager) {
            if (context->fc_config)
                FcConfigDestroy(context->fc_config);
            return -ENOMEM;
        }
        context->fonts = sk_make_sp<FontCollection>();
        context->fonts->setDefaultFontManager(manager, "sans-serif");
        context->strict_fonts = sk_make_sp<FontCollection>();
        context->strict_fonts->setDefaultFontManager(manager, "sans-serif");
        /* Disabling fallback also removes the default manager from SkParagraph's
         * requested-family search. Keep that explicit search through its asset
         * slot, while disabling only the subsequent character-fallback pass. */
        context->strict_fonts->setAssetFontManager(manager);
        context->strict_fonts->disableFontFallback();
        context->fonts->enableFontFallback();
        context->unicode = SkUnicodes::ICU::Make();
        if (!context->unicode) {
            if (context->fc_config)
                FcConfigDestroy(context->fc_config);
            return -ENOTSUP;
        }
        context->budget = retained_bytes;
        reclaim_allocator_all();
        *out = context.release();
        return 0;
    } catch (const std::bad_alloc &) {
        return -ENOMEM;
    } catch (...) {
        return -EINVAL;
    }
}
extern "C" void gb_renderer_purge_caches(void)
{
    SkGraphics::PurgeAllCaches();
    reclaim_allocator_all();
}
extern "C" void gb_renderer_destroy(gb_renderer *renderer)
{
    while (renderer && renderer->oldest_layer)
        gb_renderer_forget_layer(renderer, renderer->oldest_layer->owner);
    if (renderer && renderer->fc_config) {
        FcConfigDestroy(renderer->fc_config);
        renderer->fc_config = nullptr;
    }
    delete renderer;
}
extern "C" bool gb_renderer_revalidate_fonts(gb_renderer *context)
{
    if (!context || !context->fc_config || FcConfigUptoDate(context->fc_config))
        return false;
    try {
        FcConfig *fresh = FcInitLoadConfigAndFonts();
        if (!fresh)
            return false;
        auto manager = SkFontMgr_New_FontConfig(fresh, SkFontScanner_Make_Fontations());
        if (!manager) {
            FcConfigDestroy(fresh);
            return false;
        }
        auto fonts = sk_make_sp<FontCollection>();
        fonts->setDefaultFontManager(manager, "sans-serif");
        fonts->enableFontFallback();
        auto strict = sk_make_sp<FontCollection>();
        strict->setDefaultFontManager(manager, "sans-serif");
        strict->setAssetFontManager(manager);
        strict->disableFontFallback();
        for (const auto &e : context->entries)
            context->retained -= e.charged;
        context->entries.clear();
        context->index.clear();
        context->composed_index.clear();
        context->fonts = std::move(fonts);
        context->strict_fonts = std::move(strict);
        FcConfigDestroy(context->fc_config);
        context->fc_config = fresh;
        SkGraphics::PurgeFontCache();
        reclaim_allocator_all();
        ++context->font_reloads;
        return true;
    } catch (...) {
        return false;
    }
}
extern "C" uint64_t gb_renderer_font_reloads(const gb_renderer *context)
{
    return context ? context->font_reloads : 0;
}
extern "C" void gb_renderer_set_subpixel(gb_renderer *renderer, uint32_t subpixel)
{
    if (renderer && subpixel <= GB_SUBPIXEL_VERTICAL_BGR)
        renderer->subpixel = subpixel;
}
extern "C" uint32_t gb_renderer_subpixel(const gb_renderer *renderer)
{
    return renderer ? renderer->subpixel : 0;
}
static SkPixelGeometry renderer_pixel_geometry(uint32_t subpixel)
{
    switch (subpixel) {
    case GB_SUBPIXEL_HORIZONTAL_RGB:
        return kRGB_H_SkPixelGeometry;
    case GB_SUBPIXEL_HORIZONTAL_BGR:
        return kBGR_H_SkPixelGeometry;
    case GB_SUBPIXEL_VERTICAL_RGB:
        return kRGB_V_SkPixelGeometry;
    case GB_SUBPIXEL_VERTICAL_BGR:
        return kBGR_V_SkPixelGeometry;
    default:
        return kUnknown_SkPixelGeometry;
    }
}
extern "C" int gb_renderer_scene_metrics(gb_renderer *context, uint64_t scene, uint64_t identity,
                                         gb_paragraph_metrics *metrics)
{
    if (!context || !metrics)
        return -EINVAL;
    auto found = context->index.find({scene, identity});
    if (found == context->index.end())
        return -ENOENT;
    entry &e = *found->second;
    *metrics = {e.font_size,
                e.layout_width,
                e.paragraph->getHeight(),
                e.paragraph->getMinIntrinsicWidth(),
                e.paragraph->getMaxIntrinsicWidth(),
                e.paragraph->getAlphabeticBaseline(),
                e.paragraph->getIdeographicBaseline(),
                context->builds,
                context->relayouts,
                context->hits};
    return 0;
}
extern "C" int gb_renderer_metrics(gb_renderer *context, uint64_t identity,
                                   gb_paragraph_metrics *metrics)
{
    return gb_renderer_scene_metrics(context, 0, identity, metrics);
}
extern "C" void gb_renderer_drop_scene(gb_renderer *context, uint64_t scene)
{
    if (!context || !scene)
        return;
    for (auto i = context->entries.begin(); i != context->entries.end();) {
        if (i->identity.scene == scene) {
            context->retained -= i->charged;
            (i->composed ? context->composed_index : context->index).erase(i->identity);
            i = context->entries.erase(i);
        } else
            ++i;
    }
}
struct mapping {
    void *data = MAP_FAILED;
    size_t length = 0;
    bool owned = false;
    ~mapping()
    {
        if (owned && data != MAP_FAILED)
            munmap(data, length);
    }
    int acquire(gb_renderer *ctx, int fd, uint64_t capacity, uint64_t offset, size_t span)
    {
        length = span;
        struct stat st{};
        if (ctx && fstat(fd, &st) == 0 && st.st_size > 0 &&
            static_cast<uint64_t>(st.st_size) <= capacity &&
            static_cast<uint64_t>(st.st_size) <= (UINT64_C(64) << 20) &&
            offset + span <= static_cast<uint64_t>(st.st_size)) {
            size_t map_len = static_cast<size_t>(st.st_size);
            auto &a = ctx->arena;
            if (a.base == MAP_FAILED || a.fd != fd || a.dev != st.st_dev || a.ino != st.st_ino ||
                a.length != map_len) {
                a.reset();
                void *fresh = mmap(nullptr, map_len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
                if (fresh != MAP_FAILED) {
                    a.base = fresh;
                    a.length = map_len;
                    a.fd = fd;
                    a.dev = st.st_dev;
                    a.ino = st.st_ino;
                }
            }
            if (a.base != MAP_FAILED) {
                data = static_cast<uint8_t *>(a.base) + static_cast<size_t>(offset);
                owned = false;
                return 0;
            }
        }
        data =
            mmap(nullptr, span, PROT_READ | PROT_WRITE, MAP_SHARED, fd, static_cast<off_t>(offset));
        if (data == MAP_FAILED)
            return -errno;
        owned = true;
        return 0;
    }
};
#include "composition_ink.h"
struct text_target {
    SkCanvas *canvas;
    double x, y, width;
    gb_raster_scale scale;
    composition_ink *composition = nullptr;
    bool allow_subpixel = false;
    double clamp_height = -1.0;
    bool has_linear_fg = false, has_linear_dec = false;
    SkColor4f fg_linear{}, dec_linear{};
    double marquee_offset = 0.0, marquee_cycle = 0.0, box_height = 0.0;
    bool has_phys = false;
    float phys_x = 0.0f, phys_y = 0.0f, phys_w = 0.0f, phys_h = 0.0f;
};
static int execute(gb_renderer *context, int fd, uint64_t capacity, const uint8_t *bytes,
                   uint32_t length, uint64_t sequence, uint32_t *unresolved,
                   gb_text_measurement *measurement = nullptr, double measure_width = 0,
                   uint64_t scene = 0, const text_target *target = nullptr,
                   const gb_text_run *run = nullptr, gb_raster_scale run_scale = 0)
{
    if (!context || !bytes || !unresolved || length < 8 || gb_get_u32(bytes + 4) != length)
        return -EPROTO;
    *unresolved = 0;
    if (measurement && (std::isnan(measure_width) || measure_width < 0))
        return -EINVAL;
    if (gb_get_u32(bytes) == GB_RENDER_DROP) {
        if (length != 16 || measurement || target || scene)
            return -EPROTO;
        uint64_t id = gb_get_u64(bytes + 8);
        if (!id)
            return -EINVAL;
        auto found = context->index.find({0, id});
        if (found != context->index.end()) {
            auto i = found->second;
            context->retained -= i->charged;
            context->entries.erase(i);
            context->index.erase(found);
        }
        return 0;
    }
    uint32_t header_bytes = run ? static_cast<uint32_t>(GB_TEXT_PROFILE_HEADER)
                                : static_cast<uint32_t>(GB_RENDER_HEADER);
    uint32_t magic =
        run ? static_cast<uint32_t>(GB_TEXT_PROFILE) : static_cast<uint32_t>(GB_RENDER_TEXT);
    if (length < header_bytes || gb_get_u32(bytes) != magic ||
        (!sequence && !measurement && !target))
        return -EPROTO;
    gb_text_style settings;
    gb_text_geometry geometry;
    gb_bytes text;
    int decoded;
    size_t style_bytes;
    if (run) {
        if (!gb_scale_canonical(run_scale) || !run->identity ||
            (run->text.length && !run->text.data))
            return -EINVAL;
        decoded = gb_text_profile_decode(run->profile, &settings);
        geometry = {0, run->identity, 1, 1, 1, 1, 4, run_scale, 0, 0};
        text = run->text;
        style_bytes = length - header_bytes;
    } else {
        decoded = gb_text_decode(bytes, length, &settings, &geometry, &text);
        if (decoded)
            return decoded;
        uint32_t grt_subpixel = 0;
        if (!measurement && !target && gb_text_header_subpixel(bytes, &grt_subpixel))
            gb_renderer_set_subpixel(context, grt_subpixel);
        style_bytes = length - header_bytes - text.length;
    }
    if (decoded)
        return decoded;
    if (text.length > SIZE_MAX - style_bytes)
        return -EOVERFLOW;
    size_t source_bytes = style_bytes + text.length;
    uint64_t offset = geometry.offset;
    paragraph_id identity{scene, geometry.identity};
    bool composed = target && target->composition && !target->composition->joined.empty();
    auto &lookup = composed ? context->composed_index : context->index;
    uint32_t pw = geometry.pixel_width, ph = geometry.pixel_height, stride = geometry.stride;
    uint64_t span = static_cast<uint64_t>(stride) * ph + GB_RENDER_CONTROL;
    uint64_t scratch_bytes = static_cast<uint64_t>(pw) * ph;
    if (!measurement && !target) {
        long page = sysconf(_SC_PAGESIZE);
        if (page <= 0 || offset % static_cast<uint64_t>(page) || offset > capacity ||
            span > capacity - offset || span > SIZE_MAX ||
            scratch_bytes > (SIZE_MAX - length - sizeof(entry)) / 8)
            return -EINVAL;
    }
    bool is_marquee = target && target->marquee_cycle > 0.0;
    double scale = gb_scale_factor(geometry.scale);
    float font_size = static_cast<float>(static_cast<double>(settings.size) * scale);
    float inset = static_cast<float>(static_cast<double>(geometry.padding) * scale);
    float layout_width =
        static_cast<float>(std::max(0.0, static_cast<double>(geometry.width) * scale - 2 * inset));
    if (measurement)
        layout_width = static_cast<float>(measure_width * scale);
    if (target) {
        if (target->scale != geometry.scale)
            return -EINVAL;
        double raw_w = (is_marquee ? target->marquee_cycle : target->width) * scale;
        layout_width =
            target->has_phys && !is_marquee
                ? static_cast<float>(std::max(static_cast<double>(target->phys_w), raw_w))
                : static_cast<float>(raw_w);
    }
    float logical_height = static_cast<float>(static_cast<double>(geometry.height) * scale);
    float letter_spacing = static_cast<float>(static_cast<double>(settings.letter_spacing) * scale);
    float word_spacing = static_cast<float>(static_cast<double>(settings.word_spacing) * scale);
    float baseline = static_cast<float>(static_cast<double>(settings.baseline_shift) * scale);
    if (!std::isfinite(font_size) || font_size <= 0 || !std::isfinite(inset) ||
        (!std::isfinite(layout_width) && !(measurement && std::isinf(measure_width))) ||
        (measurement && measure_width > 0 && layout_width == 0) ||
        (target && !target->has_phys && target->width > 0 && layout_width == 0) ||
        !std::isfinite(logical_height) || !std::isfinite(letter_spacing) ||
        !std::isfinite(word_spacing) || !std::isfinite(baseline))
        return -ERANGE;

    decltype(entry::key) key = {};
    if (run) {
        std::memcpy(key.data(), bytes + 16, 8);
        std::memcpy(key.data() + 12, bytes + 24, key.size() - 12);
    } else
        std::memcpy(key.data(), bytes + 60, key.size());
    gb_put_u32(key.data() + 8, text.length);
    // Match the actual Skia shaping scalars. Alignment has its own layout
    // update, leaving its key word available for the decoration multiplier.
    gb_put_u32(key.data() + 40, std::bit_cast<uint32_t>(settings.decoration_thickness));
    gb_put_u32(key.data() + 44, std::bit_cast<uint32_t>(letter_spacing));
    gb_put_u32(key.data() + 48, std::bit_cast<uint32_t>(word_spacing));
    gb_put_u32(key.data() + 56, std::bit_cast<uint32_t>(baseline));
    float optical_points = settings.optical_sizing ? settings.size * 0.75f : 0;
    gb_put_u32(key.data() + 12,
               settings.flags & ~static_cast<uint32_t>(GB_TEXT_DECORATION_FOREGROUND));
    uint8_t eff_edging = settings.edging;
    if (eff_edging == GB_TEXT_EDGING_SUBPIXEL) {
        bool subpx_ok = renderer_pixel_geometry(context->subpixel) != kUnknown_SkPixelGeometry;
        if (target)
            subpx_ok = subpx_ok && target->allow_subpixel;
        else if (!measurement)
            subpx_ok = subpx_ok && ((geometry.background >> 24) == 255);
        else
            subpx_ok = false;
        if (!subpx_ok)
            eff_edging = GB_TEXT_EDGING_GRAYSCALE;
    }
    uint8_t eff_align =
        is_marquee ? static_cast<uint8_t>(TextAlign::kLeft) : static_cast<uint8_t>(settings.align);
    uint32_t eff_lines = settings.lines;
    bool auto_ellipsis = false;
    if (is_marquee && eff_lines == 0)
        eff_lines = 1;
    else if (target && !is_marquee && target->clamp_height >= 0.0 && eff_lines == 0) {
        double lh = static_cast<double>(font_size) *
                    (settings.line_height > 0 ? static_cast<double>(settings.line_height) : 1.2);
        double avail_h = target->has_phys ? std::max(static_cast<double>(target->phys_h),
                                                     target->clamp_height * scale)
                                          : target->clamp_height * scale;
        eff_lines =
            lh > 0.0 ? std::max(1u, static_cast<uint32_t>(std::floor((avail_h + 0.5) / lh))) : 1u;
        auto_ellipsis = settings.ellipsis.length == 0;
    }
    const uint8_t *source = bytes + header_bytes;
    auto indexed = lookup.find(identity);
    auto found = indexed == lookup.end() ? context->entries.end() : indexed->second;
    bool same =
        found != context->entries.end() && found->key == key && found->font_size == font_size &&
        found->eff_edging == eff_edging && found->eff_lines == eff_lines &&
        found->auto_ellipsis == auto_ellipsis &&
        (found->optical_points < 0 || found->optical_points == optical_points) &&
        found->source.size() == source_bytes &&
        (!style_bytes || !std::memcmp(found->source.data(), source, style_bytes)) &&
        (!text.length || !std::memcmp(found->source.data() + style_bytes, text.data, text.length));
    struct invalidation_guard {
        gb_renderer *context;
        paragraph_id identity;
        decltype(lookup) table;
        bool active = false;
        ~invalidation_guard()
        {
            if (!active)
                return;
            auto found = table.find(identity);
            if (found != table.end()) {
                context->retained -= found->second->charged;
                context->entries.erase(found->second);
                table.erase(found);
            }
        }
    } guard{context, identity, lookup};
    entry candidate;
    entry *current;
    if (!same) {
        uint32_t checked;
        int valid = run ? gb_text_profile_size(&settings, &checked)
                        : gb_text_prefix_size(&settings, &checked);
        if (valid)
            return valid;
        if (text.length && !utf8(text.data, text.length, false))
            return -EILSEQ;
        std::vector<SkString> families;
        for (uint32_t position = 0; position < settings.families.length;) {
            uint32_t n = gb_get_u32(settings.families.data + position);
            position += 4;
            families.emplace_back(reinterpret_cast<const char *>(settings.families.data + position),
                                  n);
            position += n;
        }
        if (families.empty())
            families.emplace_back("sans-serif");
        TextStyle style;
        style.setFontFamilies(std::move(families));
        style.setFontSize(font_size);
        style.setFontStyle(SkFontStyle(static_cast<int>(settings.weight),
                                       static_cast<int>(settings.width),
                                       static_cast<SkFontStyle::Slant>(settings.slant)));
        style.setFontEdging(eff_edging == GB_TEXT_EDGING_SUBPIXEL
                                ? SkFont::Edging::kSubpixelAntiAlias
                            : eff_edging ? SkFont::Edging::kAntiAlias
                                         : SkFont::Edging::kAlias);
        style.setFontHinting(static_cast<SkFontHinting>(settings.hinting));
        style.setSubpixel(settings.flags & GB_TEXT_SUBPIXEL);
        style.setLocale(
            SkString(reinterpret_cast<const char *>(settings.locale.data), settings.locale.length));
        style.setLetterSpacing(letter_spacing);
        style.setWordSpacing(word_spacing);
        style.setBaselineShift(baseline);
        if (settings.line_height > 0) {
            style.setHeight(settings.line_height);
            style.setHeightOverride(true);
        }
        style.setColor(SK_ColorBLACK);
        style.setDecoration(static_cast<TextDecoration>(settings.decoration));
        style.setDecorationMode(settings.flags & GB_TEXT_DECORATION_THROUGH ? kThrough : kGaps);
        style.setDecorationStyle(static_cast<TextDecorationStyle>(settings.decoration_style));
        style.setDecorationColor(SK_ColorBLACK);
        style.setDecorationThicknessMultiplier(settings.decoration_thickness);
        for (uint32_t at = 0; at < settings.features.length; at += 8) {
            uint32_t tag = gb_get_u32(settings.features.data + at);
            char name[] = {static_cast<char>(tag >> 24), static_cast<char>(tag >> 16),
                           static_cast<char>(tag >> 8), static_cast<char>(tag)};
            style.addFontFeature(SkString(name, 4),
                                 static_cast<int>(gb_get_u32(settings.features.data + at + 4)));
        }
        std::vector<SkFontArguments::VariationPosition::Coordinate> axes;
        bool optical = false;
        for (uint32_t at = 0; at < settings.variations.length; at += 8) {
            uint32_t tag = gb_get_u32(settings.variations.data + at);
            optical |= tag == SkSetFourByteTag('o', 'p', 's', 'z');
            axes.push_back(
                {tag, std::bit_cast<float>(gb_get_u32(settings.variations.data + at + 4))});
        }
        if (settings.optical_sizing && !optical) {
            if (!std::isfinite(optical_points) || optical_points <= 0)
                return -ERANGE;
            axes.push_back({SkSetFourByteTag('o', 'p', 's', 'z'), optical_points});
        }
        std::vector<SkFontArguments::Palette::Override> overrides;
        for (uint32_t at = 0; at < settings.palette_overrides.length; at += 8)
            overrides.push_back(
                {static_cast<uint16_t>(gb_get_u32(settings.palette_overrides.data + at)),
                 gb_get_u32(settings.palette_overrides.data + at + 4)});
        if (!axes.empty() || settings.palette || !overrides.empty()) {
            SkFontArguments arguments;
            arguments.setVariationDesignPosition({axes.data(), static_cast<int>(axes.size())});
            arguments.setPalette({static_cast<int>(settings.palette), overrides.data(),
                                  static_cast<int>(overrides.size())});
            style.setFontArguments(arguments);
        }
        ParagraphStyle paragraph_style;
        paragraph_style.setTextStyle(style);
        paragraph_style.setTextDirection(settings.flags & GB_TEXT_RTL ? TextDirection::kRtl
                                                                      : TextDirection::kLtr);
        paragraph_style.setTextAlign(static_cast<TextAlign>(eff_align));
        paragraph_style.setApplyRoundingHack(false);
        paragraph_style.setFakeMissingFontStyles(settings.flags & GB_TEXT_SYNTHESIS);
        paragraph_style.setRenderSoftHyphens(settings.flags & GB_TEXT_SOFT_HYPHENS);
        if (eff_lines)
            paragraph_style.setMaxLines(eff_lines);
        if (eff_lines && (settings.ellipsis.length || auto_ellipsis)) {
            if (auto_ellipsis)
                paragraph_style.setEllipsis(SkString("\xE2\x80\xA6"));
            else
                paragraph_style.setEllipsis(
                    SkString(reinterpret_cast<const char *>(settings.ellipsis.data),
                             settings.ellipsis.length));
        }
        auto builder = ParagraphBuilder::make(
            paragraph_style,
            settings.flags & GB_TEXT_FALLBACK ? context->fonts : context->strict_fonts,
            context->unicode);
        if (!builder)
            return -ENOMEM;
        builder->addText(text.length ? reinterpret_cast<const char *>(text.data) : "", text.length);
        candidate.paragraph = builder->Build();
        if (!candidate.paragraph)
            return -ENOMEM;
        candidate.paragraph->layout(layout_width);
        if (!std::isfinite(candidate.paragraph->getHeight()) ||
            !std::isfinite(candidate.paragraph->getMinIntrinsicWidth()) ||
            !std::isfinite(candidate.paragraph->getMaxIntrinsicWidth()))
            return -ERANGE;
        candidate.identity = identity;
        candidate.composed = composed;
        candidate.key = key;
        candidate.align = eff_align;
        candidate.eff_edging = eff_edging;
        candidate.eff_lines = eff_lines;
        candidate.auto_ellipsis = auto_ellipsis;
        candidate.font_size = font_size;
        candidate.optical_points = optical ? -1.f : optical_points;
        candidate.layout_width = layout_width;
        candidate.source.reserve(source_bytes);
        if (style_bytes)
            candidate.source.insert(candidate.source.end(), source, source + style_bytes);
        if (text.length)
            candidate.source.insert(candidate.source.end(), text.data, text.data + text.length);
        if (context->builds != UINT64_MAX)
            ++context->builds;
        if (found != context->entries.end() && found->scratch &&
            found->scratch->width() == static_cast<int>(pw) &&
            found->scratch->height() == static_cast<int>(ph))
            candidate.scratch = found->scratch;
        current = &candidate;
    } else {
        current = &*found;
        guard.active = true;
        if (current->layout_width != layout_width || current->align != eff_align) {
            current->paragraph->updateTextAlign(static_cast<TextAlign>(eff_align));
            current->paragraph->layout(layout_width);
            if (!std::isfinite(current->paragraph->getHeight()))
                return -ERANGE;
            current->layout_width = layout_width;
            current->align = eff_align;
            if (context->relayouts != UINT64_MAX)
                ++context->relayouts;
        } else if (context->hits != UINT64_MAX)
            ++context->hits;
    }
    gb_text_measurement measured = {};
    if (current->source.capacity() > SIZE_MAX - sizeof(entry))
        return -EOVERFLOW;
    size_t base_charge = current->source.capacity() + sizeof(entry);
    size_t charge = base_charge;
    if (measurement || target) {
        int missing = text.length ? current->paragraph->unresolvedGlyphs() : 0;
        double height = current->paragraph->getHeight() / scale,
               minimum = current->paragraph->getMinIntrinsicWidth() / scale,
               maximum = current->paragraph->getMaxIntrinsicWidth() / scale,
               alphabetic = current->paragraph->getAlphabeticBaseline() / scale,
               ideographic = current->paragraph->getIdeographicBaseline() / scale;
        if (missing < 0 || !std::isfinite(height) || !std::isfinite(minimum) ||
            !std::isfinite(maximum) || !std::isfinite(alphabetic) || !std::isfinite(ideographic))
            return -ERANGE;
        measured = {measure_width,
                    height,
                    minimum,
                    maximum,
                    alphabetic,
                    ideographic,
                    static_cast<uint32_t>(missing)};
        if (target) {
            float draw_x =
                target->has_phys ? target->phys_x : static_cast<float>(target->x * scale);
            float draw_y =
                target->has_phys ? target->phys_y : static_cast<float>(target->y * scale);
            if (target->composition)
                target->composition->decorate(*current->paragraph, target->canvas, draw_x, draw_y,
                                              scale, settings.foreground, font_size);
            bool use_fg_for_dec = (settings.flags & GB_TEXT_DECORATION_FOREGROUND) != 0;
            SkPixelGeometry active_lcd = eff_edging == GB_TEXT_EDGING_SUBPIXEL
                                             ? renderer_pixel_geometry(context->subpixel)
                                             : kUnknown_SkPixelGeometry;
            foreground_painter painter(
                target->canvas, settings.foreground,
                use_fg_for_dec ? settings.foreground : settings.decoration_color,
                target->has_linear_fg, target->fg_linear,
                use_fg_for_dec ? target->has_linear_fg : target->has_linear_dec,
                use_fg_for_dec ? target->fg_linear : target->dec_linear, active_lcd);
            if (is_marquee) {
                float clip_r = target->has_phys
                                   ? target->phys_x + target->phys_w
                                   : static_cast<float>((target->x + target->width) * scale);
                float clip_h =
                    target->has_phys
                        ? std::max(target->phys_h, current->paragraph->getHeight())
                        : static_cast<float>(std::max(target->box_height,
                                                      current->paragraph->getHeight() / scale) *
                                             scale);
                SkRect clip =
                    SkRect::MakeLTRB(draw_x, draw_y - 2.0f, clip_r, draw_y + clip_h + 2.0f);
                SkAutoCanvasRestore acr(target->canvas, true);
                target->canvas->clipRect(clip, true);
                float off_px = static_cast<float>(target->marquee_offset * scale);
                float cyc_px = static_cast<float>(target->marquee_cycle * scale);
                float x1 = draw_x - off_px;
                current->paragraph->paint(&painter, x1, draw_y);
                float x2 = x1 + cyc_px;
                if (x2 < clip_r)
                    current->paragraph->paint(&painter, x2, draw_y);
            } else {
                current->paragraph->paint(&painter, draw_x, draw_y);
            }
            *unresolved = static_cast<uint32_t>(missing);
        }
        /* Measurement itself needs no raster target. Keep an existing reusable
         * target only when its complete charge still fits the cache budget. */
        if (current->scratch) {
            uint64_t retained_pixels = static_cast<uint64_t>(current->scratch->width()) *
                                       static_cast<uint64_t>(current->scratch->height());
            if (base_charge <= context->budget &&
                retained_pixels <= (context->budget - base_charge) / 8)
                charge += static_cast<size_t>(retained_pixels * 8);
            else
                current->scratch = nullptr;
        }
    } else {
        SkSurfaceProps sprops(0, renderer_pixel_geometry(context->subpixel));
        auto scratch = current->scratch;
        if (!scratch || scratch->width() != static_cast<int>(pw) ||
            scratch->height() != static_cast<int>(ph) ||
            scratch->props().pixelGeometry() != sprops.pixelGeometry()) {
            scratch = SkSurfaces::Raster(
                SkImageInfo::Make(static_cast<int>(pw), static_cast<int>(ph), kRGBA_F16_SkColorType,
                                  kPremul_SkAlphaType, SkColorSpace::MakeSRGBLinear()),
                &sprops);
            if (!scratch)
                return -ENOMEM;
        }
        bool retain_scratch =
            base_charge <= context->budget && scratch_bytes <= (context->budget - base_charge) / 8;
        charge = base_charge + (retain_scratch ? static_cast<size_t>(scratch_bytes * 8) : 0);
        mapping pixels;
        if (int mr = pixels.acquire(context, fd, capacity, offset, static_cast<size_t>(span)))
            return mr;
        gb_render_publish(pixels.data, 0);
        auto canvas = scratch->getCanvas();
        canvas->clear(geometry.background);
        SkPixelGeometry active_lcd = eff_edging == GB_TEXT_EDGING_SUBPIXEL
                                         ? renderer_pixel_geometry(context->subpixel)
                                         : kUnknown_SkPixelGeometry;
        foreground_painter painter(canvas, settings.foreground,
                                   settings.flags & GB_TEXT_DECORATION_FOREGROUND
                                       ? settings.foreground
                                       : settings.decoration_color,
                                   false, {}, false, {}, active_lcd);
        canvas->save();
        canvas->clipRect(SkRect::MakeWH(static_cast<float>(pw), static_cast<float>(ph)));
        current->paragraph->paint(&painter, inset,
                                  (logical_height - current->paragraph->getHeight()) * 0.5f);
        canvas->restore();
        auto destination =
            SkImageInfo::Make(static_cast<int>(pw), static_cast<int>(ph), kBGRA_8888_SkColorType,
                              kPremul_SkAlphaType, SkColorSpace::MakeSRGB());
        if (!scratch->readPixels(
                destination, static_cast<uint8_t *>(pixels.data) + GB_RENDER_CONTROL, stride, 0, 0))
            return -EIO;
        int missing = text.length ? current->paragraph->unresolvedGlyphs() : 0;
        if (missing < 0)
            return -EIO;
        *unresolved = static_cast<uint32_t>(missing);
        gb_render_publish_scene(pixels.data, sequence, 0);
        /* A large transient target need not evict a small retained paragraph. */
        current->scratch = retain_scratch ? std::move(scratch) : nullptr;
    }
    guard.active = false;
    uint64_t used = cache_tick(context);
    if (same) {
        context->retained -= found->charged;
        found->charged = charge;
        found->used = used;
        context->entries.splice(context->entries.begin(), context->entries, found);
        cache_room(context, charge);
        context->retained += charge;
    } else {
        if (found != context->entries.end() && charge <= context->budget) {
            /* Dynamic text keeps its identity and cache bookkeeping. Replacing
             * the prepared value reuses both the list node and hash entry. */
            context->retained -= found->charged;
            candidate.charged = charge;
            candidate.used = used;
            *found = std::move(candidate);
            context->entries.splice(context->entries.begin(), context->entries, found);
            cache_room(context, charge);
            context->retained += charge;
        } else {
            if (found != context->entries.end()) {
                context->retained -= found->charged;
                context->entries.erase(found);
                lookup.erase(identity);
            }
            if (charge <= context->budget) {
                cache_room(context, charge);
                candidate.charged = charge;
                candidate.used = used;
                /* Cache retention is optional. Recoverable bookkeeping allocation
                 * failures keep the image valid and leave no unindexed entry.
                 * A fatal allocator/runtime failure is contained by the supervisor. */
                try {
                    context->entries.push_front(std::move(candidate));
                    try {
                        lookup.emplace(identity, context->entries.begin());
                    } catch (...) {
                        context->entries.pop_front();
                        throw;
                    }
                    context->retained += charge;
                } catch (const std::bad_alloc &) {
                }
            }
        }
    }
    if (measurement)
        *measurement = measured;
    trim_layers(context);
    return 0;
}
extern "C" int gb_renderer_measure(gb_renderer *context, const uint8_t *bytes, uint32_t length,
                                   double width, gb_text_measurement *measurement)
{
    if (!measurement)
        return -EINVAL;
    try {
        uint32_t ignored;
        return execute(context, -1, 0, bytes, length, 0, &ignored, measurement, width);
    } catch (const std::bad_alloc &) {
        return -ENOMEM;
    } catch (...) {
        return -EINVAL;
    }
}
extern "C" int gb_renderer_measure_scene(gb_renderer *context, uint64_t scene,
                                         const gb_text_run *run, gb_raster_scale scale,
                                         double width, gb_text_measurement *measurement)
{
    if (!scene || !run || !measurement)
        return -EINVAL;
    try {
        uint32_t ignored;
        return execute(context, -1, 0, run->profile.data, run->profile.length, 0, &ignored,
                       measurement, width, scene, nullptr, run, scale);
    } catch (const std::bad_alloc &) {
        return -ENOMEM;
    } catch (...) {
        return -EINVAL;
    }
}
static bool scalar(double value, float *out)
{
    *out = static_cast<float>(value);
    return std::isfinite(*out) && (!value || *out != 0);
}
static bool use_phys_coords(const gb_paint_frame *frame, const gb_text_geometry *target)
{
    return frame && target && gb_paint_frame_has_phys(frame) &&
           gb_paint_frame_phys_scale(frame) == target->scale && !(target->scale & gb_scale_tag);
}
static int32_t snap_logical_edge(double lpx, gb_raster_scale scale)
{
    if (!std::isfinite(lpx))
        return 0;
    double scaled = lpx * 120.0;
    int32_t sp = scaled >= static_cast<double>(INT32_MAX) ? INT32_MAX
                 : scaled <= static_cast<double>(INT32_MIN)
                     ? INT32_MIN
                     : static_cast<int32_t>(std::llround(scaled));
    int32_t sc = (scale > 0 && scale <= static_cast<uint64_t>(INT32_MAX))
                     ? static_cast<int32_t>(scale)
                     : GB_LAYOUT_SCALE_1X;
    return gb_layout_ref_snap_sp120(sp, sc);
}
static SkRect phys_to_skrect(gb_layout_phys_box p)
{
    int32_t x0 = p.x0, y0 = p.y0;
    int32_t x1 = std::max(x0, p.x1), y1 = std::max(y0, p.y1);
    return SkRect::MakeLTRB(static_cast<float>(x0), static_cast<float>(y0), static_cast<float>(x1),
                            static_cast<float>(y1));
}
static bool resolve_op_phys(const gb_paint_frame *frame, const gb_text_geometry *target,
                            size_t cmd_offset, const gb_paint_header &head, const uint8_t *cmd_ptr,
                            SkRect &out_rect, int32_t *out_baseline_py = nullptr)
{
    if (!use_phys_coords(frame, target))
        return false;
    gb_layout_phys_box phys{};
    if (!gb_paint_frame_op_phys(frame, cmd_offset, &phys, out_baseline_py))
        return false;
    if (head.node == 0 && (head.kind == GB_PAINT_FILL || head.kind == GB_PAINT_BOX ||
                           head.kind == GB_PAINT_CLIP || head.kind == GB_PAINT_RCLIP)) {
        double cx = 0.0, cy = 0.0, cw = 0.0, ch = 0.0;
        if (head.kind == GB_PAINT_BOX) {
            gb_paint_box bc;
            std::memcpy(&bc, cmd_ptr, sizeof(bc));
            cx = bc.x;
            cy = bc.y;
            cw = bc.width;
            ch = bc.height;
        } else if (head.kind == GB_PAINT_RCLIP) {
            gb_paint_rclip rc;
            std::memcpy(&rc, cmd_ptr, sizeof(rc));
            cx = rc.x;
            cy = rc.y;
            cw = rc.width;
            ch = rc.height;
        } else {
            gb_paint_rect rc;
            std::memcpy(&rc, cmd_ptr, sizeof(rc));
            cx = rc.x;
            cy = rc.y;
            cw = rc.width;
            ch = rc.height;
        }
        int32_t pw = static_cast<int32_t>(target->pixel_width);
        int32_t ph = static_cast<int32_t>(target->pixel_height);
        if (cx <= 0.0 && cx + cw >= static_cast<double>(target->width) - 1e-6 && phys.x0 <= 0 &&
            phys.x1 < pw)
            phys.x1 = pw;
        if (cy <= 0.0 && cy + ch >= static_cast<double>(target->height) - 1e-6 && phys.y0 <= 0 &&
            phys.y1 < ph)
            phys.y1 = ph;
    }
    out_rect = phys_to_skrect(phys);
    return true;
}
static int make_rclip_rrect(const gb_paint_rclip &rc, const gb_text_geometry *target, double scale,
                            bool phys, SkRRect &out_rrect)
{
    SkRect inner_rect;
    if (phys) {
        if (rc.rwidth < 0 || rc.rheight < 0 || !std::isfinite(rc.rx) || !std::isfinite(rc.ry) ||
            !std::isfinite(rc.rwidth) || !std::isfinite(rc.rheight))
            return -ERANGE;
        int32_t rx0 = snap_logical_edge(rc.rx, target->scale);
        int32_t ry0 = snap_logical_edge(rc.ry, target->scale);
        int32_t rx1 = std::max(rx0, snap_logical_edge(rc.rx + rc.rwidth, target->scale));
        int32_t ry1 = std::max(ry0, snap_logical_edge(rc.ry + rc.rheight, target->scale));
        if (rc.header.node == 0) {
            int32_t pw = static_cast<int32_t>(target->pixel_width);
            int32_t ph = static_cast<int32_t>(target->pixel_height);
            if (rc.rx <= 0.0 && rc.rx + rc.rwidth >= static_cast<double>(target->width) - 1e-6 &&
                rx0 <= 0 && rx1 < pw)
                rx1 = pw;
            if (rc.ry <= 0.0 && rc.ry + rc.rheight >= static_cast<double>(target->height) - 1e-6 &&
                ry0 <= 0 && ry1 < ph)
                ry1 = ph;
        }
        inner_rect = SkRect::MakeLTRB(static_cast<float>(rx0), static_cast<float>(ry0),
                                      static_cast<float>(rx1), static_cast<float>(ry1));
    } else {
        float rx, ry, rright, rb;
        if (rc.rwidth < 0 || rc.rheight < 0 || !scalar(rc.rx * scale, &rx) ||
            !scalar(rc.ry * scale, &ry) || !scalar((rc.rx + rc.rwidth) * scale, &rright) ||
            !scalar((rc.ry + rc.rheight) * scale, &rb))
            return -ERANGE;
        inner_rect = SkRect::MakeLTRB(rx, ry, rright, rb);
    }
    SkVector radii[4];
    for (unsigned i = 0; i < 4; ++i) {
        float cr;
        if (rc.radii[i] < 0 || !scalar(static_cast<double>(rc.radii[i]) * scale, &cr))
            return -ERANGE;
        radii[i] = {cr, cr};
    }
    out_rrect.setRectRadii(inner_rect, radii);
    return 0;
}
static int image_rectangle(const gb_paint_image &cmd, double scale, SkRect *rect,
                           const SkRect *phys_box = nullptr)
{
    gb_pixel_representation rep;
    if (!cmd.asset || gb_pixels_at(gb_pixel_asset_family(cmd.asset), cmd.header.value, &rep) ||
        !std::isfinite(cmd.width) || !std::isfinite(cmd.height) || cmd.width <= 0 ||
        cmd.height <= 0)
        return -ERANGE;
    if (phys_box) {
        double pw = static_cast<double>(phys_box->width());
        double ph = static_cast<double>(phys_box->height());
        if (pw <= 0.0 || ph <= 0.0) {
            *rect = SkRect::MakeEmpty();
            return 0;
        }
        double f = std::min(pw / rep.width, ph / rep.height);
        double w = rep.width * f, h = rep.height * f;
        double l = static_cast<double>(phys_box->left()) + (pw - w) * 0.5;
        double t = static_cast<double>(phys_box->top()) + (ph - h) * 0.5;
        float x, y, r, b;
        if (!scalar(l, &x) || !scalar(t, &y) || !scalar(l + w, &r) || !scalar(t + h, &b))
            return -ERANGE;
        *rect = SkRect::MakeLTRB(x, y, r, b);
        return 0;
    }
    double f = std::min(cmd.width / rep.width, cmd.height / rep.height);
    double w = rep.width * f, h = rep.height * f, l = cmd.x + (cmd.width - w) / 2,
           t = cmd.y + (cmd.height - h) / 2;
    float x, y, r, b;
    if (!scalar(l * scale, &x) || !scalar(t * scale, &y) || !scalar((l + w) * scale, &r) ||
        !scalar((t + h) * scale, &b))
        return -ERANGE;
    *rect = SkRect::MakeLTRB(x, y, r, b);
    return 0;
}
static int draw_image(gb_renderer *context, const gb_canvas *dst, const gb_paint_image &cmd,
                      SkRect rect)
{
    sk_sp<SkImage> image;
    const gb_image_run run{cmd.asset, cmd.header.value};
    uint64_t retained;
    int r = prepare_pixels(context, &run, dst->encoding, effective_draw_extent(dst->canvas, rect),
                           &image, &retained);
    if (r)
        return r;
    if (dst->texture) {
        sk_sp<SkImage> texture(dst->texture(dst->owner, image.get(), retained));
        if (!texture)
            return -ENOTSUP;
        image = std::move(texture);
    }
    SkPaint paint;
    paint.setAntiAlias(true);
    dst->canvas->drawImageRect(
        image, rect, SkSamplingOptions(SkFilterMode::kLinear, SkMipmapMode::kLinear), &paint);
    return 0;
}
static int make_box_rrects(const gb_paint_box &cmd, double scale, SkRRect &outer, SkRRect &inner,
                           bool &has_border, const SkRect *phys_box = nullptr)
{
    float x, y, right, bottom;
    if (phys_box) {
        x = phys_box->left();
        y = phys_box->top();
        right = phys_box->right();
        bottom = phys_box->bottom();
    } else if (cmd.width < 0 || cmd.height < 0 || !scalar(cmd.x * scale, &x) ||
               !scalar(cmd.y * scale, &y) || !scalar((cmd.x + cmd.width) * scale, &right) ||
               !scalar((cmd.y + cmd.height) * scale, &bottom))
        return -ERANGE;
    SkRect orect = SkRect::MakeLTRB(x, y, right, bottom);
    SkVector oradii[4];
    float bw[4];
    has_border = false;
    for (unsigned i = 0; i < 4; ++i) {
        float cr, cb;
        if (cmd.visual.border_radius[i] < 0 || cmd.visual.border_width[i] < 0 ||
            !scalar((double)cmd.visual.border_radius[i] * scale, &cr) ||
            !scalar((double)cmd.visual.border_width[i] * scale, &cb))
            return -ERANGE;
        oradii[i] = {cr, cr};
        bw[i] = cb;
        has_border |= cb > 0.0f && cmd.visual.border_color[i].a > 0.0f;
    }
    outer.setRectRadii(orect, oradii);
    float il = std::min(right, x + bw[3]), it = std::min(bottom, y + bw[0]);
    float ir = std::max(il, right - bw[1]), ib = std::max(it, bottom - bw[2]);
    SkRect irect = SkRect::MakeLTRB(il, it, ir, ib);
    SkVector iradii[4] = {
        {std::max(0.0f, oradii[0].fX - bw[3]), std::max(0.0f, oradii[0].fY - bw[0])},
        {std::max(0.0f, oradii[1].fX - bw[1]), std::max(0.0f, oradii[1].fY - bw[0])},
        {std::max(0.0f, oradii[2].fX - bw[1]), std::max(0.0f, oradii[2].fY - bw[2])},
        {std::max(0.0f, oradii[3].fX - bw[3]), std::max(0.0f, oradii[3].fY - bw[2])}};
    inner.setRectRadii(irect, iradii);
    return 0;
}
static int shadow_ink_bounds(const gb_paint_box &cmd, double scale, const SkRect *clip, uint32_t pw,
                             uint32_t ph, gb_damage_rect &out_ink, const SkRect *phys_box = nullptr)
{
    if (cmd.header.value >= cmd.visual.shadow_count)
        return -EPROTO;
    SkRRect outer, inner;
    bool has_border = false;
    int r = make_box_rrects(cmd, scale, outer, inner, has_border, phys_box);
    if (r)
        return r;
    const auto &sh = cmd.visual.shadows[cmd.header.value];
    float dx, dy, blur_px, sp;
    if (sh.blur_radius < 0 || !scalar((double)sh.offset_x * scale, &dx) ||
        !scalar((double)sh.offset_y * scale, &dy) ||
        !scalar((double)sh.blur_radius * scale, &blur_px) ||
        !scalar((double)sh.spread * scale, &sp))
        return -ERANGE;
    SkRect out_rect;
    if (sh.inset) {
        out_rect = inner.rect();
    } else {
        float sigma = 0.5f * blur_px;
        SkRRect cast = outer;
        cast.outset(sp, sp);
        cast.offset(dx, dy);
        float skirt = std::ceil(3.5f * sigma) + 3.0f;
        out_rect = cast.rect().makeOutset(skirt, skirt);
        if (sigma > 0.0f) {
            SkPaint p;
            p.setMaskFilter(SkMaskFilter::MakeBlur(kNormal_SkBlurStyle, sigma, true));
            if (p.canComputeFastBounds()) {
                SkRect fb = p.computeFastBounds(cast.rect(), &fb);
                out_rect.join(fb.makeOutset(2.0f, 2.0f));
            }
        }
    }
    double l = std::floor((double)out_rect.left()) - 1, t = std::floor((double)out_rect.top()) - 1;
    double right = std::ceil((double)out_rect.right()) + 1,
           b = std::ceil((double)out_rect.bottom()) + 1;
    if (clip) {
        l = std::max(l, std::floor((double)clip->left()) - 1);
        t = std::max(t, std::floor((double)clip->top()) - 1);
        right = std::min(right, std::ceil((double)clip->right()) + 1);
        b = std::min(b, std::ceil((double)clip->bottom()) + 1);
    }
    if (out_rect.isEmpty() || l >= right || t >= b) {
        out_ink = {};
    } else {
        int32_t il = static_cast<int32_t>(std::clamp(l, 0., (double)pw));
        int32_t it = static_cast<int32_t>(std::clamp(t, 0., (double)ph));
        int32_t ir = static_cast<int32_t>(std::clamp(right, 0., (double)pw));
        int32_t ib = static_cast<int32_t>(std::clamp(b, 0., (double)ph));
        out_ink = (il < ir && it < ib) ? gb_damage_rect{il, it, ir, ib} : gb_damage_rect{};
    }
    return 0;
}
static int draw_box_shadow(SkCanvas *canvas, const gb_paint_box &cmd, double scale,
                           const SkRect *phys_box = nullptr)
{
    if (cmd.header.value >= cmd.visual.shadow_count)
        return -EPROTO;
    SkRRect outer, inner;
    bool has_border = false;
    int r = make_box_rrects(cmd, scale, outer, inner, has_border, phys_box);
    if (r)
        return r;
    const auto &sh = cmd.visual.shadows[cmd.header.value];
    if (sh.color.a <= 0.0f)
        return 0;
    float dx = static_cast<float>((double)sh.offset_x * scale);
    float dy = static_cast<float>((double)sh.offset_y * scale);
    float sigma = static_cast<float>(0.5 * (double)sh.blur_radius * scale);
    float sp = static_cast<float>((double)sh.spread * scale);
    SkPaint paint;
    paint.setAntiAlias(true);
    paint.setColor4f({sh.color.r, sh.color.g, sh.color.b, sh.color.a},
                     SkColorSpace::MakeSRGBLinear().get());
    if (sigma > 0.0f)
        paint.setMaskFilter(SkMaskFilter::MakeBlur(kNormal_SkBlurStyle, sigma, true));
    if (!sh.inset) {
        SkAutoCanvasRestore acr(canvas, true);
        canvas->clipRRect(outer, SkClipOp::kDifference, true);
        SkRRect cast = outer;
        cast.outset(sp, sp);
        cast.offset(dx, dy);
        if (!cast.isEmpty())
            canvas->drawRRect(cast, paint);
    } else {
        if (inner.isEmpty())
            return 0;
        SkAutoCanvasRestore acr(canvas, true);
        canvas->clipRRect(inner, SkClipOp::kIntersect, true);
        SkRRect hole = inner;
        hole.inset(sp, sp);
        hole.offset(dx, dy);
        if (hole.isEmpty()) {
            canvas->drawRect(inner.rect(), paint);
        } else {
            float pad = 4.0f * sigma + std::abs(dx) + std::abs(dy) + std::max(0.0f, -sp) + 16.0f;
            SkRect frame = inner.rect().makeOutset(pad, pad);
            canvas->drawDRRect(SkRRect::MakeRect(frame), hole, paint);
        }
    }
    return 0;
}
static int draw_rich_box(SkCanvas *canvas, const gb_paint_box &cmd, double scale,
                         const SkRect *phys_box = nullptr)
{
    SkRRect outer, inner;
    bool has_border = false;
    int r = make_box_rrects(cmd, scale, outer, inner, has_border, phys_box);
    if (r || outer.isEmpty())
        return r;
    const auto &vis = cmd.visual;
    auto srgb_lin = SkColorSpace::MakeSRGBLinear();
    if ((vis.flags & GB_VISUAL_HAS_GRADIENT) && vis.gradient_count >= 2) {
        SkRect orect = outer.rect();
        float cx = orect.centerX(), cy = orect.centerY();
        float dx = std::sin(vis.gradient_angle_rad), dy = -std::cos(vis.gradient_angle_rad);
        float half_len = 0.5f * (std::abs(orect.width() * dx) + std::abs(orect.height() * dy));
        SkPoint pts[2] = {{cx - half_len * dx, cy - half_len * dy},
                          {cx + half_len * dx, cy + half_len * dy}};
        SkColor4f colors[GB_MAX_GRADIENT_STOPS];
        float pos[GB_MAX_GRADIENT_STOPS];
        size_t cnt = std::min<size_t>(vis.gradient_count, GB_MAX_GRADIENT_STOPS);
        for (size_t i = 0; i < cnt; ++i) {
            const auto &st = vis.gradient_stops[i];
            colors[i] = {st.color.r, st.color.g, st.color.b, st.color.a};
            pos[i] = st.offset;
        }
        SkGradient grad(SkGradient::Colors(SkSpan<const SkColor4f>(colors, cnt),
                                           SkSpan<const float>(pos, cnt), SkTileMode::kClamp,
                                           srgb_lin),
                        {SkGradient::Interpolation::InPremul::kYes,
                         SkGradient::Interpolation::ColorSpace::kSRGBLinear,
                         SkGradient::Interpolation::HueMethod::kShorter});
        if (auto shader = SkShaders::LinearGradient(pts, grad)) {
            SkPaint fill;
            fill.setAntiAlias(true);
            fill.setShader(std::move(shader));
            canvas->drawRRect(outer, fill);
        }
    } else if ((vis.flags & GB_VISUAL_HAS_BG_LINEAR) && vis.background_linear.a > 0.0f) {
        SkPaint fill;
        fill.setAntiAlias(true);
        fill.setColor4f({vis.background_linear.r, vis.background_linear.g, vis.background_linear.b,
                         vis.background_linear.a},
                        srgb_lin.get());
        canvas->drawRRect(outer, fill);
    } else if ((cmd.background >> 24) != 0) {
        SkPaint fill;
        fill.setAntiAlias(true);
        fill.setColor(cmd.background);
        canvas->drawRRect(outer, fill);
    }
    if (has_border) {
        bool uniform = true;
        gb_linear_color ref_c{};
        bool have_ref = false;
        for (unsigned s = 0; s < 4; ++s) {
            if (vis.border_width[s] <= 0.0f)
                continue;
            if (!have_ref) {
                ref_c = vis.border_color[s];
                have_ref = true;
            } else if (vis.border_color[s].r != ref_c.r || vis.border_color[s].g != ref_c.g ||
                       vis.border_color[s].b != ref_c.b || vis.border_color[s].a != ref_c.a) {
                uniform = false;
            }
        }
        if (uniform && have_ref && ref_c.a > 0.0f) {
            SkPaint bp;
            bp.setAntiAlias(true);
            bp.setColor4f({ref_c.r, ref_c.g, ref_c.b, ref_c.a}, srgb_lin.get());
            if (inner.isEmpty())
                canvas->drawRRect(outer, bp);
            else
                canvas->drawDRRect(outer, inner, bp);
        } else if (have_ref) {
            SkRect o = outer.rect(), in = inner.rect();
            for (unsigned s = 0; s < 4; ++s) {
                if (vis.border_width[s] <= 0.0f || vis.border_color[s].a <= 0.0f)
                    continue;
                SkPathBuilder pb;
                if (s == 0)
                    pb.moveTo(o.fLeft, o.fTop)
                        .lineTo(o.fRight, o.fTop)
                        .lineTo(in.fRight, in.fTop)
                        .lineTo(in.fLeft, in.fTop);
                else if (s == 1)
                    pb.moveTo(o.fRight, o.fTop)
                        .lineTo(o.fRight, o.fBottom)
                        .lineTo(in.fRight, in.fBottom)
                        .lineTo(in.fRight, in.fTop);
                else if (s == 2)
                    pb.moveTo(o.fRight, o.fBottom)
                        .lineTo(o.fLeft, o.fBottom)
                        .lineTo(in.fLeft, in.fBottom)
                        .lineTo(in.fRight, in.fBottom);
                else
                    pb.moveTo(o.fLeft, o.fBottom)
                        .lineTo(o.fLeft, o.fTop)
                        .lineTo(in.fLeft, in.fTop)
                        .lineTo(in.fLeft, in.fBottom);
                pb.close();
                SkAutoCanvasRestore side_clip(canvas, true);
                canvas->clipPath(pb.detach(), true);
                SkPaint bp;
                bp.setAntiAlias(true);
                bp.setColor4f({vis.border_color[s].r, vis.border_color[s].g, vis.border_color[s].b,
                               vis.border_color[s].a},
                              srgb_lin.get());
                if (inner.isEmpty())
                    canvas->drawRRect(outer, bp);
                else
                    canvas->drawDRRect(outer, inner, bp);
            }
        }
    }
    return 0;
}
static std::unique_ptr<Paragraph> provider_paragraph(gb_renderer *context, const char *text,
                                                     uint32_t length, uint32_t sflags,
                                                     float font_size, float width, bool subpx_ok)
{
    TextStyle ts;
    if (sflags & GB_PROV_STYLE_MONO)
        ts.setFontFamilies(
            {SkString("Noto Sans Mono"), SkString("DejaVu Sans Mono"), SkString("monospace")});
    else
        ts.setFontFamilies({SkString("sans-serif")});
    SkFontStyle::Weight fweight =
        (sflags & GB_PROV_STYLE_BOLD) ? SkFontStyle::kBold_Weight : SkFontStyle::kNormal_Weight;
    SkFontStyle::Slant fslant =
        (sflags & GB_PROV_STYLE_ITALIC) ? SkFontStyle::kItalic_Slant : SkFontStyle::kUpright_Slant;
    ts.setFontStyle(SkFontStyle(fweight, SkFontStyle::kNormal_Width, fslant));
    ts.setFontSize(font_size);
    ts.setFontEdging(subpx_ok ? SkFont::Edging::kSubpixelAntiAlias : SkFont::Edging::kAntiAlias);
    ts.setSubpixel(true);
    ts.setColor(SK_ColorBLACK);
    if (sflags & GB_PROV_STYLE_UNDERLINE) {
        ts.setDecoration(TextDecoration::kUnderline);
        ts.setDecorationMode(TextDecorationMode::kThrough);
        ts.setDecorationColor(SK_ColorBLACK);
    }
    ParagraphStyle ps;
    ps.setTextStyle(ts);
    ps.setApplyRoundingHack(false);
    auto builder = ParagraphBuilder::make(ps, context->fonts, context->unicode);
    if (!builder)
        return nullptr;
    builder->addText(text, length);
    auto para = builder->Build();
    if (!para)
        return nullptr;
    para->layout(width);
    return para;
}

static int draw_provider_subtree(gb_renderer *context, SkCanvas *canvas,
                                 const gb_paint_provider &prov, double scale,
                                 bool allow_subpixel = false, composition_ink *ink = nullptr,
                                 gb_render_composition *composition = nullptr,
                                 const SkRect *phys_box = nullptr)
{
    gb_bytes blob{prov.data, prov.length};
    // GB_PAINT_PROVIDER is emitted only after admission and leases its original storage.
    bool has_ime =
        composition && ink && prov.identity && prov.identity == composition->anchor.identity;
    uint32_t nodes = blob.length ? gb_get_u32(blob.data + 40) : 0,
             cmds = blob.length ? gb_get_u32(blob.data + 44) : 0;
    if (!cmds && !has_ime)
        return 0;
    SkRect outer_clip = phys_box
                            ? *phys_box
                            : SkRect::MakeLTRB(static_cast<float>(prov.x * scale),
                                               static_cast<float>(prov.y * scale),
                                               static_cast<float>((prov.x + prov.width) * scale),
                                               static_cast<float>((prov.y + prov.height) * scale));
    double origin_x = phys_box ? static_cast<double>(phys_box->left()) / scale : prov.x;
    double origin_y = phys_box ? static_cast<double>(phys_box->top()) / scale : prov.y;
    struct node_geometry {
        double ax, ay;
        uint32_t clip;
    };
    struct clip_shape {
        SkRect rect;
        float radius;
        uint32_t parent, depth;
    };
    constexpr uint32_t no_clip = UINT32_MAX;
    std::vector<node_geometry> st(nodes);
    std::vector<clip_shape> clips;
    const uint8_t *np = blob.length ? blob.data + GB_PROVIDER_SUBTREE_HEADER : nullptr;
    for (uint32_t i = 0; i < nodes; ++i) {
        gb_provider_node n;
        std::memcpy(&n, np + (size_t)i * sizeof(n), sizeof(n));
        const auto parent = i ? st[n.parent] : node_geometry{origin_x, origin_y, no_clip};
        auto &g = st[i];
        g = {parent.ax + n.x, parent.ay + n.y, parent.clip};
        if (!n.clip)
            continue;
        SkRect rect =
            SkRect::MakeLTRB(static_cast<float>(g.ax * scale), static_cast<float>(g.ay * scale),
                             static_cast<float>((g.ax + n.width) * scale),
                             static_cast<float>((g.ay + n.height) * scale));
        uint32_t prev = g.clip;
        if (!n.radius && prev != no_clip && !clips[prev].radius) {
            if (!rect.intersect(clips[prev].rect))
                rect.setEmpty();
            prev = clips[prev].parent;
        }
        g.clip = static_cast<uint32_t>(clips.size());
        clips.push_back({rect, static_cast<float>(n.radius * scale), prev,
                         prev == no_clip ? 1u : clips[prev].depth + 1});
    }
    SkAutoCanvasRestore restore(canvas, true);
    canvas->clipRect(outer_clip, true);
    const int base = canvas->getSaveCount();
    uint32_t active = no_clip;
    std::vector<uint32_t> entering;
    auto depth = [&](uint32_t id) { return id == no_clip ? 0u : clips[id].depth; };
    auto srgb_lin = SkColorSpace::MakeSRGBLinear();
    const uint8_t *cp = np ? np + (size_t)nodes * sizeof(gb_provider_node) : nullptr;
    const uint8_t *tp = cp ? cp + (size_t)cmds * sizeof(gb_provider_cmd) : nullptr;
    // One subtree fixes the font collection, raster scale and edging. Color and origin
    // are supplied by the painter. Longer text keeps its normal single-paragraph lifetime.
    struct short_run {
        std::string_view text;
        uint32_t style;
        float font_size, width;
        std::unique_ptr<Paragraph> paragraph;
    };
    std::array<short_run, 16> runs{};
    bool subpx_ok =
        allow_subpixel && renderer_pixel_geometry(context->subpixel) != kUnknown_SkPixelGeometry;
    for (uint32_t k = 0; k < cmds; ++k) {
        gb_provider_cmd c;
        std::memcpy(&c, cp + (size_t)k * sizeof(c), sizeof(c));
        const auto &ns = st[c.node];
        if (ns.clip != active) {
            uint32_t dst = ns.clip;
            entering.clear();
            while (depth(active) > depth(dst))
                active = clips[active].parent;
            while (depth(dst) > depth(active)) {
                entering.push_back(dst);
                dst = clips[dst].parent;
            }
            while (active != dst) {
                entering.push_back(dst);
                dst = clips[dst].parent;
                active = clips[active].parent;
            }
            canvas->restoreToCount(base + static_cast<int>(depth(active)));
            for (auto it = entering.rbegin(); it != entering.rend(); ++it) {
                const auto &clip = clips[*it];
                canvas->save();
                if (clip.radius)
                    canvas->clipRRect(SkRRect::MakeRectXY(clip.rect, clip.radius, clip.radius),
                                      true);
                else
                    canvas->clipRect(clip.rect, true);
            }
            active = ns.clip;
        }
        uint32_t op = c.kind & GB_PROV_CMD_KIND_MASK;
        uint32_t sflags = c.kind & ~GB_PROV_CMD_KIND_MASK;
        if (op == GB_PROV_CMD_TEXT) {
            if (!c.text_len)
                continue;
            const char *text = reinterpret_cast<const char *>(tp + c.text_offset);
            float font_size =
                static_cast<float>((c.radius > 0.0f ? (double)c.radius : 12.0) * scale);
            float width = c.w > 0 && !(sflags & GB_PROV_STYLE_MONO)
                              ? static_cast<float>((double)c.w * scale)
                              : SK_ScalarInfinity;
            uint32_t style = sflags & ~GB_PROV_STYLE_PIXEL_SNAP;
            std::unique_ptr<Paragraph> transient;
            Paragraph *para;
            if (c.text_len <= 256 && context->budget >= sizeof(runs)) {
                std::string_view bytes{text, c.text_len};
                size_t hash = std::hash<std::string_view>{}(bytes) ^ (style >> 8);
                auto &slot = runs[hash % runs.size()];
                if (slot.text != bytes || slot.style != style || slot.font_size != font_size ||
                    slot.width != width) {
                    slot = {bytes, style, font_size, width, nullptr};
                    transient = provider_paragraph(context, text, c.text_len, style, font_size,
                                                   width, subpx_ok);
                    para = transient.get();
                } else {
                    if (!slot.paragraph)
                        slot.paragraph = provider_paragraph(context, text, c.text_len, style,
                                                            font_size, width, subpx_ok);
                    para = slot.paragraph.get();
                }
            } else {
                transient = provider_paragraph(context, text, c.text_len, style, font_size, width,
                                               subpx_ok);
                para = transient.get();
            }
            if (!para)
                return -ENOMEM;
            foreground_painter fp(canvas, SK_ColorWHITE, SK_ColorWHITE, true,
                                  {c.color.r, c.color.g, c.color.b, c.color.a}, true,
                                  {c.color.r, c.color.g, c.color.b, c.color.a},
                                  subpx_ok ? renderer_pixel_geometry(context->subpixel)
                                           : kUnknown_SkPixelGeometry);
            float draw_x = static_cast<float>((ns.ax + c.x) * scale);
            if (sflags & GB_PROV_STYLE_PIXEL_SNAP)
                draw_x = std::round(draw_x);
            para->paint(&fp, draw_x, static_cast<float>((ns.ay + c.y) * scale));
            continue;
        }
        SkPaint paint;
        paint.setAntiAlias(true);
        paint.setColor4f({c.color.r, c.color.g, c.color.b, c.color.a}, srgb_lin.get());
        if (op == GB_PROV_CMD_RECT) {
            float l = static_cast<float>((ns.ax + c.x) * scale),
                  t = static_cast<float>((ns.ay + c.y) * scale);
            float r2 = static_cast<float>((ns.ax + c.x + c.w) * scale),
                  b2 = static_cast<float>((ns.ay + c.y + c.h) * scale);
            float rad = static_cast<float>((double)c.radius * scale);
            if (sflags & GB_PROV_STYLE_PIXEL_SNAP) {
                l = std::round(l);
                t = std::round(t);
                r2 = std::round(r2);
                b2 = std::round(b2);
                if (rad == 0.0f && c.stroke_width == 0.0f)
                    paint.setAntiAlias(false);
            }
            if (c.stroke_width > 0.0f) {
                paint.setStyle(SkPaint::kStroke_Style);
                paint.setStrokeWidth(static_cast<float>((double)c.stroke_width * scale));
            }
            if (rad > 0.0f)
                canvas->drawRRect(SkRRect::MakeRectXY(SkRect::MakeLTRB(l, t, r2, b2), rad, rad),
                                  paint);
            else if (r2 > l && b2 > t)
                canvas->drawRect(SkRect::MakeLTRB(l, t, r2, b2), paint);
        } else if (op == GB_PROV_CMD_LINE) {
            paint.setStyle(SkPaint::kStroke_Style);
            paint.setStrokeWidth(
                std::max(1.0f, static_cast<float>((double)c.stroke_width * scale)));
            canvas->drawLine(static_cast<float>((ns.ax + c.x) * scale),
                             static_cast<float>((ns.ay + c.y) * scale),
                             static_cast<float>((ns.ax + c.w) * scale),
                             static_cast<float>((ns.ay + c.h) * scale), paint);
        }
    }
    canvas->restoreToCount(base);
    if (has_ime) {
        if (ink->placed)
            return -EPROTO;
        ink->placed = true;
        ink->prefix16 = 0;
        float crect[4] = {0.0f, 0.0f, 8.0f, 18.0f};
        (void)gb_provider_view_caret({blob}, crect);
        SkAutoCanvasRestore acr(canvas, true);
        float px = outer_clip.left(), py = outer_clip.top();
        float pr = outer_clip.right();
        canvas->clipRect(outer_clip, true);
        float cell_w = std::max(1.0f, static_cast<float>((double)crect[2] * scale));
        float cell_h = std::max(1.0f, static_cast<float>((double)crect[3] * scale));
        float cx = px + static_cast<float>((double)crect[0] * scale);
        float cy = py + static_cast<float>((double)crect[1] * scale);
        SkRect cell_box = SkRect::MakeXYWH(0.0f, 0.0f, cell_w, cell_h);
        gb_cursor_rect base_cell = composition_ink::local_rect(canvas, cell_box, cx, cy, scale);
        ink->frame->base = base_cell;
        if (!ink->layers.empty()) {
            std::vector<uint8_t> pre_utf8;
            for (const auto &l : ink->layers)
                pre_utf8.insert(pre_utf8.end(), l.text.data, l.text.data + l.text.length);
            float fsz = std::max(8.0f, cell_h * 0.72f);
            TextStyle ts;
            ts.setFontFamilies(
                {SkString("Noto Sans Mono"), SkString("DejaVu Sans Mono"), SkString("monospace")});
            ts.setFontSize(fsz);
            ts.setFontEdging(SkFont::Edging::kAntiAlias);
            ts.setSubpixel(true);
            ts.setColor(0xfff1f1f1u);
            ParagraphStyle ps;
            ps.setTextStyle(ts);
            ps.setApplyRoundingHack(false);
            auto builder = ParagraphBuilder::make(ps, context->fonts, context->unicode);
            if (!builder)
                return -ENOMEM;
            if (!pre_utf8.empty())
                builder->addText(reinterpret_cast<const char *>(pre_utf8.data()), pre_utf8.size());
            auto para = builder->Build();
            if (!para)
                return -ENOMEM;
            para->layout(std::max(cell_w, pr - cx));
            if (!pre_utf8.empty()) {
                SkPaint bg_paint;
                bg_paint.setColor(0xe61a2030u);
                canvas->drawRect(SkRect::MakeXYWH(cx, cy,
                                                  std::max(cell_w, para->getMaxIntrinsicWidth()),
                                                  std::max(cell_h, para->getHeight())),
                                 bg_paint);
                para->paint(canvas, cx, cy);
            }
            ink->decorate(*para, canvas, cx, cy, scale, 0xfff1f1f1u, fsz);
            if (!ink->frame->base.width || !ink->frame->base.height)
                ink->frame->base = base_cell;
        }
    }
    return 0;
}
/* The label and icons in an AppKit glass button inherit the same
 * transform as its shape. Only the matching subtree moves. Its layout,
 * hit targets, and any siblings in an enclosing opacity layer stay put. */
struct glass_content {
    const uint8_t *first = nullptr, *end = nullptr;
    float x = 0, y = 0, zoom = 1;

    bool contains(const uint8_t *cmd) const
    {
        return first && cmd >= first && cmd < end;
    }
    bool intersects(const uint8_t *cmd, uint32_t group_bytes) const
    {
        return first && cmd < end && (cmd >= first || cmd + group_bytes > first);
    }
    void apply(SkCanvas *canvas) const
    {
        SkMatrix transform;
        transform.setScale(zoom, zoom, x, y);
        canvas->concat(transform);
    }
};

static int draw_command_range(gb_renderer *context, const gb_canvas *destination,
                              const gb_text_geometry *target, const gb_paint_frame *frame,
                              size_t base_offset, const uint8_t *commands, size_t bytes,
                              uint32_t *unresolved, composition_ink *ink,
                              gb_render_composition *composition, SkCanvas *canvas,
                              const glass_content *lift = nullptr)
{
    double scale = gb_scale_factor(target->scale);
    uint32_t missing = 0;
    std::vector<int> clip_bases;
    clip_bases.push_back(canvas->getSaveCount());
    struct rclip_entry {
        uint32_t id;
        uint32_t parent;
        SkRRect rrect;
    };
    std::vector<rclip_entry> rclips;
    bool surface_opaque = (target->background >> 24) == 255;
    for (size_t at = 0; at < bytes;) {
        if (bytes - at < sizeof(gb_paint_header))
            return -EPROTO;
        const uint8_t *cmd_ptr = commands + at;
        size_t cmd_off = base_offset + at;
        gb_paint_header header;
        std::memcpy(&header, cmd_ptr, sizeof(header));
        bool moves = lift && lift->contains(cmd_ptr) && header.kind != GB_PAINT_CLIP &&
                     header.kind != GB_PAINT_RCLIP && header.kind != GB_PAINT_RESET &&
                     header.kind != GB_PAINT_LAYER_PUSH && header.kind != GB_PAINT_LAYER_POP;
        SkAutoCanvasRestore moving(moves ? canvas : nullptr, true);
        if (moves)
            lift->apply(canvas);
        if (header.kind == GB_PAINT_RESET) {
            if (header.value)
                return -EPROTO;
            canvas->restoreToCount(clip_bases.back());
            at += sizeof(header);
        } else if (header.kind == GB_PAINT_LAYER_PUSH) {
            if (bytes - at < sizeof(gb_paint_layer))
                return -EPROTO;
            gb_paint_layer lcmd;
            std::memcpy(&lcmd, cmd_ptr, sizeof(lcmd));
            canvas->saveLayerAlphaf(nullptr, std::clamp(lcmd.opacity, 0.0f, 1.0f));
            clip_bases.push_back(canvas->getSaveCount());
            at += sizeof(lcmd);
        } else if (header.kind == GB_PAINT_LAYER_POP) {
            if (clip_bases.size() <= 1)
                return -EPROTO;
            int layer_base = clip_bases.back();
            clip_bases.pop_back();
            canvas->restoreToCount(layer_base - 1);
            at += sizeof(header);
        } else if (header.kind == GB_PAINT_RCLIP) {
            if (bytes - at < sizeof(gb_paint_rclip))
                return -EPROTO;
            gb_paint_rclip rc;
            std::memcpy(&rc, cmd_ptr, sizeof(rc));
            SkRect clip_rect;
            bool has_phys = resolve_op_phys(frame, target, cmd_off, header, cmd_ptr, clip_rect);
            if (!has_phys) {
                float x, y, right, bottom;
                if (rc.width < 0 || rc.height < 0 || !scalar(rc.x * scale, &x) ||
                    !scalar(rc.y * scale, &y) || !scalar((rc.x + rc.width) * scale, &right) ||
                    !scalar((rc.y + rc.height) * scale, &bottom))
                    return -ERANGE;
                clip_rect = SkRect::MakeLTRB(x, y, right, bottom);
            }
            SkRRect rrect;
            int rr_err = make_rclip_rrect(rc, target, scale, has_phys, rrect);
            if (rr_err)
                return rr_err;
            rclips.push_back({rc.header.value, rc.parent_rclip, rrect});
            canvas->restoreToCount(clip_bases.back());
            canvas->save();
            canvas->clipRect(clip_rect, true);
            canvas->clipRRect(rrect, true);
            uint32_t pid = rc.parent_rclip;
            size_t guard = 0;
            while (pid != UINT32_MAX && guard++ < rclips.size()) {
                bool found = false;
                for (const auto &pr : rclips) {
                    if (pr.id == pid) {
                        canvas->clipRRect(pr.rrect, true);
                        pid = pr.parent;
                        found = true;
                        break;
                    }
                }
                if (!found)
                    break;
            }
            at += sizeof(rc);
        } else if (header.kind == GB_PAINT_FILL || header.kind == GB_PAINT_CLIP) {
            if (bytes - at < sizeof(gb_paint_rect))
                return -EPROTO;
            gb_paint_rect command;
            std::memcpy(&command, cmd_ptr, sizeof(command));
            SkRect rect;
            if (!resolve_op_phys(frame, target, cmd_off, header, cmd_ptr, rect)) {
                float x, y, right, bottom;
                if (command.width < 0 || command.height < 0 || !scalar(command.x * scale, &x) ||
                    !scalar(command.y * scale, &y) ||
                    !scalar((command.x + command.width) * scale, &right) ||
                    !scalar((command.y + command.height) * scale, &bottom))
                    return -ERANGE;
                rect = SkRect::MakeLTRB(x, y, right, bottom);
            }
            if (header.kind == GB_PAINT_FILL) {
                SkPaint paint;
                paint.setColor(header.value);
                paint.setAntiAlias(true);
                canvas->drawRect(rect, paint);
            } else {
                canvas->restoreToCount(clip_bases.back());
                canvas->save();
                canvas->clipRect(rect, true);
            }
            at += sizeof(command);
        } else if (header.kind == GB_PAINT_BOX || header.kind == GB_PAINT_SHADOW) {
            if (bytes - at < sizeof(gb_paint_box))
                return -EPROTO;
            gb_paint_box bcmd;
            std::memcpy(&bcmd, cmd_ptr, sizeof(bcmd));
            SkRect phys_rect;
            bool has_phys = resolve_op_phys(frame, target, cmd_off, header, cmd_ptr, phys_rect);
            int r = header.kind == GB_PAINT_BOX
                        ? draw_rich_box(canvas, bcmd, scale, has_phys ? &phys_rect : nullptr)
                        : draw_box_shadow(canvas, bcmd, scale, has_phys ? &phys_rect : nullptr);
            if (r)
                return r;
            at += sizeof(bcmd);
        } else if (header.kind == GB_PAINT_TEXT || header.kind == GB_PAINT_TEXT_EXT) {
            double tx, ty, tw, th = -1.0, mq_off = 0.0, mq_cyc = 0.0, box_h = 0.0;
            const gb_text_run *orig_run = nullptr;
            bool has_lfg = false, has_ldec = false;
            SkColor4f lfg{}, ldec{};
            size_t step;
            if (header.kind == GB_PAINT_TEXT_EXT) {
                if (bytes - at < sizeof(gb_paint_text_ext))
                    return -EPROTO;
                gb_paint_text_ext te;
                std::memcpy(&te, cmd_ptr, sizeof(te));
                tx = te.x;
                ty = te.y;
                tw = te.width;
                box_h = te.height;
                orig_run = te.run;
                if (header.value & GB_PAINT_TEXT_ELLIPSIS)
                    th = te.height;
                if (header.value & GB_PAINT_TEXT_LINEAR_FG) {
                    has_lfg = true;
                    lfg = {te.fg_linear.r, te.fg_linear.g, te.fg_linear.b, te.fg_linear.a};
                }
                if (header.value & GB_PAINT_TEXT_LINEAR_DEC) {
                    has_ldec = true;
                    ldec = {te.dec_linear.r, te.dec_linear.g, te.dec_linear.b, te.dec_linear.a};
                }
                if (header.value & GB_PAINT_TEXT_MARQUEE) {
                    if (!std::isfinite(te.marquee_offset) || te.marquee_offset < 0.0 ||
                        !std::isfinite(te.marquee_cycle) || !(te.marquee_cycle > 0.0))
                        return -ERANGE;
                    mq_off = te.marquee_offset;
                    mq_cyc = te.marquee_cycle;
                }
                step = sizeof(te);
            } else {
                if (bytes - at < sizeof(gb_paint_text))
                    return -EPROTO;
                gb_paint_text tc;
                std::memcpy(&tc, cmd_ptr, sizeof(tc));
                tx = tc.x;
                ty = tc.y;
                tw = tc.width;
                orig_run = tc.run;
                step = sizeof(tc);
            }
            if (!orig_run)
                return -EPROTO;
            SkRect phys_rect;
            bool has_phys = resolve_op_phys(frame, target, cmd_off, header, cmd_ptr, phys_rect);
            if (!has_phys) {
                float x, y;
                if (!scalar(tx * scale, &x) || !scalar(ty * scale, &y) || !std::isfinite(tw) ||
                    tw < 0)
                    return -ERANGE;
            }
            bool allow_subpx = surface_opaque && clip_bases.size() == 1;
            text_target placement{canvas,
                                  tx,
                                  ty,
                                  tw,
                                  target->scale,
                                  nullptr,
                                  allow_subpx,
                                  th,
                                  has_lfg,
                                  has_ldec,
                                  lfg,
                                  ldec,
                                  mq_off,
                                  mq_cyc,
                                  box_h,
                                  has_phys,
                                  has_phys ? phys_rect.left() : 0.0f,
                                  has_phys ? phys_rect.top() : 0.0f,
                                  has_phys ? phys_rect.width() : 0.0f,
                                  has_phys ? phys_rect.height() : 0.0f};
            gb_text_run run = *orig_run;
            if (composition && ink && run.identity == composition->anchor.identity) {
                int inserted = ink->insert(&run);
                if (inserted)
                    return inserted;
                placement.composition = ink;
            }
            uint32_t count = 0;
            int r = execute(context, -1, 0, orig_run->profile.data, orig_run->profile.length, 0,
                            &count, nullptr, 0, target->identity, &placement, &run, target->scale);
            if (r)
                return r;
            if (count > UINT32_MAX - missing)
                return -EOVERFLOW;
            missing += count;
            at += step;
        } else if (header.kind == GB_PAINT_PROVIDER) {
            if (bytes - at < sizeof(gb_paint_provider))
                return -EPROTO;
            gb_paint_provider pcmd;
            std::memcpy(&pcmd, cmd_ptr, sizeof(pcmd));
            SkRect phys_rect;
            bool has_phys = resolve_op_phys(frame, target, cmd_off, header, cmd_ptr, phys_rect);
            bool allow_subpx = surface_opaque && clip_bases.size() == 1;
            int r = draw_provider_subtree(context, canvas, pcmd, scale, allow_subpx, ink,
                                          composition, has_phys ? &phys_rect : nullptr);
            if (r)
                return r;
            at += sizeof(pcmd);
        } else if (header.kind == GB_PAINT_IMAGE) {
            if (bytes - at < sizeof(gb_paint_image))
                return -EPROTO;
            gb_paint_image command;
            std::memcpy(&command, cmd_ptr, sizeof(command));
            SkRect phys_rect, rect;
            bool has_phys = resolve_op_phys(frame, target, cmd_off, header, cmd_ptr, phys_rect);
            int r = image_rectangle(command, scale, &rect, has_phys ? &phys_rect : nullptr);
            if (!r && !rect.isEmpty()) {
                if (destination)
                    r = draw_image(context, destination, command, rect);
                else {
                    sk_sp<SkImage> img;
                    const gb_image_run irun{command.asset, command.header.value};
                    uint64_t retained = 0;
                    r = prepare_pixels(context, &irun, GB_COLOR_SRGB,
                                       effective_draw_extent(canvas, rect), &img, &retained);
                    if (!r) {
                        SkPaint ip;
                        ip.setAntiAlias(true);
                        canvas->drawImageRect(
                            img, rect,
                            SkSamplingOptions(SkFilterMode::kLinear, SkMipmapMode::kLinear), &ip);
                    }
                }
            }
            if (r)
                return r;
            at += sizeof(command);
        } else
            return -EPROTO;
    }
    if (clip_bases.size() != 1)
        return -EPROTO;
    *unresolved = missing;
    return 0;
}
#include "material_face.h"
static glass_content content_for(const material_face_plan *plan, const gb_paint_frame *frame,
                                 bool layout)
{
    if (!plan || plan->lifted == UINT32_MAX)
        return {};
    size_t bytes;
    auto data = static_cast<const uint8_t *>(gb_paint_frame_commands(frame, &bytes));
    auto range =
        layout ? gb_paint_material_content(frame, plan->lifted) : gb_material_content{0, bytes};
    if (range.begin == range.end)
        return {};
    return {data + range.begin, data + range.end, plan->lift_x, plan->lift_y, plan->zoom};
}
static int draw_scene(gb_renderer *context, const gb_canvas *destination,
                      const gb_text_geometry *target, const gb_paint_frame *frame,
                      uint32_t *unresolved, gb_render_composition *composition)
{
    SkCanvas *canvas = destination ? destination->canvas : nullptr;
    if (!context || !canvas || !target || !frame || !unresolved ||
        target->identity != gb_paint_frame_scene(frame) || target->padding != 0 ||
        (gb_paint_frame_scale(frame) && gb_paint_frame_scale(frame) != target->scale))
        return -EINVAL;
    composition_ink ink;
    int input_error = ink.read(composition);
    if (input_error)
        return input_error;
    SkAutoCanvasRestore restore(canvas, true);
    canvas->clear(target->background);
    glass_content lift;
    if (target->face.material.kind) {
        std::shared_ptr<const material_face_plan> face_plan;
        int r = material_face_build(*target, frame, nullptr, target->face.budget, face_plan);
        if (r)
            return r;
        draw_material_face(canvas, face_plan.get(), nullptr);
        lift = content_for(face_plan.get(), frame, target->face.layout);
    }
    size_t bytes;
    const auto *commands = static_cast<const uint8_t *>(gb_paint_frame_commands(frame, &bytes));
    return draw_command_range(context, destination, target, frame, 0, commands, bytes, unresolved,
                              &ink, composition, canvas, lift.first ? &lift : nullptr);
}
extern "C" int gb_renderer_draw_scene(gb_renderer *context, const gb_canvas *destination,
                                      const gb_text_geometry *target, const gb_paint_frame *frame,
                                      uint32_t *unresolved, gb_render_composition *composition)
{
    try {
        return draw_scene(context, destination, target, frame, unresolved, composition);
    } catch (const std::bad_alloc &) {
        return -ENOMEM;
    } catch (...) {
        return -EINVAL;
    }
}
#include "visual_private.h"
static int paint_scene(gb_renderer *context, int fd, uint64_t capacity,
                       const gb_text_geometry *target, const gb_paint_frame *frame,
                       uint64_t sequence, uint32_t *unresolved, gb_render_composition *composition,
                       gb_render_patch *patch = nullptr)
{
    if (!context || !frame || !sequence || !unresolved || gb_text_geometry_validate(target) ||
        target->identity != gb_paint_frame_scene(frame) || target->padding != 0)
        return -EINVAL;
    if (gb_paint_frame_scale(frame) && gb_paint_frame_scale(frame) != target->scale)
        return -ESTALE;
    uint32_t pw = target->pixel_width, ph = target->pixel_height;
    uint64_t span = static_cast<uint64_t>(target->stride) * ph + GB_RENDER_CONTROL;
    uint64_t scratch_pixels = static_cast<uint64_t>(pw) * ph;
    if (scratch_pixels > SIZE_MAX / 8)
        return -EOVERFLOW;
    uint64_t scratch_bytes = scratch_pixels * 8;
    long page = sysconf(_SC_PAGESIZE);
    if (page <= 0 || target->offset % static_cast<uint64_t>(page) || target->offset > capacity ||
        span > capacity - target->offset || span > SIZE_MAX || target->offset > INT64_MAX)
        return -EINVAL;
    mapping pixels;
    auto map_pixels = [&]() {
        return pixels.acquire(context, fd, capacity, target->offset, static_cast<size_t>(span));
    };
    gb_damage draw{};
    draw.count = GB_DAMAGE_FULL;
    gb_working_stamp next{};
    if (patch && patch->visual) {
        int r = map_pixels();
        if (r)
            return r;
        if (!patch->base || gb_render_observe_scene(pixels.data, target->identity) != patch->base)
            patch->repair.count = GB_DAMAGE_FULL;
        if (!patch->repair.count) {
            patch->painted_pixels = patch->copied_pixels = 0;
            gb_render_publish_scene(pixels.data, sequence, target->identity);
            return 0;
        }
    }
    auto owner = patch && patch->visual && gb_scene_layer_mode(patch->mode) && patch->layer
                     ? patch->layer
                     : &context->shared;
    auto layer = take_layer(context, owner);
    auto scratch = layer ? std::move(layer->surface) : nullptr;
    gb_working_stamp prior = layer ? layer->stamp : gb_working_stamp{};
    SkSurfaceProps sprops(0, renderer_pixel_geometry(context->subpixel));
    if (!scratch || scratch->width() != static_cast<int>(pw) ||
        scratch->height() != static_cast<int>(ph) ||
        scratch->props().pixelGeometry() != sprops.pixelGeometry()) {
        prior = {};
        scratch = SkSurfaces::Raster(SkImageInfo::Make(static_cast<int>(pw), static_cast<int>(ph),
                                                       kRGBA_F16_SkColorType, kPremul_SkAlphaType,
                                                       SkColorSpace::MakeSRGBLinear()),
                                     &sprops);
        if (!scratch)
            return -ENOMEM;
    }
    const gb_canvas destination_canvas{scratch->getCanvas(),
                                       nullptr,
                                       nullptr,
                                       nullptr,
                                       patch && patch->mode == GB_REDRAW_DRAW_RECTS,
                                       GB_COLOR_SRGB,
                                       context->subpixel};
    int r;
    if (patch && patch->visual) {
        gb_damage_working(patch, pw, ph, &prior, &draw, &next);
        r = gb_visual_draw(context, &destination_canvas, patch->visual, &draw);
    } else
        r = gb_renderer_draw_scene(context, &destination_canvas, target, frame, unresolved,
                                   composition);
    if (r)
        return r;
    if (pixels.data == MAP_FAILED && (r = map_pixels()))
        return r;
    gb_render_publish(pixels.data, 0);
    const gb_damage *copy = patch && patch->visual ? &patch->repair : nullptr;
    auto convert = [&](SkIRect box) {
        auto dest = SkImageInfo::Make(box.width(), box.height(), kBGRA_8888_SkColorType,
                                      kPremul_SkAlphaType, SkColorSpace::MakeSRGB());
        auto *at = static_cast<uint8_t *>(pixels.data) + GB_RENDER_CONTROL +
                   (size_t)box.top() * target->stride + (size_t)box.left() * 4;
        return scratch->readPixels(dest, at, target->stride, box.left(), box.top());
    };
    if (!copy || copy->count == GB_DAMAGE_FULL) {
        if (!convert(SkIRect::MakeWH((int)pw, (int)ph)))
            return -EIO;
    } else {
        SkRegion region;
        if (!gb_physical_region(&region, copy))
            return -ERANGE;
        for (SkRegion::Iterator i(region); !i.done(); i.next())
            if (!convert(i.rect()))
                return -EIO;
    }
    gb_render_publish_scene(pixels.data, sequence, target->identity);
    keep_layer(context, owner, std::move(layer), std::move(scratch), scratch_bytes, next);
    return 0;
}
extern "C" int gb_renderer_paint_patch(gb_renderer *ctx, int fd, uint64_t capacity,
                                       const gb_text_geometry *target, const gb_paint_frame *paint,
                                       uint64_t sequence, uint32_t *unresolved,
                                       gb_render_composition *ime, gb_render_patch *patch)
{
    try {
        return paint_scene(ctx, fd, capacity, target, paint, sequence, unresolved, ime, patch);
    } catch (const std::bad_alloc &) {
        return -ENOMEM;
    } catch (...) {
        return -EINVAL;
    }
}
extern "C" int gb_renderer_paint(gb_renderer *context, int fd, uint64_t capacity,
                                 const gb_text_geometry *target, const gb_paint_frame *frame,
                                 uint64_t sequence, uint32_t *unresolved)
{
    return gb_renderer_paint_composition(context, fd, capacity, target, frame, sequence, unresolved,
                                         nullptr);
}
extern "C" int gb_renderer_paint_composition(gb_renderer *context, int fd, uint64_t capacity,
                                             const gb_text_geometry *target,
                                             const gb_paint_frame *frame, uint64_t sequence,
                                             uint32_t *unresolved,
                                             gb_render_composition *composition)
{
    try {
        return paint_scene(context, fd, capacity, target, frame, sequence, unresolved, composition);
    } catch (const std::bad_alloc &) {
        return -ENOMEM;
    } catch (...) {
        return -EINVAL;
    }
}
extern "C" int gb_renderer_execute(gb_renderer *context, int fd, uint64_t capacity,
                                   const uint8_t *bytes, uint32_t length, uint64_t sequence,
                                   uint32_t *unresolved)
{
    try {
        return execute(context, fd, capacity, bytes, length, sequence, unresolved);
    } catch (const std::bad_alloc &) {
        return -ENOMEM;
    } catch (...) {
        return -EINVAL;
    }
}
