#language slang 2026

/// CASDFLayer draws with QuartzCore's uber-shader binding layout (vertex buffers 1-3, fragment
/// buffer 1 = UberUniforms, buffer 2 = LOD bias, textures 3/4 + samplers 0/1, framebuffer fetch of
/// color attachments 0 and 1, or only 0 with -DLG_ATTS=1). One compile per pipeline variant:
///   -DLG_HALF=1|0        half (`lph`) or float (`lpf`) pixels
///   -DLG_SRC=n           source: 0 vertex color, 1 supercircle corner coverage, 2 element SDF
///                        (with -DLG_SHAPE=0|4|5), 3 image read from a colour attachment (memoryless input;
///                        -DLG_MEMLESS=0|1 selects attachment 0 or 1, default 1), 4 SDF texture (texture 3)
///   -DLG_FX=n            effect: 0 none, 3 image x vertex colour (`cim`, group-opacity composite),
///                        51 backdrop vibrant color matrix (`bvc`: image 0 alpha x the matrix applied to
///                        the backdrop image 1, see LG_BACKDROP; use with -DLG_SRC=4), 58 visualization, 59 fill,
///                        60 gradient, 61 gradient contour,
///                        62 shadow, 63 shadow punchout, 64 glass highlight, 65 glass displacement,
///                        66 key/fill highlight, 67 gaussian resolve
///   -DLG_BLEND=n         0 plain output (fixed-function blending), 43 vibrant color matrix source-over,
///                        42 backdrop-aware vibrant color matrix (backdrop = attachment 1),
///                        57 SDF union, 58 SDF subtraction, 22 add ignoring source alpha (`adi`, in-shader form; the
///                        fixed-function form is LG_BLEND=0 with rgb One + One, alpha Zero + One)
///   -DLG_DEST=0|1        attachment written (and read by the SDF blends)
///   -DLG_ATTS=2|1        colour attachments of the pass (fc_attachment_count, default 2). With 1 (memoryless
///                        render targets unavailable, e.g. CA_ENABLE_MEMORYLESS=0) attachment 1 is neither read nor
///                        written; LG_DEST must be 0 and LG_SRC, LG_BLEND must not use attachment 1
///   -DLG_IMGFN=0|46|47   image function applied to the LG_SRC=4 texel: 0 raw (`src`), 46 `dfr` / 47 `dfa`
///                        (contents-mode SDF elements: distance from red / alpha, decoded with image_arg[0])
///   -DLG_UNBOUNDED=0|1   fc_unbounded_range: image inputs whose component sum is not finite become (0,0,0,a)
///   -DLG_BACKDROP=0|1    LG_FX=51 backdrop: 0 = memoryless attachment 1 (`IsrcM1`), 1 = texture 4 + sampler 1 at
///                        texcoord1 with LOD bias 1 (`Isrc`, the path without memoryless targets)
///   -DLG_VERT=1          compile only the vertex shader (Slang passes every global to every entry
///                        point, and the vertex MVP and fragment LOD bias both live at buffer(2))
module lg_metal_sdf;

import liquidglass;

#if LG_HALF
typealias Pixel = half;
#else
typealias Pixel = float;
#endif
typealias Pixel4 = vector<Pixel, 4>;

#if LG_FX == 51
typealias Fx = VibrantColorMatrix<Pixel>;
#elif LG_FX == 59
typealias Fx = SdfFillParams<Pixel>;
#elif LG_FX == 60
typealias Fx = SdfGradientParams<Pixel>;
#elif LG_FX == 61
typealias Fx = SdfGradientContourParams<Pixel>;
#elif LG_FX == 62 || LG_FX == 63
typealias Fx = SdfShadowParams<Pixel>;
#elif LG_FX == 64
typealias Fx = SdfGlassHighlightParams<Pixel>;
#elif LG_FX == 65
typealias Fx = SdfGlassDisplacementParams<Pixel>;
#elif LG_FX == 66
typealias Fx = SdfKeyFillHighlightParams<Pixel>;
#else
struct NoFx { Pixel4 function_arg; }
typealias Fx = NoFx;
#endif

struct UberVaryings
{
    float4 position : SV_Position;
    noperspective float2 texcoord0 : TEXCOORD0;
    noperspective float2 texcoord1 : TEXCOORD1;
    noperspective Pixel4 color : COLOR0;
}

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

[[vk::push_constant]] ConstantBuffer<GlassDrawPush> push;

#if LG_VERT
struct UberVertexIn
{
    [vk::location(0)] float4 position;
    [vk::location(1)] float2 texcoord0;
    [vk::location(2)] float2 texcoord1;
    [vk::location(3)] Pixel4 color;
}

[shader("vertex")]
UberVaryings sdf_vert(UberVertexIn v)
{
    UberVaryings o;
    o.position = push.mvp3 * v.position.w + (push.mvp2 * v.position.z + (push.mvp1 * v.position.y + push.mvp0 * v.position.x));
    o.texcoord0 = v.texcoord0;
    o.texcoord1 = v.texcoord1;
    o.color = v.color;
    return o;
}

#else

#if LG_BLEND == 43 || LG_BLEND == 42
typealias BlendArgs = VibrantColorMatrix<Pixel>;
#else
typealias BlendArgs = SdfBlendParams<Pixel>;
#endif
[[vk::binding(17, 0)]] ConstantBuffer<UberUniforms<Pixel, BlendArgs, Fx>> uniforms : register(b1);
[[vk::binding(3, 0)]] Texture2D<Pixel4> img_tex_0A : register(t3);
[[vk::binding(4, 0)]] Texture2D<Pixel4> img_tex_1A : register(t4);
[[vk::binding(32, 0)]] SamplerState img_samp_0 : register(s0);
[[vk::binding(33, 0)]] SamplerState img_samp_1 : register(s1);
#ifndef LG_ATTS
#define LG_ATTS 2
#endif
#define LG_NEEDS_DEST0 ((LG_SRC == 3 && !LG_KEY_TEXTURE && defined(LG_MEMLESS) && LG_MEMLESS == 0) || (LG_DEST == 0 && LG_BLEND != 0))
struct UberOut
{
    Pixel4 color0 : SV_Target0;
#if LG_ATTS == 2
    Pixel4 color1 : SV_Target1;
#endif
}

SdfFragmentUniforms elementUniforms()
{
    SdfFragmentUniforms u;
    u.arg = uniforms.image_arg[0];
    u.tr = uniforms.image_arg[1];
    u.arg2 = uniforms.image_arg[2];
    return u;
}

[shader("fragment")]
UberOut sdf_frag(UberVaryings i
#if LG_NEEDS_DEST0
    , [[vk::binding(64, 0)]] [[vk::input_attachment_index(0)]] SubpassInput<float4> dest_0
#endif
#if LG_ATTS == 2
    , [[vk::binding(65, 0)]] [[vk::input_attachment_index(1)]] SubpassInput<float4> dest_1
#endif
)
{
#if LG_SRC == 0
    let src = Pixel4(i.color);
#elif LG_SRC == 1
    var src = Pixel4(supercircleCoverage<Pixel>(i.texcoord0, uniforms.image_arg[0].xy));
#elif LG_SRC == 2
    var src = sdfElementImage<Pixel>(i.texcoord0, SdfElementShape(LG_SHAPE), elementUniforms());
#elif LG_SRC == 3
    // QuartzCore's fc_memoryless_index0 is the attachment index + 1 (labels `M0` / `M1`).
#if LG_KEY_TEXTURE
    var src = Pixel4(img_tex_1A.Load(int3(int2(i.position.xy), 0)));
#elif defined(LG_MEMLESS) && LG_MEMLESS == 0
    var src = Pixel4(dest_0.SubpassLoad());
#else
    var src = Pixel4(dest_1.SubpassLoad());
#endif
#elif LG_SRC == 4
#if LG_CAPTURE
    var src = captureSample<Pixel>(img_tex_0A, img_samp_0, i.texcoord0, push.aux);
#else
    var src = img_tex_0A.SampleBias(img_samp_0, i.texcoord0, push.aux.x);
#endif
#if defined(LG_IMGFN) && LG_IMGFN == 46
    src = sdfRgbaImage<Pixel>(src, uniforms.image_arg[0]);
#elif defined(LG_IMGFN) && LG_IMGFN == 47
    src = sdfAlphaImage<Pixel>(src, uniforms.image_arg[0]);
#endif
#endif
#if LG_SRC != 0
    // QuartzCore's colour-management stage for the image. Never taken in these pipelines (no transfer
    // curves or colour cubes), but kept by the specialized pipeline; see colorConversionEnabled().
    if (colorConversionEnabled())
        src = unpremultiplyForConversion<Pixel>(src);
#if defined(LG_UNBOUNDED) && LG_UNBOUNDED == 1
    src = unboundedRangeImage<Pixel>(src);
#endif
#endif

#if LG_FX == 3
    let c = src * Pixel4(i.color);
#elif LG_FX == 51
    // Image 1 is the in-place backdrop: memoryless attachment 1 (fc_memoryless_index1 = 2), or without
    // memoryless targets an ordinary texture (texture 4 at texcoord1). It goes through the same
    // colour-management stage as image 0.
#if defined(LG_BACKDROP) && LG_BACKDROP == 1
    var backdrop = img_tex_1A.SampleBias(img_samp_1, i.texcoord1, push.aux.y);
#else
    var backdrop = Pixel4(dest_1.SubpassLoad());
#endif
    if (colorConversionEnabled())
        backdrop = unpremultiplyForConversion<Pixel>(backdrop);
#if defined(LG_UNBOUNDED) && LG_UNBOUNDED == 1
    backdrop = unboundedRangeImage<Pixel>(backdrop);
#endif
    let c = backdropVibrantColorMatrix<Pixel>(src, backdrop, uniforms.fx);
#elif LG_FX == 58
    let c = sdfVisualization<Pixel>(src, uniforms.fx.function_arg);
#elif LG_FX == 59
    let c = sdfFill<Pixel>(src, uniforms.fx);
#elif LG_FX == 60
    let c = sdfGradient<Pixel>(src, img_tex_1A, img_samp_1, uniforms.fx);
#elif LG_FX == 61
    let c = sdfGradientContour<Pixel>(src, i.texcoord0, uniforms.fx);
#elif LG_FX == 62
    let c = sdfShadow<Pixel>(src, uniforms.fx);
#elif LG_FX == 63
    let shape = img_tex_1A.SampleBias(img_samp_1, i.texcoord1, push.aux.y);
    let c = sdfShadowPunchout<Pixel>(src, shape, uniforms.fx);
#elif LG_FX == 64
    // QuartzCore loads the highlight parameters by value before the helper runs.
    let fx = uniforms.fx;
    let c = sdfGlassHighlight<Pixel>(src, fx);
#elif LG_FX == 65
    let c = sdfGlassDisplacement<Pixel>(src, uniforms.fx);
#elif LG_FX == 66
    let fx = uniforms.fx;
    let c = sdfKeyFillHighlight<Pixel>(src, fx);
#elif LG_FX == 67
    let c = sdfGaussianResolve<Pixel>(src);
#else
    let c = src;
#endif

#if LG_BLEND != 0
#if LG_DEST == 1
    let dst = Pixel4(dest_1.SubpassLoad());
#else
    let dst = Pixel4(dest_0.SubpassLoad());
#endif
#endif
#if LG_BLEND == 43
    let o = vibrantColorMatrixSourceOver<Pixel>(c, dst, uniforms.blend_arg);
#elif LG_BLEND == 42
    let o = backdropAwareVibrantColorMatrixSourceOver<Pixel>(c, Pixel4(dest_1.SubpassLoad()), dst, uniforms.blend_arg);
#elif LG_BLEND == 57
    let o = sdfUnion<Pixel>(c, dst, uniforms.blend_arg.arg[0].x);
#elif LG_BLEND == 58
    let o = sdfSubtraction<Pixel>(c, dst, uniforms.blend_arg.arg[0].x);
#elif LG_BLEND == 22
    let o = addIgnoreAlpha<Pixel>(c, dst);
#else
    let o = c;
#endif

    UberOut r;
#if LG_ATTS == 1
    r.color0 = o;
#elif LG_DEST == 1
    r.color0 = Pixel4(Pixel(0.0));
    r.color1 = o;
#else
    r.color0 = o;
    r.color1 = Pixel4(dest_1.SubpassLoad());
#endif
    return r;
}
#endif
