/* PQ is an absolute display-referred code. The monotonic EOTF lets the
 * source pass compare uint16 codes and evaluate the peak in nits just once. */
static float image_peak(const gb_pixel_representation &p)
{
    uint16_t max = 0;
    for (size_t i = 0; i < p.bytes; i += 8)
        if (gb_pq::word(p.pixels + i + 6))
            max = std::max({max, gb_pq::word(p.pixels + i), gb_pq::word(p.pixels + i + 2),
                            gb_pq::word(p.pixels + i + 4)});
    return (float)(203.0 * gb_pq::linear64[max]);
}
static sk_sp<SkColorFilter> sdr_gamut()
{
    /* Stay on a constant linear-sRGB luminance plane and shorten the
     * chroma vector only as far as the destination gamut requires. */
    static const auto filter = []() -> sk_sp<SkColorFilter> {
        auto effect = SkRuntimeEffect::MakeForColorFilter(SkString(R"(
            half4 main(half4 p) {
                if (p.a <= 0) return half4(0);
                if (all(greaterThanEqual(p.rgb,half3(0))) &&
                    all(lessThanEqual(p.rgb,half3(p.a)))) return p;
                float3 v=float3(p.rgb);
                float y=dot(v,float3(0.2126390,0.7151687,0.0721923));
                float l=clamp(y,0.0,float(p.a));
                float3 chroma=v-y;
                float factor=1.0;
                float low=min(min(chroma.r,chroma.g),chroma.b);
                float high=max(max(chroma.r,chroma.g),chroma.b);
                if(low<0.0) factor=min(factor,l/(-low));
                if(high>0.0) factor=min(factor,(float(p.a)-l)/high);
                return half4(half3(clamp(l+factor*chroma,0.0,float(p.a))),p.a);
            }
        )"))
                          .effect;
        return effect ? SkRuntimeColorFilterBuilder(effect).makeColorFilter() : nullptr;
    }();
    return filter;
}
static int prepare_pq(const gb_pixel_representation &p, const SkImageInfo &linear_info,
                      void *destination, bool map_sdr, bool rec2020)
{
    auto result = static_cast<uint8_t *>(destination);
    size_t count = (size_t)p.width * p.height;
    if (!map_sdr) {
        if (rec2020)
            gb_pq::precise_plane<true>(p.pixels, result, count);
        else
            gb_pq::precise_plane<false>(p.pixels, result, count);
        return 0;
    }
    auto gamut = sdr_gamut();
    if (!gamut)
        return -ENOTSUP;
    float peak = image_peak(p);
    if (peak > 203.0f) {
        auto metadata = skhdr::Metadata::MakeEmpty();
        metadata.setContentLightLevelInformation({.fMaxCLL = peak, .fMaxFALL = 0.0f});
        /* Skia's headroom parameter is log2(target/reference). SDR is zero. */
        static const auto pq_space =
            SkColorSpace::MakeRGB(SkNamedTransferFn::kPQ, SkNamedGamut::kRec2020);
        auto tone = metadata.makeToneMapColorFilter(0.0f, pq_space.get());
        if (!tone)
            return -ENOTSUP;
        gamut = SkColorFilters::Compose(std::move(gamut), std::move(tone));
    }
    /* The color filter is pointwise. Reuse one small F32 tile for precise
     * decoding and round to F16 only after tone and gamut mapping. */
    gb_pq::Linear tile[256];
    SkSTArenaAlloc<4096> arena;
    SkRasterPipeline pipeline(&arena);
    SkRasterPipelineContexts::MemoryCtx src{tile, 256}, dst{destination, 256};
    pipeline.appendLoad(kRGBA_F32_SkColorType, &src);
    SkSurfaceProps props{};
    const SkStageRec rec{&pipeline,
                         &arena,
                         kRGBA_F16_SkColorType,
                         linear_info.colorSpace(),
                         SkColor4f{0, 0, 0, 1},
                         props,
                         SkRect::MakeEmpty()};
    if (!as_CFB(gamut)->appendStages(rec, false))
        return -ENOTSUP;
    pipeline.appendStore(kRGBA_F16_SkColorType, &dst);
    auto apply = pipeline.compile();
    for (size_t at = 0; at < count;) {
        size_t n = std::min(std::size(tile), count - at);
        for (size_t i = 0; i < n; ++i) {
            auto v = gb_pq::precise<false>(p.pixels + 8 * (at + i));
            tile[i] = {(float)v.r, (float)v.g, (float)v.b, (float)v.a};
        }
        dst.pixels = result + 8 * at;
        apply(0, 0, n, 1);
        at += n;
    }
    return 0;
}
