#language slang 2026

/// Vertex stages matching QuartzCore's, for use with the fragment entry points of lg_metal_glass,
/// lg_metal_lens, lg_metal_sdf and lg_metal_blur. Vertex layout (buffer 1, stride 48): position float4
/// @0, texcoord0 float2 @16, texcoord1 float2 @24, color @32. buffer(2) = column-major MVP,
/// buffer(3) = texture matrices (xy scale, zw offset), one float4 per texcoord.
/// Compile with -DLG_HALF=1|0 (the color attribute is half4 for `_lph` pipelines, float4 for `_lpf`).
module lg_metal_vert;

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

struct VertexIn
{
    [vk::location(0)] float4 position;
    [vk::location(1)] float2 texcoord0;
    [vk::location(2)] float2 texcoord1;
    [vk::location(3)] vector<Pixel, 4> color;
}

/// Varyings of the glass / lens / blur fragment stages.
struct Varyings
{
    float4 position : SV_Position;
    float2 uv0 : TEXCOORD0;
    float2 uv1 : TEXCOORD1;
}

/// Varyings of the uber-shader replacements (lg_metal_sdf): non-perspective, plus vertex color.
struct UberVaryings
{
    float4 position : SV_Position;
    noperspective float2 texcoord0 : TEXCOORD0;
    noperspective float2 texcoord1 : TEXCOORD1;
    noperspective vector<Pixel, 4> color : COLOR0;
}

[[vk::push_constant]] ConstantBuffer<GlassDrawPush> push;

/// Column-major MVP (vertex buffer 2). Original AIR forms the x/y pair, then adds z and w.
/// On the reference G13S-B0 compiler this lowers to fma(c3,w,fma(c2,z,fma(c1,y,c0*x))).
/// All four entrypoints and ten native variants have identical position-only machine code;
/// see work/finish/provenance/results/vertex_position_identity.json.
float4 transform(float4 p)
{
    return push.mvp3 * p.w + (push.mvp2 * p.z + (push.mvp1 * p.y + push.mvp0 * p.x));
}

/// sdf_filter_vert: texcoords passed through (glass_background_sdf, glass_foreground_sdf).
[shader("vertex")]
Varyings sdf_filter_vert(VertexIn v)
{
    Varyings o;
    o.position = transform(v.position);
    o.uv0 = v.texcoord0;
    o.uv1 = v.texcoord1;
    return o;
}

/// variable_blur_vert: both texcoords through their texture matrix (glass_background,
/// glass_foreground, displacement_map, chromatic_aberration_map).
[shader("vertex")]
Varyings variable_blur_vert(VertexIn v)
{
    Varyings o;
    o.position = transform(v.position);
    o.uv0 = push.texmat0.xy * v.texcoord0 + push.texmat0.zw;
    o.uv1 = push.texmat1.xy * v.texcoord1 + push.texmat1.zw;
    return o;
}

/// std_vert1 / downsample_blur_vert: first texcoord through the texture matrix.
[shader("vertex")]
Varyings std_vert1(VertexIn v)
{
    Varyings o;
    o.position = transform(v.position);
    o.uv0 = push.texmat0.xy * v.texcoord0 + push.texmat0.zw;
    o.uv1 = float2(0.0f);
    return o;
}

/// fixed_vert_*_spc with a texture matrix per texcoord (the uber shader's specialised vertex stage).
[shader("vertex")]
UberVaryings fixed_vert(VertexIn v)
{
    UberVaryings o;
    o.position = transform(v.position);
    o.texcoord0 = push.texmat0.xy * v.texcoord0 + push.texmat0.zw;
    o.texcoord1 = push.texmat1.xy * v.texcoord1 + push.texmat1.zw;
    o.color = v.color;
    return o;
}
