// Work reads immutable data and owns disjoint rows or tiles. SkTaskGroup
// lets the calling thread help and joins before Skia can see the pixels.
static void glass_dispatch(wm_panel_job *run, void *ctx, size_t count, size_t pixels)
{
    static const unsigned lanes = std::clamp(std::thread::hardware_concurrency(), 1u, 16u);
    if (pixels < 8192u || count < 2 || lanes == 1u) {
        run(ctx, 0, count);
        return;
    }
    static auto pool = SkFunctionalExecutors::MakeFIFOThreadPool((int)lanes - 1);
    SkTaskGroup tasks(*pool);
    size_t parts = std::min(count, (size_t)4u * lanes);
    for (size_t i = 0; i < parts; ++i) {
        size_t first = i * count / parts;
        size_t end = (i + 1u) * count / parts;
        tasks.add([=] { run(ctx, first, end); });
    }
    tasks.wait();
}

// The software renderer uses the same expressions as Graphite. Clang's
// fixed-size short vectors provide the channel operations and swizzles.
struct glass_raster {
    using float2 = float __attribute__((ext_vector_type(2)));
    using float3 = float __attribute__((ext_vector_type(3)));
    using float4 = float __attribute__((ext_vector_type(4)));
    using half4 = float4;
    using byte4 = uint8_t __attribute__((ext_vector_type(4)));
    static float2 pair(float a, float b)
    {
        return {a, b};
    }
    static float2 pair(float a)
    {
        return (float2)a;
    }
    static float3 triple(float a, float b, float c)
    {
        return {a, b, c};
    }
    static float3 triple(float a)
    {
        return (float3)a;
    }
    static float3 triple(float2 a, float b)
    {
        return {a.x, a.y, b};
    }
    static float4 quad(float a, float b, float c, float d)
    {
        return {a, b, c, d};
    }
    static float4 quad(float a)
    {
        return (float4)a;
    }
    static float4 quad(float3 a, float b)
    {
        return {a.x, a.y, a.z, b};
    }
    static float4 quad(float4 a)
    {
        return a;
    }
    static float sqrt(float x)
    {
        return __builtin_sqrtf(x);
    }
    static float near_half(float x)
    {
        return wm_panel_rounded(x);
    }
    static float log2(float x)
    {
        return __builtin_log2f(x);
    }
    static float exp(float x)
    {
        return __builtin_expf(x);
    }
    static float dot(float2 a, float2 b)
    {
        return a.x * b.x + a.y * b.y;
    }
    static float dot(float3 a, float3 b)
    {
        return a.x * b.x + a.y * b.y + a.z * b.z;
    }
    static float length(float2 a)
    {
        return sqrt(dot(a, a));
    }
    static float2 mod(float2 a, float x)
    {
        return a - floor(a / x) * x;
    }
    template <class T> static T abs(T x)
    {
        return __builtin_elementwise_abs(x);
    }
    template <class T> static T floor(T x)
    {
        return __builtin_elementwise_floor(x);
    }
    template <class T> static T max(T a, T b)
    {
        return __builtin_elementwise_max(a, b);
    }
    static float max(float a, double b)
    {
        return max(a, float(b));
    }
    static float max(double a, float b)
    {
        return max(float(a), b);
    }
    static float2 max(float2 a, double b)
    {
        return max(a, pair(b));
    }
    static float3 max(float3 a, double b)
    {
        return max(a, triple(b));
    }
    template <class T> static T min(T a, T b)
    {
        return __builtin_elementwise_min(a, b);
    }
    static float min(float a, double b)
    {
        return min(a, float(b));
    }
    static float3 min(float3 a, double b)
    {
        return min(a, triple(b));
    }
    template <class T> static T clamp(T a, T b, T c)
    {
        return min(max(a, b), c);
    }
    template <class T> static T clamp(T a, double b, double c)
    {
        return clamp(a, (T)(float)b, (T)(float)c);
    }
    template <class T> static T mix(T a, T b, float t)
    {
        return a + (b - a) * t;
    }
    static float mix(float a, double b, float t)
    {
        return mix(a, (float)b, t);
    }

    struct source {
        const uint8_t *data;
        size_t stride;
        int w, h;
        bool half_float;
        void bind(const SkImage *image)
        {
            SkPixmap pm;
            if (image && image->peekPixels(&pm)) {
                data = static_cast<const uint8_t *>(pm.addr());
                stride = pm.rowBytes();
                w = pm.width();
                h = pm.height();
                half_float = pm.colorType() == kRGBA_F16_SkColorType;
            }
        }
        float4 read_half(int x, int y) const
        {
            _Float16 p[4];
            memcpy(p, data + (size_t)y * stride + (size_t)x * 8u, 8);
            return {float(p[0]), float(p[1]), float(p[2]), float(p[3])};
        }
        float4 read(int x, int y) const
        {
            byte4 p;
            memcpy(&p, data + (size_t)y * stride + (size_t)x * 4u, 4);
            return __builtin_convertvector(p, float4);
        }
        float4 eval(float2 pos) const
        {
            int x = std::clamp((int)pos.x, 0, w - 1), y = std::clamp((int)pos.y, 0, h - 1);
            return read(x, y) * (1.f / 255.f);
        }
    } original{}, pyramid{};
    struct sdf_source : source {
        float4 eval(float2 pos) const
        {
            float2 p = pos - 0.5f;
            int x = std::clamp((int)p.x, 0, w - 2), y = std::clamp((int)p.y, 0, h - 2);
            float ty = std::clamp(p.y - y, 0.f, 1.f);
            return mix(read_half(x, y), read_half(x, y + 1), ty);
        }
    } sdf_glass{};
    float4 u_opt[14], u_p[14], u_elem_box[8], u_elem_shape[8], u_mip_rects[16];
    float4 sample_field(float2 pos) const
    {
        return sdf_glass.eval(pos);
    }
    float4 sample_original(float2 pos) const
    {
        return original.eval(pos);
    }
    float4 sample_mip_level(float2 uv, int lv) const
    {
        float4 r = u_mip_rects[lv];
        float2 p = uv * r.xy - 0.5f;
        int x = std::clamp((int)p.x, 0, (int)r.x - 1), y = std::clamp((int)p.y, 0, (int)r.y - 1);
        float fx = std::clamp(p.x - x, 0.f, 1.f), fy = std::clamp(p.y - y, 0.f, 1.f);
        int hi = std::min(x + 1, (int)r.x - 1) + (int)r.w;
        int bottom = std::min(y + 1, (int)r.y - 1) + (int)r.z;
        x += (int)r.w;
        y += (int)r.z;
        if (pyramid.half_float) {
            float4 a = mix(pyramid.read_half(x, y), pyramid.read_half(hi, y), fx);
            float4 b = mix(pyramid.read_half(x, bottom), pyramid.read_half(hi, bottom), fx);
            return mix(a, b, fy);
        }
        float4 a = mix(pyramid.read(x, y), pyramid.read(hi, y), fx);
        float4 b = mix(pyramid.read(x, bottom), pyramid.read(hi, bottom), fx);
        return mix(a, b, fy) * (1.f / 255.f);
    }
#define float2(...) pair(__VA_ARGS__)
#define float3(...) triple(__VA_ARGS__)
#define float4(...) quad(__VA_ARGS__)
#define half4(...) quad(__VA_ARGS__)
#include "../material/shaders/lg_optics.inc"
#include "../material/shaders/lg_shape.inc"
#include "glass.sksl"
#undef float2
#undef float3
#undef float4
#undef half4

    sk_sp<SkShader> bake(const wm_panel_cluster &c)
    {
        if ((u_p[0].y != 0 && !sdf_glass.data) ||
            (u_p[0].x != 0 && (!pyramid.data || (u_p[1].w != 0 && !original.data))))
            return nullptr;
        int w = c.x1 - c.x0, h = c.y1 - c.y0;
        auto pixels = SkData::MakeUninitialized((size_t)w * h * 4);
        if (!pixels)
            return nullptr;
        auto *bytes = static_cast<byte4 *>(pixels->writable_data());
        auto lines = [&](int y0, int y1) {
            auto *dst = bytes + (size_t)y0 * (size_t)w;
            for (int y = y0; y < y1; y++) {
                for (int x = c.x0; x < c.x1; x++) {
                    float4 out = main(pair(x + .5f, c.y0 + y + .5f));
                    *dst++ = __builtin_convertvector(clamp(out, 0., 1.) * 255.f + .5f, byte4);
                }
            }
        };
        glass_dispatch(
            [](void *ctx, size_t first, size_t end) {
                (*static_cast<decltype(lines) *>(ctx))((int)first, (int)end);
            },
            &lines, (uint32_t)h, (size_t)w * h);
        auto image = SkImages::RasterFromData(SkImageInfo::Make(w, h, kRGBA_8888_SkColorType,
                                                                kPremul_SkAlphaType,
                                                                SkColorSpace::MakeSRGB()),
                                              pixels, w * 4u);
        auto tr = SkMatrix::Translate(c.x0, c.y0);
        return image ? image->makeShader(SkSamplingOptions(), &tr) : nullptr;
    }
};
