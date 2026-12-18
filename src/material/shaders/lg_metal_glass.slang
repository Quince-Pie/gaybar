#language slang 2026

/// Glass background entry points with QuartzCore's binding layout, so they can replace (and be
/// diffed against) glass_background*_{lph,lpf}. Compile once per variant:
///   -DLG_HALF=1|0   pixel type half (`_lph`) or float (`_lpf`)
///   -DLG_SDF=1|0    analytic element SDF (`glass_background_sdf*`) or SDF texture (`glass_background*`)
/// Bindings: vertex buffer(2) = column-major MVP, attributes 0 = position, 1 = uv0, 2 = uv1;
/// fragment buffer(1) = uniforms, buffer(6) = edr_scale, texture(3) = backdrop pyramid,
/// texture(4) = SDF texture, sampler(0) = linear / linear-mip / clamp-to-edge,
/// sampler(1) = linear / nearest-mip / clamp-to-edge.
module lg_metal_glass;

import liquidglass;

#if LG_HALF
typealias Pixel = half;
#else
typealias Pixel = float;
#endif

struct GlassDrawPush
{
    float4 mvp0;
    float4 mvp1;
    float4 mvp2;
    float4 mvp3;
    float4 texmat0;
    float4 texmat1;
    float4 aux;
#if LG_HALF
    half edr_scale;
    uint16_t pad;
#else
    float edr_scale;
#endif
}

struct GlassVertexIn
{
    [vk::location(0)] float4 position;
    [vk::location(1)] float2 uv0;
    [vk::location(2)] float2 uv1;
}

struct GlassVaryings
{
    float4 position : SV_Position;
    float2 uv0 : TEXCOORD0;
    float2 uv1 : TEXCOORD1;
}

[[vk::push_constant]] ConstantBuffer<GlassDrawPush> push;

[shader("vertex")]
GlassVaryings glass_vert(GlassVertexIn v)
{
    GlassVaryings o;
    o.position = push.mvp3 * v.position.w + (push.mvp2 * v.position.z + (push.mvp1 * v.position.y + push.mvp0 * v.position.x));
    o.uv0 = v.uv0;
    o.uv1 = v.uv1;
    return o;
}

[[vk::binding(3, 0)]] Texture2D<vector<Pixel, 4>> source_texture : register(t3);
[[vk::binding(32, 0)]] SamplerState source_sampler : register(s0);

#if LG_SDF
[[vk::binding(17, 0)]] ConstantBuffer<GlassBackgroundUniformsSdf<Pixel>> u : register(b1);

// uv0 = sdf_uv (points from the element centre), uv1 = src_uv (backdrop UV).
[shader("fragment")]
vector<Pixel, 4> lg_glass_background_sdf(GlassVaryings i) : SV_Target
{
    return glassBackgroundSDF<Pixel, true>(i.uv0, i.uv1, source_texture, source_sampler, u, push.edr_scale);
}

[shader("fragment")]
vector<Pixel, 4> lg_glass_background_sdf_no_bleed(GlassVaryings i) : SV_Target
{
    return glassBackgroundSDF<Pixel, false>(i.uv0, i.uv1, source_texture, source_sampler, u, push.edr_scale);
}
#else
[[vk::binding(17, 0)]] ConstantBuffer<GlassBackgroundUniforms<Pixel>> u : register(b1);
[[vk::binding(4, 0)]] Texture2D<vector<Pixel, 4>> sdf_texture : register(t4);
[[vk::binding(33, 0)]] SamplerState sdf_sampler : register(s1);

// uv0 = backdrop UV (texcoord0), uv1 = SDF texture UV (texcoord1).
[shader("fragment")]
vector<Pixel, 4> lg_glass_background(GlassVaryings i) : SV_Target
{
    return glassBackgroundTexture<Pixel, true>(i.uv0, i.uv1, source_texture, source_sampler, sdf_texture, sdf_sampler, u, push.edr_scale);
}

[shader("fragment")]
vector<Pixel, 4> lg_glass_background_no_bleed(GlassVaryings i) : SV_Target
{
    return glassBackgroundTexture<Pixel, false>(i.uv0, i.uv1, source_texture, source_sampler, sdf_texture, sdf_sampler, u, push.edr_scale);
}
#endif
